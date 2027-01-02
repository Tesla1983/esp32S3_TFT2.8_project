#include "ec11_probe.h"

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "ec11.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

/*
 * EC11 常驻输入服务（ESP-IDF + C 重写，2027-01-02；功能与旧实现一致）
 *
 * 分层：ec11_probe.c 是 EC11 驱动（components/ec11）的唯一持有者，
 *       10 ms 单任务采样 + 临界区发布快照/步数池/按键锁存 + SW 事件队列，
 *       ec11_indev.c 是 GUI 侧唯一出口（LVGL encoder），sensor_app.c 消费
 *       SW 语义事件（LEGACY 路由切屏 / LVGL 路由不切屏）。
 *
 * 接线：A=GPIO5(S1) / B=GPIO15(S2) / SW=GPIO6(KEY)，低有效 + 内部上拉，
 *       invert_direction=true（实物顺时针映射为 CW）。GPIO4 属 button_ctl。
 *
 * 🔴 CONFIG_FREERTOS_HZ=100 ⇒ 1 tick = 10 ms；采样周期 10 ms、消抖 30 ms。
 * 🔴 并发约定：ec11_poll / ec11_clear 只在本任务调用；其它任务只经 s_mux
 *    临界区读取标量或经队列收事件；临界区内不调外部函数、不分配、不阻塞。
 * 🔴 硬件安全：仅 INPUT + 上下拉 + 关中断，不做任何输出驱动。
 */

static const char *TAG = "EC11";

#define PROBE_TASK_STACK      4096
/* 固定 core1（APP_CPU_NUM，与 sensor/LoRa/Blood 实时链同核）；优先级 2 低于
   sensor_display_task(3)，与 Blood Executor(2) 同级。2027-01-02 实测任务栈高水位
   3304 B 剩余（峰值约 792 B / 4096 B），静态栈余量充足且免除堆分配与核迁移。 */
#define PROBE_TASK_PRIO       2
#define PROBE_TASK_CORE       APP_CPU_NUM
#define PROBE_POLL_MS         10
#define PROBE_DEBOUNCE_MS     30
#define PROBE_LONG_MS         1000
#define PROBE_GLITCH_NS       1000
#define PROBE_IDLE_US         (600 * 1000)  /* 无变化 600 ms 方向回落 IDLE */
#define PROBE_EVENT_HOLD_US   (1500 * 1000) /* 事件名展示窗口 1.5 s */
#define PROBE_EVT_QUEUE_LEN   16
/* 按下/松开 SW 瞬间机械耦合会在 A/B 相上产生虚假脉冲：SW 原始电平变化后
   开 150 ms 窗口，窗口内旋转增量一律吞掉并同步基准计数。 */
#define PROBE_ROT_GUARD_US    (150 * 1000)
/* 单拍允许累加的最大 |delta|（四倍频步）：PCNT 越限清零造成的巨大假 delta 丢弃。
   2027-01-02 真人快旋实测（.workbuddy/log_ec11_fastspin.txt）：679 拍中 95% 为 1~2 步，
   极快旋转峰值 |delta|=17，阈值 8 误丢 6 拍 / 69 步（占总步数 6.38%）。放宽到 32
   （≈1.9× 实测峰值，仍远低于 PCNT ±1000 越限毛刺）以覆盖真人快旋；大步丢弃统计保留。 */
#define PROBE_MAX_STEP_DELTA  32

#define EC11_PIN_A   GPIO_NUM_5   /* S1 */
#define EC11_PIN_B   GPIO_NUM_15  /* S2 */
#define EC11_PIN_SW  GPIO_NUM_6   /* KEY */

/* ── 共享状态（s_mux 保护）── */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ec11_snapshot_t s_snap;
static volatile bool s_reset_req;
static int32_t s_step_accum;       /* 待 LVGL consume-on-read 的累计步数 */
static ec11_route_t s_route = EC11_ROUTE_LEGACY;
static uint32_t s_take_calls;      /* 诊断：take_steps 调用次数 */
static uint32_t s_steps_consumed;  /* 诊断：累计消费步数 */
static bool s_sw_press_latch;      /* SW 按下粘性锁存（补一帧 PRESSED） */
/* 事件队列与大步丢弃观测（2027-01-02 审计；均受 s_mux 保护） */
static uint32_t s_evt_pub;
static uint32_t s_evt_drop;
static uint32_t s_evt_qdepth;
static uint32_t s_evt_qmax;
static int64_t s_last_evt_us;
static uint32_t s_step_drop_large;
static uint32_t s_step_drop_large_max;

/* ── 采集任务静态 TCB / 栈（启动时分配一次，不使用动态堆）── */
static StaticTask_t s_probe_tcb;
static StackType_t s_probe_stack[PROBE_TASK_STACK];

/* ── 采集任务私有状态（仅 probe_task 读写）── */
static ec11_handle_t s_enc;
static QueueHandle_t s_evt_q;
static int s_prev_count;
static int s_last_delta;
static ec11_dir_t s_dir = EC11_DIR_IDLE;
static int64_t s_last_change_us;
static int64_t s_event_at_us;
static uint32_t s_event_seq;
static int s_sw_prev_level = 1;      /* SW 原始电平上一拍（低有效 ⇒ 1=未按） */
static bool s_sw_prev_pressed;       /* 消抖后按住状态上一拍（上升沿检测） */
static int64_t s_rot_guard_until_us; /* 旋转抑制窗口截止时刻 */

static const char *evt_name(ec11_event_t e) {
    switch (e) {
    case EC11_EVT_PRESS:
        return "PRESS";
    case EC11_EVT_CLICK:
        return "CLICK";
    case EC11_EVT_LONG_PRESS:
        return "LONG_PRESS";
    case EC11_EVT_LONG_RELEASE:
        return "LONG_REL";
    default:
        return "--";
    }
}

const char *ec11_probe_event_name(ec11_event_t evt) { return evt_name(evt); }

static void publish_event(ec11_event_t e) {
    if (s_evt_q == NULL) {
        return;
    }
    /* 队列满则丢弃，绝不阻塞采集任务；返回值必须计入观测，
       否则无法区分「按键没触发」与「事件触发了但消费端没及时取走」。 */
    const BaseType_t ok = xQueueSend(s_evt_q, &e, 0);
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    if (ok == pdTRUE) {
        s_evt_pub++;
        s_evt_qdepth++;
        if (s_evt_qdepth > s_evt_qmax) {
            s_evt_qmax = s_evt_qdepth;
        }
        s_last_evt_us = now;
    } else {
        s_evt_drop++;
    }
    portEXIT_CRITICAL(&s_mux);
}

/* 在 poll 任务内兑现复位请求：clear 与 count 采样串行，避免产生虚假大 delta。 */
static void handle_reset_request(int64_t now) {
    const esp_err_t rerr = ec11_clear(s_enc);
    if (rerr != ESP_OK) {
        ESP_LOGE(TAG, "复位计数失败：%s", esp_err_to_name(rerr));
        return;
    }
    s_prev_count = 0;
    s_last_delta = 0;
    s_dir = EC11_DIR_IDLE;
    s_last_change_us = now;
    portENTER_CRITICAL(&s_mux);
    s_snap.count = 0;
    s_snap.delta = 0;
    s_snap.dir = EC11_DIR_IDLE;
    s_snap.cw_ok = false;
    s_snap.ccw_ok = false;
    s_snap.sw_ok = false;
    s_snap.last_event = EC11_EVT_NONE;
    s_snap.event_fresh = false;
    s_snap.state = EC11_TEST_WAIT;
    s_step_accum = 0;
    s_sw_press_latch = false;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "测试复位：计数 / 方向 / 检查项已清零");
}

/* 一拍的完整采样：按键事件 + PCNT 计数 + 方向判定 + 快照/步数发布。 */
static void probe_tick(int64_t now) {
    ec11_event_t evt = EC11_EVT_NONE;
    const esp_err_t perr = ec11_poll(s_enc, &evt);
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "ec11_poll 失败：%s", esp_err_to_name(perr));
    }

    int count = 0;
    const esp_err_t cerr = ec11_get_count(s_enc, &count);
    if (cerr != ESP_OK) {
        ESP_LOGE(TAG, "ec11_get_count 失败：%s", esp_err_to_name(cerr));
        count = s_prev_count;
    }
    bool pressed = false;
    (void)ec11_get_button(s_enc, &pressed);

    /* 按键期间抑制虚假旋转计数（SW 电平一变即开 GUARD 窗口）。 */
    const int sw_level = gpio_get_level((gpio_num_t)EC11_PIN_SW);
    if (sw_level != s_sw_prev_level) {
        s_sw_prev_level = sw_level;
        s_rot_guard_until_us = now + PROBE_ROT_GUARD_US;
    }
    const bool rot_guarded = (now < s_rot_guard_until_us);

    const int raw_delta = count - s_prev_count;
    s_prev_count = count; /* 无论是否抑制都同步，防止脉冲残留到下一拍 */
    const int delta = rot_guarded ? 0 : raw_delta;
    if (rot_guarded && raw_delta != 0) {
        ESP_LOGD(TAG, "按键期间抑制 %+d 个虚假旋转计数", raw_delta);
    }

    if (delta > 0) {
        s_dir = EC11_DIR_CW;
        s_last_delta = delta;
        s_last_change_us = now;
    } else if (delta < 0) {
        s_dir = EC11_DIR_CCW;
        s_last_delta = delta;
        s_last_change_us = now;
    } else if (now - s_last_change_us >= PROBE_IDLE_US) {
        s_dir = EC11_DIR_IDLE;
        s_last_delta = 0;
    }

    /* 诊断用物理引脚实时电平（与角色分配无关） */
    const int lv5 = gpio_get_level(GPIO_NUM_5);
    const int lv6 = gpio_get_level(GPIO_NUM_6);
    const int lv15 = gpio_get_level(GPIO_NUM_15);

    portENTER_CRITICAL(&s_mux);
    /* 常驻输入服务：10 ms 采样 vs LVGL ~33 ms 读取 ⇒ 累加而非覆盖；
       |delta|>PROBE_MAX_STEP_DELTA 视为 PCNT 越限清零/毛刺丢弃；夹到 INT16 范围防溢出 UB。 */
    if (delta != 0 &&
        delta >= -PROBE_MAX_STEP_DELTA && delta <= PROBE_MAX_STEP_DELTA) {
        const int32_t next = s_step_accum + (int32_t)delta;
        if (next > INT16_MAX) {
            s_step_accum = INT16_MAX;
        } else if (next < INT16_MIN) {
            s_step_accum = INT16_MIN;
        } else {
            s_step_accum = next;
        }
    } else if (delta != 0) {
        /* |delta|>PROBE_MAX_STEP_DELTA：记录丢弃统计，用于识别 PCNT 越限/毛刺。 */
        const uint32_t abs_d = (delta < 0) ? (uint32_t)(-delta) : (uint32_t)delta;
        s_step_drop_large++;
        if (abs_d > s_step_drop_large_max) {
            s_step_drop_large_max = abs_d;
        }
    }
    s_snap.raw_g5 = (uint8_t)lv5;
    s_snap.raw_g6 = (uint8_t)lv6;
    s_snap.raw_g15 = (uint8_t)lv15;
    s_snap.count = count;
    s_snap.delta = s_last_delta;
    s_snap.dir = s_dir;
    s_snap.pressed = pressed;
    if (pressed && !s_sw_prev_pressed) {
        s_sw_press_latch = true; /* 粘性锁存：不漏掉两次 read_cb 之间的短按 */
    }
    s_sw_prev_pressed = pressed;
    if (delta > 0) {
        s_snap.cw_ok = true;
    }
    if (delta < 0) {
        s_snap.ccw_ok = true;
    }
    if (evt != EC11_EVT_NONE) {
        s_snap.last_event = evt;
        s_snap.event_seq = ++s_event_seq;
        s_snap.sw_ok = true;
        s_event_at_us = now;
    }
    s_snap.event_fresh =
        (s_event_seq != 0U) && (now - s_event_at_us < PROBE_EVENT_HOLD_US);
    const int done = (s_snap.cw_ok ? 1 : 0) + (s_snap.ccw_ok ? 1 : 0) +
                     (s_snap.sw_ok ? 1 : 0);
    s_snap.state = !s_snap.driver_ready
                       ? EC11_TEST_NO_DRIVER
                       : (done >= 3 ? EC11_TEST_PASS
                                    : (done > 0 ? EC11_TEST_RUNNING
                                                : EC11_TEST_WAIT));
    portEXIT_CRITICAL(&s_mux);

    /* 对外：事件队列 + 串口日志（临界区外调用 FreeRTOS API） */
    if (evt != EC11_EVT_NONE) {
        publish_event(evt);
        ESP_LOGI(TAG, "SW 事件：%s", evt_name(evt));
    }
    if (delta != 0) {
        ESP_LOGI(TAG, "旋转计数 = %d（%+d，%s）", count, delta,
                 (delta > 0) ? "CW" : "CCW");
    }
}

static void probe_heartbeat(uint32_t beat) {
    if (beat % 1000U != 0U) {
        return;
    }
    uint32_t take_calls, steps_consumed;
    portENTER_CRITICAL(&s_mux);
    take_calls = s_take_calls;
    steps_consumed = s_steps_consumed;
    portEXIT_CRITICAL(&s_mux);
    ec11_event_stats_t es;
    ec11_probe_get_event_stats(&es);
    const uint32_t evt_age_ms = es.last_event_us
        ? (uint32_t)((esp_timer_get_time() - es.last_event_us) / 1000)
        : 0u;
    ESP_LOGI(TAG,
             "任务栈高水位 = %u B | 输入服务：read_cb 取步数 %u 次 / 累计消费 %u 步 / 路由 %s",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)),
             (unsigned)take_calls, (unsigned)steps_consumed,
             (ec11_probe_get_route() == EC11_ROUTE_LVGL) ? "LVGL" : "LEGACY");
    ESP_LOGI(TAG,
             "事件队列：pub=%u drop=%u qmax=%u qnow=%u last=%ums | 大步丢弃=%u(max=%u)",
             (unsigned)es.publish_count, (unsigned)es.drop_count,
             (unsigned)es.queue_max_depth, (unsigned)es.queue_depth,
             (unsigned)evt_age_ms, (unsigned)es.step_drop_large_count,
             (unsigned)es.step_drop_large_abs_max);
}

static void probe_task(void *arg) {
    (void)arg;
    uint32_t beats = 0;
    for (;;) {
        const int64_t now = esp_timer_get_time();

        bool do_reset = false;
        portENTER_CRITICAL(&s_mux);
        do_reset = s_reset_req;
        s_reset_req = false;
        portEXIT_CRITICAL(&s_mux);
        if (do_reset) {
            handle_reset_request(now);
        }

        probe_tick(now);
        probe_heartbeat(++beats);
        vTaskDelay(pdMS_TO_TICKS(PROBE_POLL_MS));
    }
}

void ec11_probe_get_snapshot(ec11_snapshot_t *out) {
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = s_snap;
    portEXIT_CRITICAL(&s_mux);
}

bool ec11_probe_poll_event(ec11_event_t *out_evt) {
    if (s_evt_q == NULL || out_evt == NULL) {
        return false;
    }
    const BaseType_t got = xQueueReceive(s_evt_q, out_evt, 0);
    if (got == pdTRUE) {
        portENTER_CRITICAL(&s_mux);
        if (s_evt_qdepth > 0) {
            s_evt_qdepth--;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    return got == pdTRUE;
}

void ec11_probe_get_event_stats(ec11_event_stats_t *out) {
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = (ec11_event_stats_t){
        .publish_count = s_evt_pub,
        .drop_count = s_evt_drop,
        .queue_depth = s_evt_qdepth,
        .queue_max_depth = s_evt_qmax,
        .last_event_us = s_last_evt_us,
        .step_drop_large_count = s_step_drop_large,
        .step_drop_large_abs_max = s_step_drop_large_max,
    };
    portEXIT_CRITICAL(&s_mux);
}

void ec11_probe_reset(void) {
    if (s_enc == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    s_reset_req = true;
    portEXIT_CRITICAL(&s_mux);
}

int16_t ec11_probe_take_steps(void) {
    int16_t out;
    portENTER_CRITICAL(&s_mux);
    out = (int16_t)s_step_accum; /* 已被夹在 int16 范围内 */
    s_step_accum = 0;
    s_take_calls++;
    s_steps_consumed += (uint32_t)(out < 0 ? -out : out);
    portEXIT_CRITICAL(&s_mux);
    return out;
}

bool ec11_probe_take_sw_press(void) {
    /* 消费式：按住 ⇒ 每帧回报 PRESSED（LVGL 自己判长按）；已松开但有锁存
       ⇒ 补最后一帧 PRESSED，下一帧回到 RELEASED ⇒ LVGL 收到 CLICKED。 */
    bool pressed;
    portENTER_CRITICAL(&s_mux);
    pressed = s_snap.pressed || s_sw_press_latch;
    s_sw_press_latch = false;
    portEXIT_CRITICAL(&s_mux);
    return pressed;
}

bool ec11_probe_is_ready(void) {
    bool ready;
    portENTER_CRITICAL(&s_mux);
    ready = s_snap.driver_ready;
    portEXIT_CRITICAL(&s_mux);
    return ready;
}

void ec11_probe_set_route(ec11_route_t route) {
    const ec11_route_t next =
        (route == EC11_ROUTE_LVGL) ? EC11_ROUTE_LVGL : EC11_ROUTE_LEGACY;
    bool changed;
    portENTER_CRITICAL(&s_mux);
    changed = (s_route != next);
    s_route = next;
    if (changed) {
        /* 路由切换是语义边界：丢弃切换前未消费的步数与按键锁存 */
        s_step_accum = 0;
        s_sw_press_latch = false;
    }
    portEXIT_CRITICAL(&s_mux);

    if (changed) {
        /* 队列 API 必须在临界区外调用；排空旧 SW 事件避免切回 LEGACY 误切屏 */
        ec11_event_t discard;
        while (ec11_probe_poll_event(&discard)) {
        }
    }
}

ec11_route_t ec11_probe_get_route(void) {
    ec11_route_t route;
    portENTER_CRITICAL(&s_mux);
    route = s_route;
    portEXIT_CRITICAL(&s_mux);
    return route;
}

void ec11_probe_start(void) {
    s_evt_q = xQueueCreate(PROBE_EVT_QUEUE_LEN, sizeof(ec11_event_t));
    if (s_evt_q == NULL) {
        ESP_LOGE(TAG, "事件队列创建失败：EC11 输入不可用，不影响其它模块");
        s_snap.state = EC11_TEST_NO_DRIVER;
        return;
    }

    ec11_config_t cfg =
        EC11_DEFAULT_CONFIG_SW(EC11_PIN_A, EC11_PIN_B, EC11_PIN_SW);
    cfg.debounce_ms = PROBE_DEBOUNCE_MS;
    cfg.long_press_ms = PROBE_LONG_MS;
    cfg.glitch_ns = PROBE_GLITCH_NS;
    cfg.invert_direction = true; /* 实物顺时针 ⇒ CW */
    cfg.sw_active_low = true;    /* SW 低有效（内部上拉，空闲高） */
    cfg.internal_pullup = true;

    const esp_err_t err = ec11_create(&cfg, &s_enc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ec11_create 失败(%s)：EC11 输入不可用，不影响其它模块",
                 esp_err_to_name(err));
        s_enc = NULL;
        s_snap.driver_ready = false;
        s_snap.state = EC11_TEST_NO_DRIVER;
        return;
    }

    s_snap.driver_ready = true;
    s_snap.state = EC11_TEST_WAIT;
    s_step_accum = 0;
    s_route = EC11_ROUTE_LEGACY;
    s_sw_press_latch = false;
    s_sw_prev_pressed = false;
    s_prev_count = 0;
    s_last_delta = 0;
    s_dir = EC11_DIR_IDLE;
    s_last_change_us = esp_timer_get_time();
    s_sw_prev_level = gpio_get_level((gpio_num_t)EC11_PIN_SW);
    s_rot_guard_until_us = 0;

    if (xTaskCreateStaticPinnedToCore(probe_task, "ec11_probe", PROBE_TASK_STACK,
                                      NULL, PROBE_TASK_PRIO, s_probe_stack,
                                      &s_probe_tcb, PROBE_TASK_CORE) == NULL) {
        ESP_LOGE(TAG, "ec11_probe 静态任务创建失败：回收 EC11 实例");
        ec11_destroy(s_enc);
        s_enc = NULL;
        s_snap.driver_ready = false;
        s_snap.state = EC11_TEST_NO_DRIVER;
        return;
    }

    ESP_LOGI(TAG,
             "EC11 常驻输入服务就绪：A=GPIO5(S1) B=GPIO15(S2) SW=GPIO6(KEY)，"
             "采样 %d ms / 消抖 %d ms / 长按 %d ms / 路由 LEGACY / 静态栈 %u B / core%d prio%d",
             PROBE_POLL_MS, PROBE_DEBOUNCE_MS, PROBE_LONG_MS,
             (unsigned)(PROBE_TASK_STACK * sizeof(StackType_t)),
             (int)PROBE_TASK_CORE, (int)PROBE_TASK_PRIO);
}

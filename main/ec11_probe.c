#include "ec11_probe.h"

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "ec11.h"
#include "goose_ec11_bridge.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

/*
 * EC11 常驻输入服务（主版本树，A=GPIO5 / B=GPIO15 / SW=GPIO6）
 *
 * 2026-11-13：从 APP_EC11_TEST 门控中解放，默认构建也常驻。
 *   APP_EC11_TEST 现在只控制「③ 测试屏 + 其切屏入口」，不再控制采集层。
 *   消费者：ec11_indev.c 的 LVGL read_cb（旋转步数 / SW 电平）、
 *           sensor_display_task（SW 语义事件队列）、gui_ec11.c（诊断快照）。
 *
 * 🔴 CONFIG_FREERTOS_HZ=100 ⇒ 1 tick = 10 ms。
 *    绝不能写 vTaskDelay(pdMS_TO_TICKS(5))：会被算成 0 tick，变成忙循环吃满 CPU。
 *    采样周期取 10 ms，消抖 30 ms（连续 3 拍稳定才认）。
 *
 * 🔴 并发约定：ec11_poll / clear 只在本任务里调用；
 *    get_snapshot / take_steps / poll_event / reset 由其它任务调用，
 *    共享状态一律走 s_mux 临界区，队列负责跨任务传事件。
 *    s_mux 临界区内只做标量赋值（<1 us），不调用任何外部函数。
 *
 * 🔴 硬件安全（禁令第 0 条）：ec11_create() 只把 A/B/SW 配成
 *    INPUT + 内部上拉 + 关中断，不产生任何输出驱动、不灌电流。
 */

static const char *TAG = "EC11";

#define PROBE_TASK_STACK     4096
#define PROBE_TASK_PRIO      3
#define PROBE_POLL_MS        10
#define PROBE_DEBOUNCE_MS    30
#define PROBE_LONG_MS        1000
#define PROBE_GLITCH_NS      1000
#define PROBE_IDLE_US        (600 * 1000)  /* 无变化 600 ms 后方向回落 IDLE */
#define PROBE_EVENT_HOLD_US  (1500 * 1000) /* 事件名在屏上保留 1.5 s */
#define PROBE_EVT_QUEUE_LEN  16
/* SW 电平变化前后抑制「虚假旋转计数」的窗口（见 probe_task 抑制逻辑）。
   实测按一下 SW 会耦合出一个负向脉冲、被判成 CCW；150 ms 足够覆盖
   触点抖动/机械扰动，又远短于真人两次拧动间隔，不影响正常旋转。 */
#define PROBE_ROT_GUARD_US   (150 * 1000)

/* 单拍允许累加的最大 |delta|：真人 10 ms 内最多拧动几步（四倍频），
   PCNT 计数在 ±1000 越限硬件清零会产生接近 2000 的假 delta，
   这类异常一律丢弃，绝不灌给 LVGL（否则菜单会瞬间跳几百格）。 */
#define PROBE_MAX_STEP_DELTA 8

/* ── 接线（2026-11-12 用户实测确认，以此为准）──
       KEY(按键 SW) = GPIO6
       S1(编码器 A) = GPIO5
       S2(编码器 B) = GPIO15
   即 A=GPIO5 / B=GPIO15 / SW=GPIO6。
   ⚠️ 用户中途把 S1/S2 两相反接的 GPIO 对调（S1:GPIO15→GPIO5、S2:GPIO5→GPIO15），
      逻辑上仍是 S1=A、S2=B（与 21:29 确认通过的逻辑关系一致），方向无需翻转。
      GPIO4 外接按键模块不受影响。 */
#define EC11_PIN_A  GPIO_NUM_5   /* S1 */
#define EC11_PIN_B  GPIO_NUM_15  /* S2 */
#define EC11_PIN_SW GPIO_NUM_6   /* KEY */

static ec11_handle_t s_enc;
static QueueHandle_t s_evt_q;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ec11_snapshot_t s_snap;
static volatile bool s_reset_req;

/* ── 常驻输入服务共享状态（全部由 s_mux 保护）──
   s_step_accum：10 ms 采集拍之间累计的旋转步数，由 LVGL read_cb 一次取走清零。
                 饱和到 int32 后再截到 int16，避免溢出 UB（int16_t signed 溢出是 UB）。
   s_route     ：SW 语义事件的消费方；默认 LEGACY（现有切屏行为不变）。 */
static int32_t s_step_accum;
static ec11_route_t s_route = EC11_ROUTE_LEGACY;
/* 诊断：take_steps 只在 LVGL read_cb 里被调用 ⇒ 调用次数 == read_cb 心跳数，
   累计步数证明旋转通道确实在消费。10 s 随栈高水位一起打印。 */
static uint32_t s_take_calls;
static uint32_t s_steps_consumed;
/* SW 按下的粘性锁存：poll 任务 10 ms 能看到、LVGL read_cb ~33 ms 才来一次，
   纯读电平会漏掉 30~60 ms 的短按。上升沿置位，由 take 消费掉。
   LVGL 需要 PRESSED→RELEASED 一对才产生 CLICKED，故锁存只补一帧。 */
static bool s_sw_press_latch;

/* 以下状态只由 poll 任务读写，无需进临界区 */
static int s_prev_count;
static int s_last_delta;
static ec11_dir_t s_dir = EC11_DIR_IDLE;
static int64_t s_last_change_us;
static int64_t s_event_at_us;
static uint32_t s_event_seq;
static int s_sw_prev_level = 1;       /* SW 线上一次原始电平（低有效 ⇒ 1=未按） */
static bool s_sw_prev_pressed;        /* 消抖后按住状态的上一拍（检测上升沿） */
static int64_t s_rot_guard_until_us;  /* 旋转抑制窗口截止时刻（us） */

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
    if (s_evt_q != NULL) {
        xQueueSend(s_evt_q, &e, 0); /* 队列满则丢弃，不阻塞采集任务 */
    }
}

static void probe_task(void *arg) {
    (void)arg;
    uint32_t beats = 0;

    for (;;) {
        const int64_t now = esp_timer_get_time();

        /* ── 复位请求在 poll 任务里兑现：保证 clear 与 poll/get_count 串行，
           否则主循环直接 clear 会让本任务算出一次虚假的大 delta。 ── */
        bool do_reset = false;
        portENTER_CRITICAL(&s_mux);
        do_reset = s_reset_req;
        s_reset_req = false;
        portEXIT_CRITICAL(&s_mux);

        if (do_reset) {
            const esp_err_t rerr = ec11_clear(s_enc);
            if (rerr == ESP_OK) {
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
                s_step_accum = 0;      /* 复位时丢弃未消费步数，避免复位后菜单跳格 */
                s_sw_press_latch = false;
                portEXIT_CRITICAL(&s_mux);
                ESP_LOGI(TAG, "测试复位：计数 / 方向 / 检查项已清零");
            } else {
                ESP_LOGE(TAG, "复位计数失败：%s", esp_err_to_name(rerr));
            }
        }

        /* ── 采集：SW 语义事件 + PCNT 计数 + 消抖后按住状态 ── */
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
        ec11_get_button(s_enc, &pressed);

        /* ── 按键期间抑制「虚假旋转计数」─────────────────────────────
           实测：按下 / 松开 EC11 自带 SW 的瞬间，A/B 线上会耦合出一个
           虚假计数脉冲；delta<0 被判成 CCW，表现为「按一下就显示 CCW」。
           机制：SW 与编码器同属一个机械件，触点动作扰动了 A/B 电平。
           对策：SW 原始电平一变化就开一个 GUARD 窗口，窗口内的旋转增量
           一律吞掉（不改方向、不点 CW/CCW 检查项），并把 s_prev_count
           同步到当前值把脉冲吸收掉。窗口 150 ms：覆盖触点抖动，又远短于
           真人两次拧动间隔，不会吞掉正常旋转。 ── */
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

        /* ── 一次性发布快照（临界区内只做赋值，不调驱动、不调 LVGL）── */
        /* 诊断用：固定读物理 GPIO5/6/15 三个脚的实时电平（与角色分配无关） */
        const int lv5  = gpio_get_level(GPIO_NUM_5);
        const int lv6  = gpio_get_level(GPIO_NUM_6);
        const int lv15 = gpio_get_level(GPIO_NUM_15);

        /* Goose 旁路解码：只入队，不在这里跑状态机（Goose 要求调用线程先
           attach，采样任务的栈撑不住）。🔴 必须在临界区之外调 —— 里面会
           xQueueSend，塞进 portENTER_CRITICAL 会拉长关中断时间。 */
        goose_ec11_feed(lv5, lv15);

        portENTER_CRITICAL(&s_mux);
        /* 【常驻输入服务】把本拍有效旋转增量累加进待消费池。
           🔴 10 ms 采样 vs LVGL ~33 ms 读取 ⇒ 累加而非覆盖，否则丢步。
           🔴 |delta|>8 视为 PCNT 越限清零/毛刺，丢弃。
           🔴 用 int32 累加并夹到 INT16 范围，避免 int16 有符号溢出 UB。 */
        if (delta != 0) {
            if (delta >= -PROBE_MAX_STEP_DELTA && delta <= PROBE_MAX_STEP_DELTA) {
                const int32_t next = s_step_accum + (int32_t)delta;
                if (next > INT16_MAX) {
                    s_step_accum = INT16_MAX;
                } else if (next < INT16_MIN) {
                    s_step_accum = INT16_MIN;
                } else {
                    s_step_accum = next;
                }
            }
        }
        s_snap.raw_g5  = (uint8_t)lv5;    /* 物理 GPIO5 电平 */
        s_snap.raw_g6  = (uint8_t)lv6;    /* 物理 GPIO6 电平 */
        s_snap.raw_g15 = (uint8_t)lv15;   /* 物理 GPIO15 电平 */
        s_snap.count = count;
        s_snap.delta = s_last_delta;
        s_snap.dir = s_dir;
        s_snap.pressed = pressed;
        /* 粘性锁存：只要 poll 任务看到一次「未按→按下」上升沿就置位，
           即使按键在两次 LVGL read 之间完成，也不会丢。 */
        if (pressed && !s_sw_prev_pressed) {
            s_sw_press_latch = true;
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

        /* ── 对外：事件队列 + 串口日志 ── */
        if (evt != EC11_EVT_NONE) {
            publish_event(evt);
            ESP_LOGI(TAG, "SW 事件：%s", evt_name(evt));
        }
        if (delta != 0) {
            ESP_LOGI(TAG, "旋转计数 = %d（%+d，%s）", count, delta,
                     (delta > 0) ? "CW" : "CCW");
        }
        if (++beats % 1000U == 0U) {
            /* 10 s 心跳：take_calls 只在 LVGL read_cb（外加 init 里的一次清空）
               被调用，稳定增长即证明「常驻输入服务 → LVGL」这条链路活着；
               steps_consumed 只在真人拧动旋钮时增长，供联调核对。 */
            uint32_t take_calls, steps_consumed;
            portENTER_CRITICAL(&s_mux);
            take_calls = s_take_calls;
            steps_consumed = s_steps_consumed;
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGI(TAG,
                     "任务栈高水位 = %u B | 输入服务：read_cb 取步数 %u 次 / "
                     "累计消费 %u 步 / 路由 %s",
                     (unsigned)(uxTaskGetStackHighWaterMark(NULL) *
                                sizeof(StackType_t)),
                     (unsigned)take_calls, (unsigned)steps_consumed,
                     (ec11_probe_get_route() == EC11_ROUTE_LVGL) ? "LVGL"
                                                                 : "LEGACY");
        }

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

    /* Goose 旁路值单独取：它有独立的临界区，不与本文件的 s_mux 嵌套，
       避免两把锁的持有顺序问题。 */
    goose_ec11_read(&out->goose_pos, &out->goose_detents, &out->goose_ready);
}

bool ec11_probe_poll_event(ec11_event_t *out_evt) {
    if (s_evt_q == NULL || out_evt == NULL) {
        return false;
    }
    return xQueueReceive(s_evt_q, out_evt, 0) == pdTRUE;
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
    out = (int16_t)s_step_accum; /* s_step_accum 已被夹在 int16 范围内 */
    s_step_accum = 0;
    s_take_calls++;
    s_steps_consumed += (uint32_t)(out < 0 ? -out : out);
    portEXIT_CRITICAL(&s_mux);
    return out;
}

bool ec11_probe_take_sw_press(void) {
    /* 消费式：返回「本帧应回报 PRESSED」并清锁存。
       当前仍按住 ⇒ 每帧都回报 PRESSED（LVGL 自己判长按）；
       已松开但锁存还在 ⇒ 补最后一帧 PRESSED，下一帧自然回到 RELEASED，
       LVGL 由此拿到 PRESSED→RELEASED 一对，产生 LV_EVENT_CLICKED。 */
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
        /* 路由切换是语义边界：丢弃切换前未消费的步数与按键锁存，
           避免菜单页退出后第一帧突然跳格或误触发一次确认。 */
        s_step_accum = 0;
        s_sw_press_latch = false;
    }
    portEXIT_CRITICAL(&s_mux);

    if (changed) {
        /* 🔴 队列 API 必须在临界区外调用（xQueueReceive 内部会进自己的
           临界区，嵌套 portENTER_CRITICAL 有死锁/未定义行为风险）。
           排空菜单期间堆积的旧 SW 事件 ⇒ 切回 LEGACY 不会莫名切屏。 */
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
        ESP_LOGE(TAG, "事件队列创建失败：EC11 测试不可用，不影响其它模块");
        s_snap.state = EC11_TEST_NO_DRIVER;
        return;
    }

    ec11_config_t cfg =
        EC11_DEFAULT_CONFIG_SW(EC11_PIN_A, EC11_PIN_B, EC11_PIN_SW);
    cfg.debounce_ms = PROBE_DEBOUNCE_MS; /* > 采样周期，避免 HZ=100 下抖动误判 */
    cfg.long_press_ms = PROBE_LONG_MS;
    cfg.glitch_ns = PROBE_GLITCH_NS;
    /* 方向开关（2026-11-12 21:56 用户实测确认）：
       实物顺时针屏上显示 CCW、逆时针显示 CW ⇒ 软件方向需反转。
       设 true 后，驱动交换 PCNT 两个通道的增减动作表（ec11.c:124-138），
       使「实物顺时针 ⇒ CW、逆时针 ⇒ CCW」，无需改接线、也无需改 UI。
       🔴 接线不变（KEY=GPIO6 / S1=A=GPIO5 / S2=B=GPIO15）。 */
    cfg.invert_direction = true;

    /* SW 有效电平：低有效（active-low）。
       判定依据（2026-11-12 实测）：烧成高有效+下拉后，上电即误报 PRESS，
       证明 SW 引脚空闲为高 ⇒ 模块内部已上拉到 3.3V，按下才把 SW 拉到 GND 变低。
       故恢复低有效，由 ec11.c 给 SW 配内部上拉（空闲高、按下变低）。 */
    cfg.sw_active_low   = true;
    cfg.internal_pullup = true;

    const esp_err_t err = ec11_create(&cfg, &s_enc);
    if (err != ESP_OK) {
        /* 外设失败降级：不杀任务、不 abort，主流程照常走完（本项目一致做法） */
        ESP_LOGE(TAG, "ec11_create 失败(%s)：EC11 测试不可用，不影响其它模块",
                 esp_err_to_name(err));
        s_enc = NULL;
        s_snap.driver_ready = false;
        s_snap.state = EC11_TEST_NO_DRIVER;
        return;
    }

    s_snap.driver_ready = true;
    s_snap.state = EC11_TEST_WAIT;
    /* 常驻服务初值：步数池清空、路由回 LEGACY（与改造前交互一致）。
       ⚠️ APP_EC11_TEST=0 时语义事件队列无消费者，满 16 条后新事件被丢弃
       （xQueueSend 超时 0，绝不阻塞采集任务）；菜单页改用 read_cb 的
       SW 电平 + LV_KEY_ENTER，不依赖该队列。 */
    s_step_accum = 0;
    s_route = EC11_ROUTE_LEGACY;
    s_sw_press_latch = false;
    s_sw_prev_pressed = false;
    s_prev_count = 0;
    s_last_delta = 0;
    s_dir = EC11_DIR_IDLE;
    s_last_change_us = esp_timer_get_time();
    /* 抑制窗口状态初始化：用当前真实 SW 电平作基线，避免首拍误触发抑制 */
    s_sw_prev_level = gpio_get_level((gpio_num_t)EC11_PIN_SW);
    s_rot_guard_until_us = 0;

    const BaseType_t ok =
        xTaskCreate(probe_task, "ec11_probe", PROBE_TASK_STACK, NULL,
                    PROBE_TASK_PRIO, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "ec11_probe 任务创建失败：回收 EC11 实例");
        ec11_destroy(s_enc);
        s_enc = NULL;
        s_snap.driver_ready = false;
        s_snap.state = EC11_TEST_NO_DRIVER;
        return;
    }

    ESP_LOGI(TAG,
             "EC11 常驻输入服务就绪：A=GPIO5(S1) B=GPIO15(S2) SW=GPIO6(KEY)，"
             "采样 %d ms / 消抖 %d ms / 长按 %d ms / 路由 LEGACY",
             PROBE_POLL_MS, PROBE_DEBOUNCE_MS, PROBE_LONG_MS);
}

/**
 * @file button_ctl.c
 * @brief 外接按键模块封装实现（设计说明见 button_ctl.h）。
 *
 * 结构：
 *   §1 内部状态
 *   §2 事件映射与转发
 *   §3 对外 API
 */
#include "button_ctl.h"

#include <string.h>

#include "button_gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "iot_button.h"

static const char *TAG = "BUTTON";

/* ══════════════════════════════════════════════════════════════════════════
   §1 内部状态
   ══════════════════════════════════════════════════════════════════════════ */

static button_handle_t s_handle = NULL;
static bool s_inited = false;

/** 已订阅的 iot_button 事件表（顺序与 button_ctl_event_t 无关，逐项映射）。 */
static const button_event_t k_subscribed[] = {
    BUTTON_SINGLE_CLICK,     BUTTON_DOUBLE_CLICK,    BUTTON_PRESS_DOWN,
    BUTTON_PRESS_UP,         BUTTON_PRESS_END,      BUTTON_LONG_PRESS_START,
    BUTTON_LONG_PRESS_HOLD,  BUTTON_LONG_PRESS_UP,
};

/**
 * 事件转发队列（回调 → 主循环）。**只承载"边沿事件"**。
 *
 * ⚠️ 队列长度只需很小：一次按压最多产生
 *     按下 / 长按开始 / 长按抬起 / 抬起 / 按压结束 / 单击 这么几条**边沿**事件，
 *    人手再快也就每秒几次。取 16 是"乱按也不丢"的余量，
 *    RAM 开销 = 16 × sizeof(enum) = 64 B。
 *
 * 🔴 **高频的"状态型"事件（LONG_PRESS_HOLD）不进这个队列**，走下面的
 *    s_hold_pulses 计数合并 —— 这是踩过坑后定死的纪律，理由见该变量注释。
 *    把 50 Hz 的状态按"一条消息"塞进深度 16 的队列，必然定时溢出。
 *
 * 设计取舍：回调里投队列（非阻塞）+ 置标志，主循环来取。
 *   也可以只用 volatile 标志（不建队列），但那样会**丢事件**：
 *   连按两下只留最后一次。队列能保序、能计次，排查时更可信。
 */
#define BUTTON_CTL_QUEUE_LEN 16
static QueueHandle_t s_evt_queue = NULL;

/**
 * 「长按保持」（LONG_PRESS_HOLD）的**状态计数**（不是消息计数）。
 *
 * 🔴 为什么单独拎出来 —— 本项目实测踩过的坑，改动前务必读完：
 *
 *   iot_button 的 LONG_PRESS_HOLD **不是边沿事件，而是周期性状态刷新**。
 *   在驱动内部（iot_button.c 的 PRESS_LONG_PRESS_UP_CHECK 分支）：
 *       SERIAL_TICKS = CONFIG_BUTTON_LONG_PRESS_HOLD_SERIAL_TIME_MS
 *                      / CONFIG_BUTTON_PERIOD_TIME_MS   = 20 / 5 = 4 拍
 *   而定时器按 5 ms 周期跑（esp_timer_start_periodic(TICKS_INTERVAL*1000)），
 *   条件是 `ticks >= (hold_cnt+1)*SERIAL_TICKS + long_press_ticks`
 *   ⇒ **按住期间每 20 ms 触发一次 = 50 Hz**。
 *
 *   把它按"一次事件一条消息"投进深度 16 的队列，而调用方（主循环
 *   period = 50 ms，每拍只取一条 = 20 Hz）消费不过来，于是：
 *      净积压 = 50 - 20 = 30 条/s ⇒ 16 / 30 ≈ **0.53 s 后队列必满**。
 *   实测：`长按开始` 后 490 ms 出现第一条"事件队列满"告警，与推算吻合。
 *
 *   更坏的是**二阶伤害**：队列被过期的 HOLD 占满后，松手瞬间驱动发出的
 *   `LONG_PRESS_UP` / `PRESS_UP` / `PRESS_END` 三条边沿事件
 *   全部 `xQueueSend(...,0)` 失败被丢（进而在队列排空前，人手的单击也会被丢）。
 *   即：**一个没人要的状态事件，把真正有信息量的收尾事件挤掉了。**
 *
 *   正确做法：**周期性状态用「最新值 + 计数」表达，不用消息表达。**
 *   这里只累加脉冲数，poll 时把它**合并**成一条 LONG_HOLD 返回 ——
 *   调用方仍能感知"还在保持"，但投递频率被压到 poll 频率，队列永不因它溢出。
 */
static volatile uint32_t s_hold_pulses = 0; /**< 驱动侧累计的 HOLD 脉冲数 */
static uint32_t s_hold_taken = 0;           /**< 已合并投递给调用方的脉冲数 */

/**
 * 队列满告警的**节流**状态。
 *
 * 原实现是"每丢一条打一行 W"。在有 50 Hz 事件源时，这不再是诊断而是
 * **二次伤害**：50 行/s 的日志本身就要占用串口与日志锁，
 * 反过来拖慢触发它的 iot_button 定时器回调。
 * ⇒ 改成"每个溢出回合只报一次（带累计数），恢复时补报一条收尾"。
 */
static uint32_t s_drop_total = 0;  /**< 累计丢弃条数（跨回合） */
static bool s_drop_active = false; /**< 当前是否已进入"队列满"回合 */

/** 初始化时传入的用户回调（可为 NULL = 不走回调，只用 poll）。 */
static button_ctl_cb_t s_user_cb = NULL;
static void *s_user_data = NULL;

/* ══════════════════════════════════════════════════════════════════════════
   §2 事件映射与转发
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 把 iot_button 的 button_event_t 映射成本模块的语义化事件。
 *
 * 返回 BUTTON_CTL_EVT_NONE 表示"这个事件本模块不表达"——
 * 调用方（forward_cb）据此跳过，不会误报。
 */
static button_ctl_event_t map_event(button_event_t e) {
    switch (e) {
    case BUTTON_SINGLE_CLICK:    return BUTTON_CTL_EVT_CLICK;
    case BUTTON_DOUBLE_CLICK:    return BUTTON_CTL_EVT_DOUBLE_CLICK;
    case BUTTON_PRESS_DOWN:      return BUTTON_CTL_EVT_PRESS_DOWN;
    case BUTTON_PRESS_UP:        return BUTTON_CTL_EVT_PRESS_UP;
    case BUTTON_PRESS_END:       return BUTTON_CTL_EVT_PRESS_END;
    case BUTTON_LONG_PRESS_START: return BUTTON_CTL_EVT_LONG_START;
    case BUTTON_LONG_PRESS_HOLD: return BUTTON_CTL_EVT_LONG_HOLD;
    case BUTTON_LONG_PRESS_UP:   return BUTTON_CTL_EVT_LONG_UP;
    default:                     return BUTTON_CTL_EVT_NONE;
    }
}

/**
 * @brief iot_button 的回调入口（**运行在 iot_button 内部任务上下文**）。
 *
 * ⚠️ 本函数必须是"快进快出"：
 *     · 边沿事件 = 投队列（xQueueSend 的超时给 0，绝不阻塞）；
 *     · 状态事件（LONG_HOLD）= 只 `s_hold_pulses++`，不进队列（见 §1）；
 *     · 绝不在这里调 LVGL / 做 I2C / vTaskDelay —— 理由见 button_ctl.h
 *       §线程模型。原实现里直接 ESP_LOGI 是安全的（日志很短），
 *       但已经贴到边界上了；改成队列转发后，连日志都搬到主循环去，
 *       彻底与内部任务解耦。
 *
 * user_data 传的是 (void*)(uintptr_t)button_event_t，与原实现一致。
 */
static void forward_cb(void *arg, void *user_data) {
    (void)arg;
    const button_event_t raw = (button_event_t)(uintptr_t)user_data;
    const button_ctl_event_t evt = map_event(raw);

    if (evt == BUTTON_CTL_EVT_NONE) {
        /* 不再用"未按下按钮"这种与触发条件对不上的文案（原实现的笔误）——
           走到这里说明收到了**未订阅/不映射**的事件类型，如实描述。 */
        ESP_LOGW(TAG, "收到未订阅的按键事件(raw=%d)，已忽略", (int)raw);
        return;
    }

    if (s_evt_queue != NULL) {
        if (evt == BUTTON_CTL_EVT_LONG_HOLD) {
            /* 周期性状态：**只累加计数，不进队列**（理由见 §1 的
               s_hold_pulses 注释）。这条分支刻意不判队列，所以长按期间
               队列水位完全不受影响，松手时的收尾事件不会再被挤掉。 */
            s_hold_pulses++;
        } else if (xQueueSend(s_evt_queue, &evt, 0) != pdTRUE) {
            /* 超时 0 = 不等待。队列满说明主循环长时间没来取（不该发生），
               此时宁可丢这一条也不要阻塞 iot_button 的内部任务。 */
            s_drop_total++;
            if (!s_drop_active) {
                s_drop_active = true;
                ESP_LOGW(TAG, "事件队列满，开始丢弃（累计 %u 条）",
                         (unsigned)s_drop_total);
            }
        } else if (s_drop_active) {
            s_drop_active = false;
            ESP_LOGW(TAG, "事件队列已恢复（累计丢弃 %u 条）",
                     (unsigned)s_drop_total);
        }
    }

    /* 用户回调（若注册）。同样要求快进快出 —— 头文件已写明约束。 */
    if (s_user_cb != NULL) {
        s_user_cb(evt, s_user_data);
    }
}

const char *button_ctl_event_name(button_ctl_event_t evt) {
    switch (evt) {
    case BUTTON_CTL_EVT_CLICK:        return "单击";
    case BUTTON_CTL_EVT_DOUBLE_CLICK: return "双击";
    case BUTTON_CTL_EVT_PRESS_DOWN:   return "按下";
    case BUTTON_CTL_EVT_PRESS_UP:     return "抬起";
    case BUTTON_CTL_EVT_PRESS_END:    return "按压结束";
    case BUTTON_CTL_EVT_LONG_START:   return "长按开始";
    case BUTTON_CTL_EVT_LONG_HOLD:    return "长按保持";
    case BUTTON_CTL_EVT_LONG_UP:      return "长按抬起";
    case BUTTON_CTL_EVT_NONE:
    default:                          return "无";
    }
}

/* ══════════════════════════════════════════════════════════════════════════
   §3 对外 API
   ══════════════════════════════════════════════════════════════════════════ */

esp_err_t button_ctl_init(const button_ctl_cfg_t *cfg, button_ctl_cb_t cb,
                          void *user_data) {
    /* 幂等：重复调用不重复建设备。注意这里**不重新注册回调** ——
       若调用方第二次传了不同的 cb，属于用法错误，明确提示而不是静默覆盖。 */
    if (s_inited) {
        ESP_LOGW(TAG, "已初始化过，忽略重复调用（回调不会被替换）");
        return ESP_OK;
    }

    /* ── 解析配置：NULL 或字段为 0 都落到本模块默认值 ──
       ⚠️ 阈值的 0 语义在这里被"消毒"：iot_button 把 0 当"用驱动默认"，
       而本模块把 0 当"用本模块默认(1000/300)"。这样调用方写
       `{.gpio_num = 4}` 也能得到实测调准的值，不会意外落到驱动默认。 */
    button_ctl_cfg_t c;
    memset(&c, 0, sizeof(c));
    if (cfg != NULL) {
        c = *cfg;
    }
    if (c.gpio_num == 0) {
        c.gpio_num = BUTTON_CTL_DEFAULT_GPIO;
    }
    if (c.long_press_ms == 0) {
        c.long_press_ms = BUTTON_CTL_LONG_PRESS_MS;
    }
    if (c.short_press_ms == 0) {
        c.short_press_ms = BUTTON_CTL_SHORT_PRESS_MS;
    }
    /* active_level / enable_power_save 是 bool，0 值本身合法（低电平有效
       / 不省电），所以沿用调用方给的 0；默认路径下 cfg==NULL 时
       memset 已置 0 = 低有效 + 不省电。外接 KEY 模块是**高有效**，调用方
       应显式给 active_level=true（本项目的 main.c 就是这么调的）。 */

    s_user_cb = cb;
    s_user_data = user_data;

    /* ── 清零状态/统计（回调尚未注册，此刻无并发写入）── */
    s_hold_pulses = 0;
    s_hold_taken = 0;
    s_drop_total = 0;
    s_drop_active = false;

    /* ── 建事件队列 ── */
    s_evt_queue = xQueueCreate(BUTTON_CTL_QUEUE_LEN, sizeof(button_ctl_event_t));
    if (s_evt_queue == NULL) {
        ESP_LOGE(TAG, "事件队列创建失败");
        return ESP_ERR_NO_MEM;
    }

    /* ── 建 GPIO 按键设备 ── */
    const button_config_t button_cfg = {
        /* ⚠️ 必须显式填：0 会被 iot_button 解读为"用驱动默认值"。
           1000 / 300 是实物开发板实测调准的，见 button_ctl.h 的注释。 */
        .long_press_time = c.long_press_ms,
        .short_press_time = c.short_press_ms,
    };

    const button_gpio_config_t gpio_cfg = {
        .gpio_num = c.gpio_num,
        .active_level = (uint8_t)(c.active_level ? 1u : 0u),
        .enable_power_save = c.enable_power_save,
        /* false = 保留内部上下拉。按键需要上/下拉才能确定空闲电平，
           置 true 会让空闲电平浮空 ⇒ 误触发。保持 false。 */
        .disable_pull = false,
    };

    const esp_err_t ret =
        iot_button_new_gpio_device(&button_cfg, &gpio_cfg, &s_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "按键设备创建失败(GPIO%d): %s", c.gpio_num,
                 esp_err_to_name(ret));
        /* 失败时释放队列，避免"半初始化"残留 —— 下次调用还能干净重来。
           注意队列句柄要置 NULL，否则 forward_cb 会对已删队列投递。 */
        vQueueDelete(s_evt_queue);
        s_evt_queue = NULL;
        s_handle = NULL;
        return ret;
    }

    /* ── 订阅事件并注册转发回调 ── */
    for (size_t i = 0; i < sizeof(k_subscribed) / sizeof(k_subscribed[0]); ++i) {
        const button_event_t raw = k_subscribed[i];
        const esp_err_t cr = iot_button_register_cb(
            s_handle, raw, NULL, forward_cb, (void *)(uintptr_t)raw);
        if (cr != ESP_OK) {
            /* 单个事件注册失败不算致命（其余事件仍可用），但必须报出来 ——
               否则会出现"单击好使、双击没反应"这类难查的半残状态。 */
            ESP_LOGW(TAG, "事件 %d 注册失败: %s", (int)raw, esp_err_to_name(cr));
        }
    }

    s_inited = true;
    ESP_LOGI(TAG,
             "按键就绪：GPIO%d(高有效) 长按 %u ms / 短按 %u ms，已订阅 %u 种事件",
             c.gpio_num, (unsigned)c.long_press_ms, (unsigned)c.short_press_ms,
             (unsigned)(sizeof(k_subscribed) / sizeof(k_subscribed[0])));
    return ESP_OK;
}

bool button_ctl_poll_event(button_ctl_event_t *out_evt) {
    if (out_evt == NULL) {
        return false;
    }
    *out_evt = BUTTON_CTL_EVT_NONE;

    if (s_evt_queue == NULL) {
        return false;
    }

    /* ① 队列优先：边沿事件信息量大，必须保序、不丢。
       （超时 0 = 非阻塞，专为主循环每拍调用设计，不允许拖慢整拍。） */
    if (xQueueReceive(s_evt_queue, out_evt, 0) == pdTRUE) {
        return true;
    }

    /* ② 队列空：把"长按保持"的状态脉冲**合并**成一条返回。
       无论期间累积了多少个 20 ms 脉冲，这里都只回一条 —— 语义是
       "到现在为止仍处于长按保持"，而不是"漏掉了 N 次"。
       ⚠️ 这点对调用方很重要：**不能用 LONG_HOLD 的条数当"按了几下"**，
          它只是"状态还在"的采样点，条数取决于你 poll 得多快。
       未取走的脉冲留在计数里（不丢），下次 poll 仍会看到。 */
    if (s_hold_taken != s_hold_pulses) {
        s_hold_taken = s_hold_pulses;
        *out_evt = BUTTON_CTL_EVT_LONG_HOLD;
        return true;
    }
    return false;
}

button_handle_t button_ctl_get_handle(void) { return s_handle; }

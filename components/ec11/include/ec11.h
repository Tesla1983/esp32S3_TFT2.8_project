#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/gpio.h"

/*
 * EC11 旋转编码器 + SW 按键驱动（ESP-IDF 6.1 / ESP32-S3）
 *
 * 来源：2026-11-12 复用 WorkBuddy 分享页《调整STM32离线样本演示机制》中
 *       已完成的 ec11.h / ec11.c 工作（该页虽以 STM32 离线样本为题，
 *       实际代码面向 ESP-IDF：PCNT + esp_timer + GPIO）。
 * 本树落地时按 ESP-IDF v6.1 官方文档核对：
 *   · PCNT 初始化顺序（filter/channel/action 必须在 enable 之前，
 *     enable 之后再 clear_count + start）——见官方 rotary_encoder 示例；
 *   · gpio_config_t 五字段 + SOC_GPIO_SUPPORT_PIN_HYS_FILTER 条件字段；
 *   · esp_timer_get_time() 返回 int64_t 微秒，task/ISR 均可调用。
 * 接口与状态机语义保持与原实现一致，未改动对外 API。
 *
 * 🔴 引脚占用（本树）：默认构建下 GPIO4 由 components/button_ctl 占用（外接按键）。
 *    EC11 接线 A=GPIO5(S1) / B=GPIO15(S2) / SW=GPIO6(KEY)（2026-11-12 用户实测
 *    确认），用 -DAPP_EC11_TEST=1 构建；该模式下 button_ctl 仍照常初始化，
 *    GPIO4 外接按钮与 EC11 互不冲突。详见 docs/ec11-屏幕测试与按键入口.md。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 由 ec11_poll() 上报；回调运行于调用者任务上下文，非 ISR */
typedef enum {
    EC11_EVT_NONE = 0,
    EC11_EVT_PRESS,         /* 消抖确认按下 */
    EC11_EVT_CLICK,         /* 未达长按阈值即松开 */
    EC11_EVT_LONG_PRESS,    /* 按住达到阈值，只上报一次 */
    EC11_EVT_LONG_RELEASE,  /* 长按后松开 */
} ec11_event_t;

typedef void (*ec11_event_cb_t)(ec11_event_t evt, void *user_ctx);

typedef struct {
    gpio_num_t gpio_a;
    gpio_num_t gpio_b;
    int gpio_sw;              /* SW 按键 GPIO；< 0 = 不启用 */
    int low_limit;            /* 必须 < 0 */
    int high_limit;           /* 必须 > 0 */
    uint32_t glitch_ns;       /* 旋转信号毛刺滤波，0 = 关闭 */
    uint32_t debounce_ms;     /* 按键消抖，默认 20 */
    uint32_t long_press_ms;   /* 长按阈值，默认 1000；0 = 禁用长按 */
    bool sw_active_low;       /* true：按下为低电平（SW 一端接 GND） */
    bool internal_pullup;     /* A/B/SW 统一启用内部上拉 */
    bool invert_direction;
    ec11_event_cb_t on_event; /* 可选，NULL = 只用 ec11_poll 出参 */
    void *user_ctx;
} ec11_config_t;

typedef struct ec11_s *ec11_handle_t;

#define EC11_MAKE_CONFIG(a, b, sw) ((ec11_config_t){ \
    .gpio_a = (a), .gpio_b = (b), .gpio_sw = (sw),   \
    .low_limit = -1000, .high_limit = 1000,           \
    .glitch_ns = 1000,                                \
    .debounce_ms = 20, .long_press_ms = 1000,         \
    .sw_active_low = true, .internal_pullup = true,   \
    .invert_direction = false,                        \
    .on_event = NULL, .user_ctx = NULL                \
})
#define EC11_DEFAULT_CONFIG(a, b)         EC11_MAKE_CONFIG(a, b, -1)
#define EC11_DEFAULT_CONFIG_SW(a, b, sw)  EC11_MAKE_CONFIG(a, b, sw)

esp_err_t ec11_create(const ec11_config_t *cfg, ec11_handle_t *out);
esp_err_t ec11_destroy(ec11_handle_t h);
esp_err_t ec11_get_count(ec11_handle_t h, int *count);
esp_err_t ec11_clear(ec11_handle_t h);
esp_err_t ec11_start(ec11_handle_t h);
esp_err_t ec11_stop(ec11_handle_t h);

/* 周期调用，间隔须 <= debounce_ms（本树 HZ=100 ⇒ 用 10ms tick）；
   事件经 *evt 与回调上报。
   poll/start/stop 约定同一任务串行；get_count/clear 可跨任务或 ISR。 */
esp_err_t ec11_poll(ec11_handle_t h, ec11_event_t *evt);
esp_err_t ec11_get_button(ec11_handle_t h, bool *pressed);  /* 消抖后按住状态 */

#ifdef __cplusplus
}
#endif

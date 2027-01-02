#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/gpio.h"

/*
 * EC11 旋转编码器（A/B 正交相 + SW 按键）驱动 —— ESP-IDF v6.1 / ESP32-S3
 *
 * 2027-01-02 重写：纯 ESP-IDF + C 实现，对外 API / 行为保持与原实现一致。
 *   · A/B 正交解码：PCNT 硬件四倍频（两通道 edge/level 动作表，与官方
 *     examples/peripherals/pcnt/rotary_encoder 一致）；
 *   · 毛刺滤波：pcnt_unit_set_glitch_filter()（须在 enable() 之前）；
 *   · SW 按键：轮询 + 消抖 + 长按状态机（不安装 GPIO ISR）；
 *   · 初始化顺序严格遵循 v6.1 驱动状态机：
 *       pcnt_new_unit → glitch filter → gpio_config → new_channel ×2 →
 *       set_edge_action / set_level_action → enable → clear_count → start
 *   · 失败回滚：任一步失败释放已创建资源并返回错误码。
 *
 * 🔴 引脚只配置为 INPUT（硬件安全红线）：A/B 与 SW 分开配置上下拉，
 *    A/B 固定输入 + 可选内部上拉；SW 低有效=>上拉、高有效=>下拉，
 *    绝不上下拉同开、绝不输出驱动。
 *
 * 本树接线（2026-11-12 用户实测确认）：A=GPIO5(S1) / B=GPIO15(S2) /
 * SW=GPIO6(KEY)，低有效 + 内部上拉；GPIO4 归 components/button_ctl。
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
    bool internal_pullup;     /* A/B/SW 统一启用内部上拉（SW 低有效时生效） */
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

/* 周期调用（间隔须 <= debounce_ms；本树 100 Hz tick 下取 10 ms）：
   事件经 *evt 与回调上报。poll/start/stop 约定同一任务串行；
   get_count/clear 可跨任务或 ISR（PCNT 驱动内部加锁）。 */
esp_err_t ec11_poll(ec11_handle_t h, ec11_event_t *evt);
esp_err_t ec11_get_button(ec11_handle_t h, bool *pressed);  /* 消抖后按住状态 */

#ifdef __cplusplus
}
#endif

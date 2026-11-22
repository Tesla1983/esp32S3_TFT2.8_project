#include "ec11.h"
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/pulse_cnt.h"

/*
 * EC11 旋转编码器 + SW 按键驱动实现（ESP-IDF v6.1）
 * 复用自 WorkBuddy 分享页《调整STM32离线样本演示机制》的 ec11.c，
 * 关键 API 与调用顺序已按本机 v6.1 头文件 + 官方
 * examples/peripherals/pcnt/rotary_encoder 逐项核对（见 ec11.h 文件头）。
 *
 * 设计约束（固件通 / 本项目红线）：
 *   · 运行期零动态分配 —— calloc 只在 ec11_create()（初始化阶段）一次；
 *   · 所有 IDF 调用检查返回值，失败回滚已创建的 PCNT 资源；
 *   · 不安装全局 GPIO ISR service，SW 用轮询消抖，无 ISR 内阻塞；
 *   · A/B/SW 三脚全部 INPUT，绝不配置为输出（硬件安全禁令第 0 条）；
 *     上下拉按极性分脚配置：A/B 固定上拉，SW 低有效上拉 / 高有效下拉。
 */

static const char *TAG = "ec11";

struct ec11_s {
    pcnt_unit_handle_t unit;
    pcnt_channel_handle_t ch_a;
    pcnt_channel_handle_t ch_b;
    bool enabled;
    bool started;

    /* SW 按键状态机（全部为实例状态，无全局可变量） */
    int gpio_sw;
    bool sw_enabled;
    bool active_low;
    int64_t debounce_us;
    int64_t long_us;
    ec11_event_cb_t cb;
    void *user_ctx;
    bool raw;            /* 最近一次采样的按下状态 */
    bool stable;         /* 消抖确认后的按下状态 */
    int64_t change_us;   /* raw 最近变化时刻 */
    int64_t press_us;    /* stable 变为按下的时刻 */
    bool long_fired;
};

static void keep_first(esp_err_t *slot, esp_err_t e) {
    if (*slot == ESP_OK && e != ESP_OK) *slot = e;
}

esp_err_t ec11_destroy(ec11_handle_t h) {
    if (!h) return ESP_ERR_INVALID_ARG;
    esp_err_t ret = ESP_OK;
    if (h->started) keep_first(&ret, pcnt_unit_stop(h->unit));
    if (h->enabled) keep_first(&ret, pcnt_unit_disable(h->unit));
    if (h->ch_a)    keep_first(&ret, pcnt_del_channel(h->ch_a));
    if (h->ch_b)    keep_first(&ret, pcnt_del_channel(h->ch_b));
    if (h->unit)    keep_first(&ret, pcnt_del_unit(h->unit));
    free(h);
    return ret;
}

esp_err_t ec11_create(const ec11_config_t *cfg, ec11_handle_t *out) {
    if (!cfg || !out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    /* 防 1ULL << gpio 的 UB：负数与 >=64 必须拦在构造 mask 之前 */
    if ((int)cfg->gpio_a < 0 || (int)cfg->gpio_b < 0 ||
        (int)cfg->gpio_a >= 64 || (int)cfg->gpio_b >= 64 ||
        cfg->gpio_sw >= 64 || cfg->gpio_a == cfg->gpio_b ||
        (cfg->gpio_sw >= 0 &&
         (cfg->gpio_sw == (int)cfg->gpio_a || cfg->gpio_sw == (int)cfg->gpio_b)) ||
        cfg->low_limit >= 0 || cfg->high_limit <= 0)
        return ESP_ERR_INVALID_ARG;

    struct ec11_s *h = calloc(1, sizeof(*h));   /* 仅 init 阶段分配一次 */
    if (!h) return ESP_ERR_NO_MEM;

    esp_err_t err;
    /* v6.1 的 pcnt_unit_config_t 新增 group_id / clk_src / intr_priority / flags；
       保持 0 即驱动默认（group 0、APB 时钟、低优先级中断、无累加器），
       与官方 rotary_encoder 示例完全一致。 */
    pcnt_unit_config_t ucfg = {
        .low_limit = cfg->low_limit,
        .high_limit = cfg->high_limit,
    };
    err = pcnt_new_unit(&ucfg, &h->unit);
    if (err != ESP_OK) goto fail;

    /* 滤波、GPIO、通道、动作配置都必须在 enable() 之前（v6.1 init 状态约束） */
    if (cfg->glitch_ns > 0) {
        pcnt_glitch_filter_config_t flt = { .max_glitch_ns = cfg->glitch_ns };
        err = pcnt_unit_set_glitch_filter(h->unit, &flt);
        if (err != ESP_OK) goto fail;
    }

    /* 官方明确：PCNT 驱动不会为 edge/level GPIO 配置上下拉，必须应用侧显式配置。
       A/B 两相与 SW 按键**分开**配置上下拉：
         · A/B 三相正交信号：固定输入 + 内部上拉（定义空闲电平）；
         · SW 按键：active-low ⇒ 上拉（空闲高，按下接 GND 变低）；
                    active-high ⇒ 下拉（空闲低，按下接 3.3V 变高）。
       二者互斥，绝不能上下拉同开（会与模块/分压冲突，导致电平不稳）。
       intr_type 显式关中断（SW 走轮询）。 */
    uint64_t ab_mask = (1ULL << cfg->gpio_a) | (1ULL << cfg->gpio_b);
    gpio_config_t io_ab = {
        .pin_bit_mask = ab_mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = cfg->internal_pullup ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&io_ab);
    if (err != ESP_OK) goto fail;

    if (cfg->gpio_sw >= 0) {
        const bool sw_pu = (cfg->sw_active_low && cfg->internal_pullup);
        const bool sw_pd = !cfg->sw_active_low; /* 高有效：靠下拉定义空闲低 */
        gpio_config_t io_sw = {
            .pin_bit_mask = (1ULL << (uint32_t)cfg->gpio_sw),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = sw_pu ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
            .pull_down_en = sw_pd ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        err = gpio_config(&io_sw);
        if (err != ESP_OK) goto fail;
    }

    h->gpio_sw = cfg->gpio_sw;
    h->sw_enabled = (cfg->gpio_sw >= 0);
    h->active_low = cfg->sw_active_low;
    h->debounce_us = (int64_t)cfg->debounce_ms * 1000;
    h->long_us = (int64_t)cfg->long_press_ms * 1000;
    h->cb = cfg->on_event;
    h->user_ctx = cfg->user_ctx;
    h->change_us = esp_timer_get_time();

    pcnt_chan_config_t ca = { .edge_gpio_num = cfg->gpio_a, .level_gpio_num = cfg->gpio_b };
    pcnt_chan_config_t cb = { .edge_gpio_num = cfg->gpio_b, .level_gpio_num = cfg->gpio_a };
    err = pcnt_new_channel(h->unit, &ca, &h->ch_a);
    if (err != ESP_OK) goto fail;
    err = pcnt_new_channel(h->unit, &cb, &h->ch_b);
    if (err != ESP_OK) goto fail;

    /* 官方 v6.1 rotary_encoder 四倍频正交解码表；inv 时整体交换增减方向 */
    const bool inv = cfg->invert_direction;
    err = pcnt_channel_set_edge_action(h->ch_a,
        inv ? PCNT_CHANNEL_EDGE_ACTION_INCREASE : PCNT_CHANNEL_EDGE_ACTION_DECREASE,
        inv ? PCNT_CHANNEL_EDGE_ACTION_DECREASE : PCNT_CHANNEL_EDGE_ACTION_INCREASE);
    if (err != ESP_OK) goto fail;
    err = pcnt_channel_set_level_action(h->ch_a,
        PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
    if (err != ESP_OK) goto fail;
    err = pcnt_channel_set_edge_action(h->ch_b,
        inv ? PCNT_CHANNEL_EDGE_ACTION_DECREASE : PCNT_CHANNEL_EDGE_ACTION_INCREASE,
        inv ? PCNT_CHANNEL_EDGE_ACTION_INCREASE : PCNT_CHANNEL_EDGE_ACTION_DECREASE);
    if (err != ESP_OK) goto fail;
    err = pcnt_channel_set_level_action(h->ch_b,
        PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
    if (err != ESP_OK) goto fail;

    err = pcnt_unit_enable(h->unit);      /* enable != start，两步缺一不可 */
    if (err != ESP_OK) goto fail;
    h->enabled = true;
    err = pcnt_unit_clear_count(h->unit);
    if (err != ESP_OK) goto fail;
    err = pcnt_unit_start(h->unit);
    if (err != ESP_OK) goto fail;
    h->started = true;

    *out = h;
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "init failed: %s", esp_err_to_name(err));
    ec11_destroy(h);
    return err;
}

esp_err_t ec11_get_count(ec11_handle_t h, int *count) {
    if (!h || !count) return ESP_ERR_INVALID_ARG;
    return pcnt_unit_get_count(h->unit, count);
}

esp_err_t ec11_clear(ec11_handle_t h) {
    if (!h) return ESP_ERR_INVALID_ARG;
    return pcnt_unit_clear_count(h->unit);
}

esp_err_t ec11_start(ec11_handle_t h) {
    if (!h) return ESP_ERR_INVALID_ARG;
    if (h->started) return ESP_OK;
    esp_err_t err = pcnt_unit_start(h->unit);
    if (err == ESP_OK) h->started = true;
    return err;
}

esp_err_t ec11_stop(ec11_handle_t h) {
    if (!h) return ESP_ERR_INVALID_ARG;
    if (!h->started) return ESP_OK;
    esp_err_t err = pcnt_unit_stop(h->unit);
    if (err == ESP_OK) h->started = false;
    return err;
}

esp_err_t ec11_poll(ec11_handle_t h, ec11_event_t *evt) {
    if (!h || !evt) return ESP_ERR_INVALID_ARG;
    *evt = EC11_EVT_NONE;
    if (!h->sw_enabled) return ESP_OK;

    const int64_t now = esp_timer_get_time();   /* int64_t 微秒，无锁，task/ISR 均可 */
    int level = gpio_get_level((gpio_num_t)h->gpio_sw);
    bool raw = h->active_low ? (level == 0) : (level != 0);

    if (raw != h->raw) { h->raw = raw; h->change_us = now; }

    if (raw == h->stable) {
        /* 状态已稳定：只在首次跨过阈值时上报一次长按 */
        if (h->stable && !h->long_fired && h->long_us > 0 &&
            now - h->press_us >= h->long_us) {
            h->long_fired = true;
            *evt = EC11_EVT_LONG_PRESS;
        }
    } else if (now - h->change_us >= h->debounce_us) {
        h->stable = raw;
        if (raw) {
            h->press_us = now;
            h->long_fired = false;
            *evt = EC11_EVT_PRESS;
        } else {
            *evt = h->long_fired ? EC11_EVT_LONG_RELEASE : EC11_EVT_CLICK;
        }
    }

    if (*evt != EC11_EVT_NONE && h->cb) h->cb(*evt, h->user_ctx);
    return ESP_OK;
}

esp_err_t ec11_get_button(ec11_handle_t h, bool *pressed) {
    if (!h || !pressed) return ESP_ERR_INVALID_ARG;
    if (!h->sw_enabled) { *pressed = false; return ESP_ERR_NOT_SUPPORTED; }
    *pressed = h->stable;
    return ESP_OK;
}

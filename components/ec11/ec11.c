#include "ec11.h"

#include <stdlib.h>

#include "driver/pulse_cnt.h"
#include "esp_log.h"
#include "esp_timer.h"

/*
 * EC11 驱动实现（ESP-IDF v6.1 + C，2027-01-02 重写，行为与旧实现一致）
 *
 * 分两层：
 *   1) 旋转：PCNT 硬件四倍频正交解码（A/B 双通道边沿+电平动作表），
 *      上限/下限由调用方给出；越限行为由 PCNT 驱动默认（不累加）决定。
 *   2) 按键：调用方周期调用 ec11_poll()，同一函数里完成电平采样、消抖、
 *      短按/长按/长按释放状态机与回调；无 ISR，不阻塞。
 *
 * 约束：
 *   · 运行期零动态分配：仅在 ec11_create() 中 calloc 一次实例；
 *   · 所有 IDF 调用检查返回值，失败走 fail 回落回收已建资源；
 *   · A/B/SW 只配置为 GPIO_MODE_INPUT，绝不做输出驱动。
 */

static const char *TAG = "ec11";

struct ec11_s {
    /* PCNT 旋转解码资源 */
    pcnt_unit_handle_t unit;
    pcnt_channel_handle_t chan_a;
    pcnt_channel_handle_t chan_b;
    bool enabled;
    bool started;

    /* SW 按键状态机（全部为实例私有状态，无全局可变量） */
    int sw_gpio;
    bool sw_enabled;
    bool active_low;
    int64_t debounce_us;
    int64_t long_us;
    ec11_event_cb_t on_event;
    void *user_ctx;

    bool raw_pressed;      /* 最近一次采样电平换算出的按下状态 */
    bool stable_pressed;   /* 消抖确认后的按下状态 */
    int64_t raw_change_us; /* raw_pressed 最近变化时刻 */
    int64_t press_us;      /* stable_pressed 变为按下的时刻 */
    bool long_fired;       /* 本次按住是否已上报长按 */
};

static void keep_first_err(esp_err_t *acc, esp_err_t err) {
    if (*acc == ESP_OK && err != ESP_OK) {
        *acc = err;
    }
}

/* 配置 A/B 两相 GPIO：仅输入；上下拉可选；关中断（PCNT 外设自身采样）。 */
static esp_err_t configure_ab_gpios(gpio_num_t a, gpio_num_t b, bool pullup) {
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << a) | (1ULL << b),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = pullup ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&io);
}

/* 配置 SW GPIO：仅输入；低有效时上拉（空闲高）、高有效时下拉（空闲低）。 */
static esp_err_t configure_sw_gpio(int sw_gpio, bool active_low, bool pullup) {
    const bool use_pullup = active_low && pullup;
    const bool use_pulldown = !active_low;
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << (uint32_t)sw_gpio,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = use_pullup ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = use_pulldown ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&io);
}

/* 创建并配置一对正交通道（A: edge=A/level=B；B: edge=B/level=A）。
 * invert_direction=true 时交换两通道的增/减方向。 */
static esp_err_t configure_quadrature_channels(struct ec11_s *h,
                                               const ec11_config_t *cfg) {
    const pcnt_chan_config_t chan_cfg_a = {
        .edge_gpio_num = cfg->gpio_a,
        .level_gpio_num = cfg->gpio_b,
    };
    const pcnt_chan_config_t chan_cfg_b = {
        .edge_gpio_num = cfg->gpio_b,
        .level_gpio_num = cfg->gpio_a,
    };
    esp_err_t err = pcnt_new_channel(h->unit, &chan_cfg_a, &h->chan_a);
    if (err != ESP_OK) {
        return err;
    }
    err = pcnt_new_channel(h->unit, &chan_cfg_b, &h->chan_b);
    if (err != ESP_OK) {
        return err;
    }

    const pcnt_channel_edge_action_t inc = PCNT_CHANNEL_EDGE_ACTION_INCREASE;
    const pcnt_channel_edge_action_t dec = PCNT_CHANNEL_EDGE_ACTION_DECREASE;
    const bool inv = cfg->invert_direction;

    /* 与官方 rotary_encoder 示例相同的四倍频动作表；invert 时整体交换。 */
    err = pcnt_channel_set_edge_action(h->chan_a, inv ? inc : dec, inv ? dec : inc);
    if (err != ESP_OK) {
        return err;
    }
    err = pcnt_channel_set_level_action(h->chan_a, PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                        PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
    if (err != ESP_OK) {
        return err;
    }
    err = pcnt_channel_set_edge_action(h->chan_b, inv ? dec : inc, inv ? inc : dec);
    if (err != ESP_OK) {
        return err;
    }
    return pcnt_channel_set_level_action(h->chan_b, PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                         PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
}

esp_err_t ec11_destroy(ec11_handle_t h) {
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
    if (h->started) {
        keep_first_err(&ret, pcnt_unit_stop(h->unit));
    }
    if (h->enabled) {
        keep_first_err(&ret, pcnt_unit_disable(h->unit));
    }
    if (h->chan_a != NULL) {
        keep_first_err(&ret, pcnt_del_channel(h->chan_a));
    }
    if (h->chan_b != NULL) {
        keep_first_err(&ret, pcnt_del_channel(h->chan_b));
    }
    if (h->unit != NULL) {
        keep_first_err(&ret, pcnt_del_unit(h->unit));
    }
    free(h);
    return ret;
}

esp_err_t ec11_create(const ec11_config_t *cfg, ec11_handle_t *out) {
    if (cfg == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    /* 先做参数校验，避免 1ULL << gpio 的越界/UB 与复用引脚冲突 */
    const int a = (int)cfg->gpio_a;
    const int b = (int)cfg->gpio_b;
    if (a < 0 || a >= 64 || b < 0 || b >= 64 || a == b ||
        cfg->gpio_sw >= 64 ||
        (cfg->gpio_sw >= 0 && (cfg->gpio_sw == a || cfg->gpio_sw == b)) ||
        cfg->low_limit >= 0 || cfg->high_limit <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    struct ec11_s *h = calloc(1, sizeof(*h)); /* 初始化阶段一次性分配 */
    if (h == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err;
    const pcnt_unit_config_t unit_cfg = {
        .low_limit = cfg->low_limit,
        .high_limit = cfg->high_limit,
    };
    err = pcnt_new_unit(&unit_cfg, &h->unit);
    if (err != ESP_OK) {
        goto fail;
    }

    if (cfg->glitch_ns > 0) {
        const pcnt_glitch_filter_config_t filter = { .max_glitch_ns = cfg->glitch_ns };
        err = pcnt_unit_set_glitch_filter(h->unit, &filter);
        if (err != ESP_OK) {
            goto fail;
        }
    }

    /* PCNT 驱动不替应用配置上下拉；A/B 与 SW 分开配置（见头文件说明）。 */
    err = configure_ab_gpios(cfg->gpio_a, cfg->gpio_b, cfg->internal_pullup);
    if (err != ESP_OK) {
        goto fail;
    }

    h->sw_gpio = cfg->gpio_sw;
    h->sw_enabled = (cfg->gpio_sw >= 0);
    h->active_low = cfg->sw_active_low;
    h->debounce_us = (int64_t)cfg->debounce_ms * 1000;
    h->long_us = (int64_t)cfg->long_press_ms * 1000;
    h->on_event = cfg->on_event;
    h->user_ctx = cfg->user_ctx;
    h->raw_change_us = esp_timer_get_time();

    if (h->sw_enabled) {
        err = configure_sw_gpio(h->sw_gpio, cfg->sw_active_low, cfg->internal_pullup);
        if (err != ESP_OK) {
            goto fail;
        }
    }

    /* glitch / gpio / channel / action 全部就绪后才 enable → clear → start */
    err = configure_quadrature_channels(h, cfg);
    if (err != ESP_OK) {
        goto fail;
    }

    err = pcnt_unit_enable(h->unit);
    if (err != ESP_OK) {
        goto fail;
    }
    h->enabled = true;

    err = pcnt_unit_clear_count(h->unit);
    if (err != ESP_OK) {
        goto fail;
    }

    err = pcnt_unit_start(h->unit);
    if (err != ESP_OK) {
        goto fail;
    }
    h->started = true;

    *out = h;
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "init failed: %s", esp_err_to_name(err));
    (void)ec11_destroy(h);
    return err;
}

esp_err_t ec11_get_count(ec11_handle_t h, int *count) {
    if (h == NULL || count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return pcnt_unit_get_count(h->unit, count);
}

esp_err_t ec11_clear(ec11_handle_t h) {
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return pcnt_unit_clear_count(h->unit);
}

esp_err_t ec11_start(ec11_handle_t h) {
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (h->started) {
        return ESP_OK;
    }
    const esp_err_t err = pcnt_unit_start(h->unit);
    if (err == ESP_OK) {
        h->started = true;
    }
    return err;
}

esp_err_t ec11_stop(ec11_handle_t h) {
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!h->started) {
        return ESP_OK;
    }
    const esp_err_t err = pcnt_unit_stop(h->unit);
    if (err == ESP_OK) {
        h->started = false;
    }
    return err;
}

esp_err_t ec11_poll(ec11_handle_t h, ec11_event_t *evt) {
    if (h == NULL || evt == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *evt = EC11_EVT_NONE;
    if (!h->sw_enabled) {
        return ESP_OK;
    }

    const int64_t now = esp_timer_get_time();
    const int level = gpio_get_level((gpio_num_t)h->sw_gpio);
    const bool raw = h->active_low ? (level == 0) : (level != 0);

    if (raw != h->raw_pressed) {
        h->raw_pressed = raw;
        h->raw_change_us = now;
    }

    if (raw == h->stable_pressed) {
        /* 电平稳定：按住达到阈值时只上报一次长按 */
        if (h->stable_pressed && !h->long_fired && h->long_us > 0 &&
            (now - h->press_us) >= h->long_us) {
            h->long_fired = true;
            *evt = EC11_EVT_LONG_PRESS;
        }
    } else if ((now - h->raw_change_us) >= h->debounce_us) {
        /* 原始电平保持超过消抖窗口：接受为新稳定态 */
        h->stable_pressed = raw;
        if (raw) {
            h->press_us = now;
            h->long_fired = false;
            *evt = EC11_EVT_PRESS;
        } else {
            *evt = h->long_fired ? EC11_EVT_LONG_RELEASE : EC11_EVT_CLICK;
        }
    }

    if (*evt != EC11_EVT_NONE && h->on_event != NULL) {
        h->on_event(*evt, h->user_ctx);
    }
    return ESP_OK;
}

esp_err_t ec11_get_button(ec11_handle_t h, bool *pressed) {
    if (h == NULL || pressed == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!h->sw_enabled) {
        *pressed = false;
        return ESP_ERR_NOT_SUPPORTED;
    }
    *pressed = h->stable_pressed;
    return ESP_OK;
}

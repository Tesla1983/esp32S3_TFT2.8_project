#include "ec11_indev.h"

#include <stdbool.h>
#include <stdint.h>

#include "ec11_probe.h"
#include "esp_err.h"
#include "esp_log.h"
#include "lvgl.h"

/*
 * 🔴 本文件是「常驻输入服务」与 LVGL 的唯一耦合点。
 *    ec11_probe.c 不认识 LVGL，gui.c 不认识 EC11 驱动，两者只靠这里连起来。
 *
 * 🔴 read_cb 运行在 LVGL 任务且已持 LVGL 锁 ⇒ 见 ec11_indev.h 的线程模型说明。
 *    回调里的每一条语句都必须能在 <1 us 内、无阻塞、无分配地完成。
 */

static const char *TAG = "EC11INDEV";

static lv_indev_t *s_indev;
static lv_group_t *s_group;
static uint32_t s_read_count;

static void encoder_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    (void)indev;
    s_read_count++;

    /* indev_read_core() 已把 data 清零并预填 last_key / timestamp，
       只需要填 enc_diff、state、key；continue_reading 保持 false。 */
    if (!ec11_probe_is_ready()) {
        return; /* 驱动没起来：全 0 = 无旋转、按键释放 */
    }

    /* 旋转步数：consume-on-read，一次取走累计值（10 ms 采样 vs ~33 ms 读取）。 */
    data->enc_diff = ec11_probe_take_steps();

    /* 按键：仅当路由切到 LVGL 时回报，LEGACY 下恒为释放，
       避免与 sensor_display_task 的 SW 事件切屏消费双重响应。 */
    if (ec11_probe_get_route() == EC11_ROUTE_LVGL) {
        data->key = LV_KEY_ENTER;
        data->state = ec11_probe_take_sw_press() ? LV_INDEV_STATE_PRESSED
                                                 : LV_INDEV_STATE_RELEASED;
    } else {
        data->key = 0;
        data->state = LV_INDEV_STATE_RELEASED;
    }
    /* continue_reading = false（清零后默认），一次 read 只消费一帧。 */
}

esp_err_t ec11_indev_init(void) {
    if (s_indev != NULL) {
        return ESP_OK; /* 幂等 */
    }

    if (lv_display_get_default() == NULL) {
        ESP_LOGE(TAG, "默认 display 未创建：旋钮输入设备未注册（界面不受影响）");
        return ESP_ERR_INVALID_STATE;
    }

    /* ── 空焦点组 ────────────────────────────────────────────────────────
       🔴 绝不调 lv_group_set_default()：见 ec11_indev.h 顶部说明。
       组为空时 indev_encoder_proc() 在 lv_group_get_focused()==NULL 处返回，
       现有 4 个屏的控件状态一个字节都不会被改。 */
    s_group = lv_group_create();
    if (s_group == NULL) {
        ESP_LOGE(TAG, "lv_group_create 失败：旋钮输入不可用（界面不受影响）");
        return ESP_ERR_NO_MEM;
    }

    s_indev = lv_indev_create();
    if (s_indev == NULL) {
        ESP_LOGE(TAG, "lv_indev_create 失败：旋钮输入不可用（界面不受影响）");
        lv_group_delete(s_group);
        s_group = NULL;
        return ESP_ERR_NO_MEM;
    }

    lv_indev_set_type(s_indev, LV_INDEV_TYPE_ENCODER);
    lv_indev_set_read_cb(s_indev, encoder_read_cb);
    lv_indev_set_group(s_indev, s_group);
    /* lv_indev_create() 内部已把 disp 设为 lv_display_get_default()；
       这里显式再设一次，确保「indev->disp == NULL ⇒ lv_indev_read 直接 return」
       这条静默失效路径不会发生（即使将来 port 版本变了）。 */
    lv_indev_set_display(s_indev, lv_display_get_default());

    /* 丢弃启动期间（服务已起、indev 未注册）累积的步数，防止菜单页首帧跳格。 */
    (void)ec11_probe_take_steps();

    ESP_LOGI(TAG,
             "常驻旋钮输入已注册：LV_INDEV_TYPE_ENCODER，焦点组为空（现有 UI 零影响），"
             "路由 LEGACY；菜单页用 ec11_indev_get_group() 挂控件");
    return ESP_OK;
}

lv_group_t *ec11_indev_get_group(void) { return s_group; }

lv_indev_t *ec11_indev_handle(void) { return s_indev; }

uint32_t ec11_indev_read_count(void) { return s_read_count; }

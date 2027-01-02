#include "ec11_indev.h"

#include <stdbool.h>
#include <stdint.h>

#include "ec11_probe.h"
#include "esp_err.h"
#include "esp_log.h"
#include "lvgl.h"

/*
 * EC11 → LVGL encoder 输入桥接（常驻输入服务在 GUI 侧的唯一出口）。
 *
 * 线程模型：read_cb 由 esp_lvgl_port 的 LVGL 任务在持有 LVGL 锁时调用
 * （lv_timer_handler → lv_indev_read → read_cb）。回调内只做标量读取与
 * 结构体赋值：不取锁、不建/删对象、不调驱动、不分配、不阻塞。
 *
 * 零副作用：本模块创建的焦点组初始为空，LVGL encoder 处理遇空焦点直接
 * 返回；不调用 lv_group_set_default()，菜单页用 ec11_indev_get_group()
 * 显式 lv_group_add_obj() 挂控件。
 *
 * 路由：LEGACY（默认）下 SW 由 sensor_app.c 消费事件做切屏，read_cb 不回报
 * 按键；LVGL 路由下 read_cb 把 SW 映射为 LV_KEY_ENTER，sensor_app 跳过切屏。
 */

static const char *TAG = "EC11INDEV";

static lv_indev_t *s_indev;
static lv_group_t *s_group;
static uint32_t s_read_count;

static void encoder_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    (void)indev;
    s_read_count++;

    /* indev_read_core() 已预填 last_key/timestamp 并清零其余字段；
       这里只填 enc_diff/state/key，continue_reading 保持 false。 */
    if (!ec11_probe_is_ready()) {
        return; /* 驱动未就绪：全 0 = 无旋转、按键释放 */
    }

    /* 旋转步数：consume-on-read，一次取走 10 ms 采样累计值 */
    data->enc_diff = ec11_probe_take_steps();

    if (ec11_probe_get_route() == EC11_ROUTE_LVGL) {
        data->key = LV_KEY_ENTER;
        data->state = ec11_probe_take_sw_press() ? LV_INDEV_STATE_PRESSED
                                                 : LV_INDEV_STATE_RELEASED;
    } else {
        data->key = 0;
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

esp_err_t ec11_indev_init(void) {
    if (s_indev != NULL) {
        return ESP_OK; /* 幂等 */
    }
    if (lv_display_get_default() == NULL) {
        ESP_LOGE(TAG, "默认 display 未创建：旋钮输入设备未注册（界面不受影响）");
        return ESP_ERR_INVALID_STATE;
    }

    /* 空焦点组：绝不调 lv_group_set_default()（见头文件说明） */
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
    /* display 显式绑定，避免「indev->disp == NULL ⇒ lv_indev_read 直接 return」 */
    lv_indev_set_display(s_indev, lv_display_get_default());

    /* 丢弃启动期间累积的步数，防止菜单页首帧跳格 */
    (void)ec11_probe_take_steps();

    ESP_LOGI(TAG,
             "常驻旋钮输入已注册：LV_INDEV_TYPE_ENCODER，焦点组为空（现有 UI 零影响），"
             "路由 LEGACY；菜单页用 ec11_indev_get_group() 挂控件");
    return ESP_OK;
}

lv_group_t *ec11_indev_get_group(void) { return s_group; }

lv_indev_t *ec11_indev_handle(void) { return s_indev; }

uint32_t ec11_indev_read_count(void) { return s_read_count; }

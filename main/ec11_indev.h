#pragma once

/*
 * EC11 → LVGL 9.6 encoder 输入设备桥接（常驻输入服务的 GUI 侧出口）
 *
 * 职责：
 *   · 注册一个 LV_INDEV_TYPE_ENCODER 输入设备 + 一个**空**焦点组；
 *   · read_cb 从 ec11_probe 取「累计旋转步数 / SW 电平」，填 lv_indev_data_t；
 *   · 对外暴露焦点组，未来的菜单/设置页只要 lv_group_add_obj(group, obj)
 *     就能用旋钮操作，无需再碰驱动或改采集层。
 *
 * 🔴 线程模型（决定正确性，勿改）：
 *   read_cb 由 esp_lvgl_port 的 LVGL 任务在**持有 LVGL 锁**时调用
 *   （managed_components/espressif__esp_lvgl_port/src/lvgl9/esp_lvgl_port.c:242
 *    lv_timer_handler → lv_indev_read → indev_read_core → read_cb）。
 *   因此回调内严禁：再取 lvgl_port_lock（非递归互斥量会自锁死）、
 *   创建/删除 LVGL 对象、调用 ec11_poll 等驱动 API、malloc、日志刷屏、阻塞。
 *   只允许做一次 portENTER_CRITICAL 的标量取值。
 *
 * 🔴 零副作用保证（LVGL 9.6 src/indev/lv_indev.c:indev_encoder_proc）：
 *   group == NULL 或 lv_group_get_focused(group) == NULL 时，encoder 处理
 *   直接 return，不改任何现有控件状态。本模块创建的组初始为空，所以
 *   ② 主界面 / ③ 姿态页 / 引导页 / ③ EC11 测试屏的行为逐像素不变。
 *
 * 🔴 严禁调用 lv_group_set_default()：LVGL 9.6 中
 *   slider/button/roller/switch/dropdown/checkbox/table/textarea 等 class 带
 *   group_def = LV_OBJ_CLASS_GROUP_DEF_TRUE，创建时会自动加入 default group。
 *   一旦设了 default，将来新建这些控件就会被旋钮意外改动，破坏已验收界面。
 *   菜单页必须显式 lv_group_add_obj(ec11_indev_get_group(), obj)。
 *
 * 路由：默认 EC11_ROUTE_LEGACY（SW 语义事件仍由 sensor_display_task 消费切屏，
 *   read_cb 不回报按键），因此本次改造对现有交互**零可见变化**。
 *   菜单页激活时调 ec11_probe_set_route(EC11_ROUTE_LVGL) 即可把
 *   SW 映射为 LV_KEY_ENTER，并需在 sensor_display_task 里跳过切屏。
 */

#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 注册 encoder indev（调用方必须已持有 LVGL 锁，且 display 已创建）。
 *  幂等；失败返回错误码但**不影响现有界面**（降级为无旋钮输入）。 */
esp_err_t ec11_indev_init(void);

/** @return 焦点组；未初始化返回 NULL。菜单页用 lv_group_add_obj() 挂控件。 */
lv_group_t *ec11_indev_get_group(void);

/** @return 输入设备句柄；未初始化返回 NULL（诊断用）。 */
lv_indev_t *ec11_indev_handle(void);

/** @return read_cb 累计被调用次数（诊断：证明输入链路在跑）。 */
uint32_t ec11_indev_read_count(void);

#ifdef __cplusplus
}
#endif

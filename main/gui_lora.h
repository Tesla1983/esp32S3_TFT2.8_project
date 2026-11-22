#pragma once

/*
 * ④ LoRa / TP1110-MK20 信息屏（可交互多屏里的第 4 页）
 *
 * 版面 240x320 竖屏，工业级绿光 CRT / LED 单色终端风格，与 ③ EC11 测试屏同款。
 * 🔴 全屏只用 ASCII + 内置 Montserrat：lv_font_boot_cjk_18 缺简体字形，
 *    写中文会出现豆腐块（详见 gui_ec11.h 的同类说明）。
 *
 * 显示内容全部来自**实测**，不写任何未核实的模块参数：
 *   UART1 接线与串口格式 · 链路状态 · AT 握手/回显/字节计数 ·
 *   最近一帧原始 HEX + ASCII · 最后回显时间 · RST/VCC 安全标注 · 按键提示。
 *
 * 入口（sensor_app.c 主循环消费，不在回调里碰 LVGL）：
 *   GPIO4 外接按键**双击** = 进 / 出本屏；单击仍保持已验收的 ②↔③ 翻页。
 *
 * 线程模型与 gui_ec11 完全一致：
 *   · gui_lora_create() 必须在 LVGL 锁内调用（gui_init 已持锁）；
 *   · gui_lora_update() 任意任务可调，内部自行 lvgl_port_lock(100)；
 *   · gui_lora_on_show() 只清节流缓存，无 LVGL API。
 */

#include "lvgl.h"

#include "lora_probe.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 建屏（调用方已持 LVGL 锁）。APP_LORA_TEST=0 时为空操作。 */
void gui_lora_create(void);

/** @return 屏幕对象；未创建 / 默认构建返回 NULL。 */
lv_obj_t *gui_lora_screen(void);

/** 用快照刷新全部读数（线程安全，内部加锁；读数无变化则整帧跳过）。 */
void gui_lora_update(const lora_snapshot_t *snap);

/** 切到本屏时调用：作废节流缓存，保证进屏首帧必定重画。 */
void gui_lora_on_show(void);

#ifdef __cplusplus
}
#endif

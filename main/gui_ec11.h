#pragma once

/*
 * ③ EC11 测试屏（可交互多屏里的第 3 页，仅 -DAPP_EC11_TEST=1 时生效）
 *
 * 版面 240x320 竖屏，工业级绿光 CRT / LED 单色终端风格：
 *   DIR（旋转方向）· COUNT / DELTA（计数值）· SW / EVENT（按键状态）
 *   · STATE（当前测试状态）· CW/CCW/SW 三项检查清单 · 操作提示。
 *
 * 🔴 全屏只用 ASCII + 内置 Montserrat，不用中文：
 *    main/fonts/lv_font_boot_cjk_18.c 的字形表里缺简体「旋」「转」
 *    （只有繁体「轉」U+8EE2），直接写中文会出现豆腐块。
 *
 * 线程模型：
 *   · gui_ec11_create() 必须在 **LVGL 锁内**调用（由 gui_init() 持锁调用）；
 *   · gui_ec11_update() 任意任务可调，内部自行 lvgl_port_lock(100)；
 *   · gui_ec11_on_show() 只清节流缓存，无 LVGL API，切页时调用。
 */

#include "lvgl.h"

#include "ec11_probe.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 建屏（调用方已持 LVGL 锁）。默认构建下为空操作。 */
void gui_ec11_create(void);

/** @return 屏幕对象；未创建 / 默认构建返回 NULL。 */
lv_obj_t *gui_ec11_screen(void);

/** 用快照刷新全部读数（线程安全，内部加锁；快照无变化则整帧跳过）。 */
void gui_ec11_update(const ec11_snapshot_t *snap);

/** 切到本屏时调用：作废节流缓存，保证进屏首帧必定重画。 */
void gui_ec11_on_show(void);

#ifdef __cplusplus
}
#endif

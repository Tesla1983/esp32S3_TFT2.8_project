/* gui_widgets.h —— gui 层的公共小构件（2026-09-24 P3-1 从 gui.c 抽出）。
 *
 * 只放**纯构造、无状态、可跨 TU 复用**的小工具：目前只有"建标签"。
 * 做成 `static inline` 放头文件而不是放某个 .c：gui.c 与 gui_boot_ui.c 都要用，
 * inline 版每个 TU 一份、无外部链接、不引入任何跨模块状态 ——
 * 与 gui_draw.h 里 gui_clampf 的手法一致。
 *
 * ⚠️ 未使用的 `static inline` 不会触发 -Wunused-function（GCC 只对"非 inline 的
 *    static 函数"告警），所以只用到一部分构件的 TU 也是干净的。
 *
 * 【本构件是纯搬移】函数体逐字来自 gui.c，只加了 `inline`。 */
#pragma once

#include "lvgl.h"

/** 建标签（字体/颜色一次到位）。
 *  注意：颜色**必须**用形参 color —— 这里曾经写死成亮绿色 LABEL_COLOR_GREEN，
 *  调用方传的颜色被静默忽略（未使用的形参编译器不报警），是显示不正常的根源。 */
static inline lv_obj_t *gui_add_label(lv_obj_t *parent, const char *text,
                                      const lv_font_t *font, lv_color_t color) {
  lv_obj_t *label = lv_label_create(parent);
  lv_label_set_text(label, text);
  lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
  lv_obj_set_style_text_color(label, color, LV_PART_MAIN);
  return label;
}

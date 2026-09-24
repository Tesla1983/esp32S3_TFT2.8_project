/* gui_boot_ui.c —— 初始化引导页实现（2026-09-24 P3-1 从 gui.c 抽出）。
 * 接口与线程模型见 gui_boot_ui.h。
 *
 * 🔴 日志前缀**故意**沿用 "GUI"（不是 "GUIBOOT"）：引导页那两行
 *   "LVGL 锁超时，丢弃本次引导进度/引导日志" 是既有串口日志里会出现的行，
 *   改 TAG 只会凭空制造回归 diff。
 *
 * 搬移清单（函数体全部逐字，唯一的声明改名 gui_create_boot_ui → gui_boot_ui_create）：
 *   · 版面常量 BOOT_*（→ gui_boot_ui.h）
 *   · 状态：s_scr_boot / s_bar_boot / s_lbl_boot_pct / s_lbl_boot_msg /
 *           s_boot_log / s_boot_log_lines[] / s_boot_log_text[][] / s_boot_log_n /
 *           s_boot_active / s_cache_boot_pct / s_cache_boot_msg
 *   · 函数：gui_create_boot_ui / gui_boot_progress / gui_boot_log / gui_boot_active
 *   · 新增（非搬移）：gui_boot_ui_set_active() —— 因为 s_boot_active 现在住在本
 *     文件，而"引导结束"的收尾逻辑在 gui.c 的 gui_boot_finish()。 */
#include "gui_boot_ui.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "gui.h"
#include "gui_theme.h"
#include "gui_widgets.h"
#include "lvgl.h"

/* 引导页中文日志字体（18 号思源黑体子集 + FontAwesome 的 LV_SYMBOL_OK 对勾
   字形）：由 tools/make_boot_font.py 生成 → main/fonts/lv_font_boot_cjk_18.c。
   中文行与行尾 ✅ 都必须用这个字体（Montserrat 既无汉字也无 U+2705）。 */
LV_FONT_DECLARE(lv_font_boot_cjk_18);

static const char *TAG = "GUI";

static lv_obj_t *s_scr_boot;

static lv_obj_t *s_bar_boot;     /* 圆角进度条（lv_bar） */
static lv_obj_t *s_lbl_boot_pct; /* 百分比大字（26 号） */
static lv_obj_t *s_lbl_boot_msg; /* 当前阶段文案（14 号） */
static lv_obj_t *s_boot_log;     /* 初始化日志列表（可滚动、竖向 flex） */
static lv_obj_t *s_boot_log_lines[BOOT_LOG_MAX];              /* 日志行标签 */
static char s_boot_log_text[BOOT_LOG_MAX][BOOT_LOG_TEXT_MAX]; /* 行的纯文本 */
static uint8_t s_boot_log_n;     /* 当前日志行数 0..BOOT_LOG_MAX */
static bool s_boot_active;       /* true = 正在显示引导页 */


static int32_t s_cache_boot_pct = -1; /* 引导页进度：百分比 */
static char s_cache_boot_msg[24];     /* 引导页进度：阶段文案 */

/** 置引导页活动位（本文件之外唯一的写点：gui.c 的 gui_boot_finish）。 */
void gui_boot_ui_set_active(bool active) { s_boot_active = active; }

/** 初始化引导页：标题 + 圆角百分比进度条 + 当前阶段 + 初始化日志列表
    （必须在 lvgl_port_lock 内调用）。
    进度由 main.c 的 boot_report()/看门狗上报（gui_boot_progress），
    初始化结论由 main.c 的 boot_log_line() 上报（gui_boot_log），这里只管版面。 */
void gui_boot_ui_create(void) {
  s_scr_boot = lv_obj_create(NULL);
  lv_obj_set_style_bg_color(s_scr_boot, C_BG, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_scr_boot, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_remove_flag(s_scr_boot, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *title = gui_add_label(s_scr_boot, "ATTITUDE SENSOR",
                                  &lv_font_montserrat_20, C_TEXT);
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, BOOT_TITLE_Y);

  lv_obj_t *subtitle = gui_add_label(s_scr_boot, "ESP32-S3 / SENSOR INIT",
                                     &lv_font_montserrat_14, C_DIM);
  lv_obj_align(subtitle, LV_ALIGN_TOP_MID, 0, BOOT_TITLE_Y + BOOT_SUB_DY);

  /* 圆角胶囊进度条：track = C_PANEL + 1px 边框，indicator = C_ACCENT，
     主/指示器都用 LV_RADIUS_CIRCLE（高 14 ⇒ 半径 7，两端半圆）。 */
  s_bar_boot = lv_bar_create(s_scr_boot);
  lv_obj_remove_style_all(s_bar_boot);
  lv_obj_set_size(s_bar_boot, BOOT_BAR_W, BOOT_BAR_H);
  lv_obj_align(s_bar_boot, LV_ALIGN_TOP_MID, 0, BOOT_BAR_Y);
  lv_bar_set_range(s_bar_boot, 0, 100);
  lv_bar_set_value(s_bar_boot, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(s_bar_boot, C_PANEL, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_bar_boot, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_width(s_bar_boot, 1, LV_PART_MAIN);
  lv_obj_set_style_border_color(s_bar_boot, C_LINE, LV_PART_MAIN);
  lv_obj_set_style_radius(s_bar_boot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_bar_boot, C_ACCENT, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(s_bar_boot, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_radius(s_bar_boot, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
  lv_obj_remove_flag(s_bar_boot, LV_OBJ_FLAG_SCROLLABLE);

  s_lbl_boot_pct = gui_add_label(s_scr_boot, "0%", &lv_font_montserrat_26, C_TEXT);
  lv_obj_align(s_lbl_boot_pct, LV_ALIGN_TOP_MID, 0, BOOT_PCT_Y);

  s_lbl_boot_msg = gui_add_label(s_scr_boot, "正在初始化…",
                                 &lv_font_boot_cjk_18, C_DIM);
  lv_obj_align(s_lbl_boot_msg, LV_ALIGN_TOP_MID, 0, BOOT_MSG_Y);

  /* 初始化日志列表：竖向 flex + 竖向滚动 —— 新行追加到底部并滚入视野，
     旧行整体上移但**不被覆盖**（终端式滚动），滚动条隐藏省空间。
     底色用浅色（C_LOG_BG）+ 黑字（C_LOG_TEXT）：18 号黑色中文在深底上看不见。 */
  s_boot_log = lv_obj_create(s_scr_boot);
  lv_obj_remove_style_all(s_boot_log);
  lv_obj_set_pos(s_boot_log, BOOT_LOG_X, BOOT_LOG_Y);
  lv_obj_set_size(s_boot_log, BOOT_LOG_W, BOOT_LOG_H);
  lv_obj_set_style_bg_color(s_boot_log, C_LOG_BG, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_boot_log, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(s_boot_log, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(s_boot_log, 1, LV_PART_MAIN);
  lv_obj_set_style_border_color(s_boot_log, C_LOG_LINE, LV_PART_MAIN);
  lv_obj_set_style_border_side(s_boot_log, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
  lv_obj_set_style_pad_all(s_boot_log, BOOT_LOG_PAD, LV_PART_MAIN);
  lv_obj_set_style_pad_row(s_boot_log, 2, LV_PART_MAIN);
  lv_obj_set_flex_flow(s_boot_log, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(s_boot_log, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s_boot_log, LV_SCROLLBAR_MODE_OFF);
  s_boot_log_n = 0;

  /* 立刻显示引导页（此时主页面已创建但未加载 ⇒ 不会被渲染） */
  lv_screen_load(s_scr_boot);
  s_boot_active = true;
}

void gui_boot_progress(uint8_t percent, const char *status) {
  if (s_bar_boot == NULL || !s_boot_active) {
    return; /* 引导页已结束（或未启用）：之后的上报直接丢弃 */
  }
  if (percent > 100u) {
    percent = 100u;
  }
  const bool pct_changed = ((int32_t)percent != s_cache_boot_pct);
  const bool msg_changed = (status != NULL) &&
                           (strncmp(status, s_cache_boot_msg,
                                    sizeof(s_cache_boot_msg)) != 0);
  if (!pct_changed && !msg_changed) {
    return; /* 值没变就不碰 LVGL（调用方可能每 100ms 上报同一进度） */
  }

  if (!lvgl_port_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本次引导进度(%u%%)", (unsigned)percent);
    return;
  }
  if (pct_changed) {
    /* LV_ANIM_ON：指示器自己缓动到位，视觉上比直接跳值平滑 */
    lv_bar_set_value(s_bar_boot, (int32_t)percent, LV_ANIM_ON);
    char text[8];
    snprintf(text, sizeof(text), "%u%%", (unsigned)percent);
    lv_label_set_text(s_lbl_boot_pct, text);
    s_cache_boot_pct = (int32_t)percent;
  }
  if (msg_changed) {
    lv_label_set_text(s_lbl_boot_msg, status);
    snprintf(s_cache_boot_msg, sizeof(s_cache_boot_msg), "%s", status);
  }
  lvgl_port_unlock();
}

void gui_boot_log(const char *text, bool ok) {
  if (s_boot_log == NULL || !s_boot_active || text == NULL) {
    return; /* 引导页未启用（或已切页）：之后的上报直接丢弃 */
  }
  /* 连续重复的同一行只保留一条：调用方可能反复上报同一状态 */
  if (s_boot_log_n > 0u &&
      strcmp(s_boot_log_text[s_boot_log_n - 1u], text) == 0) {
    return;
  }

  /* ok=true：行尾追加绿色 ✅。用 LVGL 的 recolor 语法 `文本 #RRGGBB 彩色段#`
     —— 这里的对勾走的是 LV_SYMBOL_OK(0xF00C)，字形由自带的 18 号中文字体
     提供（tools/make_boot_font.py 生成时把 FontAwesome 的这一个码位合了进去），
     所以整行只需要一个字体，视觉上和 ✅ emoji 一致。
     ok=false：整行红色（C_ALERT），不加符号。 */
  char line[BOOT_LOG_TEXT_MAX];
  if (ok) {
    snprintf(line, sizeof(line), "%s #" BOOT_LOG_OK_RGB " " LV_SYMBOL_OK "#",
             text);
  } else {
    snprintf(line, sizeof(line), "%s", text);
  }

  if (!lvgl_port_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本次引导日志: %s", text);
    return;
  }

  /* 超出保留上限：删掉最老一行（标签 + 文本一起左移），内存不涨 */
  if (s_boot_log_n >= (uint8_t)BOOT_LOG_MAX) {
    lv_obj_delete(s_boot_log_lines[0]);
    memmove(s_boot_log_lines, s_boot_log_lines + 1,
            sizeof(s_boot_log_lines[0]) * (size_t)(BOOT_LOG_MAX - 1));
    memmove(s_boot_log_text, s_boot_log_text + 1,
            sizeof(s_boot_log_text[0]) * (size_t)(BOOT_LOG_MAX - 1));
    s_boot_log_n--;
  }

  lv_obj_t *row = lv_label_create(s_boot_log);
  lv_label_set_text(row, line);
  /* 18 号中文字体 + 黑色（成功行）；失败行整行告警红 */
  lv_obj_set_style_text_font(row, &lv_font_boot_cjk_18, LV_PART_MAIN);
  lv_obj_set_style_text_color(row, ok ? C_LOG_TEXT : C_ALERT, LV_PART_MAIN);
  lv_label_set_recolor(row, ok); /* 只有成功行需要给 ✅ 单独染色 */
  /* 固定宽度 + DOTS：万一某行超宽也只截断自己，不会换行挤乱列表
     （18 号字一行能放 ≈12 个全角字符，见 main.c 文案约定） */
  lv_label_set_long_mode(row, LV_LABEL_LONG_MODE_DOTS);
  lv_obj_set_width(row, BOOT_LOG_W - 2 * BOOT_LOG_PAD);
  lv_obj_set_style_text_align(row, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);

  s_boot_log_lines[s_boot_log_n] = row;
  snprintf(s_boot_log_text[s_boot_log_n], BOOT_LOG_TEXT_MAX, "%s", text);
  s_boot_log_n++;

  /* 先让 flex 算好新行坐标，再把它滚进视野 ⇒ 顶部旧行整体上移（终端式滚动） */
  lv_obj_update_layout(s_boot_log);
  lv_obj_scroll_to_view(row, LV_ANIM_ON);
  lvgl_port_unlock();
}

bool gui_boot_active(void) {
  return s_boot_active;
}

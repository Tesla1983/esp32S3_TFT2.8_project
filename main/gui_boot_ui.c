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
 *           s_boot_active / s_cache_boot_msg / s_shown_pct（原 s_cache_boot_pct）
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

/* ── 引导进度诊断开关（默认 0 = 不编译进固件）─────────────────────────────
   1 = 每次进度值**真正写进 lv_bar**时打一行串口（沿用 TAG "GUI"）：
         【诊断-进度】<旧值>% -> <新值>% src=<阶段文案 | tick>

   为什么需要这个开关：进度条是**纯视觉**输出，没有别的观测手段 ——
   哪个值、什么顺序写进去，只能靠它看见。
   2026-09-24 用户目视报"初始页进度条来回跳动"，正是靠这一行抓到
   `92% → 100% → 97% → 100%`，才把根因从"LVGL 动画"纠正到"两个值源 +
   收尾钳位"。⇒ 今后凡动进度相关逻辑（本文件 / boot_flow.c 的
   boot_push_progress / main.c 的引导看门狗），打开它跑一次、
   检查序列**单调不减**即可闭环。
   与 APP_PANIC_DRILL / APP_TWDT_STARVE_DRILL / APP_LCD_FAIL_DRILL 同一风格。 */
#define APP_BOOT_PROGRESS_TRACE 0 /* 交付值：0。本次修复已按上面的判据验完 */

static lv_obj_t *s_scr_boot;

static lv_obj_t *s_bar_boot;     /* 圆角进度条（lv_bar） */
static lv_obj_t *s_lbl_boot_pct; /* 百分比大字（26 号） */
static lv_obj_t *s_lbl_boot_msg; /* 当前阶段文案（14 号） */
static lv_obj_t *s_boot_log;     /* 初始化日志列表（可滚动、竖向 flex） */
static lv_obj_t *s_boot_log_lines[BOOT_LOG_MAX];              /* 日志行标签 */
static char s_boot_log_text[BOOT_LOG_MAX][BOOT_LOG_TEXT_MAX]; /* 行的纯文本 */
static uint8_t s_boot_log_n;     /* 当前日志行数 0..BOOT_LOG_MAX */
static bool s_boot_active;       /* true = 正在显示引导页 */


/* 进度条「已显示过的最大值」—— 单调不减的唯一真值（-1 = 尚未显示过）。
   🔴 为什么单独存一份而不是去读 lv_bar 的当前值：见 gui_boot_progress() 里
   的单调守卫说明（进度条语义上永不后退）。
   ⚠️ 本变量只在 lvgl_port_lock 内读写（跨任务共享：wifi_task 与 app_main 都会上报）。 */
static int32_t s_shown_pct = -1;
static char s_cache_boot_msg[24]; /* 引导页阶段文案（去重用；同样只在锁内读写） */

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
  lv_obj_set_scrollable(s_scr_boot, false);

  lv_obj_t *title = gui_add_label(s_scr_boot, "ATTITUDE SENSOR",
                                  &lv_font_montserrat_20, C_TEXT);
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, BOOT_TITLE_Y);

  lv_obj_t *subtitle = gui_add_label(s_scr_boot, "ESP32-S3 / SENSOR INIT",
                                     &lv_font_montserrat_14, C_DIM);
  lv_obj_align(subtitle, LV_ALIGN_TOP_MID, 0, BOOT_TITLE_Y + BOOT_SUB_DY);

  /* 圆角胶囊进度条：track = C_PANEL + 1px 边框，indicator = C_SENSOR_GREEN
     （#00FF00 亮绿 —— 与 ② 页的时间/温湿度读数同色，全工程"亮绿 = 进行中
     /数值"的视觉语言统一；2026-09-24 用户要求填充色统一为亮绿色），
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
  lv_obj_set_style_bg_color(s_bar_boot, C_SENSOR_GREEN, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(s_bar_boot, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_radius(s_bar_boot, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
  lv_obj_set_scrollable(s_bar_boot, false);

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

  /* 🔴 锁外**不做任何**共享状态判定 —— 判据全部搬进锁内。
     起因（2026-09-24 修「进度条来回跳动」时实测到）：本函数被两个任务调用
     （wifi_task 经 boot_flow_report、app_main 的引导看门狗），而节流缓存
     s_shown_pct / s_cache_boot_msg 原先在锁外读、锁内写 ⇒ 数据竞争。
     实测诊断日志里出现过 `69% -> 69%` 这种"旧值 == 新值却判定为已变化"的
     撕裂读数（另一个任务在这两步之间把缓存改掉了）。 */
  if (!lvgl_port_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本次引导进度(%u%%)", (unsigned)percent);
    return;
  }

  /* ── 单调守卫：进度条只前进，永不后退 ────────────────────────────────
     本条是"进度条来回跳动"的**兜底防线**（调用方已在 boot_flow 侧统一了口径，
     见 boot_flow.c 的 boot_push_progress()，这里是 UI 契约的最后一道）。
     为什么必须有：进度有多个来源，任何一次比当前值更小的上报（看门狗的时间
     下限回填、某环节重报小值、收尾钳位…）都会让条往回缩。实测到的典型是
     引导收尾时的 `100% → 97%`（看门狗把值硬钳到 97 再推一次）。
     ⇒ 低值只允许更新**阶段文案**，不许动进度值。 */
  const int32_t shown =
      ((int32_t)percent > s_shown_pct) ? (int32_t)percent : s_shown_pct;
  const bool pct_changed = (shown != s_shown_pct);
  const bool msg_changed = (status != NULL) &&
                           (strncmp(status, s_cache_boot_msg,
                                    sizeof(s_cache_boot_msg)) != 0);
  if (!pct_changed && !msg_changed) {
    lvgl_port_unlock();
    return; /* 值没变就不碰 LVGL（调用方可能每 100ms 上报同一进度） */
  }

  if (pct_changed) {
#if APP_BOOT_PROGRESS_TRACE
    /* 旧值在锁内读 ⇒ 不会出现"跨任务撕裂"读数（修前 s_shown_pct 在锁外读，
       诊断日志里出现过 `69% -> 69%` 这种"旧值==新值却判定为已变化"的行）。 */
    ESP_LOGW(TAG, "【诊断-进度】%d%% -> %d%% src=%s", (int)s_shown_pct,
             (int)shown, status ? status : "tick");
#endif
    /* 🔴 必须 LV_ANIM_OFF —— 这是"来回跳动"的第二个成因，源码级证据：
       `lv_bar.c` 的 lv_bar_set_value_with_anim() 在"动画未完成时再次设值"
       走的是 `anim_start = anim_end`（以上一次的**目标值**为起点），
       而默认主题给 bar 的动画时长是 200ms（lv_theme_default.c:393），
       远大于我们的 100ms 上报间隔 ⇒ 动画永远在半途被重置，绘制位置被
       反复"拽回"上一次的目标值 ⇒ 每拍可见一跳。
       关掉缓动不会让进度显得生硬：值的平滑性本来就由调用方按时间推进
       （引导看门狗每 100ms 精确 +3%），再叠一层缓动只会引入滞后与抖动。
       附带好处：进度条与百分比数字**严格同值**。 */
    s_shown_pct = shown;
    lv_bar_set_value(s_bar_boot, shown, LV_ANIM_OFF);
    char text[8];
    snprintf(text, sizeof(text), "%d%%", (int)shown);
    lv_label_set_text(s_lbl_boot_pct, text);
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

  /* 先让 flex 算好新行坐标，再把它滚进视野 ⇒ 顶部旧行整体上移（终端式滚动）。
     【2026-12-30 闪烁修复】改用 LV_ANIM_OFF：引导日志行往往几十~几百 ms 连发，
     LV_ANIM_ON 每次都会重启滚动动画，动画叠动画让整个日志区来回抖动/闪动；
     直接落位与终端滚屏一致，且不再占用 LVGL 动画定时器。 */
  lv_obj_update_layout(s_boot_log);
  lv_obj_scroll_to_view(row, LV_ANIM_OFF);
  lvgl_port_unlock();
}

bool gui_boot_active(void) {
  return s_boot_active;
}

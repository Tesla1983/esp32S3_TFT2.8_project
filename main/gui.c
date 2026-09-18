#include "gui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "lcd.h"
#include "lvgl.h"

/* 引导页中文日志字体（18 号思源黑体子集 + FontAwesome 的 LV_SYMBOL_OK 对勾
   字形）：由 tools/make_boot_font.py 生成 → main/fonts/lv_font_boot_cjk_18.c，
   已加进 main/CMakeLists.txt 的 SRCS。工程只启用了 Montserrat（既没有汉字也
   没有 U+2705 ✅ emoji 字形），引导页的中文行和行尾 ✅ 都必须用这个字体。 */
LV_FONT_DECLARE(lv_font_boot_cjk_18);

static const char *TAG = "GUI";

/* ── 版面常量（竖屏 240x320，单位 px） ── */
#define DIAL_SIZE 156   /* 姿态表盘（ADI）外框边长 */
#define DIAL_TOP 26     /* 表盘距屏幕顶部（状态栏之下） */
#define ANGLE_ROW_Y 192 /* 角度行（R/P/Y）y 坐标 */

/* ── 初始化引导页版面（240x320）──
   标题 / 副标题 / 圆角进度条 / 百分比 / 当前阶段 / 初始化日志列表，
   全部只读、无触摸交互。
   「初始化日志」是终端式滚动列表（竖向 flex）：新行追加到底部并滚入视野，
   旧行整体上移但不被覆盖（超过上限才丢最老一行）。
   第十七轮：日志行改成 **18 号黑色中文 + 行尾绿色 ✅**，并同时输出到串口
   （main.c 的 boot_log_line()）。18 号字的宽度是硬约束 —— 全角 18px / 半角
   约 9-10px，列表全宽 240（内边距 2）⇒ 一行约 12 个全角字，所以 main.c 里的
   文案按"器件名 + 就绪！"的短句写，数值细节（IP、chip_id、零偏…）留在串口。 */
#define BOOT_TITLE_Y 36  /* 标题距屏幕顶部 */
#define BOOT_SUB_DY 26   /* 副标题在标题下方偏移 */
#define BOOT_BAR_W 200   /* 进度条宽 */
#define BOOT_BAR_H 14    /* 进度条高（== 圆角半径 7，两端呈胶囊形） */
#define BOOT_BAR_Y 92    /* 进度条距屏幕顶部 */
#define BOOT_PCT_Y 108   /* 百分比大字距屏幕顶部 */
#define BOOT_MSG_Y 142   /* 当前阶段文案距屏幕顶部（18 号中文） */
#define BOOT_LOG_X 0     /* 日志列表距屏幕左边（全宽，给中文行留最长可用宽度） */
#define BOOT_LOG_Y 164   /* 日志列表距屏幕顶部 */
#define BOOT_LOG_W 240   /* 日志列表宽（占满屏宽：240 - 2*2 = 236px 内容宽） */
#define BOOT_LOG_H 156   /* 日志列表高（约 5 行 18 号字，超出部分竖向滚动） */
#define BOOT_LOG_PAD 2   /* 日志列表内边距 */
#define BOOT_LOG_TEXT_MAX 80 /* 单行日志缓冲（中文 3 字节/字 + 行尾 ✅ + 结束符） */
#define BOOT_LOG_MAX 14      /* 最多保留的日志行数（超出丢最老一行）。
                                当前开机实际上报 13 行：LCD / PSRAM / GUI / 任务 /
                                I2C / BMP280 / AHT20 / LSM6DS3 / 陀螺校准 /
                                WiFi / IP / NTP / 初始化完成（留 1 行余量） */

#define TILT_WARN_DEG 12.0f  /* 绿 -> 黄 阈值 */
#define TILT_ALERT_DEG 28.0f /* 黄 -> 红 阈值 */

/* ── ADI 表盘常量 ──
 * 结构：外框(case) 是普通 lv_obj（圆角 + 边框）；内部 150x150 的“天地球”
 * 用 lv_canvas 自绘（逐行 span 填充 + 少量光栅线），天地倾斜、俯仰梯、
 * 整圈刻度环、机翼符号、滚转指针都在同一缓冲里完成 —— 每帧只给 LVGL
 * 报一个脏矩形，不需要图层/对象旋转，也不依赖任何图片资源。
 * 注意 LVGL 角度约定：0° = 3 点钟方向，角度增大 = 顺时针（lv_arc/lv_scale 同）。 */
#define DIAL_PX 150             /* 自绘画布边长（= DIAL_SIZE - 2*DIAL_INSET） */
#define DIAL_INSET 3            /* 外框边框与画布间距 */
#define DIAL_RADIUS 14          /* 外框圆角 */
#define DIAL_MASK_RADIUS 11     /* 画布内圆角遮罩半径（否则天地会糊到角上） */
#define DIAL_PX_PER_DEG 1.0f    /* 俯仰比例：1 px / 1°，±60° 可见 */
#define DIAL_ROLL_SIGN (-1.0f)  /* 滚转方向：实机目视不对就翻这个符号 */
#define DIAL_TICK_R_OUT 73      /* 刻度环外半径 */
#define DIAL_TICK_R_IN_MINOR 69 /* 次刻度内半径（每 10°） */
#define DIAL_TICK_R_IN_MAJOR 65 /* 主刻度内半径（每 30°） */
#define DIAL_TICK_STEP_DEG 10   /* 刻度步长（整圈 360°，无缺口） */
#define DIAL_LADDER_STEP_DEG 10 /* 俯仰梯步长 */
#define DIAL_LADDER_MAX_DEG 60  /* 俯仰梯最大绘制角度 */
#define DIAL_LADDER_HALF 24     /* 梯线单侧长度 */
#define DIAL_LADDER_GAP 6       /* 梯线中间缺口（给机翼符号让位） */
#define DIAL_LADDER_LABEL_N 6   /* 带数字的梯线数量：±10 / ±20 / ±30 */
#define DIAL_POINTER_R0 12      /* 滚转指针起始半径 */
#define DIAL_POINTER_R1 62      /* 滚转指针终止半径 */
#define DIAL_LADDER_LBL_W 22    /* 俯仰梯数字标签固定宽（文本水平居中） */
#define DIAL_LADDER_LBL_H 16    /* 俯仰梯数字标签固定高（= 14 号字体行高） */
#define DIAL_WING_HALF 30       /* 机翼符号半宽 */
#define DIAL_WING_DROP 6        /* 机翼端头下折长度 */

/* ── 配色 ── */
#define C_BG lv_color_hex(0x0B0F14)
#define C_PANEL lv_color_hex(0x151B22)
#define C_LINE lv_color_hex(0x30363D)
#define C_TEXT lv_color_hex(0xE6EDF3)
#define C_DIM lv_color_hex(0x7D8590)
#define C_OK lv_color_hex(0x2ECC71)
#define C_WARN lv_color_hex(0xF1C40F)
#define C_ALERT lv_color_hex(0xE74C3C)
#define C_ACCENT lv_color_hex(0x58A6FF)
/* 传感器读数专用亮绿（用户指定 #00FF00，比 C_OK 更亮更饱和）：
   只用于温度 / 湿度 / 气压三张卡片的文字，勿扩散到其它标签。 */
#define C_SENSOR_GREEN lv_color_hex(0x00FF00)

/* ── 引导页中文日志配色（用户指定：18 号、黑色）──
   引导页底色是深色（C_BG 0x0B0F14），黑字直接放上去完全看不见 ⇒ 日志列表做成
   一块"浅色终端卡片"（近白底 + 黑字）。行尾 ✅ 也用深绿（纯 #00FF00 在白底上
   发飘看不清），失败行仍是 C_ALERT 红。
   想换回深色底浅字（黑字不可读，等于取消"黑色"要求）把 BOOT_LOG_DARK_STYLE
   改成 1 即可：底色/文字/对勾三处一起切。 */
#define BOOT_LOG_DARK_STYLE 0
#if BOOT_LOG_DARK_STYLE
#define C_LOG_BG C_PANEL
#define C_LOG_LINE C_LINE
#define C_LOG_TEXT C_TEXT
#define BOOT_LOG_OK_RGB "00FF00" /* recolor 用：#RRGGBB 形式，不带 0x */
#else
#define C_LOG_BG lv_color_hex(0xF4F6F8)
#define C_LOG_LINE lv_color_hex(0xC9D1D9)
#define C_LOG_TEXT lv_color_hex(0x000000)
#define BOOT_LOG_OK_RGB "0B8A3D"
#endif

/* ── ADI 专用配色（参考图：上半天空蓝、下半地面棕） ── */
#define C_SKY lv_color_hex(0x2E7BD6)
#define C_GND lv_color_hex(0x8B5A2B)
#define C_HORIZON lv_color_hex(0xE6EDF3)
#define C_TICK lv_color_hex(0xCFD8E3)
#define C_LADDER lv_color_hex(0xB8C2CC)

/* ── 屏幕 / 引导页句柄 ──
   双屏结构：s_scr_boot（初始化进度页）→ s_scr_main（姿态仪主界面）。
   引导期间主页面只是“不是活动屏幕”，LVGL 不会渲染它
   （invalidate_area_core() 对非活动/非前一层屏幕直接返回），
   所以引导页的进度条动画与主页面数据更新互不干扰。 */
static lv_obj_t *s_scr_boot;
static lv_obj_t *s_scr_main;
static lv_obj_t *s_bar_boot;     /* 圆角进度条（lv_bar） */
static lv_obj_t *s_lbl_boot_pct; /* 百分比大字（26 号） */
static lv_obj_t *s_lbl_boot_msg; /* 当前阶段文案（14 号） */
static lv_obj_t *s_boot_log;     /* 初始化日志列表（可滚动、竖向 flex） */
static lv_obj_t *s_boot_log_lines[BOOT_LOG_MAX];              /* 日志行标签 */
static char s_boot_log_text[BOOT_LOG_MAX][BOOT_LOG_TEXT_MAX]; /* 行的纯文本 */
static uint8_t s_boot_log_n;     /* 当前日志行数 0..BOOT_LOG_MAX */
static bool s_boot_active;       /* true = 正在显示引导页 */

/* ── UI 句柄 ── */
static lv_display_t *s_disp;
static lv_obj_t *s_dial_case;   /* ADI 外框（圆角方框 + 边框） */
static lv_obj_t *s_dial_canvas; /* ADI 自绘画布（天地/刻度/符号/指针） */
static uint16_t *s_dial_buf;    /* 画布像素缓冲（RGB565，PSRAM；NULL = 不可用） */
static lv_obj_t *s_ladder_lbl[DIAL_LADDER_LABEL_N]; /* 俯仰梯数字（文本固定） */
static int32_t s_ladder_deg[DIAL_LADDER_LABEL_N];   /* 每个标签对应的俯仰角 */
static lv_obj_t *s_lbl_roll;
static lv_obj_t *s_lbl_pitch;
static lv_obj_t *s_lbl_yaw;
static lv_obj_t *s_lbl_wifi;
static lv_obj_t *s_lbl_clock;
static lv_obj_t *s_lbl_temp;
static lv_obj_t *s_lbl_hum;
static lv_obj_t *s_lbl_press;
static lv_obj_t *s_lbl_uptime; /* 气压卡内右侧：开机时长 MM:SS */
static lv_obj_t *s_lbl_gyro;

/* ── 更新节流缓存：数值未变就不碰 LVGL（省渲染时间、避免闪烁） ── */
static int32_t s_cache_roll10 = INT32_MIN;
static int32_t s_cache_pitch10 = INT32_MIN;
static int32_t s_cache_yaw10 = INT32_MIN;
static int32_t s_cache_dial_roll20 = INT32_MIN; /* 表盘：roll 量化到 0.5° */
static int32_t s_cache_dial_pitch20 = INT32_MIN;
static int32_t s_cache_dial_valid = -1; /* -1 未绘 / 0 数据无效 / 1 有效 */
static int32_t s_cache_rssi = INT32_MIN;
static bool s_cache_wifi;
static int32_t s_cache_uptime_s = -1; /* 开机秒数：进节流键，保证秒数每秒都刷新 */
static int32_t s_cache_temp10 = INT32_MIN;
static int32_t s_cache_hum10 = INT32_MIN;
static int32_t s_cache_press10 = INT32_MIN;
static int32_t s_cache_gx10 = INT32_MIN;
static int32_t s_cache_gy10 = INT32_MIN;
static int32_t s_cache_gz10 = INT32_MIN;
static int32_t s_cache_rate = -1;
static int32_t s_cache_hhmm = -1;   /* 右上角时间：hour*60+minute，-1 = 未同步 */
static int32_t s_cache_boot_pct = -1; /* 引导页进度：百分比 */
static char s_cache_boot_msg[24];     /* 引导页进度：阶段文案 */

/** 建“纯色卡片”：清掉 LVGL 默认样式后再自己画背景/边框/圆角。 */
static lv_obj_t *gui_add_panel(lv_obj_t *parent, int32_t x, int32_t y,
                               int32_t w, int32_t h, lv_color_t bg) {
  lv_obj_t *panel = lv_obj_create(parent);
  lv_obj_remove_style_all(panel);
  lv_obj_set_pos(panel, x, y);
  lv_obj_set_size(panel, w, h);
  lv_obj_set_style_bg_color(panel, bg, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(panel, 6, LV_PART_MAIN);
  lv_obj_set_style_border_width(panel, 1, LV_PART_MAIN);
  lv_obj_set_style_border_color(panel, C_LINE, LV_PART_MAIN);
  lv_obj_set_style_pad_all(panel, 0, LV_PART_MAIN);
  lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
  return panel;
}

/** 建标签（字体/颜色一次到位）。
 *  注意：颜色**必须**用形参 color —— 这里曾经写死成亮绿色 LABEL_COLOR_GREEN，
 *  调用方传的颜色被静默忽略（未使用的形参编译器不报警），是显示不正常的根源。 */
static lv_obj_t *gui_add_label(lv_obj_t *parent, const char *text,
                               const lv_font_t *font, lv_color_t color) {
  lv_obj_t *label = lv_label_create(parent);
  lv_label_set_text(label, text);
  lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
  lv_obj_set_style_text_color(label, color, LV_PART_MAIN);
  return label;
}

/** 顶部状态栏：左 WiFi/RSSI，右 = IMU 实测采样率 + NTP 北京时间（24 小时制）。
    开机时长已移到气压卡内右侧（见 gui_create_cards），不再占用状态栏。 */
static void gui_create_statusbar(lv_obj_t *root) {
  lv_obj_t *bar = gui_add_panel(root, 0, 0, LCD_H_RES, 22, C_PANEL);
  lv_obj_set_style_radius(bar, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);

  s_lbl_wifi = gui_add_label(bar, "WIFI --", &lv_font_montserrat_14, C_DIM);
  lv_obj_align(s_lbl_wifi, LV_ALIGN_LEFT_MID, 6, 0);

  s_lbl_clock = gui_add_label(bar, "IMU --Hz --:--", &lv_font_montserrat_14,
                              C_DIM);
  lv_obj_align(s_lbl_clock, LV_ALIGN_RIGHT_MID, -6, 0);
}

/* ══════════ ADI 表盘自绘内核 ══════════
 * 画布是 150x150 的 RGB565 缓冲，坐标原点在画布左上角（与外框/屏幕无关）。
 * 下面这些函数都是同步的纯内存写，调用方必须已经持有 LVGL 锁；内容改完后
 * 只需 lv_obj_invalidate() 一次，LVGL 就按一个脏矩形渲染并刷到屏幕上。 */

static lv_color_t gui_tilt_color(float tilt_deg); /* 定义在后面，这里先声明 */
static float gui_clampf(float v, float lo, float hi);

static inline uint16_t gui_d16(lv_color_t c) { return lv_color_to_u16(c); }

/** 写一个像素（越界自动丢弃）。 */
static void gui_dput(int32_t x, int32_t y, uint16_t c) {
  if (x < 0 || y < 0 || x >= DIAL_PX || y >= DIAL_PX) {
    return;
  }
  s_dial_buf[(size_t)y * DIAL_PX + (size_t)x] = c;
}

/** 行内水平填充 [x0,x1]：自动排序、自动裁剪到画布内。 */
static void gui_dspan(int32_t y, int32_t x0, int32_t x1, uint16_t c) {
  if (s_dial_buf == NULL || y < 0 || y >= DIAL_PX || x1 < 0 ||
      x0 > DIAL_PX - 1) {
    return;
  }
  if (x0 > x1) {
    const int32_t t = x0;
    x0 = x1;
    x1 = t;
  }
  if (x0 < 0) {
    x0 = 0;
  }
  if (x1 > DIAL_PX - 1) {
    x1 = DIAL_PX - 1;
  }
  uint16_t *p = &s_dial_buf[(size_t)y * DIAL_PX + (size_t)x0];
  for (int32_t x = x0; x <= x1; x++) {
    *p++ = c;
  }
}

/** 第 y 行被圆角遮罩允许的 x 范围；圆角之外的像素留给外框底色。 */
static void gui_dmask_row(int32_t y, int32_t *x_lo, int32_t *x_hi) {
  const int32_t r = DIAL_MASK_RADIUS;
  int32_t dy = 0; /* 到最近圆角圆心的垂直距离 */
  if (y < r) {
    dy = r - y;
  } else if (y >= DIAL_PX - r) {
    dy = y - (DIAL_PX - 1 - r);
  }
  *x_lo = 0;
  *x_hi = DIAL_PX - 1;
  if (dy > 0) {
    const int32_t inset = r - (int32_t)sqrtf((float)(r * r - dy * dy));
    *x_lo = inset;
    *x_hi = DIAL_PX - 1 - inset;
  }
}

/** 粗线光栅化：Bresenham + w×w 方笔（w = 1..3），越界自动裁剪。 */
static void gui_dline(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                      uint16_t c, int32_t w) {
  if (s_dial_buf == NULL || w < 1) {
    return;
  }
  const int32_t half = w / 2;
  int32_t dx = LV_ABS(x1 - x0);
  int32_t dy = -LV_ABS(y1 - y0);
  const int32_t sx = (x0 < x1) ? 1 : -1;
  const int32_t sy = (y0 < y1) ? 1 : -1;
  int32_t err = dx + dy;
  for (;;) {
    for (int32_t oy = -half; oy < w - half; oy++) {
      for (int32_t ox = -half; ox < w - half; ox++) {
        gui_dput(x0 + ox, y0 + oy, c);
      }
    }
    if (x0 == x1 && y0 == y1) {
      break;
    }
    const int32_t e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

/** 姿态表盘（ADI）：自绘天地 + 俯仰梯 + 整圈刻度环 + 机翼符号 + 滚转指针。 */
/* ══════════ ADI 表盘绘制 ══════════ */

/** 申请画布缓冲（45 KB）：优先 PSRAM，失败退化到内部堆。 */
static bool gui_dial_alloc(void) {
  if (s_dial_buf != NULL) {
    return true;
  }
  const size_t bytes = (size_t)DIAL_PX * (size_t)DIAL_PX * sizeof(uint16_t);
  s_dial_buf = (uint16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  if (s_dial_buf == NULL) {
    ESP_LOGW(TAG, "PSRAM 不足，ADI 画布退化到内部堆（%u B）", (unsigned)bytes);
    s_dial_buf = (uint16_t *)heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
  }
  if (s_dial_buf == NULL) {
    ESP_LOGE(TAG, "ADI 画布分配失败（%u B），表盘只保留外框", (unsigned)bytes);
    return false;
  }
  ESP_LOGI(TAG, "ADI 画布 %dx%d RGB565 = %u B", DIAL_PX, DIAL_PX,
           (unsigned)bytes);
  return true;
}

/** 把俯仰梯数字摆到对应梯线的外侧端点：文字保持水平（不跟着天地转），
 *  位置随球面旋转 + 平移，跑出窗口就隐藏。 */
static void gui_dial_place_labels(float roll_deg, float pitch_deg) {
  if (s_ladder_lbl[0] == NULL) {
    return;
  }
  const float deg2rad = 0.017453292519943295f;
  const float cx = (float)(DIAL_PX - 1) * 0.5f;
  const float cy = (float)(DIAL_PX - 1) * 0.5f;
  const float phi = DIAL_ROLL_SIGN * roll_deg * deg2rad;
  const float sf = sinf(phi); /* 球面“上”方向 = (sf, -cf) */
  const float cf = cosf(phi); /* 球面“右”方向 = (cf,  sf) */
  const float off_y = pitch_deg * DIAL_PX_PER_DEG; /* 与 gui_adi_render 保持一致 */
  for (int32_t i = 0; i < DIAL_LADDER_LABEL_N; i++) {
    const float len = (float)s_ladder_deg[i] * DIAL_PX_PER_DEG;
    /* 梯线中心 → 沿球面“右”方向外移到线端外侧 8px */
    const float px = cx + len * sf - (DIAL_LADDER_HALF + 8.0f) * cf;
    const float py = cy + off_y - len * cf - (DIAL_LADDER_HALF + 8.0f) * sf;
    const float dx = px - cx;
    const float dy = py - cy;
    if (sqrtf(dx * dx + dy * dy) > 66.0f) { /* 贴住刻度环/窗口外就不显示 */
      lv_obj_add_flag(s_ladder_lbl[i], LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_remove_flag(s_ladder_lbl[i], LV_OBJ_FLAG_HIDDEN);
    /* 标签父对象是外框，画布在外框里内缩了 DIAL_INSET，坐标要补回来 */
    lv_obj_set_pos(s_ladder_lbl[i],
                   (int32_t)lroundf(px + (float)DIAL_INSET) -
                       DIAL_LADDER_LBL_W / 2,
                   (int32_t)lroundf(py + (float)DIAL_INSET) -
                       DIAL_LADDER_LBL_H / 2);
  }
}

/** 重绘整帧 ADI：天地 → 地平线 → 俯仰梯 → 刻度环 → 顶部索引 → 机翼符号 → 滚转指针。
 *  roll/pitch 为角度制；valid=false 时机翼符号与指针变灰（表示数据无效）。 */
static void gui_adi_render(float roll_deg, float pitch_deg, bool valid) {
  if (s_dial_buf == NULL) {
    return;
  }
  const float deg2rad = 0.017453292519943295f;
  const float cx = (float)(DIAL_PX - 1) * 0.5f; /* 画布中心 */
  const float cy = (float)(DIAL_PX - 1) * 0.5f;
  /* 球面姿态：roll 让天地绕视轴转，pitch 让地平线整体平移（1 px / 1°） */
  const float phi = DIAL_ROLL_SIGN * roll_deg * deg2rad;
  const float sf = sinf(phi);
  const float cf = cosf(phi);
  const float off_y = pitch_deg * DIAL_PX_PER_DEG; /* 抬头(pitch>0) → 地平线下移(y 变大) */
  const float ux = sf, uy = -cf; /* 球面“上”方向：指向天顶 */
  const float rx = cf, ry = sf;  /* 球面“右”方向：沿地平线向右 */
  const uint16_t c_sky = gui_d16(C_SKY);
  const uint16_t c_gnd = gui_d16(C_GND);
  const uint16_t c_out = gui_d16(C_PANEL); /* 圆角外的底色 = 外框底色 */
  const uint16_t c_hor = gui_d16(C_HORIZON);
  const uint16_t c_tick = gui_d16(C_TICK);
  const uint16_t c_lad = gui_d16(C_LADDER);
  const uint16_t c_txt = gui_d16(C_TEXT);
  const uint16_t c_sym =
      gui_d16(valid ? gui_tilt_color(sqrtf(roll_deg * roll_deg +
                                           pitch_deg * pitch_deg))
                    : C_DIM);
  const int32_t cxi = DIAL_PX / 2; /* 整数中心，给机翼符号/索引用 */
  const int32_t cyi = DIAL_PX / 2;

  /* ── 1) 天/地填充 ──
   * 球面“上”坐标 s(x) = (x-cx)·sinφ - dy·cosφ（dy = y-cy-地平线偏移）；
   * s > 0 为天。s(x) 对 x 是线性的，所以每行最多两个 span。 */
  for (int32_t y = 0; y < DIAL_PX; y++) {
    int32_t x_lo, x_hi;
    gui_dmask_row(y, &x_lo, &x_hi);
    const float dy = (float)y - cy - off_y;
    const float s0 = ((float)x_lo - cx) * sf - dy * cf;
    const float s1 = ((float)x_hi - cx) * sf - dy * cf;
    if (s0 > 0.0f && s1 > 0.0f) {
      gui_dspan(y, x_lo, x_hi, c_sky);
    } else if (s0 <= 0.0f && s1 <= 0.0f) {
      gui_dspan(y, x_lo, x_hi, c_gnd);
    } else {
      /* 该行被地平线切成两段：s(x)=0 → x = cx + dy·cosφ/sinφ */
      const float xf = gui_clampf(cx + dy * cf / sf, -1000.0f, 1000.0f);
      const int32_t xc = (int32_t)lroundf(xf);
      if (s0 > 0.0f) { /* 左天右地 */
        gui_dspan(y, x_lo, xc, c_sky);
        gui_dspan(y, xc + 1, x_hi, c_gnd);
      } else { /* 左地右天 */
        gui_dspan(y, x_lo, xc, c_gnd);
        gui_dspan(y, xc + 1, x_hi, c_sky);
      }
    }
    /* 圆角外复位成外框底色，避免残留上一帧的像素 */
    gui_dspan(y, 0, x_lo - 1, c_out);
    gui_dspan(y, x_hi + 1, DIAL_PX - 1, c_out);
  }

  /* ── 2) 地平线：过 (cx, cy+off_y) 沿球面“右”方向的白色 2px 线 ── */
  gui_dline((int32_t)lroundf(cx - 110.0f * rx),
            (int32_t)lroundf(cy + off_y - 110.0f * ry),
            (int32_t)lroundf(cx + 110.0f * rx),
            (int32_t)lroundf(cy + off_y + 110.0f * ry), c_hor, 2);

  /* ── 3) 俯仰梯：每 10° 一条，中心留缺口、两端带小竖线 ── */
  for (int32_t p = -DIAL_LADDER_MAX_DEG; p <= DIAL_LADDER_MAX_DEG;
       p += DIAL_LADDER_STEP_DEG) {
    if (p == 0) {
      continue; /* 0° 就是地平线本身 */
    }
    const float len = (float)p * DIAL_PX_PER_DEG; /* 相对地平线的球面高度 */
    const float bx = cx + len * ux;
    const float by = cy + off_y + len * uy;
    const float cap = (p > 0) ? 5.0f : -5.0f; /* 端头竖线朝外 */
    for (int32_t side = 0; side < 2; side++) {
      const float sgn = (side == 0) ? -1.0f : 1.0f;
      const float ox = sgn * DIAL_LADDER_HALF * rx;
      const float oy = sgn * DIAL_LADDER_HALF * ry;
      const int32_t ex = (int32_t)lroundf(bx + ox);
      const int32_t ey = (int32_t)lroundf(by + oy);
      gui_dline((int32_t)lroundf(bx + sgn * DIAL_LADDER_GAP * rx),
                (int32_t)lroundf(by + sgn * DIAL_LADDER_GAP * ry), ex, ey, c_lad,
                2);
      gui_dline(ex, ey, (int32_t)lroundf(bx + ox + cap * ux),
                (int32_t)lroundf(by + oy + cap * uy), c_lad, 2);
    }
  }

  /* ── 4) 整圈刻度环：每 10° 一格，每 30° 一格加长（0° 在 12 点钟，顺时针） ── */
  for (int32_t a = 0; a < 360; a += DIAL_TICK_STEP_DEG) {
    const float rad = (float)a * deg2rad;
    const float tx = sinf(rad); /* a=0 → (0,-1)：指向正上 */
    const float ty = -cosf(rad);
    const bool major = ((a % 30) == 0);
    const int32_t r_in = major ? DIAL_TICK_R_IN_MAJOR : DIAL_TICK_R_IN_MINOR;
    gui_dline((int32_t)lroundf(cx + (float)r_in * tx),
              (int32_t)lroundf(cy + (float)r_in * ty),
              (int32_t)lroundf(cx + (float)DIAL_TICK_R_OUT * tx),
              (int32_t)lroundf(cy + (float)DIAL_TICK_R_OUT * ty), c_tick,
              major ? 2 : 1);
  }

  /* ── 5) 顶部固定索引（▼，尖朝下指向滚转指针） ── */
  gui_dline(cxi - 6, cyi - 63, cxi, cyi - 53, c_txt, 2);
  gui_dline(cxi + 6, cyi - 63, cxi, cyi - 53, c_txt, 2);

  /* ── 6) 机翼符号：固定水平不跟天地转，颜色 = 倾角等级（绿/黄/红/灰） ──
   *  想要更接近字母 W 的造型，把下面 4 行换成两组斜线即可：
   *  gui_dline(cxi-30, cyi+6, cxi-15, cyi, c_sym, 3);
   *  gui_dline(cxi-15, cyi, cxi,    cyi+6, c_sym, 3);
   *  gui_dline(cxi,    cyi+6, cxi+15, cyi, c_sym, 3);
   *  gui_dline(cxi+15, cyi, cxi+30, cyi+6, c_sym, 3);  */
  gui_dline(cxi - DIAL_WING_HALF, cyi, cxi + DIAL_WING_HALF, cyi, c_sym, 3);
  gui_dline(cxi - DIAL_WING_HALF, cyi, cxi - DIAL_WING_HALF,
            cyi + DIAL_WING_DROP, c_sym, 3);
  gui_dline(cxi + DIAL_WING_HALF, cyi, cxi + DIAL_WING_HALF,
            cyi + DIAL_WING_DROP, c_sym, 3);
  gui_dline(cxi, cyi, cxi, cyi, c_sym, 3); /* 中心方块 */

  /* ── 7) 滚转指针：沿球面“上”方向从中心指向顶部索引 ── */
  gui_dline((int32_t)lroundf(cx + (float)DIAL_POINTER_R0 * ux),
            (int32_t)lroundf(cy + (float)DIAL_POINTER_R0 * uy),
            (int32_t)lroundf(cx + (float)DIAL_POINTER_R1 * ux),
            (int32_t)lroundf(cy + (float)DIAL_POINTER_R1 * uy),
            valid ? c_txt : gui_d16(C_DIM), 3);
}

static void gui_create_dial(lv_obj_t *root) {
  /* 外框：圆角方框，尺寸/位置与旧版完全一致（156x156，顶部居中） */
  s_dial_case = lv_obj_create(root);
  lv_obj_remove_style_all(s_dial_case);
  lv_obj_set_size(s_dial_case, DIAL_SIZE, DIAL_SIZE);
  lv_obj_align(s_dial_case, LV_ALIGN_TOP_MID, 0, DIAL_TOP);
  lv_obj_set_style_bg_color(s_dial_case, C_PANEL, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_dial_case, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(s_dial_case, DIAL_RADIUS, LV_PART_MAIN);
  lv_obj_set_style_border_width(s_dial_case, DIAL_INSET, LV_PART_MAIN);
  lv_obj_set_style_border_color(s_dial_case, C_LINE, LV_PART_MAIN);
  lv_obj_set_style_pad_all(s_dial_case, 0, LV_PART_MAIN);
  lv_obj_remove_flag(s_dial_case, LV_OBJ_FLAG_SCROLLABLE);

  if (!gui_dial_alloc()) {
    return; /* 缓冲没拿到：只留外框，其它面板不受影响 */
  }

  /* 自绘画布：150x150，居中 = 内缩 DIAL_INSET，正好盖住边框内沿 */
  s_dial_canvas = lv_canvas_create(s_dial_case);
  lv_obj_remove_style_all(s_dial_canvas);
  lv_obj_set_size(s_dial_canvas, DIAL_PX, DIAL_PX);
  lv_obj_center(s_dial_canvas);
  lv_obj_remove_flag(s_dial_canvas, LV_OBJ_FLAG_SCROLLABLE);
  lv_canvas_set_buffer(s_dial_canvas, s_dial_buf, DIAL_PX, DIAL_PX,
                       LV_COLOR_FORMAT_RGB565);

  /* 俯仰梯数字：文本固定（±10/±20/±30），只有位置随姿态更新 */
  static const int32_t ladder_deg[DIAL_LADDER_LABEL_N] = {-30, -20, -10,
                                                          10,  20,  30};
  static const char *ladder_txt[DIAL_LADDER_LABEL_N] = {"30", "20", "10",
                                                        "10", "20", "30"};
  for (int32_t i = 0; i < DIAL_LADDER_LABEL_N; i++) {
    s_ladder_deg[i] = ladder_deg[i];
    s_ladder_lbl[i] = gui_add_label(s_dial_case, ladder_txt[i],
                                    &lv_font_montserrat_14, C_TEXT);
    lv_obj_set_size(s_ladder_lbl[i], DIAL_LADDER_LBL_W, DIAL_LADDER_LBL_H);
    lv_obj_set_style_text_align(s_ladder_lbl[i], LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ladder_lbl[i], 0, LV_PART_MAIN);
  }

  /* 开机先画一帧中性画面（数据未就绪 → 机翼符号/指针为灰） */
  gui_adi_render(0.0f, 0.0f, false);
  gui_dial_place_labels(0.0f, 0.0f);
  s_cache_dial_roll20 = 0;
  s_cache_dial_pitch20 = 0;
  s_cache_dial_valid = 0;
  lv_obj_invalidate(s_dial_canvas);
}

/** 角度行 + 环境数据卡 + 陀螺仪行。 */
static void gui_create_cards(lv_obj_t *root) {
  /* 角度行：滚转 / 俯仰 / 航向（航向为 6 轴积分，会缓慢漂移）。
     三列完全同色同格式（C_TEXT + "+000.0"），列位 8/86/168 —— 不要单独弱化某一列。 */
  s_lbl_roll = gui_add_label(root, "R +000.0", &lv_font_montserrat_20, C_TEXT);
  lv_obj_set_pos(s_lbl_roll, 8, ANGLE_ROW_Y);

  s_lbl_pitch = gui_add_label(root, "P +000.0", &lv_font_montserrat_20, C_TEXT);
  lv_obj_set_pos(s_lbl_pitch, 86, ANGLE_ROW_Y);

  s_lbl_yaw = gui_add_label(root, "Y +000.0", &lv_font_montserrat_20, C_TEXT);
  lv_obj_set_pos(s_lbl_yaw, 168, ANGLE_ROW_Y);

  /* AHT20：温度卡 + 湿度卡
     温度 / 湿度 / 气压三张卡片的文字统一 C_SENSOR_GREEN（0x00FF00 亮绿，用户指定） */
  lv_obj_t *card_temp = gui_add_panel(root, 6, 212, 110, 52, C_PANEL);
  lv_obj_t *t_title = gui_add_label(card_temp, "TEMP", &lv_font_montserrat_14,
                                    C_SENSOR_GREEN);
  lv_obj_set_pos(t_title, 6, 2);
  s_lbl_temp = gui_add_label(card_temp, "--.-C", &lv_font_montserrat_20,
                             C_SENSOR_GREEN);
  lv_obj_set_pos(s_lbl_temp, 6, 22);

  lv_obj_t *card_hum = gui_add_panel(root, 124, 212, 110, 52, C_PANEL);
  lv_obj_t *h_title = gui_add_label(card_hum, "HUM", &lv_font_montserrat_14,
                                    C_SENSOR_GREEN);
  lv_obj_set_pos(h_title, 6, 2);
  s_lbl_hum = gui_add_label(card_hum, "--.-%", &lv_font_montserrat_20,
                            C_SENSOR_GREEN);
  lv_obj_set_pos(s_lbl_hum, 6, 22);

  /* BMP280：气压卡（单行） */
  lv_obj_t *card_press = gui_add_panel(root, 6, 268, 228, 26, C_PANEL);
  s_lbl_press = gui_add_label(card_press, "P ---.- kPa",
                              &lv_font_montserrat_14, C_SENSOR_GREEN);
  lv_obj_align(s_lbl_press, LV_ALIGN_LEFT_MID, 6, 0);

  /* 开机时长放进同一张气压卡的内侧右边：同字体同色（卡片文字统一亮绿）。
     字宽实测（montserrat_14）："P 98.5 kPa" = 73.6 px、"03:12" = 33.8 px，
     卡片宽 228 px ⇒ 两标签间距 ≥ 108 px（100 分钟时 "100:00" = 45.6 px，
     间距仍 ≥ 96 px），任何取值都不会重叠。 */
  s_lbl_uptime = gui_add_label(card_press, "00:00", &lv_font_montserrat_14,
                               C_SENSOR_GREEN);
  lv_obj_align(s_lbl_uptime, LV_ALIGN_RIGHT_MID, -6, 0);

  /* 底部：陀螺仪三轴角速度（dps） */
  s_lbl_gyro = gui_add_label(root, "G X +0.0 Y +0.0 Z +0.0 dps",
                             &lv_font_montserrat_14, C_DIM);
  lv_obj_set_pos(s_lbl_gyro, 8, 296);
}

/** 初始化引导页：标题 + 圆角百分比进度条 + 当前阶段 + 初始化日志列表
    （必须在 lvgl_port_lock 内调用）。
    进度由 main.c 的 boot_report()/看门狗上报（gui_boot_progress），
    初始化结论由 main.c 的 boot_log_line() 上报（gui_boot_log），这里只管版面。 */
static void gui_create_boot_ui(void) {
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

/** 姿态仪主界面：状态栏 + ADI 表盘 + 角度行 + 环境三卡 + 陀螺行
    （必须在 lvgl_port_lock 内调用；引导期间只创建不加载）。 */
static void gui_create_main_ui(void) {
  s_scr_main = lv_obj_create(NULL);
  lv_obj_t *root = s_scr_main;
  lv_obj_set_style_bg_color(root, C_BG, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);

  gui_create_statusbar(root);
  gui_create_dial(root);
  gui_create_cards(root);
}

esp_err_t gui_init(void) {
  if (lcd_get_panel() == NULL || lcd_get_io() == NULL) {
    ESP_LOGE(TAG, "lcd_init() 尚未完成，无法挂载 LVGL 显示");
    return ESP_ERR_INVALID_STATE;
  }
  if (s_disp != NULL) {
    ESP_LOGW(TAG, "gui_init() 已执行过，忽略本次调用");
    return ESP_OK;
  }

  const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
  ESP_RETURN_ON_ERROR(lvgl_port_init(&port_cfg), TAG, "lvgl_port_init 失败");

  const lvgl_port_display_cfg_t display_cfg = {
      .io_handle = lcd_get_io(),
      .panel_handle = lcd_get_panel(),
      /* buffer_size 单位是“像素”，必须与 lcd.c 的 SPI max_transfer_sz 同一个分块 */
      .buffer_size = LCD_H_RES * LCD_DRAW_BUFF_LINES,
      .double_buffer = true,
      .hres = LCD_H_RES,
      .vres = LCD_V_RES,
      .monochrome = false,
      .color_format = LV_COLOR_FORMAT_RGB565,
      .rotation =
          {
              .swap_xy = LCD_SWAP_XY,
              .mirror_x = LCD_MIRROR_X,
              .mirror_y = LCD_MIRROR_Y,
          },
      .flags =
          {
              .buff_dma = true,
              .swap_bytes = true,
          },
  };

  s_disp = lvgl_port_add_disp(&display_cfg);
  if (s_disp == NULL) {
    ESP_LOGE(TAG, "lvgl_port_add_disp 失败");
    return ESP_FAIL;
  }

  /* 超时不用 0：LVGL 任务刚启动时可能短暂持锁 */
  if (!lvgl_port_lock(1000)) {
    ESP_LOGE(TAG, "等待 LVGL 锁超时，界面未创建");
    return ESP_ERR_TIMEOUT;
  }
  /* 引导页先加载（主页面同时创建好但不显示）；
     main.c 的 APP_BOOT_SCREEN=0 回退路径会立刻调 gui_boot_finish() 切到主页面 */
  gui_create_boot_ui();
  gui_create_main_ui();
  lvgl_port_unlock();

  ESP_LOGI(TAG, "GUI ready: %dx%d, draw_buf=%d px x2, swap_xy=%d, mirror=(%d,%d)",
           LCD_H_RES, LCD_V_RES, (int)(LCD_H_RES * LCD_DRAW_BUFF_LINES),
           (int)LCD_SWAP_XY, (int)LCD_MIRROR_X, (int)LCD_MIRROR_Y);
  return ESP_OK;
}

/* ── 数值格式化：用 libc snprintf + 定点整数，不依赖 %f（newlib-nano 下不可用） ── */

/** 把 0.1 精度定点数格式化成 "+12.4" / "-3.2"（with_plus=false 时正数不带 +）。 */
static void gui_fmt_tenths(char *buf, size_t len, int32_t v10, bool with_plus) {
  const bool neg = v10 < 0;
  const int32_t a = neg ? -v10 : v10;
  snprintf(buf, len, "%s%d.%d", neg ? "-" : (with_plus ? "+" : ""),
           (int)(a / 10), (int)(a % 10));
}

/** 角度规整到 [-180, 180)。 */
static float gui_wrap180(float deg) {
  while (deg >= 180.0f) {
    deg -= 360.0f;
  }
  while (deg < -180.0f) {
    deg += 360.0f;
  }
  return deg;
}

static float gui_clampf(float v, float lo, float hi) {
  if (v < lo) {
    return lo;
  }
  if (v > hi) {
    return hi;
  }
  return v;
}

/** 倾角 -> 气泡颜色。 */
static lv_color_t gui_tilt_color(float tilt_deg) {
  if (tilt_deg < TILT_WARN_DEG) {
    return C_OK;
  }
  if (tilt_deg < TILT_ALERT_DEG) {
    return C_WARN;
  }
  return C_ALERT;
}

void gui_update_attitude(const gui_attitude_t *attitude) {
  if (attitude == NULL || s_dial_case == NULL) {
    return;
  }

  const float roll = gui_wrap180(attitude->roll_deg);
  const float pitch = gui_clampf(attitude->pitch_deg, -90.0f, 90.0f);
  const float yaw = gui_wrap180(attitude->yaw_deg);

  const int32_t roll10 = (int32_t)lroundf(roll * 10.0f);
  const int32_t pitch10 = (int32_t)lroundf(pitch * 10.0f);
  const int32_t yaw10 = (int32_t)lroundf(yaw * 10.0f);

  /* ADI 表盘：量化到 0.5°。角度只抖零点几度时没必要重画整个天地
   * （整盘重绘 = 45 KB 刷屏，比几个标签贵得多） */
  const int32_t dial_roll20 = (int32_t)lroundf(roll * 2.0f);
  const int32_t dial_pitch20 = (int32_t)lroundf(pitch * 2.0f);
  const int32_t dial_valid = attitude->valid ? 1 : 0;
  /* 引导页期间不重绘表盘：隐藏屏本来就不产生渲染，这里再省掉 150x150 的
     软件光栅；切页时 gui_boot_finish() 清掉 dial 缓存 ⇒ 第一帧必然整盘重画。 */
  const bool dial_dirty =
      !s_boot_active && ((dial_roll20 != s_cache_dial_roll20) ||
                         (dial_pitch20 != s_cache_dial_pitch20) ||
                         (dial_valid != s_cache_dial_valid));

  /* 整帧无变化则完全不触碰 LVGL（20Hz 数据里大量帧属于此列） */
  if (!dial_dirty && roll10 == s_cache_roll10 && pitch10 == s_cache_pitch10 &&
      yaw10 == s_cache_yaw10) {
    return;
  }

  if (!lvgl_port_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本帧姿态");
    return;
  }

  char buf[16];
  if (roll10 != s_cache_roll10) {
    gui_fmt_tenths(buf, sizeof(buf), roll10, true);
    lv_label_set_text_fmt(s_lbl_roll, "R %s", buf);
    s_cache_roll10 = roll10;
  }
  if (pitch10 != s_cache_pitch10) {
    gui_fmt_tenths(buf, sizeof(buf), pitch10, true);
    lv_label_set_text_fmt(s_lbl_pitch, "P %s", buf);
    s_cache_pitch10 = pitch10;
  }
  if (yaw10 != s_cache_yaw10) {
    gui_fmt_tenths(buf, sizeof(buf), yaw10, true);
    lv_label_set_text_fmt(s_lbl_yaw, "Y %s", buf);
    s_cache_yaw10 = yaw10;
  }

  /* 表盘：重绘天地 + 挪动俯仰梯数字，然后只报一个脏矩形 */
  if (dial_dirty) {
    if (s_dial_canvas != NULL && s_dial_buf != NULL) {
      gui_adi_render(roll, pitch, attitude->valid);
      gui_dial_place_labels(roll, pitch);
      lv_obj_invalidate(s_dial_canvas);
    }
    s_cache_dial_roll20 = dial_roll20;
    s_cache_dial_pitch20 = dial_pitch20;
    s_cache_dial_valid = dial_valid;
  }

  lvgl_port_unlock();
}

void gui_update_gyro(const gui_gyro_t *gyro) {
  if (gyro == NULL || s_lbl_gyro == NULL) {
    return;
  }

  const int32_t gx10 =
      gyro->valid ? (int32_t)lroundf(gyro->gyro_x_dps * 10.0f) : INT32_MIN;
  const int32_t gy10 =
      gyro->valid ? (int32_t)lroundf(gyro->gyro_y_dps * 10.0f) : INT32_MIN;
  const int32_t gz10 =
      gyro->valid ? (int32_t)lroundf(gyro->gyro_z_dps * 10.0f) : INT32_MIN;

  if (gx10 == s_cache_gx10 && gy10 == s_cache_gy10 && gz10 == s_cache_gz10) {
    return;
  }

  if (!lvgl_port_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本帧陀螺仪数据");
    return;
  }

  char bx[12], by[12], bz[12], text[48];
  if (gx10 == INT32_MIN) {
    snprintf(bx, sizeof(bx), "--");
    snprintf(by, sizeof(by), "--");
    snprintf(bz, sizeof(bz), "--");
  } else {
    gui_fmt_tenths(bx, sizeof(bx), gx10, true);
    gui_fmt_tenths(by, sizeof(by), gy10, true);
    gui_fmt_tenths(bz, sizeof(bz), gz10, true);
  }
  snprintf(text, sizeof(text), "G X %s Y %s Z %s dps", bx, by, bz);

  lv_label_set_text(s_lbl_gyro, text);
  s_cache_gx10 = gx10;
  s_cache_gy10 = gy10;
  s_cache_gz10 = gz10;

  lvgl_port_unlock();
}

void gui_update_env(const gui_env_t *env) {
  if (env == NULL || s_lbl_temp == NULL) {
    return;
  }

  const int32_t temp10 = env->temperature_valid
                             ? (int32_t)lroundf(env->temperature_c * 10.0f)
                             : INT32_MIN;
  const int32_t hum10 = env->temperature_valid
                            ? (int32_t)lroundf(env->humidity_pct * 10.0f)
                            : INT32_MIN;
  const int32_t press10 = env->pressure_valid
                              ? (int32_t)lroundf(env->pressure_kpa * 10.0f)
                              : INT32_MIN;

  if (temp10 == s_cache_temp10 && hum10 == s_cache_hum10 &&
      press10 == s_cache_press10) {
    return;
  }

  if (!lvgl_port_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本次环境数据");
    return;
  }

  char val[12];
  char text[24];
  if (temp10 != s_cache_temp10) {
    if (temp10 == INT32_MIN) {
      lv_label_set_text(s_lbl_temp, "--.-C");
    } else {
      gui_fmt_tenths(val, sizeof(val), temp10, false);
      snprintf(text, sizeof(text), "%sC", val);
      lv_label_set_text(s_lbl_temp, text);
    }
    s_cache_temp10 = temp10;
  }
  if (hum10 != s_cache_hum10) {
    if (hum10 == INT32_MIN) {
      lv_label_set_text(s_lbl_hum, "--.-%");
    } else {
      gui_fmt_tenths(val, sizeof(val), hum10, false);
      snprintf(text, sizeof(text), "%s%%", val);
      lv_label_set_text(s_lbl_hum, text);
    }
    s_cache_hum10 = hum10;
  }
  if (press10 != s_cache_press10) {
    if (press10 == INT32_MIN) {
      lv_label_set_text(s_lbl_press, "P ---.- kPa");
    } else {
      gui_fmt_tenths(val, sizeof(val), press10, false);
      snprintf(text, sizeof(text), "P %s kPa", val);
      lv_label_set_text(s_lbl_press, text);
    }
    s_cache_press10 = press10;
  }

  lvgl_port_unlock();
}

void gui_update_status(const gui_status_t *status) {
  if (status == NULL || s_lbl_wifi == NULL) {
    return;
  }

  const int32_t rssi = status->wifi_connected ? status->rssi_dbm : INT32_MIN;
  const int32_t rate = status->imu_rate_hz;
  /* 节流键用“秒”而不是“分钟”：秒数本身要显示出来，
     用分钟做键会让时间在整一分钟内卡住不动 */
  const int32_t uptime_s = (int32_t)status->uptime_s;
  /* 时间节流键 = hour*60+minute（-1 = 未同步）。时间只需按分钟刷新；
     开机时长仍按秒进键，保证气压卡里的秒数每秒都动。 */
  const int32_t hhmm = status->time_valid
                           ? ((int32_t)status->hour * 60 + status->minute)
                           : -1;

  if (rssi == s_cache_rssi && status->wifi_connected == s_cache_wifi &&
      rate == s_cache_rate && uptime_s == s_cache_uptime_s &&
      hhmm == s_cache_hhmm) {
    return;
  }

  if (!lvgl_port_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本次状态更新");
    return;
  }

  char text[40];
  if (rssi != s_cache_rssi || status->wifi_connected != s_cache_wifi) {
    if (status->wifi_connected) {
      snprintf(text, sizeof(text), "WIFI %d dBm", status->rssi_dbm);
    } else {
      snprintf(text, sizeof(text), "WIFI %s", "--");
    }
    lv_label_set_text(s_lbl_wifi, text);
    lv_obj_set_style_text_color(s_lbl_wifi,
                                status->wifi_connected ? C_OK : C_DIM,
                                LV_PART_MAIN);
    s_cache_rssi = rssi;
    s_cache_wifi = status->wifi_connected;
  }
  /* 右上角 = "IMU <实测采样率>Hz" + NTP 北京时间 HH:MM
     （采样率部分保持原样，只把原来的开机时长换成阿里 NTP 时间；未同步显示 --:--） */
  if (rate != s_cache_rate || hhmm != s_cache_hhmm) {
    if (status->time_valid) {
      snprintf(text, sizeof(text), "IMU %dHz %02u:%02u", status->imu_rate_hz,
               (unsigned)status->hour, (unsigned)status->minute);
    } else {
      snprintf(text, sizeof(text), "IMU %dHz --:--", status->imu_rate_hz);
    }
    lv_label_set_text(s_lbl_clock, text);
    s_cache_rate = rate;
    s_cache_hhmm = hhmm;
  }
  /* 气压卡内右侧 = 开机时长 MM:SS（分钟不回绕，>99 分钟自然变 3 位数字） */
  if (uptime_s != s_cache_uptime_s) {
    snprintf(text, sizeof(text), "%02u:%02u",
             (unsigned)(status->uptime_s / 60u),
             (unsigned)(status->uptime_s % 60u));
    lv_label_set_text(s_lbl_uptime, text);
    s_cache_uptime_s = uptime_s;
  }

  lvgl_port_unlock();
}

/* ══════════ 初始化引导页（进度上报 / 切页） ══════════ */

/** 清空全部节流缓存：切页后第一帧按当前真实值整屏重画，避免残留引导页内容。 */
static void gui_invalidate_caches(void) {
  s_cache_roll10 = INT32_MIN;
  s_cache_pitch10 = INT32_MIN;
  s_cache_yaw10 = INT32_MIN;
  s_cache_dial_roll20 = INT32_MIN;
  s_cache_dial_pitch20 = INT32_MIN;
  s_cache_dial_valid = -1;
  s_cache_rssi = INT32_MIN;
  s_cache_uptime_s = -1;
  s_cache_temp10 = INT32_MIN;
  s_cache_hum10 = INT32_MIN;
  s_cache_press10 = INT32_MIN;
  s_cache_gx10 = INT32_MIN;
  s_cache_gy10 = INT32_MIN;
  s_cache_gz10 = INT32_MIN;
  s_cache_rate = -1;
  s_cache_hhmm = -1;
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

void gui_boot_finish(void) {
  if (s_scr_main == NULL || !s_boot_active) {
    return; /* 幂等：非 GUI 主线（无主页面）或已切页 */
  }
  if (!lvgl_port_lock(1000)) {
    ESP_LOGW(TAG, "LVGL 锁超时，引导页未能切换");
    return;
  }
  gui_invalidate_caches();
  /* auto_del = false：s_scr_boot 留在内存（几 KB），避免引入延时删除的复杂度 */
  lv_screen_load_anim(s_scr_main, LV_SCREEN_LOAD_ANIM_FADE_IN, 250, 0, false);
  lv_obj_invalidate(s_scr_main); /* 主页面整屏重画一次，确保无残留 */
  s_boot_active = false;
  ESP_LOGI(TAG, "引导页结束：已切入姿态仪主界面");
  lvgl_port_unlock();
}

bool gui_boot_active(void) {
  return s_boot_active;
}

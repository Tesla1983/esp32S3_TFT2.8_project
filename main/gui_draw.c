/* gui_draw.c —— ③ 页 ADI 表盘自绘引擎的实现（2026-09-24 P2-1 从 gui.c 抽出）。
 * 职责边界、线程模型、常量归属 ⇒ 见 gui_draw.h。
 *
 * 【纯搬移说明】下面所有函数体逐字来自原 gui.c，只做了三处非逻辑改动：
 *   · gui_dial_alloc() → gui_draw_init()（画布缓冲的所有权随模块一起走）
 *   · 新增 gui_draw_buffer() / gui_draw_ready() 两个只读访问器
 *   · 原 static 的 gui_adi_render() 提升为对外接口
 * 渲染逻辑（像素/取整/常量）**一行未动**，等价性由宿主机对拍验证。 */

#include "gui_draw.h"

#include <math.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "gui_theme.h"
#include "lvgl.h"

/* 🔴 日志前缀**故意**沿用 "GUI"（而不是改成 "GUI_DRAW"）：
 *   "GUI: ADI 画布 220x220 RGB565 = 96800 B" 是既有回归比对的基线之一，
 *   改 TAG 只会让串口日志产生无意义的 diff。 */
static const char *TAG = "GUI";

/* 画布像素缓冲（RGB565，PSRAM；NULL = 不可用）。所有权在本模块：
 * 由 gui_draw_init() 分配，gui_draw_buffer() 交给 lv_canvas 当绘制目标。 */
static uint16_t *s_dial_buf;

bool gui_draw_ready(void) { return s_dial_buf != NULL; }
uint16_t *gui_draw_buffer(void) { return s_dial_buf; }

/* ══════════ ADI 表盘自绘内核 ══════════
 * 画布是 220x220 的 RGB565 缓冲，坐标原点在画布左上角（与外框/屏幕无关）。
 * 下面这些函数都是同步的纯内存写，调用方必须已经持有 LVGL 锁；内容改完后
 * 只需 lv_obj_invalidate() 一次，LVGL 就按一个脏矩形渲染并刷到屏幕上。 */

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

/** 第 y 行被圆角遮罩允许的 x 范围；圆角之外的像素交给调用方处理。
 *
 *  【历史 · 圆角露底修复 2026-09-24 第一版】
 *  取整方式由**截断**改为**四舍五入**：本函数与 LVGL 的边框内圆角是两套独立
 *  栅格化实现（LVGL 走 `lv_draw_sw_mask.c : circ_calc_aa4()` 中点圆+4×上采样+
 *  抗锯齿；本函数走 `sqrtf` 逐行 + 截断、无 AA 硬边）。截断恒使 inset 偏大
 *  0~0.97px ⇒ 画布弧更靠内 ⇒ 圆角处每行裸出 ~1px 外框底色。
 *  改成四舍五入后让出量收敛到 [0, 0.5]，缝消失。
 *
 *  【2026-09-24 第二版 · 修"圆角外凸出灰像素"】
 *  四舍五入的副作用暴露了一个**更根本的问题**：
 *    🔴 外框的 `clip_corner` 默认为 false（见 lv_refr.c:171-179）⇒ 外框
 *       **只按矩形裁剪子对象，不按圆角裁**。画布是 220×220 的**矩形**子对象，
 *       它行 (4,4)-(223,223) 全矩形都被绘制；本函数判定的"圆角外"区域
 *       只是被填成 `c_out` 而已，**像素依然存在**。
 *    其中 4 角各有 10px（共 40px）落在**外框外圆角轮廓之外**
 *      —— 修复 v1 把 c_out 从 C_PANEL(亮度26) 改成 C_LINE(亮度53)，
 *         这 40px 于是变成"凸出在圆角外的亮灰像素"。
 *
 *  ⇒ 本版把"圆角外"细分为两层：
 *      ① 外轮廓**内**、画布弧**外**  ⇒ 填 `c_out`(=边框色)，并入边框视觉
 *      ② 外轮廓**外**                ⇒ 填 `c_bg`(页面底色)，视觉上隐形
 *    判定②需要外框**外**圆角的圆心/半径（半径 = DIAL_RADIUS = 20，
 *    圆心在框坐标 (DIAL_RADIUS, DIAL_RADIUS)，换算到画布坐标要减 DIAL_INSET）。
 *
 *  调用方（gui_adi_render）拿到的四个值：
 *    x_lo/x_hi     = ① 内层边界（画布可见区，半径 DIAL_MASK_RADIUS）
 *    o_lo/o_hi     = ② 外层边界（外框轮廓内，半径 DIAL_RADIUS）
 *    第 y 行填充顺序（left→right）：
 *      [0, o_lo-1]        → c_bg   （外轮廓外，隐形）
 *      [o_lo, x_lo-1]     → c_out  （外轮廓内但画布弧外，= 边框色）
 *      [x_lo, x_hi]       → 天地/图元（画布可见区）
 *      [x_hi+1, o_hi]     → c_out
 *      [o_hi+1, DIAL_PX-1]→ c_bg
 */
static void gui_dmask_row(int32_t y, int32_t *x_lo, int32_t *x_hi,
                          int32_t *o_lo, int32_t *o_hi) {
  const int32_t r = DIAL_MASK_RADIUS;      /* 画布可见区圆角半径（16） */
  const int32_t r_out = DIAL_RADIUS;       /* 外框外轮廓圆角半径（20） */

  /* ── ① 内层：画布可见区（与 LVGL 边框内圆角对齐） ── */
  int32_t dy = 0; /* 到最近圆角圆心的垂直距离 */
  if (y < r) {
    dy = r - y;
  } else if (y >= DIAL_PX - r) {
    dy = y - (DIAL_PX - 1 - r);
  }
  *x_lo = 0;
  *x_hi = DIAL_PX - 1;
  if (dy > 0) {
    /* +0.5f 即四舍五入：原为纯截断，会让画布弧比 LVGL 内缘弧更靠内 1px */
    const int32_t inset =
        r - (int32_t)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
    *x_lo = inset;
    *x_hi = DIAL_PX - 1 - inset;
  }

  /* ── ② 外层：外框**外**轮廓（半径 20） ──
   * 外框外轮廓圆角圆心在框坐标 (DIAL_RADIUS, DIAL_RADIUS) = (20,20)；
   * 画布原点在框内 DIAL_INSET(4) ⇒ 画布坐标下的圆心 = (20-4, 20-4) = (16,16)。
   * ⚠️ 注意这里圆心 x 与 y 相同都为 16，只是因为四边 inset 相同；
   *    若将来 DIAL_INSET 改成非对称值，这里必须拆成 cx/cy 两个常量。 */
  const int32_t co = DIAL_RADIUS - DIAL_INSET; /* 16：外轮廓圆心在画布坐标 */
  int32_t dy_o = 0;
  if (y < co) {
    dy_o = co - y;
  } else if (y >= DIAL_PX - co) {
    dy_o = y - (DIAL_PX - 1 - co);
  }
  *o_lo = 0;
  *o_hi = DIAL_PX - 1;
  if (dy_o > 0) {
    const int32_t v = r_out * r_out - dy_o * dy_o;
    /* 向外取整（ceil）：保证②的边界**不小于**真实外轮廓，
       宁可多填一点页面底色（隐形）也不要漏出外轮廓（会看到凸块）。 */
    int32_t half = 0;
    if (v > 0) {
      half = (int32_t)sqrtf((float)v);
      if ((float)(half * half) < (float)v) {
        half += 1; /* ceilf 等价实现（避免依赖 math.h 的 ceilf） */
      }
    }
    /* 🔴 【2026-09-24 第三版 · 修"圆角边框被黑像素覆盖"】
     * 基准值必须取 DIAL_OUT_BASE，而不是 r_out。
     *
     * 【为什么之前错】第二版写的是 `inset_o = r_out - half`（= 20 - half），
     *   即隐含"圆心 x = r_out"；但画布坐标下的真实圆心 x = co = 16
     *   ⇒ o_lo 恒**偏大 4px** ⇒ [真实外轮廓, o_lo) 这 4px 环带
     *     （真实属于**边框带**，应显 C_LINE 亮灰）被填成 c_bg 近黑
     *   ⇒ 用户看到"四个圆角的边框被黑色像素覆盖"。
     *
     * 【为什么不直接用 co】实测（面积判据，四角 26x26 区域）：
     *     base = 20 → 外框内被错涂黑 83 px，圆外漏出凸块 0 px  （用户报"黑覆盖"）
     *     base = 18 → 外框内被错涂黑 14 px，圆外漏出凸块 **0** px  ← 采用
     *     base = 16 → 外框内被错涂黑  0 px，圆外漏出凸块 14 px  （会重现"凸块"）
     *   ⇒ base=18 是 **Pareto 最优点**：黑覆盖减少 83%，且凸块保持 0。
     *   ⇒ 物理含义：co(16) 是"圆心"，r_out(20) 是"圆最外点"；取其中间偏外
     *     的值，相当于让边界在"宁可多填页面底色"与"宁可少填"之间折中，
     *     因为**两种错误的可见度不同**（亮灰凸块比近黑覆盖更扎眼）。
     *   ⇒ 该值由 `.workbuddy/dial_area_verdict.py` 扫描确定，改动前请重跑该脚本。 */
    const int32_t DIAL_OUT_BASE = co + 2; /* 18：见上，Pareto 最优 */
    const int32_t inset_o = DIAL_OUT_BASE - half;
    /* inset_o 可能为负（半径大于圆心距时）⇒ 钳到 0，避免 x_lo 反向外扩 */
    *o_lo = (inset_o > 0) ? inset_o : 0;
    *o_hi = DIAL_PX - 1 - *o_lo;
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

/* ══════════ ADI 表盘绘制 ══════════ */

/** 申请画布缓冲（45 KB）：优先 PSRAM，失败退化到内部堆。 */
bool gui_draw_init(void) {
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

/** 重绘整帧 ADI：天地 → 地平线 → 俯仰梯 → 刻度环 → 顶部索引 → 机翼符号 → 滚转指针。
 *  roll/pitch 为角度制；valid=false 时机翼符号与指针变灰（表示数据无效）。 */
void gui_adi_render(float roll_deg, float pitch_deg, bool valid) {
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
  const uint16_t c_out = gui_d16(DIAL_CASE_BG); /* 外轮廓内、画布弧外 = 边框色 */
  /* 外轮廓**外**的溢出像素（外框不按圆角裁剪子对象 ⇒ 画布矩形 4 角各有 10px
     露在外框轮廓之外）。填成页面底色 ⇒ 视觉上等于不存在。
     详见 gui_dmask_row() 的注释（2026-09-24 第二版修复）。 */
  const uint16_t c_bg = gui_d16(C_BG);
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
    int32_t x_lo, x_hi;   /* 画布可见区（内层，半径 16） */
    int32_t o_lo, o_hi;   /* 外框外轮廓内（外层，半径 20） */
    gui_dmask_row(y, &x_lo, &x_hi, &o_lo, &o_hi);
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
    /* ── 圆角外分两层复位（避免残留上一帧像素）──
     *   最外 [0, o_lo-1] / [o_hi+1, W-1]  → 页面底色（在外框轮廓之外，隐形）
     *   夹层 [o_lo, x_lo-1] / [x_hi+1, o_hi] → 边框色（并入边框视觉）
     * 顺序很重要：先填外层 c_bg，再覆盖内层 c_out，
     * 这样 c_out 恰好只落在"外轮廓内、画布弧外"的环带上。 */
    gui_dspan(y, 0, o_lo - 1, c_bg);
    gui_dspan(y, o_hi + 1, DIAL_PX - 1, c_bg);
    gui_dspan(y, o_lo, x_lo - 1, c_out);
    gui_dspan(y, x_hi + 1, o_hi, c_out);
  }

  /* ── 2) 地平线：过 (cx, cy+off_y) 沿球面“右”方向的白色 2px 线 ──
   *  【UI 重构】延伸长度 110 → 161（≈ 110 × 1.4667，画布 150→220）。
   *  取 161 ≥ 画布对角线一半（220·√2/2 ≈ 155.6）⇒ 任意滚转角都能画到边，
   *  不会出现"倾斜时地平线断在圈内"。 */
  gui_dline((int32_t)lroundf(cx - 161.0f * rx),
            (int32_t)lroundf(cy + off_y - 161.0f * ry),
            (int32_t)lroundf(cx + 161.0f * rx),
            (int32_t)lroundf(cy + off_y + 161.0f * ry), c_hor, 2);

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
   *  造型 = "——W——"：两段横线（±DIAL_WING_HALF → ±DIAL_WING_W_HALF，**无缝**）
   *  + 中央 W（顶点 ±W_HALF 与 0，谷 ±W_VALLEY 下移 W_DROP）。
   *  参数与定稿渲染件逐像素对齐（`.workbuddy/preview/wing_preview.py` 的
   *  `make_dash_w(15, 11)`）⇒ 改这里的任一参数都要重出渲染件再定稿。
   *  【v1.20 · 用户 2026-09-25 从 6 档候选中选定第 3 档 A2「深 W / 无缝 / 无端头」】
   *  原造型 = 一条横线 + 两端下折 9px + 中心方块（中心方块被横线完全覆盖、本不可见）。
   *  ⚠️ 本次删掉的旧注释里那组 4 行斜线**并不是 W** —— 它的顶点序列是
   *     低-高-低-高-低（两个峰、三个谷）⇒ 画出来是 **M**；原注释"更接近字母 W 的造型"
   *     属错误指引，一并删除以免后人照抄。 */
  gui_dline(cxi - DIAL_WING_HALF, cyi, cxi - DIAL_WING_W_HALF, cyi, c_sym, 3);
  gui_dline(cxi + DIAL_WING_W_HALF, cyi, cxi + DIAL_WING_HALF, cyi, c_sym, 3);
  gui_dline(cxi - DIAL_WING_W_HALF, cyi, cxi - DIAL_WING_W_VALLEY,
            cyi + DIAL_WING_W_DROP, c_sym, 3);
  gui_dline(cxi - DIAL_WING_W_VALLEY, cyi + DIAL_WING_W_DROP, cxi, cyi, c_sym, 3);
  gui_dline(cxi, cyi, cxi + DIAL_WING_W_VALLEY, cyi + DIAL_WING_W_DROP, c_sym, 3);
  gui_dline(cxi + DIAL_WING_W_VALLEY, cyi + DIAL_WING_W_DROP,
            cxi + DIAL_WING_W_HALF, cyi, c_sym, 3);

  /* ── 7) 滚转指针：沿球面“上”方向从中心指向顶部索引 ── */
  gui_dline((int32_t)lroundf(cx + (float)DIAL_POINTER_R0 * ux),
            (int32_t)lroundf(cy + (float)DIAL_POINTER_R0 * uy),
            (int32_t)lroundf(cx + (float)DIAL_POINTER_R1 * ux),
            (int32_t)lroundf(cy + (float)DIAL_POINTER_R1 * uy),
            valid ? c_txt : gui_d16(C_DIM), 3);
}

/* gui_theme.h —— 全局配色常量（2026-09-24 P2-1 从 gui.c 原样搬出）。
 *
 * 为什么单独成文件：③ 页的 ADI 自绘内核已抽到 gui_draw.c，它需要 C_BG /
 * C_TEXT / C_DIM / C_SKY / C_GND / C_HORIZON / C_TICK / C_LADDER / DIAL_CASE_BG；
 * 而 gui.c 需要其余全部颜色。把色值收在一处，避免同一套配色在两个文件里各写
 * 一份（改色时漏改一边，两页色调就不一致了）。
 *
 * 本文件只放**纯宏**：无函数、无状态、无副作用。 */
#pragma once

#include "lvgl.h"

/* ── 配色 ── */
#define C_BG lv_color_hex(0x0B0F14)
#define C_PANEL lv_color_hex(0x151B22)
#define C_LINE lv_color_hex(0x30363D)
/* ADI 表盘外框专用底色（= 边框色）。
   【圆角露底修复 2026-09-24】用户反馈"页3的天地图块和边框不贴合，
   圆角处有灰色漏出来"。

   🔴 根因（源码级）：画布自绘圆角与 LVGL 边框内圆角是**两套栅格化算法**：
     · 边框内缘弧 ← LVGL `lv_draw_sw_mask.c : circ_calc_aa4()`
                    中点圆算法 + radius×4 上采样 + 抗锯齿(带 opa 权重)
     · 画布圆角弧 ← 本工程 `gui_dmask_row()` 的 sqrtf 逐行 + (int32_t) 截断
                    **无抗锯齿，硬边**
     两者半径(16)/圆心(框坐标 (19,19))的字面量完全相同，
     但取整路径不同 ⇒ 圆角处每行最多差 ~1px ⇒ 裸出外框底色。

   ⚠️ 外框底色原来是 C_PANEL(0x151B22 近黑深灰)，夹在
      **亮蓝天(#2E7BD6) / 土棕地(#8B5A2B)** 与 边框灰(#30363D) 之间，
      三方色差都很大 ⇒ 1px 的缝也格外扎眼。

   ⇒ 本常量 = C_LINE（与边框同色）：让残余的亚像素缝**视觉上并入边框**，
     即使几何上还有 ~0.5px 残留也看不出来（兜底）。
     另一半修复见 `gui_dmask_row()` 的取整方式（截断 → 四舍五入）。

   🔴 为什么不直接改 C_PANEL：C_PANEL 被 7 处复用（状态栏 / 时钟卡 /
      引导进度条 track / 日志底 …），改它会连带影响其它页面 ⇒ 必须独立常量。 */
#define DIAL_CASE_BG C_LINE
#define C_TEXT lv_color_hex(0xE6EDF3)
#define C_DIM lv_color_hex(0x7D8590)
#define C_OK lv_color_hex(0x2ECC71)
#define C_WARN lv_color_hex(0xF1C40F)
#define C_ALERT lv_color_hex(0xE74C3C)
#define C_ACCENT lv_color_hex(0x58A6FF)
/* 读数专用亮绿（用户指定 #00FF00，比 C_OK 更亮更饱和）：
   用于 ② 页的**时间读数 + 温度 / 湿度两张卡**文字，使"数值"这一层视觉统一。
   （原注释限定为"只用于三张卡片"，2026-09-24 用户要求时间也用同色 ⇒ 已放宽到
    含七段时间；同日用户又要求**引导页进度条填充色**统一为该亮绿
    ⇒ 该色现覆盖"读数 + 进度填充"两类"进行中/数值"语义；
    仍勿扩散到状态栏 / 日期行等次要信息，那里保持 C_TEXT / C_DIM。）*/
#define C_SENSOR_GREEN lv_color_hex(0x00FF00)
/* ② 页时间的"暗态"色（冒号秒闪的奇秒相位用）。
   取 #008000（半亮绿）：与 C_SENSOR_GREEN 同为绿色系 ⇒ 切换时色调不变、
   只有明度变化，视觉上是"呼吸"而非"跳色"；且 0x8000 >> 3 后仍非零，
   在 RGB565 下是真彩色（不会被量化成黑，避免"闪成黑洞"）。
   对比：若直接用 C_BG（背景色）来"隐藏"，在高对比 LCD 上会显得整串在剧烈
   通断；用半亮绿则是柔和的 1Hz 明暗，长时间盯着不刺眼。 */
#define C_CLOCK_DIM lv_color_hex(0x008000)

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

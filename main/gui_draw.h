/* gui_draw.h —— ③ 页 ADI 表盘**自绘引擎**（2026-09-24 P2-1 从 gui.c 抽出）。
 *
 * 职责边界（"只画像素，不建对象"）：
 *   本模块只负责往一块 RGB565 缓冲里写像素，**不创建、不持有任何 LVGL 对象**
 *   （唯一被持有的状态就是那块缓冲）。外框、画布对象、俯仰梯数字标签仍由
 *   gui.c 用 LVGL 建好，然后把缓冲交给本模块（gui_draw_init()），此后每帧调
 *   gui_adi_render() 重画整帧、只给 LVGL 报**一个**脏矩形。
 *
 * 线程模型：所有接口都**不是**线程安全的 —— 内部对缓冲是裸写，没有锁。
 *   调用方必须已持有 LVGL 锁（本项目走 esp_lvgl_port ⇒ lvgl_port_lock()），
 *   或确保没有其它上下文在碰这块缓冲。与原 gui.c 的约定完全一致。
 *
 * 坐标系：画布原点在**画布左上角**，边长 DIAL_PX（220），与外框/屏幕无关。
 *
 * 常量归属（谁是主）：
 *   · 几何常量 DIAL_* 与倾角色阈值 TILT_* 的**唯一定义**在本文件 ——
 *     gui.c 通过包含本头文件读到它们（外框尺寸、标签落位同样依赖）。
 *   · 配色在 gui_theme.h（gui.c 与 gui_draw.c 共同包含）。
 *
 * 【本模块是纯搬移】实现见 gui_draw.c；渲染逻辑一行未改。 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

/* ══════════ 表盘几何常量 ══════════ */
/* 【UI 重构】③ 页表盘放大铺满：外框 156 → 228（1.4615×，左右各留 6px）。
   ② 页不再放表盘（改桌面时钟），表盘只属 ③ 页。 */
#define DIAL_SIZE 228   /* 姿态表盘（ADI）外框边长（原 156，等比放大 1.4615×） */

#define TILT_WARN_DEG 12.0f  /* 绿 -> 黄 阈值 */
#define TILT_ALERT_DEG 28.0f /* 黄 -> 红 阈值 */

/* ── ADI 表盘常量 ──
 * 结构：外框(case) 是普通 lv_obj（圆角 + 边框）；内部 220x220 的“天地球”
 * 用 lv_canvas 自绘（逐行 span 填充 + 少量光栅线），天地倾斜、俯仰梯、
 * 整圈刻度环、机翼符号、滚转指针都在同一缓冲里完成 —— 每帧只给 LVGL
 * 报一个脏矩形，不需要图层/对象旋转，也不依赖任何图片资源。
 * 注意 LVGL 角度约定：0° = 3 点钟方向，角度增大 = 顺时针（lv_arc/lv_scale 同）。
 *
 * 【UI 重构】③ 页放大铺满：全部几何常量按 k = 220/150 = 1.4667 等比放大
 * （基准 = 原 150px 画布）。放大后 ③ 页不再有标题与三行大字，表盘独占屏幕。
 * ⚠️ 半径类常量放大后，gui_dial_place_labels() 与 gui_adi_render() 里
 *    几处**硬编码阈值**（标签隐藏半径、地平线延伸长度）已同步更新，
 *    否则放大后会出现"标签不消失 / 地平线画不到边"的错位。 */
#define DIAL_PX 220             /* 自绘画布边长（= DIAL_SIZE - 2*DIAL_INSET） */
#define DIAL_INSET 4            /* 外框边框与画布间距 */
#define DIAL_RADIUS 20          /* 外框圆角 */
#define DIAL_MASK_RADIUS 16     /* 画布内圆角遮罩半径（否则天地会糊到角上） */
#define DIAL_PX_PER_DEG 1.4667f /* 俯仰比例：1.4667 px / 1°（随画布等比放大） */
#define DIAL_ROLL_SIGN (-1.0f)  /* 滚转方向：实机目视不对就翻这个符号 */
#define DIAL_TICK_R_OUT 107     /* 刻度环外半径（原 73 × 1.4667） */
#define DIAL_TICK_R_IN_MINOR 101/* 次刻度内半径（每 10°）（原 69） */
#define DIAL_TICK_R_IN_MAJOR 95 /* 主刻度内半径（每 30°）（原 65） */
#define DIAL_TICK_STEP_DEG 10   /* 刻度步长（整圈 360°，无缺口） */
#define DIAL_LADDER_STEP_DEG 10 /* 俯仰梯步长 */
#define DIAL_LADDER_MAX_DEG 60  /* 俯仰梯最大绘制角度 */
/* 梯线单侧长度（原 24，放大后 35）。
   【v1.9 · 35 → 32】用户目视反馈"俯仰度 10/20/30 与俯仰角度刻度划线有几个像素的
   重叠" ⇒ 缩短梯线 3px。
   ⚠️ v1.9 的诊断**只对了一半**：真正的重叠对象不是整圈刻度环，而是**同一条梯线的
   左半段**（见 v2.0 注释）。故 v2.0 起标签左移改用独立常量 `DIAL_LADDER_LBL_DX`，
   不再借道本常量 —— 本常量现在**只决定梯线本身有多长**，语义干净。 */
#define DIAL_LADDER_HALF 32     /* 梯线单侧长度（原 24 → 放大 35 → v1.9 收 32） */

/* 标签相对梯线端点的额外横向外移量（px，沿球面"右"方向）。
   【v2.0 · 用户第二次目视："俯仰读数还是覆盖着梯度横线，整体继续左移靠向圆形的刻度盘"】

   🔴 重叠的真正来源（v1.9 只改 HALF 没解决，因为找错了对象）：
     梯线是**以 cx 为中心向两侧对称画**的：
        左半段 x ∈ [cx−HALF, cx−GAP] = [77.5, 100.5]（HALF=32 / GAP=9）
        右半段 x ∈ [cx+GAP,  cx+HALF] = [118.5, 141.5]
     而"左侧"那组数字标签的框心在 `cx − (HALF + 12)`、框宽 32
         ⇒ 框 x ∈ [49.5, 81.5]
     ⇒ 框的右边缘 81.5 **越过了左半段梯线的外端 77.5**，压住 4.0px。
     （v1.9 只把 12.0f 之外的东西缩了 3px，等于只把重叠从 7px 减到 4px，
       所以外观上"还是盖着" —— 方向对、量不够，且我上次量错了对手物件：
       我用的是"整圈刻度环"（半径 95~107），而真正的对手在 x≈77.5，
       两者相距 30px 以上，所以上次脚本报"没重叠"。）

   取值过程的量化依据（脚本 `.workbuddy/ladder_vs_ladder_diag.py`，穷举 roll ±90°）：
     DX=12（原值）⇒ 全域最紧 **0.00px**（roll=−90° 时完全贴住）
     DX=18        ⇒ 全域最紧 **0.00px**（roll=−54° 时仍贴住）—— 不够
     DX=22        ⇒ 全域最紧 **1.73px**（勉强脱离，仍显挤）
     DX=26        ⇒ 全域最紧 **5.81px**（与梯线清晰分离）✅ 采用
   ⇒ 取 **26**：任何滚转角下标签框与梯线都留 ≥5.8px，按 2px 线宽算视觉上是
     明确的空白带，不会再有"盖住"的观感。
     上限校验：DX=30 时标签仍只到半径 ~62px，刻度环内圈在 95 ⇒ 余量充裕，
     不会撞刻度盘；故 26 属于安全区间内偏保守的取值。 */
#define DIAL_LADDER_LBL_DX 26   /* 标签额外外移（原硬编码 12；v2.0 提为具名常量） */
#define DIAL_LADDER_GAP 9       /* 梯线中间缺口（给机翼符号让位）（原 6） */
#define DIAL_LADDER_LABEL_N 6   /* 带数字的梯线数量：±10 / ±20 / ±30 */
#define DIAL_POINTER_R0 18      /* 滚转指针起始半径（原 12） */
#define DIAL_POINTER_R1 91      /* 滚转指针终止半径（原 62） */
#define DIAL_LADDER_LBL_W 32    /* 俯仰梯数字标签固定宽（文本水平居中）（原 22） */
#define DIAL_LADDER_LBL_H 23    /* 俯仰梯数字标签固定高（原 16） */
#define DIAL_WING_HALF 44       /* 机翼符号横线段**外端**半宽（原 30） */

/* ── 机翼符号造型「——W——」（用户 2026-09-25 选定第 3 档 A2）──
 * 原造型 = 一条横线（±44）+ 两端下折 9px + 中心方块；现改为
 * **两段横线 + 中央 W**：
 *   · 横线段：从 ±DIAL_WING_HALF 向内接到 ±DIAL_WING_W_HALF（**无缝相接**）
 *   · W 的三个顶点在 ±W_HALF 与 0（都落在横线所在高度 cyi），
 *     两个谷在 ±W_VALLEY、相对横线下移 W_DROP
 * 🔴 `DIAL_WING_W_VALLEY` 必须 = `lroundf(DIAL_WING_W_HALF / 2)` = 8 ——
 *    定稿渲染件就是这个取值（`.workbuddy/preview/wing_preview.py` 的
 *    `make_dash_w(15, 11)`）。改任何参数都要重出渲染件再定稿，别只改 C。
 * 🔴 **谷深取 11 而非 6**：谷深小时 W 的峰与横线同高且无缝，肉眼会把
 *    "峰块 + 下行笔"自动归并成一条连续横线（ASCII 逐像素实测见
 *    `docs/firmware-architecture.md` §7.18）⇒ 必须把 W 显著"沉下去"。
 * ⚠️ 原 `DIAL_WING_DROP`（端头下折 9px）随"两端下折端头"一并删除 —— 已无使用者。 */
#define DIAL_WING_W_HALF 15     /* W 横向半跨（顶点在 ±15 与 0） */
#define DIAL_WING_W_DROP 11     /* W 谷深（谷底相对横线的下移量） */
#define DIAL_WING_W_VALLEY 8    /* W 谷的横向偏移（= lroundf(15 / 2)） */
#define DIAL_LADDER_LBL_FONT (&lv_font_montserrat_20) /* 梯数字字号（原 14；18 号未启用，取可用的 20） */

/* ══════════ 对外接口 ══════════ */

/** 申请画布缓冲（DIAL_PX² × 2 B = 96,800 B）：优先 PSRAM，失败退化到内部堆。
 *  幂等：已分配则直接返回 true。返回 false ⇒ 画布不可用（表盘只剩外框）。 */
bool gui_draw_init(void);

/** 画布缓冲指针（给 lv_canvas_set_buffer 用）。未分配时为 NULL。 */
uint16_t *gui_draw_buffer(void);

/** 画布是否可用（等价于"缓冲非 NULL"）。 */
bool gui_draw_ready(void);

/** 重绘整帧 ADI：天地 → 地平线 → 俯仰梯 → 刻度环 → 顶部索引 → 机翼符号 → 滚转指针。
 *  roll/pitch 为角度制；valid=false 时机翼符号与滚转指针变灰（表示数据无效）。 */
void gui_adi_render(float roll_deg, float pitch_deg, bool valid);

/** 通用钳位。原为 gui.c 里的 static 函数，提为头文件 static inline
 *  ⇒ 全工程只有这一份实现。
 *  使用者：gui.c 的 gui_update_attitude、gui_draw.c 的球面投影、
 *          main.c 的互补滤波积分步长 dt 钳位。
 *  ⚠️ 本注释在 v1.16 及以前**不准确**：当时 main.c 另有一份逐字相同的
 *     `imu_clampf()`（详见 main.c 的去重说明）。v1.17 已删掉那份，
 *     "全工程只有这一份"自此与事实一致。 */
static inline float gui_clampf(float v, float lo, float hi) {
  if (v < lo) {
    return lo;
  }
  if (v > hi) {
    return hi;
  }
  return v;
}
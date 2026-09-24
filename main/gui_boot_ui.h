/* gui_boot_ui.h —— 初始化引导页（2026-09-24 P3-1 从 gui.c 抽出）。
 *
 * 职责边界：引导页**自己**的版面、状态与三个上报接口。
 *   · 版面常量 BOOT_* 的唯一定义在本文件（gui.c 不再需要它们）；
 *   · 状态（进度条 / 百分比 / 阶段文案 / 日志列表 / s_boot_active）**全在本模块内**，
 *     不对外暴露任何可变状态 —— 外部只通过 gui_boot_active() 只读查询；
 *   · 与 gui.c 的**唯一**交叉点：gui_boot_finish()（属"页面切换"，留在 gui.c）
 *     需要把 s_boot_active 置 false ⇒ 走本文件的 gui_boot_ui_set_active(false)。
 *
 * 线程模型：上报接口 gui_boot_progress / gui_boot_log 内部自己取 LVGL 锁；
 *   gui_boot_ui_create **不取锁**（调用方 gui_init 已持锁）；
 *   gui_boot_ui_set_active **不取锁**（调用方 gui_boot_finish 已持锁）。
 *
 * 【本模块是纯搬移】见 .workbuddy/p2ref/verify_pure_move.py 的 P3 段落
 * （单元级连续子序列断言 + 显式 rename map）。 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

/* ══════════ 引导页版面常量（240x320）══════════ */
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

/* ══════════ 对外接口 ══════════ */

/** 建引导页并**立即**加载为活动屏幕，同时把 s_boot_active 置 true。
 *  必须在 lvgl_port_lock 内调用（由 gui_init 负责）。
 *  原 gui.c 的 gui_create_boot_ui()，逐字搬移、只改名字。 */
void gui_boot_ui_create(void);

/** 置引导页活动位。false = 引导结束 / 已切页，之后的上报一律丢弃。
 *  **不取 LVGL 锁**（调用方持锁）。 */
void gui_boot_ui_set_active(bool active);

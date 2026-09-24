#ifndef BOOT_FLOW_H
#define BOOT_FLOW_H

/* ═══════════════════════════════════════════════════════════════════════════
 *  boot_flow —— 启动流程层
 *
 *  职责：把「引导进度 / 引导结论行 / WS2812 状态灯」这三件事从 main.c 里
 *        抽出来独立成模块，main.c 只保留业务编排（何时上电、何时连 WiFi、
 *        何时起任务）。
 *
 *  本模块在 2026-09-24 由 main.c 原样搬移而来（P1-2），**行为零变化**：
 *    · 进度上报的两环节加权逻辑（IMU / WiFi 各占一半）原样保留；
 *    · 引导结论行的「串口 + 引导页 + PSRAM 环形区」三路输出原样保留；
 *    · WS2812 状态灯的时序（黄 → 结果色 10s → 闪 5s → 灭）与
 *      崩溃红灯（慢脉冲 1.5s × 5）原样保留。
 *
 *  编译期开关（与搬移前完全一致，改这里等价于改原 main.c 顶部）：
 *    · APP_BOOT_SCREEN   —— 引导页是否存在（0 时进度/日志退化为空操作）
 *    · APP_WS2812_BOOT_LED / APP_WS2812_CRASH_LED —— 状态灯开关
 *
 *  ⚠️ 线程安全：进度上报与结论行由 GUI 侧自带互斥锁与节流，可多任务调用；
 *      WS2812 的 begin/finish 只能在 app_main 单任务里按序调用。
 * ═══════════════════════════════════════════════════════════════════════════ */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ── 引导页是否存在（实现侧 boot_flow.c 与调用侧必须共用同一份真相）── */
#ifndef APP_BOOT_SCREEN
#define APP_BOOT_SCREEN 1
#endif

/* ── WS2812 板载灯（GPIO48）状态指示开关 ──
   时序：引导阶段（进度条进行中）= 黄色；
        初始化结束按结果着色：成功绿色 / 失败红色；
        结果色保持 10s → 闪烁 5s → 熄灭。 */
#ifndef APP_WS2812_BOOT_LED
#define APP_WS2812_BOOT_LED 1
#endif
#ifndef APP_WS2812_CRASH_LED
#define APP_WS2812_CRASH_LED 1 /* 0 = 关闭崩溃红灯（完全退回原行为） */
#endif

/** 引导环节（总进度 = 两环节平均值） */
typedef enum {
  BOOT_PART_IMU = 0, /* I2C/BMP280/AHT20/LSM6DS3 初始化 + 陀螺零偏校准 */
  BOOT_PART_WIFI,    /* WiFi 连接 + 阿里 NTP 授时 */
  BOOT_PART_NUM
} boot_part_t;

/**
 * @brief 上报某个环节的进度（0..100），两环节加权成总进度后交给 GUI
 * @param part 环节（IMU / WiFi+授时）
 * @param pct  该环节的完成度（>100 会被钳到 100）
 * @param msg  阶段文案（NULL = 只推进度不改文案），全 ASCII、<= 20 字符
 *
 * 与 boot_flow_tick() 共用同一个出口 ⇒ 推给引导页的值恒等于
 * max(总进度, 时间下限)（上限 97）。见 boot_flow_tick() 的说明。
 *
 * 注意：GUI 侧自带节流与 LVGL 锁，重复上报同一百分比不产生 LVGL 调用，
 *       所以可以放心地高频上报（例如每 100ms 一次）。
 */
void boot_flow_report(boot_part_t part, uint8_t pct, const char *msg);

/**
 * @brief 引导看门狗每次循环调用：推进「时间下限」并按统一口径推送进度
 * @param floor_pct 时间下限（调用方按每 100ms +3% 递增；>100 无意义）
 *
 * 🔴 2026-09-24 新增，用于修「初始页进度条来回跳动」：
 *   修前有两个进程各推同一个进度条 —— boot_flow_report() 推「真实总进度」，
 *   main.c 的引导看门狗循环推「带时间下限的进度」。两者值域不同（后者最多
 *   领先 30%+），交替写入 ⇒ 条被反复推高又拉回（实测 `92% → 100% → 97% → 100%`）。
 *   ⇒ 现在**只有本函数与 boot_flow_report() 会推**，且都经过内部同一个
 *   boot_push_progress()（= max(总进度, 时间下限)，上限 97）⇒ 只有一个值源。
 *
 * msg 不受影响（本函数只推进度，阶段文案仍由 boot_flow_report 负责）。
 */
void boot_flow_tick(uint8_t floor_pct);

/**
 * @brief 上报一行初始化结论：**同时**打串口日志 + 引导页中文日志行
 * @param text 单行文本（中文，建议 <= 11 个全角字符；超宽由 GUI 侧截断）
 * @param ok   true = 成功（行尾绿色 ✅），false = 失败/不可用（整行红字）
 *
 * 串口那一路用独立 TAG "BOOT"，形如：
 *     I (1234) BOOT: AHT20温湿度传感器就绪！ ✅
 * 终端请设成 UTF-8 才能正常显示中文（Windows classic 串口终端默认 GBK
 * 会乱码）。
 *
 * 与 boot_flow_report() 的分工：report 只驱动进度条与"当前阶段"（会被下一条
 * 文案覆盖），这里留下的行**不会被覆盖**；GUI 侧是终端式滚动列表。
 */
void boot_flow_log_line(const char *text, bool ok);

/** 上报 PSRAM 结果行（引导页日志用，单位换算在这里做，调用点只给字节数）。 */
void boot_flow_log_psram(size_t total_bytes, size_t free_bytes);

/** 引导期失败计数（boot_flow_log_line(ok=false) 的次数）。
    用途：给 WS2812 结果灯判断"初始化整体是否成功"。 */
uint32_t boot_flow_fail_count(void);

/** 只读查询：当前总进度（两环节平均值，0..100）。
    ⚠️ 进度条推送**不经过**本函数 —— 推送统一走 boot_flow_tick() /
    boot_flow_report() 内部的 boot_push_progress()（那里还要与时间下限取 max
    并钳上限）。本接口是留给"只读观察进度"（诊断日志 / 将来扩展）用的。 */
uint32_t boot_flow_overall_pct(void);

/** 某环节是否已上报到 100%。引导页看门狗循环用。 */
bool boot_flow_part_done(boot_part_t part);

/** 某环节当前百分比（0..100）。引导页看门狗循环用（超时日志）。 */
uint8_t boot_flow_part_pct(boot_part_t part);

/** 引导开始：正常 = 黄色（"正在初始化"）；崩溃复位 = 红色常亮。 */
void boot_flow_led_begin(void);

/** 初始化结束：结果色保持 10s → 闪烁 5s → 熄灭（**阻塞 15s**）。
    ⚠️ 必须在 app_main 末尾调用；崩溃复位时改走"慢脉冲红 1.5s × 5"分支。 */
void boot_flow_led_finish(bool init_ok);

#endif /* BOOT_FLOW_H */

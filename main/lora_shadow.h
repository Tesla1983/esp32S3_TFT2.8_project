/**
 * @file lora_shadow.h
 * @brief M8-1.5 Blood LoRa 接收链影子旁路 —— S0 空 stub 接口。
 *
 * 设计见 docs/blood-shadow-bypass.md：
 *   · 注入点：process_line() 取得 C lp_parse() 结果后、业务分支前调用 lora_shadow_offer()，
 *     覆盖 parse_nnmi() 提取的全部原始帧（含 C 拒绝的帧）；
 *   · offer 仅做非阻塞投递，不得在 lora_task 内阻塞/打日志/分配堆；
 *   · S0 阶段（本文件）只有空 stub + CMake 开关，真实实现（静态队列、影子消费者任务、
 *     Blood Executor、C/B 差分、DIAG_LORA_SH）在 S1A/S1B 实现；
 *   · APP_LORA_SHADOW=0（默认）时调用被编译掉，OFF 固件不链接 Blood、无任何行为变化。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lora_proto.h"

#ifndef APP_LORA_SHADOW
#define APP_LORA_SHADOW 0
#endif

/** 影子统计快照（S0 全 0 占位；S1B 起由独立影子模块维护，不混入 lora 的 s_mux）。 */
typedef struct {
    uint32_t produced;
    uint32_t processed;
    uint32_t dropped;
    uint32_t qmax;
    uint32_t ok_ok;
    uint32_t rej_rej;
    uint32_t ok_rej;
    uint32_t rej_ok;
    uint32_t field_diff;
    uint32_t traps;
    uint32_t exec_fail;
    uint32_t disabled;
} lora_shadow_stats_t;

/** 初始化影子模块（S1A：静态队列/任务/Executor 初始化；失败只关闭影子不影响 lora_task）。 */
void lora_shadow_init(void);

/**
 * @brief 非阻塞投递一条原始帧到影子旁路。
 *
 * @param raw         parse_nnmi() 提取的原始二进制帧（含 C 拒绝的帧）
 * @param raw_len     原始帧长度
 * @param c_ok        C lp_parse() 的结果；c_ok==false 时 c_frame 字段未定义，不得读取
 * @param c_frame     C 解析结果（仅 c_ok==true 有效）
 * @param src         模块报告的源地址
 * @param has_src     是否带源地址字段
 * @param rssi        模块报告的 RSSI
 * @param has_rssi    是否带 RSSI 字段
 */
void lora_shadow_offer(const uint8_t *raw, uint16_t raw_len, bool c_ok,
                       const lp_frame_t *c_frame, uint8_t src, bool has_src,
                       int8_t rssi, bool has_rssi);

/** 读取影子统计快照（短临界区拷贝；供 DIAG_LORA_SH 1 Hz 输出）。 */
void lora_shadow_get_stats(lora_shadow_stats_t *out);

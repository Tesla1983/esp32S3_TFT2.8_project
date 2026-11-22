/**
 * @file goose_ec11_bridge.h
 * @brief Goose 写的 EC11 正交解码器 —— 旁路接入（只观察，不参与 LVGL 输入）。
 *
 * 目的：在 ③ 测试屏上同时显示「主链路 PCNT 计数」与「Goose 解码结果」，
 *       两者对照即可确认 Goose 模块在真板上工作正常。
 *
 * 数据流（与 POC 验证过的形态一致）：
 *   GPIO5/15 双边沿中断 → ISR 只 xQueueSendFromISR → 24KB 任务 attach
 *   → ec11_step() → 结果存入临界区保护的标量 → ③ 屏读取。
 *
 * 🔴 为什么不把 Goose 放进 ISR：attach 要 calloc、Goose 调用可能进临界区，
 *    两者都不属于 ISR 上下文。产品形态只能是"ISR 入队、任务消费"。
 *
 * 🔴 为什么是旁路：主链路（10 ms 采样的 ec11_probe + PCNT + LVGL encoder）
 *    是已验证的交互路径，本文件一行都不碰它，只并行读同一对引脚电平。
 *    轮询读电平与边沿中断互不影响，因此两套解码器可同时运行。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 把一次采样到的 A/B 电平喂给 Goose 解码器（非阻塞）。
 *
 * 由 ec11_probe.c 的采样任务每 10 ms 调用一次。内部只做一次
 * xQueueSend(…, 0)，不取锁、不分配、不等待，因此不会拖慢采样节拍。
 * 真正的 ec11_step() 在独立任务里跑（Goose 要求调用线程先 attach，
 * 而采样任务的栈只有几 KB）。
 *
 * @param a GPIO5 电平 0/1
 * @param b GPIO15 电平 0/1
 */
void goose_ec11_feed(int a, int b);

/**
 * 读取旁路解码结果（临界区内一次取走，可在任意任务调用）。
 *
 * @param out_pos     相位步数（顺时针 +，逆时针 −）；可为 NULL
 * @param out_detents 格数 = pos / 4；可为 NULL
 * @param out_ready   Goose 运行时是否已就绪；可为 NULL
 */
void goose_ec11_read(int32_t *out_pos, int32_t *out_detents, bool *out_ready);

/**
 * 启动 Goose 运行时（在 app_main 里调一次，失败降级不 abort）。
 *
 * 启动后 goose_ec11_feed() 才真正生效；未启动时喂入的边沿被忽略，
 * ③ 屏显示 "GOOSE --"。
 */
void goose_ec11_start(void);

#ifdef __cplusplus
}
#endif

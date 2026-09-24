/**
 * @file twdt.h
 * @brief 阶段 2「看门狗覆盖面」：把业务任务订阅到任务看门狗（TWDT）。
 *
 * 背景（为什么需要这一步）：
 *   TWDT 默认只盯每个 CPU 的 IDLE 任务。官方设计假设是「IDLE 能跑 ⇒ 没有任务
 *   长期独占 CPU」。但这个等价关系在本工程**不成立**：
 *   三个常驻任务（wifi / sensor_display / usb_serial_jtag）都在 APP_CPU(core 1)
 *   且都会定期让出（10s / 50ms / 10ms），于是 core1 的 IDLE 一直在被喂 →
 *   「主循环还在转就永不超时；真卡死时任务仍持 CPU 却也还在喂狗」。
 *   换句话说：现有 TWDT 对**业务逻辑假死**完全没有覆盖。
 *
 *   本模块把三个业务任务**自己**订阅进 TWDT。订阅后语义变为
 *   「所有被订阅任务都必须各自调用 esp_task_wdt_reset()，任一个不喂即超时」
 *   —— 这正是需要的"一卡全卡"效果。
 *   官方 API 文档（esp_task_wdt_reset）原文：
 *     "If one or more subscribed tasks fail to reset the TWDT on their own
 *      behalf, a TWDT timeout will occur."
 *
 * ⚠️ 句柄来源铁律：
 *   订阅**必须**使用 xTaskCreatePinnedToCore 的 out 参数回填的句柄。
 *   禁止用 xTaskGetHandle("名字") 反查，理由见 diag.h 的详细说明
 *   （本项目任务名长度 ≥ 16，反查要么 panic 要么静默返回 NULL）。
 *   注意 esp_task_wdt_add(NULL) 的 NULL 语义是"当前任务"，与本模块无关。
 *
 * 设计约束（与阶段 0/1 一致的"只增不改"原则）：
 *   - 不引入新任务、不改变任何任务的优先级/栈/周期
 *   - 不改变 CONFIG_FREERTOS_HZ
 *   - 本阶段**保持 CONFIG_ESP_TASK_WDT_PANIC 关闭**：超时只打印告警 + 回溯，
 *     不重启。先观察一段时间确认无正常路径误报，再单独评估是否开启 panic。
 */
#pragma once

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 订阅三个常驻业务任务到 TWDT。
 *
 * 必须在三个任务都创建完成之后调用（需要句柄有效）。
 * 内部会做：
 *   1) 编译期断言超时预算合理（喂狗周期 << TWDT 超时）
 *   2) 逐个 esp_task_wdt_add()，失败只告警不中断（看门狗是增强，不是启动前置条件）
 *   3) 打印一张订阅结果表，便于上板一眼确认
 *
 * @param hdl_wifi    wifi_task 句柄（xTaskCreatePinnedToCore 的 out 参数）
 * @param hdl_sensor  sensor_display_task 句柄
 * @param hdl_usb     usb_serial_jtag_task 句柄
 *
 * @note 传 NULL 表示该任务创建失败，会被跳过并告警。
 */
void twdt_subscribe_business_tasks(TaskHandle_t hdl_wifi,
                                   TaskHandle_t hdl_sensor,
                                   TaskHandle_t hdl_usb);

/**
 * @brief 订阅状态查询（供诊断/日志用）。
 * @return 当前成功订阅的任务数（不含 idle task）。
 */
int twdt_subscribed_count(void);

/**
 * @brief 喂狗（供已订阅任务在每轮循环调用）。
 *
 * 内部调 esp_task_wdt_reset()，并顺带把 ISR 标记的超时事件搬到 RTC 黑匣子。
 * 对"未订阅"返回值做了静默处理，正常路径无日志。
 *
 * @param label 短标签，仅用于失败定位（传静态字面量）
 */
void twdt_feed(const char *label);

/**
 * @brief 仅搬运 ISR 侧的超时事件到 RTC 黑匣子（不喂狗）。
 *        供 1Hz 诊断点调用，作为 twdt_feed 之外的兜底路径。
 */
void twdt_poll_isr_event(void);

#ifdef __cplusplus
}
#endif

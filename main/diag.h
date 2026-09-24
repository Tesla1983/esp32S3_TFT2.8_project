/**
 * @file diag.h
 * @brief 阶段 0「观测能力」：任务栈水位、堆水位、重启原因、RTC 黑匣子。
 *
 * 设计原则（重要）：
 *   本模块**只增不改** —— 所有功能都是新增的只读采样，不改变任何既有运行路径、
 *   不改动任务优先级/栈大小/tick 率、不引入任何阻塞或互斥。对现有稳定版本的
 *   行为影响为零，这是它能安全上到已烧录设备上的前提。
 *
 * 三个观测维度：
 *   1. 任务栈水位  —— 回答"WIFI_TASK_STACK_SIZE 4096 / SENSOR_TASK_STACK_SIZE
 *      8192 到底够不够"。用 uxTaskGetStackHighWaterMark 量出历史最低余量。
 *   2. 堆水位与碎片 —— 回答"PSRAM + CLIB malloc 方案长期运行会不会碎片化"。
 *      关键判据是 largest_free_block 是否持续下降（碎片）而非 free_size。
 *   3. RTC 黑匣子  —— 跨复位保留的关键事件记录（重启原因、panic 时的 PC/LR、
 *      TWDT 超时次数、栈水位历史最低值）。掉电重启后仍可回读。
 *
 * 用法：
 *   - 启动早期调用 diag_early_boot()  —— 打印重启原因 + 回读上次黑匣子
 *   - 各任务开头调用 diag_task_register()  —— 登记要监控的任务
 *   - 任一周期任务里调用 diag_periodic()   —— 周期性采样 + 打印（1 Hz 建议）
 *   - 需要时调用 diag_dump()               —— 手动打印一次完整快照
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 最多监控的任务数（三个常驻任务 + app_main + LVGL 端口任务，留余量）。 */
#define DIAG_MAX_TASKS 8

/* ── RTC 黑匣子结构体 ──
   放在 RTC_NOINIT 段：软重启（panic/TWDT/esp_restart）与深睡唤醒后内容保留，
   但**冷启动（断电 / EN 复位）会丢失**。这是硬件特性，无法绕过；冷启动时靠
   魔数校验识别出"无效"，退化为"无历史记录"而不是读到垃圾值。

   容量约束：结构体当前 sizeof = 88 B（22 个 uint32_t，含 padding 对齐）。
   （DIAG_MAX_TASKS=8 ⇒ 22 个 uint32_t。旧注释的 68 B / 17 个是
   DIAG_MAX_TASKS=5 时代的残留，本次按当前定义重算。）
   ESP32-S3 的 RTC 慢速内存（.rtc_noinit 所在）容量有限（约 8 KB，且与
   RTC_DATA / 深睡保留内存共享），因此**新增字段必须克制**；
   若将来需要存大块数据，应改为存到 NVS 而非继续扩大本结构体。 */
typedef struct {
  uint32_t magic;          /* DIAG_BLACKBOX_MAGIC，用于校验有效性 */
  uint32_t version;        /* 结构体版本，字段变化时递增以便识别旧数据 */
  /* ── 两个启动计数，语义严格区分（曾经混用同一个字段，导致日志误导）──
     boot_count        : 自 RTC 段有效以来的**累计**启动次数，跨软重启累加，
                         永不归零（除非 RTC 段失效/冷启动）。用于回答
                         "这块板子一共重启了多少次"。
     session_boot_count: **本次上电会话**内的启动次数。仅当复位原因是真正
                         的冷启动（POWERON / EXT / BROWNOUT / 上电类）才归零
                         重计；软复位、看门狗、panic、USB 主机复位等均继续累加。
                         用于回答"刚烧录完这次是第几次启动"。

     ⚠️ 历史教训（2026-09-19）：早期版本把这两个语义压进 boot_count 一个字段，
     于是它同时承担"计数器"和"累加器"两个角色。重启循环事故期间每次 panic 都
     +1，攒出 1557 这样的基数，日志打印"第 1557 次启动"看似正常却完全无法回答
     "这是不是烧录后的第一次启动"。两个语义必须分开，否则该诊断项没有价值。 */
  uint32_t boot_count;         /* 累计启动次数（跨软重启累加，不归零） */
  uint32_t session_boot_count; /* 本次上电会话内的启动次数（真冷启动才归零） */
  uint32_t last_reset_reason; /* esp_reset_reason_t 的原始值 */
  uint32_t panic_count;    /* 观测到的 panic 次数（本模块无法直接捕获，预留） */
  uint32_t twdt_timeout_count; /* 任务看门狗超时次数（由外部上报） */
  /* 各任务栈水位历史最低值（字节）。顺序与 diag_task_register 调用顺序一致 */
  uint32_t stack_low_water[DIAG_MAX_TASKS];
  uint32_t stack_low_water_valid; /* 位图：第 N 位 = stack_low_water[N] 有效 */
  /* 堆水位历史最低值 */
  uint32_t heap_internal_min_free;
  uint32_t heap_spiram_min_free;
  /* ── 【P0-3/R8】PSRAM 碎片指标（v3 新增）──
     P0-3 的目标是 PSRAM 的**碎片**而非总量：总量稳定而最大空闲块萎缩
     即为碎片。此前只打总量，正是 free_size 单看会掩盖问题的盲区。 */
  uint32_t heap_spiram_min_largest_block; /* PSRAM 历史最小最大空闲块 */
  uint32_t heap_spiram_min_free_blocks;   /* PSRAM 历史最少空闲块数 */
  uint32_t heap_internal_min_largest_block; /* 碎片化关键指标的历史最差 */
  uint32_t checksum; /* 简单累加和，防止读到半写入的垃圾数据 */
} diag_blackbox_t;

/**
 * @brief 启动早期调用：初始化黑匣子（校验/滚动/累加启动次数）并打印重启原因。
 *
 * 必须在 app_main 最开头附近调用（早于任何可能失败的初始化），
 * 这样即使后续初始化 abort，黑匣子里的启动次数也已正确累加。
 */
void diag_early_boot(void);

/**
 * @brief 登记一个要监控栈水位的任务。
 *
 * @param handle 任务句柄。**必须传 xTaskCreatePinnedToCore 的 out 参数回填的
 *               句柄**；传 NULL 表示"当前任务"（uxTaskGetStackHighWaterMark(NULL)
 *               即查询调用者自身）。
 * @param name   便于日志阅读的短名（**必须是静态字符串**，不复制）
 * @return 槽位索引（<0 表示槽位已满）
 *
 * ⚠️ 不要用 xTaskGetHandle("任务名") 反查句柄来喂这个参数，两个独立原因：
 *   1) xTaskGetHandle 首行断言 strlen(name) < configMAX_TASK_NAME_LEN
 *      （tasks.c:2864）。本项目该值为 16，即名字必须 ≤ 15 字符；超长直接 panic。
 *   2) 创建任务时名字会被 FreeRTOS 截断到 15 字符存入 TCB（tasks.c:1103），
 *      查询侧不截断 ⇒ 长度 ≥ 16 的名字永远查不到，返回 NULL。
 *      而 NULL 在本接口里是合法的"当前任务"语义，于是会**静默量错对象**。
 *   本项目 "sensor_display_task"(19)、"usb_serial_jtag_task"(20) 两条都命中。
 *
 * 注意：只存指针不复制字符串，调用方需保证 name 生命周期覆盖整个运行期
 * （传字面量即可）。
 */
int diag_task_register(void *handle, const char *name);

/**
 * @brief 周期性采样并（按节流）打印诊断信息。
 *
 * 建议由某个 1 Hz 的既有周期任务调用。内部有 1 s 节流，重复高频调用无副作用。
 * 采样内容包括：各任务栈余量、堆余量、最大可分配块。
 */
void diag_periodic(void);

/**
 * @brief 打印一次完整快照（不节流），用于需要时手动触发。
 */
void diag_dump(void);

/**
 * @brief 上报一次任务看门狗超时（供未来启用 TWDT 回调时调用）。
 *        当前未启用看门狗，此接口预留，计入黑匣子计数。
 */
void diag_note_twdt_timeout(void);

/**
 * @brief 黑匣子只读访问（供上层读取栈水位做决策，例如调整栈大小）。
 * @return 指向 RTC 段结构体的指针；调用方不得释放。
 */
const diag_blackbox_t *diag_blackbox_get(void);

#ifdef __cplusplus
}
#endif

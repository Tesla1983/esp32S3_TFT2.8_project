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

/* ══════════ 【阶段 4.2】堆碎片主动告警 ══════════
   诉求：此前本模块只有"周期快照 + 事后判据"（`diag_periodic` 打 `largest`），
   **没有**"碎片超阈值即告警" ⇒ 无人值守时碎片化要等人工翻日志才发现。

   ── 🔴 为什么不能沿用「碎片率 = 1 − largest/free」──
   2026-09-25 在本板实测（健康固件：45 s 冷启动样本 + 既有 8 h 长跑结论）：
     内部堆 `free` ∈ [63.9 K, 80 K] 波动，而 `largest_free_block`
     **恒定 31 744 B**（45 s 内 4 个唯一采样值里 free 变了 4 次，它一次没变）。
   代进碎片率公式 ⇒ **健康状态下的"碎片率"就已经是 0.52~0.61**。
   原因：内部堆天然是"一个大块 + 若干小区"的结构（DRAM/IRAM 由多个 heap
   区段拼成 + 开机期静态分配切出固定小区），**这不是碎片**。
   ⇒ 对内部堆套比例阈值 = 100% 误报。
   这正是文档里「等 4.3 长周期数据再定阈值」迟迟定不下来的真实原因：
   **口径选错了，不是数据不够** —— 再多数据也算不出一个可用的 ratio 阈值。

   ── 采用的判据（预热 + 两级 + 去抖 + 沿触发）──
   只锚一个量：`largest_free_block(MALLOC_CAP_INTERNAL)` 相对**本机基线**的下降。
     · 预热    = 前 `DIAG_HEAP_FRAG_WARMUP_SAMPLES` 拍**只学基线、不判定**。
                 为什么必须有：基线是"本机健康上限"，必须在判定开始前收敛。
                 实测踩过 —— 没有预热时，第一拍若是低值（演练注入 / 早期瞬态）
                 就把基线钉在低值上，告警文案会打出"基线 8192 B"这种自相矛盾
                 的输出，且相对判据被削弱、硬下限提前生效。
     · BASE    = 预热期与运行期观测到的 largest **最大值**（单调向上收敛）。
                 为什么不用编译期常量当基线：31 744 B 依赖本版固件的静态/
                 初始化分配量，改内存相关配置就会变 ⇒ 只有"本机实测基线"
                 能跨配置自适应。
     · 告警    = `largest < BASE × 75%`（下降 ≥25% ⇒ 连续块被切碎）
     · 硬兜底  = `largest < DIAG_HEAP_FRAG_FLOOR`（16 384 B）
                 相对判据抓"运行期逐渐碎化"；兜底抓"这台机器**一开机**就是
                 碎的" —— 那种情况下 BASE 本身偏低、相对判据会跟着变松，
                 所以必须有一个**不随基线漂移**的硬下限。
                 🔴 但兜底**只在 `BASE ≥ 下限` 时才生效**：若本机健康基线本身
                 就低于该下限（例如开了 TLS 之后 mbedTLS 的静态/初始化缓冲把
                 内部堆最大块压到 16 KB 以下），那是**配置差异、不是碎片** ⇒
                 此时报的是假警（实测踩点：条件化之前，只要基线低于下限，
                 开机第一拍就会打一条 E 级告警）。
     · 去抖    = 连续 3 拍（= 3 s）都满足才确认，挡掉"一次瞬时大分配把
                 largest 短暂拉低"的假阳性。
     · 沿触发  = 只在"正常→异常"跳变时写一条 E 级并**入错误档案**
                 （⇒ 经 MQTT 上报，无人值守可事后复盘）；已在告警态时不重复写
                 —— 否则 1 Hz × 长时间 = 刷爆 16 KB 环（同陷阱 107 的教训）。
                 恢复时写一条 W 级且**不入环**（恢复是正常事件，不该挤掉故障记录）。

   告警**只观察、不干预**：不改业务路径、不做内存回收、不复位
   （与 heartbeat.c 同一纪律：观测组件不该影响业务）。
   ⚠️ 观测对象是**内部堆**：项目自有代码在内部堆上没有大额运行期分配
     （errlog / ringlog / 画布缓冲全走 PSRAM，LVGL 用自带的静态内存池）
     ⇒ 这里实际观测的是"上游组件（lwIP / WiFi / 未来若启用 TLS）突发大块
     分配"的余量，以及"给未来新增内部堆分配留的余地"。 */

/**
 * @brief 【阶段 4.2】堆碎片告警**演练开关**（注入点）。
 *
 * 取值：
 *   0 = 关闭（**默认；交付态必须是 0**）
 *   1 = 从**判据预热结束之后**起，把喂给判据的 largest 伪造为 8 192 B；
 *       直到本次开机满 `APP_HEAP_FRAG_DRILL_STOP_MS` 才撤除（回到真值）。
 *
 * 为什么这样设计 —— **一次注入覆盖双向**：
 *   · 注入期：证明「判据 → 去抖 → 沿触发 → E 级日志 → errlog → MQTT →
 *     健康位 → 屏幕」整条链路真的会响，且**恰好响一次**（验证防刷环）。
 *   · 撤除后：largest 回真值 ⇒ 证明**恢复路径**也会走（W 级日志 + 健康位回 0）。
 *   ⇒ 单次演练同时验证"报得出"与"停得下"，不必为验证恢复再烧一版。
 *
 * 🔴 **注入起点必须晚于判据预热**：预热期的任务是"学基线"，若让它吃到伪值，
 *    基线会被钉在 8 192 B —— 实测踩过，告警文案打出「基线 8192 B，阈值 6144 B」
 *    这种自相矛盾的输出，且相对判据失效、只剩硬下限在兜。故注入条件里带了
 *    `s_heap_frag_warmup >= DIAG_HEAP_FRAG_WARMUP_SAMPLES`。
 *
 * 🔴 注入点必须在**判据之前**：伪造的是喂给判据的**观测输入**，不是判据输出。
 *    放在判据之后就成了"判据说没事、日志说有事"，两条证据不同源。
 *    阈值逻辑 / 去抖 / 沿触发 / 四通道告警全部**真跑**，只有数字是假的。
 *    这与 `APP_LCD_FAIL_DRILL`（伪造面板通信失败）、`APP_HEALTH_DRILL`
 *    （伪造降级位）是同一手法。
 *
 * 🔴 为什么不伪造"真实碎片"：把内部堆真的切碎需要**持有 ≈28 KB 连续块 3 s
 *    以上**（跨过去抖窗口），那会真实压缩运行时余量、有把稳定固件搞崩的风险。
 *    演练不该以牺牲"已验证稳定性"为代价（项目红线）。
 *
 * ⚠️ 演练期间串口那行 `堆 int=…K(块31K)` 打印的仍是**真值**，只有告警判据
 *    吃的是伪造值 —— 这是刻意的：注入发生在 `diag_heap_frag_step()` 内部、
 *    在 `diag_periodic` 的历史最低值统计**之后**，因此不会污染 RTC 黑匣子里的
 *    `heap_internal_min_largest_block`（伪值跨复位保留会毁掉真诊断）。 */
#define APP_HEAP_FRAG_DRILL 0

/** 【阶段 4.2】演练撤注时刻（ms）：本次开机满这么久之后停止伪造（验证恢复路径）。 */
#define APP_HEAP_FRAG_DRILL_STOP_MS 40000u

/**
 * @brief 【阶段 4.2】堆碎片告警状态快照。
 *
 * 语义：只读、无副作用、可从任意任务上下文调用（同 `heartbeat_liveness()`）。
 * 供 1 Hz 汇聚点合成健康位用。
 */
typedef struct {
  bool inited;           /**< 是否已建立本机基线（至少有效采样过一次） */
  bool frag_active;      /**< 当前处于碎片告警态（已过去抖） */
  uint32_t largest_now;  /**< 最近一次采样的内部堆最大连续块（B） */
  uint32_t largest_base; /**< 本机运行期基线（B），单调向上收敛 */
  uint32_t alert_count;  /**< 累计进入告警态次数（每次「正常→异常」沿 +1） */
} diag_heap_frag_t;

/**
 * @brief 取一次堆碎片告警状态快照（只读、无副作用）。
 */
diag_heap_frag_t diag_heap_frag(void);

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

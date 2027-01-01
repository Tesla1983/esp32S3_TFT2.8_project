#pragma once
/* Blood → ESP32-S3 运行时桥接组件（M4 分配器/ABI 契约 + M5 单一 Blood Executor）。
 *
 * 约束（实测口径见 docs/blood-port-verification.md）：
 *  - Blood 运行时按单执行上下文移植（TLS 降级为全局 + __blood_wasm_latch 重入闸）。
 *    所有 Blood 导出调用必须串行：常规业务统一走 blood_executor_run()；
 *    测试/初始化阶段的直接调用必须保证同一时刻只有一个调用者，且 ISR 禁止进入。
 *  - Blood std 堆分配要求 >= 8 字节对齐（IDF malloc 只保证 4 字节），
 *    因此运行时导出 malloc/calloc/realloc/free 已改绑到 m1_blood_*8 垫片。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 分配器垫片（供 Blood 运行时/IR 改写后的调用） ───────────────────────── */
void *m1_blood_alloc(uint32_t size, uint32_t align);
void  m1_blood_free(void *p, uint32_t size);
void *m1_blood_malloc8(uint32_t size);
void *m1_blood_calloc8(uint32_t n, uint32_t size);
void *m1_blood_realloc8(void *p, uint32_t size);
void  m1_blood_free8(void *p);

/* 故障注入（测试钩子）：>=0 表示再允许 n 次成功后，之后的分配全部失败；
 * -1 = 关闭。仅用于 OOM / realloc 失败路径测试。 */
void blood_bridge_alloc_fail_after(int n);

/* 分配器活动计数（M6.1 资源回收验收）：成功分配/释放的次数与字节数。
 * realloc 记为 1 alloc + 1 free（内部走 malloc8+free8）。 */
typedef struct {
    uint32_t allocs;
    uint32_t frees;
    uint64_t alloc_bytes;
    uint64_t free_bytes;
} blood_alloc_stats_t;

void blood_bridge_alloc_counters(blood_alloc_stats_t *out);
void blood_bridge_alloc_counters_reset(void);

/* trap 时刻的活动分配快照（M6.1.1 取证增强）：在 trap 垫片执行 longjmp 之前
 * 捕获。区分三种情况：快照 active_blocks=0 ⇒ 资源在进入更深层前已释放；
 * >0 且 trap 后 frees 补齐 ⇒ 资源存活到清理路径并被释放；
 * >0 且 trap 后未补齐 ⇒ longjmp 跳过清理（泄漏）。 */
void blood_bridge_last_trap_alloc_snapshot(blood_alloc_stats_t *out);

/* ── RTOS 服务垫片（Blood extern service Rtos 绑定符号） ─────────────────── */
void     m1_rtos_delay(uint32_t ticks);
uint32_t m1_rtos_tick(void);
int32_t  m1_rtos_sem_take(uint32_t handle, uint32_t ticks);
int32_t  m1_rtos_sem_give(uint32_t handle);

/* ── 受控 trap 捕获/返回（setjmp/longjmp 回 C 调用边界；非通用 unwind） ──── */
typedef int (*blood_bridge_fn_t)(void *arg);

typedef struct {
    int trapped;    /* 1 = 被 trap 中断；0 = 正常返回；<0 = 调用被拒绝（重入/未初始化） */
    int trap_kind;  /* Blood 运行时 trap kind（如 9=assert, 4=bounds, 19=bad free/alloc） */
    int trap_expr;  /* trap 表达式/位置标识（存在时） */
} blood_bridge_trap_info_t;

/* 在调用者栈帧上建立 setjmp 上下文后执行 fn(arg)；trap 时 longjmp 回此返回，
 * 填 info（trapped=1），并把 __blood_wasm_latch 复位为 0。
 * 注意：不提供嵌套——s_armed 期间再次调用返回 trapped=-1。
 * 未捕获路径（未经过本函数）直接 __builtin_trap() 保持原 panic 语义。 */
int blood_bridge_call(blood_bridge_fn_t fn, void *arg, blood_bridge_trap_info_t *info);

/* ── 单一 Blood Executor（FreeRTOS 单任务 + 请求队列） ───────────────────── */
typedef struct {
    uint32_t jobs_done;
    uint32_t jobs_failed;
    uint32_t traps;
    uint32_t stack_hwm_bytes;  /* 最近一次采样的执行器任务栈高水位（字节） */
    int      last_trap_kind;
    /* M7.1.5 / M7.1.6 / M7.1.6.1 端到端分段耗时（微秒）与队列数量：
     * pool_wait   = blood_executor_run 入口 → 取到空闲槽位
     * wait        = 入队 → 执行器取出（请求队列等待）
     * exec        = blood_bridge_call 纯执行（不含结果拷贝/栈采样）
     * residual    = post_exec_residual = e2e - pool - wait - exec 的残差，
     *               含执行器写回结果/栈采样/统计/xSemaphoreGive/调用方恢复与
     *               计时开销，**不是纯调度唤醒延迟**
     * notify      = 真正的 signal→resume：xSemaphoreGive 前 → xSemaphoreTake 返回后
     * e2e         = blood_executor_run 入口 → 调用方从 xSemaphoreTake 恢复瞬间
     *               （不含之后的结果复制、统计更新、归还空闲槽位）
     * inflight_max    = 执行器 dequeue 时观察到的在途请求数（执行中 + 队列等待中）
     * queue_pending_max = 同次采样中纯等待的请求**数量**（不是微秒耗时；M7.1.6.1 更名） */
    uint32_t n_samples;
    uint64_t pool_sum_us, wait_sum_us, exec_sum_us;
    uint64_t residual_sum_us, notify_sum_us, e2e_sum_us;
    uint32_t pool_max_us, wait_max_us, exec_max_us;
    uint32_t residual_max_us, notify_max_us, e2e_max_us;
    uint32_t pool_min_us, wait_min_us, exec_min_us;
    uint32_t residual_min_us, notify_min_us, e2e_min_us;
    uint32_t inflight_max;
    uint32_t queue_pending_max;
} blood_executor_stats_t;

/* 创建 Executor 任务与队列；返回 0 成功，<0 失败。可重复调用（幂等）。
 * SMP 安全：0→创建中的状态转移在 portMUX 临界区内完成，双核并发调用
 * 只有一个获得初始化权，其余立即返回 -5（BLOOD_EXEC_INIT_CLAIMED）。 */
int blood_executor_init(void);

/* 读取初始化状态（临界区内快照）：0=未初始化 1=完成 <0=失败码/-5=他人创建中。 */
int blood_executor_init_state(void);
#define BLOOD_EXEC_INIT_CLAIMED (-5)

#ifndef BLOOD_EXECUTOR_TEST_API
#define BLOOD_EXECUTOR_TEST_API 1  /* 独立测试工程默认保留；正式主工程组件由 CMake 置 0 编译掉 */
#endif

#if BLOOD_EXECUTOR_TEST_API
/* ── 测试钩子（M5.1.1，正式集成禁止调用；正式主工程构建已编译掉）─────────────
 * fail_at: 1=req_q 创建失败 2=free_q 3=首个信号量 4=Executor 任务创建失败；
 * 只影响下一次 init。reset: 把状态机归零以便重试（注入路径已回滚干净）。 */
void blood_executor_test_fail_at(int fail_at);
void blood_executor_test_reset(void);

/* M5.1.2 组合实测钩子：init 前设置调度参数（core/priority/栈字节），
 * 未配置时用编译期默认（core1/p6/12288）。 */
void blood_executor_test_set_sched(int core, int prio, uint32_t stack_bytes);
/* 无在途请求时安全关停（业务侧先保证无提交者），状态归零可重新 init。 */
void blood_executor_test_shutdown(void);
#endif /* BLOOD_EXECUTOR_TEST_API */

/* 默认调度参数（与 blood_executor.c 编译期默认一致）：core1 / p6 / 12288B。 */
#define BLOOD_EXECUTOR_DEFAULT_CORE   1
#define BLOOD_EXECUTOR_DEFAULT_PRIO   6
#define BLOOD_EXECUTOR_DEFAULT_STACK  12288

/* 提交一个 Blood 调用任务并阻塞等待完成（队列满时阻塞 = 背压）。
 * fn 会在 Executor 任务上下文执行。返回 fn 的返回值；info 可传 NULL。 */
int blood_executor_run(blood_bridge_fn_t fn, void *arg, blood_bridge_trap_info_t *info);

void blood_executor_get_stats(blood_executor_stats_t *out);
/* 清零 M7.1.5 耗时统计窗口（不复位 jobs_done/traps 累计计数） */
void blood_executor_stats_reset(void);

#ifdef __cplusplus
}
#endif

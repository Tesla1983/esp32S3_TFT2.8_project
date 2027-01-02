/* 单一 Blood Executor（M5）：
 *
 *   FreeRTOS 业务任务 ──blood_executor_run()──▶ 请求队列 ──▶ Executor 单任务
 *                                                        └─ blood_bridge_call(fn, arg)  ← setjmp/trap 恢复
 *
 * 设计要点：
 *  - 所有 Blood 导出调用都在 Executor 任务里执行，天然串行，不再需要业务模块
 *    各自管理全局互斥量；业务任务通过请求队列 + 完成信号量提交并等待结果。
 *  - 固定槽位池（静态内存）+ 固定请求队列，队列满时提交方阻塞（背压），Executor
 *    始终在消费，不会死锁；无逐帧资源创建，不在运行时 malloc。
 *    注：队列/完成信号量/Executor 任务本身在 init 时用 FreeRTOS 动态创建接口
 *    一次性建立（非全部静态 RTOS 对象），详见 docs/blood-shadow-bypass.md 口径说明。
 *  - 每个任务用 blood_bridge_call() 包裹：trap 被捕获为 job 失败（记录 kind），
 *    清 latch 后继续服务下一个请求，不会整机 panic。
 */
#include "blood_bridge.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/portmacro.h"
#include <string.h>
#include "esp_timer.h"

#ifndef BLOOD_EXECUTOR_STACK_BYTES
#define BLOOD_EXECUTOR_STACK_BYTES 12288
#endif
#ifndef BLOOD_EXECUTOR_PRIORITY
#define BLOOD_EXECUTOR_PRIORITY 6
#endif
#ifndef BLOOD_EXECUTOR_CORE
#define BLOOD_EXECUTOR_CORE 1
#endif
#ifndef BLOOD_EXECUTOR_TEST_API
#define BLOOD_EXECUTOR_TEST_API 1
#endif

#define EXEC_QUEUE_LEN 8
#define EXEC_SLOT_NUM  8

typedef struct {
    blood_bridge_fn_t fn;
    void *arg;
    int rc;
    blood_bridge_trap_info_t info;
    SemaphoreHandle_t done;
    int64_t submit_us;         /* M7.1.5：提交时刻（esp_timer_get_time） */
    int64_t start_us;          /* M7.1.5：执行器取到请求的时刻 */
    int64_t notify_us;         /* M7.1.6.1：xSemaphoreGive 前的时刻 */
    int64_t call_start_us;     /* M7.1.6.2：紧邻 blood_bridge_call 前的时刻 */
    uint32_t exec_us;          /* M7.1.6：纯 Blood 执行耗时，供调用方扣减 */
} exec_req_t;

static QueueHandle_t s_req_q;      /* exec_req_t* */
static QueueHandle_t s_free_q;     /* exec_req_t* 空闲槽位 */
static exec_req_t s_slots[EXEC_SLOT_NUM];
static TaskHandle_t s_task;
static portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;
static blood_executor_stats_t s_stats;

static void executor_task(void *arg)
{
    (void)arg;
    exec_req_t *req = NULL;
    for (;;) {
        if (xQueueReceive(s_req_q, &req, portMAX_DELAY) != pdTRUE || !req) continue;
        int64_t start_us = esp_timer_get_time();
        req->start_us = start_us;
        uint32_t queued = (uint32_t)uxQueueMessagesWaiting(s_req_q);
        uint32_t inflight = queued + 1u; /* 含本请求（正在执行） */
        blood_bridge_trap_info_t ti;
        req->call_start_us = esp_timer_get_time(); /* M7.1.6.2：剔除排队深度采样开销 */
        int rc = blood_bridge_call(req->fn, req->arg, &ti);
        uint32_t exec_us = (uint32_t)(esp_timer_get_time() - req->call_start_us); /* 纯 Blood 执行 */
        req->exec_us = exec_us;
        req->rc = rc;
        req->info = ti;
        uint32_t hwm = (uint32_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
        taskENTER_CRITICAL(&s_stats_mux);
        if (ti.trapped) {
            s_stats.jobs_failed++;
            s_stats.traps++;
            s_stats.last_trap_kind = ti.trap_kind;
        } else {
            s_stats.jobs_done++;
        }
        s_stats.stack_hwm_bytes = hwm;
        /* M7.1.6：排队等待 + 纯执行耗时 + 在途/纯等待深度 */
        uint32_t wait_us = (start_us > req->submit_us)
                           ? (uint32_t)(start_us - req->submit_us) : 0u;
        if (s_stats.n_samples == 0u) {
            s_stats.pool_min_us = s_stats.wait_min_us = s_stats.exec_min_us =
                s_stats.residual_min_us = s_stats.notify_min_us =
                s_stats.e2e_min_us = UINT32_MAX;
        }
        if (wait_us > s_stats.wait_max_us) s_stats.wait_max_us = wait_us;
        if (wait_us < s_stats.wait_min_us) s_stats.wait_min_us = wait_us;
        if (exec_us > s_stats.exec_max_us) s_stats.exec_max_us = exec_us;
        if (exec_us < s_stats.exec_min_us) s_stats.exec_min_us = exec_us;
        s_stats.wait_sum_us += wait_us;
        s_stats.exec_sum_us += exec_us;
        if (inflight > s_stats.inflight_max) s_stats.inflight_max = inflight;
        if (queued > s_stats.queue_pending_max) s_stats.queue_pending_max = queued;
        s_stats.n_samples++;
        taskEXIT_CRITICAL(&s_stats_mux);
        req->notify_us = esp_timer_get_time(); /* M7.1.6.1：通知发出前瞬间 */
        xSemaphoreGive(req->done);
    }
}

/* 初始化状态机（M5.1.1，SMP 安全）：
 *   0 = 未初始化；1 = 完成；<0 = 失败（错误码）。
 * 0 → INIT_CLAIMED(-5) 的转移必须在 portMUX 临界区内做 check-and-set，
 * 否则双核同时调用会双双通过 check 并重复创建资源。
 * 资源创建不持锁（创建本身很慢且不可在中断/临界区阻塞），完成/失败时再进
 * 临界区发布终态；init_mux 同时保证 run()/get_stats 读到的状态有一致性。 */
#define BLOOD_EXEC_INIT_CLAIMED (-5)
static volatile int s_init_state;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

/* ── 测试钩子（M5.1.1/M5.1.2，正式集成不调用；正式主工程构建已编译掉）────── */
#if BLOOD_EXECUTOR_TEST_API
static volatile int s_inject_fail_at = -1; /* 1=req_q 2=free_q 3=首个信号量 4=任务 */
#endif
static int s_cfg_core = BLOOD_EXECUTOR_CORE;
static int s_cfg_prio = BLOOD_EXECUTOR_PRIORITY;
static uint32_t s_cfg_stack = BLOOD_EXECUTOR_STACK_BYTES;

#if BLOOD_EXECUTOR_TEST_API
/* M5.1.2：init 前配置调度参数（组合实测用）。未配置时用编译期默认。 */
void blood_executor_test_set_sched(int core, int prio, uint32_t stack_bytes)
{
    s_cfg_core = core;
    s_cfg_prio = prio;
    s_cfg_stack = stack_bytes ? stack_bytes : (uint32_t)BLOOD_EXECUTOR_STACK_BYTES;
}

/* M5.1.2：无在途请求时安全关停（业务侧必须先保证无提交者）。 */
void blood_executor_test_shutdown(void)
{
    taskENTER_CRITICAL(&s_init_mux);
    if (s_init_state != 1) {
        taskEXIT_CRITICAL(&s_init_mux);
        return;
    }
    s_init_state = 0; /* 先摘牌，阻止新提交 */
    taskEXIT_CRITICAL(&s_init_mux);
    vTaskDelay(pdMS_TO_TICKS(20)); /* 等 Executor 空转一拍 */
    if (s_task) { vTaskDelete(s_task); s_task = NULL; }
    for (int i = 0; i < EXEC_SLOT_NUM; i++) {
        if (s_slots[i].done) { vSemaphoreDelete(s_slots[i].done); s_slots[i].done = NULL; }
    }
    if (s_free_q) { vQueueDelete(s_free_q); s_free_q = NULL; }
    if (s_req_q) { vQueueDelete(s_req_q); s_req_q = NULL; }
}

void blood_executor_test_fail_at(int point)
{
    s_inject_fail_at = point;
}

/* 仅测试用：把状态机归零以便重试（不销毁已存在资源——注入路径已回滚干净） */
void blood_executor_test_reset(void)
{
    taskENTER_CRITICAL(&s_init_mux);
    s_init_state = 0;
    taskEXIT_CRITICAL(&s_init_mux);
}
#endif /* BLOOD_EXECUTOR_TEST_API */

int blood_executor_init(void)
{
    taskENTER_CRITICAL(&s_init_mux);
    int st = s_init_state;
    if (st == 1) {
        taskEXIT_CRITICAL(&s_init_mux);
        return 0;                              /* 已完成：幂等 */
    }
    if (st != 0) {
        taskEXIT_CRITICAL(&s_init_mux);
        return st;                             /* 失败或他人创建中：拒绝 */
    }
    s_init_state = BLOOD_EXEC_INIT_CLAIMED;    /* 独占初始化权 */
    taskEXIT_CRITICAL(&s_init_mux);

    int rc = 0;
    s_task = NULL;
#if BLOOD_EXECUTOR_TEST_API
#define BLOOD_TEST_INJECT(p) (s_inject_fail_at == (p))
#else
#define BLOOD_TEST_INJECT(p) (0)
#endif
    s_req_q = BLOOD_TEST_INJECT(1) ? NULL
              : xQueueCreate(EXEC_QUEUE_LEN, sizeof(exec_req_t *));
    s_free_q = (rc == 0 && !BLOOD_TEST_INJECT(2))
               ? xQueueCreate(EXEC_SLOT_NUM, sizeof(exec_req_t *)) : NULL;
    if (!s_req_q || !s_free_q) rc = -1;
    for (int i = 0; rc == 0 && i < EXEC_SLOT_NUM; i++) {
        s_slots[i].done = (i == 0 && BLOOD_TEST_INJECT(3))
                          ? NULL : xSemaphoreCreateBinary();
        if (!s_slots[i].done) rc = -2;
    }
    if (rc == 0) {
        for (int i = 0; i < EXEC_SLOT_NUM; i++) {
            exec_req_t *p = &s_slots[i];
            if (xQueueSend(s_free_q, &p, 0) != pdTRUE) { rc = -3; break; }
        }
    }
    if (rc == 0) {
        BaseType_t ok = BLOOD_TEST_INJECT(4)
                        ? pdFAIL : xTaskCreatePinnedToCore(executor_task, "blood_exec",
                                                (uint32_t)s_cfg_stack, NULL,
                                                (UBaseType_t)s_cfg_prio, &s_task,
                                                (BaseType_t)s_cfg_core);
        if (ok != pdPASS) rc = -4;
    }
#undef BLOOD_TEST_INJECT
#if BLOOD_EXECUTOR_TEST_API
    s_inject_fail_at = -1; /* 注入只影响一次 init 调用 */
#endif
    if (rc == 0) {
        memset(&s_stats, 0, sizeof(s_stats));
        taskENTER_CRITICAL(&s_init_mux);
        s_init_state = 1;
        taskEXIT_CRITICAL(&s_init_mux);
        return 0;
    }
    /* 回滚：逆序销毁已创建资源，保持失败态（再次调用返回同一错误码） */
    if (s_task) { vTaskDelete(s_task); s_task = NULL; }
    for (int i = 0; i < EXEC_SLOT_NUM; i++) {
        if (s_slots[i].done) { vSemaphoreDelete(s_slots[i].done); s_slots[i].done = NULL; }
    }
    if (s_free_q) { vQueueDelete(s_free_q); s_free_q = NULL; }
    if (s_req_q) { vQueueDelete(s_req_q); s_req_q = NULL; }
    taskENTER_CRITICAL(&s_init_mux);
    s_init_state = rc;
    taskEXIT_CRITICAL(&s_init_mux);
    return rc;
}

int blood_executor_init_state(void)
{
    taskENTER_CRITICAL(&s_init_mux);
    int st = s_init_state;
    taskEXIT_CRITICAL(&s_init_mux);
    return st;
}

int blood_executor_run(blood_bridge_fn_t fn, void *arg, blood_bridge_trap_info_t *info)
{
    blood_bridge_trap_info_t reject;
    memset(&reject, 0, sizeof(reject));
    reject.trapped = -1;
    if (blood_executor_init_state() != 1 || !fn) {
        if (info) *info = reject;
        return 0;
    }
    /* 禁止在 Executor 任务自身里同步提交（会自锁）；回调内直接调导出即可 */
    if (xTaskGetCurrentTaskHandle() == s_task) {
        if (info) *info = reject;
        return 0;
    }
    int64_t entry_us = esp_timer_get_time(); /* M7.1.6：含空闲槽位等待 */
    exec_req_t *req = NULL;
    if (xQueueReceive(s_free_q, &req, portMAX_DELAY) != pdTRUE || !req) {
        if (info) *info = reject;
        return 0;
    }
    req->fn = fn;
    req->arg = arg;
    req->rc = 0;
    memset(&req->info, 0, sizeof(req->info));
    (void)xSemaphoreTake(req->done, 0); /* 清掉可能残留的旧计数 */
    req->submit_us = esp_timer_get_time(); /* 入队起点（槽位已取得） */
    if (xQueueSend(s_req_q, &req, portMAX_DELAY) != pdTRUE) {
        xQueueSend(s_free_q, &req, portMAX_DELAY);
        if (info) *info = reject;
        return 0;
    }
    (void)xSemaphoreTake(req->done, portMAX_DELAY);
    const int64_t resume_us = esp_timer_get_time(); /* M7.1.6.1：调用方恢复瞬间 */
    int rc = req->rc;
    if (info) *info = req->info;
    /* M7.1.6 / M7.1.6.1：分段统计（pool / wait / exec / residual / notify / e2e） */
    taskENTER_CRITICAL(&s_stats_mux);
    uint32_t pool_us = (uint32_t)(req->submit_us - entry_us);
    uint32_t e2e_us = (uint32_t)(resume_us - entry_us);
    if (pool_us > s_stats.pool_max_us) s_stats.pool_max_us = pool_us;
    if (pool_us < s_stats.pool_min_us) s_stats.pool_min_us = pool_us;
    s_stats.pool_sum_us += pool_us;
    if (e2e_us > s_stats.e2e_max_us) s_stats.e2e_max_us = e2e_us;
    if (e2e_us < s_stats.e2e_min_us) s_stats.e2e_min_us = e2e_us;
    s_stats.e2e_sum_us += e2e_us;
    /* post_exec_residual = e2e - pool - wait - exec（逐样本精确扣减的残差，
     * 含写回/栈采样/统计/通知与恢复，不能等同于纯唤醒延迟） */
    uint32_t w = (req->start_us > req->submit_us) ? (uint32_t)(req->start_us - req->submit_us) : 0u;
    uint32_t residual = (e2e_us > pool_us + w + req->exec_us)
                        ? (e2e_us - pool_us - w - req->exec_us) : 0u;
    if (residual > s_stats.residual_max_us) s_stats.residual_max_us = residual;
    if (residual < s_stats.residual_min_us) s_stats.residual_min_us = residual;
    s_stats.residual_sum_us += residual;
    /* 真正独立的 signal→resume 计时：xSemaphoreGive 前 → xSemaphoreTake 返回后 */
    uint32_t notify_us = (req->notify_us > 0 && resume_us > req->notify_us)
                         ? (uint32_t)(resume_us - req->notify_us) : 0u;
    if (notify_us > s_stats.notify_max_us) s_stats.notify_max_us = notify_us;
    if (notify_us < s_stats.notify_min_us) s_stats.notify_min_us = notify_us;
    s_stats.notify_sum_us += notify_us;
    taskEXIT_CRITICAL(&s_stats_mux);
    xQueueSend(s_free_q, &req, portMAX_DELAY);
    return rc;
}

void blood_executor_get_stats(blood_executor_stats_t *out)
{
    if (!out) return;
    taskENTER_CRITICAL(&s_stats_mux);
    *out = s_stats;
    if (s_task) {
        out->stack_hwm_bytes = (uint32_t)uxTaskGetStackHighWaterMark(s_task) * sizeof(StackType_t);
    }
    taskEXIT_CRITICAL(&s_stats_mux);
}

void blood_executor_stats_reset(void)
{
    taskENTER_CRITICAL(&s_stats_mux);
    s_stats.n_samples = 0u;
    s_stats.pool_sum_us = s_stats.wait_sum_us = s_stats.exec_sum_us =
        s_stats.residual_sum_us = s_stats.notify_sum_us = s_stats.e2e_sum_us = 0u;
    s_stats.pool_max_us = s_stats.wait_max_us = s_stats.exec_max_us =
        s_stats.residual_max_us = s_stats.notify_max_us = s_stats.e2e_max_us = 0u;
    s_stats.pool_min_us = s_stats.wait_min_us = s_stats.exec_min_us =
        s_stats.residual_min_us = s_stats.notify_min_us = s_stats.e2e_min_us = UINT32_MAX;
    s_stats.inflight_max = s_stats.queue_pending_max = 0u;
    taskEXIT_CRITICAL(&s_stats_mux);
}

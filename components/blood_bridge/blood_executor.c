/* 单一 Blood Executor（M5）：
 *
 *   FreeRTOS 业务任务 ──blood_executor_run()──▶ 请求队列 ──▶ Executor 单任务
 *                                                        └─ blood_bridge_call(fn, arg)  ← setjmp/trap 恢复
 *
 * 设计要点：
 *  - 所有 Blood 导出调用都在 Executor 任务里执行，天然串行，不再需要业务模块
 *    各自管理全局互斥量；业务任务通过请求队列 + 完成信号量提交并等待结果。
 *  - 固定槽位池（静态内存）+ 固定请求队列，队列满时提交方阻塞（背压），Executor
 *    始终在消费，不会死锁；不在运行时 malloc。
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

#ifndef BLOOD_EXECUTOR_STACK_BYTES
#define BLOOD_EXECUTOR_STACK_BYTES 12288
#endif
#ifndef BLOOD_EXECUTOR_PRIORITY
#define BLOOD_EXECUTOR_PRIORITY 6
#endif
#ifndef BLOOD_EXECUTOR_CORE
#define BLOOD_EXECUTOR_CORE 1
#endif

#define EXEC_QUEUE_LEN 8
#define EXEC_SLOT_NUM  8

typedef struct {
    blood_bridge_fn_t fn;
    void *arg;
    int rc;
    blood_bridge_trap_info_t info;
    SemaphoreHandle_t done;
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
        blood_bridge_trap_info_t ti;
        int rc = blood_bridge_call(req->fn, req->arg, &ti);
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
        taskEXIT_CRITICAL(&s_stats_mux);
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

/* ── 测试钩子（M5.1.1/M5.1.2，正式集成不调用）────────────────────────── */
static volatile int s_inject_fail_at = -1; /* 1=req_q 2=free_q 3=首个信号量 4=任务 */
static int s_cfg_core = BLOOD_EXECUTOR_CORE;
static int s_cfg_prio = BLOOD_EXECUTOR_PRIORITY;
static uint32_t s_cfg_stack = BLOOD_EXECUTOR_STACK_BYTES;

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
    s_req_q = (s_inject_fail_at == 1) ? NULL
              : xQueueCreate(EXEC_QUEUE_LEN, sizeof(exec_req_t *));
    s_free_q = (rc == 0 && s_inject_fail_at != 2)
               ? xQueueCreate(EXEC_SLOT_NUM, sizeof(exec_req_t *)) : NULL;
    if (!s_req_q || !s_free_q) rc = -1;
    for (int i = 0; rc == 0 && i < EXEC_SLOT_NUM; i++) {
        s_slots[i].done = (i == 0 && s_inject_fail_at == 3)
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
        BaseType_t ok = (s_inject_fail_at == 4)
                        ? pdFAIL : xTaskCreatePinnedToCore(executor_task, "blood_exec",
                                                (uint32_t)s_cfg_stack, NULL,
                                                (UBaseType_t)s_cfg_prio, &s_task,
                                                (BaseType_t)s_cfg_core);
        if (ok != pdPASS) rc = -4;
    }
    s_inject_fail_at = -1; /* 注入只影响一次 init 调用 */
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
    if (xQueueSend(s_req_q, &req, portMAX_DELAY) != pdTRUE) {
        xQueueSend(s_free_q, &req, portMAX_DELAY);
        if (info) *info = reject;
        return 0;
    }
    (void)xSemaphoreTake(req->done, portMAX_DELAY);
    int rc = req->rc;
    if (info) *info = req->info;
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

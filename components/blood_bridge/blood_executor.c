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

static volatile int s_init_state; /* 0=未初始化 1=完成 <0=失败（含创建中拒绝并发） */

int blood_executor_init(void)
{
    if (s_init_state == 1) return 0;             /* 已完成：幂等 */
    if (s_init_state != 0) return s_init_state;  /* 失败或创建中：拒绝重复创建 */
    s_init_state = -5;                           /* 占位：并发初始化直接拒绝 */
    int rc = 0;
    s_req_q = xQueueCreate(EXEC_QUEUE_LEN, sizeof(exec_req_t *));
    s_free_q = xQueueCreate(EXEC_SLOT_NUM, sizeof(exec_req_t *));
    if (!s_req_q || !s_free_q) rc = -1;
    for (int i = 0; rc == 0 && i < EXEC_SLOT_NUM; i++) {
        s_slots[i].done = xSemaphoreCreateBinary();
        if (!s_slots[i].done) rc = -2;
    }
    if (rc == 0) {
        for (int i = 0; i < EXEC_SLOT_NUM; i++) {
            exec_req_t *p = &s_slots[i];
            if (xQueueSend(s_free_q, &p, 0) != pdTRUE) { rc = -3; break; }
        }
    }
    if (rc == 0) {
        BaseType_t ok = xTaskCreatePinnedToCore(executor_task, "blood_exec",
                                                BLOOD_EXECUTOR_STACK_BYTES, NULL,
                                                BLOOD_EXECUTOR_PRIORITY, &s_task,
                                                BLOOD_EXECUTOR_CORE);
        if (ok != pdPASS) rc = -4;
    }
    if (rc == 0) {
        memset(&s_stats, 0, sizeof(s_stats));
        s_init_state = 1;
        return 0;
    }
    /* 回滚：逆序销毁已创建资源，保持失败态（再次调用返回同一错误码） */
    if (s_task) { vTaskDelete(s_task); s_task = NULL; }
    for (int i = 0; i < EXEC_SLOT_NUM; i++) {
        if (s_slots[i].done) { vSemaphoreDelete(s_slots[i].done); s_slots[i].done = NULL; }
    }
    if (s_free_q) { vQueueDelete(s_free_q); s_free_q = NULL; }
    if (s_req_q) { vQueueDelete(s_req_q); s_req_q = NULL; }
    s_init_state = rc;
    return rc;
}

int blood_executor_run(blood_bridge_fn_t fn, void *arg, blood_bridge_trap_info_t *info)
{
    blood_bridge_trap_info_t reject;
    memset(&reject, 0, sizeof(reject));
    reject.trapped = -1;
    if (s_init_state != 1 || !fn) {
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

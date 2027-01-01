/**
 * @file lora_shadow.c
 * @brief M8-1.5 Blood LoRa 接收链影子旁路 —— S1A 实现。
 *
 * 范围（按 docs/blood-shadow-bypass.md）：
 *   · 静态队列（xQueueCreateStatic）+ 静态栈影子消费者任务（xTaskCreateStaticPinnedToCore）；
 *   · Executor 初始化门控：blood_executor_init() 失败/ smoke test 失败只禁用影子，不影响 lora_task；
 *   · 启动时用已知合法帧 + 篡改 CRC 非法帧做 I/O smoke test，通过后才开放 offer；
 *   · offer 仅做栈填充 + xQueueSend(..., 0)（无日志/堆/阻塞），队列满 dropped++；
 *   · 消费者通过 blood_executor_run() 调 blood_lp_parse，按四类组合 + field_diff 计数；
 *   · 统计独立模块维护（portMUX），不混入 lora_probe 的 s_mux；1 Hz DIAG_LORA_SH 在 S1B 接入。
 */
#include "lora_shadow.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_log.h"

#if APP_LORA_SHADOW

#include "blood_bridge.h"

#ifndef APP_LORA_TEST
#define APP_LORA_TEST 0
#endif

static const char *TAG = "LORASH";

#define LORA_SHADOW_Q_LEN            16u
#define LORA_SHADOW_TASK_STACK_BYTES 4096u
#define LORA_SHADOW_TASK_PRIO        1
#define LORA_SHADOW_TASK_CORE        1 /* APP_CPU：避开 sensor/IMU(同核 p2/p3) 之外的低优先级消费 */

typedef struct {
    uint8_t raw[LP_MAX_FRAME];
    uint8_t raw_len;
    uint8_t c_ok;
    lp_frame_t c_frame;   /* 仅 c_ok==1 有效 */
    uint8_t src;
    int8_t rssi;
    uint8_t flags;        /* bit0 has_src, bit1 has_rssi */
    uint32_t id;
} lora_shadow_item_t;

/* Blood 解析任务参数（全局单调用：仅消费者任务/init smoke 串行使用） */
typedef struct {
    const uint8_t *raw;
    uint16_t raw_len;
    uint8_t ran;
    uint8_t ok;
    uint8_t ver;
    uint8_t type;
    uint8_t src;
    uint8_t dst;
    uint16_t seq;
    uint8_t data[LP_MAX_DATA];
} shadow_arg_t;

/* M7 导出的 Blood lora_proto 解析（tests/blood/probe 锁定包） */
extern uint32_t blood_lp_parse(const uint8_t *frame, uint32_t n, uint8_t *ver,
                               uint8_t *typ, uint8_t *src, uint8_t *dst,
                               uint16_t *seq, uint8_t *data, uint32_t data_cap);

/* ── 静态存储（全静态，无堆分配） ── */
static lora_shadow_item_t s_q_storage[LORA_SHADOW_Q_LEN];
static StaticQueue_t s_q_ctrl;
static QueueHandle_t s_q = NULL;

static StackType_t s_task_stack[LORA_SHADOW_TASK_STACK_BYTES / sizeof(StackType_t)];
static StaticTask_t s_task_tcb;
static TaskHandle_t s_task = NULL;

static volatile bool s_enabled = false;
static bool s_init_called = false;
static uint32_t s_offer_seq = 0u;

static lora_shadow_stats_t s_stats;
static portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;

static int shadow_blood_entry(void *arg) {
    shadow_arg_t *a = (shadow_arg_t *)arg;
    a->ran = 1u;
    uint8_t ver = 0u, typ = 0u, src = 0u, dst = 0u;
    uint16_t seq = 0u;
    const uint32_t r = blood_lp_parse(a->raw, (uint32_t)a->raw_len, &ver, &typ,
                                      &src, &dst, &seq, a->data,
                                      (uint32_t)sizeof(a->data));
    if (r != 0u) {
        a->ok = 1u;
        a->ver = ver;
        a->type = typ;
        a->src = src;
        a->dst = dst;
        a->seq = seq;
    }
    return 0;
}

/* 有效字段比较：仅当双方都成功时调用；不比较 data[len..63] */
static bool shadow_frames_equal(const lora_shadow_item_t *it, const shadow_arg_t *b) {
    const lp_frame_t *c = &it->c_frame;
    const uint8_t blen = (it->raw_len > 6u) ? it->raw[6] : 0u;
    if (c->ver != b->ver || c->type != b->type || c->src != b->src ||
        c->dst != b->dst || c->seq != b->seq) {
        return false;
    }
    if (c->len != blen || c->len > LP_MAX_DATA) {
        return false;
    }
    return memcmp(c->data, b->data, c->len) == 0;
}

static void shadow_task_main(void *arg) {
    (void)arg;
    for (;;) {
        lora_shadow_item_t item;
        if (xQueueReceive(s_q, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        const uint32_t pending = (uint32_t)uxQueueMessagesWaiting(s_q);

        shadow_arg_t job;
        memset(&job, 0, sizeof(job));
        job.raw = item.raw;
        job.raw_len = item.raw_len;

        blood_bridge_trap_info_t ti;
        memset(&ti, 0, sizeof(ti));
        (void)blood_executor_run(shadow_blood_entry, &job, &ti);

        uint32_t *bucket_ptr = NULL;
        portENTER_CRITICAL(&s_stats_mux);
        s_stats.processed++;
        if (pending > s_stats.qmax) s_stats.qmax = pending;

        if (ti.trapped > 0) {
            s_stats.traps++;
        } else if (ti.trapped < 0 || job.ran == 0u) {
            s_stats.exec_fail++;
        } else if (item.c_ok) {
            if (job.ok) {
                if (shadow_frames_equal(&item, &job)) {
                    bucket_ptr = &s_stats.ok_ok;
                } else {
                    bucket_ptr = &s_stats.field_diff;
                }
            } else {
                bucket_ptr = &s_stats.ok_rej;
            }
        } else {
            bucket_ptr = job.ok ? &s_stats.rej_ok : &s_stats.rej_rej;
        }
        if (bucket_ptr != NULL) {
            (*bucket_ptr)++;
        }
        portEXIT_CRITICAL(&s_stats_mux);
    }
}

void lora_shadow_init(void) {
    if (s_init_called) {
        return;
    }
    s_init_called = true;
    memset(&s_stats, 0, sizeof(s_stats));

#if !APP_LORA_TEST
    ESP_LOGW(TAG, "APP_LORA_SHADOW=1 但 APP_LORA_TEST=0：影子旁路不启用");
    s_stats.disabled = 1u;
    return;
#endif

    /* ① Executor 初始化（失败只禁用影子，不影响 lora_task/C 主线） */
    const int rc = blood_executor_init();
    if (rc != 0) {
        ESP_LOGE(TAG, "blood_executor_init 失败(%d)：影子旁路禁用（lora_task 不受影响）",
                 rc);
        s_stats.disabled = 1u;
        return;
    }

    /* ② I/O smoke test：已知合法帧必须解析成功且字段正确；篡改 CRC 的帧必须被拒绝 */
    {
        const uint8_t payload[4] = {0x11u, 0x22u, 0x33u, 0x44u};
        uint8_t frame[LP_MAX_FRAME];
        const uint16_t flen = lp_build(frame, sizeof(frame), (uint8_t)LP_TYPE_REQ, 1u, 2u,
                                       0x1234u, payload, 4u);
        if (flen == 0u) {
            ESP_LOGE(TAG, "smoke: lp_build 失败：影子旁路禁用");
            s_stats.disabled = 1u;
            return;
        }
        shadow_arg_t job;
        memset(&job, 0, sizeof(job));
        job.raw = frame;
        job.raw_len = flen;
        blood_bridge_trap_info_t ti;
        memset(&ti, 0, sizeof(ti));
        (void)blood_executor_run(shadow_blood_entry, &job, &ti);
        const bool smoke_ok = (ti.trapped == 0 && job.ran && job.ok &&
                               job.ver == LP_VER && job.type == (uint8_t)LP_TYPE_REQ &&
                               job.src == 1u && job.dst == 2u && job.seq == 0x1234u);
        if (!smoke_ok) {
            ESP_LOGE(TAG, "smoke: Blood 合法帧解析异常(trapped=%d ran=%u ok=%u)：影子禁用",
                     ti.trapped, (unsigned)job.ran, (unsigned)job.ok);
            s_stats.disabled = 1u;
            return;
        }

        uint8_t bad[LP_MAX_FRAME];
        memcpy(bad, frame, flen);
        bad[flen - 1u] ^= 0xFFu;
        shadow_arg_t job2;
        memset(&job2, 0, sizeof(job2));
        job2.raw = bad;
        job2.raw_len = flen;
        memset(&ti, 0, sizeof(ti));
        (void)blood_executor_run(shadow_blood_entry, &job2, &ti);
        const bool smoke_rej = (ti.trapped == 0 && job2.ran && job2.ok == 0u);
        if (!smoke_rej) {
            ESP_LOGE(TAG, "smoke: Blood 拒绝帧测试失败(trapped=%d ran=%u ok=%u)：影子禁用",
                     ti.trapped, (unsigned)job2.ran, (unsigned)job2.ok);
            s_stats.disabled = 1u;
            return;
        }
    }

    /* ③ 静态队列 + 静态栈消费者任务 */
    s_q = xQueueCreateStatic((UBaseType_t)LORA_SHADOW_Q_LEN,
                             (UBaseType_t)sizeof(lora_shadow_item_t),
                             (uint8_t *)s_q_storage, &s_q_ctrl);
    if (s_q == NULL) {
        ESP_LOGE(TAG, "静态队列创建失败：影子旁路禁用");
        s_stats.disabled = 1u;
        return;
    }

    s_task = xTaskCreateStaticPinnedToCore(
        shadow_task_main, "lora_shadow",
        (uint32_t)(LORA_SHADOW_TASK_STACK_BYTES / sizeof(StackType_t)), NULL,
        (UBaseType_t)LORA_SHADOW_TASK_PRIO, s_task_stack, &s_task_tcb,
        (BaseType_t)LORA_SHADOW_TASK_CORE);
    if (s_task == NULL) {
        ESP_LOGE(TAG, "影子消费者任务创建失败：影子旁路禁用");
        s_stats.disabled = 1u;
        return;
    }

    s_enabled = true;
    ESP_LOGI(TAG,
             "影子旁路就绪：静态队列 %u 深、消费者 core%d/p%d、stack %u B；"
             "Executor 初始化+smoke test 通过（lora_task 不受影响）",
             (unsigned)LORA_SHADOW_Q_LEN, LORA_SHADOW_TASK_CORE,
             LORA_SHADOW_TASK_PRIO, (unsigned)LORA_SHADOW_TASK_STACK_BYTES);
}

void lora_shadow_offer(const uint8_t *raw, uint16_t raw_len, bool c_ok,
                       const lp_frame_t *c_frame, uint8_t src, bool has_src,
                       int8_t rssi, bool has_rssi) {
    if (!s_enabled) {
        portENTER_CRITICAL(&s_stats_mux);
        s_stats.disabled++;
        portEXIT_CRITICAL(&s_stats_mux);
        return;
    }

    lora_shadow_item_t item;
    memset(&item, 0, sizeof(item));
    uint16_t n = raw_len;
    if (n > (uint16_t)LP_MAX_FRAME) {
        n = (uint16_t)LP_MAX_FRAME;
    }
    if (raw != NULL && n > 0u) {
        memcpy(item.raw, raw, n);
    }
    item.raw_len = (uint8_t)n;
    item.c_ok = c_ok ? 1u : 0u;
    if (c_ok && c_frame != NULL) {
        item.c_frame = *c_frame;
    }
    item.src = src;
    item.rssi = rssi;
    item.flags = (uint8_t)((has_src ? 1u : 0u) | (has_rssi ? 2u : 0u));
    item.id = ++s_offer_seq;

    const BaseType_t ok = xQueueSend(s_q, &item, 0);
    portENTER_CRITICAL(&s_stats_mux);
    if (ok == pdTRUE) {
        s_stats.produced++;
    } else {
        s_stats.dropped++;
    }
    portEXIT_CRITICAL(&s_stats_mux);
}

void lora_shadow_get_stats(lora_shadow_stats_t *out) {
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_stats_mux);
    *out = s_stats;
    portEXIT_CRITICAL(&s_stats_mux);
}

#else

/* APP_LORA_SHADOW=0：不产生任何代码/符号（仅保留一个文件级类型声明避免空单元告警）。 */
typedef int lora_shadow_off_unused_t;

#endif /* APP_LORA_SHADOW */

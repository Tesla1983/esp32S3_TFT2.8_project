/**
 * @file lora_shadow.c
 * @brief M8-1.5 Blood LoRa 接收链影子旁路 —— S1A/S1B 实现。
 *
 * 范围（按 docs/blood-shadow-bypass.md）：
 *   · 静态队列（xQueueCreateStatic）+ 静态栈影子消费者任务（xTaskCreateStaticPinnedToCore）；
 *   · Executor 初始化门控：blood_executor_init() 失败/ smoke test 失败只禁用影子，不影响 lora_task；
 *   · 启动时用已知合法帧 + 篡改 CRC 非法帧做 I/O smoke test，通过后才开放 offer；
 *   · offer 仅做栈填充 + xQueueSend(..., 0)（无日志/堆/阻塞），队列满 dropped++；
 *   · 消费者通过 blood_executor_run() 调 blood_lp_parse，按四类组合 + field_diff 计数；
 *   · S1B：对落入拒绝组合的帧独立 classify_raw 归因（why_sof/len/ver/lf/crc/none），
 *     type_unknown 观测；qmax = 消费者取出时队列深度（剩余+1）；
 *   · 统计独立模块维护（portMUX），不混入 lora_probe 的 s_mux；DIAG_LORA_SH 由 diag.c 输出。
 *   · 审计三（2027-01-01）：s_enabled/s_stats 统一在 s_stats_mux 临界区读写；
 *     熔断后消费者仅排空已入队项（fused_drained），不再调用 Executor/Blood。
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

#ifndef APP_LORA_SHADOW_CONS_CORE
#define APP_LORA_SHADOW_CONS_CORE 1
#endif
#ifndef APP_LORA_SHADOW_CONS_PRIO
#define APP_LORA_SHADOW_CONS_PRIO 1
#endif

static const char *TAG = "LORASH";

#define LORA_SHADOW_Q_LEN            16u
#define LORA_SHADOW_TASK_STACK_BYTES 4096u
#define LORA_SHADOW_TASK_PRIO        APP_LORA_SHADOW_CONS_PRIO
#define LORA_SHADOW_TASK_CORE        APP_LORA_SHADOW_CONS_CORE /* S2A：CACHE 可配（默认 core1/p1） */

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

/* 并发约定（M8-1.5 审计三）：s_enabled 与 s_stats（含 fused/diff_logged）只在
 * s_stats_mux 临界区内读写；不再保留跨核独立 volatile 状态副本，避免
 * lora_task / 消费者任务/ 诊断任务之间读到不一致的状态。 */
static bool s_enabled = false;
static bool s_init_called = false;
static uint32_t s_offer_seq = 0u;      /* 仅 lora_task（offer 唯一调用者）访问 */
static uint32_t s_last_diag_proc = 0u; /* 仅 s_stats_mux 临界区内读写 */

/* 红线自动熔断阈值：任一红线事件（trap/exec_fail/field_diff/ok_rej/rej_ok/drop）
 * 累计达阈值即停止接受新 offer（只关影子，不动 C 路径/UART/ACK 状态机）。
 * 默认 1 = 首例即熔断（安全优先；如需容忍瞬时异常可改此宏并重新回归）。 */
#define LORA_SHADOW_FUSE_THRESHOLD 1u
#define LORA_SHADOW_DIFF_LOG_LIMIT 8u

static lora_shadow_stats_t s_stats;
static portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;

#if APP_LORA_SHADOW_SELFTEST
/* SELFTEST 构建专用：强制下一条被处理的 item 进入指定分歧桶（2/3/4）。
 * 真实帧无法制造 C/Blood 分歧（校验条件一致），此处仅用于验证差异日志与红线熔断；
 * 正式构建（SELFTEST=0）不编译此变量与接口。 */
static uint8_t s_st_force_bucket = 0u;
void lora_shadow_selftest_force_bucket(uint8_t bucket) {
    portENTER_CRITICAL(&s_stats_mux);
    s_st_force_bucket = bucket;
    portEXIT_CRITICAL(&s_stats_mux);
}
#endif

/* 必须在 s_stats_mux 临界区内调用 */
static void shadow_fuse_locked(void) {
    if (s_stats.fused == 0u) {
        s_stats.fused = 1u;
        s_enabled = false;
    }
}

/* 初始化失败/不可用路径：统一在锁内标记（状态单一来源 s_stats）。 */
static void shadow_mark_disabled(void) {
    portENTER_CRITICAL(&s_stats_mux);
    s_stats.disabled = 1u;
    s_enabled = false;
    portEXIT_CRITICAL(&s_stats_mux);
}

static void shadow_log_diff(const lora_shadow_item_t *it, const shadow_arg_t *b,
                            uint8_t bucket) {
    uint32_t diff_no = 0u;
    portENTER_CRITICAL(&s_stats_mux);
    if (s_stats.diff_logged >= LORA_SHADOW_DIFF_LOG_LIMIT) {
        portEXIT_CRITICAL(&s_stats_mux);
        return;
    }
    s_stats.diff_logged++;
    diff_no = s_stats.diff_logged;
    portEXIT_CRITICAL(&s_stats_mux);
    char hex[LP_MAX_HEX];
    if (lp_to_hex(it->raw, it->raw_len, hex, sizeof(hex)) == 0u) {
        hex[0] = '\0';
    }
    const uint16_t blen = (it->raw_len > 6u) ? (uint16_t)it->raw[6] : 0u;
    if (it->c_ok) {
        const lp_frame_t *c = &it->c_frame;
        ESP_LOGW(TAG,
                 "DIFF#%lu id=%lu bucket=%u len=%u hex=%s | "
                 "C:ok ver=%u type=%u src=%u dst=%u seq=%u len=%u | "
                 "B:ok=%u ver=%u type=%u src=%u dst=%u seq=%u len=%u",
                 (unsigned long)diff_no, (unsigned long)it->id,
                 (unsigned)bucket, (unsigned)it->raw_len, hex,
                 (unsigned)c->ver, (unsigned)c->type, (unsigned)c->src,
                 (unsigned)c->dst, (unsigned)c->seq, (unsigned)c->len,
                 (unsigned)b->ok, (unsigned)b->ver, (unsigned)b->type,
                 (unsigned)b->src, (unsigned)b->dst, (unsigned)b->seq,
                 (unsigned)(b->ok ? blen : 0u));
    } else {
        ESP_LOGW(TAG,
                 "DIFF#%lu id=%lu bucket=%u len=%u hex=%s | C:reject | "
                 "B:ok=%u ver=%u type=%u src=%u dst=%u seq=%u len=%u",
                 (unsigned long)diff_no, (unsigned long)it->id,
                 (unsigned)bucket, (unsigned)it->raw_len, hex,
                 (unsigned)b->ok, (unsigned)b->ver, (unsigned)b->type,
                 (unsigned)b->src, (unsigned)b->dst, (unsigned)b->seq,
                 (unsigned)(b->ok ? blen : 0u));
    }
}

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

/* M8-1.5 S1B：独立 classify_raw —— 只读 raw，按 C lp_parse() 检查顺序给出首个
 * 失败原因。仅对落入 ok_rej / rej_ok / rej_rej 的帧调用（分布统计/归因用，
 * 不要求与两侧实现内部分支逐位同构；lp_parse 只有 bool 返回无原因码）。
 * 返回：1=SOF 2=长度范围 3=版本 4=LEN 字段/帧长不符 5=CRC 0=分类器认为合法。
 * 注意：C 与 Blood 的 lp_parse 均**不校验 type**；type 不在 {1,2,3} 的合法帧
 * 两侧都应接受（落入 ok_ok），故 type 不计入拒绝原因，只用 type_unknown 观测。 */
static uint8_t shadow_reject_reason(const lora_shadow_item_t *it) {
    const uint8_t *raw = it->raw;
    const uint16_t n = it->raw_len;
    if (n < (uint16_t)LP_MIN_FRAME || n > (uint16_t)LP_MAX_FRAME) {
        return 2u;
    }
    if (raw[0] != (uint8_t)LP_SOF) {
        return 1u;
    }
    const uint8_t ver = (uint8_t)((raw[1] >> 4) & 0x0Fu);
    const uint8_t len = raw[6];
    if (ver != (uint8_t)LP_VER) {
        return 3u;
    }
    if (len > (uint8_t)LP_MAX_DATA ||
        (uint16_t)((uint16_t)LP_HDR_LEN + (uint16_t)len + (uint16_t)LP_CRC_LEN) != n) {
        return 4u;
    }
    const uint16_t crc_rx =
        (uint16_t)((uint16_t)raw[n - 2u] | ((uint16_t)raw[n - 1u] << 8));
    const uint16_t crc_calc = lp_crc16(raw, (uint16_t)(n - 2u));
    if (crc_rx != crc_calc) {
        return 5u;
    }
    return 0u;
}

static void shadow_task_main(void *arg) {
    (void)arg;
    for (;;) {
        lora_shadow_item_t item;
        /* 1 s 超时用于任务心跳（空闲也可见 liveness；不阻塞 C 路径） */
        const BaseType_t got = xQueueReceive(s_q, &item, pdMS_TO_TICKS(1000));
        bool fused_now = false;
        portENTER_CRITICAL(&s_stats_mux);
        s_stats.heartbeat++;
        fused_now = (s_stats.fused != 0u);
        if (fused_now && got == pdTRUE) {
            s_stats.fused_drained++;
        }
        portEXIT_CRITICAL(&s_stats_mux);
        if (got != pdTRUE) {
            continue;
        }
        if (fused_now) {
            /* 熔断后只排空已入队项：不再调用 Executor / Blood（offer 在临界区外
             * 检查与入队之间可能多进一条，此处兜底丢弃并计数）。 */
            continue;
        }
        /* 取出后剩余 + 1 = 取出瞬间队列含本项的深度（消费者侧采样，producer 不加重） */
        const uint32_t pending = (uint32_t)uxQueueMessagesWaiting(s_q) + 1u;

        shadow_arg_t job;
        memset(&job, 0, sizeof(job));
        job.raw = item.raw;
        job.raw_len = item.raw_len;

        blood_bridge_trap_info_t ti;
        memset(&ti, 0, sizeof(ti));
        (void)blood_executor_run(shadow_blood_entry, &job, &ti);

        /* 桶：0 无（traps/exec_fail）1 ok_ok 2 field_diff 3 ok_rej 4 rej_ok 5 rej_rej */
        uint8_t bucket = 0u;
        if (ti.trapped == 0 && job.ran != 0u) {
            if (item.c_ok) {
                if (job.ok) {
                    bucket = shadow_frames_equal(&item, &job) ? 1u : 2u;
                } else {
                    bucket = 3u;
                }
            } else {
                bucket = job.ok ? 4u : 5u;
            }
        }
#if APP_LORA_SHADOW_SELFTEST
        {
            uint8_t forced = 0u;
            portENTER_CRITICAL(&s_stats_mux);
            forced = s_st_force_bucket;
            s_st_force_bucket = 0u;
            portEXIT_CRITICAL(&s_stats_mux);
            if (forced >= 2u && forced <= 4u) {
                bucket = forced; /* SELFTEST：强制落入分歧桶，后续红线判定/日志按该桶走 */
            }
        }
#endif
        const uint8_t why = (bucket >= 3u) ? shadow_reject_reason(&item) : 0u;
        const bool unk_type =
            (item.raw_len >= 2u &&
             ((item.raw[1] & 0x0Fu) < 1u || (item.raw[1] & 0x0Fu) > 3u));
        /* 红线：trap / exec_fail / 三类 diff_fail（field_diff、ok_rej、rej_ok） */
        const bool redline = (ti.trapped != 0) || (job.ran == 0u) ||
                             (bucket == 2u) || (bucket == 3u) || (bucket == 4u);

        bool just_fused = false;
        uint32_t fuse_traps = 0u, fuse_execfail = 0u, fuse_fdiff = 0u;
        uint32_t fuse_okrej = 0u, fuse_rejok = 0u, fuse_drop = 0u;
        portENTER_CRITICAL(&s_stats_mux);
        s_stats.processed++;
        if (pending > s_stats.qmax) {
            s_stats.qmax = pending;
        }
        if (ti.trapped > 0) {
            s_stats.traps++;
        } else if (ti.trapped < 0 || job.ran == 0u) {
            s_stats.exec_fail++;
        } else {
            switch (bucket) {
                case 1u: s_stats.ok_ok++; break;
                case 2u: s_stats.field_diff++; break;
                case 3u: s_stats.ok_rej++; break;
                case 4u: s_stats.rej_ok++; break;
                case 5u: s_stats.rej_rej++; break;
                default: break;
            }
        }
        if (bucket >= 3u) {
            switch (why) {
                case 1u: s_stats.why_sof++; break;
                case 2u: s_stats.why_len++; break;
                case 3u: s_stats.why_ver++; break;
                case 4u: s_stats.why_lf++; break;
                case 5u: s_stats.why_crc++; break;
                default: s_stats.why_none++; break;
            }
        }
        if (unk_type) {
            s_stats.type_unknown++;
        }
        if (redline) {
            const uint32_t total = s_stats.traps + s_stats.exec_fail +
                                   s_stats.field_diff + s_stats.ok_rej +
                                   s_stats.rej_ok + s_stats.dropped;
            if (total >= LORA_SHADOW_FUSE_THRESHOLD && s_stats.fused == 0u) {
                shadow_fuse_locked();
                just_fused = true;
                fuse_traps = s_stats.traps;
                fuse_execfail = s_stats.exec_fail;
                fuse_fdiff = s_stats.field_diff;
                fuse_okrej = s_stats.ok_rej;
                fuse_rejok = s_stats.rej_ok;
                fuse_drop = s_stats.dropped;
            }
        }
        portEXIT_CRITICAL(&s_stats_mux);

        /* 首个/前 N 个 diff_fail 记录 hex + 双方字段（只在消费者任务里打印，
         * 不在 lora_task/process_line/ISR 中打日志；限流 8 条） */
        if (bucket == 2u || bucket == 3u || bucket == 4u) {
            shadow_log_diff(&item, &job, bucket);
        }
        if (just_fused) {
            ESP_LOGW(TAG,
                     "红线熔断：影子旁路停止接收（C 路径/UART/ACK 不受影响）；"
                     "trap=%lu execfail=%lu fdiff=%lu ok_rej=%lu rej_ok=%lu drop=%lu",
                     (unsigned long)fuse_traps, (unsigned long)fuse_execfail,
                     (unsigned long)fuse_fdiff, (unsigned long)fuse_okrej,
                     (unsigned long)fuse_rejok, (unsigned long)fuse_drop);
        }
    }
}

void lora_shadow_init(void) {
    if (s_init_called) {
        return;
    }
    s_init_called = true;
    memset(&s_stats, 0, sizeof(s_stats));
    s_enabled = false;
    s_last_diag_proc = 0u;

#if !APP_LORA_TEST
    ESP_LOGW(TAG, "APP_LORA_SHADOW=1 但 APP_LORA_TEST=0：影子旁路不启用");
    shadow_mark_disabled();
    return;
#endif

    /* ① Executor 初始化（失败只禁用影子，不影响 lora_task/C 主线） */
    const int rc = blood_executor_init();
    if (rc != 0) {
        ESP_LOGE(TAG, "blood_executor_init 失败(%d)：影子旁路禁用（lora_task 不受影响）",
                 rc);
        shadow_mark_disabled();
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
            shadow_mark_disabled();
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
            shadow_mark_disabled();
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
            shadow_mark_disabled();
            return;
        }
    }

    /* ③ 静态队列 + 静态栈消费者任务 */
    s_q = xQueueCreateStatic((UBaseType_t)LORA_SHADOW_Q_LEN,
                             (UBaseType_t)sizeof(lora_shadow_item_t),
                             (uint8_t *)s_q_storage, &s_q_ctrl);
    if (s_q == NULL) {
        ESP_LOGE(TAG, "静态队列创建失败：影子旁路禁用");
        shadow_mark_disabled();
        return;
    }

    s_task = xTaskCreateStaticPinnedToCore(
        shadow_task_main, "lora_shadow",
        (uint32_t)(LORA_SHADOW_TASK_STACK_BYTES / sizeof(StackType_t)), NULL,
        (UBaseType_t)LORA_SHADOW_TASK_PRIO, s_task_stack, &s_task_tcb,
        (BaseType_t)LORA_SHADOW_TASK_CORE);
    if (s_task == NULL) {
        ESP_LOGE(TAG, "影子消费者任务创建失败：影子旁路禁用");
        shadow_mark_disabled();
        return;
    }

    portENTER_CRITICAL(&s_stats_mux);
    s_enabled = true;
    portEXIT_CRITICAL(&s_stats_mux);
    ESP_LOGI(TAG,
             "影子旁路就绪：静态队列 %u 深、消费者 core%d/p%d、stack %u B；"
             "Executor 初始化+smoke test 通过（lora_task 不受影响）",
             (unsigned)LORA_SHADOW_Q_LEN, LORA_SHADOW_TASK_CORE,
             LORA_SHADOW_TASK_PRIO, (unsigned)LORA_SHADOW_TASK_STACK_BYTES);
}

void lora_shadow_offer(const uint8_t *raw, uint16_t raw_len, bool c_ok,
                       const lp_frame_t *c_frame, uint8_t src, bool has_src,
                       int8_t rssi, bool has_rssi) {
    /* M8-1.5 审计三：熔断/启用状态只在 s_stats_mux 临界区内读取（单一来源
       s_stats.fused + s_enabled），不再使用临界区外的独立 volatile 状态。 */
    portENTER_CRITICAL(&s_stats_mux);
    if (s_stats.fused != 0u) {
        s_stats.fused_skips++;
        portEXIT_CRITICAL(&s_stats_mux);
        return;
    }
    if (!s_enabled) {
        s_stats.disabled++;
        portEXIT_CRITICAL(&s_stats_mux);
        return;
    }
    portEXIT_CRITICAL(&s_stats_mux);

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
        if (s_stats.dropped >= LORA_SHADOW_FUSE_THRESHOLD) {
            shadow_fuse_locked();
        }
    }
    portEXIT_CRITICAL(&s_stats_mux);
}

void lora_shadow_get_stats(lora_shadow_stats_t *out) {
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_stats_mux);
    *out = s_stats;
    out->processed_delta = s_stats.processed - s_last_diag_proc;
    s_last_diag_proc = s_stats.processed;
    portEXIT_CRITICAL(&s_stats_mux);
    if (s_task != NULL) {
        out->task_stack_hwm_bytes =
            (uint32_t)uxTaskGetStackHighWaterMark(s_task) * (uint32_t)sizeof(StackType_t);
    }
}

#else

/* APP_LORA_SHADOW=0：不产生任何代码/符号（仅保留一个文件级类型声明避免空单元告警）。 */
typedef int lora_shadow_off_unused_t;

#endif /* APP_LORA_SHADOW */

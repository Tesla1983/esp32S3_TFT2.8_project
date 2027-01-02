/* Blood M1 on ESP32-S3：std（str/Vec 堆分配） + FreeRTOS（任务/延时/信号量）差分验证。
 * 独立最小工程；验证后由 16MB 整片备份恢复正式固件。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <setjmp.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "lora_proto.h"
#include "blood_bridge.h"

/* ── Blood 导出符号（Xtensa 对象由 Blood IR 经 esp-clang 生成）── */
extern uint32_t blood_hex_encode(const uint8_t *data, uint32_t data_len,
                                 uint8_t *out, uint32_t out_len);
extern uint16_t blood_crc_vec(const uint8_t *data, uint32_t data_len);
extern uint32_t blood_rtos_tick(void);
extern void     blood_rtos_delay(uint32_t ticks);
extern uint32_t blood_rtos_task(uint32_t loops, uint32_t sem,
                                uint32_t *ticks_out, uint32_t ticks_len);

/* M2 新增导出：std.tasks / 回调 / trap 探针 */
extern uint64_t blood_tasks_par_sum(const uint8_t *data, uint32_t data_len);
extern uint32_t blood_tasks_scope(uint32_t x);
extern uint32_t blood_tasks_all(uint32_t x);
extern uint32_t blood_call_cb(uint64_t fp, uint32_t x);
extern uint32_t blood_cb_target(uint32_t x);
extern uint32_t blood_panic_assert(uint32_t x);
extern uint32_t blood_panic_bounds(uint64_t i);
extern uint32_t blood_panic_after_alloc(const uint8_t *data, uint32_t data_len, uint32_t x);

/* M4 新增导出：C ABI 契约探针（struct 指针 / 大结构体 by-value+sret / enum / slice） */
typedef struct { uint32_t a, b; } abi_pair_t;
typedef struct { uint64_t lo, hi; uint16_t tag; } abi_wide_t;
typedef struct { uint64_t a, b, c, d, e; } abi_big_t;

extern int64_t  blood_abi_i64_ops(int64_t a, int64_t b);
extern uint64_t blood_abi_u64_divmod(uint64_t a, uint64_t b);
extern float    blood_abi_f32_mix(float a, float b);
extern double   blood_abi_f64_mix(double a, double b);
extern uint32_t blood_abi_pair_sum(const abi_pair_t *p);
extern void     blood_abi_pair_fill(uint32_t x, abi_pair_t *out);
extern uint64_t blood_abi_wide_mix(const abi_wide_t *w);
extern uint64_t blood_abi_big_sum(abi_big_t b);
extern abi_big_t blood_abi_big_make(uint64_t x);
extern uint8_t  blood_abi_color_next(uint8_t c);
extern uint32_t blood_abi_slice_sum(const uint8_t *data, uint32_t len);
extern uint32_t blood_abi_vec_sum(uint32_t n);

/* M6 新增导出：多层调用 trap / 回调路径 trap */
extern uint32_t blood_trap_deep(uint32_t n);
extern uint32_t blood_trap_via_cb(uint64_t fp);

/* M7 新增导出：lora_proto 全量 Blood 化（与 C 逐字节同构语义） */
extern uint16_t blood_lp_crc16(const uint8_t *data, uint32_t len);
extern uint32_t blood_lp_build(uint8_t typ, uint8_t src, uint8_t dst, uint16_t seq,
                               const uint8_t *data, uint32_t data_len,
                               uint8_t *out, uint32_t out_cap);
extern uint32_t blood_lp_parse(const uint8_t *frame, uint32_t n, uint8_t *ver, uint8_t *typ,
                               uint8_t *src, uint8_t *dst, uint16_t *seq,
                               uint8_t *data, uint32_t data_cap);
extern uint8_t  blood_lp_seq_newer(uint16_t a, uint16_t b);
extern uint32_t blood_lp_to_hex(const uint8_t *in, uint32_t n, uint8_t *out, uint32_t cap);
extern uint32_t blood_lp_from_hex(const uint8_t *in, uint32_t chars, uint8_t *out, uint32_t cap);
/* M7.1.2 CRC 变体导出（blood_lp_crc16 自 M7.1.2 起为查表实现） */
extern uint16_t blood_lp_crc16_br(const uint8_t *data, uint32_t len);
extern uint16_t blood_lp_crc16_tbl4(const uint8_t *data, uint32_t len);
extern uint16_t blood_lp_crc16_bit(const uint8_t *data, uint32_t len);

/* Map / std.sys */
extern uint64_t blood_map_probe(uint32_t n);
extern uint64_t blood_map_update_probe(void);
extern uint64_t blood_map_remove_probe(uint32_t k);
extern uint64_t blood_map_reinsert_probe(uint32_t k);
extern uint64_t blood_map_grow_probe(uint32_t n);
extern uint64_t blood_map_delete_all_probe(uint32_t n);
extern uint64_t blood_map_full_probe(void);
extern uint64_t blood_map_collide_probe(void);
extern int32_t  blood_sys_usleep(int32_t us);
extern uint64_t blood_sys_clock_now(void);

/* 直观展示 IDF malloc 的对齐现象（非 8 的倍数即 Blood std 会 trap 的指针） */
static void test_malloc_alignment_diag(void)
{
    void *ptrs[96];
    int mis = 0, used = 0;
    for (int i = 0; i < 96; i++) {
        ptrs[i] = malloc((size_t)(8 + (i % 64)));
        if (ptrs[i]) {
            used++;
            if (((uintptr_t)ptrs[i] & 7u) != 0) mis++;
        }
    }
    for (int i = 0; i < 96; i++) if (ptrs[i]) free(ptrs[i]);
    printf("IDF malloc align diag: %d/%d not 8-byte aligned (96 live mixed blocks)\n", mis, used);
}

/* Rtos 服务垫片已迁入 components/blood_bridge/blood_rtos.c */

static uint32_t s_rng = 0x13579BDFu;
static uint32_t rnd32(void)
{
    s_rng = s_rng * 1664525u + 1013904223u;
    return s_rng;
}

static int s_pass, s_fail;
static void ck(int cond, const char *what, uint32_t a, uint32_t b)
{
    if (cond) { s_pass++; return; }
    s_fail++;
    if (s_fail <= 10) {
        printf("FAIL %s (a=%lu b=%lu)\n", what, (unsigned long)a, (unsigned long)b);
    }
}

static uint8_t s_hex_out[LP_MAX_HEX + 8];
static uint8_t s_hex_c[LP_MAX_HEX + 8];
static uint8_t s_buf[64];

static void test_std_hex(void)
{
    /* 向量 + 随机，长度 0..64；与 C lp_to_hex 逐字节比对 */
    for (int it = 0; it < 1200; it++) {
        uint32_t len = (it < 65) ? (uint32_t)it : (rnd32() % 65u);
        for (uint32_t i = 0; i < len; i++) s_buf[i] = (uint8_t)rnd32();
        uint32_t bn = blood_hex_encode(s_buf, len, s_hex_out, sizeof(s_hex_out));
        uint32_t cn = lp_to_hex(s_buf, (uint16_t)len, (char *)s_hex_c, sizeof(s_hex_c));
        int ok = (bn == cn) && (cn == 0 || memcmp(s_hex_out, s_hex_c, cn) == 0);
        ck(ok, "hex_encode", bn, cn);
    }
    /* 输出缓冲不足：必须返回 0 */
    uint32_t bn = blood_hex_encode(s_buf, 4, s_hex_out, 3);
    ck(bn == 0, "hex_encode_small_out", bn, 0);
    /* 标准向量 */
    const uint8_t v[] = "123456789";
    bn = blood_hex_encode(v, 9, s_hex_out, sizeof(s_hex_out));
    ck(bn == 18 && memcmp(s_hex_out, "313233343536373839", 18) == 0, "hex_encode_vec", bn, 18);
}

static void test_std_crc_vec(void)
{
    const uint8_t v[] = "123456789";
    uint16_t bc = blood_crc_vec(v, 9);
    ck(bc == 0x29B1u && lp_crc16(v, 9) == 0x29B1u, "crc_vec_vec", bc, 0x29B1u);
    uint8_t one = 0;
    ck(blood_crc_vec(&one, 0) == 0xFFFFu, "crc_vec_empty", 0, 0xFFFFu);
    for (int it = 0; it < 600; it++) {
        uint32_t len = rnd32() % 65u;
        for (uint32_t i = 0; i < len; i++) s_buf[i] = (uint8_t)rnd32();
        uint16_t b = blood_crc_vec(s_buf, len);
        uint16_t c = lp_crc16(s_buf, (uint16_t)len);
        ck(b == c, "crc_vec", b, c);
    }
}

static void test_heap_balance(void)
{
    /* 预热一次，再测 200 轮 hex/crc 前后堆余量（检查 str/Vec 释放） */
    (void)blood_hex_encode(s_buf, 16, s_hex_out, sizeof(s_hex_out));
    (void)blood_crc_vec(s_buf, 16);
    size_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    for (int i = 0; i < 200; i++) {
        for (int k = 0; k < 32; k++) s_buf[k] = (uint8_t)rnd32();
        (void)blood_hex_encode(s_buf, 32, s_hex_out, sizeof(s_hex_out));
        (void)blood_crc_vec(s_buf, 32);
    }
    size_t after = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    int64_t delta = (int64_t)after - (int64_t)before;
    printf("HEAP 8bit free before=%u after=%u delta=%" PRId64 "\n",
           (unsigned)before, (unsigned)after, delta);
    ck(delta >= -64 && delta <= 64, "heap_balance", (uint32_t)before, (uint32_t)after);
}

static volatile int s_task_done;
static uint32_t s_task_ret;
static uint32_t s_ticks[16];
static SemaphoreHandle_t s_sem;

static void blood_task(void *arg)
{
    (void)arg;
    s_task_ret = blood_rtos_task(10, (uint32_t)(uintptr_t)s_sem, s_ticks, 16);
    s_task_done = 1;
    vTaskDelete(NULL);
}

static void test_rtos(void)
{
    /* tick / delay */
    uint32_t t0 = blood_rtos_tick();
    vTaskDelay(pdMS_TO_TICKS(30));
    uint32_t t1 = blood_rtos_tick();
    printf("RTOS tick: %lu -> %lu (delta=%lu)\n", (unsigned long)t0, (unsigned long)t1,
           (unsigned long)(t1 - t0));
    ck(t1 > t0, "rtos_tick", t0, t1);

    uint32_t d0 = blood_rtos_tick();
    blood_rtos_delay(5);
    uint32_t d1 = blood_rtos_tick();
    uint32_t dd = d1 - d0;
    printf("RTOS delay(5): tick delta=%lu\n", (unsigned long)dd);
    ck(dd >= 5 && dd <= 40, "rtos_delay", dd, 5);

    /* 任务 + 二值信号量 */
    s_sem = xSemaphoreCreateBinary();
    ck(s_sem != NULL, "sem_create", 0, 0);
    if (!s_sem) return;
    BaseType_t ok = xSemaphoreGive(s_sem);
    ck(ok == pdTRUE, "sem_give_init", (uint32_t)ok, pdTRUE);

    s_task_done = 0; s_task_ret = 0;
    memset(s_ticks, 0, sizeof(s_ticks));
    BaseType_t cr = xTaskCreatePinnedToCore(blood_task, "blood_task", 8192, NULL, 5, NULL, 1);
    ck(cr == pdPASS, "task_create", (uint32_t)cr, pdPASS);

    int waited = 0;
    while (!s_task_done && waited < 700) { vTaskDelay(pdMS_TO_TICKS(10)); waited++; }
    ck(s_task_done != 0, "task_done", (uint32_t)s_task_done, 1);
    ck(s_task_ret == 10, "task_loops", s_task_ret, 10);
    printf("RTOS task: done=%d ret=%lu ticks:", s_task_done, (unsigned long)s_task_ret);
    for (int i = 0; i < 10; i++) printf(" %lu", (unsigned long)s_ticks[i]);
    printf("\n");
    for (int i = 1; i < 10; i++) {
        int32_t d = (int32_t)(s_ticks[i] - s_ticks[i - 1]);
        ck(d >= 9 && d <= 20, "task_tick_delta", (uint32_t)d, 10);
    }
    BaseType_t tk = xSemaphoreTake(s_sem, 0);
    ck(tk == pdTRUE, "sem_returned", (uint32_t)tk, pdTRUE);
    if (tk == pdTRUE) xSemaphoreGive(s_sem);
}

/* ── 并发验证：TLS 已降级为全局（单 Blood 执行上下文）────────────────────
 * 阶段 A（加锁并发）：两个任务在双核上并发调用，但每次 Blood 调用由全局互斥量
 *   串行化 ⇒ 应当全部差分正确、堆平衡。
 * 阶段 B（无锁并发）：双核并发直接调用 Blood 导出 ⇒ 预期触发运行时保护
 *   （__blood_wasm_latch 全局重入闸 → ill.n → panic）或状态破坏。
 * 用 RTC noinit 标记防止阶段 B 触发 panic 后无限重启刷屏。
 */
#define M2_RUN_UNLOCKED_CONC 0   /* 并发结论已验；M2 日志不让无锁阶段触发重启 */

RTC_NOINIT_ATTR static uint32_t s_conc_magic;
RTC_NOINIT_ATTR static uint32_t s_conc_state;   /* 1=阶段B已开始但未正常结束 */

#define CONC_MAGIC 0xC0C0A55Au

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    default:                return "OTHER";
    }
}

typedef struct {
    int id;
    uint32_t seed;
    uint32_t iters;
    volatile int *go;
    TaskHandle_t owner;   /* 完成后 xTaskNotifyGive(owner)：跨核 happens-before */
    int locked;
    SemaphoreHandle_t mtx;
    uint32_t pass;
    uint32_t fail;
} conc_ctx_t;

static uint32_t conc_hex(conc_ctx_t *c, const uint8_t *in, uint32_t len,
                         uint8_t *out, uint32_t outlen)
{
    if (c->locked) {
        xSemaphoreTake(c->mtx, portMAX_DELAY);
        uint32_t r = blood_hex_encode(in, len, out, outlen);
        xSemaphoreGive(c->mtx);
        return r;
    }
    return blood_hex_encode(in, len, out, outlen);
}

static uint16_t conc_crc(conc_ctx_t *c, const uint8_t *in, uint32_t len)
{
    if (c->locked) {
        xSemaphoreTake(c->mtx, portMAX_DELAY);
        uint16_t r = blood_crc_vec(in, len);
        xSemaphoreGive(c->mtx);
        return r;
    }
    return blood_crc_vec(in, len);
}

static void conc_task(void *arg)
{
    conc_ctx_t *c = (conc_ctx_t *)arg;
    uint8_t in[64];
    uint8_t out_hex[LP_MAX_HEX + 8];
    char out_c[LP_MAX_HEX + 8];
    uint32_t s = c->seed;
    while (!*c->go) vTaskDelay(1);
    for (uint32_t it = 0; it < c->iters; it++) {
        s = s * 1664525u + 1013904223u;
        uint32_t len = (it < 65) ? it : ((s >> 16) % 65u);
        for (uint32_t i = 0; i < len; i++) {
            s = s * 1664525u + 1013904223u;
            in[i] = (uint8_t)(s >> 24);
        }
        uint32_t bn = conc_hex(c, in, len, out_hex, sizeof(out_hex));
        uint32_t cn = lp_to_hex(in, (uint16_t)len, out_c, sizeof(out_c));
        if (bn == cn && (cn == 0 || memcmp(out_hex, out_c, cn) == 0)) c->pass++;
        else c->fail++;
        uint16_t b = conc_crc(c, in, len);
        uint16_t cr = lp_crc16(in, (uint16_t)len);
        if (b == cr) c->pass++;
        else c->fail++;
    }
    xTaskNotifyGive(c->owner);
    vTaskDelete(NULL);
}

static int run_conc_phase(const char *tag, int locked, uint32_t iters)
{
    static conc_ctx_t c0, c1;
    static volatile int go;
    go = 0;
    memset(&c0, 0, sizeof(c0));
    memset(&c1, 0, sizeof(c1));
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    /* 清掉本任务可能残留的通知计数 */
    (void)ulTaskNotifyTake(pdTRUE, 0); (void)ulTaskNotifyTake(pdTRUE, 0);
    c0.id = 0; c0.seed = 0x12345678u; c0.iters = iters; c0.go = &go; c0.locked = locked;
    c1.id = 1; c1.seed = 0x9ABCDEF1u; c1.iters = iters; c1.go = &go; c1.locked = locked;
    c0.owner = me; c1.owner = me;
    SemaphoreHandle_t mtx = locked ? xSemaphoreCreateMutex() : NULL;
    c0.mtx = mtx; c1.mtx = mtx;
    UBaseType_t tasks_before = uxTaskGetNumberOfTasks();
    size_t heap_before = heap_caps_get_free_size(MALLOC_CAP_8BIT);

    BaseType_t r0 = xTaskCreatePinnedToCore(conc_task, "conc0", 8192, &c0, 5, NULL, 0);
    BaseType_t r1 = xTaskCreatePinnedToCore(conc_task, "conc1", 8192, &c1, 5, NULL, 1);
    if (r0 != pdPASS || r1 != pdPASS) {
        printf("%s: task create failed r0=%d r1=%d\n", tag, (int)r0, (int)r1);
        if (mtx) vSemaphoreDelete(mtx);
        return 0;
    }
    vTaskDelay(pdMS_TO_TICKS(30));
    go = 1;
    uint32_t dones = 0;
    for (int waited = 0; dones < 2 && waited < 3000; waited++) {
        dones += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    }
    /* 等任务自删的 TCB/栈被 idle 回收后再测堆平衡（基线在创建任务前） */
    int waited2 = 0;
    while (uxTaskGetNumberOfTasks() > tasks_before && waited2 < 200) {
        vTaskDelay(pdMS_TO_TICKS(10));
        waited2++;
    }
    size_t heap_after = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    if (mtx) vSemaphoreDelete(mtx);
    int64_t dh = (int64_t)heap_after - (int64_t)heap_before;
    int ok = dones == 2 && c0.fail == 0 && c1.fail == 0
             && dh >= -64 && dh <= 64;
    printf("%s: done=%lu pass=%lu fail=%lu/%lu heap_delta=%d\n",
           tag, (unsigned long)dones,
           (unsigned long)(c0.pass + c1.pass),
           (unsigned long)c0.fail, (unsigned long)c1.fail,
           (int)dh);
    return ok;
}

static bool test_concurrent(void)
{
    int skip_unlocked = 0;
#if M2_RUN_UNLOCKED_CONC
    if (s_conc_magic == CONC_MAGIC && s_conc_state == 1u) {
        esp_reset_reason_t rr = esp_reset_reason();
        printf("CONC: 上一次启动在无锁并发阶段中断/复位（reset_reason=%d/%s）⇒ 本轮跳过阶段 B\n",
               (int)rr, reset_name(rr));
        skip_unlocked = 1;
    }
#endif
    s_conc_magic = CONC_MAGIC;
    s_conc_state = 0;

    int ok_locked = run_conc_phase("CONC_LOCKED", 1, 4000);
    printf("CONC_LOCKED_RESULT: %s\n", ok_locked ? "PASS" : "FAIL");

    int ok_unlocked = 1;
#if M2_RUN_UNLOCKED_CONC
    if (!skip_unlocked) {
        printf("CONC_UNLOCKED_START (两任务双核无锁并发调用 Blood)\n");
        fflush(stdout);
        s_conc_state = 1;   /* 若阶段 B 触发 panic/重启，下次启动可见 */
        ok_unlocked = run_conc_phase("CONC_UNLOCKED", 0, 20000);
        s_conc_state = 0;
        printf("CONC_UNLOCKED_RESULT: %s\n", ok_unlocked ? "PASS" : "FAIL");
    } else {
        ok_unlocked = 0;
    }
#else
    (void)skip_unlocked;
#endif
    return ok_locked && ok_unlocked;
}


/* ── M2：std.tasks（wasm32 目标下 PoolTasks 内联，无 OS 线程）────────────────── */
static uint32_t popcount8_c(uint8_t b)
{
    uint32_t v = b, c = 0;
    for (int i = 0; i < 8; i++) c += (v >> i) & 1u;
    return c;
}

static void test_tasks(void)
{
    const uint8_t data[] = { 0x00, 0x01, 0xFF, 0xA5, 0x0F, 0x55, 0x80, 0x7F, 0x3C, 0xC3 };
    uint32_t exp = 0;
    for (size_t i = 0; i < sizeof(data); i++) exp += popcount8_c(data[i]);
    uint64_t got = blood_tasks_par_sum(data, (uint32_t)sizeof(data));
    ck(got == (uint64_t)exp, "tasks_par_map_sum", (uint32_t)got, exp);

    uint32_t sc = blood_tasks_scope(21);
    ck(sc == 43u, "tasks_scope_fork_join", sc, 43);
    uint32_t al = blood_tasks_all(10);
    ck(al == 33u, "tasks_all", al, 33);
    ck(blood_tasks_scope(0) == 1u, "tasks_scope_zero", 0, 1);
    ck(blood_tasks_all(0) == 3u, "tasks_all_zero", 0, 3);
    printf("TASKS par_map sum=%lu scope(21)=%lu all(10)=%lu\n",
           (unsigned long)got, (unsigned long)sc, (unsigned long)al);
}

/* ── M2：回调（Blood → C 函数指针 @indirect / C → Blood 导出符号地址）────────── */
static uint32_t s_cb_last_arg;
static uint32_t m1_cb_double_plus1(uint32_t x) { return x * 2u + 1u; }
static uint32_t m1_cb_record(uint32_t x) { s_cb_last_arg = x; return x ^ 0x5A5Au; }
static uint32_t m1_cb_reenter(uint32_t x)
{
    uint8_t d[4] = { (uint8_t)x, 1, 2, 3 };
    return (uint32_t)blood_crc_vec(d, 4);
}

static void test_callbacks(void)
{
    uint32_t r = blood_call_cb((uint64_t)(uintptr_t)&m1_cb_double_plus1, 20);
    ck(r == 41u, "callback_indirect_basic", r, 41);
    s_cb_last_arg = 0;
    r = blood_call_cb((uint64_t)(uintptr_t)&m1_cb_record, 1234);
    ck(r == (1234u ^ 0x5A5Au) && s_cb_last_arg == 1234u,
       "callback_indirect_arg", r, 1234u ^ 0x5A5Au);
    r = blood_call_cb((uint64_t)(uintptr_t)&m1_cb_reenter, 0xAB);
    uint8_t d2[4] = { 0xAB, 1, 2, 3 };
    uint32_t exp = (uint32_t)lp_crc16(d2, 4);
    ck(r == exp, "callback_reenter_blood", r, exp);
    uint32_t (*fp)(uint32_t) = &blood_cb_target;
    ck(fp(7) == 22u, "callback_c_to_blood_fp", fp(7), 22);
    printf("CALLBACKS: indirect(20)=%lu reenter_crc=%lu fp(7)=%lu\n",
           (unsigned long)blood_call_cb((uint64_t)(uintptr_t)&m1_cb_double_plus1, 20),
           (unsigned long)r, (unsigned long)fp(7));
}

/* ── M2：受控 trap 捕获/返回（components/blood_bridge 的 setjmp/longjmp 桥） ── */
typedef struct { uint32_t x; } m_trap_u32_arg_t;

static int wrap_panic_assert(void *arg)
{
    m_trap_u32_arg_t *a = (m_trap_u32_arg_t *)arg;
    return (int)blood_panic_assert(a->x);
}

static int wrap_panic_bounds(void *arg)
{
    m_trap_u32_arg_t *a = (m_trap_u32_arg_t *)arg;
    return (int)blood_panic_bounds((uint64_t)a->x);
}

typedef struct { const uint8_t *data; uint32_t len; uint32_t x; } m_trap_after_alloc_arg_t;

static int wrap_panic_after_alloc(void *arg)
{
    m_trap_after_alloc_arg_t *a = (m_trap_after_alloc_arg_t *)arg;
    return (int)blood_panic_after_alloc(a->data, a->len, a->x);
}

static void test_panic_unwind(void)
{
    blood_bridge_trap_info_t ti;
    m_trap_u32_arg_t ua = { 0 };
    int rc;

    ua.x = 0;
    rc = blood_bridge_call(wrap_panic_assert, &ua, &ti);
    printf("TRAP assert(0): trapped=%d kind=%d (expect 1/9)\n", ti.trapped, ti.trap_kind);
    ck(ti.trapped == 1 && ti.trap_kind == 9, "trap_assert_unwind_kind9", (uint32_t)ti.trap_kind, 9);

    ua.x = 5;
    rc = blood_bridge_call(wrap_panic_assert, &ua, &ti);
    ck(ti.trapped == 0 && rc == 5 && ti.trap_kind == 0, "trap_assert_normal", (uint32_t)rc, 5);

    ua.x = 3;
    rc = blood_bridge_call(wrap_panic_bounds, &ua, &ti);
    printf("TRAP bounds(3): trapped=%d kind=%d (expect 1/4)\n", ti.trapped, ti.trap_kind);
    ck(ti.trapped == 1 && ti.trap_kind == 4, "trap_bounds_unwind_kind4", (uint32_t)ti.trap_kind, 4);

    ua.x = 1;
    rc = blood_bridge_call(wrap_panic_bounds, &ua, &ti);
    ck(ti.trapped == 0 && rc == 20, "trap_bounds_normal", (uint32_t)rc, 20);

    /* trap 后运行时仍可用：latch 已复位、后续导出调用正常 */
    const uint8_t v[] = "123456789";
    uint16_t c = blood_crc_vec(v, 9);
    ck(c == 0x29B1u, "after_trap_crc_ok", c, 0x29B1u);

    /* 分配后 trap：longjmp 跳过中间帧 drop ⇒ 该路径临时堆分配可能泄漏（文档化限制） */
    uint8_t b[32];
    for (int i = 0; i < 32; i++) b[i] = (uint8_t)(i + 1);
    size_t h0 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    m_trap_after_alloc_arg_t aa = { .data = b, .len = 32, .x = 0 };
    rc = blood_bridge_call(wrap_panic_after_alloc, &aa, &ti);
    size_t h1 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    (void)rc;
    printf("TRAP after_alloc: trapped=%d kind=%d heap_before=%u heap_after=%u leak=%d\n",
           ti.trapped, ti.trap_kind, (unsigned)h0, (unsigned)h1, (int)((int64_t)h0 - (int64_t)h1));
    ck(ti.trapped == 1 && ti.trap_kind == 9, "trap_after_alloc_kind9", (uint32_t)ti.trap_kind, 9);
    c = blood_crc_vec(v, 9);
    ck(c == 0x29B1u, "after_alloc_trap_crc_ok", c, 0x29B1u);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M4：分配器 / C ABI 契约
 * ══════════════════════════════════════════════════════════════════════════ */

/* 1) 分配器契约：对齐、calloc 溢出、realloc 语义、失败保旧指针、碎片/净变化 */
static void test_alloc_contract(void)
{
    int align_ok = 1;
    for (uint32_t sz = 1; sz <= 256; sz++) {
        void *p = m1_blood_malloc8(sz);
        if (!p || (((uintptr_t)p & 7u) != 0u)) { align_ok = 0; if (p) m1_blood_free8(p); break; }
        memset(p, 0xA5, sz);
        m1_blood_free8(p);
    }
    ck(align_ok, "alloc8_align_1_256", 0, 0);

    for (uint32_t al = 8; al <= 64; al <<= 1) {
        void *p = m1_blood_alloc(37, al);
        ck(p && (((uintptr_t)p & (al - 1u)) == 0u), "blood_alloc_align", al,
           p ? (uint32_t)(uintptr_t)p : 0);
        m1_blood_free(p, 37);
    }

    uint8_t *z = (uint8_t *)m1_blood_calloc8(16, 8);
    int zero_ok = z != NULL && (((uintptr_t)z & 7u) == 0u);
    if (z) {
        for (int i = 0; i < 128; i++) if (z[i] != 0) zero_ok = 0;
        m1_blood_free8(z);
    }
    ck(zero_ok, "calloc8_zero_aligned", 0, 0);
    ck(m1_blood_calloc8(0x10000u, 0x10000u) == NULL, "calloc8_overflow_4g", 0, 0);
    ck(m1_blood_calloc8(0xFFFFFFFFu, 2u) == NULL, "calloc8_overflow_max", 0, 0);

    uint8_t *p = (uint8_t *)m1_blood_malloc8(8);
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(0x10 + i);
    uint8_t *q = (uint8_t *)m1_blood_realloc8(p, 64);
    int grow_ok = q && (((uintptr_t)q & 7u) == 0u);
    for (int i = 0; i < 8 && grow_ok; i++) if (q[i] != (uint8_t)(0x10 + i)) grow_ok = 0;
    if (grow_ok) for (int i = 8; i < 64; i++) q[i] = (uint8_t)i;
    ck(grow_ok, "realloc8_grow_preserve", 0, 0);

    uint8_t *r = (uint8_t *)m1_blood_realloc8(q, 16);
    int shrink_ok = r && (((uintptr_t)r & 7u) == 0u);
    for (int i = 0; i < 8 && shrink_ok; i++) if (r[i] != (uint8_t)(0x10 + i)) shrink_ok = 0;
    ck(shrink_ok, "realloc8_shrink_preserve", 0, 0);

    uint8_t *n1 = (uint8_t *)m1_blood_realloc8(NULL, 24);
    ck(n1 != NULL && (((uintptr_t)n1 & 7u) == 0u), "realloc8_null_is_malloc", 0, 0);
    if (n1) ck(m1_blood_realloc8(n1, 0) == NULL, "realloc8_zero_frees", 0, 0);
    m1_blood_free8(NULL); /* 必须安全 */

    uint8_t *keep = (uint8_t *)m1_blood_malloc8(32);
    for (int i = 0; i < 32; i++) keep[i] = (uint8_t)(0xC0 + (i & 0x1F));
    blood_bridge_alloc_fail_after(0);
    size_t hb = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    void *failp = m1_blood_realloc8(keep, 256);
    size_t ha = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    blood_bridge_alloc_fail_after(-1);
    int keep_ok = (failp == NULL);
    for (int i = 0; i < 32 && keep_ok; i++) if (keep[i] != (uint8_t)(0xC0 + (i & 0x1F))) keep_ok = 0;
    printf("ALLOC realloc_fail: failp=%p heap_before=%u heap_after=%u\n",
           failp, (unsigned)hb, (unsigned)ha);
    ck(keep_ok, "realloc8_fail_keeps_old", (uint32_t)(uintptr_t)failp, 0);
    m1_blood_free8(keep);

    /* 反复混合尺寸分配/释放：对齐仍成立、堆净变化≈0（无泄漏） */
    size_t h0 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    void *ptrs[64];
    uint32_t st = 0x12345678u;
    int frag_ok = 1;
    for (int round = 0; round < 64 && frag_ok; round++) {
        for (int i = 0; i < 64; i++) ptrs[i] = NULL;
        for (int i = 0; i < 64; i++) {
            st = st * 1664525u + 1013904223u;
            uint32_t sz = 8u + ((st >> 16) % 1024u);
            ptrs[i] = m1_blood_malloc8(sz);
            if (!ptrs[i] || (((uintptr_t)ptrs[i] & 7u) != 0u)) { frag_ok = 0; break; }
            memset(ptrs[i], (int)(st & 0xFFu), 16 < sz ? 16 : sz);
        }
        for (int i = 0; i < 64; i++) if (ptrs[i]) m1_blood_free8(ptrs[i]);
    }
    size_t h1 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    int64_t dh = (int64_t)h1 - (int64_t)h0;
    printf("ALLOC contract: frag_ok=%d heap_delta=%lld\n", frag_ok, (long long)dh);
    ck(frag_ok, "alloc_frag_align", 0, 0);
    ck(dh >= -256 && dh <= 256, "alloc_frag_heap_balance", (uint32_t)h0, (uint32_t)h1);
}

/* 2) C ABI 契约 */
static void test_abi_contract(void)
{
    /* i64 参数/返回 */
    const int64_t av[] = { 0, 1, -1, 12345, -987654321LL, 0x123456789abcLL, -0x123456789abcLL };
    const int64_t bv[] = { 0, 7, -3, 0x100000001LL, -0x200000003LL };
    int i64_ok = 1;
    for (size_t i = 0; i < sizeof(av) / sizeof(av[0]); i++) {
        for (size_t j = 0; j < sizeof(bv) / sizeof(bv[0]); j++) {
            int64_t a = av[i], b = bv[j];
            int64_t exp = (int64_t)(((uint64_t)a * 3u - (uint64_t)b) ^ ((uint64_t)a << 17));
            int64_t got = blood_abi_i64_ops(a, b);
            if (got != exp) {
                i64_ok = 0;
                printf("ABI i64 mismatch a=%lld b=%lld got=%lld exp=%lld\n",
                       (long long)a, (long long)b, (long long)got, (long long)exp);
            }
        }
    }
    ck(i64_ok, "abi_i64_ops", 0, 0);

    /* u64 除模（含大数） */
    struct { uint64_t a, b; } dv[] = {
        { 100u, 7u }, { 0u, 3u }, { 0xFFFFFFFFFFFFFFFFull, 3u },
        { 0x123456789ABCDEF0ull, 0x10001u }, { 0xFEDCBA9876543210ull, 0xFFFFFFFFull },
    };
    int dm_ok = 1;
    for (size_t i = 0; i < sizeof(dv) / sizeof(dv[0]); i++) {
        uint64_t exp = ((dv[i].a / dv[i].b) << 32) ^ (dv[i].a % dv[i].b);
        uint64_t got = blood_abi_u64_divmod(dv[i].a, dv[i].b);
        if (got != exp) {
            dm_ok = 0;
            printf("ABI u64 divmod mismatch a=%llu b=%llu got=%llu exp=%llu\n",
                   (unsigned long long)dv[i].a, (unsigned long long)dv[i].b,
                   (unsigned long long)got, (unsigned long long)exp);
        }
    }
    ck(dm_ok, "abi_u64_divmod", 0, 0);

    /* f32 / f64 */
    const float fv[][2] = { { 1.5f, 2.0f }, { 0.5f, -4.25f }, { 3.25f, 0.125f }, { -7.5f, 1.5f } };
    int f32_ok = 1;
    for (size_t i = 0; i < sizeof(fv) / sizeof(fv[0]); i++) {
        float exp = fv[i][0] * fv[i][1] + 1.5f;
        float got = blood_abi_f32_mix(fv[i][0], fv[i][1]);
        if (!(got == exp)) { f32_ok = 0; }
    }
    ck(f32_ok, "abi_f32_mix", 0, 0);

    const double dvv[][2] = { { 1.5, 2.0 }, { 0.5, -4.25 }, { 3.25, 0.125 }, { -7.5, 1.5 } };
    int f64_ok = 1;
    for (size_t i = 0; i < sizeof(dvv) / sizeof(dvv[0]); i++) {
        double exp = dvv[i][0] * dvv[i][1] + 0.25;
        double got = blood_abi_f64_mix(dvv[i][0], dvv[i][1]);
        if (!(got == exp)) { f64_ok = 0; }
    }
    /* 非二进制精确值：容差 1e-12 */
    double g2 = blood_abi_f64_mix(1.1, 2.3);
    double e2 = 1.1 * 2.3 + 0.25;
    double diff = g2 > e2 ? g2 - e2 : e2 - g2;
    ck(f64_ok && diff < 1e-12, "abi_f64_mix", (uint32_t)(diff * 1e12), 0);

    /* struct 通过指针（C ABI 安全形态） */
    abi_pair_t pr = { 0x00012345u, 0x0000BEEFu };
    uint32_t ps_exp = pr.a * 31u + pr.b;
    ck(blood_abi_pair_sum(&pr) == ps_exp, "abi_pair_sum_ptr", blood_abi_pair_sum(&pr), ps_exp);
    abi_pair_t pf = { 0, 0 };
    blood_abi_pair_fill(0xCAFEu, &pf);
    ck(pf.a == 0xCAFEu && pf.b == 0xCAFEu * 2u + 1u, "abi_pair_fill_ptr", pf.a, pf.b);

    abi_wide_t w = { 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull, 0xBEEFu };
    uint64_t wm_exp = (w.lo ^ (w.hi << 8)) + w.tag;
    ck(blood_abi_wide_mix(&w) == wm_exp, "abi_wide_mix_ptr", 0, 0);

    /* 大结构体按值传参 + sret 返回（与 clang C ABI 一致） */
    abi_big_t bg = { 1, 2, 3, 4, 5 };
    ck(blood_abi_big_sum(bg) == (1u + 4u + 9u + 16u + 25u), "abi_big_sum_byval", 0, 0);
    abi_big_t bm = blood_abi_big_make(10);
    ck(bm.a == 10 && bm.b == 11 && bm.c == 12 && bm.d == 13 && bm.e == 14,
       "abi_big_make_sret", (uint32_t)bm.a, 10);

    /* enum（@repr(C,u8) → C 侧 uint8_t） */
    ck(blood_abi_color_next(0) == 1 && blood_abi_color_next(1) == 2 &&
       blood_abi_color_next(2) == 0, "abi_enum_next", 0, 0);

    /* slice 边界：空、1、64 边界、256、300 */
    static uint8_t big[300];
    for (int i = 0; i < 300; i++) big[i] = (uint8_t)(i * 7 + 3);
    const uint32_t lens[] = { 0, 1, 2, 63, 64, 65, 255, 256, 300 };
    int sl_ok = 1;
    for (size_t k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        uint32_t sum = 0;
        for (uint32_t i = 0; i < lens[k]; i++) sum += big[i];
        if (blood_abi_slice_sum(big, lens[k]) != sum) sl_ok = 0;
    }
    ck(sl_ok, "abi_slice_sum_len", 0, 0);
    ck(blood_abi_slice_sum(NULL, 0) == 0, "abi_slice_null_zero", 0, 0);

    /* hex 编码边界（含 1024 字节大输入，需堆分配 str） */
    static uint8_t inbuf[1024];
    static uint8_t outbuf[2048 + 8];
    static char cbuf[2048 + 8];
    const uint32_t hlens[] = { 0, 1, 63, 64, 65, 128, 256, 512, 1024 };
    int hex_ok = 1;
    for (size_t k = 0; k < sizeof(hlens) / sizeof(hlens[0]); k++) {
        uint32_t len = hlens[k];
        for (uint32_t i = 0; i < len; i++) inbuf[i] = (uint8_t)(i * 13 + 1);
        uint32_t bn = blood_hex_encode(inbuf, len, outbuf, sizeof(outbuf));
        uint32_t cn = lp_to_hex(inbuf, (uint16_t)len, cbuf, (uint16_t)sizeof(cbuf));
        if (bn != cn || cn != 2u * len || (cn && memcmp(outbuf, cbuf, cn) != 0)) hex_ok = 0;
    }
    ck(hex_ok, "abi_hex_len_boundaries", 0, 0);

    /* Vec 分配边界 */
    const uint32_t vn[] = { 0, 1, 17, 255, 256, 257, 512 };
    int vec_ok = 1;
    for (size_t k = 0; k < sizeof(vn) / sizeof(vn[0]); k++) {
        uint32_t n = vn[k], exp = 0;
        for (uint32_t i = 0; i < n; i++) exp += (i % 251u);
        uint32_t got = blood_abi_vec_sum(n);
        if (got != exp) { vec_ok = 0; printf("ABI vec_sum n=%lu got=%lu exp=%lu\n",
                                             (unsigned long)n, (unsigned long)got, (unsigned long)exp); }
    }
    ck(vec_ok, "abi_vec_sum_boundaries", 0, 0);
}

/* 3) OOM 故障注入：分配失败时的行为（trapped 或被捕获）与恢复 */
typedef struct { const uint8_t *in; uint32_t in_len; uint8_t *out; uint32_t out_len; } m4_hex_arg_t;

static int wrap_hex_encode(void *arg)
{
    m4_hex_arg_t *a = (m4_hex_arg_t *)arg;
    return (int)blood_hex_encode(a->in, a->in_len, a->out, a->out_len);
}

static void test_alloc_oom(void)
{
    uint8_t in[32];
    for (int i = 0; i < 32; i++) in[i] = (uint8_t)(i + 1);
    uint8_t out[80];
    m4_hex_arg_t a = { .in = in, .in_len = 32, .out = out, .out_len = sizeof(out) };
    blood_bridge_trap_info_t ti;

    int rc = blood_bridge_call(wrap_hex_encode, &a, &ti);
    ck(ti.trapped == 0 && rc == 64, "oom_baseline_hex64", (uint32_t)rc, 64);

    blood_bridge_alloc_fail_after(0); /* 之后所有分配失败 */
    size_t h0 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    rc = blood_bridge_call(wrap_hex_encode, &a, &ti);
    size_t h1 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    blood_bridge_alloc_fail_after(-1);
    printf("OOM hex32: trapped=%d kind=%d rc=%d heap_delta=%d\n",
           ti.trapped, ti.trap_kind, rc, (int)((int64_t)h1 - (int64_t)h0));
    ck(ti.trapped == 1, "oom_traps_not_silent", (uint32_t)ti.trapped, 1);

    rc = blood_bridge_call(wrap_hex_encode, &a, &ti);
    ck(ti.trapped == 0 && rc == 64, "oom_recover_after", (uint32_t)rc, 64);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M5：单一 Blood Executor（FreeRTOS 业务任务 → 请求队列 → Executor 单任务）
 * ══════════════════════════════════════════════════════════════════════════ */
typedef struct {
    const uint8_t *in;
    uint32_t len;
    uint8_t *out;
    uint32_t out_len;
} m5_job_t;

static int job_crc(void *arg)
{
    m5_job_t *j = (m5_job_t *)arg;
    return (int)blood_crc_vec(j->in, j->len);
}

static int job_hex(void *arg)
{
    m5_job_t *j = (m5_job_t *)arg;
    return (int)blood_hex_encode(j->in, j->len, j->out, j->out_len);
}

static int job_assert0(void *arg)
{
    (void)arg;
    return (int)blood_panic_assert(0);
}

typedef struct {
    int id;
    uint32_t jobs;
    uint32_t pass;
    uint32_t fail;
    uint32_t traps;
    TaskHandle_t owner;
} m5_task_ctx_t;

static void m5_worker(void *arg)
{
    m5_task_ctx_t *c = (m5_task_ctx_t *)arg;
    uint8_t in[64];
    uint8_t out[160];
    char chex[160];
    uint32_t st = 0x10000001u * (uint32_t)(c->id + 1);
    for (uint32_t it = 0; it < c->jobs; it++) {
        st = st * 1664525u + 1013904223u;
        uint32_t len = (it < 65) ? it : ((st >> 16) % 65u);
        for (uint32_t i = 0; i < len; i++) {
            st = st * 1664525u + 1013904223u;
            in[i] = (uint8_t)(st >> 24);
        }
        m5_job_t j = { .in = in, .len = len, .out = out, .out_len = sizeof(out) };
        blood_bridge_trap_info_t ti;

        int rc = blood_executor_run(job_crc, &j, &ti);
        uint16_t cref = lp_crc16(in, (uint16_t)len);
        if (ti.trapped == 1) c->traps++;
        else if (rc == (int)cref) c->pass++;
        else c->fail++;

        rc = blood_executor_run(job_hex, &j, &ti);
        uint32_t cn = lp_to_hex(in, (uint16_t)len, chex, (uint16_t)sizeof(chex));
        if (ti.trapped == 1) c->traps++;
        else if ((uint32_t)rc == cn && (cn == 0 || memcmp(out, chex, cn) == 0)) c->pass++;
        else c->fail++;
    }
    xTaskNotifyGive(c->owner);
    vTaskDelete(NULL);
}

/* M7.1.5：Executor 端到端耗时与排队等待统计（1/3 提交者，core1/p3 产品同构）。
 * 指标来自 blood_executor 内部 esp_timer 埋点：
 *   wait  = 入队 → 执行器取出（排队/调度等待）
 *   exec  = Blood 桥接调用实际耗时
 *   e2e   = 提交 → 调用方收到完成通知（含响应回传）
 *   depth = 请求队列峰值（8=满/背压） */
static void test_executor_e2e(void)
{
    const int cases = 2;
    const int workers[2] = {1, 3};
    const uint32_t jobs_each = 400u;
    for (int ci = 0; ci < cases; ci++) {
        m5_task_ctx_t ctx[3];
        TaskHandle_t th[3];
        memset(ctx, 0, sizeof(ctx));
        blood_executor_stats_reset();
        for (int i = 0; i < workers[ci]; i++) {
            ctx[i].id = i;
            ctx[i].jobs = jobs_each;
            ctx[i].owner = xTaskGetCurrentTaskHandle();
            xTaskCreatePinnedToCore(m5_worker, "e2e_worker", 4096, &ctx[i],
                                    3, &th[i], 1);
        }
        for (int i = 0; i < workers[ci]; i++) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30000));
        }
        blood_executor_stats_t st;
        blood_executor_get_stats(&st);
        uint32_t total_jobs = (uint32_t)workers[ci] * jobs_each * 2u; /* crc+hex */
        uint32_t pass = 0, fail = 0, traps = 0;
        for (int i = 0; i < workers[ci]; i++) {
            pass += ctx[i].pass; fail += ctx[i].fail; traps += ctx[i].traps;
        }
        printf("EXEC_E2E workers=%d jobs=%u pass=%u fail=%u traps=%u "
               "pool_avg=%llu wait_avg=%llu wait_max=%u exec_avg=%llu exec_max=%u "
               "residual_avg=%llu notify_avg=%llu notify_max=%u "
               "e2e_avg=%llu e2e_max=%u inflight_max=%u queue_pending_max=%u hwm=%u\n",
               workers[ci], (unsigned)total_jobs, (unsigned)pass, (unsigned)fail, (unsigned)traps,
               (unsigned long long)(st.pool_sum_us / st.n_samples),
               (unsigned long long)(st.wait_sum_us / st.n_samples), (unsigned)st.wait_max_us,
               (unsigned long long)(st.exec_sum_us / st.n_samples), (unsigned)st.exec_max_us,
               (unsigned long long)(st.residual_sum_us / st.n_samples),
               (unsigned long long)(st.notify_sum_us / st.n_samples), (unsigned)st.notify_max_us,
               (unsigned long long)(st.e2e_sum_us / st.n_samples), (unsigned)st.e2e_max_us,
               (unsigned)st.inflight_max, (unsigned)st.queue_pending_max,
               (unsigned)st.stack_hwm_bytes);
        ck(st.n_samples == total_jobs && pass == total_jobs && fail == 0 &&
           traps == 0, "m715_e2e_ok",
           (int)(pass + fail + traps), (int)total_jobs);
    }
}

/* M5.1.1：初始化失败注入 + 双核并发初始化。前置：Executor 尚未初始化。 */
typedef struct { volatile int go; int rc; TaskHandle_t owner; } exec_init_ctx_t;

static void exec_init_task(void *arg)
{
    exec_init_ctx_t *c = (exec_init_ctx_t *)arg;
    while (!c->go) vTaskDelay(1);
    c->rc = blood_executor_init();
    xTaskNotifyGive(c->owner);
    vTaskDelete(NULL);
}

static int test_executor_init_contract(void)
{
    int ok = 1;
    /* (a) 4 个失败注入点：返回负错误码、状态为失败态、无残留任务/队列 */
    static const struct { int point, want; const char *name; } inj[] = {
        { 1, -1, "exec_inj_req_q" }, { 2, -1, "exec_inj_free_q" },
        { 3, -2, "exec_inj_sem" },   { 4, -4, "exec_inj_task" },
    };
    UBaseType_t tasks_base = uxTaskGetNumberOfTasks();
    for (int i = 0; i < 4; i++) {
        blood_executor_test_reset();
        blood_executor_test_fail_at(inj[i].point);
        int rc = blood_executor_init();
        ck(rc == inj[i].want, inj[i].name, (uint32_t)rc, (uint32_t)inj[i].want);
        ck(blood_executor_init_state() == inj[i].want, inj[i].name, 0, 0);
        if (blood_executor_init_state() != inj[i].want) ok = 0;
        /* 再次调用：失败态约定一致（同错误码，不重复创建） */
        int rc2 = blood_executor_init();
        ck(rc2 == inj[i].want, inj[i].name, (uint32_t)rc2, (uint32_t)inj[i].want);
        if (rc2 != inj[i].want) ok = 0;
    }
    ck(uxTaskGetNumberOfTasks() == tasks_base, "exec_inj_no_leak_tasks",
       (uint32_t)uxTaskGetNumberOfTasks(), (uint32_t)tasks_base);
    if (uxTaskGetNumberOfTasks() != tasks_base) ok = 0;
    blood_executor_test_fail_at(-1);

    /* (b) 双核并发 init + 注入点 1：胜者拿到 -1（完成创建-回滚），败者必须
     * 拿到 -5（CLAIMED 拒绝）——证明 0→CLAIMED 转移是独占的。 */
    blood_executor_test_reset();
    blood_executor_test_fail_at(1);
    static exec_init_ctx_t ic[2];
    memset((void *)ic, 0, sizeof(ic));
    TaskHandle_t meI = xTaskGetCurrentTaskHandle();
    (void)ulTaskNotifyTake(pdTRUE, 0); (void)ulTaskNotifyTake(pdTRUE, 0);
    for (int i = 0; i < 2; i++) {
        ic[i].owner = meI;
        if (xTaskCreatePinnedToCore(exec_init_task, "exec_init", 4096, &ic[i],
                                    5, NULL, i) != pdPASS) return 0;
    }
    vTaskDelay(pdMS_TO_TICKS(20)); /* 等两任务就绪 */
    ic[0].go = 1; ic[1].go = 1;
    uint32_t donesI = 0;
    for (int w = 0; donesI < 2 && w < 1000; w++)
        donesI += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    ck(donesI == 2, "exec_conc_init_done", donesI, 2);
    int a = ic[0].rc, b = ic[1].rc;
    printf("EXEC concurrent init: rc0=%d rc1=%d state=%d\n", a, b, blood_executor_init_state());
    int one_claimed = ((a == BLOOD_EXEC_INIT_CLAIMED) != (b == BLOOD_EXEC_INIT_CLAIMED)) ||
                      (a == b && a < 0 && a != BLOOD_EXEC_INIT_CLAIMED);
    /* 允许：一个 -1 另一个 -5（理想时序），或都为 -1（串行完成，亦无重复创建）。
     * 不允许：任何 0（注入点 1 不可能成功）或两个 -5 之外的组合语义。 */
    ck(a != 0 && b != 0 && one_claimed, "exec_conc_init_exclusive",
       (uint32_t)a, (uint32_t)b);
    if (!(a != 0 && b != 0 && one_claimed)) ok = 0;
    ck(blood_executor_init_state() == -1, "exec_conc_final_state",
       (uint32_t)blood_executor_init_state(), (uint32_t)-1);
    blood_executor_test_fail_at(-1);

    /* (c) 并发 init（无注入）：一个成功，另一个 0（幂等）或 -5（被拒）；
     * 且只创建了一个 Executor 任务。 */
    blood_executor_test_reset();
    memset((void *)ic, 0, sizeof(ic));
    UBaseType_t tasks_before_c = uxTaskGetNumberOfTasks();
    (void)ulTaskNotifyTake(pdTRUE, 0); (void)ulTaskNotifyTake(pdTRUE, 0);
    for (int i = 0; i < 2; i++) {
        ic[i].owner = meI;
        if (xTaskCreatePinnedToCore(exec_init_task, "exec_init", 4096, &ic[i],
                                    5, NULL, i) != pdPASS) return 0;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    ic[0].go = 1; ic[1].go = 1;
    donesI = 0;
    for (int w = 0; donesI < 2 && w < 1000; w++)
        donesI += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    a = ic[0].rc; b = ic[1].rc;
    printf("EXEC concurrent init(no inject): rc0=%d rc1=%d state=%d tasks_delta=%ld\n",
           a, b, blood_executor_init_state(),
           (long)(uxTaskGetNumberOfTasks() - tasks_before_c));
    ck((a == 0 && (b == 0 || b == BLOOD_EXEC_INIT_CLAIMED)) ||
       (b == 0 && a == BLOOD_EXEC_INIT_CLAIMED), "exec_conc_init_semantics",
       (uint32_t)a, (uint32_t)b);
    if (!((a == 0 && (b == 0 || b == BLOOD_EXEC_INIT_CLAIMED)) ||
          (b == 0 && a == BLOOD_EXEC_INIT_CLAIMED))) ok = 0;
    ck(blood_executor_init_state() == 1, "exec_conc_final_ok", 0, 0);
    /* 注入(a) 阶段创建又回滚过资源；这里成功后应恰有 1 个 executor 任务 */
    ck(uxTaskGetNumberOfTasks() - tasks_before_c == 1, "exec_conc_single_task",
       (uint32_t)(uxTaskGetNumberOfTasks() - tasks_before_c), 1);
    if (uxTaskGetNumberOfTasks() - tasks_before_c != 1) ok = 0;
    return ok;
}

static int test_executor(void)
{
    int ok = test_executor_init_contract();
    blood_bridge_trap_info_t ti;
    /* (b) 并发测试后 Executor 已就绪（state=1），直接走原功能测试 */
    int rc = blood_executor_init();
    ck(rc == 0, "exec_init", (uint32_t)rc, 0);
    if (rc != 0) return 0;

    /* 基本提交 */
    m5_job_t bj = { .in = (const uint8_t *)"123456789", .len = 9 };
    rc = blood_executor_run(job_crc, &bj, &ti);
    ck(ti.trapped == 0 && rc == 0x29B1, "exec_basic_crc", (uint32_t)rc, 0x29B1);

    /* trap job：captured，Executor 不重启，统计可见 */
    blood_executor_stats_t s0, s1;
    blood_executor_get_stats(&s0);
    rc = blood_executor_run(job_assert0, NULL, &ti);
    blood_executor_get_stats(&s1);
    printf("EXEC trap job: trapped=%d kind=%d stats_traps=%lu\n",
           ti.trapped, ti.trap_kind, (unsigned long)s1.traps);
    ck(ti.trapped == 1 && ti.trap_kind == 9, "exec_trap_kind9", (uint32_t)ti.trap_kind, 9);
    ck(s1.traps == s0.traps + 1 && s1.jobs_failed == s0.jobs_failed + 1,
       "exec_trap_stats", s1.traps, s0.traps + 1);

    /* trap 之后继续服务 */
    rc = blood_executor_run(job_crc, &bj, &ti);
    ck(ti.trapped == 0 && rc == 0x29B1, "exec_after_trap", (uint32_t)rc, 0x29B1);

    /* 三个业务任务并发提交（跨核/不同优先级/混合载荷/队列背压） */
    static m5_task_ctx_t ctx[3];
    memset(ctx, 0, sizeof(ctx));
    TaskHandle_t me5 = xTaskGetCurrentTaskHandle();
    (void)ulTaskNotifyTake(pdTRUE, 0); (void)ulTaskNotifyTake(pdTRUE, 0);
    (void)ulTaskNotifyTake(pdTRUE, 0);
    for (int i = 0; i < 3; i++) { ctx[i].id = i; ctx[i].jobs = 200; ctx[i].owner = me5; }
    blood_executor_get_stats(&s0);
    size_t hb = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    BaseType_t r0 = xTaskCreatePinnedToCore(m5_worker, "m5_w0", 8192, &ctx[0], 4, NULL, 0);
    BaseType_t r1 = xTaskCreatePinnedToCore(m5_worker, "m5_w1", 8192, &ctx[1], 5, NULL, 1);
    BaseType_t r2 = xTaskCreatePinnedToCore(m5_worker, "m5_w2", 6144, &ctx[2], 3, NULL, 0);
    ck(r0 == pdPASS && r1 == pdPASS && r2 == pdPASS, "exec_workers_create", 0, 0);

    uint32_t dones5 = 0;
    for (int waited = 0; dones5 < 3 && waited < 2000; waited++) {
        dones5 += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(50)); /* 等 IDLE 回收 worker 栈 */
    size_t ha = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    blood_executor_get_stats(&s1);

    uint32_t passes = ctx[0].pass + ctx[1].pass + ctx[2].pass;
    uint32_t fails = ctx[0].fail + ctx[1].fail + ctx[2].fail;
    uint32_t traps = ctx[0].traps + ctx[1].traps + ctx[2].traps;
    int64_t dh = (int64_t)ha - (int64_t)hb;
    printf("EXEC concurrency: done=%lu/3 pass=%lu fail=%lu traps=%lu jobs_done_delta=%lu heap_delta=%lld stack_hwm=%lu\n",
           (unsigned long)dones5,
           (unsigned long)passes, (unsigned long)fails, (unsigned long)traps,
           (unsigned long)(s1.jobs_done - s0.jobs_done), (long long)dh,
           (unsigned long)s1.stack_hwm_bytes);
    ck(dones5 == 3, "exec_workers_done", dones5, 3);
    ck(fails == 0 && traps == 0, "exec_workers_no_data_error", fails, traps);
    ck(passes == 3u * 200u * 2u, "exec_workers_pass_count", passes, 3u * 200u * 2u);
    ck((s1.jobs_done - s0.jobs_done) == passes, "exec_stats_jobs", (uint32_t)(s1.jobs_done - s0.jobs_done), passes);
    ck(dh >= -512 && dh <= 512, "exec_heap_balance", (uint32_t)hb, (uint32_t)ha);
    ck(s1.stack_hwm_bytes >= 1024, "exec_stack_margin", s1.stack_hwm_bytes, 1024);
    ok = (fails == 0 && traps == 0 && passes == 3u * 200u * 2u && dones5 == 3);
    return ok;
}

/* ── M6.1 Sink：Blood deep_impl 每层把 Vec/str 内容落到 C 静态缓冲 ─────────────
 * 数据经 FFI 逃逸到 C ⇒ 编译器无法把分配 DCE 掉；trap 后逐层校验内容即可证明
 * 「资源确实存活到 trap 点」。 */
#define M6_SINK_SLOTS 16
#define M6_SINK_CAP   160
static uint8_t g_sink[M6_SINK_SLOTS][M6_SINK_CAP];
static uint32_t g_sink_len[M6_SINK_SLOTS];

void m1_sink_write(uint32_t slot, const uint8_t *data, uint32_t len)
{
    if (slot < M6_SINK_SLOTS && data && len <= M6_SINK_CAP) {
        memcpy(g_sink[slot], data, len);
        g_sink_len[slot] = len;
    } else if (slot < M6_SINK_SLOTS) {
        g_sink_len[slot] = 0xFFFFFFFFu; /* 标记非法写入 */
    }
}

/* 逐层校验：槽 2n = Vec 内容 ((n+i)%256)×64B；槽 2n+1 = 其大写 hex（128 字符） */
static int m6_verify_sink(uint32_t depth)
{
    uint8_t raw[64];
    char hex[160];
    for (uint32_t n = 0; n <= depth; n++) {
        for (int i = 0; i < 64; i++) raw[i] = (uint8_t)((n + (uint32_t)i) % 256u);
        (void)lp_to_hex(raw, 64, hex, (uint16_t)sizeof(hex));
        if (g_sink_len[2 * n] != 64u || memcmp(g_sink[2 * n], raw, 64) != 0) return 0;
        if (g_sink_len[2 * n + 1] != 128u || memcmp(g_sink[2 * n + 1], hex, 128) != 0) return 0;
    }
    return 1;
}


#ifndef BLOOD_EXECUTOR_DEFAULT_CORE
#define BLOOD_EXECUTOR_DEFAULT_CORE BLOOD_EXECUTOR_CORE
#endif
#ifndef BLOOD_EXECUTOR_DEFAULT_PRIO
#define BLOOD_EXECUTOR_DEFAULT_PRIO BLOOD_EXECUTOR_PRIORITY
#endif


/* ══════════════════════════════════════════════════════════════════════════
 * M5.1.2：产品同构负载下的 Executor 调度组合实测
 *
 * 复刻主线任务骨架（core/优先级/周期同构）：sensor_display(core1,p3,50ms)、
 * imu_source(core1,p2,50ms 批量)、gui 刷新(core1,p3,33ms)。真实 LSM6DS3 走
 * SPI+INT1 且与 LCD 共总线，不在独立测试工程复刻——20Hz 节拍/FIFO ovf 真值
 * 在 M8 影子集成时以整机 DIAG 核对；本测试量化调度干扰（缺拍/抖动/堆最大块）。
 * 业务侧持「模拟总线锁」提交（Executor 回调不需要该锁 ⇒ 无锁环）。
 * ══════════════════════════════════════════════════════════════════════════ */
typedef struct {
    const char *name;
    int core, prio;
    uint32_t stack;
    uint32_t period_ms;
    uint32_t busy_us;
} pt_cfg_t;

#define PT_STOP_BIT 1u

typedef struct {
    const pt_cfg_t *cfg;
    uint32_t run_ms;
    TaskHandle_t owner;
    EventGroupHandle_t stop;         /* 广播式停止请求（跨核同步原语，M5.1.2.2） */
    volatile uint32_t periods, missed, worst_jitter_us;
    volatile uint32_t neg_wakes;     /* 早于绝对节拍表唤醒的次数（tick 相位差） */
    uint64_t sum_jitter_us;          /* 正向迟到累计（分母 = 正向样本数） */
    volatile uint32_t pos_n;         /* 正向抖动样本数 */
    int64_t sum_signed;              /* 有符号抖动总和（含负，µs） */
} pt_ctx_t;

static void pt_task(void *arg)
{
    pt_ctx_t *c = (pt_ctx_t *)arg;
    const pt_cfg_t *cfg = c->cfg;
    volatile uint32_t sink = 0;
    const int64_t period_us = (int64_t)cfg->period_ms * 1000ll;
    const int64_t tick_us = 1000000ll / configTICK_RATE_HZ;
    int64_t next = esp_timer_get_time() + period_us;
    int64_t deadline = c->run_ms * 1000ll;
    int64_t t0 = esp_timer_get_time();
    while (!(c->stop && xEventGroupGetBits(c->stop)) &&
           esp_timer_get_time() - t0 < deadline) {
        int64_t remain = next - esp_timer_get_time();
        if (remain > 0) {
            /* ceil 到 tick：vTaskDelay(0) 只让出同优先级、不保证低优先级运行；
             * 绝对节拍表（next += period）使 tick 量化误差表现为固定抖动而不累积。 */
            int64_t ticks = (remain + tick_us - 1) / tick_us;
            vTaskDelay((TickType_t)(ticks < 1 ? 1 : ticks));
        }
        int64_t jitter = esp_timer_get_time() - next; /* 理论 ≥0，晚起 µs（含 tick 量化） */
        if (jitter < 0) {
            c->neg_wakes++;              /* tick 相位差：早醒至多 1 tick */
        } else {
            if (jitter > (int64_t)c->worst_jitter_us) c->worst_jitter_us = (uint32_t)jitter;
            c->sum_jitter_us += (uint64_t)jitter;
            c->pos_n++;
        }
        c->sum_signed += jitter;         /* P2-2：有符号口径（早醒为负） */
        if (jitter >= period_us) c->missed += (uint32_t)(jitter / period_us); /* 错过的整拍数 */
        c->periods++;
        /* 模拟一拍的固定工作量（IMU 批量/GUI 提交等的 CPU 占用） */
        int64_t busy_until = esp_timer_get_time() + cfg->busy_us;
        while (esp_timer_get_time() < busy_until) { sink = sink * 1664525u + 1u; }
        next += period_us;
    }
    (void)sink;
    xTaskNotifyGive(c->owner);
    vTaskDelete(NULL);
}

typedef struct {
    int id;
    uint32_t run_ms;
    SemaphoreHandle_t bus;   /* 模拟总线锁（LVGL/SPI）——持锁提交 */
    TaskHandle_t owner;
    volatile uint32_t jobs, jobs_ok, jobs_fail;
    EventGroupHandle_t stop;
} pl_ctx_t;

static void pl_worker(void *arg)
{
    pl_ctx_t *c = (pl_ctx_t *)arg;
    uint8_t in[64];
    uint8_t out[160];
    for (uint32_t i = 0; i < sizeof(in); i++) in[i] = (uint8_t)(i + c->id);
    int64_t t0 = esp_timer_get_time();
    blood_bridge_trap_info_t ti;
    while (!(c->stop && xEventGroupGetBits(c->stop)) &&
           esp_timer_get_time() - t0 < (int64_t)c->run_ms * 1000ll) {
        m5_job_t j = { .in = in, .len = 64, .out = out, .out_len = sizeof(out) };
        xSemaphoreTake(c->bus, portMAX_DELAY);
        int rc = blood_executor_run(job_crc, &j, &ti);
        xSemaphoreGive(c->bus);
        c->jobs++;
        /* M5.1.2.1：失败/拒绝/trap/结果错一律计入 fail，不得计入成功 */
        if (ti.trapped == 0 && rc == (int)lp_crc16(in, 64)) c->jobs_ok++;
        else c->jobs_fail++;
        vTaskDelay(1); /* 产品节奏：业务任务按节拍提交，非自旋；不饿死同核低优先级 */
    }
    xTaskNotifyGive(c->owner);
    vTaskDelete(NULL);
}

static int test_executor_product_load(void)
{
    static const pt_cfg_t cfgs[] = {
        { "sensor", 1, 3, 8192, 50, 4000 },  /* sensor_display 同构 */
        { "imu",    1, 2, 4096, 50, 1500 },  /* imu_source 同构（批量） */
        { "gui",    1, 3, 4096, 33, 1200 },  /* LVGL 刷新同构 */
    };
    static const struct { int core, prio; uint32_t stack; const char *tag; } combos[] = {
        { 1, 6, 12288, "core1_p6(默认)" },
        { 1, 4, 12288, "core1_p4" },
        { 1, 3, 12288, "core1_p3" },
        { 0, 5, 12288, "core0_p5" },
    };
    int ok = 1;
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    printf("M512: product-morphic load, 3 real-time tasks + 2 submitters, 60s/combo\n");
    printf("M512: configTICK_RATE_HZ=%d (jitter includes tick quantization)\n",
           (int)configTICK_RATE_HZ);

    for (size_t ci = 0; ci < sizeof(combos) / sizeof(combos[0]); ci++) {
        /* 重建 Executor（业务侧无提交者时关停） */
        blood_executor_test_shutdown();
        blood_executor_test_set_sched(combos[ci].core, combos[ci].prio, combos[ci].stack);
        int rc = blood_executor_init();
        ck(rc == 0, "m512_init", (uint32_t)rc, 0);
        if (rc != 0) return 0;

        static pt_ctx_t pt[3];
        static pl_ctx_t pl[2];
        static volatile int stop_flag;
        stop_flag = 0;
        memset((void *)pt, 0, sizeof(pt));
        memset((void *)pl, 0, sizeof(pl));
        EventGroupHandle_t stop_eg = xEventGroupCreate();
        ck(stop_eg != NULL, "m512_stop_eg", 0, 0);
        if (!stop_eg) return 0;
        for (int i = 0; i < 3; i++) {
            pt[i].cfg = &cfgs[i]; pt[i].run_ms = 60000; pt[i].owner = me; pt[i].stop = stop_eg;
        }
        for (int i = 0; i < 2; i++) {
            pl[i].id = i; pl[i].run_ms = 60000; pl[i].owner = me; pl[i].stop = stop_eg;
        }
        SemaphoreHandle_t bus = xSemaphoreCreateMutex();
        for (int i = 0; i < 2; i++) pl[i].bus = bus;
        size_t hb = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        size_t largest0 = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        UBaseType_t tb = uxTaskGetNumberOfTasks();
        blood_executor_stats_t st_before, st_after;
        blood_executor_get_stats(&st_before);

        BaseType_t r = pdPASS;
        int created = 0; /* 已成功创建的任务数（3 实时 + 2 提交） */
        int fatal = 0;   /* 清理不安全：禁止删资源、禁止下一组合（M5.1.2.2 P1-2） */
        for (int i = 0; i < 3 && r == pdPASS; i++) {
            r = xTaskCreatePinnedToCore(pt_task, cfgs[i].name, cfgs[i].stack,
                                        &pt[i], cfgs[i].prio, NULL, cfgs[i].core);
            if (r == pdPASS) created++;
        }
        for (int i = 0; r == pdPASS && i < 2; i++) {
            r = xTaskCreatePinnedToCore(pl_worker, (i ? "pl1" : "pl0"), 6144,
                                        &pl[i], 3, NULL, i); /* 业务 p3：同 sensor/gui */
            if (r == pdPASS) created++;
        }
        ck(r == pdPASS, "m512_tasks_create", (uint32_t)r, pdPASS);
        if (r != pdPASS) {
            /* M5.1.2.2：广播停止 → 必须等齐全部退出才删资源；等不齐即致命失败，
             * 保留现场（不删仍可能被访问的对象、不进下一组合）。 */
            xEventGroupSetBits(stop_eg, PT_STOP_BIT);
            uint32_t d2 = 0;
            for (int w = 0; d2 < (uint32_t)created && w < 3000; w++)
                d2 += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            vTaskDelay(pdMS_TO_TICKS(60));
            ck(d2 == (uint32_t)created, "m512_fail_cleanup", d2, (uint32_t)created);
            if (d2 == (uint32_t)created) {
                vSemaphoreDelete(bus);
                blood_executor_test_shutdown();
                vEventGroupDelete(stop_eg);
            } else {
                fatal = 1; /* 宁可保留现场报 FAIL，也不释放仍被使用的对象
                             （含 EventGroup：未退出任务仍在 GetBits，M5.1.2.2 审计 P1） */
                ok = 0;
            }
            if (fatal) return 0;
            blood_executor_test_set_sched(BLOOD_EXECUTOR_DEFAULT_CORE,
                                          BLOOD_EXECUTOR_DEFAULT_PRIO, 12288);
            return 0;
        }

        uint32_t dones = 0;
        for (int w = 0; dones < 5 && w < 3000; w++)
            dones += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        if (dones < 5) { /* 未等齐：广播停止，等齐才清理；等不齐即致命失败 */
            xEventGroupSetBits(stop_eg, PT_STOP_BIT);
            for (int w = 0; dones < 5 && w < 3000; w++)
                dones += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            if (dones < 5) fatal = 1;
        }
        ck(dones == 5, "m512_workers_done", dones, 5);
        if (fatal) {
            ck(0, "m512_fatal_cleanup_skipped", dones, 5);
            ok = 0;
            return 0; /* 保留现场：不删 bus/Executor/EventGroup（仍有存活任务引用） */
        }
        vTaskDelay(pdMS_TO_TICKS(60)); /* 等 IDLE 回收 */
        int no_leak = (uxTaskGetNumberOfTasks() == tb);
        ck(no_leak, "m512_no_task_leak",
           (uint32_t)uxTaskGetNumberOfTasks(), (uint32_t)tb);
        if (!no_leak) ok = 0;
        size_t ha = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        size_t largest1 = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        int64_t largest_delta = (int64_t)largest1 - (int64_t)largest0;
        int largest_ok = (largest_delta >= -512 && largest_delta <= 512);
        blood_executor_get_stats(&st_after);
        uint32_t jobs = pl[0].jobs + pl[1].jobs;
        uint32_t jobs_ok = pl[0].jobs_ok + pl[1].jobs_ok;
        uint32_t jobs_fail = pl[0].jobs_fail + pl[1].jobs_fail;
        uint32_t missed = pt[0].missed + pt[1].missed + pt[2].missed;
        uint32_t worst = 0;
        for (int i = 0; i < 3; i++) if (pt[i].worst_jitter_us > worst) worst = pt[i].worst_jitter_us;

        printf("M512 combo=%-14s done=%lu/5 missed=%lu worst_jitter=%luus "
               "jobs=%lu ok=%lu fail=%lu heap_d=%lld largest_d=%lld "
               "exec_stack_hwm=%lu traps=%lu\n",
               combos[ci].tag, (unsigned long)dones,
               (unsigned long)missed, (unsigned long)worst, (unsigned long)jobs,
               (unsigned long)jobs_ok, (unsigned long)jobs_fail,
               (long long)((int64_t)ha - (int64_t)hb),
               (long long)largest_delta,
               (unsigned long)st_after.stack_hwm_bytes, (unsigned long)st_after.traps);
        /* P2-3：per-task 独立量化（worst/avg/periods/missed），定位受影响任务 */
        for (int i = 0; i < 3; i++) {
            uint64_t avg_pos = pt[i].pos_n ? pt[i].sum_jitter_us / pt[i].pos_n : 0;
            int64_t avg_sig = pt[i].periods ? pt[i].sum_signed / (int64_t)pt[i].periods : 0;
            printf("M512   task %-7s periods=%lu missed=%lu worst=%luus "
                   "avg_pos=%lluus avg_signed=%lldus neg_wakes=%lu\n",
                   cfgs[i].name, (unsigned long)pt[i].periods,
                   (unsigned long)pt[i].missed,
                   (unsigned long)pt[i].worst_jitter_us,
                   (unsigned long long)avg_pos,
                   (long long)avg_sig,
                   (unsigned long)pt[i].neg_wakes);
        }
        char nm[40];
        snprintf(nm, sizeof(nm), "m512_%s_done", combos[ci].tag);
        ck(dones == 5, nm, dones, 5);
        snprintf(nm, sizeof(nm), "m512_%s_no_miss", combos[ci].tag);
        ck(missed == 0, nm, missed, 0);            /* 无整拍错过（20Hz 节拍保全） */
        for (int i = 0; i < 3; i++) {
            /* per-task 门禁：总数不能掩盖单任务饿死；抖动门禁 = 半个自身周期
             * （含 100Hz tick 量化；对 33ms 周期即 16.5ms） */
            snprintf(nm, sizeof(nm), "m512_%s_%s", combos[ci].tag, cfgs[i].name);
            ck(pt[i].missed == 0 && pt[i].worst_jitter_us < cfgs[i].period_ms * 500u,
               nm, pt[i].worst_jitter_us, cfgs[i].period_ms * 500u);
            if (!(pt[i].missed == 0 && pt[i].worst_jitter_us < cfgs[i].period_ms * 500u)) ok = 0;
            snprintf(nm, sizeof(nm), "m512_%s_%s_periods", combos[ci].tag, cfgs[i].name);
            uint32_t exp = 5000u / cfgs[i].period_ms;
            ck(pt[i].periods >= exp * 9u / 10u, nm, pt[i].periods, exp * 9u / 10u);
            if (pt[i].periods < exp * 9u / 10u) ok = 0;
        }
        snprintf(nm, sizeof(nm), "m512_%s_jobs_ok", combos[ci].tag);
        ck(jobs_fail == 0 && jobs_ok == jobs, nm, jobs_fail, 0);   /* P1-1：结果差分 */
        snprintf(nm, sizeof(nm), "m512_%s_exec_stats", combos[ci].tag);
        int stats_ok = (st_after.traps == st_before.traps &&
                        st_after.jobs_failed == st_before.jobs_failed &&
                        (st_after.jobs_done - st_before.jobs_done) == jobs_ok);
        ck(stats_ok, nm, (uint32_t)(st_after.jobs_done - st_before.jobs_done), jobs_ok);
        if (!stats_ok) ok = 0;
        snprintf(nm, sizeof(nm), "m512_%s_jobs", combos[ci].tag);
        ck(jobs_ok >= 200, nm, jobs_ok, 200);      /* 有效吞吐（非裸循环计数） */
        snprintf(nm, sizeof(nm), "m512_%s_heap", combos[ci].tag);
        /* P1-2：两个独立硬门禁（绝对值），不只是 largest 单向 */
        ck(ha >= hb - 512 && ha <= hb + 512, nm, (uint32_t)hb, (uint32_t)ha);
        if (!(ha >= hb - 512 && ha <= hb + 512)) ok = 0;
        snprintf(nm, sizeof(nm), "m512_%s_largest", combos[ci].tag);
        /* P1-1 修复：有符号差值真双向 ±512（旧式两行写法实为同一条件） */
        ck(largest_ok, nm, (uint32_t)largest0, (uint32_t)largest1);
        if (!largest_ok) ok = 0;
        snprintf(nm, sizeof(nm), "m512_%s_stacks", combos[ci].tag);
        ck(st_after.stack_hwm_bytes >= 1024, nm, st_after.stack_hwm_bytes, 1024);
        if (!(dones == 5 && missed == 0 && jobs_fail == 0 && jobs_ok >= 200 &&
              ha + 512 >= hb && hb <= ha + 512 && st_after.stack_hwm_bytes >= 1024)) ok = 0;
        vSemaphoreDelete(bus);
        /* 组合切换前恢复默认调度配置，避免污染下一组合语义 */
        blood_executor_test_set_sched(BLOOD_EXECUTOR_DEFAULT_CORE,
                                      BLOOD_EXECUTOR_DEFAULT_PRIO, 12288);
    }
    /* 收尾：恢复默认组合并保持就绪（后续测试/结论口径）；绑定到专项结果（P2-2） */
    blood_executor_test_shutdown();
    blood_executor_test_set_sched(BLOOD_EXECUTOR_DEFAULT_CORE,
                                  BLOOD_EXECUTOR_DEFAULT_PRIO, 12288);
    int fin = (blood_executor_init() == 0);
    ck(fin, "m512_final_init", 0, 0);
    return ok && fin;
}


/* ══════════════════════════════════════════════════════════════════════════
 * M6：trap 恢复专项（多层调用 / 回调路径 / 锁责任）
 * ══════════════════════════════════════════════════════════════════════════ */
typedef struct { uint32_t n; } m6_deep_arg_t;
typedef struct { uint64_t fp; } m6_cb_arg_t;

static int wrap_trap_deep(void *arg)
{
    return (int)blood_trap_deep(((m6_deep_arg_t *)arg)->n);
}

static uint32_t m1_cb_trap_into_blood(uint32_t x)
{
    (void)x;
    return blood_panic_assert(0); /* 回调内再次进入 Blood 并触发 trap */
}

static int wrap_trap_via_cb(void *arg)
{
    return (int)blood_trap_via_cb(((m6_cb_arg_t *)arg)->fp);
}

static void test_m6_trap_recovery(void)
{
    blood_bridge_trap_info_t ti;
    const uint8_t v[] = "123456789";

    /* M6.1 多层调用 trap：深度 1..6，每层 Vec(64B)+str(128 hex) 经 Sink 落地 C 缓冲。
     * 三个硬断言：① trap 前确有堆分配（杜绝 DCE 空转）；② 逐层内容与期望一致
     * （证明资源存活到 trap 点）；③ 泄漏量由分配器计数与堆差值交叉核对
     * （drop 被跳过 ⇒ 有泄漏且有界；drop 已前置 ⇒ 零泄漏；两种都判为已知行为）。 */
    int deep_ok = 1;
    for (uint32_t depth = 1; depth <= 6; depth++) {
        memset(g_sink, 0, sizeof(g_sink));
        memset(g_sink_len, 0, sizeof(g_sink_len));
        blood_bridge_alloc_counters_reset();
        size_t h0 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        m6_deep_arg_t a = { .n = depth };
        int rc = blood_bridge_call(wrap_trap_deep, &a, &ti);
        size_t h1 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        blood_alloc_stats_t as;
        blood_bridge_alloc_counters(&as);
        uint32_t leaked_blocks = as.allocs - as.frees;
        int64_t leaked_bytes = (int64_t)as.alloc_bytes - (int64_t)as.free_bytes;
        int64_t heap_loss = (int64_t)h0 - (int64_t)h1;
        int sink_ok = m6_verify_sink(depth);
        if (!(ti.trapped == 1 && ti.trap_kind == 9 && as.allocs > 0 && sink_ok)) {
            deep_ok = 0;
            printf("M6 deep(%lu): trapped=%d kind=%d rc=%d allocs=%lu sink_ok=%d\n",
                   (unsigned long)depth, ti.trapped, ti.trap_kind, rc,
                   (unsigned long)as.allocs, sink_ok);
        }
        /* M6.1.1（审计收口）：只允许零泄漏通过。旧行为「泄漏且账目相符也算
         * PASS」会让未来 drop 退化静默通过，已删除；EXPECTED_LEAK 只打印不计 PASS。 */
        blood_alloc_stats_t snap;
        blood_bridge_last_trap_alloc_snapshot(&snap);
        uint32_t snap_active = snap.allocs - snap.frees;
        uint32_t expect_allocs = 3u * (depth + 1u); /* 每层：Vec grow + hex str + of_str */
        int leak_ok = (as.frees <= as.allocs) &&
                      (leaked_blocks == 0) && (leaked_bytes == 0) &&
                      (heap_loss <= 64) && (heap_loss >= -64) &&
                      (as.allocs == expect_allocs);
        if (!leak_ok) {
            deep_ok = 0;
            printf("M6 deep(%lu): LEAK/GATE FAIL leaked_blocks=%lu leaked_bytes=%lld "
                   "heap_loss=%lld allocs=%lu expect=%lu frees=%lu\n",
                   (unsigned long)depth, (unsigned long)leaked_blocks,
                   (long long)leaked_bytes, (long long)heap_loss,
                   (unsigned long)as.allocs, (unsigned long)expect_allocs,
                   (unsigned long)as.frees);
        }
        if (snap_active == 0) {
            /* 审计分类一：资源在进入更深层调用前已释放（本实现即如此——每层
             * Sink 写入后编译器急切 drop）。这是诚实结论，打印分类不计 FAIL；
             * 若出现 snap_active>0 且事后未回收，才属于 longjmp 跳过清理。 */
            printf("M6 deep(%lu): trap-time snapshot: resources already dropped "
                   "eagerly before deeper calls (allocs=%lu)\n",
                   (unsigned long)depth, (unsigned long)snap.allocs);
        }
        if (depth == 6) {
            printf("M6 deep(6): trapped=%d kind=%d allocs=%lu frees=%lu leaked_blocks=%lu "
                   "leaked_bytes=%lld heap_loss=%lld sink_ok=%d "
                   "snap_active=%lu snap_allocs=%lu\n",
                   ti.trapped, ti.trap_kind, (unsigned long)as.allocs,
                   (unsigned long)as.frees, (unsigned long)leaked_blocks,
                   (long long)leaked_bytes, (long long)heap_loss, sink_ok,
                   (unsigned long)snap_active, (unsigned long)snap.allocs);
        }
    }
    ck(deep_ok, "m6_deep_trap_recover", 0, 0);
    uint16_t c = blood_crc_vec(v, 9);
    ck(c == 0x29B1u, "m6_after_deep_crc_ok", c, 0x29B1u);

    /* 回调路径 trap：Blood→C 回调→Blood 导出→trap，跨 C 栈帧传播回捕获点 */
    m6_cb_arg_t ca = { .fp = (uint64_t)(uintptr_t)&m1_cb_trap_into_blood };
    size_t h0 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    (void)blood_bridge_call(wrap_trap_via_cb, &ca, &ti);
    size_t h1 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    printf("M6 via_cb trap: trapped=%d kind=%d heap_delta=%d\n",
           ti.trapped, ti.trap_kind, (int)((int64_t)h1 - (int64_t)h0));
    ck(ti.trapped == 1 && ti.trap_kind == 9, "m6_via_cb_trap", (uint32_t)ti.trap_kind, 9);
    c = blood_crc_vec(v, 9);
    ck(c == 0x29B1u, "m6_after_cb_trap_crc_ok", c, 0x29B1u);

    /* 恢复耐久：200 轮 trap（assert，无堆分配 ⇒ 零泄漏）+ 正常 crc 差分 */
    size_t h2 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    int end_ok = 1;
    m_trap_u32_arg_t ua = { 0 };
    for (int i = 0; i < 200; i++) {
        ua.x = 0;
        (void)blood_bridge_call(wrap_panic_assert, &ua, &ti);
        if (!(ti.trapped == 1 && ti.trap_kind == 9)) end_ok = 0;
        ua.x = 1;
        int rc = blood_bridge_call(wrap_panic_assert, &ua, &ti);
        if (!(ti.trapped == 0 && rc == 1)) end_ok = 0;
        uint16_t g = blood_crc_vec(v, 9);
        if (g != 0x29B1u) end_ok = 0;
    }
    size_t h3 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    int64_t dh = (int64_t)h3 - (int64_t)h2;
    printf("M6 endurance 200x(trap+call): ok=%d heap_delta=%lld\n", end_ok, (long long)dh);
    ck(end_ok, "m6_trap_endurance", 0, 0);
    ck(dh >= -64 && dh <= 64, "m6_trap_endurance_heap", (uint32_t)h2, (uint32_t)h3);
}

/* M6：锁责任——业务任务持自己的互斥量提交（含 trap job），trap 由 Executor 捕获，
 * 调用方无论如何释放锁；验证无死锁、无跨任务 longjmp、后续调用正常。 */
static SemaphoreHandle_t s_m6_mtx;

typedef struct {
    int id;
    uint32_t iters;
    uint32_t trap_jobs;
    uint32_t pass;
    uint32_t fail;
    TaskHandle_t owner;
} m6_lock_ctx_t;

static void m6_lock_worker(void *arg)
{
    m6_lock_ctx_t *c = (m6_lock_ctx_t *)arg;
    uint8_t in[64];
    uint32_t st = 0x31415900u * (uint32_t)(c->id + 1);
    for (uint32_t it = 0; it < c->iters; it++) {
        st = st * 1664525u + 1013904223u;
        uint32_t len = (it < 65) ? it : ((st >> 16) % 65u);
        for (uint32_t i = 0; i < len; i++) {
            st = st * 1664525u + 1013904223u;
            in[i] = (uint8_t)(st >> 24);
        }
        m5_job_t j = { .in = in, .len = len };
        blood_bridge_trap_info_t ti;
        int rc;
        xSemaphoreTake(s_m6_mtx, portMAX_DELAY); /* 业务锁：持锁提交 */
        if (it % 8u == 3u) {
            rc = blood_executor_run(job_assert0, NULL, &ti);
            if (ti.trapped == 1 && ti.trap_kind == 9) c->pass++;
            else c->fail++;
            c->trap_jobs++;
        } else {
            rc = blood_executor_run(job_crc, &j, &ti);
            uint16_t cref = lp_crc16(in, (uint16_t)len);
            if (!ti.trapped && rc == (int)cref) c->pass++;
            else c->fail++;
        }
        xSemaphoreGive(s_m6_mtx); /* 无论成败（trap 在 Executor 侧捕获）都释放 */
        vTaskDelay(1);
    }
    xTaskNotifyGive(c->owner);
    vTaskDelete(NULL);
}

static int test_m6_lock_duty(void)
{
    blood_executor_stats_t s0, s1;
    blood_executor_get_stats(&s0);
    s_m6_mtx = xSemaphoreCreateMutex();
    ck(s_m6_mtx != NULL, "m6_lock_create", 0, 0);

    static m6_lock_ctx_t ctx[2];
    memset(ctx, 0, sizeof(ctx));
    TaskHandle_t me6 = xTaskGetCurrentTaskHandle();
    (void)ulTaskNotifyTake(pdTRUE, 0); (void)ulTaskNotifyTake(pdTRUE, 0);
    ctx[0].id = 0; ctx[0].iters = 100; ctx[0].owner = me6;
    ctx[1].id = 1; ctx[1].iters = 100; ctx[1].owner = me6;
    BaseType_t r0 = xTaskCreatePinnedToCore(m6_lock_worker, "m6_l0", 6144, &ctx[0], 4, NULL, 0);
    BaseType_t r1 = xTaskCreatePinnedToCore(m6_lock_worker, "m6_l1", 6144, &ctx[1], 4, NULL, 1);
    ck(r0 == pdPASS && r1 == pdPASS, "m6_lock_workers", 0, 0);

    uint32_t dones6 = 0;
    for (int waited = 0; dones6 < 2 && waited < 1500; waited++) {
        dones6 += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    blood_executor_get_stats(&s1);
    uint32_t pass = ctx[0].pass + ctx[1].pass;
    uint32_t fail = ctx[0].fail + ctx[1].fail;
    uint32_t trap_jobs = ctx[0].trap_jobs + ctx[1].trap_jobs;
    uint32_t traps_delta = s1.traps - s0.traps;
    printf("M6 lock duty: done=%lu/2 pass=%lu fail=%lu trap_jobs=%lu traps_delta=%lu\n",
           (unsigned long)dones6, (unsigned long)pass, (unsigned long)fail,
           (unsigned long)trap_jobs, (unsigned long)traps_delta);
    ck(dones6 == 2, "m6_lock_no_deadlock", dones6, 2);
    ck(fail == 0, "m6_lock_jobs_ok", fail, 0);
    ck(trap_jobs >= 20 && traps_delta == trap_jobs, "m6_lock_trap_stats", traps_delta, trap_jobs);
    vSemaphoreDelete(s_m6_mtx);
    s_m6_mtx = NULL;
    return (dones6 == 2 && fail == 0 && traps_delta == trap_jobs);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M7：lora_proto 全量 Blood 化差分（随机帧 + 损坏帧 + 回绕 + hex 边界）
 * ══════════════════════════════════════════════════════════════════════════ */
static void test_lproto_full(void)
{
    uint8_t cfr[80], bfr[80], data[64], bd[64];
    lp_frame_t pf;
    uint32_t st = 0x87654321u;
    int ok = 1;

    /* CRC 快速差分（M1 的 crc_vec 走 Vec；这里是协议纯函数版） */
    for (int it = 0; it < 500 && ok; it++) {
        uint32_t len = (uint32_t)(it % 65u);
        for (uint32_t i = 0; i < len; i++) { st = st * 1664525u + 1013904223u; data[i] = (uint8_t)(st >> 24); }
        if (blood_lp_crc16(data, len) != lp_crc16(data, (uint16_t)len)) ok = 0;
    }
    ck(ok, "m7_crc16_diff", 0, 0);

    /* build + parse 随机帧 1500 组，两实现逐字节/逐字段一致 */
    st = 0x87654321u;
    ok = 1;
    for (int it = 0; it < 1500 && ok; it++) {
        st = st * 1664525u + 1013904223u;
        uint32_t len = (it < 65) ? (uint32_t)it : ((st >> 16) % 65u);
        for (uint32_t i = 0; i < len; i++) { st = st * 1664525u + 1013904223u; data[i] = (uint8_t)(st >> 24); }
        uint8_t typ = (uint8_t)(1u + ((st >> 8) % 3u));
        uint8_t src = (uint8_t)(st >> 13);
        uint8_t dst = (uint8_t)(st >> 21);
        uint16_t seq = (uint16_t)(st >> 5);

        uint32_t cn = lp_build(cfr, sizeof(cfr), typ, src, dst, seq, data, (uint8_t)len);
        uint32_t bn = blood_lp_build(typ, src, dst, seq, data, len, bfr, sizeof(bfr));
        if (cn != bn || memcmp(cfr, bfr, cn) != 0) {
            ok = 0;
            printf("M7 build diff it=%d cn=%lu bn=%lu\n", it, (unsigned long)cn, (unsigned long)bn);
            break;
        }

        memset(&pf, 0, sizeof(pf));
        bool cp = lp_parse(cfr, (uint16_t)cn, &pf);
        uint8_t bver = 0, btyp = 0, bsrc = 0, bdst = 0;
        uint16_t bseq = 0;
        uint32_t bp = blood_lp_parse(cfr, cn, &bver, &btyp, &bsrc, &bdst, &bseq, bd, sizeof(bd));
        if (cp != (bp == 1u) || bver != pf.ver || btyp != pf.type || bsrc != pf.src ||
            bdst != pf.dst || bseq != pf.seq || memcmp(bd, pf.data, len) != 0) {
            ok = 0;
            printf("M7 parse diff it=%d cp=%d bp=%lu\n", it, (int)cp, (unsigned long)bp);
            break;
        }

        /* 损坏帧：两实现都必须拒绝 */
        uint8_t bad[80];
        memcpy(bad, cfr, cn);
        bad[0] ^= 0xFFu;                                   /* SOF 错 */
        if (lp_parse(bad, (uint16_t)cn, &pf) || blood_lp_parse(bad, cn, &bver, &btyp, &bsrc, &bdst, &bseq, bd, sizeof(bd))) ok = 0;
        memcpy(bad, cfr, cn);
        bad[1] = 0x20u;                                    /* VER=2 */
        if (lp_parse(bad, (uint16_t)cn, &pf) || blood_lp_parse(bad, cn, &bver, &btyp, &bsrc, &bdst, &bseq, bd, sizeof(bd))) ok = 0;
        memcpy(bad, cfr, cn);
        bad[6] = 65u;                                      /* len > 64 */
        if (lp_parse(bad, (uint16_t)cn, &pf) || blood_lp_parse(bad, cn, &bver, &btyp, &bsrc, &bdst, &bseq, bd, sizeof(bd))) ok = 0;
        memcpy(bad, cfr, cn);
        if (len < 64) { bad[6] = (uint8_t)(len + 1u); }    /* 长度不等式 */
        else { bad[6] = 63u; }
        if (lp_parse(bad, (uint16_t)cn, &pf) || blood_lp_parse(bad, cn, &bver, &btyp, &bsrc, &bdst, &bseq, bd, sizeof(bd))) ok = 0;
        memcpy(bad, cfr, cn);
        bad[cn - 1] ^= 0x01u;                              /* CRC 错 */
        if (lp_parse(bad, (uint16_t)cn, &pf) || blood_lp_parse(bad, cn, &bver, &btyp, &bsrc, &bdst, &bseq, bd, sizeof(bd))) ok = 0;
        if (cn > LP_MIN_FRAME) {
            if (lp_parse(cfr, (uint16_t)(cn - 1u), &pf) ||
                blood_lp_parse(cfr, cn - 1u, &bver, &btyp, &bsrc, &bdst, &bseq, bd, sizeof(bd))) ok = 0;
        }
    }
    ck(ok, "m7_build_parse_diff", 0, 0);

    /* seq_newer 回绕语义（(int16_t)(a-b) > 0） */
    struct { uint16_t a, b; uint8_t exp; } sv[] = {
        { 0x0000, 0x0000, 0 }, { 0x0001, 0x0000, 1 }, { 0x0000, 0x0001, 0 },
        { 0xFFFF, 0xFFFE, 1 }, { 0xFFFE, 0xFFFF, 0 }, { 0x0000, 0xFFFF, 1 },
        { 0xFFFF, 0x0000, 0 }, { 0x7FFF, 0x0000, 1 }, { 0x8000, 0x0000, 0 },
        { 0x8000, 0x7FFF, 1 }, { 0x7FFF, 0x8000, 0 }, { 0x0009, 0x0007, 1 },
        { 0x0007, 0x0009, 0 }, { 0x0000, 0x8000, 0 }, { 0x0000, 0x7FFF, 0 },
    };
    int sv_ok = 1;
    for (size_t i = 0; i < sizeof(sv) / sizeof(sv[0]); i++) {
        uint8_t got = blood_lp_seq_newer(sv[i].a, sv[i].b);
        uint8_t exp_ref = lp_seq_newer(sv[i].a, sv[i].b) ? 1u : 0u;
        if (got != sv[i].exp || got != exp_ref) {
            sv_ok = 0;
            printf("M7 seq_newer mismatch #%u a=%u b=%u got=%u exp=%u cref=%u\n",
                   (unsigned)i, sv[i].a, sv[i].b, got, sv[i].exp, exp_ref);
        }
    }
    ck(sv_ok, "m7_seq_newer_wrap", 0, 0);

    /* to_hex / from_hex：边界 cap（含 NUL 位）、奇数长、非法字符、大小写 */
    int hex_ok = 1;
    const uint32_t hl[] = { 0, 1, 9, 64 };
    for (size_t k = 0; k < sizeof(hl) / sizeof(hl[0]); k++) {
        uint32_t n = hl[k];
        for (uint32_t i = 0; i < n; i++) data[i] = (uint8_t)(i * 11 + 5);
        uint8_t bo[200];
        char co[200];
        /* 恰好 cap = 2n+1：两边都成功且一致 */
        memset(bo, 0xEE, sizeof(bo));
        memset(co, 0xEE, sizeof(co));
        uint32_t bn = blood_lp_to_hex(data, n, bo, 2u * n + 1u);
        uint16_t cn2 = lp_to_hex(data, (uint16_t)n, co, (uint16_t)(2u * n + 1u));
        if (bn != cn2 || bn != 2u * n || memcmp(bo, co, bn) != 0) {
            hex_ok = 0;
            printf("M7 to_hex n=%lu bn=%lu cn=%u memcmp=%d bo[0]=%02x co[0]=%02x\n",
                   (unsigned long)n, (unsigned long)bn, (unsigned)cn2,
                   bn ? memcmp(bo, co, bn) : -99,
                   bn ? bo[0] : 0, bn ? (uint8_t)co[0] : 0);
        }
        /* cap = 2n（缺 NUL 位）：两边都拒绝 */
        bn = blood_lp_to_hex(data, n, bo, 2u * n);
        cn2 = lp_to_hex(data, (uint16_t)n, co, (uint16_t)(2u * n));
        if (bn != 0 || cn2 != 0) hex_ok = 0;
        /* from_hex：大写/小写混合回转 */
        if (n > 0) {
            uint8_t rt[80];
            uint32_t chars = 2u * n;
            memcpy(bo, co, chars); /* co 由 lp_to_hex 生成（大写） */
            if (bo[1] >= 'A' && bo[1] <= 'F') bo[1] = (uint8_t)(bo[1] + 32); /* 改小写 */
            bn = blood_lp_from_hex(bo, chars, rt, sizeof(rt));
            uint16_t cn3 = lp_from_hex((const char *)bo, (uint16_t)chars, rt, (uint16_t)sizeof(rt));
            if (bn == 0) {
                hex_ok = 0;
                printf("M7 from_hex n=%lu chars=%lu bn=%lu cn3=%u bo[0]=%02x bo[1]=%02x\n",
                       (unsigned long)n, (unsigned long)chars, (unsigned long)bn,
                       (unsigned)cn3, bo[0], bo[1]);
            }
            /* 奇数长拒绝 */
            if (blood_lp_from_hex(bo, chars - 1u, rt, sizeof(rt)) != 0) {
                hex_ok = 0;
                printf("M7 from_hex odd accepted n=%lu\n", (unsigned long)n);
            }
            /* 非法字符拒绝 */
            bo[0] = 'G';
            if (blood_lp_from_hex(bo, chars, rt, sizeof(rt)) != 0) {
                hex_ok = 0;
                printf("M7 from_hex 'G' accepted n=%lu\n", (unsigned long)n);
            }
        }
    }
    ck(hex_ok, "m7_hex_boundary", 0, 0);
}

/* M7.1.4：ABBA 交错基准 + 多载荷 + CRC 变体差分/计时（审计建议落地）。
 * - C/Blood 交替测量（ABBA 顺序），多轮取中位数，消除漂移与缓存序效应；
 * - 载荷 8/16/32/64B；
 * - parse 计时循环内校验解析字段（防 DCE + 结果正确性绑定）；
 * - CRC 变体（逐位/无分支/16 项半字节表）差分 + 同口径计时。 */
static int u32_cmp(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static uint32_t median32(uint32_t *v, int n)
{
    qsort(v, (size_t)n, sizeof(uint32_t), u32_cmp);
    return v[n / 2];
}

static void test_lproto_perf71(void)
{
    /* 变体差分：1200 帧伪随机载荷，三种实现与 C 参照逐帧比对 */
    uint8_t data[64];
    uint32_t seed = 0x71F00D;
    int diff_ok = 1, parse_ok = 1;
    for (int f = 0; f < 1200 && diff_ok; f++) {
        uint16_t len = (uint16_t)(8 + (seed >> 8) % 57u); /* 8..64 */
        for (uint16_t i = 0; i < len; i++) {
            seed = seed * 1664525u + 1013904223u;
            data[i] = (uint8_t)(seed >> 16);
        }
        uint32_t c = lp_crc16(data, len);
        uint32_t b0 = blood_lp_crc16(data, len);
        uint32_t b1 = blood_lp_crc16_br(data, len);
        uint32_t b2 = blood_lp_crc16_tbl4(data, len);
        if (c != b0 || c != b1 || c != b2) {
            printf("M7.1 crc diff len=%u c=%04x b=%04x/%04x/%04x\n",
                   (unsigned)len, (unsigned)c, (unsigned)b0, (unsigned)b1, (unsigned)b2);
            diff_ok = 0;
        }
    }
    ck(diff_ok, "m71_crc_variants_diff", diff_ok, 0);

    /* 变体交错计时（M7.1.4.3）：6 轮，每轮各实现等次数执行，输出 ns/op 中位数。 */
    for (int i = 0; i < 64; i++) data[i] = (uint8_t)(i * 3 + 1);
    const int N = 20000;
    const int ROUNDS = 6;
    uint32_t v_c[ROUNDS], v_act[ROUNDS], v_bit[ROUNDS], v_br[ROUNDS], v_tbl[ROUNDS];
    uint32_t sc = 0, s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    for (int r = 0; r < ROUNDS; r++) {
        int64_t t0, t1;
        t0 = esp_timer_get_time();
        for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; sc += lp_crc16(data, 64); }
        t1 = esp_timer_get_time(); v_c[r]   = (uint32_t)((t1 - t0) * 1000 / N);
        t0 = esp_timer_get_time();
        for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; s0 += blood_lp_crc16(data, 64); }
        t1 = esp_timer_get_time(); v_act[r] = (uint32_t)((t1 - t0) * 1000 / N);
        t0 = esp_timer_get_time();
        for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; s1 += blood_lp_crc16_bit(data, 64); }
        t1 = esp_timer_get_time(); v_bit[r] = (uint32_t)((t1 - t0) * 1000 / N);
        t0 = esp_timer_get_time();
        for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; s2 += blood_lp_crc16_br(data, 64); }
        t1 = esp_timer_get_time(); v_br[r]  = (uint32_t)((t1 - t0) * 1000 / N);
        t0 = esp_timer_get_time();
        for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; s3 += blood_lp_crc16_tbl4(data, 64); }
        t1 = esp_timer_get_time(); v_tbl[r] = (uint32_t)((t1 - t0) * 1000 / N);
    }
    printf("PERF71 variant64 ns/op (median x%d): C=%u active(tbl4)=%u bitref=%u br(rejected)=%u tbl4dup=%u\n",
           ROUNDS, (unsigned)median32(v_c, ROUNDS), (unsigned)median32(v_act, ROUNDS),
           (unsigned)median32(v_bit, ROUNDS), (unsigned)median32(v_br, ROUNDS),
           (unsigned)median32(v_tbl, ROUNDS));
    ck(sc == s0 && s0 == s1 && s1 == s2 && s2 == s3, "m71_variant_sinks_equal",
       (int)(sc == s0 && s0 == s1 && s1 == s2 && s2 == s3), 0);

    /* ABBA 严格五时间点：t0=C1起 t1=C1止/B1起 t2=B1止/B2起 t3=B2止/C2起 t4=C2止
     * C_avg = ((t1-t0)+(t4-t3))*1000/(2N) ns/op
     * B_avg = ((t2-t1)+(t3-t2))*1000/(2N) ns/op
     * （M7.1.4.1 修正：旧代码漏了 t4，把 Blood2 误算进 C 侧！） */
    static const uint16_t lens[4] = {8, 16, 32, 64};
    for (int li = 0; li < 4; li++) {
        uint16_t len = lens[li];
        uint32_t mc[ROUNDS], mb[ROUNDS];
        uint32_t kc = 0, kb = 0;
        for (int r = 0; r < ROUNDS; r++) {
            int64_t t0, t1, t2, t3, t4;
            t0 = esp_timer_get_time();
            for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; kc += lp_crc16(data, len); }
            t1 = esp_timer_get_time();
            for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; kb += blood_lp_crc16(data, len); }
            t2 = esp_timer_get_time();
            for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; kb += blood_lp_crc16(data, len); }
            t3 = esp_timer_get_time();
            for (int i = 0; i < N; i++) { data[0] = (uint8_t)i; kc += lp_crc16(data, len); }
            t4 = esp_timer_get_time();
            mc[r] = (uint32_t)(((t1 - t0) + (t4 - t3)) * 1000 / (2 * N));
            mb[r] = (uint32_t)(((t2 - t1) + (t3 - t2)) * 1000 / (2 * N));
        }
        printf("PERF71 ABBA crc%u ns/op: C_med=%u Blood_med=%u\n",
               (unsigned)len, (unsigned)median32(mc, ROUNDS), (unsigned)median32(mb, ROUNDS));
        ck(kc == kb, "m71_abba_sink_equal", (int)(kc == kb), (int)kc);
    }

    /* build64 ABBA（五时间点，ns/op） */
    uint8_t frame[80];
    lp_frame_t pf;
    const int NB = 5000;
    uint32_t kbc = 0, kbb = 0;
    uint32_t bpc[ROUNDS], bpb[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        int64_t t0, t1, t2, t3, t4;
        t0 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) kbc += lp_build(frame, sizeof(frame), 1, 2, 3, (uint16_t)i, data, 64);
        t1 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) kbb += blood_lp_build(1, 2, 3, (uint16_t)i, data, 64, frame, sizeof(frame));
        t2 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) kbb += blood_lp_build(1, 2, 3, (uint16_t)i, data, 64, frame, sizeof(frame));
        t3 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) kbc += lp_build(frame, sizeof(frame), 1, 2, 3, (uint16_t)i, data, 64);
        t4 = esp_timer_get_time();
        bpc[r] = (uint32_t)(((t1 - t0) + (t4 - t3)) * 1000 / (2 * NB));
        bpb[r] = (uint32_t)(((t2 - t1) + (t3 - t2)) * 1000 / (2 * NB));
    }
    printf("PERF71 ABBA build64 ns/op: C_med=%u Blood_med=%u\n",
           (unsigned)median32(bpc, ROUNDS), (unsigned)median32(bpb, ROUNDS));
    ck(kbc == kbb, "m71_build_sink_equal", (int)(kbc == kbb), (int)kbc);

    /* parse64 ABBA（M7.1.4.2）：两侧都在计时循环内校验返回值+字段，绑定正确性 */
    (void)lp_build(frame, sizeof(frame), 1, 2, 3, 0x1234, data, 64);
    uint32_t kpc = 0, kpb = 0, p_ok = 1;
    uint32_t ppc[ROUNDS], ppb[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        int64_t t0, t1, t2, t3, t4;
        t0 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) {
            if (!lp_parse(frame, 73u, &pf) || pf.ver != 1 || pf.type != 1 ||
                pf.src != 2 || pf.dst != 3 || pf.seq != 0x1234 || pf.len != 64) p_ok = 0;
            kpc += pf.seq + pf.data[0];
        }
        t1 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) {
            uint8_t v = 0, ty = 0, sr = 0, ds = 0;
            uint16_t sq = 0;
            uint32_t n = blood_lp_parse(frame, 73u, &v, &ty, &sr, &ds, &sq, data, sizeof(data));
            if (n != 1u || v != 1 || ty != 1 || sr != 2 || ds != 3 || sq != 0x1234) p_ok = 0;
            kpb += sq + data[0];
        }
        t2 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) {
            uint8_t v = 0, ty = 0, sr = 0, ds = 0;
            uint16_t sq = 0;
            uint32_t n = blood_lp_parse(frame, 73u, &v, &ty, &sr, &ds, &sq, data, sizeof(data));
            if (n != 1u || v != 1 || ty != 1 || sr != 2 || ds != 3 || sq != 0x1234) p_ok = 0;
            kpb += sq + data[0];
        }
        t3 = esp_timer_get_time();
        for (int i = 0; i < NB; i++) {
            if (!lp_parse(frame, 73u, &pf) || pf.ver != 1 || pf.type != 1 ||
                pf.src != 2 || pf.dst != 3 || pf.seq != 0x1234 || pf.len != 64) p_ok = 0;
            kpc += pf.seq + pf.data[0];
        }
        t4 = esp_timer_get_time();
        ppc[r] = (uint32_t)(((t1 - t0) + (t4 - t3)) * 1000 / (2 * NB));
        ppb[r] = (uint32_t)(((t2 - t1) + (t3 - t2)) * 1000 / (2 * NB));
    }
    printf("PERF71 ABBA parse64 ns/op: C_med=%u Blood_med=%u\n",
           (unsigned)median32(ppc, ROUNDS), (unsigned)median32(ppb, ROUNDS));
    ck(p_ok && kpc == kpb, "m71_parse_abba_ok", (int)(p_ok && kpc == kpb), (int)kpc);
    (void)parse_ok;
}

/* M7 公平性能对比：C 参照 lora_proto.c 在本测试工程内以 -O2 编译（见 CMakeLists），
 * Blood 对象同为 esp-clang -O2。 */
static void test_lproto_perf(void)
{
    uint8_t data[64], frame[80];
    for (int i = 0; i < 64; i++) data[i] = (uint8_t)(i * 3 + 1);
    uint32_t sink_c = 0, sink_b = 0;

    const int N_CRC = 20000;
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < N_CRC; i++) { data[0] = (uint8_t)i; sink_c += lp_crc16(data, 64); }
    int64_t t1 = esp_timer_get_time();
    for (int i = 0; i < N_CRC; i++) { data[0] = (uint8_t)i; sink_b += blood_lp_crc16(data, 64); }
    int64_t t2 = esp_timer_get_time();
    printf("PERF crc64 x%d: C(-O2)=%lld us/iter Blood=%lld us/iter (sink %lu/%lu)\n",
           N_CRC, (long long)((t1 - t0) / N_CRC), (long long)((t2 - t1) / N_CRC),
           (unsigned long)sink_c, (unsigned long)sink_b);
    ck(sink_c == sink_b, "perf_crc_equal", sink_c, sink_b);

    const int N_BUILD = 5000;
    t0 = esp_timer_get_time();
    for (int i = 0; i < N_BUILD; i++) {
        sink_c += lp_build(frame, sizeof(frame), 1, 2, 3, (uint16_t)i, data, 64);
    }
    t1 = esp_timer_get_time();
    for (int i = 0; i < N_BUILD; i++) {
        sink_b += blood_lp_build(1, 2, 3, (uint16_t)i, data, 64, frame, sizeof(frame));
    }
    t2 = esp_timer_get_time();
    printf("PERF build64 x%d: C(-O2)=%lld us/iter Blood=%lld us/iter\n",
           N_BUILD, (long long)((t1 - t0) / N_BUILD), (long long)((t2 - t1) / N_BUILD));
    ck(sink_c != 0 && sink_c == sink_b, "perf_build_equal", sink_c, sink_b);

    lp_frame_t pf;
    t0 = esp_timer_get_time();
    for (int i = 0; i < N_BUILD; i++) {
        (void)lp_parse(frame, (uint16_t)sizeof(frame) * 0u + 73u, &pf);
    }
    t1 = esp_timer_get_time();
    uint8_t bv = 0, bt = 0, bs = 0, bd2 = 0;
    uint16_t bq = 0;
    t2 = 0;
    int64_t t3;
    (void)t2;
    for (int i = 0; i < N_BUILD; i++) {
        sink_b += blood_lp_parse(frame, 73u, &bv, &bt, &bs, &bd2, &bq, data, sizeof(data));
    }
    t3 = esp_timer_get_time();
    printf("PERF parse64 x%d: C(-O2)=%lld us/iter Blood=%lld us/iter\n",
           N_BUILD, (long long)((t1 - t0) / N_BUILD), (long long)((t3 - t1) / N_BUILD));
}

/* ══════════════════════════════════════════════════════════════════════════
 * Map 与 std.sys 验证
 * ══════════════════════════════════════════════════════════════════════════ */
typedef struct { uint32_t x; } m_u32_arg_t;
static int wrap_map_probe(void *arg)      { return (int)blood_map_probe(((m_u32_arg_t *)arg)->x); }
static int wrap_map_update(void *arg)     { (void)arg; return (int)blood_map_update_probe(); }
static int wrap_map_remove(void *arg)     { return (int)blood_map_remove_probe(((m_u32_arg_t *)arg)->x); }
static int wrap_map_reinsert(void *arg)   { return (int)blood_map_reinsert_probe(((m_u32_arg_t *)arg)->x); }
static int wrap_map_grow(void *arg)       { return (int)blood_map_grow_probe(((m_u32_arg_t *)arg)->x); }
static int wrap_map_delete_all(void *arg) { return (int)blood_map_delete_all_probe(((m_u32_arg_t *)arg)->x); }
static int wrap_map_full(void *arg)       { (void)arg; return (int)blood_map_full_probe(); }
static int wrap_map_collide(void *arg)    { (void)arg; return (int)blood_map_collide_probe(); }

static uint64_t map_probe_model(uint32_t n)
{
    uint64_t sum = 0;
    for (uint64_t i = 0; i < n; i++) sum += i * 7u;
    for (uint64_t i = 0; i < n; i += 2u) sum += i * 7u; /* 删除偶数键返还值 */
    uint64_t len_after = n - (n + 1u) / 2u;
    sum += len_after * 3u;
    if (n >= 2u) sum += 1u;  /* contains(1) */
    if (n == 0u) sum += 7u;  /* contains(0) 为真（空表） */
    return sum;
}

static void map_check(blood_bridge_fn_t fn, void *arg, const char *what, uint32_t exp)
{
    blood_bridge_trap_info_t ti;
    int32_t got = blood_bridge_call(fn, arg, &ti);
    if (ti.trapped) {
        printf("MAP %s TRAPPED kind=%d\n", what, ti.trap_kind);
        ck(0, what, (uint32_t)got, exp);
        return;
    }
    ck((uint32_t)got == exp, what, (uint32_t)got, exp);
}

/* 语义矩阵：全部计入 ck（std.Map 已正式修复，不再有 known-fail 豁免）。 */
static void test_map_matrix(void)
{
    map_check(wrap_map_update, NULL, "map_update", 1u | (200u << 4) | (1u << 16));
    {
        m_u32_arg_t a = { .x = 5 };
        /* l1=1 v1=11 r1=11 l2=0 v2=99(缺失哨兵) c2=0 */
        map_check(wrap_map_remove, &a, "map_remove_none",
                  1u | (11u << 4) | (11u << 12) | (99u << 24));
        /* l1=1 v1=33 l2=1 v2=44 c=1（删除后再插入 + 覆盖写仍保持 len=1） */
        map_check(wrap_map_reinsert, &a, "map_reinsert_overwrite",
                  1u | (33u << 4) | (1u << 12) | (44u << 16) | (1u << 24));
    }
    static const uint32_t gns[] = { 1, 2, 5, 64, 200, 500, 1000 };
    for (size_t k = 0; k < sizeof(gns) / sizeof(gns[0]); k++) {
        m_u32_arg_t a = { .x = gns[k] };
        map_check(wrap_map_grow, &a, "map_grow_zero_cap", 0);
    }
    static const uint32_t dns[] = { 1, 12, 13, 24, 25, 48, 49, 96, 200 };
    for (size_t k = 0; k < sizeof(dns) / sizeof(dns[0]); k++) {
        m_u32_arg_t a = { .x = dns[k] };
        map_check(wrap_map_delete_all, &a, "map_delete_all", 0);
    }
    map_check(wrap_map_full, NULL, "map_full_boundary", 0);
    map_check(wrap_map_collide, NULL, "map_collide", 0);
}

static void test_map_probes(void)
{
    static const uint32_t ns[] = { 1, 2, 5, 64, 200, 500, 1000 };
    for (size_t k = 0; k < sizeof(ns) / sizeof(ns[0]); k++) {
        m_u32_arg_t ma = { .x = ns[k] };
        blood_bridge_trap_info_t ti;
        int64_t got = blood_bridge_call(wrap_map_probe, &ma, &ti);
        uint64_t exp = map_probe_model(ns[k]);
        if (ti.trapped) {
            printf("MAP probe n=%lu TRAPPED kind=%d\n",
                   (unsigned long)ns[k], ti.trap_kind);
            ck(0, "map_probe", (uint32_t)got, (uint32_t)exp);
        } else {
            ck((uint64_t)got == exp, "map_probe", (uint32_t)got, (uint32_t)exp);
        }
    }
    test_map_matrix();
    /* 重复运行矩阵 + 堆平衡（分配释放必须回到原点，容忍分配器碎片 ±256B） */
    test_map_matrix();                 /* 预热（首次 grow 可能扩 arena 缓存） */
    size_t hb = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    for (int r = 0; r < 3; r++) test_map_matrix();
    size_t ha = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    int64_t hd = (int64_t)ha - (int64_t)hb;
    printf("MAP heap balance: free before=%u after=%u delta=%" PRId64 "\n",
           (unsigned)hb, (unsigned)ha, hd);
    ck(hd >= -256 && hd <= 256, "map_heap_balance", (uint32_t)hb, (uint32_t)ha);
    printf("MAP verdict: %s（std.Map Xtensa 向量 icmp 定向修复回归）\n",
           (s_fail == 0) ? "PASS" : "see fail count");
}

/* std.sys 验证（usleep / clock），独立统计 */
static void test_std_sys(void)
{
    /* std.sys.SleepSys：usleep 绑定 C usleep（IDF esp_libc，vTaskDelay 实现） */
    uint32_t tick0 = (uint32_t)xTaskGetTickCount();
    int32_t rc = blood_sys_usleep(60 * 1000); /* 60 ms */
    uint32_t tick1 = (uint32_t)xTaskGetTickCount();
    uint32_t dd = tick1 - tick0;
    printf("SYS usleep(60ms): rc=%ld tick_delta=%lu\n", (long)rc, (unsigned long)dd);
    ck(rc == 0 && dd >= 4u && dd <= 30u, "sys_usleep_ticks", dd, 6);

    /* std.sys.Clock：Live 层单调读数（单位由实现决定，验证严格递增与量级） */
    uint64_t k0 = blood_sys_clock_now();
    vTaskDelay(pdMS_TO_TICKS(100));
    uint64_t k1 = blood_sys_clock_now();
    uint64_t dclk = k1 - k0;
    printf("SYS clock now: %llu -> %llu (delta=%llu)\n",
           (unsigned long long)k0, (unsigned long long)k1, (unsigned long long)dclk);
    ck(k1 > k0, "sys_clock_monotonic", (uint32_t)k0, (uint32_t)k1);
}



/* ══════════════════════════════════════════════════════════════════════════
 * M8 影子集成完整演练（core1/p3 Executor 候选配置）
 *
 * 结构（审计既定）：
 *   帧「生产」（模拟真实 LoRa 输入）──复制──▶ 有界队列(非阻塞，满=旁路丢弃)
 *                                              │
 *                        C lora_proto（唯一权威，提交时算好期望值）
 *                                              │
 *                                   影子消费者任务 → Executor(core1,p3)
 *                                              │
 *                                     逐帧差分：build 字节/parse 字段/CRC
 *
 * Blood 不触碰任何真实发送链路；差分覆盖七类帧；同时保持产品同构实时任务
 * 运行并验证整拍无错过（M5.1.2 口径）。队列满丢弃只计数，不算差分失败。
 * ══════════════════════════════════════════════════════════════════════════ */
#define M8Q_LEN      8
#define M8_DRILL_MS  12000

typedef struct {
    /* 输入（生产者填，复制语义） */
    uint8_t data[64];
    uint32_t len;
    uint8_t type, src, dst;
    uint16_t seq;
    uint8_t cat;            /* 帧类别（0..6） */
    /* 线上帧（C 权威 build 产出，负向类已按 M8.0.1 修正构造） */
    uint32_t c_frame_len;   /* build 输出长度（0 = build 拒绝） */
    uint32_t wire_n;        /* 交给 parse 的「线上长度」（截断类 = c_frame_len-1） */
    uint8_t c_frame[80];
    /* Blood 输出（Executor 任务里由垫片函数填） */
    uint32_t b_frame_len;   /* Blood build 返回长度（闭环用） */
    uint8_t b_frame[80];
    /* parse(c_frame@wire_n) 字段 */
    uint8_t pver, ptyp, psrc, pdst;
    uint16_t pseq;
    uint8_t ppd[64];
    /* parse(b_frame@b_frame_len) 字段（闭环） */
    uint8_t qver, qtyp, qsrc, qdst;
    uint16_t qseq;
    uint8_t qpd[64];
} m8_job_t;

static int job_m8_build(void *arg)
{
    m8_job_t *j = (m8_job_t *)arg;
    uint32_t n = blood_lp_build(j->type, j->src, j->dst, j->seq,
                                j->data, j->len, j->b_frame, sizeof(j->b_frame));
    j->b_frame_len = n; /* 保存实际返回长度（P2-1 闭环） */
    return (int)n;
}

/* 解析两个方向（P2-1）：bit0 = parse(c_frame@wire_n)，bit1 = parse(b_frame@b_frame_len)。
 * 两方向都解析到独立字段组，供消费者差分。 */
static int job_m8_parse(void *arg)
{
    m8_job_t *j = (m8_job_t *)arg;
    int r = 0;
    r |= blood_lp_parse(j->c_frame, (uint16_t)j->wire_n, &j->pver, &j->ptyp,
                        &j->psrc, &j->pdst, &j->pseq, j->ppd, sizeof(j->ppd)) ? 1 : 0;
    r |= blood_lp_parse(j->b_frame, (uint16_t)j->b_frame_len, &j->qver, &j->qtyp,
                        &j->qsrc, &j->qdst, &j->qseq, j->qpd, sizeof(j->qpd)) ? 2 : 0;
    return r;
}

typedef struct {
    uint32_t produced, dropped;
    uint32_t diff_ok, diff_fail;
    uint32_t null_from_free;
    uint32_t null_from_work;
    uint32_t free_send_fail;
    TaskHandle_t owner;
    EventGroupHandle_t stop;
} m8_ctx_t;

static QueueHandle_t s_m8q, s_m8q_free;
static m8_job_t s_m8_pool[M8Q_LEN + 4];
static int prefilled;          /* M8.0.2：预填充计数提为文件级，供汇总门禁 */
static int m8_prefill_bad;     /* 预填充回读校验失败数 */
static m8_ctx_t s_m8;

/* 影子消费者：队列 → Executor(build+parse) → 与 C 权威逐字段差分 */
static void m8_consumer_task(void *arg)
{
    (void)arg;
    m8_job_t *j = NULL;
    for (;;) {
        if (xQueueReceive(s_m8q, &j, pdMS_TO_TICKS(100)) != pdTRUE) {
            if (xEventGroupGetBits(s_m8.stop)) break;
            continue;
        }
        if (j == NULL) {
            s_m8.null_from_work++;
            if (s_m8.null_from_work <= 3)
                printf("M8: NULL from WORK queue (x%lu)\n",
                       (unsigned long)s_m8.null_from_work);
            continue;
        }
        blood_bridge_trap_info_t ti;
        int ok = 0;
        int bl = blood_executor_run(job_m8_build, j, &ti);   /* 写 b_frame/b_frame_len */
        int pr = blood_executor_run(job_m8_parse, j, &ti);   /* 双向 parse，写 p系/q系 字段 */
        if (ti.trapped == 0) {
            /* ── C 权威实时 parse（同一线上帧、同一线上长度）── */
            lp_frame_t cpf;
            memset(&cpf, 0, sizeof(cpf));
            bool cok = lp_parse(j->c_frame, (uint16_t)j->wire_n, &cpf);
            bool bok = (pr & 1) != 0;   /* Blood parse(c_frame@wire_n) */
            bool expect = (j->cat <= 2); /* M8.0.2：类别预期——0..2 必收，3..6 必拒 */
            /* 差分①：两侧结论一致，且都符合类别预期（防 C/Blood 同错互证） */
            ok = (cok == expect) && (bok == expect);
            if (ok && cok) {
                ok = (j->pver == cpf.ver && j->ptyp == cpf.type &&
                      j->psrc == cpf.src && j->pdst == cpf.dst &&
                      j->pseq == cpf.seq && memcmp(j->ppd, cpf.data, cpf.len) == 0);
            }
            /* 差分②：合法类目下 Blood build 与 C build 逐字节一致 */
            if (ok && j->cat <= 2) {
                ok = ((uint32_t)bl == j->c_frame_len && bl > 0 &&
                      memcmp(j->b_frame, j->c_frame, (size_t)bl) == 0);
            }
            /* 差分③（P2-1 闭环）：合法类目下 Blood parse(自己的 b_frame) 必须成功
             * 且字段与 C parse 一致 */
            if (ok && j->cat <= 2) {
                ok = ((pr & 2) != 0 && j->qver == cpf.ver && j->qtyp == cpf.type &&
                      j->qsrc == cpf.src && j->qdst == cpf.dst &&
                      j->qseq == cpf.seq && memcmp(j->qpd, cpf.data, cpf.len) == 0);
            }
        }
        if (ok) s_m8.diff_ok++; else s_m8.diff_fail++;
        {
            uint32_t done_n = s_m8.diff_ok + s_m8.diff_fail;
            if (done_n <= 12 || done_n % 100 == 0)
                printf("M8: job#%lu cat=%u trapped=%d pr=%d ok=%d "
                       "(ok=%lu fail=%lu drop=%lu)\n",
                       (unsigned long)done_n, (unsigned)j->cat,
                       ti.trapped, pr, ok,
                       (unsigned long)s_m8.diff_ok, (unsigned long)s_m8.diff_fail,
                       (unsigned long)s_m8.dropped);
        }
        if (xQueueSend(s_m8q_free, &j, 0) != pdTRUE) {
            s_m8.free_send_fail++; /* 归还失败=池资源悄悄丢失，汇总门禁拦截 */
        }
        if (s_m8.null_from_work == 0 && s_m8.diff_ok + s_m8.diff_fail <= 3)
            printf("M8: consumer job ptr=%p diff_ok=%lu\n", (void *)j,
                   (unsigned long)s_m8.diff_ok);
    }
    xTaskNotifyGive(s_m8.owner);
    vTaskDelete(NULL);
}

/* 生产者：七类帧循环，C 权威先算期望，非阻塞投递（满=丢弃计数） */
static void m8_producer_task(void *arg)
{
    (void)arg;
    uint32_t st = 0xC0FFEE00u;
    int64_t t0 = esp_timer_get_time();
    uint32_t cat = 0;
    while (!(xEventGroupGetBits(s_m8.stop)) &&
           esp_timer_get_time() - t0 < M8_DRILL_MS * 1000ll) {
        m8_job_t *j = NULL;
        if (xQueueReceive(s_m8q_free, &j, 0) != pdTRUE) { vTaskDelay(1); continue; }
        if (j == NULL) {
            s_m8.null_from_free++;
            if (s_m8.null_from_free <= 3)
                printf("M8: NULL from free queue (x%lu)\n", (unsigned long)s_m8.null_from_free);
            continue;
        }
        memset(j, 0, sizeof(*j));
        /* 帧类别循环：0 正常 1 最大载荷 2 空载荷 3 ver错 4 CRC错 5 截断 6 非法LEN */
        st = st * 1664525u + 1013904223u;
        j->type = (uint8_t)(1u + ((st >> 8) % 3u));
        j->src = (uint8_t)(st >> 13);
        j->dst = (uint8_t)(st >> 21);
        j->seq = (uint16_t)(st >> 5);
        switch (cat % 7) {
        case 1: j->len = 64; break;                    /* 最大载荷 */
        case 2: j->len = 0; break;                     /* 空载荷 */
        case 5:
            /* 截断类必须带实际载荷：保证 wire_n-1 仍 ≥ LP_MIN_FRAME，
             * 专门验证严格长度等式而非最小长度拦截 */
            j->len = (uint8_t)(1u + (st % 40u)); break;
        case 3: case 4: case 6:
            j->len = (uint8_t)(st % 40u); break;       /* 损坏/非法也带载荷 */
        default: j->len = (uint8_t)(st % 65u); break;  /* 正常随机 */
        }
        for (uint32_t i = 0; i < j->len; i++) {
            st = st * 1664525u + 1013904223u;
            j->data[i] = (uint8_t)(st >> 24);
        }
        j->cat = (uint8_t)(cat % 7);
        /* ── C 权威 build（M8.0.1：负向类全部真实构造，构建后改字节并重算 CRC）── */
        j->c_frame_len = lp_build(j->c_frame, sizeof(j->c_frame), j->type, j->src,
                                  j->dst, j->seq, j->data, (uint8_t)j->len);
        j->wire_n = j->c_frame_len;
        switch (j->cat) {
        case 3: { /* VER 错：改 VT 高四位（版本字段），CRC 重算 ⇒ 仅版本非法 */
            if (j->c_frame_len >= LP_HDR_LEN + LP_CRC_LEN) {
                j->c_frame[1] ^= 0x10u;
                uint16_t c = lp_crc16(j->c_frame,
                                      (uint16_t)(j->c_frame_len - LP_CRC_LEN));
                j->c_frame[j->c_frame_len - 2] = (uint8_t)(c & 0xFFu);
                j->c_frame[j->c_frame_len - 1] = (uint8_t)(c >> 8);
            }
            break;
        }
        case 4: { /* CRC 错：破坏 CRC 首字节 */
            if (j->c_frame_len >= LP_CRC_LEN) j->c_frame[j->c_frame_len - 2] ^= 0xFFu;
            break;
        }
        case 5: { /* 截断：帧本身合法，线上长度 -1 ⇒ 严格等式校验拒绝 */
            if (j->wire_n >= LP_MIN_FRAME) j->wire_n -= 1;
            break;
        }
        case 6: {
            /* 非法 LEN（M8.0.2 真·自洽向量）：手工构造 65B 载荷帧——
             * LEN=65（>LP_MAX_DATA）、wire_n=HDR+65+CRC、CRC 对头部+完整 65B
             * 载荷重算 ⇒ 除 LEN 超限外帧结构与 CRC 均正确，隔离 LEN 上限检查。 */
            uint32_t plen = 65u;
            if (sizeof(j->c_frame) >= LP_HDR_LEN + plen + LP_CRC_LEN) {
                for (uint32_t i = 0; i < plen; i++) j->c_frame[LP_HDR_LEN + i] = (uint8_t)(i * 7u + 1u);
                j->c_frame[6] = (uint8_t)plen;
                uint16_t c = lp_crc16(j->c_frame, (uint16_t)(LP_HDR_LEN + plen));
                j->c_frame[LP_HDR_LEN + plen] = (uint8_t)(c & 0xFFu);
                j->c_frame[LP_HDR_LEN + plen + 1] = (uint8_t)(c >> 8);
                j->c_frame_len = LP_HDR_LEN + plen + LP_CRC_LEN;
                j->wire_n = j->c_frame_len;
            }
            break;
        }
        default: break; /* 0 正常 / 1 最大载荷 / 2 空载荷：合法帧 */
        }
        if (s_m8.produced < 3)
            printf("M8: producer enqueue ptr=%p cat=%lu freeq_waiting=%lu\n",
                   (void *)j, (unsigned long)(cat % 7),
                   (unsigned long)uxQueueMessagesWaiting(s_m8q_free));
        if (xQueueSend(s_m8q, &j, 0) != pdTRUE) {
            s_m8.dropped++;
            if (xQueueSend(s_m8q_free, &j, 0) != pdTRUE) s_m8.free_send_fail++;
        } else {
            s_m8.produced++;
        }
        if (s_m8.produced % 200 == 0)
            printf("M8: producer heartbeat produced=%lu dropped=%lu\n",
                   (unsigned long)s_m8.produced, (unsigned long)s_m8.dropped);
        cat++;
        vTaskDelay(1);
    }
    /* P1-1：生产结束后广播停止；消费者先排空工作队列再退出 */
    xEventGroupSetBits(s_m8.stop, PT_STOP_BIT);
    xTaskNotifyGive(s_m8.owner);
    vTaskDelete(NULL);
}

static int test_m8_shadow_drill(void)
{
    int ok = 1;
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    printf("M8 DRILL: shadow pipeline via Executor(core1,p3), 12s, 7 frame categories\n");
    /* Executor 用候选配置 core1/p3 重建 */
    blood_executor_test_shutdown();
    blood_executor_test_set_sched(1, 3, 12288);
    ck(blood_executor_init() == 0, "m8_exec_init_p3", 0, 0);
    if (blood_executor_init() != 0) return 0;

    memset(&s_m8, 0, sizeof(s_m8));
    s_m8.owner = me;
    EventGroupHandle_t stop = xEventGroupCreate();
    ck(stop != NULL, "m8_stop_eg", 0, 0);
    if (!stop) return 0;
    s_m8.stop = stop;
    s_m8q = xQueueCreate(M8Q_LEN, sizeof(m8_job_t *));
    s_m8q_free = xQueueCreate(M8Q_LEN + 4, sizeof(m8_job_t *));
    if (!s_m8q || !s_m8q_free) {
        /* M8.0.3：部分创建失败也要闭环——成功创建的队列逐个删除，Executor 关停 */
        ck(0, "m8_q_create", (uint32_t)(s_m8q != NULL), (uint32_t)(s_m8q_free != NULL));
        if (s_m8q) { vQueueDelete(s_m8q); s_m8q = NULL; }
        if (s_m8q_free) { vQueueDelete(s_m8q_free); s_m8q_free = NULL; }
        vEventGroupDelete(stop); /* 尚无任务引用 EG，可安全删除 */
        blood_executor_test_shutdown();
        return 0;
    }
    prefilled = 0;
    m8_prefill_bad = 0;
    for (int i = 0; i < M8Q_LEN + 4; i++) {
        /* 🔴 xQueueSend 拷贝的是 pvItemToQueue 起始的 uxItemSize 字节：
         * 必须传「指针变量本身的地址」，不能直接传 &pool[i]（那是把
         * 结构体首 4 字节当指针入队——BSS 清零后即 NULL）。 */
        m8_job_t *p = &s_m8_pool[i];
        if (xQueueSend(s_m8q_free, &p, 0) == pdTRUE) prefilled++;
    }
    printf("M8 DRILL: pool prefilled=%d/%d pool_base=%p job_size=%u "
           "freeq=%p workq=%p waiting(free)=%lu\n",
           prefilled, M8Q_LEN + 4, (void *)s_m8_pool, (unsigned)sizeof(m8_job_t),
           (void *)s_m8q_free, (void *)s_m8q,
           (unsigned long)uxQueueMessagesWaiting(s_m8q_free));
    /* 预填充回读校验：FIFO 顺序收 12 个再原样放回，验证存储层 */
    {
        m8_job_t *pk;
        int bad = 0;
        for (int i = 0; i < M8Q_LEN + 4; i++) {
            if (xQueueReceive(s_m8q_free, &pk, 0) != pdTRUE) { bad++; m8_prefill_bad++; continue; }
            if (pk != &s_m8_pool[i]) {
                bad++; m8_prefill_bad++;
                if (bad <= 3)
                    printf("M8: prefill[%d] got %p expect %p\n", i,
                           (void *)pk, (void *)&s_m8_pool[i]);
            }
            xQueueSend(s_m8q_free, &pk, 0);
        }
        printf("M8 DRILL: prefill verify bad=%d waiting(free)=%lu\n",
               bad, (unsigned long)uxQueueMessagesWaiting(s_m8q_free));
        ck(bad == 0, "m8_prefill_verify", (uint32_t)bad, 0);
    }
    ck(prefilled == M8Q_LEN + 4, "m8_pool_prefill", (uint32_t)prefilled, M8Q_LEN + 4);

    /* 产品同构实时任务并行跑（M5.1.2 口径：整拍无错过） */
    static const pt_cfg_t pcfgs[] = {
        { "sensor", 1, 3, 8192, 50, 4000 },
        { "imu",    1, 2, 4096, 50, 1500 },
        { "gui",    1, 3, 4096, 33, 1200 },
    };
    static pt_ctx_t pt[3];
    memset((void *)pt, 0, sizeof(pt));
    for (int i = 0; i < 3; i++) {
        pt[i].cfg = &pcfgs[i]; pt[i].run_ms = M8_DRILL_MS; pt[i].owner = me; pt[i].stop = stop;
    }
    UBaseType_t tb = uxTaskGetNumberOfTasks();
    BaseType_t r = pdPASS;
    int created = 0; /* M8.0.2 P1：与 M512 同款安全清理协议 */
    for (int i = 0; i < 3 && r == pdPASS; i++) {
        r = xTaskCreatePinnedToCore(pt_task, pcfgs[i].name, pcfgs[i].stack,
                                    &pt[i], pcfgs[i].prio, NULL, pcfgs[i].core);
        if (r == pdPASS) created++;
    }
    if (r == pdPASS) {
        r = xTaskCreatePinnedToCore(m8_producer_task, "m8_prod", 4096, NULL, 3, NULL, 0);
        if (r == pdPASS) created++;
    }
    if (r == pdPASS) {
        r = xTaskCreatePinnedToCore(m8_consumer_task, "m8_cons", 6144, NULL, 3, NULL, 1);
        if (r == pdPASS) created++;
    }
    ck(r == pdPASS, "m8_tasks_create", (uint32_t)r, pdPASS);
    if (r != pdPASS) {
        /* 创建失败：广播停止 → 等齐已创建任务 → 才清理；等不齐保留现场 */
        xEventGroupSetBits(stop, PT_STOP_BIT);
        uint32_t d2 = 0;
        for (int w = 0; d2 < (uint32_t)created && w < 2000; w++)
            d2 += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        vTaskDelay(pdMS_TO_TICKS(60));
        ck(d2 == (uint32_t)created, "m8_fail_cleanup", d2, (uint32_t)created);
        if (d2 == (uint32_t)created) {
            vQueueDelete(s_m8q); s_m8q = NULL;
            vQueueDelete(s_m8q_free); s_m8q_free = NULL;
            vEventGroupDelete(stop);
            blood_executor_test_shutdown();
            /* 🔴 M8.0.4（审计 P1）：无论清理成功与否都不得进入正常验收路径——
             * 否则将访问已删除的队列句柄/EG（created=0 直接进统计；created>0
             * 时退出通知已被本分支消费，后续 dones 会假性超时并 SetBits 失效 EG）。 */
            return 0;
        } else {
            /* 🔴 fatal：等不齐 = 有已创建任务未确认退出，它们之后仍可能
             * xEventGroupGetBits(s_m8.stop)。保留全部仍可能被引用的资源
             * （队列/EG/Executor），绝不删除——与 M512 安全清理规则一致。 */
            printf("M8: fatal cleanup skipped (kept live resources: queues, "
                   "event group, executor)\n");
            ok = 0;
            return 0;
        }
    }

    /* P1-1：producer 正常结束即广播停止；消费者排空后退出 ⇒ dones 应自然到 5。
     * 45s 内未齐 = 退出协议缺陷，判定失败（不再允许 TIMEOUT 伪装 PASS）。 */
    uint32_t dones = 0;
    for (int w = 0; dones < (uint32_t)created && w < 900; w++)
        dones += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
    int exit_proto_ok = (dones == (uint32_t)created);
    if (dones < (uint32_t)created) { /* 超时取证：广播停止，仍等齐以便安全清理 */
        blood_executor_stats_t stx;
        blood_executor_get_stats(&stx);
        printf("M8 TIMEOUT(exit proto broken): produced=%lu dropped=%lu ok=%lu fail=%lu "
               "work_waiting=%lu free_waiting=%lu exec_done=%lu traps=%lu tasks=%lu\n",
               (unsigned long)s_m8.produced, (unsigned long)s_m8.dropped,
               (unsigned long)s_m8.diff_ok, (unsigned long)s_m8.diff_fail,
               (unsigned long)uxQueueMessagesWaiting(s_m8q),
               (unsigned long)uxQueueMessagesWaiting(s_m8q_free),
               (unsigned long)stx.jobs_done, (unsigned long)stx.traps,
               (unsigned long)uxTaskGetNumberOfTasks());
        xEventGroupSetBits(stop, PT_STOP_BIT);
        for (int w = 0; dones < (uint32_t)created && w < 600; w++)
            dones += ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
        ok = 0;
        if (dones < (uint32_t)created) {
            /* 🔴 fatal：仍有已创建任务未确认退出，不得删除任何仍可能被引用
             * 的资源（队列/EG/Executor 全保留），不进后续测试。 */
            printf("M8: fatal cleanup skipped (kept live resources: queues, "
                   "event group, executor)\n");
            return 0;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    int no_leak = (uxTaskGetNumberOfTasks() == tb);
    ck(no_leak, "m8_no_task_leak", (uint32_t)uxTaskGetNumberOfTasks(), (uint32_t)tb);
    if (!no_leak) ok = 0;

    uint32_t missed = pt[0].missed + pt[1].missed + pt[2].missed;
    blood_executor_stats_t st;
    blood_executor_get_stats(&st);
    printf("M8 DRILL: produced=%lu dropped=%lu diff_ok=%lu diff_fail=%lu "
           "missed=%lu exec_traps=%lu exec_failed=%lu stack_hwm=%lu\n",
           (unsigned long)s_m8.produced, (unsigned long)s_m8.dropped,
           (unsigned long)s_m8.diff_ok, (unsigned long)s_m8.diff_fail,
           (unsigned long)missed, (unsigned long)st.traps,
           (unsigned long)st.jobs_failed, (unsigned long)st.stack_hwm_bytes);
    char nm[32];
    snprintf(nm, sizeof(nm), "m8_done");
    ck(dones == 5, nm, dones, 5);
    snprintf(nm, sizeof(nm), "m8_no_leak");
    ck(no_leak, nm, 0, 0);
    snprintf(nm, sizeof(nm), "m8_diff_ok");
    /* 12s 演练吞吐实测 ~1200（生产节拍 1 job/tick） */
    ck(s_m8.diff_ok >= 1000 && s_m8.diff_fail == 0, nm, s_m8.diff_fail, 0);
    snprintf(nm, sizeof(nm), "m8_no_miss");
    ck(missed == 0, nm, missed, 0);            /* 影子旁路不干扰实时任务 */
    snprintf(nm, sizeof(nm), "m8_no_trap");
    ck(st.traps == 0 && st.jobs_failed == 0, nm, st.traps, 0);
    snprintf(nm, sizeof(nm), "m8_stack");
    ck(st.stack_hwm_bytes >= 1024, nm, st.stack_hwm_bytes, 1024);
    /* P1-3：全部硬门禁统一绑定；记账恒等式 produced = processed（dropped 独立计数） */
    int exit_ok = exit_proto_ok;                 /* 正常退出协议（非 TIMEOUT） */
    /* M8.0.2 记账恒等式：produced = processed（diff_ok+diff_fail），dropped 独立 */
    int acct_ok = (s_m8.diff_ok + s_m8.diff_fail == s_m8.produced);
    int no_drop = (s_m8.dropped == 0);           /* 本次演练目标是证明无丢帧 */
    int drained = (uxQueueMessagesWaiting(s_m8q) == 0);
    int free_restored = (uxQueueMessagesWaiting(s_m8q_free) == M8Q_LEN + 4);
    int no_null = (s_m8.null_from_free == 0 && s_m8.null_from_work == 0);
    int pool_ok = (prefilled == M8Q_LEN + 4) && (m8_prefill_bad == 0);
    int free_returns_ok = (s_m8.free_send_fail == 0); /* M8.0.3：真正进入 PASS 条件 */
    /* M8.0.3：free 队列指针完整性——取出全部，校验 = 12 个不同池地址且恰好各一次 */
    int ptr_ok = 1;
    {
        /* M8.0.4（审计 P2）：损坏指针不得做关系比较/指针减法——用 uintptr_t
         * 做地址范围与元素对齐校验，再以位图查重复；放回必须成功并复核数量。 */
        static bool seen_map[M8Q_LEN + 4];
        memset(seen_map, 0, sizeof(seen_map));
        uintptr_t base = (uintptr_t)&s_m8_pool[0];
        uintptr_t end = base + sizeof(s_m8_pool);
        size_t elem = sizeof(s_m8_pool[0]);
        for (int i = 0; i < M8Q_LEN + 4 && ptr_ok; i++) {
            m8_job_t *pv = NULL;
            if (xQueueReceive(s_m8q_free, &pv, 0) != pdTRUE) { ptr_ok = 0; break; }
            uintptr_t addr = (uintptr_t)pv;
            if (addr < base || addr >= end || (addr - base) % elem != 0u) {
                ptr_ok = 0;
            } else {
                size_t idx = (size_t)((addr - base) / elem);
                if (idx >= (size_t)(M8Q_LEN + 4) || seen_map[idx]) ptr_ok = 0;
                else seen_map[idx] = true;
            }
            if (xQueueSend(s_m8q_free, &pv, 0) != pdTRUE) ptr_ok = 0;
        }
        if (uxQueueMessagesWaiting(s_m8q_free) != (M8Q_LEN + 4)) ptr_ok = 0;
    }
    snprintf(nm, sizeof(nm), "m8_acct");
    ck(acct_ok, nm, (uint32_t)s_m8.produced,
       (uint32_t)(s_m8.diff_ok + s_m8.diff_fail));
    snprintf(nm, sizeof(nm), "m8_no_drop_drained_nonull");
    ck(no_drop && drained && free_restored && no_null && pool_ok &&
       free_returns_ok && ptr_ok,
       nm, (uint32_t)(s_m8.dropped * 100 + uxQueueMessagesWaiting(s_m8q) * 2 +
                      s_m8.null_from_free + s_m8.null_from_work +
                      s_m8.free_send_fail + (prefilled == M8Q_LEN + 4 ? 0 : 1) +
                      m8_prefill_bad + (ptr_ok ? 0 : 1)),
       0);
    if (!(exit_ok && acct_ok && no_drop && drained && free_restored &&
          no_null && pool_ok && free_returns_ok && ptr_ok)) ok = 0;
    ok = (ok && dones == 5 && no_leak && s_m8.diff_ok >= 1000 &&
          s_m8.diff_fail == 0 && missed == 0 && st.traps == 0 &&
          st.jobs_failed == 0 && st.stack_hwm_bytes >= 1024);
    printf("BLOOD_M8_DRILL_RESULT: %s (produced=%lu dropped=%lu diff_ok=%lu fail=%lu)\n",
           ok ? "PASS" : "FAIL", (unsigned long)s_m8.produced,
           (unsigned long)s_m8.dropped, (unsigned long)s_m8.diff_ok,
           (unsigned long)s_m8.diff_fail);

    vQueueDelete(s_m8q); s_m8q = NULL;
    vQueueDelete(s_m8q_free); s_m8q_free = NULL;
    vEventGroupDelete(stop);
    /* Executor 保持 core1/p3 候选配置运行（本次演练口径） */
    return ok;
}

void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(1000)); /* 等 USB 次级串口就绪 */
    const esp_app_desc_t *d = esp_app_get_description();
    printf("\n=== BLOOD M1/M2/M4/M5 TEST on ESP32-S3 (std + FreeRTOS) ===\n");
    esp_reset_reason_t boot_rr = esp_reset_reason();
    printf("reset_reason=%d/%s\n", (int)boot_rr, reset_name(boot_rr));
    printf("project=%s version=%s idf=%s\n", d->project_name, d->version, d->idf_ver);
    printf("app_elf_sha256=");
    for (int i = 0; i < 32; i++) printf("%02x", d->app_elf_sha256[i]);
    printf("\n");

    int p0 = s_pass, f0 = s_fail;
    test_malloc_alignment_diag();
    test_std_hex();
    test_std_crc_vec();
    test_heap_balance();
    test_rtos();
    int conc_ok = test_concurrent();
    test_tasks();
    test_callbacks();
    test_panic_unwind();
    int m2_pass = s_pass - p0, m2_fail = s_fail - f0;

    int p4 = s_pass, f4 = s_fail;
    test_alloc_contract();
    test_abi_contract();
    test_alloc_oom();
    int m4_pass = s_pass - p4, m4_fail = s_fail - f4;

    /* M6：trap 恢复专项（直接调用部分） */
    int p6 = s_pass, f6 = s_fail;
    test_m6_trap_recovery();
    int m6_pass = s_pass - p6, m6_fail = s_fail - f6;

    /* M7：lora_proto 全量 Blood 化差分 + 公平性能 */
    int p7 = s_pass, f7 = s_fail;
    test_lproto_full();
    test_lproto_perf();
    test_lproto_perf71();
    int m7_pass = s_pass - p7, m7_fail = s_fail - f7;

    /* std.sys（usleep/clock）与 std.Map（已知缺陷独立 verdict） */
    int pm = s_pass, fm = s_fail;
    test_map_probes();
    int map_pass = s_pass - pm, map_fail = s_fail - fm;
    int ps = s_pass, fs = s_fail;
    test_std_sys();
    int sys_pass = s_pass - ps, sys_fail = s_fail - fs;

    /* M5：Executor；M6 锁责任（需 Executor，统计归 M6） */
    int p5 = s_pass, f5 = s_fail;
    int exec_ok = test_executor();
    test_executor_e2e();
    int m5_pass = s_pass - p5, m5_fail = s_fail - f5;

    int p6b = s_pass, f6b = s_fail;
    int m6_lock_ok = test_m6_lock_duty();
    int m512_ok = test_executor_product_load();
    int m8_ok = test_m8_shadow_drill();
    m6_pass += s_pass - p6b;
    m6_fail += s_fail - f6b;

    printf("checks: pass=%d fail=%d\n", s_pass, s_fail);
    printf("BLOOD_M2_RESULT: %s (pass=%d fail=%d conc_locked=%s)\n",
           (m2_fail == 0 && conc_ok) ? "PASS" : "FAIL", m2_pass, m2_fail,
           conc_ok ? "PASS" : "FAIL");
    printf("BLOOD_M4_RESULT: %s (pass=%d fail=%d)\n",
           (m4_fail == 0) ? "PASS" : "FAIL", m4_pass, m4_fail);
    printf("BLOOD_M5_RESULT: %s (pass=%d fail=%d exec_ok=%d)\n",
           (m5_fail == 0 && exec_ok) ? "PASS" : "FAIL", m5_pass, m5_fail, exec_ok);
    printf("BLOOD_M8_SHADOW_DRILL: %s (core1_p3 executor candidate)\n",
           m8_ok ? "PASS" : "FAIL");
    printf("BLOOD_M512_RESULT: %s (product_morphic_combos=4)\n",
           m512_ok ? "PASS" : "FAIL");
    printf("BLOOD_M6_RESULT: %s (pass=%d fail=%d lock_ok=%d)\n",
           (m6_fail == 0 && m6_lock_ok) ? "PASS" : "FAIL", m6_pass, m6_fail, m6_lock_ok);
    printf("BLOOD_M7_RESULT: %s (pass=%d fail=%d)\n",
           (m7_fail == 0) ? "PASS" : "FAIL", m7_pass, m7_fail);
    printf("BLOOD_SYS_RESULT: %s (pass=%d fail=%d)\n",
           (sys_fail == 0) ? "PASS" : "FAIL", sys_pass, sys_fail);
    printf("BLOOD_MAP_RESULT: %s (pass=%d fail=%d)\n",
           (map_fail == 0) ? "PASS" : "FAIL", map_pass, map_fail);
    fflush(stdout);

    for (;;) {
        printf("BLOOD_M1_ALIVE\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

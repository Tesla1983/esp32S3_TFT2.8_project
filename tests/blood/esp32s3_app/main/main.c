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

/* ── Blood extern service Rtos 的 C 垫片（对象文件先于静态库链接，避免顺序问题）── */
void m1_rtos_delay(uint32_t ticks)
{
    vTaskDelay((TickType_t)ticks);
}

uint32_t m1_rtos_tick(void)
{
    return (uint32_t)xTaskGetTickCount();
}

int32_t m1_rtos_sem_take(uint32_t handle, uint32_t ticks)
{
    return (int32_t)xSemaphoreTake((SemaphoreHandle_t)(uintptr_t)handle, (TickType_t)ticks);
}

int32_t m1_rtos_sem_give(uint32_t handle)
{
    return (int32_t)xSemaphoreGive((SemaphoreHandle_t)(uintptr_t)handle);
}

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
    volatile int done;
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
    c->done = 1;
    vTaskDelete(NULL);
}

static int run_conc_phase(const char *tag, int locked, uint32_t iters)
{
    static conc_ctx_t c0, c1;
    static volatile int go;
    go = 0;
    memset(&c0, 0, sizeof(c0));
    memset(&c1, 0, sizeof(c1));
    c0.id = 0; c0.seed = 0x12345678u; c0.iters = iters; c0.go = &go; c0.locked = locked;
    c1.id = 1; c1.seed = 0x9ABCDEF1u; c1.iters = iters; c1.go = &go; c1.locked = locked;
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
    int waited = 0;
    while ((!c0.done || !c1.done) && waited < 3000) {
        vTaskDelay(pdMS_TO_TICKS(10));
        waited++;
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
    int ok = c0.done && c1.done && c0.fail == 0 && c1.fail == 0
             && dh >= -64 && dh <= 64;
    printf("%s: done c0=%d c1=%d pass=%lu fail=%lu/%lu heap_delta=%d\n",
           tag, c0.done, c1.done,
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
    volatile int done;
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
    c->done = 1;
    vTaskDelete(NULL);
}

static int test_executor(void)
{
    int ok = 1;
    blood_bridge_trap_info_t ti;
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
    for (int i = 0; i < 3; i++) { ctx[i].id = i; ctx[i].jobs = 200; }
    blood_executor_get_stats(&s0);
    size_t hb = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    BaseType_t r0 = xTaskCreatePinnedToCore(m5_worker, "m5_w0", 8192, &ctx[0], 4, NULL, 0);
    BaseType_t r1 = xTaskCreatePinnedToCore(m5_worker, "m5_w1", 8192, &ctx[1], 5, NULL, 1);
    BaseType_t r2 = xTaskCreatePinnedToCore(m5_worker, "m5_w2", 6144, &ctx[2], 3, NULL, 0);
    ck(r0 == pdPASS && r1 == pdPASS && r2 == pdPASS, "exec_workers_create", 0, 0);

    int waited = 0;
    while ((!ctx[0].done || !ctx[1].done || !ctx[2].done) && waited < 2000) {
        vTaskDelay(pdMS_TO_TICKS(10));
        waited++;
    }
    vTaskDelay(pdMS_TO_TICKS(50)); /* 等 IDLE 回收 worker 栈 */
    size_t ha = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    blood_executor_get_stats(&s1);

    uint32_t passes = ctx[0].pass + ctx[1].pass + ctx[2].pass;
    uint32_t fails = ctx[0].fail + ctx[1].fail + ctx[2].fail;
    uint32_t traps = ctx[0].traps + ctx[1].traps + ctx[2].traps;
    int64_t dh = (int64_t)ha - (int64_t)hb;
    printf("EXEC concurrency: done=%d/%d/%d pass=%lu fail=%lu traps=%lu jobs_done_delta=%lu heap_delta=%lld stack_hwm=%lu\n",
           ctx[0].done, ctx[1].done, ctx[2].done,
           (unsigned long)passes, (unsigned long)fails, (unsigned long)traps,
           (unsigned long)(s1.jobs_done - s0.jobs_done), (long long)dh,
           (unsigned long)s1.stack_hwm_bytes);
    ck(ctx[0].done && ctx[1].done && ctx[2].done, "exec_workers_done", 0, 0);
    ck(fails == 0 && traps == 0, "exec_workers_no_data_error", fails, traps);
    ck(passes == 3u * 200u * 2u, "exec_workers_pass_count", passes, 3u * 200u * 2u);
    ck((s1.jobs_done - s0.jobs_done) == passes, "exec_stats_jobs", (uint32_t)(s1.jobs_done - s0.jobs_done), passes);
    ck(dh >= -512 && dh <= 512, "exec_heap_balance", (uint32_t)hb, (uint32_t)ha);
    ck(s1.stack_hwm_bytes >= 1024, "exec_stack_margin", s1.stack_hwm_bytes, 1024);
    ok = (fails == 0 && traps == 0 && passes == 3u * 200u * 2u &&
          ctx[0].done && ctx[1].done && ctx[2].done);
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

    int p5 = s_pass, f5 = s_fail;
    int exec_ok = test_executor();
    int m5_pass = s_pass - p5, m5_fail = s_fail - f5;

    printf("checks: pass=%d fail=%d\n", s_pass, s_fail);
    printf("BLOOD_M2_RESULT: %s (pass=%d fail=%d conc_locked=%s)\n",
           (m2_fail == 0 && conc_ok) ? "PASS" : "FAIL", m2_pass, m2_fail,
           conc_ok ? "PASS" : "FAIL");
    printf("BLOOD_M4_RESULT: %s (pass=%d fail=%d)\n",
           (m4_fail == 0) ? "PASS" : "FAIL", m4_pass, m4_fail);
    printf("BLOOD_M5_RESULT: %s (pass=%d fail=%d exec_ok=%d)\n",
           (m5_fail == 0 && exec_ok) ? "PASS" : "FAIL", m5_pass, m5_fail, exec_ok);
    fflush(stdout);

    for (;;) {
        printf("BLOOD_M1_ALIVE\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

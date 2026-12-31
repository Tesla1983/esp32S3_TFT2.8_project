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

/* ── Blood(M1) 导出符号（Xtensa 对象由 Blood IR 经 esp-clang 生成）── */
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

/* ── Blood 运行时堆垫片：std 的分配/释放落到 ESP-IDF 堆 ── */
void *m1_blood_alloc(uint32_t size, uint32_t align)
{
    if (align < 8u) align = 8u;
    return heap_caps_aligned_alloc((size_t)align, (size_t)(size ? size : 1u), MALLOC_CAP_8BIT);
}

void m1_blood_free(void *p, uint32_t size)
{
    (void)size;
    if (p) heap_caps_free(p);
}

/* ── Blood std 运行时 libc 分配垫片：强制 8 字节对齐 ─────────────────────────
 * ESP-IDF 的 malloc/calloc/realloc 只保证 4 字节对齐（heap_caps_base.c:
 * UNALIGNED_MEM_ALIGNMENT_BYTES=4），而 Blood std 的 buf_free_sized 检查
 * (ptr & 7) == 0，不满足即按 trap 19 中止（实测板上 panic: IllegalInstruction）。
 * 这里统一走 heap_caps_aligned_alloc(8, ...)，释放仍用 heap_caps_free。
 */
void *m1_blood_malloc8(uint32_t size)
{
    return heap_caps_aligned_alloc(8, size ? (size_t)size : 1u, MALLOC_CAP_8BIT);
}

void m1_blood_free8(void *p)
{
    if (p) heap_caps_free(p);
}

void *m1_blood_calloc8(uint32_t n, uint32_t size)
{
    uint64_t total = (uint64_t)n * (uint64_t)size;
    if (total > 0xFFFFFFFFull) return NULL;
    void *p = m1_blood_malloc8((uint32_t)total);
    if (p) memset(p, 0, (size_t)(total ? total : 1u));
    return p;
}

void *m1_blood_realloc8(void *p, uint32_t size)
{
    if (!p) return m1_blood_malloc8(size);
    if (size == 0) {
        m1_blood_free8(p);
        return NULL;
    }
    size_t old = heap_caps_get_allocated_size(p);
    void *np = m1_blood_malloc8(size);
    if (!np) return NULL;
    memcpy(np, p, old < (size_t)size ? old : (size_t)size);
    m1_blood_free8(p);
    return np;
}


/* ── panic unwind 桥：替换 rt.ll 的两个 trap 记录函数 ─────────────────────────
 * wasm 目标下 trap 走 `__blood_wasm_record_trap*` → 写 __blood_last_trap、置
 * __blood_wasm_latch=2 → `llvm.trap()`（Xtensa `ill.n` → ESP panic 重启）。
 * 这里在 C 侧接管：若调用方已 setjmp 武装，则 longjmp 回 C 调用点（可恢复 trap）；
 * 否则退回 __builtin_trap() 保持原「不可恢复」语义。
 * 记录结构 { i32 kind, i32 expr_id, ptr fn_id/site, i32 len }（rt.o 的 hidden global）。
 */
typedef struct {
    int32_t kind;
    int32_t expr_id;
    uint32_t site;
    int32_t len;
} m1_blood_trap_rec_t;

extern volatile int32_t __blood_wasm_latch;
extern m1_blood_trap_rec_t __blood_last_trap;

void __blood_wasm_record_trap_id(int32_t kind, int32_t fn_id, int32_t expr_id);
void __blood_wasm_record_trap(int32_t kind, const void *site);

static jmp_buf s_blood_jb;
static volatile int s_blood_jb_armed;

static void __attribute__((noreturn))
m1_blood_trap_finish(int32_t kind, int32_t fn_id, int32_t expr_id)
{
    __blood_last_trap.kind = kind;
    __blood_last_trap.expr_id = expr_id;
    __blood_last_trap.site = (uint32_t)fn_id;
    __blood_last_trap.len = 0;
    __blood_wasm_latch = 2;
    if (s_blood_jb_armed) {
        s_blood_jb_armed = 0;
        longjmp(s_blood_jb, 1);
    }
    __builtin_trap();
}

void __blood_wasm_record_trap_id(int32_t kind, int32_t fn_id, int32_t expr_id)
{
    m1_blood_trap_finish(kind, fn_id, expr_id);
}

void __blood_wasm_record_trap(int32_t kind, const void *site)
{
    (void)site;
    m1_blood_trap_finish(kind, 0, -1);
}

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

/* ── M2：panic unwind（trap → 记录 → longjmp 回 C，可恢复）──────────────────── */
static int m1_try_u32(uint32_t (*fn)(uint32_t), uint32_t arg, uint32_t *out, int32_t *kind)
{
    s_blood_jb_armed = 1;
    if (setjmp(s_blood_jb) == 0) {
        *out = fn(arg);
        s_blood_jb_armed = 0;
        *kind = 0;
        return 0;
    }
    s_blood_jb_armed = 0;
    __blood_wasm_latch = 0;   /* 恢复单上下文空闲态（trap 时被置 2） */
    *kind = __blood_last_trap.kind;
    return 1;
}

static int m1_try_bounds(uint64_t idx, uint32_t *out, int32_t *kind)
{
    s_blood_jb_armed = 1;
    if (setjmp(s_blood_jb) == 0) {
        *out = blood_panic_bounds(idx);
        s_blood_jb_armed = 0;
        *kind = 0;
        return 0;
    }
    s_blood_jb_armed = 0;
    __blood_wasm_latch = 0;
    *kind = __blood_last_trap.kind;
    return 1;
}

static void test_panic_unwind(void)
{
    uint32_t out = 0;
    int32_t kind = -1;
    int trapped = m1_try_u32(blood_panic_assert, 0, &out, &kind);
    printf("TRAP assert(0): trapped=%d kind=%ld (expect 1/9)\n", trapped, (long)kind);
    ck(trapped == 1 && kind == 9, "trap_assert_unwind_kind9", (uint32_t)kind, 9);

    out = 0; kind = -1;
    trapped = m1_try_u32(blood_panic_assert, 5, &out, &kind);
    ck(trapped == 0 && out == 5 && kind == 0, "trap_assert_normal", out, 5);

    out = 0; kind = -1;
    trapped = m1_try_bounds(3, &out, &kind);
    printf("TRAP bounds(3): trapped=%d kind=%ld (expect 1/4)\n", trapped, (long)kind);
    ck(trapped == 1 && kind == 4, "trap_bounds_unwind_kind4", (uint32_t)kind, 4);

    out = 0; kind = -1;
    trapped = m1_try_bounds(1, &out, &kind);
    ck(trapped == 0 && out == 20, "trap_bounds_normal", out, 20);

    /* trap 后运行时仍可用：latch 已复位、后续导出调用正常 */
    const uint8_t v[] = "123456789";
    uint16_t c = blood_crc_vec(v, 9);
    ck(c == 0x29B1u, "after_trap_crc_ok", c, 0x29B1u);

    /* 分配后 trap：longjmp 跳过中间帧 drop ⇒ 泄漏该帧临时堆分配（文档化限制） */
    uint8_t b[32];
    for (int i = 0; i < 32; i++) b[i] = (uint8_t)(i + 1);
    size_t h0 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    kind = -1;
    s_blood_jb_armed = 1;
    if (setjmp(s_blood_jb) == 0) {
        out = blood_panic_after_alloc(b, 32, 0);
        s_blood_jb_armed = 0;
        ck(0, "trap_after_alloc_should_trap", 0, 0);
    } else {
        s_blood_jb_armed = 0;
        __blood_wasm_latch = 0;
        kind = __blood_last_trap.kind;
    }
    size_t h1 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    printf("TRAP after_alloc: kind=%ld heap_before=%u heap_after=%u leak=%d\n",
           (long)kind, (unsigned)h0, (unsigned)h1, (int)((int64_t)h0 - (int64_t)h1));
    ck(kind == 9, "trap_after_alloc_kind9", (uint32_t)kind, 9);
    c = blood_crc_vec(v, 9);
    ck(c == 0x29B1u, "after_alloc_trap_crc_ok", c, 0x29B1u);
}

void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(1000)); /* 等 USB 次级控制台就绪 */
    const esp_app_desc_t *d = esp_app_get_description();
    printf("\n=== BLOOD M1 TEST on ESP32-S3 (std + FreeRTOS) ===\n");
    esp_reset_reason_t boot_rr = esp_reset_reason();
    printf("reset_reason=%d/%s\n", (int)boot_rr, reset_name(boot_rr));
    printf("project=%s version=%s idf=%s\n", d->project_name, d->version, d->idf_ver);
    printf("app_elf_sha256=");
    for (int i = 0; i < 32; i++) printf("%02x", d->app_elf_sha256[i]);
    printf("\n");

    test_malloc_alignment_diag();
    test_std_hex();
    test_std_crc_vec();
    test_heap_balance();
    test_rtos();
    int conc_ok = test_concurrent();
    test_tasks();
    test_callbacks();
    test_panic_unwind();

    printf("checks: pass=%d fail=%d\n", s_pass, s_fail);
    printf("BLOOD_M2_RESULT: %s (pass=%d fail=%d conc_locked=%s)\n",
           (s_fail == 0 && conc_ok) ? "PASS" : "FAIL", s_pass, s_fail,
           conc_ok ? "PASS" : "FAIL");
    fflush(stdout);

    for (;;) {
        printf("BLOOD_M1_ALIVE\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

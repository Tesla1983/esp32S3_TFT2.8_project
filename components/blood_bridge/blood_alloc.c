/* Blood 运行时堆垫片：std 的分配/释放落到 ESP-IDF 堆。
 *
 * 硬约束：ESP-IDF malloc/calloc/realloc 只保证 4 字节对齐（heap_caps_base.c:
 * UNALIGNED_MEM_ALIGNMENT_BYTES=4），而 Blood std 假设堆指针 >= 8 字节对齐
 * （buf_free_sized 检查 ptr & 7，不满足即 trap 19）。因此：
 *   - IR 改写把 Blood 对 malloc/calloc/realloc/free 的引用改绑到 m1_blood_*8；
 *   - rt_surgery 把 blood_alloc/blood_free 改接到 m1_blood_alloc/m1_blood_free。
 * 所有分配统一走 heap_caps_aligned_alloc，释放统一 heap_caps_free。
 */
#include "blood_bridge.h"
#include "esp_heap_caps.h"
#include <string.h>

/* 故障注入：-1 = 关闭；>=0 = 允许 n 次成功后，之后持续失败（测试用） */
static volatile int s_fail_after = -1;

/* 活动计数（M6.1）：成功分配/释放的次数与字节数；单 Blood 执行上下文内无需加锁 */
static volatile uint32_t s_alloc_cnt, s_free_cnt;
static volatile uint64_t s_alloc_bytes, s_free_bytes;

void blood_bridge_alloc_counters(blood_alloc_stats_t *out)
{
    if (!out) return;
    out->allocs = s_alloc_cnt;
    out->frees = s_free_cnt;
    out->alloc_bytes = s_alloc_bytes;
    out->free_bytes = s_free_bytes;
}

void blood_bridge_alloc_counters_reset(void)
{
    s_alloc_cnt = 0;
    s_free_cnt = 0;
    s_alloc_bytes = 0;
    s_free_bytes = 0;
}

static bool alloc_should_fail(void)
{
    int n = s_fail_after;
    if (n < 0) return false;
    if (n == 0) return true;
    s_fail_after = n - 1;
    return false;
}

void blood_bridge_alloc_fail_after(int n)
{
    s_fail_after = (n < 0) ? -1 : n;
}

void *m1_blood_alloc(uint32_t size, uint32_t align)
{
    if (align < 8u) align = 8u;
    if ((align & (align - 1u)) != 0u) align = 8u; /* 非 2 的幂退化到硬约束最小值 */
    if (alloc_should_fail()) return NULL;
    void *p = heap_caps_aligned_alloc((size_t)align, (size_t)(size ? size : 1u),
                                      MALLOC_CAP_8BIT);
    if (p) {
        s_alloc_cnt++;
        s_alloc_bytes += size ? size : 1u;
    }
    return p;
}

void m1_blood_free(void *p, uint32_t size)
{
    if (p) {
        s_free_cnt++;
        s_free_bytes += size;
        heap_caps_free(p);
    }
}

void *m1_blood_malloc8(uint32_t size)
{
    if (alloc_should_fail()) return NULL;
    void *p = heap_caps_aligned_alloc(8, size ? (size_t)size : 1u, MALLOC_CAP_8BIT);
    if (p) {
        s_alloc_cnt++;
        s_alloc_bytes += size ? size : 1u;
    }
    return p;
}

void m1_blood_free8(void *p)
{
    if (p) {
        s_free_cnt++;
        s_free_bytes += heap_caps_get_allocated_size(p);
        heap_caps_free(p);
    }
}

void *m1_blood_calloc8(uint32_t n, uint32_t size)
{
    uint64_t total = (uint64_t)n * (uint64_t)size;
    if (total > 0xFFFFFFFFull) return NULL; /* 乘法溢出：明确拒绝（32 位 size_t 语义） */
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
    void *np = m1_blood_malloc8(size); /* 失败时返回 NULL，旧指针保持有效 */
    if (!np) return NULL;
    memcpy(np, p, old < (size_t)size ? old : (size_t)size);
    m1_blood_free8(p);
    return np;
}

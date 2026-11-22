#pragma once
/*
 * sys/mman.h shim for Goose runtime on ESP32-S3.
 * Goose calls mmap(NULL, usable+gap, ...) where gap is a 1MB PROT_NONE guard.
 * On S3 there is no MMU: guard is a no-op and a software top-check protects
 * the stack. So we allocate only `usable` (= requested - gap), not the wasted
 * guard. Crucially we derive usable from the REQUESTED size, NOT from
 * GS_STACK_RESERVE: gs_reserve_region halves `usable` and retries on OOM,
 * and that fallback only works if we honour the shrinking request.
 */
#include <stddef.h>
#include <stdint.h>
#include "esp_heap_caps.h"

#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_NONE   0x0
#define MAP_PRIVATE 0x02
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED  ((void *)-1)

#ifndef GS_STACK_GAP
#define GS_STACK_GAP (1ull << 20)
#endif

static inline void *gs_s3_mmap(size_t requested) {
    size_t gap = (size_t)GS_STACK_GAP;
    size_t usable = requested > gap ? (requested - gap) : requested;
    if (usable == 0) usable = 1;
    void *p = heap_caps_malloc(usable, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(usable, MALLOC_CAP_8BIT);
    return p ? p : MAP_FAILED;
}
#define mmap(addr, len, prot, flags, fd, off) gs_s3_mmap(len)
/* 返回值必须是"函数调用的结果"，不能是裸常量 (0)：
   生成代码里既有 `if (munmap(...))` 也有独立的 `munmap(...);`，
   裸常量在后一种写法下触发 -Wunused-value，本项目 -Werror 会直接失败。 */
static inline int gs_s3_noop_unmap(void *addr, size_t len) {
    (void)addr; (void)len; return 0;
}
static inline int gs_s3_noop_prot(void *addr, size_t len, int prot) {
    (void)addr; (void)len; (void)prot; return 0;
}
static inline int gs_s3_noop_advise(void *addr, size_t len, int advice) {
    (void)addr; (void)len; (void)advice; return 0;
}
#define munmap(addr, len)      gs_s3_noop_unmap((addr), (len))
#define mprotect(addr, len, p) gs_s3_noop_prot((addr), (len), (p))
#define madvise(addr, len, a)  gs_s3_noop_advise((addr), (len), (a))
#define MADV_NOHUGEPAGE 0
/* gs_trim_memory 的 Linux 路径用 MADV_DONTNEED 归还物理页；S3 无 MMU，
   这里当 no-op（堆自己管），值取 Linux 的 4 只为过编译。 */
#define MADV_DONTNEED 4

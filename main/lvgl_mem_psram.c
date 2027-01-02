/**
 * @file lvgl_mem_psram.c
 * @brief LVGL 分配器实现：所有 lv_malloc/lv_free 无条件走 PSRAM。
 *
 * 为什么需要这个文件（2026-11-26 !HEAP 取证结论）：
 *   本工程 `CONFIG_LV_USE_CLIB_MALLOC=y` ⇒ `lv_malloc()` 就是 newlib `malloc()`。
 *   配合 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`，只有 ≥4 kB 的请求才会被
 *   送到 PSRAM；而界面对象树是**几百个 <1 kB 的小块**（lv_obj/lv_label/lv_style…），
 *   它们全部落在内部堆，把开机时（引导页阶段）学到的 31 kB 最大连续块劈成 7.5 kB：
 *
 *     t=3.1 s  free 57K / largest 31K   ← 引导页
 *     t=4.6 s  free 19K / largest  7K   ← 引导页结束、建主界面
 *     ⇒ diag 的堆碎片判据（阈值 = 基线×75% = 23 808 B）此后恒成立，屏幕常驻 !HEAP
 *
 *   改成自定义分配器后，LVGL 的对象**不依赖大小阈值**、一律进 PSRAM：
 *   · PSRAM 8 MB，只用了 ~0.6 MB，余量充足；
 *   · LVGL 对象/样式不会被 DMA 访问（LCD 的 flush 缓冲由 esp_lvgl_port 自己分配，
 *     不经这里），因此放 PSRAM 是安全的；
 *   · 内部堆随即回收到"给 WiFi / lwIP / 将来 TLS 留大块"的原始用途。
 *
 * 与 LVGL Kconfig 的契约（`CONFIG_LV_USE_CUSTOM_MALLOC=y`）：
 *   lv_mem.c 只声明、不实现下面 5 个 `*_core` 函数，由本文件提供。
 *   签名必须与 `include/lvgl/stdlib/lv_mem.h` 完全一致，否则链接期报
 *   undefined reference / 类型冲突。
 *
 * ⚠️ 时机关联：PSRAM 必须在 lv_init() 之前就绪。本工程 PSRAM 初始化在 app_main
 *    早期（esp_psram 组件自动），LVGL 在 gui 初始化里起 ⇒ 满足。若将来把 LVGL
 *    提前到 PSRAM 之前，lv_malloc 会返回 NULL，屏幕直接空白。
 */

#include <stddef.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "lvgl.h"

/* 只用 8 位可寻址的 PSRAM；不要求 32 位对齐（LVGL 的对齐由 LV_DRAW_BUF 自己保证）。 */
#define LV_MEM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

/** 链接锚点：由 main.c 在 app_main 开头调用一次，作用见那里的注释
 *  （把本 .obj 提前拉进最终镜像，避免 lvgl 静态库二次扫描时符号悬空）。 */
void lvgl_mem_psram_anchor(void)
{
}

/* ── 生命周期与内存池 ──
   CUSTOM 模式下 LVGL 一个 core 文件都不编，这 4 个也必须由我们提供
   （`clib` 参考实现里它们就是空实现；漏掉的症状是链接期
   `undefined reference to lv_mem_init` / `lv_mem_deinit`）。 */
void lv_mem_init(void)
{
    /* 无状态：PSRAM 由 esp_psram 在 app_main 早期初始化完毕。 */
}

void lv_mem_deinit(void)
{
    /* 与 clib 一致：不回收已分配块（lv_deinit 的调用方不再使用这些对象）。 */
}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    /* 不支持多池：本实现是"每个分配直接走 heap_caps"，没有池的概念。 */
    LV_UNUSED(mem);
    LV_UNUSED(bytes);
    return NULL;
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    LV_UNUSED(pool);
}

void *lv_malloc_core(size_t size)
{
    /* malloc(0) 返回 NULL 是允许的，但 LVGL 有些路径会把非 NULL 当作"池可用"，
       给 0 补成 1 字节，避免把"零大小请求"误判成"内存耗尽"。 */
    if (size == 0) {
        size = 1;
    }
    return heap_caps_malloc(size, LV_MEM_CAPS);
}

void *lv_realloc_core(void *p, size_t new_size)
{
    if (new_size == 0) {
        heap_caps_free(p);
        return NULL;
    }
    return heap_caps_realloc(p, new_size, LV_MEM_CAPS);
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

/* LVGL 内存监控：max_used 语义 = 自本次开机以来的历史峰值（采样口径）。
 *
 * 2026-12-30 审计 P3 修复：原实现把"当前已分配量"直接塞进 max_used（历史
 * 峰值字段），调用方可能把它当峰值用。现在单独记录峰值（只增不减）。
 *
 * ⚠️ 两个口径要点（不是纯 LVGL 私有统计）：
 *   · heap_caps_get_info(MALLOC_CAP_SPIRAM) 统计的是**整个 PSRAM 堆**：
 *     LVGL 的对象/样式/画布缓冲 + errlog 等都在里面（原 Goose 24KB 任务栈已移除）；
 *   · 只有 `lv_mem_monitor()` 被调用时才采样 ⇒ 峰值是"各采样点中的最大值"，
 *     两次采样之间的瞬时峰值不会被看到（本工程当前无调用方，属诊断备用）。 */
static size_t s_psram_used_peak = 0;
static portMUX_TYPE s_mon_mux = portMUX_INITIALIZER_UNLOCKED;

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    if (mon_p == NULL) {
        return;
    }
    multi_heap_info_t info;
    memset(&info, 0, sizeof(info));
    heap_caps_get_info(&info, MALLOC_CAP_SPIRAM);

    memset(mon_p, 0, sizeof(*mon_p));
    mon_p->total_size = info.total_free_bytes + info.total_allocated_bytes;
    mon_p->free_cnt = info.free_blocks;
    mon_p->free_size = info.total_free_bytes;
    mon_p->free_biggest_size = info.largest_free_block;
    mon_p->used_cnt = info.allocated_blocks;
    portENTER_CRITICAL(&s_mon_mux);
    if (info.total_allocated_bytes > s_psram_used_peak) {
        s_psram_used_peak = info.total_allocated_bytes;
    }
    const size_t peak = s_psram_used_peak;
    portEXIT_CRITICAL(&s_mon_mux);
    mon_p->max_used = peak; /* 历史峰值（采样点 max；口径=整个 PSRAM 堆） */
    if (mon_p->total_size != 0) {
        mon_p->used_pct = (uint8_t)((info.total_allocated_bytes * 100u) / mon_p->total_size);
    }
    if (mon_p->free_size != 0) {
        const size_t lost = mon_p->free_size - mon_p->free_biggest_size;
        mon_p->frag_pct = (uint8_t)((lost * 100u) / mon_p->free_size);
    }
}

lv_result_t lv_mem_test_core(void)
{
    /* 真的分配一次再释放：PSRAM 没起来 / 分配器接错时这里就返回 INVALID，
       不用等到画第一帧才崩。 */
    void *p = lv_malloc_core(64);
    if (p == NULL) {
        return LV_RESULT_INVALID;
    }
    lv_free_core(p);
    return LV_RESULT_OK;
}

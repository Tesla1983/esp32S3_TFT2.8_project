/* Blood extern service Rtos 的 C 垫片：把 Blood 的 FFI 符号绑到 FreeRTOS API。
 * （Blood 侧符号名 m1_rtos_* 在 package.blood 的 ffi 登记；符号在此实现，
 *  对象文件先于静态库链接，避免静态库顺序导致未解析。） */
#include "blood_bridge.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include <time.h>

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

/* ── std.sys.Clock.Live 的最小 WASI shim（wasm32 目标经 WASI clock 取时间）────
 * 签名：i32 __wasi_clock_time_get(i32 clock_id, i64 precision, ptr out)。
 * 单调钟用 esp_timer（µs→ns）；实时钟用 time()。返回 0 = WASI errno 成功。 */
int32_t __wasi_clock_time_get(uint32_t clock_id, uint64_t precision, uint64_t *out)
{
    (void)precision;
    if (!out) return 28; /* WASI_ERRNO_INVAL */
    /* 只接受 REALTIME(0)/MONOTONIC(1)；PROCESS_CPUTIME(2)/THREAD_CPUTIME(3) 等
     * 裸机上无语义，明确拒绝而不是静默给出错误时间。 */
    if (clock_id == 0u) {
        *out = (uint64_t)time(NULL) * 1000000000ull;
    } else if (clock_id == 1u) {
        *out = (uint64_t)esp_timer_get_time() * 1000ull;
    } else {
        return 28; /* WASI_ERRNO_INVAL */
    }
    return 0;
}

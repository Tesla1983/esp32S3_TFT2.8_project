/* Blood extern service Rtos 的 C 垫片：把 Blood 的 FFI 符号绑到 FreeRTOS API。
 * （Blood 侧符号名 m1_rtos_* 在 package.blood 的 ffi 登记；符号在此实现，
 *  对象文件先于静态库链接，避免静态库顺序导致未解析。） */
#include "blood_bridge.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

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

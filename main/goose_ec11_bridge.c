/**
 * @file goose_ec11_bridge.c
 * @brief Goose EC11 旁路解码：采样任务喂边沿 → 独立任务 attach 后跑状态机。
 *
 * 为什么不直接在 ec11_probe 的采样任务里调 ec11_step()：
 *   Goose 的导出函数要求当前线程先 attach（分配 64K data stack + globals），
 *   而采样任务的栈只有几 KB，attach 会把它压爆。所以这里单独起一个
 *   24KB 的任务，采样任务只做一次非阻塞入队（10 ms 节拍不被拖慢）。
 */

#include "goose_ec11_bridge.h"

#include "ec11_lib.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#define GOOSE_EC11_Q_LEN 8
#define GOOSE_EC11_STACK (24 * 1024)
#define GOOSE_EC11_PRIO 4

static const char *TAG = "GOOSE";

static QueueHandle_t s_q;
/* A 方案：Goose 任务的 24 KB 栈在 PSRAM（启动时申请一次，不释放）。 */
static StackType_t *s_psram_stack;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int32_t s_pos;
static int32_t s_detents;
static bool s_ready;

void goose_ec11_feed(int a, int b) {
    if (s_q == NULL) {
        return; /* 未启动：③ 屏显示 GOOSE -- */
    }
    const uint8_t phases = (uint8_t)(((a != 0) ? 2u : 0u) | ((b != 0) ? 1u : 0u));
    /* 非阻塞：采样任务守着 10 ms 节拍，宁可丢一拍也不能等。
       队列 8 深，而消费端处理一次只要几十微秒，实际不会满。 */
    (void)xQueueSend(s_q, &phases, 0);
}

void goose_ec11_read(int32_t *out_pos, int32_t *out_detents, bool *out_ready) {
    portENTER_CRITICAL(&s_mux);
    const int32_t pos = s_pos;
    const int32_t det = s_detents;
    const bool ready = s_ready;
    portEXIT_CRITICAL(&s_mux);

    if (out_pos != NULL) {
        *out_pos = pos;
    }
    if (out_detents != NULL) {
        *out_detents = det;
    }
    if (out_ready != NULL) {
        *out_ready = ready;
    }
}

static void goose_ec11_task(void *arg) {
    (void)arg;

    const int rc = ec11_thread_attach(0);
    if (rc <= 0) {
        ESP_LOGE(TAG, "attach 失败 rc=%d（Goose 运行时未启动？）", rc);
        vTaskDelete(NULL);
        return;
    }

    ec11_reset(1, 1); /* 静止：两线上拉为高 */

    portENTER_CRITICAL(&s_mux);
    s_ready = true;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "Goose EC11 解码任务就绪（24KB 栈，attach=%d）", rc);

    uint8_t phases = 0;
    int32_t last_pos = 0;

    for (;;) {
        if (xQueueReceive(s_q, &phases, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        ec11_step((int)((phases >> 1) & 1u), (int)(phases & 1u));

        const int32_t pos = (int32_t)ec11_position();
        if (pos != last_pos) {
            last_pos = pos;
            const int32_t det = (int32_t)ec11_detents();
            portENTER_CRITICAL(&s_mux);
            s_pos = pos;
            s_detents = det;
            portEXIT_CRITICAL(&s_mux);
        }
    }
}

void goose_ec11_start(void) {
    if (s_q != NULL) {
        return; /* 已启动 */
    }

    s_q = xQueueCreate(GOOSE_EC11_Q_LEN, sizeof(uint8_t));
    if (s_q == NULL) {
        ESP_LOGE(TAG, "队列创建失败，Goose 旁路不启用");
        return;
    }

    /* 🔴 必须在建任务之前、且在本线程调用：ec11_init 启动的是 main 的
       thread program，attach 检查它是否已启动（未启动返回 -1）。 */
    ec11_init(0, NULL);

    /* ── 任务栈放 PSRAM（2026-11-26，!HEAP 取证结论）──
       这个 24 KB 栈原先由 xTaskCreate 从**内部堆**分配，恰好落在开机时唯一的
       31 KB 大块里，把它劈成 7.5 KB + 24 KB：
         t=3.1 s largest 31K → t=4.6 s largest 7K（同窗口内还有建主界面）
       于是 diag 的判据（基线 31 744、阈值 23 808）此后恒成立，屏幕常驻 !HEAP。
       CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y（ESP-IDF 6.x 名称，旧名
       CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY 已废弃）已在 sdkconfig.defaults
       中显式固定，允许 xTaskCreateStatic 用 PSRAM 栈；TCB 只有 ~100 B，留在内部 RAM。
       取不到 PSRAM 时**退回内部栈**（宁可有碎片也不能让 Goose 旁路起不来）。
       ⚠️ 限制（ESP-IDF 文档）：使用 PSRAM 栈的任务运行期间**不得进入会关闭
       Flash Cache 的路径**（Flash 擦写、NVS 写入、OTA 等 —— 此时访问 PSRAM
       会崩）。本任务只做 EC11 解码/队列/状态更新；禁止往这里加 NVS/Flash 操作。 */
    static StaticTask_t s_task_tcb;
    s_psram_stack = heap_caps_malloc(GOOSE_EC11_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_psram_stack != NULL) {
        if (xTaskCreateStatic(goose_ec11_task, "goose_ec11", GOOSE_EC11_STACK, NULL,
                              GOOSE_EC11_PRIO, s_psram_stack, &s_task_tcb) != NULL) {
            ESP_LOGI(TAG, "Goose 任务栈在 PSRAM（%d B，内部堆占用 0）", GOOSE_EC11_STACK);
            ESP_LOGI(TAG, "Goose EC11 旁路已启动（观察用，不参与 LVGL 输入）");
            return;
        }
        ESP_LOGW(TAG, "xTaskCreateStatic 失败，改用内部栈创建");
        heap_caps_free(s_psram_stack);
        s_psram_stack = NULL;
    } else {
        ESP_LOGW(TAG, "PSRAM 栈分配失败，改用内部栈（内部堆最大连续块会再少 %d B）",
                 GOOSE_EC11_STACK);
    }

    if (xTaskCreate(goose_ec11_task, "goose_ec11", GOOSE_EC11_STACK, NULL,
                    GOOSE_EC11_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "任务创建失败，Goose 旁路不启用");
        return;
    }

    ESP_LOGI(TAG, "Goose EC11 旁路已启动（观察用，不参与 LVGL 输入）");
}

/**
 * @file twdt.c
 * @brief 把业务任务订阅到任务看门狗（TWDT）。详见 twdt.h 的设计说明。
 */
#include "twdt.h"

#include <inttypes.h>

#include "diag.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "sdkconfig.h"

static const char *TAG = "TWDT";

/* ── 超时预算自检 ──
   TWDT 超时是"全局一个定时器"，被订阅任务里**任何一个**不喂就会超时。
   因此每个订阅任务的喂狗周期必须显著小于 CONFIG_ESP_TASK_WDT_TIMEOUT_S，
   否则正常路径就会误报。这里在编译期把这个关系钉住：
   最慢的订阅任务是 wifi_task —— 稳态 10s 一让出一次，看似会撞 5s 超时，
   但它的喂狗点放在**每次迭代末尾**（每次 vTaskDelay 之前），
   实际喂狗间隔 = 10s。所以不能订阅 wifi_task 的"稳态"喂狗点，
   必须在 10s 等待内部切成 100ms 粒度喂狗（见 main.c 的 wifi_task）。
   下面的断言保证：TWDT 超时至少是喂狗粒度的 3 倍，留足抖动余量。 */
#define TWDT_FEED_GRANULARITY_MS 100u
_Static_assert((CONFIG_ESP_TASK_WDT_TIMEOUT_S * 1000u) >=
                   (TWDT_FEED_GRANULARITY_MS * 3u),
               "TWDT 超时相对喂狗粒度余量不足，正常路径可能误报");

/* ── ISR 与任务之间的事件传递 ──
   esp_task_wdt_isr_user_handler() 在**中断上下文**运行，官方明确：
     - 不得使用 ESP_LOGx
     - 受中断函数的一切限制（不能阻塞、不能碰非 IRAM 数据/代码）
   而 diag_note_twdt_timeout() 要写 RTC 结构体并重算校验和，绝不能在 ISR 里调。
   因此 ISR 只置一个 IRAM 里的标志位，由周期任务（sensor_display_task 的
   diag_periodic 路径）取走并落到 RTC 黑匣子。 */
static volatile bool s_twdt_isr_fired = false;

/* ── 订阅计数（仅供日志/诊断，非关键路径）── */
static int s_subscribed = 0;

/**
 * @brief TWDT 超时的用户 ISR 回调（弱符号覆盖）。
 *
 * 官方文档：esp_task_wdt_isr_user_handler 在 ISR 上下文被调用，
 *           "Do not use ESP_LOGx functions inside."
 * 所以这里只做一件事：置 IRAM 标志。真正的记录由任务上下文完成。
 *
 * 注意：ESPRESSIF 的 ISR 本身已经打印了
 *   "Task watchdog got triggered. The following tasks did not reset the watchdog in time:"
 *   以及每个 CPU 当前在跑的任务名和回溯，所以这里无需再补日志。
 */
void IRAM_ATTR esp_task_wdt_isr_user_handler(void) {
  s_twdt_isr_fired = true;
}

/**
 * @brief 由任务上下文调用：把 ISR 标记的超时事件落盘到 RTC 黑匣子。
 * @return true 表示本次调用消费掉了一次超时事件。
 */
static bool twdt_consume_isr_event(void) {
  if (!s_twdt_isr_fired) {
    return false;
  }
  s_twdt_isr_fired = false;
  diag_note_twdt_timeout();
  return true;
}

/* ── 订阅 ── */

/** 订阅单个任务；成功返回 true。失败只告警（看门狗是增强，不应阻断启动）。 */
static bool subscribe_one(TaskHandle_t hdl, const char *label) {
  if (hdl == NULL) {
    ESP_LOGW(TAG, "[%s] 句柄为空（任务创建失败？），跳过订阅", label);
    return false;
  }

  /* 前置校验：TWDT 是否真的可用。
     CONFIG_ESP_TASK_WDT_INIT=y 时 IDF 已在启动阶段自行 init，
     esp_task_wdt_init() 会返回 ESP_ERR_INVALID_STATE —— 这是正常的，
     不能用返回值判断"看门狗不可用"。用 esp_task_wdt_status() 更准确。 */
  const esp_err_t st = esp_task_wdt_status(NULL);
  if (st == ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "[%s] TWDT 未初始化（CONFIG_ESP_TASK_WDT_EN 是否被关？）",
             label);
    return false;
  }

  const esp_err_t ret = esp_task_wdt_add(hdl);
  if (ret == ESP_OK) {
    s_subscribed++;
    return true;
  }
  if (ret == ESP_ERR_INVALID_ARG) {
    ESP_LOGW(TAG, "[%s] 该任务已订阅过，忽略", label);
    return true;
  }
  ESP_LOGE(TAG, "[%s] 订阅失败: %s", label, esp_err_to_name(ret));
  return false;
}

void twdt_subscribe_business_tasks(TaskHandle_t hdl_wifi,
                                   TaskHandle_t hdl_sensor,
                                   TaskHandle_t hdl_usb) {
  ESP_LOGI(TAG, "────────── TWDT 订阅 ──────────");
  ESP_LOGI(TAG, "超时=%d s, idle监控 CPU0=%d CPU1=%d, panic=%d",
           CONFIG_ESP_TASK_WDT_TIMEOUT_S,
           (int)CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0,
           (int)CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1,
#if CONFIG_ESP_TASK_WDT_PANIC
           1
#else
           0
#endif
  );

  /* ⚠️ 句柄全部来自 xTaskCreatePinnedToCore 的 out 参数。
     这里绝不能改成 xTaskGetHandle("名字") —— 本项目任务名 ≥ 16 字符，
     反查要么触发 configASSERT panic，要么静默返回 NULL
     （NULL 在 esp_task_wdt_add 里是"当前任务"语义，会订阅错对象）。 */
  subscribe_one(hdl_wifi, "wifi");
  subscribe_one(hdl_sensor, "sensor");
  subscribe_one(hdl_usb, "usb");

  ESP_LOGI(TAG, "已订阅 %d/3 个业务任务（idle 任务由 IDF 自行订阅）",
           s_subscribed);
  if (s_subscribed == 3) {
    ESP_LOGI(TAG, "此后任一业务任务停止喂狗都会触发 TWDT 告警");
  }
  ESP_LOGI(TAG, "────────────────────────────────");
}

int twdt_subscribed_count(void) { return s_subscribed; }

/* ── 供 main.c 各任务调用的喂狗包装 ──
   单独包一层的目的：
   1) 统一处理 esp_task_wdt_reset() 的返回值（未订阅时返回
      ESP_ERR_NOT_FOUND / ESP_ERR_INVALID_STATE，属正常，不打日志刷屏）
   2) 顺带把 ISR 标记的超时事件搬运到 RTC（幂等，谁先到谁处理）
   3) 未来要换实现（比如改成 user 粒度）时只改这一处 */

/**
 * @brief 喂狗（供已订阅任务在每轮循环调用）。
 * @param label 仅用于失败时定位是哪个任务，正常路径零开销
 */
void twdt_feed(const char *label) {
  /* 超时事件优先搬运：万一 ISR 刚置位，尽快落盘 */
  (void)twdt_consume_isr_event();

  /* ⚠️ 必须先查订阅状态再调 reset()。
     原因：esp_task_wdt_reset() 内部对未订阅任务是
         ESP_GOTO_ON_FALSE_ISR(..., ESP_ERR_NOT_FOUND, TAG, "task not found")
     它会在 IDF 内部打一条 **E 级** 日志（task_wdt: esp_task_wdt_reset(707):
     task not found），我们在这边判断返回值已经来不及阻止刷屏。
     启动早期存在一个良性竞态：任务已被 xTaskCreate* 唤醒并跑到喂狗点，
     但 twdt_subscribe_business_tasks() 还没执行到它 ⇒ 就会刷出那条 E 日志
     （已实测：wifi 任务在 t=1498ms 命中）。
     先查状态即可彻底避免，且 esp_task_wdt_status() 本身无日志、开销极小。 */
  const esp_err_t st = esp_task_wdt_status(NULL);
  if (st != ESP_OK) {
    /* ESP_ERR_NOT_FOUND = 本任务尚未订阅（竞态窗口内，正常）；
       ESP_ERR_INVALID_STATE = TWDT 未初始化。两种都静默返回即可 ——
       周期任务每拍都调，用日志刷屏没有任何信息量。 */
    static bool warned = false;
    if (!warned) {
      warned = true;
      ESP_LOGW(TAG, "[%s] 尚未订阅 TWDT，喂狗跳过一次 (st=%d)", label, st);
    }
    return;
  }

  const esp_err_t ret = esp_task_wdt_reset();
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "[%s] 喂狗失败: %s", label, esp_err_to_name(ret));
  }
}

/**
 * @brief 把 ISR 侧的超时事件搬到 RTC 黑匣子（由周期任务调用）。
 *        与 twdt_feed() 内部同名逻辑分开导出，便于放在 1Hz 诊断点。
 */
void twdt_poll_isr_event(void) { (void)twdt_consume_isr_event(); }

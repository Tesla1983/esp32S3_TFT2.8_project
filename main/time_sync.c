#include "time_sync.h"

#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "TIME";

/* ── 配置 ──
   服务器数量必须 ≤ CONFIG_LWIP_SNTP_MAX_SERVERS（本工程已在 sdkconfig 与
   sdkconfig.defaults 里改成 3）：esp_sntp_config_t.servers[] 的数组长度就是
   这个宏，列表超长会编译报错。 */
#define TIME_SYNC_SERVER_NUM 3
#define TIME_SYNC_TZ "CST-8" /* 中国标准时间 = UTC+8，无夏令时 */
#define TIME_SYNC_WAIT_MAX_MS 10000u

/* 2025-01-01 00:00:00 UTC：系统时间早于它视为“还没同步过”
   （未同步时 RTC 从 1970 起算，time() 返回 ~1.7e9 量级以内的值） */
#define TIME_SYNC_MIN_VALID_EPOCH ((time_t)1735689600)

static bool s_started;
static bool s_synced;
/* 本次启动内是否收到过 SNTP 响应。与 s_synced 的区别见 time_sync.h：
   s_synced 会被"时间已可用"的路径置真（复位后 RTC 保留值即可满足），
   而本变量**只**由 SNTP 回调置真 ⇒ 是"本次真的联网取过时"的唯一判据。
   由 lwIP 线程写、由 wifi_task 读 ⇒ volatile；单字节写在目标平台是原子的。 */
static volatile bool s_net_synced;

/** SNTP 同步通知回调（首次同步 + 每 CONFIG_LWIP_SNTP_UPDATE_DELAY 的自动重同步都会触发）
    注意：回调在 lwIP 线程上下文运行，只做标记 + 一条日志，不要阻塞。 */
static void time_sync_notify_cb(struct timeval *tv) {
  s_synced = true;
  s_net_synced = true; /* 「本次启动真的联网取过时」的唯一置位点 */
  if (tv == NULL) {
    ESP_LOGI(TAG, "时间同步成功（北京时间已生效）");
    return;
  }
  struct tm tm_local;
  char text[24] = "?";
  const time_t sec = (time_t)tv->tv_sec;
  if (localtime_r(&sec, &tm_local) != NULL) {
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &tm_local);
  }
  ESP_LOGI(TAG, "时间同步成功: %s (%s)", text, TIME_SYNC_TZ);
}

void time_sync_apply_tz(void) {
  /* 时区必须显式设置：SNTP 只把 UTC 写进系统时钟，localtime_r() 再按 TZ 换算。
     复位不清 RTC/系统时间，所以开机一开始就可能取到“上次同步过的时间”，
     这里要尽早把 CST-8 装上（否则会按 UTC 显示，差 8 小时）。 */
  setenv("TZ", TIME_SYNC_TZ, 1);
  tzset();
}

esp_err_t time_sync_start(void) {
  if (s_started) {
    return ESP_OK; /* 幂等：重复调用（例如离线补授时）直接返回 */
  }

  time_sync_apply_tz();

  /* 主用阿里云公网 NTP，cn.pool.ntp.org 作为跨网络兜底；
     本工程已关闭 SNTP_STARTUP_DELAY ⇒ init 后立即发第一个请求。 */
  esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
      TIME_SYNC_SERVER_NUM,
      ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "ntp1.aliyun.com",
                           "cn.pool.ntp.org"));
  cfg.sync_cb = time_sync_notify_cb;

  const esp_err_t ret = esp_netif_sntp_init(&cfg);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "esp_netif_sntp_init 失败: %s", esp_err_to_name(ret));
    return ret;
  }
  s_started = true;
  ESP_LOGI(TAG, "SNTP 已启动: ntp.aliyun.com / ntp1.aliyun.com / cn.pool.ntp.org, TZ=%s",
           TIME_SYNC_TZ);
  return ESP_OK;
}

esp_err_t time_sync_wait(uint32_t timeout_ms) {
  if (time_sync_valid()) {
    s_synced = true;
    return ESP_OK; /* 已经同步过（含 1h 自动重同步）不用等 */
  }
  if (!s_started) {
    return ESP_ERR_INVALID_STATE;
  }
  if (timeout_ms > TIME_SYNC_WAIT_MAX_MS) {
    timeout_ms = TIME_SYNC_WAIT_MAX_MS;
  }

  const esp_err_t ret = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms));
  if (ret == ESP_OK) {
    s_synced = true;
    return ESP_OK; /* 成功日志由 sync_cb 打，这里不重复 */
  }
  ESP_LOGW(TAG, "SNTP 同步失败(%s, %u ms)：右上角时间显示 --:--",
           esp_err_to_name(ret), (unsigned)timeout_ms);
  return ret;
}

bool time_sync_valid(void) {
  return s_synced || (time(NULL) >= TIME_SYNC_MIN_VALID_EPOCH);
}

bool time_sync_synced_this_boot(void) { return s_net_synced; }

esp_err_t time_sync_wait_net_sync(uint32_t timeout_ms, uint32_t slice_ms,
                                  void (*feed_cb)(void)) {
  if (s_net_synced) {
    return ESP_OK; /* 本次已经与网络校过时 */
  }
  if (!s_started) {
    return ESP_ERR_INVALID_STATE;
  }
  if (timeout_ms > TIME_SYNC_WAIT_MAX_MS) {
    timeout_ms = TIME_SYNC_WAIT_MAX_MS;
  }
  if (slice_ms == 0u) {
    slice_ms = 500u;
  }

  /* 与 time_sync_wait_feeding() 结构相同，只有判据不同：
     这里等的是 s_net_synced（SNTP 回调置位），而不是 time_sync_valid()
     （复位后因 RTC 保留而恒真 ⇒ 会立刻返回，等不到网络）。 */
  uint32_t waited = 0;
  while (waited < timeout_ms) {
    if (feed_cb != NULL) {
      feed_cb(); /* 先喂再等：保证进入本函数到第一次喂狗之间无额外延迟 */
    }
    const uint32_t step = (timeout_ms - waited < slice_ms)
                              ? (timeout_ms - waited)
                              : slice_ms;
    vTaskDelay(pdMS_TO_TICKS(step));
    waited += step;

    if (s_net_synced) {
      return ESP_OK;
    }
  }
  return ESP_ERR_TIMEOUT;
}

esp_err_t time_sync_restart(void) {
  if (!s_started) {
    return time_sync_start(); /* 还没启动过 ⇒ 走正常启动路径 */
  }

  /* 1) 复位「本次已网络校时」标记。
        WiFi 重连后 IP / DNS / 链路都可能变了，上次校时的结论不再代表当前
        链路；开机补授时路径上该标记本来就是 false，复位无副作用。
        **只动这一个标记**：s_synced 与系统时间都不碰 ⇒ time_sync_valid()
        不受影响，屏上时间照常走，不会闪回 --:--。 */
  s_net_synced = false;

  /* 2) 官方 restart 语义：esp_netif_sntp_start() = sntp_stop() + sntp_init()，
        lwIP 的 sntp_init() 会立即发出第一个请求（本工程已关 SNTP_STARTUP_DELAY）。
        否则要等 lwIP 成功后的下一次周期轮询 = CONFIG_LWIP_SNTP_UPDATE_DELAY
        （本工程 3600000 ms = 1 小时）。 */
  const esp_err_t ret = esp_netif_sntp_start();
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "重新发起 NTP 校时失败: %s", esp_err_to_name(ret));
    return ret;
  }
  ESP_LOGI(TAG, "已重新发起一次 NTP 校时");
  return ESP_OK;
}

/* ── 分片等待（供已订阅 TWDT 的任务使用）──
   不能复用 esp_netif_sntp_sync_wait()：它一次阻塞整个 timeout，
   在 5s 超时的 TWDT 下必然误报。这里自己轮询 time_sync_valid()，
   每片只阻塞 slice_ms，片间调用 feed_cb() 喂狗。 */
esp_err_t time_sync_wait_feeding(uint32_t timeout_ms, uint32_t slice_ms,
                                 void (*feed_cb)(void)) {
  if (time_sync_valid()) {
    s_synced = true;
    return ESP_OK; /* 已经同步过（含 1h 自动重同步）不用等 */
  }
  if (!s_started) {
    return ESP_ERR_INVALID_STATE;
  }
  if (timeout_ms > TIME_SYNC_WAIT_MAX_MS) {
    timeout_ms = TIME_SYNC_WAIT_MAX_MS;
  }
  if (slice_ms == 0u) {
    slice_ms = 500u;
  }

  uint32_t waited = 0;
  while (waited < timeout_ms) {
    /* 先喂再等：保证"进入本函数"到"第一次喂狗"之间没有额外延迟 */
    if (feed_cb != NULL) {
      feed_cb();
    }
    const uint32_t step = (timeout_ms - waited < slice_ms)
                              ? (timeout_ms - waited)
                              : slice_ms;
    vTaskDelay(pdMS_TO_TICKS(step));
    waited += step;

    if (time_sync_valid()) {
      s_synced = true;
      return ESP_OK; /* 成功日志由 sync_cb 打，这里不重复 */
    }
  }

  ESP_LOGW(TAG, "SNTP 同步失败(超时 %u ms)：右上角时间显示 --:--",
           (unsigned)timeout_ms);
  return ESP_ERR_TIMEOUT;
}

bool time_sync_get_hhmm(uint8_t *hour, uint8_t *minute) {
  if (hour == NULL || minute == NULL) {
    return false;
  }
  const time_t now = time(NULL);
  if (now < TIME_SYNC_MIN_VALID_EPOCH) {
    return false; /* 未同步：RTC 还在 1970 年附近，显示 --:-- */
  }
  struct tm tm_local;
  if (localtime_r(&now, &tm_local) == NULL) {
    return false;
  }
  *hour = (uint8_t)tm_local.tm_hour;
  *minute = (uint8_t)tm_local.tm_min;
  return true;
}

bool time_sync_get_hms(uint8_t *hour, uint8_t *minute, uint8_t *second) {
  if (hour == NULL || minute == NULL || second == NULL) {
    return false;
  }
  const time_t now = time(NULL);
  if (now < TIME_SYNC_MIN_VALID_EPOCH) {
    return false; /* 与 get_hhmm/get_ymd 同一判据，保证 time_valid 一致 */
  }
  struct tm tm_local;
  if (localtime_r(&now, &tm_local) == NULL) {
    return false;
  }
  *hour = (uint8_t)tm_local.tm_hour;
  *minute = (uint8_t)tm_local.tm_min;
  *second = (uint8_t)tm_local.tm_sec;
  return true;
}

bool time_sync_get_ymd(uint16_t *year, uint8_t *month, uint8_t *day,
                       uint8_t *weekday) {  if (year == NULL || month == NULL || day == NULL || weekday == NULL) {
    return false;
  }
  const time_t now = time(NULL);
  if (now < TIME_SYNC_MIN_VALID_EPOCH) {
    return false; /* 与 time_sync_get_hhmm() 同一判据，保证两者有效位一致 */
  }
  struct tm tm_local;
  if (localtime_r(&now, &tm_local) == NULL) {
    return false;
  }
  *year = (uint16_t)(tm_local.tm_year + 1900);
  *month = (uint8_t)(tm_local.tm_mon + 1);
  *day = (uint8_t)tm_local.tm_mday;
  *weekday = (uint8_t)tm_local.tm_wday; /* 0 = 星期日 */
  return true;
}

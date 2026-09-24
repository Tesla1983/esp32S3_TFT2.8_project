#include "wifi.h"

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/ip4_addr.h"
#include "nvs_flash.h"

#define WIFI_CONNECTED_BIT BIT0

static const char *TAG = "wifi_manager";

static EventGroupHandle_t s_wifi_event_group;

static char s_ip_string[16];

static bool s_connected = false;

/* 成功拿到 IP 的次数（单调递增，成功与否都不清零）。
   外部用它做**边沿检测**："数值变了 ⇒ 刚重新连上" —— 用于 WiFi 恢复后立刻
   补一次 NTP 校时（见 main.c 稳态循环）。不用 wifi_is_connected() 的布尔值，
   是因为布尔无法区分"一直连着"与"断了又连上"。 */
static volatile uint32_t s_connect_gen = 0;

static esp_event_handler_instance_t wifi_instance;
static esp_event_handler_instance_t ip_instance;

/* ══════════════════════════════════════════════════════════════════════════
   P1-5：R7 断线/失败重连状态机
   ══════════════════════════════════════════════════════════════════════════

   ── 改动前的行为（= 本模块要修掉的东西）──
   原实现在事件处理器里只做一件事：
       WIFI_EVENT_STA_DISCONNECTED  ⇒  esp_wifi_connect();
   它有四个真实缺陷，全部与"长时间无人值守"直接相关：

     1) **无退避**。只要 AP 不可达（断电/改密码/信号盲区），驱动会在每次
        尝试失败后立刻回调本处理器，处理器又立刻 esp_wifi_connect() ⇒ 以
        驱动允许的最高频率空转。后果是日志刷屏、射频长时间满功率、耗电上升。
        （官方示例也是这么写的，但官方示例是"演示"，不是长稳设备。）
     2) **返回码被忽略**。esp_wifi_connect() 在 STA 未启动 / 状态机不允许时
        会返回 ESP_ERR_WIFI_STATE / ESP_ERR_WIFI_NOT_STARTED。原写法丢弃返回
        值 ⇒ 那一次"发起失败"之后**再没有任何东西会重试**，设备永久离线，
        而且日志上看不出异常（最后一句是 "Disconnected, reason=..."）。
     3) **无状态可见性**。外部只能拿到布尔 s_connected，无法区分
        "正在连接" / "正在退避等待" / "已放弃"，GUI 与诊断都无法表达。
     4) **破坏了"主动断开"的语义**。wifi_disconnect() 之后会被自动重连
        立刻拉回来，调用者无法真正停下来。

   ── 现在的状态机 ──
                 wifi_init() → WIFI_EVENT_STA_START
                             │
                             ▼
                       ┌─────────────┐  esp_wifi_connect() 返回错误
                       │ CONNECTING  │────────────────────────┐
                       └─────────────┘                        │
                         │        ▲                           ▼
                 GOT_IP  │        │ 退避到点 / 看门狗超时   ┌───────────┐
                         │        └─────────────────────────│  BACKOFF  │
                         ▼                                  └───────────┘
                   ┌─────────────┐    STA_DISCONNECTED            ▲
                   │  CONNECTED  │────────────────────────────────┘
                   └─────────────┘

     · IDLE      —— wifi_init 之前；或调用 wifi_disconnect() 后（停止自动重连）
     · 退避时长  = min(500ms << 连续失败次数, 30s)，**成功一次即归零**
                   ⇒ 500 / 1000 / 2000 / 4000 / 8000 / 16000 / 30000 / 30000 ...
     · 连接看门狗 = CONNECTING 状态停留超过 45s 且期间无任何事件 ⇒ 判本次失败，
                   重新发起并升级退避。这是"驱动该报却没报"时的兜底。

   ── 谁来驱动（重要）──
   **不新增任务、不新增定时器**：时钟由 wifi_task 既有的两个循环提供 ——
   引导期 100ms 轮询循环 + 稳态 500ms 分片循环，两处都调 wifi_reconnect_tick()。
   wifi_task 本来就被 TWDT 订阅（喂狗间隔 ≤500ms），所以"状态机时钟停了"
   必然被 L1 看门狗抓住，不需要再加一层心跳（沿用"只增不改"原则）。

   ── 日志节流 ──
   退避到 30s 后，一次失败产生 1 条 W + 偶尔 1 条 I，已被压到 ≤2 条/分钟。
   重连尝试的 INFO 只在前 5 次以及每 10 次打一条（72h 场景下不刷屏）；
   "已断开"仍逐条打 W —— 那是事实，且频率已受退避约束。
   ══════════════════════════════════════════════════════════════════════════ */

#define WIFI_RETRY_BASE_MS 500u         /* 首次退避时长 */
#define WIFI_RETRY_CAP_MS 30000u        /* 退避上限（此后恒定 30s 一次） */
#define WIFI_CONNECT_WATCHDOG_MS 45000u /* CONNECTING 停留上限 */
#define WIFI_RETRY_LOG_VERBOSE_N 5u     /* 前 N 次逐条打 */
#define WIFI_RETRY_LOG_EVERY 10u        /* 之后每 N 次打一条 */

static volatile wifi_state_t s_state = WIFI_STATE_IDLE;
/* 连续失败次数：驱动指数退避，成功一次即归零 */
static uint32_t s_fail_streak = 0;
/* 累计重连发起次数：成功连上后归零，离线期间应持续增长（可外部验证） */
static uint32_t s_retry_total = 0;
/* BACKOFF：到点重连的时刻；CONNECTING：看门狗判决时刻。µs，0 = 未设 */
static int64_t s_deadline_us = 0;
/* 进入当前状态的时刻，供 wifi_get_state_age_ms() */
static int64_t s_state_since_us = 0;
static volatile int s_last_reason = 0;
/* 用户 wifi_disconnect() 后置 false，wifi_reconnect() 复位；开机默认自动重连 */
static bool s_auto_reconnect = true;

static const char *const s_state_names[] = {
    [WIFI_STATE_IDLE] = "IDLE",
    [WIFI_STATE_CONNECTING] = "CONNECTING",
    [WIFI_STATE_CONNECTED] = "CONNECTED",
    [WIFI_STATE_BACKOFF] = "BACKOFF",
};
_Static_assert(sizeof(s_state_names) / sizeof(s_state_names[0]) ==
                   (size_t)(WIFI_STATE_BACKOFF + 1),
               "新增连接状态后必须同步 s_state_names 表");

/* ── 前向声明：C 需先声明后使用（P0-1 已踩过一次）── */
static esp_err_t wifi_do_connect(void);
static void wifi_schedule_retry(void);

/* ── 状态快照 API ─────────────────────────────────────────────────────── */

wifi_state_t wifi_get_state(void) { return s_state; }

const char *wifi_state_name(wifi_state_t state) {
  if ((size_t)state >= sizeof(s_state_names) / sizeof(s_state_names[0])) {
    return "UNKNOWN";
  }
  return s_state_names[state];
}

uint32_t wifi_get_retry_count(void) { return s_retry_total; }

uint32_t wifi_get_connect_generation(void) { return s_connect_gen; }

uint32_t wifi_get_fail_streak(void) { return s_fail_streak; }

int wifi_get_last_disconnect_reason(void) { return s_last_reason; }

uint32_t wifi_get_state_age_ms(void) {
  if (s_state_since_us == 0) {
    return 0; /* 还没进过任何状态 */
  }
  return (uint32_t)((esp_timer_get_time() - s_state_since_us) / 1000);
}

/* ── 内部实现 ─────────────────────────────────────────────────────────── */

static void wifi_set_state(wifi_state_t st) {
  if (s_state == st) {
    return; /* 幂等：不刷新 s_state_since_us，否则"停留时长"永远归零 */
  }
  s_state = st;
  s_state_since_us = esp_timer_get_time();
}

/** 指数退避：连续失败 streak 次（从 0 起算）后应等待 min(500ms << streak, 30s) */
static uint32_t wifi_backoff_ms(uint32_t streak) {
  uint32_t delay = WIFI_RETRY_BASE_MS;
  for (uint32_t i = 0; i < streak && delay < WIFI_RETRY_CAP_MS; ++i) {
    delay <<= 1;
    if (delay > WIFI_RETRY_CAP_MS) {
      delay = WIFI_RETRY_CAP_MS;
    }
  }
  return delay;
}

/** 是否该打印这一轮的重连日志（前 N 次逐条，之后每 N 次一条） */
static inline bool wifi_retry_log_visible(uint32_t n) {
  return (n <= WIFI_RETRY_LOG_VERBOSE_N) || ((n % WIFI_RETRY_LOG_EVERY) == 0u);
}

/** 记一次失败 ⇒ 升级退避并进入 BACKOFF */
static void wifi_schedule_retry(void) {
  s_fail_streak++;
  const uint32_t delay = wifi_backoff_ms(s_fail_streak - 1u);
  s_deadline_us = esp_timer_get_time() + (int64_t)delay * 1000;
  wifi_set_state(WIFI_STATE_BACKOFF);
  if (wifi_retry_log_visible(s_fail_streak)) {
    ESP_LOGI(TAG, "退避 %u ms 后重连（连续失败 %u 次）", (unsigned)delay,
             (unsigned)s_fail_streak);
  }
}

/** 真正发起一次连接，并按结果落到 CONNECTING 或 BACKOFF */
static esp_err_t wifi_do_connect(void) {
  s_retry_total++;

  const esp_err_t err = esp_wifi_connect();
  if (err != ESP_OK) {
    /* ⚠️ 这条日志对应原实现最致命的盲区：返回码被丢弃 ⇒ 永久离线且无声。
       现在显式记录，并立刻排下一次退避重试。 */
    s_retry_total--; /* 发起都没成功，不占用重连计数（避免计数虚高） */
    ESP_LOGE(TAG, "发起连接失败: %s (%d)", esp_err_to_name(err), (int)err);
    wifi_schedule_retry();
    return err;
  }

  s_deadline_us = esp_timer_get_time() + (int64_t)WIFI_CONNECT_WATCHDOG_MS * 1000;
  wifi_set_state(WIFI_STATE_CONNECTING);

  if (wifi_retry_log_visible(s_retry_total)) {
    ESP_LOGI(TAG, "发起连接（第 %u 次，连续失败 %u 次）", (unsigned)s_retry_total,
             (unsigned)s_fail_streak);
  }
  return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    ESP_LOGI(TAG, "STA 已启动，发起首次连接");
    s_fail_streak = 0;
    s_retry_total = 0;
    wifi_do_connect(); /* 成功则置 CONNECTING，失败则置 BACKOFF */
  }

  else if (event_base == WIFI_EVENT &&
           event_id == WIFI_EVENT_STA_DISCONNECTED) {
    wifi_event_sta_disconnected_t *event =
        (wifi_event_sta_disconnected_t *)event_data;

    s_last_reason = event->reason;

    ESP_LOGW(TAG, "已断开：reason=%d（当时状态 %s）", event->reason,
             wifi_state_name(s_state));

    s_connected = false;
    /* 断开后旧 IP 已无意义。原实现保留旧值，上层若读它就会拿到一个
       连不上的地址（本工程当前只有引导日志会读，故此处改动无行为影响，
       但把"无效地址"留在缓存里是隐患）。 */
    s_ip_string[0] = '\0';

    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

    if (!s_auto_reconnect) {
      /* 用户 wifi_disconnect() 主动断开：不再拉起 */
      s_deadline_us = 0;
      wifi_set_state(WIFI_STATE_IDLE);
      ESP_LOGI(TAG, "自动重连已关闭（主动断开），保持离线");
      return;
    }
    wifi_schedule_retry();
  }

  else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

    snprintf(s_ip_string, sizeof(s_ip_string), IPSTR,
             IP2STR(&event->ip_info.ip));

    ESP_LOGI(TAG, "已连接，IP: %s（本次共发起 %u 次连接）", s_ip_string,
             (unsigned)s_retry_total);

    s_connected = true;

    /* 成功 ⇒ 退避完全归零。
       这一条是指数退避能长期工作的关键：否则每次短暂抖动都会把退避
       推到上限，链路恢复后还要白等 30s 才重连。 */
    s_fail_streak = 0;
    s_retry_total = 0;
    s_deadline_us = 0;
    wifi_set_state(WIFI_STATE_CONNECTED);
    s_connect_gen++; /* 连接代次 +1：外部据此判断"刚重新连上" */

    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
  }
}

esp_err_t wifi_init(const char *ssid, const char *password,
                    const char *hostname) {
  esp_err_t ret = nvs_flash_init();

  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    /* 🔴 此处**刻意不调 nvs_flash_erase()**。
       nvs_flash_erase() 是**分区级**擦除，会连同本工程 NVS 里 `gyrocal`
       命名空间（components/gyro_tempcal 的陀螺温漂标定模型）一起抹掉 ——
       那份模型是现场实测攒出来的，代码里没有备份、擦掉无法恢复。
       代价不对称：WiFi 凭据来自编译期常量（main/password.h），**不依赖 NVS**
       ⇒ "不擦"的代价只是本次开机 NVS 不可用（gyro_tempcal 已有 nvs_open
       失败容错，会退化成"无历史模型"继续跑）；而"擦"的代价是几千次上电
       才攒出来的一份标定。触发条件（无空闲页 / 版本不匹配）罕见，后果不等价。 */
    ESP_LOGE(TAG, "NVS 初始化失败(%s)：本工程不擦 NVS 分区（会丢 gyrocal 标定），"
                  "本次运行 NVS 不可用",
             esp_err_to_name(ret));
  }

  s_wifi_event_group = xEventGroupCreate();

  ESP_ERROR_CHECK(esp_netif_init());

  ESP_ERROR_CHECK(esp_event_loop_create_default());

  esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();

  if (hostname != NULL) {
    ESP_ERROR_CHECK(esp_netif_set_hostname(sta_netif, hostname));

    ESP_LOGI(TAG, "Hostname: %s", hostname);
  }

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();

  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, &wifi_instance));

  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, &ip_instance));

  wifi_config_t wifi_config = {0};

  strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));

  strncpy((char *)wifi_config.sta.password, password,
          sizeof(wifi_config.sta.password));

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

  ESP_ERROR_CHECK(esp_wifi_start());

  return ESP_OK;
}

void wifi_wait_connected(void) { wifi_wait_connected_timeout(0); }

bool wifi_wait_connected_timeout(uint32_t timeout_ms) {
  TickType_t ticks =
      (timeout_ms == 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
  EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT,
                                         pdFALSE, pdTRUE, ticks);
  return (bits & WIFI_CONNECTED_BIT) != 0;
}

bool wifi_is_connected(void) { return s_connected; }

esp_err_t wifi_disconnect(void) {
  /* 语义澄清（P1-5 改动点）：这是"主动断开"，调用者要的是**停下来**。
     只调 esp_wifi_disconnect() 不够 —— 断开事件里的自动重连会立刻把它
     拉回来，调用者根本无法停止。因此显式关闭自动重连。 */
  s_auto_reconnect = false;
  s_deadline_us = 0;
  wifi_set_state(WIFI_STATE_IDLE);
  return esp_wifi_disconnect();
}

esp_err_t wifi_reconnect(void) {
  /* 恢复自动重连，清零退避，并**立刻**发起一次（不等退避到点） */
  s_auto_reconnect = true;
  s_fail_streak = 0;
  return wifi_do_connect();
}

/**
 * ── 状态机时钟 ──
 * 由 wifi_task 的 100ms（引导期）/ 500ms（稳态）循环驱动，见 wifi.h 的说明。
 *
 * 两个待决条件：
 *   · BACKOFF 到点  ⇒ 发起连接
 *   · CONNECTING 超时 ⇒ 连接看门狗判失败（驱动层既没回 GOT_IP 也没回
 *     DISCONNECTED 的少数场景；不兜底则状态机永远停在 CONNECTING，
 *     设备静默离线而 L1 看门狗一切正常 —— 正是"假活"的又一形态）
 */
void wifi_reconnect_tick(void) {
  if (!s_auto_reconnect) {
    return; /* 主动断开态：不做任何事 */
  }

  const int64_t now = esp_timer_get_time();

  switch (s_state) {
  case WIFI_STATE_BACKOFF:
    if (s_deadline_us != 0 && now >= s_deadline_us) {
      wifi_do_connect();
    }
    break;

  case WIFI_STATE_CONNECTING:
    if (s_deadline_us != 0 && now >= s_deadline_us) {
      ESP_LOGW(TAG, "连接看门狗超时（%u ms 内既无 GOT_IP 也无 DISCONNECTED），"
                    "判定本次尝试失败",
               (unsigned)WIFI_CONNECT_WATCHDOG_MS);
      wifi_schedule_retry();
    }
    break;

  default: /* IDLE / CONNECTED：无事可做 */
    break;
  }
}

/* ── 演练钩子（见 wifi.h；WIFI_RECONNECT_DRILL == 0 时为空实现）── */
esp_err_t wifi_drill_force_drop(void) {
#if WIFI_RECONNECT_DRILL == 1
  ESP_LOGW(TAG, "【P1-5 演练】强制断开一次（自动重连保持打开）");
  return esp_wifi_disconnect();
#else
  return ESP_ERR_NOT_SUPPORTED;
#endif
}

int8_t wifi_get_rssi(void) {
  int rssi = 0;

  if (!s_connected)
    return -127;

  if (esp_wifi_sta_get_rssi(&rssi) != ESP_OK)
    return -127;

  return rssi;
}

const char *wifi_get_ip(void) { return s_ip_string; }

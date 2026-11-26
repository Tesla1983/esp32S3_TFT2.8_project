/**
 * @file mqtt_learn_main.c
 * @brief esp-mqtt 最小可运行范例：从"连上 broker"到"至少一次投递"，一步一个脚印。
 *
 * 这个文件是从主工程的 `main/mqtt_report.c` 抽出来重写的**教学版**：
 *   · 去掉了 JSON 组包、错误环、固件身份、凭据外置 —— 那些是业务，不是 MQTT；
 *   · 保留了全部骨架：配置 → 事件 → 等连接 → 发布 → 订阅 → 重连 → 至少一次；
 *   · 每一节都能单独删掉，删了不影响前面的节（顺序读下去即可）。
 *
 * 读法建议：先读第 0 节改掉 WiFi/broker 两处，编译烧录，对着串口日志把
 * 第 1..7 节逐条走一遍；跑通之后再回去看 `main/mqtt_report.c`。
 *
 * ── 目录 ────────────────────────────────────────────────────────────────
 *   §0 你要改的两处
 *   §1 客户端配置：每个字段为什么是这个值
 *   §2 事件回调：只做四件事，绝不阻塞
 *   §3 用事件组等连接（不要轮询）
 *   §4 发布：QoS0 vs QoS1，msg_id 与 PUBACK 的配对
 *   §5 订阅：收到自己发的消息（验证双向链路）
 *   §6 断线：组件自带退避，我们只统计
 *   §7 至少一次：一次一条在飞 + 断线不 ack + 重连重发
 *   §8 WiFi（与 MQTT 无关，但跑范例需要）
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "nvs_flash.h"

static const char *TAG = "mqtt_learn";

/* ══════════════════════════════════════════════════════════════════════════
   §0 你要改的两处
   ══════════════════════════════════════════════════════════════════════════ */

/** WiFi 账号。改成本地可用的 2.4 GHz 网络（ESP32 不支持 5 GHz）。 */
#define WIFI_SSID "your-ssid"
#define WIFI_PASSWORD "your-password"

/** broker 地址。
 *  · 本机 mosquitto：`mqtt://192.168.1.100:1883`（把 IP 换成跑 broker 的那台机器）
 *  · 公网测试：      `mqtt://broker.emqx.io:1883`
 *  🔴 明文 1883 表示**用户名密码在公网上可被嗅探**；公网 broker 只用测试数据。
 *  🔴 本板（ESP32-S3 + 8 MB PSRAM）内部堆最大连续块约 31 KB；将来上 mqtts://
 *     要额外约 20 KB 内部 RAM 给 mbedTLS，必须重新评估（见 mqtt_report.h 的取舍）。 */
#define MQTT_URI "mqtt://192.168.1.100:1883"

/** 主题前缀。订阅端用 `mosquitto_sub -t 'learn/#' -v` 就能看全。 */
#define TOPIC_PREFIX "learn/demo"

/* ══════════════════════════════════════════════════════════════════════════
   全局状态（教学版故意用最朴素的写法：一个客户端 + 一个事件组 + 几个计数器）
   ══════════════════════════════════════════════════════════════════════════ */

static EventGroupHandle_t s_eg;
#define BIT_MQTT_CONNECTED BIT0
#define BIT_WIFI_CONNECTED BIT1

static esp_mqtt_client_handle_t s_client;

/* 事件回调与主流程之间的"信箱"：只有这几个标量，读写都在 32 位边界上，
   教学版不额外加锁；真实项目里若有多任务共享，必须用临界区/原子。 */
static volatile bool s_connected;
static volatile int s_last_puback_id = -1; /* 最近一个被 broker 确认的 msg_id */
static volatile uint32_t s_rx_count;       /* 收到的消息条数 */
static volatile uint32_t s_err_count;      /* MQTT_EVENT_ERROR 次数 */

/* ══════════════════════════════════════════════════════════════════════════
   §2 事件回调：只做四件事，绝不阻塞
   ══════════════════════════════════════════════════════════════════════════
   这个函数运行在 **esp-mqtt 自己的任务**里（不是 app_main）。所以：

     ✅ 允许：置标志、清标志、记录 msg_id、计数、xEventGroupSetBits
     ❌ 禁止：vTaskDelay / 写文件 / 等信号量 / 解析大 JSON / 调用会阻塞的 API

   一旦在这里阻塞，整个客户端的收发都会停（包括心跳，最终被 broker 判定掉线）。
*/

static void mqtt_event_handler(void *args, esp_event_base_t base, int32_t id,
                               void *event_data) {
  (void)args;
  (void)base;

  /* 事件结构体里 data/topic 都**不带结尾 NUL**，长度另给；
     直接 printf("%s") 会读越界 —— 这是新手最常踩的一个坑。 */
  const esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)event_data;

  switch ((esp_mqtt_event_id_t)id) {
  case MQTT_EVENT_CONNECTED:
    /* 第一件事：置位，让主流程可以往下走。 */
    s_connected = true;
    xEventGroupSetBits(s_eg, BIT_MQTT_CONNECTED);
    ESP_LOGI(TAG, "[2] 已连接 broker，session_present=%d", e->session_present);
    break;

  case MQTT_EVENT_DISCONNECTED:
    s_connected = false;
    xEventGroupClearBits(s_eg, BIT_MQTT_CONNECTED);
    /* 断开时**不要**在这里重连（组件自己会退避重连）；也不要 ack 任何东西 ——
       见 §7：断线不 ack 才换来"至少一次"。 */
    ESP_LOGW(TAG, "[6] 断开（组件自动重连；累计失败 %u 次）",
             (unsigned)s_err_count);
    break;

  case MQTT_EVENT_SUBSCRIBED:
    ESP_LOGI(TAG, "[5] 订阅成功 msg_id=%d", e->msg_id);
    break;

  case MQTT_EVENT_PUBLISHED:
    /* 🔴 QoS1 的"送达"只在这里成立：broker 回了 PUBACK，组件把 msg_id 抛给我们。
       不要在 esp_mqtt_client_publish() 返回后就认为发出去了。 */
    s_last_puback_id = e->msg_id;
    ESP_LOGI(TAG, "[4] 收到 PUBACK msg_id=%d ⇒ 这条 broker 已收下", e->msg_id);
    break;

  case MQTT_EVENT_DATA:
    s_rx_count++;
    ESP_LOGI(TAG, "[5] 收到消息 topic=%.*s payload=%.*s",
             e->topic_len, e->topic, e->data_len, e->data);
    break;

  case MQTT_EVENT_ERROR:
    s_err_count++;
    break;

  default:
    break;
  }
}

/* ══════════════════════════════════════════════════════════════════════════
   §1 客户端配置：每个字段为什么是这个值
   ══════════════════════════════════════════════════════════════════════════
   全部用 designated initializer，未写的字段是 0 = 组件默认值。下面每个非默认
   字段都标了理由 —— 抄配置时把理由一起抄走，比抄数字有用得多。
*/

static esp_err_t mqtt_start(void) {
  const esp_mqtt_client_config_t cfg = {
      .broker.address.uri = MQTT_URI,

      /* client_id 必须**全局唯一**（同一 broker 上两个相同 id 会互相踢下线）。
         真实产品里用 MAC 后缀，这里写死一个便于观察。 */
      .credentials.client_id = "esp32-learn-01",

      /* 心跳 30 s：太小会浪费流量，太大会让 broker 迟迟发现掉线。 */
      .session.keepalive = 30,

      /* 遗嘱（Last Will）：设备异常掉线时由 broker 代发，订阅者据此知道"设备没了"。
         注意 retain=1 ⇒ 新订阅者立刻能看到最后状态；错误上报绝不要用 retain。 */
      .session.last_will =
          {
              .topic = TOPIC_PREFIX "/status",
              .msg = "offline",
              .msg_len = 7,
              .qos = 1,
              .retain = 1,
          },

      /* 🔴 关键：传输层超时。默认 10 000 ms —— 意味着 publish 最坏能卡 10 s。
         1 s 让"最坏阻塞"变成可控量，代价只是慢网络下更早失败（可接受）。 */
      .network.timeout_ms = 1000,

      /* 断线后多久重连一次（组件内部按此间隔重试，并可指数退避）。
         2 s 适合观察；产品里通常 5..30 s。 */
      .network.reconnect_timeout_ms = 2000,

      /* outbox 上限（字节）。源码语义：qos>0 且 outbox 超限时 publish **立即返回 -2**
         （不阻塞、不入队）。设 0 = 不检查 ⇒ 断网时可能无限堆积。 */
      .outbox.limit = 4096,
  };

  s_client = esp_mqtt_client_init(&cfg);
  if (s_client == NULL) {
    ESP_LOGE(TAG, "esp_mqtt_client_init 失败");
    return ESP_FAIL;
  }

  /* 一个回调接全部事件（ESP_EVENT_ANY_ID），你也可以按事件 id 分开注册。 */
  const esp_err_t err =
      esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "注册事件失败: %s", esp_err_to_name(err));
    return err;
  }

  /* start 是非阻塞的：它只拉起组件任务，真正连上会异步给 CONNECTED 事件。 */
  const esp_err_t st = esp_mqtt_client_start(s_client);
  if (st != ESP_OK) {
    ESP_LOGE(TAG, "启动客户端失败: %s", esp_err_to_name(st));
  }
  return st;
}

/* ══════════════════════════════════════════════════════════════════════════
   §3 用事件组等连接（不要轮询）
   ══════════════════════════════════════════════════════════════════════════
   `while (!s_connected) vTaskDelay(500)` 也能用，但：
     · 每 500 ms 醒一次，白耗 CPU；
     · 与"连接失败 → 重试"之间没有明确边界，日志里看不出等待了多久。
   事件组等位则是"谁置位谁唤醒"，零轮询，且带超时。
*/

static bool wait_connected(uint32_t timeout_ms) {
  const EventBits_t bits = xEventGroupWaitBits(
      s_eg, BIT_WIFI_CONNECTED | BIT_MQTT_CONNECTED, pdFALSE, pdTRUE,
      pdMS_TO_TICKS(timeout_ms));
  return (bits & (BIT_WIFI_CONNECTED | BIT_MQTT_CONNECTED)) ==
         (BIT_WIFI_CONNECTED | BIT_MQTT_CONNECTED);
}

/* ══════════════════════════════════════════════════════════════════════════
   §4 发布：QoS0 vs QoS1
   ══════════════════════════════════════════════════════════════════════════
   QoS0：发出去就不管（可能丢）。适合高频、可丢的数据（传感器流）。
   QoS1：broker 必须回 PUBACK；拿到 "至少一次" 语义。适合事件、告警、上报。

   publish 的返回值：>=0 = msg_id（已交给协议栈），-1 = 失败/未连接，
                     -2 = outbox 满（见 §1 的 outbox.limit）。**返回值不是送达确认**。
*/

static void demo_publish_qos0_and_qos1(void) {
  /* QoS0：注意返回值只表示"排队成功" */
  const int id0 = esp_mqtt_client_publish(s_client, TOPIC_PREFIX "/up",
                                          "hello, qos0", 0, 0, 0);
  ESP_LOGI(TAG, "[4] 发布 QoS0 一条（返回值 %d 只代表已交给协议栈）", id0);

  /* QoS1 + retain：状态类消息适合 retain（新订阅者一来就能看到最新状态） */
  const int id1 = esp_mqtt_client_publish(s_client, TOPIC_PREFIX "/status",
                                          "online", 0, 1, 1);
  ESP_LOGI(TAG, "[4] 发布 QoS1(状态, retain=1) msg_id=%d，等 PUBACK…", id1);

  /* 等 PUBACK：判据是 §2 里 MQTT_EVENT_PUBLISHED 记下的 msg_id 与这里一致。
     超时不算失败——只是"还没确认"，真实项目里应重发或记账。 */
  const int64_t deadline = esp_timer_get_time() + 3000 * 1000;
  while (esp_timer_get_time() < deadline) {
    if (s_last_puback_id == id1) {
      ESP_LOGI(TAG, "[4] PUBACK 已到（msg_id=%d）", id1);
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  ESP_LOGW(TAG, "[4] 3 s 内没等到 PUBACK（msg_id=%d）—— 注意这不等于失败", id1);
}

/* ══════════════════════════════════════════════════════════════════════════
   §5 订阅：收到自己发的消息
   ══════════════════════════════════════════════════════════════════════════
   订阅自己发布用的主题，是验证"发布链路真的到了 broker"最便宜的办法 ——
   不需要第二个设备，也不需要看服务端日志。
*/

static void demo_subscribe(void) {
  /* `#` 是通配：匹配本层及以下所有主题；`+` 只匹配一层。 */
  const int sid = esp_mqtt_client_subscribe(s_client, TOPIC_PREFIX "/#", 1);
  ESP_LOGI(TAG, "[5] 订阅 %s/# → msg_id=%d", TOPIC_PREFIX, sid);

  vTaskDelay(pdMS_TO_TICKS(200)); /* 等 SUBACK，教学版用固定延时即可 */
  (void)esp_mqtt_client_publish(s_client, TOPIC_PREFIX "/up",
                                "hello from esp32", 0, 1, 0);
  vTaskDelay(pdMS_TO_TICKS(500));
  ESP_LOGI(TAG, "[5] 自收自发共 %u 条（0 说明订阅或发布有一头没通）",
           (unsigned)s_rx_count);
}

/* ══════════════════════════════════════════════════════════════════════════
   §7 至少一次投递：一次一条在飞 + 断线不 ack + 重连重发
   ══════════════════════════════════════════════════════════════════════════
   这是主工程 mqtt_report.c 的核心机制，剥掉业务后的骨架：

     队列:  [0] [1] [2] [3] …            （真实项目里是 errlog 的环形缓冲）
              ↑ ack 游标
     每拍:  peek(游标) → publish(QoS1) → 等 PUBACK(msg_id 匹配) → 游标++

   为什么断线时不 ack：重连后同一个 pos 会再被 peek 到 ⇒ 重发。
   代价是服务端可能收到重复（用 pos 去重即可）；收益是**一条都不会丢**。

   教学版把队列写成固定数组，只放 4 条，循环投递一遍就结束。
*/

#define DEMO_Q_LEN 4

static const char *const s_demo_q[DEMO_Q_LEN] = {
    "{\"pos\":0,\"msg\":\"第一条\"}",
    "{\"pos\":1,\"msg\":\"第二条\"}",
    "{\"pos\":2,\"msg\":\"第三条\"}",
    "{\"pos\":3,\"msg\":\"最后一条\"}",
};

static void demo_at_least_once(void) {
  uint32_t acked = 0;
  for (uint32_t pos = 0; pos < DEMO_Q_LEN;) {
    /* ① 断线期间不投递也不 ack：位置停在原地，等重连 */
    if (!s_connected) {
      ESP_LOGW(TAG, "[7] pos=%u 等待重连（期间不 ack，重连后重发）", (unsigned)pos);
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    /* ② 发一条，记下 msg_id */
    const int id = esp_mqtt_client_publish(s_client, TOPIC_PREFIX "/report",
                                           s_demo_q[pos], 0, 1, 0);
    if (id < 0) {
      /* -1 未连接 / -2 outbox 满 ⇒ 下一拍重试同一个 pos（不 ack） */
      ESP_LOGW(TAG, "[7] pos=%u 发布失败(%d)，下一拍重试", (unsigned)pos, id);
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    /* ③ 等这条的 PUBACK；超时也**不 ack**（下次重发，宁可重复不可丢） */
    const int64_t deadline = esp_timer_get_time() + 2000 * 1000;
    bool ok = false;
    while (esp_timer_get_time() < deadline) {
      if (s_last_puback_id == id) {
        ok = true;
        break;
      }
      if (!s_connected) {
        break; /* 断了就别等了，保持 pos 不变 */
      }
      vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (ok) {
      ESP_LOGI(TAG, "[7] 队列投递: pos=%u 已确认（累计 %u/%d）", (unsigned)pos,
               (unsigned)(acked + 1), DEMO_Q_LEN);
      acked++;
      pos++; /* 只有到这里才推进游标 */
    } else {
      ESP_LOGW(TAG, "[7] pos=%u 未确认（超时或断线），下一拍重发", (unsigned)pos);
    }
  }
  ESP_LOGI(TAG, "[7] 队列排空：%u 条全部确认", (unsigned)acked);
}

/* ══════════════════════════════════════════════════════════════════════════
   §6 断线：组件自带退避，我们只统计
   ══════════════════════════════════════════════════════════════════════════
   esp-mqtt 在 DISCONNECTED 之后会按 `network.reconnect_timeout_ms` 自己重连，
   不需要（也不应该）在回调里手动重连 —— 手动重连会和组件内部的重连打架，
   表现为"连接风暴"。

   我们要做的只有两件事：
     · 统计失败次数（日志/上报用）；
     · **业务侧**决定"断线期间该做什么"（本范例：不 ack、暂停投递）。
   下面这个函数只是把"断线"演示出来：停掉客户端 3 s 再启动。
*/

static void demo_disconnect_and_recover(void) {
  ESP_LOGW(TAG, "[6] 主动断开 3 s，观察自动重连…");
  (void)esp_mqtt_client_stop(s_client);
  vTaskDelay(pdMS_TO_TICKS(3000));

  const esp_err_t err = esp_mqtt_client_start(s_client);
  ESP_LOGI(TAG, "[6] 重新 start → %s；等 CONNECTED…", esp_err_to_name(err));

  if (wait_connected(15000)) {
    ESP_LOGI(TAG, "[6] 已恢复连接");
  } else {
    ESP_LOGW(TAG, "[6] 15 s 内未恢复 —— 检查 broker 是否还在");
  }
}

/* ══════════════════════════════════════════════════════════════════════════
   §8 WiFi（与 MQTT 无关，但跑范例需要）
   ══════════════════════════════════════════════════════════════════════════ */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id,
                               void *data) {
  (void)arg;
  (void)data;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    (void)esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    /* 断开就重连：WiFi 层没有 esp-mqtt 那样的自动退避，必须自己重连。
       生产代码在这里要加退避计数，避免"密码错→狂重连"刷日志。 */
    ESP_LOGW(TAG, "[8] WiFi 断开，重连中…");
    (void)esp_wifi_connect();
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
    ESP_LOGI(TAG, "[8] 拿到 IP: " IPSTR, IP2STR(&ev->ip_info.ip));
    xEventGroupSetBits(s_eg, BIT_WIFI_CONNECTED);
  }
}

static esp_err_t wifi_start(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_RETURN_ON_ERROR(err, TAG, "nvs_flash_init");

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  (void)esp_netif_create_default_wifi_sta();

  wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&ic));

  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                             wifi_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             wifi_event_handler, NULL));

  /* 🔴 ssid/password 是 uint8_t[32]/[64]，不是字符串 ⇒ 必须 memcpy，
       直接 `.ssid = WIFI_SSID` 编不过。 */
  wifi_config_t wc = {0};
  memcpy(wc.sta.ssid, WIFI_SSID, strlen(WIFI_SSID));
  memcpy(wc.sta.password, WIFI_PASSWORD, strlen(WIFI_PASSWORD));
  wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
  ESP_ERROR_CHECK(esp_wifi_start());
  return ESP_OK;
}

/* ══════════════════════════════════════════════════════════════════════════
   主流程：按 §1..§7 的顺序走一遍
   ══════════════════════════════════════════════════════════════════════════ */

void app_main(void) {
  s_eg = xEventGroupCreate();
  if (s_eg == NULL) {
    ESP_LOGE(TAG, "事件组创建失败");
    return;
  }

  ESP_LOGI(TAG, "===== mqtt_learn 开始 =====");

  /* §8：先有网，才有 MQTT */
  ESP_ERROR_CHECK(wifi_start());
  if ((xEventGroupWaitBits(s_eg, BIT_WIFI_CONNECTED, pdFALSE, pdTRUE,
                           pdMS_TO_TICKS(20000)) & BIT_WIFI_CONNECTED) == 0) {
    ESP_LOGE(TAG, "20 s 未连上 WiFi —— 检查 SSID/密码/2.4 GHz");
    return;
  }

  /* §1 + §2：建客户端、注册回调、启动 */
  if (mqtt_start() != ESP_OK) {
    return;
  }

  /* §3：等连接（不是轮询） */
  if (!wait_connected(15000)) {
    ESP_LOGE(TAG, "15 s 未连上 broker —— 检查 MQTT_URI 是否可达"
                  "（Windows 防火墙 / broker 是否 listen 0.0.0.0）");
    return;
  }

  /* §4：两种 QoS */
  demo_publish_qos0_and_qos1();

  /* §5：订阅 + 自收自发 */
  demo_subscribe();

  /* §7：至少一次投递 */
  demo_at_least_once();

  /* §6：断开再恢复（放最后，否则前面的演示会被打断） */
  demo_disconnect_and_recover();

  ESP_LOGI(TAG, "===== 演示结束：断开即停（客户端仍在跑，可继续观察重连）=====");
  /* 真实项目在这里不该 destroy：客户端任务仍在后台维持连接。
     教学版保留进程运行，便于你在串口继续看日志。 */
}

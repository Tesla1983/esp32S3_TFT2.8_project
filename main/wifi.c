#include "wifi.h"

#include <string.h>

#include "errlog.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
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
   并发模型：单一状态所有者（2026-12-30 审计 P2 修复）
   ══════════════════════════════════════════════════════════════════════════

   修前的问题：esp_event 回调（默认事件循环任务）与 wifi_task（调
   wifi_reconnect_tick）都会直接读写 s_state / s_deadline_us / s_fail_streak /
   s_retry_total / s_auto_reconnect / s_connected。`volatile` 只保证单次读写
   不被缓存，**不能**保证多变量状态转换的原子性：
     · wifi_task 读到 CONNECTING 且看门狗到点 ⇒ 准备判超时进 BACKOFF；
     · 同一时刻事件回调收到 GOT_IP，把状态置为 CONNECTED；
     · wifi_task 继续按旧判断调用 wifi_schedule_retry() ⇒ 状态被拽回 BACKOFF。
   结果是"其实已经拿到 IP 却进入退避、重复连接"。

   现在的规则：
     · 事件回调只做一件事 —— 把事件塞进 s_msg_queue（xQueueSend 超时 0）；
     · 只有 wifi_task（通过 wifi_reconnect_tick）拥有并修改状态机变量；
     · wifi_disconnect()/wifi_reconnect() 变成投递给所有者的命令消息
       （所有者任务自己调用时直接执行）；非所有者任务等待回执信号量；
     · 外部只读接口读 s_pub 快照（s_mux 临界区保护，写入只发生在所有者任务
       调 wifi_publish() 时），不会读到"半次状态转换"。
   ══════════════════════════════════════════════════════════════════════════ */

typedef enum {
  WIFI_MSG_STA_START = 0,
  WIFI_MSG_STA_DISCONNECTED,
  WIFI_MSG_GOT_IP,
  WIFI_MSG_CMD_DISCONNECT,
  WIFI_MSG_CMD_RECONNECT,
} wifi_msg_kind_t;

typedef struct {
  uint8_t kind;    /* wifi_msg_kind_t */
  int32_t reason;  /* STA_DISCONNECTED: 驱动 reason */
  uint32_t ip;     /* GOT_IP: esp_ip4_addr_t.addr（网络字节序原值） */
  uint32_t req_id; /* 命令请求编号（事件为 0）；回执按此编号匹配 */
} wifi_msg_t;

/* 命令执行回执：带 request_id，按编号匹配，避免"超时后命令仍在队列里、
 * 下一个调用者收走上一个命令回执"的串单（2026-12-30 审计 P2-1）。 */
typedef struct {
  uint32_t req_id;
  esp_err_t result;
} wifi_cmd_reply_t;

#define WIFI_MSG_QUEUE_LEN 16
/* 回执队列与消息队列等长：最坏情况下 16 条命令同时在途（调用者已超时释放锁、
 * 所有者一次性排空消息队列并逐条回执），队列短于消息队列就可能丢回执。 */
#define WIFI_REPLY_QUEUE_LEN WIFI_MSG_QUEUE_LEN

#if WIFI_CMD_DRILL == 1
/* ── 跨任务命令回执压测（仅 WIFI_CMD_DRILL==1 时编译，见 wifi.h）── */
#define WIFI_CMD_DRILL_OWNER_DELAY_MS 1200u /* > 调用者 1000ms 等待上限 */
#define WIFI_CMD_DRILL_WORKERS 2
#define WIFI_CMD_DRILL_ITERS 60
#define WIFI_CMD_DRILL_CYCLES 3

typedef struct {
  uint32_t enqueued;       /* 非所有者调用成功入队的命令数 */
  uint32_t matched;        /* 调用者拿到 req_id 匹配回执的次数 */
  uint32_t reply_timeouts; /* 等待本人回执超时（1s）次数 */
  uint32_t lock_timeouts;  /* 等待命令锁（1s）超时次数 */
  uint32_t stale_drained;  /* 入队前 drain 丢弃的旧回执数 */
  uint32_t stale_skipped;  /* 等待循环内按 req_id 不匹配丢弃的回执数 */
  uint32_t send_fails;     /* 消息队列满导致入队失败次数 */
  uint32_t replies_sent;   /* 所有者成功入回执队列的条数 */
  uint32_t replies_lost;   /* 回执队列满/未建导致丢失条数 */
  uint32_t slow_injected;  /* 所有者延迟注入次数 */
} wifi_cmd_diag_t;

static wifi_cmd_diag_t s_diag;
static portMUX_TYPE s_diag_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_drill_slow_left;  /* 还剩几条命令需要注入所有者延迟 */
static volatile uint32_t s_drill_workers_done;

#define WIFI_DIAG_INC(field)                                                   \
  do {                                                                         \
    portENTER_CRITICAL(&s_diag_mux);                                           \
    s_diag.field++;                                                            \
    portEXIT_CRITICAL(&s_diag_mux);                                            \
  } while (0)

static wifi_cmd_diag_t wifi_diag_snapshot(void) {
  wifi_cmd_diag_t out;
  portENTER_CRITICAL(&s_diag_mux);
  out = s_diag;
  portEXIT_CRITICAL(&s_diag_mux);
  return out;
}
#else
#define WIFI_DIAG_INC(field) ((void)0)
#endif

#if WIFI_CMD_DRILL == 1
static void wifi_cmd_drill_task(void *arg);
#endif

static QueueHandle_t s_msg_queue;      /* 事件回调与状态所有者之间的唯一通道 */
static QueueHandle_t s_reply_queue;    /* 命令执行回执队列（req_id + result） */
static TaskHandle_t s_owner_task;      /* 状态所有者（首次调用 tick 的任务） */
static SemaphoreHandle_t s_cmd_lock;   /* 串行化跨任务命令调用者 */
static uint32_t s_cmd_seq;             /* 命令请求编号发号（s_cmd_lock 内递增） */

/* s_pub 的临界区：所有者写（wifi_publish）、任意任务读（getter）。 */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* 对外只读快照。写入只发生在 wifi_publish()，读取全部在 s_mux 内。 */
typedef struct {
  wifi_state_t state;
  uint32_t fail_streak;
  uint32_t retry_total;
  int64_t state_since_us;
  int last_reason;
  bool connected;
  uint32_t connect_gen;
  char ip[16];
} wifi_pub_state_t;

static wifi_pub_state_t s_pub;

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

/* 以下状态变量**只在状态所有者任务**（wifi_task → wifi_reconnect_tick /
 * 所有者内联命令）里读写；其它任务不得直接触碰，只能通过 getter 读 s_pub。 */
static wifi_state_t s_state = WIFI_STATE_IDLE;
/* 连续失败次数：驱动指数退避，成功一次即归零 */
static uint32_t s_fail_streak = 0;
/* 累计重连发起次数：成功连上后归零，离线期间应持续增长（可外部验证） */
static uint32_t s_retry_total = 0;
/* BACKOFF：到点重连的时刻；CONNECTING：看门狗判决时刻。µs，0 = 未设 */
static int64_t s_deadline_us = 0;
/* 进入当前状态的时刻，供 wifi_get_state_age_ms() */
static int64_t s_state_since_us = 0;
static int s_last_reason = 0;
/* 用户 wifi_disconnect() 后置 false，wifi_reconnect() 复位；开机默认自动重连 */
static bool s_auto_reconnect = true;

/* 【本批】错误档案的降频状态。理由见 `wifi_event_handler` 里埋点处的注释：
   WiFi 长期连不上时退避到 30 s 一次，8 h 最坏能产生近千条网络事件
   （≈160 KB），足以把 16 KB 错误环冲刷好几轮 ⇒ **必须降频**，否则
   "最早的那条"永远留不住。

   `s_errlog_net_seen` 是**网络异常累计计数器**：断开、连接看门狗超时、
   发起连接失败三种表现共用它。它们本质是同一件事（连不上）的不同形态，
   合用一个计数器才能让"每 64 次最多留 3 条"这个上界成立（三个独立
   计数器会让上界翻三倍）。
   它与 `s_retry_total`（成功连上后清零）语义不同 —— **成功也不清零**：
   要的正是"整段长跑一共出了多少次"这个量。 */
static uint32_t s_errlog_net_seen = 0;
/* 上次**已入档**的断开原因。-1 作"从未记录过"的哨兵：IDF 里 reason 来自
   8 位字段（0~255），不可能取到 -1。 */
static int s_errlog_last_reason = -1;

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

/** 把所有者私有状态发布到只读快照（仅状态所有者任务调用）。 */
static void wifi_publish(void) {
  portENTER_CRITICAL(&s_mux);
  s_pub.state = s_state;
  s_pub.fail_streak = s_fail_streak;
  s_pub.retry_total = s_retry_total;
  s_pub.state_since_us = s_state_since_us;
  s_pub.last_reason = s_last_reason;
  s_pub.connected = s_connected;
  s_pub.connect_gen = s_connect_gen;
  memcpy(s_pub.ip, s_ip_string, sizeof(s_pub.ip));
  portEXIT_CRITICAL(&s_mux);
}

wifi_state_t wifi_get_state(void) {
  portENTER_CRITICAL(&s_mux);
  const wifi_state_t st = s_pub.state;
  portEXIT_CRITICAL(&s_mux);
  return st;
}

const char *wifi_state_name(wifi_state_t state) {
  if ((size_t)state >= sizeof(s_state_names) / sizeof(s_state_names[0])) {
    return "UNKNOWN";
  }
  return s_state_names[state];
}

uint32_t wifi_get_retry_count(void) {
  portENTER_CRITICAL(&s_mux);
  const uint32_t v = s_pub.retry_total;
  portEXIT_CRITICAL(&s_mux);
  return v;
}

uint32_t wifi_get_connect_generation(void) {
  portENTER_CRITICAL(&s_mux);
  const uint32_t v = s_pub.connect_gen;
  portEXIT_CRITICAL(&s_mux);
  return v;
}

uint32_t wifi_get_fail_streak(void) {
  portENTER_CRITICAL(&s_mux);
  const uint32_t v = s_pub.fail_streak;
  portEXIT_CRITICAL(&s_mux);
  return v;
}

int wifi_get_last_disconnect_reason(void) {
  portENTER_CRITICAL(&s_mux);
  const int v = s_pub.last_reason;
  portEXIT_CRITICAL(&s_mux);
  return v;
}

uint32_t wifi_get_state_age_ms(void) {
  portENTER_CRITICAL(&s_mux);
  const int64_t since = s_pub.state_since_us;
  portEXIT_CRITICAL(&s_mux);
  if (since == 0) {
    return 0; /* 还没进过任何状态 */
  }
  const int64_t age = esp_timer_get_time() - since;
  return (age > 0) ? (uint32_t)(age / 1000) : 0u;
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
    /* 【本批埋点】本分支对应原实现最隐蔽的盲区：返回码被丢弃 ⇒ **永久
       离线且无声**（wifi.c 顶部第 40~55 行的设计说明）。入档价值最高。
       降频：每次调用都会走到这里（一旦 esp_wifi_connect 进不去状态），
       故用 `%64 == 2` 独立错开断开(=0)/看门狗(=1)的相位，避免三种事件
       恰好在同一次异常上挤成三条。 */
    s_errlog_net_seen++;
    if ((s_errlog_net_seen % 64u) == 2u) {
      errlog_add('E', TAG, "发起连接失败第 %u 次: %s (%d)",
                 (unsigned)s_errlog_net_seen, esp_err_to_name(err), (int)err);
    }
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

/* ── 事件/命令入口：事件回调只投递，不碰状态机变量 ── */

static void wifi_msg_post(const wifi_msg_t *msg) {
  if (s_msg_queue == NULL) {
    return;
  }
  /* 事件回调运行在 esp_event 默认事件循环任务（非 ISR），允许 xQueueSend；
     超时给 0：回调里绝不能阻塞等待状态机，否则会把整个事件循环拖住。 */
  if (xQueueSend(s_msg_queue, msg, 0) != pdTRUE) {
    ESP_LOGE(TAG, "事件队列已满，丢弃消息 kind=%u", (unsigned)msg->kind);
  }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
  (void)arg;
  wifi_msg_t msg = {0};
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    msg.kind = WIFI_MSG_STA_START;
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    const wifi_event_sta_disconnected_t *ev =
        (const wifi_event_sta_disconnected_t *)event_data;
    msg.kind = WIFI_MSG_STA_DISCONNECTED;
    msg.reason = (ev != NULL) ? (int32_t)ev->reason : 0;
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)event_data;
    msg.kind = WIFI_MSG_GOT_IP;
    msg.ip = (ev != NULL) ? ev->ip_info.ip.addr : 0u;
  } else {
    return;
  }
  wifi_msg_post(&msg);
}

/* ── 状态所有者内部：执行命令（只允许所有者任务调用） ── */

static esp_err_t wifi_owner_cmd(wifi_msg_kind_t kind) {
  if (kind == WIFI_MSG_CMD_DISCONNECT) {
    /* 语义澄清（P1-5 改动点）：这是"主动断开"，调用者要的是**停下来**。
       只调 esp_wifi_disconnect() 不够 —— 断开事件里的自动重连会立刻把它
       拉回来，调用者根本无法停止。因此显式关闭自动重连。 */
    s_auto_reconnect = false;
    s_deadline_us = 0;
    wifi_set_state(WIFI_STATE_IDLE);
    const esp_err_t err = esp_wifi_disconnect();
    wifi_publish();
    return err;
  }
  if (kind == WIFI_MSG_CMD_RECONNECT) {
    /* 恢复自动重连；按当前状态分派（2026-12-30 审计 P3-1）。
       ESP-IDF：STA 已连接时直接 esp_wifi_connect() 不能可靠重连（应先
       esp_wifi_disconnect()）；CONNECTING 中重复发起也可能返回错误。 */
    s_auto_reconnect = true;
    if (s_state == WIFI_STATE_CONNECTING) {
      /* 已在连接中：不重复发起，仅确保自动重连打开并清零失败计数 */
      s_fail_streak = 0;
      wifi_publish();
      return ESP_OK;
    }
    if (s_state == WIFI_STATE_CONNECTED) {
      /* 已连接：先断开，由 DISCONNECTED 事件走标准重连流程（500ms 退避） */
      const esp_err_t err = esp_wifi_disconnect();
      wifi_publish();
      return err;
    }
    /* IDLE / BACKOFF：清零退避并立刻发起一次（不等退避到点） */
    s_fail_streak = 0;
    const esp_err_t err = wifi_do_connect();
    wifi_publish();
    return err;
  }
  return ESP_ERR_INVALID_ARG;
}

/* ── 状态所有者内部：处理一条已入队的消息 ── */

static void wifi_handle_msg(const wifi_msg_t *msg) {
  switch ((wifi_msg_kind_t)msg->kind) {
  case WIFI_MSG_STA_START:
    ESP_LOGI(TAG, "STA 已启动，发起首次连接");
    s_fail_streak = 0;
    s_retry_total = 0;
    wifi_do_connect(); /* 成功则置 CONNECTING，失败则置 BACKOFF */
    break;

  case WIFI_MSG_STA_DISCONNECTED: {
    const int reason = (int)msg->reason;
    s_last_reason = reason;
    ESP_LOGW(TAG, "已断开：reason=%d（当时状态 %s）", reason,
             wifi_state_name(s_state));

    /* 【本批埋点】断开事件入错误档案 —— 长跑里最高频、也最该有据可查的
       网络事件（本机实测 reason=201 NO_AP_FOUND 6 次、4
       DISASSOC_DUE_TO_INACTIVITY 1 次）。

       🔴 降频是必需的，不是优化：本事件按退避节奏（500 ms→30 s）发生，
       若整夜连不上，8 h 可累计近千条 ≈160 KB，足以把 16 KB 环冲刷若干轮，
       那等于"档案被自己的噪声清空"。
       两个条件取并集，各自对应一种有价值的语义：
         · reason **发生变化** ⇒ "故障性质变了"（比"又发生一次"信息量大得多）
         · 每 64 次里程碑     ⇒ "同一种故障持续存在"的持续性证据
       两者合起来把 8 h 最坏情况压到 ~20 条，远低于环的 109 条额度。
       长程总量不必占环额度：RTC 黑匣子与引导结论行已经承担。 */
    s_errlog_net_seen++;
    if (reason != s_errlog_last_reason || (s_errlog_net_seen % 64u) == 0u) {
      s_errlog_last_reason = reason;
      errlog_add('W', TAG, "已断开第 %u 次：reason=%d（当时状态 %s）",
                 (unsigned)s_errlog_net_seen, reason, wifi_state_name(s_state));
    }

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
      break;
    }
    wifi_schedule_retry();
    break;
  }

  case WIFI_MSG_GOT_IP: {
    const esp_ip4_addr_t ip = {.addr = msg->ip};
    snprintf(s_ip_string, sizeof(s_ip_string), IPSTR, IP2STR(&ip));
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
    break;
  }

  case WIFI_MSG_CMD_DISCONNECT:
  case WIFI_MSG_CMD_RECONNECT: {
#if WIFI_CMD_DRILL == 1
    /* 压测注入：在所有者执行前故意延迟，让等待中的跨任务调用者超时 */
    if (s_drill_slow_left > 0) {
      s_drill_slow_left--;
      WIFI_DIAG_INC(slow_injected);
      ESP_LOGW(TAG, "【CMD压测】所有者延迟 %u ms 后执行命令（kind=%u req=%u）",
               (unsigned)WIFI_CMD_DRILL_OWNER_DELAY_MS, (unsigned)msg->kind,
               (unsigned)msg->req_id);
      vTaskDelay(pdMS_TO_TICKS(WIFI_CMD_DRILL_OWNER_DELAY_MS));
    }
#endif
    const esp_err_t err = wifi_owner_cmd((wifi_msg_kind_t)msg->kind);
    const wifi_cmd_reply_t rep = {.req_id = msg->req_id, .result = err};
    if (s_reply_queue == NULL ||
        xQueueSend(s_reply_queue, &rep, 0) != pdTRUE) {
      WIFI_DIAG_INC(replies_lost);
      ESP_LOGW(TAG, "命令回执队列已满/未建，丢弃回执 req=%u",
               (unsigned)msg->req_id);
    } else {
      WIFI_DIAG_INC(replies_sent);
    }
    break;
  }

  default:
    break;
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
    /* 【本批埋点】NVS 不可用是**会持续影响整段运行**的状态（陀螺温漂标定
       退化为无历史模型），值得留档。本分支只在首次初始化时进入一次
       （触发条件：无空闲页 / 版本不匹配），天然无高频问题，不需要降频。 */
    errlog_add('E', TAG, "NVS 初始化失败(%s)：本次运行 NVS 不可用",
               esp_err_to_name(ret));
  }

  s_wifi_event_group = xEventGroupCreate();
  s_msg_queue = xQueueCreate(WIFI_MSG_QUEUE_LEN, sizeof(wifi_msg_t));
  s_reply_queue = xQueueCreate(WIFI_REPLY_QUEUE_LEN, sizeof(wifi_cmd_reply_t));
  s_cmd_lock = xSemaphoreCreateMutex();
  if (s_wifi_event_group == NULL || s_msg_queue == NULL ||
      s_reply_queue == NULL || s_cmd_lock == NULL) {
    /* 部分创建成功也要全部回收，避免返回后句柄泄漏（2026-12-30 审计 P2-3） */
    if (s_wifi_event_group != NULL) {
      vEventGroupDelete(s_wifi_event_group);
      s_wifi_event_group = NULL;
    }
    if (s_msg_queue != NULL) {
      vQueueDelete(s_msg_queue);
      s_msg_queue = NULL;
    }
    if (s_reply_queue != NULL) {
      vQueueDelete(s_reply_queue);
      s_reply_queue = NULL;
    }
    if (s_cmd_lock != NULL) {
      vSemaphoreDelete(s_cmd_lock);
      s_cmd_lock = NULL;
    }
    ESP_LOGE(TAG, "WiFi 同步对象创建失败(内存不足)：进入无网络降级");
    errlog_add('E', TAG, "WiFi 同步对象创建失败(内存不足)");
    return ESP_ERR_NO_MEM;
  }
  wifi_publish();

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

#if WIFI_CMD_DRILL == 1
  if (xTaskCreatePinnedToCore(wifi_cmd_drill_task, "wifi_cmd_drill", 4096, NULL,
                              2, NULL, 0) != pdPASS) {
    ESP_LOGE(TAG, "【CMD压测】任务创建失败");
  }
#endif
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

bool wifi_is_connected(void) {
  portENTER_CRITICAL(&s_mux);
  const bool v = s_pub.connected;
  portEXIT_CRITICAL(&s_mux);
  return v;
}

bool wifi_get_ip_str(char *out, size_t cap) {
  if (out == NULL || cap == 0) {
    return false;
  }
  out[0] = '\0';
  char tmp[16];
  bool has_ip = false;
  portENTER_CRITICAL(&s_mux);
  if (s_pub.connected && s_pub.ip[0] != '\0') {
    memcpy(tmp, s_pub.ip, sizeof(tmp));
    tmp[sizeof(tmp) - 1] = '\0';
    has_ip = true;
  }
  portEXIT_CRITICAL(&s_mux);
  if (!has_ip) {
    return false;
  }
  snprintf(out, cap, "%s", tmp);
  return true;
}

/** 把命令投递给状态所有者。
 *  · 所有者任务自己调用 ⇒ 直接执行并返回真实结果（无死锁风险）；
 *  · 其它任务调用 ⇒ 取命令锁、分配唯一 req_id、入队并等待回执（≤1s）。
 *    只接受 req_id 匹配的回执；等待中收到的旧回执（此前超时命令的迟到
 *    回执）直接丢弃。⇒ 不会串单。
 *
 *  ⚠️ 超时语义：ESP_ERR_TIMEOUT **只表示调用者 1s 内没等到自己那条命令的
 *  回执**，不表示命令被取消 —— 消息仍在队列里，所有者下次处理到时仍会执行。
 *  调用者若超时重试，必须把命令当作"可能已生效/稍后生效"的幂等操作对待。 */
static esp_err_t wifi_post_cmd(wifi_msg_kind_t kind) {
  if (s_msg_queue == NULL || s_reply_queue == NULL || s_cmd_lock == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  if (s_owner_task != NULL && xTaskGetCurrentTaskHandle() == s_owner_task) {
    return wifi_owner_cmd(kind);
  }
  if (xSemaphoreTake(s_cmd_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
    WIFI_DIAG_INC(lock_timeouts);
    return ESP_ERR_TIMEOUT;
  }
  /* 丢弃调用者超时后遗留的旧回执：此刻只有本任务会收命令回执（持锁） */
  wifi_cmd_reply_t stale;
  while (xQueueReceive(s_reply_queue, &stale, 0) == pdTRUE) {
    WIFI_DIAG_INC(stale_drained);
  }
  const uint32_t req_id = ++s_cmd_seq;
  const wifi_msg_t msg = {.kind = (uint8_t)kind,
                          .reason = 0,
                          .ip = 0,
                          .req_id = req_id};
  esp_err_t out = ESP_ERR_TIMEOUT;
  bool got_reply = false;
  if (xQueueSend(s_msg_queue, &msg, 0) == pdTRUE) {
    WIFI_DIAG_INC(enqueued);
    /* 等自己 req_id 的回执；总等待上限 1000ms */
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(1000);
    for (;;) {
      const TickType_t now = xTaskGetTickCount();
      const int32_t left = (int32_t)(deadline - now);
      if (left <= 0) {
        break;
      }
      wifi_cmd_reply_t rep;
      if (xQueueReceive(s_reply_queue, &rep, (TickType_t)left) != pdTRUE) {
        break;
      }
      if (rep.req_id == req_id) {
        out = rep.result;
        got_reply = true;
        WIFI_DIAG_INC(matched);
        break;
      }
      WIFI_DIAG_INC(stale_skipped);
      /* 上一轮超时命令的迟到回执：丢弃，继续等自己那条 */
    }
    if (!got_reply) {
      WIFI_DIAG_INC(reply_timeouts);
      ESP_LOGW(TAG, "等待状态所有者处理命令超时（kind=%u req=%u；命令仍会执行）",
               (unsigned)kind, (unsigned)req_id);
    }
  } else {
    WIFI_DIAG_INC(send_fails);
    ESP_LOGE(TAG, "命令队列已满（kind=%u req=%u）", (unsigned)kind,
             (unsigned)req_id);
  }
  xSemaphoreGive(s_cmd_lock);
  return out;
}

esp_err_t wifi_disconnect(void) {
  /* 主动断开（并关闭自动重连）—— 投递给状态所有者执行 */
  return wifi_post_cmd(WIFI_MSG_CMD_DISCONNECT);
}

esp_err_t wifi_reconnect(void) {
  /* 恢复自动重连（按当前状态分派：IDLE/BACKOFF 立刻发起，CONNECTING 不重复，
     CONNECTED 先断开走重连事件流程）—— 投递给状态所有者执行 */
  return wifi_post_cmd(WIFI_MSG_CMD_RECONNECT);
}

/**
 * ── 状态机时钟 / 事件处理（单所有者） ──
 * 由 wifi_task 的 100ms（引导期）/ 500ms（稳态）循环驱动，见 wifi.h 的说明。
 * **首次调用者即状态所有者**；此后只有它（同一任务）可以调用本函数。
 *
 * 每次进入先排空消息队列（事件回调投递的 STA_START / DISCONNECTED / GOT_IP
 * 以及 wifi_disconnect()/wifi_reconnect() 的命令），再评估两个待决条件：
 *   · BACKOFF 到点  ⇒ 发起连接
 *   · CONNECTING 超时 ⇒ 连接看门狗判失败（驱动层既没回 GOT_IP 也没回
 *     DISCONNECTED 的少数场景；不兜底则状态机永远停在 CONNECTING，
 *     设备静默离线而 L1 看门狗一切正常 —— 正是"假活"的又一形态）
 */
void wifi_reconnect_tick(void) {
  if (s_owner_task == NULL) {
    s_owner_task = xTaskGetCurrentTaskHandle();
  }
  if (xTaskGetCurrentTaskHandle() != s_owner_task) {
    ESP_LOGW(TAG, "wifi_reconnect_tick 被非所有者任务调用，忽略");
    return;
  }

  /* 1) 排空队列：所有事件/命令都在这里、由所有者统一处理 */
  wifi_msg_t msg;
  while (s_msg_queue != NULL && xQueueReceive(s_msg_queue, &msg, 0) == pdTRUE) {
    wifi_handle_msg(&msg);
  }

  /* 2) 定时条件。主动断开态（!auto_reconnect）不触发重连，但仍要排空上面的
        队列（否则 GOT_IP/DISCONNECTED 会被积压，对外状态不更新）。 */
  if (s_auto_reconnect) {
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
        /* 【本批埋点】与断开同属"连不上"，共用网络异常计数器降频。
           用 `%64 == 1` 而非 `== 0`：让**第 1 次**就入档（首次超时最有
           诊断价值），之后每 64 次补一条持续性证据。 */
        s_errlog_net_seen++;
        if ((s_errlog_net_seen % 64u) == 1u) {
          errlog_add('W', TAG, "连接看门狗超时第 %u 次（%u ms 内无任何事件）",
                     (unsigned)s_errlog_net_seen,
                     (unsigned)WIFI_CONNECT_WATCHDOG_MS);
        }
        wifi_schedule_retry();
      }
      break;

    default: /* IDLE / CONNECTED：无事可做 */
      break;
    }
  }

  /* 3) 发布只读快照，供其它任务安全读取 */
  wifi_publish();
}

#if WIFI_CMD_DRILL == 1
/* ══════════════════════════════════════════════════════════════════════════
   跨任务命令回执压测（仅 WIFI_CMD_DRILL==1 编译；说明见 wifi.h）
   本任务与 worker 都**不是**状态所有者（所有者是 wifi_task），所有调用都
   走 wifi_post_cmd() 的入队→req_id 回执匹配路径。
   ══════════════════════════════════════════════════════════════════════════ */

typedef struct {
  int idx;
  uint32_t ok;
  uint32_t timeout;
  uint32_t other;
  uint32_t stack_hwm;
} wifi_cmd_drill_worker_t;

static uint32_t drill_elapsed_ms(int64_t t0) {
  const int64_t d = (esp_timer_get_time() - t0) / 1000;
  return (d <= 0) ? 0u : (uint32_t)d;
}

static bool drill_wait_connected(uint32_t timeout_ms) {
  const int64_t t0 = esp_timer_get_time();
  while (drill_elapsed_ms(t0) < timeout_ms) {
    if (wifi_is_connected()) {
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return wifi_is_connected();
}

static void wifi_cmd_drill_worker(void *arg) {
  wifi_cmd_drill_worker_t *w = (wifi_cmd_drill_worker_t *)arg;
  for (uint32_t i = 0; i < WIFI_CMD_DRILL_ITERS; ++i) {
    /* 小抖动：让两个 worker 的调用错开/重叠，制造锁竞争 */
    if ((i % 3u) == 0u) {
      vTaskDelay(pdMS_TO_TICKS(1u + (uint32_t)((w->idx * 7 + (int)i) % 19)));
    }
    const esp_err_t err = wifi_disconnect();
    if (err == ESP_OK) {
      w->ok++;
    } else if (err == ESP_ERR_TIMEOUT) {
      w->timeout++;
    } else {
      w->other++;
      ESP_LOGE(TAG, "【CMD压测】worker%d iter=%u disconnect 返回 %s (%d)",
               w->idx, (unsigned)i, esp_err_to_name(err), (int)err);
    }
  }
  w->stack_hwm = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
  portENTER_CRITICAL(&s_diag_mux);
  s_drill_workers_done++;
  portEXIT_CRITICAL(&s_diag_mux);
  vTaskDelete(NULL);
}

static void wifi_cmd_drill_task(void *arg) {
  (void)arg;
  if (!drill_wait_connected(30000)) {
    ESP_LOGE(TAG, "WIFI_CMD_DRILL RESULT FAIL：等待初始连接超时，压测未执行");
    vTaskDelete(NULL);
    return;
  }
  vTaskDelay(pdMS_TO_TICKS(2000));
  ESP_LOGW(TAG, "【CMD压测】开始：当前状态=%s",
           wifi_state_name(wifi_get_state()));
  bool pass = true;

  /* ── 阶段 1a：强制超时 + 入队前 drain 丢弃迟到回执 ── */
  s_drill_slow_left = 1;
  int64_t t0 = esp_timer_get_time();
  const esp_err_t e1 = wifi_disconnect();
  const uint32_t ms1 = drill_elapsed_ms(t0);
  uint32_t waited = 0;
  while (wifi_diag_snapshot().replies_sent < 1u && waited < 5000u) {
    vTaskDelay(pdMS_TO_TICKS(50));
    waited += 50u;
  }
  t0 = esp_timer_get_time();
  const esp_err_t e2 = wifi_reconnect();
  const uint32_t ms2 = drill_elapsed_ms(t0);
  wifi_cmd_diag_t d = wifi_diag_snapshot();
  ESP_LOGI(TAG,
           "【CMD压测】阶段1a disconnect=%s(%ums) reconnect=%s(%ums) drained=%u sent=%u",
           esp_err_to_name(e1), (unsigned)ms1, esp_err_to_name(e2),
           (unsigned)ms2, (unsigned)d.stale_drained, (unsigned)d.replies_sent);
  if (e1 != ESP_ERR_TIMEOUT || d.stale_drained < 1u || e2 != ESP_OK) {
    pass = false;
  }

  /* ── 阶段 1b：等待本人回执期间按 req_id 丢弃迟到回执（skip 分支）── */
  s_drill_slow_left = 1;
  t0 = esp_timer_get_time();
  const esp_err_t e3 = wifi_disconnect();
  const uint32_t ms3 = drill_elapsed_ms(t0);
  t0 = esp_timer_get_time();
  const esp_err_t e4 = wifi_disconnect();
  const uint32_t ms4 = drill_elapsed_ms(t0);
  d = wifi_diag_snapshot();
  ESP_LOGI(TAG,
           "【CMD压测】阶段1b disconnect=%s(%ums) disconnect2=%s(%ums) skipped=%u drained=%u",
           esp_err_to_name(e3), (unsigned)ms3, esp_err_to_name(e4),
           (unsigned)ms4, (unsigned)d.stale_skipped, (unsigned)d.stale_drained);
  if (e3 != ESP_ERR_TIMEOUT || d.stale_skipped < 1u || e4 != ESP_OK) {
    pass = false;
  }

  /* ── 阶段 2：2 个并发任务各 60 次跨任务 disconnect（锁竞争 + 回执匹配）── */
  wifi_cmd_drill_worker_t workers[WIFI_CMD_DRILL_WORKERS];
  memset(workers, 0, sizeof(workers));
  s_drill_workers_done = 0;
  int created = 0;
  for (int i = 0; i < WIFI_CMD_DRILL_WORKERS; ++i) {
    workers[i].idx = i;
    if (xTaskCreatePinnedToCore(wifi_cmd_drill_worker, "wifi_cmd_w", 3072,
                                &workers[i], 3, NULL, 0) != pdPASS) {
      ESP_LOGE(TAG, "【CMD压测】worker%d 创建失败", i);
      pass = false;
    } else {
      created++;
    }
  }
  if (created > 0) {
    const int64_t wt0 = esp_timer_get_time();
    while ((int)s_drill_workers_done < created &&
           drill_elapsed_ms(wt0) < 180000u) {
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    if ((int)s_drill_workers_done < created) {
      ESP_LOGE(TAG, "【CMD压测】等待 worker 结束超时（done=%u/%d）",
               (unsigned)s_drill_workers_done, created);
      pass = false;
    }
  }
  uint32_t w_ok = 0, w_to = 0, w_other = 0;
  for (int i = 0; i < WIFI_CMD_DRILL_WORKERS; ++i) {
    w_ok += workers[i].ok;
    w_to += workers[i].timeout;
    w_other += workers[i].other;
  }
  ESP_LOGI(TAG,
           "【CMD压测】阶段2 并发 disconnect %d×%u：ok=%u timeout=%u other=%u "
           "worker_hwm=[%u,%u]",
           WIFI_CMD_DRILL_WORKERS, (unsigned)WIFI_CMD_DRILL_ITERS,
           (unsigned)w_ok, (unsigned)w_to, (unsigned)w_other,
           (unsigned)workers[0].stack_hwm, (unsigned)workers[1].stack_hwm);
  if (w_other != 0u ||
      (w_ok + w_to) !=
          (uint32_t)(WIFI_CMD_DRILL_ITERS * created)) {
    pass = false;
  }

  /* ── 阶段 3：3 轮跨任务 disconnect→reconnect，验证最终恢复连接与 IP ── */
  for (int c = 0; c < WIFI_CMD_DRILL_CYCLES; ++c) {
    const esp_err_t ed = wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(800)); /* 让所有者处理完 DISCONNECTED 事件、驱动停稳 */
    const esp_err_t er = wifi_reconnect();
    const bool got = drill_wait_connected(15000);
    char ip[16] = {0};
    const bool has_ip = wifi_get_ip_str(ip, sizeof(ip));
    ESP_LOGI(TAG,
             "【CMD压测】阶段3 轮%d disconnect=%s reconnect=%s connected=%d ip=%s",
             c + 1, esp_err_to_name(ed), esp_err_to_name(er), (int)got,
             has_ip ? ip : "-");
    if (ed != ESP_OK || er != ESP_OK || !got || !has_ip) {
      pass = false;
    }
    vTaskDelay(pdMS_TO_TICKS(300));
  }

  /* ── 收尾：计数不变量核对（此时所有命令均已被所有者处理并回执）── */
  vTaskDelay(pdMS_TO_TICKS(600));
  d = wifi_diag_snapshot();
  const uint32_t reply_q_left =
      (s_reply_queue != NULL) ? (uint32_t)uxQueueMessagesWaiting(s_reply_queue)
                              : 0u;
  const uint32_t consumed = d.matched + d.stale_drained + d.stale_skipped;
  if (d.replies_lost != 0u || d.send_fails != 0u ||
      d.enqueued != d.replies_sent ||
      d.replies_sent != consumed + reply_q_left || reply_q_left != 0u ||
      d.slow_injected != 2u || d.reply_timeouts < 2u ||
      d.stale_drained < 1u || d.stale_skipped < 1u || d.matched == 0u) {
    pass = false;
  }
  ESP_LOGI(TAG,
           "WIFI_CMD_DRILL RESULT %s | enqueued=%u sent=%u lost=%u matched=%u "
           "reply_timeout=%u lock_timeout=%u stale_drained=%u stale_skipped=%u "
           "send_fail=%u slow_injected=%u reply_q_left=%u drill_hwm=%u",
           pass ? "PASS" : "FAIL", (unsigned)d.enqueued,
           (unsigned)d.replies_sent, (unsigned)d.replies_lost,
           (unsigned)d.matched, (unsigned)d.reply_timeouts,
           (unsigned)d.lock_timeouts, (unsigned)d.stale_drained,
           (unsigned)d.stale_skipped, (unsigned)d.send_fails,
           (unsigned)d.slow_injected, (unsigned)reply_q_left,
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
  vTaskDelete(NULL);
}
#endif /* WIFI_CMD_DRILL == 1 */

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

  portENTER_CRITICAL(&s_mux);
  const bool connected = s_pub.connected;
  portEXIT_CRITICAL(&s_mux);
  if (!connected)
    return -127;

  if (esp_wifi_sta_get_rssi(&rssi) != ESP_OK)
    return -127;

  return rssi;
}

/* 兼容接口：返回内部缓冲（仅适用于状态所有者任务/调试）。
   跨任务请用 wifi_get_ip_str()（临界区拷贝，不会读到撕裂的字符串）。 */
const char *wifi_get_ip(void) { return s_ip_string; }

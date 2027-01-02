#include "wifi.h"

#include <string.h>

#include "errlog.h"
#include "esp_event.h"
#include "http_telemetry.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_defaults.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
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
     · 事件回调只做一件事 —— 把事件塞进独立的事件队列 s_evt_queue
       （xQueueSend 超时 0，满则置溢出标记由所有者重同步）；
     · 只有 wifi_task（通过 wifi_reconnect_tick）拥有并修改状态机变量；
     · wifi_disconnect()/wifi_reconnect() 变成投递给所有者的命令消息
       （独立命令队列 s_cmd_queue，共用一个 1s 总预算；所有者任务自己调用
       时直接执行）；非所有者按 req_id 从回执队列取结果；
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

/* 事件队列与命令队列分离（2026-12-30 审计 P3-1）：驱动事件（STA_START /
 * DISCONNECTED / GOT_IP）独占 s_evt_queue，命令独占 s_cmd_queue，命令积压
 * 不会挤掉驱动事件。事件队列满时置 s_evt_overflow，由所有者 tick 按驱动
 * 真实状态重同步（wifi_resync_from_driver）。 */
#define WIFI_EVT_QUEUE_LEN 16
#define WIFI_CMD_QUEUE_LEN 16
/* 回执队列 = 命令队列 + 1：所有者正在处理 1 条已出队命令时，命令队列仍可
 * 存满 WIFI_CMD_QUEUE_LEN 条 ⇒ 最坏同时在途 1 + 16 = 17 条命令、17 条回执
 * （2026-12-30 审计修正：原 = 16 少算正在执行的那一条）。 */
#define WIFI_REPLY_QUEUE_LEN (WIFI_CMD_QUEUE_LEN + 1)
/* 命令接口总预算（2026-12-30 审计 P2-1）：锁等待 + 入队 + 回执等待合计。 */
#define WIFI_CMD_TIMEOUT_MS 1000u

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
  uint32_t resync_events;  /* 事件队列溢出/丢事件触发重同步次数 */
  uint32_t resync_online;  /* 重同步判定链路在线并恢复 CONNECTED 次数 */
  uint32_t resync_offline; /* 重同步判定链路断开并进入重连/离线次数 */
  uint32_t resync_restart; /* 重同步发现 IDLE+自动重连并补发连接次数 */
} wifi_cmd_diag_t;

static wifi_cmd_diag_t s_diag;
static portMUX_TYPE s_diag_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_drill_slow_left;  /* 还剩几条命令需要注入所有者延迟 */
static volatile uint32_t s_drill_workers_done;
static volatile int s_drill_drop_evt;   /* 压测：待丢弃的驱动事件条数 */
static volatile bool s_drill_stop;      /* 压测：通知 worker 退出循环 */
static volatile bool s_drill_sim_lost_start; /* 压测：模拟 STA_START 丢失 */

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

static QueueHandle_t s_evt_queue;      /* 驱动事件队列（回调 → 所有者） */
static QueueHandle_t s_cmd_queue;      /* 跨任务命令队列（非所有者 → 所有者） */
static QueueHandle_t s_reply_queue;    /* 命令执行回执队列（req_id + result） */
static TaskHandle_t s_owner_task;      /* 状态所有者（首次调用 tick 的任务） */
static SemaphoreHandle_t s_cmd_lock;   /* 串行化跨任务命令调用者 */
static uint32_t s_cmd_seq;             /* 命令请求编号发号（s_cmd_lock 内递增） */
static esp_netif_t *s_sta_netif;       /* 重同步查询 IP 用；wifi_init 创建 */
static volatile bool s_evt_overflow;   /* 事件队列溢出/丢事件标记（s_mux 保护） */
static bool s_resync_pending;          /* 事件丢失重同步宽限期复查（仅所有者访问） */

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
/* 事件丢失后重同步对 CONNECTING 的宽限期：避免把正常的关联/DHCP 等待误判为
 * 连接失败。取值 10s 依据：本板实测正常"断开→重连拿 IP"约 1.5~2.5s（阶段 3
 * connect_ms 日志），弱信号/AP 刚启动/信道拥挤时可明显超过 2s；10s 留足余量，
 * 同时仍远小于 45s 连接看门狗（2026-12-30 第五次审计 P3）。 */
#define WIFI_CONNECT_RESYNC_GRACE_MS 10000u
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
  /* 状态真实变化后，上一状态遗留的"宽限期后复查"不再适用 */
  s_resync_pending = false;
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

static void wifi_evt_post(const wifi_msg_t *msg) {
  if (s_evt_queue == NULL) {
    return;
  }
#if WIFI_CMD_DRILL == 1
  if (s_drill_drop_evt > 0) {
    /* 压测注入：模拟事件队列满载丢弃这条事件（置同一溢出标记） */
    s_drill_drop_evt--;
    portENTER_CRITICAL(&s_mux);
    s_evt_overflow = true;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGW(TAG, "【CMD压测】模拟事件队列满：丢弃事件 kind=%u",
             (unsigned)msg->kind);
    return;
  }
#endif
  /* 事件回调运行在 esp_event 默认事件循环任务（非 ISR），允许 xQueueSend；
     超时给 0：回调里绝不能阻塞等待状态机，否则会把整个事件循环拖住。
     事件队列与命令队列分离 ⇒ 命令积压不会挤掉驱动事件（审计 P3-1）。 */
  if (xQueueSend(s_evt_queue, msg, 0) != pdTRUE) {
    /* 溢出不能只打日志：置标记，由所有者 tick 按驱动真实状态重同步 */
    portENTER_CRITICAL(&s_mux);
    s_evt_overflow = true;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGE(TAG, "事件队列已满，丢弃事件 kind=%u（已置重同步标记）",
             (unsigned)msg->kind);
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
  wifi_evt_post(&msg);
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

/* ── 状态所有者内部：应用 GOT_IP / DISCONNECTED 语义（事件与重同步共用） ── */

static void wifi_on_got_ip(uint32_t ip_addr) {
  const esp_ip4_addr_t ip = {.addr = ip_addr};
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

  /* HTTP 只读遥测：在状态所有者（wifi_task）拿到 IP 后幂等启动，
     不在 esp_event 回调里启服务器；晚启动/重连均会再次调用。
     先 publish 一次让 wifi_get_ip_str() 能取到新 IP（否则启动日志只能打印 <IP>）。 */
#if APP_HTTP_TELEMETRY
  wifi_publish();
  (void)http_telemetry_start();
#endif
}

static void wifi_on_disconnected(int reason, bool synthetic) {
  if (!synthetic) {
    s_last_reason = reason;
    ESP_LOGW(TAG, "已断开：reason=%d（当时状态 %s）", reason,
             wifi_state_name(s_state));
  } else {
    ESP_LOGW(TAG, "事件丢失重同步：判定链路已断（原状态 %s）",
             wifi_state_name(s_state));
  }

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
  /* 断开后旧 IP 已无意义：清空避免上层读到已失效地址 */
  s_ip_string[0] = '\0';
  xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
#if APP_HTTP_TELEMETRY
  http_telemetry_stop();
#endif

  if (!s_auto_reconnect) {
    /* 用户 wifi_disconnect() 主动断开：不再拉起 */
    s_deadline_us = 0;
    wifi_set_state(WIFI_STATE_IDLE);
    ESP_LOGI(TAG, "自动重连已关闭（主动断开），保持离线");
    return;
  }
  wifi_schedule_retry();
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

  case WIFI_MSG_STA_DISCONNECTED:
    wifi_on_disconnected((int)msg->reason, false);
    break;

  case WIFI_MSG_GOT_IP:
    wifi_on_got_ip(msg->ip);
    break;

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

/** 事件队列溢出/丢事件后的状态重同步（仅所有者 tick 调用，2026-12-30 审计 P3-1）。
 *  以驱动真实链路状态 + netif 实际 IP 为准，修正可能因丢事件而失真的
 *  s_connected / s_state / s_ip_string，并确保断线时重新进入退避重连。 */
static void wifi_resync_from_driver(void) {
  wifi_ap_record_t ap = {0};
  const bool link_up = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);

  bool has_ip = false;
  uint32_t ip_addr = 0;
  if (link_up && s_sta_netif != NULL) {
    esp_netif_ip_info_t ip_info = {0};
    if (esp_netif_get_ip_info(s_sta_netif, &ip_info) == ESP_OK &&
        ip_info.ip.addr != 0) {
      has_ip = true;
      ip_addr = ip_info.ip.addr;
    }
  }

  if (link_up && has_ip) {
    s_resync_pending = false;
    if (!s_connected || s_state != WIFI_STATE_CONNECTED) {
      WIFI_DIAG_INC(resync_online);
      ESP_LOGW(TAG, "事件丢失重同步：链路在线且有 IP，恢复 CONNECTED");
      wifi_on_got_ip(ip_addr);
    }
    return;
  }

  if (link_up && !has_ip) {
    /* 已关联但尚未拿到 IP：若仍宣称 CONNECTED 则按断开处理；
       否则属于正常的 DHCP 等待（GOT_IP 丢失已在上一分支处理），交给看门狗。 */
    s_resync_pending = false;
    if (s_connected || s_state == WIFI_STATE_CONNECTED) {
      WIFI_DIAG_INC(resync_offline);
      wifi_on_disconnected(0, true);
    }
    return;
  }

  /* 以下 link_up == false（驱动未关联 AP） */
  if (s_connected || s_state == WIFI_STATE_CONNECTED) {
    s_resync_pending = false;
    WIFI_DIAG_INC(resync_offline);
    wifi_on_disconnected(0, true);
    return;
  }

  if (s_state == WIFI_STATE_CONNECTING) {
    /* CONNECTING 期间事件丢失（多为 DISCONNECTED 丢失）：
       · 宽限期内不判失败（避免把正常关联流程误杀），置 pending 下拍再查；
       · 超过宽限期链路仍未建立 ⇒ 按连接失败进退避重连，不必等 45s 看门狗。 */
    const int64_t age_us =
        (s_state_since_us != 0) ? (esp_timer_get_time() - s_state_since_us) : 0;
    if (age_us < (int64_t)WIFI_CONNECT_RESYNC_GRACE_MS * 1000) {
      s_resync_pending = true;
      return;
    }
    s_resync_pending = false;
    WIFI_DIAG_INC(resync_offline);
    wifi_on_disconnected(0, true);
    return;
  }

  if (s_state == WIFI_STATE_IDLE && s_auto_reconnect) {
    /* STA_START 等启动事件丢失：状态停在 IDLE（auto_reconnect 仍为开）且驱动
       未关联 ⇒ 补发首次连接（与 STA_START 处理器等价：清零计数后 do_connect）。
       若是用户 wifi_disconnect() 后的 IDLE，s_auto_reconnect=false 不会进入此分支
       （2026-12-30 第五次审计 P3）。 */
    WIFI_DIAG_INC(resync_restart);
    ESP_LOGW(TAG, "事件丢失重同步：IDLE 且自动重连开启，补发连接");
    s_fail_streak = 0;
    s_retry_total = 0;
    wifi_do_connect();
  }
}

static void wifi_sync_cleanup(void) {
  if (s_wifi_event_group != NULL) {
    vEventGroupDelete(s_wifi_event_group);
    s_wifi_event_group = NULL;
  }
  if (s_evt_queue != NULL) {
    vQueueDelete(s_evt_queue);
    s_evt_queue = NULL;
  }
  if (s_cmd_queue != NULL) {
    vQueueDelete(s_cmd_queue);
    s_cmd_queue = NULL;
  }
  if (s_reply_queue != NULL) {
    vQueueDelete(s_reply_queue);
    s_reply_queue = NULL;
  }
  if (s_cmd_lock != NULL) {
    vSemaphoreDelete(s_cmd_lock);
    s_cmd_lock = NULL;
  }
}

/** 回滚半初始化的 STA netif（失败分支与 WIFI_NETIF_FAIL_DRILL 演练共用）：
 *  先撤销 IDF 内部登记/驱动/默认处理器（对 driver==NULL 安全），再销毁 netif。
 *  返回清理接口的 esp_err_t（仅用于告警；销毁后 netif 指针失效）。 */
static esp_err_t wifi_netif_rollback(esp_netif_t *netif) {
  const esp_err_t clr =
      esp_wifi_clear_default_wifi_driver_and_handlers(netif);
  if (clr != ESP_OK) {
    ESP_LOGW(TAG, "回滚 netif 时清理内部登记返回(%s)", esp_err_to_name(clr));
  }
  esp_netif_destroy(netif);
  return clr;
}

esp_err_t wifi_init(const char *ssid, const char *password,
                    const char *hostname) {
#if WIFI_NVS_FAIL_DRILL == 1
  /* 演练：只替换返回值模拟 NVS 初始化失败，不触碰 NVS 分区内容 */
  const esp_err_t ret = ESP_ERR_NVS_NO_FREE_PAGES;
  ESP_LOGW(TAG, "【NVS 演练】模拟 nvs_flash_init 返回 %s", esp_err_to_name(ret));
#elif WIFI_NVS_FAIL_DRILL == 2
  const esp_err_t ret = ESP_FAIL;
  ESP_LOGW(TAG, "【NVS 演练】模拟 nvs_flash_init 返回 %s", esp_err_to_name(ret));
#else
  const esp_err_t ret = nvs_flash_init();
#endif
  const bool nvs_ready = (ret == ESP_OK);

  if (!nvs_ready) {
    /* 🔴 任何 NVS 初始化错误都**刻意不调 nvs_flash_erase()**。
       nvs_flash_erase() 是分区级擦除，会连同本工程 NVS 里 `gyrocal`
       命名空间（components/gyro_tempcal 的陀螺温漂标定模型）一起抹掉 ——
       那份模型是现场实测攒出来的，代码里没有备份、擦掉无法恢复。
       WiFi 凭据来自编译期常量（main/password.h）且本模块显式使用
       WIFI_STORAGE_RAM，不依赖 NVS ⇒ NVS 不可用时：
         · WiFi 初始化参数 cfg.nvs_enable 置 false（驱动不访问 NVS）；
         · 配置存 RAM（WIFI_STORAGE_RAM），不写 Flash；
         · gyro_tempcal 已有 nvs_open 失败容错，退化为无历史模型继续跑。
       （2026-12-30 审计 P2-2：原实现只对两种错误打日志、其它错误静默，
         且仍用默认 nvs_enable=1 / FLASH 存储，NVS 坏时会撞上后续
         ESP_ERROR_CHECK 重启。现在对所有非 ESP_OK 统一进入降级。） */
    ESP_LOGE(TAG,
             "NVS 初始化失败(%s)：不擦除 NVS 分区（会丢 gyrocal 标定），"
             "本次运行 NVS 不可用；WiFi 改用 RAM 存储（nvs_enable=false）",
             esp_err_to_name(ret));
    errlog_add('E', TAG,
               "NVS 初始化失败(%s)：本次 NVS 不可用，WiFi 降级为 RAM 存储",
               esp_err_to_name(ret));
  }

  s_wifi_event_group = xEventGroupCreate();
  s_evt_queue = xQueueCreate(WIFI_EVT_QUEUE_LEN, sizeof(wifi_msg_t));
  s_cmd_queue = xQueueCreate(WIFI_CMD_QUEUE_LEN, sizeof(wifi_msg_t));
  s_reply_queue = xQueueCreate(WIFI_REPLY_QUEUE_LEN, sizeof(wifi_cmd_reply_t));
  s_cmd_lock = xSemaphoreCreateMutex();
  if (s_wifi_event_group == NULL || s_evt_queue == NULL ||
      s_cmd_queue == NULL || s_reply_queue == NULL || s_cmd_lock == NULL) {
    /* 部分创建成功也要全部回收，避免返回后句柄泄漏（2026-12-30 审计 P2-3） */
    wifi_sync_cleanup();
    ESP_LOGE(TAG, "WiFi 同步对象创建失败(内存不足)：进入无网络降级");
    errlog_add('E', TAG, "WiFi 同步对象创建失败(内存不足)");
    return ESP_ERR_NO_MEM;
  }
  wifi_publish();

  /* 以下初始化不再用 ESP_ERROR_CHECK（2026-12-30 审计 P2-2）：
     任一步失败都清理已建资源并返回错误，由 wifi_task 进入"无网络降级"，
     而不是 abort 重启整个系统。 */
  esp_err_t err = esp_netif_init();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_netif_init 失败(%s)", esp_err_to_name(err));
    goto fail_sync;
  }
  err = esp_event_loop_create_default();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "esp_event_loop_create_default 失败(%s)",
             esp_err_to_name(err));
    goto fail_sync;
  }
#if WIFI_NETIF_FAIL_DRILL == 1
  /* 初始化阶段故障注入（2026-12-30 第六次审计 P3 建议）：
     在正式创建 netif 之前，真实完成一次 "新建 STA netif → 挂接成功 → 回滚"
     （走失败分支同一个 wifi_netif_rollback 函数），随后继续正常初始化。
     用来验证：回滚路径不 crash、清理返回 ESP_OK、同一环境可重新创建 netif
     并正常联网。注意这是等价故障注入，不是真实 OOM/驱动错误。 */
  bool netif_drill_ok = false;
  {
    esp_netif_config_t dcfg = ESP_NETIF_DEFAULT_WIFI_STA();
    esp_netif_t *dnetif = esp_netif_new(&dcfg);
    if (dnetif == NULL) {
      ESP_LOGE(TAG, "【NETIF 演练】esp_netif_new 失败");
    } else {
      const esp_err_t derr = esp_netif_attach_wifi_station(dnetif);
      if (derr != ESP_OK) {
        ESP_LOGE(TAG, "【NETIF 演练】准备阶段 attach 失败(%s)",
                 esp_err_to_name(derr));
        /* 与正式失败分支一致：attach 失败也可能已写 IDF 内部登记/驱动句柄，
           必须走统一回滚函数（不能直接 esp_netif_destroy 绕过清理）。 */
        const esp_err_t clr = wifi_netif_rollback(dnetif);
        ESP_LOGW(TAG, "【NETIF 演练】准备阶段失败回滚：clr=%s",
                 esp_err_to_name(clr));
        netif_drill_ok = false;
      } else {
        const esp_err_t clr = wifi_netif_rollback(dnetif);
        ESP_LOGW(TAG,
                 "【NETIF 演练】挂接成功后模拟失败回滚：rollback_clr=%s，随后重新创建正式 netif",
                 esp_err_to_name(clr));
        netif_drill_ok = (clr == ESP_OK);
      }
    }
  }
#endif

  /* 逐级手工创建默认 STA netif（2026-12-30 第四次审计 P2）：
     esp_netif_create_default_wifi_sta() 内部 assert(netif) + ESP_ERROR_CHECK，
     失败会 abort，无法实现真正无崩溃降级。这里用官方公开的等价低层 API
     逐步检查返回值：esp_netif_new(ESP_NETIF_DEFAULT_WIFI_STA())
     → esp_netif_attach_wifi_station() → esp_wifi_set_default_wifi_sta_handlers()。
     全部成功后才赋给 s_sta_netif；失败路径走 wifi_netif_rollback 回滚。 */
  esp_netif_config_t sta_netif_cfg = ESP_NETIF_DEFAULT_WIFI_STA();
  esp_netif_t *sta_netif = esp_netif_new(&sta_netif_cfg);
  if (sta_netif == NULL) {
    err = ESP_ERR_NO_MEM;
    ESP_LOGE(TAG, "esp_netif_new(STA) 失败");
    goto fail_sync;
  }
  err = esp_netif_attach_wifi_station(sta_netif);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_netif_attach_wifi_station 失败(%s)",
             esp_err_to_name(err));
    /* 🔴 IDF 的 esp_netif_attach_wifi() 在真正挂接前就已把 netif 写入内部静态
       数组 s_wifi_netifs[WIFI_IF_STA]，之后 create_and_attach 仍可能失败。
       必须先调官方清理接口撤回内部登记/驱动/默认处理器，再销毁 netif，
       否则留下指向已释放内存的悬空登记（2026-12-30 第五次审计 P2）。
       该接口对 driver==NULL 是安全的（内部仅 esp_wifi_destroy_if_driver(NULL)）。 */
    (void)wifi_netif_rollback(sta_netif);
    goto fail_sync;
  }
  err = esp_wifi_set_default_wifi_sta_handlers();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wifi_set_default_wifi_sta_handlers 失败(%s)",
             esp_err_to_name(err));
    (void)wifi_netif_rollback(sta_netif);
    goto fail_sync;
  }
  s_sta_netif = sta_netif;
  if (hostname != NULL) {
    err = esp_netif_set_hostname(s_sta_netif, hostname);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Hostname 设置失败(%s)，继续使用默认值",
               esp_err_to_name(err));
    } else {
      ESP_LOGI(TAG, "Hostname: %s", hostname);
    }
  }

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  if (!nvs_ready) {
    cfg.nvs_enable = false; /* NVS 不可用：禁止 WiFi 驱动访问 NVS */
  }
  err = esp_wifi_init(&cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wifi_init 失败(%s)", esp_err_to_name(err));
    goto fail_netif;
  }
  /* 凭据来自编译期常量，不需要（也不应依赖）持久化 WiFi 配置：
     显式使用 RAM 存储（IDF 默认 WIFI_STORAGE_FLASH 会访问 NVS）。 */
  err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wifi_set_storage(RAM) 失败(%s)", esp_err_to_name(err));
    goto fail_wifi;
  }

  wifi_instance = NULL;
  ip_instance = NULL;
  err = esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, &wifi_instance);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "注册 WIFI_EVENT 处理器失败(%s)", esp_err_to_name(err));
    goto fail_wifi;
  }
  err = esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, &ip_instance);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "注册 IP_EVENT 处理器失败(%s)", esp_err_to_name(err));
    goto fail_handlers;
  }

  wifi_config_t wifi_config = {0};

  strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));

  strncpy((char *)wifi_config.sta.password, password,
          sizeof(wifi_config.sta.password));

  err = esp_wifi_set_mode(WIFI_MODE_STA);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wifi_set_mode 失败(%s)", esp_err_to_name(err));
    goto fail_handlers;
  }
  err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wifi_set_config 失败(%s)", esp_err_to_name(err));
    goto fail_handlers;
  }
  err = esp_wifi_start();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wifi_start 失败(%s)", esp_err_to_name(err));
    goto fail_handlers;
  }

#if WIFI_CMD_DRILL == 1
  if (xTaskCreatePinnedToCore(wifi_cmd_drill_task, "wifi_cmd_drill", 4096, NULL,
                              2, NULL, 0) != pdPASS) {
    ESP_LOGE(TAG, "【CMD压测】任务创建失败");
  }
#endif
#if WIFI_NETIF_FAIL_DRILL == 1
  ESP_LOGI(TAG,
           "WIFI_NETIF_DRILL RESULT %s（回滚后重新创建 netif 并完成 esp_wifi_start）",
           netif_drill_ok ? "PASS" : "FAIL");
#endif
  return ESP_OK;

fail_handlers:
  if (ip_instance != NULL) {
    (void)esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                ip_instance);
    ip_instance = NULL;
  }
  if (wifi_instance != NULL) {
    (void)esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                wifi_instance);
    wifi_instance = NULL;
  }
fail_wifi:
  (void)esp_wifi_deinit();
fail_netif:
  if (s_sta_netif != NULL) {
    esp_netif_destroy_default_wifi(s_sta_netif);
    s_sta_netif = NULL;
  }
fail_sync:
  wifi_sync_cleanup();
  ESP_LOGE(TAG, "WiFi 初始化失败(%s)：进入无网络降级", esp_err_to_name(err));
  errlog_add('E', TAG, "WiFi 初始化失败(%s)：无网络降级", esp_err_to_name(err));
  return err;
}

void wifi_wait_connected(void) { wifi_wait_connected_timeout(0); }

bool wifi_wait_connected_timeout(uint32_t timeout_ms) {
  /* 未初始化或初始化失败已降级时 s_wifi_event_group 为 NULL（错误被清理）：
     直接返回 false，不能把空句柄交给 xEventGroupWaitBits（会断言/崩溃）。 */
  if (s_wifi_event_group == NULL) {
    return false;
  }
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

/** 把命令投递给状态所有者（2026-12-30 审计 P2-1 修正后的契约）。
 *  · 所有者任务自己调用 ⇒ 直接执行并返回真实结果（submitted=true）；
 *  · 其它任务调用 ⇒ 从进入函数起共用**一个 1s 总预算**：取命令锁 → 丢弃
 *    旧回执 → 分配唯一 req_id → 入命令队列 → 等待匹配回执。锁等待与回执
 *    等待共用同一截止时刻，整个 API 最坏阻塞 ≤1s（不再是 1s+1s）。
 *    只接受 req_id 匹配的回执；等待中收到的旧回执直接丢弃 ⇒ 不会串单。
 *
 *  返回值 / submitted（可为 NULL）：
 *    ESP_OK                    已经执行且成功，submitted=true
 *    ESP_ERR_TIMEOUT           **已入队**但总预算内未收到本人回执：submitted=true，
 *                              结果未知；命令仍在队列中，稍后仍会执行
 *    WIFI_ERR_CMD_NOT_SUBMITTED 锁等待耗尽预算 / 命令队列满：submitted=false，
 *                              命令未提交，无任何副作用
 *    ESP_ERR_INVALID_STATE     未初始化/已降级：submitted=false
 *    其它 esp_err              已执行且驱动返回该错误：submitted=true，结果已知 */
static esp_err_t wifi_post_cmd(wifi_msg_kind_t kind, bool *submitted) {
  if (submitted != NULL) {
    *submitted = false;
  }
  if (s_cmd_queue == NULL || s_reply_queue == NULL || s_cmd_lock == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  if (s_owner_task != NULL && xTaskGetCurrentTaskHandle() == s_owner_task) {
    if (submitted != NULL) {
      *submitted = true; /* 本任务同步执行，无队列环节 */
    }
    return wifi_owner_cmd(kind);
  }
  const TickType_t deadline =
      xTaskGetTickCount() + pdMS_TO_TICKS(WIFI_CMD_TIMEOUT_MS);
  if (xSemaphoreTake(s_cmd_lock, pdMS_TO_TICKS(WIFI_CMD_TIMEOUT_MS)) != pdTRUE) {
    WIFI_DIAG_INC(lock_timeouts);
    return WIFI_ERR_CMD_NOT_SUBMITTED;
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
  esp_err_t out = WIFI_ERR_CMD_NOT_SUBMITTED;
  if (xQueueSend(s_cmd_queue, &msg, 0) == pdTRUE) {
    WIFI_DIAG_INC(enqueued);
    if (submitted != NULL) {
      *submitted = true;
    }
    /* 等自己 req_id 的回执；与取锁共用同一个 deadline（总预算 ≤1s） */
    bool got_reply = false;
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
      /* 上一轮超时命令的迟到回执：req_id 不匹配，丢弃继续等自己那条 */
    }
    if (!got_reply) {
      WIFI_DIAG_INC(reply_timeouts);
      out = ESP_ERR_TIMEOUT; /* 已入队但结果未知；命令稍后仍会执行 */
      ESP_LOGW(TAG,
               "等待状态所有者处理命令超时（kind=%u req=%u；已入队，命令仍会执行）",
               (unsigned)kind, (unsigned)req_id);
    }
  } else {
    WIFI_DIAG_INC(send_fails);
    ESP_LOGE(TAG, "命令队列已满（kind=%u req=%u），命令未提交", (unsigned)kind,
             (unsigned)req_id);
  }
  xSemaphoreGive(s_cmd_lock);
  return out;
}

esp_err_t wifi_disconnect_ex(bool *submitted) {
  /* 主动断开（并关闭自动重连）—— 投递给状态所有者执行 */
  return wifi_post_cmd(WIFI_MSG_CMD_DISCONNECT, submitted);
}

esp_err_t wifi_disconnect(void) { return wifi_disconnect_ex(NULL); }

esp_err_t wifi_reconnect_ex(bool *submitted) {
  /* 恢复自动重连（按当前状态分派：IDLE/BACKOFF 立刻发起，CONNECTING 不重复，
     CONNECTED 先断开走重连事件流程）—— 投递给状态所有者执行 */
  return wifi_post_cmd(WIFI_MSG_CMD_RECONNECT, submitted);
}

esp_err_t wifi_reconnect(void) { return wifi_reconnect_ex(NULL); }

/**
 * ── 状态机时钟 / 事件处理（单所有者） ──
 * 由 wifi_task 的 100ms（引导期）/ 500ms（稳态）循环驱动，见 wifi.h 的说明。
 * **首次调用者即状态所有者**；此后只有它（同一任务）可以调用本函数。
 *
 * 每次进入先排空事件队列（STA_START / DISCONNECTED / GOT_IP），再排空命令
 * 队列（wifi_disconnect()/wifi_reconnect()）；若事件队列曾溢出/丢事件，按
 * 驱动真实链路状态与 netif IP 重同步。随后评估两个待决条件：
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

#if WIFI_CMD_DRILL == 1
  if (s_drill_sim_lost_start) {
    /* 压测注入（仅所有者执行）：模拟 STA_START 事件丢失——状态停在 IDLE、
       自动重连仍开、溢出标记置位（真实丢事件路径的等价前置状态）。 */
    s_drill_sim_lost_start = false;
    s_auto_reconnect = true;
    s_fail_streak = 0;
    s_retry_total = 0;
    s_deadline_us = 0;
    wifi_set_state(WIFI_STATE_IDLE);
    portENTER_CRITICAL(&s_mux);
    s_evt_overflow = true;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGW(TAG, "【CMD压测】模拟 STA_START 丢失：置 IDLE + auto_reconnect + 溢出标记");
  }
#endif

  /* 1) 排空队列：事件优先（驱动事实），命令随后；二者为独立队列
        （2026-12-30 审计 P3-1：命令积压不会挤掉驱动事件） */
  wifi_msg_t msg;
  while (s_evt_queue != NULL && xQueueReceive(s_evt_queue, &msg, 0) == pdTRUE) {
    wifi_handle_msg(&msg);
  }
  while (s_cmd_queue != NULL && xQueueReceive(s_cmd_queue, &msg, 0) == pdTRUE) {
    wifi_handle_msg(&msg);
  }

  /* 1b) 事件队列曾溢出/丢事件 ⇒ 按驱动真实链路 + netif IP 重同步状态 */
  bool overflow = false;
  portENTER_CRITICAL(&s_mux);
  overflow = s_evt_overflow;
  s_evt_overflow = false;
  portEXIT_CRITICAL(&s_mux);
  if (overflow) {
    WIFI_DIAG_INC(resync_events);
  }
  if (overflow || s_resync_pending) {
    wifi_resync_from_driver();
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
   2026-12-30 审计 P3-2：worker 统计结构放文件作用域静态存储（不随压测
   任务栈销毁而悬空）；完成计数读写都在 s_diag_mux 临界区内；等待超时先置
   停标志并等 worker 退出，再继续；压测任务退出时不留下仍指向其栈的指针。
   ══════════════════════════════════════════════════════════════════════════ */

typedef struct {
  int idx;
  uint32_t ok;
  uint32_t timeout;
  uint32_t not_submitted;
  uint32_t other;
  uint32_t max_ms;
  uint32_t stack_hwm;
} wifi_cmd_drill_worker_t;

static wifi_cmd_drill_worker_t s_drill_workers[WIFI_CMD_DRILL_WORKERS];

static uint32_t drill_elapsed_ms(int64_t t0) {
  const int64_t d = (esp_timer_get_time() - t0) / 1000;
  return (d <= 0) ? 0u : (uint32_t)d;
}

static uint32_t drill_workers_done_get(void) {
  portENTER_CRITICAL(&s_diag_mux);
  const uint32_t v = s_drill_workers_done;
  portEXIT_CRITICAL(&s_diag_mux);
  return v;
}

static void drill_workers_done_inc(void) {
  portENTER_CRITICAL(&s_diag_mux);
  s_drill_workers_done++;
  portEXIT_CRITICAL(&s_diag_mux);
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
  for (uint32_t i = 0; i < WIFI_CMD_DRILL_ITERS && !s_drill_stop; ++i) {
    /* 小抖动：让两个 worker 的调用错开/重叠，制造锁竞争 */
    if ((i % 3u) == 0u) {
      vTaskDelay(pdMS_TO_TICKS(1u + (uint32_t)((w->idx * 7 + (int)i) % 19)));
    }
    bool sub = false;
    const int64_t t0 = esp_timer_get_time();
    const esp_err_t err = wifi_disconnect_ex(&sub);
    const uint32_t ms = drill_elapsed_ms(t0);
    if (ms > w->max_ms) {
      w->max_ms = ms;
    }
    if (err == ESP_OK && sub) {
      w->ok++;
    } else if (err == ESP_ERR_TIMEOUT && sub) {
      w->timeout++;
    } else if (err == WIFI_ERR_CMD_NOT_SUBMITTED && !sub) {
      w->not_submitted++;
    } else {
      w->other++;
      ESP_LOGE(TAG,
               "【CMD压测】worker%d iter=%u disconnect 异常 err=%s(%d) sub=%d",
               w->idx, (unsigned)i, esp_err_to_name(err), (int)err, (int)sub);
    }
  }
  w->stack_hwm = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
  drill_workers_done_inc();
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

  /* ── 阶段 1a：强制超时（总预算 1s）+ 入队前 drain 丢弃迟到回执 ── */
  s_drill_slow_left = 1;
  bool sub1 = false, sub2 = false;
  int64_t t0 = esp_timer_get_time();
  const esp_err_t e1 = wifi_disconnect_ex(&sub1);
  const uint32_t ms1 = drill_elapsed_ms(t0);
  uint32_t waited = 0;
  while (wifi_diag_snapshot().replies_sent < 1u && waited < 5000u) {
    vTaskDelay(pdMS_TO_TICKS(50));
    waited += 50u;
  }
  t0 = esp_timer_get_time();
  const esp_err_t e2 = wifi_reconnect_ex(&sub2);
  const uint32_t ms2 = drill_elapsed_ms(t0);
  wifi_cmd_diag_t d = wifi_diag_snapshot();
  ESP_LOGI(TAG,
           "【CMD压测】阶段1a disconnect=%s(sub=%d,%ums) reconnect=%s(sub=%d,%ums) drained=%u sent=%u",
           esp_err_to_name(e1), (int)sub1, (unsigned)ms1, esp_err_to_name(e2),
           (int)sub2, (unsigned)ms2, (unsigned)d.stale_drained,
           (unsigned)d.replies_sent);
  if (e1 != ESP_ERR_TIMEOUT || !sub1 || ms1 > 1100u || e2 != ESP_OK || !sub2 ||
      d.stale_drained < 1u) {
    pass = false;
  }

  /* ── 阶段 1b：等待本人回执期间按 req_id 丢弃迟到回执（skip 分支）── */
  s_drill_slow_left = 1;
  bool sub3 = false, sub4 = false;
  t0 = esp_timer_get_time();
  const esp_err_t e3 = wifi_disconnect_ex(&sub3);
  const uint32_t ms3 = drill_elapsed_ms(t0);
  t0 = esp_timer_get_time();
  const esp_err_t e4 = wifi_disconnect_ex(&sub4);
  const uint32_t ms4 = drill_elapsed_ms(t0);
  d = wifi_diag_snapshot();
  ESP_LOGI(TAG,
           "【CMD压测】阶段1b disconnect=%s(sub=%d,%ums) disconnect2=%s(sub=%d,%ums) skipped=%u drained=%u",
           esp_err_to_name(e3), (int)sub3, (unsigned)ms3, esp_err_to_name(e4),
           (int)sub4, (unsigned)ms4, (unsigned)d.stale_skipped,
           (unsigned)d.stale_drained);
  if (e3 != ESP_ERR_TIMEOUT || !sub3 || ms3 > 1100u || e4 != ESP_OK || !sub4 ||
      d.stale_skipped < 1u) {
    pass = false;
  }

  /* ── 阶段 2：2 个并发任务各 60 次跨任务 disconnect（锁竞争 + 回执匹配）── */
  memset(s_drill_workers, 0, sizeof(s_drill_workers));
  s_drill_stop = false;
  portENTER_CRITICAL(&s_diag_mux);
  s_drill_workers_done = 0;
  portEXIT_CRITICAL(&s_diag_mux);
  int created = 0;
  for (int i = 0; i < WIFI_CMD_DRILL_WORKERS; ++i) {
    s_drill_workers[i].idx = i;
    if (xTaskCreatePinnedToCore(wifi_cmd_drill_worker, "wifi_cmd_w", 3072,
                                &s_drill_workers[i], 3, NULL, 0) != pdPASS) {
      ESP_LOGE(TAG, "【CMD压测】worker%d 创建失败", i);
      pass = false;
    } else {
      created++;
    }
  }
  const int64_t wt0 = esp_timer_get_time();
  const uint32_t wait_limit_ms = 180000u + (uint32_t)created * 1000u;
  while (created > 0 && drill_workers_done_get() < (uint32_t)created &&
         drill_elapsed_ms(wt0) < wait_limit_ms) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  if (created > 0 && drill_workers_done_get() < (uint32_t)created) {
    ESP_LOGE(TAG, "【CMD压测】等待 worker 超时（done=%u/%d），通知停止并等待退出",
             (unsigned)drill_workers_done_get(), created);
    s_drill_stop = true;
    const int64_t gt0 = esp_timer_get_time();
    while (drill_workers_done_get() < (uint32_t)created &&
           drill_elapsed_ms(gt0) < 5000u) {
      vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (drill_workers_done_get() < (uint32_t)created) {
      ESP_LOGE(TAG, "【CMD压测】worker 未在 5s 内退出（done=%u/%d）；统计为静态存储，任务退出不影响其内存安全",
               (unsigned)drill_workers_done_get(), created);
      created = 0; /* 不再读取可能仍在更新的计数 */
    }
    pass = false;
  }
  uint32_t w_ok = 0, w_to = 0, w_ns = 0, w_other = 0, w_max_ms = 0;
  for (int i = 0; i < created; ++i) {
    w_ok += s_drill_workers[i].ok;
    w_to += s_drill_workers[i].timeout;
    w_ns += s_drill_workers[i].not_submitted;
    w_other += s_drill_workers[i].other;
    if (s_drill_workers[i].max_ms > w_max_ms) {
      w_max_ms = s_drill_workers[i].max_ms;
    }
  }
  const uint32_t completed = w_ok + w_to + w_ns + w_other;
  const uint32_t expected = (uint32_t)(WIFI_CMD_DRILL_ITERS * created);
  ESP_LOGI(TAG,
           "【CMD压测】阶段2 并发 disconnect %d×%u：ok=%u reply_timeout=%u not_submitted=%u other=%u total=%u/%u max_call_ms=%u worker_hwm=[%u,%u]",
           WIFI_CMD_DRILL_WORKERS, (unsigned)WIFI_CMD_DRILL_ITERS,
           (unsigned)w_ok, (unsigned)w_to, (unsigned)w_ns, (unsigned)w_other,
           (unsigned)completed, (unsigned)expected, (unsigned)w_max_ms,
           (unsigned)s_drill_workers[0].stack_hwm,
           (unsigned)s_drill_workers[1].stack_hwm);
  if (w_other != 0u || completed != expected || w_max_ms > 1100u) {
    pass = false;
  }

  /* ── 阶段 3：3 轮跨任务 disconnect→reconnect，验证最终恢复连接与 IP ── */
  for (int c = 0; c < WIFI_CMD_DRILL_CYCLES; ++c) {
    bool sd = false, sr = false;
    const esp_err_t ed = wifi_disconnect_ex(&sd);
    vTaskDelay(pdMS_TO_TICKS(800)); /* 让所有者处理完 DISCONNECTED 事件、驱动停稳 */
    const int64_t tconn0 = esp_timer_get_time();
    const esp_err_t er = wifi_reconnect_ex(&sr);
    const bool got = drill_wait_connected(25000);
    const uint32_t connect_ms = drill_elapsed_ms(tconn0);
    char ip[16] = {0};
    const bool has_ip = wifi_get_ip_str(ip, sizeof(ip));
    ESP_LOGI(TAG,
             "【CMD压测】阶段3 轮%d disconnect=%s(sub=%d) reconnect=%s(sub=%d) connected=%d ip=%s connect_ms=%u",
             c + 1, esp_err_to_name(ed), (int)sd, esp_err_to_name(er), (int)sr,
             (int)got, has_ip ? ip : "-", (unsigned)connect_ms);
    if (ed != ESP_OK || !sd || er != ESP_OK || !sr || !got || !has_ip) {
      pass = false;
    }
    vTaskDelay(pdMS_TO_TICKS(300));
  }

  /* ── 阶段 4：模拟事件队列满丢弃 DISCONNECTED 事件 ⇒ 溢出重同步恢复 ── */
  if (!drill_wait_connected(15000)) {
    ESP_LOGE(TAG, "【CMD压测】阶段4 前置未连接");
    pass = false;
  } else {
    const uint32_t gen_before = wifi_get_connect_generation();
    const wifi_cmd_diag_t d0 = wifi_diag_snapshot();
    s_drill_drop_evt = 1; /* 下一条驱动事件（DISCONNECTED）丢弃并置溢出标记 */
    const esp_err_t edrop = esp_wifi_disconnect();
    bool recovered = false;
    for (int i = 0; i < 200; ++i) { /* 最长 20s */
      const wifi_cmd_diag_t dn = wifi_diag_snapshot();
      if (dn.resync_events > d0.resync_events &&
          dn.resync_offline > d0.resync_offline &&
          wifi_get_connect_generation() != gen_before &&
          wifi_is_connected()) {
        recovered = true;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    d = wifi_diag_snapshot();
    ESP_LOGI(TAG,
             "【CMD压测】阶段4 丢DISCONNECTED事件：esp_wifi_disconnect=%s recovered=%d resync_events=%u resync_offline=%u resync_online=%u drop_evt_left=%d",
             esp_err_to_name(edrop), (int)recovered,
             (unsigned)(d.resync_events - d0.resync_events),
             (unsigned)(d.resync_offline - d0.resync_offline),
             (unsigned)(d.resync_online - d0.resync_online),
             (int)s_drill_drop_evt);
    if (edrop != ESP_OK || !recovered) {
      pass = false;
    }
  }

  /* ── 阶段 4b：真正填满事件队列（xQueueSend 失败路径）+ 溢出标记 + 队列恢复 ── */
  if (!drill_wait_connected(15000)) {
    ESP_LOGE(TAG, "【CMD压测】阶段4b 前置未连接");
    pass = false;
  } else {
    const wifi_cmd_diag_t dq0 = wifi_diag_snapshot();
    const UBaseType_t old_prio = uxTaskPriorityGet(NULL);
    /* 临时提高到高于 wifi_task(4)，保证填充期间不被所有者 tick 抽干（仅微秒级） */
    vTaskPrioritySet(NULL, 5);
    wifi_msg_t dummy = {0};
    dummy.kind = (uint8_t)0xFF; /* 所有者 default 分支直接忽略的占位事件 */
    int pushed = 0;
    while (uxQueueMessagesWaiting(s_evt_queue) <
               (UBaseType_t)WIFI_EVT_QUEUE_LEN &&
           pushed < 64) {
      wifi_evt_post(&dummy);
      pushed++;
    }
    const bool filled = (uxQueueMessagesWaiting(s_evt_queue) ==
                         (UBaseType_t)WIFI_EVT_QUEUE_LEN);
    bool overflow_flag = false;
    if (filled) {
      wifi_evt_post(&dummy); /* 第 17 条：真实 xQueueSend 失败 → 置标记 + 报错 */
      portENTER_CRITICAL(&s_mux);
      overflow_flag = s_evt_overflow;
      portEXIT_CRITICAL(&s_mux);
    }
    vTaskPrioritySet(NULL, old_prio);
    bool drained = false;
    for (int i = 0; i < 50; ++i) { /* 5s */
      const wifi_cmd_diag_t dn = wifi_diag_snapshot();
      if (uxQueueMessagesWaiting(s_evt_queue) == 0 &&
          dn.resync_events > dq0.resync_events) {
        drained = true;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    bool usable_again = false;
    if (drained) {
      wifi_evt_post(&dummy); /* 重同步后队列应恢复可用：再投一条应成功入队 */
      const bool enqueued_again = (uxQueueMessagesWaiting(s_evt_queue) >= 1);
      vTaskDelay(pdMS_TO_TICKS(700)); /* 等下一个 tick 排空 */
      usable_again = enqueued_again &&
                     (uxQueueMessagesWaiting(s_evt_queue) == 0) &&
                     wifi_is_connected();
    }
    d = wifi_diag_snapshot();
    ESP_LOGI(TAG,
             "【CMD压测】阶段4b 填满事件队列：filled=%d pushed=%d overflow_flag=%d drained_resync=%d usable_again=%d resync_events=%u q_left=%u drop_evt_left=%d",
             (int)filled, pushed, (int)overflow_flag, (int)drained,
             (int)usable_again, (unsigned)(d.resync_events - dq0.resync_events),
             (unsigned)uxQueueMessagesWaiting(s_evt_queue),
             (int)s_drill_drop_evt);
    if (!filled || !overflow_flag || !drained || !usable_again) {
      pass = false;
    }
  }

  /* ── 阶段 4c：CONNECTING 中 DISCONNECTED 事件丢失 → 宽限期后快速退避重连 ── */
  if (!drill_wait_connected(15000)) {
    ESP_LOGE(TAG, "【CMD压测】阶段4c 前置未连接");
    pass = false;
  } else {
    bool sd = false, sr = false;
    const esp_err_t ed = wifi_disconnect_ex(&sd);
    vTaskDelay(pdMS_TO_TICKS(800));
    const int64_t tc0 = esp_timer_get_time();
    const uint32_t gen_before = wifi_get_connect_generation();
    const esp_err_t er = wifi_reconnect_ex(&sr);
    const wifi_state_t st_after = wifi_get_state(); /* 期望 CONNECTING */
    const wifi_cmd_diag_t dc0 = wifi_diag_snapshot();
    s_drill_drop_evt = 1; /* 丢弃接下来的 DISCONNECTED 事件 */
    const esp_err_t eabort = esp_wifi_disconnect(); /* 打断本次连接尝试 */
    bool recovered = false;
    for (int i = 0; i < 400; ++i) { /* 最长 40s：宽限期 10s + 退避 + 可能的重试，留足余量 */
      const wifi_cmd_diag_t dn = wifi_diag_snapshot();
      if (dn.resync_offline > dc0.resync_offline && wifi_is_connected() &&
          wifi_get_connect_generation() != gen_before) {
        recovered = true;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    const uint32_t ms = drill_elapsed_ms(tc0);
    d = wifi_diag_snapshot();
    ESP_LOGI(TAG,
             "【CMD压测】阶段4c CONNECTING丢DISCONNECTED：disc=%s(%d) reconn=%s(%d) state_after=%s abort=%s recovered=%d elapsed_ms=%u resync_offline=%u drop_evt_left=%d state=%s",
             esp_err_to_name(ed), (int)sd, esp_err_to_name(er), (int)sr,
             wifi_state_name(st_after), esp_err_to_name(eabort), (int)recovered,
             (unsigned)ms,
             (unsigned)(d.resync_offline - dc0.resync_offline),
             (int)s_drill_drop_evt, wifi_state_name(wifi_get_state()));
    if (ed != ESP_OK || !sd || er != ESP_OK || !sr ||
        st_after != WIFI_STATE_CONNECTING || eabort != ESP_OK || !recovered) {
      pass = false;
    }
  }

  /* ── 阶段 4d：模拟 STA_START 丢失（IDLE+自动重连）→ 重同步补发连接 ── */
  if (!drill_wait_connected(15000)) {
    ESP_LOGE(TAG, "【CMD压测】阶段4d 前置未连接");
    pass = false;
  } else {
    bool sd = false;
    const esp_err_t ed = wifi_disconnect_ex(&sd); /* → IDLE, auto_reconnect=false */
    vTaskDelay(pdMS_TO_TICKS(800));
    const uint32_t gen_before = wifi_get_connect_generation();
    const wifi_cmd_diag_t dd0 = wifi_diag_snapshot();
    s_drill_sim_lost_start = true; /* 下一 tick 由所有者模拟 STA_START 丢失 */
    bool recovered = false;
    for (int i = 0; i < 150; ++i) { /* 最长 15s */
      const wifi_cmd_diag_t dn = wifi_diag_snapshot();
      if (dn.resync_restart > dd0.resync_restart && wifi_is_connected() &&
          wifi_get_connect_generation() != gen_before) {
        recovered = true;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    d = wifi_diag_snapshot();
    ESP_LOGI(TAG,
             "【CMD压测】阶段4d STA_START丢失：disc=%s(%d) recovered=%d resync_restart=%u state=%s",
             esp_err_to_name(ed), (int)sd, (int)recovered,
             (unsigned)(d.resync_restart - dd0.resync_restart),
             wifi_state_name(wifi_get_state()));
    if (ed != ESP_OK || !sd || !recovered) {
      pass = false;
    }
  }

  /* ── 收尾：计数不变量核对（此时所有命令均已被所有者处理并回执）── */
  vTaskDelay(pdMS_TO_TICKS(600));
  d = wifi_diag_snapshot();
  const uint32_t reply_q_left =
      (s_reply_queue != NULL) ? (uint32_t)uxQueueMessagesWaiting(s_reply_queue)
                              : 0u;
  const uint32_t cmd_q_left =
      (s_cmd_queue != NULL) ? (uint32_t)uxQueueMessagesWaiting(s_cmd_queue)
                            : 0u;
  const uint32_t consumed = d.matched + d.stale_drained + d.stale_skipped;
  if (d.replies_lost != 0u || d.send_fails != 0u ||
      d.enqueued != d.replies_sent ||
      d.replies_sent != consumed + reply_q_left || reply_q_left != 0u ||
      cmd_q_left != 0u || d.lock_timeouts != w_ns ||
      d.slow_injected != 2u || d.reply_timeouts < 2u ||
      d.stale_drained < 1u || d.stale_skipped < 1u || d.matched == 0u) {
    pass = false;
  }
  ESP_LOGI(TAG,
           "WIFI_CMD_DRILL RESULT %s | enqueued=%u sent=%u lost=%u matched=%u "
           "reply_timeout=%u lock_timeout=%u worker_not_submitted=%u stale_drained=%u "
           "stale_skipped=%u send_fail=%u slow_injected=%u reply_q_left=%u "
           "cmd_q_left=%u resync_events=%u resync_offline=%u resync_online=%u "
           "resync_restart=%u drill_hwm=%u",
           pass ? "PASS" : "FAIL", (unsigned)d.enqueued,
           (unsigned)d.replies_sent, (unsigned)d.replies_lost,
           (unsigned)d.matched, (unsigned)d.reply_timeouts,
           (unsigned)d.lock_timeouts, (unsigned)w_ns,
           (unsigned)d.stale_drained, (unsigned)d.stale_skipped,
           (unsigned)d.send_fails, (unsigned)d.slow_injected,
           (unsigned)reply_q_left, (unsigned)cmd_q_left,
           (unsigned)d.resync_events, (unsigned)d.resync_offline,
           (unsigned)d.resync_online, (unsigned)d.resync_restart,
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

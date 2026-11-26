/**
 * @file mqtt_report.c
 * @brief 错误档案的 MQTT 上报实现。设计依据与取舍见 mqtt_report.h 顶部。
 *
 * 结构概要：
 *   · 事件回调（运行在 **mqtt 组件自己的任务**上下文）只做**四件事**：
 *     置/清 `s_connected`、在 `PUBLISHED` 且 msg_id 匹配时 `errlog_ack()`、
 *     断连时向错误档案写一条 W（见 `MQTT_EVENT_DISCONNECTED` 分支的说明）、
 *     计数。**不做任何网络或耗时操作**。
 *   · 上报任务（本模块自己的任务）每 1 s 一拍：超时放弃 → peek → publish。
 *   · 一次只允许一条在飞（in-flight=1）：既保证顺序与 `errlog` 的"最旧优先"
 *     一致，又保证 outbox 深度 ≤ 1（远低于 4096 B 的硬阀）。
 */

#if APP_MQTT_REPORT

#include "mqtt_report.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mqtt_client.h"

#include "diag.h"
#include "errlog.h"
#include "mqtt_secret.h"
#include "wifi.h"

static const char *const TAG = "MQTT";

/* ══════════════════════════════════════════════════════════════════════════
   编译期配置
   ══════════════════════════════════════════════════════════════════════════ */

/** 上报任务栈。用途：调用 publish（组件内部会构造报文并写 socket）+
 *  JSON 组装（用 static 缓冲，不占栈）+ 函数调用链。
 *  ⚠️ 不要减到 2048 以下：publish 链路里有组件内部的 snprintf/memcpy。 */
#define MQTT_REPORT_TASK_STACK 4096

/** 上报任务优先级。刻意**低于** wifi_task(4)，与之同核 ⇒ WiFi 永不被上报
 *  抢占（无线链路的实时性优先于错误上报）。也不高于 usb 日志任务(2)。 */
#define MQTT_REPORT_TASK_PRIO 2

/** 上报任务所在核：PRO_CPU(0)，与 WiFi 同核。**不进 core1** —— core1 是
 *  IMU/GUI 实时链（详见 main.c 里 usb 任务迁移的注释）。 */
#define MQTT_REPORT_TASK_CORE 0

/** mqtt 组件内部任务优先级。默认 5 会**高于** wifi_task(4) ⇒ 显式降到 3：
 *  低于 WiFi、高于日志任务，既保证网络收发不拖累无线链路，又不会被日志
 *  汇长时间压制。 */
#define MQTT_CLIENT_TASK_PRIO 3

/** 🔴 传输层操作超时（ms）。**这是阻塞的上界**，默认 10 000 ms 会在
 *  写 socket 卡住时直接吃掉整个看门狗周期。1 s 对公网 RTT（实测 ~50 ms）
 *  有 20 倍余量。 */
#define MQTT_NET_TIMEOUT_MS 1000

/** 🔴 outbox 字节上限。必须 **> 0** 才启用组件里的"满则立即返回 -2"检查
 *  （源码 mqtt_client.c:2606）。设 0（默认）等于放弃该保护。 */
#define MQTT_OUTBOX_LIMIT 4096

/** 断线后重连间隔（ms）。5 s：比默认 10 s 更积极，又不至于把日志刷满。 */
#define MQTT_RECONNECT_MS 5000

/** keepalive（秒）。60 比默认 120 更能及时暴露半开连接。 */
#define MQTT_KEEPALIVE_S 60

/** 上报任务节拍（ms）。 */
#define MQTT_TICK_MS 1000

/* ══════════════════════════════════════════════════════════════════════════
   批量注入自检（**默认 0**；方案与判据见 docs/errlog-burst-drill.md）
   ══════════════════════════════════════════════════════════════════════════ */

/** 🔴 注入自检开关（默认 0）。与 `errlog.h` 的 `APP_ERRLOG_SELFTEST`、
 *  `lcd.h` 的 `APP_LCD_FAIL_DRILL` 同款约定：只允许临时打开做一次专门短测。
 *
 *  **为什么需要它**：正常运行时一条错误都不产生（72 h 实测 E 级 0 条；8 h
 *  长跑环 `写=0`）⇒ 16 KB 错误环**永远是空的**。空环只能证明"环是空的"，
 *  证明不了"环满了会怎样" —— 而环满（`overwritten > 0`）恰恰是本模块最需要
 *  验证的边界：`errlog_ack()` 的「只前进」撞上被覆盖游标、`el_clamp_cursor()`
 *  的丢失记账、MQTT 侧 `pending` 的单调性，这些分支**只在环满时被激活**。
 *
 *  ⚠️ 与 `APP_ERRLOG_SELFTEST` 的分工（**不要混用**）：
 *    · `APP_ERRLOG_SELFTEST`（errlog.h）= 开机写 **1 条** ⇒ 验证"写入 → 入环 →
 *      `errlog_pump()` 回吐"这条链路是**通的**（一个点）。
 *    · 本开关 = 持续批量注入 ⇒ 验证"积累到环满 → 逐条上报 → 排空"（一整条线）。
 *
 *  **代价（务必清楚）**：注入记录会占满错误环并覆盖真实错误 ⇒ **只允许在
 *  专门的短测里打开**，绝不在长跑 / 回归基线上开。 */
#define APP_ERRLOG_BURST_DRILL 0

#if APP_ERRLOG_BURST_DRILL
/** 每拍注入条数。**必须 > 1**：等于 1 时与上报速率相同 ⇒ 环里恒不积压，
 *  永远压不到覆盖路径。取 5 ⇒ 净积压 4 条/拍。 */
#define DRILL_PER_TICK 5u
/** 注入持续拍数（= 秒，因节拍为 1 s）。300 × 5 = 1500 条，远超环容量
 *  （16 KB ÷ ≈73 B/条 ≈ 224 条）⇒ 必然进入持续覆盖。之后**自动停止注入**，
 *  让后续拍数专门观察排空。 */
#define DRILL_TICKS 300u
#endif

/** 在飞条目多久未确认即放弃（ms）。放弃时**不 ack** ⇒ 下一拍重新 peek 到
 *  同一条并重发（至少一次）。10 s 相对一次 QoS1 往返（实测 ~100 ms）
 *  有两个数量级余量，不会误放弃。 */
#define MQTT_INFLIGHT_TIMEOUT_MS 10000

/** JSON 缓冲。错误正文上限 `ERRLOG_LINE_MAX`(320)，加转义最坏翻倍 +
 *  字段外壳 ⇒ 512 足够且不浪费（static 存放，不进任务栈）。 */
#define MQTT_JSON_MAX 512

#define MQTT_TOPIC_MAX 64

/* ══════════════════════════════════════════════════════════════════════════
   状态
   ══════════════════════════════════════════════════════════════════════════ */

static esp_mqtt_client_handle_t s_client = NULL;

/** 上报任务的句柄。唯一用途：登记到 diag 的栈水位监控（见
 *  `mqtt_report_init()` 里 `diag_task_register()` 处的说明）。 */
static TaskHandle_t s_task = NULL;

static volatile bool s_inited = false;
static volatile bool s_started = false;   /* client 已 start（= 已等到 WiFi） */
static volatile bool s_start_failed = false;
static volatile bool s_connected = false; /* broker 已连接 */

static volatile uint32_t s_published = 0; /* 收到 PUBACK 并已 ack */
static volatile uint32_t s_failed = 0;    /* 失败/超时/ERROR 事件 */

/* ── in-flight：一次只允许一条 ── */
static volatile int s_inflight_msg = -1;  /* >=0: msg_id；-1: 空闲 */
static volatile uint32_t s_inflight_pos = 0;
static volatile uint32_t s_inflight_at_ms = 0;
static volatile bool s_inflight_is_status = false; /* true = 上线通告 */
static volatile bool s_announced = false;

/* 单实例缓冲：**只有上报任务一个消费者**（peek 与组 JSON 都在它里面），
 * 故用 static 而非任务栈 —— 既省栈（errlog_rec_t 本身 336 B + JSON 512 B），
 * 也避免每次循环重新构造。回调**不触碰**这两个缓冲。 */
static errlog_rec_t s_rec;
static char s_json[MQTT_JSON_MAX];

static char s_topic_errlog[MQTT_TOPIC_MAX];
static char s_topic_status[MQTT_TOPIC_MAX];

#if APP_ERRLOG_BURST_DRILL
/** 注入自检已走过的拍数（仅注入版存在；达到 DRILL_TICKS 即停止注入）。 */
static uint32_t s_drill_tick = 0;
#endif

/* ══════════════════════════════════════════════════════════════════════════
   JSON 组装
   ══════════════════════════════════════════════════════════════════════════ */

/** 把 `src` 作为 JSON 字符串内容追加进 `dst`（只做必需转义）。
 *
 *  为什么必须转义：错误正文来自 `ESP_LOGx` 的格式化结果，可能含 `"` 或 `\`
 *  （例如打印 SSID、文件路径、`"..."` 引号），不转义会产出非法 JSON，
 *  服务端解析直接失败 —— 而且是**静默**失败（设备侧看不到）。
 *
 *  只处理三种情况，不做 `\uXXXX`：`"` 与 `\` 加反斜杠；控制字符（< 0x20）
 *  替换为空格。档案正文是单行日志文本，控制字符本不该出现，替换成空格
 *  既保持可读又不破坏结构。
 *
 *  @return 追加后的写入位置（不会越过 cap，始终为 NUL 留位）
 */
static size_t json_escape_append(char *dst, size_t cap, size_t used,
                                const char *src) {
  for (const char *p = src; *p != '\0' && (used + 2u) < cap; ++p) {
    const unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      dst[used++] = '\\';
      dst[used++] = (char)c;
    } else if (c < 0x20u) {
      dst[used++] = ' ';
    } else {
      dst[used++] = (char)c;
    }
  }
  return used;
}

/** 组装错误条目 JSON：`{"ts":<开机ms>,"lvl":"E","msg":"<正文>"}`
 *  @return 已写入的字节数（不含 NUL）；0 表示放不下 */
static size_t build_errlog_json(const errlog_rec_t *rec) {
  size_t used = (size_t)snprintf(s_json, MQTT_JSON_MAX,
                                 "{\"ts\":%u,\"lvl\":\"%c\",\"msg\":\"",
                                 (unsigned)rec->ts_ms, rec->level);
  if (used >= MQTT_JSON_MAX) {
    return 0;
  }
  used = json_escape_append(s_json, MQTT_JSON_MAX, used, rec->text);
  if ((used + 2u) >= MQTT_JSON_MAX) {
    return 0;
  }
  s_json[used++] = '"';
  s_json[used++] = '}';
  s_json[used] = '\0';
  return used;
}

/** 组装上线通告 JSON：`{"event":"online","fw":"<前 8 字节 sha>"}`
 *
 *  为什么带固件身份：本项目"固件身份只认 `app_init` 的 ELF SHA256"，
 *  远程看到它就能确认**跑的是哪一版**，避免"以为是新固件其实没烧上"。
 *  只取前 8 字节（16 hex）——足以区分，且报文短。 */
static size_t build_status_json(void) {
  const esp_app_desc_t *app = esp_app_get_description();
  char sha[17];
  if (app != NULL) {
    for (int i = 0; i < 8; ++i) {
      (void)snprintf(sha + (i * 2), 3, "%02x", app->app_elf_sha256[i]);
    }
  } else {
    (void)snprintf(sha, sizeof(sha), "unknown");
  }
  sha[16] = '\0';
  return (size_t)snprintf(s_json, MQTT_JSON_MAX,
                          "{\"event\":\"online\",\"fw\":\"%s\"}", sha);
}

/* ══════════════════════════════════════════════════════════════════════════
   事件回调（运行在 mqtt 组件的任务上下文）
   ══════════════════════════════════════════════════════════════════════════ */

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data) {
  (void)handler_args;
  (void)base;
  const esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)event_data;

  switch ((esp_mqtt_event_id_t)event_id) {
  case MQTT_EVENT_CONNECTED:
    s_connected = true;
    ESP_LOGI(TAG, "已连上 broker：%s（错误主题 %s）", MQTT_BROKER_URI,
             s_topic_errlog);
    break;

  case MQTT_EVENT_DISCONNECTED: {
    /* 🔴 必须先取这个边沿标志，再置 `s_connected=false`（理由见下方埋点处）。 */
    const bool was_connected = s_connected;
    s_connected = false;
    /* 🔴 在飞的那条**不推进 ack**。这是"至少一次"的落点：已发出但未收到
       PUBACK 的记录，重连后会被 `errlog_peek()` 再次取到并重发。
       若在这里 ack，它的投递状态就成了"既没成功、也被标记为已上报"。 */
    s_inflight_msg = -1;
    ESP_LOGW(TAG, "与 broker 断开（组件将自动重连）");

    /* 🔴 断连要**进环**，但**只在"由连到断"的边沿上进（2026-09-25 补）。
       ── 为什么要埋这个点 ──
       起因是 8 h 长跑实测暴露的一处"假绿灯"：长跑期间串口记到 8 次
       `W MQTT: 与 broker 断开`，而错误环统计 `写` **全程为 0** —— 于是
       "环里没有错误"会被读成"没有错误"，实际是**这条错误根本没进环**。
       环是现场留存的权威副本（USB 不插时串口什么也留不下），凡"值得事后
       追溯"的事件都必须显式埋点 —— 与 `errlog.h` 顶部选"显式第二通道"
       而非 `esp_log_set_vprintf()` 钩子是同一条逻辑。

       ── 为什么不能无条件记 ──
       查组件源码（`espressif__mqtt/mqtt_client.c` v1.1.0）：本事件由
       `esp_mqtt_abort_connection()` **无条件**发出（见该文件 1005 行），
       而该函数**在连接/重连失败路径上也被调用**（同文件 2035 行
       `Error transport connect`、2043 行 `MQTT connect failed`）。
       也就是说 broker 长期不可达时，每 `MQTT_RECONNECT_MS`(5 s) 就发一次
       本事件 ⇒ 约 **2880 条/4 h**，16 KB 环（≈224 条）会被瞬间淹掉，
       **真实错误反被覆盖** —— 埋点反而把环变成"断连垃圾桶"。
       （顺带纠正一个读数：8 h 长跑判据里的"断连 8 次"**主要是重连失败
        次数**，不是 8 次独立断连 —— 那 58.7 s 窗口内 7 次重连失败各发一条。）

       ── 判据 ──
       `was_connected == true` ⇒ 本次是"**链路从正常变为异常**"这一事件，
       记一条；长时间离线期间的重试次数由 `s_failed` 计数与串口日志负责。
       环的定位是**事件档案**，不是重试日志。

       ── 上下文安全 ──
       本回调运行在 esp-mqtt 自建任务（栈 6144）；`errlog_add()` 是纯内存写
       + 锁（拿不到锁即丢弃并计数，**零阻塞**），不做网络或耗时操作
       ⇒ 不违反文件顶部"回调不做网络/耗时操作"的约束。 */
    if (was_connected) {
      errlog_add('W', TAG, "与 broker 断开（组件将自动重连）");
    }
    break;
  }

  case MQTT_EVENT_PUBLISHED:
    /* QoS1 的投递确认。只有 msg_id 与在飞条匹配才算数。 */
    if (!s_inflight_is_status && s_inflight_msg >= 0 &&
        ev != NULL && ev->msg_id == s_inflight_msg) {
      errlog_ack(s_inflight_pos); /* ← 投递成功，游标才前进 */
      s_published++;
      s_inflight_msg = -1;
    } else if (s_inflight_is_status && s_inflight_msg >= 0 &&
               ev != NULL && ev->msg_id == s_inflight_msg) {
      s_announced = true;
      s_inflight_msg = -1;
    }
    break;

  case MQTT_EVENT_ERROR:
    s_failed++;
    break;

  default:
    break;
  }
}

/* ══════════════════════════════════════════════════════════════════════════
   上报任务
   ══════════════════════════════════════════════════════════════════════════ */

/** 发布一条并登记在飞。
 *  @return true 已入队（调用方已登记 s_inflight_*）；false 失败或不需在飞 */
static bool publish_and_track(const char *topic, size_t len, bool is_status,
                              uint32_t pos, uint32_t now_ms) {
  /* 上线通告用 **retained**（broker 保留最后一条）：使服务端**任意时刻**
     订阅都能立刻看到"设备最近一次上线用的固件身份"，不必恰好赶在设备
     上线那一刻挂上订阅 —— 排查问题时"晚一步就没数据"是很实际的痛点。
     错误条目**不**保留：它们是一次性事件，若保留，每次新订阅都会把历史
     重复投递一遍，反而淹没新数据。 */
  const int retain = is_status ? 1 : 0;
  const int msg_id = esp_mqtt_client_publish(s_client, topic, s_json, (int)len,
                                             1 /*QoS1*/, retain);
  if (msg_id < 0) {
    /* 源码语义：-1 = 失败/未连接（含 SKIP_PUBLISH_IF_DISCONNECTED）；
       -2 = outbox 已满（outbox.limit 生效）。两种情况都**不 ack**，
       下一拍会重新 peek 到同一条 ⇒ 不丢。 */
    s_failed++;
    return false;
  }
  s_inflight_pos = pos;
  s_inflight_is_status = is_status;
  s_inflight_at_ms = now_ms;
  s_inflight_msg = msg_id;
  return true;
}

static void mqtt_report_task(void *arg) {
  (void)arg;

  /* ── 阶段 1：等 WiFi 真正拿到 IP。
     不早启动的理由见头文件：没有 IP 时组件会反复连接失败并打错误日志，
     污染"串口日志 = 回归基线"这一资产。等待期间零副作用、零 CPU。 ── */
  while (!wifi_is_connected()) {
    vTaskDelay(pdMS_TO_TICKS(500));
  }

  (void)snprintf(s_topic_errlog, sizeof(s_topic_errlog), "%s/errlog",
                 MQTT_TOPIC_PREFIX);
  (void)snprintf(s_topic_status, sizeof(s_topic_status), "%s/status",
                 MQTT_TOPIC_PREFIX);

  const esp_err_t ret = esp_mqtt_client_start(s_client);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "启动 MQTT 客户端失败：%s ⇒ 上报功能停用（不影响其他功能）",
             esp_err_to_name(ret));
    errlog_add('E', TAG, "启动 MQTT 客户端失败: %s", esp_err_to_name(ret));
    s_start_failed = true;
    vTaskDelete(NULL); /* 自身退出：不留下一个永远不工作的任务 */
    return;
  }
  s_started = true;
  ESP_LOGI(TAG, "MQTT 上报已启动（%s）", MQTT_BROKER_URI);

  while (1) {
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    /* ① 在飞超时 ⇒ 放弃这条在飞状态（**不 ack**，下一拍会重发同一条）。 */
    if (s_inflight_msg >= 0 &&
        (now_ms - s_inflight_at_ms) > MQTT_INFLIGHT_TIMEOUT_MS) {
      s_inflight_msg = -1;
      s_failed++;
    }

    /* ② 有在飞的就不发新的：保证顺序（与 errlog 的"最旧优先"一致），
          并使 outbox 深度恒 ≤ 1。 */
    if (s_connected && s_inflight_msg < 0) {
      if (!s_announced) {
        const size_t n = build_status_json();
        if (n > 0) {
          (void)publish_and_track(s_topic_status, n, true, 0u, now_ms);
        }
      } else if (errlog_peek(&s_rec)) {
        const size_t n = build_errlog_json(&s_rec);
        if (n > 0) {
          (void)publish_and_track(s_topic_errlog, n, false, s_rec.pos, now_ms);
        }
        /* n == 0：正文放不进 JSON 缓冲（理论上不会，正文上限 320）。
           不 ack ⇒ 下一拍重试；若持续失败，`failed` 计数会暴露。 */
      }
    }

#if APP_ERRLOG_BURST_DRILL
    /* 批量注入：前 DRILL_TICKS 拍每拍写入 DRILL_PER_TICK 条 E 级记录，达到
       拍数即**停止**，让后面的拍专门观察排空（`待上报` 归零、`已上报` 继续
       增长）—— 「积累」与「排空」必须在时间上分开，否则无法从计数趋势区分
       "排不动"与"还在进"。正文刻意带 `DRILL` 标记：① 事后对账时可剔除；
       ② 串口侧可用 soak_check 的 `--exclude-mark DRILL` 把它从 E/W 判据里
       排除，使"真实 E/W"仍可独立判读。 */
    if (s_drill_tick < DRILL_TICKS) {
      if ((s_drill_tick % 60u) == 0u) {
        ESP_LOGW(TAG, "[注入自检] 第 %u/%u 拍（每拍 %u 条；上报能力 1 条/拍）",
                 (unsigned)s_drill_tick, (unsigned)DRILL_TICKS,
                 (unsigned)DRILL_PER_TICK);
      }
      for (uint32_t i = 0; i < DRILL_PER_TICK; ++i) {
        (void)errlog_add('E', "DRILL", "注入自检 t=%u/%u i=%u（刻意注入，非故障）",
                         (unsigned)s_drill_tick, (unsigned)DRILL_TICKS, (unsigned)i);
      }
      s_drill_tick++;
    }
#endif

    vTaskDelay(pdMS_TO_TICKS(MQTT_TICK_MS));
  }
}

/* ══════════════════════════════════════════════════════════════════════════
   公开 API
   ══════════════════════════════════════════════════════════════════════════ */

esp_err_t mqtt_report_init(void) {
  if (s_inited) {
    return ESP_OK;
  }

  const esp_mqtt_client_config_t cfg = {
      /* 字面 IP + 端口（见 mqtt_secret.h）：省一次 DNS 往返，也去掉
         引导路径上的一个失败分支。 */
      .broker.address.uri = MQTT_BROKER_URI,
      .credentials.username = MQTT_USERNAME,
      .credentials.client_id = MQTT_CLIENT_ID,
      .credentials.authentication.password = MQTT_PASSWORD,
      .session.keepalive = MQTT_KEEPALIVE_S,
      /* 🔴 三道上限，理由见头文件"阻塞预算"一节。 */
      .network.timeout_ms = MQTT_NET_TIMEOUT_MS,
      .network.reconnect_timeout_ms = MQTT_RECONNECT_MS,
      .outbox.limit = MQTT_OUTBOX_LIMIT,
      .task.priority = MQTT_CLIENT_TASK_PRIO,
      /* 任务栈保持组件默认 6144（不指定 = 用 Kconfig 默认）：TLS 关闭时
         需求更小，但没必要为此冒栈风险省这 2 KB —— 内部堆实测余量充裕，
         而栈不足的表现是难以定位的随机崩溃。 */
  };

  s_client = esp_mqtt_client_init(&cfg);
  if (s_client == NULL) {
    ESP_LOGE(TAG, "esp_mqtt_client_init 失败 ⇒ 上报功能停用");
    errlog_add('E', TAG, "esp_mqtt_client_init 失败（上报停用）");
    return ESP_FAIL;
  }

  const esp_err_t ev_ret = esp_mqtt_client_register_event(
      s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
  if (ev_ret != ESP_OK) {
    ESP_LOGE(TAG, "注册 MQTT 事件失败：%s ⇒ 上报功能停用",
             esp_err_to_name(ev_ret));
    errlog_add('E', TAG, "注册 MQTT 事件失败: %s", esp_err_to_name(ev_ret));
    return ESP_FAIL;
  }

  const BaseType_t task_ok = xTaskCreatePinnedToCore(
      mqtt_report_task, "mqtt_report", MQTT_REPORT_TASK_STACK, NULL,
      MQTT_REPORT_TASK_PRIO, &s_task, MQTT_REPORT_TASK_CORE);
  if (task_ok != pdPASS) {
    /* 栈不足 ⇒ xTaskCreate 返回失败。项目里同类失败曾因返回值被丢弃而
       "任务没起来只能靠翻日志发现"，这里必须显式报出来。 */
    ESP_LOGE(TAG, "创建上报任务失败（栈 %u B）⇒ 上报功能停用",
             (unsigned)MQTT_REPORT_TASK_STACK);
    errlog_add('E', TAG, "创建 MQTT 上报任务失败（栈 %u B）",
               (unsigned)MQTT_REPORT_TASK_STACK);
    return ESP_FAIL;
  }

  /* 把上报任务登记进 diag 的栈水位监控。
     为什么要登记：长跑判据之一是"栈水位全任务 > 512 B"，而本任务是本批
     新增、栈余量**从未实测**的一个（MQTT_REPORT_TASK_STACK=4096，publish
     链路里有组件内部的 snprintf/memcpy）。不登记则那条判据覆盖不到它 ——
     8 h 跑完仍然不知道这个栈够不够，长跑的诊断价值就缺一块。
     槽位充足：DIAG_MAX_TASKS=8，此前登记 4 个（wifi/sensor/usb/app_main）。

     🔴 覆盖边界（如实说明，不要让"全任务"这个说法超出它的实际范围）：
     esp-mqtt 自己创建的那个客户端任务（栈 6144，见上面 cfg 里
     `.task.priority` 附近）**没有公开的句柄 API** ⇒ 登记不了。
     它的栈水位只能靠组件自身日志，不在 diag 覆盖范围内。 */
  diag_task_register(s_task, "mqtt");

  s_inited = true;
  ESP_LOGI(TAG, "MQTT 上报模块就绪（等 WiFi 连上后自动启动）");
  return ESP_OK;
}

mqtt_report_stats_t mqtt_report_get_stats(void) {
  mqtt_report_stats_t st;
  st.inited = s_inited;
  st.started = s_started && !s_start_failed;
  st.connected = s_connected;
  st.published = s_published;
  st.failed = s_failed;
  st.pending_inflight = (s_inflight_msg >= 0) ? 1u : 0u;
  return st;
}

bool mqtt_report_connected(void) { return s_connected; }

#else /* APP_MQTT_REPORT == 0 */

/* ── 未编入 MQTT 时的空实现 ──────────────────────────────────────────────
   2026-11-26：broker 已下线，MQTT 上报通道改为**默认不编入**
   （CMake 开关 APP_MQTT_REPORT，默认 0）。代码留在树里作为学习材料，
   独立可运行的范例见 examples/mqtt_learn/。
   这里只提供与头文件完全一致的空实现，目的是让 main.c / diag.c 的调用点
   一行都不用改（与 lora_probe.c 的 OFF 空 stub 是同一手法）。 */

#include "mqtt_report.h"

#include "esp_log.h"

esp_err_t mqtt_report_init(void) {
    ESP_LOGI("MQTT", "MQTT 上报未编入（APP_MQTT_REPORT=0，无 broker）；"
                     "范例见 examples/mqtt_learn/");
    return ESP_FAIL;
}

mqtt_report_stats_t mqtt_report_get_stats(void) {
    const mqtt_report_stats_t st = {0};
    return st;
}

bool mqtt_report_connected(void) { return false; }

#endif /* APP_MQTT_REPORT */

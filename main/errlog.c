/**
 * @file errlog.c
 * @brief 长跑错误档案的实现。设计动机 / 红线 / 两个游标见 errlog.h 顶部。
 *
 * ── 记录格式（沿用 ringlog 的自描述布局，只换 MAGIC 以区分两个环）──────
 *
 *   ┌────────┬──────────────┬──────────────────────┬──────────────┐
 *   │ 0xE7   │ uint32       │ uint32 (len 含 NUL)  │ uint8 level  │
 *   │ MAGIC  │ 设备毫秒      │                      │ 正文(NUL 尾) │
 *   └────────┴──────────────┴──────────────────────┴──────────────┘
 *   ↑ 1 B      ↑ 4 B          ↑ 4 B                  ↑ 1 B + len B
 *
 *   固定头 10 B + 正文。读取侧先校验 MAGIC、再校验 len 范围、再校验正文
 *   NUL 结尾 —— 三道校验都过才认。环轮回必然留下残段，这三道是
 *   「宁可少吐不可吐错」的保证（与 ringlog 同一套路，已验证有效）。
 *
 * ── 无阻塞保证 ────────────────────────────────────────────────────────
 *
 *   写入路径唯一的"等待"是 `xSemaphoreTake(s_lock, 0)` —— 零等待。
 *   串口写用有界超时（100 ms，与 usb_serial_jtag_task 既有回显一致）。
 *   ⇒ 结构上不可能成为 TWDT（5 s 全局超时）的误报源。
 *
 * ── 不用 esp_log 钩子的原因 ───────────────────────────────────────────
 *
 *   见 errlog.h 顶部「为什么不用 esp_log_set_vprintf() 钩子」一节 ——
 *   结论有官方源码证据（钩子拿不到 level、一条日志拆 3 次调用、
 *   且运行在 stdout 文件锁内），不是口味问题。
 */
#include "errlog.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "ERRLOG";

/* ── 记录布局常量 ── */
#define EL_REC_MAGIC 0xE7u
#define EL_REC_HEAD 10u /* 1(M) + 4(ts) + 4(len) + 1(lvl) */
#define EL_MIN_REC (EL_REC_HEAD + 1u)

/** @brief 单次 `errlog_pump()` 最多吐出的条数（防"错误风暴"长时间占用 USB 任务）。 */
#define EL_PUMP_MAX 32u

/* ── 编译期约束 ──
   与 ringlog 同：容量必须是 2 的幂，才能用 & (CAP-1) 代替取模。 */
_Static_assert((ERRLOG_CAPACITY & (ERRLOG_CAPACITY - 1u)) == 0u,
               "ERRLOG_CAPACITY 必须是 2 的幂，才能用掩码做回绕");
_Static_assert(ERRLOG_CAPACITY > (EL_MIN_REC * 8u),
               "环至少要能放下 8 条最小记录，否则不断自我覆盖");
_Static_assert(ERRLOG_LINE_MAX > EL_REC_HEAD,
               "单条上限必须大于记录头，否则永远写不进有效正文");

/** @brief 脱敏串的最大长度（SSID 上限 32 B，留余量）。 */
#define EL_REDACT_MAX 64u

/* ── 运行时状态 ──
   s_head 由写入方（持锁）更新；s_ack / s_dump_pos 由各自的消费方
   （上报任务 / USB 任务）单线程更新。32 位对齐读写在 Xtensa 上是原子的，
   因此它们之间不需要额外的临界区。 */
static uint8_t *s_buf = NULL;           /* PSRAM 环形区 */
static SemaphoreHandle_t s_lock = NULL; /* 写入互斥（零等待获取） */
static volatile uint32_t s_head = 0;    /* 写指针（绝对字节偏移，只增） */
static uint32_t s_ack = 0;              /* 上报方确认游标（绝对偏移，只增） */
static uint32_t s_dump_pos = 0;         /* 串口回吐游标（绝对偏移，只增） */
static volatile uint32_t s_written = 0; /* 累计成功写入条数 */
static volatile uint32_t s_dropped = 0; /* 累计丢弃条数 */
static volatile uint32_t s_redacted = 0;/* 累计脱敏命中次数 */
static volatile uint32_t s_overwritten = 0; /* 待上报记录被覆盖的事件次数 */
static volatile bool s_inited = false;
static esp_err_t s_init_result = ESP_ERR_INVALID_STATE;

/* 脱敏串。**约定：只在启动早期由 errlog_set_redact() 设置一次**，
   之后只读 ⇒ 读取侧（各业务任务）无需加锁即可安全 strstr。
   见 errlog.h 的说明。 */
static char s_redact[EL_REDACT_MAX] = {0};

/* ── 内部：按掩码取/写单字节 ── */
static inline void el_put(uint32_t pos, uint8_t v) {
  s_buf[pos & (ERRLOG_CAPACITY - 1u)] = v;
}
static inline uint8_t el_get(uint32_t pos) {
  return s_buf[pos & (ERRLOG_CAPACITY - 1u)];
}

/* ── 内部：小端 uint32 读写（不依赖对齐，逐字节搬运）── */
static void el_put_u32(uint32_t pos, uint32_t v) {
  el_put(pos + 0u, (uint8_t)(v & 0xFFu));
  el_put(pos + 1u, (uint8_t)((v >> 8) & 0xFFu));
  el_put(pos + 2u, (uint8_t)((v >> 16) & 0xFFu));
  el_put(pos + 3u, (uint8_t)((v >> 24) & 0xFFu));
}
static uint32_t el_get_u32(uint32_t pos) {
  return (uint32_t)el_get(pos + 0u) | ((uint32_t)el_get(pos + 1u) << 8) |
         ((uint32_t)el_get(pos + 2u) << 16) |
         ((uint32_t)el_get(pos + 3u) << 24);
}

/**
 * @brief 就地脱敏：把正文里出现的脱敏串**等长**替换为 `*`。
 *
 * 等长替换的三个好处：不改正文长度（无需再算 len）、不需要额外缓冲、
 * 不会因替换而破坏"NUL 结尾"这一校验前提。
 *
 * 🔴 本函数修改的是**栈上的** body 缓冲，不是环内数据 —— 脱敏必须在
 *    入环之前完成，绝不能"先入环再打码"（那样码没打上、原文已落盘）。
 */
static void el_redact(char *s) {
  if (s_redact[0] == '\0') {
    return;
  }
  const size_t nl = strlen(s_redact);
  char *p = s;
  while ((p = strstr(p, s_redact)) != NULL) {
    memset(p, '*', nl);
    s_redacted++;
    p += nl; /* 跳过已打码段，避免重叠匹配时死循环 */
  }
}

/**
 * @brief 解析 `pos` 处的记录头并校验合法性。
 *
 * @param pos    候选位置（绝对偏移）
 * @param limit  可用上界（通常是写指针 head）
 * @param out_ts 输出：设备毫秒
 * @param out_len 输出：正文长度（含 NUL）
 * @param out_lvl 输出：级别字符
 * @return true 该处是一条完整合法记录
 *
 * 三道校验：MAGIC 匹配 → len 在 [1, ERRLOG_LINE_MAX] 且整条不越界 →
 * 正文末字节为 NUL。任一不过即判为"轮回残段"。
 */
static bool el_parse(uint32_t pos, uint32_t limit, uint32_t *out_ts,
                     uint32_t *out_len, uint8_t *out_lvl) {
  if (pos + EL_MIN_REC > limit) {
    return false;
  }
  if (el_get(pos) != EL_REC_MAGIC) {
    return false;
  }
  const uint32_t len = el_get_u32(pos + 5u);
  if (len == 0u || len > ERRLOG_LINE_MAX || (pos + EL_REC_HEAD + len) > limit) {
    return false;
  }
  if (el_get(pos + EL_REC_HEAD + len - 1u) != 0u) {
    return false; /* 正文必须 NUL 结尾（写入时保证，这里是防残段） */
  }
  if (out_ts != NULL) {
    *out_ts = el_get_u32(pos + 1u);
  }
  if (out_len != NULL) {
    *out_len = len;
  }
  if (out_lvl != NULL) {
    *out_lvl = el_get(pos + 9u);
  }
  return true;
}

/**
 * @brief 把游标从 `from` 校正到"仍然可读的窗口起点"之上。
 *
 * 环轮回后 `[from, win_start)` 那段已被新数据覆盖，游标落在那里的后果是
 * 强行追赶会吐出**残段**。处理方式是拉到窗口起点，并把这次丢失**记账**
 * （`s_overwritten` 自增）—— 数据缺失必须留下痕迹，不能静默。
 *
 * @return 校正后的游标
 */
static uint32_t el_window_start(uint32_t head) {
  return (head > ERRLOG_CAPACITY) ? (head - ERRLOG_CAPACITY) : 0u;
}

static uint32_t el_clamp_cursor(uint32_t from, uint32_t head) {
  const uint32_t win_start = el_window_start(head);
  if (from < win_start) {
    s_overwritten++;
    return win_start;
  }
  return from;
}

esp_err_t errlog_init(void) {
  if (s_inited) {
    return ESP_OK;
  }
  if (s_init_result != ESP_ERR_INVALID_STATE) {
    return s_init_result; /* 已经失败过：幂等，不重试 */
  }

  /* 钉在 PSRAM：16 KB 若放内部堆会直接挤掉最大可分配块（实测 31 KB），
     而那一块正是 LVGL 大块分配要用的 —— 这是绝不允许的。 */
  s_buf = (uint8_t *)heap_caps_malloc(ERRLOG_CAPACITY, ERRLOG_CAPS);
  if (s_buf == NULL) {
    s_init_result = ESP_ERR_NO_MEM;
    ESP_LOGW(TAG, "PSRAM 分配 %u B 失败，错误档案停用（不影响其它功能）",
             (unsigned)ERRLOG_CAPACITY);
    return s_init_result;
  }
  memset(s_buf, 0, ERRLOG_CAPACITY);

  /* 互斥量用静态存储：不在堆上再切一块，也不引入"创建失败"分支。 */
  static StaticSemaphore_t s_lock_storage;
  s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
  if (s_lock == NULL) {
    heap_caps_free(s_buf);
    s_buf = NULL;
    s_init_result = ESP_ERR_NO_MEM;
    ESP_LOGW(TAG, "互斥量创建失败，错误档案停用");
    return s_init_result;
  }

  s_head = 0;
  s_ack = 0;
  s_dump_pos = 0;
  s_inited = true;
  s_init_result = ESP_OK;

  ESP_LOGI(TAG, "────────── 错误档案就绪 ──────────");
  ESP_LOGI(TAG, "容量 %u B @PSRAM（约 %u 条错误 / 平均 150 B 每条）",
           (unsigned)ERRLOG_CAPACITY, (unsigned)(ERRLOG_CAPACITY / 150u));
  ESP_LOGI(TAG, "只收 E/W 级；写入零阻塞（锁 0 超时，拿不到即丢弃）");
  ESP_LOGI(TAG, "两游标独立：串口 dump=%u / 上报 ack=%u（看过 ≠ 已上报）",
           (unsigned)s_dump_pos, (unsigned)s_ack);
  ESP_LOGI(TAG, "──────────────────────────────────");

#if APP_ERRLOG_SELFTEST
  /* 自检：走一遍完整的写入路径（组记录 → 脱敏 → 入环 → 由 errlog_pump
     回吐到串口）。正常启动路径上一条错误都不会发生，所以只有这条注入
     能证明"写入路径确实是通的"。见 errlog.h 里开关的说明。 */
  errlog_add('E', TAG, "【自检】errlog 写入路径正常（此条为刻意注入，非故障）");
#endif

  return ESP_OK;
}

void errlog_set_redact(const char *needle) {
  if (needle == NULL || needle[0] == '\0') {
    s_redact[0] = '\0';
    return;
  }
  const size_t n = strlen(needle);
  if (n >= sizeof(s_redact)) {
    /* 超长直接拒绝并告警：宁可脱敏不全，也不能截断出一个"看起来像
       另一个串"的错误模式（截断后可能命中无关文本，把正常内容打码）。 */
    ESP_LOGW(TAG, "脱敏串过长(%u B ≥ %u B)，本次忽略，脱敏未启用",
             (unsigned)n, (unsigned)sizeof(s_redact));
    s_redact[0] = '\0';
    return;
  }
  memcpy(s_redact, needle, n);
  s_redact[n] = '\0';
  /* 只报长度，**不回显内容** —— 脱敏串本身就是要防泄漏的东西。 */
  ESP_LOGI(TAG, "脱敏已启用（%u B，内容不回显）", (unsigned)n);
}

esp_err_t errlog_add(char level, const char *tag, const char *fmt, ...) {
  /* 「只存错误」这条需求的落地点：其它级别直接拒绝，不写环。 */
  if (level != 'E' && level != 'W') {
    return ESP_ERR_INVALID_ARG;
  }
  if (!s_inited) {
    return ESP_ERR_INVALID_STATE;
  }

  /* 零等待拿锁：拿不到就丢弃。**这是本模块不成为 TWDT 误报源的关键。** */
  if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
    s_dropped++;
    return ESP_ERR_TIMEOUT;
  }

  /* 组正文："<tag>: <格式化结果>"，与串口日志的视觉形态一致
     （回吐时不用再拼一次，也便于直接 grep 比对）。 */
  char body[ERRLOG_LINE_MAX];
  int head_len = snprintf(body, sizeof(body), "%s: ", (tag != NULL) ? tag : "?");
  if (head_len < 0) {
    xSemaphoreGive(s_lock);
    s_dropped++;
    return ESP_ERR_INVALID_SIZE;
  }
  if ((size_t)head_len >= sizeof(body)) {
    head_len = (int)sizeof(body) - 1;
  }

  va_list ap;
  va_start(ap, fmt);
  vsnprintf(body + head_len, sizeof(body) - (size_t)head_len, fmt, ap);
  va_end(ap);

  /* 🔴 脱敏必须在入环之前：先落盘再打码是防不住泄漏的。 */
  el_redact(body);

  const uint32_t body_len = (uint32_t)strlen(body);
  const uint32_t len = body_len + 1u; /* 含结尾 NUL */
  const uint32_t rec_len = EL_REC_HEAD + len;

  /* 单条比整个环还大：配置层面的错误，明确报出来而不是静默截成 0。 */
  if (rec_len > ERRLOG_CAPACITY) {
    xSemaphoreGive(s_lock);
    s_dropped++;
    return ESP_ERR_INVALID_SIZE;
  }

  /* 整条记录一次写完再前移 head（单写方持锁 ⇒ 读取方永远看不到半条）。 */
  const uint32_t start = s_head;
  el_put(start + 0u, EL_REC_MAGIC);
  el_put_u32(start + 1u, (uint32_t)(esp_timer_get_time() / 1000));
  el_put_u32(start + 5u, len);
  el_put(start + 9u, (uint8_t)level);
  for (uint32_t i = 0; i < len; i++) {
    el_put(start + EL_REC_HEAD + i, (uint8_t)body[i]);
  }
  s_head = start + rec_len;
  s_written++;

  xSemaphoreGive(s_lock);
  return ESP_OK;
}

bool errlog_peek(errlog_rec_t *out) {
  if (!s_inited || out == NULL) {
    return false;
  }

  const uint32_t head = s_head;
  uint32_t pos = el_clamp_cursor(s_ack, head);
  s_ack = pos; /* 校正结果落回（丢失已记账） */

  while (pos + EL_MIN_REC <= head) {
    uint32_t ts_ms = 0;
    uint32_t len = 0;
    uint8_t lvl = 0;
    if (!el_parse(pos, head, &ts_ms, &len, &lvl)) {
      pos++; /* 残段：逐字节前扫（容忍头部中间出现假 MAGIC，概率极低） */
      continue;
    }
    /* 🔴 `pos` 的语义是**记录末尾**（起始 + 记录头 + 正文长度），**不是**起始位置。
       这不是风格选择，是 2026-09-24 实测踩出来的硬约束：

         · ack 的语义是**累计确认**（"此位置之前的记录都已投递成功"），而
           `errlog_ack()` 的实现是 `s_ack = pos`。若传起始位置，游标就停在
           这条记录的开头 ⇒ 下一轮 `peek` **再取到同一条** ⇒ 无限重发。
         · 更糟的是第一条记录：起始位置恰为 0，与 `s_ack` 的初值相同，会被
           "只前进"判据（`pos > s_ack`）**整条拒绝** ⇒ 游标永不推进，
           **后续所有记录全部堵死**。

       实测现象（首版 mqtt 上报，订阅端计数）：同一条 `ts=359` 被连发 60+ 次，
       而 `ts=3106` 那条始终上不去；设备侧 `errlog: 待上报=2` 恒定不降。
       改成末尾后：ack 一笔推进整条记录长度（首条 = 0 + 10 + 85 = 95），
       与写指针 `head=95` 逐字节吻合。 */
    out->pos = pos + EL_REC_HEAD + len;
    out->ts_ms = ts_ms;
    out->level = (char)lvl;
    for (uint32_t i = 0; i < len; i++) {
      out->text[i] = (char)el_get(pos + EL_REC_HEAD + i);
    }
    return true;
  }

  /* 扫到 head 都没找到：把游标推进到 head，下次零开销。 */
  s_ack = head;
  return false;
}

void errlog_ack(uint32_t pos) {
  if (!s_inited) {
    return;
  }

  /* 处理"游标已被轮回覆盖"：ack 一个小于窗口起点的位置等价于承认
     "这批旧记录永远不会被上报了"，必须记账而不是静默吞掉。 */
  const uint32_t head = s_head;
  if (pos < head) {
    if (pos < el_window_start(head)) {
      s_overwritten++;
    }
  }

  /* **只前进**：拒绝后退（防误用把游标拽回去导致重复上报风暴），
     也拒绝越过写指针（防把还没写的位置标成已确认）。
     ⚠️ 因此调用方必须传 `errlog_peek()` 给出的**记录末尾**位置（`pos` 字段），
     传起始位置会让游标停在原地 ⇒ 无限重发同一条（实测踩过，见 peek 内注释）。 */
  if (pos > s_ack && pos <= head) {
    s_ack = pos;
  }
}

/** @brief 把 [from, to) 内的完整记录吐到串口，游标推到"最后一条吐出记录的末尾"。
 *
 *  游标只推进到**最后一条成功吐出的记录末尾**（而非无条件推到 to）：
 *  这样本轮若因 `EL_PUMP_MAX` 限速中断，下一轮会从断点继续，**不漏不重**。
 *  （此语义与 ringlog 的 `rl_emit_range()` 相同，那边已实测验证过。）
 */
static uint32_t el_dump_range(uint32_t from, uint32_t to, uint32_t *next_out) {
  uint32_t pos = from;
  uint32_t emitted = 0;
  uint32_t last_end = from;

  while (pos + EL_MIN_REC <= to) {
    if (emitted >= EL_PUMP_MAX) {
      break;
    }
    uint32_t ts_ms = 0;
    uint32_t len = 0;
    uint8_t lvl = 0;
    if (!el_parse(pos, to, &ts_ms, &len, &lvl)) {
      pos++;
      continue;
    }

    /* 🔴 正文**必须逐字节搬到环外缓冲**再写，不能把环内指针交给 `%s`：
       `el_get()` 是按掩码取址的，环回绕时一条正文会被"接缝"劈成两段，
       直接把 `s_buf` 的指针当 C 字符串用会从环尾**越界读**，并把不相干的
       内容当作正文吐出去。此处沿用 ringlog `rl_emit_range()` 已验证的写法。 */
    char out[64];
    const int n = snprintf(out, sizeof(out), "=== [errlog] t=%ums %c ",
                           (unsigned)ts_ms, (char)lvl);
    if (n > 0) {
      /* 有界超时（100 ms）；没插 USB 时该调用直接丢弃并立即返回，开销极低。 */
      usb_serial_jtag_write_bytes(out, (size_t)n, pdMS_TO_TICKS(100));
    }
    static char body_out[ERRLOG_LINE_MAX + 2];
    uint32_t i = 0;
    for (; i < len; i++) {
      body_out[i] = (char)el_get(pos + EL_REC_HEAD + i);
    }
    body_out[i] = '\n';
    usb_serial_jtag_write_bytes(body_out, (size_t)(i + 1u), pdMS_TO_TICKS(100));

    pos += EL_REC_HEAD + len;
    last_end = pos;
    emitted++;
  }

  if (next_out != NULL) {
    *next_out = last_end;
  }
  return emitted;
}

void errlog_pump(void) {
  if (!s_inited) {
    return;
  }

  const uint32_t head = s_head;
  uint32_t from = el_clamp_cursor(s_dump_pos, head);
  s_dump_pos = from;

  if (from >= head) {
    return; /* 已追平：稳态零开销，不碰串口 */
  }

  uint32_t next_pos = from;
  el_dump_range(from, head, &next_pos);
  s_dump_pos = next_pos;
}

/** @brief 统计 [from, to) 内**完整合法**的记录条数（只读，不改状态）。 */
static uint32_t el_count(uint32_t from, uint32_t to) {
  uint32_t pos = from;
  uint32_t cnt = 0;
  while (pos + EL_MIN_REC <= to) {
    uint32_t ts_ms = 0;
    uint32_t len = 0;
    uint8_t lvl = 0;
    if (!el_parse(pos, to, &ts_ms, &len, &lvl)) {
      pos++;
      continue;
    }
    pos += EL_REC_HEAD + len;
    cnt++;
  }
  return cnt;
}

errlog_stats_t errlog_get_stats(void) {
  errlog_stats_t st = {0};
  st.capacity = ERRLOG_CAPACITY;
  st.head = s_head;
  st.ack = s_ack;
  st.dump_pos = s_dump_pos;
  st.written = s_written;
  st.dropped = s_dropped;
  st.redacted = s_redacted;
  st.overwritten = s_overwritten;
  st.inited = s_inited;

  /* pending：待上报条数。只读扫描（错误稀疏，头尾相等时循环立即退出）。
     判据是"相对待上报游标 s_ack"，不是相对 dump 游标 —— 插线看过一遍
     不减少待上报数量，这正是两个游标分离的目的。 */
  if (s_inited) {
    const uint32_t head = s_head;
    const uint32_t win_start = el_window_start(head);
    const uint32_t from = (s_ack < win_start) ? win_start : s_ack;
    st.pending = el_count(from, head);
  }
  return st;
}

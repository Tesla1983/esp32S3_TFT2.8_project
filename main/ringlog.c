/**
 * @file ringlog.c
 * @brief 阶段 0.5「日志环形缓冲」的实现。设计动机/红线/存活证明见 ringlog.h。
 *
 * ── 记录格式（自描述，便于回吐时区分方向）────────────────────────────────
 *
 *   ┌────────┬──────────┬──────────────────────────┬──────────────────┐
 *   │ 0x5A   │ uint32   │ uint32 (len 含结尾 NUL)  │ uint8 level      │
 *   │ MAGIC  │ 设备时间 │                          │ 正文（NUL 结尾） │
 *   └────────┴──────────┴──────────────────────────┴──────────────────┘
 *   ↑ 1 B      ↑ 4 B      ↑ 4 B                      ↑ 1 B + len B
 *
 *   固定头 10 B + 正文。头部冗余存放 MAGIC 与 len 是为了回吐时能就地校验：
 *   解析到 MAGIC 不匹配即说明该处是**被覆盖后留下的残段**（环形区轮回的
 *   必然现象），此时停止本次回吐，不吐垃圾。
 *
 * ── 与既有日志通道的关系 ────────────────────────────────────────────────
 *
 *   本模块**不接管** esp_log_set_vprintf()，串口通道保持逐字节不变
 *   （理由见 ringlog.h 的"关键技术选择"一节）。因此，
 *   `ringlog_write*` 是**显式调用**的第二通道：
 *   调用方负责形成正文，本模块只负责"无阻塞地存 + 有条件地吐"。
 *
 * ── 无阻塞保证 ──────────────────────────────────────────────────────────
 *
 *   写入路径唯一的"等待"是 `xSemaphoreTake(s_lock, 0)` —— 零等待。
 *   串口写用有界超时（100 ms，与 usb_serial_jtag_task 既有回显一致）。
 *   ⇒ 结构上不可能成为 TWDT（5 s 全局超时）的误报源。
 */
#include "ringlog.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/usb_serial_jtag.h"
#include "sdkconfig.h"

#if CONFIG_SPIRAM
#include "esp_heap_caps.h"
#endif

static const char *TAG = "RINGLOG";

/* ── 记录布局常量 ── */
#define RL_REC_MAGIC 0x5Au
#define RL_REC_HEAD 10u /* 1(M) + 4(t) + 4(len) + 1(lvl) */
#define RL_MIN_REC (RL_REC_HEAD + 1u)

/* ── 编译期约束 ──
   容量必须是 2 的幂，才能用 & (CAP - 1) 代替取模（回绕时尤其重要：
   取模指令在紧循环里更贵，且这里要在多任务并发下调，越简单越安全）。 */
_Static_assert((RINGLOG_CAPACITY & (RINGLOG_CAPACITY - 1u)) == 0u,
               "RINGLOG_CAPACITY 必须是 2 的幂，才能用掩码做回绕");
_Static_assert(RINGLOG_CAPACITY > (RL_MIN_REC * 8u),
               "环形区至少要能放下 8 条最小记录，否则不断自我覆盖");
_Static_assert(RINGLOG_LINE_MAX > RL_REC_HEAD,
               "单条上限必须大于记录头，否则永远写不进有效正文");

/* ── 运行时状态 ──
   s_head 与 s_written 由写入方（持锁）更新；读取方（pump/get_stats）读它们
   用于判断"有没有新内容"以及从哪个位置开始回吐。32 位对齐读写在 Xtensa 上
   是原子的，因此不需要为它们单独加临界区。 */
static uint8_t *s_buf = NULL;              /* PSRAM 环形区 */
static SemaphoreHandle_t s_lock = NULL;    /* 写入互斥（零等待获取） */
static volatile uint32_t s_head = 0;       /* 写指针（字节偏移） */
static volatile uint32_t s_written = 0;    /* 累计写入条数 */
static volatile uint32_t s_dropped = 0;    /* 累计丢弃条数 */
static volatile uint32_t s_dumped = 0;     /* 累计已回吐记录条数 */
static volatile uint32_t s_total_bytes = 0;/* 累计正文字节数 */
static volatile bool s_inited = false;
static volatile bool s_stopped = false;    /* 折返检查失败 ⇒ 停机 */
static volatile int64_t s_last_pump_us = 0;/* 上次折返时刻（存活证明） */
static uint32_t s_read_pos = 0;            /* 回吐游标（绝对偏移，只增） */
static esp_err_t s_init_result = ESP_ERR_INVALID_STATE;

/* ── 内部：写 1 字节（调用方持锁或单写方）── */
static inline void rl_put(uint32_t pos, uint8_t v) { s_buf[pos & (RINGLOG_CAPACITY - 1u)] = v; }

/* ── 内部：取 1 字节 ── */
static inline uint8_t rl_get(uint32_t pos) { return s_buf[pos & (RINGLOG_CAPACITY - 1u)]; }

/* ── 内部：小端写/读 uint32（不依赖对齐，逐字节搬运）── */
static void rl_put_u32(uint32_t pos, uint32_t v) {
  rl_put(pos + 0u, (uint8_t)(v & 0xFFu));
  rl_put(pos + 1u, (uint8_t)((v >> 8) & 0xFFu));
  rl_put(pos + 2u, (uint8_t)((v >> 16) & 0xFFu));
  rl_put(pos + 3u, (uint8_t)((v >> 24) & 0xFFu));
}

static uint32_t rl_get_u32(uint32_t pos) {
  return (uint32_t)rl_get(pos + 0u) | ((uint32_t)rl_get(pos + 1u) << 8) |
         ((uint32_t)rl_get(pos + 2u) << 16) |
         ((uint32_t)rl_get(pos + 3u) << 24);
}

esp_err_t ringlog_init(void) {
  if (s_inited) {
    return ESP_OK;
  }
  if (s_init_result != ESP_ERR_INVALID_STATE) {
    return s_init_result; /* 已经失败过：幂等，不重试 */
  }

  /* 钉在 PSRAM：32 KB 若放内部堆会挤掉最大可分配块（实测仅 31 KB），
     直接影响 LVGL 的大块分配 —— 这是绝不允许的。 */
  s_buf = (uint8_t *)heap_caps_malloc(RINGLOG_CAPACITY, RINGLOG_CAPS);
  if (s_buf == NULL) {
    s_init_result = ESP_ERR_NO_MEM;
    ESP_LOGW(TAG, "PSRAM 分配 %u B 失败，日志环形缓冲停用（不影响其它功能）",
             (unsigned)RINGLOG_CAPACITY);
    return s_init_result;
  }
  memset(s_buf, 0, RINGLOG_CAPACITY);

  /* 互斥量用静态存储：避免在堆上再切一块，也不引入创建失败的分支。 */
  static StaticSemaphore_t s_lock_storage;
  s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
  if (s_lock == NULL) {
    heap_caps_free(s_buf);
    s_buf = NULL;
    s_init_result = ESP_ERR_NO_MEM;
    ESP_LOGW(TAG, "互斥量创建失败，日志环形缓冲停用");
    return s_init_result;
  }

  s_head = 0;
  s_last_pump_us = esp_timer_get_time();
  s_inited = true;
  s_init_result = ESP_OK;

  ESP_LOGI(TAG, "────────── 日志环形缓冲就绪 ──────────");
  ESP_LOGI(TAG, "容量 %u B @PSRAM，滚动窗口约 %u s（按 8h soak 实测 354 B/s 估算）",
           (unsigned)RINGLOG_CAPACITY,
           (unsigned)(RINGLOG_CAPACITY / 354u));
  ESP_LOGI(TAG, "写入路径零阻塞（锁用 0 超时，拿不到即丢弃）；"
                "回吐挂 USB 任务，无新增任务");
  ESP_LOGI(TAG, "存活证明=折返检查 %u ms；外部见证=TWDT 订阅(3 任务) + L3 心跳(3 源)",
           (unsigned)RINGLOG_STALL_MS);
  ESP_LOGI(TAG, "──────────────────────────────────────");
  return ESP_OK;
}

esp_err_t ringlog_write(char level, const char *tag, const char *line) {
  if (!s_inited) {
    return ESP_ERR_INVALID_STATE;
  }
  if (s_stopped) {
    s_dropped++;
    return ESP_ERR_INVALID_STATE;
  }

  /* 零等待拿锁：拿不到就丢弃。**这是本模块不成为 TWDT 误报源的关键。**
     绝不用 portMAX_DELAY —— 那正是阶段 2a 实测抓到的缺陷模式。 */
  if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
    s_dropped++;
    return ESP_ERR_TIMEOUT;
  }

  /* 组记录：正文 = "tag: line"（与串口日志的视觉形态保持一致，
     回吐时不用再拼一次，也便于直接 grep）。 */
  char body[RINGLOG_LINE_MAX];
  int body_len = snprintf(body, sizeof(body), "%s: %s",
                          (tag != NULL) ? tag : "?", (line != NULL) ? line : "");
  if (body_len < 0) {
    xSemaphoreGive(s_lock);
    s_dropped++;
    return ESP_ERR_INVALID_SIZE;
  }
  if ((size_t)body_len >= sizeof(body)) {
    /* 先去掉 snprintf 报的"本来需要多长"的水分：真实写入长度就是 size-1 */
    body_len = (int)sizeof(body) - 1;
  }
  const uint32_t len = (uint32_t)body_len + 1u; /* 含结尾 NUL */
  const uint32_t rec_len = RL_REC_HEAD + len;

  if (rec_len > RINGLOG_CAPACITY) {
    /* 单条记录比整个环还大：不可能写入。这是配置错误，明确报出来。 */
    xSemaphoreGive(s_lock);
    s_dropped++;
    return ESP_ERR_INVALID_SIZE;
  }

  /* 整条记录一次性写完再前移 head（单写方持锁 ⇒ 读取方永远看不到半条）。
     逐字节写看似慢，但 32 KB 环形区最多 32 K 次单字节写，
     在本模块的日志速率（~354 B/s）下完全可忽略。 */
  const uint32_t start = s_head;
  rl_put(start + 0u, RL_REC_MAGIC);
  rl_put_u32(start + 1u, (uint32_t)(esp_timer_get_time() / 1000)); /* 设备毫秒 */
  rl_put_u32(start + 5u, len);
  rl_put(start + 9u, (uint8_t)level);
  for (uint32_t i = 0; i < len; i++) {
    rl_put(start + RL_REC_HEAD + i, (uint8_t)body[i]);
  }

  s_head = start + rec_len;
  s_written++;
  s_total_bytes += (uint32_t)body_len;

  xSemaphoreGive(s_lock);
  return ESP_OK;
}

esp_err_t ringlog_writef(const char *tag, const char *fmt, ...) {
  if (!s_inited || s_stopped) {
    return ESP_ERR_INVALID_STATE;
  }
  char line[RINGLOG_LINE_MAX];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  return ringlog_write('I', tag, line);
}

/**
 * @brief 从环形区回吐 [from, to) 区间内的完整记录到串口。
 *
 * @param from   起始字节偏移（绝对，非取模后）
 * @param to     结束字节偏移（绝对）
 * @param budget 本次最多回吐的记录条数（限速用；0 = 不限）
 * @param next_out 输出参数：本次吐完后应更新的读游标
 *                 （= 最后一条记录结束处；无吐则回填 from）
 * @return 实际吐出的记录条数
 *
 * ⚠️ **游标推进语义（关键）**：只把 `next_out` 推进到**最后一条成功吐出的
 * 记录的末尾**，而不是无条件推到 `to`。这样做的理由是：若在扫描中途因
 * `budget` 用尽而停下，剩余未吐的记录下一次会发现 `s_read_pos < head`，
 * 从而**继续接着吐**，不会漏也不会重。
 * 反之若推到 `to`，中途停下的那批记录就**永远丢了**（下一轮从 head 开始）。
 */
static uint32_t rl_emit_range(uint32_t from, uint32_t to, uint32_t budget,
                              uint32_t *next_out) {
  uint32_t pos = from;
  uint32_t emitted = 0;
  uint32_t last_end = from; /* 已成功吐出的最后一条的末尾 */

  while (pos + RL_MIN_REC <= to) {
    if (budget != 0u && emitted >= budget) {
      break;
    }
    /* 解析记录头。MAGIC 不匹配 ⇒ 该位置是被覆盖后的残段，逐字节前扫
       （容忍头部中间出现假 MAGIC；概率极低且成本很低）。 */
    if (rl_get(pos) != RL_REC_MAGIC) {
      pos++;
      continue;
    }
    const uint32_t ts_ms = rl_get_u32(pos + 1u);
    const uint32_t len = rl_get_u32(pos + 5u);
    const uint8_t level = rl_get(pos + 9u);

    /* 合法性校验：len 必须在 [1, RINGLOG_LINE_MAX] 且整条不越界。
       —— 这一步是**防止把垃圾当记录吐出来**的关键，宁可少吐不可吐错。 */
    if (len == 0u || len > RINGLOG_LINE_MAX ||
        (pos + RL_REC_HEAD + len) > to) {
      pos++;
      continue;
    }

    /* 正文必须 NUL 结尾（写入时已保证；这里再验一次防残段） */
    if (rl_get(pos + RL_REC_HEAD + len - 1u) != 0u) {
      pos++;
      continue;
    }

    /* 回吐到串口。有界超时（100 ms，与 usb_serial_jtag_task 既有回显一致）；
       没插 USB 时该调用直接丢弃并立即返回，开销极低。 */
    char out[64];
    int n = snprintf(out, sizeof(out), "=== [ringlog] t=%ums %c ", (unsigned)ts_ms,
                     (char)level);
    if (n > 0) {
      usb_serial_jtag_write_bytes(out, (size_t)n, pdMS_TO_TICKS(100));
    }

    /* 正文：环形区要"跨接缝"读，逐字节搬到一个栈缓冲再一次性写，
       避免两次 write_bytes 之间被别的任务插入输出，破坏日志行完整性。 */
    static char body_out[RINGLOG_LINE_MAX + 2];
    uint32_t i = 0;
    for (; i < len; i++) {
      body_out[i] = (char)rl_get(pos + RL_REC_HEAD + i);
    }
    body_out[i] = '\n';
    usb_serial_jtag_write_bytes(body_out, (size_t)(i + 1u), pdMS_TO_TICKS(100));

    pos += RL_REC_HEAD + len;
    last_end = pos;
    emitted++;
  }

  if (next_out != NULL) {
    *next_out = last_end;
  }
  return emitted;
}

/**
 * @brief 计算本次应当回吐的字节区间 [from, to)。
 *
 * 语义：回吐游标 `s_read_pos` 是**绝对偏移且只增**，指向"下一条待吐记录"。
 * 因此区间起点就是游标本身（不是窗口起点 —— 那才是重复吐盘的根因）。
 *
 * 🔴 **两处实测抓到的真实缺陷，都在本函数里，必须理解：**
 *
 * **缺陷 1：起点不能用朴素的 `head - CAP`。**
 *   环形区刚启动、**尚未写满一圈**时 `head < CAP`。此时 `head - CAP` 在
 *   uint32 下回绕成**极大值**（head=13651 时得 4294948179）⇒ 比 `to` 还大
 *   ⇒ `while (pos + RL_MIN_REC <= to)` 首轮即假 ⇒ **一条都吐不出来且静默**。
 *   实测症状：USB 插着、`written` 涨到 190、`head` 到 13651，而 `dumped`
 *   恒为 0、串口里一条 `=== [ringlog]` 都没有。
 *   （`head` 是**单调递增的绝对偏移**，写入时 `s_head += rec_len` 从不取模，
 *     只有 `rl_get/rl_put` 索引时才 `& (CAP-1)`，故 head 一旦 > CAP 就永远 > CAP。）
 *
 * **缺陷 2：不能每轮都从窗口起点重吐。**
 *   第一版实现每轮都 `emit_window()` 吐**整个窗口**，于是同一批记录被反复
 *   吐出 —— 实测 180 s 产生 932 KB 串口输出（对比正常 85 KB），
 *   且日志里能看到同一批 `t=421ms` 记录重复出现十几次。
 *   ⇒ 改为**读游标**：只吐 `[s_read_pos, head)`，每条记录恰好一次。
 *
 * **游标被覆盖时的追赶**：若写入速度超过回吐速度，游标可能落在已被覆盖的
 *   区域（`s_read_pos < head - CAP`）。此时强行追赶会吐出残段。处理方式是
 *   **把游标直接拉到窗口起点**（丢弃已不可读的历史）并在串口打一条显式
 *   `[ringlog] 游标被覆盖，丢弃 N 字节` 标记 —— 数据缺失必须**留下痕迹**，
 *   而不是静默。
 *
 * @param out_from 输出：区间起点
 * @param out_to   输出：区间终点
 */
static void rl_compute_window(uint32_t *out_from, uint32_t *out_to) {
  const uint32_t head = s_head;

  /* 窗口起点：head > CAP 时取 head - CAP（一定 > 0，无回绕）；否则为 0。 */
  const uint32_t win_start =
      (head > RINGLOG_CAPACITY) ? (head - RINGLOG_CAPACITY) : 0u;

  uint32_t from = s_read_pos;

  if (from > head) {
    /* 理论不可达（游标只增且 <= head），留作防御：真出现说明状态损坏，
       重新同步到窗口起点而不是吐垃圾。 */
    ESP_LOGW(TAG, "读游标(%u) 超前于 head(%u)，已重新同步", (unsigned)from,
             (unsigned)head);
    from = win_start;
  } else if (from < win_start) {
    /* 游标被覆盖：中间那段已不可读。显式记录丢失量（不静默）。 */
    static uint32_t lost_reported = 0;
    const uint32_t lost = win_start - from;
    if (lost != lost_reported) { /* 只在丢失量变化时报，避免刷屏 */
      lost_reported = lost;
      ESP_LOGW(TAG, "[ringlog] 回吐游标被覆盖，丢弃 %u 字节历史（写入快于回吐）",
               (unsigned)lost);
    }
    from = win_start;
  }

  s_read_pos = from;
  *out_from = from;
  *out_to = head;
}

void ringlog_pump(void) {
  if (!s_inited || s_stopped) {
    return;
  }

  const int64_t now_us = esp_timer_get_time();

  /* ── 折返检查（存活证明）──
     写入者必须在 RINGLOG_STALL_MS 内回到本函数。超时 ⇒ 判定写入者走失，
     主动停机并告警。停机而不是"继续假装在工作"，是为了避免产生
     "沉默的假日志"——那种日志比没有日志更危险。 */
  const int64_t since_pump_ms = (now_us - s_last_pump_us) / 1000;
  if (s_last_pump_us != 0 && since_pump_ms > (int64_t)RINGLOG_STALL_MS) {
    s_stopped = true;
    ESP_LOGE(TAG,
             "【ringlog 停机】折返检查失败：距上次 pump 已 %" PRId64
             " ms（阈值 %u ms）⇒ 判定写入者已走失，本模块停止工作。"
             "已累计写入 %u 条 / 丢弃 %u 条。",
             since_pump_ms, (unsigned)RINGLOG_STALL_MS, (unsigned)s_written,
             (unsigned)s_dropped);
    return;
  }
  s_last_pump_us = now_us;

  /* ── 无条件检查"有没有新记录" ──
     判据是**读游标是否落后于写指针**，而不是"计数器有无增长"。
     这一点很重要：后者只能说明"有新内容产生过"，而本模块真正要回答的是
     "新内容**吐完了没有**"。用游标判断天然覆盖两种情况：
       · 没有新记录   ⇒ 游标 == head，直接返回（零开销，稳态下不占串口）
       · 上一轮被限速截断 ⇒ 游标 < head，本轮继续接着吐（**不漏不重**） */
  uint32_t from = 0;
  uint32_t to = 0;
  rl_compute_window(&from, &to);
  if (from >= to) {
    return; /* 已追平，无可吐 */
  }

  /* 每轮限速：一次性吐完 32 KB（约 92 s 历史）在 115200 bps 下要 ~3 s，
     会明显拖慢本任务（虽仍远小于 5 s TWDT 超时，但没必要）。
     取 RINGLOG_PUMP_BURST 条/轮，pump 每 ~10 ms 一次 ⇒ 理论吞吐数千条/s，
     足以在几百毫秒内追上稳态日志速率（实测 ~354 B/s ≈ 3 条/s）。 */
  uint32_t next_pos = from;
  const uint32_t burst =
      rl_emit_range(from, to, RINGLOG_PUMP_BURST, &next_pos);
  s_read_pos = next_pos; /* 只推进到"最后一条成功吐出的末尾" */
  s_dumped += burst;
}

void ringlog_dump(void) {
  if (!s_inited || s_stopped) {
    ESP_LOGW(TAG, "dump 请求被忽略（inited=%d stopped=%d）", (int)s_inited,
             (int)s_stopped);
    return;
  }
  uint32_t from = 0;
  uint32_t to = 0;
  rl_compute_window(&from, &to);
  uint32_t next_pos = from;
  const uint32_t emitted = rl_emit_range(from, to, 0u /* 不限速 */, &next_pos);
  s_read_pos = next_pos;
  s_dumped += emitted;
  ESP_LOGI(TAG, "已回吐 %u 条环形区记录", (unsigned)emitted);
}

ringlog_stats_t ringlog_get_stats(void) {
  ringlog_stats_t st = {0};
  st.capacity = RINGLOG_CAPACITY;
  st.head = s_head;
  st.read_pos = s_read_pos;
  st.written = s_written;
  st.dropped = s_dropped;
  st.dumped = s_dumped;
  st.total_bytes = s_total_bytes;
  st.inited = s_inited;
  st.stopped = s_stopped;
  return st;
}

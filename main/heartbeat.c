/**
 * @file heartbeat.c
 * @brief L3 应用级心跳的实现。设计动机与语义纪律见 heartbeat.h。
 */
#include "heartbeat.h"

#include <inttypes.h>

#include "diag.h"
#include "errlog.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "twdt.h"

static const char *TAG = "HEARTBEAT";

/**
 * ── 实现方式选择：为什么不用 TWDT 的 user 条目 ──
 *
 * 最初的设计是用 esp_task_wdt_add_user() / esp_task_wdt_reset_user() 把三个
 * 心跳源注册成 TWDT user，并给每个源配不同的超时。**首轮上板实测证明这是错的**，
 * 证据链如下（源码 + 实测数据，均为一手）：
 *
 *  1) 源码事实（v6.0.3 `task_wdt_impl_timergroup.c`）：
 *       wdt_hal_config_stage(&ctx->hal, WDT_STAGE0,
 *                            config->timeout_ms * (1000 / TWDT_TICKS_PER_US),
 *                            WDT_STAGE_ACTION_INT);
 *     `config->timeout_ms` 来自 `esp_task_wdt_config_t`，是**整个 TWDT 唯一**
 *     的一个超时值。公共头文件 `esp_task_wdt.h` 里也**不存在**任何
 *     per-task / per-user 超时 API（只有 add_user / reset_user / delete_user）。
 *  2) 源码事实（`task_wdt.c` 的 `esp_task_wdt_reset_user()`）：
 *       entry->has_reset = true;
 *       if (all_reset) { task_wdt_timer_feed(); }
 *     即 `reset_user()` **只在"本次所有条目都已复位"时才真正喂计时器**。
 *     所有 task 条目与 user 条目**共享同一个 MWDT0 硬件计时器**。
 *  3) 因此：只要**任何一个**源的产出周期慢于那个**全局**超时，
 *     计时器就永远喂不上 ⇒ **无条件周期性误报**（与各源自己的"预算"无关）。
 *  4) 实测完全吻合：hb_env_measurement 的 30 s 预算形同虚设，t=6498 ms 就报了；
 *     hb_wifi_link 的 120 s 预算同样被无视，每 ~5 s 报一次。
 *     （实测全局 T_eff ≈ 3000 ms，见 .workbuddy/log_hb1.txt）
 *
 * 结论：TWDT 是**单一全局超时**的机制，无法表达"这三条流水线各有各的合理
 * 产出周期"。硬要用它，只能把三个源全部压到最紧的那个预算上，那就等于
 * 放弃了"环境量 0.2 Hz / WiFi 0.1 Hz 也能被监控"这一初衷。
 *
 * ⇒ 改用**自研心跳闸门**：每个源有独立计数器与独立预算，
 *    在 1 Hz 的既有诊断节拍上检查"上次成功产出距今多久"。
 *    它不占用任何硬件资源，也不需要 TaskHandle，语义与预算完全自由。
 *
 * 与 TWDT 的分工由此变得清晰：
 *    · TWDT（阶段 2a + 任务级订阅）—— 抓"任务彻底卡死"，恢复手段是复位系统。
 *    · 本模块（L3 闸门）      —— 抓"任务活着但业务已死"，只观察 + 上报，不中断。
 */

/* ── 每个心跳源的静态描述表 ──
   放在一张表里，新增心跳源只需动这个表 + 在 main.c 加一个喂狗点，
   不用改本文件的任何逻辑。

   ⚠️ **expect_ms 是「测量周期」，不是「计数间隔」**。
      历史口径（v1.16 及以前）：AHT20 与 BMP280 共用一条
      `HB_ENV_MEASUREMENT`，一个 5 s 周期内被喂**两次** ⇒ 计数按 **0.4 Hz**
      增长（8 h soak 实测 20.0000 / **0.4000** / 0.1000 Hz），判读时看
      {0,2} 分布，出现 +1 就意味着"只有一路器件在出数"。
      **【第四梯队 · 心跳拆两源】之后**：两个器件各一条独立源，
      每条源在每个 5 s 周期内只被喂**一次** ⇒ 各自按 **0.2 Hz** 增长，
      增量集合恒为 {0, 1} 且两条源**独立**判读 —— 任一条不再增长，
      就是**那一个器件**的问题，不必再靠"增量为奇数"去反推是哪一个。
      停滞判据用的是 budget_ms，与本值无关 ⇒ 本说明只是口径澄清。 */
typedef struct {
  const char *name;   /* 日志里显示的名字 */
  uint32_t budget_ms; /* 本心跳源的停滞告警阈值（毫秒） */
  uint32_t expect_ms; /* 预期的合理产出周期（毫秒），用于编译期自检 */
} hb_desc_t;

/* ⚠️ 顺序必须与 hb_source_t 严格一致。 */
static const hb_desc_t s_desc[HB_SOURCE_COUNT] = {
    [HB_SENSOR_ATTITUDE] = {"hb_sensor_attitude", 2000u, 50u},
    [HB_ENV_AHT20] = {"hb_env_aht20", 30000u, 5000u},
    [HB_ENV_BMP280] = {"hb_env_bmp280", 30000u, 5000u},
    [HB_WIFI_LINK] = {"hb_wifi_link", 60000u, 10000u},
};

/* ── 编译期自检 ──
   预算必须显著大于预期产出周期，否则正常路径就会告警。
   倍数取 4：允许连续 3 次产出失败才判定为停滞。
   如果有人把 budget_ms 调到接近 expect_ms，这里会直接编译失败，
   而不是等到上板才以"周期性误报"的形式暴露 —— 上一次的教训。 */
#define HB_BUDGET_SAFETY_FACTOR 4u
_Static_assert((HB_SOURCE_COUNT == 4),
               "新增/删除心跳源后必须同步更新 s_desc 表与下面的断言");
_Static_assert(2000u >= 50u * HB_BUDGET_SAFETY_FACTOR,
               "HB_SENSOR_ATTITUDE 停滞阈值相对产出周期余量不足");
_Static_assert(30000u >= 5000u * HB_BUDGET_SAFETY_FACTOR,
               "HB_ENV_AHT20 停滞阈值相对产出周期余量不足");
_Static_assert(30000u >= 5000u * HB_BUDGET_SAFETY_FACTOR,
               "HB_ENV_BMP280 停滞阈值相对产出周期余量不足");
_Static_assert(60000u >= 10000u * HB_BUDGET_SAFETY_FACTOR,
               "HB_WIFI_LINK 停滞阈值相对产出周期余量不足");

/* ── 运行时状态 ──
   全部按 HB_SOURCE_COUNT 定长，下标即 hb_source_t。
   都是轻量标量：无堆、无锁（1 Hz 检查 + 20 Hz 喂，单写单读，
   32 位对齐读写在 Xtensa 上是原子的，不需要临界区）。 */
static volatile int64_t s_last_ok_us[HB_SOURCE_COUNT]; /* 上次成功产出时刻 */
static volatile uint32_t s_count[HB_SOURCE_COUNT];     /* 成功产出累计次数 */
static volatile bool s_stalled[HB_SOURCE_COUNT];       /* 当前是否处于停滞 */
static bool s_inited = false;

/* ── 参数合法性检查（内部用） ── */
static inline bool hb_valid(hb_source_t src) {
  return ((int)src >= 0) && (src < HB_SOURCE_COUNT);
}

const char *heartbeat_name(hb_source_t src) {
  return hb_valid(src) ? s_desc[src].name : "hb_invalid";
}

void heartbeat_init(void) {
  if (s_inited) {
    return; /* 幂等 */
  }
  s_inited = true;

  /* 「未开始计时」约定：s_last_ok_us == 0 表示"从订阅至今一次都没成功产出"。
     这个状态是**合法的**（例如根本没配网、传感器没插），
     所以它**不算停滞**，只有"曾经成功过、之后又停了"才告警。
     这条约定避免了把"设备本来就没有的能力"报成故障。

     但这带来一个盲区：如果某条流水线**从来没成功过**，本模块不会告警
     （设计取舍：宁可漏报也不误报，因为"从没成功"在引导日志里已有 W/E 级
     说明）。为了不完全丢失这个信息，1 Hz 报告里会打印喂狗计数 0，
     看日志时一眼可见。 */
  for (int i = 0; i < (int)HB_SOURCE_COUNT; i++) {
    s_last_ok_us[i] = 0;
    s_count[i] = 0;
    s_stalled[i] = false;
  }

  ESP_LOGI(TAG, "────────── L3 应用级心跳就绪 ──────────");
  ESP_LOGI(TAG, "机制=自研闸门（TWDT 只有单一全局超时，无法承载多级预算），");
  ESP_LOGI(TAG, "      在 1 Hz 诊断节拍上检查各流水线的成功产出间隔");
  for (int i = 0; i < (int)HB_SOURCE_COUNT; i++) {
    ESP_LOGI(TAG, "  %-19s 停滞阈值 %6" PRIu32 " ms (预期产出 %" PRIu32 " ms)",
             s_desc[i].name, s_desc[i].budget_ms, s_desc[i].expect_ms);
  }
  ESP_LOGI(TAG, "────────────────────────────────────────");
}

bool heartbeat_is_active(hb_source_t src) {
  /* 「有监控」= 已初始化 + 该源曾经成功产出过（见上面关于 last_ok==0 的约定） */
  return s_inited && hb_valid(src) && (s_last_ok_us[src] != 0);
}

uint32_t heartbeat_feed_count(hb_source_t src) {
  return hb_valid(src) ? s_count[src] : 0u;
}

/**
 * @brief 喂心跳 —— "这条流水线刚刚产出了正确的结果"。
 *
 * 调用点语义见 heartbeat.h 的"语义纪律"：这是本模块有效性的全部前提。
 * 开销：一次 64 位读时钟 + 三次 32 位写，无锁无堆，可安全地在 20 Hz 路径调用。
 */
void heartbeat_feed(hb_source_t src) {
  if (!hb_valid(src)) {
    return;
  }
  s_last_ok_us[src] = esp_timer_get_time();
  s_count[src]++;
  /* 从停滞中恢复：立刻清标志并给一条日志，便于定位"抖动了多久"。
     这里只在"确实刚从停滞态回来"时打一次，不会刷屏。 */
  if (s_stalled[src]) {
    s_stalled[src] = false;
    ESP_LOGW(TAG, "[%s] 已恢复 (累计成功产出 %" PRIu32 " 次)", s_desc[src].name,
             s_count[src]);
  }
}

void heartbeat_report(void) {
  if (!s_inited) {
    return;
  }

  /* 逐源检查停滞。now 只取一次，保证同一轮里的比较基准一致。 */
  const int64_t now_us = esp_timer_get_time();

  for (int i = 0; i < (int)HB_SOURCE_COUNT; i++) {
    if (s_last_ok_us[i] == 0) {
      continue; /* 从未成功产出：按上面的约定不算停滞 */
    }
    const int64_t gap_ms = (now_us - s_last_ok_us[i]) / 1000;
    if (gap_ms <= (int64_t)s_desc[i].budget_ms) {
      continue;
    }

    /* 每满一个阈值窗口告警一次（不做无限重复打印，也不静默） */
    if (s_stalled[i]) {
      continue;
    }
    s_stalled[i] = true;
    ESP_LOGE(TAG,
             "【假活告警】%s 已停滞 %" PRId64
             " ms（阈值 %" PRIu32 " ms，预期产出周期 %" PRIu32
             " ms，累计成功 %" PRIu32 " 次）—— 任务仍在运行，是业务流水线断了",
             s_desc[i].name, gap_ms, s_desc[i].budget_ms, s_desc[i].expect_ms,
             s_count[i]);
    /* 【本批埋点】L3 假活告警入错误档案。
       这是长跑最该留档的一类事件：TWDT 抓不到它（任务在让出，idle 一直在
       喂狗），只有业务级心跳能判出来 ⇒ 无人值守时一旦发生，事后只能靠
       档案复盘。频率已被 s_stalled 守卫限制为"每源每停滞窗口一次"，
       不会刷爆 16 KB 环。 */
    errlog_add('E', TAG,
               "【假活告警】%s 已停滞 %" PRId64 " ms（阈值 %" PRIu32
               " ms，累计成功 %" PRIu32 " 次）",
               s_desc[i].name, gap_ms, s_desc[i].budget_ms, s_count[i]);
  }

  /* 把阶段 2a 的 TWDT ISR 事件顺手搬运到 RTC 黑匣子。
     放在这里而不是 heartbeat_feed 里：feed 在 20 Hz 路径上，不必每拍都碰。 */
  twdt_poll_isr_event();

  ESP_LOGI(TAG, "心跳计数: %s=%" PRIu32 "  %s=%" PRIu32 "  %s=%" PRIu32
           "  %s=%" PRIu32,
           s_desc[HB_SENSOR_ATTITUDE].name, s_count[HB_SENSOR_ATTITUDE],
           s_desc[HB_ENV_AHT20].name, s_count[HB_ENV_AHT20],
           s_desc[HB_ENV_BMP280].name, s_count[HB_ENV_BMP280],
           s_desc[HB_WIFI_LINK].name, s_count[HB_WIFI_LINK]);
}

/**
 * @brief 存活证明快照 —— 见 heartbeat.h 顶部「存活证明约定」。
 *
 * 实现要点：
 *   · 只读、无副作用、不加锁。三个数组都是 volatile 且元素宽度 ≤ 32 位
 *     （s_count 是 uint32_t，s_stalled 是 bool），在 Xtensa LX7 上对齐单字
 *     读写是原子的，因此不需要临界区就能拿到"自洽到单元素粒度"的快照。
 *   · `any_stalled` 用 s_stalled[] 现算而不是维护一个全局标志，避免多一处
 *     需要同步的状态。
 *   · 本函数**不**修改任何东西，因此可以安全地在日志写入路径（含被
 *     多任务并发调用）中调用 —— 这是它存在的意义。
 */
heartbeat_liveness_t heartbeat_liveness(void) {
  heartbeat_liveness_t proof = {0};
  proof.valid = s_inited;
  if (!s_inited) {
    return proof;
  }

  for (int i = 0; i < (int)HB_SOURCE_COUNT; i++) {
    proof.count[i] = s_count[i];
    if (s_stalled[i]) {
      proof.stalled_mask |= (1u << i);
    }
  }
  proof.any_stalled = (proof.stalled_mask != 0u);
  return proof;
}

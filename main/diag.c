/**
 * @file diag.c
 * @brief 阶段 0「观测能力」实现 —— 任务栈水位 / 堆水位 / 重启原因 / RTC 黑匣子。
 *
 * 零侵入设计说明：
 *   1. 不创建任何任务、不申请任何互斥锁、不做任何阻塞调用。
 *   2. 所有采样都是只读查询（uxTaskGetStackHighWaterMark / heap_caps_get_*）。
 *   3. 唯一写入是 RTC_NOINIT 段的结构体，且不参与任何控制流判断。
 *   因此本模块可以在已稳定运行的固件上安全启用。
 */

#include "diag.h"
#include "sensor_app.h"
#include "imu_source.h"
#include "lora_shadow.h" /* M8-1.5：Blood LoRa 影子旁路统计（OFF 为空 stub） */
#include "lora_probe.h"  /* M8-1.5 S1B：C 干扰观测（pl/uart 指标） */
#if APP_LORA_SHADOW
#include "blood_bridge.h" /* M8-1.5 S1B：DIAG_LORA_SH 读 Executor 快照统计 */
#endif

#include <inttypes.h>
#include <stdint.h> /* UINT32_MAX / uint32_t（diag.h 已有，这里显式声明依赖） */
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "errlog.h"  /* 本批：错误档案健康度 */
#include "mqtt_report.h" /* 本批：错误档案上报通道 */
#include "ringlog.h" /* 阶段 0.5：周期性上报环形缓冲健康度 */

static const char *TAG = "DIAG";

/* ── 黑匣子魔数与版本 ──
   魔数取一个不易与随机内存碰撞的值；版本号用于将来字段变更时识别旧数据
   （版本不匹配则按"无效"处理并重新初始化，避免读到字段错位的垃圾）。 */
#define DIAG_BLACKBOX_MAGIC 0x44494147u /* "DIAG" */
/* 版本 2：新增 session_boot_count 字段（累计/会话两个语义拆分）。
   ⚠️ 递增版本号是**必须**的 —— 旧版本（v1）没有该字段，若按 v1 数据读取，
   session_boot_count 的位置会落在旧结构体的其它字段上（字段错位），
   读出的是垃圾值。版本不匹配时本模块按"无效历史"处理并重新初始化，
   这正是 version 字段存在的意义。 */
/* 版本 3：新增 heap_spiram_min_largest_block / heap_spiram_min_free_blocks
   两个字段（P0-3 的 PSRAM 碎片指标）。与 v2 同理，必须递增版本号 ——
   否则旧数据会被按新布局解析，字段错位后读到垃圾值。 */
#define DIAG_BLACKBOX_VERSION 3u

/* ── 黑匣子本体 ──
   RTC_NOINIT_ATTR：不参与启动时的 .bss/.data 初始化，跨软重启保留内容。
   注意它是**未初始化**的，首次冷启动内容是随机的，所以必须靠 magic 校验。 */
static RTC_NOINIT_ATTR diag_blackbox_t s_blackbox;

/* ── 运行时（非持久）状态 ──
   任务句柄与名字只在本次运行有效，不需要放 RTC 段。 */
typedef struct {
  TaskHandle_t handle;   /* NULL = 当前任务 */
  const char *name;      /* 静态字符串，不复制 */
  bool used;
} diag_task_slot_t;

static diag_task_slot_t s_tasks[DIAG_MAX_TASKS];
static int s_task_count = 0;

/* diag_periodic 的节流：记录上次打印的 tick，1 s 内重复调用直接返回。 */
static TickType_t s_last_periodic_tick = 0;
#define DIAG_PERIODIC_INTERVAL_MS 1000u

/* ── 【阶段 4.2】堆碎片主动告警：阈值与状态 ──
   判据推导与口径选择的完整理由见 diag.h 的说明块，这里只放"数"，
   并把它们钉在编译期自检上。 */
/** 健康基线（编译期常量）：本板实测 `largest_free_block` 的**恒定值**。
 *  用途有两个，都**不是**用来当判据基线（判据基线用运行期收敛值）：
 *    1) `DIAG_HEAP_FRAG_FLOOR` 的推导来源；
 *    2) **开机自检**：若本机实测基线明显低于它，说明内存相关配置或环境变了
 *       ⇒ 打一条 W 提示核对本常量。让这个数字**自审**，而不是悄悄过期。 */
#define DIAG_HEAP_LARGEST_HEALTHY 31744u
/** 硬兜底下限：largest 跌破此值 ⇒ **无条件**告警（不随基线漂移）。
 *  取 16 384 B = 健康基线的一半 —— 与相对判据的 25% 形成两级：
 *  下降 25% ⇒ 预警（碎片在累积）；下降 50% ⇒ 连续块已腰斩。 */
#define DIAG_HEAP_FRAG_FLOOR 16384u
/** 相对判据：`largest < BASE × (100 − 25)%` ⇒ 判为碎片。 */
#define DIAG_HEAP_FRAG_DROP_PCT 25u
/** 去抖：连续这么多拍（1 s/拍 ⇒ 3 s）都满足才确认。 */
#define DIAG_HEAP_FRAG_DEBOUNCE 3u
/** 预热：前这么多拍**只学基线、不判定**。
 *  为什么必须有（2026-09-25 演练实测踩到）：基线是"本机健康上限"，若第一拍
 *  就参与判定，一旦它是低值（演练注入 / 早期瞬态）就会被钉成基线，导致
 *     · 告警文案自相矛盾（实测打出「基线 8192 B，阈值 6144 B，硬下限 16384 B」）；
 *     · 相对判据被削弱到失效，只剩硬下限在兜；
 *     · 硬下限提前生效 ⇒ 变成"开机即报"的假警。
 *  预热期内只做"取最大值"，因此预热结束即得真基线（本板 = 31 744 B）。 */
#define DIAG_HEAP_FRAG_WARMUP_SAMPLES 5u
/* 编译期自检：硬兜底下限必须显著低于健康基线，否则健康机器一开机就误报。 */
_Static_assert(DIAG_HEAP_FRAG_FLOOR < DIAG_HEAP_LARGEST_HEALTHY,
               "堆碎片硬兜底下限必须低于健康基线，否则正常机器会持续误报");
_Static_assert((DIAG_HEAP_FRAG_DROP_PCT > 0u) && (DIAG_HEAP_FRAG_DROP_PCT < 100u),
               "堆碎片下降百分比必须落在 (0,100) 内");
_Static_assert(DIAG_HEAP_FRAG_WARMUP_SAMPLES >= DIAG_HEAP_FRAG_DEBOUNCE,
               "预热拍数应不小于去抖拍数，否则基线尚未收敛就开始判定");
#if APP_HEAP_FRAG_DRILL == 1
/* 演练时序自检：撤注时刻必须晚于"预热 + 去抖"的最短耗时（按 1 s/拍保守估计），
   否则演练会在判据生效前就撤注 ⇒ 什么都验不到。 */
_Static_assert(APP_HEAP_FRAG_DRILL_STOP_MS >=
                   (DIAG_HEAP_FRAG_WARMUP_SAMPLES + DIAG_HEAP_FRAG_DEBOUNCE + 2u) * 1000u,
               "演练撤注时刻太早：来不及走完预热 + 去抖 + 恢复三段");
#endif

static volatile uint32_t s_heap_largest_base = 0u; /* 本机基线，单调向上收敛 */
static volatile uint32_t s_heap_largest_now = 0u;  /* 最近一次观测值（判据看到的那个） */
static volatile uint32_t s_heap_frag_warmup = 0u;  /* 预热已完成的拍数 */
static volatile uint32_t s_heap_frag_streak = 0u;  /* 连续满足判据的拍数 */
static volatile bool s_heap_frag_active = false;   /* 是否处于告警态 */
static volatile uint32_t s_heap_frag_events = 0u;  /* 累计进入告警态次数 */
static bool s_heap_frag_boot_checked = false;      /* 开机自检是否已执行 */

/* ────────────────────────────── 内部工具 ────────────────────────────── */

/** 判断某个复位原因是否属于"真正的冷启动"（上电类）。
 *
 * 只有这类复位才应该把 session_boot_count 归零；其余（软件复位、panic、
 * 看门狗、USB 主机复位、JTAG 复位等）都视为"同一次上电会话内的重启"，
 * 继续累加。这样 session_boot_count 才能回答"烧录后第几次启动"。
 *
 * 注意 ESP_RST_UNKNOWN 不算冷启动：它多出现在 soft-reset 后 rst_reason
 * 寄存器读取异常的场景，归零会低估会话内启动次数，保守起见选择累加。
 *
 * ⚠️ 本函数是"**冷/热**"二分，与 `main.c` 的 `ws2812_crash_reset()`（"**是否软件
 * 故障**"二分）是**两个正交的分类**，不要合并：
 *   · 冷启动集 = {POWERON, EXT, BROWNOUT, PWR_GLITCH}（这里，用于会话计数归零）
 *   · 崩溃集   = {PANIC, INT_WDT, TASK_WDT, WDT}    （main.c，用于点亮崩溃红灯）
 * 二者**刻意不相交**：一次欠压既不是"软件故障"，也确实断过电 ⇒ 归冷启动而不报崩溃。 */
static bool diag_is_cold_boot(esp_reset_reason_t r) {
  switch (r) {
  case ESP_RST_POWERON:  /* 上电复位 */
  case ESP_RST_EXT:      /* EN 引脚复位（按 Reset 键） */
  case ESP_RST_BROWNOUT: /* 欠压 —— 电源已断过，等价冷启动 */
  case ESP_RST_PWR_GLITCH: /* 电源抖动 —— 同上 */
    return true;
  default:
    return false;
  }
}

/** 简单累加和校验（含 checksum 字段自身之外的全体字节）。
 *  目的不是防篡改，而是识别"结构体只写了一半就复位"的情况。 */
static uint32_t diag_checksum(const diag_blackbox_t *bb) {
  const uint8_t *p = (const uint8_t *)bb;
  const size_t n = sizeof(*bb) - sizeof(bb->checksum);
  uint32_t sum = 0;
  for (size_t i = 0; i < n; i++) {
    sum += p[i];
  }
  return sum;
}

/** 校验黑匣子是否可用（魔数 + 版本 + 校验和三者都对才算有效）。 */
static bool diag_blackbox_valid(const diag_blackbox_t *bb) {
  if (bb->magic != DIAG_BLACKBOX_MAGIC) {
    return false;
  }
  if (bb->version != DIAG_BLACKBOX_VERSION) {
    return false;
  }
  if (bb->checksum != diag_checksum(bb)) {
    return false;
  }
  return true;
}

/** 把重启原因转成可读字符串（覆盖 ESP-IDF 6.0 的全部枚举值）。
 *
 * 注意：不能用 `#if defined(ESP_RST_CPU_LOCKUP)` 做条件编译 ——
 * esp_reset_reason_t 的成员是 **enum 常量而非宏**，#if defined() 永远为假，
 * 会静默丢掉这个 case（不报错，所以很隐蔽）。这里直接列入，ESP-IDF 6.0 已具备。
 *
 * ⚠️ 本函数必须与 `esp_system.h` 的 `esp_reset_reason_t` 枚举**逐项对应**。
 * 曾漏掉 `ESP_RST_USB`(=11)，导致 USB 主机复位被显示成"未识别"，
 * 与真正的未知复位无法区分（2026-09-19 实测踩到）。
 * 枚举定义见 E:\esp\.espressif\v6.0.3\esp-idf\components\esp_system\include\esp_system.h
 * 顺序为：UNKNOWN, POWERON, EXT, SW, PANIC, INT_WDT, TASK_WDT, WDT, DEEPSLEEP,
 *         BROWNOUT, SDIO, USB, JTAG, EFUSE, PWR_GLITCH, CPU_LOCKUP（共 16 项）。 */
static const char *diag_reset_reason_str(esp_reset_reason_t r) {
  switch (r) {
  case ESP_RST_UNKNOWN:
    return "未知";
  case ESP_RST_POWERON:
    return "上电/EN复位";
  case ESP_RST_EXT:
    return "外部复位引脚";
  case ESP_RST_SW:
    return "软件复位(esp_restart)";
  case ESP_RST_PANIC:
    return "异常/Panic";
  case ESP_RST_INT_WDT:
    return "中断看门狗";
  case ESP_RST_TASK_WDT:
    return "任务看门狗";
  case ESP_RST_WDT:
    return "其它看门狗";
  case ESP_RST_DEEPSLEEP:
    return "深睡唤醒";
  case ESP_RST_BROWNOUT:
    return "欠压(Brownout)";
  case ESP_RST_SDIO:
    return "SDIO复位";
  case ESP_RST_USB:
    return "USB外设复位";
  case ESP_RST_JTAG:
    return "JTAG复位";
  case ESP_RST_EFUSE:
    return "eFuse错误";
  case ESP_RST_PWR_GLITCH:
    return "电源抖动";
  case ESP_RST_CPU_LOCKUP:
    return "CPU锁死";
  default:
    return "未识别";
  }
}

/* ────────────────────────────── 【阶段 4.2】堆碎片判据 ────────────────────────────── */

/** 堆碎片判据的单步推进：输入观测到的最大连续块，输出是否处于告警态。
 *
 *  抽成独立函数的理由：**阈值 / 去抖 / 沿触发**三条规则集中在一处，不散落进
 *  `diag_periodic` 的采样代码里 —— 这样"判据"是可单独推演、可复算的，
 *  将来要给它写单测时也只依赖这一个入口。
 *
 *  ⚠️ 本函数**有副作用**（打日志 / 写 errlog / 改状态），只在 1 Hz 诊断节拍上
 *     调用一次。它不参与任何业务控制流 —— "观测组件无副作用"指的是不影响业务，
 *     不是"自己不写东西"（否则就报不出任何东西了）。
 *
 *  @param largest 本轮观测到的 `largest_free_block(MALLOC_CAP_INTERNAL)`（字节）。
 */
static void diag_heap_frag_step(uint32_t largest) {
  /* ── 演练注入（默认整段编译掉）──
     🔴 位置有两个硬要求：
       ① 必须在**判据之前** —— 伪造的是喂给判据的观测输入，不是判据输出；
       ② 必须在**预热之后** —— 预热期的任务是学基线，让它吃到伪值会把基线钉死
          （2026-09-25 演练实测踩过：告警文案打出「基线 8192 B」，自相矛盾
          且相对判据失效）。故注入条件里带了 `s_heap_frag_warmup >= 预热拍数`。
     撤注由 STOP_MS 控制 ⇒ 同一次演练覆盖"报得出"与"停得下"两个方向。 */
#if APP_HEAP_FRAG_DRILL == 1
  if ((s_heap_frag_warmup >= DIAG_HEAP_FRAG_WARMUP_SAMPLES) &&
      ((uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS) <
       APP_HEAP_FRAG_DRILL_STOP_MS)) {
    largest = 8192u;
  }
#endif

  s_heap_largest_now = largest;

  /* 基线收敛：取**最大值**（预热期与运行期都做）。碎片只会让 largest 下降
     （健康时它是常数），所以历史最大值就是"这台机器曾经做到过的最大连续块"，
     即健康上限。 */
  if (largest > s_heap_largest_base) {
    s_heap_largest_base = largest;
  }
  if (s_heap_largest_base == 0u) {
    return; /* largest == 0 ⇒ 堆已无空闲，属异常采样，本拍不判定 */
  }

  /* 预热：只学基线、不判定。理由见 DIAG_HEAP_FRAG_WARMUP_SAMPLES 的注释。 */
  if (s_heap_frag_warmup < DIAG_HEAP_FRAG_WARMUP_SAMPLES) {
    s_heap_frag_warmup++;
    return;
  }

  /* 开机自检（只做一次）：本机基线与文档记载的健康值差距过大 ⇒ 提示核对常量。
     这**不是告警**（可能只是合法的配置差异），所以只打 W 且不入环。 */
  if (!s_heap_frag_boot_checked) {
    s_heap_frag_boot_checked = true;
    const uint32_t tol = DIAG_HEAP_LARGEST_HEALTHY / 10u; /* 容差 10% */
    if (s_heap_largest_base < (DIAG_HEAP_LARGEST_HEALTHY - tol)) {
      ESP_LOGW(TAG,
               "堆碎片：本机基线 %u B 明显低于文档记载的健康值 %u B（差 >10%%）"
               " —— 请核对 diag.h 的 DIAG_HEAP_LARGEST_HEALTHY 是否已过期"
               "（改过内存相关配置就会出现这种情况）",
               (unsigned)s_heap_largest_base, (unsigned)DIAG_HEAP_LARGEST_HEALTHY);
    }
  }

  const uint32_t threshold =
      s_heap_largest_base - (s_heap_largest_base * DIAG_HEAP_FRAG_DROP_PCT / 100u);
  /* 两条判据取"或"：相对下降（抓运行期逐渐碎化）OR 跌破硬下限（抓一开机就碎）。
     🔴 硬下限必须**条件化**：仅当本机健康基线本身 ≥ 下限时才用它兜底。否则说明
        这台机器的健康水平本来就低于该下限（**配置差异** —— 例如启用 TLS 后
        mbedTLS 的静态/初始化缓冲把内部堆最大块压到 16 KB 以下），那时报的是
        配置、不是碎片。条件化之前实测：只要基线低于下限，开机第一拍就打一条
        假的 E 级告警（与"开机即碎"共用同一条路径，无法区分）。 */
  const bool floor_applicable = (s_heap_largest_base >= DIAG_HEAP_FRAG_FLOOR);
  const bool bad =
      (largest < threshold) || (floor_applicable && (largest < DIAG_HEAP_FRAG_FLOOR));

  if (!bad) {
    s_heap_frag_streak = 0u;
    if (s_heap_frag_active) {
      s_heap_frag_active = false;
      /* 恢复：W 级、**不入环**。理由同 heartbeat.c —— 恢复是正常事件，
         写进 16 KB 环只会挤掉真正的故障记录。 */
      ESP_LOGW(TAG, "堆碎片：已恢复 —— 内部堆最大连续块 %u B（基线 %u B，阈值 %u B）",
               (unsigned)largest, (unsigned)s_heap_largest_base,
               (unsigned)threshold);
    }
    return;
  }

  /* 去抖：连续 N 拍确认，挡掉"一次瞬时大分配把 largest 短暂拉低"的假阳性。 */
  if (s_heap_frag_streak < DIAG_HEAP_FRAG_DEBOUNCE) {
    s_heap_frag_streak++;
  }
  if (s_heap_frag_streak < DIAG_HEAP_FRAG_DEBOUNCE) {
    return; /* 尚未达去抖次数 */
  }
  if (s_heap_frag_active) {
    return; /* 已在告警态 ⇒ 沿触发，不重复写（防刷爆 16 KB 环，见陷阱 107） */
  }

  s_heap_frag_active = true;
  s_heap_frag_events++;
  ESP_LOGE(TAG,
           "【堆碎片告警】内部堆最大连续块 %u B（基线 %u B，阈值 %u B，硬下限 %u B%s）"
           " —— 总量不一定低，是**连续块**被切碎；≥%u B 的连续分配此时会失败",
           (unsigned)largest, (unsigned)s_heap_largest_base, (unsigned)threshold,
           (unsigned)DIAG_HEAP_FRAG_FLOOR,
           floor_applicable ? "" : "【本机基线低于下限，本轮由相对判据触发】",
           (unsigned)largest);
  /* 入错误档案 ⇒ 经 MQTT 上报（`errlog_add` → mqtt_report 的 peek/ack 链路），
     无人值守时也能事后复盘。写入频率已被 s_heap_frag_active 守卫限制为
     "每次进入告警态一条"，不会刷爆 16 KB 环。 */
  errlog_add('E', TAG, "【堆碎片告警】内部堆最大连续块 %u B（基线 %u B）",
             (unsigned)largest, (unsigned)s_heap_largest_base);
}

/* ────────────────────────────── 对外接口 ────────────────────────────── */

void diag_early_boot(void) {
  const esp_reset_reason_t reason = esp_reset_reason();

  const bool had_valid_history = diag_blackbox_valid(&s_blackbox);
  uint32_t previous_boot_count = 0;
  uint32_t previous_session_count = 0;

  if (had_valid_history) {
    previous_boot_count = s_blackbox.boot_count;
    previous_session_count = s_blackbox.session_boot_count;
  }

  /* 冷启动（上电/EN/欠压）=> 会话计数归零；其余复位 => 会话内继续累加。
     ⚠️ 这一步必须在 memset 之前算完，因为 memset 会清掉旧值。 */
  const bool cold = diag_is_cold_boot(reason);
  const uint32_t next_session_count = cold ? 1u : (previous_session_count + 1u);

  /* 重新初始化结构体。注意：RTC_NOINIT 段在软重启后内容仍在，这里显式清零
     是刻意的 —— 我们要保留的是"上一次运行遗留的统计值"，而不是让旧字节
     混进新结构。下面先把要继承的字段读出来，再清零重建。 */
  const uint32_t inherited_twdt = had_valid_history ? s_blackbox.twdt_timeout_count : 0u;
  const uint32_t inherited_heap_int = had_valid_history ? s_blackbox.heap_internal_min_free : UINT32_MAX;
  const uint32_t inherited_heap_ps = had_valid_history ? s_blackbox.heap_spiram_min_free : UINT32_MAX;
  const uint32_t inherited_largest =
      had_valid_history ? s_blackbox.heap_internal_min_largest_block : UINT32_MAX;
  const uint32_t inherited_ps_largest =
      had_valid_history ? s_blackbox.heap_spiram_min_largest_block : UINT32_MAX;
  const uint32_t inherited_ps_blocks =
      had_valid_history ? s_blackbox.heap_spiram_min_free_blocks : UINT32_MAX;
  /* 栈水位按**槽位在下一次运行时重新登记**，跨重启不继承：
     槽位索引依赖登记顺序，若固件改了任务创建顺序就会错位到别的任务上，
     那比丢失历史更糟（会给出错误的"某任务栈很浅"结论）。
     因此只在本次运行内累计，跨重启的历史仅用于打印参考。 */
  uint32_t prev_stack_water[DIAG_MAX_TASKS];
  memcpy(prev_stack_water, s_blackbox.stack_low_water, sizeof(prev_stack_water));
  const uint32_t prev_stack_valid = had_valid_history ? s_blackbox.stack_low_water_valid : 0u;

  memset(&s_blackbox, 0, sizeof(s_blackbox));

  s_blackbox.magic = DIAG_BLACKBOX_MAGIC;
  s_blackbox.version = DIAG_BLACKBOX_VERSION;
  s_blackbox.boot_count = previous_boot_count + 1u;
  s_blackbox.session_boot_count = next_session_count;
  s_blackbox.last_reset_reason = (uint32_t)reason;
  s_blackbox.twdt_timeout_count = inherited_twdt;

  /* 堆水位历史最低值跨重启继承（取历史最差），这样"偶发一次低谷"不会因为
     重启而丢失 —— 这正是长期稳定性排查最需要的信息。
     堆是全局量、不依赖槽位，所以继承是安全的。 */
  s_blackbox.heap_internal_min_free = inherited_heap_int;
  s_blackbox.heap_spiram_min_free = inherited_heap_ps;
  s_blackbox.heap_spiram_min_largest_block = inherited_ps_largest;
  s_blackbox.heap_spiram_min_free_blocks = inherited_ps_blocks;
  s_blackbox.heap_internal_min_largest_block = inherited_largest;

  s_blackbox.checksum = diag_checksum(&s_blackbox);

  ESP_LOGI(TAG, "════ 启动诊断 ════");
  ESP_LOGI(TAG, "重启原因: %s (reason=%d)", diag_reset_reason_str(reason),
           (int)reason);
  /* 两个计数的语义不同，必须分开打印，否则"第 1557 次启动"这种
     无参照系的数字会误导排查（见 diag.h 中 session_boot_count 的说明）。 */
  ESP_LOGI(TAG, "启动次数: 本次会话第 %" PRIu32 " 次 / 累计第 %" PRIu32 " 次%s",
           s_blackbox.session_boot_count, s_blackbox.boot_count,
           cold ? "（本次为冷启动，会话计数已归零）" : "（会话内重启，计数累加）");
  if (had_valid_history) {
    ESP_LOGI(TAG, "上次复位原因=%s",
             diag_reset_reason_str((esp_reset_reason_t)s_blackbox.last_reset_reason));
    ESP_LOGI(TAG, "历史最低: 内部堆=%" PRIu32 " B, PSRAM=%" PRIu32
                  " B, 内部最大块=%" PRIu32 " B, PSRAM最大块=%" PRIu32
                  " B/块数%" PRIu32 ", TWDT超时=%" PRIu32 " 次",
             s_blackbox.heap_internal_min_free, s_blackbox.heap_spiram_min_free,
             s_blackbox.heap_internal_min_largest_block,
             s_blackbox.heap_spiram_min_largest_block,
             s_blackbox.heap_spiram_min_free_blocks,
             s_blackbox.twdt_timeout_count);
    /* 上一次运行的栈水位（仅供参考，不作本次运行的基线 —— 原因见上） */
    for (int i = 0; i < DIAG_MAX_TASKS; i++) {
      if (prev_stack_valid & (1u << i)) {
        ESP_LOGI(TAG, "  上次运行栈水位[槽%d]: 最低余量 %" PRIu32 " B", i,
                 prev_stack_water[i]);
      }
    }
  } else {
    ESP_LOGI(TAG, "历史记录: 无（首次烧录或 RTC 段无有效数据，计数从本次重新开始）");
  }
  ESP_LOGI(TAG, "════════════════");
}

int diag_task_register(void *handle, const char *name) {
  /* 防重复登记：同一句柄重复调用直接返回原槽位。
     这样即使在某任务的循环里误调用也不会耗尽槽位。 */
  for (int i = 0; i < s_task_count; i++) {
    if (s_tasks[i].used && s_tasks[i].handle == (TaskHandle_t)handle) {
      return i;
    }
  }
  if (s_task_count >= DIAG_MAX_TASKS) {
    ESP_LOGW(TAG, "任务槽位已满（%d），无法监控 %s", DIAG_MAX_TASKS,
             name ? name : "?");
    return -1;
  }

  const int idx = s_task_count++;
  s_tasks[idx].handle = (TaskHandle_t)handle;
  s_tasks[idx].name = name;
  s_tasks[idx].used = true;

  /* 用 UINT32_MAX 作为"尚未采样"的哨兵：任何真实余量都小于它，
     于是第一次 diag_periodic 就会把真实值写进来。 */
  s_blackbox.stack_low_water[idx] = UINT32_MAX;
  s_blackbox.stack_low_water_valid |= (1u << idx);
  s_blackbox.checksum = diag_checksum(&s_blackbox);

  /* 显式提示"当前任务"语义：调用方拿不到句柄时应传 NULL，本模块把它解释为
     调用者自身（uxTaskGetStackHighWaterMark(NULL) 即当前任务）。
     这一条曾经是踩过的坑 —— 早期版本按名字反查，查不到会返回 NULL，
     于是静默绑到 app_main 上、量错了对象却不报错。这里把语义打印出来，
     日志里一眼能看出哪个槽是"当前任务"而非真正创建的那个任务。 */
  ESP_LOGI(TAG, "登记栈监控: %s (槽 %d)%s", name ? name : "?", idx,
           handle == NULL ? " [当前任务]" : "");
  return idx;
}

void diag_periodic(void) {
  const TickType_t now = xTaskGetTickCount();

  /* 1 s 节流：允许调用方放在高频循环里而不必自己计时。 */
  if (s_last_periodic_tick != 0 &&
      (now - s_last_periodic_tick) < pdMS_TO_TICKS(DIAG_PERIODIC_INTERVAL_MS)) {
    return;
  }
  s_last_periodic_tick = now;

  /* ── M8-1 增量1：DIAG_RT（整机实时指标 1Hz 汇总；只读，无分配无锁）──────── */
  {
    sensor_rt_stats_t rt;
    sensor_rt_get_stats(&rt);
    imu_source_status_t imu = imu_source_get_status();
    const int64_t now_us = esp_timer_get_time();
    const uint32_t age_us =
        imu.last_publish_us ? (uint32_t)((now_us - imu.last_publish_us) / 1u) : 0u;
    ESP_LOGI("DIAG_RT",
             "t_us=%lld sensor cycles=%lu work_max_plain=%luus work_max_report=%luus "
             "over50=%lu | imu int1_isr=%lu notify_lost=%lu wake=n%lu/t%lu "
             "rounds=%lu st_ok=%lu lvl_ok=%lu empty=%lu frames=%lu "
             "first_pub=%dus st_raw=0x%04x lvl_raw=%lu | lock fifo=%lu/%lu/%lu/%luus "
             "sensor=%lu/%lu/%lu/%luus | batch_max=%luus hold_max=%luus "
             "ovf=%lu err=%lu pub=%lu level=%lu age=%luus "
             "ovr_rise=%lu full=%lu merged=%lu ovr_st2=0x%02x ovr_diff=%lu "
             "post_err=%lu dup=%lu/%lu lvl_gt_pre=%lu lvl_bmax=%lu "
             "seq_err=%lu imu_hwm=%lu",
             (long long)now_us,
             (unsigned long)rt.cycles,
             (unsigned long)rt.work_max_plain_us,
             (unsigned long)rt.work_max_report_us,
             (unsigned long)rt.work_over_50ms,
             (unsigned long)imu.int1_isr_count,
             (unsigned long)imu.notify_no_task,
             (unsigned long)imu.fifo_wake_notify,
             (unsigned long)imu.fifo_wake_timeout,
             (unsigned long)imu.fifo_rounds,
             (unsigned long)imu.fifo_status_ok,
             (unsigned long)imu.fifo_level_ok,
             (unsigned long)imu.fifo_empty_poll,
             (unsigned long)imu.fifo_frames_read,
             (int)imu.first_publish_delay_us,
             (unsigned)imu.fifo_last_status_raw,
             (unsigned long)imu.fifo_last_level_raw,
             (unsigned long)imu.lock_stats[1][0],
             (unsigned long)imu.lock_stats[1][1],
             (unsigned long)imu.lock_stats[1][2],
             (unsigned long)imu.lock_stats[1][3],
             (unsigned long)imu.lock_stats[2][0],
             (unsigned long)imu.lock_stats[2][1],
             (unsigned long)imu.lock_stats[2][2],
             (unsigned long)imu.lock_stats[2][3],
             (unsigned long)imu.batch_max_us,
             (unsigned long)imu.lock_hold_max_us,
             (unsigned long)imu.overrun_count,
             (unsigned long)imu.read_error_count,
             (unsigned long)imu.published,
             (unsigned long)imu.last_level_words,
             (unsigned long)age_us,
             (unsigned long)imu.ovr_rise_count,
             (unsigned long)imu.fifo_full_seen,
             (unsigned long)imu.notify_merged,
             (unsigned)imu.ovr_last_status2,
             (unsigned long)imu.ovr_last_diff,
             (unsigned long)imu.post_status_error,
             (unsigned long)imu.frame_pair_identical,
             (unsigned long)imu.frame_pair_total,
             (unsigned long)imu.post_level_gt_pre,
             (unsigned long)imu.level_before_max,
             (unsigned long)imu.seq_errors,
             (unsigned long)imu.task_stack_hwm_bytes);
  }

#if defined(APP_LORA_TEST) && APP_LORA_TEST
  /* ── M8-1.5 S1B：C 路径干扰观测 1Hz（OFF/ON 同口径，shadow OFF 基线对比） ── */
  {
    lora_c_stats_t cs;
    lora_probe_get_c_stats(&cs);
    const uint32_t pl_avg =
        (cs.pl_calls > 0u) ? (uint32_t)(cs.pl_sum_us / cs.pl_calls) : 0u;
    ESP_LOGI("DIAG_LORA_C",
             "pl_n=%lu pl_avg=%luus pl_max=%luus | uart_reads=%lu "
             "uart_gap_max=%luus uart_buf_max=%lu",
             (unsigned long)cs.pl_calls, (unsigned long)pl_avg,
             (unsigned long)cs.pl_max_us, (unsigned long)cs.uart_reads,
             (unsigned long)cs.uart_gap_max_us,
             (unsigned long)cs.uart_buf_max);
  }
#endif

#if APP_LORA_SHADOW
  /* ── M8-1.5 S1A/S1B：Blood LoRa 影子旁路统计 1Hz（只读短快照，不调队列/日志） ── */
  {
    lora_shadow_stats_t sh;
    lora_shadow_get_stats(&sh);
    ESP_LOGI("DIAG_LORA_SH",
             "prod=%lu proc=%lu drop=%lu dis=%lu qmax=%lu | ok_ok=%lu rej_rej=%lu "
             "ok_rej=%lu rej_ok=%lu fdiff=%lu trap=%lu execfail=%lu | "
             "why_sof=%lu why_len=%lu why_ver=%lu why_lf=%lu why_crc=%lu why_none=%lu "
             "unk_type=%lu sh_hwm=%lu | fused=%lu fskip=%lu fdrain=%lu hb=%lu pdelta=%lu difflog=%lu",
             (unsigned long)sh.produced, (unsigned long)sh.processed,
             (unsigned long)sh.dropped, (unsigned long)sh.disabled,
             (unsigned long)sh.qmax, (unsigned long)sh.ok_ok,
             (unsigned long)sh.rej_rej, (unsigned long)sh.ok_rej,
             (unsigned long)sh.rej_ok, (unsigned long)sh.field_diff,
             (unsigned long)sh.traps, (unsigned long)sh.exec_fail,
             (unsigned long)sh.why_sof, (unsigned long)sh.why_len,
             (unsigned long)sh.why_ver, (unsigned long)sh.why_lf,
             (unsigned long)sh.why_crc, (unsigned long)sh.why_none,
             (unsigned long)sh.type_unknown,
             (unsigned long)sh.task_stack_hwm_bytes,
             (unsigned long)sh.fused, (unsigned long)sh.fused_skips,
             (unsigned long)sh.fused_drained,
             (unsigned long)sh.heartbeat, (unsigned long)sh.processed_delta,
             (unsigned long)sh.diff_logged);
  }
  {
    blood_executor_stats_t ex;
    blood_executor_get_stats(&ex);
    const uint32_t n = (ex.n_samples > 0u) ? ex.n_samples : 1u;
    ESP_LOGI("DIAG_LORA_SH",
             "ex_n=%lu ex_done=%lu ex_fail=%lu ex_traps=%lu ex_hwm=%lu | "
             "ex_wait_avg=%lu ex_exec_avg=%lu ex_e2e_avg=%lu ex_notify_avg=%lu | "
             "ex_inflight_max=%lu ex_qpend_max=%lu",
             (unsigned long)ex.n_samples, (unsigned long)ex.jobs_done,
             (unsigned long)ex.jobs_failed, (unsigned long)ex.traps,
             (unsigned long)ex.stack_hwm_bytes,
             (unsigned long)(ex.wait_sum_us / n),
             (unsigned long)(ex.exec_sum_us / n),
             (unsigned long)(ex.e2e_sum_us / n),
             (unsigned long)(ex.notify_sum_us / n),
             (unsigned long)ex.inflight_max,
             (unsigned long)ex.queue_pending_max);
  }
#endif

  /* ── 1. 各任务栈水位 ──
     uxTaskGetStackHighWaterMark 返回**历史最低剩余量**（单位：word，不是字节！）
     这是最常见的误用点：ESP32 上 1 word = 4 字节，所以必须乘 sizeof(StackType_t)。 */
  for (int i = 0; i < s_task_count; i++) {
    if (!s_tasks[i].used) {
      continue;
    }
    const UBaseType_t hw = uxTaskGetStackHighWaterMark(s_tasks[i].handle);
    const uint32_t hw_bytes = (uint32_t)hw * (uint32_t)sizeof(StackType_t);

    if (hw_bytes < s_blackbox.stack_low_water[i]) {
      s_blackbox.stack_low_water[i] = hw_bytes;
    }
  }
  s_blackbox.checksum = diag_checksum(&s_blackbox);

  /* ── 2. 堆水位与碎片 ──
     关键判据是 largest_free_block：free_size 稳定但 largest 持续下降 = 碎片化，
     这才是长期运行会踩的坑。free_size 单看会掩盖问题。 */
  const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  const size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  /* PSRAM 用一次 get_info 取全三项：总量 / 最大空闲块 / 空闲块数。
     后两项是 P0-3 的碎片判据 —— 只取总量会把总量稳、块在缩完全掩盖掉。 */
  multi_heap_info_t ps_info;
  memset(&ps_info, 0, sizeof(ps_info));
  heap_caps_get_info(&ps_info, MALLOC_CAP_SPIRAM);
  const size_t psram_free = ps_info.total_free_bytes;
  const size_t psram_largest = ps_info.largest_free_block;
  const size_t psram_blocks = ps_info.free_blocks;

  if ((uint32_t)int_free < s_blackbox.heap_internal_min_free) {
    s_blackbox.heap_internal_min_free = (uint32_t)int_free;
  }
  if ((uint32_t)psram_free < s_blackbox.heap_spiram_min_free) {
    s_blackbox.heap_spiram_min_free = (uint32_t)psram_free;
  }
  if ((uint32_t)psram_largest < s_blackbox.heap_spiram_min_largest_block) {
    s_blackbox.heap_spiram_min_largest_block = (uint32_t)psram_largest;
  }
  if ((uint32_t)psram_blocks < s_blackbox.heap_spiram_min_free_blocks) {
    s_blackbox.heap_spiram_min_free_blocks = (uint32_t)psram_blocks;
  }
  if ((uint32_t)int_largest < s_blackbox.heap_internal_min_largest_block) {
    s_blackbox.heap_internal_min_largest_block = (uint32_t)int_largest;
  }
  s_blackbox.checksum = diag_checksum(&s_blackbox);

  /* ── 2b. 【阶段 4.2】堆碎片主动告警 ──
     这里只负责把**真实观测值**喂给判据；阈值 / 预热 / 去抖 / 沿触发 / 演练
     注入全部在 `diag_heap_frag_step()` 内部 —— 判据与注入点放在一起，才能让
     "注入一定发生在判据之前"这件事**不依赖调用方的写法**。
     ⚠️ 传的是**真值** `int_largest`（不是被演练改过的值）：注入发生在
        `diag_heap_frag_step` 内部、在**上面那段历史最低值统计之后** ⇒ 演练
        绝不会污染 RTC 黑匣子的 `heap_internal_min_largest_block`（伪值跨复位
        保留会毁掉真诊断），同时串口那行 `块31K` 也仍是真值。 */
  diag_heap_frag_step((uint32_t)int_largest);

  /* ── 3. 打印一行汇总 ──
     一行放完便于串口长时间抓取后用脚本分析趋势。
     打印的是"历史最低余量"——单次采样没意义，最低值才是判断栈是否够用的依据。 */
  char task_buf[DIAG_MAX_TASKS * 24];
  size_t off = 0;
  task_buf[0] = '\0';
  for (int i = 0; i < s_task_count; i++) {
    if (!s_tasks[i].used) {
      continue;
    }
    const uint32_t lw = s_blackbox.stack_low_water[i];
    int n;
    if (lw == UINT32_MAX) {
      n = snprintf(task_buf + off, sizeof(task_buf) - off, "%s:-- ",
                   s_tasks[i].name ? s_tasks[i].name : "?");
    } else {
      n = snprintf(task_buf + off, sizeof(task_buf) - off, "%s:%" PRIu32 "B ",
                   s_tasks[i].name ? s_tasks[i].name : "?", lw);
    }
    if (n <= 0 || (size_t)n >= sizeof(task_buf) - off) {
      break;
    }
    off += (size_t)n;
  }

  ESP_LOGI(TAG,
           "栈余量[%s] | 堆 int=%uK(块%uK) psram=%uK(块%uK/块数%u) | "
           "历史最低 int=%" PRIu32 "B 块=%" PRIu32 "B psram块=%" PRIu32
           "B 块数=%" PRIu32,
           task_buf, (unsigned)(int_free >> 10), (unsigned)(int_largest >> 10),
           (unsigned)(psram_free >> 10), (unsigned)(psram_largest >> 10),
           (unsigned)psram_blocks, s_blackbox.heap_internal_min_free,
           s_blackbox.heap_internal_min_largest_block,
           s_blackbox.heap_spiram_min_largest_block,
           s_blackbox.heap_spiram_min_free_blocks);

  /* ── 4. 【阶段 0.5】日志环形缓冲的健康度 ──
     只打"会变化"的量：written/dropped/dumped 的**增长趋势**才是有信息的，
     绝对值没有参照系。判读纪律：
       · lag>0 且持续不收敛 ⇒ 回吐追不上写入（**唯一需要关注的新增信号**）
       · dropped 持续增长  ⇒ 写入侧抢不到锁（说明有更高频的写入者，需评估）
       · stopped=true ⇒ 折返检查失败，模块已主动停机（**必须查**） */
  const ringlog_stats_t rl = ringlog_get_stats();
  if (rl.inited) {
    /* 待吐字节数 = head - read_pos。这是"回吐是否跟得上"的直接度量：
       steady state 下应恒为 0（游标已追平）；若长期为正说明串口速率不够。 */
    const uint32_t lag = rl.head - rl.read_pos;
    ESP_LOGI(TAG,
             "ringlog: %s | 写=%" PRIu32 " 丢=%" PRIu32 " 吐=%" PRIu32
             " | head=%" PRIu32 "/%" PRIu32 " lag=%" PRIu32,
             rl.stopped ? "已停机" : "运行中", rl.written, rl.dropped, rl.dumped,
             rl.head, rl.capacity, lag);
  } else {
    ESP_LOGI(TAG, "ringlog: 未启用（PSRAM 分配失败或未初始化）");
  }

  /* ── 5. 【本批】错误档案（errlog）的健康度 ──
     判读纪律（与 ringlog 不同，因为这里有两个语义不同的游标）：
       · `待上报` > 0 且长期不降 ⇒ 上报方没在消费（或网络一直不通），
         错误在环里越积越多
       · `被覆盖` > 0 ⇒ **必须查**：待上报的错误已被轮回冲刷，即
         "有故障永远上不了报"，说明写入速度持续超过上报速度
       · `丢` 持续增长 ⇒ 写入侧抢不到锁（与 ringlog 同一含义）
       · `脱敏` > 0 ⇒ 日志里出现过待脱敏串（通常是 SSID），
         说明**有组件的原始日志把敏感串带出来了** —— 虽已被打码，
         但值得确认这是预期内的（本工程 SSID 曾泄漏过一次） */
  const errlog_stats_t el = errlog_get_stats();
  if (el.inited) {
    ESP_LOGI(TAG,
             "errlog: 写=%" PRIu32 " 丢=%" PRIu32 " 脱敏=%" PRIu32
             " 待上报=%" PRIu32 " 被覆盖=%" PRIu32 " | head=%" PRIu32 "/%" PRIu32,
             el.written, el.dropped, el.redacted, el.pending, el.overwritten,
             el.head, el.capacity);
  } else {
    ESP_LOGI(TAG, "errlog: 未启用（PSRAM 分配失败或未初始化）");
  }

  /* ── 6. 【本批】MQTT 上报通道（错误档案的出口）──
     判读纪律（与 errlog 的 `待上报` 配合看，单看本行不够）：
       · `连接=0` 且 `启动=1` ⇒ broker 不可达或凭据错，上报通道空转；
         此时 `errlog` 的 `待上报` 会持续增长
       · `失败` 持续增长但 `已上报` 不增 ⇒ 连接反复建立/断开
       · `在飞=1` 长期不变 ⇒ 某条发布的 PUBACK 一直没回来（有 10 s 超时兜底，
         长期为 1 说明在反复超时）
       · **`启动=0` 但 `已上报=0`** 是正常开机初期状态（任务在等 WiFi） */
  const mqtt_report_stats_t ms = mqtt_report_get_stats();
  if (ms.inited) {
    ESP_LOGI(TAG,
             "mqtt: 启动=%d 连接=%d 已上报=%" PRIu32 " 失败=%" PRIu32
             " 在飞=%" PRIu32,
             (int)ms.started, (int)ms.connected, ms.published, ms.failed,
             ms.pending_inflight);
  } else {
    /* 两种情况都会走到这里：① 编译期未编入（APP_MQTT_REPORT=0，2026-11-26 起的
       默认值，broker 已下线）；② 编入了但初始化失败。二者在启动日志里可区分：
       未编入会打 "MQTT 上报未编入（APP_MQTT_REPORT=0…）"。 */
    ESP_LOGI(TAG, "mqtt: 未启用（APP_MQTT_REPORT=0 未编入，或初始化失败）");
  }
}

void diag_dump(void) {
  ESP_LOGI(TAG, "──────── 诊断快照 ────────");
  ESP_LOGI(TAG, "启动次数: 本次会话第 %" PRIu32 " 次 / 累计第 %" PRIu32
                " 次 | 上次复位: %s",
           s_blackbox.session_boot_count, s_blackbox.boot_count,
           diag_reset_reason_str((esp_reset_reason_t)s_blackbox.last_reset_reason));

  /* 任务栈：同时给出"历史最低余量"与"当前余量"。
     历史最低值是判断栈是否够用的唯一依据——某任务可能只在初始化阶段
     用得很深，运行期看起来很宽裕，只看当前值会得出错误结论。 */
  for (int i = 0; i < s_task_count; i++) {
    if (!s_tasks[i].used) {
      continue;
    }
    const UBaseType_t hw_now = uxTaskGetStackHighWaterMark(s_tasks[i].handle);
    const uint32_t hw_now_bytes = (uint32_t)hw_now * (uint32_t)sizeof(StackType_t);
    const uint32_t lw = s_blackbox.stack_low_water[i];

    if (lw == UINT32_MAX) {
      ESP_LOGI(TAG, "  %-20s 尚未采样, 当前余量=%" PRIu32 " B",
               s_tasks[i].name ? s_tasks[i].name : "?", hw_now_bytes);
    } else {
      ESP_LOGI(TAG, "  %-20s 历史最低余量=%" PRIu32 " B, 当前余量=%" PRIu32 " B",
               s_tasks[i].name ? s_tasks[i].name : "?", lw, hw_now_bytes);
    }
  }

  ESP_LOGI(TAG, "  内部堆: 当前=%u B, 历史最低=%" PRIu32 " B",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           s_blackbox.heap_internal_min_free);
  ESP_LOGI(TAG, "  PSRAM : 当前=%u B, 历史最低=%" PRIu32 " B",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           s_blackbox.heap_spiram_min_free);
  ESP_LOGI(TAG, "  内部最大可分配块: 当前=%u B, 历史最差=%" PRIu32 " B",
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           s_blackbox.heap_internal_min_largest_block);
  /* 【P0-3】PSRAM 最大空闲块 —— 碎片化的直接判据，此前完全缺失。 */
  ESP_LOGI(TAG, "  PSRAM最大可分配块: 当前=%u B, 历史最差=%" PRIu32 " B",
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
           s_blackbox.heap_spiram_min_largest_block);
  ESP_LOGI(TAG, "  TWDT 超时次数: %" PRIu32, s_blackbox.twdt_timeout_count);
  ESP_LOGI(TAG, "──────────────────────────");
}

void diag_note_twdt_timeout(void) {
  s_blackbox.twdt_timeout_count++;
  s_blackbox.checksum = diag_checksum(&s_blackbox);
}

const diag_blackbox_t *diag_blackbox_get(void) { return &s_blackbox; }

diag_heap_frag_t diag_heap_frag(void) {
  /* 只读、无副作用、无锁：五个字段都是 ≤32 位的标量，各自单独读；
     Xtensa 上对齐单字读是原子的 ⇒ 不需要临界区就能拿到"单元素粒度自洽"的
     快照（与 heartbeat_liveness() 同一论证）。跨字段可能差一拍，但本接口的
     消费者（1 Hz 合成健康位）本来就只关心 frag_active 这一个布尔量。 */
  diag_heap_frag_t snap = {0};
  snap.inited = (s_heap_largest_base != 0u);
  snap.frag_active = s_heap_frag_active;
  snap.largest_now = s_heap_largest_now;
  snap.largest_base = s_heap_largest_base;
  snap.alert_count = s_heap_frag_events;
  return snap;
}

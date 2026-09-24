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

#include <inttypes.h>
#include <stdint.h> /* UINT32_MAX / uint32_t（diag.h 已有，这里显式声明依赖） */
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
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
    ESP_LOGI(TAG, "mqtt: 未启用（初始化失败，见启动期 E 级日志）");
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

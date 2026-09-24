#include "boot_flow.h"

#include "WS2812_led.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gui.h"
#include "ringlog.h"
#include <stdio.h>

/* ═══════════════════════════════════════════════════════════════════════════
 *  WS2812 板载灯（GPIO48）初始化状态指示（原 main.c 注释原样保留）
 *
 *  时序：引导阶段（进度条进行中）= **黄色**；
 *       初始化结束按结果着色：成功 **绿色** / 失败 **红色**；
 *       结果色**保持 10 s** → **闪烁 5 s** → **熄灭**。
 *
 *  实现位置：begin 在 app_main 开头、finish 在 app_main 末尾（vTaskDelete 之前）。
 *  ⚠️ finish 是**阻塞**实现（共 15 s）。这是刻意的：此刻 app_main 已完成全部
 *     编排、三个常驻任务都在跑，阻塞它不影响任何业务任务，也无需为此新增任务。
 *     若将来 app_main 末尾要加别的东西，注意别把它排在 finish 之后。
 *
 *  亮度取 40/255：板上 LED 在全亮下很刺眼，且这是"状态指示"不是照明。
 *  阈值/时序来自 to-do 原文，不要自行缩短。
 * ═══════════════════════════════════════════════════════════════════════════ */
#define WS2812_LED_BRIGHTNESS 40
#define WS2812_LED_HOLD_MS 10000     /* 结果色保持时长 */
#define WS2812_LED_BLINK_MS 5000     /* 闪烁总时长 */
#define WS2812_LED_BLINK_HALF_MS 250 /* 闪烁半周期（亮 250ms / 灭 250ms） */

/* ── 崩溃红灯：复位后判因指示（"崩溃后点亮"而非"崩溃瞬间点亮"）──────────
   需求：系统崩溃时用红色指示。

   🔴 **为什么不在"崩溃瞬间"点灯** —— 两条源码级事实（详见
      `~/.workbuddy/skills/esp-idf-evidence-driven-troubleshooting/SKILL.md` 臆测陷阱表）：
      ① panic 路径**不经过** `esp_restart()`：`esp_system/panic.c` → `panic_restart()`
         → **`esp_restart_noos()`**（`port/panic_handler.c`），因此
         `esp_register_shutdown_handler()` 注册的回调在崩溃时**一次都不执行**；
      ② panic 上下文里中断已关、调度已停，而 `led_strip_refresh()` 内部是
         `rmt_tx_wait_all_done(chan, -1)`（**以 `portMAX_DELAY` 等信号量**）
         ⇒ 强行点灯会直接挂死并丢失现场。
      ⇒ 唯一可靠的位置是**复位之后**：读 `esp_reset_reason()` 判因，再决定灯色。

   🔴 **为什么只收这 4 项**（本档 = "仅软件故障"）：
      ESP32-S3 的 `components/esp_system/port/soc/esp32s3/reset_reason.c` 只映射
      16 个枚举里的 11 个 —— `ESP_RST_EXT` / `JTAG` / `EFUSE` / `SDIO` /
      `CPU_LOCKUP` **在 S3 上永不产生**（`CPU_LOCKUP` 仅 c5/c61/h4/p4 有映射；
      S3 的双异常走 panic 处理器的 `default` 分支 ⇒ 报 `ESP_RST_PANIC`）。
      崩溃类原因**一半靠 RTC hint 传递**（`esp_reset_reason_set_hint` 只写
      `RTC_CNTL_STORE6_REG`），而 S3 的 `get_reset_reason()` **只采纳
      {PANIC, BROWNOUT, TASK_WDT, INT_WDT} 四种**，故 `ESP_RST_WDT` 只可能来自硬件。

   🔴 **必须同时含 `INT_WDT`**：IWDT(800ms) 会**抢在** TWDT(5s) 之前触发，
      只收 `TASK_WDT` 会把一部分 TWDT 饥饿漏判（原 main.c 里 APP_TWDT_STARVE_DRILL
      的注释里记过这个坑：复位原因变成 5 而不是 6）。
      ⇒ 四类合并语义 = "软件故障类复位"，零误报（全部只由真实故障产生）。

   🔴 **与既有"初始化失败红"必须可区分**：`boot_flow_led_finish(false)` 已经是
      红灯（常亮 10s → 快闪 5s）。因此崩溃红改用**慢脉冲**节奏，且**引导全程**
      即为红色（替代正常路径的黄色）⇒ 两处都能区分。

   ⚠️ 前提条件（本机 sdkconfig 已满足，**不得改动**）：崩溃后必须真的重启，
      否则本方案永久拿不到那次复位 —— 依赖 `CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y`
      （若为 `PRINT_HALT`/`GDBSTUB`，panic 走 `"CPU halted."` 分支停住不重启）。

   验证：用现成的 `APP_PANIC_DRILL` / `APP_TWDT_STARVE_DRILL` 触发真实崩溃，
        重启后抓**自发重启**的那一次日志（注意 `coldboot_capture2.py` 会先硬复位，
        覆盖掉真实崩溃原因，所以要看的是抓取窗口内的**第二次**启动）。 */
#define WS2812_CRASH_PULSE_MS \
  1500 /* 慢脉冲半周期（亮 1500ms / 灭 1500ms） */
#define WS2812_CRASH_CYCLES 5 /* 5 个周期 = 15s，与正常结果灯总时长等长 */

static const char *TAG = "BOOT";

/* ═══════════════════════════════════════════════════════════════════════
 *  引导进度
 * ═══════════════════════════════════════════════════════════════════════ */

#if APP_BOOT_SCREEN
static uint8_t s_boot_pct[BOOT_PART_NUM]; /* 各半边的 0..100 */
static bool s_boot_done[BOOT_PART_NUM];
/* 进度条的时间下限：引导看门狗每 100ms 抬 3%，使"某环节迟迟不回报"时进度条
   也保持匀速前进（否则 IMU 端 0.7s 就报满 50%，条会瞬间跳一半）。
   **只增不减** —— 回填更小的值会被忽略（见 boot_flow_tick）。 */
static uint8_t s_boot_floor_pct;

/* 未完成时刻的进度上限：条走满 100% 等于宣告"完成"，而此刻引导还没结束
   （还要等 APP_BOOT_MIN_MS、或另一个环节），故留 3% 尾巴，由 main.c 收尾补满。 */
#define BOOT_PCT_CEIL 97u
#endif

/** 总进度 = 两半边的平均值（任意半边没上报过就是 0）。 */
static uint32_t __attribute__((unused)) boot_overall_pct(void) {
#if APP_BOOT_SCREEN
  return ((uint32_t)s_boot_pct[BOOT_PART_IMU] +
          (uint32_t)s_boot_pct[BOOT_PART_WIFI]) /
         2u;
#else
  return 100u;
#endif
}

uint32_t boot_flow_overall_pct(void) { return boot_overall_pct(); }

#if APP_BOOT_SCREEN
/** 把当前应显示的进度推给引导页 —— **本模块唯一的进度出口**。
    值 = max(真实总进度, 时间下限)，再钳到 BOOT_PCT_CEIL。

    🔴 为什么必须收敛成唯一出口（2026-09-24 修「进度条来回跳动」）：
      修前有**两个值源**各推各的 —— 本模块的 boot_flow_report() 推
      「真实总进度」，main.c 的引导看门狗循环推「带时间下限的进度」。
      两者值域不同（后者最多领先 30%+），交替写入同一个 lv_bar ⇒ 条被反复
      推高又拉回。实测诊断日志抓到 `92% → 100% → 97% → 100%`（看门狗把
      已经到顶的 100 按 97 又推了一次）。
      ⇒ 现在 report 与 tick 都走这里，值口径完全一致。 */
static void boot_push_progress(const char *msg) {
  uint32_t shown = boot_overall_pct();
  if (shown < (uint32_t)s_boot_floor_pct) {
    shown = (uint32_t)s_boot_floor_pct;
  }
  if (shown > BOOT_PCT_CEIL) {
    shown = BOOT_PCT_CEIL;
  }
  gui_boot_progress((uint8_t)shown, msg);
}
#endif

bool boot_flow_part_done(boot_part_t part) {
  if (part >= BOOT_PART_NUM) {
    return true;
  }
#if APP_BOOT_SCREEN
  return s_boot_done[part];
#else
  return true;
#endif
}

uint8_t boot_flow_part_pct(boot_part_t part) {
  if (part >= BOOT_PART_NUM) {
    return 100u;
  }
#if APP_BOOT_SCREEN
  return s_boot_pct[part];
#else
  return 100u;
#endif
}

#if APP_BOOT_SCREEN
void boot_flow_report(boot_part_t part, uint8_t pct, const char *msg) {
  if (part >= BOOT_PART_NUM) {
    return;
  }
  if (pct > 100u) {
    pct = 100u;
  }
  s_boot_pct[part] = pct;
  s_boot_done[part] = (pct >= 100u);
  boot_push_progress(msg);
}

void boot_flow_tick(uint8_t floor_pct) {
#if APP_BOOT_SCREEN
  /* 时间下限只增不减：即便调用方算错、把更小的值递进来，也不会让进度回退
     （进度条的"单调不减"在此与 gui_boot_progress() 的守卫双重保证）。 */
  if (floor_pct > s_boot_floor_pct) {
    s_boot_floor_pct = floor_pct;
  }
  boot_push_progress(NULL); /* NULL = 只推进度，不动阶段文案 */
#else
  (void)floor_pct;
#endif
}
#else
/* 关掉引导页时上报变空操作：调用点保持不动，方便来回切开关 */
void boot_flow_report(boot_part_t part, uint8_t pct, const char *msg) {
  (void)part;
  (void)pct;
  (void)msg;
}
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  引导结论行
 * ═══════════════════════════════════════════════════════════════════════ */

/* 引导期失败计数（`boot_flow_log_line(ok=false)` 的次数）。
   用途：给 WS2812 结果灯判断"初始化整体是否成功"（见 boot_flow_led_finish）。
   只统计器件/环节级结论行，不统计进度类文案。 */
static uint32_t s_boot_fail_count;

uint32_t boot_flow_fail_count(void) { return s_boot_fail_count; }

void boot_flow_log_line(const char *text, bool ok) {
  if (!ok) {
    s_boot_fail_count++;
  }
#if APP_BOOT_SCREEN
  gui_boot_log(text, ok);
#endif
  /* 串口日志：同一份文案（✅ = 成功行，❌ =
   * 失败行），便于拔了屏也能看初始化结论 */
  ESP_LOGI("BOOT", "%s %s", text, ok ? "✅" : "❌");

  /* 【阶段 0.5】同一份结论进 PSRAM 环形区。
     为什么单独写这一行而不是去钩 esp_log：见 ringlog.h 顶部说明
     （vprintf 钩子要满足可重入 + 多任务并发，接环形缓冲会引入死锁/递归）。
     这里显式调用，正文与串口完全一致，回吐时可直接 grep。
     未初始化/已停机时 ringlog_writef 自行退化为空操作，无需判空。 */
  ringlog_writef("BOOT", "%s %s", text, ok ? "OK" : "FAIL");
}

void boot_flow_log_psram(size_t total_bytes, size_t free_bytes) {
  const bool psram_ok = esp_psram_is_initialized();
  char line[32];
  snprintf(line, sizeof(line), "PSRAM内存就绪！%uMB",
           (unsigned)(total_bytes >> 20));
  boot_flow_log_line(line, psram_ok);
  ESP_LOGI("BOOT", "PSRAM 总容量 %u KB，可用 %u KB",
           (unsigned)(total_bytes >> 10), (unsigned)(free_bytes >> 10));
}

/* ═══════════════════════════════════════════════════════════════════════
 *  WS2812 初始化状态灯
 * ═══════════════════════════════════════════════════════════════════════ */

#if APP_WS2812_BOOT_LED
static bool s_led_ready; /* false = WS2812 不可用，下面全部调用退化为空操作 */
/* 本次启动是否为"软件故障类崩溃复位"（判据见上方 WS2812_CRASH_LED 注释）。
   每个上电周期只判一次：`esp_reset_reason()` 由构造函数缓存，早读安全。 */
static bool s_crash_boot;

/** 判据：复位原因是否属于"软件故障类"。
    只收 4 项，理由见上方注释（S3 可达性 + hint 只认 4 种 + 必须含 INT_WDT）。
    刻意**不含** `BROWNOUT`/`PWR_GLITCH`（电源类属于另一档；且 S3 上
    `PWR_GLITCH` 不可达），也**不含** `DEEPSLEEP`（那是正常唤醒）。 */
static bool ws2812_crash_reset(void) {
  switch (esp_reset_reason()) {
  case ESP_RST_PANIC:    /* 异常/abort/双异常（S3 的 CPU 锁死也归这里） */
  case ESP_RST_INT_WDT:  /* 中断看门狗 800ms（TWDT 饥饿常被它抢先） */
  case ESP_RST_TASK_WDT: /* 任务看门狗 5s */
  case ESP_RST_WDT:      /* 其它看门狗（仅硬件来源，如 RTC WDT） */
    return true;
  default:
    return false;
  }
}

/** 引导开始：正常=黄色（"正在初始化"）；崩溃复位=红色常亮。 */
void boot_flow_led_begin(void) {
  s_crash_boot = ws2812_crash_reset();
  s_led_ready = (ws2812_init() == ESP_OK);
  if (!s_led_ready) {
    ESP_LOGW(TAG, "WS2812 初始化失败：跳过初始化状态灯（不影响其它功能）");
    return;
  }
#if APP_WS2812_CRASH_LED
  if (s_crash_boot) {
    ESP_LOGW(TAG, "检测到崩溃复位（reason=%d）：引导灯改为红色常亮",
             (int)esp_reset_reason());
    (void)ws2812_set_color_brightness(255, 0, 0, WS2812_LED_BRIGHTNESS);
    return;
  }
#endif
  /* 黄 = R+G 全给、B 不给 */
  (void)ws2812_set_color_brightness(255, 255, 0, WS2812_LED_BRIGHTNESS);
}

/** 初始化结束：结果色**保持 10s → 闪烁 5s → 熄灭**。**
    阻塞**实现，共 15s；因为在 app_main 末尾调用，阻塞它不影响任何业务任务。

    ⚠️ 若本次是**崩溃复位**（见上方 WS2812_CRASH_LED 注释），则改走
       "慢脉冲红 1.5s×5"分支并**直接返回**，不让位给下面的常规结果色。 */
void boot_flow_led_finish(bool init_ok) {
  if (!s_led_ready) {
    return;
  }
#if APP_WS2812_CRASH_LED
  /* 崩溃复位：走**慢脉冲**红，且**不让位**给下面的常规结果色 —— 否则"崩溃后又
     初始化失败"时会被常规红灯覆盖，丢失"这次是崩溃"的信息。
     节奏（1.5s 亮 / 1.5s 灭 × 5）刻意区别于初始化失败红（常亮 10s + 快闪 250ms），
     两者不会混淆。总时长 15s 与常规结果灯等长 ⇒ 不改变 app_main 的编排时延。 */
  if (s_crash_boot) {
    ESP_LOGW(TAG, "崩溃红灯：慢脉冲 %d × %dms（区分于初始化失败红）",
             WS2812_CRASH_CYCLES, WS2812_CRASH_PULSE_MS);
    for (int i = 0; i < WS2812_CRASH_CYCLES; i++) {
      (void)ws2812_set_color_brightness(255, 0, 0, WS2812_LED_BRIGHTNESS);
      vTaskDelay(pdMS_TO_TICKS(WS2812_CRASH_PULSE_MS));
      (void)ws2812_clear();
      vTaskDelay(pdMS_TO_TICKS(WS2812_CRASH_PULSE_MS));
    }
    (void)ws2812_clear();
    return;
  }
#endif
  const uint8_t r = init_ok ? 0 : 255;
  const uint8_t g = init_ok ? 255 : 0;

  ESP_LOGI(TAG, "初始化状态灯：%s（保持 10s → 闪烁 5s → 熄灭）",
           init_ok ? "绿" : "红");

  (void)ws2812_set_color_brightness(r, g, 0, WS2812_LED_BRIGHTNESS);
  vTaskDelay(pdMS_TO_TICKS(WS2812_LED_HOLD_MS));

  const int blinks =
      (int)(WS2812_LED_BLINK_MS / (2 * WS2812_LED_BLINK_HALF_MS));
  for (int i = 0; i < blinks; i++) {
    (void)ws2812_set_color_brightness(r, g, 0, WS2812_LED_BRIGHTNESS);
    vTaskDelay(pdMS_TO_TICKS(WS2812_LED_BLINK_HALF_MS));
    (void)ws2812_clear();
    vTaskDelay(pdMS_TO_TICKS(WS2812_LED_BLINK_HALF_MS));
  }
  (void)ws2812_clear();
}
#else
void boot_flow_led_begin(void) {}
void boot_flow_led_finish(bool init_ok) { (void)init_ok; }
#endif /* APP_WS2812_BOOT_LED */

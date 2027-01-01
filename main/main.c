/* ── LVGL 官方 benchmark 开关（P3-2：声明必须在 include 区**之前**）──
   1 = 跑 LVGL 官方 demos/benchmark：16 个场景、scene_time 合计约 71 秒，
       实测 1.5~2.5 分钟跑完；结束后屏幕停留在汇总表格。
       与 APP_RUN_IMU_GUI 互斥：两者都要接管显示，只能开一个。
   值可由 main/CMakeLists.txt 覆盖：idf.py -DAPP_RUN_LVGL_BENCHMARK=1 build
   （未传时下面兜底为 0 ⇒ lv_demo_benchmark.h 整段不参与编译）。 */
#ifndef APP_RUN_LVGL_BENCHMARK
#define APP_RUN_LVGL_BENCHMARK 0
#endif

/* ── ③ EC11 测试屏开关（2026-11-13 起不再控制输入服务）──────────────────
   值由 main/CMakeLists.txt 覆盖：idf.py -DAPP_EC11_TEST=1 build
   🔴 2026-11-13：EC11 采集层（ec11_probe）与 LVGL 桥接（ec11_indev）已改为
      **无条件常驻**，默认构建也运行，只是焦点组为空 ⇒ 现有交互零变化。
      本开关现在只决定「是否建 ③ 测试屏 / 是否消费 SW 语义事件做切屏」。
   两种构建里外接按键模块(GPIO4)都照常初始化，②↔③ 翻页保持可用。 */
#ifndef APP_EC11_TEST
#define APP_EC11_TEST 0
#endif

#include "WS2812_led.h"
#include "bmp280.h"
#include "boot_flow.h"
#include "button_ctl.h"
#include "ec11_probe.h" /* 常驻输入服务：无条件 include */
#include "goose_ec11_bridge.h" /* Goose 旁路解码（观察用） */
#include "lora_probe.h" /* ④ LoRa 自检：无条件 include，OFF 为空 stub */
#include "lora_shadow.h" /* M8-1.5 Blood LoRa 影子旁路（APP_LORA_SHADOW=0 为空 stub） */
#include "diag.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "errlog.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_psram.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gui.h"
#include "gui_draw.h" /* 【第四梯队】gui_clampf()（全工程唯一的钳位实现） */
#include "gyro_tempcal.h"
#include "heartbeat.h"
#include "i2cdev.h"
#include "imu_source.h"
#include "lcd.h"
#include "lcd_test.h"
#include "led_strip.h"
#include "lsm6ds3.h"
#include "lsm6ds3_reg.h"
#include "mqtt_report.h"
#if APP_RUN_LVGL_BENCHMARK
#include "lv_demo_benchmark.h"
#endif
#include "lvgl.h"
#include "password.h"
#include "sensor_app.h" /* 【P4-1】sensor_app_start()：传感器/GUI 主循环链 */
#include "sensor_drivers.h"
#include "ringlog.h"
#include "time_sync.h"
#include "twdt.h"
#include "wifi.h"
#include <driver/usb_serial_jtag.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 【P4-1】include 区**有意未裁剪** —— 这是刻意的取舍，不是漏做。
   搬走传感器/GUI 链后，下面 12 个头文件在本文件里已**没有真实调用点**，
   只剩注释里的提及（判据 = 剥掉注释与字符串后检索该头文件的代表性符号）：
     bmp280.h · driver/spi_master.h · esp_random.h · esp_system.h · gui_draw.h ·
     gyro_tempcal.h · i2cdev.h · imu_source.h · lsm6ds3.h · lsm6ds3_reg.h ·
     sensor_drivers.h · math.h
   改前的对应计数分别是 9/5/1/1/1/8/1/10/23/12/36/4 —— 正是被搬走那条链在用。
   复核脚本：`.workbuddy/p4ref/check_stale_includes.py`（可复跑）。

   为什么不顺手删：删 include **不是"纯搬移"** —— 它需要逐个头文件核对传递
   依赖（某个类型可能只在被包含者内部用到），属于**本次等价性判据覆盖不到**
   的改动。本批的目标是"把东西搬走、行为一字不变"，因此一律保留；要裁剪另立
   一批，届时判据是"删掉后编译通过 + 功能回归"。

   🔴 与项目既有陷阱同源：**「未删 ≠ 还在用」** —— 别拿"include 还在"当作
      "这条链还在 main.c 里"的证据；也别拿本文件的行数当封装度证据。
      （同理：上面 `I2C_MASTER_*` / `AHT20_ADDRRES` / `BMP280_ADDRRES` 三个宏
        在 P4-1 **之前**就已无人引用，属于历史死宏，与本批无关。） */

static const char *TAG = "MAIN";
static const char *TAG1 = "USB_SERIAL_JTAG";
static const char *TAG2 = "PSRAM";
static const char *TAG3 = "BUTTON";

#define I2C_MASTER_SCL_IO GPIO_NUM_3 /*!< GPIO number for I2C master clock */
#define I2C_MASTER_SDA_IO GPIO_NUM_9 /*!< GPIO number for I2C master data  */
#define I2C_MASTER_NUM I2C_NUM_0     /*!< I2C port number for master dev */
#define I2C_MASTER_FREQ_HZ 100000    /*!< I2C master clock frequency */

#define AHT20_ADDRRES 0x38
#define BMP280_ADDRRES 0x77

#define PIN_BUTTON GPIO_NUM_4

#define buffer_jtag_size 1024

// --- 任务栈大小 ---
#define WIFI_TASK_STACK_SIZE 4096

// --- 上电测试开关（0 = 跳过该步骤） ---
/* 1 = 上电先跑 lcd_test_*（纯色 + 彩条，约 3 秒），顺带肉眼确认方向与颜色顺序。
   注意：自检与 LVGL 共用 panel IO 的 on_color_trans_done 回调，
   必须在 gui_init()（内部调用 lvgl_port_add_disp）之前跑完，之后不能再调
   lcd_test_*。跑 GUI 时保持 0。 */
#define APP_LCD_SELF_TEST 0

/* LVGL 官方 benchmark 开关已提前到 include 区之前（P3-2）——它必须早于
   `#include "lv_demo_benchmark.h"` 才能把那个 include 整段条件化。
   要打开就用 `idf.py -DAPP_RUN_LVGL_BENCHMARK=1 build`，不要在这里改。 */

/* 1 = GUI 主线：LVGL 9.5 陀螺仪姿态仪（gui.c）+ LSM6DS3/AHT20/BMP280 数据刷新。
   LSM6DS3 的取数路径有两条，由 `sensor_app.h` 的 APP_IMU_FIFO_SOURCE 选择
   （【P4-1】该开关随实现搬到了 sensor_app ——"开关跟实现走"，与
   WIFI_RECONNECT_DRILL 定义在 wifi.h 同一套约定）：
     · FIFO 路径（默认）：硬件 FIFO 100 Hz 自动灌 → GPIO46 INT1 水印中断
       → imu_source 任务批量读出 → 主循环只读内存（零 SPI）；
     · 直读路径（回退）：主循环每拍 lsm6ds3_read_all() 一次 14 B SPI 事务。 */
#define APP_RUN_IMU_GUI 1

/* 温漂状态行的串口打印周期（拍数，20 拍 = 1s）。此前是死宏（定义了从未使用），
   【P4-1】随其唯一相关的实现（1 Hz 汇聚行）搬到 `main/sensor_app.h`。 */

/* ── 开机引导页（初始化进度）──────────────────────────────────────────────
   1 = 上电先显示引导页：IMU 初始化/零偏校准 与 WiFi 连接/NTP 授时
   **并行**推进， 进度条走完（或 APP_BOOT_MAX_MS 兜底超时）后淡入姿态仪主界面；
   0 = 回退开关：不做引导页，直接进主界面（gui_init() 建好的引导页立刻切走）。
   进度模型：两个耗时环节各占 50%，由各自任务上报自己那半边 0..100，
   app_main 加权汇总 + 动画下限 + 兜底超时。 */
#define APP_BOOT_SCREEN 1
#define APP_BOOT_MIN_MS 2000 /* 引导页最短显示时间，避免一闪而过 */
#define APP_BOOT_MAX_MS 16000 /* 最长：WiFi 连接 10s + NTP 授时 5s + 余量 */

/* ── P3 panic 演练开关（默认 0 = 不编译进固件）────────────────────────────
   1 = app_main 在引导流程结束后（再等 APP_PANIC_DRILL_DELAY_MS）人为制造一次
       panic（空指针写 ⇒ StoreProhibited），用来实测两件 P3 待验证的事：
         ① `ESP_DEBUG_OCDAWARE=y` 时 panic 是否**停住 CPU**（而不是直接重启）；
         ② halt 期间看门狗/复位源会不会把芯片拉回（AGENT/agents.md 规则 14）。
   演练时先起 OpenOCD（不要 -c reset，避免清掉现场）再 attach GDB 看 backtrace；
   复位（RST 键或重新烧录）即恢复。证据记录见 debug/README.md「P3 panic 演练」。
 */
#define APP_PANIC_DRILL 0
#define APP_PANIC_DRILL_DELAY_MS                                               \
  3000 /* 引导页走完后 3s，便于先抓完整启动日志 */

/* ── WS2812 板载灯（GPIO48）初始化状态指示（main.c 末尾 to-do 第 3 条）────
   时序：引导阶段（进度条进行中）= **黄色**；
        初始化结束按结果着色：成功 **绿色** / 失败 **红色**；
        结果色**保持 10 s** → **闪烁 5 s** → **熄灭**。

   实现位置：begin 在 app_main 开头、finish 在 app_main 末尾（vTaskDelete 之前）。
   ⚠️ finish 是**阻塞**实现（共 15 s）。这是刻意的：此刻 app_main 已完成全部
      编排、三个常驻任务都在跑，阻塞它不影响任何业务任务，也无需为此新增任务。
      若将来 app_main 末尾要加别的东西，注意别把它排在 finish 之后。

   亮度取 40/255：板上 LED 在全亮下很刺眼，且这是"状态指示"不是照明。
   阈值/时序来自 to-do 原文，不要自行缩短。 */
#define APP_WS2812_BOOT_LED 1
#define WS2812_LED_BRIGHTNESS 40
#define WS2812_LED_HOLD_MS 10000   /* 结果色保持时长 */
#define WS2812_LED_BLINK_MS 5000   /* 闪烁总时长 */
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
      只收 `TASK_WDT` 会把一部分 TWDT 饥饿漏判（本文件前面 APP_TWDT_STARVE_DRILL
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
#define APP_WS2812_CRASH_LED 1 /* 0 = 关闭崩溃红灯（完全退回原行为） */
#define WS2812_CRASH_PULSE_MS                                                  \
  1500 /* 慢脉冲半周期（亮 1500ms / 灭 1500ms） */
#define WS2812_CRASH_CYCLES 5 /* 5 个周期 = 15s，与正常结果灯总时长等长 */

/* ── P1-5 R7 重连状态机演练（默认 0 = 不编译进固件）──────────────────────
   目的：验证 `wifi.c` 新增的断线重连状态机 —— 退避升级、恢复归零、
        连接看门狗、日志节流。

   开关定义在 **wifi.h**（不是这里！），因为实现侧 wifi.c 与触发侧 main.c
   必须共用同一份真相。与上面两个演练开关同一套纪律：
     · 默认 0；· 验收后必须改回 0 并重新烧录；· 最终固件里不得存在演练路径。

   模式 1 = 开机 30s 后强制断开一次 ⇒ 走「断开 → BACKOFF → 重连成功 → 归零」
   模式 2 = 用不存在的 SSID 启动 ⇒ 走退避逐级升级与日志节流（正常配网走不到）

   ⚠️ 与 APP_TWDT_STARVE_DRILL 的关键差别：本演练**不会导致复位**，
      所以门闩用普通 static 变量即可（不需要 RTC_NOINIT）。 */

#if APP_RUN_LVGL_BENCHMARK
static lv_display_t *s_lvgl_display = NULL;
#endif

#if APP_RUN_LVGL_BENCHMARK

static void lvgl_benchmark_end_cb(const lv_demo_benchmark_summary_t *summary) {
  const int32_t scene_cnt =
      (summary->valid_scene_cnt > 0) ? summary->valid_scene_cnt : 1;

  /* 口径说明（与屏幕上汇总表格一致）：
     summary->total_* 是“各场景平均值之和”，除以场景数才是全屏均值。 */
  ESP_LOGI(TAG,
           "LVGL benchmark finished: scenes=%d 均值 FPS=%d CPU=%d%% render=%d "
           "ms flush=%d ms",
           (int)summary->valid_scene_cnt,
           (int)(summary->total_avg_fps / scene_cnt),
           (int)(summary->total_avg_cpu / scene_cnt),
           (int)(summary->total_avg_render_time / scene_cnt),
           (int)(summary->total_avg_flush_time / scene_cnt));

  for (int i = 0; i < summary->valid_scene_cnt; ++i) {
    const lv_demo_benchmark_scene_dsc_t *scene = &summary->scenes[i];
    /* scenes[i].*_avg 是各次采样的累加值，除以采样次数 n 才是该场景均值 */
    const uint32_t n =
        (scene->measurement_cnt > 0) ? scene->measurement_cnt : 1;
    ESP_LOGI(TAG,
             "LVGL scene[%d] %s: FPS=%lu CPU=%lu%% render=%lu ms flush=%lu ms "
             "(n=%lu)",
             i, scene->name, (unsigned long)(scene->fps_avg / n),
             (unsigned long)(scene->cpu_avg_usage / n),
             (unsigned long)(scene->render_avg_time / n),
             (unsigned long)(scene->flush_avg_time / n), (unsigned long)n);
  }

  // The benchmark clears the active scene before invoking a custom end
  // callback. Display the summary table so the LCD is not left blank.
  lv_demo_benchmark_summary_display(summary);
}

static void lvgl_benchmark_init(void) {
  const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
  ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

  const lvgl_port_display_cfg_t display_cfg = {
      .io_handle = lcd_get_io(),
      .panel_handle = lcd_get_panel(),
      // esp_lvgl_port 的 buffer_size 单位是“像素”（内部再乘颜色字节数），
      // 并且必须与 lcd.c 里的 SPI max_transfer_sz 保持同一个分块大小。
      .buffer_size = LCD_H_RES * LCD_DRAW_BUFF_LINES,
      .double_buffer = true,
      .hres = LCD_H_RES,
      .vres = LCD_V_RES,
      .monochrome = false,
      .color_format = LV_COLOR_FORMAT_RGB565,
      .rotation =
          {
              .swap_xy = LCD_SWAP_XY,
              .mirror_x = LCD_MIRROR_X,
              .mirror_y = LCD_MIRROR_Y,
          },
      .flags =
          {
              .buff_dma = true,
              .swap_bytes = true,
          },
  };

  s_lvgl_display = lvgl_port_add_disp(&display_cfg);
  assert(s_lvgl_display != NULL);

  ESP_LOGI(TAG,
           "LVGL benchmark 启动: %dx%d, swap_xy=%d, mirror_x=%d, mirror_y=%d, "
           "draw_buf=%d px/块(%u B) x 2 缓冲, 共 16 个场景",
           LCD_H_RES, LCD_V_RES, (int)LCD_SWAP_XY, (int)LCD_MIRROR_X,
           (int)LCD_MIRROR_Y, (int)(LCD_H_RES * LCD_DRAW_BUFF_LINES),
           (unsigned)(LCD_H_RES * LCD_DRAW_BUFF_LINES * sizeof(uint16_t)));

  /* 超时故意不用 0：LVGL 任务刚启动时会偶发抢不到锁，那样会静默什么都跑不起来。
   */
  if (!lvgl_port_lock(1000)) {
    ESP_LOGE(TAG, "LVGL benchmark: 等待 LVGL 锁超时，benchmark 未启动");
    return;
  }
  lv_demo_benchmark_set_end_cb(lvgl_benchmark_end_cb);
  lv_demo_benchmark();
  lvgl_port_unlock();
}

#endif /* APP_RUN_LVGL_BENCHMARK */

/* 【阶段 2】time_sync 分片等待的回调（只由 wifi_task 传入）：
   喂狗之外顺便驱动一次 Wi-Fi 状态机。wifi_task 同时是 Wi-Fi 状态所有者，
   等待 NTP 的 3~5s 期间若不 tick，队列里的 DISCONNECTED / GOT_IP / 外部命令
   都得不到处理（TWDT 正常 ≠ 状态机在推进，2026-12-30 审计 P2-2）。
   回调在调用者任务（wifi_task）上下文执行，不引入新任务/新锁。 */
static void wifi_twdt_feed_cb(void) {
  twdt_feed("wifi");
  wifi_reconnect_tick();
}

/* 【锚点 A3】WiFi 连接 + NTP 授时（与 IMU 环节并行，占引导进度另一半 50%）。
   调试断点：debug/bp_boot_flow.gdb（本函数连接判定 + wifi.c 事件分支）。 */
static void wifi_task(void *pvParameters) {
  ESP_LOGI(TAG, "WiFi task started on core %d", xPortGetCoreID());

  boot_flow_report(BOOT_PART_WIFI, 10, "正在初始化 WiFi");
  esp_err_t wifi_ret;
#if WIFI_RECONNECT_DRILL == 2
  /* 【P1-5 演练模式 2】故意的错误 SSID。驱动会持续回 NO_AP_FOUND(201)，
     于是"连续失败次数"一路增长，退避走满 500→1000→…→30000 ms 并触发
     日志节流。正常配网时这些分支根本走不到，只能这样验证。 */
  ESP_LOGW(TAG, "【P1-5 演练】改用不存在的 SSID 启动：no_such_ap_p15");
  wifi_ret = wifi_init("no_such_ap_p15", password, NULL);
#else
  wifi_ret = wifi_init(ssid, password, NULL);
#endif

  bool wifi_ok = false;
  if (wifi_ret == ESP_OK) {
    /* ── 连接中（上限 10s）──
       这里不用 wifi_wait_connected_timeout()：改成 100ms 轮询，连接过程中
       也能把引导进度从 40% 慢慢抬到 70%，避免进度条在“正在连”阶段完全停住。

       ⚠️【阶段 2】本任务已订阅 TWDT（超时 5s）。这个循环总长 10s，
          所以**必须**在每次迭代喂狗，否则连接慢的时候（例如需要重试
          DHCP）会直接误报。100ms 粒度相对 5s 有 50 倍余量。 */
    boot_flow_report(BOOT_PART_WIFI, 40, "正在连接 WiFi");
    for (int i = 0; i < 100; i++) { /* 100 × 100ms = 10s，与原超时一致 */
      if (wifi_is_connected()) {
        wifi_ok = true;
        break;
      }
      boot_flow_report(BOOT_PART_WIFI, (uint8_t)(40 + (i * 30) / 100), NULL);
      twdt_feed("wifi"); /* 本阶段唯一会长时间等待的循环：每 100ms 喂一次 */
      /* 【P1-5】重连状态机时钟（引导期分支）：wifi.c 自己不再在断开事件里
         无条件重连，改由这里驱动。引导期也驱动的好处是"首次连接就失败"
         （例如路由器比板子晚起来）时能在这 10s 内按退避重试，而不必等到
         保活循环才开始重连。 */
      wifi_reconnect_tick();
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  } else {
    /* 初始化失败：明确降级为"无网络"，不进入连接等待/授时；传感器、
       显示、日志等其余功能照常运行（2026-12-30 审计 P2-3）。 */
    ESP_LOGE(TAG, "WiFi 初始化失败(%s)：进入无网络降级，其余功能继续",
             esp_err_to_name(wifi_ret));
    errlog_add('E', TAG, "WiFi 初始化失败(%s)：无网络降级",
               esp_err_to_name(wifi_ret));
  }

  if (wifi_ok) {
    printf("WiFi连接成功\n");
    /* 引导页结论行：中文短句（18 号字一行放不下 "WiFi连接成功！+ IP"），
       IP 另起一行（拿不到时退化成"获取中"并整行红字），两行同时进串口日志 */
    char ip_buf[16];
    const bool got_ip = wifi_get_ip_str(ip_buf, sizeof(ip_buf));
    boot_flow_log_line("WiFi连接成功！", true);
    char ip_line[40];
    snprintf(ip_line, sizeof(ip_line), "IP地址 %s", got_ip ? ip_buf : "获取中");
    boot_flow_log_line(ip_line, got_ip);
    /* ── 阿里 NTP 授时（拿到 IP 之后才能解析域名）──
       5s 超时：DNS 失败 / 无外网都会走到失败分支，只影响右上角时间
       （显示 --:--），不影响其它功能。

       ⚠️【阶段 2】原来用的 time_sync_wait(5000) 内部一口气阻塞 5s，
          正好等于 TWDT 超时值 ⇒ 必然误报。改用分片版本：每 500ms
          喂一次狗，总超时仍是 5s，对外行为不变。 */
    boot_flow_report(BOOT_PART_WIFI, 85, "正在同步网络时间");
    if (time_sync_start() != ESP_OK ||
        time_sync_wait_feeding(5000, 500, wifi_twdt_feed_cb) != ESP_OK) {
      boot_flow_report(BOOT_PART_WIFI, 100, "时间同步失败");
      boot_flow_log_line("NTP时间同步失败！", false);
    } else if (time_sync_synced_this_boot()) {
      /* 本次**真的**与网络校过时（SNTP 回调已到）⇒ 才敢写"同步完成"。 */
      boot_flow_report(BOOT_PART_WIFI, 100, "时间同步完成");
      boot_flow_log_line("NTP时间同步完成！", true);
      /* 【阶段 2b】L3 心跳：无线链路关口（引导阶段）。
         条件是"WiFi 已连上 + 本次已成功授时"**两件事都成立**。
         只连上不算健康 —— 本产品右上角要显示北京时间。 */
      heartbeat_feed(HB_WIFI_LINK);
    } else {
      /* 时间可用、但**不是本次取的**：来自 RTC 跨复位保留值
         （time_sync_wait_feeding 因此会在 10ms 内就返回，见 time_sync.h）。
         🔴 这里绝不能写"NTP时间同步完成"，更不能喂 HB_WIFI_LINK ——
            那正是本项目最警惕的"假活"：NTP 实际不可达时，屏上显示的是 RTC
            用内部 RC 振荡器推算的、已在漂移的时间，而心跳说一切正常。
         结论行如实写"沿用上次校准值"；心跳交给稳态循环，等 SNTP 真的回来
         （实测通常 1s 内）再喂。 */
      boot_flow_report(BOOT_PART_WIFI, 100, "时间已就绪");
      boot_flow_log_line("时间沿用上次校准值", true);
    }
  } else if (wifi_ret == ESP_OK) {
    printf("WiFi连接失败（超时），程序继续运行\n");
    boot_flow_report(BOOT_PART_WIFI, 100, "WiFi 连接超时");
    boot_flow_log_line("WiFi连接失败！", false);
  } else {
    printf("WiFi初始化失败，进入无网络降级运行\n");
    boot_flow_report(BOOT_PART_WIFI, 100, "WiFi 初始化失败");
    boot_flow_log_line("WiFi初始化失败！", false);
  }

  /* WiFi 连接后任务只做保活（断线重连由 wifi.c 事件处理器自动完成）；
     若本次开机授时失败（例如路由器比板子晚起来），每 10s 补一次，最多 12 次
     （2 分钟，避免长期离线时无限重试刷日志/耗电）。

     ⚠️ 【阶段 2】本任务已订阅 TWDT（超时 5s），所以原来那种整段
        vTaskDelay(10000) 是**不能**再用的 —— 那样每次都会静默 10s 不喂狗，
        必然误报。改为把 10s 等待切成 20 × 500ms，每片喂一次狗：
        喂狗间隔 500ms，相对 5s 超时有 10 倍余量。业务语义完全不变
        （补授时的触发条件仍是"累计 10s 到点"且最多 12 次）。 */
  uint32_t resync_try = 0;
  uint32_t idle_slices = 0; /* 累计的 500ms 片数，满 20 片 = 10s */
  /* 上次见到的 WiFi 连接代次。进入稳态时先取一次当前值：引导期已经校过时，
     首次连接不该再触发一次"重连补校时"（那会白跑一个 NTP 往返）。 */
  uint32_t last_conn_gen = wifi_get_connect_generation();
  while (1) {
    twdt_feed("wifi");
    vTaskDelay(pdMS_TO_TICKS(500));

#if WIFI_RECONNECT_DRILL == 1
    /* 【P1-5 演练模式 1】开机 30s 后强制断开一次（门闩保证只注入一次）。
       门闩用普通 static 即可：本演练**不引发复位**，不存在重启循环风险
       （这与 P0-1 必须用 RTC_NOINIT 门闩的情形不同）。 */
    static bool s_p15_dropped = false;
    if (!s_p15_dropped && esp_timer_get_time() >= 30000LL * 1000) {
      s_p15_dropped = true;
      ESP_LOGW(TAG, "【P1-5 演练】强制断开（验证退避重连恢复路径）");
      wifi_drill_force_drop();
    }
#endif

    /* 【P1-5】重连状态机时钟（稳态分支）：500ms 一跳，与最短退避(500ms)
       同量级 ⇒ 退避到点后最多晚 500ms 发起重连，对"恢复联网"这个秒级
       目标完全够用，且不引入任何新任务/定时器。 */
    wifi_reconnect_tick();

    /* 【本批新增】WiFi 重连（重新拿到 IP）后立即补一次 NTP 校时。
       边沿判据用"连接代次"而不是 wifi_is_connected() 的布尔值：布尔区分不了
       "一直连着"与"断过一次又连上"。
       为什么必须主动补：lwIP 在**成功**收到响应后，下一次轮询要等
       CONFIG_LWIP_SNTP_UPDATE_DELAY（本工程 3600000 ms = 1 小时）
       ⇒ 断线超过 1 小时再重连时，时间最长要 1 小时才被校正；而重连本身
       意味着 IP / DNS / 链路都可能变了。time_sync_restart() 会复位"本次已
       校时"标记并用官方 restart 语义立刻重发请求（见 time_sync.h）。
       等待上限 3s：实测一次局域网到公网 NTP 往返约 1.1s，够用；NTP 不可达时
       也不会长时间拖住本任务（片间喂狗，TWDT 无风险）。 */
    const uint32_t conn_gen = wifi_get_connect_generation();
    if (conn_gen != last_conn_gen) {
      last_conn_gen = conn_gen;
      if (time_sync_restart() == ESP_OK) {
        (void)time_sync_wait_net_sync(3000, 500, wifi_twdt_feed_cb);
      }
    }

    if (++idle_slices < 20u) {
      continue;
    }
    idle_slices = 0; /* 每满 10s 检查一次，与改动前的节奏一致 */

    /* 【阶段 2b】L3 心跳：无线链路关口（稳态）。
       语义 = "WiFi 已连接 且 **本次已成功授时**"，两条都必须成立。

       为什么必须两条都成立才喂：
         这正是本项目最典型的"假活"——WiFi 掉线后 wifi.c 的事件处理器
         会自动重连，任务在转、在喂狗（阶段 2a 无告警），但 SNTP 再也
         没成功过。冷启动时表现为屏幕右上角永远 --:--；**复位后更隐蔽**：
         系统时间被 RTC 计时器保留，界面显示着一个正在漂移的时间，看起来
         一切正常。只有把业务判据绑进来才抓得住。

       🔴 判据必须是 time_sync_synced_this_boot()（本次真的联网取过时），
          **不能**用 time_sync_valid()：后者含 RTC 跨复位保留值，复位后
          恒为真 ⇒ 心跳等于没判。修前正是如此，实测证据：
            (6541) HEARTBEAT hb_wifi_link 0 → 1   ← 被喂
            (7671) TIME: 时间同步成功               ← 真正联网校时在此刻才发生
          即心跳比真实校时早了 1130 ms。

       超时 120s 的用意：给足未配网/路由器慢/断线后重连的容忍度；
       但"连续 2 分钟既连不上又校不了时"就必须报。 */
    if (wifi_is_connected() && time_sync_synced_this_boot()) {
      heartbeat_feed(HB_WIFI_LINK);
    }

    /* 补授时：本次启动还没成功校过时（含"时间沿用 RTC 保留值、而 NTP 实际
       不可达"这一修前永不触发的情形）⇒ 每 10s 等一段，最多 12 次（2 分钟）。
       🔴 这里**只等，不重启 SNTP**。实测依据：lwIP 自己的重试节奏是
          SNTP_RETRY_TIMEOUT = 15s 一次，而 esp_netif_sntp_start() 内部的
          sntp_stop() 会 sys_untimeout(sntp_request)，把已排好的重试**取消
          并重新计时** —— 实测每 10s 重启一次，等于把 lwIP 的 15s 等待反复
          清零，成功时刻从 20.9s 被推到了 30.9s（迟 10s）。
          需要"重启 SNTP"的场景只有一个：WiFi 重连导致链路变了（见上面稳态
          循环开头的连接代次边沿检测）—— 那里 IP 可能已变，重启才有意义。 */
    if (!time_sync_synced_this_boot() && wifi_is_connected() &&
        resync_try < 12u) {
      resync_try++;
      ESP_LOGI(TAG, "补一次 NTP 授时（第 %u/12 次）", (unsigned)resync_try);
      /* 分片等待（500ms 一片、片间喂狗），等的是**真的网络校时** ——
         不能用 time_sync_wait_feeding()：它只要"时间可用"就返回，
         复位后 10ms 即返回，根本等不到网络。
         若 SNTP 从未启动成功（s_started 假），本调用立即返回
         ESP_ERR_INVALID_STATE，不会白等。 */
      const esp_err_t sync_ret =
          time_sync_wait_net_sync(5000, 500, wifi_twdt_feed_cb);
      /* 【阶段 2b】补授时成功立刻喂心跳：否则要等下一个 10s 片才恢复，
         白白多等一拍（超时预算足够，但没必要）。 */
      if (sync_ret == ESP_OK && wifi_is_connected()) {
        heartbeat_feed(HB_WIFI_LINK);
      }
    }
  }
}

static void usb_serial_jtag_task(void *pvParameters) {
  ESP_LOGI(TAG1, "USB_SERIAL_JTAG task started on core %d", xPortGetCoreID());

  // 初始化 USB_SERIAL_JTAG 驱动
  usb_serial_jtag_driver_config_t usb_serial_jtag_config = {
      .rx_buffer_size = buffer_jtag_size,
      .tx_buffer_size = buffer_jtag_size,
  };

  esp_err_t ret = usb_serial_jtag_driver_install(&usb_serial_jtag_config);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG1, "USB_SERIAL_JTAG driver install failed: %s",
             esp_err_to_name(ret));
    errlog_add('E', TAG1, "USB_SERIAL_JTAG driver install failed: %s",
               esp_err_to_name(ret));
    vTaskDelete(NULL);
    return;
  }

  // 读取数据并回显到 USB_SERIAL_JTAG
  char buffer[buffer_jtag_size];
  while (1) {
    /* 【阶段 2】读超时从 portMAX_DELAY 改成 200ms。
       原因（已实测）：portMAX_DELAY 会让本任务在无数据时**无限期**停在
       读接口里，主循环永远回不到下面那行 twdt_feed() ⇒ 本任务已订阅 TWDT
       后会以 5s 为周期稳定误报
         "task_wdt: - usb_serial_jtag (CPU 1) ... did not reset the watchdog"。
       改成有界超时后，每 ≤200ms 必回到循环体喂一次狗（相对 5s 超时 25 倍
       余量），同时"无数据时返回 0"的路径本来就有处理，业务行为不变。
       这也正是 ESP-IDF 官方对"被监控任务"的建议：在循环中使用带超时的
       阻塞接口，而不是无限期阻塞。 */
    int bytes_read =
        usb_serial_jtag_read_bytes(buffer, sizeof(buffer), pdMS_TO_TICKS(200));
    if (bytes_read > 0) {
      // 将接收到的数据回显到 USB_SERIAL_JTAG
      usb_serial_jtag_write_bytes(buffer, bytes_read, pdMS_TO_TICKS(100));
    } else if (bytes_read < 0) {
      ESP_LOGE(TAG1, "USB_SERIAL_JTAG read error: %d", bytes_read);
      /* 【本批埋点】这条之后循环 `break` ⇒ 任务结束、**此后本任务的 TWDT
         喂狗与 ringlog/errlog 吐盘同时停止**。是本文件最严重的一类失败，
         必须留档（也正因为它 break，天然只会记一次，无需降频）。 */
      errlog_add('E', TAG1, "USB_SERIAL_JTAG read error: %d（USB 任务退出）",
                 bytes_read);
      break;
    }
    /* 【阶段 2】喂 TWDT：无论本拍有没有读到数据都会执行到，
       保证"任务在跑就一定有喂狗"，把误报彻底消掉。 */
    twdt_feed("usb");

    /* 【阶段 0.5】日志环形缓冲的折返点 + 有条件吐盘。
       放这里的三条理由：
         1) 本循环周期 10 ms，是本工程**最频繁**的既有节拍 ⇒ 折返检查
            （阈值 2000 ms，200 倍余量）不可能因调度抖动误触发。
         2) 本任务**本来就在管 USB 串口**，吐盘走同一条通道，语义自洽；
            没插 USB 时 usb_serial_jtag_write_bytes 直接丢弃并立即返回，
            开销极低（不存在"没插线就卡住"的路径）。
         3) 不新增任务 —— 符合项目"只增不改、不动任务架构"的红线。
       注意：本调用在 twdt_feed **之后**。即便 ringlog 内部出现异常，
       喂狗已经先完成了 ⇒ 结构上不可能演变成 TWDT 误报。 */
    ringlog_pump();

    /* 【本批】错误档案："有新错误就吐一次串口"。
       同样放在 twdt_feed **之后**（见上面 1802 行），因此即便本模块内部
       出现异常，喂狗也已经先完成了 ⇒ 结构上不可能演变成 TWDT 误报。
       稳态（自上次调用以来没有新错误）**立即返回**，不碰串口。
       注意它是**另一条游标**：插线看过一遍不会吃掉"尚未上报"的额度。 */
    errlog_pump();

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

/*
 * 【已迁移】原 LSM6DS3 FIFO 任务（lsm6ds3_fifo()）实现在此，约 150 行，
 * 因与主循环抢 SPI 且缺乏发布机制，长期处于注释状态。
 *
 * 现已由独立组件 components/imu_source/ 正式实现，设计见其头文件：
 *   · 硬件 FIFO 100 Hz 自动灌 → GPIO46 INT1 水印中断 → 任务批量读出
 *     → 无锁环形缓冲发布 → **主循环零 SPI**；
 *   · SPI 事务从 20 次/s 小事务降到 2 次/s 大事务（水印 50 帧 @100 Hz）；
 *   · 含溢出/读错/水位统计，可观测；
 *   · 启动失败自动回退直读（见 s_imu_fifo_ready）。
 *
 * 保留本空位只为标记迁移历史，不再放代码 —— 想改 FIFO 行为请改
 * components/imu_source/imu_source.c，不要在这里恢复旧实现：
 * 旧实现有几个已确认的问题（读太慢不重配置、溢出后静默丢帧、
 * 每 100 帧才打印一次导致观测粒度粗）。
 */

#if APP_PANIC_DRILL
/** P3 panic 演练：写空指针 ⇒ StoreProhibited ⇒ panic handler（当前核心）。
    noinline 让 PC 落在本函数内部，GDB 里 `bt` 一眼能看出是演练触发的。 */
static void __attribute__((noinline)) panic_drill_null_write(void) {
  ESP_LOGE(TAG, "P3 演练：人为制造 panic（空指针写）");
  volatile int *null_ptr = (volatile int *)0;
  *null_ptr = 0x5A5A5A5A; /* 触发 StoreProhibited 异常 */
}
#endif /* APP_PANIC_DRILL */

/* 注：原先这里有一个 button_event_cb()（把 8 种按键事件逐个 ESP_LOGI）。
   现已随按键初始化一并收进 components/button_ctl/：
     · 转发动作在 button_ctl.c 的 forward_cb()，只做队列投递，不刷日志；
     · 事件文案统一由 button_ctl_event_name() 提供，避免两处各写一份中文字表
       （那份字表还要同步进字体子集，见 tools/make_boot_font.py）。
   主循环若需要按键事件，调 button_ctl_poll_event() 在本任务里安全处理。 */

/* LVGL 自定义分配器的链接锚点（实现在 main/lvgl_mem_psram.c）。
   🔴 为什么需要它：本工程的链接行里 lvgl 静态库出现两次（main 的依赖一次、
   esp_lvgl_port 的依赖又一次），而 `lv_mem.c.obj` 是第二次扫描时才被拉进来的。
   那时 libmain.a 已经扫完 ⇒ 分配器的 5 个 `lv_*_core` 符号悬空（实测
   `undefined reference to lv_mem_init` 链接失败）。从这一行显式引用同一
   .obj 里的函数，让它在扫描 libmain.a 时就被拉入。 */
void lvgl_mem_psram_anchor(void);

void app_main(void) {
  ESP_LOGI(TAG, "app_main starting, creating tasks...");
  lvgl_mem_psram_anchor();

  /* 【P0-2】WS2812 状态灯进入"初始化中"（黄色）。放在最早，
     这样从开机到引导页走完的整段都有灯光指示。LED 起不来不影响主流程。 */
  boot_flow_led_begin();

  /* 【阶段 0 观测】最早调用：初始化 RTC 黑匣子 + 打印重启原因。
     放在最前面是为了让启动次数在任何后续初始化失败（abort）之前就已累加，
     这样排查"反复重启"类问题时计数是准的。纯只读采样，零侵入。 */
  diag_early_boot();

  /* 时区尽早装上：数字复位保留 RTC/系统时间，若不先设 TZ，
     开机最初几十毫秒里的时间会按 UTC 显示（差 8 小时）。 */
  time_sync_apply_tz();
  // ── 屏幕：esp_lcd_ili9341 (^2.1.0) 初始化 + 官方 test_apps 同款自检 ──
  /* 🔴 【P0-2 修复】这里**不能**用 ESP_ERROR_CHECK。三条理由：
     ① LCD 是**外部可插拔部件**（排线/杜邦线），接触不良是这类板子最高频的
        现场故障，比任何软件缺陷都常见；
     ② `lcd_init()` 内部本就写了完整错误返回 + `ESP_GOTO_ON_ERROR` + `err:`
        资源清理（见 lcd.c 末尾），外面再套一层 ESP_ERROR_CHECK 等于把这条
        精心设计的错误路径整条废掉 —— 是调用方废掉了被调用方的错误处理；
     ③ ESP_ERROR_CHECK 失败的后果是 `abort()` ⇒ 芯片复位 ⇒ 再失败 ⇒
        **无限重启**：所有失败模式里唯一"既无法取证（屏不亮、连提示都看不到）、
        又无法恢复（每次都死在同一处）"的形态。
     改为显式判错 + 降级：只记一条 E，继续启动。

     降级安全性已逐点核对（无屏时全是无害 no-op，不会 NULL deref）：
       · gui_init()       → 开头判 lcd_get_panel()==NULL ⇒ 直接返回 INVALID_STATE
       · gui_update_*     → 入口判 s_lbl_temp / s_dial_case / s_lbl_wifi == NULL
       · gui_page_show()  → 入口判 s_scr_main / s_scr_attitude == NULL
       · gui_boot_*       → 入口判 s_bar_boot / s_boot_log == NULL
       · 下方引导 while   → 由**时间**驱动（boot_ms >= APP_BOOT_MAX_MS），
                            不依赖进度上报 ⇒ 无屏时照样按时退出，不会卡死
     可观测性（四条线索全部不依赖屏幕本身）：
       ① 下方 boot_flow_log_line() 收到 ok=false ⇒ 串口打
          `BOOT LCD显示屏就绪！ ❌`（拔了屏也能从串口看到根因）；
       ② 同一行写入 ringlog 留存现场；
       ③ boot_flow_fail_count() +1 ⇒ 收尾 WS2812 走"初始化失败红灯"；
       ④ 本条 ESP_LOGE 自身进日志。 */
  /* 复现"排线接触不良"请开 lcd.h 的 APP_LCD_FAIL_DRILL（默认 0）——
     注意那是个**在 lcd_init 内部**注入的失败点，不能用"整个不调 lcd_init"
     来模拟：本文件下方 lsm6ds3_init() 依赖 LCD 先建好 SPI2 总线。 */
  const esp_err_t lcd_err = lcd_init();
  const bool lcd_ok = (lcd_err == ESP_OK);
  if (!lcd_ok) {
    ESP_LOGE(TAG, "LCD 初始化失败(%s) ⇒ 进入【无屏降级模式】："
                  "WiFi / 传感器 / 心跳 / 日志继续运行，界面相关调用全部 no-op",
             esp_err_to_name(lcd_err));
    /* 【本批埋点】无屏降级是**整段运行**都处于的状态（不是一次性事件），
       而它唯一的现场证据就是串口这一行 —— 设备离开 PC 后就无人能证明
       它到底有没有降级过。入错误档案。本分支天然只进一次，无需降频。 */
    errlog_add('E', TAG, "LCD 初始化失败(%s)：进入无屏降级模式",
               esp_err_to_name(lcd_err));
  }

#if APP_LCD_SELF_TEST
  /* 自检是**测试**代码、不是生产启动路径的一部分（同 P3-2 对 LVGL benchmark
     的处理）：开关打开时也只在 LCD 初始化成功后才跑，且失败只报 W 不 abort。 */
  if (lcd_ok) {
    // 先跑纯色（校验颜色顺序），再用彩条测试收尾，屏幕最终停留在彩条画面。
    const esp_err_t st_solid = lcd_test_solid_colors();
    const esp_err_t st_bars = lcd_test_color_bars();
    if (st_solid != ESP_OK || st_bars != ESP_OK) {
      ESP_LOGW(TAG, "LCD 自检未通过（纯色=%s 彩条=%s），继续启动",
               esp_err_to_name(st_solid), esp_err_to_name(st_bars));
    }
  }
#endif
  /* PSRAM 容量 / 余量：esp_psram_get_size() 返回的是**芯片总容量**（8MB）——
     原来把它当"可用"打印，所以两个数字必然一模一样（A4 修正）。真正的可用量
     必须走堆查询 MALLOC_CAP_SPIRAM（rodata 搬到 PSRAM 的部分会被扣掉）。 */
  const size_t psram_total = esp_psram_get_size();
  const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  ESP_LOGI(TAG2, "%s, 总容量=%u B, 可用=%u B (%.1f%%)",
           esp_psram_is_initialized() ? "已启用" : "未启用",
           (unsigned)psram_total, (unsigned)psram_free,
           psram_total ? (100.0f * (float)psram_free / (float)psram_total)
                       : 0.0f);

  /* 【阶段 0.5】日志环形缓冲。
     位置选择的两条依据：
       1) 必须在 PSRAM 就绪之后 —— 上面的堆查询已证明 PSRAM 可用，
          而环形区就是从这里切 32 KB PSRAM（放内部堆会挤掉最大可分配块，
          实测仅 31 KB，直接影响 LVGL 大块分配 ⇒ 绝不能放内部）。
       2) 必须尽早 —— 越早，能留存的启动期现场越完整。特别是
          "复位后 ~300 ms USB 控制台未就绪"那段窗口，只有靠它才能补回来。
     失败不致命：函数内部只打一条 W 并永久停用，不影响任何既有路径，
     所以**不用** ESP_ERROR_CHECK（日志留存是增强，不是启动前置条件）。 */
  ringlog_init();

  /* 【本批】长跑错误档案（16 KB @PSRAM）。
     与 ringlog 分开的理由见 errlog.h 顶部：ringlog 是"最近 92 s 的全量
     现场"（**必须**被覆盖才新鲜），errlog 是"错误档案"（**必须不**被 INFO
     冲掉）。两者留存语义相反，合用必然互相伤害 ⇒ 各占一块 PSRAM。

     紧跟 ringlog_init() 的依据同 ringlog：① 必须在 PSRAM 就绪之后；
     ② 越早越好 —— 传感器 / LCD / WiFi 的初始化失败都发生在下面几百
     毫秒内，晚一步就会漏掉这批最值得留档的启动期故障。

     失败不致命（内部只打一条 W 并永久停用）⇒ **不用** ESP_ERROR_CHECK。

     🔴 errlog_set_redact(ssid)：ESP-IDF 的 `wifi` 组件在连接成功时会
     **自行**打印 `connected with <SSID>`。本项目的 SSID 曾因采集日志入库
     泄漏过一次（见 `main/password.h.example` 顶部警示与 `tools/陷阱速查.md`）。
     错误档案将来要上传到网络 ⇒ 必须在**入环那一刻**就打好码，不能指望
     下游记得脱敏。这里传入与 `wifi_init()` 同源的编译期常量。 */
  errlog_init();
  errlog_set_redact(ssid);

  /* 【需求 ②】MQTT 上报通道：建客户端 + 注册事件 + 创建上报任务。
     放在 errlog 之后（上报方依赖 errlog 的 peek/ack 接口），但仍**不必等
     WiFi** —— 上报任务自己会等到 `wifi_is_connected()` 为真才连接 broker。
     早启动的坏处很具体：没有 IP 时 mqtt 组件会周期性连接失败并打错误日志，
     污染"串口日志 = 回归基线"这一资产。

     失败不致命（内部只打 E 并停用上报）⇒ **不用** ESP_ERROR_CHECK。
     传输安全现状（明文 1883）与 TLS 升级路径见 mqtt_report.h 顶部。 */
  (void)mqtt_report_init();

#if APP_RUN_LVGL_BENCHMARK
  // 顺序要求：lcd_test_* 注册的 on_color_trans_done 会被 lvgl_port_add_disp
  // 覆盖，所以自检必须在 LVGL 接管 panel IO 之前跑完，之后也不能再调
  // lcd_test_*。
  lvgl_benchmark_init();
#endif

#if APP_RUN_IMU_GUI
  /* 姿态仪 GUI：内部完成 lvgl_port_init + lvgl_port_add_disp，接管显示；
     之后所有界面更新只能走 gui_* 接口（内部自行加锁）。

     🔴 【P0-2 修复】同样**不能**用 ESP_ERROR_CHECK。lcd_ok=false 时
     gui_init() 必然返回 ESP_ERR_INVALID_STATE（它开头就判
     lcd_get_panel()==NULL）—— 若在这里 abort，上面刚做的 LCD 降级就被整体
     抵消：排线松照样无限重启，只是晚几百毫秒才死。
     ⇒ 这两处必须**成对**改，只改一处等于没改。 */
  bool gui_ok = false;
  if (lcd_ok) {
    const esp_err_t gui_err = gui_init();
    gui_ok = (gui_err == ESP_OK);
    if (!gui_ok) {
      ESP_LOGE(TAG, "GUI 初始化失败(%s) ⇒ 无屏降级模式继续运行",
               esp_err_to_name(gui_err));
      /* 【本批埋点】与上一条 LCD 失败同一性质：一次失败 ⇒ 整段运行无界面。
         两者**分别**留档（不是二选一）—— LCD 挂了但 GUI 没跑，和
         LCD 好着但 LVGL 挂载失败，是两条不同的排查路径。 */
      errlog_add('E', TAG, "GUI 初始化失败(%s)：无屏降级模式", esp_err_to_name(gui_err));
    }
  } else {
    ESP_LOGW(TAG, "LCD 不可用，跳过 GUI 初始化（无屏降级模式）");
  }
#endif
  /* 【锚点 A1】引导页此刻才存在（gui_init 里建好）⇒ 初始化日志只能在这里之后
     上报；LCD 与 PSRAM 都是上面刚验过的，先补两行结论。APP_RUN_IMU_GUI=0 时
     gui_boot_log() 因引导页不存在而静默丢弃，不影响功能。
     【P0-2】ok 参数必须传**真实结果**：原先写死 true，无屏降级时串口会打出
     "LCD显示屏就绪！ ✅"（假绿灯）—— 比不打更糟，它会把现场排查引向错误方向。
     现在 lcd_ok=false ⇒ 显示"❌ LCD未就绪（无屏降级）"、fail_count++、
     收尾红灯，三者与真实状态一致。 */
  boot_flow_log_line(lcd_ok ? "LCD显示屏就绪！" : "LCD未就绪（无屏降级）",
                     lcd_ok);
  boot_flow_log_psram(psram_total, psram_free);
#if APP_RUN_IMU_GUI
  boot_flow_log_line(gui_ok ? "显示屏GUI就绪！" : "显示屏GUI未就绪", gui_ok);
#endif
  // lsm6ds3_init_and_check();

  /* 注：IMU FIFO 源的初始化（GPIO46 INT1 + ISR + 采样任务）**不在 app_main**，
     而在 sensor_display_task 里、紧跟 lsm6ds3_init_and_check() 之后。
     原因：它依赖那个函数的局部结果 imu_ok —— app_main 里没有这个变量，
     硬放这里只能对全局 s_lsm6ds3 判空，反而掩盖"WHO_AM_I 校验失败"
     这种"句柄存在但芯片不在"的情况。
     附带好处：FIFO 任务由 sensor_display_task 创建 ⇒ 天然与主循环同核。 */

  /* 这里保留创建句柄（out 参数），供下面 diag_task_register 直接登记。
     注意：**不能改用 xTaskGetHandle("名字") 反查** —— 见下方登记处的详细说明。 */
  TaskHandle_t hdl_wifi = NULL;
  TaskHandle_t hdl_sensor = NULL;
  TaskHandle_t hdl_usb = NULL;

  const BaseType_t task_wifi_ok =
      xTaskCreatePinnedToCore(wifi_task, "wifi_task", WIFI_TASK_STACK_SIZE, NULL,
                              4, &hdl_wifi, PRO_CPU_NUM);

  /* 【P4-1】传感器/GUI 主循环链已抽到 `main/sensor_app.c`：
     `sensor_display_task` 仍是那个任务的**同一个函数体**（逐字节未改，证据
     见 `.workbuddy/p4ref/verify_pure_move.py`）；只是"创建动作"一并收进
     `sensor_app_start()`，这样任务体才能**继续保持 static**（跨文件就必须去掉
     static，白白扩大符号可见性 —— 本项目连 9 行的 env_publish 都保持 static）。
     本行与改动前那段 `xTaskCreatePinnedToCore(...)` **逐参数相同**：
       任务体 sensor_display_task / 名字 "sensor_display_task" /
       栈 SENSOR_TASK_STACK_SIZE(8192) / 优先级 3 / out=&hdl_sensor /
       核 APP_CPU_NUM       ⇒  任务的核、优先级、栈一字未变。 */
  const BaseType_t task_sensor_ok = sensor_app_start(&hdl_sensor);

  /* 【P1-4】usb_serial_jtag_task 由 APP_CPU_NUM 迁到 PRO_CPU_NUM（解决 R5）。
     理由：本任务是一个**日志汇**（USB 控制台回显 + ringlog 回吐），突发时
     会连续占用 CPU 一段时间；此前它与实时链（sensor_display_task prio 3、
     imu_source_task）同挤 core1，正是 R5 描述的形态。迁移后的分工：
       · core1 = 纯实时链（IMU 采样 / 姿态解算 / GUI 刷新），不再被日志突发打断
       · core0 = WiFi(prio 4) + 日志汇(prio 2)，WiFi 优先级更高 ⇒ 无线不被拖慢
     ⚠️ 只改核绑定：优先级 2、栈 4096、200 ms 读超时**全部未动**（沿用
        "只增不改"原则）。实测：栈余量 1.9 KB 不变，TWDT 零误报。 */
  const BaseType_t task_usb_ok =
      xTaskCreatePinnedToCore(usb_serial_jtag_task, "usb_serial_jtag_task",
                              4096, NULL, 2, &hdl_usb, PRO_CPU_NUM);

  /* 三个常驻任务全部建好：栈不足时 xTaskCreatePinnedToCore 返回
     errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY（以前返回值被丢掉，任务没起来只能
     靠翻串口日志发现）⇒ 引导页上给一行 x/3 结论。 */
  const int tasks_started = (int)(task_wifi_ok == pdPASS) +
                            (int)(task_sensor_ok == pdPASS) +
                            (int)(task_usb_ok == pdPASS);
  char tasks_line[32];
  snprintf(tasks_line, sizeof(tasks_line), "%d个任务已启动！", tasks_started);
  boot_flow_log_line(tasks_line, tasks_started == 3);

  /* 【阶段 0 观测】登记要监控栈水位的任务。

     ⚠️ 这里**必须用上面 xTaskCreatePinnedToCore 回填的句柄**，不能用
     xTaskGetHandle("名字") 反查。原因有两条，任何一条都足以致命：

     1) panic（已实测踩到，main.c 上一版的无限重启根因）：
        FreeRTOS 的 xTaskGetHandle 首行是
            configASSERT( strlen( pcNameToQuery ) < configMAX_TASK_NAME_LEN );
        （tasks.c:2864）本项目 CONFIG_FREERTOS_MAX_TASK_NAME_LEN = 16，
        即查询串长度必须 ≤ 15。而 "sensor_display_task"(19)、
        "usb_serial_jtag_task"(20) 都超限，断言当场 panic →
        RTC/PSRAM 未写完就复位 → 无限重启循环。

     2) 即使不 panic 也查不到（更隐蔽）：
        创建任务时 FreeRTOS 会把名字**截断**到 15 字符再存入 TCB
        （tasks.c:1103 强制 pcTaskName[15] = '\0'），
        "sensor_display_task" 实际只存了 "sensor_display_"。
        而查询侧不做截断、逐字节比对，第 16 字节起必然不等 ⇒ 永远返回 NULL。
        diag_task_register(NULL, ...) 的语义是"当前任务"，
        于是槽位会静默绑到 app_main 身上，日志里看起来"登记成功"却量错了对象。

     结论：这些任务名天生超过 configMAX_TASK_NAME_LEN，按名反查在设计上就走不通。
     用创建句柄既无长度限制、也无截断问题，且不依赖名字字符串。 */
  diag_task_register(hdl_wifi, "wifi");
  diag_task_register(hdl_sensor, "sensor");
  diag_task_register(hdl_usb, "usb");
  /* app_main 自身也纳入：它承担引导看门狗循环 + 按钮注册 + snprintf，
     栈是 CONFIG_ESP_MAIN_TASK_STACK_SIZE(3584)，余量同样未知。
     注意这里传 NULL 是**本模块定义的"当前任务"语义**，与上面的名字查询无关，
     不会触碰 xTaskGetHandle。 */
  diag_task_register(NULL, "app_main"); /* NULL = 当前任务 */

  /* 【阶段 2】把三个业务任务订阅到 TWDT。
     为什么必须做：TWDT 默认只盯 IDLE，而本项目三个常驻任务都在 core1 且
     都定期让出（10s/50ms/10ms）⇒ core1 的 IDLE 持续被喂 ⇒
     "主循环还在转就永不超时；真卡死时任务仍持 CPU 却也还在喂狗"。
     即现有 TWDT 对业务逻辑假死零覆盖。订阅后语义变为
     "任一订阅任务不喂即超时"，才能真正捕捉业务假死。
     ⚠️ 句柄用上面 xTaskCreatePinnedToCore 回填的那三个，
        禁止 xTaskGetHandle 反查（理由见上方 diag_task_register 长注释）。 */
  twdt_subscribe_business_tasks(hdl_wifi, hdl_sensor, hdl_usb);

  /* 【阶段 2b】注册 L3 应用级心跳。
     与上面的任务级订阅是**互补**关系，不是替代：
       · 任务级订阅回答"这个任务这一轮跑完了吗"
       · 心跳回答"这条业务流水线产出正确的数据了吗"
     前者抓彻底卡死，后者抓"假活"（任务在转、数值冻结 / 时钟永远 --:--）。
     两者叠加，三种假活场景才全部被覆盖。

     ⚠️ 本调用**不依赖任何 TaskHandle**，因此不受"任务名 ≥16 字符、
        xTaskGetHandle 不可用"这一历史陷阱的影响。
     （注：初版曾用 esp_task_wdt_add_user() 做"每源独立超时"，实测被推翻
       —— TWDT 全局只有一个超时值，详见 heartbeat.h 顶部说明。）
     放在此处：TWDT（INIT=y）已初始化，且早于引导页循环开始，
        保证业务第一次产出成功时心跳已就绪（否则首次产出会被静默丢弃，
        虽然不影响正确性，但会让计数少 1）。 */
  heartbeat_init();

  /* 注：LSM6DS3 的 FIFO 采样任务**不在这里创建**。
     它由 imu_source_init() 自己管理（在 IMU 初始化段落里调用），
     因为任务的启动必须**晚于** GPIO46 的 ISR 注册，
     否则首次 INT1 通知会丢失（原因见那里的注释）。
     早期版本在这里创建任务、在另一处配 GPIO，两者的先后无保证 —— 已修正。 */

#if APP_BOOT_SCREEN && APP_RUN_IMU_GUI
  /* 【锚点 A4】引导页看门狗（app_main 兼任，不新增任务）──
     两个耗时环节已在各自任务里并行推进（IMU 初始化+0.6s 校准 ∥ WiFi 连接+NTP
     授时）， 这里只做三件事： 1) 时间下限 floor：每 100ms 抬 3%，让进度条
     始终匀速前进（否则 IMU 端 0.7s 就报满 50%，会看到进度条瞬间跳一半），
     下限经 boot_flow_tick() 与各环节上报值取 max 后**统一推送**； 2) 完成判定：
     两半边都到 100% 且已显示 ≥ APP_BOOT_MIN_MS； 3) 兜底：超过
     APP_BOOT_MAX_MS 直接进主界面（此时没授到时时间显示 --:--）。 */
  const TickType_t boot_start_tick = xTaskGetTickCount();
  int32_t floor_pct = 0;
  bool boot_ready = false;
  while (1) {
    const uint32_t boot_ms =
        (uint32_t)((xTaskGetTickCount() - boot_start_tick) *
                   portTICK_PERIOD_MS);

    if (boot_flow_part_done(BOOT_PART_IMU) &&
        boot_flow_part_done(BOOT_PART_WIFI) && boot_ms >= APP_BOOT_MIN_MS) {
      boot_ready = true;
      break;
    }
    if (boot_ms >= APP_BOOT_MAX_MS) {
      ESP_LOGW(TAG, "引导超时 %u ms（IMU %u%% / WiFi+授时 %u%%），直接进主界面",
               (unsigned)boot_ms,
               (unsigned)boot_flow_part_pct(BOOT_PART_IMU),
               (unsigned)boot_flow_part_pct(BOOT_PART_WIFI));
      break;
    }

    if (floor_pct < 97) {
      floor_pct += 3; /* 每 100ms +3% ⇒ 约 3.2s 从 0 走到 97% */
    }
    /* 进度推送**只经 boot_flow_tick()**（内部 = max(真实总进度, 本下限)，上限 97）。
       🔴 这里不要再自己算 max、更不要直接调 gui_boot_progress()：修前就是这么
       写的，于是本循环与外部异步到达的 boot_flow_report() 成了**两个值源**，
       交替写入同一个进度条 ⇒ 用户看到"进度条来回跳动"（实测诊断日志抓到
       `92% → 100% → 97% → 100%`）。 */
    boot_flow_tick((uint8_t)floor_pct);
    /* 【阶段 0 观测】引导阶段就开始采样：此时三大任务都在初始化（栈使用最
       深），是最有价值的高水位时刻。diag_periodic 内部有 1s 节流，
       放在 100ms 循环里不会重复打印。 */
    diag_periodic();
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  /* 真实完成值覆盖动画下限：进度条补到 100% → 停留 250ms → 淡入主界面 */
  gui_boot_progress((uint8_t)100, boot_ready ? "初始化完成" : "初始化超时");
  /* 引导页最后一行结论：全部环节成功 = 绿色 ✅；兜底超时 = 整行红字
     （无论如何都会切到主界面，未授到时右上角显示 --:--）。 */
  boot_flow_log_line(boot_ready ? "系统初始化完成！" : "初始化超时，已继续！",
                boot_ready);
  vTaskDelay(pdMS_TO_TICKS(250));
  gui_boot_finish();
  ESP_LOGI(
      TAG, "引导完成: %u ms（IMU %u%% / WiFi+授时 %u%%），已进入姿态仪主界面",
      (unsigned)((xTaskGetTickCount() - boot_start_tick) * portTICK_PERIOD_MS),
      (unsigned)boot_flow_part_pct(BOOT_PART_IMU),
      (unsigned)boot_flow_part_pct(BOOT_PART_WIFI));
#else
  /* 回退路径：APP_BOOT_SCREEN=0（不做引导页）或本次不是 GUI 主线；
     gui_boot_finish() 幂等，没有主页面时直接返回。 */
  gui_boot_finish();
#endif

#if APP_PANIC_DRILL
  /* P3 panic 演练：先让引导页/主界面正常跑一会儿（便于抓完整启动日志），
     再人为制造一次 panic。APP_PANIC_DRILL=0（默认）时这段不参与编译。 */
  ESP_LOGW(TAG, "APP_PANIC_DRILL=1：%d ms 后制造 panic 演练",
           (int)APP_PANIC_DRILL_DELAY_MS);
  vTaskDelay(pdMS_TO_TICKS(APP_PANIC_DRILL_DELAY_MS));
  panic_drill_null_write();
#endif

  /* ── 外接按键模块（GPIO4，用户自行接线，非板载器件）──
     初始化与事件订阅全部收进 button_ctl 组件（见 components/button_ctl/）。
     这里只做两件事：给配置、判返回值。

     为什么不在这里展开 45 行初始化：
       · 引脚/阈值/订阅列表属于"按键自己的事"，与"起任务、起 GUI、
         跑引导页"这些 app_main 的编排职责混在一起会淹没主线；
       · 下一步要做"按键跳转第三页面"，届时回调要碰 GUI。若把回调写在
         main 里，它会同时依赖按键驱动与 GUI；收进组件 + 回调注入后，
         组件只导出语义化事件，"按键→GUI"的耦合留在 app 层。

     ⚠️ 失败**不杀任务**：原实现在失败分支写了 vTaskDelete(NULL)（删除
        自己），那会静默跳过本行之后的所有代码 —— 现在正好在 app_main
        末尾所以看不出问题，但那是"位置凑巧"，不是正确性。
        改为：记日志 + 上引导页，启动流程照常走完（按键只是可选功能）。
        这也与本项目"外设失败降级、不阻塞主流程"的一致做法吻合
        （对比 AHT20 / BMP280 的处理）。
     阈值 1000/300 由组件默认值提供（实物实测调准，见 button_ctl.h）。

     🔴 2026-11-12 修正：EC11 的 A/B 相在 GPIO5/GPIO15（见 ec11_probe.c），
        SW 在 GPIO6，与 GPIO4 外接按键模块**互不冲突** ⇒ button_ctl 在
        EC11 测试构建里也照常初始化，外接按钮的 ②↔③ 翻页功能保持可用，
        不再因 EC11 测试而被跳过。EC11 测试任务在下方 #if APP_EC11_TEST 里
        单独启动。 */
  const button_ctl_cfg_t button_cfg = {
      .gpio_num = PIN_BUTTON,
      .active_level = true, /* 外接 KEY 模块：按下为高电平 */
  };
  const esp_err_t button_ret = button_ctl_init(&button_cfg, NULL, NULL);
  if (button_ret != ESP_OK) {
    ESP_LOGW(TAG3, "按键初始化失败(%s)：跳过按键功能，不影响其它模块",
             esp_err_to_name(button_ret));
    boot_flow_log_line("按键不可用", false);
  } else {
    boot_flow_log_line("按键就绪！", true);
  }

  /* ── EC11 常驻输入服务（2026-11-13：无条件启动）──────────────────────
     与 APP_EC11_TEST 无关：默认构建也起 10 ms 采集任务 + 发布步数/事件。
     LVGL 侧出口 ec11_indev_init() 已在 gui_init() 的 LVGL 锁内注册；
     此处启动时 read_cb 若先跑，会因 driver_ready=false 回报全 0，安全。
     A/B=GPIO5/15、SW=GPIO6，独立于 GPIO4 外接按键模块，无脚冲突。 */
  ec11_probe_start();

  /* ── Goose 旁路解码（2026-11-17）──────────────────────────────────────
     只观察不参与：ec11_probe 的采样任务每拍额外把 A/B 电平入队，
     Goose 任务解出 pos/detents 后喂给 ③ 屏与我们自己的 PCNT 计数对照。
     失败时只打日志降级（③ 屏显示 GOOSE ----/---），不影响输入链路。 */
  goose_ec11_start();

  /* ── ④ LoRa / TP1110-MK20 UART1 自检（2026-11-14）─────────────────────
     无条件调用：APP_LORA_TEST=0 时 lora_probe_start() 是空 stub，
     UART1 与 GPIO16 都不碰；ON 时只占 UART1(GPIO17/18)，
     RST(GPIO16) 保持上电默认高阻、不配置不驱动（见 lora_probe.h）。 */
  lora_probe_start();

#if APP_LORA_SHADOW
  /* M8-1.5 S1A：Blood LoRa 接收链影子旁路初始化（静态队列/消费者任务/Executor 门控）。
     必须在 lora_probe_start() 之后：offer 只投递给已就绪的影子；初始化失败只禁用影子，
     不影响 lora_task/C 主线（函数内部保证）。 */
  lora_shadow_init();
#endif

  /* 【P0-2】WS2812 状态灯收尾：结果色 10s → 闪烁 5s → 熄灭（阻塞 15s）。
     成功判据 = 三个常驻任务全部创建成功 **且** 引导期无任何失败结论。
     这是"整体初始化是否正常"的聚合判据，与单个器件的成败无关。
     ⚠️ 本调用必须留在 app_main 的**最后**（vTaskDelete 之前）。 */
  {
    const bool init_ok = (task_wifi_ok == pdPASS) &&
                         (task_sensor_ok == pdPASS) &&
                         (task_usb_ok == pdPASS) && (boot_flow_fail_count() == 0);
    boot_flow_led_finish(init_ok);
  }

  // app_main 完成任务创建后退出，释放自身栈空间,多任务数字越大优先级越高。
  vTaskDelete(NULL);
}

/*

to do list

1：LVGL9.6.0的陀螺仪姿态仪GUI界面,优化。

2：增加一个按钮控制跳转到第三页面，第三页面铺满显示整个姿态仪的gui，不增加其它传感器的元素。

3：增加一个WS2812初始化页面灯光状态显示，进度条的时候显示黄色，初始化成功后显示绿色，失败显示红色，
   无论成功失败，灯光都保持结果状态的灯光10秒，然后进入闪烁5秒，最后关闭ws2812状态灯。


*/

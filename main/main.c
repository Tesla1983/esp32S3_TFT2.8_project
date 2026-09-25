/* ── LVGL 官方 benchmark 开关（P3-2：声明必须在 include 区**之前**）──
   1 = 跑 LVGL 官方 demos/benchmark：16 个场景、scene_time 合计约 71 秒，
       实测 1.5~2.5 分钟跑完；结束后屏幕停留在汇总表格。
       与 APP_RUN_IMU_GUI 互斥：两者都要接管显示，只能开一个。
   值可由 main/CMakeLists.txt 覆盖：idf.py -DAPP_RUN_LVGL_BENCHMARK=1 build
   （未传时下面兜底为 0 ⇒ lv_demo_benchmark.h 整段不参与编译）。 */
#ifndef APP_RUN_LVGL_BENCHMARK
#define APP_RUN_LVGL_BENCHMARK 0
#endif

#include "WS2812_led.h"
#include "bmp280.h"
#include "boot_flow.h"
#include "button_ctl.h"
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

// 屏幕相关引脚/时序/方向配置集中在 lcd.h（LCD_HOST / LCD_PIN_* / LCD_H_RES
// ...） LSM6DS3 与屏幕共用 LCD_HOST(SPI2)，这里只保留其独有引脚。
#define PIN_SCK GPIO_NUM_12
#define PIN_MISO GPIO_NUM_8 // miso = 模块 SAO针脚
#define PIN_MOSI GPIO_NUM_11
#define PIN_LSM6DS3_CS GPIO_NUM_7
#define PIN_LSM6DS3_INT1 GPIO_NUM_46

#define PIN_BUTTON GPIO_NUM_4

/* WHO_AM_I 校验重试次数：上电初期 SPI 首帧偶发读到 0x40（见
   lsm6ds3_init_and_check）。 3 次 × 50ms 足以覆盖偶发失败，又不会明显拖慢开机。
 */
#define LSM6DS3_WHO_RETRY 3

#define buffer_jtag_size 1024

// --- 任务栈大小 ---
#define WIFI_TASK_STACK_SIZE 4096
#define SENSOR_TASK_STACK_SIZE 8192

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
   LSM6DS3 的取数路径有两条，由下面的 APP_IMU_FIFO_SOURCE 选择：
     · FIFO 路径（默认）：硬件 FIFO 100 Hz 自动灌 → GPIO46 INT1 水印中断
       → imu_source 任务批量读出 → 主循环只读内存（零 SPI）；
     · 直读路径（回退）：主循环每拍 lsm6ds3_read_all() 一次 14 B SPI 事务。 */
#define APP_RUN_IMU_GUI 1

/* ── IMU 取数路径：FIFO + INT1 vs 主循环直读 ─────────────────────────────────
   1 = FIFO 批采（默认）：见 components/imu_source/include/imu_source.h。
       主循环 SPI 占用归零；SPI 事务从 20 次/s 小事务降到 2 次/s 大事务。
       若 FIFO 启动失败，**自动回退**到 0 的直读路径（不影响功能）。
   0 = 主循环直读：改动前的原始行为，保留作为回退与对照基准。 */
#define APP_IMU_FIFO_SOURCE 1

/* ── 「零偏 - 温度」温漂补偿开关 ─────────────────────────────────────────────
   1 = 启用（默认）：开机时自动做一轮温漂标定（利用冷启动的自然升温扫描），
       系数存 NVS；运行中用当前芯片温度修正零偏，压制 yaw 的慢漂。
       机理、算法与全部判据见 components/gyro_tempcal/include/gyro_tempcal.h。
   0 = 回退开关：完全不碰温漂路径，行为与引入本模块之前**逐字节一致**
       （只保留驱动里那次开机固定零偏校准）。
   注：本模块不新增任务、不新增 SPI 事务（温度搭 read_all() 的便车），
       标定期间设备需保持静止；不静止只是采不到点，不会污染已有模型。 */
#define APP_GYRO_TEMPCAL 1

/* 温漂状态行的串口打印周期（拍数，20 拍 = 1s）。仅在采集会话进行中打印，
   便于现场肉眼确认"点有没有在攒、温度有没有在爬"。拟合完成后自动静默。 */
#define GYROCAL_STATUS_EVERY_TICKS 20u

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

/* ── P0-1 TWDT 饥饿注入演练（默认 0 = 不编译进固件）──────────────────────
   目的：闭环 `docs/firmware-architecture.md` 里**唯一未验证的安全断言** ——
        "TWDT 超时 → panic → 复位"。此前只有长稳性 soak（零误报），
        "能被触发"始终是逻辑推断（task_wdt_isr → task_wdt_timeout_handling → abort）。

   ⚠️ 与上面的 APP_PANIC_DRILL 的区别（别混）：
     · APP_PANIC_DRILL  = 空指针写 ⇒ 验证"panic → 复位"这条**通用**链路，
                          原本是为 OCD-aware halt 调试准备的；
     · APP_TWDT_STARVE_DRILL = 停止喂狗 ⇒ 验证"**TWDT** → panic"这条**特定**链路。
       二者互补，不能相互替代。

   做法：`sensor_display_task` 在引导完成后停止喂狗并让出 CPU。
        TWDT 语义是"**全部**订阅任务都喂过才喂硬件"（`esp_task_wdt_reset_user()`
        = `if (all_reset) feed();`）⇒ 本任务停喂 ⇒ 5s 后必然超时。

   🔴 **必须用 `vTaskDelay` 让出 CPU**：忙等会让 IWDT(800ms) 抢先，
      复位原因会变成 5(ESP_RST_INT_WDT) 而不是 6(ESP_RST_TASK_WDT)，结论就废了。
      （此条已在早期实测中踩过，见 `.workbuddy/memory/2026-09-20.md`。）

   🔴 **门闩必须存在**：注入后设备会复位，若下次启动又注入 ⇒ 无限重启循环。
      用 `RTC_NOINIT_ATTR` 变量跨**软复位**保持（esp_restart 是软复位，RTC 内存不清），
      再配合 magic 校验（RTC_NOINIT 不参与 C 运行时初始化，不能假定为 0）。

   模式（与 wifi 演练开关同一套约定）：
     · 1 = 一次性门闩（`RTC_NOINIT` + magic），跨软复位只注入一次；
     · 2 = **可重复演示模式**：不用 RTC 门闩，改用"**复位原因自限**" ——
           若上次复位就是本演练造成的 TWDT 崩溃（reason=6）则跳过，否则注入。
           ⇒ 每次外部复位（烧录 / EN / 软复位）都能重演一次，且不会无限重启。
           用途：人工目视验收"崩溃红灯"。⚠️ 用模式 1 做演示时，若 RTC 门闩
           仍有残留（`RTC_NOINIT` 跨 USB 复位存活），演示会**静默不触发**，
           故人工演示一律用模式 2。
   🔴 **验收后必须把本开关改回 0 并重新烧录**，最终固件里不得存在本演练。 */
#define APP_TWDT_STARVE_DRILL                                                  \
  0 /* 0=关；1=一次性门闩（RTC_NOINIT）；2=可重复目视演示（复位原因自限） */
#define APP_TWDT_STARVE_DELAY_MS                                               \
  20000 /* 引导页 + 主界面正常跑够 20s 再注入，便于抓完整启动日志 */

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

/* ── 【P1-4】传感器健康位演练（默认 0 = 不编译进固件）──────────────────
   目的：验证"健康位 → 界面标记 + 串口日志"这条链路真的会动。
   为什么需要：正常板子上三个器件都在 ⇒ `sensor_health` 恒为 0 ⇒
       标记路径**永远不会被执行**（这正是"正常布局零改动"的实现代价）。
       不做一次注入，就无法区分"链路正确但没触发"和"链路根本没接上"。

   取值：
     0 = 关
     1 = 强制置 BMP280 缺失位（0x04）—— 代表「器件缺失类」，永久降级
     2 = 强制置 IMU 停摆位（0x01）  —— 代表「停滞类」，可自愈

   ⚠️ 只影响**界面显示与日志**，不触碰任何传感器的真实数据路径
      （不动 I2C/SPI、不改读数、不影响心跳喂狗）。 */
#define APP_HEALTH_DRILL 0

/**
 * @brief 陀螺仪零偏校准进度回调（由驱动 lsm6ds3_calibrate_gyro 内部按 0..100
 * 回调）。
 *
 * 把驱动的校准进度映射到 IMU 环节的 55%..100%，与其它阶段共用
 * boot_flow_report 的节流（GUI 侧重复百分比不会产生 LVGL 调用）。ctx 是驱动
 * 预留的用户上下文。
 */
static void gyro_calib_progress(uint8_t pct, void *ctx) {
  (void)ctx;
  boot_flow_report(BOOT_PART_IMU, (uint8_t)(55u + ((uint32_t)pct * 45u) / 100u),
              NULL);
}

#if APP_RUN_LVGL_BENCHMARK
static lv_display_t *s_lvgl_display = NULL;
#endif
static lsm6ds3_t *s_lsm6ds3 __attribute__((unused)) = NULL;

/**
 * @brief FIFO 采样源是否**已经真的产出过数据**（运行时判定）。
 *
 * 为什么需要这个运行时标志，而不是直接用编译期的 APP_IMU_FIFO_SOURCE：
 *   APP_IMU_FIFO_SOURCE 只表达"想用 FIFO"，但 FIFO 可能**启动失败**
 *   （GPIO 配置失败 / FIFO 寄存器写入失败 / 任务创建 OOM）。
 *   此时若主循环仍走"从 imu_source 取数据"的路径，就会永远取不到数据
 *   ⇒ 姿态冻结、心跳停摆 ⇒ TWDT 告警 —— 明明传感器是好的。
 *   所以启动失败必须**自动回退**到直读路径，这个标志就是回退的开关。
 *
 * ⚠️ 置位条件为什么是"已发布 ≥1 帧"而非"init 返回 ESP_OK"：
 *   init 成功只证明**寄存器写进去了**，不证明**数据真的在流**。
 *   存在一种静默失效：GPIO46 的 INT1 未实际接出/中断不触发 ⇒ 任务永远
 *   阻塞在 notify 等待上 ⇒ 环形缓冲恒空。此时若标志已为 true，主循环
 *   既不取到数据、也不回退直读，**姿态彻底冻结**且日志一片安静。
 *   改成"首次成功 publish 之后才置位"，就把这个缝隙堵死了：
 *   只要第一帧真的出来了才切路径，否则主循环一直用直读顶着。
 *
 *   代价：冷启动最初 0~500 ms 标注仍为 false，主循环会多走一小段直读
 *   —— 这恰恰是正确的保守行为（有数据总比没有好）。
 *
 * 放在文件作用域（而非 sensor_display_task 内）的理由：
 * 它在 app_main 里被设置（其实是由主循环置位后回读），在
 * sensor_display_task 里被读取；用 volatile 是因为跨任务读写且
 * 不依赖其它同步原语（bool 的读写本身是单指令原子的）。
 *
 * ⚠️⚠️ 置位点的位置本身是个坑（实机踩过，比 SPI 并发更隐蔽）：
 *   早期写法是
 *       if (s_imu_fifo_ready) { 取帧; 成功则 have_frame = true; }
 *       if (have_frame && !s_imu_fifo_ready) { s_imu_fifo_ready = true; }
 *       if (!have_frame) { 直读; have_frame = true; }
 *   置位判据排在直读**之前**，而唯一的置位条件 have_frame 又只能由
 *   "已经进过取帧分支"提供 —— 鸡生蛋，ready 永远为假。
 *   实测现象：**不崩溃、不告警、IMU 稳定 20 Hz**，同时
 *   imu_source_get_status() 显示已发布 150 帧（数据就在环缓里）。
 *   正解：取帧**无条件进行**（纯内存拷贝 + seq 校验，纳秒级、
 *   失败无副作用），取到即置位 —— 让判据与判据的来源合一。
 */
static volatile bool s_imu_fifo_ready = false;

/**
 * @brief LSM6DS3 INT1（FIFO 水印到达）的 GPIO ISR。
 *
 * 职责只有一件：把"FIFO 攒够一批了"这件事通知给 imu_source 任务，
 * 由任务去发 SPI 批量读。**ISR 内绝不发 SPI**（会阻塞中断上下文）。
 *
 * 用 vTaskNotifyGiveFromISR 而非队列/信号量：零拷贝、无动态分配、
 * IRAM 安全，且天然具备"合并多次通知"的语义 ——
 * 若中断在任务处理期间又来了几次，任务只需再读一轮即可排空，
 * 不会为每次中断都排一次队（那反而会造成无谓的重复读取）。
 *
 * 标 IRAM_ATTR：FIFO 高速采样期间这个 ISR 会频繁触发（2 次/s 是水印频率，
 * 但若 Flash 操作期间被调用，非 IRAM 代码会阻塞）⇒ 必须放 IRAM。
 */
static void IRAM_ATTR lsm6ds3_int1_isr(void *arg) {
  (void)arg;
#if APP_IMU_FIFO_SOURCE
  int woken = 0;
  imu_source_notify_from_isr(&woken);
  if (woken) {
    portYIELD_FROM_ISR();
  }
#else
  (void)0;
#endif
}

/**
 * @brief 诊断用：用指定 SPI Mode 临时添加设备并读 WHO_AM_I（不影响正式设备）
 * @param mode 0 或 3
 * @return 读到的 WHO_AM_I 原始字节（失败返回 0xFF）
 */
static uint8_t __attribute__((unused)) lsm6ds3_diag_read_who(int mode) {
  spi_device_interface_config_t cfg = {
      .clock_speed_hz = 10 * 1000 * 1000,
      .mode = mode,
      .spics_io_num = PIN_LSM6DS3_CS,
      .queue_size = 1,
  };
  spi_device_handle_t h = NULL;
  if (spi_bus_add_device(LCD_HOST, &cfg, &h) != ESP_OK) {
    return 0xFF;
  }

  uint8_t tx[2] = {0x8F, 0x00};
  uint8_t rx[2] = {0x00, 0x00};
  spi_transaction_t t = {
      .length = 16,
      .tx_buffer = tx,
      .rx_buffer = rx,
  };
  esp_err_t ret = spi_device_transmit(h, &t);

  spi_bus_remove_device(h);

  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "LSM6DS3 SPI diagnostic transmit failed: %s",
             esp_err_to_name(ret));
    return 0xFF;
  }

  return rx[1];
}

// static void lsm6ds3_init_and_check(void) {

//   uint8_t who_m0 = lsm6ds3_diag_read_who(0);
//   uint8_t who_m3 = lsm6ds3_diag_read_who(3);

//   ESP_ERROR_CHECK(lsm6ds3_init(LCD_HOST, PIN_LSM6DS3_CS, &s_lsm6ds3));

//   uint8_t who = 0;
//   esp_err_t ret = lsm6ds3_read_who_am_i(s_lsm6ds3, &who);

//   ESP_LOGI(
//       TAG,
//       "LSM6DS3 诊断: 正式读 ret=%d val=0x%02X | Mode0=0x%02X | Mode3=0x%02X",
//       ret, who, who_m0, who_m3);

//   if (ret != ESP_OK || who != LSM6DS3_WHO_AM_I_VALUE) {
//     ESP_LOGE(TAG, "LSM6DS3 未找到！接线: CS=%d SCK=%d MOSI=%d MISO/SAO=%d ",
//              (int)PIN_LSM6DS3_CS, (int)PIN_SCK, (int)PIN_MOSI,
//              (int)PIN_MISO);
//     ESP_LOGE(
//         TAG,
//         "若上面三个 WHO_AM_I 都是 0xFF：请用逻辑分析仪量 CS/SCLK/MOSI/MISO ——
//         " "CS 读时必须拉低，MISO
//         若恒高=传感器没响应(供电/SAO≠SDO/模块损坏)");
//     return;
//   }
//   ESP_LOGI(TAG, "LSM6DS3 找到 (WHO_AM_I=0x%02X)", who);

//   ESP_LOGI(TAG, "LSM6DS3 SPI 初始化完成，等待 FIFO 任务完成最终配置");
// }

// 屏幕（SPI 总线 + esp_lcd_ili9341 面板）的初始化已迁移到 lcd.c / lcd.h。

/**
 * @brief 初始化 LSM6DS3（与屏幕共用 LCD_HOST）并校验 WHO_AM_I。
 *
 * 先用两种 SPI Mode 做一次诊断读取（模块/接线问题定位用），再走正式初始化；
 * 失败时把 s_lsm6ds3 置 NULL，让上层按“无 IMU”降级继续跑 GUI。
 */
static esp_err_t lsm6ds3_init_and_check(void) {
  const uint8_t who_m0 = lsm6ds3_diag_read_who(0);
  const uint8_t who_m3 = lsm6ds3_diag_read_who(3);

  esp_err_t ret = lsm6ds3_init(LCD_HOST, PIN_LSM6DS3_CS, &s_lsm6ds3);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "lsm6ds3_init 失败: %s", esp_err_to_name(ret));
    errlog_add('E', TAG, "lsm6ds3_init 失败: %s", esp_err_to_name(ret));
    s_lsm6ds3 = NULL;
    return ret;
  }

  /* ── WHO_AM_I 校验 + 寄存器配置（放在同一个重试循环里）──
     实测上电初期 SPI 首帧偶发读到 0x40（ret=0 但数据错，约 30%）：关掉引导页
     （APP_BOOT_SCREEN=0）同样复现，与本轮改动无关，属模块+杜邦线首帧采样不稳。
     注意 lsm6ds3_configure() 内部**还会再读一次 WHO_AM_I**，所以只重试“读”没用
     （实测 configure 仍会因同一原因报 ESP_ERR_NOT_FOUND，整机退化成“无 IMU”）。
     最多 3 次、每次隔 50ms，可把偶发失败压掉。 */
  uint8_t who = 0;
  esp_err_t who_ret = ESP_FAIL;
  esp_err_t cfg_ret = ESP_FAIL;
  for (int attempt = 0; attempt < LSM6DS3_WHO_RETRY; attempt++) {
    who_ret = lsm6ds3_read_who_am_i(s_lsm6ds3, &who);
    if (who_ret == ESP_OK && who == LSM6DS3_WHO_AM_I_VALUE) {
      cfg_ret = lsm6ds3_configure(s_lsm6ds3);
      if (cfg_ret == ESP_OK) {
        break;
      }
    }
    ESP_LOGW(TAG,
             "LSM6DS3 初始化第 %d/%d 次失败 (WHO=0x%02X ret=%d cfg=%d)，重试",
             attempt + 1, LSM6DS3_WHO_RETRY, who, who_ret, cfg_ret);
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  ESP_LOGI(
      TAG,
      "LSM6DS3 诊断: 正式读 ret=%d val=0x%02X | Mode0=0x%02X | Mode3=0x%02X "
      "| cfg=%d",
      who_ret, who, who_m0, who_m3, cfg_ret);

  if (who_ret != ESP_OK || who != LSM6DS3_WHO_AM_I_VALUE) {
    ESP_LOGE(TAG, "LSM6DS3 未找到！接线: CS=%d SCK=%d MOSI=%d MISO/SAO=%d",
             (int)PIN_LSM6DS3_CS, (int)PIN_SCK, (int)PIN_MOSI, (int)PIN_MISO);
    ESP_LOGE(TAG,
             "三个 WHO_AM_I 都是 0xFF 时：查 CS 是否在读时拉低、MISO 是否恒高"
             "(供电 / SAO 是否接到 SDO / 模块是否损坏)");
    errlog_add('E', TAG, "LSM6DS3 未找到（WHO_AM_I=0x%02X）：查接线 CS/SCK/MOSI/MISO",
               (unsigned)who);
    lsm6ds3_deinit(s_lsm6ds3);
    s_lsm6ds3 = NULL;
    return ESP_ERR_NOT_FOUND;
  }

  if (cfg_ret != ESP_OK) {
    ESP_LOGE(TAG, "lsm6ds3_configure 失败: %s（重试 %d 次仍失败）",
             esp_err_to_name(cfg_ret), LSM6DS3_WHO_RETRY);
    errlog_add('E', TAG, "lsm6ds3_configure 失败: %s（重试 %d 次仍失败）",
               esp_err_to_name(cfg_ret), LSM6DS3_WHO_RETRY);
    return cfg_ret;
  }

  ESP_LOGI(TAG, "LSM6DS3 就绪 (WHO_AM_I=0x%02X): ±2g / ±245dps @104Hz", who);
  return ESP_OK;
}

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

/* ── 互补滤波的积分步长上下限（单位 s）──
   下限 1ms：防首拍 dt=0（或时间源异常）导致陀螺积分完全不出力；
   上限 100ms：防长时间滞回（看门狗复位前、GDB 断点停留、被抢占过久）后
              "一拍补几十拍"式积分，那会把姿态一次性甩到离谱值。
   注：CONFIG_FREERTOS_HZ=100 ⇒ 正常 dt 就在 0.05 附近，两个限值都留了大余量。 */
#define IMU_DT_MIN_S 0.001f
#define IMU_DT_MAX_S 0.100f

/* 【第四梯队 · 去重】原先这里有一份与 `gui_draw.h` 的 `gui_clampf()`
   **逐字相同**的 `imu_clampf()`，而 gui_draw.h 的注释却写"全工程只有这一份
   实现"—— 两份实现是事实，那条注释不准确。本批删掉本文件这份，改用共享实现
   （`gui_draw.h` 的 static inline），于是注释重新成立。
   取舍说明：这让 main.c 多包含了一个"绘图层"头文件。之所以仍这么做，是因为
   项目里没有通用的 utils 头，而 `gui_draw.h` 那份是**先提出来准备共用**的
   （原注释："原为 gui.c 里的 static 函数，提为头文件 static inline ⇒ 全工程
   只有这一份实现（gui.c 的 gui_update_attitude 也用它）"）—— 与其新造一个
   模块放 8 行钳位，不如兑现那句注释。
   ⚠️ 仍然**不用** IDF 的 `clampf()`：newlib/工具链没有该符号，直接调只会得到
      隐式声明告警而非报错，运行时才炸。 */

// i2cdev 设备描述符与 AHT20/BMP280 的读写封装已移至 sensor_drivers.c
// （2026-09-24 抽取，行为等价）。本文件只保留业务编排与日志措辞。

/**
 * @brief 把最近一次环境量刷到卡片（gui_update_env 内部按值变化节流，
 *        温度/湿度 0.1、气压 0.01 kPa，值不变不会重绘）
 */
static void env_publish(float temperature_c, float humidity_pct,
                        float pressure_kpa, bool temperature_valid) {
  const gui_env_t env = {.temperature_c = temperature_c,
                         .humidity_pct = humidity_pct,
                         .pressure_kpa = pressure_kpa,
                         .temperature_valid = temperature_valid,
                         .pressure_valid = sensor_env_bmp280_present()};
  gui_update_env(&env);
}

/* 【阶段 2】time_sync_wait_feeding() 的喂狗回调：适配成无参形式。
   放在文件作用域是因为 time_sync 模块不应依赖 twdt 模块（保持分层）。 */
static void wifi_twdt_feed_cb(void) { twdt_feed("wifi"); }

/* 【锚点 A3】WiFi 连接 + NTP 授时（与 IMU 环节并行，占引导进度另一半 50%）。
   调试断点：debug/bp_boot_flow.gdb（本函数连接判定 + wifi.c 事件分支）。 */
static void wifi_task(void *pvParameters) {
  ESP_LOGI(TAG, "WiFi task started on core %d", xPortGetCoreID());

  boot_flow_report(BOOT_PART_WIFI, 10, "正在初始化 WiFi");
#if WIFI_RECONNECT_DRILL == 2
  /* 【P1-5 演练模式 2】故意的错误 SSID。驱动会持续回 NO_AP_FOUND(201)，
     于是"连续失败次数"一路增长，退避走满 500→1000→…→30000 ms 并触发
     日志节流。正常配网时这些分支根本走不到，只能这样验证。 */
  ESP_LOGW(TAG, "【P1-5 演练】改用不存在的 SSID 启动：no_such_ap_p15");
  wifi_init("no_such_ap_p15", password, NULL);
#else
  wifi_init(ssid, password, NULL);
#endif

  /* ── 连接中（上限 10s）──
     这里不用 wifi_wait_connected_timeout()：改成 100ms 轮询，连接过程中
     也能把引导进度从 40% 慢慢抬到 70%，避免进度条在“正在连”阶段完全停住。

     ⚠️【阶段 2】本任务已订阅 TWDT（超时 5s）。这个循环总长 10s，
        所以**必须**在每次迭代喂狗，否则连接慢的时候（例如需要重试
        DHCP）会直接误报。100ms 粒度相对 5s 有 50 倍余量。 */
  boot_flow_report(BOOT_PART_WIFI, 40, "正在连接 WiFi");
  bool wifi_ok = false;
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

  if (wifi_ok) {
    printf("WiFi连接成功\n");
    /* 引导页结论行：中文短句（18 号字一行放不下 "WiFi连接成功！+ IP"），
       IP 另起一行（拿不到时退化成"获取中"并整行红字），两行同时进串口日志 */
    const char *ip = wifi_get_ip();
    boot_flow_log_line("WiFi连接成功！", true);
    char ip_line[40];
    snprintf(ip_line, sizeof(ip_line), "IP地址 %s", ip ? ip : "获取中");
    boot_flow_log_line(ip_line, ip != NULL);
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
  } else {
    printf("WiFi连接失败（超时），程序继续运行\n");
    boot_flow_report(BOOT_PART_WIFI, 100, "WiFi 连接超时");
    boot_flow_log_line("WiFi连接失败！", false);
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

#if APP_TWDT_STARVE_DRILL
/** 【P0-1 演练】一次性门闩。`RTC_NOINIT_ATTR` 变量**不参与 C 运行时初始化**
    ⇒ 冷启动时其值是随机的，因此必须用 magic 校验，
    不能写成"等于 0 就是没跑过"。
    必须定义在 sensor_display_task **之前**（C 需先声明后使用）。 */
#if APP_TWDT_STARVE_DRILL == 1
#define TWDT_DRILL_LATCH_MAGIC 0x54574444u /* 'TWDD' */
RTC_NOINIT_ATTR static uint32_t s_twdt_drill_latch;
#endif /* APP_TWDT_STARVE_DRILL == 1：模式 2 用复位原因自限，不需要 RTC 门闩 */

/** @return true = 本次启动应当注入饥饿（且已置位门闩，保证只注入一次） */
static bool twdt_starve_drill_should_fire(void) {
#if APP_TWDT_STARVE_DRILL == 2
  /* 可重复演示模式：门闩来自"复位原因"本身，与 RTC 内存无关。
     上次复位若是本演练造成的 TWDT 崩溃 ⇒ 本次跳过（防无限重启循环）；
     否则（烧录 / EN / 软复位后的启动）⇒ 注入，因此每次复位都能重演。 */
  if (esp_reset_reason() == ESP_RST_TASK_WDT) {
    return false;
  }
#else
  if (s_twdt_drill_latch == TWDT_DRILL_LATCH_MAGIC) {
    return false; /* 已演练过 ⇒ 不再重复，避免无限重启循环 */
  }
#endif
  if (esp_timer_get_time() < (int64_t)APP_TWDT_STARVE_DELAY_MS * 1000) {
    return false; /* 还没到注入时刻 */
  }
#if APP_TWDT_STARVE_DRILL != 2
  s_twdt_drill_latch = TWDT_DRILL_LATCH_MAGIC;
#endif
  return true;
}
#endif /* APP_TWDT_STARVE_DRILL */

/* 【锚点 A2】IMU 环节：I2C → BMP280 → AHT20 → LSM6DS3 → 陀螺零偏校准。
   每个器件的结论用 boot_flow_log_line() 上报到引导页（成功行尾 ✅ / 失败整行红字），
   调试时按符号名下断点：debug/bp_boot_flow.gdb。 */
/** ① 设备就绪阶段：I2C 总线 → BMP280 → AHT20 → LSM6DS3 → 陀螺零偏 → 温漂模型 → IMU FIFO。
 *
 * 返回 false ⇒ **I2C 总线级失败**（i2cdev 的 init_desc 挂），调用方必须直接结束任务
 *   （原实现在这里就是 `return;`，因为本环节后面不会再推进，不返回会白等引导页超时）。
 * 返回 true ⇒ 后续环节已尽力跑完；**单个器件不在不代表失败**，各自的结论行走
 *   boot_flow_log_line() 的 ok 标志，主循环按 `imu_ok` / `sensor_env_*_present()` 降级运行。
 *
 * out_temp/out_hum/out_env_ok：AHT20 首采结果，供主循环变量赋初值（切页第一帧就有数）。
 * out_imu_ok：LSM6DS3 是否可用，主循环每拍据此决定要不要走 IMU 采样。 */
static bool sensor_display_bringup(float *out_temp, float *out_hum,
                                   bool *out_env_ok, bool *out_imu_ok) {
  // ── 1. 初始化 I2C 总线（使用 esp-idf-lib i2cdev） ──
  // 注意：先初始化 BMP280（i2cdev 会自动创建 I2C bus handle）
  //       AHT20 复用同一总线，不需要第二次初始化
  boot_flow_report(BOOT_PART_IMU, 10, "正在初始化 I2C 总线");
  ESP_ERROR_CHECK(i2cdev_init());
  boot_flow_log_line("I2C总线就绪！", true);
  boot_flow_report(BOOT_PART_IMU, 20, "正在初始化 BMP280");

  // ── BMP280 初始化（设备层在 sensor_drivers.c，本文件只做日志/引导编排）──
  const esp_err_t bmp_er = sensor_env_init_bmp280();
  if (bmp_er == ESP_ERR_INVALID_STATE) {
    /* I2C 总线级失败（init_desc 挂）⇒ 本环节后面都不会再推进，这里直接报 100，
       否则引导页会一直等到 APP_BOOT_MAX_MS 才超时切页 */
    boot_flow_log_line("I2C总线初始化失败！", false);
    boot_flow_report(BOOT_PART_IMU, 100, "I2C 总线失败");
    return false;
  }
  /* 引导页结论行：中文短句（chip_id 已在设备层 ESP_LOGI 里打印，屏幕不占宽度） */
  boot_flow_log_line("BMP280气压计就绪！", sensor_env_bmp280_present());
  boot_flow_report(BOOT_PART_IMU, 30, "正在初始化 AHT20");

  // ── 2. 初始化 AHT20（复用 BMP280 创建的 I2C 总线；设备层在 sensor_drivers.c）──
  /* 首采结果暂存：主循环变量声明处用它初始化 temperature/humidity/
     env_temp_valid ⇒ 切页第一帧就有温湿度（不再等主循环 5s 边界）。 */
  float boot_env_temp = 0.0f;
  float boot_env_hum = 0.0f;
  bool boot_env_ok = false;

  const esp_err_t aht_er =
      sensor_env_init_aht20(&boot_env_temp, &boot_env_hum);
  if (aht_er == ESP_OK) {
    boot_env_ok = true;
    ESP_LOGI(TAG, "AHT20 就绪: 首次读数 %.1fC / %.1f%%", boot_env_temp,
             boot_env_hum);
    /* 立刻刷一次卡片：切页时标签里已经有文字，第一帧就有数 */
    env_publish(boot_env_temp, boot_env_hum, 0.0f, true);
    /* 引导页结论行：只放中文结论（18 号字一行放不下温度+湿度），
       首次读数走串口日志，两路都能确认 AHT20 真的出数 */
    boot_flow_log_line("温湿度传感器就绪！", true);
    ESP_LOGI("BOOT", "AHT20 首采 %.1f C / %.1f %%", boot_env_temp,
             boot_env_hum);
  } else if (sensor_env_aht20_present()) {
    /* 就绪了但首采失败：芯片在，只是这次没读到，主循环 5s 会重试 */
    ESP_LOGW(TAG, "AHT20 已就绪但首次读数失败: %s，稍后 5s 重试",
             esp_err_to_name(aht_er));
    boot_flow_log_line("AHT20读数失败！", false);
  } else if (aht_er == ESP_ERR_TIMEOUT) {
    ESP_LOGW(TAG, "AHT20 未就绪：温湿度显示 --，每 5s 仍会重试");
    boot_flow_log_line("AHT20未就绪！", false);
  } else {
    ESP_LOGW(TAG, "AHT20 软复位失败: %s（温湿度显示 --，每 5s 仍会重试）",
             esp_err_to_name(aht_er));
    boot_flow_log_line("AHT20复位失败！", false);
  }
  boot_flow_report(BOOT_PART_IMU, 40, "正在初始化陀螺仪");

  // ── 3. LSM6DS3（与屏幕共用 LCD_HOST，总线已由 lcd_init() 建好）──
  srand(esp_random());
  const bool imu_ok = (lsm6ds3_init_and_check() == ESP_OK);
  if (!imu_ok) {
    ESP_LOGW(TAG, "LSM6DS3 不可用：表盘/角度显示 --，其余功能继续");
  }
  boot_flow_log_line(imu_ok ? "LSM6DS3陀螺仪就绪！" : "LSM6DS3未找到！", imu_ok);

  /* ── 陀螺零偏校准：算法全部在驱动里（components/LSM6DS3/lsm6ds3.c 的
        lsm6ds3_calibrate_gyro()）：预热 200ms → 采 30 个样本（间隔 10ms）求平均
        → 单轴限幅 3 dps 判定。这里只负责进度上报与结论文案。
        校准成功后零偏存进驱动，主循环用 lsm6ds3_gyro_apply_bias() 扣掉，
        所以这里不再需要往外传 gyro_bias[]。
        校准失败只影响精度，不影响功能。 ── */
  boot_flow_report(BOOT_PART_IMU, 55, "正在校准陀螺仪零偏");
  if (imu_ok) {
    lsm6ds3_gyro_calib_cfg_t cal_cfg;
    lsm6ds3_gyro_calib_defaults(&cal_cfg);
    /* 驱动内部按 0..100 回调 → 桥接成 IMU 环节的 55%..100% */
    cal_cfg.progress = gyro_calib_progress;

    lsm6ds3_gyro_bias_t gyro_bias = {0.0f, 0.0f, 0.0f, 0u};
    const esp_err_t cal_ret =
        lsm6ds3_calibrate_gyro(s_lsm6ds3, &cal_cfg, &gyro_bias);
    if (cal_ret == ESP_OK) {
      /* 引导页结论行：只放中文结论（18 号字放不下三个零偏数值），
         零偏值走串口日志 */
      ESP_LOGI(TAG, "陀螺零偏: X %.2f Y %.2f Z %.2f dps (n=%u)",
               gyro_bias.x_dps, gyro_bias.y_dps, gyro_bias.z_dps,
               (unsigned)gyro_bias.samples_used);
      boot_flow_log_line("陀螺仪零偏校准完成！", true);
    } else {
      /* 限幅超限（疑似开机时在动）或有效样本不足：不采纳，yaw 按不扣零偏走 */
      ESP_LOGW(TAG, "陀螺零偏未采纳(%s)：X %.2f Y %.2f Z %.2f dps (n=%u)",
               esp_err_to_name(cal_ret), gyro_bias.x_dps, gyro_bias.y_dps,
               gyro_bias.z_dps, (unsigned)gyro_bias.samples_used);
      boot_flow_log_line("陀螺仪零偏校准跳过！", false);
    }
  }

#if APP_GYRO_TEMPCAL
  /* ── 温漂补偿初始化 ──
     驱动里那次 calibrate_gyro 只给出"开机温度下"的一个固定零偏；
     本模块在此基础上叠加「零偏-温度」模型，专门压制运行中的慢漂。
     接线关系：
       · gyro_tempcal_init()      —— 建互斥 + 从 NVS 读回历史模型；
       · gyro_tempcal_start_session() —— 开一轮自动标定（冷启动升温扫描）；
     标定是**后台进行**的（由主循环每拍喂样本驱动），不在这里阻塞引导页，
     所以引导页进度不受影响、开机时长也不变。
     已有历史模型时，init() 里就已经生效 —— 即使本轮标定没凑够温度跨度，
     本次运行的温漂补偿也不会缺席。 */
  if (imu_ok) {
    const esp_err_t tc_ret = gyro_tempcal_init();
    if (tc_ret == ESP_OK) {
      const gyro_tempcal_status_t tc = gyro_tempcal_get_status();
      if (tc.valid) {
        char tc_line[40];
        snprintf(tc_line, sizeof(tc_line), "温漂模型已载入！%u点",
                 (unsigned)tc.model.points_used);
        boot_flow_log_line(tc_line, true);
      } else {
        boot_flow_log_line("温漂模型：待标定", true);
      }
      /* 会话即使失败也不影响功能（退化为"只有固定零偏"），故不检查返回值。 */
      (void)gyro_tempcal_start_session();
    } else {
      ESP_LOGW(TAG, "温漂模块初始化失败(%s)：退化为仅开机固定零偏",
               esp_err_to_name(tc_ret));
      boot_flow_log_line("温漂模型：不可用", false);
    }
  }
#endif /* APP_GYRO_TEMPCAL */

#if APP_IMU_FIFO_SOURCE
  /* ── IMU FIFO 源：GPIO46 INT1 配置 + ISR 注册 + 启动采样任务 ──
     顺序有讲究：**先装 ISR，再启动 FIFO 任务**。
     反过来会有竞态：FIFO 一开硬件就可能拉 INT1，
     而那时 ISR 还没注册 ⇒ 首次通知丢失（不致命，但要等下一个水印周期，
     平白晚 500 ms 才有第一帧数据）。
     注：GPIO 的 ISR service 是全局资源，只应安装一次；
     这里用 ESP_ERR_INVALID_STATE 容忍"已被别处安装"。

     ⚠️ 本段落必须留在**本任务内**（不能搬到 app_main）：它依赖 imu_ok，
     而 imu_ok 是本任务里 lsm6ds3_init_and_check() 的局部结果。
     放这里还有个额外好处：FIFO 任务由本任务创建 ⇒ 与主循环同核，
     两者共享 SPI 总线的抢占节奏可预期（见 imu_source_init 的说明）。 */
  if (imu_ok) {
    const gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << PIN_LSM6DS3_INT1,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        /* ⚠️ 必须是**边沿**触发，不能用 GPIO_INTR_HIGH_LEVEL（实机踩过的坑）：
         *
         * INT1 由驱动配成锁存型（TAP_CFG1.LIR=1），水印事件把引脚拉高并保持。
         * 若这里用电平触发，会形成 ISR 风暴：
         *   电平高 → ISR 触发 → ISR 只发通知、不读 FIFO（读 FIFO 归任务）
         *   → 电平仍高 → ISR 立即再触发 → ……
         * 实测现象：`Interrupt wdt timeout on CPU1`，
         *   gpio_isr_loop() 在 ISR 上下文被反复调用，300 ms 内中断看门狗 panic，
         *   设备陷入重启循环。
         *
         * 用电平触发时的正确写法是"ISR 内必须消除中断源"（读 FIFO 排空水位），
         * 但那会把 SPI 事务塞进 ISR —— 正是本项目要避免的。
         * 所以走"锁存 + 边沿"：一个水印事件 = 一次中断，
         * 消除锁存由任务侧的 lsm6ds3_fifo_status()（读状态寄存器）顺带完成。 */
        .intr_type = GPIO_INTR_POSEDGE,
    };
    esp_err_t gpio_ret = gpio_config(&int_cfg);
    if (gpio_ret == ESP_OK) {
      const esp_err_t isr_ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
      if (isr_ret == ESP_OK || isr_ret == ESP_ERR_INVALID_STATE) {
        gpio_ret = gpio_isr_handler_add(PIN_LSM6DS3_INT1, lsm6ds3_int1_isr, NULL);
      } else {
        gpio_ret = isr_ret;
      }
    }

    if (gpio_ret == ESP_OK) {
      const esp_err_t src_ret = imu_source_init(s_lsm6ds3);
      if (src_ret == ESP_OK) {
        /* ⚠️ 这里**故意不置位** s_imu_fifo_ready。
           init 成功只代表寄存器写进去了，不代表数据在流
           （INT1 未接出 / 中断不触发 ⇒ 任务空等 ⇒ 环缓恒空）。
           置位推迟到主循环**首次真的取到帧**的那一刻，
           详见 s_imu_fifo_ready 的声明注释。
           在此之前主循环用直读顶着，功能不受影响。 */
        boot_flow_log_line("IMU FIFO 采样已启用！", true);
      } else {
        /* 启动失败不致命：下面的主循环会走直读路径（见 s_imu_fifo_ready）。 */
        ESP_LOGW(TAG, "IMU FIFO 源启动失败(%s)：回退到主循环直读",
                 esp_err_to_name(src_ret));
        boot_flow_log_line("IMU FIFO 不可用，用直读", false);
      }
    } else {
      ESP_LOGW(TAG, "INT1(GPIO%d) 配置失败(%s)：回退到主循环直读",
               (int)PIN_LSM6DS3_INT1, esp_err_to_name(gpio_ret));
      boot_flow_log_line("INT1 配置失败，用直读", false);
    }
  }
#endif /* APP_IMU_FIFO_SOURCE */

  boot_flow_report(BOOT_PART_IMU, 100, imu_ok ? "传感器全部就绪" : "陀螺仪不可用");

  *out_temp = boot_env_temp;
  *out_hum = boot_env_hum;
  *out_env_ok = boot_env_ok;
  *out_imu_ok = imu_ok;
  return true;
}

/** ② 环境量轮询：每拍检查一次 AHT20 / BMP280 的转换结果（非阻塞）。
 *
 * 两个器件都已在 5s 节拍上被触发过转换，这里只做"到点没到点"的读取：
 *   · 未在测量 ⇒ 一次空判断（纳秒级），直接返回；
 *   · 转换中    ⇒ poll 返回 ESP_ERR_NOT_FINISHED，静默跳过本拍；
 *   · 出结果    ⇒ 写回 *temperature / *humidity / *pressure 并刷新 GUI 卡片。
 *
 * 环境量由调用方持有（原为 sensor_display_task 的局部变量），所以按指针进出；
 * *env_temp_valid 的语义是"AHT20 是否**成功读到过**值"，一旦为真不再回退。 */
static void sensor_display_poll_env(float *temperature, float *humidity,
                                    float *pressure, bool *env_temp_valid) {
  /* ── AHT20：每拍检查一次结果（未在测量时只是一次空判断，几乎零开销） ──
     读到新值立刻刷卡片；ESP_ERR_NOT_FINISHED = 还没转换完，静默跳过本拍。 */
  if (sensor_env_aht20_measuring()) {
    const esp_err_t ret_aht = sensor_env_poll_aht20(temperature, humidity);
    if (ret_aht == ESP_OK) {
      *env_temp_valid = true;
      env_publish(*temperature, *humidity, *pressure, *env_temp_valid);
      /* 【阶段 2b / 第四梯队】L3 心跳：环境量流水线关口（**AHT20 自己那条**）。
         2026-09-25 拆两源：原先 AHT20 与 BMP280 共用一条
         HB_ENV_MEASUREMENT（"任一器件出数即健康"）⇒ 单器件掉线会被另一个
         器件**喂饱**，心跳不动、ENV_STALL 也不置位（P1-2 实测：只掉 AHT20
         时屏幕/ringlog/errlog 三通道零痕迹，只有串口留 36 条 W）。
         现在每个器件各一条独立源 —— 一个器件不出数只影响它自己那一源，
         既保住了"一个坏了不连带另一个"，又让单器件掉线**可见**。 */
      heartbeat_feed(HB_ENV_AHT20);
    } else if (ret_aht != ESP_ERR_NOT_FINISHED) {
      ESP_LOGW(TAG, "AHT20 read failed (ret=%d), keeping last values",
               ret_aht);
    }
  }

  /* ── BMP280：同上，每拍只做一次空判断 + 到点后一次 I2C 读 ──
     转换约 21ms；dt 粒度 10ms ⇒ 触发后第 3~4 拍读到结果。 */
  if (sensor_env_bmp280_measuring()) {
    float bmp280_temp = 0.0f;
    float pressure_pa = 0.0f;
    const esp_err_t ret_p =
        sensor_env_poll_bmp280(&bmp280_temp, &pressure_pa);
    if (ret_p == ESP_OK) {
      *pressure = pressure_pa / 1000.0f; /* Pa -> kPa */
      env_publish(*temperature, *humidity, *pressure, *env_temp_valid);
      /* 【阶段 2b / 第四梯队】L3 心跳：环境量流水线关口（**BMP280 自己那条**）。
         与 AHT20 侧各喂各的源，理由见上面 AHT20 分支的注释。 */
      heartbeat_feed(HB_ENV_BMP280);
    } else if (ret_p != ESP_ERR_NOT_FINISHED) {
      ESP_LOGW(TAG, "BMP280 read failed (ret=%d), keeping last values", ret_p);
    }
    (void)bmp280_temp; /* 温度以 AHT20 为准 */
  }
}

/** ③ 1 Hz 汇聚上报（调用方负责按 `tick_now % 20` 打节拍）。
 *
 * 为什么这十几件事挤在一个函数里而不是再拆：它们**必须同源同拍**——
 *   采样率统计 → 状态栏刷新 → 健康位判定 → 健康位日志 → 1 Hz 业务日志 →
 *   FIFO 观测量 → 栈/堆水位 → 心跳汇报 → 温漂进度 → ringlog 镜像，
 *   拆开会出现"屏幕显示的与日志记录的不同秒"的错位（原注释对此有专门说明）。
 *
 * 读写分工：
 *   · temperature/humidity/pressure、roll/pitch/yaw 只读（用于状态栏与 1 Hz 日志）；
 *   · *imu_frame_cnt / *rate_window_start 进出——本函数读完即清零并重置窗口；
 *   · gap_max_plain_ms / gap_max_report_ms 按值传入（调用方随后清零，见主循环）
 *     ——【第四梯队 · R5-1】本秒内 core1 **两类拍**（常规拍 / 含 1 Hz 汇聚块的拍）
 *     各自的最大间隔，只用于 1 Hz 并发观测量那一行。分两桶的理由见主循环注释。
 *
 * 函数内的 static 局部量（健康位上/下一次、FIFO 计数上一次）语义与拆分前一致：
 * 只有本任务会调用，且节拍不变 ⇒ 仍是"跨 1s 记忆"。 */
static void sensor_display_report_1hz(float temperature, float humidity,
                                      float pressure, float roll, float pitch,
                                      float yaw, uint32_t *imu_frame_cnt,
                                      TickType_t *rate_window_start,
                                      uint32_t gap_max_plain_ms,
                                      uint32_t gap_max_report_ms) {
  /* 采样率按真实经过时间算（原来写死 *2 会把 20Hz 显示成 40Hz；
     AHT20 已改为非阻塞，窗口现在接近整 1s） */
  const TickType_t rate_now = xTaskGetTickCount();
  const uint32_t window_ms =
      (uint32_t)((rate_now - *rate_window_start) * portTICK_PERIOD_MS);
  const int imu_rate_hz =
      window_ms
          ? (int)(((*imu_frame_cnt) * 1000u + window_ms / 2u) / window_ms)
          : 0;
  *rate_window_start = rate_now;
  *imu_frame_cnt = 0;

  /* ── 状态栏数据：右上角 = IMU 采样率 + NTP 北京时间（未同步 → --:--），
        桌面时钟页 = 中文日期行 + 七段 HH:MM ──
     时间取不到（还没授时成功）时 time_valid = false，界面显示占位符。 */
  uint8_t time_hour = 0;
  uint8_t time_min = 0;
  uint8_t time_sec = 0;
  /* 时:分:秒 一次取回（time_sync_get_hms 内部 new 一次 time()+localtime_r，
     比先调 get_hhmm 再单独取秒少一次系统调用）。
     秒**只给 ② 页冒号秒闪用**，不参与任何时间判据（见 gui.h 的字段注释）。 */
  const bool time_ok =
      time_sync_get_hms(&time_hour, &time_min, &time_sec);
  uint16_t date_year = 0;
  uint8_t date_month = 0;
  uint8_t date_day = 0;
  uint8_t date_wday = 0;
  const bool date_ok =
      time_sync_get_ymd(&date_year, &date_month, &date_day, &date_wday);

  /* ── 【P1-4】传感器健康位：把"静默降级"变成界面可见 + 日志可查 ──
     解决 R6 / §3.5-3 的原始诉求（降级状态此前只出现在引导页一次性文字里，
     主界面只能靠"卡片数值不更新"间接判断）。

     为什么在这里算：数据源分属三处 —— 两个 present 标志在 main.c、
     停滞状态在 heartbeat、FIFO 溢出在 imu_source —— 只有 1 Hz 这个
     汇聚点能同时看到。放在 1 Hz 节拍上开销可忽略，且与状态栏**同一次
     刷新**写入，不会出现"健康位与其它字段不同秒"的错位。

     ⚠️ 两类判据的时会语义不同，不要混：
       · present 标志（器件缺失）—— 开机时没应答 ⇒ **永久降级**（事实，不恢复）
       · 停滞 / 溢出           —— "当前是否正在发生" ⇒ **可自愈**（不 latch） */
  uint8_t sensor_health = 0u;
  if (!sensor_env_aht20_present()) {
    sensor_health |= GUI_HEALTH_AHT20_DOWN;
  }
  if (!sensor_env_bmp280_present()) {
    sensor_health |= GUI_HEALTH_BMP280_DOWN;
  }
  const heartbeat_liveness_t live = heartbeat_liveness();
  if (live.valid) {
    if ((live.stalled_mask & (1u << HB_SENSOR_ATTITUDE)) != 0u) {
      sensor_health |= GUI_HEALTH_IMU_DOWN;
    }
    /* 【第四梯队 · 心跳拆两源】任一条环境量心跳停滞 ⇒ 置 ENV_STALL。
       语义变化（本次有意收紧）：原先两器件共用一条源 ⇒ 只有"两个器件
       同时掉线"才置位；现在 AHT20 或 BMP280 **任一**掉线即置位 ——
       这正是"单器件掉线可见"的落地方式。 */
    if ((live.stalled_mask &
         ((1u << HB_ENV_AHT20) | (1u << HB_ENV_BMP280))) != 0u) {
      sensor_health |= GUI_HEALTH_ENV_STALL;
    }
  }
  /* FIFO 溢出判据 = "**本秒内**计数有没有增长"，不是"累计值 > 0"：
     累计值一旦 >0 就永远非 0，会把一次瞬时溢出永久显示成故障。
     （imu_source 的 lvl/max 是水位，ovf 才是丢帧计数。） */
  static uint32_t s_health_prev_ovf = 0u;
  if (s_imu_fifo_ready) {
    const uint32_t ovf_now = imu_source_get_status().overrun_count;
    if (ovf_now != s_health_prev_ovf) {
      s_health_prev_ovf = ovf_now;
      sensor_health |= GUI_HEALTH_IMU_OVERRUN;
    }
  }

  /* 【P1-4 演练】注入一个假的降级位，让"健康位 → 界面标记 + 日志"
     这条链路真的被执行一次。注入点必须在**状态刷新之前** ——
     放在之后会变成"界面按 0x00 刷新、日志按 0xXX 记录"，两条证据不同源。 */
#if APP_HEALTH_DRILL == 1
  sensor_health |= GUI_HEALTH_BMP280_DOWN;
#elif APP_HEALTH_DRILL == 2
  sensor_health |= GUI_HEALTH_IMU_DOWN;
#endif

  const gui_status_t status = {
      .rssi_dbm = wifi_get_rssi(),
      .wifi_connected = wifi_is_connected(),
      .uptime_s =
          (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS / 1000u),
      .imu_rate_hz = imu_rate_hz,
      .time_valid = time_ok,
      .hour = time_hour,
      .minute = time_min,
      .second = time_sec,
      .year = date_ok ? date_year : 0,
      .month = date_ok ? date_month : 0,
      .day = date_ok ? date_day : 0,
      .weekday = date_ok ? date_wday : 0,
      .sensor_health = sensor_health};
  gui_update_status(&status);

  /* 健康位**变化时**才打日志（不是每秒打）。
     屏幕上只有一个 "!" / 一个短码，**完整位图只在这一行**；
     放在这里与状态栏刷新同源，保证"屏幕显示什么、日志就写什么"。 */
  static uint8_t s_health_prev = 0xFFu; /* 0xFF = 本次开机还没报过 */
  if (sensor_health != s_health_prev) {
    if (sensor_health == 0u) {
      ESP_LOGI(TAG, "传感器健康位: 0x00 全部正常（%s）",
               (s_health_prev == 0xFFu) ? "首次检查" : "已恢复");
    } else {
      /* 最长 9+13+15+14+12 = 63 字节，缓冲 96 足够（无需截断处理） */
      char hb[96];
      snprintf(hb, sizeof(hb), "%s%s%s%s%s",
               (sensor_health & GUI_HEALTH_IMU_DOWN) ? "IMU_DOWN " : "",
               (sensor_health & GUI_HEALTH_IMU_OVERRUN) ? "FIFO_OVERRUN "
                                                        : "",
               (sensor_health & GUI_HEALTH_BMP280_DOWN) ? "BMP280_MISSING "
                                                        : "",
               (sensor_health & GUI_HEALTH_AHT20_DOWN) ? "AHT20_MISSING "
                                                       : "",
               (sensor_health & GUI_HEALTH_ENV_STALL) ? "ENV_STALLED " : "");
      ESP_LOGW(TAG, "传感器健康位: 0x%02X %s", (unsigned)sensor_health, hb);
    }
    s_health_prev = sensor_health;
  }

  char time_text[12];
  if (time_ok) {
    /* 带上秒：1 Hz 日志里秒应逐行 +1（是"时间链路在走"的最直接证据），
       同时能核验 ② 页冒号秒闪的相位来源。 */
    snprintf(time_text, sizeof(time_text), "%02u:%02u:%02u",
             (unsigned)time_hour, (unsigned)time_min, (unsigned)time_sec);
  } else {
    snprintf(time_text, sizeof(time_text), "--:--:--");
  }
  ESP_LOGI(TAG,
           "wifi: %d dBm, time: %s, T: %.1fC, H: %.1f%%, P: %.1f kPa, "
           "IMU %dHz (roll %.1f pitch %.1f yaw %.1f)",
           wifi_get_rssi(), time_text, temperature, humidity, pressure,
           imu_rate_hz, roll, pitch, yaw);

#if APP_IMU_FIFO_SOURCE
  /* 【A-1 观测】FIFO 源生效后，把"取值路径健康度"并入这条 1 Hz 日志。
     这一行是判断"FIFO 是否真的在干活"的**唯一常驻证据**：
       · src=1      —— 标志已置位，主循环不再发 SPI（0 = 仍在直读兜底）
       · pub=N/s    —— 环缓发布速率，应 ≈ 100（传感器 FIFO 100 Hz）
       · bat=N/s    —— SPI 批读次数，应 ≈ 2（水印 50 帧 / 100 Hz = 500 ms）
       · ovf / err  —— > 0 说明读得慢 / 读失败，需立刻关注
     三者同时看才能区分"数据在流但取值慢"与"任务根本没跑"。 */
  if (s_imu_fifo_ready) {
    static uint32_t s_prev_pub = 0u, s_prev_bat = 0u, s_prev_ovf = 0u,
                    s_prev_err = 0u;
    const imu_source_status_t fs = imu_source_get_status();
    ESP_LOGI(TAG,
             "  └ FIFO src=1 pub=%u/s bat=%u/s ovf=%u(+%u) err=%u(+%u) "
             "lvl=%u max=%u",
             (unsigned)(fs.published - s_prev_pub),
             (unsigned)(fs.batch_count - s_prev_bat), (unsigned)fs.overrun_count,
             (unsigned)(fs.overrun_count - s_prev_ovf),
             (unsigned)fs.read_error_count,
             (unsigned)(fs.read_error_count - s_prev_err),
             (unsigned)fs.last_level_words, (unsigned)fs.max_level_words);
    s_prev_pub = fs.published;
    s_prev_bat = fs.batch_count;
    s_prev_ovf = fs.overrun_count;
    s_prev_err = fs.read_error_count;
  }
#endif

  /* 【阶段 0 观测】长期采样点：app_main 在引导结束后已自删，这里承接
     "运行期持续记录栈/堆水位"的职责，与 1 Hz 状态日志同频。
     这正是回答"PSRAM+CLIB malloc 会不会长期碎片化"所必需的数据源。 */
  diag_periodic();

  /* 【阶段 2b / 第四梯队】心跳统计。**四条**流水线的累计成功产出次数放在同一条
     日志里，便于一眼看出"哪条没在动"：
       hb_sensor_attitude 应约 20/s（每拍 +1）
       hb_env_aht20       每个 5s 测量周期 +1（≈0.2 Hz）
       hb_env_bmp280      每个 5s 测量周期 +1（≈0.2 Hz）
       hb_wifi_link       约每 10s +1（稳态检查节拍）
     ⚠️ 拆两源前的口径是"hb_env_measurement 每 5s 周期 **+2**（0.4 Hz）"，
        判读时要靠"增量是不是偶数"**反推**是哪一个器件掉了；现在两条源各自
        独立，直接看是哪一条停了即可（见 heartbeat.h 的 HB_ENV_AHT20 注释）。
     heartbeat_report() 内部还会做两件事：逐源检查是否停滞（超阈值打 E 级
     「假活告警」），以及把阶段 2a 的 TWDT ISR 事件搬运到 RTC 黑匣子。 */
  heartbeat_report();

  /* 【第四梯队 · R5】并发量化判据 —— 这是 R5 剩余两条"先补判据"的落地。
     R5 第 1 条（跨核 IPI / 缓存抖动）与第 3 条（LVGL 锁竞争上界）此前都判为
     "无可观测手段"，本行就是补上的那个手段，三个量各自回答一个问题：
       · core1 拍间隔 max（目标 50 ms）—— core1 被 core0/兄弟任务拖长的最坏值；
       · LVGL 锁 max / 极值（µs）—— 取锁等待的**长尾**（均值会把尖峰摊平，
         而锁竞争的全部危害都在尖峰上：它直接加进本任务的单拍耗时）；
       · 取锁 / 超时次数 —— 超时非 0 表示确有调用点没拿到锁（该次业务被跳过）。
     ⚠️ 本行只**观察**、不改变任何行为；这里不设阈值、不告警 ——
        阈值要等实测数据出来后再定（"先补判据再决定动不动"的原意）。 */
  {
    uint32_t lock_max_us = 0u, lock_worst_us = 0u, lock_cnt = 0u, lock_to = 0u;
    gui_lock_stats(&lock_max_us, &lock_worst_us, &lock_cnt, &lock_to);
    ESP_LOGI(TAG,
             "  └ 并发: core1 拍间隔 常规 max=%u ms / 含汇聚块 max=%u ms "
             "| LVGL 锁 max=%u us 极值=%u us 取锁=%u 超时=%u",
             (unsigned)gap_max_plain_ms, (unsigned)gap_max_report_ms,
             (unsigned)lock_max_us, (unsigned)lock_worst_us,
             (unsigned)lock_cnt, (unsigned)lock_to);
  }

#if APP_GYRO_TEMPCAL
  /* ── 温漂标定进度：仅在采集会话进行中打印，避免稳态刷屏 ──
     目的：现场肉眼确认"点有没有在攒、温度有没有在爬"。
     一个会话通常 3~5 分钟（6 点 × 30s + 拟合），完成后自动静默。
     拟合成功/失败都会各自打一条日志（见 gyro_tempcal.c）。 */
  {
    const gyro_tempcal_status_t tc = gyro_tempcal_get_status();
    if (tc.session_active) {
      ESP_LOGI(TAG,
               "温漂标定中: 点数 %u/%u, 芯片温度 %.1fC, 已试 %u 轮(失败 %u)",
               (unsigned)tc.points_collected,
               (unsigned)GYRO_TEMPCAL_POINTS_PER_COMBO, tc.last_temp_c,
               (unsigned)tc.combos_done, (unsigned)tc.combos_failed);
    } else if (tc.valid) {
      /* 稳态：低频确认修正量仍在被施加（每 1s 一条，与其它状态行同频；
         数值含义 = 当前温度相对模型参考温度扣掉的三轴零偏量）。 */
      ESP_LOGD(TAG, "温漂修正量: X %+.3f Y %+.3f Z %+.3f dps",
               tc.current_bias[0], tc.current_bias[1], tc.current_bias[2]);
    }
  }
#endif /* APP_GYRO_TEMPCAL */

  /* 【阶段 0.5】把 1 Hz 诊断粒度的结论镜像进 PSRAM 环形区。
     为什么值得单独存：这条行是**唯一的**"业务全貌"时间序列
     （RSSI/温度/湿度/气压/IMU 频率/姿态角）。RTC 黑匣子只存计数与水位，
     存不下它；而它恰恰是判断"现场那一刻发生了什么"最直接的证据。
     8h soak 实测该行约占日志总量的 1/3，32 KB 窗口仍可覆盖约 90 s。 */
  ringlog_writef("MAIN",
                 "wifi=%ddBm time=%s T=%.1fC H=%.1f%% P=%.1fkPa IMU=%dHz",
                 wifi_get_rssi(), time_text, temperature, humidity, pressure,
                 imu_rate_hz);
}

static void sensor_display_task(void *pvParameters) {
  ESP_LOGI(TAG, "Sensor/Display task started on core %d", xPortGetCoreID());

  /* ── ① 设备就绪（I2C / BMP280 / AHT20 / LSM6DS3 / 零偏 / 温漂 / IMU FIFO）──
     全部细节见 sensor_display_bringup()；返回 false 表示 I2C 总线级失败，
     本任务后续环节都不可能推进 ⇒ 直接结束（与原实现的 `return;` 等价）。 */
  float boot_env_temp = 0.0f;
  float boot_env_hum = 0.0f;
  bool boot_env_ok = false;
  bool imu_ok = false;
  if (!sensor_display_bringup(&boot_env_temp, &boot_env_hum, &boot_env_ok,
                              &imu_ok)) {
    return;
  }

  /* 引导阶段已首采一次（见上面的 AHT20 段）⇒ 直接用它的结果初始化，
     主界面第一帧就有温湿度，不必等主循环 5s 边界。气压仍由主循环的
     BMP280 forced 转换出值（首采只做 AHT20，方案 A 不改气压路径）。 */
  float temperature = boot_env_temp;
  float humidity = boot_env_hum;
  float pressure = 0.0f;
  bool env_temp_valid = boot_env_ok; /* AHT20 是否已成功读到过值 */

  /* 【锚点 A5】主循环 50ms 节拍（哨兵断点放在这里的常驻行：1 Hz ⇒ GDB 的
     continue 最多等 ~1 s，不会因为断点被删光而永久挂住）。
     每拍：一次 SPI 事务读回 14 字节 IMU 帧 → 互补滤波解算姿态 → 刷 GUI，
           并顺带轮询 AHT20 / BMP280 结果（均非阻塞，没转换完就跳过本拍）；
     每 20 拍（1s）：采样率统计 + WiFi RSSI + 状态栏 + 串口日志（用缓存值）；
     每 100 拍（5s）：触发 AHT20 与 BMP280 各一次（只发命令，不等结果）。
     gui_* 接口自带互斥锁与变化节流，这里不直接调用任何 LVGL 函数。
     单拍不让出上限：正常 ~50ms；最坏 = 一次 I2C 事务取锁失败
     （CONFIG_I2CDEV_TIMEOUT=1000）⇒ 1000ms，且每拍至多一次事务。 */
  const TickType_t period = pdMS_TO_TICKS(50);
  TickType_t last_wake = xTaskGetTickCount();
  TickType_t rate_window_start = last_wake; /* 采样率统计窗口起点 */
  uint32_t tick = 0;
  uint32_t imu_frame_cnt = 0;
  float roll = 0.0f, pitch = 0.0f, yaw = 0.0f;

  /* ── 互补滤波积分步长 dt ──
     原来写死 0.05f，隐含假设"每拍一定正好间隔 50ms"。该假设不成立：
       · vTaskDelayUntil 只保证"不早于"目标时刻唤醒，被高优先级任务抢占后
         实际间隔会变长（LVGL 刷屏、USB-Serial-JTAG 任务都会抢占）；
       · 一旦某拍被拖长而 dt 仍按 0.05 积分，陀螺积分项就系统性偏小，
         roll/pitch 会朝加速度校正方向漂，姿态逐渐失真。
     现在用 esp_timer_get_time()（µs，64 位单调）实测相邻两拍的真实间隔。
     钳位下限 1ms：防首拍 dt=0 或时间源异常导致光积分不出东西；
     钳位上限 100ms：防长时间滞回（看门狗复位前、断点停留）后
                     "一拍补几十拍"式积分，那会把姿态甩到离谱值。
     注：断点调试时 GDB 停住的时长同样会被计入 dt，上限钳位在此正是兜底。
     限值宏 IMU_DT_MIN_S / IMU_DT_MAX_S 定义在上方；钳位函数改用共享的
     gui_clampf()（见上方去重说明）。 */
  int64_t last_imu_us = esp_timer_get_time();

  /* 【第四梯队 · R5-1】core1 主循环**最大拍间隔**（跨核 IPI / 缓存抖动的可观测代理）。
     R5 第 1 条（WiFi 射频中断与 SNTP 回调在 core0 产生跨核 IPI、污染 core1 缓存）
     一直判为"无观测手段可量化"。拍间隔就是它的**可见后果**：
     本任务目标 50 ms 一拍，任何来自 core0 的干扰、任何兄弟任务抢占、
     任何长 I2C/SPI 事务，都会把某一拍拉长 ⇒ 窗口内取最大值即可量化，
     不需要（也无法）直接去数 IPI。
     ⚠️ 与互补滤波的 dt 不是同一个量：dt 被钳在 [1ms, 100ms]，被钳掉的
        那部分恰恰是这里要看的东西 ⇒ 本值取**未钳位**的真实间隔。

     🔴 **必须分两桶统计（首次实测后加的）**：第一版只记一个 max，实测
     中位数 87 ms 看着像"每拍都超标"，其实是被一个**确定性成本**带偏了 ——
     每 1 Hz 窗口里恰好有一拍要跑汇聚块（打 7 行日志 + diag + 心跳 + 并发），
     那一拍必然长于其余 19 拍。把它和"常规拍"混在一起统计，就等于让
     1 Hz 的成本掩盖掉真正想看的随机干扰。因此：
       · plain   —— **常规拍**的最大间隔 ⇒ 这才是 R5-1 要的量（随机干扰）；
       · report  —— **含 1 Hz 汇聚块那一拍**的最大间隔 ⇒ 确定性成本，单列。
     判读：plain 长期贴着 report 的值 ⇒ 干扰无处不在（真问题）；
           plain 明显小于 report ⇒ 长尖峰只来自汇聚块本身（预期，非故障）。 */
  int64_t last_loop_us = esp_timer_get_time();
  uint32_t gap_max_plain_ms = 0u;  /* 常规拍 */
  uint32_t gap_max_report_ms = 0u; /* 含 1 Hz 汇聚块的拍 */
  bool last_had_report = false;    /* 上一拍是否跑了汇聚块（决定本拍进哪个桶） */

  while (1) {
    /* 【第四梯队 · R5-1】本拍与上一拍的真实间隔（未钳位），按"上一拍是否
       含汇聚块"分桶取最大值。放在循环**最前**：这样计时窗口覆盖了上一拍
       末尾的 vTaskDelayUntil 与本次调度的全部等待时间。 */
    {
      const int64_t loop_now_us = esp_timer_get_time();
      const uint32_t gap_ms = (uint32_t)((loop_now_us - last_loop_us) / 1000);
      last_loop_us = loop_now_us;
      if (last_had_report) {
        if (gap_ms > gap_max_report_ms) {
          gap_max_report_ms = gap_ms;
        }
      } else if (gap_ms > gap_max_plain_ms) {
        gap_max_plain_ms = gap_ms;
      }
      last_had_report = false; /* 本拍自己还没跑过汇聚块 */
    }
    /* ── 按键事件处理（非阻塞）──
       事件由 button_ctl 的转发回调（跑在 iot_button 内部任务里）投进队列，
       在这里（**主循环自己的任务上下文**）取出并处理。

       为什么绕这一圈而不在回调里直接干活：
         回调不在本任务线程，直接碰 LVGL 会踩线程安全（本项目 LVGL 走
         esp_lvgl_port，必须持锁）；直接做耗时操作还会阻塞 iot_button
         的内部任务、拖垮去抖。转发一层把两件事解耦，详见 button_ctl.h。

       当前动作 = 只打日志（保持与迁移前一致的可见性）。
       下一步「按键跳转第三页面」就在这个 switch 里加分支调 gui 接口 ——
       此处是主循环上下文，调 LVGL 相关的 gui_* 封装是安全的。

       ⚠️ 这里**一次排空**，不是"每拍只取一条"（实测踩过的坑）：
         本循环 period = 50 ms（20 Hz）。原先每拍只取一条，前提是
         "人手操作不会积压" —— 那前提**只对边沿事件成立**。
         iot_button 的「长按保持」是驱动侧 50 Hz 的**周期性状态**，
         50 ms 只取一条时净积压 30 条/s，实测长按约 0.5 s 后队列即满，
         随后松手发出的「长按抬起/抬起/按压结束」被整批丢弃。
         现在两层防护：
           ① button_ctl 侧已把 LONG_HOLD 改为状态合并（不进队列）；
           ② 这里再排空一次作纵深防御。
         ⚠️ 用**有界**循环（上限 8 条/拍）而不是 `while (poll(...))`：
         长按期间每次 poll 都可能返回一条合并后的 LONG_HOLD，
         无界循环理论上会被它牵着走；有界上限同时保证单拍不会因此变长。 */
    {
      button_ctl_event_t btn_evt;
      for (int n = 0; n < 8 && button_ctl_poll_event(&btn_evt); ++n) {
        switch (btn_evt) {
        /* 【P0-2】单击 = 翻页：主界面 ↔ 姿态仪全屏页。
           这是用户可感知的语义动作 ⇒ 打日志 + 执行动作。 */
        case BUTTON_CTL_EVT_CLICK: {
          ESP_LOGI(TAG3, "按键事件：%s", button_ctl_event_name(btn_evt));
          const gui_page_t page_now = gui_page_toggle();
          ESP_LOGI(TAG3, "当前页面：%s", (page_now == GUI_PAGE_ATTITUDE)
                                           ? "姿态仪全屏页"
                                           : "主界面");
          break;
        }
        /* 只对"用户可感知的语义动作"打日志；按下/抬起/保持这类
           中间态事件量大且无信息量，静默跳过（迁移前是 8 种全打）。 */
        case BUTTON_CTL_EVT_DOUBLE_CLICK:
        case BUTTON_CTL_EVT_LONG_START:
        case BUTTON_CTL_EVT_LONG_UP:
          ESP_LOGI(TAG3, "按键事件：%s", button_ctl_event_name(btn_evt));
          break;
        default:
          break;
        }
      }
    }

    /* ── IMU 采样 + 姿态解算 ──
       取数路径由 APP_IMU_FIFO_SOURCE 选择：
         · FIFO 路径：imu_source 任务已在后台按 100 Hz 批采并发布，
           这里只做一次**内存读**（无锁、无 SPI、无阻塞）；
         · 直读路径：本拍发一次 14 B SPI 事务（改动前的原始行为）。
       两条路径产出的数据语义完全一致（都已换算、都已扣驱动零偏），
       所以下面的姿态解算代码对两者**完全共用**。 */
    const int64_t now_imu_us = esp_timer_get_time();
    if (imu_ok) {
      lsm6ds3_accel_t acc_cal;
      lsm6ds3_gyro_t gyro_cal;
      float chip_temp_c = 0.0f;
      bool have_frame = false;

#if APP_IMU_FIFO_SOURCE
      /* ── FIFO 路径（纯内存读，无 SPI、无阻塞、无锁）──
         ⚠️⚠️ 这里**不能**写 `if (s_imu_fifo_ready) { 取帧 }` ——
         那是一个逻辑死锁（实机定位到的第二个坑，比 SPI 并发更隐蔽）：

             if (s_imu_fifo_ready)  ...取帧, 成功则 have_frame = true
             if (have_frame && !s_imu_fifo_ready) ...置位 ready
             if (!have_frame) ...直读, have_frame = true

         置位判据在直读**之前**，而唯一能置位的条件 `have_frame`
         又只能由"已经进过取帧分支"来提供 —— 鸡生蛋：
             ready 为假 ⇒ 取帧分支被跳过 ⇒ have_frame 为假
             ⇒ 置位分支不执行 ⇒ ready 永远为假。

         实测现象极具迷惑性：**不崩溃、不告警、IMU 稳定停在 20 Hz**，
         同时 FIFO 任务确实发布过 150 帧（`get_latest` 返回 ESP_OK、
         `seq_probe=150`）—— 数据就在环缓里，主循环却永远取不到。

         正解：取帧**无条件进行**（它只是一次内存拷贝 + seq 校验，
         纳秒级成本，失败时返回 ESP_ERR_INVALID_STATE，无副作用），
         取到就置位。这样"首次成功取到帧"既是判据本身、又是判据的来源。 */
      {
        imu_sample_t smp;
        if (imu_source_get_latest(&smp, NULL) == ESP_OK) {
          have_frame = true;
          acc_cal.x_g = smp.accel_g[0];
          acc_cal.y_g = smp.accel_g[1];
          acc_cal.z_g = smp.accel_g[2];
          gyro_cal.x_dps = smp.gyro_dps[0];
          gyro_cal.y_dps = smp.gyro_dps[1];
          gyro_cal.z_dps = smp.gyro_dps[2];
          chip_temp_c = smp.chip_temp_c;

          /* 首次取到帧 ⇒ 此刻才敢宣布"FIFO 路径真的可用"，
             从下一拍起主循环彻底不再发 SPI。
             置位必须**在成功取到数据之后**，这是本标志防"静默失效"的
             关键（见其声明注释）：若 INT1 没接 / 任务没跑，这里永远
             取不到帧，标志保持 false，自动回退直读，姿态不会冻结。 */
          if (!s_imu_fifo_ready) {
            s_imu_fifo_ready = true;
            const imu_source_status_t st = imu_source_get_status();
            ESP_LOGI(TAG,
                     "IMU FIFO 路径确认可用（首帧已产出）：已发布 %u 帧、"
                     "批读 %u 次、溢出 %u、错误 %u",
                     (unsigned)st.published, (unsigned)st.batch_count,
                     (unsigned)st.overrun_count, (unsigned)st.read_error_count);
          }
        }
        /* 取不到（环缓还空着）⇒ have_frame 保持 false，本拍走直读兜底。
           这是冷启动最初 0~500 ms（等第一个水印）的正常状态，不是错误。 */
      }
#endif /* APP_IMU_FIFO_SOURCE */


      /* 直读路径。两种情况下会走到：
         · 编译期就选了直读（APP_IMU_FIFO_SOURCE=0）；
         · FIFO 源启动失败 ⇒ s_imu_fifo_ready 为 false ⇒ 自动回退。

         ⚠️⚠️ 必须持「总线锁」——这是 A-1 双跑最凶的一个坑：
         即便 s_imu_fifo_ready 还是 false（FIFO 尚未产出首帧），
         imu_source 的**后台任务已经起来了**，正在用同一个
         spi_device_t 跑 spi_device_transmit()。LSM6DS3 驱动内部
         没有互斥量，两个任务同时提交事务会让 SPI 驱动的事务队列
         错配 ⇒ spi_master.c 的 `assert(ret_trans == trans_desc)`
         触发 panic ⇒ 设备每 1~5 s 重启一次。

         超时取 50 ms（= 主循环一拍）：拿不到锁说明 FIFO 任务正忙，
         本拍跳过姿态更新即可（下一拍再说），**绝不能阻塞等待**，
         否则 I2C 的 1 s 超时叠加起来会把整拍拖长、拖垮采样率。 */
      if (!have_frame) {
#if APP_IMU_FIFO_SOURCE
        const bool bus_locked = imu_source_lock_bus(50u);
        if (bus_locked) {
#endif
          lsm6ds3_frame_t frame;
          if (lsm6ds3_read_all(s_lsm6ds3, &frame) == ESP_OK) {
            have_frame = true;
            /* 单位换算与零偏扣除都在驱动里做（灵敏度自动跟随量程，这里不再
               硬编码 0.061 mg/LSB / 8.75 mdps/LSB）。
               read_all() 已用一次事务读回温度+陀螺+加速度原始码，所以这里用
               from_raw + apply_bias，而不是再单读一次陀螺仪——两者结果完全一致，
               lsm6ds3_read_gyro_calibrated() 只是多一次 SPI 事务的版本。
               未校准成功时 apply_bias 是空操作（零偏全 0）。 */
            lsm6ds3_accel_from_raw(s_lsm6ds3, &frame.accel, &acc_cal);
            lsm6ds3_gyro_from_raw(s_lsm6ds3, &frame.gyro, &gyro_cal);
            lsm6ds3_gyro_apply_bias(s_lsm6ds3, &gyro_cal);

            /* 芯片温度：与陀螺/加速度同一次 SPI 事务读回（frame.temperature_raw），
               换算 25 + raw/16 (℃)（见 lsm6ds3.h 的字段注释）。
               ⚠️ 这里用的是**芯片温度**而不是 AHT20 的环境温度 —— 温漂的物理
                  来源是陀螺硅片自身的温度，两者在自发热工况下能差十几度。
               片内温度传感器的绝对精度一般（±2℃ 量级），但本模型只需要
               它的**相对变化**，而相对变化的线性度远好于绝对精度，够用。 */
            chip_temp_c = 25.0f + (float)frame.temperature_raw / 16.0f;
          }
#if APP_IMU_FIFO_SOURCE
          imu_source_unlock_bus();
        }
        /* 未取到锁 ⇒ 本拍静默跳过（不置 have_frame），
           下一拍重试；连续发生说明总线争用异常，靠 FIFO 溢出计数暴露。 */
#endif
      }

      if (have_frame) {
        imu_frame_cnt++;

        /* ── 「零偏 - 温度」修正（在驱动固定零偏之上叠加）──
           级联关系：驱动扣的是"开机温度下"的整体零偏，本模块扣的是
           "当前温度相对模型参考温度的增量"。两者不重复（见头文件说明）。
           feed() 是**无阻塞**的：它只是把样本累加进平均窗口、到边界时
           结算一个标定点；拟合+落盘只在攒够点时发生一次。

           姿态判据传的是**上一拍的** roll/pitch：本拍的新值在下面才算出来，
           而 20 Hz 的一拍延迟对 1 s 的采样窗口（20 帧）毫无影响。
           这样安排是为了让 feed() 保持在"换算完就喂"的位置，
           不必把温度修正逻辑拆到循环后半段去。 */
#if APP_GYRO_TEMPCAL
        {
          const float accel_mag_g =
              sqrtf(acc_cal.x_g * acc_cal.x_g + acc_cal.y_g * acc_cal.y_g +
                    acc_cal.z_g * acc_cal.z_g);
          const float gyro_dps[3] = {gyro_cal.x_dps, gyro_cal.y_dps,
                                     gyro_cal.z_dps};
          float gyro_temp_fixed[3] = {gyro_cal.x_dps, gyro_cal.y_dps,
                                      gyro_cal.z_dps};

          const bool tc_committed = gyro_tempcal_feed(
              chip_temp_c, gyro_dps, accel_mag_g, roll, pitch);
          if (tc_committed) {
            /* 拟合成功：给引导页/串口一条结论（引导页可能已切走，无副作用） */
            boot_flow_log_line("温漂模型标定完成！", true);
            ringlog_writef("GYROCAL", "温漂模型已更新并落盘");
          }

          (void)gyro_tempcal_apply(chip_temp_c, gyro_temp_fixed);
          gyro_cal.x_dps = gyro_temp_fixed[0];
          gyro_cal.y_dps = gyro_temp_fixed[1];
          gyro_cal.z_dps = gyro_temp_fixed[2];
        }
#endif /* APP_GYRO_TEMPCAL */

        const float ax = acc_cal.x_g;
        const float ay = acc_cal.y_g;
        const float az = acc_cal.z_g;
        const float gx = gyro_cal.x_dps;
        const float gy = gyro_cal.y_dps;
        const float gz = gyro_cal.z_dps;

        /* 加速度给出的重力方向角 */
        const float roll_acc = atan2f(ay, az) * 57.29578f;
        const float pitch_acc =
            atan2f(-ax, sqrtf(ay * ay + az * az)) * 57.29578f;

        /* 互补滤波（alpha = 0.98）：陀螺积分给高频，加速度做低频校正。
           dt 用本拍实测间隔（见循环外说明），不再写死 0.05f。 */
        const float dt = gui_clampf((float)(now_imu_us - last_imu_us) * 1e-6f,
                                    IMU_DT_MIN_S, IMU_DT_MAX_S);
        last_imu_us = now_imu_us;
        roll = 0.98f * (roll + gx * dt) + 0.02f * roll_acc;
        pitch = 0.98f * (pitch + gy * dt) + 0.02f * pitch_acc;
        /* 无磁力计：航向只能靠积分，所以零偏残差会直接变成航向漂移。
           现在零偏被扣了两层：驱动里的开机固定校准 + 上面的温度模型。
           温度模型的斜率残差仍在（拟合噪声、模型阶数），只是把"随温度
           单调累积的确定性慢漂"压掉，随机漂移依旧存在且必须靠磁力计才能
           根治 —— 本模块解决的是前者。 */
        yaw += gz * dt;
        if (yaw >= 180.0f) {
          yaw -= 360.0f;
        } else if (yaw < -180.0f) {
          yaw += 360.0f;
        }

        const gui_attitude_t attitude = {.roll_deg = roll,
                                         .pitch_deg = pitch,
                                         .yaw_deg = yaw,
                                         .accel_x_g = ax,
                                         .accel_y_g = ay,
                                         .accel_z_g = az,
                                         .valid = true};
        gui_update_attitude(&attitude);

        const gui_gyro_t gyro = {.gyro_x_dps = gx,
                                 .gyro_y_dps = gy,
                                 .gyro_z_dps = gz,
                                 .valid = true};
        gui_update_gyro(&gyro);

        /* 【阶段 2b】L3 心跳：姿态流水线关口。
           放在这里（而不是循环末尾）是**本模块存在的全部意义**：
           只有"帧读回成功 → 解算完成 → GUI 已接受"三件事都发生了，
           才算这条流水线真的产出了正确结果。
           若 lsm6ds3_read_all() 持续失败（传感器掉电 / SPI 被拉死），
           下面的 else 分支会接管，本行永不执行 ⇒ 2s 后 TWDT 告警
              "hb_sensor_attitude ... did not reset the watchdog in time"
           —— 而阶段 2a 的任务级订阅此刻毫无反应（任务仍在 50ms 节拍里
           正常喂狗）。这正是"任务活着但业务已死"的假活场景。 */
        heartbeat_feed(HB_SENSOR_ATTITUDE);
      } else {
        /* 本拍没拿到可用的 IMU 数据。按**运行时**状态区分语义：
             · FIFO 路径已确认可用（s_imu_fifo_ready=true）：
               只可能是"FIFO 任务一时没跟上"，属正常抖动，静默跳过即可；
               心跳不喂 ⇒ 若持续 2s 仍无数据，TWDT 会以"业务假活"告警，
               无需在此刷屏。
             · 尚未确认 FIFO（含冷启动最初一段、以及 FIFO/INT1 静默失效）：
               说明这一拍走的就是直读，而直读失败了，必须告警
               （传感器掉电 / SPI 被拉死）。 */
        if (!s_imu_fifo_ready) {
          ESP_LOGW(TAG, "lsm6ds3_read_all failed（直读路径）");
        }
      }
    }

    const uint32_t tick_now = ++tick;

    /* ── ② 环境量轮询（AHT20 / BMP280，非阻塞）── */
    sensor_display_poll_env(&temperature, &humidity, &pressure,
                            &env_temp_valid);

    /* ── 每 1s：采样率统计 + 状态栏 + 健康位 + 日志 + 心跳（详见该函数）──
       环境量与姿态角按值传入（只读）；两个统计量按指针进出（函数内会清零/重置）。 */
    if (tick_now % 20u == 0u) {
      sensor_display_report_1hz(temperature, humidity, pressure, roll, pitch,
                                yaw, &imu_frame_cnt, &rate_window_start,
                                gap_max_plain_ms, gap_max_report_ms);
      /* 【R5-1】窗口读走即清零 ⇒ 1 Hz 行里的两个 max 都是"本秒内"的；
         并标出本拍含汇聚块，供下一拍的间隔分桶。 */
      gap_max_plain_ms = 0u;
      gap_max_report_ms = 0u;
      last_had_report = true;
    }

    /* ── 每 5s：触发 AHT20 与 BMP280 各一次转换（forced） ──
       环境温湿度时间常数是分钟级，1Hz 采样没有信息量，只会让 AHT20 长期处于
       ~10% 的测量占空比（还有轻微自热）。降到 0.2Hz 后占空比 ~2%。
       触发与读数分离：这里只发触发命令，值由上面那两段 poll 在 100ms（AHT20）
       或 30~40ms（BMP280）后读到并刷卡片。
     */
    if (tick_now % 100u == 0u) {
      if (!sensor_env_aht20_measuring()) {
        const esp_err_t ret_aht = sensor_env_start_aht20();
        if (ret_aht != ESP_OK) {
          /* 引导阶段就没应答过（sensor_env_aht20_present()=false）的芯片降为 D 级：
             开机已有 W 级说明，这里再每 5s 刷屏没有信息量 */
          if (sensor_env_aht20_present()) {
            ESP_LOGW(TAG, "AHT20 trigger failed (ret=%d), keeping last values",
                     ret_aht);
          } else {
            ESP_LOGD(TAG, "AHT20 未就绪，跳过本次触发 (ret=%d)", ret_aht);
          }
        }
      }

      /* BMP280 只发触发，不再在这里等转换完：
         原来的 vTaskDelay(2)+3×vTaskDelay(1) 最多让出 50ms，
         加上 I2C 取锁失败（CONFIG_I2CDEV_TIMEOUT=1000）最坏 3020ms，
         是全项目唯一单拍逼近看门狗阈值的路径。
         现在值由上面那段 poll 在 3~4 拍后读到并刷卡片。 */
      if (sensor_env_bmp280_present() && !sensor_env_bmp280_measuring()) {
        const esp_err_t ret_p = sensor_env_start_bmp280();
        if (ret_p != ESP_OK) {
          ESP_LOGW(TAG, "BMP280 trigger failed (ret=%d), keeping last values",
                   ret_p);
        }
      }

      env_publish(temperature, humidity, pressure, env_temp_valid);
    }

#if APP_TWDT_STARVE_DRILL
    /* 【P0-1 演练】时间到了就停止喂狗并让出 CPU，等 TWDT 触发 panic。
       ⚠️ 用 vTaskDelay 而**不是**忙等：忙等会让 IWDT(800ms) 抢先，
          复位原因会变成 5 而不是 6。APP_TWDT_STARVE_DRILL=0 时不参与编译。 */
    if (twdt_starve_drill_should_fire()) {
      ESP_LOGW(TAG, "【P0-1 演练】本任务停止喂狗，预期 ≤5s 后 TWDT → panic → 复位");
      for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
    }
#endif /* APP_TWDT_STARVE_DRILL */

    /* 【阶段 2】喂 TWDT。放在让出之前：语义是"这一拍的业务逻辑已经跑完
       并且状态正常"。周期 period=50ms，远小于 5s 超时。
       若本任务在此之前的任何环节卡死，这一行就不会执行 ⇒ 5s 后 TWDT 告警。 */
    twdt_feed("sensor");

    vTaskDelayUntil(&last_wake, period);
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

void app_main(void) {
  ESP_LOGI(TAG, "app_main starting, creating tasks...");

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

  const BaseType_t task_sensor_ok = xTaskCreatePinnedToCore(
      sensor_display_task, "sensor_display_task", SENSOR_TASK_STACK_SIZE, NULL,
      3, &hdl_sensor, APP_CPU_NUM);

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

  /* ── 板载按键（GPIO4）──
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
     阈值 1000/300 由组件默认值提供（实物实测调准，见 button_ctl.h）。 */
  const button_ctl_cfg_t button_cfg = {
      .gpio_num = PIN_BUTTON,
      .active_level = true, /* 板载 KEY：按下为高电平 */
  };
  const esp_err_t button_ret = button_ctl_init(&button_cfg, NULL, NULL);
  if (button_ret != ESP_OK) {
    ESP_LOGW(TAG3, "按键初始化失败(%s)：跳过按键功能，不影响其它模块",
             esp_err_to_name(button_ret));
    boot_flow_log_line("按键不可用", false);
  } else {
    boot_flow_log_line("按键就绪！", true);
  }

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

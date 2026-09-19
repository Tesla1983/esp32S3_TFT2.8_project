#include "WS2812_led.h"
#include "bmp280.h"
#include "button_gpio.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_psram.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gui.h"
#include "i2cdev.h"
#include "iot_button.h"
#include "lcd.h"
#include "lcd_test.h"
#include "led_strip.h"
#include "lsm6ds3.h"
#include "lsm6ds3_reg.h"
#include "lv_demo_benchmark.h"
#include "lvgl.h"
#include "password.h"
#include "time_sync.h"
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

/* 1 = 跑 LVGL 官方 demos/benchmark：16 个场景、scene_time 合计约 71 秒，
   实测约 1.5~2.5 分钟跑完；结束后屏幕停留在汇总表格。
   与 APP_RUN_IMU_GUI 互斥：两者都要接管显示，只能开一个。 */
#define APP_RUN_LVGL_BENCHMARK 0

/* 1 = GUI 主线：LVGL 9.5 陀螺仪姿态仪（gui.c）+ LSM6DS3/AHT20/BMP280 数据刷新。
   LSM6DS3 走轮询：主循环里 lsm6ds3_read_all() 用一次 SPI 事务读回
   温度+陀螺+加速度 14 字节；硬件 FIFO + GPIO46 INT1 方案见 lsm6ds3_fifo()
   与 AGENT/gui_plan.md。 */
#define APP_RUN_IMU_GUI 1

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

typedef enum {
  BOOT_PART_IMU = 0, /* I2C/BMP280/AHT20/LSM6DS3 初始化 + 陀螺零偏校准 */
  BOOT_PART_WIFI,    /* WiFi 连接 + 阿里 NTP 授时 */
  BOOT_PART_NUM
} boot_part_t;

#if APP_BOOT_SCREEN
static uint8_t s_boot_pct[BOOT_PART_NUM]; /* 各半边的 0..100 */
static bool s_boot_done[BOOT_PART_NUM];
#endif

/** 总进度 = 两半边的平均值（任意半边没上报过就是 0）。必须定义在 boot_report
   之前。 关掉引导页（APP_BOOT_SCREEN=0）时没人调用它，用 unused 属性免掉
   -Wunused-function。 */
static uint32_t __attribute__((unused)) boot_overall_pct(void) {
#if APP_BOOT_SCREEN
  return ((uint32_t)s_boot_pct[BOOT_PART_IMU] +
          (uint32_t)s_boot_pct[BOOT_PART_WIFI]) /
         2u;
#else
  return 100u;
#endif
}

#if APP_BOOT_SCREEN
/**
 * @brief 上报某个环节的进度（0..100），两个环节加权成总进度后交给 GUI
 * @param part 环节（IMU / WiFi+授时）
 * @param pct  该环节的完成度
 * @param msg  阶段文案（NULL = 只推进度不改文案），全 ASCII、≤ 20 字符
 *
 * 注意：GUI 侧自带节流与 LVGL 锁，重复上报同一百分比不产生 LVGL 调用，
 *       所以可以放心地高频上报（例如每 100ms 一次）。
 */
static void boot_report(boot_part_t part, uint8_t pct, const char *msg) {
  if (part >= BOOT_PART_NUM) {
    return;
  }
  if (pct > 100u) {
    pct = 100u;
  }
  s_boot_pct[part] = pct;
  s_boot_done[part] = (pct >= 100u);
  gui_boot_progress((uint8_t)boot_overall_pct(), msg);
}
#else
/* 关掉引导页时上报变空操作：调用点保持不动，方便来回切开关 */
#define boot_report(part, pct, msg)                                            \
  do {                                                                         \
    (void)(part);                                                              \
    (void)(pct);                                                               \
    (void)(msg);                                                               \
  } while (0)
#endif

/**
 * @brief 上报一行初始化结论：**同时**打串口日志 + 引导页中文日志行
 * @param text 单行文本（中文，建议 ≤ 11 个全角字符；超宽由 GUI 侧 DOTS 截断）
 * @param ok   true = 成功（行尾绿色 ✅），false = 失败/不可用（整行红字）
 *
 * 串口那一路用独立 TAG "BOOT"，形如：
 *     I (1234) BOOT: AHT20温湿度传感器就绪！ ✅
 * 终端请设成 UTF-8 才能正常显示中文（Windows classic 串口终端默认 GBK
 * 会乱码）。
 *
 * 与 boot_report() 的分工：boot_report 只驱动进度条与"当前阶段"（会被下一条
 * 文案覆盖），这里留下的行**不会被覆盖**；GUI 侧是终端式滚动列表，新行在底部
 * 滚入、旧行整体上移保留。引导页未启用（APP_BOOT_SCREEN=0 或 gui 未初始化）或
 * 已切页时屏幕那一路无副作用（串口那一路照样输出），所以调用点不需要额外判断。
 */
static void __attribute__((unused)) boot_log_line(const char *text, bool ok) {
#if APP_BOOT_SCREEN
  gui_boot_log(text, ok);
#endif
  /* 串口日志：同一份文案（✅ = 成功行，❌ =
   * 失败行），便于拔了屏也能看初始化结论 */
  ESP_LOGI("BOOT", "%s %s", text, ok ? "✅" : "❌");
}

/** 上报 PSRAM 结果行（引导页日志用，单位换算在这里做，调用点只给字节数）：
    屏幕行 `PSRAM内存就绪！8MB`（宽度有限只放容量），剩余容量走串口日志。 */
static void __attribute__((unused)) boot_log_psram(size_t total_bytes,
                                                   size_t free_bytes) {
  const bool psram_ok = esp_psram_is_initialized();
  char line[32];
  snprintf(line, sizeof(line), "PSRAM内存就绪！%uMB",
           (unsigned)(total_bytes >> 20));
  boot_log_line(line, psram_ok);
  ESP_LOGI("BOOT", "PSRAM 总容量 %u KB，可用 %u KB",
           (unsigned)(total_bytes >> 10), (unsigned)(free_bytes >> 10));
}

/**
 * @brief 陀螺仪零偏校准进度回调（由驱动 lsm6ds3_calibrate_gyro 内部按 0..100
 * 回调）。
 *
 * 把驱动的校准进度映射到 IMU 环节的 55%..100%，与其它阶段共用 boot_report 的
 * 节流（GUI 侧重复百分比不会产生 LVGL 调用）。ctx 是驱动预留的用户上下文。
 */
static void gyro_calib_progress(uint8_t pct, void *ctx) {
  (void)ctx;
  boot_report(BOOT_PART_IMU, (uint8_t)(55u + ((uint32_t)pct * 45u) / 100u),
              NULL);
}

#if APP_RUN_LVGL_BENCHMARK
static lv_display_t *s_lvgl_display = NULL;
#endif
static lsm6ds3_t *s_lsm6ds3 __attribute__((unused)) = NULL;
static TaskHandle_t s_lsm6ds3_fifo_task = NULL;

static void __attribute__((unused)) IRAM_ATTR lsm6ds3_int1_isr(void *arg) {
  BaseType_t higher_priority_task_woken = pdFALSE;
  if (s_lsm6ds3_fifo_task != NULL) {
    vTaskNotifyGiveFromISR(s_lsm6ds3_fifo_task, &higher_priority_task_woken);
  }
  if (higher_priority_task_woken) {
    portYIELD_FROM_ISR();
  }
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
    lsm6ds3_deinit(s_lsm6ds3);
    s_lsm6ds3 = NULL;
    return ESP_ERR_NOT_FOUND;
  }

  if (cfg_ret != ESP_OK) {
    ESP_LOGE(TAG, "lsm6ds3_configure 失败: %s（重试 %d 次仍失败）",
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

// i2cdev 设备描述符（全局，供两个传感器共用 I2C 总线）
static i2c_dev_t s_aht20_dev = {0};
static bmp280_t s_bmp280_dev = {0};
static bool s_bmp280_present = false;

/**
 * @brief 使用 i2cdev 读写 AHT20 的原始封装
 *        AHT20 I2C 协议：先写命令字节，再读/写数据
 */
static esp_err_t aht20_write_raw(const uint8_t *data, size_t len) {
  return i2c_dev_write(&s_aht20_dev, NULL, 0, data, len);
}

static esp_err_t aht20_read_raw(uint8_t *buf, size_t len) {
  return i2c_dev_read(&s_aht20_dev, NULL, 0, buf, len);
}

/* ── AHT20 异步读取（触发 + 轮询） ──
   原来 aht20_read_temperature_humidity() 触发后 vTaskDelay(100ms) 等结果，
   等于每次测量都把 50ms 主循环拉长到 150ms（IMU 采样率周期性掉到 19Hz）。
   现在拆成两步，任何一拍都不阻塞：
     aht20_start_measurement() 只发触发命令 0xAC 并记下时刻；
     aht20_poll_measurement()  每拍只读 1 字节状态，未到 80ms 或芯片 busy
                               就返回 ESP_ERR_NOT_FINISHED（调用方静默跳过）。
   注：AHT20 没有低功耗/休眠指令，能做的只有"少触发 + 不占用 CPU 干等"，
   真正省电要靠降低采样率（本项目 5s 一次，测量占空比 ~2%）。

   注意时间粒度：CONFIG_FREERTOS_HZ=100，1 tick = 10ms。 */
#define AHT20_MEASURE_MIN_TICKS pdMS_TO_TICKS(80)      /* 转换典型 80ms */
#define AHT20_MEASURE_TIMEOUT_TICKS pdMS_TO_TICKS(200) /* 兜底上限 */

static TickType_t s_aht20_trig_tick = 0;
static bool s_aht20_measuring = false;
/* 引导阶段"复位 + 状态确认"是否通过（第十一轮新增）。
   注意：它只表示开机那一刻 AHT20 答话了，主循环仍每 5s 照常触发一次，
   坏硬件/接线松时靠这里的日志就能一眼看出来，不靠屏幕。 */
static bool s_aht20_present = false;

/**
 * @brief 发送 AHT20 触发测量命令（不等待结果）
 */
static esp_err_t aht20_start_measurement(void) {
  const uint8_t cmd[] = {0xAC, 0x33, 0x00};
  const esp_err_t ret = aht20_write_raw(cmd, 3);
  s_aht20_measuring = (ret == ESP_OK);
  s_aht20_trig_tick = xTaskGetTickCount();
  return ret;
}

/**
 * @brief 轮询 AHT20 测量结果（非阻塞，适合放在周期任务里每拍调一次）
 * @return ESP_OK 读到新值；ESP_ERR_NOT_FINISHED 还没转换完（本拍跳过即可，
 *         这不是错误，不要打日志）；其他值才是真失败。
 */
static esp_err_t aht20_poll_measurement(float *temperature, float *humidity) {
  if (!s_aht20_measuring) {
    return ESP_ERR_INVALID_STATE;
  }

  const TickType_t elapsed =
      (TickType_t)(xTaskGetTickCount() - s_aht20_trig_tick);
  if (elapsed < AHT20_MEASURE_MIN_TICKS) {
    return ESP_ERR_NOT_FINISHED; /* 转换时间未到：本拍不碰 I2C 总线 */
  }
  if (elapsed > AHT20_MEASURE_TIMEOUT_TICKS) {
    s_aht20_measuring = false;
    return ESP_ERR_TIMEOUT;
  }

  uint8_t buf[7];
  // 读状态字节：bit7 = busy，bit3 = 测量/校准完成标志
  esp_err_t ret = aht20_read_raw(buf, 1);
  if (ret != ESP_OK) {
    s_aht20_measuring = false;
    return ret;
  }
  if ((buf[0] & BIT(3)) == 0 || (buf[0] & BIT(7)) != 0) {
    return ESP_ERR_NOT_FINISHED; /* 芯片还在转换，下一拍再试 */
  }

  // 读 7 字节（状态 + 6 字节数据）
  ret = aht20_read_raw(buf, 7);
  if (ret != ESP_OK) {
    s_aht20_measuring = false;
    return ret;
  }
  s_aht20_measuring = false;

  // 湿度
  uint32_t raw_data =
      ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
  raw_data >>= 4;
  *humidity = (float)raw_data * 100.0f / 1048576.0f;

  // 温度
  raw_data =
      ((uint32_t)(buf[3] & 0x0F) << 16) | ((uint32_t)buf[4] << 8) | buf[5];
  *temperature = (float)raw_data * 200.0f / 1048576.0f - 50.0f;

  return ESP_OK;
}

/* ── AHT20 引导阶段初始化（第十一轮新增） ──
   以前引导阶段只发一条软复位 0xBA 就把返回值丢掉，既不知道芯片在不在，
   也不知道校准有没有完成；而且第一次测量要等主循环 5s 边界才触发，
   进主界面后环境卡要空 4s 左右。现在补成三步：
     ① 软复位 0xBA（手册要求 ≥20ms）；
     ② 读状态字 0x71 确认就绪：bit7 = busy 必须为 0，bit3 =
   CAL（校准使能）必须为 1； 若 bit3 = 0 说明还没校准，按手册补发一次 0xBE
   初始化命令再查； ③ 阻塞式首采一次（触发 0xAC + 每 10ms 轮询，上限同
   AHT20_MEASURE_TIMEOUT_TICKS）， 读到的值直接填进 temperature/humidity ⇒
   切页第一帧就有数。 全部耗时实测 ~150ms（就绪 20~60ms + 首采
   80~120ms），远小于引导兜底 16s。 */

/** 读状态字确认就绪：每轮最多 3 次 ×10ms，两轮之间补发 0xBE */
#define AHT20_READY_RETRY 3

/**
 * @brief 确认 AHT20 已就绪（复位后校准完成）
 * @param out_status 非空时回传最后一次读到的状态字（用于日志诊断）
 * @return ESP_OK = 就绪；ESP_ERR_TIMEOUT = 状态字一直不合格；其他 = I2C 失败
 */
static esp_err_t aht20_wait_ready(uint8_t *out_status) {
  uint8_t status = 0;
  for (int round = 0; round < 2; round++) {
    for (int i = 0; i < AHT20_READY_RETRY; i++) {
      const esp_err_t ret = aht20_read_raw(&status, 1);
      if (ret != ESP_OK) {
        if (out_status != NULL) {
          *out_status = 0;
        }
        return ret;
      }
      if ((status & BIT(3)) != 0 && (status & BIT(7)) == 0) {
        if (out_status != NULL) {
          *out_status = status;
        }
        return ESP_OK;
      }
      vTaskDelay(1); /* 1 tick = 10ms（CONFIG_FREERTOS_HZ=100） */
    }
    if (round == 0) {
      /* bit3 = 0（未校准）：补发一次初始化/校准命令 0xBE 0x08 0x00，再等 20ms
       */
      const uint8_t init_cmd[] = {0xBE, 0x08, 0x00};
      ESP_LOGW(TAG, "AHT20 未校准 (status=0x%02x)，补发初始化命令 0xBE",
               status);
      aht20_write_raw(init_cmd, sizeof(init_cmd));
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }
  if (out_status != NULL) {
    *out_status = status;
  }
  return ESP_ERR_TIMEOUT;
}

/**
 * @brief 引导阶段专用：阻塞式读一次温湿度（上限 ~200ms）
 *        与主循环的非阻塞两段式区分开 —— 这里只在开机时调一次，
 *        目的是让主界面第一帧就有数、顺便验证 AHT20 真的能出数据。
 * @return ESP_OK = 已写入 *temperature / *humidity
 */
static esp_err_t aht20_first_read(float *temperature, float *humidity) {
  const esp_err_t trig = aht20_start_measurement();
  if (trig != ESP_OK) {
    return trig;
  }
  const TickType_t trig_tick = xTaskGetTickCount();
  while ((TickType_t)(xTaskGetTickCount() - trig_tick) <=
         AHT20_MEASURE_TIMEOUT_TICKS) {
    const esp_err_t ret = aht20_poll_measurement(temperature, humidity);
    if (ret == ESP_OK) {
      return ESP_OK;
    }
    if (ret != ESP_ERR_NOT_FINISHED) {
      return ret; /* 总线错/超时：不再等，交给主循环稍后重试 */
    }
    vTaskDelay(1); /* 10ms 一跳，不必每拍都占有 I2C 总线 */
  }
  s_aht20_measuring = false;
  return ESP_ERR_TIMEOUT;
}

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
                         .pressure_valid = s_bmp280_present};
  gui_update_env(&env);
}

/* 【锚点 A3】WiFi 连接 + NTP 授时（与 IMU 环节并行，占引导进度另一半 50%）。
   调试断点：debug/bp_boot_flow.gdb（本函数连接判定 + wifi.c 事件分支）。 */
static void wifi_task(void *pvParameters) {
  ESP_LOGI(TAG, "WiFi task started on core %d", xPortGetCoreID());

  boot_report(BOOT_PART_WIFI, 10, "正在初始化 WiFi");
  wifi_init(ssid, password, NULL);

  /* ── 连接中（上限 10s）──
     这里不用 wifi_wait_connected_timeout()：改成 100ms 轮询，连接过程中
     也能把引导进度从 40% 慢慢抬到 70%，避免进度条在“正在连”阶段完全停住。 */
  boot_report(BOOT_PART_WIFI, 40, "正在连接 WiFi");
  bool wifi_ok = false;
  for (int i = 0; i < 100; i++) { /* 100 × 100ms = 10s，与原超时一致 */
    if (wifi_is_connected()) {
      wifi_ok = true;
      break;
    }
    boot_report(BOOT_PART_WIFI, (uint8_t)(40 + (i * 30) / 100), NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  if (wifi_ok) {
    printf("WiFi连接成功\n");
    /* 引导页结论行：中文短句（18 号字一行放不下 "WiFi连接成功！+ IP"），
       IP 另起一行（拿不到时退化成"获取中"并整行红字），两行同时进串口日志 */
    const char *ip = wifi_get_ip();
    boot_log_line("WiFi连接成功！", true);
    char ip_line[40];
    snprintf(ip_line, sizeof(ip_line), "IP地址 %s", ip ? ip : "获取中");
    boot_log_line(ip_line, ip != NULL);
    /* ── 阿里 NTP 授时（拿到 IP 之后才能解析域名）──
       5s 超时：DNS 失败 / 无外网都会走到失败分支，只影响右上角时间
       （显示 --:--），不影响其它功能。 */
    boot_report(BOOT_PART_WIFI, 85, "正在同步网络时间");
    if (time_sync_start() != ESP_OK || time_sync_wait(5000) != ESP_OK) {
      boot_report(BOOT_PART_WIFI, 100, "时间同步失败");
      boot_log_line("NTP时间同步失败！", false);
    } else {
      boot_report(BOOT_PART_WIFI, 100, "时间同步完成");
      boot_log_line("NTP时间同步完成！", true);
    }
  } else {
    printf("WiFi连接失败（超时），程序继续运行\n");
    boot_report(BOOT_PART_WIFI, 100, "WiFi 连接超时");
    boot_log_line("WiFi连接失败！", false);
  }

  /* WiFi 连接后任务只做保活（断线重连由 wifi.c 事件处理器自动完成）；
     若本次开机授时失败（例如路由器比板子晚起来），每 10s 补一次，最多 12 次
     （2 分钟，避免长期离线时无限重试刷日志/耗电）。 */
  uint32_t resync_try = 0;
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(10000));
    if (!time_sync_valid() && wifi_is_connected() && resync_try < 12u) {
      resync_try++;
      ESP_LOGI(TAG, "补一次 NTP 授时（第 %u/12 次）", (unsigned)resync_try);
      if (time_sync_start() == ESP_OK) {
        (void)time_sync_wait(5000);
      }
    }
  }
}

/* 【锚点 A2】IMU 环节：I2C → BMP280 → AHT20 → LSM6DS3 → 陀螺零偏校准。
   每个器件的结论用 boot_log_line() 上报到引导页（成功行尾 ✅ / 失败整行红字），
   调试时按符号名下断点：debug/bp_boot_flow.gdb。 */
static void sensor_display_task(void *pvParameters) {
  ESP_LOGI(TAG, "Sensor/Display task started on core %d", xPortGetCoreID());

  // ── 1. 初始化 I2C 总线（使用 esp-idf-lib i2cdev） ──
  // 注意：先初始化 BMP280（i2cdev 会自动创建 I2C bus handle）
  //       AHT20 复用同一总线，不需要第二次初始化
  boot_report(BOOT_PART_IMU, 10, "正在初始化 I2C 总线");
  ESP_ERROR_CHECK(i2cdev_init());
  boot_log_line("I2C总线就绪！", true);
  boot_report(BOOT_PART_IMU, 20, "正在初始化 BMP280");

  bmp280_params_t params;
  bmp280_init_default_params(&params);
  /* ── BMP280 低功耗：改 FORCED 单次转换 ──
     默认是 mode = NORMAL（连续转换）+ standby 250ms + 过采样 ×4，
     相当于每 250ms 自己转换一次（每次约 21ms），占空比 ~8%；
     而本应用 5s 才读一次，多出来的转换全是白耗电。
     改成 FORCED 后只在读取前触发一次，转换完自动回 SLEEP，
     平均电流可降到连续模式的一个数量级以下（具体 µA 值需实测）。
     forced 模式下 standby 不参与转换周期，这里设 1s 只是留个合理兜底。 */
  params.mode = BMP280_MODE_FORCED;
  params.standby = BMP280_STANDBY_1000;
  memset(&s_bmp280_dev, 0, sizeof(bmp280_t));
  esp_err_t bmp_er = bmp280_init_desc(&s_bmp280_dev, BMP280_ADDRRES, 0,
                                      I2C_MASTER_SDA_IO, I2C_MASTER_SCL_IO);
  if (bmp_er != ESP_OK) {
    ESP_LOGW(TAG, "BMP280 init_desc 失败 (er=%d)，跳过压力传感器", bmp_er);
    /* I2C 总线起不来 ⇒ 本环节后面都不会再推进，这里直接报 100，
       否则引导页会一直等到 APP_BOOT_MAX_MS 才超时切页 */
    boot_log_line("I2C总线初始化失败！", false);
    boot_report(BOOT_PART_IMU, 100, "I2C 总线失败");
    return;
  }
  // 未启用 CONFIG_I2CDEV_AUTO_ENABLE_PULLUPS，这里显式启用内部上拉
  s_bmp280_dev.i2c_dev.cfg.sda_pullup_en = true;
  s_bmp280_dev.i2c_dev.cfg.scl_pullup_en = true;
  bmp_er = bmp280_init(&s_bmp280_dev, &params);
  if (bmp_er != ESP_OK) {
    ESP_LOGW(TAG,
             "BMP280 init 失败 (er=%d)：疑似 I2C "
             "总线被占用/模块未上电拉死总线。继续测试 LSM。",
             bmp_er);
    s_bmp280_present = false;
    boot_log_line("BMP280未找到！", false);
    goto after_bmp280;
  }

  s_bmp280_present =
      (s_bmp280_dev.id == BMP280_CHIP_ID || s_bmp280_dev.id == BME280_CHIP_ID);
  if (s_bmp280_present) {
    ESP_LOGI(TAG, "BMP280/BME280: 设备找到 (chip_id=0x%02x)", s_bmp280_dev.id);
  } else {
    ESP_LOGW(TAG, "BMP280/BME280: 设备没找到 (chip_id=0x%02x)",
             s_bmp280_dev.id);
  }
  /* 引导页结论行：中文短句（chip_id 已在上面 ESP_LOGI 里打印，屏幕不占宽度） */
  boot_log_line("BMP280气压计就绪！", s_bmp280_present);

after_bmp280:
  boot_report(BOOT_PART_IMU, 30, "正在初始化 AHT20");

  // ── 2. 初始化 AHT20（复用 BMP280 创建的 I2C 总线） ──
  /* 首采结果暂存：主循环变量声明处用它初始化 temperature/humidity/
     env_temp_valid ⇒ 切页第一帧就有温湿度（不再等主循环 5s 边界）。 */
  float boot_env_temp = 0.0f;
  float boot_env_hum = 0.0f;
  bool boot_env_ok = false;

  s_aht20_dev.port = I2C_MASTER_NUM;
  s_aht20_dev.addr = AHT20_ADDRRES;
  s_aht20_dev.cfg.sda_io_num = I2C_MASTER_SDA_IO;
  s_aht20_dev.cfg.scl_io_num = I2C_MASTER_SCL_IO;
  s_aht20_dev.cfg.master.clk_speed = I2C_MASTER_FREQ_HZ;

  /* ── ① 软复位 0xBA（以前这里把返回值丢掉 ⇒ 芯片在不在完全不知道）── */
  const uint8_t reset_cmd[] = {0xBA};
  const esp_err_t aht_rst = aht20_write_raw(reset_cmd, 1);
  if (aht_rst != ESP_OK) {
    ESP_LOGW(TAG, "AHT20 软复位失败: %s（温湿度显示 --，每 5s 仍会重试）",
             esp_err_to_name(aht_rst));
    boot_log_line("AHT20复位失败！", false);
  } else {
    vTaskDelay(pdMS_TO_TICKS(20)); /* 手册：复位后 ≥20ms 才能发下一条命令 */

    /* ── ② 读状态字确认就绪：bit7 busy=0 且 bit3 CAL=1 ── */
    uint8_t aht_status = 0;
    const esp_err_t aht_ready = aht20_wait_ready(&aht_status);
    if (aht_ready == ESP_OK) {
      s_aht20_present = true;

      /* ── ③ 首采一次（阻塞 ≤200ms）：值直接落到暂存变量 ── */
      const esp_err_t aht_first =
          aht20_first_read(&boot_env_temp, &boot_env_hum);
      if (aht_first == ESP_OK) {
        boot_env_ok = true;
        ESP_LOGI(TAG, "AHT20 就绪 (status=0x%02x): 首次读数 %.1fC / %.1f%%",
                 aht_status, boot_env_temp, boot_env_hum);
        /* 立刻刷一次卡片：切页时标签里已经有文字，第一帧就有数 */
        env_publish(boot_env_temp, boot_env_hum, 0.0f, true);
        /* 引导页结论行：只放中文结论（18 号字一行放不下温度+湿度），
           首次读数走串口日志，两路都能确认 AHT20 真的出数 */
        boot_log_line("温湿度传感器就绪！", true);
        ESP_LOGI("BOOT", "AHT20 首采 %.1f C / %.1f %%", boot_env_temp,
                 boot_env_hum);
      } else {
        ESP_LOGW(TAG,
                 "AHT20 就绪 (status=0x%02x) 但首次读数失败: %s，稍后 5s 重试",
                 aht_status, esp_err_to_name(aht_first));
        boot_log_line("AHT20读数失败！", false);
      }
    } else {
      ESP_LOGW(
          TAG,
          "AHT20 未就绪 (status=0x%02x, %s)：温湿度显示 --，每 5s 仍会重试",
          aht_status, esp_err_to_name(aht_ready));
      boot_log_line("AHT20未就绪！", false);
    }
  }
  boot_report(BOOT_PART_IMU, 40, "正在初始化陀螺仪");

  // ── 3. LSM6DS3（与屏幕共用 LCD_HOST，总线已由 lcd_init() 建好）──
  srand(esp_random());
  const bool imu_ok = (lsm6ds3_init_and_check() == ESP_OK);
  if (!imu_ok) {
    ESP_LOGW(TAG, "LSM6DS3 不可用：表盘/角度显示 --，其余功能继续");
  }
  boot_log_line(imu_ok ? "LSM6DS3陀螺仪就绪！" : "LSM6DS3未找到！", imu_ok);

  /* ── 陀螺零偏校准：算法全部在驱动里（components/LSM6DS3/lsm6ds3.c 的
        lsm6ds3_calibrate_gyro()）：预热 200ms → 采 30 个样本（间隔 10ms）求平均
        → 单轴限幅 3 dps 判定。这里只负责进度上报与结论文案。
        校准成功后零偏存进驱动，主循环用 lsm6ds3_gyro_apply_bias() 扣掉，
        所以这里不再需要往外传 gyro_bias[]。
        校准失败只影响精度，不影响功能。 ── */
  boot_report(BOOT_PART_IMU, 55, "正在校准陀螺仪零偏");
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
      boot_log_line("陀螺仪零偏校准完成！", true);
    } else {
      /* 限幅超限（疑似开机时在动）或有效样本不足：不采纳，yaw 按不扣零偏走 */
      ESP_LOGW(TAG, "陀螺零偏未采纳(%s)：X %.2f Y %.2f Z %.2f dps (n=%u)",
               esp_err_to_name(cal_ret), gyro_bias.x_dps, gyro_bias.y_dps,
               gyro_bias.z_dps, (unsigned)gyro_bias.samples_used);
      boot_log_line("陀螺仪零偏校准跳过！", false);
    }
  }

  boot_report(BOOT_PART_IMU, 100, imu_ok ? "传感器全部就绪" : "陀螺仪不可用");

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
           并顺带轮询 AHT20 结果（非阻塞，没转换完就跳过本拍）；
     每 20 拍（1s）：采样率统计 + WiFi RSSI + 状态栏 + 串口日志（用缓存值）；
     每 100 拍（5s）：触发 AHT20 一次 + BMP280 单次转换（forced）→ 刷环境卡。
     gui_* 接口自带互斥锁与变化节流，这里不直接调用任何 LVGL 函数。 */
  const TickType_t period = pdMS_TO_TICKS(50);
  const float dt = 0.05f; /* 单位 s，互补滤波用 */
  TickType_t last_wake = xTaskGetTickCount();
  TickType_t rate_window_start = last_wake; /* 采样率统计窗口起点 */
  uint32_t tick = 0;
  uint32_t imu_frame_cnt = 0;
  float roll = 0.0f, pitch = 0.0f, yaw = 0.0f;

  while (1) {
    /* ── IMU 采样 + 姿态解算 ── */
    if (imu_ok) {
      lsm6ds3_frame_t frame;
      esp_err_t ret_imu = lsm6ds3_read_all(s_lsm6ds3, &frame);
      if (ret_imu == ESP_OK) {
        imu_frame_cnt++;
        /* 单位换算与零偏扣除都在驱动里做（灵敏度自动跟随量程，这里不再硬编码
           0.061 mg/LSB / 8.75 mdps/LSB）。
           read_all() 已用一次事务读回温度+陀螺+加速度原始码，所以这里用
           from_raw + apply_bias，而不是再单读一次陀螺仪——两者结果完全一致，
           lsm6ds3_read_gyro_calibrated() 只是多一次 SPI 事务的版本。
           未校准成功时 apply_bias 是空操作（零偏全 0）。 */
        lsm6ds3_accel_t acc_cal;
        lsm6ds3_gyro_t gyro_cal;
        lsm6ds3_accel_from_raw(s_lsm6ds3, &frame.accel, &acc_cal);
        lsm6ds3_gyro_from_raw(s_lsm6ds3, &frame.gyro, &gyro_cal);
        lsm6ds3_gyro_apply_bias(s_lsm6ds3, &gyro_cal);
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

        /* 互补滤波（alpha = 0.98）：陀螺积分给高频，加速度做低频校正 */
        roll = 0.98f * (roll + gx * dt) + 0.02f * roll_acc;
        pitch = 0.98f * (pitch + gy * dt) + 0.02f * pitch_acc;
        yaw += gz * dt; /* 无磁力计：航向只能积分，零偏已校准但仍有温漂 */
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
      } else {
        ESP_LOGW(TAG, "lsm6ds3_read_all failed: %s", esp_err_to_name(ret_imu));
      }
    }

    const uint32_t tick_now = ++tick;

    /* ── AHT20：每拍检查一次结果（未在测量时只是一次空判断，几乎零开销） ──
       读到新值立刻刷卡片；ESP_ERR_NOT_FINISHED = 还没转换完，静默跳过本拍。 */
    if (s_aht20_measuring) {
      const esp_err_t ret_aht = aht20_poll_measurement(&temperature, &humidity);
      if (ret_aht == ESP_OK) {
        env_temp_valid = true;
        env_publish(temperature, humidity, pressure, env_temp_valid);
      } else if (ret_aht != ESP_ERR_NOT_FINISHED) {
        ESP_LOGW(TAG, "AHT20 read failed (ret=%d), keeping last values",
                 ret_aht);
      }
    }

    /* ── 每 1s：采样率统计 + 状态栏 + 串口日志（环境量用缓存值，不做总线访问）
     * ── */
    if (tick_now % 20u == 0u) {
      /* 采样率按真实经过时间算（原来写死 *2 会把 20Hz 显示成 40Hz；
         AHT20 已改为非阻塞，窗口现在接近整 1s） */
      const TickType_t rate_now = xTaskGetTickCount();
      const uint32_t window_ms =
          (uint32_t)((rate_now - rate_window_start) * portTICK_PERIOD_MS);
      const int imu_rate_hz =
          window_ms
              ? (int)((imu_frame_cnt * 1000u + window_ms / 2u) / window_ms)
              : 0;
      rate_window_start = rate_now;
      imu_frame_cnt = 0;

      /* ── 状态栏数据：右上角 = IMU 采样率 + NTP 北京时间（未同步 → --:--），
            气压卡内右侧 = 开机时长 MM:SS ──
         时间取不到（还没授时成功）时 time_valid = false，界面显示 --:--。 */
      uint8_t time_hour = 0;
      uint8_t time_min = 0;
      const bool time_ok = time_sync_get_hhmm(&time_hour, &time_min);
      const gui_status_t status = {
          .rssi_dbm = wifi_get_rssi(),
          .wifi_connected = wifi_is_connected(),
          .uptime_s =
              (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS / 1000u),
          .imu_rate_hz = imu_rate_hz,
          .time_valid = time_ok,
          .hour = time_hour,
          .minute = time_min};
      gui_update_status(&status);

      char time_text[8];
      if (time_ok) {
        snprintf(time_text, sizeof(time_text), "%02u:%02u", (unsigned)time_hour,
                 (unsigned)time_min);
      } else {
        snprintf(time_text, sizeof(time_text), "--:--");
      }
      ESP_LOGI(TAG,
               "wifi: %d dBm, time: %s, T: %.1fC, H: %.1f%%, P: %.1f kPa, "
               "IMU %dHz (roll %.1f pitch %.1f yaw %.1f)",
               wifi_get_rssi(), time_text, temperature, humidity, pressure,
               imu_rate_hz, roll, pitch, yaw);
    }

    /* ── 每 5s：触发 AHT20 + BMP280 单次转换（forced）→ 刷环境卡 ──
       环境温湿度时间常数是分钟级，1Hz 采样没有信息量，只会让 AHT20 长期处于
       ~10% 的测量占空比（还有轻微自热）。降到 0.2Hz 后占空比 ~2%。
       触发与读数分离：这里只发触发命令，值由上面那段在约 100ms 后读到并刷卡片。
     */
    if (tick_now % 100u == 0u) {
      if (!s_aht20_measuring) {
        const esp_err_t ret_aht = aht20_start_measurement();
        if (ret_aht != ESP_OK) {
          /* 引导阶段就没应答过（s_aht20_present=false）的芯片降为 D 级：
             开机已有 W 级说明，这里再每 5s 刷屏没有信息量 */
          if (s_aht20_present) {
            ESP_LOGW(TAG, "AHT20 trigger failed (ret=%d), keeping last values",
                     ret_aht);
          } else {
            ESP_LOGD(TAG, "AHT20 未就绪，跳过本次触发 (ret=%d)", ret_aht);
          }
        }
      }

      if (s_bmp280_present) {
        esp_err_t ret_p = bmp280_force_measurement(&s_bmp280_dev);
        if (ret_p == ESP_OK) {
          /* forced 转换时间 ≈ 2×(1.25 + 2.3×过采样)，×4 时约 21ms：
             先等 20ms，再按 10ms 轮询最多 3 次兜底，避免读到上一轮数据。 */
          bool busy = true;
          vTaskDelay(2); /* 2 tick = 20ms（CONFIG_FREERTOS_HZ=100） */
          for (int i = 0; i < 3; i++) {
            if (bmp280_is_measuring(&s_bmp280_dev, &busy) != ESP_OK || !busy) {
              break;
            }
            vTaskDelay(1);
          }
          float bmp280_temp = 0.0f;
          float pressure_pa = 0.0f;
          ret_p = bmp280_read_float(&s_bmp280_dev, &bmp280_temp, &pressure_pa,
                                    NULL);
          if (ret_p == ESP_OK) {
            pressure = pressure_pa / 1000.0f; /* Pa -> kPa */
          }
          (void)bmp280_temp; /* 温度以 AHT20 为准 */
        }
        if (ret_p != ESP_OK) {
          ESP_LOGW(TAG, "BMP280 read failed (ret=%d)", ret_p);
        }
      }

      env_publish(temperature, humidity, pressure, env_temp_valid);
    }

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
    vTaskDelete(NULL);
    return;
  }

  // 读取数据并回显到 USB_SERIAL_JTAG
  char buffer[buffer_jtag_size];
  while (1) {
    int bytes_read =
        usb_serial_jtag_read_bytes(buffer, sizeof(buffer), portMAX_DELAY);
    if (bytes_read > 0) {
      // 将接收到的数据回显到 USB_SERIAL_JTAG
      usb_serial_jtag_write_bytes(buffer, bytes_read, pdMS_TO_TICKS(100));
    } else if (bytes_read < 0) {
      ESP_LOGE(TAG1, "USB_SERIAL_JTAG read error: %d", bytes_read);
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

/*
 * FIFO 测试开关：
 *   1 = 仅加速度入 FIFO（每帧 3 字：A_X A_Y A_Z），最稳，建议先跑这个；
 *   0 = 加速度+陀螺仪都入 FIFO（每帧 6 字），要求两者 ODR/decimation 相同，
 *       按硬件顺序 G_X G_Y G_Z 后接 A_X A_Y A_Z 写入。
 * 若改成 0 后 XYZ 错位/跳变，先用 1 确认单通道，再看 G/A 顺序假设。
 */
#define LSM6DS3_FIFO_ACCEL_ONLY 0

#if LSM6DS3_FIFO_ACCEL_ONLY
#define FIFO_WORDS_PER_FRAME 3u /* A_X A_Y A_Z */
#else
#define FIFO_WORDS_PER_FRAME 6u /* G_X G_Y G_Z A_X A_Y A_Z */
#endif

#define FIFO_TASK_BURST_FRAMES 10u

// static void lsm6ds3_fifo(void *pvParameters) {
//   ESP_LOGI(TAG, "LSM6DS3 FIFO task started on core %d", xPortGetCoreID());

//   if (s_lsm6ds3 == NULL) {
//     ESP_LOGE(TAG, "LSM6DS3 未初始化，FIFO 任务退出");
//     vTaskDelete(NULL);
//     return;
//   }

//   // 一键完成传感器、FIFO 和 INT1.FTH 配置；GPIO/ISR 仍由应用层负责。
//   lsm6ds3_fifo_start_config_t start_cfg;
//   memset(&start_cfg, 0, sizeof(start_cfg));
//   lsm6ds3_config_defaults(&start_cfg.sensor);
//   start_cfg.sensor.gyro_enabled = (LSM6DS3_FIFO_ACCEL_ONLY == 0);
//   start_cfg.gyro_decimation = LSM6DS3_FIFO_DEC_1;
//   start_cfg.accel_decimation = LSM6DS3_FIFO_DEC_1;
//   start_cfg.watermark_frames = 50u;
//   start_cfg.fifo_odr_hz = 100u;
//   start_cfg.fifo_mode = LSM6DS3_FIFO_MODE_CONTINUOUS;

//   esp_err_t ret = lsm6ds3_fifo_start(s_lsm6ds3, &start_cfg);
//   if (ret != ESP_OK) {
//     ESP_LOGE(TAG, "FIFO start failed: %s", esp_err_to_name(ret));
//     vTaskDelete(NULL);
//     return;
//   }
//   ESP_LOGI(TAG, "FIFO 已开启 (仅加速度=%d) 每帧=%u字 水位=%u字",
//            (int)LSM6DS3_FIFO_ACCEL_ONLY, (unsigned)FIFO_WORDS_PER_FRAME,
//            (unsigned)(FIFO_WORDS_PER_FRAME * 50u));

//   lsm6ds3_fifo_config_t fc;
//   memset(&fc, 0, sizeof(fc));
//   fc.gyro_in_fifo = start_cfg.sensor.gyro_enabled;
//   fc.gyro_decimation = start_cfg.gyro_decimation;
//   fc.accel_in_fifo = start_cfg.sensor.accel_enabled;
//   fc.accel_decimation = start_cfg.accel_decimation;
//   fc.threshold = (uint16_t)(FIFO_WORDS_PER_FRAME *
//   start_cfg.watermark_frames); fc.odr_hz = start_cfg.fifo_odr_hz; fc.mode =
//   start_cfg.fifo_mode;

//   uint32_t frame_count = 0;
//   uint32_t fifo_overflow_count = 0; // FIFO 溢出标志
//   while (1) {
//     ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
//   fifo_drain:
//     // 3) 读 FIFO 状态：检测水位/溢出/满
//     uint16_t status = 0;
//     ret = lsm6ds3_fifo_status(s_lsm6ds3, &status);
//     if (ret != ESP_OK) {
//       ESP_LOGE(TAG, "FIFO status failed: %s", esp_err_to_name(ret));
//       vTaskDelay(pdMS_TO_TICKS(100));
//       continue;
//     }
//     uint8_t s2 = (uint8_t)((status >> 8) & 0xFFu);
//     // 溢出说明读取太慢、连续模式已覆盖旧数据 → 重置重新开始
//     if (s2 & LSM6DS3_FIFO_STATUS_OVERRUN_FLAG) {
//       fifo_overflow_count++;
//       ESP_LOGW(TAG, "FIFO 溢出，重新配置 FIFO, 累计溢出次数=%lu",
//                (unsigned long)fifo_overflow_count);
//       ret = lsm6ds3_fifo_configure(s_lsm6ds3, &fc);
//       if (ret != ESP_OK) {
//         ESP_LOGE(TAG, "FIFO 重新配置失败: %s", esp_err_to_name(ret));
//         vTaskDelay(pdMS_TO_TICKS(100));
//         continue;
//       }

//       vTaskDelay(pdMS_TO_TICKS(50));

//       continue;
//     }

//     // 4) 当前字数；只取“完整帧”，零头留在 FIFO 下次补上（避免错位）
//     uint16_t words = 0;
//     ret = lsm6ds3_fifo_level(s_lsm6ds3, &words);
//     if (ret != ESP_OK) {
//       ESP_LOGE(TAG, "FIFO level failed: %s", esp_err_to_name(ret));
//       vTaskDelay(pdMS_TO_TICKS(10));
//       continue;
//     }

//     uint16_t frames = (uint16_t)(words / FIFO_WORDS_PER_FRAME);
//     if (frames == 0) {
//       continue;
//     }
//     // 每次只处理有限数量，避免长时间占用与 LCD 共享的 SPI 总线。
//     uint16_t remaining_frames = frames;
//     while (remaining_frames > 0u) {
//       uint16_t burst_frames = remaining_frames;
//       if (burst_frames > FIFO_TASK_BURST_FRAMES)
//         burst_frames = FIFO_TASK_BURST_FRAMES;

//       // 以有限大小 burst 批量读取，避免每帧单独占用一次 SPI 事务。
//       int16_t w[FIFO_TASK_BURST_FRAMES * FIFO_WORDS_PER_FRAME];
//       ret = lsm6ds3_fifo_read_frames(s_lsm6ds3, w, FIFO_WORDS_PER_FRAME,
//                                      burst_frames);
//       if (ret != ESP_OK) {
//         ESP_LOGE(TAG, "FIFO read failed: %s", esp_err_to_name(ret));
//         break;
//       }

//       for (uint16_t f = 0; f < burst_frames; ++f) {
//         int16_t *frame = &w[f * FIFO_WORDS_PER_FRAME];
//         frame_count++;

// #if LSM6DS3_FIFO_ACCEL_ONLY
//       // ±2g 满量程灵敏度 = 0.061 mg/LSB = 0.000061 g/LSB
//       if ((frame_count % 100u) == 0u) {
//           ESP_LOGI(TAG, "FIFO #%lu A raw(%d %d %d)", (unsigned
//           long)frame_count,
//                    frame[0], frame[1], frame[2]);
//       }
// #else
//       // 陀螺 ±245dps：8.75 mdps/LSB = 0.00875 dps/LSB
//       if ((frame_count % 100u) == 0u) {
//           ESP_LOGI(TAG, "FIFO #%lu G(%d %d %d) A(%d %d %d)",
//                    (unsigned long)frame_count, frame[0], frame[1], frame[2],
//                    frame[3], frame[4], frame[5]);
//       }
//       /* FIFO 读取路径不能人为延时，否则会低于传感器写入速率。 */
// #endif
//       }
//       remaining_frames = (uint16_t)(remaining_frames - burst_frames);
//     }

//     if (ret == ESP_OK) {
//       goto fifo_drain;
//     }

//     // 下一轮等待 GPIO46 的 FIFO 水位通知。
//   }
// }

#if APP_PANIC_DRILL
/** P3 panic 演练：写空指针 ⇒ StoreProhibited ⇒ panic handler（当前核心）。
    noinline 让 PC 落在本函数内部，GDB 里 `bt` 一眼能看出是演练触发的。 */
static void __attribute__((noinline)) panic_drill_null_write(void) {
  ESP_LOGE(TAG, "P3 演练：人为制造 panic（空指针写）");
  volatile int *null_ptr = (volatile int *)0;
  *null_ptr = 0x5A5A5A5A; /* 触发 StoreProhibited 异常 */
}
#endif /* APP_PANIC_DRILL */

static void button_event_cb(void *arg, void *user_data) {
  button_event_t event = (button_event_t)(uintptr_t)user_data;
  switch (event) {
  case BUTTON_SINGLE_CLICK:
    ESP_LOGI(TAG, "按钮单击事件");
    break;
  case BUTTON_PRESS_DOWN:
    ESP_LOGI(TAG, "按钮按下事件");
    break;
  case BUTTON_PRESS_UP:
    ESP_LOGI(TAG, "按钮抬起事件");
    break;
  case BUTTON_PRESS_END:
    ESP_LOGI(TAG, "按钮按下结束事件");
    break;
  case BUTTON_DOUBLE_CLICK:
    ESP_LOGI(TAG, "按钮双击事件");
    break;
  case BUTTON_LONG_PRESS_HOLD:
    ESP_LOGI(TAG, "按钮长按保持事件");
    break;
  case BUTTON_LONG_PRESS_UP:
    ESP_LOGI(TAG, "按钮长按抬起事件");
    break;
  case BUTTON_LONG_PRESS_START:
    ESP_LOGI(TAG, "按钮长按开始事件");
    break;
  default:
    ESP_LOGW(TAG, "未按下按钮: %d", event);
    break;
  }
}

void app_main(void) {
  ESP_LOGI(TAG, "app_main starting, creating tasks...");

  /* 时区尽早装上：数字复位保留 RTC/系统时间，若不先设 TZ，
     开机最初几十毫秒里的时间会按 UTC 显示（差 8 小时）。 */
  time_sync_apply_tz();
  // ── 屏幕：esp_lcd_ili9341 (^2.1.0) 初始化 + 官方 test_apps 同款自检 ──
  ESP_ERROR_CHECK(lcd_init());
#if APP_LCD_SELF_TEST
  // 先跑纯色（校验颜色顺序），再用彩条测试收尾，屏幕最终停留在彩条画面。
  ESP_ERROR_CHECK(lcd_test_solid_colors());
  ESP_ERROR_CHECK(lcd_test_color_bars());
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

#if APP_RUN_LVGL_BENCHMARK
  // 顺序要求：lcd_test_* 注册的 on_color_trans_done 会被 lvgl_port_add_disp
  // 覆盖，所以自检必须在 LVGL 接管 panel IO 之前跑完，之后也不能再调
  // lcd_test_*。
  lvgl_benchmark_init();
#endif

#if APP_RUN_IMU_GUI
  /* 姿态仪 GUI：内部完成 lvgl_port_init + lvgl_port_add_disp，接管显示；
     之后所有界面更新只能走 gui_* 接口（内部自行加锁）。 */
  ESP_ERROR_CHECK(gui_init());
#endif
  /* 【锚点 A1】引导页此刻才存在（gui_init 里建好）⇒ 初始化日志只能在这里之后
     上报；LCD 与 PSRAM 都是上面刚验过的，先补两行结论。APP_RUN_IMU_GUI=0 时
     gui_boot_log() 因引导页不存在而静默丢弃，不影响功能。 */
  boot_log_line("LCD显示屏就绪！", true);
  boot_log_psram(psram_total, psram_free);
#if APP_RUN_IMU_GUI
  boot_log_line("显示屏GUI就绪！", true);
#endif
  // lsm6ds3_init_and_check();
  // gpio_config_t int_cfg = {
  //     .pin_bit_mask = 1ULL << PIN_LSM6DS3_INT1,
  //     .mode = GPIO_MODE_INPUT,
  //     .pull_up_en = GPIO_PULLUP_DISABLE,
  //     .pull_down_en = GPIO_PULLDOWN_DISABLE,
  //     .intr_type = GPIO_INTR_HIGH_LEVEL, // 高电平触发中断
  // };
  // ESP_ERROR_CHECK(gpio_config(&int_cfg));
  // esp_err_t isr_ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
  // if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
  //   ESP_ERROR_CHECK(isr_ret);
  // }
  // ESP_ERROR_CHECK(
  //     gpio_isr_handler_add(PIN_LSM6DS3_INT1, lsm6ds3_int1_isr, NULL));

  const BaseType_t task_wifi_ok = xTaskCreatePinnedToCore(
      wifi_task, "wifi_task", WIFI_TASK_STACK_SIZE, NULL, 4, NULL, PRO_CPU_NUM);

  const BaseType_t task_sensor_ok = xTaskCreatePinnedToCore(
      sensor_display_task, "sensor_display_task", SENSOR_TASK_STACK_SIZE, NULL,
      3, NULL, APP_CPU_NUM);

  const BaseType_t task_usb_ok =
      xTaskCreatePinnedToCore(usb_serial_jtag_task, "usb_serial_jtag_task",
                              4096, NULL, 2, NULL, APP_CPU_NUM);

  /* 三个常驻任务全部建好：栈不足时 xTaskCreatePinnedToCore 返回
     errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY（以前返回值被丢掉，任务没起来只能
     靠翻串口日志发现）⇒ 引导页上给一行 x/3 结论。 */
  const int tasks_started = (int)(task_wifi_ok == pdPASS) +
                            (int)(task_sensor_ok == pdPASS) +
                            (int)(task_usb_ok == pdPASS);
  char tasks_line[32];
  snprintf(tasks_line, sizeof(tasks_line), "%d个任务已启动！", tasks_started);
  boot_log_line(tasks_line, tasks_started == 3);

  // xTaskCreatePinnedToCore(lsm6ds3_fifo, "lsm6ds3_fifo", 4096, NULL, 5,
  //                         &s_lsm6ds3_fifo_task, APP_CPU_NUM);

#if APP_BOOT_SCREEN && APP_RUN_IMU_GUI
  /* 【锚点 A4】引导页看门狗（app_main 兼任，不新增任务）──
     两个耗时环节已在各自任务里并行推进（IMU 初始化+0.6s 校准 ∥ WiFi 连接+NTP
     授时）， 这里只做三件事： 1) 动画下限 floor：每 100ms 抬
     3%，让进度条始终匀速前进 （否则 IMU 端 0.7s 就报满
     50%，会看到进度条瞬间跳一半）； 2) 完成判定：两半边都到 100% 且已显示 ≥
     APP_BOOT_MIN_MS； 3) 兜底：超过 APP_BOOT_MAX_MS
     直接进主界面（此时没授到时时间显示 --:--）。 */
  const TickType_t boot_start_tick = xTaskGetTickCount();
  int32_t floor_pct = 0;
  bool boot_ready = false;
  while (1) {
    const uint32_t boot_ms =
        (uint32_t)((xTaskGetTickCount() - boot_start_tick) *
                   portTICK_PERIOD_MS);
    const uint32_t overall = boot_overall_pct();

    if (s_boot_done[BOOT_PART_IMU] && s_boot_done[BOOT_PART_WIFI] &&
        boot_ms >= APP_BOOT_MIN_MS) {
      boot_ready = true;
      break;
    }
    if (boot_ms >= APP_BOOT_MAX_MS) {
      ESP_LOGW(TAG, "引导超时 %u ms（IMU %u%% / WiFi+授时 %u%%），直接进主界面",
               (unsigned)boot_ms, (unsigned)s_boot_pct[BOOT_PART_IMU],
               (unsigned)s_boot_pct[BOOT_PART_WIFI]);
      break;
    }

    if (floor_pct < 97) {
      floor_pct += 3; /* 每 100ms +3% ⇒ 约 3.2s 从 0 走到 97% */
    }
    const int32_t shown =
        ((int32_t)overall > floor_pct) ? (int32_t)overall : floor_pct;
    gui_boot_progress((uint8_t)(shown > 97 ? 97 : shown), NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  /* 真实完成值覆盖动画下限：进度条补到 100% → 停留 250ms → 淡入主界面 */
  gui_boot_progress((uint8_t)100, boot_ready ? "初始化完成" : "初始化超时");
  /* 引导页最后一行结论：全部环节成功 = 绿色 ✅；兜底超时 = 整行红字
     （无论如何都会切到主界面，未授到时右上角显示 --:--）。 */
  boot_log_line(boot_ready ? "系统初始化完成！" : "初始化超时，已继续！",
                boot_ready);
  vTaskDelay(pdMS_TO_TICKS(250));
  gui_boot_finish();
  ESP_LOGI(
      TAG, "引导完成: %u ms（IMU %u%% / WiFi+授时 %u%%），已进入姿态仪主界面",
      (unsigned)((xTaskGetTickCount() - boot_start_tick) * portTICK_PERIOD_MS),
      (unsigned)s_boot_pct[BOOT_PART_IMU],
      (unsigned)s_boot_pct[BOOT_PART_WIFI]);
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

  button_config_t button_cfg = {
      .long_press_time = 1000, // 长按时间阈值，单位为毫秒
      .short_press_time = 300, // 短按时间阈值，单位为毫秒
  };

  button_gpio_config_t button_gpio_cfg = {
      .gpio_num = PIN_BUTTON,
      .active_level = 1,
      .enable_power_save = false,
      .disable_pull = false,
  };

  button_handle_t button_handle = NULL;
  esp_err_t button_ret =
      iot_button_new_gpio_device(&button_cfg, &button_gpio_cfg, &button_handle);
  if (button_ret != ESP_OK) { // 初始化失败 处理
    ESP_LOGE(TAG, "按钮初始化失败: %s", esp_err_to_name(button_ret));
    vTaskDelete(NULL);
    return;
  }

  iot_button_register_cb(button_handle, BUTTON_SINGLE_CLICK, NULL,
                         button_event_cb,
                         (void *)(uintptr_t)BUTTON_SINGLE_CLICK);
  iot_button_register_cb(button_handle, BUTTON_DOUBLE_CLICK, NULL,
                         button_event_cb,
                         (void *)(uintptr_t)BUTTON_DOUBLE_CLICK);
  iot_button_register_cb(button_handle, BUTTON_LONG_PRESS_START, NULL,
                         button_event_cb,
                         (void *)(uintptr_t)BUTTON_LONG_PRESS_START);
  iot_button_register_cb(button_handle, BUTTON_LONG_PRESS_HOLD, NULL,
                         button_event_cb,
                         (void *)(uintptr_t)BUTTON_LONG_PRESS_HOLD);
  iot_button_register_cb(button_handle, BUTTON_LONG_PRESS_UP, NULL,
                         button_event_cb,
                         (void *)(uintptr_t)BUTTON_LONG_PRESS_UP);
  iot_button_register_cb(button_handle, BUTTON_PRESS_DOWN, NULL,
                         button_event_cb, (void *)(uintptr_t)BUTTON_PRESS_DOWN);
  iot_button_register_cb(button_handle, BUTTON_PRESS_UP, NULL, button_event_cb,
                         (void *)(uintptr_t)BUTTON_PRESS_UP);
  iot_button_register_cb(button_handle, BUTTON_PRESS_END, NULL, button_event_cb,
                         (void *)(uintptr_t)BUTTON_PRESS_END);
  ESP_LOGI(TAG3, "按钮初始化完成，请按下GPIO4 测试");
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

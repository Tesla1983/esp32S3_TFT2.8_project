#include "WS2812_led.h"
#include "bmp280.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2cdev.h"
#include "lcd.h"
#include "lcd_test.h"
#include "led_strip.h"
#include "lsm6ds3.h"
#include "lsm6ds3_reg.h"
#include "lv_demo_benchmark.h"
#include "lvgl.h"
#include "password.h"
#include "wifi.h"
#include <driver/usb_serial_jtag.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "MAIN";
static const char *TAG1 = "USB_SERIAL_JTAG";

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

#define buffer_jtag_size 1024

// --- 任务栈大小 ---
#define WIFI_TASK_STACK_SIZE 4096
#define SENSOR_TASK_STACK_SIZE 8192

// --- 上电测试开关（0 = 跳过该步骤） ---
/* 1 = 上电先跑 lcd_test_*（纯色 + 彩条，约 3 秒），顺带肉眼确认方向与颜色顺序。
   注意：自检与 LVGL 共用 panel IO 的 on_color_trans_done 回调，
   必须在 lvgl_benchmark_init()（内部调用 lvgl_port_add_disp）之前跑完。 */
#define APP_LCD_SELF_TEST 1

/* 1 = 跑 LVGL 官方 demos/benchmark：16 个场景、scene_time 合计约 71 秒，
   实测约 1.5~2.5 分钟跑完；结束后屏幕停留在汇总表格。 */
#define APP_RUN_LVGL_BENCHMARK 1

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

  /* 超时故意不用 0：LVGL 任务刚启动时会偶发抢不到锁，那样会静默什么都跑不起来。 */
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

/**
 * @brief 发送 AHT20 触发测量命令，等 100ms 后读取结果
 */
static esp_err_t aht20_read_temperature_humidity(float *temperature,
                                                 float *humidity) {
  uint8_t buf[7];
  uint32_t raw_data;

  // 发送触发命令 0xAC + 参数 0x33 0x00
  uint8_t cmd[] = {0xAC, 0x33, 0x00};
  ESP_RETURN_ON_ERROR(aht20_write_raw(cmd, 3), TAG,
                      "AHT20 write trigger failed");

  vTaskDelay(pdMS_TO_TICKS(100));

  // 读状态字节
  ESP_RETURN_ON_ERROR(aht20_read_raw(buf, 1), TAG, "AHT20 read status failed");

  if ((buf[0] & BIT(3)) && !(buf[0] & BIT(7))) {
    // 读 7 字节（状态 + 6 字节数据）
    ESP_RETURN_ON_ERROR(aht20_read_raw(buf, 7), TAG, "AHT20 read data failed");

    // 湿度
    raw_data = ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
    raw_data >>= 4;
    *humidity = (float)raw_data * 100.0f / 1048576.0f;

    // 温度
    raw_data =
        ((uint32_t)(buf[3] & 0x0F) << 16) | ((uint32_t)buf[4] << 8) | buf[5];
    *temperature = (float)raw_data * 200.0f / 1048576.0f - 50.0f;

    return ESP_OK;
  }

  return ESP_ERR_NOT_FINISHED;
}

static void wifi_task(void *pvParameters) {
  ESP_LOGI(TAG, "WiFi task started on core %d", xPortGetCoreID());

  wifi_init(ssid, password, NULL);

  if (wifi_wait_connected_timeout(10000)) {
    printf("WiFi连接成功\n");
  } else {
    printf("WiFi连接失败（超时），程序继续运行\n");
  }

  // WiFi 连接后，任务只需定期保活（断线重连由 wifi.c 事件处理器自动完成）
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(10000));
  }
}

static void sensor_display_task(void *pvParameters) {
  ESP_LOGI(TAG, "Sensor/Display task started on core %d", xPortGetCoreID());

  // ── 1. 初始化 I2C 总线（使用 esp-idf-lib i2cdev） ──
  // 注意：先初始化 BMP280（i2cdev 会自动创建 I2C bus handle）
  //       AHT20 复用同一总线，不需要第二次初始化
  ESP_ERROR_CHECK(i2cdev_init());

  bmp280_params_t params;
  bmp280_init_default_params(&params);
  memset(&s_bmp280_dev, 0, sizeof(bmp280_t));
  esp_err_t bmp_er = bmp280_init_desc(&s_bmp280_dev, BMP280_ADDRRES, 0,
                                      I2C_MASTER_SDA_IO, I2C_MASTER_SCL_IO);
  if (bmp_er != ESP_OK) {
    ESP_LOGW(TAG, "BMP280 init_desc 失败 (er=%d)，跳过压力传感器", bmp_er);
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

after_bmp280:

  // ── 2. 初始化 AHT20（复用 BMP280 创建的 I2C 总线） ──
  s_aht20_dev.port = I2C_MASTER_NUM;
  s_aht20_dev.addr = AHT20_ADDRRES;
  s_aht20_dev.cfg.sda_io_num = I2C_MASTER_SDA_IO;
  s_aht20_dev.cfg.scl_io_num = I2C_MASTER_SCL_IO;
  s_aht20_dev.cfg.master.clk_speed = I2C_MASTER_FREQ_HZ;

  // 发送 AHT20 软复位（初始化）
  uint8_t reset_cmd[] = {0xBA};
  aht20_write_raw(reset_cmd, 1);
  vTaskDelay(pdMS_TO_TICKS(20));

  // ── 3. 初始化屏幕 ──
  srand(esp_random());

  float temperature = 0.0f, humidity = 0.0f, pressure = 0.0f;

  while (1) {
    // 读取 AHT20 温湿度
    esp_err_t ret = aht20_read_temperature_humidity(&temperature, &humidity);
    if (ret != ESP_OK) {
      ESP_LOGW(TAG, "AHT20 read failed (ret=%d), using previous values", ret);
    }

    // 读取 BMP280 气压
    if (s_bmp280_present) {

      float bmp280_temp = 0.0f;
      esp_err_t ret_p =
          bmp280_read_float(&s_bmp280_dev, &bmp280_temp, &pressure, NULL);
      if (ret_p != ESP_OK) {
        ESP_LOGW(TAG, "BMP280 read failed (ret=%d)", ret_p);
      } else {
        pressure /= 1000.0f;
      }
    }

    ESP_LOGI(TAG,
             "wifi信号强度: %d dBm, "
             "温度: %.1f℃  湿度: %.1f%%  气压: %.1f 千帕",
             wifi_get_rssi(), temperature, humidity, pressure);

    vTaskDelay(pdMS_TO_TICKS(1000));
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

void app_main(void) {
  ESP_LOGI(TAG, "app_main starting, creating tasks...");
  // ── 屏幕：esp_lcd_ili9341 (^2.1.0) 初始化 + 官方 test_apps 同款自检 ──
  ESP_ERROR_CHECK(lcd_init());
#if APP_LCD_SELF_TEST
  // 先跑纯色（校验颜色顺序），再用彩条测试收尾，屏幕最终停留在彩条画面。
  ESP_ERROR_CHECK(lcd_test_solid_colors());
  ESP_ERROR_CHECK(lcd_test_color_bars());
#endif

#if APP_RUN_LVGL_BENCHMARK
  // 顺序要求：lcd_test_* 注册的 on_color_trans_done 会被 lvgl_port_add_disp
  // 覆盖，所以自检必须在 LVGL 接管 panel IO 之前跑完，之后也不能再调 lcd_test_*。
  lvgl_benchmark_init();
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

  xTaskCreatePinnedToCore(wifi_task, "wifi_task", WIFI_TASK_STACK_SIZE, NULL, 4,
                          NULL, PRO_CPU_NUM);

  xTaskCreatePinnedToCore(sensor_display_task, "sensor_display_task",
                          SENSOR_TASK_STACK_SIZE, NULL, 3, NULL, APP_CPU_NUM);

  xTaskCreatePinnedToCore(usb_serial_jtag_task, "usb_serial_jtag_task", 4096,
                          NULL, 2, NULL, APP_CPU_NUM);

  // xTaskCreatePinnedToCore(lsm6ds3_fifo, "lsm6ds3_fifo", 4096, NULL, 5,
  //                         &s_lsm6ds3_fifo_task, APP_CPU_NUM);

  // app_main 完成任务创建后退出，释放自身栈空间,多任务数字越大优先级越高。
  vTaskDelete(NULL);
}

/*

to do list

1：LVGL9.5.0的陀螺仪姿态仪GUI界面。


*/

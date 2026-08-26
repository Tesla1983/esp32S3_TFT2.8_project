#include "bmp280.h"
#include "WS2812_led.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2cdev.h"
#include "led_strip.h"
#include "password.h"
#include "wifi.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "MAIN";

#define I2C_MASTER_SCL_IO GPIO_NUM_3 /*!< GPIO number for I2C master clock */
#define I2C_MASTER_SDA_IO GPIO_NUM_9 /*!< GPIO number for I2C master data  */
#define I2C_MASTER_NUM I2C_NUM_0     /*!< I2C port number for master dev */
#define I2C_MASTER_FREQ_HZ 100000    /*!< I2C master clock frequency */

#define AHT20_ADDRRES 0x38
#define BMP280_ADDRRES 0x77

#define LCD_HOST SPI2_HOST
#define LCD_CLK GPIO_NUM_12
#define LCD_MOSI GPIO_NUM_11
#define LCD_CS GPIO_NUM_10
#define LCD_DC GPIO_NUM_14
#define LCD_RST GPIO_NUM_13
#define LCD_height 320
#define LCD_width 240
#define LCD_BUFFER_LINES 40

// --- 任务栈大小 ---
#define WIFI_TASK_STACK_SIZE 4096
#define SENSOR_TASK_STACK_SIZE 8192

static esp_lcd_panel_handle_t lcd_panel = NULL;

static void lcd_init(void) {
  spi_bus_config_t bus_cfg = ILI9341_PANEL_BUS_SPI_CONFIG(
      LCD_CLK, LCD_MOSI, LCD_height * LCD_width * 2);
  ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

  esp_lcd_panel_io_handle_t io_handle = NULL;

  esp_lcd_panel_io_spi_config_t io_config = {
      .cs_gpio_num = LCD_CS,
      .dc_gpio_num = LCD_DC,
      .pclk_hz = 40 * 1000 * 1000,
      .spi_mode = 0,
      .trans_queue_depth = 10,
      .lcd_cmd_bits = 8,
      .lcd_param_bits = 8,
      .on_color_trans_done = NULL,
      .user_ctx = NULL,
      .flags.dc_high_on_cmd = 1,
      .flags.dc_low_on_data = 1,
  };
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(LCD_HOST, &io_config, &io_handle));

  esp_lcd_panel_dev_config_t panel_config = {
      .reset_gpio_num = LCD_RST,
      .rgb_ele_order = COLOR_RGB_ELEMENT_ORDER_RGB,
      .bits_per_pixel = 16,
      .vendor_config = NULL,
  };
  ESP_ERROR_CHECK(
      esp_lcd_new_panel_ili9341(io_handle, &panel_config, &lcd_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_reset(lcd_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_init(lcd_panel));

  ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(lcd_panel, false));
  ESP_ERROR_CHECK(esp_lcd_panel_mirror(lcd_panel, false, false));
  ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(lcd_panel, true));
  ESP_LOGI(TAG, "ILI9341 初始化成功！");
}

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
  ESP_ERROR_CHECK(bmp280_init_desc(&s_bmp280_dev, BMP280_ADDRRES, 0,
                                   I2C_MASTER_SDA_IO, I2C_MASTER_SCL_IO));
  // 未启用 CONFIG_I2CDEV_AUTO_ENABLE_PULLUPS，这里显式启用内部上拉
  s_bmp280_dev.i2c_dev.cfg.sda_pullup_en = true;
  s_bmp280_dev.i2c_dev.cfg.scl_pullup_en = true;
  ESP_ERROR_CHECK(bmp280_init(&s_bmp280_dev, &params));

  s_bmp280_present =
      (s_bmp280_dev.id == BMP280_CHIP_ID || s_bmp280_dev.id == BME280_CHIP_ID);
  if (s_bmp280_present) {
    ESP_LOGI(TAG, "BMP280/BME280: 设备找到 (chip_id=0x%02x)", s_bmp280_dev.id);
  } else {
    ESP_LOGW(TAG, "BMP280/BME280: 设备没找到 (chip_id=0x%02x)",
             s_bmp280_dev.id);
  }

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
    // ili9341_fill_screen(colors[index].color);
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void app_main(void) {
  ESP_LOGI(TAG, "app_main starting, creating tasks...");
  lcd_init();

  // 创建 WiFi 任务（固定到 PRO_CPU 核心0，优先级 4）
  xTaskCreatePinnedToCore(wifi_task, "wifi_task", WIFI_TASK_STACK_SIZE, NULL, 4,
                          NULL, PRO_CPU_NUM);

  // 创建传感器+屏幕任务（固定到 APP_CPU 核心1，优先级 3）
  // 优先级低于 WiFi 任务，但 WiFi 任务大部分时间处于挂起/等待状态，

  xTaskCreatePinnedToCore(sensor_display_task, "sensor_display_task",
                          SENSOR_TASK_STACK_SIZE, NULL, 3, NULL, APP_CPU_NUM);

  // app_main 完成任务创建后退出，释放自身栈空间
  vTaskDelete(NULL);
}

/*

to do list

1：写LVGL9的GUI界面，显示温湿度气压数据，显示wifi连接状态，显示LED灯带状态，显示W25Q128模块状态。
2：测试led灯带的初始化和颜色设置功能，确保可以正确显示指定颜色，用来指示WiFi连接状态。
3：在WiFi连接成功后，使用LED灯带显示绿色，表示连接成功；如果连接失败，则显示红色，表示连接失败。
4: 把W25Q128模块代码移植过来使用逻辑分析仪测试，分析模块为什么坏掉。
5：长期目标，写esp32_debug_mcp功能模块，进行AI调试，分析esp32的运行状态，进行AI调试。

*/
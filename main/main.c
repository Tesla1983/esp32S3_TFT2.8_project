#include "aht20.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2c_bus.h"
#include "i2c_scan.h"
#include "ili9341_driver.h"
#include "password.h"
#include "wifi.h"
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "MAIN";

#define I2C_MASTER_SCL_IO GPIO_NUM_3 /*!< GPIO number for I2C master clock */
#define I2C_MASTER_SDA_IO GPIO_NUM_9 /*!< GPIO number for I2C master data  */
#define I2C_MASTER_NUM I2C_NUM_0     /*!< I2C port number for master dev */
#define I2C_MASTER_FREQ_HZ 100000    /*!< I2C master clock frequency */

#define AHT20_ADDRRES 0x38
#define BMP280_ADDRRES 0x77

// --- 任务栈大小 ---
#define WIFI_TASK_STACK_SIZE 4096
#define SENSOR_TASK_STACK_SIZE 8192

typedef struct {
  uint16_t color;
  const char *color_name;
} color_enty_t;

static const color_enty_t colors[] = {
    {ILI9341_RED, "RED"},       {ILI9341_GREEN, "GREEN"},
    {ILI9341_BLUE, "BLUE"},     {ILI9341_YELLOW, "YELLOW"},
    {ILI9341_CYAN, "CYAN"},     {ILI9341_PURPLE, "PURPLE"},
    {ILI9341_ORANGE, "ORANGE"}, {ILI9341_GRAY, "GRAY"},
    {ILI9341_BROWN, "BROWN"},
};

// 让传感器任务可以访问 I2C 总线和 AHT20 句柄
static i2c_bus_handle_t s_i2c_bus = NULL;
static aht20_dev_handle_t s_aht20_handle = NULL;

/**
 * @brief WiFi 任务：只负责初始化 WiFi 并等待连接结果
 *        即使 WiFi 等待超时也只影响自己，不阻塞传感器/屏幕任务
 */
static void wifi_task(void *pvParameters) {
  ESP_LOGI(TAG, "WiFi task started on core %d", xPortGetCoreID());

  wifi_init(ssid, password, NULL);
  // 带超时等待：最多等 10 秒，避免 WiFi 连不上时永久阻塞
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

/**
 * @brief 传感器 + 屏幕任务：初始化 I2C、AHT20、ILI9341，
 *        然后每 1 秒读取温湿度并刷新屏幕
 */
static void sensor_display_task(void *pvParameters) {
  ESP_LOGI(TAG, "Sensor/Display task started on core %d", xPortGetCoreID());

  // ---- 1. 初始化 I2C 总线 ----
  const i2c_master_bus_config_t i2c_master_bus_conf = {
      .i2c_port = I2C_MASTER_NUM,
      .sda_io_num = I2C_MASTER_SDA_IO,
      .scl_io_num = I2C_MASTER_SCL_IO,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
      .flags.enable_internal_pullup = true,
  };
  i2c_master_bus_handle_t master_bus = NULL;
  ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_master_bus_conf, &master_bus));

  // ---- 2. 让 espressif/i2c_bus 组件复用上面已初始化的总线 ----
  const i2c_config_t i2c_bus_conf = {
      .mode = I2C_MODE_MASTER,
      .sda_io_num = I2C_MASTER_SDA_IO,
      .scl_io_num = I2C_MASTER_SCL_IO,
      .sda_pullup_en = true,
      .scl_pullup_en = true,
      .master.clk_speed = I2C_MASTER_FREQ_HZ,
  };
  s_i2c_bus = i2c_bus_create(I2C_MASTER_NUM, &i2c_bus_conf);
  assert(s_i2c_bus != NULL);

  // ---- 3. 初始化 AHT20 传感器 ----
  uint8_t aht20_addr = AHT20_ADDRRES;
  ESP_LOGI(TAG, "AHT20 使用默认地址 0x%02x", aht20_addr);
  aht20_i2c_config_t aht20_i2c_conf = {
      .bus_inst = s_i2c_bus,
      .i2c_addr = aht20_addr,
  };
  ESP_ERROR_CHECK(aht20_new_sensor(&aht20_i2c_conf, &s_aht20_handle));

  // ---- 4. 初始化屏幕 ----
  srand(esp_random());
  ili9341_init();

  // ---- 5. 主循环：每 1 秒切换颜色并刷新传感器数据 ----
  uint32_t temperature_raw, humidity_raw;
  float temperature = 0.0f, humidity = 0.0f;
  int count = sizeof(colors) / sizeof(colors[0]);

  while (1) {
    esp_err_t ret =
        aht20_read_temperature_humidity(s_aht20_handle, &temperature_raw,
                                        &temperature, &humidity_raw, &humidity);
    if (ret != ESP_OK) {
      ESP_LOGW(TAG, "AHT20 read failed (ret=%d), using previous values", ret);
    }

    int index = rand() % count;
    ESP_LOGI(
        TAG,
        "Random color: %s, wifi信号强度: %d dBm\n 温度: %.1f℃   湿度: %.1f%%",
        colors[index].color_name, wifi_get_rssi(), temperature, humidity);
    ili9341_fill_screen(colors[index].color);
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void app_main(void) {
  ESP_LOGI(TAG, "app_main starting, creating tasks...");

  // 创建 WiFi 任务（固定到 PRO_CPU 核心0，优先级 4）
  xTaskCreatePinnedToCore(wifi_task, "wifi_task", WIFI_TASK_STACK_SIZE, NULL, 4,
                          NULL, PRO_CPU_NUM);

  // 创建传感器+屏幕任务（固定到 APP_CPU 核心1，优先级 3）
  // 优先级低于 WiFi 任务，但 WiFi 任务大部分时间处于挂起/等待状态，
  // 因此传感器任务可获得充分 CPU 时间
  xTaskCreatePinnedToCore(sensor_display_task, "sensor_display_task",
                          SENSOR_TASK_STACK_SIZE, NULL, 3, NULL, APP_CPU_NUM);

  // app_main 完成任务创建后退出，释放自身栈空间
  vTaskDelete(NULL);
}

/*to do list
  
#1：写读取气压计参数加入到传感器任务中。
#2：写一个Python脚本，把ESP-IDF Size任务生成的内存分布表格翻译成中文。

*/
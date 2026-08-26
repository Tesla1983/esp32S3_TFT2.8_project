#include "WS2812_led.h"
#include "esp_check.h"
#include "esp_log.h"
#include "led_strip.h"

static const char *TAG_WS2812 = "WS2812";
static led_strip_handle_t led_strip = NULL;

#define LED_GPIO 48
#define LED_STRIP_LENGTH 1
#define LED_STRIP_USE_DMA 0
#define LED_STRIP_MEMORY_BLOCK_WORDS 1024

#define LED_STRIP_RMT_RES_HZ (10 * 1000 * 1000)

led_strip_handle_t configure_led(void) {

  led_strip_config_t strip_config = {
      .strip_gpio_num = LED_GPIO,
      .max_leds = LED_STRIP_LENGTH,
      .led_model = LED_MODEL_WS2812, // LED strip model
      .color_component_format =
          LED_STRIP_COLOR_COMPONENT_FMT_GRB, // The color order of the strip:
                                             // GRB
      .flags = {
          .invert_out = false, // 不反转输出信号
      }};

  // LED strip backend configuration: RMT
  led_strip_rmt_config_t rmt_config = {
      .clk_src = RMT_CLK_SRC_DEFAULT, // different clock source can lead to
                                      // different power consumption
      .resolution_hz = LED_STRIP_RMT_RES_HZ, // RMT counter clock frequency
      .mem_block_symbols =
          LED_STRIP_MEMORY_BLOCK_WORDS, // the memory block size used by the RMT
      .flags = {
          .with_dma = LED_STRIP_USE_DMA, 
      }};
  ESP_ERROR_CHECK(
      led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
  ESP_LOGI(TAG_WS2812, "使用RMT后端创建了LED灯带对象");

  // 清空并刷新（关灯）
  led_strip_clear(led_strip);
  return led_strip;
}

esp_err_t ws2812_init(void) {
  if (led_strip == NULL) {
    led_strip = configure_led();
  }
  return ESP_OK;
}

esp_err_t ws2812_set_color(uint8_t r, uint8_t g, uint8_t b) {
  if (led_strip == NULL) {
    ESP_LOGE(TAG_WS2812, "LED灯带未初始化");
    return ESP_ERR_INVALID_STATE;
  }
  led_strip_set_pixel(led_strip, 0, r, g, b);
  led_strip_refresh(led_strip);
  return ESP_OK;
}

esp_err_t ws2812_set_brightness(uint8_t brightness) {
  if (led_strip == NULL) {
    ESP_LOGE(TAG_WS2812, "LED灯带未初始化");
    return ESP_ERR_INVALID_STATE;
  }
  led_strip_set_pixel(led_strip, 0, brightness, brightness, brightness);
  led_strip_refresh(led_strip);
  return ESP_OK;
}

esp_err_t ws2812_set_color_brightness(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness) {
  if (led_strip == NULL) {
    ESP_LOGE(TAG_WS2812, "LED灯带未初始化");
    return ESP_ERR_INVALID_STATE;
  }
  // 根据亮度调整颜色值
  uint32_t adjusted_r = (r * brightness) / 255;
  uint32_t adjusted_g = (g * brightness) / 255;
  uint32_t adjusted_b = (b * brightness) / 255;

  led_strip_set_pixel(led_strip, 0, adjusted_r, adjusted_g, adjusted_b);
  led_strip_refresh(led_strip);
  return ESP_OK;
}

esp_err_t ws2812_clear(void) {
    if (led_strip == NULL) {
        ESP_LOGE(TAG_WS2812, "LED灯带未初始化");
        return ESP_ERR_INVALID_STATE;
    }
    led_strip_clear(led_strip);
    return ESP_OK;
}
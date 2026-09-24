#include "WS2812_led.h"

#include <inttypes.h>
#include <stdbool.h>

#include "esp_check.h"
#include "esp_log.h"
#include "led_strip.h"

static const char *TAG_WS2812 = "WS2812";
static led_strip_handle_t led_strip = NULL;
/* 初始化是否已尝试过且成功（供 ws2812_is_ready() 查询，免去调用方拿 handle）。 */
static bool s_ready = false;

#define LED_GPIO 48
#define LED_STRIP_USE_DMA 0
/* ⚠️ 非 DMA 模式下**必须填 0**（＝让驱动自选合适的 memory block）。
   这里原先是 1024 —— 那是**开了 DMA 时**才该用的值（`led_strip` 官方示例
   examples/led_strip_rmt_ws2812 对此有明确分支说明）。
   填 1024 的后果（实测，2026-09-20）：`rmt_new_tx_channel()` 返回
   ESP_ERR_NOT_FOUND，驱动侧报 `no free tx channels` ——
   依据 ESP-IDF v6.0.3 源码 `esp_driver_rmt/src/rmt_tx.c:154-168`：
       mem_block_num = mem_block_symbols / SOC_RMT_MEM_WORDS_PER_CHANNEL;  // 1024/48 = 21→22
       uint32_t channel_mask = (1 << mem_block_num) - 1;                   // 占掉 22 个"通道位"
   即：请求的内存块数远超该组实际通道数 ⇒ 找不到可用通道。
   症状是"WS2812 完全点不亮"，且因 `led_strip_new_rmt_device` 返回错误码、
   不 abort，表现得很安静（只留一行 E 级日志）。 */
#define LED_STRIP_MEMORY_BLOCK_WORDS 0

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
  /* ⚠️ 这里**故意不用** ESP_ERROR_CHECK。
     本函数现在由 app_main 在**开机最早期**调用（初始化状态灯，见 main.c 的
     APP_WS2812_BOOT_LED），若 RMT 创建失败就 abort，等于把"一个可选指示灯坏了"
     升级成"整机起不来" —— 代价完全不对等。
     改为返回 NULL，由 ws2812_init() 把失败上报给调用方做降级
     （与本项目 AHT20/BMP280 的"外设失败降级、不阻塞主流程"做法一致）。 */
  const esp_err_t ret =
      led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG_WS2812, "创建LED灯带对象失败(%s)：状态灯功能降级",
             esp_err_to_name(ret));
    led_strip = NULL;
    return NULL;
  }
  ESP_LOGI(TAG_WS2812, "使用RMT后端创建了LED灯带对象");

  // 清空并刷新（关灯）
  led_strip_clear(led_strip);
  return led_strip;
}

esp_err_t ws2812_init(void) {
  if (led_strip == NULL) {
    led_strip = configure_led();
  }
  s_ready = (led_strip != NULL);
  /* 把失败如实返回：调用方据此决定是否继续用灯（而不是拿到"假成功"，
     后续每次 set_color 都刷一行 E 级日志）。 */
  return s_ready ? ESP_OK : ESP_FAIL;
}

bool ws2812_is_ready(void) { return s_ready; }

/* ── 内部：未初始化统一报错 ────────────────────────────────────────── */
static inline esp_err_t ws2812_check_ready(void) {
  if (led_strip == NULL) {
    ESP_LOGE(TAG_WS2812, "LED灯带未初始化");
    return ESP_ERR_INVALID_STATE;
  }
  return ESP_OK;
}

/* ── 内部：下标校验（多灯支持）────────────────────────────────────────
 * idx 为 uint32_t ⇒ 只可能上溢，不可能为负，故只需判 >= LED_STRIP_LENGTH。 */
static inline esp_err_t ws2812_check_idx(uint32_t idx) {
  if (idx >= (uint32_t)LED_STRIP_LENGTH) {
    ESP_LOGE(TAG_WS2812, "灯珠下标越界：idx=%" PRIu32 " >= %d", idx,
             LED_STRIP_LENGTH);
    return ESP_ERR_INVALID_ARG;
  }
  return ESP_OK;
}

esp_err_t ws2812_set_pixel(uint32_t idx, uint8_t r, uint8_t g, uint8_t b) {
  ESP_RETURN_ON_ERROR(ws2812_check_ready(), TAG_WS2812, "未初始化");
  ESP_RETURN_ON_ERROR(ws2812_check_idx(idx), TAG_WS2812, "下标越界");
  ESP_RETURN_ON_ERROR(led_strip_set_pixel(led_strip, idx, r, g, b), TAG_WS2812,
                      "写像素失败");
  return led_strip_refresh(led_strip);
}

esp_err_t ws2812_set_pixel_brightness(uint32_t idx, uint8_t r, uint8_t g,
                                      uint8_t b, uint8_t brightness) {
  ESP_RETURN_ON_ERROR(ws2812_check_ready(), TAG_WS2812, "未初始化");
  ESP_RETURN_ON_ERROR(ws2812_check_idx(idx), TAG_WS2812, "下标越界");
  /* 线性缩放（整数截断，向下取整）。
     ⚠️ 非人眼感知均匀；若将来要视觉线性调光，在此处引入 Gamma 查表即可，
        对外接口不必变。 */
  const uint32_t adjusted_r = ((uint32_t)r * brightness) / 255u;
  const uint32_t adjusted_g = ((uint32_t)g * brightness) / 255u;
  const uint32_t adjusted_b = ((uint32_t)b * brightness) / 255u;

  ESP_RETURN_ON_ERROR(led_strip_set_pixel(led_strip, idx, adjusted_r,
                                          adjusted_g, adjusted_b),
                      TAG_WS2812, "写像素失败");
  return led_strip_refresh(led_strip);
}

esp_err_t ws2812_set_color(uint8_t r, uint8_t g, uint8_t b) {
  return ws2812_set_pixel(0, r, g, b);
}

esp_err_t ws2812_set_brightness(uint8_t brightness) {
  /* 语义 = 三通道同值灰度（写 v,v,v），非"按当前颜色缩放"。 */
  return ws2812_set_pixel(0, brightness, brightness, brightness);
}

esp_err_t ws2812_set_color_brightness(uint8_t r, uint8_t g, uint8_t b,
                                      uint8_t brightness) {
  return ws2812_set_pixel_brightness(0, r, g, b, brightness);
}

esp_err_t ws2812_clear(void) {
  ESP_RETURN_ON_ERROR(ws2812_check_ready(), TAG_WS2812, "未初始化");
  return led_strip_clear(led_strip);
}

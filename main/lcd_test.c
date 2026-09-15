/**
 * @file lcd_test.c
 * @brief ILI9341 屏幕自检实现（参考 official test_apps 的彩条测试流程）
 */
#include "lcd_test.h"

#include <stdint.h>

#include "driver/spi_common.h" /* SPI_SWAP_DATA_TX */
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "lcd.h"

static const char *TAG = "LCD_TEST";

/* 官方 test_apps 用 16 段彩条覆盖 RGB565 的 16 个数据位 */
#define LCD_TEST_BARS 16
/* LCD_V_RES / LCD_TEST_BARS 行/段（整除，避免出现半个彩条；竖屏 320/16=20，横屏 240/16=15）；每段宽度是整屏 LCD_H_RES */
#define LCD_TEST_BAR_LINES (LCD_V_RES / LCD_TEST_BARS)
/* 单次 DMA 传输等待上限 */
#define LCD_TEST_TRANS_TIMEOUT_MS 1000
/* 纯色测试每种颜色停留时间 */
#define LCD_TEST_COLOR_HOLD_MS 600

static SemaphoreHandle_t s_trans_done = NULL;
static bool s_cb_registered = false;

/**
 * @brief 与官方 test_apps 的 test_notify_refresh_ready() 等价：
 *        颜色数据（DMA）传输完成后在 ISR 中释放信号量。缓冲区必须等到
 *        该信号量被释放后才能复用/释放，否则会出现撕裂或花屏。
 */
static bool IRAM_ATTR lcd_test_on_color_trans_done(
    esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_io_event_data_t *edata,
    void *user_ctx) {
  BaseType_t need_yield = pdFALSE;
  if (s_trans_done != NULL) {
    xSemaphoreGiveFromISR(s_trans_done, &need_yield);
  }
  return need_yield == pdTRUE;
}

static esp_err_t lcd_test_register_cb(void) {
  if (s_trans_done == NULL) {
    s_trans_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_trans_done != NULL, ESP_ERR_NO_MEM, TAG,
                        "create transmit-done semaphore failed");
  }

  // lcd_init() 创建 panel IO 时未注册回调，这里注册一次即可
  // （重复注册会触发 "Callback on_color_trans_done was already set" 警告）。
  // 之后若启用 LVGL，lvgl_port_add_disp() 会用自己的回调覆盖它，
  // 因此本测试需要在 LVGL 初始化之前跑完；LVGL 起来之后也不得再调用 lcd_test_*，
  // 否则会一直等不到 DMA 完成信号（lcd_test_draw_and_wait 会超时）。
  if (s_cb_registered) {
    return ESP_OK;
  }

  const esp_lcd_panel_io_callbacks_t cbs = {
      .on_color_trans_done = lcd_test_on_color_trans_done,
  };
  ESP_RETURN_ON_ERROR(
      esp_lcd_panel_io_register_event_callbacks(lcd_get_io(), &cbs, NULL), TAG,
      "register color-trans-done callback failed");
  s_cb_registered = true;
  return ESP_OK;
}

static esp_err_t lcd_test_alloc_buffer(uint16_t **out_buffer, size_t *out_lines) {
  // 缓冲大小与 lcd.c 的 SPI max_transfer_sz 保持一致（LCD_DRAW_BUFF_LINES 行）
  const size_t lines = LCD_DRAW_BUFF_LINES;
  const size_t bytes = LCD_H_RES * lines * sizeof(uint16_t);
  uint16_t *buffer = heap_caps_malloc(bytes, MALLOC_CAP_DMA);
  ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_NO_MEM, TAG,
                      "allocate %u bytes DMA buffer failed", (unsigned)bytes);

  *out_buffer = buffer;
  *out_lines = lines;
  return ESP_OK;
}

/**
 * @brief 按 ILI9341 的传输字节序（高字节先发）把一片像素填成同一颜色
 * @note  ILI9341 的 RGB565 每个像素先收高字节，SPI 又按内存顺序发送，
 *        所以内存中必须先放高字节（与 esp_lvgl_port 的 flags.swap_bytes 同一含义）
 */
static void lcd_test_fill_buffer(uint16_t *buffer, size_t pixels,
                                 uint16_t rgb565) {
  const uint8_t hi = (uint8_t)((rgb565 >> 8) & 0xFF);
  const uint8_t lo = (uint8_t)(rgb565 & 0xFF);
  uint8_t *bytes = (uint8_t *)buffer;
  for (size_t i = 0; i < pixels; i++) {
    bytes[i * 2 + 0] = hi;
    bytes[i * 2 + 1] = lo;
  }
}

/**
 * @brief 提交一块区域并在 DMA 传输完成后再返回
 */
static esp_err_t lcd_test_draw_and_wait(esp_lcd_panel_handle_t panel, int x0,
                                        int y0, int x1, int y1,
                                        const void *color_data) {
  // 清掉可能残留的信号量，避免把上一次的完成误判为本次完成
  xSemaphoreTake(s_trans_done, 0);

  ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(panel, x0, y0, x1, y1,
                                                color_data),
                      TAG, "draw_bitmap(%d,%d)-(%d,%d) failed", x0, y0, x1, y1);

  ESP_RETURN_ON_FALSE(
      xSemaphoreTake(s_trans_done, pdMS_TO_TICKS(LCD_TEST_TRANS_TIMEOUT_MS)) ==
          pdTRUE,
      ESP_ERR_TIMEOUT, TAG, "wait SPI transfer done timeout (%d,%d)-(%d,%d)",
      x0, y0, x1, y1);
  return ESP_OK;
}

esp_err_t lcd_test_color_bars(void) {
  esp_lcd_panel_handle_t panel = lcd_get_panel();
  ESP_RETURN_ON_FALSE(panel != NULL, ESP_ERR_INVALID_STATE, TAG,
                      "LCD 未初始化，请先调用 lcd_init()");
  ESP_RETURN_ON_ERROR(lcd_test_register_cb(), TAG, "register callback failed");

  uint16_t *buffer = NULL;
  size_t lines = 0;
  ESP_RETURN_ON_ERROR(lcd_test_alloc_buffer(&buffer, &lines), TAG,
                      "allocate DMA buffer failed");

  const size_t bar_lines = LCD_TEST_BAR_LINES;
  ESP_LOGI(TAG, "彩条测试开始: %d 段 x %u 行/段（颜色由暗到亮，不是彩虹顺序）",
           LCD_TEST_BARS, (unsigned)bar_lines);

  esp_err_t ret = ESP_OK;
  for (int bar = 0; bar < LCD_TEST_BARS; bar++) {
    // 与官方 test_apps 相同的配色：第 bar 段只点亮 RGB565 的第 bar 位。
    // 低字节先写入的效果 = 该 16bit 值按高字节先发（ILI9341 的要求）。
    const uint32_t color = SPI_SWAP_DATA_TX((1UL << bar), 16);
    uint8_t *bytes = (uint8_t *)buffer;
    for (size_t i = 0; i < (size_t)LCD_H_RES * bar_lines; i++) {
      bytes[i * 2 + 0] = (uint8_t)((color >> 0) & 0xFF);
      bytes[i * 2 + 1] = (uint8_t)((color >> 8) & 0xFF);
    }

    ret = lcd_test_draw_and_wait(panel, 0, bar * (int)bar_lines, LCD_H_RES,
                                 (bar + 1) * (int)bar_lines, buffer);
    if (ret != ESP_OK) {
      break;
    }
  }

  heap_caps_free(buffer);

  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "彩条测试失败: %s", esp_err_to_name(ret));
    return ret;
  }

  // 条带排列方向由 lcd.h 的 LCD_SWAP_XY 决定，两种都算通过：
  //   swap_xy=1（横屏）-> 16 条竖直彩带，从左到右；
  //   swap_xy=0（竖屏）-> 16 条水平彩带，自上而下。
  ESP_LOGI(TAG, "彩条测试通过: 屏幕应显示 %d 条%s的彩带", LCD_TEST_BARS,
           LCD_SWAP_XY ? "从左到右(竖排)" : "自上而下(横排)");
  return ESP_OK;
}

esp_err_t lcd_test_solid_colors(void) {
  static const uint16_t k_colors[] = {
      0xF800, /* 红 */
      0x07E0, /* 绿 */
      0x001F, /* 蓝 */
      0xFFFF, /* 白 */
  };
  static const char *k_names[] = {"红", "绿", "蓝", "白"};

  esp_lcd_panel_handle_t panel = lcd_get_panel();
  ESP_RETURN_ON_FALSE(panel != NULL, ESP_ERR_INVALID_STATE, TAG,
                      "LCD 未初始化，请先调用 lcd_init()");
  ESP_RETURN_ON_ERROR(lcd_test_register_cb(), TAG, "register callback failed");

  uint16_t *buffer = NULL;
  size_t lines = 0;
  ESP_RETURN_ON_ERROR(lcd_test_alloc_buffer(&buffer, &lines), TAG,
                      "allocate DMA buffer failed");

  const size_t color_count = sizeof(k_colors) / sizeof(k_colors[0]);
  ESP_LOGI(TAG, "纯色测试开始: 依次显示 红/绿/蓝/白 各 %d ms",
           LCD_TEST_COLOR_HOLD_MS);

  esp_err_t ret = ESP_OK;
  for (size_t c = 0; c < color_count && ret == ESP_OK; c++) {
    lcd_test_fill_buffer(buffer, (size_t)LCD_H_RES * lines, k_colors[c]);

    for (int y = 0; y < LCD_V_RES; y += (int)lines) {
      const int chunk =
          (y + (int)lines > LCD_V_RES) ? (LCD_V_RES - y) : (int)lines;
      ret = lcd_test_draw_and_wait(panel, 0, y, LCD_H_RES, y + chunk, buffer);
      if (ret != ESP_OK) {
        break;
      }
    }

    if (ret == ESP_OK) {
      ESP_LOGI(TAG, "  纯色 %s (0x%04X) 显示完成", k_names[c], k_colors[c]);
      vTaskDelay(pdMS_TO_TICKS(LCD_TEST_COLOR_HOLD_MS));
    }
  }

  heap_caps_free(buffer);

  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "纯色测试失败: %s", esp_err_to_name(ret));
    return ret;
  }

  ESP_LOGI(TAG, "纯色测试通过: 若红蓝互换请把 lcd.h 的 LCD_COLOR_ORDER 改为 BGR");
  return ESP_OK;
}

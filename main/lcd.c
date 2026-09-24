/**
 * @file lcd.c
 * @brief ILI9341 屏幕初始化（espressif/esp_lcd_ili9341 ^2.1.0）
 */
#include "lcd.h"

#include "esp_check.h"
#include "esp_lcd_ili9341.h"
#include "esp_log.h"

#if LCD_USE_VENDOR_INIT_CMDS
#include "esp_lcd_ili9341_init_cmds_1.h"
#endif

static const char *TAG = "LCD";

static esp_lcd_panel_io_handle_t s_io = NULL;
static esp_lcd_panel_handle_t s_panel = NULL;

esp_lcd_panel_io_handle_t lcd_get_io(void) { return s_io; }

esp_lcd_panel_handle_t lcd_get_panel(void) { return s_panel; }

esp_err_t lcd_set_backlight(bool on) {
#if LCD_PIN_BL >= 0
  gpio_config_t io_conf = {
      .pin_bit_mask = 1ULL << LCD_PIN_BL,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  ESP_RETURN_ON_ERROR(gpio_config(&io_conf), TAG, "configure backlight gpio failed");
  return gpio_set_level(LCD_PIN_BL, on ? 1 : 0);
#else
  (void)on;
  return ESP_OK; /* 本板背光硬件常亮 */
#endif
}

esp_err_t lcd_init(void) {
  esp_err_t ret = ESP_OK;

  ESP_RETURN_ON_FALSE(s_panel == NULL, ESP_ERR_INVALID_STATE, TAG,
                      "LCD already initialized");

  ESP_LOGI(TAG, "初始化 SPI 总线: host=%d sclk=%d mosi=%d miso=%d", (int)LCD_HOST,
           (int)LCD_PIN_SCLK, (int)LCD_PIN_MOSI, (int)LCD_PIN_MISO);

  // 官方 2.x 提供的总线配置宏；本板 MISO 与 LSM6DS3 共用，需要覆盖回 GPIO8。
  spi_bus_config_t bus_cfg = ILI9341_PANEL_BUS_SPI_CONFIG(
      LCD_PIN_SCLK, LCD_PIN_MOSI,
      LCD_H_RES * LCD_DRAW_BUFF_LINES * sizeof(uint16_t));
  bus_cfg.miso_io_num = LCD_PIN_MISO;

  ret = spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
  if (ret == ESP_ERR_INVALID_STATE) {
    // 总线已被其它模块（例如 LSM6DS3 先初始化）占用时直接复用。
    ESP_LOGW(TAG, "SPI%d 总线已初始化，复用现有总线配置", (int)LCD_HOST);
    ret = ESP_OK;
  }
  ESP_GOTO_ON_ERROR(ret, err, TAG, "spi_bus_initialize failed");

  ESP_LOGI(TAG, "安装 panel IO 并创建 ILI9341 面板驱动");
  /* 🔴 【重要】不能用 ILI9341_PANEL_IO_SPI_CONFIG 宏！
   *
   *  该宏（esp_lcd_ili9341.h:88）把 `.pclk_hz` **硬编码为 40 MHz**：
   *      #define ILI9341_PANEL_IO_SPI_CONFIG(cs, dc, cb, ctx) \
   *          { ... .pclk_hz = 40 * 1000 * 1000, ... }
   *  而本工程 `lcd.h` 里的 `LCD_PIXEL_CLK_HZ` 宏**从未被引用**（是死宏），
   *  改它不会影响任何行为 —— 2026-09-24 曾因此白烧一次 80 MHz 固件。
   *
   *  ⇒ 这里改为**显式初始化**，把 pclk_hz 交给 LCD_PIXEL_CLK_HZ 控制，
   *     其余字段逐项对齐宏的取值（DC 极性默认值：命令拉低/数据拉高）。
   *  官方依据见 lcd.h 中 LCD_PIXEL_CLK_HZ 的注释。
   *
   *  on_color_trans_done 故意留空：由使用者（esp_lvgl_port）自行注册。 */
  const esp_lcd_panel_io_spi_config_t io_config = {
      .cs_gpio_num = LCD_PIN_CS,
      .dc_gpio_num = LCD_PIN_DC,
      .spi_mode = 0,
      .pclk_hz = LCD_PIXEL_CLK_HZ, /*!< 由 lcd.h 控制（40 / 60 / 80 MHz） */
      .trans_queue_depth = 10,
      .on_color_trans_done = NULL,
      .user_ctx = NULL,
      .lcd_cmd_bits = 8,
      .lcd_param_bits = 8,
  };
  ESP_LOGI(TAG, "panel IO: pclk=%d Hz", (int)io_config.pclk_hz);
  ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST,
                                             &io_config, &s_io),
                    err, TAG, "esp_lcd_new_panel_io_spi failed");

#if LCD_USE_VENDOR_INIT_CMDS
  ili9341_vendor_config_t vendor_config = {
      .init_cmds = ili9341_lcd_init_vendor,
      .init_cmds_size =
          sizeof(ili9341_lcd_init_vendor) / sizeof(ili9341_lcd_init_cmd_t),
  };
#endif

  const esp_lcd_panel_dev_config_t panel_config = {
      .reset_gpio_num = LCD_PIN_RST,
      .rgb_ele_order = LCD_COLOR_ORDER,
      .bits_per_pixel = 16, /* RGB565，对应命令 3Ah = 0x55 */
#if LCD_USE_VENDOR_INIT_CMDS
      .vendor_config = &vendor_config,
#else
      .vendor_config = NULL, /* 使用组件内置默认初始化序列 */
#endif
  };
  ESP_GOTO_ON_ERROR(esp_lcd_new_panel_ili9341(s_io, &panel_config, &s_panel), err,
                    TAG, "esp_lcd_new_panel_ili9341 failed");

#if APP_LCD_FAIL_DRILL
  /* 【P0-2 演练】模拟"面板不应答"（= 排线接触不良）：SPI 总线与 panel 对象
     都已真实建立，只是后续通信走不通。强制 goto err ⇒ 顺带验证资源回收。
     注入点选在这里的理由见 lcd.h 的 APP_LCD_FAIL_DRILL 说明。 */
  ESP_LOGW(TAG, "【P0-2 演练】APP_LCD_FAIL_DRILL=1：强制面板通信失败"
                "（模拟排线接触不良）");
  ret = ESP_ERR_TIMEOUT;
  goto err;
#endif

  ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(s_panel), err, TAG, "panel reset failed");
  ESP_GOTO_ON_ERROR(esp_lcd_panel_init(s_panel), err, TAG, "panel init failed");
  ESP_GOTO_ON_ERROR(esp_lcd_panel_swap_xy(s_panel, LCD_SWAP_XY), err, TAG,
                    "panel swap_xy failed");
  ESP_GOTO_ON_ERROR(esp_lcd_panel_mirror(s_panel, LCD_MIRROR_X, LCD_MIRROR_Y),
                    err, TAG, "panel mirror failed");
  ESP_GOTO_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), err, TAG,
                    "panel display on failed");
  ESP_GOTO_ON_ERROR(lcd_set_backlight(true), err, TAG, "backlight on failed");

  ESP_LOGI(TAG, "ILI9341 初始化成功 (%dx%d, RGB565, swap_xy=%d, mirror_x=%d, "
                "mirror_y=%d)",
           LCD_H_RES, LCD_V_RES, (int)LCD_SWAP_XY, (int)LCD_MIRROR_X,
           (int)LCD_MIRROR_Y);
  return ESP_OK;

err:
  if (s_panel != NULL) {
    esp_lcd_panel_del(s_panel);
    s_panel = NULL;
  }
  if (s_io != NULL) {
    esp_lcd_panel_io_del(s_io);
    s_io = NULL;
  }
  return ret;
}

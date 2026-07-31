#include "ili9341_driver.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_log.h"

// --- 引脚定义 ---
#define PIN_CS     10
#define PIN_DC     14
#define PIN_RST    13
#define PIN_MOSI   11
#define PIN_SCLK   12
#define PIN_BL     -1   // 背光引脚，-1 表示不使用，如有背光请修改为实际 GPIO 号

// --- 屏幕参数 ---
#define DISPLAY_WIDTH   240
#define DISPLAY_HEIGHT  320
#define SPI_HOST        SPI2_HOST
#define DMA_CHAN        SPI_DMA_CH_AUTO

// --- ILI9341 命令 ---
#define CMD_SOFT_RESET  0x01
#define CMD_SLEEP_OUT   0x11
#define CMD_DISPLAY_ON  0x29
#define CMD_SET_COLUMN  0x2A
#define CMD_SET_PAGE    0x2B
#define CMD_WRITE_MEM   0x2C
#define CMD_READ_ID     0x04
#define CMD_MADCTL      0x36
#define CMD_PIXFMT      0x3A

// --- 双缓冲 ---
#define BUFFER_ROWS     10
#define BUFFER_SIZE     (DISPLAY_WIDTH * BUFFER_ROWS * 2)  // 每次刷新 10 行
static uint8_t *s_frame_buffer1 = NULL;
static uint8_t *s_frame_buffer2 = NULL;
static uint8_t *s_active_buffer = NULL;
static spi_device_handle_t s_spi = NULL;

static const char *TAG = "ILI9341";

// ---------- 内部函数 ----------
static void ili9341_send_cmd(uint8_t cmd) {
    spi_transaction_t t = {
        .length = 8,
        .tx_buffer = &cmd,
    };
    gpio_set_level(PIN_DC, 0);
    spi_device_transmit(s_spi, &t);
}

static void ili9341_send_data(uint8_t *data, size_t len) {
    spi_transaction_t t = {
        .length = len * 8,
        .tx_buffer = data,
    };
    gpio_set_level(PIN_DC, 1);
    spi_device_transmit(s_spi, &t);
}

static void ili9341_set_window(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2) {
    uint8_t data[4];

    ili9341_send_cmd(CMD_SET_COLUMN);
    data[0] = (x1 >> 8) & 0xFF;
    data[1] = x1 & 0xFF;
    data[2] = (x2 >> 8) & 0xFF;
    data[3] = x2 & 0xFF;
    ili9341_send_data(data, 4);

    ili9341_send_cmd(CMD_SET_PAGE);
    data[0] = (y1 >> 8) & 0xFF;
    data[1] = y1 & 0xFF;
    data[2] = (y2 >> 8) & 0xFF;
    data[3] = y2 & 0xFF;
    ili9341_send_data(data, 4);

    ili9341_send_cmd(CMD_WRITE_MEM);
}

static void ili9341_flush_buffer(uint8_t *buffer, size_t len) {
    spi_transaction_t t = {
        .length = len * 8,
        .tx_buffer = buffer,
    };
    gpio_set_level(PIN_DC, 1);
    spi_device_transmit(s_spi, &t);
}

static void ili9341_init_hardware(void) {
    // GPIO
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << PIN_DC) | (1ULL << PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    // 如果定义了背光引脚，初始化它
#if PIN_BL >= 0
    gpio_config_t bl_conf = {
        .pin_bit_mask = (1ULL << PIN_BL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&bl_conf);
    gpio_set_level(PIN_BL, 1);  // 开启背光
#endif

    // SPI
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = BUFFER_SIZE * 2 + 8,
    };
    spi_device_interface_config_t dev_cfg = {
            .clock_speed_hz = 40 * 1000 * 1000,  // 40 MHz
        .mode = 0,
        .spics_io_num = PIN_CS,
        .queue_size = 1,
    };

    esp_err_t ret = spi_bus_initialize(SPI_HOST, &bus_cfg, DMA_CHAN);
    ESP_ERROR_CHECK(ret);
    ret = spi_bus_add_device(SPI_HOST, &dev_cfg, &s_spi);
    ESP_ERROR_CHECK(ret);
}

static void ili9341_init_screen(void) {
    // 硬件复位
    gpio_set_level(PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    // ---- 乐鑫官方 ILI9341 完整初始化序列 ----

    // Power Control B (0xCF)
    ili9341_send_cmd(0xCF);
    uint8_t power_ctrl_b[] = {0x00, 0x83, 0x30};
    ili9341_send_data(power_ctrl_b, sizeof(power_ctrl_b));

    // Power On Sequence Control (0xED)
    ili9341_send_cmd(0xED);
    uint8_t power_on_seq[] = {0x64, 0x03, 0x12, 0x81};
    ili9341_send_data(power_on_seq, sizeof(power_on_seq));

    // Driver Timing Control A (0xE8)
    ili9341_send_cmd(0xE8);
    uint8_t driver_timing_a[] = {0x85, 0x01, 0x79};
    ili9341_send_data(driver_timing_a, sizeof(driver_timing_a));

    // Power Control A (0xCB)
    ili9341_send_cmd(0xCB);
    uint8_t power_ctrl_a[] = {0x39, 0x2C, 0x00, 0x34, 0x02};
    ili9341_send_data(power_ctrl_a, sizeof(power_ctrl_a));

    // Pump Ratio Control (0xF7)
    ili9341_send_cmd(0xF7);
    uint8_t pump_ratio[] = {0x20};
    ili9341_send_data(pump_ratio, sizeof(pump_ratio));

    // Driver Timing Control B (0xEA)
    ili9341_send_cmd(0xEA);
    uint8_t driver_timing_b[] = {0x00, 0x00};
    ili9341_send_data(driver_timing_b, sizeof(driver_timing_b));

    // Power Control 1 (0xC0) - GVDD=4.75V
    ili9341_send_cmd(0xC0);
    uint8_t power_ctrl1[] = {0x26};
    ili9341_send_data(power_ctrl1, sizeof(power_ctrl1));

    // Power Control 2 (0xC1) - DDVDH=VCl*2, VGH=VCl*7, VGL=-VCl*3
    ili9341_send_cmd(0xC1);
    uint8_t power_ctrl2[] = {0x11};
    ili9341_send_data(power_ctrl2, sizeof(power_ctrl2));

    // VCOM Control 1 (0xC5) - VCOMH=4.025V, VCOML=-0.950V
    ili9341_send_cmd(0xC5);
    uint8_t vcom_ctrl1[] = {0x35, 0x3E};
    ili9341_send_data(vcom_ctrl1, sizeof(vcom_ctrl1));

    // VCOM Control 2 (0xC7) - VCOMH=VMH-2, VCOML=VML-2
    ili9341_send_cmd(0xC7);
    uint8_t vcom_ctrl2[] = {0xBE};
    ili9341_send_data(vcom_ctrl2, sizeof(vcom_ctrl2));

    // Memory Access Control (0x36) - MX=1, MY=0, MV=0, ML=0, BGR=1, MH=0
    // 值 0x28 = 0010 1000 (MX=1, BGR=1)
    // 如果屏幕方向不对，可尝试 0xE8 (MV=1, MX=1, MY=1, BGR=1) 横屏
    // 或 0x48 (MV=1, BGR=1) 竖屏
    ili9341_send_cmd(CMD_MADCTL);
    uint8_t madctl = 0x20;  // MX=1, BGR=0（不交换红蓝通道）
    ili9341_send_data(&madctl, 1);

    // Pixel Format (0x3A) - 16-bit RGB565
    ili9341_send_cmd(CMD_PIXFMT);
    uint8_t pixel_format = 0x55;
    ili9341_send_data(&pixel_format, 1);

    // Frame Rate Control (0xB1) - 70Hz
    ili9341_send_cmd(0xB1);
    uint8_t frame_ctrl[] = {0x00, 0x1B};
    ili9341_send_data(frame_ctrl, sizeof(frame_ctrl));

    // Enable 3G (0xF2) - disabled
    ili9341_send_cmd(0xF2);
    uint8_t enable_3g[] = {0x08};
    ili9341_send_data(enable_3g, sizeof(enable_3g));

    // Gamma Set (0x26) - curve 1
    ili9341_send_cmd(0x26);
    uint8_t gamma_curve[] = {0x01};
    ili9341_send_data(gamma_curve, sizeof(gamma_curve));

    // Positive Gamma Correction (0xE0)
    ili9341_send_cmd(0xE0);
    uint8_t gamma_pos[] = {0x1F, 0x1A, 0x18, 0x0A, 0x0F, 0x06, 0x45, 0x87, 0x32, 0x0A, 0x07, 0x02, 0x07, 0x05, 0x00};
    ili9341_send_data(gamma_pos, sizeof(gamma_pos));

    // Negative Gamma Correction (0xE1)
    ili9341_send_cmd(0xE1);
    uint8_t gamma_neg[] = {0x00, 0x25, 0x27, 0x05, 0x10, 0x09, 0x3A, 0x78, 0x4D, 0x05, 0x18, 0x0D, 0x38, 0x3A, 0x1F};
    ili9341_send_data(gamma_neg, sizeof(gamma_neg));

    // Column Address Set (0x2A) - SC=0, EC=0xEF
    ili9341_send_cmd(0x2A);
    uint8_t col_addr[] = {0x00, 0x00, 0x00, 0xEF};
    ili9341_send_data(col_addr, sizeof(col_addr));

    // Page Address Set (0x2B) - SP=0, EP=0x013F
    ili9341_send_cmd(0x2B);
    uint8_t page_addr[] = {0x00, 0x00, 0x01, 0x3F};
    ili9341_send_data(page_addr, sizeof(page_addr));

    // Entry Mode Set (0xB7) - Low vol detect disabled, normal display
    ili9341_send_cmd(0xB7);
    uint8_t entry_mode[] = {0x07};
    ili9341_send_data(entry_mode, sizeof(entry_mode));

    // Display Function Control (0xB6)
    ili9341_send_cmd(0xB6);
    uint8_t display_func[] = {0x0A, 0x82, 0x27, 0x00};
    ili9341_send_data(display_func, sizeof(display_func));

    // Sleep Out (0x11)
    ili9341_send_cmd(CMD_SLEEP_OUT);
    vTaskDelay(pdMS_TO_TICKS(120));

    // Display On (0x29)
    ili9341_send_cmd(CMD_DISPLAY_ON);
    vTaskDelay(pdMS_TO_TICKS(120));
}

static void init_double_buffer(void) {
    s_frame_buffer1 = heap_caps_malloc(BUFFER_SIZE, MALLOC_CAP_DMA);
    s_frame_buffer2 = heap_caps_malloc(BUFFER_SIZE, MALLOC_CAP_DMA);
    assert(s_frame_buffer1 != NULL && s_frame_buffer2 != NULL);
    s_active_buffer = s_frame_buffer1;
}

// ---------- 公共 API ----------
esp_err_t ili9341_init(void) {
    ili9341_init_hardware();
    init_double_buffer();
    ili9341_init_screen();
    return ESP_OK;
}

uint32_t ili9341_read_id(void) {
    uint8_t cmd = CMD_READ_ID;

    // 发送命令
    gpio_set_level(PIN_DC, 0);
    spi_transaction_t t_cmd = {
        .length = 8,
        .tx_buffer = &cmd,
    };
    spi_device_transmit(s_spi, &t_cmd);

    // 读取 3 字节 ID - 使用 rx_buffer 方式
    uint8_t rx_data[4] = {0};
    gpio_set_level(PIN_DC, 1);
    spi_transaction_t t_data = {
        .length = 24,
        .rx_buffer = rx_data,
    };
    spi_device_transmit(s_spi, &t_data);

    return (rx_data[0] << 16) | (rx_data[1] << 8) | rx_data[2];
}

void ili9341_display_hello_world(void) {
    // 清屏为黑色（全部填0）
    uint16_t black = 0x0000;
    uint8_t *buffer = s_active_buffer;
    for (int i = 0; i < BUFFER_SIZE / 2; i++) {
        buffer[i * 2] = (black >> 8) & 0xFF;
        buffer[i * 2 + 1] = black & 0xFF;
    }

    // 分块刷新
    for (int y = 0; y < DISPLAY_HEIGHT; y += BUFFER_ROWS) {
        int rows = (y + BUFFER_ROWS > DISPLAY_HEIGHT) ? (DISPLAY_HEIGHT - y) : BUFFER_ROWS;
        int pixels = rows * DISPLAY_WIDTH;
        ili9341_set_window(0, y, DISPLAY_WIDTH - 1, y + rows - 1);
        ili9341_flush_buffer(buffer, pixels * 2);
    }

    // 提示（实际显示文字需要字体引擎，这里仅示意）
    ESP_LOGI(TAG, "Hello World displayed on screen (black background)");
}

void ili9341_driver_test(void) {
    ESP_LOGI(TAG, "ILI9341 Driver Test Starting...");
    ili9341_init();



    ili9341_display_hello_world();
    ESP_LOGI(TAG, "ILI9341 Driver Test Finished.");
}

void ili9341_fill_screen(uint16_t color) {

    uint8_t hi = (color >> 8) & 0xFF;
    uint8_t lo = color & 0xFF;
    uint8_t *buffer = (uint8_t *)s_active_buffer;
    
    for (int i = 0; i < BUFFER_SIZE; i += 2) {
        buffer[i] = hi;      // 高字节在前
        buffer[i + 1] = lo;  // 低字节在后
    }

    // 分块刷新整个屏幕
    for (int y = 0; y < DISPLAY_HEIGHT; y += BUFFER_ROWS) {
        int rows = (y + BUFFER_ROWS > DISPLAY_HEIGHT) ? (DISPLAY_HEIGHT - y) : BUFFER_ROWS;
        int pixels = rows * DISPLAY_WIDTH;
        ili9341_set_window(0, y, DISPLAY_WIDTH - 1, y + rows - 1);
        ili9341_flush_buffer(s_active_buffer, pixels * 2);
}
}

#ifndef ILI9341_DRIVER_H
#define ILI9341_DRIVER_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif



// 常用 RGB565 颜色宏定义
#define ILI9341_BLACK   0x0000
#define ILI9341_RED     0xF800
#define ILI9341_GREEN   0x07E0
#define ILI9341_BLUE    0x001F
#define ILI9341_WHITE   0xFFFF
#define ILI9341_YELLOW  0xFFE0
#define ILI9341_CYAN    0x07FF //青色
#define ILI9341_PURPLE  0xF81F
#define ILI9341_ORANGE  0xFD20
#define ILI9341_GRAY    0x8410
#define ILI9341_BROWN   0xA145

/**
 * @brief 初始化 ILI9341 屏幕（包括 GPIO、SPI、DMA 双缓冲、屏幕初始化序列）
 * @return ESP_OK 成功，其他为失败
 */
esp_err_t ili9341_init(void);

/**
 * @brief 读取屏幕 ID（需要先初始化）
 * @return 24-bit ID，通常为 0x9341
 */
uint32_t ili9341_read_id(void);

/**
 * @brief 一次性执行初始化并读取 ID（推荐使用）
 * @param out_id 用于保存 ID 的指针，若为 NULL 则只初始化不读取
 * @return ESP_OK 成功，其他为失败
 */
esp_err_t ili9341_init_and_read_id(uint32_t *out_id);

/**
 * @brief 在屏幕上显示 "Hello World"（黑色背景，使用 DMA 双缓冲分块刷新）
 * @note 必须先调用 ili9341_init() 或 ili9341_init_and_read_id()
 */
void ili9341_display_hello_world(void);

/**
 * @brief 完整测试例程：初始化、读 ID、显示 Hello World
 * @note 内部会调用 ili9341_init_and_read_id，不会重复初始化
 */
void ili9341_driver_test(void);

/**
 * @brief 用指定颜色填充整个屏幕
 * @param color RGB565 颜色值（如 0xF800=红, 0x07E0=绿, 0x001F=蓝, 0x0000=黑, 0xFFFF=白）
 */
void ili9341_fill_screen(uint16_t color);


#ifdef __cplusplus
}
#endif

#endif /* ILI9341_DRIVER_H */
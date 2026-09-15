/**
 * @file lcd.h
 * @brief 2.8 寸 ILI9341 TFT 屏幕模块（基于官方组件 espressif/esp_lcd_ili9341 ^2.1.0）
 *
 * 职责：
 *   - 唯一负责 SPI 总线（SPI2_HOST）初始化：本板的 LSM6DS3 与屏幕共用同一条
 *     SPI 总线（SCLK=12 / MOSI=11 / MISO=8），因此总线必须由本模块先初始化，
 *     LSM6DS3 只做 spi_bus_add_device。
 *   - 创建 panel IO + ILI9341 panel 驱动，并完成 reset/init/方向/点亮。
 *   - 对外只暴露句柄，供 LVGL port（lvgl_port_add_disp）等模块复用。
 *
 * 接线（见工程根目录 Readme.md）：
 *   CS=10  DC=14  RST=13  SDA(MOSI)=11  SCK=12  VCC=3.3V  GND=GND
 */
#ifndef LCD_H
#define LCD_H

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 引脚定义 ── */
#define LCD_HOST SPI2_HOST /*!< 与 LSM6DS3 共用的 SPI 主机 */
#define LCD_PIN_SCLK GPIO_NUM_12
#define LCD_PIN_MOSI GPIO_NUM_11
#define LCD_PIN_MISO GPIO_NUM_8 /*!< 屏幕不用 MISO，保留给 LSM6DS3 的 SAO/SDO */
#define LCD_PIN_CS GPIO_NUM_10
#define LCD_PIN_DC GPIO_NUM_14
#define LCD_PIN_RST GPIO_NUM_13
#define LCD_PIN_BL (-1) /*!< 本板背光直接接 3V3（无控制脚）；如需控制改成实际 GPIO */

/* ── 屏幕参数 ── */
#define LCD_H_RES 240
#define LCD_V_RES 320
#define LCD_PIXEL_CLK_HZ (40 * 1000 * 1000) /*!< SPI 像素时钟 */
/*!< 分块刷新行数：同时决定 SPI max_transfer_sz 与 LVGL 绘制缓冲大小，两者必须一致 */
#define LCD_DRAW_BUFF_LINES 40

/* ── 显示方向 / 颜色顺序（画面镜像或红蓝互换时只改这里） ── */
#define LCD_COLOR_ORDER LCD_RGB_ELEMENT_ORDER_RGB /*!< 红蓝互换则改成 LCD_RGB_ELEMENT_ORDER_BGR */
/*!< 显示方向：真实面板是 240(列) x 320(行)，MV=0（即 swap_xy=0）时逻辑坐标就是 240x320，本工程当前用竖屏。
     “往右转 90 度”（横屏，内容相对竖屏顺时针转 90°）必须让 MV=1，
     LCD_H_RES / LCD_V_RES 必须与 LCD_SWAP_XY 成对：竖屏 240x320 + swap=0，
     横屏 320x240 + swap=1；若两者不匹配（例如 swap=0 却写 320x240），x 方向会超出面板并回绕出花屏。
     微调：画面上下颠倒 -> 翻转 LCD_MIRROR_X；文字/画面左右镜像 -> 翻转 LCD_MIRROR_Y
     （MV=1 时 MX/MY 作用的物理轴互换，两个宏互换组合试一次即可找到正确方向）。
     注意：esp_lvgl_port 在 LVGL 旋转为 0 时会把这三个宏原样透传到面板 MADCTL（不做软件旋转），
     且 main.c 的 lvgl_port_add_disp().rotation 读取同一组宏，所以方向只需在这里改一次。 */
#define LCD_SWAP_XY false
#define LCD_MIRROR_X true
#define LCD_MIRROR_Y false

/*!< 1 = 启用组件自带的厂商初始化序列（esp_lcd_ili9341_init_cmds_1.h），默认序列色彩偏差时再打开 */
#define LCD_USE_VENDOR_INIT_CMDS 0

/**
 * @brief 初始化 SPI 总线、panel IO 与 ILI9341 面板，并点亮屏幕
 * @note  必须在任何屏幕绘制（lcd_test_* / LVGL）之前调用；重复调用返回 ESP_ERR_INVALID_STATE
 * @return ESP_OK 成功，其他为失败
 */
esp_err_t lcd_init(void);

/**
 * @brief 获取 ILI9341 面板句柄（未初始化时返回 NULL）
 */
esp_lcd_panel_handle_t lcd_get_panel(void);

/**
 * @brief 获取 panel IO 句柄（未初始化时返回 NULL，LVGL port 需要它）
 */
esp_lcd_panel_io_handle_t lcd_get_io(void);

/**
 * @brief 控制背光（本板 LCD_PIN_BL 为 -1，即硬件常亮，此函数为空实现）
 */
esp_err_t lcd_set_backlight(bool on);

#ifdef __cplusplus
}
#endif

#endif /* LCD_H */

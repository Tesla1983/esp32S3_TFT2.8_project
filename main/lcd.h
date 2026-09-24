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
/*!< SPI 像素时钟。
 *
 *  【性能优化 2026-09-24】40 MHz → 80 MHz。
 *  背景：③ 页姿态表盘动态刷新卡顿，分析（docs/dial-perf-analysis.md）确认
 *        瓶颈在 SPI 带宽而非 CPU —— 画布 96,800 B / 5.0 MB/s(40MHz) = 19.36 ms，
 *        占 LVGL 刷新周期(33ms) 的 59%，姿态 20Hz 时逼近掉帧阈值。
 *
 *  官方依据（均为规格内能力，非超频）：
 *    · ESP32-S3 数据手册 §4.2.1.5：SPI2 master 支持 1/2/4/8-line half-duplex
 *      **up to 80 MHz**
 *    · ESP-IDF FAQ：使用 **IO_MUX 原生引脚**时最高 80 MHz；
 *      走 GPIO Matrix 则只有 40 MHz
 *    · 本板 SCLK=GPIO12(FSPICLK) / MOSI=GPIO11(FSPID) 恰为 SPI2 IO_MUX 原生组
 *      ⇒ ESP32 侧完全合规
 *
 *  ⚠️ 不确定性在 **ILI9341 模组侧**：官方 esp-bsp 注释即写明
 *     "On some displays shipped with Kaluga kit, 80MHz can be achieved"
 *     —— 部分屏可以、部分不行。失败模式为**花屏/行列错位**（时序采样失败），
 *     不是崩溃，可立即回退。
 *
 *  回退路径：80 不稳 ⇒ 60 MHz（仍 1.5× 收益）⇒ 再不稳 ⇒ 回 40 MHz。
 *  验证方式：烧录后目视整屏内容是否正确 + 冷启动无异常。
 */
#define LCD_PIXEL_CLK_HZ (80 * 1000 * 1000) /*!< SPI 像素时钟（原 40 MHz） */
/*!< 分块刷新行数：同时决定 SPI max_transfer_sz 与 LVGL 绘制缓冲大小，两者必须一致 */
#define LCD_DRAW_BUFF_LINES 40

/* ── 显示方向 / 颜色顺序（画面镜像或红蓝互换时只改这里） ── */
#define LCD_COLOR_ORDER LCD_RGB_ELEMENT_ORDER_RGB /*!< 红蓝互换则改成 LCD_RGB_ELEMENT_ORDER_BGR */
/* 三个true正常 */
#define LCD_SWAP_XY true
#define LCD_MIRROR_X true
#define LCD_MIRROR_Y true

/*!< 1 = 启用组件自带的厂商初始化序列（esp_lcd_ili9341_init_cmds_1.h），默认序列色彩偏差时再打开 */
#define LCD_USE_VENDOR_INIT_CMDS 0

/*!< 1 = 【P0-2 演练】强制 lcd_init() 在「面板通信」这一步失败，用于复现
 *   **排线接触不良**并验证 main.c 的【无屏降级模式】。默认 0。
 *   （与 APP_PANIC_DRILL / APP_TWDT_STARVE_DRILL 同一风格：把"物理故障场景"
 *     变成可复现、可重复、不用动机器的开关。）
 *
 *   🔴 注入点必须落在 **SPI 总线已建立之后**；**不可改为"整个 lcd_init
 *      不调用"**。依据：本模块是 SPI2 总线的**唯一初始化者**（见文件头），而
 *      `lsm6ds3_init()` 只做 `spi_bus_add_device()` ⇒ 跳过 lcd_init 会让
 *      LSM6DS3 一起失败（实测 `lsm6ds3_init 失败: ESP_ERR_INVALID_STATE`
 *      ⇒ IMU 全链挂、IMU=0Hz、hb_sensor_attitude 恒 0）。那是排线松场景里
 *      **不会发生**的连带故障，用它做演练会得到失真的结论。
 *      真实故障的形态是：总线正常、面板不应答 ⇒ 失败点选在
 *      `esp_lcd_new_panel_ili9341` 成功之后（此时 s_io / s_panel 都已建立），
 *      顺带还能覆盖 lcd_init() 的 `err:` 资源回收路径。
 *
 *   打开后**预期**（这是判据，不是描述）：
 *     · 串口 `LCD: 【P0-2 演练】强制面板通信失败` + `E ... LCD 初始化失败
 *       (ESP_ERR_TIMEOUT) ⇒ 进入【无屏降级模式】`
 *     · 串口 `BOOT: LCD未就绪（无屏降级） ❌` / `显示屏GUI未就绪 ❌`
 *     · **只启动一次、不再复位**（= 本次修复要证伪的旧行为）
 *     · LSM6DS3 / AHT20 / BMP280 / WiFi / 心跳 / ringlog **全部照常**
 *       （IMU 仍 20Hz、hb_sensor_attitude 正常累加）—— 证明降级只影响显示
 *     · WS2812 收尾走"初始化失败红灯"（boot_flow_fail_count() > 0）
 */
#define APP_LCD_FAIL_DRILL 0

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

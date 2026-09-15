/**
 * @file lcd_test.h
 * @brief ILI9341 屏幕自检（复刻官方组件 espressif/esp_lcd_ili9341 ^2.1.0 的
 *        test_apps/main/test_esp_lcd_ili9341.c 测试流程）
 *
 * 与官方 test_apps 的对应关系：
 *   - 16 段彩条（SPI_SWAP_DATA_TX(BIT(bar), 16) 配色）   → lcd_test_color_bars()
 *   - on_color_trans_done 回调 + 信号量等待 DMA 完成      → 本模块内部实现
 *   - 按块分配 MALLOC_CAP_DMA 缓冲并释放                  → 本模块内部实现
 * 差别：官方 test_apps 自己初始化 SPI 总线并新建 panel；本模块复用 lcd.c 已创建的
 *       总线 / panel IO / panel 句柄，避免与主程序抢同一条 SPI2 总线。
 */
#ifndef LCD_TEST_H
#define LCD_TEST_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 官方 test_apps 同款彩条测试：16 条彩带（方向随 lcd.h 的 LCD_SWAP_XY：竖屏=自上而下，横屏=从左到右），每段覆盖 RGB565 的一个数据位
 * @note  必须已调用 lcd_init()，且必须早于 lvgl_port_add_disp()（之后 LVGL 会接管 on_color_trans_done 回调，本测试将等不到信号而超时）；测试结束后屏幕停留在彩条画面
 * @return ESP_OK 全部 16 段传输完成，其他为失败（超时/内存不足等）
 */
esp_err_t lcd_test_color_bars(void);

/**
 * @brief 全屏纯色测试：依次显示 红/绿/蓝/白 各约 600ms
 * @note  用于肉眼确认 LCD_COLOR_ORDER（红蓝互换）与整屏填充是否正确；同样必须早于 lvgl_port_add_disp()
 * @return ESP_OK 成功，其他为失败
 */
esp_err_t lcd_test_solid_colors(void);

#ifdef __cplusplus
}
#endif

#endif /* LCD_TEST_H */

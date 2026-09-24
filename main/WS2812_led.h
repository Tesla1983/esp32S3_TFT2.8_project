#ifndef WS2812_LED_H
#define WS2812_LED_H

/**
 * @file WS2812_led.h
 * @brief WS2812(B) 单总线 RGB 灯驱动封装（RMT 后端）
 *
 * ── 硬件 ──────────────────────────────────────────────────────────────
 *   数据引脚：GPIO48（板载 WS2812，见 Readme.md）
 *   灯珠数量：LED_STRIP_LENGTH（当前 1）
 *   数据协议：WS2812(B) 单线归零码，时序由 RMT 硬件产生
 *
 * ── 颜色约定 ──────────────────────────────────────────────────────────
 *   🔴 三通道数值范围均为 0~255（uint8_t），0 = 该通道全灭。
 *   🔴 芯片内部颜色顺序为 GRB（见 .c 的 color_component_format），
 *      但**本封装对外一律使用 RGB 参数顺序**，GRB 转换由驱动完成，
 *      调用方无需关心。
 *   🔴 本封装**不做 Gamma 校正**：亮度按线性比例缩放（value * brightness / 255）。
 *      低亮度下 WS2812 实际观感会偏暗/偏色（人眼感知近似 Gamma 2.2）。
 *      若需精确的视觉线性调光，需调用方自行对入参做 sRGB→线性 转换。
 *
 * ── 线程安全 ──────────────────────────────────────────────────────────
 *   ⚠️ **非线程安全**。所有 setter 内部执行 "写像素 + led_strip_refresh()" 两步，
 *      多任务并发调用可能出现颜色撕裂（先写的像素被后一次刷新带出）。
 *      当前工程仅在 main.c 的初始化状态灯流程（单任务、顺序调用）中使用。
 *      若将来要在多任务中共享，请在调用侧加互斥锁。
 *
 * ── 失败语义 ──────────────────────────────────────────────────────────
 *   全部接口返回 esp_err_t，**初始化失败不 abort、不阻塞主流程**：
 *   - ws2812_init() 失败返回 ESP_FAIL（而不是"假成功"）；
 *   - 未初始化就调用 setter/clear 返回 ESP_ERR_INVALID_STATE 并打一行 E 级日志；
 *   - 调用方可用 ws2812_is_ready() 一次性判断灯是否可用，不可用则整体跳过灯效。
 */

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "led_strip.h"

/** 灯珠数量（当前板载 1 颗；改多灯需同时确认 LED_GPIO 与供电） */
#define LED_STRIP_LENGTH 1

/* ── 常用颜色（拆参数写法：可整体作为 r,g,b 三个实参使用）───────────────
 * 用法：ws2812_set_color(LED_COLOR_RED);          // 展开为 (255,0,0)
 *       ws2812_set_color_brightness(LED_COLOR_GREEN, 40);
 * ⚠️ 它们**不是**结构体或整数，不能赋值给变量、不能当单个实参传递。 */
#define LED_COLOR_RED 255, 0, 0
#define LED_COLOR_GREEN 0, 255, 0
#define LED_COLOR_BLUE 0, 0, 255
#define LED_COLOR_YELLOW 255, 255, 0
#define LED_COLOR_OFF 0, 0, 0

/**
 * @brief 创建灯带对象（底层，通常无需直接调用）
 *
 * 用 ws2812_init() 代替。保留为公开接口仅为调试/自定义配置场景。
 *
 * @return 成功返回 led_strip handle；失败返回 NULL（**不 abort**，已打 E 级日志）
 * @note 失败仅打印日志并返 NULL（若用 ESP_ERROR_CHECK 会 abort ⇒ 可选指示灯
 *       坏了会拖垮整机启动，代价不对等）。
 */
led_strip_handle_t configure_led(void);

/**
 * @brief 初始化灯带（幂等：已初始化则直接返回上次结果）
 *
 * @return ESP_OK 灯可用；ESP_FAIL 灯不可用（调用方应降级跳过灯效）
 */
esp_err_t ws2812_init(void);

/**
 * @brief 查询灯带是否就绪（可用于调用前一次性判断）
 *
 * @return true 已成功初始化；false 不可用
 */
bool ws2812_is_ready(void);

/**
 * @brief 点亮第 idx 颗灯珠为指定颜色
 *
 * @param idx  灯珠下标，范围 [0, LED_STRIP_LENGTH)；越界返回 ESP_ERR_INVALID_ARG
 * @param r    红色分量 0~255
 * @param g    绿色分量 0~255
 * @param b    蓝色分量 0~255
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 未初始化；ESP_ERR_INVALID_ARG 下标越界
 * @note 立即刷新（阻塞至 RMT 发完，1 颗灯约 30µs）
 */
esp_err_t ws2812_set_pixel(uint32_t idx, uint8_t r, uint8_t g, uint8_t b);

/**
 * @brief 点亮第 idx 颗灯珠，并按亮度线性缩放颜色
 *
 * @param idx         灯珠下标，范围 [0, LED_STRIP_LENGTH)
 * @param brightness  亮度 0~255（0 = 全灭，255 = 原始颜色）
 * @return 同 ws2812_set_pixel()
 * @note 计算为 r*brightness/255（整数截断，向下取整）。
 *       这是**线性**缩放，非人眼感知均匀；详见文件头 Gamma 说明。
 */
esp_err_t ws2812_set_pixel_brightness(uint32_t idx, uint8_t r, uint8_t g,
                                      uint8_t b, uint8_t brightness);

/**
 * @brief 点亮第 0 颗灯珠（单灯常用快捷接口）
 *
 * @param r,g,b 0~255
 * @return ESP_OK / ESP_ERR_INVALID_STATE
 */
esp_err_t ws2812_set_color(uint8_t r, uint8_t g, uint8_t b);

/**
 * @brief 设第 0 颗灯珠为灰度值（三通道同值）
 *
 * ⚠️ 语义是「**三通道设为同一灰度值**」= 写 (v,v,v)，
 *     **不是**「按当前颜色缩放亮度」。要缩放请用 ws2812_set_color_brightness()。
 *
 * @param brightness 0~255（0 = 灭，255 = 纯白）
 * @return ESP_OK / ESP_ERR_INVALID_STATE
 */
esp_err_t ws2812_set_brightness(uint8_t brightness);

/**
 * @brief 设第 0 颗灯珠颜色 + 亮度缩放（最常用的组合接口）
 *
 * @param r,g,b      0~255
 * @param brightness 0~255（线性缩放，见 ws2812_set_pixel_brightness 的 note）
 * @return ESP_OK / ESP_ERR_INVALID_STATE
 */
esp_err_t ws2812_set_color_brightness(uint8_t r, uint8_t g, uint8_t b,
                                      uint8_t brightness);

/**
 * @brief 熄灭全部灯珠
 *
 * @return ESP_OK / ESP_ERR_INVALID_STATE
 */
esp_err_t ws2812_clear(void);

#endif /* WS2812_LED_H */

#ifndef SENSOR_DRIVERS_H
#define SENSOR_DRIVERS_H

/**
 * @file sensor_drivers.h
 * @brief AHT20 温湿度 / BMP280 气压计的**设备层**封装（i2cdev + esp-idf-lib）
 *
 * 从 main.c 抽出（2026-09-24），目的：把"外设怎么读写"与"业务怎么用"
 * 分开，main.c 只保留编排逻辑。**行为与抽出前逐字节等价**。
 *
 * ── 分层 ──────────────────────────────────────────────────────────────
 *   本模块只管：I2C 设备句柄的生命周期 + 寄存器级读写 + 非阻塞两段式测量。
 *   不管：I2C 总线本身的创建（由 lcd_init() 那条路径建好，见 main.c）、
 *         业务侧的日志措辞、引导页文案、GUI 刷新。
 *
 * ── 非阻塞两段式测量 ──────────────────────────────────────────────────
 *   AHT20 与 BMP280 都做成 "start（只发触发）+ poll（每拍只探一次）" 两段式，
 *   任何一拍都不阻塞主循环。用法：
 *     if (sensor_env_start_bmp280() == ESP_OK) { ... }   // 到点了才调
 *     // 每拍：
 *     esp_err_t r = sensor_env_poll_bmp280(&t, &p);
 *     //   ESP_OK               -> 拿到新值
 *     //   ESP_ERR_NOT_FINISHED -> 还没转完，本拍静默跳过（**不是错误**）
 *     //   其他                 -> 真失败
 *
 * ── 线程安全 ──────────────────────────────────────────────────────────
 *   ⚠️ 非线程安全。全部状态是模块内静态变量，仅限 sensor_display_task
 *      单任务访问（与抽出前一致）。
 *
 * ── 失败语义 ──────────────────────────────────────────────────────────
 *   初始化失败**不 abort**，返回 esp_err_t 并由 *_present 标志对外反映；
 *   调用方按"外设降级、不阻塞主流程"处理（与本工程一贯做法一致）。
 */

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 初始化 ──────────────────────────────────────────────────────────── */

/**
 * @brief 初始化 BMP280（I2C 描述符 + 参数 + 芯片 ID 校验）
 *
 * ⚠️ 必须在 AHT20 之前调用：本函数内部会建 I2C 设备描述符，
 *    且 main.c 的既有顺序是"BMP280 先建总线，AHT20 复用"。
 *
 * @return
 *   - ESP_OK：BMP280/BME280 初始化完成（芯片在不在看 *_present）
 *   - ESP_ERR_INVALID_STATE：**I2C 总线级失败**（init_desc 挂）⇒ 调用方应
 *     停止后续外设初始化（原 main.c 在此处 `return`）
 *   - 其他：**设备级失败**（芯片没应答/ID 不符）⇒ 调用方应继续跑，
 *     只跳过气压功能（原 main.c 在此处 `goto after_bmp280`）
 */
esp_err_t sensor_env_init_bmp280(void);

/**
 * @brief 初始化 AHT20（软复位 0xBA + 状态字确认 + 阻塞式首采一次）
 *
 * @param[out] out_temperature 首采温度（℃）；可为 NULL
 * @param[out] out_humidity    首采湿度（%）；可为 NULL
 * @return ESP_OK = 就绪且首采成功；ESP_ERR_TIMEOUT = 芯片未就绪；
 *         其他 = I2C 失败。**任何失败都不影响主循环后续每 5s 重试。**
 * @note 内部阻塞上限约 200ms（仅开机时一次），用于让主界面第一帧就有数。
 * @note 复用 BMP280 建好的 I2C 总线，故 sensor_env_init_bmp280() 必须先调。
 */
esp_err_t sensor_env_init_aht20(float *out_temperature, float *out_humidity);

/* ── 就绪查询 ────────────────────────────────────────────────────────── */

/** @return true = BMP280 在初始化时答话且 chip_id 正确 */
bool sensor_env_bmp280_present(void);

/** @return true = AHT20 在开机那一刻答话了（不代表每次读都成功） */
bool sensor_env_aht20_present(void);

/**
 * @brief 查询 AHT20 是否处于"已触发、等结果"状态
 * @return true = 可以调用 sensor_env_poll_aht20()；false = 当前没有在途测量
 * @note 供主循环做零开销前置判断，避免每拍都进 poll 函数。
 */
bool sensor_env_aht20_measuring(void);

/**
 * @brief 查询 BMP280 是否处于"已触发、等结果"状态
 * @return true = 可以调用 sensor_env_poll_bmp280()；false = 当前没有在途测量
 */
bool sensor_env_bmp280_measuring(void);

/* ── 非阻塞两段式测量：BMP280 ────────────────────────────────────────── */

/**
 * @brief 触发 BMP280 一次 forced 转换（不等待结果）
 * @return ESP_OK 已发出触发；其他 = I2C 失败（本次不进入测量态）
 */
esp_err_t sensor_env_start_bmp280(void);

/**
 * @brief 轮询 BMP280 转换结果（非阻塞）
 * @param[out] temperature 温度（℃）
 * @param[out] pressure_pa 气压（Pa）
 * @return ESP_OK / ESP_ERR_NOT_FINISHED（本拍跳过，非错误）/ ESP_ERR_TIMEOUT / 其他
 */
esp_err_t sensor_env_poll_bmp280(float *temperature, float *pressure_pa);

/* ── 非阻塞两段式测量：AHT20 ─────────────────────────────────────────── */

/**
 * @brief 发送 AHT20 触发测量命令（不等待结果）
 * @return ESP_OK 已发出触发；其他 = I2C 失败
 */
esp_err_t sensor_env_start_aht20(void);

/**
 * @brief 轮询 AHT20 测量结果（非阻塞）
 * @param[out] temperature 温度（℃）
 * @param[out] humidity    湿度（%）
 * @return ESP_OK / ESP_ERR_NOT_FINISHED（本拍跳过，非错误）/ ESP_ERR_TIMEOUT / 其他
 */
esp_err_t sensor_env_poll_aht20(float *temperature, float *humidity);

#ifdef __cplusplus
}
#endif

#endif /* SENSOR_DRIVERS_H */

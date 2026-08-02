#ifndef I2C_SCAN_H
#define I2C_SCAN_H

#include <stdint.h>
#include "i2c_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

#define I2C_SCAN_MAX_ADDRS 8

/**
 * @brief 扫描 I2C 总线，列出所有有响应的设备地址，并打印日志
 * @param bus        I2C 总线句柄（来自 i2c_bus_create）
 * @param out_addrs  输出缓冲区，保存找到的设备地址
 * @param max_addrs  out_addrs 容量
 * @return 找到的设备数量
 */
uint8_t i2c_scan_bus(i2c_bus_handle_t bus, uint8_t *out_addrs, uint8_t max_addrs);

/**
 * @brief 从扫描结果中查找 AHT20 设备地址（0x38 或 0x39）
 * @param addrs 扫描结果数组
 * @param count addrs 有效元素个数
 * @return AHT20 地址；未找到返回 0x00
 */
uint8_t i2c_scan_find_aht20(const uint8_t *addrs, uint8_t count);

#ifdef __cplusplus
}
#endif

#endif /* I2C_SCAN_H */
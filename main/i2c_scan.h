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



#ifdef __cplusplus
}
#endif

#endif 
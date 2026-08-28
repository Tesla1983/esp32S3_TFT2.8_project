#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "driver/spi_master.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LSM6DS3_WHO_AM_I_VALUE 0x69u

typedef struct lsm6ds3_dev_t lsm6ds3_t;

typedef struct {
    int16_t x;
    int16_t y;
    int16_t z;
} lsm6ds3_raw_xyz_t;

typedef struct {
    float x_g;
    float y_g;
    float z_g;
} lsm6ds3_accel_t;

typedef struct {
    float x_dps;
    float y_dps;
    float z_dps;
} lsm6ds3_gyro_t;

/**
 * @brief 将 LSM6DS3 添加到一个已经初始化的 SPI Bus。
 *
 * 可以与 ILI9341 共用同一个 SPI Bus。
 *
 * 默认：
 *   SPI Mode 3
 *   10 MHz
 *   MSB first
 *   8-bit
 */
esp_err_t lsm6ds3_init(
    spi_host_device_t host_id,
    int cs_gpio,
    lsm6ds3_t **out_dev
);

/** 释放 LSM6DS3 SPI Device */
esp_err_t lsm6ds3_deinit(lsm6ds3_t *dev);

/** 读取 WHO_AM_I，正常应为 0x69 */
esp_err_t lsm6ds3_read_who_am_i(
    lsm6ds3_t *dev,
    uint8_t *id
);

/** 复位并初始化传感器 */
esp_err_t lsm6ds3_configure(lsm6ds3_t *dev);

/** 读取原始加速度 */
esp_err_t lsm6ds3_read_accel_raw(
    lsm6ds3_t *dev,
    lsm6ds3_raw_xyz_t *raw
);

/** 读取原始陀螺仪 */
esp_err_t lsm6ds3_read_gyro_raw(
    lsm6ds3_t *dev,
    lsm6ds3_raw_xyz_t *raw
);

/** 读取加速度，单位 g */
esp_err_t lsm6ds3_read_accel(
    lsm6ds3_t *dev,
    lsm6ds3_accel_t *accel
);

/** 读取陀螺仪，单位 °/s */
esp_err_t lsm6ds3_read_gyro(
    lsm6ds3_t *dev,
    lsm6ds3_gyro_t *gyro
);

/** 读取温度，单位 °C */
esp_err_t lsm6ds3_read_temperature(
    lsm6ds3_t *dev,
    float *temperature_c
);

#ifdef __cplusplus
}
#endif
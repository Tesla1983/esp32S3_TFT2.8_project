#ifndef LSM6DS3_INTERNAL_H
#define LSM6DS3_INTERNAL_H

#include "lsm6ds3.h"

struct lsm6ds3_dev_t {
  spi_device_handle_t spi;
  bool custom;
  float accel_mg_per_lsb;
  float gyro_mdps_per_lsb;

  /* 陀螺仪零偏校准结果（lsm6ds3_calibrate_gyro / lsm6ds3_gyro_bias_set）：
     单位 dps。gyro_calibrated=false 时三个分量恒为 0，即不扣零偏。 */
  float gyro_bias_dps[3];
  uint16_t gyro_bias_samples; /* 校准用到的有效样本数（手动 set 时按入参） */
  bool gyro_calibrated;
};

esp_err_t lsm6ds3_write_reg(lsm6ds3_t *dev, uint8_t reg, uint8_t value);
esp_err_t lsm6ds3_read_regs(lsm6ds3_t *dev, uint8_t reg, uint8_t *data,
                            size_t len);

#endif
#ifndef LSM6DS3_INTERNAL_H
#define LSM6DS3_INTERNAL_H

#include "lsm6ds3.h"

struct lsm6ds3_dev_t {
  spi_device_handle_t spi;
  bool custom;
  float accel_mg_per_lsb;
  float gyro_mdps_per_lsb;
};

esp_err_t lsm6ds3_write_reg(lsm6ds3_t *dev, uint8_t reg, uint8_t value);
esp_err_t lsm6ds3_read_regs(lsm6ds3_t *dev, uint8_t reg, uint8_t *data,
                            size_t len);

#endif
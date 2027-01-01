#include "lsm6ds3_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "lsm6ds3_reg.h"

esp_err_t lsm6ds3_write_reg(lsm6ds3_t *dev, uint8_t reg, uint8_t value) {
  if (dev == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t tx[2] = {reg & 0x7Fu, value};

  spi_transaction_t t = {
      .flags = 0,
      .length = 16,
      .tx_buffer = tx,
      .rx_buffer = NULL,
  };

  return spi_device_transmit(dev->spi, &t);
}

esp_err_t lsm6ds3_read_regs(lsm6ds3_t *dev, uint8_t reg, uint8_t *data,
                            size_t len) {
  if (dev == NULL || data == NULL || len == 0 || len > LSM6DS3_MAX_REG_READ_BYTES) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t tx[LSM6DS3_MAX_REG_READ_BYTES + 1u] = {0};
  uint8_t rx[LSM6DS3_MAX_REG_READ_BYTES + 1u] = {0};

  /*
   * bit7 = 1 表示读取
   * bit6~0 = register address
   */
  tx[0] = reg | 0x80u;

  spi_transaction_t t = {
      .flags = 0,
      .length = (len + 1u) * 8u,
      .tx_buffer = tx,
      .rx_buffer = rx,
  };

  esp_err_t ret = spi_device_transmit(dev->spi, &t);

  if (ret != ESP_OK) {
    return ret;
  }

  /*
   * rx[0] 是发送地址阶段收到的数据，
   * 真正寄存器数据从 rx[1] 开始。
   */
  memcpy(data, &rx[1], len);

  return ESP_OK;
}

static esp_err_t lsm6ds3_read_reg(lsm6ds3_t *dev, uint8_t reg, uint8_t *value) {
  return lsm6ds3_read_regs(dev, reg, value, 1);
}

static int16_t le_i16(const uint8_t *p) {
  return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

esp_err_t lsm6ds3_init(spi_host_device_t host_id, int cs_gpio,
                       lsm6ds3_t **out_dev) {
  if (out_dev == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  *out_dev = NULL;

  lsm6ds3_t *dev = calloc(1, sizeof(*dev));

  if (dev == NULL) {
    return ESP_ERR_NO_MEM;
  }

  /*
   * LSM6DS3：
   * SPI Mode 3
   * MSB first
   * 8 bit
   * 10 MHz
   */
  spi_device_interface_config_t dev_cfg = {
      .clock_speed_hz = 10 * 1000 * 1000,
      .mode = 3,
      .spics_io_num = cs_gpio,
      .queue_size = 1,
  };

  esp_err_t ret = spi_bus_add_device(host_id, &dev_cfg, &dev->spi);

  if (ret != ESP_OK) {
    free(dev);
    return ret;
  }

  *out_dev = dev;

  return ESP_OK;
}

esp_err_t lsm6ds3_deinit(lsm6ds3_t *dev) {
  if (dev == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  esp_err_t ret = spi_bus_remove_device(dev->spi);

  if (ret == ESP_OK) {
    free(dev);
  }

  return ret;
}

esp_err_t lsm6ds3_read_who_am_i(lsm6ds3_t *dev, uint8_t *id) {
  if (id == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  return lsm6ds3_read_reg(dev, LSM6DS3_REG_WHO_AM_I, id);
}

esp_err_t lsm6ds3_configure(lsm6ds3_t *dev) {
  if (dev == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t who = 0;

  esp_err_t ret = lsm6ds3_read_who_am_i(dev, &who);

  if (ret != ESP_OK) {
    return ret;
  }

  if (who != LSM6DS3_WHO_AM_I_VALUE) {
    return ESP_ERR_NOT_FOUND;
  }

  /*
   * 软件复位
   */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL3_C, LSM6DS3_CTRL3_SW_RESET);

  if (ret != ESP_OK) {
    return ret;
  }

  vTaskDelay(pdMS_TO_TICKS(10));

  /*
   * BDU = 1
   * IF_INC = 1
   */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL3_C,
                          LSM6DS3_CTRL3_BDU | LSM6DS3_CTRL3_IF_INC);

  if (ret != ESP_OK) {
    return ret;
  }

  /*
   * 加速度：
   * 104 Hz
   * ±2 g
   */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL1_XL,
                          LSM6DS3_ODR_XL_104HZ | LSM6DS3_FS_XL_2G);

  if (ret != ESP_OK) {
    return ret;
  }

  /*
   * 陀螺仪：
   * 104 Hz
   * ±245 dps
   */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL2_G,
                          LSM6DS3_ODR_G_104HZ | LSM6DS3_FS_G_245DPS);

  if (ret != ESP_OK) {
    return ret;
  }

  vTaskDelay(pdMS_TO_TICKS(20));

  return ESP_OK;
}

esp_err_t lsm6ds3_read_accel_raw(lsm6ds3_t *dev, lsm6ds3_raw_xyz_t *raw) {
  if (raw == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t buf[6];

  esp_err_t ret =
      lsm6ds3_read_regs(dev, LSM6DS3_REG_OUTX_L_XL, buf, sizeof(buf));

  if (ret != ESP_OK) {
    return ret;
  }

  raw->x = le_i16(&buf[0]);
  raw->y = le_i16(&buf[2]);
  raw->z = le_i16(&buf[4]);

  return ESP_OK;
}

esp_err_t lsm6ds3_read_gyro_raw(lsm6ds3_t *dev, lsm6ds3_raw_xyz_t *raw) {
  if (raw == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t buf[6];

  esp_err_t ret =
      lsm6ds3_read_regs(dev, LSM6DS3_REG_OUTX_L_G, buf, sizeof(buf));

  if (ret != ESP_OK) {
    return ret;
  }

  raw->x = le_i16(&buf[0]);
  raw->y = le_i16(&buf[2]);
  raw->z = le_i16(&buf[4]);

  return ESP_OK;
}

/* ---- 灵敏度（mg/LSB、mdps/LSB）唯一来源 ------------------------------
 * 未走 lsm6ds3_configure_custom() 时按 lsm6ds3_configure() 的 ±2g / ±245dps
 * 用固定常量；否则用按量程换算并存入 dev 的值。
 */
static float accel_sens_mg_per_lsb(const lsm6ds3_t *dev) {
  return (dev->custom) ? dev->accel_mg_per_lsb : 0.061f;
}

static float gyro_sens_mdps_per_lsb(const lsm6ds3_t *dev) {
  return (dev->custom) ? dev->gyro_mdps_per_lsb : 8.75f;
}

esp_err_t lsm6ds3_accel_from_raw(lsm6ds3_t *dev, const lsm6ds3_raw_xyz_t *raw,
                                 lsm6ds3_accel_t *accel) {
  if (dev == NULL || raw == NULL || accel == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  /* 灵敏度：未走 configure_custom 时按默认 ±2g 的 0.061 mg/LSB 换算；
   * 否则使用 configure_custom 时按量程存入的 accel_mg_per_lsb。 */
  const float mg_per_lsb = accel_sens_mg_per_lsb(dev);

  accel->x_g = raw->x * (mg_per_lsb / 1000.0f);
  accel->y_g = raw->y * (mg_per_lsb / 1000.0f);
  accel->z_g = raw->z * (mg_per_lsb / 1000.0f);

  return ESP_OK;
}

esp_err_t lsm6ds3_read_accel(lsm6ds3_t *dev, lsm6ds3_accel_t *accel) {
  if (accel == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  lsm6ds3_raw_xyz_t raw;

  esp_err_t ret = lsm6ds3_read_accel_raw(dev, &raw);

  if (ret != ESP_OK) {
    return ret;
  }

  return lsm6ds3_accel_from_raw(dev, &raw, accel);
}

esp_err_t lsm6ds3_gyro_from_raw(lsm6ds3_t *dev, const lsm6ds3_raw_xyz_t *raw,
                                lsm6ds3_gyro_t *gyro) {
  if (dev == NULL || raw == NULL || gyro == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  /* 灵敏度：未走 configure_custom 时按默认 ±245dps 的 8.75 mdps/LSB 换算；
   * 否则使用 configure_custom 时按量程存入的 gyro_mdps_per_lsb。 */
  const float mdps_per_lsb = gyro_sens_mdps_per_lsb(dev);

  gyro->x_dps = raw->x * (mdps_per_lsb / 1000.0f);
  gyro->y_dps = raw->y * (mdps_per_lsb / 1000.0f);
  gyro->z_dps = raw->z * (mdps_per_lsb / 1000.0f);

  return ESP_OK;
}

esp_err_t lsm6ds3_read_gyro(lsm6ds3_t *dev, lsm6ds3_gyro_t *gyro) {
  if (gyro == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  lsm6ds3_raw_xyz_t raw;

  esp_err_t ret = lsm6ds3_read_gyro_raw(dev, &raw);

  if (ret != ESP_OK) {
    return ret;
  }

  return lsm6ds3_gyro_from_raw(dev, &raw, gyro);
}

/* ---- 单个原始码换算（等价 SparkFun calcAccel() / calcGyro()） ---- */

float lsm6ds3_accel_raw_to_g(const lsm6ds3_t *dev, int16_t raw) {
  if (dev == NULL) {
    return 0.0f;
  }

  return (float)raw * (accel_sens_mg_per_lsb(dev) / 1000.0f);
}

float lsm6ds3_gyro_raw_to_dps(const lsm6ds3_t *dev, int16_t raw) {
  if (dev == NULL) {
    return 0.0f;
  }

  /* 不扣零偏；需要扣零偏用 lsm6ds3_gyro_apply_bias()。 */
  return (float)raw * (gyro_sens_mdps_per_lsb(dev) / 1000.0f);
}

esp_err_t lsm6ds3_read_temperature(lsm6ds3_t *dev, float *temperature_c) {
  if (temperature_c == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t buf[2];

  esp_err_t ret =
      lsm6ds3_read_regs(dev, LSM6DS3_REG_OUT_TEMP_L, buf, sizeof(buf));

  if (ret != ESP_OK) {
    return ret;
  }

  int16_t raw = le_i16(buf);

  /*
   * LSM6DS3：
   * 25°C + raw / 16
   */
  *temperature_c = 25.0f + ((float)raw / 16.0f);

  return ESP_OK;
}

esp_err_t lsm6ds3_read_temp_raw(lsm6ds3_t *dev, int16_t *raw) {
  if (raw == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t buf[2];

  esp_err_t ret =
      lsm6ds3_read_regs(dev, LSM6DS3_REG_OUT_TEMP_L, buf, sizeof(buf));

  if (ret != ESP_OK) {
    return ret;
  }

  *raw = le_i16(buf);

  return ESP_OK;
}

esp_err_t lsm6ds3_read_temperature_f(lsm6ds3_t *dev, float *temperature_f) {
  if (temperature_f == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  float c = 0.0f;

  esp_err_t ret = lsm6ds3_read_temperature(dev, &c);

  if (ret != ESP_OK) {
    return ret;
  }

  /* C → F：F = C * 9 / 5 + 32 */
  *temperature_f = (c * 9.0f / 5.0f) + 32.0f;

  return ESP_OK;
}

/* =====================================================================
 * 以下为移植自 SparkFun_LSM6DS3_Arduino_Library 的高级功能
 * （原生 ESP-IDF C 实现，无 Arduino 依赖）。
 * 寄存器地址 / 位定义见 lsm6ds3_reg.h，写寄存器序列与官方示例逐条对应。
 * ===================================================================== */

/* ---- 量程 / ODR -> 寄存器字节映射（返回码用于校验输入） ---- */

static esp_err_t map_accel_odr(uint16_t hz, uint8_t *enc) {
  switch (hz) {
  case 13u:
    *enc = LSM6DS3_ODR_XL_13HZ;
    break;
  case 26u:
    *enc = LSM6DS3_ODR_XL_26HZ;
    break;
  case 52u:
    *enc = LSM6DS3_ODR_XL_52HZ;
    break;
  case 104u:
    *enc = LSM6DS3_ODR_XL_104HZ;
    break;
  case 208u:
    *enc = LSM6DS3_ODR_XL_208HZ;
    break;
  case 416u:
    *enc = LSM6DS3_ODR_XL_416HZ;
    break;
  case 833u:
    *enc = LSM6DS3_ODR_XL_833HZ;
    break;
  case 1660u:
    *enc = LSM6DS3_ODR_XL_1660HZ;
    break;
  case 3330u:
    *enc = LSM6DS3_ODR_XL_3330HZ;
    break;
  case 6660u:
    *enc = LSM6DS3_ODR_XL_6660HZ;
    break;
  case 13330u:
    *enc = LSM6DS3_ODR_XL_13330HZ;
    break;
  default:
    return ESP_ERR_INVALID_ARG;
  }
  return ESP_OK;
}

static esp_err_t map_accel_fs(uint16_t range_g, uint8_t *enc,
                              float *mg_per_lsb) {
  switch (range_g) {
  case 2u:
    *enc = LSM6DS3_FS_XL_2G;
    *mg_per_lsb = 0.061f;
    break;
  case 4u:
    *enc = LSM6DS3_FS_XL_4G;
    *mg_per_lsb = 0.122f;
    break;
  case 8u:
    *enc = LSM6DS3_FS_XL_8G;
    *mg_per_lsb = 0.244f;
    break;
  case 16u:
    *enc = LSM6DS3_FS_XL_16G;
    *mg_per_lsb = 0.488f;
    break;
  default:
    return ESP_ERR_INVALID_ARG;
  }
  return ESP_OK;
}

static esp_err_t map_gyro_odr(uint16_t hz, uint8_t *enc) {
  switch (hz) {
  case 13u:
    *enc = LSM6DS3_ODR_G_13HZ;
    break;
  case 26u:
    *enc = LSM6DS3_ODR_G_26HZ;
    break;
  case 52u:
    *enc = LSM6DS3_ODR_G_52HZ;
    break;
  case 104u:
    *enc = LSM6DS3_ODR_G_104HZ;
    break;
  case 208u:
    *enc = LSM6DS3_ODR_G_208HZ;
    break;
  case 416u:
    *enc = LSM6DS3_ODR_G_416HZ;
    break;
  case 833u:
    *enc = LSM6DS3_ODR_G_833HZ;
    break;
  case 1660u:
    *enc = LSM6DS3_ODR_G_1660HZ;
    break;
  default:
    return ESP_ERR_INVALID_ARG;
  }
  return ESP_OK;
}

static esp_err_t map_gyro_fs(uint16_t dps, uint8_t *enc, float *mdps_per_lsb) {
  switch (dps) {
  case 125u:
    *enc = LSM6DS3_FS_G_125DPS;
    *mdps_per_lsb = 4.375f;
    break;
  case 245u:
    *enc = LSM6DS3_FS_G_245DPS;
    *mdps_per_lsb = 8.75f;
    break;
  case 500u:
    *enc = LSM6DS3_FS_G_500DPS;
    *mdps_per_lsb = 17.5f;
    break;
  case 1000u:
    *enc = LSM6DS3_FS_G_1000DPS;
    *mdps_per_lsb = 35.0f;
    break;
  case 2000u:
    *enc = LSM6DS3_FS_G_2000DPS;
    *mdps_per_lsb = 70.0f;
    break;
  default:
    return ESP_ERR_INVALID_ARG;
  }
  return ESP_OK;
}

/* 带宽 Hz -> CTRL1_XL 的 BW_XL[1:0]（0 视作 400，与 SparkFun default 分支一致） */
static esp_err_t map_accel_bw(uint16_t hz, uint8_t *enc) {
  switch (hz) {
  case 0u:
  case 400u:
    *enc = LSM6DS3_BW_XL_400HZ;
    return ESP_OK;
  case 200u:
    *enc = LSM6DS3_BW_XL_200HZ;
    return ESP_OK;
  case 100u:
    *enc = LSM6DS3_BW_XL_100HZ;
    return ESP_OK;
  case 50u:
    *enc = LSM6DS3_BW_XL_50HZ;
    return ESP_OK;
  default:
    return ESP_ERR_INVALID_ARG;
  }
}

void lsm6ds3_config_defaults(lsm6ds3_config_t *cfg) {
  if (cfg == NULL) {
    return;
  }
  cfg->accel_enabled = true;
  cfg->accel_odr_hz = 104u;
  cfg->accel_range_g = 2u;
  cfg->gyro_enabled = true;
  cfg->gyro_odr_hz = 104u;
  cfg->gyro_range_dps = 245u;
  cfg->temperature_enabled = true;
  cfg->accel_bw_hz = 400u;
  cfg->accel_odr_off = false;
}

esp_err_t lsm6ds3_build_ctrl12(const lsm6ds3_config_t *cfg,
                               uint8_t *ctrl1_xl, uint8_t *ctrl2_g) {
  if (cfg == NULL || ctrl1_xl == NULL || ctrl2_g == NULL) {
    return ESP_ERR_INVALID_ARG;
  }
  uint8_t accel_odr = 0u, accel_fs = 0u, accel_bw = 0u;
  uint8_t gyro_odr = 0u, gyro_fs = 0u;
  float accel_mg = 0.0f;
  float gyro_mdps = 0.0f;
  esp_err_t ret;
  if (cfg->accel_enabled) {
    ret = map_accel_odr(cfg->accel_odr_hz, &accel_odr);
    if (ret != ESP_OK) return ret;
    ret = map_accel_fs(cfg->accel_range_g, &accel_fs, &accel_mg);
    if (ret != ESP_OK) return ret;
    ret = map_accel_bw(cfg->accel_bw_hz, &accel_bw);
    if (ret != ESP_OK) return ret;
    *ctrl1_xl = (uint8_t)(accel_odr | accel_fs | accel_bw);
  } else {
    *ctrl1_xl = 0u;
  }
  if (cfg->gyro_enabled) {
    ret = map_gyro_odr(cfg->gyro_odr_hz, &gyro_odr);
    if (ret != ESP_OK) return ret;
    ret = map_gyro_fs(cfg->gyro_range_dps, &gyro_fs, &gyro_mdps);
    if (ret != ESP_OK) return ret;
    *ctrl2_g = (uint8_t)(gyro_odr | gyro_fs);
  } else {
    *ctrl2_g = 0u;
  }
  return ESP_OK;
}

esp_err_t lsm6ds3_configure_custom(lsm6ds3_t *dev,
                                   const lsm6ds3_config_t *cfg) {
  if (dev == NULL || cfg == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t accel_odr = 0u, accel_fs = 0u, accel_bw = 0u;
  uint8_t gyro_odr = 0u, gyro_fs = 0u;
  float accel_mg = 0.0f;
  float gyro_mdps = 0.0f;

  esp_err_t ret;

  if (cfg->accel_enabled) {
    ret = map_accel_odr(cfg->accel_odr_hz, &accel_odr);
    if (ret != ESP_OK)
      return ret;
    ret = map_accel_fs(cfg->accel_range_g, &accel_fs, &accel_mg);
    if (ret != ESP_OK)
      return ret;
    ret = map_accel_bw(cfg->accel_bw_hz, &accel_bw);
    if (ret != ESP_OK)
      return ret;
  }
  if (cfg->gyro_enabled) {
    ret = map_gyro_odr(cfg->gyro_odr_hz, &gyro_odr);
    if (ret != ESP_OK)
      return ret;
    ret = map_gyro_fs(cfg->gyro_range_dps, &gyro_fs, &gyro_mdps);
    if (ret != ESP_OK)
      return ret;
  }

  /* WHO_AM_I 校验 */
  uint8_t who = 0u;
  ret = lsm6ds3_read_who_am_i(dev, &who);
  if (ret != ESP_OK)
    return ret;
  if (who != LSM6DS3_WHO_AM_I_VALUE)
    return ESP_ERR_NOT_FOUND;

  /* 软件复位 */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL3_C, LSM6DS3_CTRL3_SW_RESET);
  if (ret != ESP_OK)
    return ret;
  vTaskDelay(pdMS_TO_TICKS(10));

  /* BDU + 地址自动递增 */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL3_C,
                          LSM6DS3_CTRL3_BDU | LSM6DS3_CTRL3_IF_INC);
  if (ret != ESP_OK)
    return ret;

  /* 加速度：禁用则写 0（断电）；否则 ODR + 量程 + 带宽 BW_XL[1:0] */
  ret = lsm6ds3_write_reg(
      dev, LSM6DS3_REG_CTRL1_XL,
      cfg->accel_enabled ? (uint8_t)(accel_odr | accel_fs | accel_bw) : 0u);
  if (ret != ESP_OK)
    return ret;

  /* 带宽来源：CTRL4_C 的 BW_SCAL_ODR
     （0 = 使用上面的 BW_XL[1:0]；1 = 带宽随 ODR 自动缩放，BW_XL 被硬件忽略）。*/
  ret = lsm6ds3_reg_modify(
      dev, LSM6DS3_REG_CTRL4_C, LSM6DS3_CTRL4_BW_SCAL_ODR,
      (cfg->accel_enabled && cfg->accel_odr_off) ? LSM6DS3_CTRL4_BW_SCAL_ODR : 0u);
  if (ret != ESP_OK)
    return ret;

  /* 陀螺仪：禁用则写 0（断电） */
  ret =
      lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL2_G,
                        cfg->gyro_enabled ? (uint8_t)(gyro_odr | gyro_fs) : 0u);
  if (ret != ESP_OK)
    return ret;

  vTaskDelay(pdMS_TO_TICKS(20));

  /* 记录灵敏度，供 read_accel/read_gyro 动态换算 */
  dev->accel_mg_per_lsb = cfg->accel_enabled ? accel_mg : 0.061f;
  dev->gyro_mdps_per_lsb = cfg->gyro_enabled ? gyro_mdps : 8.75f;
  dev->custom = true;

  return ESP_OK;
}
/* ---- 寄存器直通 ---- */

esp_err_t lsm6ds3_reg_read(lsm6ds3_t *dev, uint8_t reg, uint8_t *value) {
  if (value == NULL)
    return ESP_ERR_INVALID_ARG;
  return lsm6ds3_read_reg(dev, reg, value);
}

esp_err_t lsm6ds3_reg_write(lsm6ds3_t *dev, uint8_t reg, uint8_t value) {
  return lsm6ds3_write_reg(dev, reg, value);
}

esp_err_t lsm6ds3_reg_modify(lsm6ds3_t *dev, uint8_t reg, uint8_t mask,
                             uint8_t value) {
  uint8_t cur = 0u;
  esp_err_t ret = lsm6ds3_read_reg(dev, reg, &cur);
  if (ret != ESP_OK)
    return ret;
  cur = (uint8_t)((cur & (uint8_t)~mask) | (value & mask));
  return lsm6ds3_write_reg(dev, reg, cur);
}

/* ---- 块读 / 16bit 读（等价 SparkFun readRegisterRegion/readRegisterInt16） ---- */

esp_err_t lsm6ds3_reg_read_block(lsm6ds3_t *dev, uint8_t reg, uint8_t *buf,
                                 uint16_t len) {
  if (buf == NULL || len == 0u) {
    return ESP_ERR_INVALID_ARG;
  }

  /* 上限由 lsm6ds3_read_regs() 校验（LSM6DS3_MAX_REG_READ_BYTES）。 */
  return lsm6ds3_read_regs(dev, reg, buf, (size_t)len);
}

esp_err_t lsm6ds3_reg_read_i16(lsm6ds3_t *dev, uint8_t reg, int16_t *value) {
  if (value == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t buf[2];

  esp_err_t ret = lsm6ds3_read_regs(dev, reg, buf, sizeof(buf));

  if (ret != ESP_OK) {
    return ret;
  }

  /* LSM6DS3 的 16bit 寄存器：低地址 = LSB（小端）。 */
  *value = le_i16(buf);

  return ESP_OK;
}

esp_err_t lsm6ds3_reg_read_u16(lsm6ds3_t *dev, uint8_t reg, uint16_t *value) {
  if (value == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t buf[2];

  esp_err_t ret = lsm6ds3_read_regs(dev, reg, buf, sizeof(buf));

  if (ret != ESP_OK) {
    return ret;
  }

  *value = (uint16_t)((uint16_t)buf[0] | ((uint16_t)buf[1] << 8));

  return ESP_OK;
}

/* ---- 页切换（FUNC_CFG_ACCESS） ---- */

esp_err_t lsm6ds3_page_set(lsm6ds3_t *dev, lsm6ds3_page_t page) {
  if (dev == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  switch (page) {
  case LSM6DS3_PAGE_MAIN:
    return lsm6ds3_write_reg(dev, LSM6DS3_REG_FUNC_CFG_ACCESS,
                             LSM6DS3_FUNC_CFG_ACCESS_MAIN);
  case LSM6DS3_PAGE_EMBEDDED:
    return lsm6ds3_write_reg(dev, LSM6DS3_REG_FUNC_CFG_ACCESS,
                             LSM6DS3_FUNC_CFG_ACCESS_EMBEDDED);
  default:
    return ESP_ERR_INVALID_ARG;
  }
}

esp_err_t lsm6ds3_embedded_page(lsm6ds3_t *dev) {
  return lsm6ds3_page_set(dev, LSM6DS3_PAGE_EMBEDDED);
}

esp_err_t lsm6ds3_base_page(lsm6ds3_t *dev) {
  return lsm6ds3_page_set(dev, LSM6DS3_PAGE_MAIN);
}

/* ---- 批量读取：OUT_TEMP_L(0x20) 起一次读 14 字节 ---- */

esp_err_t lsm6ds3_read_all(lsm6ds3_t *dev, lsm6ds3_frame_t *frame) {
  if (dev == NULL || frame == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t buf[14];
  esp_err_t ret =
      lsm6ds3_read_regs(dev, LSM6DS3_REG_OUT_TEMP_L, buf, sizeof(buf));
  if (ret != ESP_OK) {
    return ret;
  }

  frame->temperature_raw = le_i16(&buf[0]);
  frame->gyro.x = le_i16(&buf[2]);
  frame->gyro.y = le_i16(&buf[4]);
  frame->gyro.z = le_i16(&buf[6]);
  frame->accel.x = le_i16(&buf[8]);
  frame->accel.y = le_i16(&buf[10]);
  frame->accel.z = le_i16(&buf[12]);

  return ESP_OK;
}
/* ---- 陀螺仪零偏校准（静止采样求平均 + 单轴限幅） ----
 *
 * 背景：±245dps 档实测 Z 轴零偏约 1.5 dps，不扣掉的话 yaw 会以 ~1.5°/s 匀速漂走。
 *
 * 关键坑：CONFIG_FREERTOS_HZ=100 ⇒ pdMS_TO_TICKS(5) == 0，若按"毫秒换算成 0 tick"
 * 去延时，循环会退化成无延时突发读，读到的是上电瞬态噪声（实测 ±100 dps，
 * 校准必然失败）。因此：①先预热 warmup_ms 跳过瞬态；②interval_ms 换算出的
 * tick 数为 0 时退回 1 tick（100Hz 下 1 tick = 10ms）。
 *
 * 换算一律走 lsm6ds3_read_gyro()/lsm6ds3_gyro_from_raw()，灵敏度自动跟随量程，
 * 驱动外部不需要知道 8.75 mdps/LSB 这类常量。
 */

void lsm6ds3_gyro_calib_defaults(lsm6ds3_gyro_calib_cfg_t *cfg) {
  if (cfg == NULL) {
    return;
  }

  cfg->warmup_ms = LSM6DS3_GYRO_CALIB_DEFAULT_WARMUP_MS;
  cfg->samples = LSM6DS3_GYRO_CALIB_DEFAULT_SAMPLES;
  cfg->interval_ms = LSM6DS3_GYRO_CALIB_DEFAULT_INTERVAL_MS;
  cfg->max_bias_dps = LSM6DS3_GYRO_CALIB_DEFAULT_MAX_BIAS_DPS;
  cfg->progress = NULL;
  cfg->progress_ctx = NULL;
}

esp_err_t lsm6ds3_gyro_bias_set(lsm6ds3_t *dev,
                                const lsm6ds3_gyro_bias_t *bias) {
  if (dev == NULL || bias == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  dev->gyro_bias_dps[0] = bias->x_dps;
  dev->gyro_bias_dps[1] = bias->y_dps;
  dev->gyro_bias_dps[2] = bias->z_dps;
  dev->gyro_bias_samples = bias->samples_used;
  dev->gyro_calibrated = true;

  return ESP_OK;
}

esp_err_t lsm6ds3_gyro_bias_get(const lsm6ds3_t *dev,
                                lsm6ds3_gyro_bias_t *out_bias) {
  if (dev == NULL || out_bias == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  if (dev->gyro_calibrated) {
    out_bias->x_dps = dev->gyro_bias_dps[0];
    out_bias->y_dps = dev->gyro_bias_dps[1];
    out_bias->z_dps = dev->gyro_bias_dps[2];
    out_bias->samples_used = dev->gyro_bias_samples;
  } else {
    out_bias->x_dps = 0.0f;
    out_bias->y_dps = 0.0f;
    out_bias->z_dps = 0.0f;
    out_bias->samples_used = 0u;
  }

  return ESP_OK;
}

bool lsm6ds3_gyro_is_calibrated(const lsm6ds3_t *dev) {
  return (dev != NULL) && dev->gyro_calibrated;
}

esp_err_t lsm6ds3_gyro_apply_bias(const lsm6ds3_t *dev, lsm6ds3_gyro_t *gyro) {
  if (dev == NULL || gyro == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  if (dev->gyro_calibrated) {
    gyro->x_dps -= dev->gyro_bias_dps[0];
    gyro->y_dps -= dev->gyro_bias_dps[1];
    gyro->z_dps -= dev->gyro_bias_dps[2];
  }

  return ESP_OK;
}

esp_err_t lsm6ds3_read_gyro_calibrated(lsm6ds3_t *dev, lsm6ds3_gyro_t *gyro) {
  if (gyro == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  esp_err_t ret = lsm6ds3_read_gyro(dev, gyro);

  if (ret != ESP_OK) {
    return ret;
  }

  return lsm6ds3_gyro_apply_bias(dev, gyro);
}

esp_err_t lsm6ds3_calibrate_gyro(lsm6ds3_t *dev,
                                 const lsm6ds3_gyro_calib_cfg_t *cfg,
                                 lsm6ds3_gyro_bias_t *out_bias) {
  if (dev == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  lsm6ds3_gyro_calib_cfg_t defaults;

  if (cfg == NULL) {
    lsm6ds3_gyro_calib_defaults(&defaults);
    cfg = &defaults;
  }

  const uint16_t samples =
      (cfg->samples != 0u) ? cfg->samples
                           : (uint16_t)LSM6DS3_GYRO_CALIB_DEFAULT_SAMPLES;
  const uint16_t interval_ms =
      (cfg->interval_ms != 0u)
          ? cfg->interval_ms
          : (uint16_t)LSM6DS3_GYRO_CALIB_DEFAULT_INTERVAL_MS;
  const float max_bias_dps = (cfg->max_bias_dps > 0.0f)
                                 ? cfg->max_bias_dps
                                 : LSM6DS3_GYRO_CALIB_DEFAULT_MAX_BIAS_DPS;

  TickType_t interval_ticks = pdMS_TO_TICKS(interval_ms);

  if (interval_ticks == 0) {
    interval_ticks = 1; /* interval_ms < tick 周期：按 1 tick 走，避免退化成突发读 */
  }

  if (cfg->progress != NULL) {
    cfg->progress(0u, cfg->progress_ctx);
  }

  if (cfg->warmup_ms != 0u) {
    vTaskDelay(pdMS_TO_TICKS(cfg->warmup_ms));
  }

  double sum[3] = {0.0, 0.0, 0.0};
  uint16_t used = 0u;
  uint8_t last_pct = 0u;

  for (uint16_t i = 0u; i < samples; i++) {
    lsm6ds3_gyro_t gyro;

    if (lsm6ds3_read_gyro(dev, &gyro) == ESP_OK) {
      sum[0] += (double)gyro.x_dps;
      sum[1] += (double)gyro.y_dps;
      sum[2] += (double)gyro.z_dps;
      used++;
    }

    if (cfg->progress != NULL) {
      const uint8_t pct = (uint8_t)(((uint32_t)(i + 1u) * 100u) / samples);

      if (pct != last_pct) {
        last_pct = pct;
        cfg->progress(pct, cfg->progress_ctx);
      }
    }

    if ((uint16_t)(i + 1u) < samples) {
      vTaskDelay(interval_ticks);
    }
  }

  /* 有效样本不足一半：多半是总线读失败，不采纳 */
  if (used <= (uint16_t)(samples / 2u)) {
    return ESP_ERR_TIMEOUT;
  }

  lsm6ds3_gyro_bias_t bias;
  bias.x_dps = (float)(sum[0] / (double)used);
  bias.y_dps = (float)(sum[1] / (double)used);
  bias.z_dps = (float)(sum[2] / (double)used);
  bias.samples_used = used;

  /* 限幅：任一分量超限 ⇒ 校准期间被移动，不采纳 */
  if (fabsf(bias.x_dps) > max_bias_dps || fabsf(bias.y_dps) > max_bias_dps ||
      fabsf(bias.z_dps) > max_bias_dps) {
    return ESP_ERR_INVALID_STATE;
  }

  lsm6ds3_gyro_bias_set(dev, &bias);

  if (out_bias != NULL) {
    *out_bias = bias;
  }

  return ESP_OK;
}

/* ---- 嵌入式功能：自由落体 / 唤醒 / 6D / 单双击 / 计步 ----
 *
 * 各序列复制自 SparkFun 官方已验证示例（InterruptFreeFallConfig、
 * InterruptHWTapConfig、Pedometer）。多数寄存器通过读-改-写仅改动本次
 * 需要的位，以便几个事件可同时路由；个别示例采用整字节写入的寄存器
 * （FREE_FALL / WAKE_UP_DUR / INT_DUR2 / CTRL10_C）按示例原样整写。
 * 注意 tap / wake_up / 6D 共用部分控制寄存器，启用时请阅读注释说明。
 */

esp_err_t lsm6ds3_enable_free_fall(lsm6ds3_t *dev, bool route_int1) {
  if (dev == NULL)
    return ESP_ERR_INVALID_ARG;

  /* 示例：WAKE_UP_DUR=0x00 */
  esp_err_t ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_WAKE_UP_DUR, 0x00u);
  if (ret != ESP_OK)
    return ret;

  /* 示例：FREE_FALL=0x33（FF_THS、FF_DUR，硬件验证过） */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_FREE_FALL, 0x33u);
  if (ret != ESP_OK)
    return ret;

  /* 锁存中断：TAP_CFG1 置 LIR */
  ret = lsm6ds3_reg_modify(dev, LSM6DS3_REG_TAP_CFG1, LSM6DS3_TAP_CFG1_LIR,
                           LSM6DS3_TAP_CFG1_LIR);
  if (ret != ESP_OK)
    return ret;

  /* 路由 FF 到 INT1（MD1_CFG 的 FF 位） */
  return lsm6ds3_reg_modify(dev, LSM6DS3_REG_MD1_CFG, LSM6DS3_MD_INT1_FF,
                            route_int1 ? LSM6DS3_MD_INT1_FF : 0u);
}

esp_err_t lsm6ds3_enable_wake_up(lsm6ds3_t *dev, bool route_int1,
                                 uint8_t wk_ths) {
  if (dev == NULL)
    return ESP_ERR_INVALID_ARG;

  /* 只改 WAKE_UP_THS 的低 6 位 WK_THS */
  esp_err_t ret =
      lsm6ds3_reg_modify(dev, LSM6DS3_REG_WAKE_UP_THS, LSM6DS3_WK_THS_MASK,
                         wk_ths & LSM6DS3_WK_THS_MASK);
  if (ret != ESP_OK)
    return ret;

  /* 路由 WU 到 INT1 */
  return lsm6ds3_reg_modify(dev, LSM6DS3_REG_MD1_CFG, LSM6DS3_MD_INT1_WU,
                            route_int1 ? LSM6DS3_MD_INT1_WU : 0u);
}

esp_err_t lsm6ds3_enable_6d(lsm6ds3_t *dev, bool route_int1, uint8_t sixd_ths) {
  if (dev == NULL)
    return ESP_ERR_INVALID_ARG;

  /* TAP_THS_6D 的高两位为 SIXD_THS（保留低 5 位 tap 阈值） */
  esp_err_t ret =
      lsm6ds3_reg_modify(dev, LSM6DS3_REG_TAP_THS_6D, 0x60u, sixd_ths);
  if (ret != ESP_OK)
    return ret;

  /* 路由 6D 到 INT1 */
  return lsm6ds3_reg_modify(dev, LSM6DS3_REG_MD1_CFG, LSM6DS3_MD_INT1_6D,
                            route_int1 ? LSM6DS3_MD_INT1_6D : 0u);
}

esp_err_t lsm6ds3_enable_single_double_tap(lsm6ds3_t *dev, bool route_int1) {
  if (dev == NULL)
    return ESP_ERR_INVALID_ARG;

  /* 在 X/Y/Z 三轴使能 tap：TAP_CFG1 |= TAP_X|Y|Z_EN（示例 0x0E） */
  esp_err_t ret = lsm6ds3_reg_modify(
      dev, LSM6DS3_REG_TAP_CFG1,
      (uint8_t)(LSM6DS3_TAP_CFG1_TAP_X_EN | LSM6DS3_TAP_CFG1_TAP_Y_EN |
                LSM6DS3_TAP_CFG1_TAP_Z_EN),
      (uint8_t)(LSM6DS3_TAP_CFG1_TAP_X_EN | LSM6DS3_TAP_CFG1_TAP_Y_EN |
                LSM6DS3_TAP_CFG1_TAP_Z_EN));
  if (ret != ESP_OK)
    return ret;

  /* tap 阈值 TAP_THS=3（保留 SIXD_THS 位） */
  ret = lsm6ds3_reg_modify(dev, LSM6DS3_REG_TAP_THS_6D, LSM6DS3_TAP_THS_MASK,
                           0x03u);
  if (ret != ESP_OK)
    return ret;

  /* 冲击/静默/时窗：示例 INT_DUR2=0x7F */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_INT_DUR2, 0x7Fu);
  if (ret != ESP_OK)
    return ret;

  /* 允许单+双击输出：WAKE_UP_THS 置 SINGLE_DOUBLE_TAP */
  ret = lsm6ds3_reg_modify(dev, LSM6DS3_REG_WAKE_UP_THS,
                           LSM6DS3_SINGLE_DOUBLE_TAP_SINGLE_TAP,
                           LSM6DS3_SINGLE_DOUBLE_TAP_SINGLE_TAP);
  if (ret != ESP_OK)
    return ret;

  /* 路由 TAP 与 SINGLE_TAP 到 INT1（示例 MD1_CFG=0x48） */
  return lsm6ds3_reg_modify(
      dev, LSM6DS3_REG_MD1_CFG,
      (uint8_t)(LSM6DS3_MD_INT1_TAP | LSM6DS3_MD_INT1_SINGLE_TAP),
      route_int1 ? (uint8_t)(LSM6DS3_MD_INT1_TAP | LSM6DS3_MD_INT1_SINGLE_TAP)
                 : 0u);
}
esp_err_t lsm6ds3_enable_pedometer(lsm6ds3_t *dev, bool route_int1) {
  if (dev == NULL)
    return ESP_ERR_INVALID_ARG;

  /* 计步器要求加速度 ODR=26Hz / ±2g（示例） */
  esp_err_t ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL1_XL,
                                    LSM6DS3_ODR_XL_26HZ | LSM6DS3_FS_XL_2G);
  if (ret != ESP_OK)
    return ret;

  /* 使能嵌入式功能（同时复位计步计数）：示例 CTRL10_C=0x3E */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL10_C, 0x3Eu);
  if (ret != ESP_OK)
    return ret;

  /* TAP_CFG1 置 PEDO_EN（示例 0x40） */
  ret = lsm6ds3_reg_modify(dev, LSM6DS3_REG_TAP_CFG1, LSM6DS3_TAP_CFG1_PEDO_EN,
                           LSM6DS3_TAP_CFG1_PEDO_EN);
  if (ret != ESP_OK)
    return ret;

  /* Step-detect 路由到 INT1（INT1_CTRL 的 STEP_DETECTOR 位 0x10） */
  return lsm6ds3_reg_modify(dev, LSM6DS3_REG_INT1_CTRL,
                            LSM6DS3_INT_CTRL_STEP_DETECTOR,
                            route_int1 ? LSM6DS3_INT_CTRL_STEP_DETECTOR : 0u);
}

/* ---- 状态 / 源寄存器读取 ---- */

esp_err_t lsm6ds3_read_status(lsm6ds3_t *dev, uint8_t *status) {
  if (status == NULL)
    return ESP_ERR_INVALID_ARG;
  return lsm6ds3_read_reg(dev, LSM6DS3_REG_STATUS_REG, status);
}

esp_err_t lsm6ds3_read_wake_up_src(lsm6ds3_t *dev, uint8_t *src) {
  if (src == NULL)
    return ESP_ERR_INVALID_ARG;
  return lsm6ds3_read_reg(dev, LSM6DS3_REG_WAKE_UP_SRC, src);
}

esp_err_t lsm6ds3_read_tap_src(lsm6ds3_t *dev, uint8_t *src) {
  if (src == NULL)
    return ESP_ERR_INVALID_ARG;
  return lsm6ds3_read_reg(dev, LSM6DS3_REG_TAP_SRC, src);
}

esp_err_t lsm6ds3_read_d6d_src(lsm6ds3_t *dev, uint8_t *src) {
  if (src == NULL)
    return ESP_ERR_INVALID_ARG;
  return lsm6ds3_read_reg(dev, LSM6DS3_REG_D6D_SRC, src);
}

esp_err_t lsm6ds3_read_func_src(lsm6ds3_t *dev, uint8_t *src) {
  if (src == NULL)
    return ESP_ERR_INVALID_ARG;
  return lsm6ds3_read_reg(dev, LSM6DS3_REG_FUNC_SRC, src);
}

esp_err_t lsm6ds3_read_step_counter(lsm6ds3_t *dev, uint16_t *steps) {
  if (dev == NULL || steps == NULL)
    return ESP_ERR_INVALID_ARG;

  uint8_t buf[2];
  esp_err_t ret =
      lsm6ds3_read_regs(dev, LSM6DS3_REG_STEP_COUNTER_L, buf, sizeof(buf));
  if (ret != ESP_OK)
    return ret;

  *steps = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
  return ESP_OK;
}
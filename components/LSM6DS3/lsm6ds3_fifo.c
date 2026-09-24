#include "lsm6ds3_internal.h"

#include <string.h>

#include "lsm6ds3_reg.h"

#define LSM6DS3_FIFO_BURST_WORDS 64u

static int16_t fifo_le_i16(const uint8_t *p) {
  return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static esp_err_t map_fifo_odr(uint16_t hz, uint8_t *enc) {
  switch (hz) {
  case 10u: *enc = LSM6DS3_ODR_FIFO_10HZ; break;
  case 25u: *enc = LSM6DS3_ODR_FIFO_25HZ; break;
  case 50u: *enc = LSM6DS3_ODR_FIFO_50HZ; break;
  case 100u: *enc = LSM6DS3_ODR_FIFO_100HZ; break;
  case 200u: *enc = LSM6DS3_ODR_FIFO_200HZ; break;
  case 400u: *enc = LSM6DS3_ODR_FIFO_400HZ; break;
  case 800u: *enc = LSM6DS3_ODR_FIFO_800HZ; break;
  default: return ESP_ERR_INVALID_ARG;
  }
  return ESP_OK;
}

esp_err_t lsm6ds3_fifo_configure(lsm6ds3_t *dev, const lsm6ds3_fifo_config_t *cfg) {
  if (dev == NULL || cfg == NULL || cfg->threshold > 4095u ||
      (cfg->gyro_in_fifo && (cfg->gyro_decimation < 1u || cfg->gyro_decimation > 7u)) ||
      (cfg->accel_in_fifo && (cfg->accel_decimation < 1u || cfg->accel_decimation > 7u)) ||
      (!cfg->gyro_in_fifo && !cfg->accel_in_fifo)) return ESP_ERR_INVALID_ARG;
  uint8_t odr_enc = 0u;
  esp_err_t ret = map_fifo_odr(cfg->odr_hz, &odr_enc);
  if (ret != ESP_OK) return ret;
  if (cfg->mode != LSM6DS3_FIFO_MODE_BYPASS) {
    ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_FIFO_CTRL5, LSM6DS3_FIFO_MODE_BYPASS);
    if (ret != ESP_OK) return ret;
  }
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_FIFO_CTRL1, (uint8_t)cfg->threshold);
  if (ret != ESP_OK) return ret;
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_FIFO_CTRL2, (uint8_t)(cfg->threshold >> 8));
  if (ret != ESP_OK) return ret;
  uint8_t ctrl3 = 0u;
  if (cfg->gyro_in_fifo) ctrl3 |= (uint8_t)((cfg->gyro_decimation & 7u) << 3);
  if (cfg->accel_in_fifo) ctrl3 |= (uint8_t)(cfg->accel_decimation & 7u);
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_FIFO_CTRL3, ctrl3);
  if (ret != ESP_OK) return ret;
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_FIFO_CTRL4, 0u);
  if (ret != ESP_OK) return ret;
  if (cfg->mode == LSM6DS3_FIFO_MODE_BYPASS) return ESP_OK;
  return lsm6ds3_write_reg(dev, LSM6DS3_REG_FIFO_CTRL5,
                           (uint8_t)(odr_enc | (cfg->mode & 7u)));
}

esp_err_t lsm6ds3_fifo_start_default(lsm6ds3_t *dev, uint16_t watermark_frames) {
  if (dev == NULL || watermark_frames == 0u) return ESP_ERR_INVALID_ARG;
  lsm6ds3_fifo_start_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  lsm6ds3_config_defaults(&cfg.sensor);
  cfg.gyro_decimation = LSM6DS3_FIFO_DEC_1;
  cfg.accel_decimation = LSM6DS3_FIFO_DEC_1;
  cfg.watermark_frames = watermark_frames;
  cfg.fifo_odr_hz = 100u;
  cfg.fifo_mode = LSM6DS3_FIFO_MODE_CONTINUOUS;
  return lsm6ds3_fifo_start(dev, &cfg);
}

esp_err_t lsm6ds3_fifo_start(lsm6ds3_t *dev, const lsm6ds3_fifo_start_config_t *cfg) {
  if (dev == NULL || cfg == NULL || cfg->watermark_frames == 0u ||
      (!cfg->sensor.gyro_enabled && !cfg->sensor.accel_enabled) ||
      (cfg->sensor.gyro_enabled && cfg->sensor.accel_enabled &&
       (cfg->sensor.gyro_odr_hz != cfg->sensor.accel_odr_hz ||
        cfg->gyro_decimation != cfg->accel_decimation))) return ESP_ERR_INVALID_ARG;
  uint16_t frame_words = (uint16_t)((cfg->sensor.gyro_enabled ? 3u : 0u) +
                                    (cfg->sensor.accel_enabled ? 3u : 0u));
  if (cfg->watermark_frames > (uint16_t)(4095u / frame_words)) return ESP_ERR_INVALID_ARG;
  esp_err_t ret = lsm6ds3_configure_custom(dev, &cfg->sensor);
  if (ret != ESP_OK) return ret;
  lsm6ds3_fifo_config_t fifo = {
      .gyro_in_fifo = cfg->sensor.gyro_enabled,
      .gyro_decimation = cfg->gyro_decimation,
      .accel_in_fifo = cfg->sensor.accel_enabled,
      .accel_decimation = cfg->accel_decimation,
      .threshold = (uint16_t)(frame_words * cfg->watermark_frames),
      .odr_hz = cfg->fifo_odr_hz,
      .mode = cfg->fifo_mode};
  ret = lsm6ds3_fifo_configure(dev, &fifo);
  if (ret != ESP_OK) return ret;

  /* ⚠️ 使能中断**锁存**（TAP_CFG1.LIR = 1）—— 这一步是 FIFO+INT1 能用的前提。
   *
   * 背景（实机踩过的坑）：
   *   默认 LIR=0 ⇒ INT1 是**电平型**：FIFO 水位 ≥ 水印就持续拉高，
   *   直到水位降到水印以下才释放。而"降到水印以下"要靠软件去读 FIFO。
   *
   *   若应用层把 GPIO 配成 GPIO_INTR_HIGH_LEVEL，就会形成 ISR 风暴：
   *     水位高 → ISR 触发 → ISR 只发个通知、不读 FIFO（读 FIFO 是任务的事）
   *     → 水位仍高 → ISR 立刻再次触发 → ……
   *   实测后果：`Interrupt wdt timeout on CPU1`，ISR 上下文里
   *   gpio_isr_loop() 被反复调用，中断看门狗 300 ms 内就 panic，设备重启循环。
   *
   *   LIR=1 后 INT1 变成**锁存型**：水印事件把引脚拉高并**保持**，
   *   但只在事件发生的那一刻产生一次有效电平跳变，
   *   应用层用 GPIO_INTR_POSEDGE 就能"一个水印事件 = 一次中断"。
   *   注意：锁存需要读状态源寄存器来清除（本驱动的
   *   lsm6ds3_fifo_status() 会读 FIFO_STATUS1/2，正好承担这件事），
   *   所以任务每次批读都会顺带把锁存标志清掉，下一次水印才能再触发。 */
  ret = lsm6ds3_reg_modify(dev, LSM6DS3_REG_TAP_CFG1, LSM6DS3_TAP_CFG1_LIR,
                           LSM6DS3_TAP_CFG1_LIR);
  if (ret != ESP_OK) return ret;

  return lsm6ds3_reg_modify(dev, LSM6DS3_REG_INT1_CTRL,
                            LSM6DS3_INT_CTRL_FTH, LSM6DS3_INT_CTRL_FTH);
}

esp_err_t lsm6ds3_fifo_status(lsm6ds3_t *dev, uint16_t *status) {
  if (dev == NULL || status == NULL) return ESP_ERR_INVALID_ARG;
  uint8_t buf[2];
  esp_err_t ret = lsm6ds3_read_regs(dev, LSM6DS3_REG_FIFO_STATUS1, buf, sizeof(buf));
  if (ret != ESP_OK) return ret;
  *status = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
  return ESP_OK;
}

esp_err_t lsm6ds3_fifo_level(lsm6ds3_t *dev, uint16_t *words) {
  if (dev == NULL || words == NULL) return ESP_ERR_INVALID_ARG;
  uint16_t status = 0u;
  esp_err_t ret = lsm6ds3_fifo_status(dev, &status);
  if (ret != ESP_OK) return ret;
  *words = (uint16_t)((((status >> 8) & LSM6DS3_FIFO_STATUS2_LEVEL_MASK) << 8) |
                      (status & LSM6DS3_FIFO_STATUS1_LEVEL_MASK));
  return ESP_OK;
}

esp_err_t lsm6ds3_fifo_read_word(lsm6ds3_t *dev, int16_t *word) {
  if (dev == NULL || word == NULL) return ESP_ERR_INVALID_ARG;
  uint8_t buf[2];
  esp_err_t ret = lsm6ds3_read_regs(dev, LSM6DS3_REG_FIFO_DATA_OUT_L, buf, sizeof(buf));
  if (ret != ESP_OK) return ret;
  *word = fifo_le_i16(buf);
  return ESP_OK;
}

esp_err_t lsm6ds3_fifo_read_block(lsm6ds3_t *dev, int16_t *buf, uint16_t words) {
  if (dev == NULL || buf == NULL || words > LSM6DS3_FIFO_BURST_WORDS) return ESP_ERR_INVALID_ARG;
  uint8_t raw[LSM6DS3_FIFO_BURST_WORDS * 2u];
  esp_err_t ret = lsm6ds3_read_regs(dev, LSM6DS3_REG_FIFO_DATA_OUT_L, raw, words * 2u);
  if (ret != ESP_OK) return ret;
  for (uint16_t i = 0u; i < words; ++i) buf[i] = fifo_le_i16(&raw[i * 2u]);
  return ESP_OK;
}

esp_err_t lsm6ds3_fifo_read_frames(lsm6ds3_t *dev, int16_t *buf,
                                   uint16_t frame_words, uint16_t frames) {
  if (dev == NULL || buf == NULL || frames == 0u ||
      (frame_words != 3u && frame_words != 6u)) return ESP_ERR_INVALID_ARG;
  uint16_t remaining = frames, offset = 0u;
  while (remaining > 0u) {
    uint16_t chunk = LSM6DS3_FIFO_BURST_WORDS / frame_words;
    if (chunk > remaining) chunk = remaining;
    esp_err_t ret = lsm6ds3_fifo_read_block(dev, &buf[offset], (uint16_t)(chunk * frame_words));
    if (ret != ESP_OK) return ret;
    offset = (uint16_t)(offset + chunk * frame_words);
    remaining = (uint16_t)(remaining - chunk);
  }
  return ESP_OK;
}

esp_err_t lsm6ds3_fifo_clear(lsm6ds3_t *dev) {
  if (dev == NULL) return ESP_ERR_INVALID_ARG;
  uint16_t level = 0u;
  esp_err_t ret = lsm6ds3_fifo_level(dev, &level);
  if (ret != ESP_OK) return ret;
  int16_t dummy = 0;
  while (level > 0u) {
    ret = lsm6ds3_fifo_read_word(dev, &dummy);
    if (ret != ESP_OK) return ret;
    --level;
  }
  return ESP_OK;
}

esp_err_t lsm6ds3_fifo_disable(lsm6ds3_t *dev) {
  if (dev == NULL) return ESP_ERR_INVALID_ARG;
  return lsm6ds3_write_reg(dev, LSM6DS3_REG_FIFO_CTRL5, LSM6DS3_FIFO_MODE_BYPASS);
}
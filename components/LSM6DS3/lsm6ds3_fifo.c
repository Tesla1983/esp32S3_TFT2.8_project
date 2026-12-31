#include "lsm6ds3_internal.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "lsm6ds3_reg.h"

static const char *TAG = "LSM6DS3";

#define LSM6DS3_FIFO_BURST_WORDS 64u

/* ── FIFO 启动自愈（M8-1.2，2027-01）────────────────────────────────
 * M8-1.1 取证结论：`lsm6ds3_fifo_start` 的写序列逐笔返回 ESP_OK，
 * 但芯片侧偶发（实测复现率 1/3 冷启动）FIFO 硬件并未真正开始灌数：
 *   boot2 现场：INT1 从未触发（int1_isr=0）、FIFO 水位恒 0（frames=0）、
 *   FIFO_STATUS2 停在 WATERMARK 标志锁存（st_raw=0x1000）。
 * 写成功 ≠ 生效。因此启动流程改为三道闸：
 *   ① 写序列（原逻辑）；
 *   ② 关键寄存器读回校验（FIFO_CTRL1/2/5、INT1_CTRL.FTH、TAP_CFG1.LIR）；
 *   ③ 等 FIFO 真实灌数（100 Hz ODR 下首字 ≤ ~20 ms，给 200 ms 窗口）。
 * 任一道闸不过 → 写 BYPASS 复位 FIFO → 重试，最多 3 次；仍失败
 * 返回 ESP_ERR_INVALID_RESPONSE（区别于参数错与总线错），调用方
 * （imu_source）按既有契约回退直读路径并记录故障计数。 */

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
    /* 数据手册建议：BYPASS 后留出稳定时间再重配 FIFO（M8-1.2） */
    vTaskDelay(pdMS_TO_TICKS(5));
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

/* 单次启动写序列：传感器配置 + FIFO_CTRL1..5 + LIR + INT1 路由。
 * 详见 lsm6ds3_fifo_start() 头部的自愈说明。 */
static esp_err_t fifo_start_sequence(lsm6ds3_t *dev, const lsm6ds3_fifo_start_config_t *cfg,
                                     uint16_t threshold_words, uint8_t odr_enc) {
  esp_err_t ret = lsm6ds3_configure_custom(dev, &cfg->sensor);
  if (ret != ESP_OK) return ret;
  lsm6ds3_fifo_config_t fifo = {
      .gyro_in_fifo = cfg->sensor.gyro_enabled,
      .gyro_decimation = cfg->gyro_decimation,
      .accel_in_fifo = cfg->sensor.accel_enabled,
      .accel_decimation = cfg->accel_decimation,
      .threshold = threshold_words,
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

/* ② 寄存器读回校验：逐字节比对启动后关键寄存器的实际值。
 * 失败时打印 寄存器名/期望/实际，供取证（M8-1.2）。 */
static esp_err_t fifo_reg_expect(lsm6ds3_t *dev, const char *name, uint8_t reg,
                                 uint8_t expect, uint8_t mask) {
  uint8_t v = 0u;
  esp_err_t ret = lsm6ds3_read_regs(dev, reg, &v, 1u);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "attempt: 读 %s 失败 rc=%s", name, esp_err_to_name(ret));
    return ret;
  }
  if ((v & mask) != (expect & mask)) {
    ESP_LOGE(TAG, "attempt: 读回不符 %s 期望=0x%02X 实际=0x%02X",
             name, (unsigned)(expect & mask), (unsigned)(v & mask));
    return ESP_ERR_INVALID_RESPONSE;
  }
  return ESP_OK;
}

static esp_err_t fifo_start_verify(lsm6ds3_t *dev, uint16_t threshold_words,
                                   uint8_t ctrl5_expect) {
  esp_err_t ret = fifo_reg_expect(dev, "FIFO_CTRL5", LSM6DS3_REG_FIFO_CTRL5,
                                  ctrl5_expect, 0xFFu);
  if (ret != ESP_OK) return ret;
  ret = fifo_reg_expect(dev, "FIFO_CTRL1", LSM6DS3_REG_FIFO_CTRL1,
                        (uint8_t)(threshold_words & 0xFFu), 0xFFu);
  if (ret != ESP_OK) return ret;
  ret = fifo_reg_expect(dev, "FIFO_CTRL2", LSM6DS3_REG_FIFO_CTRL2,
                        (uint8_t)((threshold_words >> 8) & 0x0Fu), 0x0Fu);
  if (ret != ESP_OK) return ret;
  ret = fifo_reg_expect(dev, "TAP_CFG1.LIR", LSM6DS3_REG_TAP_CFG1,
                        LSM6DS3_TAP_CFG1_LIR, LSM6DS3_TAP_CFG1_LIR);
  if (ret != ESP_OK) return ret;
  return fifo_reg_expect(dev, "INT1_CTRL.FTH", LSM6DS3_REG_INT1_CTRL,
                         LSM6DS3_INT_CTRL_FTH, LSM6DS3_INT_CTRL_FTH);
}

/* ③ 等待 FIFO 真实开始灌数：水位出现第一个非零读数即算成功。
 * FIFO ODR 100 Hz ⇒ 首字最迟 ~20 ms，200 ms 窗口留足余量。
 * 轮询本身读 FIFO_STATUS1/2，正好把 LIR 锁存标志一并清掉。 */
static esp_err_t fifo_start_wait_filling(lsm6ds3_t *dev) {
  for (int i = 0; i < 20; ++i) { /* 20 × 10 ms = 200 ms */
    uint16_t words = 0u;
    esp_err_t ret = lsm6ds3_fifo_level(dev, &words);
    if (ret != ESP_OK) return ret;
    if (words > 0u) return ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return ESP_ERR_INVALID_RESPONSE; /* 水位恒 0 = 芯片侧未灌数（M8-1.1 故障签名） */
}

/* 失败现场取证：dump 全部关键寄存器（M8-1.2）。
 * FIFO_STATUS 读 2 字节：STATUS2 含 DIFF_FIFO[9:8]、WATERMARK 锁存、OVR 标志。 */
static void fifo_dump_forensic(lsm6ds3_t *dev) {
  uint8_t r[8];
  const char *names[8] = {"CTRL1", "CTRL2", "CTRL3", "CTRL4",
                          "CTRL5", "INT1",  "TAP1",  "FS12"};
  const uint8_t regs[8] = {
      LSM6DS3_REG_FIFO_CTRL1, LSM6DS3_REG_FIFO_CTRL2, LSM6DS3_REG_FIFO_CTRL3,
      LSM6DS3_REG_FIFO_CTRL4, LSM6DS3_REG_FIFO_CTRL5, LSM6DS3_REG_INT1_CTRL,
      LSM6DS3_REG_TAP_CFG1, LSM6DS3_REG_FIFO_STATUS1};
  for (int i = 0; i < 7; ++i) {
    if (lsm6ds3_read_regs(dev, regs[i], &r[i], 1u) != ESP_OK) r[i] = 0xFFu;
    ESP_LOGE(TAG, "forensic %s=0x%02X", names[i], (unsigned)r[i]);
  }
  uint8_t st[2] = {0xFFu, 0xFFu};
  if (lsm6ds3_read_regs(dev, LSM6DS3_REG_FIFO_STATUS1, st, sizeof(st)) != ESP_OK)
    st[0] = st[1] = 0xFFu;
  ESP_LOGE(TAG, "forensic FS12 ST1=0x%02X ST2=0x%02X (DIFF16=%u)",
           (unsigned)st[0], (unsigned)st[1],
           (unsigned)(((st[1] & 0x03u) << 8) | st[0]));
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
  uint8_t odr_enc = 0u;
  esp_err_t ret = map_fifo_odr(cfg->fifo_odr_hz, &odr_enc);
  if (ret != ESP_OK) return ret;
  const uint16_t threshold_words = (uint16_t)(frame_words * cfg->watermark_frames);
  const uint8_t ctrl5_expect = (uint8_t)(odr_enc | (cfg->fifo_mode & 7u));

  esp_err_t last_err = ESP_OK;
  for (int attempt = 1; attempt <= 6; ++attempt) {
    ESP_LOGW(TAG, "fifo_start 尝试 %d/6", attempt);
    /* ── 逐级升级的自愈前置 ──
     * 实测（M8-1.2 取证）：故障 boot 内 SWRESET 后寄存器全部正确、
     * 传感器本体在出数（直读路径 20Hz 正常），但 FIFO 引擎不灌数。
     * 升级阶梯：≥2 加传感器断电周期（≥4 加长到 200ms）；≥3 加 BOOT 位。 */
    if (attempt >= 2) {
      /* ① 传感器断电：CTRL1_XL/CTRL2_G 写 0（ODR=0 = power-down） */
      esp_err_t e = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL1_XL, 0u);
      if (e == ESP_OK) e = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL2_G, 0u);
      if (e != ESP_OK) return e;
      vTaskDelay(pdMS_TO_TICKS(attempt >= 4 ? 200 : 50));
    }
    if (attempt >= 3) {
      /* ② BOOT 位：重启传感器内存内容（数据手册 CTRL3_C bit7） */
      esp_err_t e = lsm6ds3_reg_modify(dev, LSM6DS3_REG_CTRL3_C,
                                       LSM6DS3_CTRL3_BOOT, LSM6DS3_CTRL3_BOOT);
      if (e != ESP_OK) return e;
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    /* 先强制 BYPASS，保证每次尝试都从干净状态开始（连续模式下
     * 复写 CTRL5 不会清空 OSM/内部指针状态）。 */
    last_err = lsm6ds3_fifo_disable(dev);
    if (last_err != ESP_OK) return last_err;

    last_err = fifo_start_sequence(dev, cfg, threshold_words, odr_enc);
    if (last_err != ESP_OK) return last_err; /* 总线级错误：重试无意义，直接上报 */

    last_err = fifo_start_verify(dev, threshold_words, ctrl5_expect);
    if (last_err == ESP_ERR_INVALID_RESPONSE && attempt < 6) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    if (last_err != ESP_OK) {
      fifo_dump_forensic(dev); /* 读回失败最终现场 */
      return last_err;
    }

    last_err = fifo_start_wait_filling(dev);
    if (last_err == ESP_OK) {
      ESP_LOGI(TAG, "fifo_start 成功（尝试 %d）", attempt);
      return ESP_OK;
    }
    ESP_LOGE(TAG, "attempt %d: 200ms 内水位恒 0（未灌数）", attempt);
    fifo_dump_forensic(dev);
    if (attempt == 6) return last_err; /* 6 次仍未灌数：按 M8-1.1 契约上报 */
    /* 未灌数 → 回到循环顶部 BYPASS 后重来 */
  }
  return last_err;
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
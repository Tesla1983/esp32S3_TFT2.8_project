#include "lsm6ds3_internal.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "lsm6ds3_reg.h"

static const char *TAG = "LSM6DS3";

#define LSM6DS3_FIFO_BURST_WORDS 64u

static void fifo_delay_ms(uint32_t ms); /* 定义见下方 M8-1.2.1 说明块 */

/* ── FIFO 启动自愈（M8-1.2 / M8-1.2.1，2027-01）──────────────────────
 * M8-1.1 取证结论：`lsm6ds3_fifo_start` 的写序列逐笔返回 ESP_OK，
 * 但芯片侧偶发（实测复现率 1/3 冷启动）FIFO 硬件并未真正开始灌数：
 *   故障现场：INT1 从未触发（int1_isr=0）、FIFO 水位恒 0（frames=0）、
 *   FIFO_STATUS2 停在 EMPTY 位锁存。
 * 写成功 ≠ 生效。因此启动流程改为三道闸：
 *   ① 写序列（原逻辑）；
 *   ② 关键寄存器读回校验（CTRL1_XL/CTRL2_G/FIFO_CTRL1-5、INT1_CTRL、TAP_CFG1）；
 *   ③ 等 FIFO 真实灌数（100 Hz ODR 下首字 ≤ ~20 ms，给 200 ms 窗口）。
 * 任一道闸不过 → 按三档恢复阶梯重试，最多 6 次尝试：
 *   尝试 1：BYPASS + SWRESET（configure_custom 内置）；
 *   尝试 2+：传感器 Power-down 周期（50ms；尝试 4+ 加长到 200ms）；
 *   尝试 3+：按 ST AN5130 官方流程执行 BOOT 重启（陀螺 Power-down +
 *            加速度计高性能模式 + BOOT=1 + 15ms），并轮询 BOOT 位自清
 *            作为完成证据。BOOT 与 SW_RESET 必须串行（数据手册要求）。
 * 6 次仍失败返回 ESP_ERR_INVALID_RESPONSE（区别于参数错与总线错），
 * 调用方（imu_source）按既有契约回退直读路径并记录故障计数。
 * SPI 总线错误不重试、不误触发恢复，原样上报（M8-1.2.1 P2 修正）。 */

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
    /* 数据手册建议：BYPASS 后留出稳定时间再重配 FIFO（M8-1.2；
     * 100Hz tick 下 pdMS_TO_TICKS(5)=0，走 fifo_delay_ms 保证 ≥1 tick） */
    fifo_delay_ms(5);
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

/* CONFIG_FREERTOS_HZ=100 下 pdMS_TO_TICKS(5)=0，vTaskDelay(0) 等于不让出。
 * 统一走这里：不足 1 tick 的延时强制 1 tick（M8-1.2.1 P2 修正）。 */
static void fifo_delay_ms(uint32_t ms) {
  TickType_t ticks = pdMS_TO_TICKS(ms);
  if (ticks == 0) ticks = 1;
  vTaskDelay(ticks);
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

static esp_err_t fifo_start_verify(lsm6ds3_t *dev,
                                   const lsm6ds3_fifo_start_config_t *cfg,
                                   uint16_t threshold_words,
                                   uint8_t ctrl5_expect) {
  /* M8-1.2.1 P1：六字帧解析前提 = 双通道按预期进 FIFO，因此
   * CTRL1_XL/CTRL2_G/FIFO_CTRL3/4 必须一并读回；期望值由配置参数
   * 计算，不写死 0x09 之类的魔数。 */
  uint8_t ctrl1_xl = 0u, ctrl2_g = 0u;
  esp_err_t ret = lsm6ds3_build_ctrl12(&cfg->sensor, &ctrl1_xl, &ctrl2_g);
  if (ret != ESP_OK) return ret;
  uint8_t ctrl3_expect = 0u;
  if (cfg->sensor.gyro_enabled)
    ctrl3_expect |= (uint8_t)((cfg->gyro_decimation & 7u) << 3);
  if (cfg->sensor.accel_enabled)
    ctrl3_expect |= (uint8_t)(cfg->accel_decimation & 7u);

  ret = fifo_reg_expect(dev, "CTRL1_XL", LSM6DS3_REG_CTRL1_XL,
                        ctrl1_xl, 0xFFu);
  if (ret != ESP_OK) return ret;
  ret = fifo_reg_expect(dev, "CTRL2_G", LSM6DS3_REG_CTRL2_G,
                        ctrl2_g, 0xFFu);
  if (ret != ESP_OK) return ret;
  ret = fifo_reg_expect(dev, "FIFO_CTRL3", LSM6DS3_REG_FIFO_CTRL3,
                        ctrl3_expect, 0xFFu);
  if (ret != ESP_OK) return ret;
  ret = fifo_reg_expect(dev, "FIFO_CTRL4", LSM6DS3_REG_FIFO_CTRL4,
                        0x00u, 0xFFu);
  if (ret != ESP_OK) return ret;
  ret = fifo_reg_expect(dev, "FIFO_CTRL5", LSM6DS3_REG_FIFO_CTRL5,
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
 * 轮询本身读 FIFO_STATUS1/2，正好把 LIR 锁存标志一并清掉。
 * 返回值语义（M8-1.2.1 P2）：
 *   ESP_OK                    水位非零，FIFO 已灌数；
 *   ESP_ERR_INVALID_RESPONSE  读成功但 200ms 内水位恒 0（芯片未灌数）；
 *   其他（SPI 总线错误）      原样上报，调用方不得当作「未灌数」恢复。 */
static esp_err_t fifo_start_wait_filling(lsm6ds3_t *dev) {
  for (int i = 0; i < 20; ++i) { /* 20 × 10 ms = 200 ms */
    uint16_t words = 0u;
    esp_err_t ret = lsm6ds3_fifo_level(dev, &words);
    if (ret != ESP_OK) return ret; /* SPI 错误：区分于未灌数 */
    if (words > 0u) return ESP_OK;
    fifo_delay_ms(10);
  }
  return ESP_ERR_INVALID_RESPONSE; /* 水位恒 0 = 芯片侧未灌数（M8-1.1 故障签名） */
}

/* BOOT 重启（M8-1.2.1 P1）：严格按 ST AN5130 官方 reboot flow 执行——
 *   ① 陀螺仪 Power-down（CTRL2_G = 0）；
 *   ② 加速度计保持高性能模式（ODR 非 0、无低功耗位）；
 *   ③ CTRL3_C.BOOT = 1（重载 NVM 修剪参数；不改控制寄存器内容）；
 *   ④ 等 15ms（AN5130 固定等待），并轮询 BOOT 位自清作为完成证据
 *      （自清未观察到不判失败——BOOT 语义不是寄存器复位，随后仍有
 *      SW_RESET + 读回校验兜底）。
 * 数据手册要求 BOOT 与 SW_RESET 串行执行，本函数返回后才走
 * fifo_start_sequence（内含 SWRESET），不会并发。 */
static esp_err_t fifo_boot_reboot(lsm6ds3_t *dev) {
  esp_err_t ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL2_G, 0u);
  if (ret != ESP_OK) return ret;
  /* 加速度计高性能模式：恢复 ODR（非 power-down）即满足 AN5130 前提。
   * ODR 编码取 104Hz 档（与启动配置一致）；LPen 位在 CTRL6_C，本驱动
   * 从不置位，无需处理。 */
  ret = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL1_XL,
                          (uint8_t)(LSM6DS3_ODR_XL_104HZ));
  if (ret != ESP_OK) return ret;
  ret = lsm6ds3_reg_modify(dev, LSM6DS3_REG_CTRL3_C,
                           LSM6DS3_CTRL3_BOOT, LSM6DS3_CTRL3_BOOT);
  if (ret != ESP_OK) return ret;
  fifo_delay_ms(15); /* AN5130 固定等待 */
  /* 完成证据：轮询 BOOT 位自清（≤50ms）。观察到自清 = BOOT 确已执行。 */
  for (int i = 0; i < 5; ++i) {
    uint8_t v = 0u;
    ret = lsm6ds3_read_regs(dev, LSM6DS3_REG_CTRL3_C, &v, 1u);
    if (ret != ESP_OK) return ret;
    if ((v & LSM6DS3_CTRL3_BOOT) == 0u) {
      ESP_LOGI(TAG, "BOOT 自清已观察到（BOOT 完成证据 #%d 次）", i);
      return ESP_OK;
    }
    fifo_delay_ms(10);
  }
  ESP_LOGW(TAG, "BOOT 位 50ms 内未自清（继续 SW_RESET 流程，读回校验兜底）");
  return ESP_OK;
}

/* 失败现场取证：dump 全部关键寄存器（M8-1.2）。
 * FIFO_STATUS 读 2 字节；ST2 位定义以本组件 lsm6ds3_reg.h 为准
 * （bit7=WTM/6=OVR/5=FULL/4=EMPTY、DIFF[11:8]=bit3:0，经数月实测校准）。 */
static void fifo_dump_forensic(lsm6ds3_t *dev) {
  uint8_t r[7];
  const char *names[7] = {"CTRL1", "CTRL2", "CTRL3", "CTRL4",
                          "CTRL5", "INT1",  "TAP1"};
  const uint8_t regs[7] = {
      LSM6DS3_REG_FIFO_CTRL1, LSM6DS3_REG_FIFO_CTRL2, LSM6DS3_REG_FIFO_CTRL3,
      LSM6DS3_REG_FIFO_CTRL4, LSM6DS3_REG_FIFO_CTRL5, LSM6DS3_REG_INT1_CTRL,
      LSM6DS3_REG_TAP_CFG1};
  for (int i = 0; i < 7; ++i) {
    if (lsm6ds3_read_regs(dev, regs[i], &r[i], 1u) != ESP_OK) r[i] = 0xFFu;
    ESP_LOGE(TAG, "forensic %s=0x%02X", names[i], (unsigned)r[i]);
  }
  uint8_t st[2] = {0xFFu, 0xFFu};
  if (lsm6ds3_read_regs(dev, LSM6DS3_REG_FIFO_STATUS1, st, sizeof(st)) != ESP_OK)
    st[0] = st[1] = 0xFFu;
  /* M8-1.2.1 P2：高位掩码与 fifo_level() 同源（0x0F），不再截断。 */
  ESP_LOGE(TAG,
           "forensic FS12 ST1=0x%02X ST2=0x%02X (DIFF=%u EMPTY=%u WTM=%u OVR=%u)",
           (unsigned)st[0], (unsigned)st[1],
           (unsigned)(((st[1] & LSM6DS3_FIFO_STATUS2_LEVEL_MASK) << 8) | st[0]),
           (unsigned)((st[1] & LSM6DS3_FIFO_STATUS_EMPTY_FLAG) ? 1u : 0u),
           (unsigned)((st[1] & LSM6DS3_FIFO_STATUS_WTM_FLAG) ? 1u : 0u),
           (unsigned)((st[1] & LSM6DS3_FIFO_STATUS_OVERRUN_FLAG) ? 1u : 0u));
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
  const TickType_t t0 = xTaskGetTickCount();
  for (int attempt = 1; attempt <= 6; ++attempt) {
    ESP_LOGW(TAG, "fifo_start 尝试 %d/6", attempt);
    /* ── 三档恢复阶梯（M8-1.2.1）──
     * 尝试 1：BYPASS + SWRESET（configure_custom 内置）；
     * 尝试 2+：传感器 Power-down 周期（50ms；尝试 4+ 加长到 200ms）；
     * 尝试 3+：AN5130 官方 BOOT 流程（独立于 SWRESET，串行执行）。 */
    if (attempt >= 2) {
      esp_err_t e = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL1_XL, 0u);
      if (e == ESP_OK) e = lsm6ds3_write_reg(dev, LSM6DS3_REG_CTRL2_G, 0u);
      if (e != ESP_OK) return e; /* 总线错误不恢复 */
      fifo_delay_ms(attempt >= 4 ? 200u : 50u);
    }
    if (attempt >= 3) {
      esp_err_t e = fifo_boot_reboot(dev);
      if (e != ESP_OK) {
        ESP_LOGE(TAG, "BOOT 流程总线错误(%s)，终止恢复", esp_err_to_name(e));
        return e;
      }
    }
    /* 先强制 BYPASS，保证每次尝试都从干净状态开始（连续模式下
     * 复写 CTRL5 不会清空 OSM/内部指针状态）。 */
    last_err = lsm6ds3_fifo_disable(dev);
    if (last_err != ESP_OK) return last_err;

    last_err = fifo_start_sequence(dev, cfg, threshold_words, odr_enc);
    if (last_err != ESP_OK) return last_err; /* 总线级错误：重试无意义，直接上报 */

    last_err = fifo_start_verify(dev, cfg, threshold_words, ctrl5_expect);
    if (last_err == ESP_ERR_INVALID_RESPONSE && attempt < 6) {
      fifo_delay_ms(20);
      continue;
    }
    if (last_err != ESP_OK) {
      fifo_dump_forensic(dev); /* 读回失败最终现场 */
      ESP_LOGE(TAG, "fifo_start 失败于读回校验（尝试 %d），总耗时 %ums",
               attempt, (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
      return last_err;
    }

    last_err = fifo_start_wait_filling(dev);
    if (last_err == ESP_OK) {
      ESP_LOGI(TAG, "fifo_start 成功（尝试 %d），总耗时 %ums",
               attempt, (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
      return ESP_OK;
    }
    if (last_err != ESP_ERR_INVALID_RESPONSE) {
      /* M8-1.2.1 P2：SPI 读失败 ≠ 未灌数，不得误触发恢复阶梯 */
      fifo_dump_forensic(dev);
      ESP_LOGE(TAG, "fifo_start 失败于 SPI 读(%s)，总耗时 %ums",
               esp_err_to_name(last_err),
               (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
      return last_err;
    }
    ESP_LOGE(TAG, "attempt %d: 200ms 内水位恒 0（未灌数）", attempt);
    fifo_dump_forensic(dev);
    if (attempt == 6) {
      ESP_LOGE(TAG, "fifo_start 6 次恢复全部失败，总耗时 %ums",
               (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
      return last_err; /* 按 M8-1.1 契约上报，调用方回退直读 */
    }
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
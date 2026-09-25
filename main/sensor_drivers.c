#include "sensor_drivers.h"

#include <string.h>

#include "aht20.h"
#include "bmp280.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2cdev.h"

static const char *TAG = "SENSOR";

/* ── 硬件常量（与原 main.c 一致，勿改）──────────────────────────────── */
#define I2C_MASTER_SCL_IO GPIO_NUM_3 /*!< I2C master clock */
#define I2C_MASTER_SDA_IO GPIO_NUM_9 /*!< I2C master data  */
#define I2C_MASTER_NUM I2C_NUM_0     /*!< I2C port number for master dev */
#define I2C_MASTER_FREQ_HZ 100000    /*!< I2C master clock frequency */

#define AHT20_ADDRRES 0x38
#define BMP280_ADDRRES 0x77

/* ── 设备句柄（原 main.c 的 s_aht20_dev / s_bmp280_dev，现归本模块所有）── */
static i2c_dev_t s_aht20_dev = {0};
static bmp280_t s_bmp280_dev = {0};
static bool s_bmp280_present = false;
static bool s_aht20_present = false;

/* ═══════════════════════════════════════════════════════════════════════
 *  【第二梯队 · P1-2】运行期传感器掉线演练（默认 0 = 不编译进固件）
 * ═══════════════════════════════════════════════════════════════════════
 *  目的：`docs/robustness-assessment.md` §P1-2「传感器运行期掉线（热拔）」——
 *        代码里已有降级路径、但**从未实测**。物理热拔要求人手在场且不可
 *        复现；本开关在**驱动层**让触发命令返回失败，对调用方（main.c）
 *        而言与"线掉了"完全同构：只看到一次非 ESP_OK 的返回。
 *
 *  为什么注入在 `*_start_*()` 而不是 `*_poll_*()`：
 *        真实拔线的第一现场就是"触发命令发不出去"（I2C 写 NAK）。
 *        start 失败 ⇒ `s_*_measuring` 不置位 ⇒ poll 分支**根本不会进** ⇒
 *        这才与真拔线时 main.c 的走向逐字一致（若注入 poll，就凭空多走
 *        了一条真拔线不会走的路径，测的就不是真场景了）。
 *
 *  取值：
 *    0 = 关
 *    1 = 只掉 AHT20   （单器件掉线 —— 最常见的杜邦线接触不良）
 *    2 = 只掉 BMP280
 *    3 = 两个一起掉
 *
 *  时间窗（秒，自首次进入本函数起算）：
 *        用**时间窗**而不是"掉了就永久"，这样一个窗口就能同时验证
 *        「掉线期间的降级表现」与「插回后能否自愈」，不必分两次烧录。
 *        前段与后段都取 >30 s —— 那是环境量心跳（`HB_ENV_AHT20` /
 *        `HB_ENV_BMP280`，各 30000 ms）的停滞阈值，短于它则自愈判据验不出来
 *        （会误判成"自愈了"，其实是从没停滞过）。
 *
 *  📌 取值 1/2 的用途在 v1.17 被正式化：v1.16 及以前 AHT20 与 BMP280 共用
 *     一条 `HB_ENV_MEASUREMENT` ⇒ **只有取 3 才会告警**，取 1 时三通道零痕迹
 *     （P1-2 实测结论）；心跳拆两源后，取 1/2 也能各自走出完整告警链路。
 *     两个取值现在都是有意义的（1/2 = 单器件可见性回归，3 = 双器件链路回归）。
 *
 *  ⚠️ 纪律与其它演练开关一致：默认 0；验收后必须改回 0 并重新编译、烧录、
 *     回归。`#if` 把代码整段编译掉 ⇒ 释放固件与不启用时**逐字节等价**。
 * ═══════════════════════════════════════════════════════════════════════ */
#define APP_SENSOR_DROP_DRILL 0 /* 0=关 1=只看AHT20 2=只掉BMP280 3=都掉 */
#define APP_SENSOR_DROP_START_S 60  /* 掉线窗口开始（秒） */
#define APP_SENSOR_DROP_END_S 240   /* 掉线窗口结束（秒），此后视作"插回" */

#if APP_SENSOR_DROP_DRILL != 0
static int64_t s_drop_t0_us = 0;

/**
 * @brief 当前是否处于掉线窗口内。
 *
 * @param which 受影响的器件：1 = AHT20，2 = BMP280
 * @return true = 演练要求本器件此刻"不应答"
 * @note 两个器件共用同一个起算点（首次调用时刻），这样 AHT20 与 BMP280
 *       的掉线边界严格对齐，不会出现一个先掉 5 s 的错位。
 */
static bool sr_drop_active(int which) {
  if (APP_SENSOR_DROP_DRILL != 3 && APP_SENSOR_DROP_DRILL != which) {
    return false;
  }
  if (s_drop_t0_us == 0) {
    s_drop_t0_us = esp_timer_get_time();
    return false; /* 起算点定在本拍，窗口从下一次调用开始算 */
  }
  const int64_t elapsed_s = (esp_timer_get_time() - s_drop_t0_us) / 1000000;
  return (elapsed_s >= APP_SENSOR_DROP_START_S) &&
         (elapsed_s < APP_SENSOR_DROP_END_S);
}
#endif /* APP_SENSOR_DROP_DRILL != 0 */

/* ═══════════════════════════════════════════════════════════════════════
 *  AHT20
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * @brief 使用 i2cdev 读写 AHT20 的原始封装
 *        AHT20 I2C 协议：先写命令字节，再读/写数据
 */
static esp_err_t aht20_write_raw(const uint8_t *data, size_t len) {
  return i2c_dev_write(&s_aht20_dev, NULL, 0, data, len);
}

static esp_err_t aht20_read_raw(uint8_t *buf, size_t len) {
  return i2c_dev_read(&s_aht20_dev, NULL, 0, buf, len);
}

/* ── AHT20 异步读取（触发 + 轮询） ──
   原来 aht20_read_temperature_humidity() 触发后 vTaskDelay(100ms) 等结果，
   等于每次测量都把 50ms 主循环拉长到 150ms（IMU 采样率周期性掉到 19Hz）。
   现在拆成两步，任何一拍都不阻塞：
     start 只发触发命令 0xAC 并记下时刻；
     poll  每拍只读 1 字节状态，未到 80ms 或芯片 busy 就返回
           ESP_ERR_NOT_FINISHED（调用方静默跳过）。
   注：AHT20 没有低功耗/休眠指令，能做的只有"少触发 + 不占用 CPU 干等"，
   真正省电要靠降低采样率（本项目 5s 一次，测量占空比 ~2%）。

   注意时间粒度：CONFIG_FREERTOS_HZ=100，1 tick = 10ms。 */
#define AHT20_MEASURE_MIN_TICKS pdMS_TO_TICKS(80)      /* 转换典型 80ms */
#define AHT20_MEASURE_TIMEOUT_TICKS pdMS_TO_TICKS(200) /* 兜底上限 */

/** 读状态字确认就绪：每轮最多 3 次 ×10ms，两轮之间补发 0xBE */
#define AHT20_READY_RETRY 3

static TickType_t s_aht20_trig_tick = 0;
static bool s_aht20_measuring = false;

esp_err_t sensor_env_start_aht20(void) {
#if APP_SENSOR_DROP_DRILL != 0
  /* 【P1-2 演练】掉线窗口内直接返回失败 = "芯片不应答"。
     放在最前：真拔线时连写事务都发不出去，注入必须与它同构。 */
  if (sr_drop_active(1)) {
    s_aht20_measuring = false;
    return ESP_ERR_TIMEOUT;
  }
#endif
  const uint8_t cmd[] = {0xAC, 0x33, 0x00};
  const esp_err_t ret = aht20_write_raw(cmd, 3);
  s_aht20_measuring = (ret == ESP_OK);
  s_aht20_trig_tick = xTaskGetTickCount();
  return ret;
}

esp_err_t sensor_env_poll_aht20(float *temperature, float *humidity) {
  if (!s_aht20_measuring) {
    return ESP_ERR_INVALID_STATE;
  }

  const TickType_t elapsed =
      (TickType_t)(xTaskGetTickCount() - s_aht20_trig_tick);
  if (elapsed < AHT20_MEASURE_MIN_TICKS) {
    return ESP_ERR_NOT_FINISHED; /* 转换时间未到：本拍不碰 I2C 总线 */
  }
  if (elapsed > AHT20_MEASURE_TIMEOUT_TICKS) {
    s_aht20_measuring = false;
    return ESP_ERR_TIMEOUT;
  }

  uint8_t buf[7];
  // 读状态字节：bit7 = busy，bit3 = 测量/校准完成标志
  esp_err_t ret = aht20_read_raw(buf, 1);
  if (ret != ESP_OK) {
    s_aht20_measuring = false;
    return ret;
  }
  if ((buf[0] & BIT(3)) == 0 || (buf[0] & BIT(7)) != 0) {
    return ESP_ERR_NOT_FINISHED; /* 芯片还在转换，下一拍再试 */
  }

  // 读 7 字节（状态 + 6 字节数据）
  ret = aht20_read_raw(buf, 7);
  if (ret != ESP_OK) {
    s_aht20_measuring = false;
    return ret;
  }
  s_aht20_measuring = false;

  // 湿度
  uint32_t raw_data =
      ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
  raw_data >>= 4;
  *humidity = (float)raw_data * 100.0f / 1048576.0f;

  // 温度
  raw_data =
      ((uint32_t)(buf[3] & 0x0F) << 16) | ((uint32_t)buf[4] << 8) | buf[5];
  *temperature = (float)raw_data * 200.0f / 1048576.0f - 50.0f;

  return ESP_OK;
}

/**
 * @brief 确认 AHT20 已就绪（复位后校准完成）
 * @param out_status 非空时回传最后一次读到的状态字（用于日志诊断）
 * @return ESP_OK = 就绪；ESP_ERR_TIMEOUT = 状态字一直不合格；其他 = I2C 失败
 */
static esp_err_t aht20_wait_ready(uint8_t *out_status) {
  uint8_t status = 0;
  for (int round = 0; round < 2; round++) {
    for (int i = 0; i < AHT20_READY_RETRY; i++) {
      const esp_err_t ret = aht20_read_raw(&status, 1);
      if (ret != ESP_OK) {
        if (out_status != NULL) {
          *out_status = 0;
        }
        return ret;
      }
      if ((status & BIT(3)) != 0 && (status & BIT(7)) == 0) {
        if (out_status != NULL) {
          *out_status = status;
        }
        return ESP_OK;
      }
      vTaskDelay(1); /* 1 tick = 10ms（CONFIG_FREERTOS_HZ=100） */
    }
    if (round == 0) {
      /* bit3 = 0（未校准）：补发一次初始化/校准命令 0xBE 0x08 0x00，再等 20ms */
      const uint8_t init_cmd[] = {0xBE, 0x08, 0x00};
      ESP_LOGW(TAG, "AHT20 未校准 (status=0x%02x)，补发初始化命令 0xBE",
               status);
      aht20_write_raw(init_cmd, sizeof(init_cmd));
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }
  if (out_status != NULL) {
    *out_status = status;
  }
  return ESP_ERR_TIMEOUT;
}

/**
 * @brief 引导阶段专用：阻塞式读一次温湿度（上限 ~200ms）
 *        与主循环的非阻塞两段式区分开 —— 这里只在开机时调一次，
 *        目的是让主界面第一帧就有数、顺便验证 AHT20 真的能出数据。
 */
static esp_err_t aht20_first_read(float *temperature, float *humidity) {
  const esp_err_t trig = sensor_env_start_aht20();
  if (trig != ESP_OK) {
    return trig;
  }
  const TickType_t trig_tick = xTaskGetTickCount();
  while ((TickType_t)(xTaskGetTickCount() - trig_tick) <=
         AHT20_MEASURE_TIMEOUT_TICKS) {
    const esp_err_t ret = sensor_env_poll_aht20(temperature, humidity);
    if (ret == ESP_OK) {
      return ESP_OK;
    }
    if (ret != ESP_ERR_NOT_FINISHED) {
      return ret; /* 总线错/超时：不再等，交给主循环稍后重试 */
    }
    vTaskDelay(1); /* 10ms 一跳，不必每拍都占有 I2C 总线 */
  }
  s_aht20_measuring = false;
  return ESP_ERR_TIMEOUT;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  BMP280
 * ═══════════════════════════════════════════════════════════════════════ */

/* ── BMP280 异步读取（触发 + 轮询），与上面 AHT20 完全同构 ──
   原来在 5s 边界里用 vTaskDelay(2) + 最多 3×vTaskDelay(1) 阻塞等转换完，
   单拍最长不让出 50ms（32 tick）。BMP280 forced 转换本身只要 ~21ms，
   所以那个等待在正常情况下就已经把 50ms 主循环拉长到 ~70ms，
   IMU 采样率当场掉到 ~14Hz；更糟的是 I2C 取锁失败时
   （CONFIG_I2CDEV_TIMEOUT=1000）每次事务要干等 1000ms，两读一写最坏 3020ms
   ⇒ 这是全项目唯一能单拍逼近看门狗超时阈值的路径。
   拆成两步后任何一拍都不阻塞。

   时间粒度：CONFIG_FREERTOS_HZ=100，1 tick = 10ms。
   下限 30ms = 3 tick 是转换时间(~21ms)的上取整，低于它必读旧值；
   上限 300ms 是兜底，超时后下一轮 5s 边界重新触发。 */
#define BMP280_MEASURE_MIN_TICKS pdMS_TO_TICKS(30)
#define BMP280_MEASURE_TIMEOUT_TICKS pdMS_TO_TICKS(300)

static TickType_t s_bmp280_trig_tick = 0;
static bool s_bmp280_measuring = false;

esp_err_t sensor_env_start_bmp280(void) {
#if APP_SENSOR_DROP_DRILL != 0
  /* 【P1-2 演练】同上，本处对应器件 = BMP280。 */
  if (sr_drop_active(2)) {
    s_bmp280_measuring = false;
    return ESP_ERR_TIMEOUT;
  }
#endif
  const esp_err_t ret = bmp280_force_measurement(&s_bmp280_dev);
  s_bmp280_measuring = (ret == ESP_OK);
  s_bmp280_trig_tick = xTaskGetTickCount();
  return ret;
}

esp_err_t sensor_env_poll_bmp280(float *temperature, float *pressure_pa) {
  if (!s_bmp280_measuring) {
    return ESP_ERR_INVALID_STATE;
  }

  const TickType_t elapsed =
      (TickType_t)(xTaskGetTickCount() - s_bmp280_trig_tick);
  if (elapsed < BMP280_MEASURE_MIN_TICKS) {
    return ESP_ERR_NOT_FINISHED; /* 转换时间未到：本拍不碰 I2C 总线 */
  }
  if (elapsed > BMP280_MEASURE_TIMEOUT_TICKS) {
    s_bmp280_measuring = false;
    return ESP_ERR_TIMEOUT;
  }

  bool busy = false;
  const esp_err_t ret = bmp280_is_measuring(&s_bmp280_dev, &busy);
  if (ret != ESP_OK) {
    s_bmp280_measuring = false;
    return ret;
  }
  if (busy) {
    return ESP_ERR_NOT_FINISHED; /* 芯片还在转换，下一拍再试 */
  }

  s_bmp280_measuring = false;
  return bmp280_read_float(&s_bmp280_dev, temperature, pressure_pa, NULL);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  初始化
 * ═══════════════════════════════════════════════════════════════════════ */

esp_err_t sensor_env_init_bmp280(void) {
  bmp280_params_t params;
  bmp280_init_default_params(&params);
  /* ── BMP280 低功耗：改 FORCED 单次转换 ──
     默认是 mode = NORMAL（连续转换）+ standby 250ms + 过采样 ×4，
     相当于每 250ms 自己转换一次（每次约 21ms），占空比 ~8%；
     而本应用 5s 才读一次，多出来的转换全是白耗电。
     改成 FORCED 后只在读取前触发一次，转换完自动回 SLEEP，
     平均电流可降到连续模式的一个数量级以下（具体 µA 值需实测）。
     forced 模式下 standby 不参与转换周期，这里设 1s 只是留个合理兜底。 */
  params.mode = BMP280_MODE_FORCED;
  params.standby = BMP280_STANDBY_1000;

  memset(&s_bmp280_dev, 0, sizeof(bmp280_t));
  esp_err_t bmp_er = bmp280_init_desc(&s_bmp280_dev, BMP280_ADDRRES, 0,
                                      I2C_MASTER_SDA_IO, I2C_MASTER_SCL_IO);
  if (bmp_er != ESP_OK) {
    ESP_LOGW(TAG, "BMP280 init_desc 失败 (er=%d)，跳过压力传感器", bmp_er);
    s_bmp280_present = false;
    /* 区分"总线级失败"与"设备级失败"：前者调用方须停掉后续外设初始化，
       故统一映射为 ESP_ERR_INVALID_STATE（原 main.c 在此分支直接 return）。 */
    return ESP_ERR_INVALID_STATE;
  }
  // 未启用 CONFIG_I2CDEV_AUTO_ENABLE_PULLUPS，这里显式启用内部上拉
  s_bmp280_dev.i2c_dev.cfg.sda_pullup_en = true;
  s_bmp280_dev.i2c_dev.cfg.scl_pullup_en = true;
  bmp_er = bmp280_init(&s_bmp280_dev, &params);
  if (bmp_er != ESP_OK) {
    ESP_LOGW(TAG,
             "BMP280 init 失败 (er=%d)：疑似 I2C "
             "总线被占用/模块未上电拉死总线。继续测试 LSM。",
             bmp_er);
    s_bmp280_present = false;
    return bmp_er;
  }

  s_bmp280_present =
      (s_bmp280_dev.id == BMP280_CHIP_ID || s_bmp280_dev.id == BME280_CHIP_ID);
  if (s_bmp280_present) {
    ESP_LOGI(TAG, "BMP280/BME280: 设备找到 (chip_id=0x%02x)", s_bmp280_dev.id);
  } else {
    ESP_LOGW(TAG, "BMP280/BME280: 设备没找到 (chip_id=0x%02x)",
             s_bmp280_dev.id);
  }
  return ESP_OK;
}

esp_err_t sensor_env_init_aht20(float *out_temperature, float *out_humidity) {
  s_aht20_dev.port = I2C_MASTER_NUM;
  s_aht20_dev.addr = AHT20_ADDRRES;
  s_aht20_dev.cfg.sda_io_num = I2C_MASTER_SDA_IO;
  s_aht20_dev.cfg.scl_io_num = I2C_MASTER_SCL_IO;
  s_aht20_dev.cfg.master.clk_speed = I2C_MASTER_FREQ_HZ;

  /* ── ① 软复位 0xBA（以前这里把返回值丢掉 ⇒ 芯片在不在完全不知道）── */
  const uint8_t reset_cmd[] = {0xBA};
  const esp_err_t aht_rst = aht20_write_raw(reset_cmd, 1);
  if (aht_rst != ESP_OK) {
    ESP_LOGW(TAG, "AHT20 软复位失败: %s（温湿度显示 --，每 5s 仍会重试）",
             esp_err_to_name(aht_rst));
    s_aht20_present = false;
    return aht_rst;
  }
  vTaskDelay(pdMS_TO_TICKS(20)); /* 手册：复位后 ≥20ms 才能发下一条命令 */

  /* ── ② 读状态字确认就绪：bit7 busy=0 且 bit3 CAL=1 ── */
  uint8_t aht_status = 0;
  const esp_err_t aht_ready = aht20_wait_ready(&aht_status);
  if (aht_ready != ESP_OK) {
    ESP_LOGW(TAG, "AHT20 未就绪 (status=0x%02x, err=%s)：温湿度显示 --",
             aht_status, esp_err_to_name(aht_ready));
    s_aht20_present = false;
    return aht_ready;
  }

  s_aht20_present = true;

  /* ── ③ 首采一次（阻塞 ≤200ms）：值直接给调用方 ── */
  if (out_temperature != NULL && out_humidity != NULL) {
    const esp_err_t aht_first =
        aht20_first_read(out_temperature, out_humidity);
    if (aht_first != ESP_OK) {
      ESP_LOGW(TAG, "AHT20 首采失败: %s（主界面温度显示 --，稍后自动重试）",
               esp_err_to_name(aht_first));
      return aht_first;
    }
  }
  return ESP_OK;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  就绪查询
 * ═══════════════════════════════════════════════════════════════════════ */

bool sensor_env_bmp280_present(void) { return s_bmp280_present; }
bool sensor_env_aht20_present(void) { return s_aht20_present; }
bool sensor_env_aht20_measuring(void) { return s_aht20_measuring; }
bool sensor_env_bmp280_measuring(void) { return s_bmp280_measuring; }

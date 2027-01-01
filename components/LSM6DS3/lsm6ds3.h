#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "driver/spi_master.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LSM6DS3_WHO_AM_I_VALUE 0x69u

/* 单次连续读寄存器的最大字节数（lsm6ds3_reg_read_block 的 len 上限） */
#define LSM6DS3_MAX_REG_READ_BYTES 128u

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
 * @brief 一次批量读回的一帧数据（温度 + 陀螺仪 + 加速度，原始码值）。
 *
 * 配合 lsm6ds3_read_all() 使用：从 OUT_TEMP_L 起以一次 SPI 事务连续读取
 * 14 字节（IF_INC 自动递增），在共享总线上更省时、更稳定。
 */
typedef struct {
    int16_t temperature_raw;   /* 温度原始码，换算：25 + raw/16 (℃) */
    lsm6ds3_raw_xyz_t gyro;    /* 陀螺仪原始码 */
    lsm6ds3_raw_xyz_t accel;   /* 加速度原始码 */
} lsm6ds3_frame_t;

/**
 * @brief 加速度 / 陀螺仪 / 温度的量程与采样率配置。
 *
 * 用于 lsm6ds3_configure_custom()。各域含义与 SparkFun LSM6DS3 库中的
 * accelRange/accelSampleRate/gyroRange/gyroSampleRate 相同。
 */
typedef struct {
    bool accel_enabled;
    /* 加速度 ODR，支持: 13,26,52,104,208,416,833,1660,3330,6660,13330 Hz */
    uint16_t accel_odr_hz;
    /* 加速度量程，支持 ±2,±4,±8,±16 g */
    uint16_t accel_range_g;

    bool gyro_enabled;
    /* 陀螺仪 ODR，支持: 13,26,52,104,208,416,833,1660 Hz */
    uint16_t gyro_odr_hz;
    /* 陀螺仪量程，支持 ±125,±245,±500,±1000,±2000 dps */
    uint16_t gyro_range_dps;

    bool temperature_enabled;
    /* 加速度抗混叠带宽（CTRL1_XL 的 BW_XL[1:0]）：400/200/100/50 Hz，
       0 视作 400。对应 SparkFun SensorSettings::accelBandWidth。 */
    uint16_t accel_bw_hz;
    /* 带宽来源位（CTRL4_C 的 BW_SCAL_ODR），对应 SparkFun
       SensorSettings::accelODROff：
         false = 清 BW_SCAL_ODR，按 accel_bw_hz 取固定带宽（复位默认行为）；
         true  = 置 BW_SCAL_ODR，带宽随 ODR 自动缩放（accel_bw_hz 被硬件忽略）。*/
    bool accel_odr_off;

} lsm6ds3_config_t;

/**
 * @brief FIFO 配置。参数与 SparkFun LSM6DS3 库的 fifoBegin() 对应。
 */
typedef struct {
    bool gyro_in_fifo;      /* 陀螺仪样本是否写入 FIFO */
    uint8_t gyro_decimation;/* 用 LSM6DS3_FIFO_DEC_*(lsm6ds3_reg.h) 编码值
                               0=不入FIFO, 1..4=每1..4个样本, 5/6/7=每8/16/32个 */
    bool accel_in_fifo;     /* 加速度样本是否写入 FIFO */
    uint8_t accel_decimation;/* 同 gyro_decimation（FIFO_XL_DEC 编码） */
    uint16_t threshold;     /* 水印阈值，单位：16bit 字，0..4095。
                               建议设为整帧字数的整数倍 */
    /* FIFO 参考采样率，支持 10,25,50,100,200,400,800 Hz */
    uint16_t odr_hz;
    /* FIFO 模式：0=Bypass(关) 1=FIFO(满即停) 6=Continuous(连续覆盖) */
    uint8_t mode;
    /* 说明：仅当 gyro 与 accel 的 decimation 相同且 ODR 一致时，FIFO 内
     * 每组完整数据按 G_X,G_Y,G_Z 后接 A_X,A_Y,A_Z（各 3 字=6 字）排列；
     * decimation 不同会打乱固定帧结构，需按各自周期解帧。 */
} lsm6ds3_fifo_config_t;

/**
 * @brief 传感器 + FIFO 的一键启动配置。
 *
 * watermark_frames 要求 gyro/accel 均以相同 ODR 和 decimation 写入 FIFO，
 * 这样 FIFO 中才能按固定帧排列。当前驱动支持的固定帧为每个传感器 3 个
 * 16-bit word。
 */
typedef struct {
    lsm6ds3_config_t sensor;
    uint8_t gyro_decimation;
    uint8_t accel_decimation;
    uint16_t watermark_frames;
    uint16_t fifo_odr_hz;
    uint8_t fifo_mode;
} lsm6ds3_fifo_start_config_t;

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

/**
 * @brief 读温度原始码（换算：25 + raw/16，单位 ℃）＝ SparkFun readRawTemp()。
 */
esp_err_t lsm6ds3_read_temp_raw(
    lsm6ds3_t *dev,
    int16_t *raw
);

/** 读华氏温度 ＝ SparkFun readTempF()。 */
esp_err_t lsm6ds3_read_temperature_f(
    lsm6ds3_t *dev,
    float *temperature_f
);

/* ============================ 配置扩展 ============================ */

/**
 * @brief 用默认值填充 config（与 lsm6ds3_configure() 一致：
 *        加速度 ±2g/104Hz，陀螺仪 ±245dps/104Hz，温度开启）。
 */
void lsm6ds3_config_defaults(lsm6ds3_config_t *cfg);

/**
 * @brief 按 config 复位并配置量程 / ODR / 灵敏度。
 *
 * 行为与 lsm6ds3_configure() 一致，但量程、ODR、各通道使能可自定义。
 * 内部根据量程自动换算灵敏度，后续 lsm6ds3_read_accel() /
 * lsm6ds3_read_gyro() 会按该灵敏度输出。
 */
esp_err_t lsm6ds3_configure_custom(
    lsm6ds3_t *dev,
    const lsm6ds3_config_t *cfg
);

/**
 * @brief 按 config 计算 CTRL1_XL / CTRL2_G 的期望编码（不写寄存器）。
 *
 * 与写入路径共用同一实现（M8-1.2.2 单一来源）：lsm6ds3_configure_custom()
 * 也调用本函数取编码，杜绝「写入编码」与「读回期望」两份映射漂移。
 * accel_mg_per_lsb / gyro_mdps_per_lsb 可为 NULL（不需要灵敏度时）。
 */
esp_err_t lsm6ds3_build_ctrl12(const lsm6ds3_config_t *cfg,
                               uint8_t *ctrl1_xl, uint8_t *ctrl2_g,
                               float *accel_mg_per_lsb, float *gyro_mdps_per_lsb);

/* ============================ 批量读取 ============================ */

/**
 * @brief 单次 SPI 事务读回温度+陀螺仪+加速度原始码。
 *
 * 从 OUT_TEMP_L(0x20) 起连续读取 14 字节（依赖 IF_INC）。任一输出指针
 * 可为 NULL 以跳过该分量，但仍会完成整次读取。
 */
esp_err_t lsm6ds3_read_all(
    lsm6ds3_t *dev,
    lsm6ds3_frame_t *frame
);

/**
 * @brief 把 lsm6ds3_read_all() 读到的加速度原始码换算成 g。
 *
 * 灵敏度自动跟随量程（lsm6ds3_configure() = ±2g；lsm6ds3_configure_custom()
 * 用 cfg->accel_range_g 对应的值），所以上层不必再硬编码 0.061 mg/LSB。
 */
esp_err_t lsm6ds3_accel_from_raw(
    lsm6ds3_t *dev,
    const lsm6ds3_raw_xyz_t *raw,
    lsm6ds3_accel_t *accel
);

/**
 * @brief 把 lsm6ds3_read_all() 读到的陀螺仪原始码换算成 °/s（**不扣零偏**）。
 *
 * 灵敏度自动跟随量程（lsm6ds3_configure() = ±245dps；configure_custom 按
 * cfg->gyro_range_dps），所以上层不必再硬编码 8.75 mdps/LSB。
 * 想要已扣零偏的角速度：再调 lsm6ds3_gyro_apply_bias()，或直接调
 * lsm6ds3_read_gyro_calibrated()。
 */
esp_err_t lsm6ds3_gyro_from_raw(
    lsm6ds3_t *dev,
    const lsm6ds3_raw_xyz_t *raw,
    lsm6ds3_gyro_t *gyro
);

/**
 * @brief 单个加速度原始码 → g（灵敏度自动跟随量程）＝ SparkFun calcAccel()。
 *        纯换算，不访问总线；dev 为 NULL 时返回 0.0f。
 */
float lsm6ds3_accel_raw_to_g(const lsm6ds3_t *dev, int16_t raw);

/**
 * @brief 单个陀螺仪原始码 → °/s（**不扣零偏**）＝ SparkFun calcGyro()。
 *        需要已扣零偏的值时用 lsm6ds3_gyro_apply_bias()。dev 为 NULL 时返回 0.0f。
 */
float lsm6ds3_gyro_raw_to_dps(const lsm6ds3_t *dev, int16_t raw);

/* ============================ 陀螺仪零偏校准 ============================ */

/** 校准参数默认值（与 lsm6ds3_configure() 的 ±245dps/104Hz 搭配实测可用）。 */
#define LSM6DS3_GYRO_CALIB_DEFAULT_WARMUP_MS 200u
#define LSM6DS3_GYRO_CALIB_DEFAULT_SAMPLES 30u
#define LSM6DS3_GYRO_CALIB_DEFAULT_INTERVAL_MS 10u
#define LSM6DS3_GYRO_CALIB_DEFAULT_MAX_BIAS_DPS 3.0f

/**
 * @brief 陀螺仪零偏校准参数（lsm6ds3_calibrate_gyro 用）。
 *
 * 各字段为 0（或 max_bias_dps <= 0）时回落到上面的默认值；
 * warmup_ms = 0 表示不预热（默认 200ms：跳过陀螺上电瞬态）。
 */
typedef struct {
    uint16_t warmup_ms;   /* 采样前的预热延时，默认 200 */
    uint16_t samples;     /* 采样个数，默认 30 */
    uint16_t interval_ms; /* 相邻样本间隔，默认 10（100Hz tick 下最小 1 tick） */
    float max_bias_dps;   /* 单轴限幅，默认 3.0；超限判为"设备在动" */
    /* 进度回调（可 NULL）：pct 从 0 到 100，只在百分比变化时回调 */
    void (*progress)(uint8_t pct, void *ctx);
    void *progress_ctx;
} lsm6ds3_gyro_calib_cfg_t;

/** 校准结果：零偏（°/s）+ 实际参与平均的有效样本数 */
typedef struct {
    float x_dps;
    float y_dps;
    float z_dps;
    uint16_t samples_used;
} lsm6ds3_gyro_bias_t;

/** 用默认值填充 cfg（预热 200ms / 30 样本 / 10ms / 3dps / 无回调）。 */
void lsm6ds3_gyro_calib_defaults(lsm6ds3_gyro_calib_cfg_t *cfg);

/**
 * @brief 陀螺仪零偏静止校准（调用期间设备必须静止）。
 *
 * 流程：预热 warmup_ms → 采 samples 个 lsm6ds3_read_gyro() 样本求平均 →
 * 单轴限幅检查。成功时把结果写入 dev（等同再调一次 lsm6ds3_gyro_bias_set），
 * 之后 lsm6ds3_gyro_apply_bias() / lsm6ds3_read_gyro_calibrated() 自动扣零偏。
 *
 * @param dev       设备句柄
 * @param cfg       参数；NULL = 全默认
 * @param out_bias  输出零偏；NULL = 只写入 dev
 * @return ESP_OK                  校准成功（零偏已写入 dev）
 *         ESP_ERR_TIMEOUT         有效样本 ≤ samples/2（总线读失败太多）
 *         ESP_ERR_INVALID_STATE   任一分量超过 max_bias_dps（疑似在校准时被移动）
 *         ESP_ERR_INVALID_ARG     dev 为 NULL
 *
 * 注意：状态化副作用只有"写入 dev"，调用点仍可用返回码决定是否提示用户。
 */
esp_err_t lsm6ds3_calibrate_gyro(
    lsm6ds3_t *dev,
    const lsm6ds3_gyro_calib_cfg_t *cfg,
    lsm6ds3_gyro_bias_t *out_bias
);

/** 直接写入零偏并置 gyro_calibrated=true（不重新采样）。 */
esp_err_t lsm6ds3_gyro_bias_set(
    lsm6ds3_t *dev,
    const lsm6ds3_gyro_bias_t *bias
);

/** 读回当前零偏；未校准时返回全 0 与 samples_used = 0。 */
esp_err_t lsm6ds3_gyro_bias_get(
    const lsm6ds3_t *dev,
    lsm6ds3_gyro_bias_t *out_bias
);

/** 是否已完成校准（含 lsm6ds3_gyro_bias_set() 手动写入）。 */
bool lsm6ds3_gyro_is_calibrated(const lsm6ds3_t *dev);

/** 用当前零偏就地修正一组角速度；未校准时原样返回。 */
esp_err_t lsm6ds3_gyro_apply_bias(
    const lsm6ds3_t *dev,
    lsm6ds3_gyro_t *gyro
);

/** 读一次陀螺仪并扣掉零偏（未校准时等价于 lsm6ds3_read_gyro()）。 */
esp_err_t lsm6ds3_read_gyro_calibrated(
    lsm6ds3_t *dev,
    lsm6ds3_gyro_t *gyro
);

/* ============================ 寄存器直通 ============================ */

/** 单字节读寄存器 */
esp_err_t lsm6ds3_reg_read(lsm6ds3_t *dev, uint8_t reg, uint8_t *value);

/** 单字节写寄存器 */
esp_err_t lsm6ds3_reg_write(lsm6ds3_t *dev, uint8_t reg, uint8_t value);

/** 读-改-写：把 reg 中由 mask 覆盖的位替换为 value 对应位。 */
esp_err_t lsm6ds3_reg_modify(
    lsm6ds3_t *dev,
    uint8_t reg,
    uint8_t mask,
    uint8_t value
);

/**
 * @brief 连续读 len 字节（依赖 CTRL3_C 的 IF_INC 自动递增）
 *        ＝ SparkFun readRegisterRegion()。
 *        len 上限 LSM6DS3_MAX_REG_READ_BYTES(128)，且不可跨页读取。
 */
esp_err_t lsm6ds3_reg_read_block(
    lsm6ds3_t *dev,
    uint8_t reg,
    uint8_t *buf,
    uint16_t len
);

/** 读 16bit 有符号寄存器对（低地址 = LSB，小端）＝ SparkFun readRegisterInt16()。 */
esp_err_t lsm6ds3_reg_read_i16(lsm6ds3_t *dev, uint8_t reg, int16_t *value);

/** 读 16bit 无符号寄存器对（低地址 = LSB，小端）。 */
esp_err_t lsm6ds3_reg_read_u16(lsm6ds3_t *dev, uint8_t reg, uint16_t *value);

/* ============================ 页切换 ============================ */

/** LSM6DS3 的两套寄存器页。 */
typedef enum {
    LSM6DS3_PAGE_MAIN = 0,     /* 主页面：CTRLx / OUTx / FIFO（复位默认） */
    LSM6DS3_PAGE_EMBEDDED = 1, /* 嵌入式页：写 FUNC_CFG_ACCESS 后可见 */
} lsm6ds3_page_t;

/**
 * @brief 切换寄存器页（写 FUNC_CFG_ACCESS(0x01)）。
 *
 * ⚠ 切页期间禁止访问另一页的寄存器，用完必须切回 LSM6DS3_PAGE_MAIN；
 *   否则后续所有配置/读数都会落到错误的页面。
 */
esp_err_t lsm6ds3_page_set(lsm6ds3_t *dev, lsm6ds3_page_t page);

/** 切到嵌入式页 ＝ SparkFun embeddedPage()。 */
esp_err_t lsm6ds3_embedded_page(lsm6ds3_t *dev);

/** 切回主页面 ＝ SparkFun basePage()。 */
esp_err_t lsm6ds3_base_page(lsm6ds3_t *dev);

/* ============================ FIFO ============================ */

/** 按配置开启 FIFO（复制 SparkFun fifoBegin 的寄存器写入流程）。 */
esp_err_t lsm6ds3_fifo_configure(
    lsm6ds3_t *dev,
    const lsm6ds3_fifo_config_t *cfg
);

/** 用默认传感器/FIFO参数启动 FIFO，watermark_frames 为完整帧数量。 */
esp_err_t lsm6ds3_fifo_start_default(
    lsm6ds3_t *dev,
    uint16_t watermark_frames
);

/** 配置传感器、FIFO，并将 FIFO watermark 路由到 INT1。 */
esp_err_t lsm6ds3_fifo_start(
    lsm6ds3_t *dev,
    const lsm6ds3_fifo_start_config_t *cfg
);

/**
 * @brief 读取 FIFO 状态。
 *
 * *status 低 8 位 = FIFO_STATUS1，高 8 位 = FIFO_STATUS2。
 * 常用：水位 WTM = status & 0x8000；非空可读 = (status & 0x1000)==0。
 */
esp_err_t lsm6ds3_fifo_status(lsm6ds3_t *dev, uint16_t *status);

/** FIFO 内当前字数（0..4095）。 */
esp_err_t lsm6ds3_fifo_level(lsm6ds3_t *dev, uint16_t *words);

/** 读出一个 16bit FIFO 字并前移（每读一次推进一个数据字）。 */
esp_err_t lsm6ds3_fifo_read_word(lsm6ds3_t *dev, int16_t *word);

/** 连续读 words 个 FIFO 字（内部按字分多次事务读取）。 */
esp_err_t lsm6ds3_fifo_read_block(
    lsm6ds3_t *dev,
    int16_t *buf,
    uint16_t words
);

/**
 * 批量读取完整 FIFO 帧。内部按有限大小 SPI burst 分块，避免大栈缓冲。
 * frame_words 当前应为 3（仅加速度/陀螺仪）或 6（两者）。
 */
esp_err_t lsm6ds3_fifo_read_frames(
    lsm6ds3_t *dev,
    int16_t *buf,
    uint16_t frame_words,
    uint16_t frames
);

/** 排空 FIFO 直到为空。 */
esp_err_t lsm6ds3_fifo_clear(lsm6ds3_t *dev);

/** 关闭 FIFO（FIFO_CTRL5 = 0，Bypass 模式）。 */
esp_err_t lsm6ds3_fifo_disable(lsm6ds3_t *dev);

/* ============================ 嵌入式功能与中断 ============================ */

/**
 * @brief 使能自由落体检测并（可选）路由到 INT1。
 *
 * 寄存器写入复制 SparkFun InterruptFreeFallConfig 示例（已验证）：
 * FREE_FALL=0x33、WAKE_UP_DUR=0、TAP_CFG1 置 LIR、MD1_CFG 置 FF 位。
 * 检测：读 WAKE_UP_SRC 的 FF_IA 位(0x20)。要求加速度 ODR ≥ 104Hz。
 */
esp_err_t lsm6ds3_enable_free_fall(lsm6ds3_t *dev, bool route_int1);

/** 唤醒检测：MD1_CFG 置 WU 位，WAKE_UP_THS 设置 WK_THS。读 WAKE_UP_SRC 的 WU_IA。 */
esp_err_t lsm6ds3_enable_wake_up(lsm6ds3_t *dev, bool route_int1, uint8_t wk_ths);

/** 6D 朝向检测：TAP_THS_6D 置 SIXD_THS，MD1_CFG 置 6D 位。读 D6D_SRC。 */
esp_err_t lsm6ds3_enable_6d(lsm6ds3_t *dev, bool route_int1, uint8_t sixd_ths);

/**
 * @brief 使能单/双击检测并路由到 INT1。
 *
 * 寄存器写入复制 SparkFun InterruptHWTapConfig 示例：TAP_CFG1 使能 X/Y/Z
 * 轴、TAP_THS_6D、INT_DUR2=0x7F、WAKE_UP_THS 置 SINGLE_DOUBLE_TAP、
 * MD1_CFG 置 TAP|SINGLE_TAP。读 TAP_SRC。注意与 wake_up/计步共用
 * WAKE_UP_THS/TAP_CFG1，请勿同时开启。
 */
esp_err_t lsm6ds3_enable_single_double_tap(lsm6ds3_t *dev, bool route_int1);

/**
 * @brief 使能计步器并（可选）路由 step-detect 到 INT1。
 *
 * 寄存器写入复制 SparkFun Pedometer 示例：强制加速度 ODR=26Hz/±2g、
 * CTRL10_C=0x3E、TAP_CFG1 置 PEDO_EN、INT1_CTRL 置 STEP_DETECTOR。
 * 读 STEP_COUNTER 获取步数，需约 7 个规则步后开始计数。
 */
esp_err_t lsm6ds3_enable_pedometer(lsm6ds3_t *dev, bool route_int1);

/** 读 STATUS_REG(0x1E)，含 DRDY 等标志。 */
esp_err_t lsm6ds3_read_status(lsm6ds3_t *dev, uint8_t *status);
/** 读 WAKE_UP_SRC(0x1B)。 */
esp_err_t lsm6ds3_read_wake_up_src(lsm6ds3_t *dev, uint8_t *src);
/** 读 TAP_SRC(0x1C)。 */
esp_err_t lsm6ds3_read_tap_src(lsm6ds3_t *dev, uint8_t *src);
/** 读 D6D_SRC(0x1D)。 */
esp_err_t lsm6ds3_read_d6d_src(lsm6ds3_t *dev, uint8_t *src);
/** 读 FUNC_SRC(0x53)。 */
esp_err_t lsm6ds3_read_func_src(lsm6ds3_t *dev, uint8_t *src);
/** 读 STEP_COUNTER（16bit 步数）。 */
esp_err_t lsm6ds3_read_step_counter(lsm6ds3_t *dev, uint16_t *steps);

#ifdef __cplusplus
}
#endif
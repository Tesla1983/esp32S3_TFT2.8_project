#include "lsm6ds3.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define LSM6DS3_REG_WHO_AM_I       0x0Fu
#define LSM6DS3_REG_CTRL1_XL       0x10u
#define LSM6DS3_REG_CTRL2_G        0x11u
#define LSM6DS3_REG_CTRL3_C        0x12u
#define LSM6DS3_REG_OUT_TEMP_L     0x20u
#define LSM6DS3_REG_OUTX_L_G       0x22u
#define LSM6DS3_REG_OUTX_L_XL      0x28u

#define LSM6DS3_CTRL3_SW_RESET     0x01u
#define LSM6DS3_CTRL3_BDU          0x40u
#define LSM6DS3_CTRL3_IF_INC       0x04u

/*
 * 加速度：
 * ODR = 104 Hz
 * FS  = ±2 g
 * BW  = 400 Hz
 */
#define LSM6DS3_CTRL1_XL_104HZ_2G  0x40u

/*
 * 陀螺仪：
 * ODR = 104 Hz
 * FS  = ±245 dps
 */
#define LSM6DS3_CTRL2_G_104HZ_245DPS 0x40u

struct lsm6ds3_dev_t {
    spi_device_handle_t spi;
};

static esp_err_t lsm6ds3_write_reg(
    lsm6ds3_t *dev,
    uint8_t reg,
    uint8_t value
)
{
    if (dev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t tx[2] = {
        reg & 0x7Fu,
        value
    };

    spi_transaction_t t = {
        .flags = 0,
        .length = 16,
        .tx_buffer = tx,
        .rx_buffer = NULL,
    };

    return spi_device_transmit(dev->spi, &t);
}

static esp_err_t lsm6ds3_read_regs(
    lsm6ds3_t *dev,
    uint8_t reg,
    uint8_t *data,
    size_t len
)
{
    if (dev == NULL ||
        data == NULL ||
        len == 0 ||
        len > 64) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t tx[65] = {0};
    uint8_t rx[65] = {0};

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

static esp_err_t lsm6ds3_read_reg(
    lsm6ds3_t *dev,
    uint8_t reg,
    uint8_t *value
)
{
    return lsm6ds3_read_regs(dev, reg, value, 1);
}

static int16_t le_i16(const uint8_t *p)
{
    return (int16_t)(
        (uint16_t)p[0] |
        ((uint16_t)p[1] << 8)
    );
}

esp_err_t lsm6ds3_init(
    spi_host_device_t host_id,
    int cs_gpio,
    lsm6ds3_t **out_dev
)
{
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

    esp_err_t ret = spi_bus_add_device(
        host_id,
        &dev_cfg,
        &dev->spi
    );

    if (ret != ESP_OK) {
        free(dev);
        return ret;
    }

    *out_dev = dev;

    return ESP_OK;
}

esp_err_t lsm6ds3_deinit(lsm6ds3_t *dev)
{
    if (dev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = spi_bus_remove_device(dev->spi);

    if (ret == ESP_OK) {
        free(dev);
    }

    return ret;
}

esp_err_t lsm6ds3_read_who_am_i(
    lsm6ds3_t *dev,
    uint8_t *id
)
{
    if (id == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return lsm6ds3_read_reg(
        dev,
        LSM6DS3_REG_WHO_AM_I,
        id
    );
}

esp_err_t lsm6ds3_configure(lsm6ds3_t *dev)
{
    if (dev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t who = 0;

    esp_err_t ret = lsm6ds3_read_who_am_i(
        dev,
        &who
    );

    if (ret != ESP_OK) {
        return ret;
    }

    if (who != LSM6DS3_WHO_AM_I_VALUE) {
        return ESP_ERR_NOT_FOUND;
    }

    /*
     * 软件复位
     */
    ret = lsm6ds3_write_reg(
        dev,
        LSM6DS3_REG_CTRL3_C,
        LSM6DS3_CTRL3_SW_RESET
    );

    if (ret != ESP_OK) {
        return ret;
    }

    vTaskDelay(pdMS_TO_TICKS(10));

    /*
     * BDU = 1
     * IF_INC = 1
     */
    ret = lsm6ds3_write_reg(
        dev,
        LSM6DS3_REG_CTRL3_C,
        LSM6DS3_CTRL3_BDU |
        LSM6DS3_CTRL3_IF_INC
    );

    if (ret != ESP_OK) {
        return ret;
    }

    /*
     * 加速度：
     * 104 Hz
     * ±2 g
     */
    ret = lsm6ds3_write_reg(
        dev,
        LSM6DS3_REG_CTRL1_XL,
        LSM6DS3_CTRL1_XL_104HZ_2G
    );

    if (ret != ESP_OK) {
        return ret;
    }

    /*
     * 陀螺仪：
     * 104 Hz
     * ±245 dps
     */
    ret = lsm6ds3_write_reg(
        dev,
        LSM6DS3_REG_CTRL2_G,
        LSM6DS3_CTRL2_G_104HZ_245DPS
    );

    if (ret != ESP_OK) {
        return ret;
    }

    vTaskDelay(pdMS_TO_TICKS(20));

    return ESP_OK;
}

esp_err_t lsm6ds3_read_accel_raw(
    lsm6ds3_t *dev,
    lsm6ds3_raw_xyz_t *raw
)
{
    if (raw == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t buf[6];

    esp_err_t ret = lsm6ds3_read_regs(
        dev,
        LSM6DS3_REG_OUTX_L_XL,
        buf,
        sizeof(buf)
    );

    if (ret != ESP_OK) {
        return ret;
    }

    raw->x = le_i16(&buf[0]);
    raw->y = le_i16(&buf[2]);
    raw->z = le_i16(&buf[4]);

    return ESP_OK;
}

esp_err_t lsm6ds3_read_gyro_raw(
    lsm6ds3_t *dev,
    lsm6ds3_raw_xyz_t *raw
)
{
    if (raw == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t buf[6];

    esp_err_t ret = lsm6ds3_read_regs(
        dev,
        LSM6DS3_REG_OUTX_L_G,
        buf,
        sizeof(buf)
    );

    if (ret != ESP_OK) {
        return ret;
    }

    raw->x = le_i16(&buf[0]);
    raw->y = le_i16(&buf[2]);
    raw->z = le_i16(&buf[4]);

    return ESP_OK;
}

esp_err_t lsm6ds3_read_accel(
    lsm6ds3_t *dev,
    lsm6ds3_accel_t *accel
)
{
    if (accel == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    lsm6ds3_raw_xyz_t raw;

    esp_err_t ret =
        lsm6ds3_read_accel_raw(dev, &raw);

    if (ret != ESP_OK) {
        return ret;
    }

    /*
     * ±2g：
     * 0.061 mg/LSB
     * = 0.000061 g/LSB
     */
    const float sensitivity =
        0.000061f;

    accel->x_g = raw.x * sensitivity;
    accel->y_g = raw.y * sensitivity;
    accel->z_g = raw.z * sensitivity;

    return ESP_OK;
}

esp_err_t lsm6ds3_read_gyro(
    lsm6ds3_t *dev,
    lsm6ds3_gyro_t *gyro
)
{
    if (gyro == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    lsm6ds3_raw_xyz_t raw;

    esp_err_t ret =
        lsm6ds3_read_gyro_raw(dev, &raw);

    if (ret != ESP_OK) {
        return ret;
    }

    /*
     * ±245 dps：
     * 8.75 mdps/LSB
     * = 0.00875 dps/LSB
     */
    const float sensitivity =
        0.00875f;

    gyro->x_dps = raw.x * sensitivity;
    gyro->y_dps = raw.y * sensitivity;
    gyro->z_dps = raw.z * sensitivity;

    return ESP_OK;
}

esp_err_t lsm6ds3_read_temperature(
    lsm6ds3_t *dev,
    float *temperature_c
)
{
    if (temperature_c == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t buf[2];

    esp_err_t ret =
        lsm6ds3_read_regs(
            dev,
            LSM6DS3_REG_OUT_TEMP_L,
            buf,
            sizeof(buf)
        );

    if (ret != ESP_OK) {
        return ret;
    }

    int16_t raw = le_i16(buf);

    /*
     * LSM6DS3：
     * 25°C + raw / 16
     */
    *temperature_c =
        25.0f +
        ((float)raw / 16.0f);

    return ESP_OK;
}
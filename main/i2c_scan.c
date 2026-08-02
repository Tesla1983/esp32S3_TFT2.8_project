#include "i2c_scan.h"
#include "aht20.h"
#include "esp_log.h"

static const char *TAG = "I2C_SCAN";

uint8_t i2c_scan_bus(i2c_bus_handle_t bus, uint8_t *out_addrs, uint8_t max_addrs)
{
    uint8_t found[I2C_SCAN_MAX_ADDRS] = {0};
    uint8_t count = i2c_bus_scan(bus, found, sizeof(found));

    ESP_LOGI(TAG, "scan: found %d device(s)", count);
    for (uint8_t i = 0; i < count; i++) {
        ESP_LOGI(TAG, "  -> 0x%02X", found[i]);
    }
    if (count == 0) {
        ESP_LOGW(TAG, "I2C 总线上未发现任何设备，请检查 SCL/SDA 接线和传感器供电");
    }

    if (out_addrs != NULL && max_addrs > 0) {
        uint8_t n = count < max_addrs ? count : max_addrs;
        for (uint8_t i = 0; i < n; i++) {
            out_addrs[i] = found[i];
        }
    }
    return count;
}

uint8_t i2c_scan_find_aht20(const uint8_t *addrs, uint8_t count)
{
    if (addrs == NULL) {
        return 0x00;
    }
    for (uint8_t i = 0; i < count; i++) {
        if (addrs[i] == AHT20_ADDRRES_0 || addrs[i] == AHT20_ADDRESS_1) {
            return addrs[i];
        }
    }
    return 0x00;
}
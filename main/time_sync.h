/**
 * @file time_sync.h
 * @brief 阿里云 NTP 取时（esp_netif_sntp 封装）：北京时间 CST-8、24 小时制
 *
 * 说明：
 *   - 用 ESP-IDF 内置的 esp_netif_sntp（lwIP SNTP），不引入额外依赖；
 *   - 服务器：ntp.aliyun.com（主）+ ntp1.aliyun.com + cn.pool.ntp.org（备），
 *     数量受 CONFIG_LWIP_SNTP_MAX_SERVERS(本工程 = 3) 限制；
 *   - 时区在 time_sync_start() 里设成 "CST-8"（中国无夏令时，固定 UTC+8），
 *     之后 localtime_r() 直接得到北京时间；
 *   - 必须在 WiFi STA 拿到 IP（DNS 可用）之后调用，否则同步会超时；
 *   - 本工程已关闭 SNTP 启动随机延迟，第一个请求在 start 后立即发出。
 */
#ifndef TIME_SYNC_H
#define TIME_SYNC_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 SNTP 服务（设置时区 + 装载服务器列表），幂等
 * @return ESP_OK 成功；其他为 esp_netif_sntp_init() 的失败码
 */
esp_err_t time_sync_start(void);

/**
 * @brief 阻塞等待首次同步完成（在 wifi_task 里调用，不要放在 50ms 节拍里）
 * @param timeout_ms 超时毫秒数（内部封顶 10000）
 * @return ESP_OK 已同步；ESP_TIMEOUT 超时；ESP_ERR_INVALID_STATE 尚未 start
 */
esp_err_t time_sync_wait(uint32_t timeout_ms);

/** @return true = 系统时间已是真实时间（可放心显示；false 时显示 --:--） */
bool time_sync_valid(void);

/**
 * @brief 只应用时区（CST-8），不启动 SNTP；建议在 app_main 最前面调用
 *
 * 数字复位不会清掉 RTC/系统时间（上电后 time() 可能直接是上次同步过的时间），
 * 但时区是进程级状态、复位后要重新设置；不提前设置的话，开机最初几十毫秒
 * 会把保留的时间按 UTC 显示（差 8 小时）。
 */
void time_sync_apply_tz(void);

/**
 * @brief 取北京时间（24 小时制）
 * @param hour   [out] 0..23
 * @param minute [out] 0..59
 * @return true 取到有效时间；false 未同步（调用方显示 --:--）
 */
bool time_sync_get_hhmm(uint8_t *hour, uint8_t *minute);

#ifdef __cplusplus
}
#endif

#endif /* TIME_SYNC_H */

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

/**
 * @brief 同 time_sync_wait()，但把等待切成 slice_ms 的片，每片调用一次
 *        feed_cb —— 用于本任务已订阅 TWDT 的场景。
 *
 * 背景：time_sync_wait() 内部是 esp_netif_sntp_sync_wait()，最长会一口气
 * 阻塞整个 timeout_ms（本工程 5s），等于 TWDT 超时值 ⇒ 会误报。
 * 本函数改为轮询 time_sync_valid()，每片只等 slice_ms（建议 ≤ 500ms，
 * 相对 5s 超时留 ≥10 倍余量），片间喂狗。
 *
 * @param timeout_ms 总超时（封顶 TIME_SYNC_WAIT_MAX_MS）
 * @param slice_ms   单片等待时长；≤0 时按 500ms 处理
 * @param feed_cb    每片调用一次的喂狗回调（可为 NULL，表示不喂）
 * @return ESP_OK 已同步；ESP_TIMEOUT 超时；ESP_ERR_INVALID_STATE 尚未 start
 */
esp_err_t time_sync_wait_feeding(uint32_t timeout_ms, uint32_t slice_ms,
                                 void (*feed_cb)(void));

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

/**
 * @brief 取北京时间的年月日 + 星期（供桌面时钟的中文日期行使用）
 * @param year    [out] 公历年（如 2026）
 * @param month   [out] 1..12
 * @param day     [out] 1..31
 * @param weekday [out] 0..6，0 = 星期日（与 struct tm 的 tm_wday 一致，
 *                      调用方用「星期日一二三四五六」索引即可）
 * @return true 取到有效时间；false 未同步（调用方显示占位符）
 *
 * 与 time_sync_get_hhmm() 共用同一套"是否已授时"判据，两者不会一个有效一个无效。
 */
bool time_sync_get_ymd(uint16_t *year, uint8_t *month, uint8_t *day,
                       uint8_t *weekday);

/**
 * @brief 取北京时间的时分秒（供 ② 页时钟的"冒号每秒闪烁"使用）
 * @param hour   [out] 0..23
 * @param minute [out] 0..59
 * @param second [out] 0..59
 * @return true 取到有效时间；false 未同步
 *
 * 与 time_sync_get_hhmm() 共用同一套"是否已授时"判据（now < MIN_VALID_EPOCH
 * 即判未同步），因此 time_valid 在各接口之间恒定一致。
 *
 * 为什么单独开一个接口而不复用 get_hhmm：② 页需要**秒**来驱动 1Hz 冒号闪烁，
 * 而 get_hhmm 故意不外传秒（避免调用方误把秒当成时序依据）。语义分离，
 * 两个接口各司其职。
 *
 * ⚠️ 调用频率：本函数每次都要 time(NULL) + localtime_r()（约 1~2 µs 量级），
 *    应只在秒级节拍里调用（本工程 = 主循环每 20 拍 / 1 Hz），
 *    **不要**放进 50ms 的显示刷新路径。
 */
bool time_sync_get_hms(uint8_t *hour, uint8_t *minute, uint8_t *second);

#ifdef __cplusplus
}
#endif

#endif /* TIME_SYNC_H */

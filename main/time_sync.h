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
 * 🔴 判据是 time_sync_valid()（= "时间**能不能拿来显示**"），不是"本次是否
 *    真的联网取过时"。因为 RTC 计时器跨**复位**保留（见 time_sync_valid 的
 *    说明），复位后本函数常常在 10ms 内就返回 —— 这是**刻意的**：启动不该
 *    为了等 NTP 而拖慢。需要"确实等到一次网络校时"的调用方请用
 *    time_sync_wait_net_sync()。
 *
 * @param timeout_ms 总超时（封顶 TIME_SYNC_WAIT_MAX_MS）
 * @param slice_ms   单片等待时长；≤0 时按 500ms 处理
 * @param feed_cb    每片调用一次的喂狗回调（可为 NULL，表示不喂）
 * @return ESP_OK 时间可用；ESP_TIMEOUT 超时；ESP_ERR_INVALID_STATE 尚未 start
 */
esp_err_t time_sync_wait_feeding(uint32_t timeout_ms, uint32_t slice_ms,
                                 void (*feed_cb)(void));

/**
 * @return true = 系统时间已是真实时间（可放心显示；false 时显示 --:--）
 *
 * ⚠️ 语义边界（本项目踩过）：本函数回答的是"**时间能不能拿来显示**"，而
 *    **不是**"本次启动是否与网络校过时"。RTC 计时器跨芯片复位保留
 *    （官方 System Time 文档：RTC timer "can also persist time keeping
 *    across any resets, with the exception of power-on resets"），且本工程
 *    CONFIG_ESP_TIME_FUNCS_USE_RTC_TIMER=y ⇒ 时间基准写在 RTC_STORE 寄存器
 *    ⇒ 复位后 time() 直接是上次的墙上时间 ⇒ 本函数**恒为真**。
 *
 *    凡需要"本次真的联网取过时"的判据（引导结论行、HB_WIFI_LINK 心跳关口），
 *    必须用 time_sync_synced_this_boot()，否则会得到假绿灯。
 */
bool time_sync_valid(void);

/**
 * @brief 本次启动是否**真的**与网络校过时（收到过 SNTP 响应）
 *
 * 与 time_sync_valid() 的分工（🔴 两者不可互相替代）：
 *   · time_sync_valid()            —— "时间能不能显示"（含 RTC 跨复位保留值）
 *   · time_sync_synced_this_boot() —— "本次启动是否真的联网取过时"
 *
 * 为什么必须分开：复位后 time_sync_valid() 恒为真。若拿它当"已网络校时"用，
 * 会在 NTP **实际不可达**时打出"同步完成"的假绿灯，并让 L3 心跳关口
 * （HB_WIFI_LINK）彻底失去意义 —— 那就是本项目最警惕的"假活"：屏上时间在
 * 慢慢漂（RTC 时钟源是内部 RC 振荡器，官方明确说会随温度漂移），而看门狗
 * 认为一切正常。
 *
 * WiFi 重连（重新拿到 IP）后本标记会被 time_sync_restart() 复位：IP / DNS /
 * 链路都可能变了，上一次校时的结论不再能代表当前链路。调用点只有一处
 * （`main.c` 稳态循环里的"连接代次"边沿检测），见 time_sync_restart() 的说明。
 */
bool time_sync_synced_this_boot(void);

/**
 * @brief 等"本次启动已与网络校时"完成（分片等待 + 片间喂狗）
 *
 * 与 time_sync_wait_feeding() 的区别只有一处，但很关键：后者只要"时间可用"
 * 就立刻返回（复位后 10ms 即返回，**不等网络**）；本函数必须真的等到
 * SNTP 响应（time_sync_synced_this_boot() 变真），等到超时为止。
 *
 * 适用场景：确实想要一次网络同步的路径 —— 引导期冷启动取时、开机补授时、
 * WiFi 重连后重新校时。**不要**用在需要快速启动的地方。
 *
 * @param timeout_ms 总超时（封顶 TIME_SYNC_WAIT_MAX_MS）
 * @param slice_ms   单片等待时长；0 时按 500ms 处理
 * @param feed_cb    每片调用一次的喂狗回调（可为 NULL）
 * @return ESP_OK 本次已与网络校时；ESP_ERR_TIMEOUT 超时（时间仍可用，只是
 *         来自 RTC 保留值或尚未取到）；ESP_ERR_INVALID_STATE 尚未 start
 */
esp_err_t time_sync_wait_net_sync(uint32_t timeout_ms, uint32_t slice_ms,
                                  void (*feed_cb)(void));

/**
 * @brief 重新发起一次 NTP 校时：复位"本次已校时"标记 + 立即重发一次请求
 *
 * 做两件事：
 *   1) 复位"本次已网络校时"标记（**只动这个标记**，不动 s_synced/系统时间
 *      ⇒ time_sync_valid() 不受影响，屏上时间照常显示，不会闪回 --:--）；
 *   2) 按**官方 restart 语义**立即重发请求：esp_netif_sntp_start()，其头文件
 *      写明 "Start SNTP service ... or restart it if already started"，内部
 *      是 sntp_stop() + sntp_init()，而 lwIP 的 sntp_init() 会立刻发出第一个
 *      请求（本工程已关 SNTP_STARTUP_DELAY，无随机等待）。
 *
 * 为什么必须用本函数而不是再调一次 time_sync_start()：后者是**幂等**的
 * （`if (s_started) return ESP_OK;`），第二次调用什么也不做。
 *
 * 唯一调用场景：**WiFi 断线重连拿到新 IP 之后** —— IP / DNS / 链路都可能变了；
 * 而且 lwIP 在**成功**收到响应后，下一次轮询要等 CONFIG_LWIP_SNTP_UPDATE_DELAY
 * （本工程 3600000 ms，即 1 小时）⇒ 断线超过 1 小时再重连，时间最长要 1 小时
 * 才被校正。
 *
 * 🔴 **不要**用它做周期性重试。实测教训（本工程踩过）：lwIP 自己的重试节奏是
 *    SNTP_RETRY_TIMEOUT = 15s 一次（见 `sntp.c`），而本函数内部的 sntp_stop()
 *    会 `sys_untimeout(sntp_request)` —— 把 lwIP 已排好的重试**取消并重新计时**。
 *    曾在"开机补授时"里每 10s 调一次本函数，等于把 lwIP 的 15s 等待反复清零，
 *    实测成功时刻从 20.9s 被推到 30.9s（迟 10s）。周期重试请用
 *    time_sync_wait_net_sync()（只等，不干扰 lwIP）。
 *
 * 注意：esp_netif_sntp_start() 内部走 esp_netif_tcpip_exec()（同步等 tcpip
 * 线程执行完），耗时微秒级，可在已订阅 TWDT 的任务里调用。
 *
 * @return ESP_OK 已发起；其他 = 底层失败码（调用方按"本次没补成"处理即可，
 *         不影响时间显示）
 */
esp_err_t time_sync_restart(void);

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

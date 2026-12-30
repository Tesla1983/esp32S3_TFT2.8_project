#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ══════════════════════════════════════════════════════════════════════════
   P1-5「R7 重连演练」开关（故障注入，默认 0 = 不参与编译）
   ══════════════════════════════════════════════════════════════════════════

   与 `main.c` 里的 `APP_TWDT_STARVE_DRILL` 是同一套**故障注入**方法论：
   默认关闭、验收后必须改回 0、最终固件里不得存在演练路径。

   取值：
     0 = 关闭
     1 = 开机 30s 后调用一次 `wifi_drill_force_drop()`（强制断开，
         验证「断开 → 退避 → 重连成功 → 退避归零」这条恢复路径）
     2 = `wifi_init()` 用一个**不存在的 SSID** 启动（验证退避逐级升级
         500/1000/2000/4000/8000/16000/30000 ms 与日志节流；
         因为永远连不上，连续失败次数会持续增长）

   ⚠️ 这个宏定义在**头文件**里（而不是 wifi.c 或 main.c），是刻意的：
      实现侧（wifi.c 的 `wifi_drill_force_drop`）与触发侧（main.c 的调用点）
      必须共用同一份真相，否则两处各写一个值会悄悄漂移。
      本工程其余演练开关都在 main.c，仅因为它们的实现也全在 main.c。 */
#define WIFI_RECONNECT_DRILL 0

/* ══════════════════════════════════════════════════════════════════════════
   跨任务命令回执压测开关（2026-12-30 二次审计 P2-1 验证用；测试注入）
   ══════════════════════════════════════════════════════════════════════════

   背景：wifi_disconnect()/wifi_reconnect() 的跨任务命令通道（入队 + req_id
   回执匹配 + 超时后旧回执丢弃）在正式固件里没有非所有者调用方，板测从未
   覆盖过这条路径。本开关打开时，wifi_init() 末尾起一个临时任务（非状态
   所有者）自动执行以下压测并在串口打印 `WIFI_CMD_DRILL RESULT PASS/FAIL`：

     阶段 1a：注入所有者延迟 1.2s，使跨任务 disconnect() 超过 1s 调用超时；
              等迟到回执进入回执队列后调用 reconnect()，验证"入队前 drain"
              丢弃旧回执（stale_drained ≥ 1），本次调用拿到自己的回执。
     阶段 1b：再次注入延迟并立即发起两条命令，验证"等待本人回执"循环里
              按 req_id 不匹配丢弃旧回执（stale_skipped ≥ 1），后一条命令
              仍拿到自己的回执。
     阶段 2 ：2 个并发任务各 60 次跨任务 disconnect()（锁竞争 + 回执匹配）。
     阶段 3 ：3 轮跨任务 disconnect()→reconnect()，验证最终恢复 CONNECTED
              且拿到 IP。
     收尾   ：核对计数不变量 enqueued == replies_sent（replies_lost==0）、
              replies_sent == matched + stale_drained + stale_skipped
              （回执队列余量 0）。

   0 = 关闭（正式固件必须为 0；关闭时压测代码整段不参与编译）；
   1 = 打开。验收后必须改回 0、重编并烧录，确认最终固件不含压测路径。 */
#define WIFI_CMD_DRILL 0

/**
 * @brief 初始化 WiFi（STA模式）
 *
 * @param ssid     路由器 SSID
 * @param password 路由器密码
 * @param hostname 设备网络主机名（DHCP 客户端列表中显示的名称）。
 *                 传 NULL 则使用 CONFIG_LWIP_LOCAL_HOSTNAME（默认 "espressif"）。
 *                 最长 32 字节。
 * @return ESP_OK 成功，否则失败
 */
esp_err_t wifi_init(const char *ssid,
                            const char *password,
                            const char *hostname);

/**
 * 等待联网成功（无限等待，主流程中慎用，可能永久阻塞）
 */
void wifi_wait_connected(void);

/**
 * 等待联网成功，带超时
 * @param timeout_ms 最长等待毫秒数；0 表示无限等待
 * @return true 已连接，false 超时未连接
 */
bool wifi_wait_connected_timeout(uint32_t timeout_ms);

/**
 * @brief 当前是否联网（线程安全快照）
 */
bool wifi_is_connected(void);

/**
 * @brief 取当前 IP 字符串（拷贝到调用方缓冲；线程安全）
 * @return true = 已连接且 IP 非空；false = 未连接/无 IP（out 置空串）
 */
bool wifi_get_ip_str(char *out, size_t cap);

/**
 * @brief 主动断开（**并关闭自动重连**）
 *
 * ⚠️ 语义在 P1-5 之后变得明确了：调用者要的是"停下来"。
 *    改动前只是 `esp_wifi_disconnect()`，但断开事件里的无条件重连会
 *    立刻把它拉回来 ⇒ 调用者无法真正断开。现在本函数会关闭自动重连，
 *    要恢复请调用 `wifi_reconnect()`。
 *
 * 并发模型（2026-12-30）：命令投递给状态所有者（wifi_task）执行。
 * 所有者任务自己调用 ⇒ 直接执行并返回真实结果；其它任务调用 ⇒ 入队等待
 * 带 request_id 的回执（最多 1s）。
 * ⚠️ 返回 ESP_ERR_TIMEOUT 只表示"1s 内未等到本条命令的回执"，**不代表命令
 *    被取消**：消息仍在队列中，所有者下次 tick 仍会执行它。重试时请把命令
 *    当作"可能已生效/稍后生效"的幂等操作对待。
 */
esp_err_t wifi_disconnect(void);

/**
 * @brief 主动重新连接（**并恢复自动重连**）
 *
 * 按当前状态分派（2026-12-30 审计 P3-1）：
 *   · IDLE / BACKOFF ：恢复自动重连、清零退避，立刻发起一次连接；
 *   · CONNECTING     ：已在连接中，不重复调用 esp_wifi_connect()，返回 ESP_OK；
 *   · CONNECTED      ：先 esp_wifi_disconnect()，由断开事件走标准重连流程。
 * 执行路径同 wifi_disconnect()（投递给状态所有者，带 request_id 回执）。
 */
esp_err_t wifi_reconnect(void);

/**
 * @brief 获取RSSI
 */
int8_t wifi_get_rssi(void);

/**
 * @brief 获取IP字符串
 * ⚠️ 返回内部缓冲指针，仅适用于状态所有者任务/调试；跨任务请用 wifi_get_ip_str()。
 */
const char *wifi_get_ip(void);

/* ══════════════════════════════════════════════════════════════════════════
   P1-5：R7 连接/重连状态机（对外可观测部分）
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 连接状态机状态。
 *
 * 为什么需要这个枚举：改动前外部只能拿到一个布尔 `wifi_is_connected()`，
 * 无法区分"正在连" "在退避等" "已放弃"，于是 GUI / 诊断 / 心跳都没法
 * 表达"设备正在努力重连"和"设备彻底连不上"这两种完全不同的处境。
 */
typedef enum {
  /** 未启动（wifi_init 之前），或用户 `wifi_disconnect()` 后已停止自动重连 */
  WIFI_STATE_IDLE = 0,
  /** 已发起连接，等待 IP_EVENT_STA_GOT_IP */
  WIFI_STATE_CONNECTING,
  /** 已拿到 IP */
  WIFI_STATE_CONNECTED,
  /** 断开/失败后按指数退避等待，到点再重连 */
  WIFI_STATE_BACKOFF,
} wifi_state_t;

/**
 * @brief 驱动重连状态机 + 排空事件队列 —— **必须被周期性调用**（建议 100~500ms 一次）。
 *
 * 设计取舍：本模块**不新增任务、也不新增定时器**，状态机的时钟由
 * `wifi_task` 既有的两个循环提供（引导期 100ms 轮询、稳态 500ms 分片，
 * 两处都调本函数）。`wifi_task` 本来就被 TWDT 订阅（喂狗间隔 ≤500ms），
 * 因此"状态机时钟停了"这件事必然被 L1 看门狗抓住，无需再加一层心跳。
 *
 * 并发模型（2026-12-30 起）：**首次调用本函数的任务成为唯一状态所有者**。
 * esp_event 回调只把事件（STA_START / DISCONNECTED / GOT_IP）投入消息队列，
 * 不直接修改任何状态机变量；本函数每次进入先排空队列、再由所有者评估
 * 退避/看门狗条件。⇒ 必须由同一个任务周期调用（本工程为 wifi_task），
 * 其它任务调用会被忽略并记警告。
 *
 * 开销：若干标量比较 + 一次 `esp_timer_get_time()` + 队列非阻塞接收，无锁无堆。
 */
void wifi_reconnect_tick(void);

/**
 * @brief 当前状态（临界区快照，可从任意任务调用）
 */
wifi_state_t wifi_get_state(void);

/**
 * @brief 状态名的静态字符串（"IDLE"/"CONNECTING"/"CONNECTED"/"BACKOFF"）
 */
const char *wifi_state_name(wifi_state_t state);

/**
 * @brief 累计重连发起次数（跨成功与失败，成功连上后归零）
 *
 * 用途：这是本状态机**唯一可被外部独立验证**的计数 —— 长时间离线时
 * 它应当持续增长（证明状态机在跑，而不是卡死了）。
 */
uint32_t wifi_get_retry_count(void);

/**
 * @brief 成功拿到 IP 的**代次**（单调递增，永不清零）
 *
 * 用途：给外部做"刚重新连上"的**边沿检测** —— 数值发生变化即代表本次
 * 拿到了一份新的 IP。`wifi_is_connected()` 的布尔值做不到这件事：它无法
 * 区分"一直连着"与"断过一次又连上"。
 *
 * 本工程用它触发"WiFi 恢复后立即补一次 NTP 校时"（见 main.c 稳态循环）：
 * 断线超过 1 小时再重连时，lwIP 的下一次周期轮询还要等
 * CONFIG_LWIP_SNTP_UPDATE_DELAY（默认 1 小时）才来，而重连本身意味着
 * IP / DNS / 链路都可能变了，值得马上重新校一次。
 *
 * 读到的是**无锁快照**（32 位对齐写的原子性足够，语义上允许读到上一拍的值）。
 */
uint32_t wifi_get_connect_generation(void);

/**
 * @brief 当前连续失败次数（驱动指数退避；成功一次即归零）
 */
uint32_t wifi_get_fail_streak(void);

/**
 * @brief 最近一次断开原因（`wifi_event_sta_disconnected_t.reason`），0 = 无记录
 */
int wifi_get_last_disconnect_reason(void);

/**
 * @brief 已在当前状态停留多久（毫秒）；未初始化时返回 0
 */
uint32_t wifi_get_state_age_ms(void);

/* ══════════════════════════════════════════════════════════════════════════
   P1-5：演练钩子（仅在 `WIFI_RECONNECT_DRILL == 1` 时生效）
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 【演练专用】强制断开一次，**不改变自动重连开关**。
 *
 * 与 `wifi_disconnect()` 的区别正是它存在的理由：`wifi_disconnect()` 是
 * "用户主动断开"（要停下来），而本函数模拟的是"链路意外掉了"，
 * 因此自动重连保持打开，退化重连状态机应当把它接住。
 *
 * `WIFI_RECONNECT_DRILL == 0` 时返回 `ESP_ERR_NOT_SUPPORTED`（不做任何事），
 * 这样调用点无论开关如何都能链接通过。
 */
esp_err_t wifi_drill_force_drop(void);

#ifdef __cplusplus
}
#endif

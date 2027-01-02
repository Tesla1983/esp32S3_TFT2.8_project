#pragma once

/* HTTP 只读环境遥测（2027-01-02；默认 OFF，APP_HTTP_TELEMETRY=1 启用）。
 *
 * 事实源：sensor_app.h::sensor_env_snapshot_t（与 GUI 解耦的独立快照）。
 * 手机同 Wi-Fi 访问 http://<设备IP>/ 即可查看；GET /api/sensor 返回固定 JSON。
 * 本版不含 mDNS（IDF 5.0 起需 espressif/mdns 组件依赖），先用 IP 访问。
 * 仅监听 80 端口、只读、不返回凭据/MAC/网络信息，Cache-Control: no-store。
 * 🔴 明文 HTTP 不提供认证或保密：仅用于可信局域网，不可信网络请保持关闭。
 */
#ifndef APP_HTTP_TELEMETRY
#define APP_HTTP_TELEMETRY 0
#endif

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 幂等启动 HTTP 遥测；仅由 wifi_task 在取得 IP 后调用（不在 esp_event 回调里）。
 *  APP_HTTP_TELEMETRY=0 时本函数不编入（空编译单元，无 HTTP 遥测符号）。 */
esp_err_t http_telemetry_start(void);

/** 幂等停止；仅由 wifi_task 在 Wi-Fi 断开时调用。 */
void http_telemetry_stop(void);

#ifdef __cplusplus
}
#endif

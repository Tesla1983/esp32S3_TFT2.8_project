/* HTTP 只读环境遥测（2027-01-02；APP_HTTP_TELEMETRY 默认 0）。
 *
 * 设计边界（审计闭环）：
 *  · 只读 GET / 与 GET /api/sensor；不返回凭据、MAC、网络拓扑或诊断日志；
 *  · 只从 sensor_app_get_env_snapshot() 短临界区拷贝快照，临界区外格式化；
 *    绝不调用 LVGL / 传感器读取 / Wi-Fi 等待，也不在传感器任务里执行 HTTP；
 *  · httpd 任务固定 PRO_CPU(core0) / prio 2 / 栈 4096 B，不干扰 core1 实时链；
 *  · 生命周期由 wifi_task 在 GOT_IP / DISCONNECTED 时驱动（幂等 start/stop），
 *    启动失败仅记录并降级，不影响 Wi-Fi/IMU/LoRa/Blood。
 */
#include "http_telemetry.h"

#if APP_HTTP_TELEMETRY

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "mdns.h"
#include "soc/soc.h"
#include "sensor_app.h"
#include "wifi.h"

static const char *TAG = "HTTP_TLM";

static httpd_handle_t s_httpd;
static bool s_running;
static portMUX_TYPE s_ctl_mux = portMUX_INITIALIZER_UNLOCKED;

/* mDNS（espressif/mdns 1.14.0 锁定依赖）：主机名带 MAC 末两字节保证局域网内唯一，
   避免多台同固件争夺同一 esp32s3.local；mDNS 失败仅告警，仍可用 IP 访问。 */
static bool s_mdns_started;
static char s_mdns_host[32];

static void mdns_start_once(void) {
    if (s_mdns_started) {
        return;
    }
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(s_mdns_host, sizeof(s_mdns_host), "esp32s3-env-%02x%02x",
                 mac[4], mac[5]);
    } else {
        snprintf(s_mdns_host, sizeof(s_mdns_host), "esp32s3-env");
    }
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS 初始化失败(%s)：仅可用 IP 访问", esp_err_to_name(err));
        s_mdns_host[0] = '\0';
        return;
    }
    err = mdns_hostname_set(s_mdns_host);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS 主机名设置失败(%s)：仅可用 IP 访问",
                 esp_err_to_name(err));
        mdns_free();
        s_mdns_host[0] = '\0';
        return;
    }
    (void)mdns_instance_name_set("ESP32-S3 Env Telemetry");
    err = mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS _http 服务注册失败(%s)：主机名仍可用",
                 esp_err_to_name(err));
    }
    s_mdns_started = true;
}

/* 内嵌静态页面：相对路径 fetch('/api/sensor')、2 s 轮询、textContent 更新
   （不使用 innerHTML / 外部 CDN，避免 XSS 与外网依赖）。 */
static const char s_index_html[] =
    "<!doctype html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32-S3 环境遥测</title>"
    "<style>body{background:#07140b;color:#5dff8a;font:16px/1.6 monospace;"
    "padding:24px}h1{font-size:20px;margin:0 0 12px}#s{white-space:pre-line}"
    "small{color:#2c9a52}</style></head><body>"
    "<h1>ESP32-S3 ENV TELEMETRY</h1><div id=\"s\">loading...</div>"
    "<p><small>GET /api/sensor · 2s poll · LAN read-only</small></p>"
    "<script>"
    "const el=document.getElementById('s');"
    "const num=(v,u,d)=>v===null?'--':(v.toFixed(d)+u);"
    "async function tick(){try{const r=await fetch('/api/sensor',{cache:'no-store'});"
    "const d=await r.json();"
    "el.textContent='TEMP  '+num(d.temperature_c,' C',1)+'\\n'"
    "+'HUMID '+num(d.humidity_pct,' %',1)+'\\n'"
    "+'PRES  '+num(d.pressure_kpa,' kPa',2)+'\\n'"
    "+'UP    '+(d.uptime_ms/1000).toFixed(0)+' s\\n'"
    "+'AGE   TH='+(d.th_age_ms===null?'--':d.th_age_ms+'ms')"
    "+' P='+(d.pressure_age_ms===null?'--':d.pressure_age_ms+'ms');"
    "}catch(e){el.textContent='fetch error';}}"
    "tick();setInterval(tick,2000);"
    "</script></body></html>";

static esp_err_t resp_no_store(httpd_req_t *req, const char *content_type) {
    esp_err_t err = httpd_resp_set_type(req, content_type);
    if (err != ESP_OK) return err;
    return httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static esp_err_t handler_index(httpd_req_t *req) {
    if (req->method != HTTP_GET) {
        httpd_resp_send_err(req, HTTPD_405_METHOD_NOT_ALLOWED, "GET only");
        return ESP_OK;
    }
    const esp_err_t err = resp_no_store(req, "text/html; charset=utf-8");
    if (err != ESP_OK) return err;
    return httpd_resp_send(req, s_index_html, HTTPD_RESP_USE_STRLEN);
}

/** 格式化有限浮点；无效或非有限值输出 JSON null（绝不输出 NaN/Inf）。 */
static const char *fmt_f32(float v, char *buf, size_t cap) {
    if (!isfinite((double)v)) {
        return "null";
    }
    snprintf(buf, cap, "%.2f", (double)v);
    return buf;
}

static esp_err_t handler_api_sensor(httpd_req_t *req) {
    if (req->method != HTTP_GET) {
        httpd_resp_send_err(req, HTTPD_405_METHOD_NOT_ALLOWED, "GET only");
        return ESP_OK;
    }
    /* 临界区内只做一次结构体拷贝；离开后再读时钟与格式化响应 */
    sensor_env_snapshot_t s;
    sensor_app_get_env_snapshot(&s);
    const int64_t now_ms = esp_timer_get_time() / 1000;
    char tb[24], hb[24], pb[24];
    char age_th[32], age_p[32];
    if (s.th_valid) {
        snprintf(age_th, sizeof(age_th), "%" PRId64,
                 (now_ms >= s.th_updated_ms) ? (now_ms - s.th_updated_ms) : 0);
    } else {
        snprintf(age_th, sizeof(age_th), "null");
    }
    if (s.pressure_valid) {
        snprintf(age_p, sizeof(age_p), "%" PRId64,
                 (now_ms >= s.pressure_updated_ms) ? (now_ms - s.pressure_updated_ms) : 0);
    } else {
        snprintf(age_p, sizeof(age_p), "null");
    }
    char json[384];
    const int n = snprintf(
        json, sizeof(json),
        "{\"v\":1,\"uptime_ms\":%" PRId64
        ",\"temperature_c\":%s,\"humidity_pct\":%s,\"th_valid\":%s,\"th_age_ms\":%s,\"th_seq\":%u"
        ",\"pressure_kpa\":%s,\"pressure_valid\":%s,\"pressure_age_ms\":%s,\"pressure_seq\":%u}",
        now_ms,
        s.th_valid ? fmt_f32(s.temperature_c, tb, sizeof(tb)) : "null",
        s.th_valid ? fmt_f32(s.humidity_pct, hb, sizeof(hb)) : "null",
        s.th_valid ? "true" : "false", age_th, (unsigned)s.th_seq,
        s.pressure_valid ? fmt_f32(s.pressure_kpa, pb, sizeof(pb)) : "null",
        s.pressure_valid ? "true" : "false", age_p, (unsigned)s.pressure_seq);
    if (n < 0 || n >= (int)sizeof(json)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "format error");
        return ESP_OK;
    }
    const esp_err_t err = resp_no_store(req, "application/json");
    if (err != ESP_OK) return err;
    return httpd_resp_send(req, json, (ssize_t)n);
}

esp_err_t http_telemetry_start(void) {
    portENTER_CRITICAL(&s_ctl_mux);
    if (s_running) {
        portEXIT_CRITICAL(&s_ctl_mux);
        return ESP_OK; /* 幂等：GOT_IP 可能多次到来 */
    }
    s_running = true; /* 先占牌，仅 wifi_task（单所有者）调用 */
    portEXIT_CRITICAL(&s_ctl_mux);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.task_priority = 2;               /* 低于 sensor(3)/lora(3)，与 Executor(2) 同级 */
    cfg.core_id = PRO_CPU_NUM;           /* core0：与 core1 实时链隔离 */
    cfg.stack_size = 4096;
    cfg.max_open_sockets = 3;            /* 3 个客户端槽位（另有 3 个 httpd 内部 socket） */
    cfg.recv_wait_timeout = 5;
    cfg.send_wait_timeout = 5;
    cfg.lru_purge_enable = true;

    httpd_handle_t h = NULL;
    esp_err_t err = httpd_start(&h, &cfg);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_ctl_mux);
        s_running = false;
        portEXIT_CRITICAL(&s_ctl_mux);
        ESP_LOGW(TAG, "HTTP 遥测启动失败(%s)：降级关闭，不影响其它模块",
                 esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uri_index = {
        .uri = "/", .method = HTTP_GET, .handler = handler_index, .user_ctx = NULL};
    const httpd_uri_t uri_api = {
        .uri = "/api/sensor", .method = HTTP_GET,
        .handler = handler_api_sensor, .user_ctx = NULL};
    err = httpd_register_uri_handler(h, &uri_index);
    if (err == ESP_OK) err = httpd_register_uri_handler(h, &uri_api);
    if (err != ESP_OK) {
        (void)httpd_stop(h);
        portENTER_CRITICAL(&s_ctl_mux);
        s_running = false;
        portEXIT_CRITICAL(&s_ctl_mux);
        ESP_LOGW(TAG, "HTTP URI 注册失败(%s)：降级关闭", esp_err_to_name(err));
        return err;
    }
    s_httpd = h;
    mdns_start_once();
    char ip[16] = {0};
    (void)wifi_get_ip_str(ip, sizeof(ip));
    if (s_mdns_started) {
        ESP_LOGI(TAG, "HTTP 只读遥测就绪：http://%s.local/ 或 http://%s/（GET /api/sensor；core0/prio2；仅 LAN 只读）",
                 s_mdns_host, ip[0] ? ip : "<IP>");
    } else {
        ESP_LOGI(TAG, "HTTP 只读遥测就绪：http://%s/（GET /api/sensor；mDNS 不可用；core0/prio2；仅 LAN 只读）",
                 ip[0] ? ip : "<IP>");
    }
    return ESP_OK;
}

void http_telemetry_stop(void) {
    portENTER_CRITICAL(&s_ctl_mux);
    const bool was = s_running;
    httpd_handle_t h = s_httpd;
    s_running = false;
    s_httpd = NULL;
    portEXIT_CRITICAL(&s_ctl_mux);
    if (was && h != NULL) {
        (void)httpd_stop(h);
        if (s_mdns_started) {
            mdns_free();
            s_mdns_started = false;
        }
        ESP_LOGI(TAG, "HTTP 遥测已停止（Wi-Fi 断开）");
    } else if (s_mdns_started) {
        mdns_free();
        s_mdns_started = false;
    }
}

#else /* APP_HTTP_TELEMETRY == 0：空编译单元，OFF 构建零 HTTP 遥测符号 */

#endif

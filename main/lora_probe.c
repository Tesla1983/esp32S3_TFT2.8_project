#include "lora_probe.h"
#include "lora_proto.h"
#include "lora_shadow.h"

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if defined(APP_LORA_TEST) && APP_LORA_TEST

/*
 * TP1110-MK20 双节点互发实验（2026-11-14 23:10 起，用户要求）：
 *   UART1 接线 / 电平 / 波特率 / AT 模式已由 21:00 的 7 条查询序列验证通过，
 *   本层现在做**空口互发**：发起方 A 每轮 10 帧 REQ（DATA = 4 B 小端端到端计数器，
 *   由 `lp_build` 组进整帧协议），逐帧等匹配 SEQ 的 ACK（停止-等待 ARQ，最多 3 次
 *   重传），一轮 10 次完成后 round++ 重开，无限循环；应答方 B 收到 REQ 即回 ACK。
 *   单帧超时只记 timeout 并推进下一槽位 ⇒ 对端不通也绝不死锁。
 *
 * 🔴 2026-11-14 20:55 起以**官方《TP1110-MK20 使用说明书 V1.1》**为准
 *   （`H:\IDM\13-TP1110-MK20\13-TP1110-MK20\01软件\`，用户提供）。三条关键事实：
 *   · §4.4「TP1110 默认配置下是在数据透传模式」⇒ 出厂不解析 AT 命令，
 *     必须先发 `+++` 切进 AT 模式（§4.3「输入 +++ 返回 OK」）。
 *   · §5.1 命令以 `at+` 开头、`\r\n` 结尾（大小写不敏感）；
 *     格式 at+X / at+X? / at+X=参数。**手册里没有裸 `AT` 命令**。
 *   · §5.2 可查询：AT+VER? / AT+UART? / AT+EUI? / AT+FREQ? / AT+PWR? / AT+SYMBOL?；
 *     返回 OK\r\n / ERROR\r\n / ERROR,1（不认识）/ ERROR,2（参数无效）/ ERROR,4（忙）。
 *   ⇒ 此前一直发裸 `AT\r\n` 属无效命令；探测序列已按手册重排（见 kVariants）。
 *
 * ESP-IDF 6.1 核对点（本地 v6.1 源码 components/esp_driver_uart）：
 *   · uart_driver_install / uart_param_config / uart_flush_input / uart_write_bytes
 *     / uart_read_bytes 声明均在 include/driver/uart.h；
 *   · 🔴 6.1 起 `uart_set_pin` 是**可变参数宏**，支持 5 或 7 个参数
 *     （新增可选 dtr_io_num / dsr_io_num）。这里用传统 5 参数形式，
 *     宏展开到 `_uart_set_pin4()`，内部自动补 -1/-1，行为与旧版一致；
 *   · GPIO17 / GPIO18 是 ESP32-S3 UART1 的 IOMUX 原生脚
 *     （soc/uart_pins.h: U1TXD_GPIO_NUM=17 / U1RXD_GPIO_NUM=18），
 *     匹配时直连 IOMUX、绕过 GPIO 矩阵。
 *   · 控制台在 UART0（sdkconfig: CONFIG_ESP_CONSOLE_UART_NUM=0），
 *     UART1/2 空闲，不与日志输出抢端口。
 *
 * 🔴 CONFIG_FREERTOS_HZ=100 ⇒ 1 tick = 10 ms；所有延时都 ≥ 50 ms。
 * 🔴 全程不碰 GPIO16（RST），不产生任何 GPIO 输出驱动，见 lora_probe.h。
 */

static const char *TAG = "LORA";

#ifndef APP_LORA_CORE
#define APP_LORA_CORE -1
#endif

#define LORA_UART            UART_NUM_1
#define LORA_TX_GPIO         GPIO_NUM_17
#define LORA_RX_GPIO         GPIO_NUM_18
#define LORA_BAUD            115200
#define LORA_RX_BUF          512
#define LORA_TX_BUF          256
#define LORA_TASK_STACK      3072
#define LORA_TASK_PRIO       3
#define LORA_BOOT_DELAY_MS   2000   /* 等模块上电启动完成 */
/* ── 链路参数（2026-11-14 23:10 起；2026-11-15 00:40 升级为完整帧协议）── */
#define LORA_ENTER_AT         "+++\r\n"                /* §4.3 进 AT 模式，须带 CRLF */
#define LORA_SLOTS_PER_ROUND  10U
#define LORA_SLOT_GAP_MS      300    /* 帧间隔：留空口发送 + 模块处理余量 */
#define LORA_ROUND_GAP_MS     500    /* 轮间自愈间隔 */
#define LORA_RX_TICK_MS       50
#define LORA_LINE_MAX         96     /* 行组装缓冲，覆盖 +NNMI:... 最长行 */

/* ── 完整帧协议参数（2026-11-15 00:40）──────────────────────────────────
 * 定向：A=1、B=2（§4.6.1 `AT+ADDR=10` 示例可证该指令存在，虽未进 §5.2 表）。
 * 🔴 不采用 `AT+EXIT=2` 定向透传模式：那会丢掉 `+NNMI` / `SEND:OK`，
 *    退化成「裸字节 + 2 B 源地址 + 1 B RSSI」，ACK 与长度都无从判起。
 *    AT 模式 + 单播地址同样满足「设备只收广播或自身地址的数据」。
 * 帧参数：每帧载荷 4 B（端到端计数），整帧 13 B ⇒ 空中 < 20 ms。 */
#define LORA_LOCAL_ADDR       1U     /* 本机（ESP32-S3）模块地址 */
#define LORA_PEER_ADDR        2U     /* 对端（RA6E2）模块地址 */
#define LORA_ACK_WAIT_MS      600    /* 单次等 ACK 窗口：实测往返 < 250 ms */
#define LORA_MAX_TRIES        3U     /* 含首发共 3 次 ⇒ 最坏 1.8 s 放弃 */
#define LORA_FAIL_STREAK_MAX  3U     /* 定向连续失败 3 帧 ⇒ 回退广播自愈 */
#define LORA_CMD_RESP_MAX     64

/* 🔴 硬件安全核算（用户级禁令第 0 条：先算电流再动手）
 *   官方规格书 V1.1：20 dBm 发射峰值 120 mA @3.3V ≈ 0.4 W。
 *   每槽位仅 1 帧 3 字节，槽间隔 ≥ 2.3 s ⇒ 发射占空比 < 5%，
 *   平均电流 < 6 mA；两端各用独立 USB 口，不与本板 TFT 背光 / WS2812 /
 *   IMU / WiFi 叠加逼近主机 500 mA 上限。
 *   RST(GPIO16) 全程**不配置、不输出、不上下拉** ⇒ 零灌电流路径。
 *   接线、天线、3.3V 供电由人工完成；固件不做任何 GPIO 驱动探测、
 *   不做板级短接、不用 GPIO 模拟电平。 */

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static lora_snapshot_t s_snap;
static int64_t s_last_reply_us;   /* 0 = 从未收到数据 */
static bool s_started;

/* ── M8-1.5 S1B：C 干扰观测（独立于 lora 的 s_mux；仅 lora_task 写） ── */
static portMUX_TYPE s_c_mux = portMUX_INITIALIZER_UNLOCKED;
static lora_c_stats_t s_c_stats;
static int64_t s_c_last_service_us;   /* 0 = 尚未记录服务点 */

static void c_stats_note_uart_gap_locked(int64_t now_us) {
    if (s_c_last_service_us > 0) {
        const int64_t d = now_us - s_c_last_service_us;
        if (d > 0 && (uint32_t)d > s_c_stats.uart_gap_max_us) {
            s_c_stats.uart_gap_max_us = (uint32_t)d;
        }
    }
    s_c_last_service_us = now_us;
    s_c_stats.uart_reads++;
}

/** lora_task 内统一的 UART 读取服务点：记录相邻服务间隔与 RX 缓冲峰值。 */
static int lora_uart_read(uint8_t *buf, int len, TickType_t ticks) {
    portENTER_CRITICAL(&s_c_mux);
    c_stats_note_uart_gap_locked(esp_timer_get_time());
    portEXIT_CRITICAL(&s_c_mux);

    size_t buffered = 0;
    if (uart_get_buffered_data_len(LORA_UART, &buffered) == ESP_OK) {
        portENTER_CRITICAL(&s_c_mux);
        if ((uint32_t)buffered > s_c_stats.uart_buf_max) {
            s_c_stats.uart_buf_max = (uint32_t)buffered;
        }
        portEXIT_CRITICAL(&s_c_mux);
    }
    return uart_read_bytes(LORA_UART, buf, len, ticks);
}

/** 把一帧原始字节发布成快照（临界区内只做标量拷贝）。 */
static void publish_rx(const uint8_t *buf, int len, int64_t now_us) {
    const int show = (len > LORA_PROBE_HEX_N) ? LORA_PROBE_HEX_N : len;
    portENTER_CRITICAL(&s_mux);
    s_snap.reply_frames++;
    s_snap.rx_bytes += (uint32_t)len;
    s_snap.last_len = (uint8_t)show;
    for (int i = 0; i < show; ++i) {
        const uint8_t c = buf[i];
        s_snap.last_hex[i] = c;
        s_snap.last_ascii[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
    }
    s_snap.last_ascii[show] = '\0';
    s_snap.seq++;
    s_last_reply_us = now_us;
    portEXIT_CRITICAL(&s_mux);
}

/** 日志原样打印，不解释字段含义（HEX 与 ASCII 双视图，便于按实配调指令）。 */
static void log_rx(const uint8_t *buf, int len) {
    char hex[3 * 16 + 1];
    char asc[16 + 1];
    const int show = (len > 16) ? 16 : len;
    int hp = 0;
    for (int i = 0; i < show; ++i) {
        hp += snprintf(hex + hp, sizeof(hex) - (size_t)hp, "%02X ", buf[i]);
        asc[i] = (buf[i] >= 0x20 && buf[i] < 0x7F) ? (char)buf[i] : '.';
    }
    hex[hp] = '\0';
    asc[show] = '\0';
    ESP_LOGI(TAG, "RX %d B | HEX %s| ASCII '%s'%s", len, hex, asc,
             (len > 16) ? " ..." : "");
}

/*
 * 判定「零回显」到底出在哪一侧：
 *   在把 UART1 映射到 GPIO17/18 **之前**打开芯片内部 loopback，
 *   发一帧、读回来逐字节比对。此阶段 TX 信号尚未经 GPIO 矩阵连到任何
 *   外部引脚 ⇒ 不会往模块灌字节、不会触发空口发射，纯数字回路。
 *   PASS ⇒ ESP32-S3 的 UART1 驱动/参数/FIFO/中断全好，零回显只能出在
 *          模块供电、接线（TX/RX 交叉）、波特率或模块工作模式上；
 *   FAIL ⇒ 先修固件配置，不必去查硬件。
 * IDF 6.1 源码：esp_driver_uart/include/driver/uart.h:880 声明、
 *   src/uart.c:2299 实现（uart_hal_set_loop_back）。
 */
static bool uart1_loopback_selftest(void) {
    static const char kPattern[] = "LBTEST\r\n";
    uint8_t rx[16] = {0};

    (void)uart_flush_input(LORA_UART);
    if (uart_set_loop_back(LORA_UART, true) != ESP_OK) {
        ESP_LOGE(TAG, "UART1 内部回环无法开启");
        return false;
    }
    (void)uart_flush_input(LORA_UART);
    const int wrote =
        uart_write_bytes(LORA_UART, kPattern, sizeof(kPattern) - 1);
    const int n = uart_read_bytes(LORA_UART, rx, sizeof(rx),
                                  pdMS_TO_TICKS(100));
    (void)uart_set_loop_back(LORA_UART, false);
    (void)uart_flush_input(LORA_UART);

    const bool ok = (wrote == (int)(sizeof(kPattern) - 1)) && (n == wrote) &&
                    (n > 0) && (memcmp(rx, kPattern, (size_t)n) == 0);
    ESP_LOGI(TAG, "UART1 内部回环自检 %s（写 %d B / 读 %d B）",
             ok ? "PASS" : "FAIL", wrote, n);
    return ok;
}

/* 只读诊断：模块 AT_TXD 空闲应为 TTL 高。加内部下拉后仍能读到 1，
   说明模块在驱动该脚；读到 0 ⇒ 未接 / 未上电 / 接反。
   🔴 纯 INPUT + 内部下拉（约 45 kΩ / 3.3V ⇒ 约 73 µA），无输出驱动。 */
static void log_rx_idle_level(void) {
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << LORA_RX_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) == ESP_OK) {
        ESP_LOGI(TAG,
                 "GPIO18(模块 AT_TXD) 空闲电平[内部下拉] = %d；"
                 "1=模块在驱动高电平，0=未接/未上电/接反",
                 gpio_get_level(LORA_RX_GPIO));
    }
}

/* ── 分帧 + 行解析（lora_task 独占，无锁；快照更新一律走短临界区）─────── */
static char s_line[LORA_LINE_MAX];
static int  s_line_len;
static uint16_t s_seq;           /* 发送序号：跨轮连续，16 位回绕 */
static uint32_t s_payload_ctr;   /* 载荷 4 B 计数器，端到端核对用 */
static uint8_t  s_local_addr = (uint8_t)LORA_LOCAL_ADDR;
static uint8_t  s_peer_addr  = (uint8_t)LORA_PEER_ADDR;

/** 临界区内只做逐字节标量拷贝，不调 snprintf / strcpy 等外部函数。 */
static void set_tag(const char *s) {
    size_t i = 0;
    portENTER_CRITICAL(&s_mux);
    for (; i + 1 < sizeof(s_snap.last_tag) && s[i] != '\0'; ++i) {
        s_snap.last_tag[i] = s[i];
    }
    s_snap.last_tag[i] = '\0';
    portEXIT_CRITICAL(&s_mux);
}

/** 解析十进制前缀。不用 strtol：避免依赖 errno / long 宽度差异。 */
static uint32_t parse_u32(const char *s) {
    uint32_t v = 0;
    if (s == NULL) {
        return 0;
    }
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        ++s;
    }
    return v;
}

/** 解析有符号十进制（RSSI 可能为负，如 `-60`）。 */
static int32_t parse_i32(const char *s) {
    bool neg = false;
    if (s == NULL) {
        return 0;
    }
    if (*s == '-') {
        neg = true;
        ++s;
    } else if (*s == '+') {
        ++s;
    }
    return neg ? -(int32_t)parse_u32(s) : (int32_t)parse_u32(s);
}

/**
 * 在任意文本里找第一段十进制数字。
 * 🔴 实测 `AT+ADDR?` 的回读是 **`Addr:1`**（带前缀），不是裸数字 ——
 *    直接 parse_u32() 会得到 0，把已生效的地址误判成「配置失败」并退回广播。
 */
static uint32_t parse_u32_any(const char *s) {
    if (s == NULL) {
        return 0;
    }
    while (*s != '\0' && (*s < '0' || *s > '9')) {
        ++s;
    }
    return parse_u32(s);
}

/** 按逗号就地切分，返回字段数（最多 max 个）。 */
static int split_fields(char *s, char **f, int max) {
    int n = 0;
    char *p = s;
    while (n < max && p != NULL) {
        f[n++] = p;
        char *comma = strchr(p, ',');
        if (comma == NULL) {
            break;
        }
        *comma = '\0';
        p = comma + 1;
    }
    return n;
}

/**
 * 把 `+NNMI:...` 行拆成 源地址 / 长度 / HEX 数据 / RSSI。
 * 实测 4 段 `<src>,<len>,<hex>,<rssi>`；手册 §5.2.10 备注写 2 段
 * `<len>,<hex>` —— 两种都认，其余一律判解析失败。
 * 🔴 HEX 必须与 len 严格一致：不一致说明行被截断或字段错位，宁可丢弃。
 */
static bool parse_nnmi(char *line, uint8_t *src, bool *has_src, int8_t *rssi,
                       bool *has_rssi, uint8_t *raw, uint16_t *raw_len) {
    char *p = strstr(line, "+NNMI");
    char *f[6];
    const char *len_s;
    const char *data_s;
    uint32_t want;
    int n;

    if (p == NULL) {
        return false;
    }
    p = strchr(p, ':');
    if (p == NULL) {
        return false;
    }
    ++p;
    n = split_fields(p, f, 6);
    if (n == 4) {
        *src = (uint8_t)parse_u32(f[0]);
        *has_src = true;
        len_s = f[1];
        data_s = f[2];
        *rssi = (int8_t)parse_i32(f[3]);
        *has_rssi = true;
    } else if (n == 2) {
        *has_src = false;
        *has_rssi = false;
        len_s = f[0];
        data_s = f[1];
    } else {
        return false;
    }

    want = parse_u32(len_s);
    if (want == 0u || want > (uint32_t)LP_MAX_FRAME) {
        return false;
    }
    if (lp_from_hex(data_s, (uint16_t)strlen(data_s), raw, LP_MAX_FRAME) !=
        (uint16_t)want) {
        return false;
    }
    *raw_len = (uint16_t)want;
    return true;
}

/** 组帧 + 拼 `AT+SEND=<dst>,<len>,<hex>` 写出。返回写出的字节数，0 = 失败。 */
static int send_frame(uint8_t type, uint8_t dst, uint16_t seq,
                      const uint8_t *data, uint8_t len) {
    uint8_t frame[LP_MAX_FRAME];
    char hex[LP_MAX_HEX];
    char cmd[LP_MAX_HEX + 32];
    const uint16_t n = lp_build(frame, sizeof(frame), type, s_local_addr, dst,
                                seq, data, len);
    int cmd_len;
    int w;

    if (n == 0u) {
        return 0;
    }
    (void)lp_to_hex(frame, n, hex, sizeof(hex));
    cmd_len = snprintf(cmd, sizeof(cmd), "AT+SEND=%u,%u,%s\r\n",
                       (unsigned)dst, (unsigned)n, hex);
    if (cmd_len <= 0 || cmd_len >= (int)sizeof(cmd)) {
        return 0;
    }
    w = uart_write_bytes(LORA_UART, cmd, (size_t)cmd_len);
    return (w == cmd_len) ? w : 0;
}

/**
 * 处理一行。只有「CRC 校验通过的协议帧」才算有效 —— 早期版本靠载荷子串匹配，
 * 噪声 / 模块回显 / 同频第三节点都可能假命中，现改为 CRC + SEQ 双判据。
 */
static void process_line_impl(char *line, uint16_t want_seq, bool *acked) {
    uint8_t raw[LP_MAX_FRAME];
    uint16_t raw_len = 0;
    uint8_t src = 0;
    int8_t rssi = 0;
    bool has_src = false;
    bool has_rssi = false;
    lp_frame_t fr;

    if (!parse_nnmi(line, &src, &has_src, &rssi, &has_rssi, raw, &raw_len)) {
        if (strstr(line, "SEND:OK") != NULL) {
            set_tag("SEND OK");
        } else if (strcmp(line, "OK") == 0) {
            set_tag("AT OK");
        } else if (strstr(line, "ERROR") != NULL) {
            set_tag("MODULE ERR");
        }
        return;
    }

    if (has_rssi) {
        portENTER_CRITICAL(&s_mux);
        s_snap.last_rssi = rssi;
        s_snap.rssi_valid = true;
        portEXIT_CRITICAL(&s_mux);
    }
    (void)src;
    (void)has_src;

    const bool c_ok = lp_parse(raw, raw_len, &fr);
#if APP_LORA_SHADOW
    /* M8-1.5 S0：C 权威解析结果已出、业务分支之前投递影子（含 C 拒绝帧；
       c_ok=false 时 fr 字段未定义，影子只可读 raw 与 c_ok）。 */
    lora_shadow_offer(raw, raw_len, c_ok, &fr, src, has_src, rssi, has_rssi);
#endif
    if (!c_ok) {
        portENTER_CRITICAL(&s_mux);
        s_snap.crc_err++;
        portEXIT_CRITICAL(&s_mux);
        set_tag("CRC ERR");
        return;
    }

    if (fr.type == (uint8_t)LP_TYPE_ACK) {
        portENTER_CRITICAL(&s_mux);
        s_snap.rx_ack++;
        portEXIT_CRITICAL(&s_mux);
        if (fr.seq == want_seq) {
            portENTER_CRITICAL(&s_mux);
            s_snap.last_seq = fr.seq;
            portEXIT_CRITICAL(&s_mux);
            set_tag("ACK OK");
            *acked = true;
        } else {
            portENTER_CRITICAL(&s_mux);
            s_snap.rx_dup++;   /* 迟到的重复 ACK：说明重传命中了两次 */
            portEXIT_CRITICAL(&s_mux);
            set_tag("ACK DUP");
        }
        return;
    }

    if (fr.type == (uint8_t)LP_TYPE_REQ) {
        /* 本端是发起方，正常不会收到 REQ；收到就照样回 ACK，保持协议对称。 */
        (void)send_frame((uint8_t)LP_TYPE_ACK, fr.src, fr.seq, NULL, 0u);
        set_tag("REQ>ACK");
        return;
    }

    set_tag("BEAT");
}

/** M8-1.5 S1B：process_line 入口→出口耗时（含影子 offer 的入队开销）。 */
static void process_line(char *line, uint16_t want_seq, bool *acked) {
    const int64_t t0 = esp_timer_get_time();
    process_line_impl(line, want_seq, acked);
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    portENTER_CRITICAL(&s_c_mux);
    s_c_stats.pl_calls++;
    s_c_stats.pl_sum_us += us;
    if (us > s_c_stats.pl_max_us) {
        s_c_stats.pl_max_us = us;
    }
    portEXIT_CRITICAL(&s_c_mux);
}

static void reset_line(void) {
    s_line_len = 0;
    s_line[0] = '\0';
}

/** UART 字节流按 CRLF 定界；跨 uart_read_bytes 分片也能拼回整行。 */
static void feed_bytes(const uint8_t *buf, int len, uint16_t want_seq,
                       bool *acked) {
    for (int i = 0; i < len; ++i) {
        const char c = (char)buf[i];
        if (c == '\r' || c == '\n') {
            if (s_line_len > 0) {
                s_line[s_line_len] = '\0';
                s_line_len = 0;
                process_line(s_line, want_seq, acked);
            }
        } else if (s_line_len < LORA_LINE_MAX - 1) {
            s_line[s_line_len++] = c;
        }
    }
}

/** 监听窗口内等 SEQ 匹配的 ACK；`want_seq` 传 0xFFFF 时永不匹配（当排空用）。 */
static bool drain_for_ack(uint16_t want_seq, int window_ms) {
    uint8_t buf[64];
    bool got = false;
    const int64_t deadline =
        esp_timer_get_time() + (int64_t)window_ms * 1000;

    while (esp_timer_get_time() < deadline) {
        const int n = lora_uart_read(buf, sizeof(buf),
                                     pdMS_TO_TICKS(LORA_RX_TICK_MS));
        if (n > 0) {
            publish_rx(buf, n, esp_timer_get_time());
            log_rx(buf, n);
            feed_bytes(buf, n, want_seq, &got);
            if (got) {
                break;
            }
        } else if (n < 0) {
            ESP_LOGW(TAG, "uart_read_bytes 返回 %d", n);
            break;
        }
    }
    return got;
}

/** 发一条 AT 命令并等 OK / ERROR。true = 收到 OK；resp 收第一条非状态行。 */
static bool lora_at_cmd(const char *cmd, int window_ms, char *resp,
                        size_t cap) {
    uint8_t buf[64];
    bool ok = false;
    bool err = false;
    bool filled = false;
    const int len = (int)strlen(cmd);
    const int64_t deadline =
        esp_timer_get_time() + (int64_t)window_ms * 1000;

    if (resp != NULL && cap > 0u) {
        resp[0] = '\0';
    }
    reset_line();
    if (uart_write_bytes(LORA_UART, cmd, (size_t)len) != len) {
        return false;
    }

    while (esp_timer_get_time() < deadline && !ok && !err) {
        const int n = lora_uart_read(buf, sizeof(buf), pdMS_TO_TICKS(20));
        if (n <= 0) {
            continue;
        }
        for (int i = 0; i < n; ++i) {
            const char c = (char)buf[i];
            if (c == '\r' || c == '\n') {
                if (s_line_len <= 0) {
                    continue;
                }
                s_line[s_line_len] = '\0';
                s_line_len = 0;
                if (strcmp(s_line, "OK") == 0) {
                    ok = true;
                } else if (strstr(s_line, "ERROR") != NULL) {
                    err = true;
                } else if (!filled && resp != NULL && cap > 1u) {
                    size_t k = 0;
                    while (k + 1u < cap && s_line[k] != '\0') {
                        resp[k] = s_line[k];
                        ++k;
                    }
                    resp[k] = '\0';
                    filled = true;
                }
            } else if (s_line_len < LORA_LINE_MAX - 1) {
                s_line[s_line_len++] = c;
            }
        }
    }
    return ok;
}

/** `+++` 进 AT 模式（§4.3，须带 CRLF）。三次不成功即降级为「只发不等 ACK」。 */
static bool lora_enter_at(void) {
    for (unsigned i = 0; i < 3u; ++i) {
        if (lora_at_cmd(LORA_ENTER_AT, 700, NULL, 0)) {
            ESP_LOGI(TAG, "+++ OK -> AT 模式（第 %u 次尝试）", i + 1u);
            return true;
        }
    }
    ESP_LOGW(TAG,
             "+++ 三次无 OK：模块未上电 / 线路异常；本轮降级为只发送，"
             "不等待 ACK");
    return false;
}

/**
 * 射频层点对点定向：`AT+ADDR=<本机>`，目标写进 `AT+SEND=<addr>`。
 * 依据 §4.6「设备只会接收广播地址或者自身的地址的数据」+ §4.6.1
 * `AT+ADDR=10 → OK`。🔴 该指令**没有**出现在 §5.2 完整指令表里，
 * 因此不能假定必然成功：设置后回读确认，读不到就采信 OK；
 * 任何一步失败都退回广播 0，并由任务里的「连续失败」路径再兜一次。
 */
static void lora_setup_addr(void) {
    char resp[LORA_CMD_RESP_MAX];
    char cmd[24];
    bool ok;

    (void)lora_at_cmd("AT+ADDR?\r\n", 300, resp, sizeof(resp)); /* 手册未列，忽略 */
    (void)snprintf(cmd, sizeof(cmd), "AT+ADDR=%u\r\n", (unsigned)LORA_LOCAL_ADDR);
    ok = lora_at_cmd(cmd, 400, resp, sizeof(resp));
    if (ok) {
        if (lora_at_cmd("AT+ADDR?\r\n", 300, resp, sizeof(resp)) &&
            resp[0] != '\0') {
            /* 回读形如 `Addr:1`，要从文本里抠数字，不能直接 parse_u32。 */
            ok = (parse_u32_any(resp) == (uint32_t)LORA_LOCAL_ADDR);
            if (!ok) {
                ESP_LOGW(TAG, "AT+ADDR 回读 = \"%s\"（期望 %u）", resp,
                         (unsigned)LORA_LOCAL_ADDR);
            } else {
                ESP_LOGI(TAG, "AT+ADDR 回读确认 = \"%s\"", resp);
            }
        }
    }

    s_local_addr = (uint8_t)(ok ? LORA_LOCAL_ADDR : 0u);
    s_peer_addr = (uint8_t)(ok ? LORA_PEER_ADDR : 0u);

    portENTER_CRITICAL(&s_mux);
    s_snap.local_addr = s_local_addr;
    s_snap.peer_addr = s_peer_addr;
    s_snap.addr_unicast = ok;
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "地址：本机=%u 对端=%u ⇒ %s", (unsigned)s_local_addr,
             (unsigned)s_peer_addr,
             ok ? "射频层定向传输" : "AT+ADDR 不可用，回退广播 0");
}

/**
 * 协议编解码开机自检（只跑一次，不参与收发）。
 * 🔴 目的不是「跑通正常路径」，而是**故障注入**：
 *    · 标准向量 CRC：CRC-16/CCITT-FALSE("123456789") 必须等于 0x29B1
 *      —— 这条是与外部世界对齐的唯一锚点，否则两端「同错同对」看不出来；
 *    · 单比特翻转、帧长增减、SOF/版本篡改必须全部被拒；
 *    · 缓冲不足、载荷超限必须返回 0 而不是越界写；
 *    · 16 位序号回绕方向必须正确（0 比 0xFFFF 新）。
 */
static void proto_selftest(void) {
    uint8_t f[LP_MAX_FRAME];
    uint8_t g[LP_MAX_FRAME];
    uint8_t data[LP_MAX_DATA];
    char hex[LP_MAX_HEX];
    lp_frame_t fr;
    int pass = 0;
    int total = 0;
    uint16_t n;

#define LP_CK(cond)                 \
    do {                            \
        total++;                    \
        if (cond) { pass++; }       \
    } while (0)

    /* 1. 标准向量（独立于本实现的外部判据） */
    {
        const char *v = "123456789";
        LP_CK(lp_crc16((const uint8_t *)v, 9u) == 0x29B1u);
    }
    /* 2. 空载荷 ACK */
    n = lp_build(f, sizeof(f), (uint8_t)LP_TYPE_ACK, 2u, 1u, 0x1234u, NULL, 0u);
    LP_CK(n == 9u);
    LP_CK(lp_parse(f, n, &fr) && fr.type == (uint8_t)LP_TYPE_ACK &&
          fr.src == 2u && fr.dst == 1u && fr.seq == 0x1234u && fr.len == 0u);
    /* 3. 典型 4 B 载荷 + HEX 往返 */
    for (int i = 0; i < 4; ++i) {
        data[i] = (uint8_t)(0xA0 + i);
    }
    n = lp_build(f, sizeof(f), (uint8_t)LP_TYPE_REQ, 1u, 2u, 7u, data, 4u);
    LP_CK(n == 13u);
    LP_CK(lp_to_hex(f, n, hex, sizeof(hex)) == 26u);
    LP_CK(lp_from_hex(hex, 26u, g, sizeof(g)) == 13u);
    LP_CK(memcmp(f, g, 13) == 0);
    /* 4. 满载荷 64 B ⇒ 73 B 帧 */
    for (int i = 0; i < 64; ++i) {
        data[i] = (uint8_t)i;
    }
    n = lp_build(f, sizeof(f), (uint8_t)LP_TYPE_REQ, 1u, 2u, 0xFFFFu, data, 64u);
    LP_CK(n == 73u);
    LP_CK(lp_parse(f, n, &fr) && fr.len == 64u && memcmp(fr.data, data, 64) == 0);
    /* 5. 逐位翻转：每一字节的 bit0 翻转都必须被 CRC 拒掉 */
    n = lp_build(f, sizeof(f), (uint8_t)LP_TYPE_REQ, 1u, 2u, 9u, data, 4u);
    for (uint16_t i = 0; i < n; ++i) {
        memcpy(g, f, n);
        g[i] ^= 0x01u;
        LP_CK(!lp_parse(g, n, &fr));
    }
    /* 6. 帧长/帧头/版本篡改 */
    memcpy(g, f, n);
    LP_CK(!lp_parse(g, (uint16_t)(n - 1u), &fr));
    LP_CK(!lp_parse(g, (uint16_t)(n + 1u), &fr));
    memcpy(g, f, n);
    g[0] = 0x5Au;
    LP_CK(!lp_parse(g, n, &fr));
    memcpy(g, f, n);
    g[1] = 0x2Fu;                       /* VER=2 / TYPE=15 */
    LP_CK(!lp_parse(g, n, &fr));
    /* 7. 容量与长度边界 */
    LP_CK(lp_build(g, 12u, (uint8_t)LP_TYPE_REQ, 1u, 2u, 1u, data, 4u) == 0u);
    LP_CK(lp_build(g, sizeof(g), (uint8_t)LP_TYPE_REQ, 1u, 2u, 1u, data, 65u) == 0u);
    /* 8. 序号回绕 + 非法 HEX */
    LP_CK(lp_seq_newer(0u, 0xFFFFu));
    LP_CK(!lp_seq_newer(0xFFFFu, 0u));
    LP_CK(lp_seq_newer(100u, 99u));
    LP_CK(lp_from_hex("GG", 2u, g, sizeof(g)) == 0u);
    LP_CK(lp_from_hex("ABC", 3u, g, sizeof(g)) == 0u);

#undef LP_CK

    if (pass == total) {
        ESP_LOGI(TAG, "协议自检 PASS %d/%d（含 CRC 标准向量 0x29B1）", pass, total);
    } else {
        ESP_LOGE(TAG, "协议自检 FAIL %d/%d —— 帧格式实现有误，勿信链路统计！",
                 pass, total);
    }
}

#if APP_LORA_SHADOW && APP_LORA_SHADOW_SELFTEST
/**
 * M8-1.5 S1B 在线 malformed 帧用例（仅测试构建 -DAPP_LORA_SHADOW_SELFTEST=1）。
 * 通过真实路径 feed_bytes(+NNMI 文本) → process_line → C lp_parse → lora_shadow_offer
 * 各注入一次，用于覆盖 ok_ok / rej_rej 与 why_* 归因桶。仅在 lora_task 启动后
 * 主循环前调用（lora_task 独占行缓冲与 C 快照）。
 */
static void lora_rx_selftest_inject(void) {
    uint8_t fr[LP_MAX_FRAME + 1u];
    const uint8_t payload[4] = {0x11u, 0x22u, 0x33u, 0x44u};
    char line[LP_MAX_HEX + 32];
    char hex[LP_MAX_HEX];
    bool dummy_ack = false;
    int injected = 0;

    reset_line();

#define INJECT_LINE(raw_ptr, raw_n)                                            \
    do {                                                                      \
        const uint16_t _n = (uint16_t)(raw_n);                                \
        (void)lp_to_hex((raw_ptr), _n, hex, sizeof(hex));                     \
        const int _l = snprintf(line, sizeof(line), "+NNMI:2,%u,%s,-50\r\n",  \
                                (unsigned)_n, hex);                           \
        if (_l > 0 && _l < (int)sizeof(line)) {                               \
            feed_bytes((const uint8_t *)line, _l, 0xFFFFu, &dummy_ack);       \
            injected++;                                                       \
        }                                                                     \
    } while (0)

    /* 1) 合法 BEAT（type=3，不触发回 ACK 的发送分支）→ 两侧接受 → ok_ok */
    {
        const uint16_t n = lp_build(fr, sizeof(fr), (uint8_t)LP_TYPE_BEAT, 2u, 1u,
                                    0x0101u, payload, 4u);
        if (n != 0u) INJECT_LINE(fr, n);
    }

    /* 2) 合法 CRC 但未知类型 type=0x0F：C 与 Blood 的 lp_parse 都不校验 type
     *    → 两侧接受 → ok_ok + type_unknown++ */
    {
        const uint16_t n = lp_build(fr, sizeof(fr), 0x0Fu, 2u, 1u,
                                    0x0102u, payload, 4u);
        if (n != 0u) INJECT_LINE(fr, n);
    }

    /* 3) CRC 错（翻末字节）→ rej_rej, why_crc */
    {
        const uint16_t n = lp_build(fr, sizeof(fr), (uint8_t)LP_TYPE_BEAT, 2u, 1u,
                                    0x0103u, payload, 4u);
        if (n != 0u) {
            fr[n - 1u] ^= 0xFFu;
            INJECT_LINE(fr, n);
        }
    }

    /* 4) SOF 错 → rej_rej, why_sof */
    {
        const uint16_t n = lp_build(fr, sizeof(fr), (uint8_t)LP_TYPE_BEAT, 2u, 1u,
                                    0x0104u, payload, 4u);
        if (n != 0u) {
            fr[0] = 0x5Au;
            INJECT_LINE(fr, n);
        }
    }

    /* 5) 版本错（ver=2，重算 CRC 保证仅版本不合法）→ rej_rej, why_ver */
    {
        const uint16_t n = lp_build(fr, sizeof(fr), (uint8_t)LP_TYPE_BEAT, 2u, 1u,
                                    0x0105u, payload, 4u);
        if (n != 0u) {
            fr[1] = (uint8_t)((2u << 4) | (fr[1] & 0x0Fu));
            const uint16_t crc = lp_crc16(fr, (uint16_t)(n - 2u));
            fr[n - 2u] = (uint8_t)(crc & 0xFFu);
            fr[n - 1u] = (uint8_t)((crc >> 8) & 0xFFu);
            INJECT_LINE(fr, n);
        }
    }

    /* 6) 帧长与 LEN 字段不符（合法帧尾部多 1 字节）→ rej_rej, why_lf */
    {
        const uint16_t n = lp_build(fr, sizeof(fr), (uint8_t)LP_TYPE_BEAT, 2u, 1u,
                                    0x0106u, payload, 4u);
        if (n != 0u && (uint32_t)n + 1u <= (uint32_t)LP_MAX_FRAME) {
            fr[n] = 0x00u;
            INJECT_LINE(fr, (uint16_t)(n + 1u));
        }
    }

    /* 7) 长度过短（5 B < LP_MIN_FRAME=9）→ rej_rej, why_len */
    {
        const uint8_t shortf[5] = {0xA5u, 0x13u, 0x02u, 0x01u, 0x55u};
        INJECT_LINE(shortf, 5u);
    }

#if APP_LORA_SHADOW_SELFTEST >= 2
    /* 9) 分歧桶强制注入（SELFTEST=2/3/4，仅测试构建）：
     *    C 与 Blood 的 lp_parse 校验条件完全一致（且均不校验 type），真实帧
     *    无法构造 ok_rej/rej_ok/field_diff：malformed 帧两侧同拒、未知 type 两侧同受理。
     *    故用 lora_shadow_selftest_force_bucket() 强制下一条被处理的 item 落入指定桶，
     *    验证差异日志（DIFF#1）与红线自动熔断：
     *      SELFTEST=2 → field_diff（c_ok=true 日志分支）
     *      SELFTEST=3 → ok_rej（c_ok=true 日志分支）
     *      SELFTEST=4 → rej_ok（c_ok=false 日志分支，用 CRC 错帧） */
    vTaskDelay(pdMS_TO_TICKS(200));
    {
        const uint8_t forced = (uint8_t)(APP_LORA_SHADOW_SELFTEST);
        lora_shadow_selftest_force_bucket(forced);
        const uint16_t n = lp_build(fr, sizeof(fr), (uint8_t)LP_TYPE_BEAT, 2u, 1u,
                                    0x0F01u, payload, 4u);
        if (n != 0u) {
            if (forced == 4u) {
                fr[n - 1u] ^= 0xFFu; /* C 拒绝、B 被迫接受 → rej_ok */
            }
            INJECT_LINE(fr, n);
        }
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    {
        lora_shadow_stats_t fst;
        lora_shadow_get_stats(&fst);
        const uint32_t forced_cnt =
            (APP_LORA_SHADOW_SELFTEST == 2) ? fst.field_diff :
            (APP_LORA_SHADOW_SELFTEST == 3) ? fst.ok_rej : fst.rej_ok;
        const bool ok = (fst.fused == 1u && fst.diff_logged == 1u &&
                         forced_cnt == 1u && fst.processed == 8u &&
                         fst.ok_ok == 2u && fst.rej_rej == 5u &&
                         fst.traps == 0u && fst.exec_fail == 0u);
        if (ok) {
            ESP_LOGI(TAG,
                     "SELFTEST DIFF-FUSE PASS: mode=%d fused=%lu fdiff=%lu ok_rej=%lu "
                     "rej_ok=%lu difflog=%lu proc=%lu",
                     (int)(APP_LORA_SHADOW_SELFTEST), (unsigned long)fst.fused,
                     (unsigned long)fst.field_diff, (unsigned long)fst.ok_rej,
                     (unsigned long)fst.rej_ok, (unsigned long)fst.diff_logged,
                     (unsigned long)fst.processed);
        } else {
            ESP_LOGE(TAG,
                     "SELFTEST DIFF-FUSE FAIL: mode=%d fused=%lu fdiff=%lu ok_rej=%lu "
                     "rej_ok=%lu difflog=%lu proc=%lu",
                     (int)(APP_LORA_SHADOW_SELFTEST), (unsigned long)fst.fused,
                     (unsigned long)fst.field_diff, (unsigned long)fst.ok_rej,
                     (unsigned long)fst.rej_ok, (unsigned long)fst.diff_logged,
                     (unsigned long)fst.processed);
        }
    }
#else
    /* 8) M8-1.5 审计三：fuse/drain 注入验证（仅 SELFTEST 构建）。
     *    ① 先让出 200ms 让消费者把上面 7 条处理完（桶计数落定）；
     *    ② lora_task（core1 优先级 3，高于同核消费者 p1）内连续灌入 24 条合法
     *       BEAT：前 16 条填满静态队列，第 17 条 xQueueSend 失败 ⇒ dropped 达阈值
     *       ⇒ 自动熔断；其后 7 条计入 fused_skips；
     *    ③ 让出 300ms 让消费者排空队列（熔断后只丢弃，不再调用 Executor/Blood）；
     *    ④ 读统计打印 SELFTEST FUSE PASS/FAIL。 */
    vTaskDelay(pdMS_TO_TICKS(200));
    {
        const uint16_t bn = lp_build(fr, sizeof(fr), (uint8_t)LP_TYPE_BEAT, 2u, 1u,
                                     0x0F00u, payload, 4u);
        for (int i = 0; i < 24 && bn != 0u; ++i) {
            INJECT_LINE(fr, bn);
        }
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    {
        lora_shadow_stats_t fst;
        lora_shadow_get_stats(&fst);
        const bool fuse_ok =
            (fst.fused == 1u && fst.dropped >= 1u && fst.fused_skips >= 1u &&
             fst.processed == 7u && fst.ok_ok == 2u && fst.rej_rej == 5u &&
             fst.fused_drained >= 1u);
        if (fuse_ok) {
            ESP_LOGI(TAG,
                     "SELFTEST FUSE PASS: fused=%lu drop=%lu fskip=%lu fdrain=%lu "
                     "proc=%lu ok_ok=%lu rej_rej=%lu",
                     (unsigned long)fst.fused, (unsigned long)fst.dropped,
                     (unsigned long)fst.fused_skips, (unsigned long)fst.fused_drained,
                     (unsigned long)fst.processed, (unsigned long)fst.ok_ok,
                     (unsigned long)fst.rej_rej);
        } else {
            ESP_LOGE(TAG,
                     "SELFTEST FUSE FAIL: fused=%lu drop=%lu fskip=%lu fdrain=%lu "
                     "proc=%lu ok_ok=%lu rej_rej=%lu",
                     (unsigned long)fst.fused, (unsigned long)fst.dropped,
                     (unsigned long)fst.fused_skips, (unsigned long)fst.fused_drained,
                     (unsigned long)fst.processed, (unsigned long)fst.ok_ok,
                     (unsigned long)fst.rej_rej);
        }
    }
#endif /* APP_LORA_SHADOW_SELFTEST >= 2 */

#undef INJECT_LINE

    reset_line();
    ESP_LOGI(TAG,
             "S1B selftest: 注入 %d 条帧（合法/未知类型/CRC/SOF/版本/长度/帧长失配），"
             "经真实 +NNMI→process_line→C+影子路径",
             injected);
}
#endif /* APP_LORA_SHADOW && APP_LORA_SHADOW_SELFTEST */

/**
 * 发起方 A：每轮 10 帧 REQ，逐帧等 SEQ 匹配的 ACK；超时按 LORA_MAX_TRIES
 * 重传，一轮完成即重开，无限循环。
 * 严格请求-应答 ⇒ 半双工不会自撞；对端不通只记 timeout 并推进下一槽，
 * 绝不死锁。定向模式下连续失败 ⇒ 自动回退广播（地址配错也能自愈）。
 */
static void lora_task(void *arg) {
    (void)arg;
    uint32_t round_no = 0;
    uint8_t  fail_streak = 0;
    bool     at_ok;

    ESP_LOGI(TAG, "lora_task 运行记录：core=%d prio=%d stack=%d cfg_core=%d",
             (int)xTaskGetCoreID(NULL), LORA_TASK_PRIO, LORA_TASK_STACK,
             (int)APP_LORA_CORE);

    /* 让模块先完成自己的上电启动；期间 RX 缓冲已在驱动里，数据不会丢。 */
    vTaskDelay(pdMS_TO_TICKS(LORA_BOOT_DELAY_MS));

    proto_selftest();   /* 先验编解码，再谈链路统计 */

    at_ok = lora_enter_at();
    if (at_ok) {
        lora_setup_addr();
    }

#if APP_LORA_SHADOW && APP_LORA_SHADOW_SELFTEST
    /* S1B 测试构建：经真实 +NNMI 文本/process_line 路径注入一次 malformed 帧集 */
    lora_rx_selftest_inject();
#endif

    for (;;) {
        lora_snapshot_t snap;

        round_no++;
        portENTER_CRITICAL(&s_mux);
        s_snap.round = round_no;
        s_snap.slot = 0;
        s_snap.round_hit = 0;
        portEXIT_CRITICAL(&s_mux);
        set_tag("ROUND START");

        /* 每轮自愈进 AT 模式：模块可能因意外复位回到出厂透传模式。
           实测重复发 `+++\r\n` 无害（21:00 版每 22 s 一次仍回 OK）。 */
        if (!at_ok) {
            at_ok = lora_enter_at();
            if (at_ok) {
                lora_setup_addr();
            }
        } else {
            (void)lora_at_cmd(LORA_ENTER_AT, 600, NULL, 0);
        }

        for (unsigned slot = 1u; slot <= LORA_SLOTS_PER_ROUND; ++slot) {
            uint8_t  data[4];
            uint16_t seq;
            bool     acked = false;
            uint32_t total;

            s_payload_ctr++;
            total = s_payload_ctr;
            data[0] = (uint8_t)(total & 0xFFu);
            data[1] = (uint8_t)((total >> 8) & 0xFFu);
            data[2] = (uint8_t)((total >> 16) & 0xFFu);
            data[3] = (uint8_t)((total >> 24) & 0xFFu);
            seq = ++s_seq;

            portENTER_CRITICAL(&s_mux);
            s_snap.slot = (uint8_t)slot;
            s_snap.tx_frames++;
            portEXIT_CRITICAL(&s_mux);

            for (unsigned attempt = 1u; attempt <= LORA_MAX_TRIES; ++attempt) {
                const uint8_t dst = s_peer_addr;
                if (send_frame((uint8_t)LP_TYPE_REQ, dst, seq, data, 4u) == 0) {
                    ESP_LOGW(TAG, "R%u S%u 帧写出失败（AT+SEND 组帧错误）",
                             (unsigned)round_no, slot);
                    break;
                }
                if (attempt > 1u) {
                    portENTER_CRITICAL(&s_mux);
                    s_snap.tx_retry++;
                    portEXIT_CRITICAL(&s_mux);
                    ESP_LOGW(TAG, "R%u S%u SEQ=%u 重传 #%u",
                             (unsigned)round_no, slot, (unsigned)seq,
                             attempt - 1u);
                }
                if (drain_for_ack(seq, LORA_ACK_WAIT_MS)) {
                    acked = true;
                    break;
                }
            }

            if (acked) {
                fail_streak = 0u;
                portENTER_CRITICAL(&s_mux);
                s_snap.rx_hit++;
                if (s_snap.round_hit < (uint8_t)LORA_SLOTS_PER_ROUND) {
                    s_snap.round_hit++;
                }
                total = s_snap.rx_hit;
                portEXIT_CRITICAL(&s_mux);
                ESP_LOGI(TAG, "R%u S%u/%u SEQ=%u ACK OK（累计 %u）",
                         (unsigned)round_no, slot,
                         (unsigned)LORA_SLOTS_PER_ROUND, (unsigned)seq,
                         (unsigned)total);
            } else {
                portENTER_CRITICAL(&s_mux);
                s_snap.timeouts++;
                s_snap.seq_gap++;
                portEXIT_CRITICAL(&s_mux);
                set_tag("NO ACK");
                ESP_LOGW(TAG, "R%u S%u/%u SEQ=%u 未确认（%u 次尝试）",
                         (unsigned)round_no, slot,
                         (unsigned)LORA_SLOTS_PER_ROUND, (unsigned)seq,
                         (unsigned)LORA_MAX_TRIES);

                if (s_snap.addr_unicast &&
                    ++fail_streak >= (uint8_t)LORA_FAIL_STREAK_MAX) {
                    fail_streak = 0u;
                    s_peer_addr = 0u;   /* 退回广播，先保住链路 */
                    portENTER_CRITICAL(&s_mux);
                    s_snap.peer_addr = 0u;
                    s_snap.addr_unicast = false;
                    portEXIT_CRITICAL(&s_mux);
                    set_tag("BCAST FALLBACK");
                    ESP_LOGW(TAG,
                             "定向连续 %u 帧失败 ⇒ 回退广播地址 0（下级轮次重配）",
                             (unsigned)LORA_FAIL_STREAK_MAX);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(LORA_SLOT_GAP_MS));
        }

        lora_probe_get_snapshot(&snap);
        ESP_LOGI(TAG,
                 "=== ROUND %u DONE: TX=%u ACK=%u RETRY=%u FAIL=%u "
                 "CRC_ERR=%u DUP=%u THIS=%u/%u ===",
                 (unsigned)round_no, (unsigned)snap.tx_frames,
                 (unsigned)snap.rx_hit, (unsigned)snap.tx_retry,
                 (unsigned)snap.timeouts, (unsigned)snap.crc_err,
                 (unsigned)snap.rx_dup, (unsigned)snap.round_hit,
                 (unsigned)LORA_SLOTS_PER_ROUND);
        vTaskDelay(pdMS_TO_TICKS(LORA_ROUND_GAP_MS));
    }
}

void lora_probe_start(void) {
    if (s_started) {
        return;
    }

    /* 🔴 不用 ESP_ERROR_CHECK：任何一步失败都只降级记日志并放弃自检，
       绝不让一个可选外设拖垮已验收的启动流程（陷阱 3）。 */
    const uart_config_t cfg = {
        .baud_rate = LORA_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(LORA_UART, LORA_RX_BUF, LORA_TX_BUF,
                                        0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART1 驱动安装失败(%s)：LoRa 自检不可用",
                 esp_err_to_name(err));
        return;
    }
    err = uart_param_config(LORA_UART, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART1 参数配置失败(%s)", esp_err_to_name(err));
        uart_driver_delete(LORA_UART);
        return;
    }
    /* 🔴 下面两项诊断必须在 set_pin **之前**：此刻 UART1 的 TX 还没经 GPIO
       矩阵连到 GPIO17，内部回环不会往模块灌字节、不会触发空口发射。 */
    log_rx_idle_level();
    const bool lb_ok = uart1_loopback_selftest();

    /* 5 参数形式：6.1 的可变参数宏展开为 _uart_set_pin4，RTS/CTS 不用。 */
    err = uart_set_pin(LORA_UART, LORA_TX_GPIO, LORA_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART1 引脚映射失败(%s)", esp_err_to_name(err));
        uart_driver_delete(LORA_UART);
        return;
    }
    (void)uart_flush_input(LORA_UART);

    portENTER_CRITICAL(&s_mux);
    s_snap.uart_ready = true;
    s_snap.loopback_ok = lb_ok;
    s_snap.baud = LORA_BAUD;
    portEXIT_CRITICAL(&s_mux);
    s_started = true;

    const BaseType_t ok = (APP_LORA_CORE >= 0)
        ? xTaskCreatePinnedToCore(lora_task, "lora_probe",
                                  LORA_TASK_STACK, NULL,
                                  LORA_TASK_PRIO, NULL,
                                  (BaseType_t)APP_LORA_CORE)
        : xTaskCreate(lora_task, "lora_probe",
                      LORA_TASK_STACK, NULL,
                      LORA_TASK_PRIO, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "自检任务创建失败：UART1 已占用但无探针");
        portENTER_CRITICAL(&s_mux);
        s_snap.uart_ready = false;
        portEXIT_CRITICAL(&s_mux);
        return;
    }

    ESP_LOGI(TAG,
             "TP1110-MK20 协议链路就绪：UART1 TX=GPIO17 RX=GPIO18 8N1 115200；"
             "RST=GPIO16 高阻不驱动；帧=%u..%u B（SOF+VT+SRC+DST+SEQ+LEN+"
             "DATA+CRC16），每轮 %u 帧 REQ，等 ACK %d ms / 最多 %u 次；"
             "目标地址 %u（AT+ADDR 生效则点对点定向，否则广播 0）",
             (unsigned)LP_MIN_FRAME, (unsigned)LP_MAX_FRAME,
             (unsigned)LORA_SLOTS_PER_ROUND, LORA_ACK_WAIT_MS,
             (unsigned)LORA_MAX_TRIES, (unsigned)LORA_PEER_ADDR);
}

void lora_probe_get_snapshot(lora_snapshot_t *out) {
    if (out == NULL) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    *out = s_snap;
    out->last_reply_ms = (s_last_reply_us > 0)
                             ? (uint32_t)((now_us - s_last_reply_us) / 1000)
                             : 0xFFFFFFFFu;
    portEXIT_CRITICAL(&s_mux);
}

void lora_probe_get_c_stats(lora_c_stats_t *out) {
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_c_mux);
    *out = s_c_stats;
    portEXIT_CRITICAL(&s_c_mux);
}

#else /* !APP_LORA_TEST —— 默认构建：不占 UART1、不建任务、不建屏 */

void lora_probe_start(void) {}

void lora_probe_get_snapshot(lora_snapshot_t *out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->last_reply_ms = 0xFFFFFFFFu;
    }
}

void lora_probe_get_c_stats(lora_c_stats_t *out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
}

#endif

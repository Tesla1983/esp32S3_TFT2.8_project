#pragma once

/*
 * TP1110-MK20 LoRa 模块 / UART1 链路自检（主版本树，2026-11-14）
 *
 * 接线（用户 18:23 确认已接好）：
 *   ESP32-S3 GPIO17 (U1TXD) → 模块脚 3 AT_RXD
 *   ESP32-S3 GPIO18 (U1RXD) ← 模块脚 4 AT_TXD
 *   ESP32-S3 GPIO16         → 模块脚 2 RST   🔴 本轮**不配置、不驱动**
 *   VCC 3.3V / GND 共地 / 先装天线
 *
 * 🔴 为什么不驱动 RST（硬件安全禁令第 0 条）：
 *    模块 RST 内部已有上拉到 VCC，空闲即为高，模块能正常启动，
 *    不需要 MCU 给复位脉冲。脚 2 若接到 GPIO16，把 GPIO16 留成
 *    **上电默认高阻输入**就不会产生任何灌电流路径；反过来若配置成
 *    推挽输出去拉高/拉低，一旦用户把 VCC 接成 5V，RST 上拉会把
 *    高于 3.6V 的电平经管脚灌进 ESP32-S3。等拿到模块手册、确认
 *    供电确为 3.3V 后，再按「开漏 + 拉低 ≥5 ms」补复位能力。
 *
 * 指令集来源：**官方《TP1110-MK20 使用说明书 V1.1》**（2026-11-14 用户提供）。
 *    · §4.4 出厂默认**数据透传模式**，不解析 AT 命令 ⇒ 必须先 `+++` 进 AT 模式；
 *    · §5.1 命令以 `at+` 开头、`\r\n` 结尾，大小写不敏感；**没有裸 `AT` 命令**；
 *    · §5.2.10 发送 `AT+SEND=<addr>,<len>,<hexdata>\r\n`，addr=0 广播；
 *      接收方在 AT 串口输出 `+NNMI:<addr>,<len>,<data>,<-rssi>`；
 *    · §5.2 可用：AT+VER? / AT+UART? / AT+EUI? / AT+FREQ? / AT+PWR? / AT+SYMBOL?；
 *    · 返回 OK / SENT OK / ERROR / ERROR,1 / ERROR,2 / ERROR,4。
 *
 * 🟢 2026-11-14 23:10 起本层升级为**双节点互发实验**（用户要求）：
 *    ESP32-S3 = 发起方 A（地址 1），RA6E2 = 应答方 B（地址 2）。每轮 A 发 10 帧
 *    REQ，DATA 为 4 B 小端端到端计数器，由 `lp_build` 组进整帧协议
 *    （SOF+VT+SRC+DST+SEQ+LEN+DATA+CRC16）；A 逐帧等匹配 SEQ 的 ACK（最多 3 次
 *    重传），B 收到 REQ 立即回 ACK。严格请求-应答 ⇒ 同频半双工不会自撞；
 *    一轮 10 次完成后 round++ 重新开始，**无限循环**（射频层点对点定向，
 *    AT+ADDR 不可用时回退广播 0）。
 *    单帧超时 2 s 只记 timeout 并推进下一槽位 ⇒ 对端不通也绝不死锁。
 *    本层仍把模块返回的**原始字节**以 HEX + ASCII 原样呈现，不解释字段。
 *
 * 线程模型：
 *   · lora_probe_start() 在 app_main 里调用，只建 UART 驱动与一个任务；
 *   · 任务内独占 UART1 读写 + 打日志，快照走 s_mux 临界区发布；
 *   · lora_probe_get_snapshot() 任意任务可调（sensor_display_task 用），
 *     临界区内只做标量拷贝，不调外部函数、不分配内存、不阻塞。
 *
 * 开关：APP_LORA_TEST=0（默认）时本文件与 gui_lora.c 都是空 stub，
 *      不占 UART1、不建任务、不建屏 ⇒ 已验收固件行为逐字节不变。
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 屏面最多展示最近一帧的前 N 个字节（HEX + ASCII 各一行）。 */
#define LORA_PROBE_HEX_N 8

typedef struct {
    bool uart_ready;        /* driver_install / param_config / set_pin 全部成功 */
    bool loopback_ok;       /* UART1 芯片内部回环收发自检通过 ⇒ 固件侧链路完好 */
    uint32_t probe_count;   /* 已发出的 AT 握手次数 */
    uint32_t reply_frames;  /* 收到过数据的读取帧数（>0 即证明链路有回显） */
    uint32_t baud;          /* 当前探测所用的 UART1 波特率 */
    bool locked;            /* 已收到回显、锁定当前探测组合 */
    uint32_t rx_bytes;      /* 累计收到字节数 */
    uint32_t last_reply_ms; /* 距最近一次收到数据的时间；从未收到 = 0xFFFFFFFF */
    uint8_t last_hex[LORA_PROBE_HEX_N];       /* 最近一帧前 N 字节原值 */
    char last_ascii[LORA_PROBE_HEX_N + 1];    /* 同上，不可打印字符替 '.' */
    uint8_t last_len;       /* 本次展示的有效字节数 0..N */
    uint32_t seq;           /* 每收到一帧 +1，供屏面节流判变化 */

    /* ── 双节点互发实验（2026-11-14 23:10）───────────────────────────── */
    uint32_t round;         /* 当前轮次，从 1 开始，每完成 10 帧 +1，无限循环 */
    uint8_t  slot;          /* 本轮第几次发送，1..10（0 = 尚未开始） */
    uint32_t tx_frames;     /* 累计发出的 REQ 帧数（不含重传） */
    uint32_t rx_hit;        /* 累计收到并校验通过的 ACK 数（＝被确认的帧） */
    uint8_t  round_hit;     /* 本轮已确认的次数 0..10 */
    uint32_t timeouts;      /* 累计「重传到上限仍未确认」的帧数 */
    char     last_tag[16];  /* 最近一条关键事件：ACK OK / RETRY / CRC ERR ... */

    /* ── 完整帧协议（2026-11-15 00:40，SEQ+CRC16+ACK 重传 + 点对点定向）──
     * 判据从「载荷子串匹配」升级为「CRC 正确的帧且 SEQ 匹配」，
     * 因此下面这些计数器才是真正的链路质量指标。 */
    uint8_t  local_addr;    /* 本机模块地址：AT+ADDR 生效后的值；失败为 0 */
    uint8_t  peer_addr;     /* 当前实际使用的目标地址（0＝广播回退） */
    bool     addr_unicast;  /* true ＝射频层点对点定向；false ＝广播模式 */
    uint32_t tx_retry;      /* 累计重传次数 */
    uint32_t rx_ack;        /* 累计收到合法 ACK（含重复 ACK） */
    uint32_t rx_dup;        /* 累计因 SEQ 重复被丢弃的 ACK/REQ */
    uint32_t crc_err;       /* 累计 CRC / 帧长 / SOF 校验失败的帧数 */
    uint32_t seq_gap;       /* 累计序号跳变（对端丢帧）次数，以 REQ 侧计 */
    uint16_t last_seq;      /* 最近一次成功确认的 SEQ */
    int8_t   last_rssi;     /* 最近一帧的 RSSI（dBm）；见 rssi_valid */
    bool     rssi_valid;    /* 模块回显里是否带 RSSI 字段 */
} lora_snapshot_t;

/** 启动 UART1 自检；APP_LORA_TEST=0 时为空操作。幂等：重复调用不重复建任务。 */
void lora_probe_start(void);

/** 取快照（线程安全）；APP_LORA_TEST=0 时输出全零且 uart_ready=false。 */
void lora_probe_get_snapshot(lora_snapshot_t *out);

/* ── M8-1.5 S1B：C 路径干扰观测（OFF/ON 基线同口径）──────────────────────
 * 仅在 lora_task 上下文写入，读取走独立短临界区快照（不混入 s_mux）。
 * 定义见 docs/blood-shadow-bypass.md §7「C 干扰指标」。 */
typedef struct {
    uint32_t pl_calls;         /* process_line() 调用次数（含 parse 失败行） */
    uint64_t pl_sum_us;        /* process_line() 累计耗时（µs） */
    uint32_t pl_max_us;        /* process_line() 最大耗时（µs） */
    uint32_t uart_reads;       /* lora_task 内 uart 读取服务点次数 */
    uint32_t uart_gap_max_us;  /* 相邻服务点最大间隔（µs，含设计内 300/500ms 间隔） */
    uint32_t uart_buf_max;     /* uart_get_buffered_data_len() 峰值（字节） */
} lora_c_stats_t;

/** 取 C 干扰观测快照（短临界区拷贝）；APP_LORA_TEST=0 时输出全零。 */
void lora_probe_get_c_stats(lora_c_stats_t *out);

#ifdef __cplusplus
}
#endif

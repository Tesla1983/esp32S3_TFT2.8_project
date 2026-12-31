/**
 * @file lora_proto.h
 * @brief TP1110-MK20 空口应用层帧协议（ESP32-S3 侧实现，与 RA6E2 侧逐字节同构）。
 *
 * 背景：2026-11-15 00:13 双节点互发打通后，原始约定只是「固定 3 字节测试载荷
 * + 子串匹配」，存在四个硬缺陷：无校验（假命中）、无序号（重复/丢帧不可判）、
 * 无节点标识（多节点互相干扰）、无类型（无法扩展）。本模块只做**很薄**的一层：
 *
 *   ┌────┬──────┬─────┬─────┬───────┬─────┬──────────┬───────┐
 *   │SOF │VT    │SRC  │DST  │SEQ    │LEN  │DATA[LEN] │CRC16  │
 *   │1 B │1 B   │1 B  │1 B  │2 B LE │1 B  │0..64 B   │2 B LE │
 *   └────┴──────┴─────┴─────┴───────┴─────┴──────────┴───────┘
 *    0xA5  V/T   地址   目标  序号     长度   载荷      CCITT-FALSE
 *
 *   · VT：高 4 位 VER（本版 = 1），低 4 位 TYPE（1=REQ / 2=ACK / 3=BEAT）
 *   · DST = 0 表示广播；CRC 覆盖 SOF..DATA 全字段（不含 CRC 自身）
 *   · 整帧长度 = 9 + LEN；LEN ≤ 64 ⇒ 最长 73 B，空中 19.2 kbps 下 < 40 ms
 *
 * 🔴 设计约束（对齐项目红线）
 *   · 无动态内存：全部栈上定长缓冲，最大 LP_MAX_FRAME 字节；
 *   · 无浮点、无 libc 依赖（只用 <stdint.h> / <stdbool.h>），
 *     便于同一份逻辑搬到 RA6E2 与将来的 MCU；
 *   · 纯函数、无全局状态、无锁 ⇒ 可在任意任务/中断后处理上下文调用。
 *
 * 与硬件地址的关系：模块地址（AT+ADDR）负责**射频层**定向（设备只收广播或
 * 自身地址），本帧的 SRC/DST 负责**应用层**身份与过滤。两层互相独立：
 * 换模块、改地址都不用动协议。
 */
#ifndef LORA_PROTO_H
#define LORA_PROTO_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LP_SOF            0xA5u   /* 帧首字节，用于错位检测 */
#define LP_VER            1u      /* 本版协议版本 */
#define LP_MAX_DATA       64u     /* 载荷上限（62 B 留作将来扩展也够用） */
#define LP_HDR_LEN        7u      /* SOF+VT+SRC+DST+SEQ+LEN */
#define LP_CRC_LEN        2u
#define LP_MIN_FRAME      (LP_HDR_LEN + LP_CRC_LEN)              /* 9  */
#define LP_MAX_FRAME      (LP_HDR_LEN + LP_MAX_DATA + LP_CRC_LEN) /* 73 */
#define LP_MAX_HEX        (LP_MAX_FRAME * 2u + 1u)               /* 147 含 NUL */

/** 帧类型（VT 低 4 位）。 */
typedef enum {
    LP_TYPE_REQ  = 1,   /* 请求：对方必须回 ACK */
    LP_TYPE_ACK  = 2,   /* 应答：SEQ 回显被确认的请求序号，LEN 恒为 0 */
    LP_TYPE_BEAT = 3,   /* 心跳：不需要 ACK，用于链路保活（预留） */
} lp_type_t;

/** 解析结果。data 定长，未用部分不保证清零。 */
typedef struct {
    uint8_t  ver;
    uint8_t  type;
    uint8_t  src;
    uint8_t  dst;
    uint16_t seq;
    uint8_t  len;
    uint8_t  data[LP_MAX_DATA];
} lp_frame_t;

/** CRC-16/CCITT-FALSE：poly 0x1021，init 0xFFFF，不反射、不异或输出。 */
uint16_t lp_crc16(const uint8_t *p, uint16_t n);

/**
 * 组帧。返回整帧字节数；cap 不足或 len > LP_MAX_DATA 返回 0（不写越界）。
 * data 可为 NULL（len 必须为 0）。
 */
uint16_t lp_build(uint8_t *out, uint16_t cap, uint8_t type, uint8_t src,
                  uint8_t dst, uint16_t seq, const uint8_t *data, uint8_t len);

/**
 * 解帧。严格要求 n == 9 + LEN（不做流式重同步：AT 模式下 `+NNMI` 已给出
 * 明确长度，多字节少字节都说明解析错位，直接丢弃更安全）。
 */
bool lp_parse(const uint8_t *buf, uint16_t n, lp_frame_t *out);

/** 16 位序号比较：a 是否比 b 新（处理 0xFFFF→0x0000 回绕）。 */
bool lp_seq_newer(uint16_t a, uint16_t b);

/** 字节数组 → 大写 HEX 字符串（不带分隔符），返回写入长度（不含 NUL）。 */
uint16_t lp_to_hex(const uint8_t *in, uint16_t n, char *out, uint16_t cap);

/** HEX 字符串 → 字节数组。返回解码出的字节数；长度奇数或含非 HEX 返回 0。 */
uint16_t lp_from_hex(const char *in, uint16_t chars, uint8_t *out, uint16_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LORA_PROTO_H */

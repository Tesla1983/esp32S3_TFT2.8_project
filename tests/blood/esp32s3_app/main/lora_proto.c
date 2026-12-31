/**
 * @file lora_proto.c
 * @brief 空口应用层帧协议实现（ESP32-S3 侧）。纯函数、无全局状态。
 *
 * 与 RA6E2 侧 `src/lora/lora_proto.c` **逐字节同构**：两棵树互不写入是项目红线，
 * 因此代码是刻意复制的，改动必须两边同步（线格式一变就对不上）。
 */
#include "lora_proto.h"

#include <stddef.h>   /* NULL：ESP-IDF 侧由其它头间接带入，RA6E2/FSP 侧不会 */

uint16_t lp_crc16(const uint8_t *p, uint16_t n) {
    uint16_t crc = 0xFFFFu;
    if (p == NULL) {
        return crc;
    }
    for (uint16_t i = 0; i < n; ++i) {
        crc ^= (uint16_t)((uint16_t)p[i] << 8);
        for (uint8_t b = 0; b < 8u; ++b) {
            if ((crc & 0x8000u) != 0u) {
                crc = (uint16_t)((uint16_t)(crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

uint16_t lp_build(uint8_t *out, uint16_t cap, uint8_t type, uint8_t src,
                  uint8_t dst, uint16_t seq, const uint8_t *data, uint8_t len) {
    const uint16_t total = (uint16_t)(LP_HDR_LEN + (uint16_t)len + LP_CRC_LEN);
    uint16_t crc;

    if (out == NULL || len > LP_MAX_DATA || cap < total) {
        return 0u;
    }
    if (data == NULL && len != 0u) {
        return 0u;
    }

    out[0] = (uint8_t)LP_SOF;
    out[1] = (uint8_t)(((uint8_t)LP_VER << 4) | (uint8_t)(type & 0x0Fu));
    out[2] = src;
    out[3] = dst;
    out[4] = (uint8_t)(seq & 0xFFu);         /* 小端低字节 */
    out[5] = (uint8_t)((seq >> 8) & 0xFFu);  /* 小端高字节 */
    out[6] = len;
    for (uint8_t i = 0; i < len; ++i) {
        out[LP_HDR_LEN + i] = data[i];
    }

    crc = lp_crc16(out, (uint16_t)(LP_HDR_LEN + (uint16_t)len));
    out[total - 2u] = (uint8_t)(crc & 0xFFu);
    out[total - 1u] = (uint8_t)((crc >> 8) & 0xFFu);
    return total;
}

bool lp_parse(const uint8_t *buf, uint16_t n, lp_frame_t *out) {
    uint16_t crc_rx;
    uint16_t crc_calc;
    uint8_t  len;

    if (buf == NULL || out == NULL || n < LP_MIN_FRAME) {
        return false;
    }
    if (buf[0] != (uint8_t)LP_SOF) {
        return false;
    }

    out->ver  = (uint8_t)((buf[1] >> 4) & 0x0Fu);
    out->type = (uint8_t)(buf[1] & 0x0Fu);
    out->src  = buf[2];
    out->dst  = buf[3];
    out->seq  = (uint16_t)((uint16_t)buf[4] | ((uint16_t)buf[5] << 8));
    len       = buf[6];

    if (out->ver != (uint8_t)LP_VER || len > LP_MAX_DATA) {
        return false;
    }
    /* AT 模式已由 +NNMI 给出长度 ⇒ 严格等式，不做流式重同步。 */
    if ((uint16_t)(LP_HDR_LEN + (uint16_t)len + LP_CRC_LEN) != n) {
        return false;
    }

    crc_rx   = (uint16_t)((uint16_t)buf[n - 2u] | ((uint16_t)buf[n - 1u] << 8));
    crc_calc = lp_crc16(buf, (uint16_t)(LP_HDR_LEN + (uint16_t)len));
    if (crc_rx != crc_calc) {
        return false;
    }

    out->len = len;
    for (uint8_t i = 0; i < len; ++i) {
        out->data[i] = buf[LP_HDR_LEN + i];
    }
    return true;
}

bool lp_seq_newer(uint16_t a, uint16_t b) {
    /* 有符号差处理回绕：差在 (0, 32767] 内视为更新。 */
    return (int16_t)(uint16_t)(a - b) > 0;
}

static char lp_hex_digit(uint8_t v) {
    const uint8_t d = (uint8_t)(v & 0x0Fu);
    /* 分开写两个分支：三元运算符会把 '0'+d（int）与 unsigned 混用，
     * 在 -Wsign-compare 下报警，且 char 提升规则容易踩坑。 */
    if (d < 10u) {
        return (char)('0' + (char)d);
    }
    return (char)('A' + (char)(d - 10u));
}

static int8_t lp_hex_val(char c) {
    if (c >= '0' && c <= '9') {
        return (int8_t)(c - '0');
    }
    if (c >= 'A' && c <= 'F') {
        return (int8_t)(c - 'A' + 10);
    }
    if (c >= 'a' && c <= 'f') {
        return (int8_t)(c - 'a' + 10);
    }
    return -1;
}

uint16_t lp_to_hex(const uint8_t *in, uint16_t n, char *out, uint16_t cap) {
    if (out == NULL || (in == NULL && n != 0u) || cap < (uint16_t)(n * 2u + 1u)) {
        return 0u;
    }
    for (uint16_t i = 0; i < n; ++i) {
        out[2u * i]      = lp_hex_digit((uint8_t)(in[i] >> 4));
        out[2u * i + 1u] = lp_hex_digit(in[i]);
    }
    out[n * 2u] = '\0';
    return (uint16_t)(n * 2u);
}

uint16_t lp_from_hex(const char *in, uint16_t chars, uint8_t *out, uint16_t cap) {
    if (in == NULL || out == NULL || (chars & 1u) != 0u) {
        return 0u;
    }
    if (cap < (uint16_t)(chars / 2u)) {
        return 0u;
    }
    for (uint16_t i = 0; i < chars / 2u; ++i) {
        const int8_t hi = lp_hex_val(in[2u * i]);
        const int8_t lo = lp_hex_val(in[2u * i + 1u]);
        if (hi < 0 || lo < 0) {
            return 0u;
        }
        out[i] = (uint8_t)(((uint8_t)hi << 4) | (uint8_t)lo);
    }
    return (uint16_t)(chars / 2u);
}

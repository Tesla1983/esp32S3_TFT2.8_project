/**
 * @file lora_shadow.c
 * @brief M8-1.5 Blood LoRa 接收链影子旁路 —— S0 空 stub 实现。
 *
 * S0 仅打通编译开关与调用点，不引入 blood_bridge / libblood.a 链接，不改变任何业务行为。
 * 真实实现（静态队列 xQueueCreateStatic、静态栈阴影消费者任务、Blood Executor 初始化门控、
 * C/B 四类差分、DIAG_LORA_SH 1 Hz 输出）在 S1A/S1B 落地，见 docs/blood-shadow-bypass.md。
 */
#include "lora_shadow.h"

#include <string.h>

#if APP_LORA_SHADOW

void lora_shadow_init(void) {
    /* S1A：初始化静态队列/影子任务/Executor（失败只关闭影子）。S0 空 stub。 */
}

void lora_shadow_offer(const uint8_t *raw, uint16_t raw_len, bool c_ok,
                       const lp_frame_t *c_frame, uint8_t src, bool has_src,
                       int8_t rssi, bool has_rssi) {
    /* S0 空 stub：真实实现必须是非阻塞拷贝 + xQueueSend(..., 0)，无日志/堆/阻塞。 */
    (void)raw;
    (void)raw_len;
    (void)c_ok;
    (void)c_frame;
    (void)src;
    (void)has_src;
    (void)rssi;
    (void)has_rssi;
}

void lora_shadow_get_stats(lora_shadow_stats_t *out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
}

#else

/* APP_LORA_SHADOW=0：不产生任何代码/符号（仅保留一个文件级类型声明避免空单元告警）。 */
typedef int lora_shadow_off_unused_t;

#endif /* APP_LORA_SHADOW */

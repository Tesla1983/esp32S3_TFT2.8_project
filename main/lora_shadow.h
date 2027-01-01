/**
 * @file lora_shadow.h
 * @brief M8-1.5 Blood LoRa 接收链影子旁路 —— S1B 接口与统计结构。
 *
 * 设计见 docs/blood-shadow-bypass.md：
 *   · 注入点：process_line() 取得 C lp_parse() 结果后、业务分支前调用 lora_shadow_offer()，
 *     覆盖 parse_nnmi() 提取的全部原始帧（含 C 拒绝的帧）；
 *   · offer 仅做非阻塞投递，不得在 lora_task 内阻塞/打日志/分配堆；
 *   · 静态队列、影子消费者任务、Blood Executor、C/B 差分、DIAG_LORA_SH 均已实现；
 *   · APP_LORA_SHADOW=0（默认）时调用被编译掉，OFF 固件不链接 Blood、无任何行为变化；
 *   · APP_LORA_SHADOW_SELFTEST=1 仅测试构建：经真实 process_line 路径注入 malformed 帧集。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lora_proto.h"

#ifndef APP_LORA_SHADOW
#define APP_LORA_SHADOW 0
#endif

/* S1B 在线 malformed 帧自检开关（默认 0；仅测试构建置 1，走真实 process_line 路径） */
#ifndef APP_LORA_SHADOW_SELFTEST
#define APP_LORA_SHADOW_SELFTEST 0
#endif

/** 影子统计快照（由独立影子模块维护，不混入 lora 的 s_mux）。 */
typedef struct {
    uint32_t produced;
    uint32_t processed;
    uint32_t dropped;
    uint32_t qmax;            /* 消费者取出时队列深度峰值 = 取出后剩余 + 1（含本次取出项） */
    uint32_t ok_ok;
    uint32_t rej_rej;
    uint32_t ok_rej;
    uint32_t rej_ok;
    uint32_t field_diff;
    uint32_t traps;
    uint32_t exec_fail;
    uint32_t disabled;
    /* M8-1.5 审计加固：运行期自动熔断 + 任务心跳 + diff 现场日志计数 */
    uint32_t fused;             /* 1 = 红线触发自动熔断，影子已停止接收新 offer（保留统计快照） */
    uint32_t fused_skips;       /* 熔断后被抑制的 offer 次数 */
    uint32_t fused_drained;     /* 熔断后消费者只排空（不调用 Blood/Executor）的入队项数 */
    uint32_t heartbeat;         /* 影子消费者任务心跳（每次循环 +1；1 s 超时也递增） */
    uint32_t processed_delta;   /* 自上次 get_stats() 调用的 processed 增量（1 Hz DIAG 用） */
    uint32_t diff_logged;       /* 已打印的 diff_fail 现场日志数（上限 8） */
    /* ── S1B：独立 classify_raw 归因（仅对落入拒绝组合的帧；按 C lp_parse 检查顺序取首个失败原因）── */
    uint32_t why_sof;         /* len 范围内但 raw[0] != 0xA5 */
    uint32_t why_len;         /* raw_len < 9 或 > 73 */
    uint32_t why_ver;         /* (raw[1]>>4) != LP_VER */
    uint32_t why_lf;          /* LEN 字段 > 64 或 raw_len != 9 + LEN */
    uint32_t why_crc;         /* CRC16 不符（用 C lp_crc16 独立计算） */
    uint32_t why_none;        /* 独立分类认为合法却被拒绝（说明解析器语义分歧） */
    uint32_t type_unknown;    /* type 不在 {1,2,3} 的帧数（lp_parse 不校验 type，C/B 均可能接受） */
    uint32_t task_stack_hwm_bytes; /* 影子消费者任务栈水位（读取时查询填充，B） */
} lora_shadow_stats_t;

/** 初始化影子模块（S1A：静态队列/任务/Executor 初始化；失败只关闭影子不影响 lora_task）。 */
void lora_shadow_init(void);

/**
 * @brief 非阻塞投递一条原始帧到影子旁路。
 *
 * @param raw         parse_nnmi() 提取的原始二进制帧（含 C 拒绝的帧）
 * @param raw_len     原始帧长度
 * @param c_ok        C lp_parse() 的结果；c_ok==false 时 c_frame 字段未定义，不得读取
 * @param c_frame     C 解析结果（仅 c_ok==true 有效）
 * @param src         模块报告的源地址
 * @param has_src     是否带源地址字段
 * @param rssi        模块报告的 RSSI
 * @param has_rssi    是否带 RSSI 字段
 */
void lora_shadow_offer(const uint8_t *raw, uint16_t raw_len, bool c_ok,
                       const lp_frame_t *c_frame, uint8_t src, bool has_src,
                       int8_t rssi, bool has_rssi);

/** 读取影子统计快照（短临界区拷贝；任意任务上下文安全；processed_delta 为距上次调用的增量）。 */
void lora_shadow_get_stats(lora_shadow_stats_t *out);

#if APP_LORA_SHADOW && APP_LORA_SHADOW_SELFTEST
/**
 * 仅 SELFTEST 构建（正式构建不存在此接口）：强制下一条被消费者处理的 item 落入
 * 指定分歧桶 2=field_diff / 3=ok_rej / 4=rej_ok，用于验证差异日志与红线自动熔断。
 * 真实帧无法构造 C/Blood 分歧（两侧校验条件一致、均不校验 type），故用此注入。
 */
void lora_shadow_selftest_force_bucket(uint8_t bucket);
#endif

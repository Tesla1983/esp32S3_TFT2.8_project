# Blood 真实 LoRa 接收链影子旁路设计方案（M8-1.5 预备）

> 状态：设计草案（未实现、未改固件）。等 LoRa 硬件链路（对端 TP1110-MK20 / 真实接收流量）
> 就绪后按本方案实施。当前正式基线：C 主线 ELF `014523f9…`（M8-1.4.1 封存），Blood 版本锁 0.0.28，
> 不进入正式固件。

## 1. 目标与不变量

- 在**真实** UART1 → AT `+NNMI` → `parse_nnmi()` → `lp_parse()` 接收链上，验证 Blood 版
  `lp_parse` 与 C 权威实现在逐帧、逐字段上的一致程度；
- C 路径（解析、ACK/REQ 处理、统计、响应）**保持权威且行为不变**；
- 影子旁路**绝不阻塞** UART 接收 / `lora_task` / ISR；队列满即丢弃并计数；
- 影子自身故障（队列满、trap、Executor 停摆）只影响影子并可见，不影响正式业务；
- 编译开关 `APP_LORA_SHADOW` 默认 `0`（OFF），正式构建无任何链接/内存/行为变化。

## 2. 现有链路与注入点

实际代码（`main/lora_probe.c`，`lora_task` 优先级 3、栈 3072B、`xTaskCreate` 非固定核）：

```
UART1(115200) → lora_task
   └─ drain_for_ack()/uart_read_bytes → feed_bytes() → process_line(line,...)
        └─ parse_nnmi(line,..., raw≤73B, raw_len)   // 从 +NNMI 提取二进制帧
             └─ lp_parse(raw, raw_len, &fr)         // C 权威判定（CRC/长度/版本）
                  └─ ACK / REQ / BEAT 业务 + s_snap 统计 + send_frame()
```

**注入点**：`process_line()` 内刚取得 `lp_parse()` 结果处（业务分支之前），调用

```c
lora_shadow_offer(raw, raw_len, c_ok, &fr,
                  src, has_src, rssi, has_rssi);
```

- `parse_nnmi()` 成功提取的原始二进制帧都会进入影子（**包括** `lp_parse()` 拒绝的
  CRC 错 / 长度不符 / 版本错 / 未知类型帧），覆盖「C 接受/B 接受、C 拒绝/B 拒绝、
  C 接 B 拒、C 拒 B 接」四种组合；
- `parse_nnmi()` 失败的 AT 行格式错误不进入影子（仅覆盖 `lora_proto` 二进制帧解析）；
- 调用点周围不引入日志、SPI、锁等待；`APP_LORA_SHADOW=0` 时该调用为空内联/无操作。

## 3. 影子数据结构与队列

```c
#define LORA_SHADOW_Q_LEN 16

typedef struct {
    uint8_t  raw[LP_MAX_FRAME];   /* 73 B，原样复制（含被 C 拒绝的帧） */
    uint8_t  raw_len;
    uint8_t  c_ok;                /* C lp_parse 结果 */
    lp_frame_t c_frame;           /* c_ok=1 时有效（72 B） */
    uint8_t  src;  int8_t rssi;
    uint8_t  flags;               /* bit0 has_src, bit1 has_rssi */
    uint32_t id;                  /* 影子生产序号（独立于协议 SEQ） */
} lora_shadow_item_t;             /* ≈ 160 B，static 队列 16 深 ≈ 2.6 KB */
```

- 队列在初始化时 `xQueueCreate(LORA_SHADOW_Q_LEN, sizeof(item))` 一次创建，之后**无堆分配**；
- `lora_shadow_offer()` 仅做栈上结构体填充 + `xQueueSend(q, &item, 0)`（零等待）：
  失败 → `dropped++`；成功 → `produced++`；
- 丢弃策略：**丢新**（保留队列既有项），`dropped` 严格计数、不隐藏；队列深度用
  `uxQueueMessagesWaiting` 周期性采样 `qmax`；
- 预计 offer 开销 < 5 µs（160B 拷贝 + 非阻塞入队）。

## 4. 影子消费者与 Blood Executor

- **独立影子消费者任务** `lora_shadow_task`（不是 `lora_task`、不是 ISR）：
  `xQueueReceive(q, &item, portMAX_DELAY)` 阻塞取项 → 构造参数 → 调用
  `blood_executor_run(fn, &arg, &info)`（同步阻塞，仅允许在此任务内调用）→ 比较结果；
- `blood_executor_run()` 是同步阻塞接口，**禁止**在 `lora_task`、`process_line()`、ISR 内调用；
- Blood 入口（C 跳板）：调用 `blood_lp_parse(raw, len, &ver,&typ,&src,&dst,&seq, data, 64)`，
  通过指针返回字段（遵守既有约定：小结构体不按值跨 C ABI）；
- **Executor 调度参数必须显式配置，不得使用默认 core1/p6/12288**（p6 会压 sensor p3 /
  IMU p2）。初始候选（板测后 A/B 定稿）：
  - Executor：core 1，priority **2**（低于 sensor_display p3；与 imu_source p2 同级但 imu 任务
    平时阻塞在通知上），stack 12288 B（M7 实测 HWM 余量约 8.5KB）；
  - 影子消费者：core 1，priority **1**，stack 4096 B（阻塞等队列，开销极低）；
  - A/B 候选：core1/p3（M8-0.3 演练参数）、core0/p2；以实测长尾/IMU 指标定稿。
- Executor 统计直接复用 M7.1.6 冻结的 `blood_executor_get_stats()`（wait/exec/notify/e2e/
  inflight/pending）。

## 5. 差分比较逻辑

对每个 item，消费者在 `blood_executor_run()` 返回后比较：

| 情况 | 计数桶 | 判定 |
|---|---|---|
| C ok & B ok 且 字段全等 | `ok_ok` | ✓ |
| C reject & B reject | `rej_rej` | ✓（均为拒绝；现有接口只有 bool，无拒绝原因可比；文档注明） |
| C ok & B reject | `ok_rej` | ✗ diff_fail |
| C reject & B ok | `rej_ok` | ✗ diff_fail |
| 均 ok 但 ver/type/src/dst/seq/len/data 任一不等 | `field_diff` | ✗ diff_fail |
| `info.trapped` / 返回异常 | `traps` / `exec_fail` | ✗（不影响 C） |

- `diff_ok = ok_ok + rej_rej`；`diff_fail` 细分 `ok_rej / rej_ok / field_diff`；
- 首个（或前 N 个）diff_fail 打印 hex + 双方字段（限流，写 `ringlog`/ESP_LOGW），只记录不改 C 行为；
- 预期：真实链路上大量为 `ok_ok`；需在硬件就绪后通过「对端回显/测试构造错帧」获得足够的
  `rej_rej` / `ok_rej` / `rej_ok` 样本（离线的 M7 1500 帧差分已覆盖，在线需专项构造）。

## 6. 观测指标（DIAG 输出 + 快照结构）

`lora_shadow_stats_t`（短临界区读，同 `lora_snapshot_t` 做法）：

- 吞吐：`produced / processed / dropped / qmax`；
- 一致性：`ok_ok / rej_rej / ok_rej / rej_ok / field_diff / traps / exec_fail`；
- 资源/调度（取 `blood_executor_get_stats()`）：`exec_avg/max`、`wait_avg/max`、`notify`、`e2e`；
- **对 C 主线的干扰**（审计要求）：
  - `process_line()` 耗时：函数入口/出口 `esp_timer_get_time()`，统计窗口内
    `pl_avg_us / pl_max_us`（shadow OFF 基线 vs ON 对比）；
  - UART 任务最长无服务间隔：`lora_task` 每次 `uart_read_bytes`/服务点更新
    `last_service_us`，记录 `uart_max_gap_us`；同时记录
    `uart_get_buffered_data_len()` 峰值 `uart_buf_max`（验证无 RX 积压）；
  - 系统指标：DIAG_RT 既有 `int1_isr/rounds/ovf/ovr_rise/dup/lvl_*`、`work_max_plain/report`、
    `over50`、`imu_hwm`、`hold_max`、`internal heap free/largest`。
- 输出途径：新增 1 Hz `DIAG_LORA_SH` 行（或并入现有 DIAG_RT 末尾，保持原字段不变）。

## 7. 构建与开关（不破坏默认构建）

- `main/CMakeLists.txt` 新增 CACHE 开关 `APP_LORA_SHADOW`（默认 `"0"`），与 `APP_LORA_TEST`
  同风格：
  - OFF：影子源文件编空 stub（`#if APP_LORA_SHADOW` 门控），不链接 `blood_bridge`/`libblood.a`，
    不改变默认固件；
  - ON：`PRIV_REQUIRES` 增加 `blood_bridge` + `target_link_libraries(... libblood.a)`；
    `libblood.a` 由 `tools/blood/build_esp32s3.py` 按 `tests/blood/probe` 包重新生成
    （输出到构建目录，不入库），并依赖既有严格 IR 门禁与版本锁 `0.0.28`；
- 构建命令：
  1. 重新生成 `libblood.a`（工具链命令见 `docs/blood-port-verification.md`）；
  2. `python .workbuddy/run_idf.py build` 追加 `-DAPP_LORA_SHADOW=1`（同时 `APP_LORA_TEST=1`
     使 `lora_task` 为真实实现）；
  3. 烧录前记录默认固件 ELF 哈希；测完恢复默认构建并核对哈希。
- Blood 库链接方式沿用已验证的测试工程链接方式；不得引入 `std.Map`（已知 Xtensa 缺陷）；
- CI 可选增加 shadow=1 编译任务（仅编译，不替代板测）。

## 8. 板测验收标准（硬件就绪后执行）

**A. 功能与差分**
1. C 权威路径：ACK/REQ 收发、`ROUND` 统计与 shadow OFF 基线一致；
2. `diff_fail=0`、`traps=0`、`exec_fail=0`；`diff_ok` 覆盖四类组合（至少对 C 拒绝帧有在线构造样本）；
3. `dropped=0`（标称流量下）；若出现则记录流量与队列峰值并分析。

**B. 实时与资源**
4. IMU 20Hz 保持、INT1 ≈2/s、`ovf=0`、`dup=0`、`imu_hwm` 不恶化；
5. `process_line()` max 不显著高于 shadow OFF 基线（建议 ≤ 基线 +10% 或 +5µs，二者取大）；
6. UART 服务间隔与 RX 缓冲峰值在基线范围内，无积压溢出；RX 路径零阻塞时间（offer 时间可测）；
7. `work_max_plain` / `over50` 对照 M8-1 DIAG 基线不出现新增长尾；无 panic/WDT/TWDT；
8. 内存：内部堆 `free`/`largest` 与 shadow OFF 相比降幅可解释；记录 `.bin` 大小、ELF text/data/bss 增量。

**C. 稳定性**
9. 真实 LoRa 持续接收 + Wi-Fi + USB 背景负载下长跑（建议 ≥30 分钟），期间指标稳定；
10. 影子恢复/停发场景：队列满（drop 计数上升但不影响 C）、Executor trap（仅影子桶增加）。

## 9. 分期实施

| 阶段 | 内容 | 完成判据 |
|---|---|---|
| S0 | 开关 + stub + 构建脚本接入 + 空影子路径 | shadow=0 默认固件哈希/行为不变；shadow=1 可编译 |
| S1 | `lora_shadow_offer` + 队列 + 任务 + 差分 + DIAG 统计（等硬件） | 板测 A/B 项达标 |
| S2 | 调度参数 A/B + 长跑 + 审计定稿 | 审计通过后决定是否继续/冻结 |

## 10. 风险与边界

- `lora_task` 当前未固定核（`xTaskCreate`），实施 S1 前先确认其实际运行核并记录（或显式固定）；
- `blood_executor_run()` 同步阻塞，只允许影子消费者任务调用；
- Blood 已知限制沿用：TLS 已降级为全局（单 Executor 串行）、`std.Map` 禁用、小结构体按指针；
- `blood_lp_parse` 返回 bool 且无拒绝原因码 ⇒ `rej_rej` 无法比较「拒绝原因」，只能比较拒绝与否；
- 真实硬件链路要先完成（模块 AT 模式、对端可达、+NNMI 正常）；本方案不改 C 权威路径与默认构建。

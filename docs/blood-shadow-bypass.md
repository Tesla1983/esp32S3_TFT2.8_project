# Blood 真实 LoRa 接收链影子旁路设计方案（M8-1.5 预备）

> 状态：**设计基线（已按 2027-01-01 复审意见修订）**；S0（开关+空 stub+调用点接入）已实现，
> S1A 起待 LoRa 硬件链路就绪后实施。当前正式基线：C 主线 ELF `014523f9…`（M8-1.4.1 封存），
> Blood 版本锁 0.0.28，不进入正式固件。

## 1. 目标与不变量

- 在**真实** UART1 → AT `+NNMI` → `parse_nnmi()` → `lp_parse()` 接收链上，验证 Blood 版
  `lp_parse` 与 C 权威实现的逐帧、逐字段一致性；
- C 路径（解析、ACK/REQ 处理、统计、响应）**保持权威且行为不变**；
- 影子旁路**绝不阻塞** UART 接收 / `lora_task` / ISR；队列满即丢弃并计数；
- 影子自身故障（队列满、trap、Executor 停摆、初始化失败）只影响影子并可见；
- 编译开关 `APP_LORA_SHADOW` 默认 `0`（OFF），OFF 构建不引入 Blood 链接或符号。

## 2. 现有链路与注入点（精确语义）

`main/lora_probe.c`：`lora_task`（prio 3、stack 3072、`xTaskCreate` 未固定核，**实施前先记录
`xTaskGetCoreID`**）：

```
UART1(115200) → lora_task
   └─ drain_for_ack()/uart_read_bytes → feed_bytes() → process_line(line,...)
        └─ parse_nnmi(line,..., raw≤73B, raw_len)   // 从 +NNMI 提取二进制帧
             └─ lp_parse(raw, raw_len, &fr)         // C 权威判定（CRC/长度/版本/类型）
                  └─ ACK / REQ / BEAT 业务 + s_snap 统计 + send_frame()
```

**注入点**（`process_line()` 内，业务分支之前，**必须先保存 c_ok，禁止 reject 提前 return 漏帧**）：

```c
const bool c_ok = lp_parse(raw, raw_len, &fr);
lora_shadow_offer(raw, raw_len, c_ok, &fr, src, has_src, rssi, has_rssi);
if (!c_ok) { /* 原 reject 分支 */ }
```

- `parse_nnmi()` 成功提取的原始二进制帧**全部**进入影子（含 C reject 的 CRC 错、长度错、
  版本错、未知类型帧）；AT 行格式错误不在范围；
- `c_ok == false` 时，`fr` 仅部分字段可能被写过，**影子侧只允许读 raw 与 c_ok，不得读取/比较
  c_frame 的字段**；
- 调用点不引入日志、SPI、堆分配、锁等待；`APP_LORA_SHADOW=0` 时调用被编译掉。

## 3. 影子数据结构与静态队列

```c
#define LORA_SHADOW_Q_LEN 16

typedef struct {
    uint8_t  raw[LP_MAX_FRAME];   /* 73 B，原样复制（含 C 拒绝的帧） */
    uint8_t  raw_len;
    uint8_t  c_ok;                /* c_ok=1 时 c_frame 才有效 */
    lp_frame_t c_frame;           /* 仅 c_ok=1 有效 */
    uint8_t  src;  int8_t rssi;
    uint8_t  flags;               /* bit0 has_src, bit1 has_rssi */
    uint32_t id;                  /* 影子生产序号 */
} lora_shadow_item_t;             /* ≈160 B */

/* 全部静态存储（M8-1.5 修订：不用 xQueueCreate / 动态栈） */
static lora_shadow_item_t s_q_items[LORA_SHADOW_Q_LEN];
static StaticQueue_t s_q_ctrl;
static uint8_t s_q_storage[LORA_SHADOW_Q_LEN * sizeof(lora_shadow_item_t)];
static StackType_t s_task_stack[4096 / sizeof(StackType_t)];
static StaticTask_t s_task_tcb;
```

- 队列用 **`xQueueCreateStatic`**；影子消费者任务用 **`xTaskCreateStaticPinnedToCore`**；
  影子侧零堆分配、零 malloc（除 libblood 自身在 Executor 上下文内的 8 字节对齐垫片；
  该路径已有 M4 OOM/trap 契约）；
- `lora_shadow_offer()`：栈上填结构 + `xQueueSend(q, &item, 0)`；失败 `dropped++`；
  成功 `produced++`；**不在 lora_task 内写日志**；
- 丢新策略（保留既有队列项）；`dropped > 0` 视为正确性红线，需从流量/队列/调度归因，
  **不能靠简单加深度掩盖**；
- 初始深度 16，S1A 需做满载/突发/抢占压测（RSSI 错误帧突发、消费任务被抢占）。

## 4. 影子消费者与 Blood Executor

- 独立影子消费者任务（**不是** `lora_task`、**不是** ISR）：
  `xQueueReceive(q, &item, portMAX_DELAY)` → 调用
  `blood_executor_run(fn, &arg, &info)`（同步阻塞，仅允许在此任务内调用）→ 比较 → 更新统计；
- 禁止在 `lora_task` / `process_line()` / ISR 调用 `blood_executor_run()`；
- Blood 入口（C 跳板）调用 `blood_lp_parse(raw, len, &ver,&typ,&src,&dst,&seq, data, 64)`，
  指针传参（小结构体不走按值 ABI）；
- **Executor 调度不得用默认 core1/p6/12288**。S1A 先记录 `xTaskGetCoreID(lora_task)`：
  - 若 lora_task 在 core1：优先候选 **LoRa core0/p3**（或固定其核）、Shadow consumer core1/p1、
    Executor core1/p2；
  - 候选矩阵（独立记录 core/prio）：shadow OFF、ON/E1、ON/E2；不得仅凭 M8-0.3 演练参数定稿；
  - 消费者栈 4096（静态）、Executor 栈 12288（M7 实测 HWM 余量约 8.5KB）。

## 5. 初始化/降级与关闭（门控）

- `lora_shadow_init()` 返回失败/Executor `blood_executor_init()` 失败时：**只关闭影子**
  （置 shadow 未启用、offer 变 no-op、dropped/disabled 计数），**绝不影响 `lora_task`
  启动与 C 路径**；
- 启动后先用**离线已知合法帧**（及已知 reject 帧）做一次 I/O smoke test，确认 Blood
  parse 返回期望后再开始真实流量；smoke 失败 → 禁用影子并记录；
- 处理 `traps`、`exec_fail`、未知 init 状态；影子任务维护 liveness 计数（供 DIAG 看门狗观察），
  不做硬复位/不影响系统 TWDT 业务心跳；
- **正式集成禁止调用任何 `blood_executor_test_*`、失败注入、`blood_executor_test_shutdown` 接口**；
- 退出：`APP_LORA_SHADOW=0` 即彻底编译掉（无链接/无符号）。

## 6. C/B 比较精确定义

仅当 `c_ok == b_ok == true` 时比较有效字段：

- `ver`、`type`、`src`、`dst`、`seq`、`len`；
- `data[0 .. len)`（**不比较** `data[len..63]`，避免未初始化尾部造成假差异）；
- `c_ok == false` 时不得读取 `c_frame` 内容。

**一级桶**：`ok_ok`、`rej_rej`、`ok_rej`、`rej_ok`、`field_diff`、`traps`、`exec_fail`。
`diff_ok = ok_ok + rej_rej`；`diff_fail = ok_rej + rej_ok + field_diff`。

**二级拒绝原因定位**（仅用于分布统计/定位，不要求原因码逐位比对）：对 raw 帧独立做
`classify_raw()`：SOF!=0xA5 / 长度超出 9..73 / 版本!=LP_VER / 类型不在 {1,2,3} /
帧长与 LEN 字段不符 / CRC16 不符（用 C `lp_crc16` 计算）；用于 `ok_rej`、`rej_ok` 与
`rej_rej` 的归因桶。注意 `lp_parse` 接口只返回 bool，无原因码可比。

- 首个/前 N 个 diff_fail 记录 hex + 双方字段（限流），只观测不改 C 行为。

## 7. 统计隔离与观测指标

- 影子统计**独立模块维护**（`portMUX` 或短临界区单写），**不混入 `lora_probe` 的 `s_mux`
  临界区**；C 快照结构不变；
- `DIAG_LORA_SH` 1 Hz：只做短快照拷贝，**不调用队列/Executor/日志函数**；
  `qmax` 由影子消费者任务上下文采样（或低频 peek），避免 producer 临界区变重；
- 影子侧字段：`produced/processed/dropped/qmax`、`ok_ok/rej_rej/ok_rej/rej_ok/
  field_diff/traps/exec_fail`、Executor wait/exec/notify/e2e（复用 M7.1.6 冻结 stats）；
- C 干扰指标（同一测试窗口归因）：
  - `process_line()` 入口→出口耗时：`pl_avg_us` / `pl_max_us`（shadow OFF 基线对比）；
  - `lora_task` 每次 `uart_read_bytes` 服务点记录 `uart_max_gap_us`（最长无服务间隔）；
  - `uart_get_buffered_data_len()` 峰值 `uart_buf_max`（无 RX 积压）；
  - 系统 `DIAG_RT` 既有字段：`int1_isr/rounds/ovf/ovr_rise/dup/lvl_*`、
    `work_max_plain/report`、`over50`、`imu_hwm`、`hold_max`、内部堆 free/largest。

## 8. 验收口径（必须修正后的版本）

**A. C 基线一致**：OFF 与 ON 的 ACK、REQ、timeout、重传、CRC_ERR、DUP、ROUND、地址回退
逐项一致；C 解析/业务行为不变。

**B. 差分判定**：`diff_fail == 0`、`traps == 0`、`exec_fail == 0`；
`dropped == 0` 在冻结流量（至少 1 轮）内成立（不能用平均流量掩盖瞬时峰值）；
四类组合均需有样本覆盖（C 拒帧需在线构造：CRC 错、长度错、版本错、未知类型等）。

**C. 干扰判定（相对 + 绝对阈值）**：
- `process_line max <= max(baseline × 1.10, baseline + 5 µs)`；
- UART 最大服务间隔、RX 峰值、INT1、FIFO overflow、duplicate、IMU 20Hz 同窗口归因，
  不得相对 M8-1 DIAG 基线出现新增长尾；
- 无 panic / TWDT / 任务看门狗重启。

**D. 稳定性**：最低 **30 分钟固定流量**；S2 再跑 **≥2 小时** 真实 LoRa + Wi-Fi + USB
混合负载；覆盖：正常帧、重复 ACK、重复 REQ、CRC 错、长度错、版本错、未知类型、
RX 行解析错误、模块重启/自愈。

**E. 资源**：记录 `.bin`、ELF text/data/bss、内部堆 `free`/`largest`、任务栈 HWM
与 shadow OFF 的差值；机身静态 RAM 增量须可解释。

## 9. 里程碑与停止条件

| 阶段 | 内容 | 完成判据 | 停止条件 |
|---|---|---|---|
| M0 | OFF 基线冻结 | 固件 ELF/段尺寸、任务核/优先级、DIAG_RT、UART 指标、最小流量脚本固定 | 无稳定基线不进入 ON |
| S0 | 开关 + 空 stub + 调用点接入 | shadow=0 段尺寸/行为不变；shadow=1 可编译；OFF 无 Blood 链接/符号 | 默认固件行为或尺寸变化则停止 |
| S1A | 静态队列 + shadow consumer + Executor 初始化/降级 | 正常启动；Executor 初始化失败可降级；零堆分配；dropped 可观测；smoke test 通过 | 任何 C 路径阻塞或影响启动即停止 |
| S1B | C/B 差分 + 1 Hz DIAG + 二级原因桶 | 四类组合可分类；malformed 帧可构造；无假差异 | diff_fail/traps/exec_fail 非零且无法解释 |
| S2A | 调度 A/B | 覆盖 lora core0/core1、Executor p2/p3、consumer p1/p2 组合并记录 | 新增长尾、IMU 指标恶化或 drop 非零 |
| S2B | 真实链路长稳 | 30 分钟基础门槛 + ≥2 小时混合负载通过 | TWDT/panic/堆碎片恶化/queue backlog |
| S3 | 审计定稿 | ELF/静态 RAM 增量、最终调度、告警阈值、恢复流程留档 | 不满足验收项则保持 OFF 或冻结方案 |

**交付顺序：M0 → S0 → S1A → S1B → S2A → S2B → S3。**

## 10. 风险与边界

- `lora_task` 当前未固定核（`xTaskCreate`）——S1A 前必须记录实际 `xTaskGetCoreID` 并作为
  A/B 基线，先确认其当前核心压力，不先入为主指定调度；
- `blood_executor_run()` 同步阻塞，只允许影子消费者任务调用；
- Blood 已知限制沿用：TLS 全局（单 Executor 串行）、`std.Map` 禁用、小结构体按指针；
- `blood_lp_parse` 只有 bool 返回，无拒绝原因码 ⇒ `rej_rej` 只能比较「拒绝与否」；
- 真实硬件链路要先完成（模块 AT 模式、对端可达、`+NNMI` 正常）；本方案不改 C 权威路径。

## 11. M0 基线记录（2027-01-01，待硬件就绪后冻结完整版）

- 当前 OFF 基线固件：ELF SHA256 `014523f9a6c0ae4260aa4e45ab8e8eb17796abf30e2220a94755df096d788945`
  （M8-1.4.1 + 注释同步版），`.bin` 1,691,392 B；
- ELF 段尺寸：`text 1,170,258 / data 536,315 / bss 2,687,486`；
- 任务已知：`sensor_display_task` core1/p3，`imu_source` core1/p2，`lora_task` p3/stack3072
  **核心待实测记录**；wifi/usb 任务参数见 main.c；
- 待硬件链路就绪后补：固定流量脚本与基线 `process_line`/UART 指标、`DIAG_RT` 指标快照。

## 12. S0 已落地内容（2027-01-01）

- `main/CMakeLists.txt` 新增 CACHE 开关 `APP_LORA_SHADOW`（默认 `"0"`）并注入编译宏；
- `main/lora_shadow.h` / `main/lora_shadow.c`：S0 空 stub API（`init/offer/get_stats`，
  offer 仅记录 dropped/禁用状态占位），不含 Blood 链接；
- `main/lora_probe.c::process_line()` 已在 `lp_parse()` 后、原 reject 分支前接入
  `lora_shadow_offer()` 调用（`APP_LORA_SHADOW=0` 编译掉，OFF 行为不变）；
- S1A 接入 `blood_bridge` + `libblood.a` 时需在设计上采用独立组件/条件目录方案，
  避免 `main` 条件 PRIV_REQUIRES 增量缓存陷阱（项目 2026-11-12 ec11 实测教训）。

### S0 验证记录（2027-01-01）

- OFF（默认）：`APP_LORA_SHADOW=0` 编译通过，段尺寸与改动前基线逐项一致：
  `text 1,170,258 / data 536,315 / bss 2,687,486`，`.bin 1,691,392 B`；
  `nm` 确认 ELF 无 `blood*`/`lora_shadow*` 符号（调用被 `#if` 编译掉、stub 文件为空单元）。
- ON：`-DAPP_LORA_SHADOW=1` 编译通过（S0 仅空 stub，尚未链接 `blood_bridge`/`libblood.a`）。
- 开关切换 OFF→ON→OFF 在同一 build 目录成功（无条件 SRCS/宏定义，无增量缓存问题）。
- OFF 固件重新烧录并 20 s 复核：ELF SHA256
  `d276fe9c63fbc51a5289eeca56291ada64b5cd49a7cb08a155db21a10e7981f9`（逻辑与
  `014523f9…` 相同，编译时间戳变化）；`frames=1630`、`dup=0/1629`、`seq_err=0`、
  `ovf=0 err=0`、IMU 20Hz、引导完成。

---

## 13. S1A 已落地（2027-01-01）

接口与实现（`main/lora_shadow.c` / `.h`，`APP_LORA_SHADOW=1` 时生效）：

1. **静态存储**：`xQueueCreateStatic`（16 深，静态 `s_q_storage` + `StaticQueue_t`）+
   `xTaskCreateStaticPinnedToCore` 消费者任务（core1 / priority 1 / stack 4096 B 静态栈 + TCB）；
   无堆分配；`qmax` 在消费者任务上下文采样。
2. **Executor 初始化门控**：`lora_shadow_init()` 调 `blood_executor_init()` 失败只把影子置
   `disabled`（绝不影响 `lora_task`/C 主线）；启动 smoke test 用 `lp_build` 构造已知合法帧
   （期望 ver=1/type=REQ/src=1/dst=2/seq=0x1234）与篡改 CRC 的拒绝帧，经 Executor 调
   Blood `blood_lp_parse` 校验，失败即禁用影子。未调用任何 `blood_executor_test_*` 接口。
3. **Executor 调度显式配置（不沿用默认 p6）**：`components/blood_bridge/CMakeLists.txt`
   在 `APP_LORA_SHADOW` 定义时注入 `BLOOD_EXECUTOR_CORE=1`、`BLOOD_EXECUTOR_PRIORITY=2`；
   `build.ninja` 确认 4 处出现（两边 CXX/C 标志）。
4. **offer**：仅做栈填充 + `memcpy`（≤73B）+ `xQueueSend(..., 0)`；满则 `dropped++`；
   `c_ok=false` 不复制 `c_frame`；无日志/堆/阻塞。
5. **消费者差分**：经 `blood_executor_run()` 调 `blood_lp_parse`；`ti.trapped>0`→`traps`；
   拒绝调用/未执行→`exec_fail`；否则按 `ok_ok / rej_rej / ok_rej / rej_ok / field_diff`
   计数；`ok_ok` 比较 ver/type/src/dst/seq/len(由 raw[6] 验证) 与 `data[0..len)`（不比较尾部）。
6. **统计隔离**：独立 `portMUX` + 独立 `lora_shadow_stats_t`，不进入 `lora_probe` 的 `s_mux`；
   `diag.c` 增加 1 Hz `DIAG_LORA_SH` 行（`#if APP_LORA_SHADOW`）只读快照拷贝。

**关键构建陷阱（已踩实并解决）**：`main/CMakeLists.txt` 里 `if(APP_LORA_SHADOW)
list(APPEND APP_PRIV_REQUIRES blood_bridge)` 在 IDF 依赖图缓存下**不生效**（cmake 报
`Cannot specify compile definitions for target "__idf_blood_bridge" which is not built`）。
解决：把 `APP_LORA_SHADOW` CACHE 变量移到**根 CMakeLists.txt `project()` 之前**；
`blood_bridge` 加入 main `PRIV_REQUIRES` **无条件**；`components/blood_bridge/CMakeLists.txt`
按 `APP_LORA_SHADOW` 分支：OFF 只注册空占位源 `blood_bridge_off.c`（无符号/不链接），
ON 才注册真实桥接 + `WHOLE_ARCHIVE` + Executor 调度宏；独立测试工程未定义该变量 ⇒
走真实分支，行为不变。

**验证（2027-01-01）**：

- `APP_LORA_SHADOW=1 APP_LORA_TEST=1` 编译通过；ON 固件（含 DIAG_LORA_SH）已烧录并
  35 s 真实 LoRa 链路运行（对端 TP1110-MK20 有真实 ACK 帧）：
  - 启动日志 `LORASH: 影子旁路就绪：静态队列 16 深、消费者 core1/p1、stack 4096 B；
    Executor 初始化+smoke test 通过`；
  - `DIAG_LORA_SH` 递增至 `prod=55 proc=55 drop=0 dis=0 qmax=0 | ok_ok=55 rej_rej=0
    ok_rej=0 rej_ok=0 fdiff=0 trap=0 execfail=0`；
  - 同窗口 `LORA ... ACK OK 累计 55`；IMU 20Hz、`int1_isr=63`、`ovf=0 err=0`、无 panic；
  - ON ELF（app_init 记录）`73642479f…`（完整文件哈希未另存，属测试固件非交付）。
- 切回 OFF（`APP_LORA_SHADOW=0 APP_LORA_TEST=1`）编译通过，ELF 无 `blood*`/`lora_shadow*`
  符号（nm 计数 0），已重烧 OFF 固件 `b1dd5550…` 并 15 s 复核 IMU 20Hz/引导完成正常。
- 遗留到 S1B（已完成，见下节）：C 拒绝帧在线覆盖、`process_line()` 耗时与 UART 最长服务间隔/
  缓冲峰值埋点、qmax 语义完善、`DIAG_LORA_SH` 字段补齐 C 干扰指标。

---

## 11. S1B 落地记录（2027-01-01）

### 代码改动

- **`main/lora_shadow.c/.h`**（二级拒绝原因 + qmax + 栈水位）：
  - `shadow_reject_reason()`：只读 raw，按 C `lp_parse` 检查顺序给首个失败原因
    （2=长度范围非 9..73 / 1=SOF / 3=版本 / 4=LEN 字段>64 或帧长与 LEN 不符 /
    5=CRC16 不符（用 C `lp_crc16` 独立计算））；仅对落入 `ok_rej/rej_ok/rej_rej`
    的帧统计 `why_sof/why_len/why_ver/why_lf/why_crc/why_none`。
  - `type_unknown`：type 不在 {1,2,3} 的帧数观测桶。C 与 Blood `lp_parse` **都不校验
    type**，合法 CRC 的未知类型帧两侧均接受 → 归 `ok_ok`，不构成拒绝原因。
  - `qmax` 改消费者取出后 `uxQueueMessagesWaiting(s_q)+1`（本次取出项计在内），
    生产者侧不增加临界区开销；稳态单帧 `qmax=1`，注入突发 `qmax=6`。
  - `task_stack_hwm_bytes` 在 `get_stats()` 读取时查询填充（快照拷贝仍走短临界区）。
- **`main/lora_probe.c/.h`**（C 干扰埋点，OFF/ON 同口径，独立 `s_c_mux`）：
  - `lora_probe_get_c_stats()` 输出 `lora_c_stats_t`：`pl_calls/pl_sum_us/pl_max_us`
    （`process_line` 包装计时，含影子 offer 入队开销）、`uart_reads/uart_gap_max_us/
    uart_buf_max`。
  - `lora_uart_read()` 统一 `lora_task` 内 `drain_for_ack` / `lora_at_cmd` 的读服务点，
    记录相邻服务点最大间隔与 `uart_get_buffered_data_len()` 峰值（loopback 自检不经过）。
  - `APP_LORA_SHADOW_SELFTEST=1`（仅测试构建）时 `lora_rx_selftest_inject()` 在
    `lora_task` 启动后（AT 初始化后、主循环前）经真实路径
    `+NNMI:2,<len>,<HEX>,-50\r\n` → `feed_bytes` → `process_line` → C `lp_parse` +
    影子 `offer` 注入 7 帧：合法 BEAT、合法 CRC 未知类型 0x0F、CRC 错、SOF 错、
    版本 2（重算 CRC）、帧长与 LEN 不符（尾部多 1 字节）、5 B 过短帧。
- **`main/CMakeLists.txt`**：新增 CACHE `APP_LORA_SHADOW_SELFTEST`（默认 `0`，交付必须 0）
  并加入编译宏。
- **`main/diag.c`**：新增 1 Hz `DIAG_LORA_C`（`APP_LORA_TEST=1` 时始终输出，用于 OFF/ON
  同口径对比）；`DIAG_LORA_SH` 增加 why_*/unk_type/sh_hwm，并另起一行输出 Executor 快照
  （`ex_n/ex_done/ex_fail/ex_traps/ex_hwm/ex_*_avg/inflight_max/qpend_max`；
  `ex_n = processed + 2`，含初始化 smoke test 的 2 次调用）。

### 板测（COM3，真实 TP1110-MK20 链路）

| 构建 | ELF SHA256 | 关键观测 |
|---|---|---|
| OFF 基线 A（45s） | `87c52760…` | `pl_avg=30-31µs pl_max=131µs uart_gap_max=883ms uart_buf_max=33` |
| OFF 基线 B（60s） | `87c52760…`（同哈希，确定性构建） | `pl_avg=29-33µs pl_max=107→949µs`（尾部单次尖峰）`uart_gap_max=880ms uart_buf_max=33` |
| ON + selftest（50s） | `34bd83d8…` | 见下 |
| ON 稳态无注入（60s） | `165a7c4a…` | `prod=102 proc=102 drop=0 qmax=1 ok_ok=102`，全部拒绝桶 0；`pl_avg=40µs pl_max=161µs uart_gap_max=920ms uart_buf_max=33` |

**ON + selftest 注入后统计**（50s）：

```
prod=83 proc=83 drop=0 dis=0 qmax=6 | ok_ok=78 rej_rej=5 ok_rej=0 rej_ok=0
fdiff=0 trap=0 execfail=0 | why_sof=1 why_len=1 why_ver=1 why_lf=1 why_crc=1
why_none=0 unk_type=1 sh_hwm=3032
ex_n=85 ex_done=85 ex_fail=0 ex_traps=0 ex_hwm=11484 | ex_wait_avg=16
ex_exec_avg=59 ex_e2e_avg=1134 ex_notify_avg=484 | ex_inflight_max=1 ex_qpend_max=0
```

- 7 条注入帧（2 条合法：合法 BEAT + 未知类型 0x0F；5 条拒绝：CRC/SOF/版本/帧长失配/过短）
  全部按预期分桶；`why_*` 各 1 且 `why_none=0`；`fdiff=0 trap=0 execfail=0`；
  `unk_type=1` 说明合法 CRC 未知类型两侧都接受（归 ok_ok）。
- C 链路真实流量不受影响：ROUND 5–7 `TX=50 ACK=50 RETRY=0 FAIL=0 CRC_ERR=5 DUP=0
  THIS=10/10`（`CRC_ERR=5` 即注入的 5 条拒绝帧，selftest 构建预期）；IMU 20Hz、
  `ovf=0 err=0`、无 panic/重启。
- 四类组合中本轮 `ok_rej`/`rej_ok` 为 0：C 与 Blood `lp_parse` 校验条件一致，未构造出
  分歧样本（结构已具备，等长跑继续观察）。

### 干扰对比与边界

- `process_line` 平均耗时：OFF 29-33µs → ON 40-41µs（**+7~11µs**，即 offer 的栈清零/拷贝
  + `xQueueSend` 固有开销）；`uart_gap_max`/`uart_buf_max`（≈0.88s vs 0.92s / 33B）无恶化。
- `pl_max` 单次极值被系统调度抖动主导：OFF 复测自身出现 949µs 尖峰，ON 观测 161µs
  （稳态）与 262µs（selftest）。按 §8 字面阈值 `max(baseline×1.1, baseline+5µs)` 在 60s
  窗口下**基线自身即不稳定**，故暂不据此判定违规；列为 S2B 长跑时按均值/分位与同窗口归因
  复评。
- 最终恢复默认 OFF 构建（`APP_LORA_SHADOW=0 APP_LORA_TEST=1 APP_LORA_SHADOW_SELFTEST=0`，
  ELF `87c52760…`，`nm` 中 blood/lora_shadow 符号 0）并烧录，板子保持 OFF 基线运行。

### 遗留到 S2A

- 调度 A/B：先记录 `lora_task` 实际核心（当前 `xTaskCreate` 未固定核，需 `xTaskGetCoreID`），
  再跑 core/优先级候选矩阵；S2B 按 §9 做 30min/2h 长跑与四类桶覆盖。
- `pl_max` 阈值口径复评（单次 max 易被 OS 抖动支配）。

---

## 12. S2A 调度候选矩阵（2027-01-01）

### 参数化（全部仅测试构建改，默认值保持已验证基线）

根 `CMakeLists.txt`（`project()` 前）新增 CACHE：`APP_LORA_CORE`（默认 `-1` = 不绑定，
`xTaskCreate`；0/1 = `xTaskCreatePinnedToCore`）、`APP_LORA_SHADOW_EXEC_CORE`（默认 1）、
`APP_LORA_SHADOW_EXEC_PRIO`（默认 2，注入 `blood_bridge` 的 `BLOOD_EXECUTOR_*`）、
`APP_LORA_SHADOW_CONS_CORE`（默认 1）、`APP_LORA_SHADOW_CONS_PRIO`（默认 1）。
`lora_task` 启动时打印 `lora_task 运行记录：core=… prio=… stack=… cfg_core=…`。

**`lora_task` 实际核心记录**：未绑定（`APP_LORA_CORE=-1`）时 `xTaskCreate` 创建的任务
`xTaskGetCoreID(NULL)` 返回 **2147483647 = `tskNO_AFFINITY`（0x7FFFFFFF）**，表示未绑定、
可被调度到任一核（不是固定在 core0）。因此按 `core=0` / `core=1` 显式绑定各跑一轮矩阵。

### 矩阵（每候选 55 s 真实 TP1110-MK20 ACK 流量，APP_LORA_SHADOW=1 APP_LORA_TEST=1 SELFTEST=0）

Exec core 固定 1、consumer core 固定 1（本矩阵变量：lora core × Exec prio p2/p3 ×
consumer prio p1/p2），加 OFF 默认基线参考（S1B：`pl_avg 29-33µs`，`uart_gap≈0.88s`，
`uart_buf=33`）。

| 候选（lora / Exec / Cons） | lora 实测 core | prod/proc/drop/qmax | pl_avg/pl_max µs | uart_gap_ms / buf | ex wait / exec / e2e / notify µs | work_max_plain µs | ROUND TX/ACK/FAIL |
|---|---|---|---|---|---|---|---|
| 默认未绑定 / c1p2 / c1p1 | NO_AFFINITY | 78/78/0/1 | 40 / 267 | 879 / 33 | 404 / 69 / 1129 / 86 | 61141 | 70/70/0 |
| c0 / c1p2 / c1p1 | 0 | 75/75/0/1 | 42 / 552 | 900 / 33 | 782 / 70 / 1828 / 467 | 70303 | 70/70/0 |
| c1 / c1p2 / c1p1 | 1 | 83/83/0/1 | **35 / 126** | 897 / 33 | **94 / 66 / 649 / 36** | 11137 | 80/80/0 |
| c0 / c1p3 / c1p1 | 0 | 90/90/0/1 | 40 / 242 | 889 / 33 | 14 / 67 / 628 / 36 | 97652 | 90/90/0 |
| c0 / c1p2 / c1p2 | 0 | 92/92/0/1 | 40 / 241 | 920 / 33 | 26 / 68 / 626 / 30 | 47258 | 90/90/0 |
| c0 / c1p3 / c1p2 | 0 | 91/91/0/1 | 39 / 154 | 910 / 33 | 14 / 67 / 624 / 34 | 11308 | 90/90/0 |
| c1 / c1p3 / c1p1 | 1 | 84/84/0/1 | 35 / 148 | 1020 / 33 | 546 / 66 / 1026 / 43 | 53787 | 80/80/0 |
| c1 / c1p2 / c1p2 | 1 | 86/86/0/1 | 36 / 158 | 1030 / 33 | 187 / 66 / 788 / 34 | 8373 | 80/80/0 |
| c1 / c1p3 / c1p2 | 1 | 90/90/0/1 | 35 / 156 | 1030 / 33 | 409 / 66 / 1014 / 44 | 15517 | 90/90/0 |

所有候选：`ok_ok=prod`、`rej_rej/ok_rej/rej_ok/fdiff/trap/execfail=0`、`drop=0`、`qmax=1`、
`seq_err=0`、`dup=0`、IMU 20Hz、`int1_isr`≈2/s、`ovf=0 err=0`，无 panic/TWDT；
`sh_hwm=3032 B`、`ex_hwm=11484~11488 B`、`imu_hwm=1672~1916 B` 均在安全余量内；
`work_max_plain` 在第 2 候选出现 61~98ms 离群（OFF 基线自身也曾 63.6ms），属系统调度抖动
而非候选差异；`work_max_report` 200~330ms 各候选均有（既有 GUI/上报路径长尾）。

### 选定结果

**最终调度 = 候选 `c1e2n1`：`lora_task` 绑定 core1 / p3 / 3072B；
Blood Executor core1 / p2 / 12288B；影子消费者 core1 / p1 / 4096B（静态栈）。**
依据：该候选 `process_line` 均值最低（35µs，与其它 core1 候选相同）、单次 max 最低
（126µs）、Executor 段耗时最低（wait 94 / exec 66 / e2e 649 / notify 36 µs），
`work_max_plain` 11ms 无异常长尾。代价：三个影子相关任务与 sensor(p3)/imu(p2) 同挤 core1，
但 55s 实测未见 IMU/FIFO 指标恶化；S2B 用 2h 长跑最终确认。

**注意**：`APP_LORA_CORE` 默认仍为 `-1`（不改变 OFF 基线行为）；最终 ON 部署/长跑构建显式
传 `-DAPP_LORA_SHADOW=1 -DAPP_LORA_TEST=1 -DAPP_LORA_SHADOW_SELFTEST=0 -DAPP_LORA_CORE=1
-DAPP_LORA_SHADOW_EXEC_CORE=1 -DAPP_LORA_SHADOW_EXEC_PRIO=2
-DAPP_LORA_SHADOW_CONS_CORE=1 -DAPP_LORA_SHADOW_CONS_PRIO=1`。
日志：`.workbuddy/log_s2a_<候选>.txt`；矩阵脚本 `.workbuddy/tmp/s2a_matrix.sh`。

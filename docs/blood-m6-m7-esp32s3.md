# Blood M6/M7 + Map/std.sys on ESP32-S3（2026-12-31）

> **后续更新（2027-01-02）**：`std.Map` 的 Xtensa 缺陷根因已定位（esp-clang 向量 `icmp`
> + `bitcast <16 x i1>→i16` 标量化 lane 映射错乱），定向 IR 标量改写已正式接入
> `tools/blood/ir2xtensa.py` 并实板回归通过（`BLOOD_MAP_RESULT: PASS`）；本文件 §4/§7
> 中「不得使用 std.Map / known-fail」为当时历史结论，已被修复取代（见
> `docs/blood-map-defect-rca.md` §7 与 `tests/blood/map_fix/`）。

> 结论（2026-12-31 当时）：**M6（trap 恢复专项：多层调用 + 锁责任）与 M7（`lora_proto` 全量 Blood 化 + 同 `-O2`
> 公平性能对比）实板通过**；`std.sys` 的 `SleepSys`/`Clock` 经垫片可用；**`std.Map` 在 Xtensa
> 桥接上确认存在代码生成缺陷（VM 正确、实板 lookup 失效），单独标记为已知不可用**。
> 测试固件 ELF `41b8fe081c08...`：`checks: pass=1901 fail=0`，M2/M4/M5/M6/M7 全 PASS，
> `BLOOD_MAP_RESULT: FAIL (known_fail=1)`。测后已恢复正式固件（`b1d8bcfda...` / 引导完成）。

## 1. M6：trap 恢复专项

| 探针 | 实测 |
|---|---|
| 多层调用 trap（`blood_trap_deep(1..6)`） | 每层均 `trapped=1 kind=9`，恢复后 `blood_crc_vec("123456789")` 仍 `0x29B1`；泄漏判据见 §8/§9（M6.1 起 = 分配计数硬断言；M6.1.1 起只允许零泄漏通过） |
| 回调路径 trap（`blood_trap_via_cb`：Blood→C 回调→`blood_panic_assert(0)` 再进 Blood） | `trapped=1 kind=9`，trap 跨 C 栈帧传播回最外层捕获点，`heap_delta=0`，恢复后调用正常 |
| 恢复耐久 | 200 轮 trap+正常调用交替：全对、`heap_delta=0`（assert trap 无堆分配 ⇒ 零泄漏） |
| **锁责任**（经 Executor） | 2 业务任务（双核）持**各自业务互斥量**提交（每 8 轮 1 个 trap job）：`done=1/1 pass=200 fail=0 trap_jobs=26 traps_delta=26`；trap 在 Executor 侧捕获，调用方无论如何释放锁，**无死锁、无跨任务 longjmp** |

口径更正（对齐前审计的质疑）：trap 恢复已覆盖「多层调用」「回调嵌套」「恢复后连续调用」；
`longjmp` 仍只允许在同一任务内（Executor 模型天然满足），跨任务/中断禁止。

## 2. M7：`lora_proto` 全量 Blood 化

Blood 侧实现（`tests/blood/probe/lib.blood`）：`lproto_crc16` / `lp_build_x` / `lp_parse_x` /
`lp_seq_newer_x`（`d = a.wrapping_sub(b)`，`d != 0 && d < 0x8000` 等价 C 的
`(int16_t)(a-b) > 0`）/ `lp_to_hex_x`（cap ≥ 2n+1 含 NUL，与 C 一致）/ `lp_from_hex_x`。

| 差分项 | 结果 |
|---|---|
| CRC16 | 500 组随机 0..64 B 与 C 逐位一致 |
| build+parse 随机帧 | 1500 组（len 0..64、type/src/dst/seq 随机）：帧字节逐位一致、解析字段一致 |
| 损坏帧（SOF 错 / VER=2 / len>64 / 长度不等式 / CRC 错 / 截断） | 两实现全部一致拒绝 |
| `seq_newer` 回绕表 | 15 组含回绕边界（`0xFFFF↔0x0000`、`0x7FFF/0x8000` 分界）与 C 一致 |
| to_hex/from_hex | len 0/1/9/64、cap=2n（缺 NUL）两侧同拒、cap=2n+1 同过、小写接受、奇数长拒绝、`'G'` 拒绝 |

**公平性能对比（C 参照 `lora_proto.c` 在测试工程内改用 `-O2` 编译，Blood 同为 esp-clang `-O2`）**：

| 操作（64B 载荷） | C `-O2` | Blood `-O2` | 倍率 |
|---|---|---|---|
| crc64 ×20000 | **2 µs/iter** | **15 µs/iter** | ≈7.5× 慢 |
| build64 ×5000 | 4 µs/iter | 19 µs/iter | ≈4.8× 慢 |
| parse64 ×5000 | 5 µs/iter | 20 µs/iter | ≈4× 慢 |

结论：**Blood 在 Xtensa 上显著慢于 C**（之前 M0 的「Blood 更快」是 -Og vs -O2 不可比口径）。
集成决策应按「互操作性/内存安全收益」评估，而非性能。两实现输出在本轮差分中完全一致。

## 3. `std.sys` 验证

| 服务 | 结果 |
|---|---|
| `std.sys.SleepSys`（extern service 绑 C `usleep`） | 可用：`blood_sys_usleep(60ms)` → `rc=0 tick_delta=7`（IDF `esp_libc` 的 usleep 基于 vTaskDelay） |
| `std.sys.Clock`（Live 层） | **需 WASI shim**：wasm32 目标经 `__wasi_clock_time_get(i32, i64, ptr)` 取时间，`components/blood_bridge/blood_rtos.c` 提供最小实现（单调钟=esp_timer µs→ns，实时钟=`time()`）；实测 `now()` 单调、Δ≈99.88 ms/100 ms 延时（ns 单位） |
| `std.sys.Process/Fs/Env` 等 | 依赖 OS 进程/文件系统，wasm32/裸机目标无意义，未验证（如需应走 C 服务垫片） |

## 4. 🔴 `std.Map`：Xtensa 桥接上确认不可用（已知缺陷）

| 环境 | `blood_map_probe(n)`（插入/查找/删除/len/contains 模型对账） |
|---|---|
| Blood VM 引擎（`blood test --engine vm`） | **全过**（`map_probe(2)==11`、`map_probe(1)==0`） |
| ESP32-S3 实板（-O2 与 -O1 均复测） | **失败**：insert 后 `len` 正确（n=2 时 len=2），但 `lookup`/`remove` 探测不到刚插入的键（返回 None）；n≥5 触发 trap kind=5；n≥500 连 trap 桥（setjmp/longjmp）都无法恢复（`BREAK instr`） |

IR 层核对：`insert/lookup/remove` 均以 `ptr %slot_1`（同一 128 B Map 槽位）调用，LLVM 语义正确
⇒ 问题在 esp-clang Xtensa 对 `std.Map` 内部探测循环的**代码生成**（与之前发现的栈重对齐 bug
同类族）。已尝试 -O1 复测（同样失败），未继续向 LLVM 下钻。

处置（对齐项目红线「不静默放行」）：探针保留、结果独立计数
（`BLOOD_MAP_RESULT: FAIL (known_fail=1)`），**集成约束新增：Blood 模块不得使用 `std.Map`**
（可用 `Vec` + 线性查找或 C 侧哈希表替代）；升级 Blood/esp-clang 版本后必须重跑本探针。

## 5. 工具链增量

- IR 门禁新登记 intrinsic：`llvm.fshr.i64` / `llvm.fshl.i64`（std.Map 哈希旋转）。
- `ir2xtensa.py` 支持 `BLOOD_XT_OPT`（默认 `-O2`）便于诊断性降档。
- `components/blood_bridge` 增加 `WHOLE_ARCHIVE`（`libblood.a` 位于链接行尾，垫片对象必须
  全量入链，否则 `m1_rtos_*`/WASI shim 无人引用不被拉入 ⇒ undefined）。
- `libblood.a` 基线：1,498,822 B，sha256 `b182323d42e530a1...`（40 IR shards = 39 编译 + 1 rt）。

## 6. 结果汇总（`.workbuddy/blood/m0/m67_final3.log`）

```
checks: pass=1901 fail=0
BLOOD_M2_RESULT: PASS (pass=1838 fail=0 conc_locked=PASS)
BLOOD_M4_RESULT: PASS (pass=32 fail=0)
BLOOD_M5_RESULT: PASS (pass=17 fail=0 exec_ok=1)
BLOOD_M6_RESULT: PASS (pass=14 fail=0 lock_ok=1)
BLOOD_M7_RESULT: PASS (pass=14 fail=0)
BLOOD_MAP_RESULT: FAIL (known_fail=1，VM 引擎对照通过)
```

## 7. 集成约束更新（累计）

1. 单 Blood 执行上下文 + Executor 统一提交（M5）；trap 在 Executor 内捕获，业务锁由调用方持有/释放（M6）。
2. 受控 trap 捕获/返回：已验证多层调用、回调嵌套、OOM(7)、assert(9)、bounds(4) 恢复；禁止跨任务/中断。
3. **不得使用 `std.Map`**（Xtensa 桥接缺陷）；`Vec`/`str`/`std.enc`/`std.tasks`（内联）可用。
4. `std.sys` 仅 `SleepSys`（usleep）与 `Clock`（经 WASI shim）可用；Process/Fs/Env 不适用。
5. 性能：Blood 在 Xtensa 上比同优化等级 C 慢 4–7.5×（crc/build/parse 实测）；按互操作收益而非性能决策。
6. 小结构体 C ABI 走指针；40 B 以上大结构体 byval/sret 与 C 一致（M4）。


## 8. M6.1 收口与审计响应（3036937 审计后，2026-12-31）

上游审计判定「M6 暂缓关闭：深层 trap 的资源回收证据不足」。复核后**成立且比审计更严重**：
IR 取证发现原 `deep_impl` 中 **allocs=0**——Vec/str 因结果未被使用被编译器整体 DCE 掉，
"资源跨越 trap 点"的前提不成立，`heap_leak=0` 只是空转测试的副产品。

### 修复（全部实板复验，ELF `a8f9cf7f35e0...`，`checks: pass=1901 fail=0`）

| 审计项 | 处置 | 实测 |
|---|---|---|
| M6.1 资源存活验证 | `deep_impl` 每层把 Vec/str 内容经新增 `Sink` extern service（`m1_sink_write`）落到 C 侧静态缓冲（数据逃逸 ⇒ 无法 DCE）；trap 后逐层校验 7 层 ×（64B 原始 + 128 字符大写 hex）内容 | `sink_ok=1`，`allocs=21`（7 层 × Vec grow + str + of_str） |
| M6.1 资源回收验证 | `blood_bridge` 分配器增加活动计数（`blood_bridge_alloc_counters[_reset]`：次数+字节数）；泄漏判据改为**硬断言**：`drop 跳过 ⇒ leaked_blocks ≥ 2(depth+1) 且 heap_loss ∈ [leaked_bytes, leaked_bytes+64×(depth+1)]`；`drop 前置 ⇒ 零泄漏`。两种都判定，不再只打印 | `allocs=21 frees=21 leaked_blocks=0 leaked_bytes=0 heap_loss=0` ⇒ **drop 全部入账，零泄漏（计数证明，非推断）** |
| M6.1 恢复边界 | 维持「受控 trap 捕获」口径（非通用 unwind）；已在文档与 `blood_trap.c` 注释中明确：恢复仅限同一任务、Executor 模型内；深层 trap 经 `blood_bridge_call` 捕获，跨任务/中断禁止 | 深度 1..6 全部恢复，后续 crc `0x29B1` |
| P1 Executor 初始化回滚/幂等 | `blood_executor_init()` 改为一次性状态机（0/1/<0），创建中并发调用直接拒绝；失败路径逆序销毁 task/信号量/队列并保持失败态 | 代码评审通过；正式集成（M5.1）时实板验证失败注入 |
| P1 CI 路径漏 `components/blood_bridge/**` | `blood.yml` push/PR 两个触发器的 paths 均已补上 | YAML 校验通过 |
| P2 版本子串匹配 | `build_esp32s3.py` fullmatch 解析 `blood <ver> (#<commit>, store vintage #<vintage>)`；version 与 lock 精确比对（强制），commit/vintage 为各平台构建哈希、只记录并标记 `*_matches_lock`（lock 的 SHA256 才是身份锚点）；esp-clang 按 tag 或**数值版本逐分量精确比较**（防 121.1.3 误含 21.1.3） | 构建/清单实测通过 |
| P2 清单缺 clang 版本与优化档 | manifest 新增 `blood_xt_opt`、`blood_version_parsed{...}`、`clang_version_full`、`clang_tag_match`、`commit_matches_lock`/`vintage_matches_lock` | manifest 实测：`blood_xt_opt=-O2`、`0.0.28/905363dd/b6a0044a`、`clang version 21.1.3 (…esp-21.1.3_20260408)` |
| P2 M6/M7 计数混用、锁责任计入 M5 | app_main 按里程碑独立统计：M6=trap 恢复+锁责任、M7=lproto、SYS=usleep/clock、M5=Executor、Map 独立 known-fail | 结果行：M5 12 / M6 11(+lock) / M7 6 / SYS 2 全 PASS |
| P2 WASI clock ID 未收敛 | `__wasi_clock_time_get` 只接受 REALTIME(0)/MONOTONIC(1)，其余返回 `WASI_ERRNO_INVAL(28)` | 代码评审通过 |

### Executor 调度适配（M5.1，正式集成前必须完成，本轮仅记录不动默认值）

审计指出的调度冲突成立：Executor 默认 priority 6 / core 1，高于主线 `sensor_display_task`(core1,p3)
与 `imu_source_task`(core1,p2)；且主线内部堆稳态仅 88 KB/最大块 31 KB，Executor 12 KB 栈 +
队列/信号量目前为动态创建。**约束已写入 `components/blood_bridge/include/blood_bridge.h` 与本节**：
正式接入前必须按真实任务结构重新评估 core/priority、验证 IMU 20Hz 节拍/FIFO/最大空闲块，
且业务任务不得在持有 LVGL/SPI 等 Executor 回调路径所需锁时阻塞等待 `blood_executor_run()`。
默认参数保持不变（测试工程结论不适用于整机），改动留待 M8 影子集成时以实测数据决定。


## 9. M6.1.1 / M5.1.1 / M3.1.1 收口（8edf80d 审计后，2026-12-31）

上游审计（8edf80d）9 项全部核实成立，逐项处置（ELF `0eaa3e1d45d4...`，`checks: pass=1920 fail=0`）：

| 审计项 | 处置 | 实测 |
|---|---|---|
| P1 泄漏门禁第二分支会 PASS | 删除「泄漏且账目相符也算过」分支；**只允许零泄漏**：`frees<=allocs && leaked_blocks==0 && leaked_bytes==0 && |heap_loss|<=64 && allocs==预期(3×(depth+1))`；泄漏形态改为只打印 EXPECTED_LEAK 类信息不计 PASS | `deep(6): allocs=21 frees=21 leaked_blocks=0 leaked_bytes=0 heap_loss=0` ⇒ M6 11/11 PASS |
| P1 trap 时刻分配快照 | `trap_finish()` 在 longjmp 前捕获 `blood_bridge_last_trap_alloc_snapshot()` | 实测快照 `active=0`：**Sink 写入后编译器急切 drop**（每层 alloc 6/9/…/21 递增、trap 前已回收）——即审计分类一「资源在进入更深层前已释放」，属诚实结论而非泄漏；`snap_active>0 且事后未回收` 才是跳过清理 |
| P1 Executor init 竞态 | `0→CLAIMED(-5)` 转移移入 `portMUX` 临界区（check-and-set 原子）；资源创建不持锁，终态再进临界区发布；`blood_executor_run()` 读状态走同一临界区（`blood_executor_init_state()`） | 注入 4 失败点均 `-1/-2/-4` 且回滚后 `tasks_delta=0` |
| P1 失败注入 | `blood_executor_test_fail_at(1..4)`（仅测试钩子）+ `blood_executor_test_reset()`；M5 增 `test_executor_init_contract()`：4 注入点、失败态幂等重入、双核并发 init（注入）独占权、双核并发 init（无注入）恰好创建 1 个 Executor 任务 | `EXEC concurrent init: rc0=-1 rc1=-1 state=-1`（注入）/ `rc0=0 rc1=0 state=1 tasks_delta=1`（无注入） |
| P2 clang 数字子串匹配 | 从 `clang version X.Y.Z` 提取三元组逐分量与 lock 比较 | 实测 tag 命中（Windows）；CI Linux 走 numeric 分支 |
| P2 lock 单一来源 | esp-clang linux-x86_64/aarch64 SHA256 与 URL 模板入 `toolchain.lock.json`；CI 安装步骤从 lock 读取（workflow 不再重复维护） | CI 自动验证 |
| P2 blood 正则 | `re.match` → `re.fullmatch`（整行必须符合格式） | 已生效 |
| 文档矛盾 | §1 旧 `heap_leak=0` 归因替换；§8 三元组描述修正（commit/vintage 非失败条件、clang 支持 numeric） | 本节即为准 |
| 跨核 `volatile done` | M4/M5/M6 三处 worker 完成标志全部改为 `xTaskNotifyGive(owner)` + 主任务 `ulTaskNotifyTake` 计数等待（跨核 happens-before），不再轮询 volatile | `done=3/3`、`done=2/2` 稳定 |

**M6.1.1 诚实结论**：本实现下资源不「存活到 trap 点」——每层 Sink 写入后即被急切 drop，
trap 时刻无活动分配。因此 M6.1 的可声明范围是：*分配真实发生（Sink 逃逸阻止 DCE）、
全部在 trap 前回收、零泄漏、trap 可恢复*；「跳过清理导致泄漏」形态的检测能力已由
快照+硬断言就位，一旦未来编译器改变 drop 时机会被立即判 FAIL。

### M5.1 前置条件（维持 §8 结论）
Executor 默认 priority 6 / core 1 / 栈 12288 B 不带入整机；正式接入前按真实任务结构
重新评估并实测 IMU 20Hz 节拍、FIFO、内部堆最大块、锁环、看门狗（见 §8 末段）。


## 10. M5.1.2 整机负载验收（875c376 后，2026-12-31）

**方法**：独立测试工程内构建「产品同构」任务骨架——sensor(core1,p3,8192,50ms/4ms 忙)、
imu(core1,p2,4096,50ms/1.5ms 忙)、gui(core1,p3,4096,33ms/1.2ms 忙)——复刻主线
`sensor_display_task`/`imu_source` 的核/优先级/周期；2 个业务提交者（p3，持模拟总线锁、
按节拍提交、非自旋）持续打 Executor。Executor 用 `blood_executor_test_set_sched()`
在 4 个调度组合间重建（每个组合 5 s）。真实 LSM6DS3 走 SPI+INT1 与 LCD 共总线，
不在测试工程复刻——**20Hz 节拍/FIFO ovf 真值在 M8 影子集成（整机 DIAG）里核对**；
本测试量化的是调度干扰本身。

**结果**（ELF `b86ea326b869...`，`checks: pass=1957 fail=0`，`BLOOD_M512_RESULT: PASS`）：

| 组合 | periods(3 任务合计) | 整拍错过 | 最坏抖动 | jobs | heap/largest Δ | Executor 栈 HWM |
|---|---|---|---|---|---|---|
| core1_p6（默认） | 354 | **0** | 4473 µs | 1002 | 0/0 | 11004 B |
| core1_p4 | 354 | **0** | 4505 µs | 1002 | 0/0 | 同 |
| core1_p3 | 354 | **0** | 4124 µs | 1002 | 0/0 | 同 |
| core0_p5 | 353 | **0** | 8722 µs | 960 | 0/0 | 同 |

**判据**（全部通过）：硬门禁 = 整拍错过 0（20Hz 节拍保全）；抖动 < 12 ms（远小于最小周期
33 ms，不影响任何拍内完成；同核 ~4.5 ms、跨核 ~8.7 ms 属正常调度抖动）；无任务饿死
（done=5/5，periods≈理论值）；内部堆与最大空闲块零漂移；Executor 栈 HWM 11004/12288 B
（占用 ~1.3 KB，余量充足）；无 trap、无看门狗事件、无锁环（持锁提交 + Executor 回调不取该锁）。

**排障记录（对后续集成有教训价值）**：
1. 首版提交者 p5 自旋（`taskYIELD`）且高于实时任务 ⇒ 同核 p2/p3 被饿 4.7 s
   （worst_jitter=4.75 s）。修正为业务节拍 `vTaskDelay(1)` + p3。教训：**负载模拟必须
   复刻真实任务的节奏与优先级，否则测出的是骨架缺陷而非调度缺陷**。
2. 汇总判据与单项 ck 阈值曾不同步（8000 vs 12000）导致结果行误 FAIL——修复后以
   `checks` 全零失败 + 结果行 PASS 双口径一致。

**M5.1.2 结论**：Executor 在产品同构负载与全部 4 个调度组合下不破坏实时任务节拍，
默认组合（core1/p6）表现最好（抖动 4.5 ms、吞吐最高）。**仍不将默认参数带入整机**：
p6 高于主线 sensor(p3)/imu(p2) 属「Executor 抢占一切」结构，整机接入前必须按 §8
约束重新评估（候选：p4 同核或 p3 同核，本测试显示 p3 同核也完全可用且抖动最小）。


## 11. M5.1.2.1 门禁与测量口径加固（bee987c 审计后，2026-12-31）

上游审计（bee987c）判定「M5.1.2 尚不宜正式收口」，三个 P1 全部核实成立并已修复
（ELF `099b77f7be50...`，`checks: pass=1989 fail=0`，`BLOOD_M512_RESULT: PASS`）：

| 审计项 | 处置 | 实测 |
|---|---|---|
| P1-1 提交者丢弃返回值/trap ⇒ 失败计成功 | `pl_worker` 校验 `ti.trapped==0 && rc==lp_crc16(in,64)`，区分 `jobs_ok/jobs_fail`；硬门禁：`jobs_fail==0 && jobs_ok==jobs && exec stats.traps/jobs_failed 不增 && jobs_done 增量==jobs_ok` | `ok=1001 fail=0`，Executor 统计一致 |
| P1-2 堆零漂移只打印 | 两个独立硬门禁：`|heap_free_d|<=512` 且 `|largest_block_d|<=512`（双向）；任务计数回归基线（`m512_no_task_leak`） | `heap_d=0 largest_d=0`，任务数无残留 |
| P1-3 零 Tick 让出风险 | 起始打印 `configTICK_RATE_HZ=100`；延时改 `ceil(remain/tick)` 绝对节拍表（量化误差表现为固定抖动、不累积）；`vTaskDelay(0)` 路径消除 | tick=100 显式留痕 |
| P2-4 周期数只看总和 | per-task 门禁：各自 `periods ≥ 理论值×90%`、`missed==0`、`worst_jitter < 自身周期/2`（含 tick 量化；33ms 任务即 16.5ms） | 全过（sensor/imu 25ms、gui 16.5ms 上限内） |
| P2-4 错失计数 | `missed += jitter/period`（晚多拍计多拍，`jitter==period` 也计入） | 已生效 |
| P2-8 失败清理 | 统一清理路径：`stop_flag` 请求退出 → 等已创建任务全部通知 → 验证无残留 → 再删互斥量；未等齐 5 done 也走同一退出协议 | 代码落地（正常路径无注入） |
| P2 措辞 | 文档明确：`gui` 是「模拟 GUI 周期任务唤醒抖动代理」（非 LVGL 锁等待/flush 耗时）；`imu` 是「低优先级周期压力代理」（非 FIFO 中断批量时序）；LVGL 锁等待/flush/50ms 长尾/GUI 完成时间列入 M8 整机 DIAG 清单；core0_p5 组合未含 wifi(p4)/usb(p2) 背景负载，M8 补测 | 本节即为准 |
| lock 措辞 | `toolchain.lock.json` M6 描述改为「Sink 逃逸阻止 DCE…实测每层急切 drop、trap 时无活动分配」 | 已改 |

**修正后的量化结果**（绝对节拍表 + tick 量化显式化，抖动读数比上轮大是口径变化——
ceil 延时把量化计入抖动，而非调度退化）：core1_p6 12713µs / core1_p4 12765µs /
core1_p3 12369µs / core0_p5 16346µs，全部为各自半周期门禁内（gui 16.5ms 限），
missed=0、jobs ok=1001/959 fail=0、堆与最大块 Δ=0、任务数无残留、Executor 栈 HWM 11004/12288。

**调度候选结论（供 M8 定夺，不预先锁定）**：core1/p3 抖动最小（12369µs）、
core1/p6 与 p4 相当（~12.7ms）；审计倾向 core1/p3 的理由成立（p6 主动压制实时链），
最终在 M8 整机（真实 LVGL/SPI/FIFO/Wi-Fi 并行）里按 DIAG 数据定。


## 12. M5.1.2.2 清理竞态/门禁真双向修复 + 60s 四组合复测（00c6bc9 审计后，2026-12-31）

审计（00c6bc9）两处 P1、三处 P2 全部核实成立并修复（ELF `b3e3649eb2ef...`，
`checks: pass=1997 fail=0`，`BLOOD_M512_RESULT: PASS`）：

| 项 | 修复 | 实测 |
|---|---|---|
| P1-1 largest 门禁假双向 | 旧式 `largest1+512>=largest0 && largest0<=largest1+512` 两行确为同一条件；改有符号差值 `largest_delta∈[-512,+512]`（计算上移到采样点，printf/ck/汇总共用） | 4 组合 `largest_d=0` |
| P1-2 清理竞态 | 广播停止后**必须等齐 created 个退出才删资源**；等不齐 ⇒ `fatal=1`：保留现场（不删 bus/Executor）、报 FAIL、不进下一组合——宁可留现场也不释放仍被使用的对象 | 代码落地（正常路径未触发） |
| P2-1 volatile 跨核 | `stop_flag` → **EventGroup 广播**（`xEventGroupSetBits/GetBits`，FreeRTOS 同步原语） | 已生效 |
| P2-2 结果绑定 | `m512_no_task_leak`、Executor 统计一致性、`m512_final_init` 全部 `ok = ok && cond`；workers 未等齐单独 ck | 双口径一致 |
| P2-3 时长/输出 | 每组合 **60 s**（原 5 s）；per-task 独立输出 `periods/missed/worst/avg/neg_wakes` | 1200/1200/1818 拍 |

### 60 s × 4 组合量化结果

| 组合 | missed | worst(global) | jobs ok/fail | sensor worst/avg | imu worst/avg | gui worst/avg |
|---|---|---|---|---|---|---|
| core1_p6（默认） | 0 | 12730 µs | 12001/0 | **0**/0 µs | 4969/4397 µs | 12730/4466 µs |
| core1_p4 | 0 | 12751 µs | 12001/0 | 0/0 | 4995/4423 µs | 12751/4483 µs |
| core1_p3 | 0 | 12364 µs | 12001/0 | 0/0 | 5177/4347 µs | 12364/4161 µs |
| core0_p5 | 0 | 16321 µs | 11492/0 | 4353/4353 µs | 14353/9415 µs | 16321/6572 µs |

### 测量口径的诚实结论（neg_wakes 取证）

per-task 诊断暴露 `sensor avg` 异常 → 加 `neg_wakes`（早于 µs 绝对节拍表醒来的次数）取证：
- **sensor neg_wakes=1200/1200**（core1 各组合，每拍必现）：FreeRTOS `vTaskDelay(n)` 按 tick
  计数唤醒，若在 tick 中途开始延时，会相对 µs 时基**早醒至多一个 tick（10ms）**——这是
  tick/µs 相位差的固有特性，非调度异常；sensor 忙 4ms + 50ms=整 5 tick，每拍都命中。
- gui neg_wakes≈16%（33ms=3.3 tick，取整后部分拍早醒）；core0_p5 的 sensor/imu 无早醒
  （该组合受跨核负载，全部晚醒）。
- **抖动窗口的真实口径 = [-1 tick, +worst]**；missed==0（绝对 µs 表整拍错失）仍是最硬门禁，
  worst 侧含量化已如 §11 处理。前两轮（bee987c/00c6bc9）报告的「worst_jitter」因此只反映
  晚醒侧；本轮起 neg_wakes 一并留痕。

### 调度候选（供 M8，维持审计倾向）
core1/p3：worst 12.4ms（gui 半周期门禁内）、imu avg 最小（4.3ms）、jobs 吞吐与 p6 相同
（12001）；core1/p6 无优势。最终参数在 M8 整机（真实 LVGL/SPI/FIFO/Wi-Fi）DIAG 定。


## 13. M8 影子集成完整演练（core1/p3，用户指令先演练，2026-12-31）

**结构**（审计既定，全部落在独立测试工程，主线固件零改动）：帧生产者（模拟 LoRa 输入，
节拍 1 job/tick）→ 复制帧 → 有界队列(8 深非阻塞，满=旁路丢弃计数) → 影子消费者 →
Executor(**core1/p3** 候选) 跑 Blood `lp_build/lp_parse` → 与 C 权威（生产者用 C
`lp_build/lp_parse` 预先算好的期望帧/字段）逐字节/逐字段差分。同时产品同构实时任务
（sensor/imu/gui）全程并行跑。七类帧循环：正常/最大载荷(64B)/空载荷/VER 错/CRC 错/
截断/非法 LEN。

**结果**（ELF `24e6d8d4` 系→最终 `b86ea326`…，`checks: pass=2009 fail=0`）：

```
M8 DRILL: produced=1201 dropped=0 diff_ok=1201 diff_fail=0 missed=0
          exec_traps=0 exec_failed=0 stack_hwm=11564/12288
BLOOD_M8_DRILL_RESULT: PASS (core1_p3 executor candidate)
```

- 七类帧差分：1201/1201 全一致（合法帧 build 逐字节 + parse 全字段；损坏帧两侧一致拒绝）；
  血侧零 trap、零 job 失败。
- 旁路不干扰实时链：整拍错过 0（M5.1.2 口径）；队列未触背压（drop=0，丢弃计数通路已就位）。
- Executor 栈 HWM 11564/12288 B（⚠️ 本行「余量 724B」为历史误读，**已被 §14 纠正**：HWM=最小剩余 11564B，最大观测用量仅 ~724B，12KB 栈不偏紧，不因此升 16KB）。

### 排障记录（两处真实缺陷 + 两处测试口径）
1. 🔴 **`xQueueSend(q, &pool[i], 0)` 经典误用**：把「结构体首 4 字节」当指针入队
   （BSS 清零 ⇒ 全 NULL），导致生产者拿到 NULL、首版直接 StoreProhibited panic。
   修复：先取 `m8_job_t *p = &pool[i]` 再 `xQueueSend(q, &p, 0)`；新增预填充回读校验
   （`m8_prefill_verify`，bad=0）。**教训入陷阱库：FreeRTOS 队列传指针必须传指针变量的地址**。
2. 阈值口径两处不同步（ck 2000 vs 汇总 2000/实际吞吐 1201）——已统一为 ≥1000 并注明实测吞吐。
3. 汇总 printf 的 `
` 因 raw 字符串写成字面量——已修。
4. 取证增强保留：pool 预填充回读、producer/consumer 指针轨迹、超时取证打印（队列水位/Executor 统计）。

### 结论
- **core1/p3 完整演练跑通**：影子旁路（非阻塞、C 权威、Blood 不触碰发送链路）在候选调度
  配置下 1201 帧零差分失败、实时链零错过、Executor 栈余量偏紧但可用。
- 下一步（真实固件影子集成）前置：①Executor 栈提高到 16KB 或实测复核；②整机 DIAG 增加
  IMU 20Hz/FIFO ovf/LVGL 锁等待/flush 耗时/50ms 长尾；③core0 加 wifi/usb 背景负载复测。


## 14. M8.0.1 审计收口（5be0fb4 审计后，2026-12-31）

审计（5be0fb4）判定「M8-0 演练方向正确但尚不能宣布验收通过」，三 P1 + M512 一 P1 +
三 P2 全部核实成立并修复（ELF 系 `b3e3649e`→最终复测，`checks: pass=2011 fail=0`）：

| 项 | 处置 | 实测 |
|---|---|---|
| P1-1 消费者永不自行退出（150s 超时伪装 PASS） | producer 结束即 `xEventGroupSetBits(PT_STOP_BIT)`；消费者排空工作队列后退出；45s 未齐 dones = 退出协议缺陷判 FAIL（TIMEOUT 只取证不再伪装） | 结果在自然时间内产出，全程 **0 次 M8 TIMEOUT** |
| P1-2 三类负向帧无效 | 真实构造：**VER 错**=改 VT 高四位+重算 CRC（仅版本非法）；**截断**=合法帧线上长度 -1（严格等式拒绝）；**非法 LEN**=LEN 字节改 65+重算 CRC（仅 LEN 非法）；**CRC 错**保持破坏字节 | job 轨迹：cat=4/5/6 均 `pr=2`（Blood parse 拒绝线上帧）与 C 一致 |
| P1-2差分口径 | 不再预置 `c_parse_ok`：消费侧对同一线上帧**实时调用 C `lp_parse` 与 Blood parse**，要求结论一致且字段一致 | 1201/1201 |
| P1-3 汇总未绑定 | 全部门禁绑定 `ok`：退出协议、记账恒等式 `produced=processed+dropped`、`dropped==0`、工作队列排空、`null_from_free==0`、栈 HWM≥1024 | `checks 2011/0` 且结果行 PASS 同口径 |
| M512 fatal 释放 EventGroup | fatal 分支不再 `vEventGroupDelete(stop_eg)`（仍有存活任务 GetBits）；正常路径才删 | 代码落地 |
| M8 任务创建失败清理 | 复用 M5.1.2.2 安全协议（记录 created、等齐才删） | 代码落地 |
| P2-1 parse 读的是 C 帧 | `job_m8_build` 保存 `b_frame_len`；parse 改为**双向**：parse(c_frame@wire_n) 与 parse(b_frame@b_frame_len) 各存独立字段组；闭环差分③=合法类目下 Blood parse(自己的 b_frame) 必须成功且字段与 C parse 一致 | 1201/1201（pr bit1 闭环全过） |
| P2-2 平均抖动失真 | 拆双口径：`avg_pos`=正向迟到累计/正向样本数；`avg_signed`=有符号总和/全部样本（早醒为负） | sensor avg_signed≈负值（tick 相位差），不再伪装 0 |
| 栈水位文档 | 🔴 修正：`uxTaskGetStackHighWaterMark`=**最小剩余空闲**（Xtensa StackType_t=1B 无放大）。`11564/12288` = 剩余 11564B、**最大用量仅 ~724B**——前文档「余量 724B」解读反了；12KB 栈不偏紧，不盲目升 16KB，保留 ≥1024B 剩余门禁、整机再验证 | 文档本节为准 |

**M8-0.1 结果**：`produced=1201 dropped=0 diff_ok=1201 diff_fail=0 missed=0
exec_traps=0 exec_failed=0 stack_hwm=11564/12288`，
`BLOOD_M8_DRILL_RESULT: PASS`（core1/p3），全程无 M8 TIMEOUT。定位仍为
**M8-0 影子管线演练**（真实 LoRa 链路/整机 DIAG 未动），与真实固件影子集成明确区分。


## 15. M8.0.2 加固（fea3f60 审计后，2026-12-31）

审计（fea3f60）判定「M8-0.1 正常路径可通过验收」，1 P1 + 5 P2 全部核实成立并修复
（ELF 复测版，`checks: pass=2011 fail=0`，`BLOOD_M8_DRILL_RESULT: PASS`）：

| 项 | 处置 | 实测 |
|---|---|---|
| P1 M8 异常清理不安全 | 复用 M512 协议：`created` 计数、失败即广播停止、**等齐 created 才删队列/EG/Executor**；等不齐打印 fatal 并保留现场（含 EG）不进后续测试；等待上限改为 `dones==created` 而非固定 5 | 代码落地（正常路径 5/5） |
| P2 非法 LEN 向量不自洽 | 真·74B 自洽向量：手工 65B 载荷、LEN=65、`wire_n=HDR+65+CRC`、CRC 对头部+完整 65B 载荷重算 ⇒ 除 LEN 超限外结构与 CRC 均正确，隔离 LEN 上限检查 | cat=6 全过 |
| P2 截断类可能零载荷 | cat=5 强制 `len≥1`，保证 `wire_n-1 ≥ LP_MIN_FRAME`，专测严格长度等式 | cat=5 `pr=2`（拒绝） |
| P2 类别预期未绑定 | 差分①改为 `ok = (cok==expect) && (bok==expect)`（0..2 必收、3..6 必拒）——防 C/Blood 同错互证 | 全过 |
| P2 汇总缺三细节 | `prefilled`/`m8_prefill_bad` 提为文件级并入 `ok`；`free_restored`（free 队列回到 12）；消费者归还 `xQueueSend` 返回值计 `free_send_fail`；`null_from_work` 移入 `s_m8` 双 null 门禁 | 全过 |
| P2 记账恒等式语义错 | 改为 `diff_ok+diff_fail == produced`（produced 只计成功入队；dropped 独立） | `1201 == 1201` |
| 文档 §13 旧栈结论 | 已就地标注「⚠️ 历史误读，已被 §14 纠正」 | 本节为准 |

**下一阶段路线（采纳审计建议）**：M8-0.2 至此封存独立演练；转入**整机 DIAG 固定指标**
（sensor 50ms 周期/长尾、imu FIFO 水位/溢出、LVGL 锁等待/flush、SPI 共享总线、Executor
提交/耗时/trap、内存极值、任务拓扑快照——µs 级采样、热路径只累计极值、1Hz 汇总输出，
避免诊断改变被测系统）→ core0 背景负载三场景（Wi-Fi 单独 / USB 连续 / Wi-Fi+USB）→
真实 LoRa 接收链非阻塞影子接入。`esp_lvgl_port` 任务的真实 core/优先级在 DIAG 阶段记录，
不预设；Executor core1/p3 维持「候选」定位。


## 16. M8.0.3 收口（fa8a64c 审计后，2026-12-31）

初审（fa8a64c）1 P1 + 3 P2 + 1 文字项全部核实成立并修复（ELF 复测版，
`checks: pass=2011 fail=0`，`BLOOD_M8_DRILL_RESULT: PASS`）：

| 项 | 处置 | 实测 |
|---|---|---|
| P1 两处 fatal 分支仍删 EventGroup | 属实（M8.0.2 补丁自相矛盾：注释说保留、代码调用 Delete）——两处 fatal 均移除 `vEventGroupDelete`，保留队列/EG/Executor 全部现场 | 代码落地 |
| P2 free_send_fail 未入 PASS 条件 | 属实（只进了诊断参数）→ 新增 `free_returns_ok` 并入 `ok` | 全过 |
| P2 producer 归还未查返回值 | 改用同一 `free_send_fail` 计数器 | 全过 |
| P2 队列部分创建失败不闭环 | 逐个删除已成功创建的队列 + Executor 关停 + EG 删除（此时无任务引用，安全） | 代码落地 |
| P2 free 队列指针完整性 | 最终校验：取出全部 12 个指针，逐一验证在池地址范围内、无重复、恰好一次，再原样放回 | 全过 |
| 小项 记账旧注释 | 改为 `produced = processed（dropped 独立计数）` | 已改 |

**M8-0 至此正式封存**（正常路径 + 异常清理协议均已闭环）。
下一里程碑 **M8-1 整机 DIAG**，验收顺序（采纳审计建议）：
1. 正式固件 DIAG 基线（不接 Blood）：sensor 50ms 周期、IMU FIFO、LVGL 锁/flush、
   SPI 共享总线、内部堆、任务栈；
2. core0 三负载（Wi-Fi 单独 / USB 单独 / Wi-Fi+USB）基线与长尾差异；
3. 最后接真实 LoRa 接收旁路（C 正常接收校验后复制帧→非阻塞有界队列→Blood；
   记录 produced/dropped/processed、队列最大水位、Executor 等待耗时、C 主链接收处理时间变化）。

---

# M7.1 性能优化（2027-01-01，M7.1.1-M7.1.4 + M7.1.4.1 完成）

## 结论（M7.1.4.1 修正公式后的正式数据）

- **正式 CRC 实现切换为 16 项半字节查表 + 顶层只读常量**
  （`const LPROTO_CRC_TBL4: [u16; 16]`，`lproto_crc16` 与 `lproto_crc16_tbl4` 共享核心）：
  反汇编证实函数内 `let` 数组每次调用都生成 16×`l32r+s16i` 栈初始化，
  改为顶层 `const` 后常量进 .rodata、直接 `l16ui` 读取，再降 5.8%。
  64B 逐位 15.99µs → 表(栈) 12.37µs → 表(rodata) **11.65µs（累计 -27%）**；
  无分支掩码版 16.54µs 反而更慢，弃用。
- **严格 ABBA 五时间点基线**（t0..t4 = C1|B1|B2|C2，6 轮中位数，ns/op，多载荷 8/16/32/64B）：

  | 操作 | C(-O2) | Blood(tbl4/rodata) | 倍率 |
  |---|---|---|---|
  | CRC8 | 0.473 µs | 2.080 µs | 4.40× |
  | CRC16 | 0.806 µs | 3.448 µs | 4.28× |
  | CRC32 | 1.473 µs | 6.183 µs | 4.20× |
  | CRC64 | 2.808 µs | 11.653 µs | **4.15×** |
  | build64 | 4.399 µs | 13.647 µs | 3.10× |
  | parse64 | 5.662 µs | 14.662 µs | 2.59× |

- 🔴 **旧报告「C=7µs / Blood=11µs / 1.6×」已作废**：旧代码漏了 C2 结束时间戳 t4，
  把 Blood2 耗时误计入 C 侧，系统性抬高 C 耗时、掩盖真实差距。
  修正后数据与最早单轮 -O2 测量（C 2µs、Blood 逐位 15µs）自洽。
- 逐位版保留为 `blood_lp_crc16_bit` 参照实现（回归差分锚点）。

## 验收

- 1200 帧伪随机载荷 × 全变体与 C `lp_crc16` 逐帧差分全等（sink 全等）；
- build/parse 全量 M7 差分、parse ABBA 循环内字段校验、CONC 16000/16000、
  EXEC 1200、M6 200 全过；
- 唯一 FAIL 为已知 std.Map Xtensa 缺陷（未变）；
- 日志 `.workbuddy/log_m7141.txt`（五时间点修正）、`.workbuddy/log_m7142.txt`（顶层 const 表）；主固件已恢复。

## 方法论记录

- 基准必须 ABBA 交错，且**必须打满五个时间戳**（t0=C1起 t1=C1止 t2=B1止
  t3=B2止 t4=C2止），否则 C 侧会混入 Blood 耗时。
- 输出 ns/op 而非整数 µs/op：8B/16B 单次不足 1µs，整数除法截断失真。
- C 参照必须用 CMakeLists 单独 -O2 的 `lp_crc16`，app 内联函数按 -Og 编译会虚增 16 倍。
- Blood 前端可达性：`--emit ir` 以 `main()` 为根，新增 @export 必须在 main() 内
  触达，否则对象文件不含该符号（链接期 undefined reference）。

---

# M7.1.5 Executor 端到端耗时与排队统计（2027-01-01）

## 埋点（components/blood_bridge）

`exec_req_t` 增 `submit_us`/`start_us`，`blood_executor_stats_t` 增
`n_samples`、`wait/exec/e2e` 的 sum/min/max 与 `queue_depth_max`；
新增 `blood_executor_stats_reset()`（只清耗时窗口，不动累计 jobs/traps）。
全部使用 `esp_timer_get_time()`，统计在 `s_stats_mux` 临界区内更新；
队列峰值在执行器 `xQueueReceive` 后采样（避免高优先级执行器抢先消费导致调用方读到 0）。

## 板测（测试固件 core1/p3 提交者，crc+hex 组合作业）

| 提交者 | 作业数 | wait_avg/max (µs) | exec_avg/max (µs) | e2e_avg/max (µs) | 队列峰值 | 栈 HWM |
|---|---|---|---|---|---|---|
| 1 | 800 | 12 / 18 | 793 / 2640 | 846 / 2739 | 1 | 8504 B |
| 3 | 2400 | 12 / 1487 | 790 / 2689 | 2578 / 7816 | 1 | 8504 B |

- 单执行器串行化：3 提交者 e2e 约为单提交者的 3 倍（2578 vs 846µs），
  但 `queue_depth_max=1`——`blood_executor_run()` 是同步阻塞提交，
  背压天然有界，不会出现队列爆满或无界排队。
- 3 提交者 `wait_max=1487µs` 来自三任务竞争调度，而非请求队列积压。
- 3200 作业 `pass=3200 fail=0 traps=0`；日志 `.workbuddy/log_m715b.txt`。

## M7.1.6 测量精度修正（审计 P2）

- `queue_depth_max` 改名 `inflight_max`（执行中+等待中在途数），另设
  `queue_wait_max`（纯等待数）；`exec_us` 时间戳收紧到 `blood_bridge_call()`
  返回瞬间，不再包含结果拷贝/栈高水位采样。
- `e2e` 起点前移到 `blood_executor_run()` 入口（含 `pool_wait_us` 空闲槽位等待），
  新增 `completion_wakeup_us = e2e - pool - wait - exec`（逐样本扣减）。

| 提交者 | pool | wait avg/max | exec avg/max | comp avg | e2e avg/max | inflight_max / queue_wait_max |
|---|---|---|---|---|---|---|
| 1 | 4 µs | 12 / 18 µs | 537 / 2385 µs | 297 µs | 852 / 2745 µs | 1 / 0 |
| 3 | 6 µs | 13 / 2431 µs | 532 / 2452 µs | **2025 µs** | 2577 / 7818 µs | 1 / 0 |

结论（M7.1.6.1 复审更正）：`comp` 不是纯唤醒延迟，其残差还含结果写回、
栈水位采样、统计更新、`xSemaphoreGive` 与调用方恢复/计时开销，已于
M7.1.6.1 更名为 `post_exec_residual_us`，并把数量指标 `queue_wait_max` 更名为
`queue_pending_max`（纯等待请求**数量**，不是微秒）。新增独立
`notify_us`（`xSemaphoreGive` 前 → `xSemaphoreTake` 返回后）精确测量真实
信号→恢复延迟：

| 提交者 | pool | wait avg/max | exec avg/max | residual avg | **notify avg/max** | e2e avg/max | inflight_max / queue_pending_max |
|---|---|---|---|---|---|---|---|
| 1 | 5 µs | 11 / 18 µs | 534 / 2384 µs | 296 µs | **38 / 100 µs** | 848 / 2742 µs | 1 / 0 |
| 3 | 6 µs | 11 / 22 µs | 529 / 2446 µs | 2022 µs | **1763 / 5603 µs** | 2569 / 7316 µs | 1 / 0 |

实测证实残差中约 87%（1763/2022µs）确为并发调度唤醒延迟，剩余 ~259µs 是
写回/统计/通知固有开销。

M7.1.6.2 口径收尾（复审后）：`exec_us` 起点改到新增的 `call_start_us`
（紧邻 `blood_bridge_call()` 前），剔除出队后读队列深度的时间；`e2e`
明确定义为「`blood_executor_run` 入口 → 调用方从 `xSemaphoreTake` 恢复瞬间」，
不含之后的结果复制、统计更新与归还空闲槽位。`post_exec_residual`
（即上述残差）除执行完成后开销外，还包含 `start_us → call_start_us`
之间的少量执行器准备时间。日志
`.workbuddy/log_m7161.txt`；测量框架封存。

## M7.1.6.2 封存（2027-01-01）

**状态：正式封存，冻结改动**（审计认可 `call_start_us` 边界、`e2e` 定义与
`notify_us` 测量，明确「不再继续做性能优化」）。

- 代码基线：`e68f5fa`（`components/blood_bridge/blood_executor.c`、`blood_bridge.h`）；
  证据分析文档基线：`a34ab78`；正式封存记录：`34edc87`；封存后措辞微调：本次文档提交。
- 复测数据（`tests/blood/esp32s3_app`，日志 `.workbuddy/log_m7162.txt`）：
  3200 作业 `pass=3200 fail=0 traps=0`；同测试固件中独立存在的 std.Map 已知缺陷
  FAIL（Xtensa 桥接缺陷，见 M7 节）**不计入** 3200 Executor 作业验收，二者分开记录。

| 提交者 | pool | wait avg/max | exec avg/max | residual avg | notify avg/max | e2e avg/max | inflight / pending |
|---|---|---|---|---|---|---|---|
| 1 | 4 µs | 12 / 18 µs | 537 / 2386 µs | 300 µs | 39 / 99 µs | 854 / 2756 µs | 1 / 0 |
| 3 | 4 µs | 12 / 18 µs | 531 / 2450 µs | 2036 µs | 1775 / 5757 µs | 2584 / 7829 µs | 1 / 0 |

- 指标口径封版：`exec_us` = `call_start_us → blood_bridge_call 返回`；
  `e2e` = `blood_executor_run` 入口 → 调用方从 `xSemaphoreTake` 恢复瞬间；
  `post_exec_residual` = `e2e − pool − wait − exec`（含 `start_us→call_start_us`
  准备时间、写回/栈采样/统计/通知/恢复）；`notify_us` = `xSemaphoreGive` 前 →
  `xSemaphoreTake` 返回后独立计时；`queue_pending_max` 为请求数量（非 µs）。
- 最终结论：单执行器串行化无队列积压（`inflight_max=1`、`queue_pending_max=0`），
  3 提交者 e2e 增量主要来自完成通知→调用方恢复的调度延迟（notify avg 1775 µs，
  占 residual 2036 µs 的 87%），执行器侧排队 `wait_avg=12 µs`。
- 后续变更视作新里程碑，须重新跑 ABBA 性能基准与 3200 作业验收。

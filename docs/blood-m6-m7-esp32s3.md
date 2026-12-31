# Blood M6/M7 + Map/std.sys on ESP32-S3（2026-12-31）

> 结论：**M6（trap 恢复专项：多层调用 + 锁责任）与 M7（`lora_proto` 全量 Blood 化 + 同 `-O2`
> 公平性能对比）实板通过**；`std.sys` 的 `SleepSys`/`Clock` 经垫片可用；**`std.Map` 在 Xtensa
> 桥接上确认存在代码生成缺陷（VM 正确、实板 lookup 失效），单独标记为已知不可用**。
> 测试固件 ELF `41b8fe081c08...`：`checks: pass=1901 fail=0`，M2/M4/M5/M6/M7 全 PASS，
> `BLOOD_MAP_RESULT: FAIL (known_fail=1)`。测后已恢复正式固件（`b1d8bcfda...` / 引导完成）。

## 1. M6：trap 恢复专项

| 探针 | 实测 |
|---|---|
| 多层调用 trap（`blood_trap_deep(1..6)`，每层 Vec 64B + str ~128B，深度 6 处 assert） | 每层均 `trapped=1 kind=9`，恢复后 `blood_crc_vec("123456789")` 仍 `0x29B1`；**heap_leak=0**（实测编译器在 assert 失败分支已先插 drop） |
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

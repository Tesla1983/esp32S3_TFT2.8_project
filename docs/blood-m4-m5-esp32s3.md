# Blood M4/M5 on ESP32-S3（2026-12-31）

> 结论：**M4（分配器 + C ABI 契约）与 M5（单一 Blood Executor）实板通过**。
> 测试固件 ELF `b75495824b22...`：`checks: pass=1882 fail=0`，
> `BLOOD_M2_RESULT: PASS`、`BLOOD_M4_RESULT: PASS (pass=32)`、`BLOOD_M5_RESULT: PASS (pass=12)`。
> 测后已从 16 MB 整片备份恢复正式固件（`ELF file SHA256: b1d8bcfda...` / 引导完成）。

## 1. 交付物

| 路径 | 内容 |
|---|---|
| `components/blood_bridge/` | 正式运行时桥接组件：`include/blood_bridge.h`、`blood_alloc.c`（8 字节对齐垫片 + `calloc/realloc` 契约 + OOM 故障注入钩子）、`blood_trap.c`（`setjmp/longjmp` 受控 trap 捕获/返回）、`blood_rtos.c`（FreeRTOS 服务垫片）、`blood_executor.c`（单一 Blood Executor） |
| `tests/blood/probe/lib.blood` | 新增 M4 ABI 探针：i64/u64 算术、f32/f64、struct（指针参数 / 大结构体 by-value + sret 返回）、`@repr(C,u8)` enum、slice 边界、Vec 分配 |
| `tests/blood/esp32s3_app/main/main.c` | 新增 `test_alloc_contract` / `test_abi_contract` / `test_alloc_oom` / `test_executor`，并把 M2 的 trap 测试切到 `blood_bridge_call()` |

## 2. M4：分配器与 C ABI 契约

### 2.1 分配器契约（实板）

| 项 | 结果 |
|---|---|
| `m1_blood_malloc8` 对齐（size 1..256 逐字节） | 全部 `ptr & 7 == 0`，填充/释放无异常 |
| `m1_blood_alloc(37, align)` 对齐 8/16/32/64 | 全部满足 `ptr % align == 0` |
| `calloc8` 清零 + 对齐 | 16×8 → 全 0、8 字节对齐 |
| `calloc8` 溢出 `0x10000*0x10000` / `0xFFFFFFFF*2` | 均返回 `NULL`（32 位 size_t 乘法溢出拒绝） |
| `realloc8` 增长/缩小 | 增长 8→64 保留前 8 字节、缩小 64→16 保留、结果均 8 字节对齐 |
| `realloc8(NULL,n)` / `realloc8(p,0)` / `free8(NULL)` | 分别等同 malloc / 释放并返回 NULL / 安全 |
| `realloc8` 失败（`blood_bridge_alloc_fail_after(0)`） | 返回 NULL、**旧指针内容完好**、`heap_before=383404 → heap_after=383404`（无泄漏） |
| 混合尺寸碎片压力（64 轮 × 64 块，8..1032 B） | 对齐全过、`heap_delta=0` |
| OOM（Blood `hex_str_in` 分配失败） | 被 `blood_bridge_call` 捕获：`OOM hex32: trapped=1 kind=7 rc=0 heap_delta=0`；恢复后同一调用返回 64 正常 |

说明：类型 trap kind `7` = 运行时 host 分配失败（`__blood_trap_host_alloc_failed` 类），
不是崩溃；说明 Blood std 在分配失败时走 trap 路径而非 UB，可被 C 侧捕获后复位 latch。

### 2.2 C ABI 契约（esp-clang Xtensa 实测）

| 类型 | Blood 导出签名 | C 侧调用原型 | 结果 |
|---|---|---|---|
| i64 参数/返回 | `i64 f(i64, i64)` | `int64_t f(int64_t, int64_t)` | 35 组向量全中（含负数、大数、`^`/`<<`） |
| u64 除模 | `i64 f(i64, i64)` | `uint64_t f(uint64_t, uint64_t)` | 5 组（含 `UINT64_MAX/3`、大数）全中 |
| f32 / f64 | `float f(float,float)` / `double f(double,double)` | 同 | 二进制精确值逐一相等；`1.1*2.3+0.25` 误差 `<1e-12` |
| `@repr(C)` struct **指针参数** | `ptr f(ptr)` | `uint32_t f(const S*)` / `void f(uint32_t, S*)` | 全中（`pair_sum`、`pair_fill`、`wide_mix`） |
| 大 struct **按值传参 + 返回** | `i64 f(ptr byval(%S) align 8)` / `void f(sret ptr, i64)` | C `S f(S)` / `S f(uint64_t)`（C 侧同为 byval + sret） | 全中（`AbiBig{5×u64}`，40 B） |
| `@repr(C,u8)` enum | `zeroext i8 f(i8)` | `uint8_t f(uint8_t)` | Red→Green→Blue→Red 全中 |
| slice `[u8]` | `ptr, i32` 两参 | `(const uint8_t *, uint32_t)` | len 0/1/2/63/64/65/255/256/300 全中；`(NULL,0)` 返回 0 |
| hex 大输入 | `blood_hex_encode` | 同 | len 0/1/63/64/65/128/256/512/1024 与 `lp_to_hex` 逐字节一致 |
| Vec 分配边界 | `blood_abi_vec_sum` | 同 | n 0/1/17/255/256/257/512 全中 |

**ABI 重要发现（写进集成约束）**：Blood 对 `move p: S` 的按值结构体参数在 Xtensa 下降级为
`byval(%S)`（栈上拷贝），返回结构体降级为 `sret`（隐藏首参指针）。esp-clang 的 C 前端对
**小结构体**（8 B `AbiPair`、24 B `AbiWide`）用的是 `[N x iN]` 寄存器强制传递 ⇒ **与 Blood
导出不兼容**（直接按 C 结构体按值调用会读错参数）；对大结构体（40 B `AbiBig`）C 侧同样用
`byval` + `sret` ⇒ 一致。因此 Blood 接口约定：

- 小结构体：用 **指针**（`p: S` → `const S *`，`mut p: S` → `S *`），或返回标量；
- 需要真按值的大结构体（≥ 与 clang 的分类阈值，本平台实测 40 B 起）才与 C ABI 一致；
- 修改 Blood 版本后须重新核对包装签名（`shards/*.ll` 里的 `define ccc`）。

## 3. M5：单一 Blood Executor

实现：`components/blood_bridge/blood_executor.c`

- 一个 FreeRTOS 任务 `blood_exec`（栈 12288 B，优先级 6，pin core 1）+ 请求队列（8）+ 静态槽位池（8）。
- `blood_executor_run(fn, arg, &trap_info)`：业务任务取空闲槽位 → 入队（满则阻塞 = 背压）→ 等完成信号量；
  Executor 任务用 `blood_bridge_call()` 包裹执行（setjmp 捕获 trap → 清 `__blood_wasm_latch` →
  标记 job 失败，继续下一个请求）。业务任务不再各自持锁。
- 拒绝在 Executor 任务内同步自提交（返回 `trapped=-1`）；ISR 禁止调用。

### 板上实测

```
EXEC trap job: trapped=1 kind=9 stats_traps=1
EXEC concurrency: done=1/1/1 pass=1200 fail=0 traps=0 jobs_done_delta=1200 heap_delta=0 stack_hwm=8508
BLOOD_M5_RESULT: PASS (pass=12 fail=0 exec_ok=1)
```

- 3 个业务任务（pin core0/1、优先级 3/4/5、栈 6144/8192）各提交 200 轮 × 2 次调用（CRC + hex），
  混合长度 0..64 随机载荷，与 C 参照 `lp_crc16`/`lp_to_hex` 逐项比对：**1200/1200 通过，0 trap、0 fail**。
- Executor 统计 `jobs_done` 增量 1200 一致；任务创建/销毁后堆净变化 **0**。
- Executor 栈高水位 **8508 B / 12288 B**（最大占用约 3780 B，余量约 3.7 KB，断言下限 1024 B）。
- 注入 `assert(0)` 的 job：`trapped=1 kind=9`，`stats.traps` +1、`jobs_failed` +1，后续 job 正常。

## 4. 编译/测试命令

```bash
python tools/blood/build_esp32s3.py --blood <blood> --package tests/blood/probe \
  --entry m1_probe.main --work .workbuddy/blood/m4_build \
  --out tests/blood/esp32s3_app/blood/libblood.a
cd tests/blood/esp32s3_app && idf.py set-target esp32s3 build
```

`tests/blood/esp32s3_app/CMakeLists.txt` 通过 `EXTRA_COMPONENT_DIRS` 引入 `components/blood_bridge`
（仅单组件目录，避免把主线其它组件拉进测试工程）。

## 5. 仍未验证 / 边界

- `Map`、`std.sys`、`@c_fn signal_safe`、ISR/DMA 上下文、真多任务并发（每任务 TLS）。
- 通用 panic unwind 仍不存在：`longjmp` 跳过中间 Blood 栈帧，深层持资源路径的清理责任在 C 侧；
  目前只验证了 `assert`/越界/OOM 三类 trap 捕获后 latch 复位与后续调用正常。
- 同优化等级（均 `-O2`）的 C vs Blood 性能对比未做（M7 时一并做）。
- 主线固件仍未接入 Blood；本轮未改主线源码（`d3d6644` / ELF `b1d8bcfda...` 不变）。

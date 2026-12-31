# Blood → ESP32-S3 移植验证总览（一页版，2026-12-31）

> 结论：**Blood 0.0.28 的代码可以在 ESP32-S3（ESP-IDF v6.1）上编译、链接并实板运行**——
> 纯函数（M0）、`std` 堆分配 + FreeRTOS（M1）、受限并发（全局锁）、`std.tasks`、FFI 回调、
> trap 可恢复（panic unwind）全部实板差分通过。路径是「Blood 出 wasm32 LLVM IR → 离线改写 →
> esp-clang 编 Xtensa 对象 → IDF 链接」；**Blood 官方无 Xtensa 目标**，全程未改 Blood 编译器、
> 未改 IDF、未改主线固件源码（`d3d6644` / ELF `b1d8bcfda...` 保持原样，16 MB 整片备份已恢复）。

## 1. 验证矩阵（全部实板，串口实测）

| 阶段 | 内容 | 结果 | 测试固件 ELF SHA |
|---|---|---|---|
| M0 | `lora_proto` 纯函数（`blood_probe_add` / `blood_lp_crc16`，与 C 参照逐位差分） | **5757 / 5757 PASS**，`BLOOD_M0_RESULT: PASS` | `698e2e25c0...` |
| M1 | `std.enc.hex_str_in`（str 堆分配）、`Vec<u8>` 堆分配/释放；FreeRTOS tick/delay/信号量/任务 | **1822 / 1822 PASS**，200 轮堆 delta=0，`BLOOD_M1_RESULT: PASS` | `3adcff246a...` |
| M1 并发 | TLS 已降级为全局：无锁双核并发 **启动即 `IllegalInstruction` panic**（`__blood_wasm_latch` 重入闸）；加全局互斥量串行化每次导出调用 | **16000 / 16000 PASS**，fail=0，heap_delta=0 | 同上 |
| M2 | `std.tasks`（`par_map`/`scope`+`fork`/`all`）；FFI 回调（`@indirect` C 函数指针、C 回调内再进 Blood、C 取导出符号地址）；panic unwind（`assert` trap kind=9、越界 trap kind=4，经 `setjmp/longjmp` 回 C 后继续调用） | **1838 / 1838 PASS**，`BLOOD_M2_RESULT: PASS` | `e51f42521a...` |

## 2. 工具链链路

```
Blood 0.0.28  blood build m1_probe.main --emit ir --target wasm32-unknown-unknown
              (BLOOD_CPU="-mno-simd128" 关掉 std 的 wasm SIMD 内建)
   ↓ 28→36 shard LLVM IR（32 位指针、wasm-export-name）
ir2xtensa.py  rewrite()：triple/datalayout→xtensa-esp32s3、去 wasm 属性、TLS→全局、
              malloc 族改绑 8 字节对齐垫片、align 64/128→16、private→internal
   ↓ esp-clang 21.1.3 --target=xtensa-esp32s3-elf -O2 -mtext-section-literals -c
35 个 shard .o + rt_surgery.py 手术后的 rt.o
   ↓ xtensa-esp32s3-elf-ar
libblood.a（约 1.42 MB） → ESP-IDF v6.1 最小测试工程 esp32s3_m1_test（main.c 提供 C 垫片）
```

脚本与工程均在 `.workbuddy/blood/m0/`（不入库）；M0/M1 各自的详细记录见
`docs/blood-m0-esp32s3.md`、`docs/blood-m1-esp32s3.md`、`docs/blood-m1-concurrency-esp32s3.md`。

## 3. 移植中发现并绕过的 9 个实际问题

| # | 现象（实测） | 处理 | 证据 |
|---|---|---|---|
| 1 | Blood 无 Xtensa 目标，`--target xtensa-esp32s3-elf` 被拒 | 用 wasm32-unknown-unknown 出 IR，改 triple/datalayout 为 esp-clang 实测值（32 位指针） | M0 5757 项 |
| 2 | std shard 含 wasm SIMD 内建，Xtensa 后端编译崩溃 | `BLOOD_CPU="-mno-simd128"` 重出 IR，35 shard 全编过 | 构建 |
| 3 | TLS 重定位 `sym@TPOFF` 不被 IDF bfd ld 解析（lld 无 xtensa） | TLS 全局降级为普通全局（单执行上下文）；并发必须全局锁串行化 | 无锁并发 panic；加锁 16000/16000 |
| 4 | Xtensa 后端把 `define private` 改名 `.L…`，调用点仍按原名 → 未定义 | `define private`→`define internal` | 链接 |
| 5 | `l32r` 字面量越界 | esp-clang 加 `-mtext-section-literals` | 链接 |
| 6 | `rt.ll` 的 libc/pthread 桩与 IDF 冲突；分配器用 wasm `memory.grow` | `rt_surgery.py`：删非 `__blood*`/`blood_*` 定义、补 libc declare、`grow_to` 桩化、`blood_alloc/free` 改调 `heap_caps_aligned_alloc/free` | M1 1822 项 |
| 7 | **IDF `malloc` 仅 4 字节对齐**（`UNALIGNED_MEM_ALIGNMENT_BYTES=4`），Blood std `buf_free_sized` 要求 `ptr & 7 == 0`，不满足 trap 19 → `ill.n` | IR 改写把 Blood 的 `malloc/calloc/realloc/free` 改绑 C 垫片 `m1_blood_*8`（`heap_caps_aligned_alloc(8,…)` / `heap_caps_free`） | 诊断 `40/96` 活块非 8 对齐；修复后通过 |
| 8 | **esp-clang 栈重对齐 bug**：`alloca …, align 64` 触发 prologue `sp += pad`，但溢出到栈的参数仍按 `sp+frame` 取 → 第 5 个参数读到 0 → `LoadProhibited`（`pool_fork_prepare_with`） | IR 改写把所有 `align 64/128` 降到 `align 16`（ABI 栈对齐，阻止重对齐） | 消除 42 处重对齐序列后 M2 通过 |
| 9 | wasm 下 trap 记录函数直接 `llvm.trap()`（`ill.n`→panic 重启），无 native 的 longjmp unwind | `rt_surgery.py` 删两个 `__blood_wasm_record_trap*` 定义，main.c 以 C 垫片实现：写 `__blood_last_trap`、`latch=2`，C 侧已 `setjmp` 武装则 `longjmp` 回 C，否则 `__builtin_trap()` | trap kind 9/4 被捕获，后续调用正常 |

## 4. M2 板上实测摘录（`.workbuddy/blood/m0/m2_board3.log`）

```
=== BLOOD M1 TEST on ESP32-S3 (std + FreeRTOS) ===
app_elf_sha256=e51f42521ad41caa87c0cb867dd8c520be7ace903dcda60f30b55d2154110c35
HEAP 8bit free before=389324 after=389324 delta=0
CONC_LOCKED: done c0=1 c1=1 pass=16000 fail=0/0 heap_delta=0
CONC_LOCKED_RESULT: PASS
TASKS par_map sum=37 scope(21)=43 all(10)=33
CALLBACKS: indirect(20)=41 reenter_crc=4504 fp(7)=22
TRAP assert(0): trapped=1 kind=9 (expect 1/9)
TRAP bounds(3): trapped=1 kind=4 (expect 1/4)
TRAP after_alloc: kind=9 heap_before=389236 heap_after=389236 leak=0
checks: pass=1838 fail=0
BLOOD_M2_RESULT: PASS (pass=1838 fail=0 conc_locked=PASS)
```

- **std.tasks**：wasm32 目标下 `PoolTasks` 为内联实现（`width()==1`，shard 中无 `pthread_create`
  等 OS 线程符号）；`par_map` 结果有序、`scope+fork+join_ok`、`all` 均与 C 期望一致。
- **回调**：Blood `@indirect fn` 调 C 函数指针（含 `m1_blood` 侧再次进入 `blood_crc_vec` 的
  嵌套路径，`__blood_wasm_host_enter/leave` 语义正确）；C 取 `&blood_cb_target` 作为函数指针调用正常。
- **panic unwind**：`assert(0)` → trap kind 9；数组越界 → trap kind 4；`longjmp` 回 C 后
  `__blood_wasm_latch` 复位为 0，后续 `blood_crc_vec` 仍返回 `0x29B1`。`after_alloc` 探针
  确认 Blood 在 assert 失败分支**先插入 Str 的 drop 再调用 trap**，因此无堆泄漏（leak=0）。
- 测后已用 16 MB 整片备份恢复正式固件并复核：`ELF file SHA256: b1d8bcfda...`、引导完成。

## 5. 集成约束与未验证项（如实列出）

1. **单 Blood 执行上下文**：`TLS→全局` + 运行时原生 `__blood_wasm_latch` 重入闸。所有 Blood
   导出调用必须由 C 包装层用**同一把全局互斥量**串行化；无锁多任务并发会 `ill.n` panic；
   ISR 中不得调用 Blood；Blood 经 FFI 回调再进导出需经 host_enter/leave 嵌套语义（已实测单层 OK）。
2. **panic unwind 需要 C 侧配合**：只有调用方先 `setjmp` 武装、trap 垫片才会 `longjmp` 回 C；
   未武装时仍退回 `__builtin_trap()`（panic 重启）。恢复后需把 `__blood_wasm_latch` 清 0。
3. **std.tasks 无真并行**：仅在 wasm32 目标下走内联 `PoolTasks`（width=1），未验证真 OS 线程/
   多核调度；`std.sys`、`Map`、`@c_fn signal_safe` 信号处理、中断/DMA 上下文未验证。
4. **堆对齐**：Blood 堆分配必须经 `m1_blood_*8` 垫片（≥8 字节）；这是 IDF `malloc`(4 字节) 与
   Blood std 假设之间的硬约束，新增模块沿用同一套垫片即可。
5. **Blood 0.0.28 为 pre-alpha**；桥接脚本未入库（在 `.workbuddy/blood/m0/`），长期使用需整理
   成可复现工具链并锁定版本；测试固件均为独立最小工程，不改主线固件。

## 6. 相关记录

- `docs/blood-m0-esp32s3.md`（M0：lora_proto 纯函数 + 工具链起点）
- `docs/blood-m1-esp32s3.md`（M1：std + FreeRTOS + 移植缺陷表）
- `docs/blood-m1-concurrency-esp32s3.md`（并发验证 + 8 字节对齐发现）
- 本轮实现与遗留：`.workbuddy/blood/m0/`（`ir2xtensa.py`、`rt_surgery.py`、`build_shards.py`、
  `m1_probe/`、`esp32s3_m1_test/`）；串口日志 `m0_board.log`、`m1_board.log`、`m1_conc_final.log`、
  `m2_board.log`、`m2_board2.log`、`m2_board3.log`。

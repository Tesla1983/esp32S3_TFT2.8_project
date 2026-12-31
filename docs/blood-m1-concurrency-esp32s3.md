# Blood M1 并发验证（TLS 已降级为全局）：ESP32-S3 实板（2026-12-31）

> 结论：**TLS 降级为全局后，Blood 模块是「单执行上下文」资源**。
> - 双任务**不加锁**并发调用导出函数：启动即 `IllegalInstruction` panic（运行时自带的
>   `__blood_wasm_latch` 重入闸 `llvm.trap` → Xtensa `ill.n`）。
> - 双任务**加全局互斥量**并发（每次导出调用串行化）：双核 4000 轮 × (hex+crc) = **16000 项差分全过、
>   fail=0、堆 delta=0**。
> - 过程中修复了一个真实移植缺陷：**ESP-IDF `malloc` 只有 4 字节对齐**，而 Blood std 假设 ≥8 字节
>   （`buf_free_sized` 的 `ptr & 7` 检查 → trap 19）。修复后稳定通过。

## 1. 运行时事实（为什么必须串行化）

`rt.ll` 中原本是 `thread_local`、被 `ir2xtensa.py` 降级为普通全局的变量（约 20 个）：

| 全局 | 作用 | 多任务并发时的风险 |
|---|---|---|
| `__blood_rt_tls[512]` | 导出入口保存/恢复的 per-context 状态（如 +288 的 cancel 位） | 互相覆盖保存区 |
| `__blood_dead_head/len/cap/inline/draining` | 延迟 drop 栈（导出退出前 `__blood_schedule_drop` drain） | 两个任务的 drop 记录混在同一栈，重复 drain/漏 drain/释放别人的内存 |
| `__blood_clone_head/len/cap/inline/cloning` | clone 延迟队列 | 同上 |
| `__blood_arena_base/wm/drops` | 导出期临时 arena 指针/水位/drop 链 | 释放/恢复错位 |
| `__blood_heap_allocs/bytes/deadline` | 堆分配统计与预算 | 统计错乱 |
| `__blood_wasm_errno`、`__blood_buffer_copies`、`__blood_copy_deadline`、`__blood_active_scope`、`__blood_trap_code`、`__blood_steps_left`、`__blood_tls_tid` | 错误码/拷贝预算/作用域/步数 | 语义污染 |

**更早的闸**：`__blood_wasm_latch` 原本就是普通全局（不是 TLS）。导出函数入口
`blood_xxx → __blood_export_enter → __blood_wasm_enter` 读 latch 低 2 位，非 0 即写 2 并
`llvm.trap()`（Xtensa 展开为 `ill.n`）；退出 `__blood_wasm_leave` 清 bit0。即 **同一时刻只允许
一个导出调用在执行**，否则直接 trap。

⇒ 降级后想让多任务安全调用 Blood，唯一可行约束是：**调用方用一把全局锁把所有导出调用串行化**。

## 2. 测试设计（`esp32s3_m1_test/main/main.c` 的 `test_concurrent()`）

- 两个 FreeRTOS 任务分别 pin 在 core 0 / core 1，优先级 5，栈 8192，`go` 旗标同时起跑。
- 每轮：各自 LCG(seed 不同) 生成 0..64 字节数据 → `blood_hex_encode` 对 C `lp_to_hex` 差分、
  `blood_crc_vec` 对 C `lp_crc16` 差分；per-task 计数 pass/fail。
- 堆平衡：基线在创建任务（与互斥量）**之前**取；测点在任务自删、idle 回收 TCB/栈之后、
  **删除互斥量之前**取；要求 `|delta| <= 64`。
- 阶段 A（`locked=1`）：每次导出调用用 `xSemaphoreCreateMutex()` 的
  `xSemaphoreTake(portMAX_DELAY)/Give` 包裹；4000 iters/task（=16000 项差分）。
- 阶段 B（`locked=0`）：直接并发调用，20000 iters/task。
- 防重启循环：`RTC_NOINIT_ATTR` 记 `magic/state`，进阶段 B 前置 1；若 panic 重启，下轮启动
  打印「上一次启动在无锁并发阶段中断/复位（reset_reason=4/PANIC）⇒ 本轮跳过阶段 B」。
- 附：malloc 对齐诊断（96 个不同尺寸活块并发存活，统计 `ptr & 7`）。

## 3. 顺带发现并修复的移植缺陷：堆对齐

- **IDF 事实**：`components/heap/heap_caps_base.c:35`
  `#define UNALIGNED_MEM_ALIGNMENT_BYTES 4`；`malloc()` → `heap_caps_malloc_default()` →
  `heap_caps_malloc_base()` → `heap_caps_aligned_alloc_base(4, ...)`。**只保证 4 字节对齐**。
- **Blood std 事实**：`rt_host_alloc_aligned(size, align<=16)` 直接 `malloc(size)`；
  之后 `buf_free_sized` 对指针做 `(ptr & 7) != 0 → __blood_rt_trap(i8 19)`（kind 19 在
  `__blood_rt_trap` 分发到 `__blood_trap_double_free`，实际触发条件是 8 字节对齐校验）⇒
  `ill.n` panic。板上实测诊断：**`IDF malloc align diag: 40/96 not 8-byte aligned`**。
- 无修复时崩溃 backtrace（实测）：
  `__blood_wasm_record_trap ← __blood_trap_double_free ← __blood_rt_trap ← buf_free_sized ←
  crc_vec ← blood_crc_vec ← conc_crc ← conc_task`，PC 在 `callx8 __blood_rt_trap`（a10=19）。
- **修复**（`.workbuddy/blood/m0/` 下脚本 + 测试工程 C 垫片）：
  1. `ir2xtensa.py rewrite()`：非 `define` 行把 `@malloc(`/`@calloc(`/`@realloc(`/`@free(`
     改绑为 `@m1_blood_malloc8(`/`calloc8`/`realloc8`/`free8`（rt.ll 里同名 wasm 分配器
     `define` 不改名，仍由 `rt_surgery.py` 删除）。
  2. `rt_surgery.py`：补 4 个 `decl`。
  3. `main.c` 垫片：`m1_blood_malloc8` = `heap_caps_aligned_alloc(8, size?:1, MALLOC_CAP_8BIT)`；
     `free8` = `heap_caps_free`；`calloc8` 乘溢出检查+清零；`realloc8` 用
     `heap_caps_get_allocated_size` 取旧块大小后 memcpy 再释放。
  修复后阶段 A 稳定通过、`heap_delta=0`。

## 4. 最终板上实测（`m1_conc_final.log`，测试固件 ELF SHA `4d19a426d...`）

```
=== BLOOD M1 TEST on ESP32-S3 (std + FreeRTOS) ===
reset_reason=11/OTHER
IDF malloc align diag: 40/96 not 8-byte aligned (96 live mixed blocks)
HEAP 8bit free before=390940 after=390940 delta=0
RTOS tick: 252 -> 255 (delta=3)
RTOS delay(5): tick delta=5
RTOS task: done=1 ret=10 ticks: 270 280 290 300 310 320 330 340 350 360
CONC_LOCKED: done c0=1 c1=1 pass=16000 fail=0/0 heap_delta=0
CONC_LOCKED_RESULT: PASS
CONC_UNLOCKED_START (两任务双核无锁并发调用 Blood)
Guru Meditation Error: Core  0 panic'ed (IllegalInstruction). Exception was unhandled.
PC      : 0x42054719 ...
Backtrace: 0x42054716 ... 0x4200e75c ... 0x420090fb ... 0x4200962a ... 0x4205609e ...
ELF file SHA256: 4d19a426d
Rebooting...
... (第二次启动)
=== BLOOD M1 TEST on ESP32-S3 (std + FreeRTOS) ===
reset_reason=4/PANIC
...
CONC: 上一次启动在无锁并发阶段中断/复位（reset_reason=4/PANIC）⇒ 本轮跳过阶段 B
```

符号化 backtrace（`xtensa-esp32s3-elf-addr2line`）：
`__blood_export_enter ← blood_hex_encode ← conc_hex(main.c:300，无锁分支) ←
conc_task(main.c:329) ← vPortTaskWrapper`，与 `__blood_wasm_latch` 重入闸 trap 完全吻合。

- 第二次启动 `reset_reason=4/PANIC` 证明 RTC_NOINIT 标记有效、未陷入重启循环。
- 验证后已用 16 MB 整片备份恢复原固件：`ELF file SHA256: b1d8bcfda...`、引导完成正常。

## 5. 集成约束（写进任何 Blood 使用处）

1. **所有 Blood 导出函数调用必须经同一把全局互斥量串行化**（在 C 包装层取/放锁）；不能两个任务
   同时进入 Blood 代码。**单层 FFI 回调重入已在 M2 复核**：Blood 经 `@indirect` 调 C 函数指针，
   C 回调内再调 Blood 导出走 `__blood_wasm_host_enter/leave` 嵌套语义，实测通过（`CALLBACKS:
   reenter_crc=4504`）。注意区分：**两个任务各自同时进入 Blood 导出**仍触发 latch trap，
   必须互斥量串行；多层嵌套回调 / 回调重入路径上发生 trap / 多任务同时回调未验证
   （见 `docs/blood-port-verification.md`）。
2. 不能在 ISR 中调用 Blood（latch + 互斥量都不允许）。
3. 降级的 TLS 全局 = 单 Blood 执行上下文；若要真·多任务并发，需要恢复每任务 TLS（或把全局改成
   按任务切换的上下文），当前未实现。
4. 所有 Blood std 堆分配经 `m1_blood_*8` 垫片，保证 8 字节对齐；释放统一 `heap_caps_free`。

## 6. 遗留（未验证）

- M2 已复核：`std.tasks`（wasm32 内联 `PoolTasks`，`width()==1`）、单层 FFI 回调重入、
  **受控 trap 捕获/返回**（C 侧 `setjmp/longjmp`；非通用 panic unwind）。仍未验证：`Map`、
  `std.sys`、`@c_fn signal_safe`、多层回调嵌套/重入路径上的 trap 清理、trap 恢复后的锁/资源责任。
- 中断/DMA 场景（ISR 禁止进入 Blood）。
- 真并发（每任务独立 TLS 上下文）未实现，仅验证了「全局锁串行化」这一可用形态。

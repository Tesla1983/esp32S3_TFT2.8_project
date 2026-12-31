# Blood M1 on ESP32-S3：`std` + FreeRTOS（2026-12-31）

> 结论：**M1 在 ESP32-S3 实板通过**。Blood 0.0.28 模块同时使用 `std`（`std.enc` 的 `str`
> 堆分配、`Vec<u8>` 堆分配/释放，全部落到 ESP-IDF 堆）与 FreeRTOS（`vTaskDelay` /
> `xTaskGetTickCount` / 二值信号量 take/give，运行在 C 创建的 FreeRTOS 任务中），
> 与 C 参照同板差分 **1822 项全通过、0 失败**，堆余量 200 轮后 delta=0。

## 1. 验证模块

Blood 包 `.workbuddy/blood/m0/m1_probe`（`lib.blood`）：

| 导出符号 | 用途 | 依赖 |
|---|---|---|
| `blood_hex_encode(data, out)` | `std.enc.hex_str_in`（大写）产生 `str`（堆分配），复制到调用方缓冲；缓冲不足返回 0 | `std` 分配器 / `str` drop 胶水 |
| `blood_crc_vec(data)` | `Vec<u8>.with_capacity` + push + CRC-16/CCITT-FALSE | `std.rt` buf 增长 / 释放 |
| `blood_rtos_tick()` / `blood_rtos_delay(ticks)` | `extern service Rtos` 调用 C 垫片 `m1_rtos_tick/delay` → `xTaskGetTickCount` / `vTaskDelay` | FreeRTOS |
| `blood_rtos_task(loops, sem, ticks_out)` | 在 C `xTaskCreatePinnedToCore` 创建的 FreeRTOS 任务中：`sem_take`(portMAX_DELAY) → `delay(10 ticks)` → 记录 tick → `sem_give`，共 `loops` 轮 | FreeRTOS 信号量/任务切换 |

C 侧（`.workbuddy/blood/m0/esp32s3_m1_test/main/main.c`）提供：
- `m1_blood_alloc/free`：Blood `std` 的分配钩子 → `heap_caps_aligned_alloc(align, size, MALLOC_CAP_8BIT)` / `heap_caps_free`；
- `m1_rtos_delay/tick/sem_take/sem_give`：FreeRTOS API C 垫片（对象文件先于静态库链接，避免链接顺序问题）；
- 差分断言：`blood_hex_encode` vs C `lp_to_hex`（1200 组随机+固定长度 0..64、输出过小返回 0、标准向量）；
  `blood_crc_vec` vs C `lp_crc16`（600 组随机 + `"123456789"`→`0x29B1` + 空→`0xFFFF`）；
  200 轮 hex+crc 前后 `heap_caps_get_free_size` 平衡；RTOS tick/delay/任务 10 轮信号量+tick 间隔（9..20 tick）。

## 2. 工具链链路与实测绕行（关键工程发现）

链路：`blood build --emit ir --target wasm32-unknown-unknown` → IR 文本改写 → `esp-clang 21.1.3`
（`--target=xtensa-esp32s3-elf -O2 -mtext-section-literals`）→ `xtensa-esp32s3-elf-ar` 打静态库
→ ESP-IDF v6.1 CMake 链接。所有改写脚本在 `.workbuddy/blood/m0/`（`ir2xtensa.py`、
`rt_surgery.py`、`build_shards.py`），不改 Blood 编译器、不改主线固件源码、不改 IDF。

| # | 现象（实测） | 绕过（脚本内） | 语义前提/限制 |
|---|---|---|---|
| 1 | `--target xtensa-esp32s3-elf` 被 Blood 拒绝（无此 target）；`--emit ir` 需唯一入口 `pkg.main` 且带 `-o dir` 输出分片目录 | 用 `--target wasm32-unknown-unknown`（32 位指针/小端/32 位 GEP 索引），改写 triple=`xtensa-esp32s3-unknown-elf`、datalayout=`e-m:e-p:32:32-v1:8:8-i64:64-i128:128-n32`，删 wasm `target-features` | 依赖 32 位 wasm 与 Xtensa 指针宽度一致（实测 M0 纯函数即成立） |
| 2 | 默认 IR 的 std shard 含 wasm SIMD 内建（`llvm.wasm.bitmask/anytrue/swizzle`），Xtensa 后端崩溃 `Do not know how to split the result of this operator!` | 构建时设 `BLOOD_CPU="-mno-simd128"` 重出 IR ⇒ 27 个非 rt shard 全部编译成功 | 莫用 wasm SIMD 优化 |
| 3 | TLS 不可用：esp-clang Xtensa 把 TLS 引用写成字面符号 `sym@TPOFF`，IDF 的 bfd ld 无法解析（`undefined reference to 'x@TPOFF'`；`esp-clang` 自带 lld 又不支持 xtensa triple） | **TLS→普通全局**：`thread_local global`→`global`，逐函数（SSA 名是函数作用域！）把 `llvm.threadlocal.address.p0(ptr @X)` 的 `%var` 替换为 `@X` | **单 Blood 执行上下文**：无锁多任务并发会触发 `__blood_wasm_latch` 重入闸 `ill.n` panic；加全局互斥量串行化后 16000/16000 差分通过（见 `docs/blood-m1-concurrency-esp32s3.md`） |
| 4 | Xtensa 后端把 `define private` 函数改名 `.L<name>`，调用点经 literal 池仍按 `<name>` 引用 ⇒ `undefined reference to __blood_wasm_record_trap*` | `define private`→`define internal`（保持原名；改 `hidden` 会触发 esp-clang 崩溃） | 仅链接期改名规避 |
| 5 | `l32r` 字面量越界（`dangerous relocation: l32r: literal target out of range`） | esp-clang 加 `-mtext-section-literals`（对齐 GCC） | — |
| 6 | `rt.ll`（wasm 运行时）定义 libc/pthread/OS 桩（`malloc/free/memcpy/strlen/strcmp`、`clock_gettime/write/pthread_*/mmap/snprintf/printf/...`）与 IDF newlib/pthread 多定义；分配器用 `llvm.wasm.memory.grow/size` | `rt_surgery.py`：删所有非 `__blood*`/`blood_*`（仅保留 128 位 `__multi3` 等 libgcc 没有的辅助）的 `define`，补 libc `declare`（由 IDF newlib 提供）；`__blood_wasm_grow_to` 改为 `ret false`；`blood_alloc/free` 改为调用 C 垫片 `m1_blood_alloc/free` | `std` 的堆分配全部走 ESP-IDF 堆；`posix_memalign` 由 IDF 提供 |
| 7 | `xSemaphoreTake/Give` 未解析（静态库 `libblood.a` 排在 `libfreertos.a` 之后） | Blood `extern service Rtos` 符号改绑到 `main.c` 的 C 垫片 `m1_rtos_*`（对象文件总在链接前部），垫片再调 FreeRTOS API | Blood→C→FreeRTOS 两层薄封装；也证明 Blood 的 `extern service` 可调任务/信号量/延时 |
| 8 | ESP-IDF `malloc` 只有 **4 字节对齐**（`heap_caps_base.c: UNALIGNED_MEM_ALIGNMENT_BYTES=4`），而 Blood std 假设堆指针 ≥8 字节对齐（`buf_free_sized` 的 `ptr & 7` 检查 → trap 19 → `ill.n`） | `ir2xtensa.rewrite` 把 Blood 的 `@malloc/calloc/realloc/free` 改绑 C 垫片 `m1_blood_*8`（`heap_caps_aligned_alloc(8,...)`/`heap_caps_free`）；`rt_surgery.py` 补 declare | 实测诊断 `40/96` 活块非 8 对齐；修复后加锁并发 16000/16000 稳定通过，见 `docs/blood-m1-concurrency-esp32s3.md` |

> 说明：`blood_alloc/free` 的 `m1_blood_alloc` 用 `heap_caps_aligned_alloc(align, size, MALLOC_CAP_8BIT)`
> （align<8 提升到 8），`m1_blood_free` 用 `heap_caps_free`。`__blood_alloc_arena`/`__blood_export_enter/leave`
> 等运行时函数保留自 rt.ll（依赖 TLS 已降级为全局，单上下文）。

## 3. 产物

| 项 | 值 |
|---|---|
| Blood IR | `.workbuddy/blood/m0/m1_probe/ir_nosimd/`（28 shard，`-mno-simd128`） |
| Xtensa 对象 | `m1_probe/xt/shards2/*.o`（27 个）+ `rt_nosimd.o` |
| 静态库 | `m1_probe/xt/libblood.a`（775,420 B；`.text` 合计 651,618 B，链接器 `--gc-sections` 后实际保留少得多） |
| 测试固件 | `esp32s3_m1_test/build/blood_m1_test.bin`（461,872 B，IDF 最小系统 + 差分测试） |
| 测试固件 ELF SHA | `3adcff246ac6afffdc1888d37538648337aa742b07578ffd77113f2547a4db43` |
| 测试工程配置 | `CONFIG_ESP_MAIN_TASK_STACK_SIZE=8192`；Blood 任务栈 8192（含 FreeRTOS TLS 保留区与 std 调栈） |

## 4. 板上实测输出（串口，截取）

```
=== BLOOD M1 TEST on ESP32-S3 (std + FreeRTOS) ===
project=blood_m1_test version=fw-20261231-1-g2b43c8e idf=v6.1
app_elf_sha256=3adcff246ac6afffdc1888d37538648337aa742b07578ffd77113f2547a4db43
HEAP 8bit free before=390764 after=390764 delta=0
RTOS tick: 250 -> 253 (delta=3)
RTOS delay(5): tick delta=5
RTOS task: done=1 ret=10 ticks: 268 278 288 298 308 318 328 338 348 358
checks: pass=1822 fail=0
BLOOD_M1_RESULT: PASS (pass=1822 fail=0)
```

- `RTOS task ticks` 间隔恰为 10 tick（100 Hz 下 vTaskDelay(10)=100 ms），10 轮由二值信号量
  take/give 保护，`done=1 ret=10`；C 侧随后 `xSemaphoreTake(sem,0)` 成功证明信号量归还。
- `HEAP 8bit free before=390764 after=390764 delta=0`：`std.enc.hex_str_in` 的 `str` 与
  `Vec<u8>` 在 200 轮后全部释放回 ESP-IDF 堆，无泄漏。
- 验证后已用 `.workbuddy/backups/blood_m0_20261231/restore_full_flash.sh COM3` 写回 16 MB
  整片备份并硬复位复核：`ELF file SHA256: b1d8bcfda...`、引导完成正常。

## 5. 遗留与下一步（M2 候选）

- **多任务并发**：已实板验证（`docs/blood-m1-concurrency-esp32s3.md`）：无锁并发会触发运行时
  `__blood_wasm_latch` 重入闸 `ill.n` panic；**加全局互斥量串行化每次导出调用**后可稳定通过
  （双核 2 任务 4000 轮 = 16000 项差分，堆 delta=0）。TLS→全局降级意味着仍是单执行上下文，
  真·多任务并发（每任务独立 TLS）未实现。
- **中断/DMA/ISR**：未验证（`@c_fn signal_safe` 等）。
- **std 范围**：已验证分配器/str/Vec/`std.enc`/drop 胶水（M1）；`std.tasks`（`par_map`/`scope`/`all`，
  wasm32 内联 PoolTasks）、FFI 回调（`@indirect`、C→Blood 函数指针、回调内重入）与 panic unwind
  （trap kind 9/4 经 C `setjmp/longjmp` 恢复）已在 M2 实板验证，见 `docs/blood-port-verification.md`。
  `Map`/`std.sys` 仍未验证。
- **工具链缺口**：Bridge 脚本（IR 改写 + rt 手术）目前在本机 `.workbuddy/blood/m0/`，若要长期使用应整理成
  可复现的工具链脚本并锁定 Blood `0.0.28`。

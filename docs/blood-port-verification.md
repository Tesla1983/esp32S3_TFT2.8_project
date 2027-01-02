# Blood → ESP32-S3 移植验证总览（一页版，2026-12-31）

> ⚠️ **历史基线声明：下文 M0–M7 逐项结果属于 2026-12-31 当时的测试固件，
> 不自动继承到当前 `master`。** 当前事实与证据有效范围以本横幅为准：
>
> - 机器事实源：构建产物 `build/EVIDENCE_IDENTITY.json`（Release/CI 为 `dist/EVIDENCE_IDENTITY.json`，
>   由 `tools/evidence_identity.py` 自动生成 commit/ELF/BIN/libblood 哈希与发布开关），
>   下方哈希仅为 2027-01-02 快照，若与该文件不一致以该文件为准。
> - 当前提交：mDNS 默认 ON 提交（由 `18ebd36` 推进，精确 SHA 见 `git log -1`）
> - 实测 ELF：`e7cf8901e4df0243f8b7711ba003bf291bb70473f3495d8a13bec5771ef53116`
> - 实测 BIN：`28c05b0d05669f95c9d8cb89557fefbb8b1a98b2260302489f3dd2c95fd2a8e7`
> - `libblood.a`：`e7e086908732b2107da550add1e7eefd2b17fc698e2c1b2cfcd75afa7162e94a`
> - 证据有效范围：✅ Blood 工具链 + M0–M7 / Map / 影子旁路单项板测；✅ EC11 纯 C 重写与按钮/旋钮真人实测；
>   ❌ 24–72 h 整机长稳、AP 断电/NTP 恢复、弱信号（**当前固件未做**，见 `docs/stability-acceptance.md`）
> - 现状更新：`std.Map` Xtensa 缺陷已通过 3 原语 IR 标量改写修复（`321dd24`，见
>   `docs/blood-map-defect-rca.md` §7）；LoRa Blood 影子旁路已正式接入默认 ON（`8d2ac60`，
>   见 `docs/blood-shadow-bypass.md`）。下表 Map 行与 §5 第 8 条为历史记录，不作现状判据。

> 结论：**Blood 0.0.28 的代码可以在 ESP32-S3（ESP-IDF v6.1）上编译、链接并实板运行**——
> 纯函数（M0）、`std` 堆分配 + FreeRTOS（M1）、受限并发（全局锁）、`std.tasks`、FFI 回调、
> 受控 trap 捕获/返回（C 侧 `setjmp/longjmp`，**非通用 panic unwind**）全部实板差分通过。
> 路径是「Blood 出 wasm32 LLVM IR → 离线改写 → esp-clang 编 Xtensa 对象 → IDF 链接」；
> **Blood 官方无 Xtensa 目标**，全程未改 Blood 编译器、未改 IDF、未改主线固件源码
> （`d3d6644` / ELF `b1d8bcfda...` 保持原样）。桥接工具链已入库：
> **2027-01-02 注**：以上「保持原样」指本篇编写时（2026-12-31）的正式基线；此后正式固件
> 已推进至 M8-1.4 系列并**正式接入 Blood 影子旁路（默认 ON）与 `std.Map` 修复**，
> 见顶部横幅与 `docs/blood-shadow-bypass.md`、`docs/blood-map-defect-rca.md`。
> `tools/blood/`（构建）+ `components/blood_bridge/`（运行时垫片/Executor）+ `tests/blood/`
> （探针包与最小测试工程），详见第 2.1 节；M4/M5 见 `docs/blood-m4-m5-esp32s3.md`。

## 1. 验证矩阵（全部实板，串口实测）

| 阶段 | 内容 | 结果 | 测试固件 ELF SHA |
|---|---|---|---|
| M0 | `lora_proto` 纯函数（`blood_probe_add` / `blood_lp_crc16`，与 C 参照逐位差分） | **5757 / 5757 PASS**，`BLOOD_M0_RESULT: PASS` | `698e2e25c0...` |
| M1 | `std.enc.hex_str_in`（str 堆分配）、`Vec<u8>` 堆分配/释放；FreeRTOS tick/delay/信号量/任务 | **1822 / 1822 PASS**，200 轮堆 delta=0，`BLOOD_M1_RESULT: PASS` | `3adcff246a...` |
| M1 并发 | TLS 已降级为全局：无锁双核并发 **启动即 `IllegalInstruction` panic**（`__blood_wasm_latch` 重入闸）；加全局互斥量串行化每次导出调用 | **16000 / 16000 PASS**，fail=0，heap_delta=0 | 同上 |
| M2 | `std.tasks`（`par_map`/`scope`+`fork`/`all`）；FFI 回调（`@indirect` C 函数指针、C 回调内再进 Blood、C 取导出符号地址）；受控 trap 捕获/返回（`assert` trap kind=9、越界 trap kind=4，经 `setjmp/longjmp` 回 C 后继续调用） | **1838 / 1838 PASS**，`BLOOD_M2_RESULT: PASS` | `e51f42521a...` |
| M3 | 桥接工具链入库（`tools/blood/`）+ 探针包/测试工程入库（`tests/blood/`）+ `toolchain.lock.json` + CI；用仓库内统一入口重建 `libblood.a` 并实板复跑 M2 | **1838 / 1838 PASS**（同一探针 + 新工具链版本自检） | `e720dc4f88...` |
| M4 | 分配器契约（8 字节对齐/calloc 溢出/realloc 失败保旧指针/混合尺寸碎片/OOM→trap kind=7 可恢复）+ C ABI（i64/u64、f32/f64、struct 指针与 40B 大结构体 byval/sret、`@repr(C,u8)` enum、slice/hex/Vec 边界）；垫片迁入 `components/blood_bridge` | **M4 32 / 32 PASS**（`BLOOD_M4_RESULT: PASS`） | `b75495824b...` |
| M5 | 单一 Blood Executor（FreeRTOS 单任务 + 8 深请求队列 + 静态槽位，`blood_bridge_call` 捕获 trap）：3 业务任务 1200 次提交 CRC/hex 差分、trap job（kind=9）恢复、统计与栈高水位 | **M5 12 / 12 PASS**，1200/1200 `fail=0 traps=0 heap_delta=0`，栈高水位 8508/12288 B | 同上 |
| M6 | trap 恢复专项（M6.1 收口）：多层调用（深 1..6，每层 Vec+str 经 Sink 落地 C 缓冲阻止 DCE，逐层内容校验证明资源存活）、回调路径 trap、200 轮耐久、锁责任；泄漏判据为分配器计数+堆差值**硬断言** | **M6 PASS**：`deep(6) allocs=21 frees=21 leaked_blocks=0 heap_loss=0 sink_ok=1`（drop 全部入账，计数证明零泄漏）；via_cb kind=9；lock duty 200 项 `fail=0 traps_delta=26` 无死锁 | `a8f9cf7f35...` |
| M7 | `lora_proto` 全量 Blood 化（crc16/build/parse/seq_newer/to_hex/from_hex）随机帧+损坏帧+回绕差分；**同 `-O2` 公平性能对比** | **M7 PASS**（1500 帧 build/parse 逐位一致、损坏帧一致拒绝、回绕表一致）；性能：C 2/4/5 µs vs Blood 15/19/20 µs（crc/build/parse，**Blood 慢 4–7.5×**） | 同上 |
| Map（2026-12-31 历史结论） | `std.Map<u64,u64>` 插入/查找/删除/len/contains | **当时桥接缺陷、不可用**：VM 引擎全过，实板 insert 后 len 正确但 lookup/find 失效，n≥5 trap kind=5，n≥500 连 trap 桥都无法恢复；**已由 `321dd24` 修复**（3 个 `ctrl_*16` 原语标量 IR 改写 + fail-closed 门禁，板测 113/0、22/22，见 `docs/blood-map-defect-rca.md` §7） | 同上（历史）；修复后固件见顶部横幅 |
| std.sys | `SleepSys`（usleep）与 `Clock.Live`（经 WASI clock shim） | 可用：usleep 60ms→tick+7；clock 单调 Δ≈99.88ms/100ms（ns）；Process/Fs/Env 不适用裸机 | 同上 |

## 2. 工具链链路

```
Blood 0.0.28  blood build m1_probe.main --emit ir --target wasm32-unknown-unknown
              (BLOOD_CPU="-mno-simd128" 关掉 std 的 wasm SIMD 内建)
   ↓ 40 shard LLVM IR（39 编译 + 1 rt；32 位指针、wasm-export-name）
ir2xtensa.py  rewrite()：triple/datalayout→xtensa-esp32s3、去 wasm 属性、TLS→全局、
              malloc 族改绑 8 字节对齐垫片、align 64/128→16、private→internal
   ↓ esp-clang 21.1.3 --target=xtensa-esp32s3-elf -O2 -mtext-section-literals -c
39 个 shard .o + rt_surgery.py 手术后的 rt.o
   ↓ xtensa-esp32s3-elf-ar
libblood.a（1,506,008 B，sha256 4d465878f3344a27…） → ESP-IDF v6.1 测试工程 tests/blood/esp32s3_app
              （运行时垫片/Executor 在 components/blood_bridge，main.c 为差分测试）
```

M0/M1 各自的详细记录见
`docs/blood-m0-esp32s3.md`、`docs/blood-m1-esp32s3.md`、`docs/blood-m1-concurrency-esp32s3.md`。

### 2.1 M3：桥接工具链已入库（2026-12-31 收口）

| 仓库路径 | 内容 |
|---|---|
| `tools/blood/build_esp32s3.py` | 统一构建入口：`blood check` → `blood build --emit ir`（`-mno-simd128`）→ 编译 shards → rt 手术 → `ar rcs` → `build_manifest.json`（输入/输出 SHA256、工具版本） |
| `tools/blood/ir2xtensa.py` | IR 改写 + **严格门禁**（未知 intrinsic / 属性组 / wasm 残留一律报错，不静默放行） |
| `tools/blood/rt_surgery.py` | rt 手术（libc 冲突改 declare、`blood_alloc/free`、trap 记录垫片、`grow_to` 桩化） |
| `tools/blood/build_shards.py` | 批量编译非 rt 分片 |
| `tools/blood/toolchain.lock.json` | Blood 0.0.28 各平台包 SHA256、esp-clang `esp-21.1.3_20260408`、IDF v6.1、Xtensa 工具链 |
| `tests/blood/probe/` | Blood 探针包（`m1_probe`，M0/M1/M2/M4 导出） |
| `components/blood_bridge/` | 运行时桥接（M4/M5）：`blood_alloc.c`（8 字节对齐垫片 + realloc 契约 + OOM 失败注入钩子）、`blood_trap.c`（setjmp/longjmp 捕获/恢复）、`blood_rtos.c`（FreeRTOS 服务垫片）、`blood_executor.c`（单一 Blood Executor） |
| `tests/blood/esp32s3_app/` | 独立 ESP-IDF 最小测试工程（`main.c` 为差分测试；通过 `EXTRA_COMPONENT_DIRS` 只引入 `components/blood_bridge`） |
| `.github/workflows/blood.yml` | CI：下载并校验 Blood 0.0.28 Linux 包 → `build_esp32s3.py` → `idf.py build` 测试固件（只构建，不烧录） |

统一构建命令（Blood 二进制不入库，按 `toolchain.lock.json` 校验后本地安装）：

```bash
python tools/blood/build_esp32s3.py \
  --blood <blood 可执行文件> --package tests/blood/probe --entry m1_probe.main \
  --work .workbuddy/blood/build --out tests/blood/esp32s3_app/blood/libblood.a
cd tests/blood/esp32s3_app && idf.py set-target esp32s3 build
```

**M3 实板复验**：用入库工具链重建 `libblood.a`（1,412,096 B，sha256 `27c1086607783df7…`）
并烧录独立测试固件（ELF `e720dc4f88a2...`）：
`checks: pass=1838 fail=0`、`BLOOD_M2_RESULT: PASS`；含 `CONC_LOCKED 16000/16000`。
测后已从 16 MB 备份恢复正式固件：`ELF file SHA256: b1d8bcfda...`、引导完成正常。

> 入库整理时顺手修掉一个旧脚本缺陷：原 `rt_surgery.py` 在 `rewrite()` 把 `define private`
> 改成 `define internal` 之后，仍用 `define private` 正则去替换 `__blood_wasm_grow_to`，
> 正则失配导致**桩化实际未生效**（旧构建靠 `-O2` 内联后该函数不可达侥幸通过）；现改为匹配
> `define internal`，替换失败即报错，并在手术后断言 `@llvm.wasm.*` 零残留。

### 2.2 M4/M5：分配器/ABI 契约 + 单一 Blood Executor（2026-12-31）

详细记录见 `docs/blood-m4-m5-esp32s3.md`。要点：

- **M4 分配器**：`m1_blood_malloc8` 1..256 B 全对齐、`calloc8` 溢出拒绝（`0x10000×0x10000`、
  `0xFFFFFFFF×2` → NULL）、`realloc8` 增长/缩小保内容、失败返回 NULL 且旧指针内容不变、
  64 轮×64 块混合尺寸碎片压力 `heap_delta=0`；OOM 注入下 `hex_str_in` 分配失败走 trap
  **kind=7**，经 `blood_bridge_call` 捕获后恢复调用正常（`heap_delta=0`）。
- **M4 C ABI**：i64/u64（含大数与除模）、f32/f64、`@repr(C,u8)` enum、slice/hex(0..1024)/Vec
  边界全部与 C 参照一致。🔴 **struct ABI 规则**：小结构体（8B/24B）C 侧 clang 用 `[N x iN]`
  寄存器强制传递，与 Blood 的 `byval`/`sret` 不兼容 ⇒ **小结构体只能走指针**
  （`p: S`→`const S*`，`mut p: S`→`S*`）；40 B `AbiBig` 按值传参与返回在 C 侧同为
  `byval`+`sret`，实测一致。升级 Blood 后须重看 `shards/*.ll` 的 `define ccc` 签名。
- **M5 Executor**：`components/blood_bridge/blood_executor.c` 单任务（栈 12288 B，pin core1，
  优先级 6）+ 8 深请求队列 + 8 槽位静态池；`blood_executor_run()` 阻塞提交/背压，
  Executor 内 `blood_bridge_call()` 捕获 trap（清 latch、记 kind、job 失败）后继续服务；
  禁止 Executor 自提交/ISR 调用。实板：3 业务任务（core0/1、优先级 3/4/5）各 200 轮×2 调用
  （CRC/hex，长度 0..64 随机），**1200/1200 PASS、fail=0、traps=0、heap_delta=0**；
  `assert(0)` job → `trapped=1 kind=9`、`stats.traps+=1`，后续 job 正常；
  Executor 栈高水位 **8508 / 12288 B**（余量约 3.7 KB）。
- 测试固件 ELF `b75495824b22...`，`checks: pass=1882 fail=0`；测后已恢复正式固件
  （`ELF file SHA256: b1d8bcfda...`、引导完成）。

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

1. **单 Blood 执行上下文**：`TLS→全局` + 运行时原生 `__blood_wasm_latch` 重入闸。业务任务统一
   经 `blood_executor_run()` 把调用提交给**单一 Executor 任务**（`components/blood_bridge`），
   不再由各模块自行持锁；直接调用导出的初始化/测试路径必须保证同一时刻唯一调用者；
   无锁多任务并发会 panic；ISR 中不得调用 Blood；单层 FFI 回调重入走 host_enter/leave 嵌套语义
   （已实测单层 OK）。
2. **受控 trap 捕获/返回（非通用 panic unwind）**：只有调用方先 `setjmp` 武装（现由
   `blood_bridge_call()` / Executor 统一完成）、trap 垫片才会 `longjmp` 回 C；未武装时仍退回
   `__builtin_trap()`（panic 重启）。`longjmp` 会跳过中间 Blood 栈帧，**未证明**任意深层调用栈
   上的 `str`/`Vec` 局部资源、锁、外部互斥量都已被释放（`after_alloc` 探针的 `leak=0` 只说明该
   路径编译器已在 trap 前插入 drop）；恢复后需把 `__blood_wasm_latch` 清 0（已由
   `blood_bridge_call` 完成）。禁止跨任务/跨中断 `longjmp`。集成时应把「可恢复 trap」限制在
   无持有资源的浅层边界，否则让其 panic 重启。已验证可捕获 trap：assert(9)、bounds(4)、
   宿主分配失败 OOM(7)。
3. **std.tasks 无真并行**：仅在 wasm32 目标下走内联 `PoolTasks`（width=1），未验证真 OS 线程/
   多核调度；`std.sys`、`Map`、`@c_fn signal_safe` 信号处理、中断/DMA 上下文未验证。
4. **堆对齐**：Blood 堆分配必须经 `m1_blood_*8` 垫片（≥8 字节）；这是 IDF `malloc`(4 字节) 与
   Blood std 假设之间的硬约束。垫片与 realloc/calloc 契约、OOM 注入钩子已迁入
   `components/blood_bridge/blood_alloc.c`，新增模块沿用同一组件即可。
5. **struct C ABI 规则**：小结构体（8/24 B）按值导出与 C 侧 `[N x iN]` 强制传递不兼容 ⇒
   小结构体参数/输出走指针（`p: S`/`mut p: S`）；大结构体（40 B 实测）按值传参与返回同 C 的
   `byval`+`sret`，可用按值。升级 Blood 或改结构体尺寸后必须核对 `shards/*.ll` 签名。
6. **Blood 0.0.28 为 pre-alpha**；桥接工具链已入库（`tools/blood/`、`components/blood_bridge/`、
   `tests/blood/`），Blood 二进制不入库、按 `toolchain.lock.json` 校验 SHA256 后本地安装；
   测试固件均为独立最小工程，不改主线固件。CI 的 Blood Job 只证明「可编译链接」，不等于实板
   验证通过。
7. **性能口径**：M0 报告中 C 参照为 IDF 默认 Debug（`-Og`），Blood 对象为 `-O2`，**不可**据此
   说 Blood 更快；同优化等级（均 `-O2`）对比未做。
8. **【历史】正式固件当时尚未接入 Blood**：本篇编写时基线 `d3d6644` / ELF `b1d8bcfda...`，
   16.33 h 采集记录对应的是该 C 固件，**不能作为当前固件的稳定性证据**。
   **2027-01-02 更新**：正式固件已默认接入 LoRa Blood 影子旁路（`8d2ac60`，`APP_LORA_SHADOW=1`）
   与 `std.Map` 标量改写（`321dd24`）；当前实测 ELF 与证据边界见顶部横幅及
   `docs/stability-acceptance.md`。CI 绿灯 ≠ 24 h 整机长稳通过。

## 6. 相关记录

- `docs/blood-m0-esp32s3.md`（M0：lora_proto 纯函数 + 工具链起点）
- `docs/blood-m1-esp32s3.md`（M1：std + FreeRTOS + 移植缺陷表）
- `docs/blood-m1-concurrency-esp32s3.md`（并发验证 + 8 字节对齐发现）
- `docs/blood-m4-m5-esp32s3.md`（M4 分配器/ABI 契约 + M5 单一 Executor）
- 入库实现：`tools/blood/`（构建脚本/锁文件/README）、`components/blood_bridge/`（运行时垫片 +
  Executor）、`tests/blood/probe/`、`tests/blood/esp32s3_app/`
- 过程产物：`.workbuddy/blood/m0/`（早期脚本与日志 `m0_board.log`、`m1_board.log`、
  `m1_conc_final.log`、`m2_board3.log` 等）；M3 复验日志 `.workbuddy/blood/m0/m3_board.log`。

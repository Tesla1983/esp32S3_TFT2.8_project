# Blood → ESP32-S3 桥接工具链

Blood 0.0.28 官方没有 Xtensa/ESP32 目标，本目录把「Blood 出 wasm32 LLVM IR → 离线改写 →
esp-clang 编 Xtensa 目标文件 → ar 打包静态库」的桥接链路做成可复现、可审计的入仓工具。

> 背景与实板验证结论见 `docs/blood-port-verification.md`（总览）、`docs/blood-m0-esp32s3.md` 等。
> 本目录只负责构建；主线固件（`main/`）不依赖本目录任何文件。

## 文件

| 文件 | 作用 |
|---|---|
| `build_esp32s3.py` | **统一入口**：`blood check` → `blood build --emit ir`（`-mno-simd128`）→ 编译 shards → rt 手术 → `ar rcs` → `build_manifest.json` |
| `ir2xtensa.py` | IR 改写 + 严格门禁（未知 intrinsic / 属性组直接报错）+ `esp-clang` 编译 |
| `rt_surgery.py` | `rt.ll` 手术：删 libc 冲突定义、`blood_alloc/free` 与 trap 记录函数改接 C 垫片、`grow_to` 桩化、清掉非 Blood 定义 |
| `build_shards.py` | 编译除 rt 外的全部 shard |
| `toolchain.lock.json` | 固定的 Blood 0.0.28 发行包 SHA256（Win/Linux/macOS）、esp-clang 版本、IDF v6.1、Xtensa 工具链 |

## 前置

1. **Blood 0.0.28**（必须与 `toolchain.lock.json` 一致，脚本会核对 `blood --version`）：
   从 `https://github.com/anomalyco/blood/releases/download/v0.0.28/` 下载对应平台包，
   核对 `toolchain.lock.json` 中 SHA256 后解压。Blood 二进制**不入库**。
2. **ESP-IDF v6.1 工具链**（或官方容器 `espressif/idf:v6.1`）：提供 `esp-clang`
   （`esp-21.1.3_20260408`）与 `xtensa-esp32s3-elf-ar`。
3. Python 3.10+（仅标准库）。

`esp-clang` / `xtensa-esp32s3-elf-ar` 的定位顺序：命令行 `--clang` / `--ar` >
环境变量 `BLOOD_ESP_CLANG` / `BLOOD_XTENSA_AR` > 常见安装位置自动探测；找不到即报错。

## 构建

```bash
# 1) Blood 探针包（tests/blood/probe，入口 m1_probe.main）→ libblood.a
python tools/blood/build_esp32s3.py \
  --blood <blood 可执行文件路径> \
  --package tests/blood/probe \
  --entry m1_probe.main \
  --work .workbuddy/blood/build \
  --out tests/blood/esp32s3_app/blood/libblood.a

# 2) 链接 ESP-IDF，构建独立测试固件（含 M0/M1/并发/M2 差分测试）
cd tests/blood/esp32s3_app
idf.py set-target esp32s3 build
```

产物与清单：

- `tests/blood/esp32s3_app/blood/libblood.a`（生成物，`.gitignore` 已忽略 `*.a`）
- `.workbuddy/blood/build/build_manifest.json`：Blood/clang 版本、IR 分片与目标文件 SHA256、
  `libblood.a` SHA256 与大小、`toolchain.lock.json` 哈希。

## 实测基线（2026-12-31）

| 项 | 值 |
|---|---|
| Blood | 0.0.28（`905363dd`，store vintage `b6a0044a`） |
| IR | 40 shards（39 编译 + 1 rt） |
| `libblood.a` | 1,506,008 B，sha256 `4d465878f3344a27…` |
| 实板 | `checks: pass=1901 fail=0`；M2 1838 / M4 32 / M5 12 / M6 11+lock / M7 6 / SYS 2 全 PASS；`std.Map` 桥接缺陷单独标记 FAIL；测试固件 ELF `a8f9cf7f35e0...` |
| 运行时桥接 | `components/blood_bridge/`（分配器/trap/RTOS 垫片 + 单一 Executor）；详情见 `docs/blood-m4-m5-esp32s3.md` |

## 改写规则速查（升级 Blood 版前必读）

1. triple/datalayout → Xtensa ESP32-S3（`e-m:e-p:32:32-v1:8:8-i64:64-i128:128-n32`）。
2. `thread_local` + `llvm.threadlocal.address` → 普通全局（**单 Blood 执行上下文**；
   多任务调用必须由 C 包装层用同一把全局互斥量串行化，ISR 禁止调用）。
3. `define private` → `define internal`（Xtensa 后端 `.L` 改名 bug）。
4. `align 64/128` → `align 16`（esp-clang Xtensa 栈重对齐 bug）。
5. `malloc/calloc/realloc/free` → `m1_blood_*8` C 垫片（IDF malloc 仅 4 字节对齐，
   Blood std 要求 ≥8 字节）；垫片实现见 `tests/blood/esp32s3_app/main/main.c`。
6. rt 手术：删 libc/pthread/OS 桩定义改 declare；`blood_alloc/blood_free` → `m1_blood_alloc/free`；
   `__blood_wasm_record_trap[_id]` → C 垫片（`setjmp/longjmp` 受控 trap 捕获桥，未武装仍 `__builtin_trap()`）；
   `__blood_wasm_grow_to` → `ret i1 false`（不再用 wasm 线性内存）。
7. `--mno-simd128`（`BLOOD_CPU="-mno-simd128"`）出 IR：std 分片含 wasm SIMD 内建会让
   Xtensa 后端崩溃；`esp-clang` 需加 `-mtext-section-literals`（l32r 字面量越界）。

## 严格门禁

`ir2xtensa.py` 在改写前后都会校验，任何一项不满足即报错退出（不静默放行）：

- 只允许已登记 intrinsic（`KNOWN_INTRINSICS` + `llvm.mem*/llvm.lifetime.*` 前缀）；
  出现未知 `llvm.*` 立即拒绝——升级 Blood 后必须显式审计并重新实板验证。
- 属性组只允许 `#0`（wasm 特征组，改写为 `nounwind`）与 `#1`（cold/noreturn）。
- 非 rt 分片出现 `llvm.wasm.*` 立即拒绝；rt 分片 `grow_to` 桩化后必须无 `llvm.wasm.*` 残留。
- 改写后自检：无 `thread_local`、无 `llvm.threadlocal.address`、无 `align 64/128`、
  无 `target-features`/`target-cpu`、无 `wasm-export-name`。
- `std.Map` 控制掩码原语（`std.ctrl_match16/empty16/deleted16`）定向改写为标量循环等价体：
  define 签名/哨兵（128 / 254）/缺陷形态任一不符即拒绝；未登记函数出现
  `bitcast <N x i1> -> iK` 亦拒绝（除显式登记的非 Map std ascii/utf8 辅助函数）；
  构建期还校验 `ctrl_rewrite_hits`：IR 引用 `std.Map` 时三类原语必须全部命中
  （回归材料见 `tests/blood/map_fix/`，根因见 `docs/blood-map-defect-rca.md`）。
- `blood --version` 与 `toolchain.lock.json` 不符即拒绝（除非显式 `--allow-version-mismatch`）。

## CI

`.github/workflows/blood.yml` 在 `espressif/idf:v6.1` 容器里下载并校验 Blood 0.0.28（Linux 包），
跑 `build_esp32s3.py` 生成 `libblood.a` 并构建独立测试固件（只构建，不烧录）。
CI 绿灯只代表「可编译链接」，实板结果仍以 `docs/blood-port-verification.md` 为准。

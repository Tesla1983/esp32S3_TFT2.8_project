# Blood M0 on ESP32-S3（2026-12-31）

> 结论：**M0 链路在 ESP32-S3 实板上通过**。Blood 0.0.28 生成的 `lora_proto` 纯函数
> 经 `--emit ir`（wasm32 32 位 IR）→ esp-clang（Xtensa）→ 目标文件 → 链接进 ESP-IDF v6.1
> 固件并上板运行，与 C 版逐位差分 **5757 项全通过、0 失败**。

## 1. 背景与边界

- 目标：在 **ESP32-S3**（不是 RA6E2）上验证 Blood 工具链可行性（M0），模块选 `lora_proto`
  （`main/lora_proto.c`，155 行纯函数、无 IDF/RTOS 依赖）。
- Blood 0.0.28 官方**没有 Xtensa/ESP32 目标**（`--target` 白名单只有 mac/linux/windows/wasm/
  iOS/tvOS/Android；指定 `xtensa-esp32s3-elf` 直接报 `unrecognized target`）。
- 因此采用「Blood 出 32 位 LLVM IR → 改写目标 → esp-clang 编译为 Xtensa 对象 → IDF 链接」
  的桥接路径；不修改主线固件源码，测试放在独立最小工程内。
- 烧录前已用 esptool 只读备份整片 16 MB Flash：
  `.workbuddy/backups/blood_m0_20261231/full_flash_16MB.bin`
  （sha256 `14d3e7e4976013ac3a9ce659132b278fd374b506d7c689a378d220e6e4fd481b`，内嵌 app_desc
  ELF SHA = `b1d8bcfda2318cede2bb6e3597184d41efb56dc06dea3a7707694c9c11136a27`）。
  验证结束后已整片写回，复位后实测 `app_init ELF file SHA256: b1d8bcfda...`、引导完成正常。

## 2. 工具链实测事实

| 项 | 结果 |
|---|---|
| Blood 版本 | `0.0.28`（`blood-0.0.28-windows-x86_64.zip`，SHA256 与官方 `SHA256SUMS.txt` 一致） |
| 本机解读器 | `C:/Espressif/tools/python/v6.1/venv/Scripts/python.exe`（3.12.6） |
| Blood 自身依赖 Clang | Windows 原生链接需要 `clang.exe`（本机无常规 LLVM/MSVC clang，未安装）；**但 `--emit ir` 不需要 clang**，本次全程未安装主机 clang |
| Blood 目标支持 | 无 Xtensa；`--emit ir` 需显式构建入口（`lp_probe.main`）并带 `-o <dir>`，输出分片 LLVM IR 目录 |
| wasm32 IR 事实 | `target triple = wasm32-unknown-unknown`、32 位指针（`p:32:32`）、导出包装 `ccc` 调用约定；`lp_crc16` 包装签名为 `(ptr, i32) -> zeroext i16`（32 位长度，匹配 C `size_t`） |
| Xtensa 编译 | 本机 `esp-clang 21.1.3`（`esp-21.1.3_20260408`）支持 `xtensa` 目标；`--target=xtensa-esp32s3-elf -O2 -c` 接受改写后的 IR，产出 `elf32-xtensa-le` 对象 |

### IR 改写（`ir2xtensa.py`，5 行核心）

1. `target triple`: `wasm32-unknown-unknown` → `xtensa-esp32s3-unknown-elf`
2. `target datalayout`: 换成 esp-clang 实测的 xtensa 值
   `e-m:e-p:32:32-v1:8:8-i64:64-i128:128-n32`（去掉 wasm 的 `ni:1:10:20`、指针地址空间；
   保持 32 位指针）
3. 去掉 `attributes #0` 里的 wasm 专属 `target-features`
   （`+simd128,+bulk-memory,...`），仅保留 `nounwind`
4. 把 `wasm-export-name` 字符串属性改名为 `blood-export-name`（避免 wasm 后端语义）
5. 调 `esp-clang --target=xtensa-esp32s3-elf -O2 -c` 编译

## 3. Blood 侧实现（`lora_proto` 的 M0 子集）

- 包：`.workbuddy/blood/m0/lp_probe`；源码 `lib.blood` 实现
  - `@export("blood_probe_add") pub fn blood_probe_add(a: u32, b: u32) -> u32`（C ABI 探针）
  - `@export("blood_lp_crc16") pub fn lp_crc16(p: [u8]) -> u16`（CRC-16/CCITT-FALSE）
  - 导出名 `blood_lp_crc16`：避免与 C 参照 `lp_crc16` 同板链接冲突，便于差分
  - `test "crc golden"`（`"123456789"` → `0x29B1`）在 `blood test --engine vm` 通过
- Blood 生成的导出包装只依赖两个运行时符号：
  `__blood_trap_assertion_failed_id`、`__blood_trap_integer_overflow_id`（参数非法/溢出 trap；
  测试固件用 C 提供空实现，记录并停机）。
- 目标对象 `shard_0.o`：**1880 B**，`elf32-xtensa-le`，导出符号
  `blood_probe_add`、`blood_lp_crc16`（另有内部 `main` shard）。

## 4. ESP32-S3 测试工程与板上结果

独立最小工程 `.workbuddy/blood/m0/esp32s3_test`（不改主线固件源码）：
- 编译：`python .workbuddy/run_idf.py set-target esp32s3 build`（IDF v6.1，GCC 工具链）
- 链接：`target_link_libraries(${COMPONENT_LIB} INTERFACE .../blood/shard_0.o)`
- 测试 `main.c` 调用 Blood 导出与 C `lora_proto.c` 参照，同板差分：
  - `blood_probe_add`：5 个固定向量 + 2000 组随机（≤0x7FFFFFFF 防 i32 溢出 trap）
  - `blood_lp_crc16`：标准向量 `"123456789"`→`0x29B1`、空长度→`0xFFFF`、
    长度 0..64 × 50 轮随机 = 2550 组与 C `lp_crc16` 逐项比对
  - 帧往返：500 帧随机 type/src/dst/seq/len(0..64)，C `lp_build`/`lp_parse` 验证后，
    Blood `blood_lp_crc16` 重算 CRC 与帧尾存储值比对
- **板上串口实测输出**：

```
=== BLOOD M0 TEST on ESP32-S3 ===
project=blood_m0_test version=fw-20261231 idf=v6.1
app_elf_sha256=698e2e25c05c4f69de25a488e297da9487ed990c1698fcb25d63cdbd44234747
checks: pass=5757 fail=0
PERF crc64: C=34.51 us/iter Blood=15.90 us/iter (N=20000, sink=1314720000)
BLOOD_M0_RESULT: PASS (pass=5757 fail=0)
```

- **性能口径注意**：C 参照由 IDF 默认 Debug 配置（`-Og`）编译，Blood 对象用 `-O2`；
  两者不是同一优化等级，15.90 vs 34.51 µs/iter 仅说明 Blood 产物可正常高效执行，
  **不能当作同优化等级对比结论**（正式对比需同 `-O2` 重编 C 参照）。
- 测试固件大小：app bin `0x2a340`（172,864 B，含 IDF 最小系统与测试框架），远小于
  主线 4 MB app 分区；automatically created partition 默认表仅用于本次临时测试。

## 5. 结论与后续（M1 方向）

| 结论 | 状态 |
|---|---|
| Blood 代码可以编译成 ESP32-S3 可执行机器码并实际运行 | ✅ 已验证（5757/0 差分通过） |
| Blood C ABI 导出可被 IDF GCC 链接调用（Xtensa windowed ABI 兼容） | ✅ 已验证 |
| 官方目标缺 Xtensa：当前仍需「wasm32 IR → 改写 triple/datalayout/attributes → esp-clang」桥接 | ⚠️ 工程化缺口，脚本 `ir2xtensa.py` 暂存 `.workbuddy/blood/m0/` |
| 未验证：含 std 运行时/堆分配/panic 展开/中断/FreeRTOS 集成的 Blood 模块 | ✅ std+RTOS 已在 M1 实板验证，见 `docs/blood-m1-esp32s3.md`（panic unwind/中断仍未验证） |
| 未验证：替换整个 `lora_proto.c`（build/parse/seq_newer/hex）| ⏳ M1 可扩展（同法导出更多函数或整模块） |

> 可复现路径：`.workbuddy/blood/v0.0.28/bin/blood.exe` → `lp_probe` → `--emit ir --target
> wasm32-unknown-unknown` → `ir2xtensa.py` → `esp32s3_test` 构建/烧录 → 串口抓
> `BLOOD_M0_RESULT`。备份与恢复脚本在 `.workbuddy/backups/blood_m0_20261231/`。

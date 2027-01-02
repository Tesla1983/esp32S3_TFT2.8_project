# std.Map Xtensa 修复回归材料（map_fix）

## 文件

| 文件 | 说明 |
|---|---|
| `ir/ctrl_pre.ll` | 修复前 IR 片段：从 Blood 0.0.28 构建产物 `0029-shard_std_11.ll` 提取的 4 个 `ctrl_*` define 块（`ctrl_deleted16` / `ctrl_empty16` / `ctrl_load16` / `ctrl_match16`），并保留 `attributes #0/#1` 与 `__blood_trap_bounds_check_id` 声明 |
| `ir/ctrl_post.ll` | `rewrite(ctrl_pre.ll)` 的 golden 输出（三原语为标量循环、无向量 icmp/bitcast i1） |
| `test_map_rewrite.py` | 回归测试脚本 |

## 哈希（生成时）

- 来源分片 `0029-shard_std_11.ll` sha256：`13acb69be0cf0f09885bbd6b27ce4e4c2dc78359dfac1f53d800cb281c7e442f`
- `ctrl_pre.ll` sha256：`dbb8c795b2d021cbab58fc9174ce459a263b5480e81fbb6f4138ce9a2073e3bc`
- `ctrl_post.ll` sha256：`0e82f5a14f06413b5a906892ba07833f201c7ec38342d64095cd92654f5dd8d4`
- 工具链：Blood `0.0.28 (#905363dd, store vintage #b6a0044a)`、esp-clang `esp-21.1.3_20260408`

## 测试内容

1. **golden**：`rewrite(ctrl_pre.ll)` 必须逐字节等于 `ctrl_post.ll`。
2. **形态**：`std_map_rewrite_stats(pre)` 必须恰好命中三类原语；post 不含 `<16 x i8>` 向量
   icmp/trunc、不含 `bitcast <16 x i1>`；含三个标量循环与哨兵比较（128/254/needle）。
3. **门禁负例**（必须抛 `BloodIRError`）：
   - 未知函数名携带同一向量 i1 形态 → 拒绝；
   - `ctrl_match16` 签名被改（i8→i64）→ 拒绝；
   - `ctrl_empty16` 哨兵值 128→127 → 拒绝；
   - `ctrl_match16` 函数体改为标量（不再匹配缺陷形态）→ 拒绝；
   - 对已改写产物二次 `rewrite` → 拒绝（防静默漂移）。
4. **主机语义对拍**（主机有 `clang`/`cc`/`gcc` 时自动执行，`--require-host` 强制）：
   把 pre 与 post 的 IR 转成主机可编译形态（只改 target 行、属性组、调用约定、符号名，
   不改语义），分别与 C 参照穷举对拍：
   - `ctrl_match16`：256 needle × 16 lane 单点匹配穷举 + 256 全同匹配 + 100k 组随机（混入
     0x80/0xFE 哨兵字节）；
   - `ctrl_empty16(0x80)`、`ctrl_deleted16(0xFE)`：100k 组随机对拍。
   两者都必须通过（pre 在主机上语义正确 ⇒ 缺陷只在 Xtensa 后端）。
5. **Xtensa 编译与反汇编**（有 esp-clang 时执行，`--require-xtensa` 强制；有 objdump 时查反汇编）：
   - post 在 `-O0/-O1/-O2` 均可编译；
   - 产物反汇编中 `rsr.br`/`wsr.br` 计数必须为 0（修复前错译路径正是 Xtensa BR 布尔寄存器）；
   - 符号表含三类原语。

## 运行

```bash
python tests/blood/map_fix/test_map_rewrite.py
# CI/有 clang 的机器：
python tests/blood/map_fix/test_map_rewrite.py --require-host
# 带 Xtensa 检查（esp-clang 可被自动发现，也可 --esp-clang PATH）：
python tests/blood/map_fix/test_map_rewrite.py --require-xtensa --xtensa-objdump PATH
```

## 备注

- 修复前证据（反汇编节选见 `evidence/before_ctrl_*.disasm.txt`）：`rsr.br`/`wsr.br` 与
  乱序的 `l8ui` 偏移（14,15,13,12,10…），对应缺陷 lane 映射错乱。
- 本次修复同时修正了之前探索漏掉的第三个原语 `ctrl_deleted16`（0xFE 哨兵），其形态与
  `ctrl_empty16` 同构。

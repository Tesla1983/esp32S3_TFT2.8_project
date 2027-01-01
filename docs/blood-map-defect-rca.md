# std.Map Xtensa 缺陷根因分析与定向修复探索报告

- 日期：2027-01-02（收尾审计建议的 P0/P1/P2 探索，全程隔离执行）
- 状态：**根因已定位、定向修复已在实板验证有效（P0 矩阵 22/22 PASS，n≤1000）**
- 隔离声明：探索全程只在 `.workbuddy/` 临时区进行，正式仓库代码零改动（`git status` 干净、
  隔离检查 RC=0），正式固件 `libblood.a`（`db1a1336…`）与工具链锁（Blood 0.0.28）未动；
  探索结束后板已恢复正式 ON 固件、临时构建产物已删除，本报告与证据日志保留。

## 1. 结论（一句话）

**esp-clang 21.1.3（Xtensa 后端）把 `<16 x i8>` 向量 `icmp eq` 标量化展开时 lane↔字节映射错乱，
导致 std.Map 的 SWAR 控制字节原语 `ctrl_match16` / `ctrl_empty16` 全档（-O0/-O1/-O2）错译；
在 IR 层把这两个函数体替换为标量循环等价体即可完全修复（实板 22/22 PASS，含 n=500/1000）。**

## 2. 探索方法与证据链

### 2.1 P0 隔离失败矩阵（修复前）

独立 scratch 包（`.workbuddy/blood/mapprobe`，仅逐操作导出，不复用测试固件）+ 最小宿主应用。
`blood check ok`、VM 引擎 7/7 全过；实板三档优化（-O0/-O1/-O2）失败签名**逐位一致**：

| 操作 | n=1 | n=2 | n=5 | n=64 | n=200 |
|---|---|---|---|---|---|
| insert 后 len | ✅ | ✅ | ✅ | ✅ | ✅ |
| insert 后 lookup | ❌ None | ❌ | ❌(trap kind=5 组合内) | ❌ | ❌ |
| insert 后 contains | ❌ false | ❌ | — | — | — |
| insert 后 remove | ✅ | ❌ None | trap kind=5 | trap | trap |
| lookup 缺失键（应 None） | ✅ | ✅ | ✅ | ✅ | ✅ |

- **首个失败点 = insert 成功（len 正确）后的 lookup**（单键即失败，got=999999999 哨兵）；
- `remove` 单键偶通、n≥2 失败、n≥5 触发 trap kind=5；
- 三档优化签名一致 ⇒ 排除优化器、指向后端向量化/IR 改写/ABI。

### 2.2 P1 三层对照（VM / IR / Xtensa 汇编）

- `swar_mix`（mul 常数 + `llvm.fshr.i64` 旋转）与 `swar_h2`（`>>25 &127`）：
  经 IR 垫片（C 约定入口内转 fastcc）从板侧直调，与 IR 语义的 C 参照对比 **9/9 PASS** ——
  排除 i64 乘法/旋转错译；
- **`ctrl_match16` 错译实锤**：lane 映射探针显示 16 位匹配掩码的**每一位都来自对 ctrl 偏移 14
  单个字节的比较**（独苗匹配字节放在任何 lane i 都不命中，仅 i=14 命中；b=0x80 时 16 位全 1）；
  -O0 反汇编可见乱序的逐字节加载序列（`l8ui` 偏移 4,5,7,6,0,1,3,2,…）——向量比较的
  lane↔地址映射被破坏；
- `ctrl_empty16` 与 `ctrl_match16` 是**同一个 IR 模式**（`<16 x i8>` broadcast + `icmp eq` +
  `zext <16 x i1>` + `bitcast <16 x i1> → i16`），同样错译（对 0x80 空槽标记的匹配掩码失真）。

### 2.3 定向修复（P2-1，仅临时区管线）

在 `.workbuddy/blood/tools_map`（`tools/blood` 管线的副本，仅副本加 `BLOOD_MAP_GATE_OFF`
研究旁路）的 `ir2xtensa.rewrite()` 末尾增加定向规则：检测 `std.ctrl_match16$` / `std.ctrl_empty16$`
函数，将函数体替换为标量循环等价体（逐字节 `icmp eq` + 掩码移位或，语义与 VM 一致）。
正式管线 `tools/blood/ir2xtensa.py` **未改动**。

## 3. 修复后验证（实板）

- IR 门禁正反例（副本管线，含 Map 旁路开启）通过；`blood check ok`；
- **P0 矩阵 22/22 PASS**：单键 insert→lookup/contains/remove、缺失键、len(1/2/5/64)、
  sum_lookup(1/2/5)、sum_remove(1/2/5)、probe_full(1/2/5/64/200/**500/1000**) ——
  其中 n=500/1000 是历史上「trap 桥都无法恢复」的规模，修复后直接正确；
- 原语自检：`swar_mix` 5/5、`swar_h2` 4/4、`ctrl_match16` 2/2 PASS；
- 无 trap、无 panic、无堆异常。证据日志：`.workbuddy/log_map_o2*.txt`（修复前三档）、
  `.workbuddy/log_map_fix5.txt`（首轮修复）、`.workbuddy/log_map_fix6.txt`（最终 22/22）。

## 4. 根因定性

| 层 | 判定 |
|---|---|
| Blood std.Map 算法/语义 | ✅ 无缺陷（VM 全过；IR 语义即真值） |
| LLVM IR / 我们 的 IR 改写 | ✅ 无缺陷（改写不触及该向量模式；原语对照基于改写后 IR） |
| esp-clang 21.1.3 Xtensa 后端 | ❌ **缺陷所在**：向量 `icmp eq <16 x i8>` 标量化展开 lane 映射错乱，`bitcast <16 x i1> → i16` 掩码失真；与优化档无关 |
| 桥接 ABI / Executor | ✅ 无缺陷（同批其他导出全过） |

## 5. 正式采纳门槛（未执行，需单独决策与审计）

1. 把定向修补固化进 `tools/blood/ir2xtensa.py`（建议做成通用规则：凡
   `icmp <16 x i8>` + `bitcast <16 x i1>→i16` 模式一律标量替换，并加对应 IR 门禁
   防止其他向量模式静默漏网）；
2. 重编 `libblood.a`（哈希必变）并重跑**全套血包回归**（工具链锁、IR 门禁、ABI、trap、
   VM 对照、M0–M8、Map 探针转 PASS、影子差分、OFF/ON 门禁）；
3. 修订文档：`docs/blood-m6-m7-esp32s3.md` 的 Map known-fail 条目、本报告引用；
4. 上游 AI 审计确认后再接入正式固件（含 CI 构建产物更新）。

## 6. 证据与产物清单

- 探针包/管线副本：已删除（`.workbuddy/blood/mapprobe`、`tools_map`、`build_map*`、
  `tmp/mapprobe_app`、`minp`、`probe_copy` 等，按约定清理）；
- 保留证据日志：`.workbuddy/log_map_o2*.txt`（修复前 O2/O1/O0 三档）、
  `.workbuddy/log_map_fix5.txt`、`.workbuddy/log_map_fix6.txt`（修复后）、
  `.workbuddy/log_r2_on.txt`（正式 ON 恢复复核）；
- 正式固件最终状态：板载正式 ON（重编 ELF `7f5160d1…`，与 `742b6a2e…` 同配置同行为），
  `libblood.a` 未变（`db1a1336…`）。

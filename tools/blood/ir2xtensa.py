#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Blood --emit ir (wasm32) shard -> Xtensa ESP32-S3 目标文件的最小改写器。

用法：
    python tools/blood/ir2xtensa.py <in.ll> <out.o> [--clang PATH]

改写规则（全部离线文本改写，不改 Blood 编译器）：
  1. target triple/datalayout -> esp-clang 实测 Xtensa ESP32-S3 值
  2. 去掉 wasm 专属 function attributes（target-features/target-cpu/...）
  3. TLS 降级：thread_local 全局 + llvm.threadlocal.address -> 普通全局（单执行上下文）
  4. `define private` -> `define internal`（Xtensa 后端对 private 函数改 .L 名导致链接失败）
  5. `align 64/128` -> `align 16`（规避 esp-clang Xtensa 栈重对齐 bug，见 docs/blood-port-verification.md）
  6. malloc/calloc/realloc/free -> m1_blood_*8 垫片（IDF malloc 只保证 4 字节对齐）

严格门禁（避免 Blood 升级后静默放行未知 IR）：
  - 只允许白名单内的 llvm.* intrinsic；出现未知 intrinsic 立即报错退出。
  - 只允许已知的属性组形态（#0 wasm 特征组已改写、#1 cold/noreturn）。
  - 改写后自检：不得残留 thread_local、llvm.threadlocal.address、align 64/128、
    target-features；非 rt 分片不得残留 llvm.wasm.*。
"""
from __future__ import annotations

import glob
import os
import pathlib
import re
import subprocess
import sys

XT_DL = "e-m:e-p:32:32-v1:8:8-i64:64-i128:128-n32"
XT_TRIPLE = "xtensa-esp32s3-unknown-elf"

# 在本项目 M0/M1/M2 实测 IR 中出现的全部 intrinsic（含 rt.ll）。
# 新增 Blood 版本若引入未知 intrinsic，必须在此显式登记并重新实板验证。
KNOWN_INTRINSICS = {
    "llvm.assume",
    "llvm.compiler.used",
    "llvm.used",
    "llvm.trap",
    "llvm.ctlz.i32",
    "llvm.ctlz.i64",
    "llvm.ctpop.i64",
    "llvm.cttz.i32",
    "llvm.cttz.i64",
    "llvm.umax.i32",
    "llvm.umin.i32",
    "llvm.umin.i64",
    "llvm.uadd.sat.i64",
    "llvm.uadd.with.overflow.i8",
    "llvm.uadd.with.overflow.i32",
    "llvm.uadd.with.overflow.i64",
    "llvm.usub.sat.v32i8",
    "llvm.usub.with.overflow.i64",
    "llvm.umul.with.overflow.i32",
    "llvm.umul.with.overflow.i64",
    # M4 ABI 探针（i64 有符号算术的 checked 溢出检查）
    "llvm.smul.with.overflow.i64",
    "llvm.ssub.with.overflow.i64",
    # M6/M7/Map 探针（std.Map 哈希/旋转）
    "llvm.fshr.i64",
    "llvm.fshl.i64",
    "llvm.threadlocal.address.p0",
}
KNOWN_INTRINSIC_PREFIXES = (
    "llvm.memcpy.",
    "llvm.memmove.",
    "llvm.memset.",
    "llvm.lifetime.start.",
    "llvm.lifetime.end.",
)
# 只在 rt.ll 内允许（rt_surgery 会桩化 grow_to 并删除）
RT_ONLY_INTRINSICS = {
    "llvm.wasm.memory.grow.i32",
    "llvm.wasm.memory.size.i32",
}
_ALLOWED_ATTR_HEADS = ("attributes #0", "attributes #1")


class BloodIRError(RuntimeError):
    """IR 出现未登记的 intrinsic / 属性 / 残留，拒绝静默放行。"""


def find_clang(explicit: str | None = None) -> str:
    """定位 esp-clang：--clang > 环境变量 BLOOD_ESP_CLANG > 常见安装位置。"""
    cands: list[str] = []
    if explicit:
        cands.append(explicit)
    env = os.environ.get("BLOOD_ESP_CLANG")
    if env:
        cands.append(env)
    roots = [
        os.environ.get("IDF_TOOLS_PATH", ""),
        r"C:\Espressif\tools",
        "/opt/esp",
        "/opt/esp/tools",
        os.path.expanduser("~/.espressif"),
        os.path.expanduser("~/.espressif/tools"),
    ]
    for root in roots:
        if not root:
            continue
        cands += [
            os.path.join(root, "esp-clang", "esp-21.1.3_20260408", "esp-clang", "bin", "clang"),
            os.path.join(root, "esp-clang", "esp-21.1.3_20260408", "esp-clang", "bin", "clang.exe"),
            os.path.join(root, "tools", "esp-clang", "esp-21.1.3_20260408", "esp-clang", "bin", "clang"),
        ]
        for pat in ("esp-clang/*/esp-clang/bin/clang*", "tools/esp-clang/*/esp-clang/bin/clang*"):
            cands += sorted(glob.glob(os.path.join(root, pat)))
    for c in cands:
        if c and os.path.isfile(c):
            return c
    raise BloodIRError(
        "找不到 esp-clang：请用 --clang 或环境变量 BLOOD_ESP_CLANG 指定 "
        "(espressif/tools 的 esp-clang/esp-21.1.3_20260408/esp-clang/bin/clang)")


def _is_known_intrinsic(name: str) -> bool:
    if name in KNOWN_INTRINSICS:
        return True
    return any(name.startswith(p) for p in KNOWN_INTRINSIC_PREFIXES)


# M7 已证实：std.Map 在 Xtensa 上存在代码生成缺陷（VM 正确、实板 lookup/contains/remove
# 失效，n>=500 时 trap 桥也无法恢复）⇒ 构建期门禁拒绝任何 std.Map 使用。
# 唯一豁免：探针包中用于 known-fail 回归跟踪的 map_probe 测试函数（符号含 .map_probe$），
# 以及 std.Map 库函数自身的 define/declare（被 map_probe 触达时生成）；其余任何函数块
# 引用 std.Map 一律拒绝（防止未来序列化/缓存/解析模块误用）。
STD_MAP_ALLOWED_FN_RE = re.compile(
    r"^blood\$(?:[^@]*\.map_probe\$|std\.(?:Map\.|MapKeyMatch_|map_))")
STD_MAP_LIB_DECL_RE = re.compile(r"^declare\b.*@blood\$std\.Map\.")


def _std_map_gate(ll: str, where: str) -> None:
    """构建期 std.Map 门禁（M8-1.5 审计补齐）：按 define 块扫描 std.Map 引用。"""
    hits: list[str] = []
    cur_fn: str | None = None
    cur_has = False

    def flush() -> None:
        nonlocal cur_has
        if cur_has:
            if cur_fn is None or not STD_MAP_ALLOWED_FN_RE.search(cur_fn):
                hits.append(cur_fn or "<outside-define>")
        cur_has = False

    for line in ll.splitlines():
        m = re.match(r"^define\s+.*@([^\s(]+)\(", line)
        if m:
            flush()
            cur_fn = m.group(1)
        elif line.startswith("}"):
            flush()
            cur_fn = None
        if "std.Map" in line:
            if cur_fn is None and STD_MAP_LIB_DECL_RE.match(line.strip()):
                continue  # 库函数声明本身允许（使用方在各自函数块里受检）
            cur_has = True
    flush()
    uniq = list(dict.fromkeys(hits))
    if uniq:
        raise BloodIRError(
            f"{where}: IR 门禁拒绝 std.Map 使用（Xtensa 代码生成缺陷 known-fail，"
            f"仅 map_probe 测试函数豁免）：" + ", ".join(uniq[:10]))


def validate_before(ll: str, where: str, is_rt: bool = False) -> None:
    """改写前门禁：未知 intrinsic / wasm 内存 / 异常属性组 / std.Map => 直接抛错。"""
    _std_map_gate(ll, where)
    bad: list[str] = []
    for m in re.finditer(r"@(llvm\.[A-Za-z0-9_.]+)\(", ll):
        name = m.group(1)
        if name in RT_ONLY_INTRINSICS:
            if not is_rt:
                bad.append(f"非 rt 分片出现 wasm 内存 intrinsic: {name}")
            continue
        if not _is_known_intrinsic(name):
            bad.append(f"未登记的 intrinsic: {name}")
    for m in re.finditer(r"^attributes #(\d+) = \{([^}]*)\}", ll, flags=re.M):
        num = int(m.group(1))
        if num > 1:
            bad.append(f"未知属性组 #={m.group(1)}: {m.group(2)[:80]}")
    for m in re.finditer(r"^(declare|define) [^\n]*\"target-features\"", ll, flags=re.M):
        bad.append("函数上出现内联 target-features 属性（未登记形态）")
    # 去重保序
    uniq = list(dict.fromkeys(bad))
    if uniq:
        raise BloodIRError(f"{where}: IR 门禁拒绝（{len(uniq)} 项）：\n  - " + "\n  - ".join(uniq[:20]))


def validate_after(ll: str, where: str, is_rt: bool = False) -> None:
    """改写后自检：不得残留任何已知会造成静默错误的形态。"""
    bad: list[str] = []
    if "thread_local" in ll:
        bad.append("残留 thread_local")
    if "llvm.threadlocal.address" in ll:
        bad.append("残留 llvm.threadlocal.address")
    if re.search(r"align (64|128)\b", ll):
        bad.append("残留 align 64/128")
    if "target-features" in ll or '"target-cpu"' in ll:
        bad.append("残留 wasm target-features/target-cpu")
    if "wasm-export-name" in ll:
        bad.append("残留 wasm-export-name")
    if not is_rt and "@llvm.wasm." in ll:
        bad.append("非 rt 分片残留 llvm.wasm.*")
    uniq = list(dict.fromkeys(bad))
    if uniq:
        raise BloodIRError(f"{where}: 改写后自检失败：" + "；".join(uniq[:10]))


TLS_CALL_RE = re.compile(
    r"^\s*(%[A-Za-z0-9_.$]+)\s*=\s*call ptr @llvm\.threadlocal\.address\.p0\(ptr (@[A-Za-z0-9_.$]+)\)\s*$")


def rewrite(ll: str, where: str = "<ir>", is_rt: bool = False) -> str:
    """按固定规则改写一个 Blood wasm32 IR 分片并做前后门禁。"""
    validate_before(ll, where, is_rt=is_rt)

    ll = re.sub(r'target datalayout = "[^"]*"', f'target datalayout = "{XT_DL}"', ll, count=1)
    ll = re.sub(r'target triple = "[^"]*"', f'target triple = "{XT_TRIPLE}"', ll, count=1)
    ll = ll.replace(' "wasm-export-name"="', ' "blood-export-name"="')

    # ── TLS 降级：thread_local 全局 + llvm.threadlocal.address -> 普通全局 ─────
    # 🔴 SSA 名是函数作用域（不同函数里 %var 含义不同）⇒ 必须逐函数替换。
    out_lines: list[str] = []
    cur_map: dict[str, str] = {}
    in_fn = False
    for line in ll.splitlines():
        if line.startswith("define "):
            in_fn = True
            cur_map = {}
            out_lines.append(line)
            continue
        if in_fn and line.startswith("}"):
            in_fn = False
            cur_map = {}
            out_lines.append(line)
            continue
        if in_fn:
            m = TLS_CALL_RE.match(line)
            if m:
                cur_map[m.group(1)] = m.group(2)
                continue
            for var, glob in cur_map.items():
                line = re.sub(r"(?<![A-Za-z0-9_.$%])" + re.escape(var) + r"(?![A-Za-z0-9_.$])",
                              glob, line)
        out_lines.append(line)
    ll = "\n".join(out_lines) + "\n"
    ll = ll.replace("thread_local global", "global")
    ll = re.sub(r"^declare [^\n]*@llvm\.threadlocal\.address[^\n]*\n", "", ll, flags=re.M)

    # ── define private -> internal（避开 Xtensa 后端 .L 改名）───────────────
    ll = ll.replace("define private ", "define internal ")

    # ── wasm 属性组：只保留 nounwind（#1 的 cold noreturn 等保留）────────────
    def _fix_attr(m: re.Match) -> str:
        if m.group(0).startswith("attributes #0"):
            return "attributes #0 = { nounwind }"
        return m.group(0)
    ll = re.sub(r"attributes #0 = \{[^}]*\}", _fix_attr, ll)
    # 历史写法兼容：把剩余的 target-features 属性组一律剥成 nounwind（若有）
    if "target-features" in ll:
        raise BloodIRError(f"{where}: 改写后仍有 target-features 属性组（未知形态）")

    # ── align 64/128 -> align 16（规避 Xtensa 后端栈重对齐 bug）─────────────
    ll = ll.replace("align 64", "align 16").replace("align 128", "align 16")

    # ── malloc 族 -> 8 字节对齐 C 垫片 ─────────────────────────────────────
    # 注意：rt.ll 里同名的 wasm 分配器定义（define ... @malloc）不在此处改名——
    # 那些定义由 rt_surgery 删除并以 declare 替代，避免与 C 垫片冲突。
    alloc_lines: list[str] = []
    for line in ll.splitlines():
        if not line.lstrip().startswith("define "):
            line = re.sub(r"@malloc\(", "@m1_blood_malloc8(", line)
            line = re.sub(r"@calloc\(", "@m1_blood_calloc8(", line)
            line = re.sub(r"@realloc\(", "@m1_blood_realloc8(", line)
            line = re.sub(r"@free\(", "@m1_blood_free8(", line)
        alloc_lines.append(line)
    ll = "\n".join(alloc_lines) + "\n"

    validate_after(ll, where, is_rt=is_rt)
    return ll


def compile_ll(ll_text: str, out_o: pathlib.Path, clang: str, opt: str | None = None) -> None:
    """改写后的 IR 文本 -> Xtensa 目标文件（-mtext-section-literals 解决 l32r 越界）。"""
    if opt is None:
        opt = os.environ.get("BLOOD_XT_OPT", "-O2")
    out_o.parent.mkdir(parents=True, exist_ok=True)
    src = out_o.with_suffix(".ll")
    src.write_text(ll_text, encoding="utf-8")
    cmd = [clang, "--target=xtensa-esp32s3-elf", opt, "-mtext-section-literals",
           "-ffunction-sections", "-fdata-sections", "-c", str(src), "-o", str(out_o)]
    cp = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if cp.returncode != 0:
        raise BloodIRError(
            f"esp-clang 编译失败 ({src.name}):\n{(cp.stderr or cp.stdout)[-3000:]}")


def main(argv: list[str]) -> int:
    args = [a for a in argv[1:] if not a.startswith("--")]
    clang_arg = None
    if "--clang" in argv:
        i = argv.index("--clang")
        clang_arg = argv[i + 1]
        args = [a for a in args if a != clang_arg]
    if len(args) < 2:
        print("usage: ir2xtensa.py <in.ll> <out.o> [--clang PATH]", file=sys.stderr)
        return 2
    src, out = pathlib.Path(args[0]), pathlib.Path(args[1])
    try:
        clang = find_clang(clang_arg)
        ll = rewrite(src.read_text(encoding="utf-8"), src.name, is_rt="rt" in src.name)
        compile_ll(ll, out, clang)
    except BloodIRError as e:
        print(f"[blood-ir] ERROR: {e}", file=sys.stderr)
        return 1
    print(f"OK {src.name} -> {out} ({out.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

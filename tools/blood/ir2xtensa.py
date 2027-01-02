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
  7. std.Map 控制掩码原语（std.ctrl_match16/ctrl_empty16/ctrl_deleted16）函数体 ->
     逐字节标量循环等价体（规避 esp-clang Xtensa 后端 `<16 x i8>` icmp 标量化
     lane↔字节映射错乱；见 docs/blood-map-defect-rca.md）

严格门禁（避免 Blood 升级后静默放行未知 IR）：
  - 只允许白名单内的 llvm.* intrinsic；出现未知 intrinsic 立即报错退出。
  - 只允许已知的属性组形态（#0 wasm 特征组已改写、#1 cold/noreturn）。
  - 未登记函数出现 `bitcast <N x i1> -> iK`（向量 i1 掩码）=> 报错（除显式登记的
    既有非 Map std 辅助函数）；已知 ctrl 原语形态/签名/哨兵不符 => 报错（未命中不放行）。
  - 改写后自检：不得残留 thread_local、llvm.threadlocal.address、align 64/128、
    target-features；非 rt 分片不得残留 llvm.wasm.*；不得残留未登记向量 i1 掩码。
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


# ── std.Map 控制掩码原语定向修补（2027-01，见 docs/blood-map-defect-rca.md）────
# esp-clang 21.1.3 Xtensa 后端把 `icmp eq <16 x i8>` 标量化展开为 i1 向量再
# `bitcast <16 x i1> -> i16` 时 lane↔字节映射错乱（Xtensa BR 布尔寄存器路径），
# 导致 std.Map 的 SWAR 控制字节原语输出掩码失真（VM 正确、实板 lookup/remove 失效）。
# 这里在 IR 层把这三个原语替换为逐字节标量循环等价体，并把产物形态纳入门禁：
#   - 已知原语必须命中预期形态并被替换，形态/签名不符 => 报错（不静默放行）；
#   - 任何其他函数出现 `bitcast <N x i1> -> iK`（int）形态 => 报错（除显式登记的既有
#     非 Map std 辅助函数，见 VECTOR_I1_KNOWN_EXEMPT）。
CTRL_FN_RE = re.compile(r"^blood\$std\.(ctrl_(?:match16|empty16|deleted16))(?:\$[0-9a-f]+)?$")
CTRL_EXPECT_PARAMS = {
    "ctrl_match16": ("ptr", "i8"),
    "ctrl_empty16": ("ptr",),
    "ctrl_deleted16": ("ptr",),
}
CTRL_EXPECT_SENTINEL = {"ctrl_empty16": "128", "ctrl_deleted16": "254"}

# 既有、不属于 std.Map 的 std 辅助函数（ascii/utf8 校验）也使用同类向量 i1 掩码形态。
# 它们不在本次 std.Map 修复范围（探针套件未调用），但绝不静默扩张：新增任何此类
# 函数/形态一律被门禁拒绝。跟踪项见 docs/blood-map-defect-rca.md 附录。
VECTOR_I1_KNOWN_EXEMPT_PREFIXES = (
    "blood$std.is_ascii_short$",
    "blood$std.bytes.find_non_ascii$",
    "blood$std.find_non_ascii_near$",
    "blood$std.kl_is_valid$",
    "blood$std.skip_ascii_ge64$",
    "blood$std.validate_utf8_nonascii$",
)
_VECTOR_I1_BITCAST_RE = re.compile(r"bitcast <\d+ x i1> [^\n]* to i\d+")


def _split_ir_params(params_str: str) -> list[tuple[str, str]] | None:
    """把 IR 形参列表拆成 (type, name)；括号内逗号不拆。失败返回 None。"""
    parts: list[str] = []
    depth = 0
    cur = ""
    for ch in params_str:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur)
            cur = ""
        else:
            cur += ch
    parts.append(cur)
    out: list[tuple[str, str]] = []
    for part in parts:
        toks = part.split()
        if len(toks) < 2 or not toks[-1].startswith("%"):
            return None
        out.append((toks[0], toks[-1]))
    return out


def _parse_define_header(line: str) -> tuple[str, list[tuple[str, str]]] | None:
    """解析 define 行 -> (函数名, [(type, %name)])。解析不了返回 None。"""
    if not line.startswith("define "):
        return None
    at = line.find("@")
    if at < 0:
        return None
    lp = line.find("(", at)
    if lp < 0:
        return None
    depth = 0
    rp = -1
    for q in range(lp, len(line)):
        if line[q] == "(":
            depth += 1
        elif line[q] == ")":
            depth -= 1
            if depth == 0:
                rp = q
                break
    if rp < 0:
        return None
    name = line[at + 1:lp]
    params = _split_ir_params(line[lp + 1:rp].strip())
    return (name, params) if params is not None else None


def _ctrl_scalar_body(kind: str, p_ctrl: str, p_needle: str | None) -> str:
    """生成与 VM 语义等价的标量循环函数体（lane i -> bit i）。"""
    if kind == "ctrl_match16":
        rhs = p_needle
    else:
        rhs = CTRL_EXPECT_SENTINEL[kind]
    return "\n".join([
        "entry:",
        "  br label %blood_map_loop",
        "blood_map_loop:",
        "  %blood_map_i = phi i32 [ 0, %entry ], [ %blood_map_i_next, %blood_map_loop ]",
        "  %blood_map_mask = phi i32 [ 0, %entry ], [ %blood_map_mask_next, %blood_map_loop ]",
        "  %blood_map_p = getelementptr inbounds i8, ptr " + p_ctrl + ", i32 %blood_map_i",
        "  %blood_map_c = load i8, ptr %blood_map_p, align 1",
        "  %blood_map_eq = icmp eq i8 %blood_map_c, " + rhs,
        "  %blood_map_z = zext i1 %blood_map_eq to i32",
        "  %blood_map_b = shl i32 %blood_map_z, %blood_map_i",
        "  %blood_map_mask_next = or i32 %blood_map_mask, %blood_map_b",
        "  %blood_map_i_next = add nuw i32 %blood_map_i, 1",
        "  %blood_map_done = icmp eq i32 %blood_map_i_next, 16",
        "  br i1 %blood_map_done, label %blood_map_done_bb, label %blood_map_loop",
        "blood_map_done_bb:",
        "  ret i32 %blood_map_mask_next",
        "}",
    ])


def _match_ctrl_define(header: str, body: str) -> tuple[str, str, str | None] | None:
    """校验一个 define 头+体是否为待替换的 ctrl 原语形态。

    返回 (kind, ctrl_param, needle_param) 或 None（不是 ctrl 原语名）。形态不符抛错。
    """
    parsed = _parse_define_header(header)
    if parsed is None:
        return None
    name, params = parsed
    m = CTRL_FN_RE.match(name)
    if not m:
        return None
    kind = m.group(1)
    expect = CTRL_EXPECT_PARAMS[kind]
    got = tuple(t for t, _ in params)
    if got != expect:
        raise BloodIRError(
            f"std.Map 控制原语 {name} 签名不符（期望 {expect}，实际 {got}）→ 定向改写未命中，拒绝放行")
    p_ctrl = params[0][1]
    p_needle = params[1][1] if kind == "ctrl_match16" else None
    # 必须仍是「<16 x i8> 向量 icmp + bitcast <16 x i1> -> i16」形态
    if ("icmp eq <16 x i8>" not in body or "bitcast <16 x i1>" not in body
            or "trunc <16 x i8>" not in body):
        raise BloodIRError(
            f"std.Map 控制原语 {name} 函数体未命中已知缺陷形态（期望 <16 x i8> icmp + "
            f"trunc + bitcast <16 x i1>）→ 拒绝静默放行，请重新审计 IR")
    if kind == "ctrl_match16":
        if ("store i8 " + str(p_needle)) not in body:
            raise BloodIRError(f"std.Map 控制原语 {name} 未使用预期 needle 形参 {p_needle}")
    else:
        sent = CTRL_EXPECT_SENTINEL[kind]
        if ("insertelement <16 x i8> poison, i8 " + sent + ",") not in body:
            raise BloodIRError(
                f"std.Map 控制原语 {name} 哨兵值不是预期的 {sent}（{kind} 语义可能已变更）")
    return kind, p_ctrl, p_needle


def rewrite_ctrl16(ll: str, where: str) -> tuple[str, list[str]]:
    """把所有 std.Map 控制掩码原语 define 体替换为标量循环等价体。

    返回 (新 IR, 被替换函数名列表)。任何 ctrl 原语形态不符 => 抛 BloodIRError。
    """
    lines = ll.splitlines()
    out: list[str] = []
    replaced: list[str] = []
    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        if not line.startswith("define "):
            out.append(line)
            i += 1
            continue
        # 收集整个函数块（到顶格 "}"）
        j = i
        while j < n and lines[j] != "}":
            j += 1
        if j >= n:
            raise BloodIRError(f"{where}: define 块未闭合（{line[:60]}）")
        block = lines[i:j + 1]
        header = block[0]
        body = "\n".join(block[1:-1])
        parsed = _match_ctrl_define(header, body)
        if parsed is None:
            out.extend(block)
        else:
            kind, p_ctrl, p_needle = parsed
            out.append(header)
            out.append(_ctrl_scalar_body(kind, p_ctrl, p_needle))
            fname = _parse_define_header(header)[0]  # type: ignore[index]
            replaced.append(fname)
        i = j + 1
    return "\n".join(out) + "\n", replaced


def _vector_i1_gate(ll: str, where: str, after_rewrite: bool = False) -> None:
    """fail-closed 门禁：除已改写/显式豁免外，任何函数不得含 bitcast <N x i1> -> iK。"""
    hits: list[str] = []
    cur: str | None = None
    cur_body: list[str] = []

    def flush() -> None:
        if cur is None:
            return
        m = CTRL_FN_RE.match(cur)
        if m and not after_rewrite:
            return  # 待定向改写（rewrite_ctrl16 会校验形态并替换）
        body = "\n".join(cur_body)
        if _VECTOR_I1_BITCAST_RE.search(body):
            if cur.startswith(VECTOR_I1_KNOWN_EXEMPT_PREFIXES):
                return
            hits.append(cur)

    for line in ll.splitlines():
        if line.startswith("define "):
            flush()
            parsed = _parse_define_header(line)
            cur = parsed[0] if parsed else None
            cur_body = []
        elif line.startswith("}"):
            flush()
            cur = None
            cur_body = []
        elif cur is not None:
            cur_body.append(line)
    flush()
    uniq = list(dict.fromkeys(hits))
    if uniq:
        raise BloodIRError(
            f"{where}: IR 门禁拒绝（未登记的向量 i1 掩码形态，Xtensa 后端缺陷 known-risk）："
            + ", ".join(uniq[:10]))


def std_map_rewrite_stats(ll: str) -> dict[str, int]:
    """返回本分片里 std.Map 控制原语 define 的数量（用于构建期命中校验）。"""
    stats: dict[str, int] = {}
    for m in re.finditer(r"^define [^\n]*@([^\s(]+)\(", ll, flags=re.M):
        name = m.group(1)
        cm = CTRL_FN_RE.match(name)
        if cm:
            stats[cm.group(1)] = stats.get(cm.group(1), 0) + 1
    return stats


def validate_before(ll: str, where: str, is_rt: bool = False) -> None:
    """改写前门禁：未知 intrinsic / wasm 内存 / 异常属性组 / 未登记向量 i1 形态 => 直接抛错。"""
    _vector_i1_gate(ll, where)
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
    # 定向改写后不得残留任何未登记的向量 i1 掩码形态（含 ctrl 原语未替换成功的情况）
    _vector_i1_gate(ll, where, after_rewrite=True)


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

    # ── std.Map 控制掩码原语：定向标量改写（Xtensa 后端向量 i1 缺陷）──────────
    ll, _replaced = rewrite_ctrl16(ll, where)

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

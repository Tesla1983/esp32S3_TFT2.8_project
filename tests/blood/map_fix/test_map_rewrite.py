#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""std.Map Xtensa 修复回归测试（无第三方依赖，本地/CI 通用）。

覆盖：
  1. 基准对账   rewrite(ir/ctrl_pre.ll) 必须逐字节等于 ir/ctrl_post.ll（golden）。
  2. 形态断言   改写产物不得残留向量 icmp / bitcast <N x i1>；三类原语哨兵与循环语义正确。
  3. 门禁负例   未知函数的向量 i1 形态、签名不符、哨兵变更、函数体形态未命中 => 必须报错。
  4. 主机语义   （可选，需要主机 clang/gcc/cc）把改前/改后 IR 片段编译到主机并穷举对拍：
                ctrl_match16 全 256 needle × 16 lane 单点匹配 + 全同匹配 + 随机 100k 组；
                ctrl_empty16(0x80)/ctrl_deleted16(0xFE) 与 C 参照对拍。改前必须同样通过
                （证明原 IR 语义正确、缺陷只在 Xtensa 后端）。
  5. Xtensa 编译与反汇编（可选，需要 esp-clang；有 objdump 时再查反汇编）：
                -O0/-O1/-O2 均可编译且产物不含 Xtensa 布尔寄存器指令 rsr.br/wsr.br
                （修复前 ctrl 原语的错译正是走 BR 寄存器路径）。

用法：
    python tests/blood/map_fix/test_map_rewrite.py [--require-host] [--require-xtensa]
        [--host-cc PATH] [--esp-clang PATH] [--xtensa-objdump PATH]
退出码 0 = 全部执行到的检查通过（缺失可选工具时打印 SKIP，除非显式 require）。
"""
from __future__ import annotations

import argparse
import glob
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tools" / "blood"))
import ir2xtensa as ix  # noqa: E402

PRE_PATH = HERE / "ir" / "ctrl_pre.ll"
POST_PATH = HERE / "ir" / "ctrl_post.ll"

_section_fail: list[str] = []


def _fail(section: str, msg: str) -> None:
    _section_fail.append(f"{section}: {msg}")
    print(f"[FAIL] {section}: {msg}")


def _ok(section: str, msg: str) -> None:
    print(f"[ OK ] {section}: {msg}")


def _read_ll(p: pathlib.Path) -> str:
    return p.read_text(encoding="utf-8").replace("\r\n", "\n")


# ── 1+2. 基准对账与形态断言 ──────────────────────────────────────────────────
def test_golden_and_shape(pre: str, post: str) -> None:
    got = ix.rewrite(pre, "ctrl_pre.ll")
    if got != post:
        # 输出头部几行差异便于定位
        gl, pl = got.splitlines(), post.splitlines()
        diff_at = next((i for i, (a, b) in enumerate(zip(gl, pl)) if a != b), min(len(gl), len(pl)))
        _fail("golden", f"rewrite(ctrl_pre.ll) != ctrl_post.ll（首个差异行 {diff_at + 1}）")
    else:
        _ok("golden", "rewrite(ctrl_pre.ll) == ctrl_post.ll")
    stats = ix.std_map_rewrite_stats(pre)
    if stats != {"ctrl_deleted16": 1, "ctrl_empty16": 1, "ctrl_match16": 1}:
        _fail("shape", f"std_map_rewrite_stats(pre) 不符: {stats}")
    else:
        _ok("shape", "pre 命中三类控制原语各 1 个 define")
    if re.search(r"icmp \w+ <16 x i8>", post) or "trunc <16 x i8>" in post:
        _fail("shape", "post 仍残留 <16 x i8> 向量 icmp/trunc")
    if "bitcast <16 x i1>" in post:
        _fail("shape", "post 仍残留 bitcast <16 x i1>")
    for kind, sentinel, decl in (
        ("ctrl_empty16", "128", "icmp eq i8 %blood_map_c, 128"),
        ("ctrl_deleted16", "254", "icmp eq i8 %blood_map_c, 254"),
        ("ctrl_match16", None, "icmp eq i8 %blood_map_c, %arg_1"),
    ):
        if decl not in post:
            _fail("shape", f"{kind} 缺少标量比较语义 `{decl}`")
    if post.count("blood_map_loop:") != 3:
        _fail("shape", f"post 标量循环块数量 != 3（实际 {post.count('blood_map_loop:')}）")
    if not _section_fail:
        _ok("shape", "post 无向量残留；三原语哨兵/标量循环形态正确")


# ── 3. 门禁负例 ─────────────────────────────────────────────────────────────
def _expect_reject(section: str, ir: str, needle: str, where: str = "neg.ll") -> None:
    try:
        ix.rewrite(ir, where)
    except ix.BloodIRError as e:
        if needle in str(e):
            _ok(section, f"拒绝（{str(e).splitlines()[0][:96]}）")
        else:
            _fail(section, f"被拒绝但理由不符（期望含“{needle}”）：{e}")
        return
    _fail(section, "本应被门禁拒绝却通过（静默放行）")


def _replace_fn_body(ll: str, fn_prefix: str, new_body: str) -> str:
    """把名字以 fn_prefix 开头的 define 块函数体替换为 new_body（保留 define 头行）。"""
    lines = ll.split("\n")
    out: list[str] = []
    i = 0
    while i < len(lines):
        if lines[i].startswith("define ") and fn_prefix in lines[i]:
            j = i
            while lines[j] != "}":
                j += 1
            out.append(lines[i])
            out.append(new_body)
            out.append("}")
            i = j + 1
        else:
            out.append(lines[i])
            i += 1
    return "\n".join(out)


def test_negative_gates(pre: str) -> None:
    # a) 未知函数名携带同一向量模式 => 拒绝（防止缺陷模式换个函数名静默漏网）
    unknown = re.sub(r"@blood\$std\.ctrl_match16\$[0-9a-f]+",
                     "@blood$m1_probe_user_vec$0123abcd", pre)
    _expect_reject("gate:unknown_vector_i1", unknown, "IR 门禁拒绝")

    # b) 签名不符（i64 取代 i8 needle）
    bad_sig = pre.replace(
        "@blood$std.ctrl_match16$ef1e3600dc1bffdd0384a61ce27d6252(ptr noalias nonnull readonly nocapture align 16 dereferenceable(16) %arg_0, i8 noundef %arg_1)",
        "@blood$std.ctrl_match16$ef1e3600dc1bffdd0384a61ce27d6252(ptr noalias nonnull readonly nocapture align 16 dereferenceable(16) %arg_0, i64 noundef %arg_1)")
    if bad_sig == pre:
        _fail("gate:bad_signature", "测试构造失败（未找到目标 define 头）")
    else:
        _expect_reject("gate:bad_signature", bad_sig, "签名不符")

    # c) 哨兵值变更（ctrl_empty16 128 -> 127）
    bad_sentinel = pre.replace(
        "insertelement <16 x i8> poison, i8 128, i32 0",
        "insertelement <16 x i8> poison, i8 127, i32 0")
    if bad_sentinel == pre:
        _fail("gate:bad_sentinel", "测试构造失败（未找到 128 哨兵）")
    else:
        _expect_reject("gate:bad_sentinel", bad_sentinel, "哨兵值")

    # d) 函数体形态未命中（ctrl_match16 不再是向量掩码体 => 不得静默放行）
    no_shape = _replace_fn_body(pre, "blood$std.ctrl_match16$",
                                "entry:\n  ret i32 0")
    _expect_reject("gate:body_shape", no_shape, "未命中已知缺陷形态")

    # e) POST 状态再走一次 rewrite：ctrl 原语已标量化，不再命中形态 => 必须报错（防二次改写静默漂移）
    _expect_reject("gate:double_rewrite", ix.rewrite(pre, "ctrl_pre.ll"), "未命中已知缺陷形态")


# ── 4. 主机语义（可选） ──────────────────────────────────────────────────────
HOST_HARNESS_C = r"""
#include <stdint.h>
#include <stdio.h>

extern uint32_t mapfix_ctrl_match16(const uint8_t *ctrl, uint8_t needle);
extern uint32_t mapfix_ctrl_empty16(const uint8_t *ctrl);
extern uint32_t mapfix_ctrl_deleted16(const uint8_t *ctrl);

static uint32_t ref_byte16(const uint8_t *c, uint8_t v)
{
    uint32_t m = 0;
    for (unsigned i = 0; i < 16; i++)
        if (c[i] == v) m |= (uint32_t)1u << i;
    return m;
}

static uint64_t s_state = 0x9E3779B97F4A7C15ull;
static uint32_t next32(void)
{
    s_state ^= s_state << 13;
    s_state ^= s_state >> 7;
    s_state ^= s_state << 17;
    return (uint32_t)(s_state >> 32);
}

int main(void)
{
    long checks = 0;
    uint8_t c[16];
    /* 1) 穷举单点匹配：256 needle x 16 lane */
    for (unsigned n = 0; n < 256; n++) {
        for (int pos = 0; pos < 16; pos++) {
            for (int i = 0; i < 16; i++) c[i] = (uint8_t)(n ^ 0x5Au);
            c[pos] = (uint8_t)n;
            uint32_t got = mapfix_ctrl_match16(c, (uint8_t)n);
            uint32_t exp = (uint32_t)1u << pos;
            if (got != exp) {
                printf("FAIL match16 single n=%u pos=%d got=0x%04x exp=0x%04x\n", n, pos, got, exp);
                return 1;
            }
            checks++;
        }
        /* 全同匹配 */
        for (int i = 0; i < 16; i++) c[i] = (uint8_t)n;
        if (mapfix_ctrl_match16(c, (uint8_t)n) != 0xFFFFu) {
            printf("FAIL match16 all n=%u\n", n);
            return 1;
        }
        checks++;
    }
    /* 2) 随机对拍（含哨兵字节 0x80/0xFE 混入） */
    for (long t = 0; t < 100000; t++) {
        for (int i = 0; i < 16; i++) {
            c[i] = (uint8_t)next32();
            if (i & 1) c[i] = (i & 2) ? 0x80u : 0xFEu;
        }
        uint8_t needle = (uint8_t)next32();
        if (mapfix_ctrl_match16(c, needle) != ref_byte16(c, needle)) {
            printf("FAIL match16 random t=%ld\n", t);
            return 1;
        }
        if (mapfix_ctrl_empty16(c) != ref_byte16(c, 0x80u)) {
            printf("FAIL empty16 random t=%ld\n", t);
            return 1;
        }
        if (mapfix_ctrl_deleted16(c) != ref_byte16(c, 0xFEu)) {
            printf("FAIL deleted16 random t=%ld\n", t);
            return 1;
        }
        checks += 3;
    }
    printf("HOST SEMANTIC PASS checks=%ld\n", checks);
    return 0;
}
"""


def _host_transport(ll: str) -> str:
    """把 Xtensa 片段转成主机可编译形态：只动目标行/属性组/调用约定/符号名，不动语义。"""
    out = re.sub(r'^target datalayout = "[^"]*"\n', "", ll, flags=re.M)
    out = re.sub(r'^target triple = "[^"]*"\n', "", out, flags=re.M)
    out = re.sub(r"^attributes #0 = \{[^}]*\}", "attributes #0 = { nounwind }", out, flags=re.M)
    out = re.sub(r"@blood\$std\.ctrl_match16\$[0-9a-f]+", "@mapfix_ctrl_match16", out)
    out = re.sub(r"@blood\$std\.ctrl_empty16\$[0-9a-f]+", "@mapfix_ctrl_empty16", out)
    out = re.sub(r"@blood\$std\.ctrl_deleted16\$[0-9a-f]+", "@mapfix_ctrl_deleted16", out)
    out = out.replace("define hidden fastcc ", "define ")
    out = out.replace("define available_externally fastcc ", "define ")
    out = out.replace(" fastcc ", " ")
    out = out.replace(" alwaysinline", "")
    out = out.replace("hidden ", "")
    return out


def _is_clang_like(cc: str) -> bool:
    """主机语义对拍需要能编译 LLVM IR (.ll) 的 clang；gcc/cc 不行（容器里常有 gcc）。"""
    try:
        cp = subprocess.run([cc, "--version"], capture_output=True, text=True,
                            errors="replace", timeout=20)
    except (OSError, subprocess.SubprocessError):
        return False
    return cp.returncode == 0 and "clang" in ((cp.stdout or "") + (cp.stderr or "")).lower()


def _find_host_cc(explicit: str | None) -> str | None:
    cands = []
    if explicit:
        cands.append(explicit)
    if os.environ.get("MAPFIX_HOST_CC"):
        cands.append(os.environ["MAPFIX_HOST_CC"])
    for name in ("clang", "cc", "gcc"):
        w = shutil.which(name)
        if w:
            cands.append(w)
    for c in cands:
        if c and os.path.isfile(c) and _is_clang_like(c):
            return c
    return None


def test_host_semantics(pre: str, post: str, cc: str | None, require: bool) -> None:
    if cc is None:
        msg = "未找到可编译 LLVM IR 的主机 clang（gcc/cc 不支持 .ll），跳过主机语义对拍"
        if require:
            _fail("host-semantic", msg + "（--require-host）")
        else:
            print(f"[SKIP] host-semantic: {msg}")
        return
    with tempfile.TemporaryDirectory(prefix="mapfix_host_") as td:
        tdp = pathlib.Path(td)
        (tdp / "harness.c").write_text(HOST_HARNESS_C, encoding="utf-8")
        for tag, ll in (("pre", pre), ("post", post)):
            (tdp / f"{tag}.ll").write_text(_host_transport(ll), encoding="utf-8")
            exe = tdp / f"harness_{tag}"
            cmd = [cc, "-O2", "-w", "-o", str(exe), str(tdp / "harness.c"), str(tdp / f"{tag}.ll")]
            cp = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
            if cp.returncode != 0:
                _fail("host-semantic", f"{tag} 编译失败：\n{(cp.stdout + cp.stderr)[-1500:]}")
                return
            rp = subprocess.run([str(exe)], capture_output=True, text=True, errors="replace")
            out = (rp.stdout or "") + (rp.stderr or "")
            if rp.returncode != 0 or "HOST SEMANTIC PASS" not in out:
                _fail("host-semantic", f"{tag} 对拍失败：{out.strip().splitlines()[-6:]}")
                return
            _ok("host-semantic", f"{tag}: {out.strip().splitlines()[-1]}")


# ── 5. Xtensa 编译与反汇编（可选） ───────────────────────────────────────────
def _find_objdump(explicit: str | None) -> str | None:
    cands = []
    if explicit:
        cands.append(explicit)
    if os.environ.get("XTENSA_OBJDUMP"):
        cands.append(os.environ["XTENSA_OBJDUMP"])
    w = shutil.which("xtensa-esp32s3-elf-objdump")
    if w:
        cands.append(w)
    roots = [os.environ.get("IDF_TOOLS_PATH", ""), r"C:\Espressif\tools", "/opt/esp", "/opt/esp/tools"]
    for root in roots:
        if not root:
            continue
        cands += sorted(glob.glob(os.path.join(root, "xtensa-esp-elf", "*", "xtensa-esp-elf", "bin",
                                               "xtensa-esp32s3-elf-objdump*")))
        cands += sorted(glob.glob(os.path.join(root, "tools", "xtensa-esp-elf", "*", "xtensa-esp-elf", "bin",
                                               "xtensa-esp32s3-elf-objdump*")))
    for c in cands:
        if c and os.path.isfile(c):
            return c
    return None


def test_xtensa(post: str, clang_arg: str | None, objdump_arg: str | None, require: bool) -> None:
    clang = None
    try:
        clang = ix.find_clang(clang_arg)
    except ix.BloodIRError:
        msg = "未找到 esp-clang，跳过 Xtensa 编译/反汇编检查"
        if require:
            _fail("xtensa", msg + "（--require-xtensa）")
        else:
            print(f"[SKIP] xtensa: {msg}")
        return
    objdump = _find_objdump(objdump_arg)
    if require and objdump is None:
        _fail("xtensa", "未找到 xtensa-esp32s3-elf-objdump（--require-xtensa）")
        return
    with tempfile.TemporaryDirectory(prefix="mapfix_xt_") as td:
        tdp = pathlib.Path(td)
        for opt in ("-O0", "-O1", "-O2"):
            obj = tdp / f"ctrl{opt}.o"
            try:
                ix.compile_ll(post, obj, clang, opt=opt)
            except ix.BloodIRError as e:
                _fail("xtensa", f"esp-clang {opt} 编译失败：{e}")
                return
            if objdump:
                dp = subprocess.run([objdump, "-d", str(obj)], capture_output=True, text=True, errors="replace")
                dis = dp.stdout or ""
                if dp.returncode != 0:
                    _fail("xtensa", f"objdump 失败：{dp.stderr[:400]}")
                    return
                n_br = len(re.findall(r"\b[wr]sr\.br\b", dis))
                tp = subprocess.run([objdump, "-t", str(obj)], capture_output=True, text=True, errors="replace")
                syms = tp.stdout or ""
                if n_br != 0:
                    _fail("xtensa", f"{opt}: 反汇编仍含布尔寄存器指令 rsr.br/wsr.br ×{n_br}（应走标量路径）")
                    return
                for kind in ("ctrl_match16", "ctrl_empty16", "ctrl_deleted16"):
                    if kind not in syms:
                        _fail("xtensa", f"{opt}: 符号表缺少 {kind}")
                        return
                _ok("xtensa", f"{opt}: 编译通过，无 rsr.br/wsr.br，三类原语符号在")
            else:
                _ok("xtensa", f"{opt}: 编译通过（无 objdump，跳过反汇编检查）")
            if not objdump:
                break


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="std.Map IR 修复回归测试")
    ap.add_argument("--require-host", action="store_true", help="要求主机语义对拍必须执行")
    ap.add_argument("--require-xtensa", action="store_true", help="要求 Xtensa 编译/反汇编检查必须执行")
    ap.add_argument("--host-cc", default=None)
    ap.add_argument("--esp-clang", default=None)
    ap.add_argument("--xtensa-objdump", default=None)
    args = ap.parse_args(argv)

    pre = _read_ll(PRE_PATH)
    post = _read_ll(POST_PATH)

    test_golden_and_shape(pre, post)
    test_negative_gates(pre)
    cc = _find_host_cc(args.host_cc)
    test_host_semantics(pre, post, cc, args.require_host)
    test_xtensa(post, args.esp_clang, args.xtensa_objdump, args.require_xtensa)

    if _section_fail:
        print(f"\nMAP_FIX_TEST: FAIL ({len(_section_fail)} 项)")
        for f in _section_fail:
            print("  -", f)
        return 1
    print("\nMAP_FIX_TEST: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())

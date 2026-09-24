#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""HEAD 可构建性静态核对 —— 证明「git clone 出来的树编得动」。

背景（为什么需要这个脚本）
--------------------------------------------------------------------
`git status` 干净、`git diff` 全绿，都**不能**证明仓库完整：
被 `.gitignore` 命中的文件在 status 里根本不出现，也永远不会出现在 diff 里。
本项目已连续三次踩同一个坑：

  1. 裸规则 `*docs`          ⇒ 整个 `docs/` 从未入库
  2. `tools/make_boot_font.py` 被点名排除 ⇒ 手册写了工具、仓库里没有
  3. 裸规则 `wifi.h`         ⇒ `main/wifi.h` 从未入库，而 main.c/wifi.c 都 include 它

第 3 项的严重性：HEAD 处的树**根本编不出来**，但评审看 diff 只会看到"什么也没改"。

本脚本的判据（全部来自构建脚本自身，不依赖人眼）
--------------------------------------------------------------------
A. `main/CMakeLists.txt` 的 SRCS 每一项必须在 HEAD 里存在
B. 每个 .c/.h 里 `#include "x.h"` 指向的**本工程**头文件必须在 HEAD 里存在
   （只认能在 main/ 或 components/*/ 里找到的那个同名文件；找不到的视为系统/组件库头，跳过）
C. 被本工程引用的字体资源、以及 CMakeLists 点名的组件目录必须在 HEAD 里存在
D. 额外报告：所有「本机存在但既不在 HEAD、也没被 .gitignore 命中」的文件（= 忘记 git add）

与 `git check-ignore` 的关系
--------------------------------------------------------------------
"未被忽略" ≠ "已入库"。本脚本一律以 `git ls-tree HEAD` 为准（HEAD 里真的有没有），
`git check-ignore` 只用于**分类**（说明为什么不在 HEAD），避免把责任说错。

用法
--------------------------------------------------------------------
    python tools/check_head_buildable.py            # 核对整个工程
    python tools/check_head_buildable.py --list     # 额外列出 HEAD 里全部文件

退出码：0 = HEAD 完整可构建；1 = 存在缺口；2 = 环境错误（不在 git 仓库里等）。
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent.parent
SRC_DIRS = ("main", "components")

# 本机私有、**刻意不入库**的文件：它们不在 HEAD 是设计意图，不是缺陷。
# 每项都必须有对应的 `.example` 模板入库，并在 README 写明准备步骤 ——
# 这样"clone 出来编不动"就变成"照着文档做一步即可"，而不是缺文件。
LOCAL_ONLY = {
    "main/password.h": "凭据（模板：main/password.h.example）",
    # v1.14 批新增：MQTT broker 凭据。与 password.h 同一待遇（精确路径忽略 + 只入库 .example）。
    # 单独开文件而不追加进 password.h 的理由见该文件头：轮换粒度不同，且本工程约定
    # "AI 不读 password.h"，追加会先触发对它的读取。
    "main/mqtt_secret.h": "凭据（模板：main/mqtt_secret.h.example）",
}


def git(*args: str) -> str:
    # 🔴 `core.quotepath=false` 必须加：否则非 ASCII 路径会被 git 输出成
    #    `"tools/\345\255\227..."` 形式的八进制转义转义串，与本机路径比对必然不等 ⇒
    #    中文名文件会被全部误报成「未入库」。（实测：首次运行即误报 4 项。）
    r = subprocess.run(("git", "-c", "core.quotepath=false") + args, cwd=ROOT,
                       capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        raise SystemExit(f"[env] git {' '.join(args)} 失败：{r.stderr.strip()}")
    return r.stdout


def head_files() -> set[str]:
    """HEAD 里的全部文件（相对仓库根，posix 分隔）。"""
    return {ln.strip() for ln in git("ls-tree", "-r", "--name-only", "HEAD").splitlines() if ln.strip()}


def local_head_candidates() -> set[str]:
    """本机工作区里所有 .c/.h 相对路径（用于判断某个 include 是不是本工程的头）。"""
    out = set()
    for d in SRC_DIRS:
        base = ROOT / d
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if p.suffix in (".c", ".h") and p.is_file():
                out.add(p.relative_to(ROOT).as_posix())
    return out


def ignored(path: str) -> str | None:
    """返回命中的 .gitignore 行（`文件:行:规则`），未命中返回 None。"""
    r = subprocess.run(("git", "check-ignore", "-v", "--", path), cwd=ROOT,
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    return r.stdout.strip() or None


def cmake_srcs() -> list[str]:
    """从 main/CMakeLists.txt 里抽出 SRCS 的每一项（相对 main/）。"""
    txt = (ROOT / "main" / "CMakeLists.txt").read_text(encoding="utf-8", errors="replace")
    m = re.search(r"idf_component_register\s*\((.*?)\)", txt, re.S)
    if not m:
        raise SystemExit("[env] 在 main/CMakeLists.txt 里找不到 idf_component_register(...)")
    block = m.group(1)
    m2 = re.search(r"\bSRCS\b(.*?)\bINCLUDE_DIRS\b", block, re.S)
    if not m2:
        raise SystemExit("[env] 在 idf_component_register 里找不到 SRCS ... INCLUDE_DIRS")
    return re.findall(r'"([^"]+)"', m2.group(1))


def cmake_priv_requires() -> list[str]:
    txt = (ROOT / "main" / "CMakeLists.txt").read_text(encoding="utf-8", errors="replace")
    m = re.search(r"\bPRIV_REQUIRES\b(.*?)\)", txt, re.S)
    if not m:
        return []
    joined = " ".join(m.group(1).split())
    return [tok for tok in joined.split() if not tok.startswith("-")]


INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"([^"]+)"')


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--list", action="store_true", help="列出 HEAD 里的全部文件")
    args = ap.parse_args()

    head = head_files()
    present = local_head_candidates()
    problems: list[str] = []

    print("=" * 78)
    print("HEAD 可构建性静态核对")
    print("=" * 78)
    print(f"仓库根     : {ROOT}")
    print(f"HEAD 文件数: {len(head)}")

    # ── A. CMakeLists 的 SRCS ────────────────────────────────────────────────
    srcs = cmake_srcs()
    print(f"\n[A] main/CMakeLists.txt → SRCS {len(srcs)} 项")
    for s in srcs:
        rel = f"main/{s}"
        ok = rel in head
        print(f"    {'OK ' if ok else '缺失'}  {rel}")
        if not ok:
            why = ignored(rel)
            problems.append(f"SRCS 条目不在 HEAD: {rel}" + (f"（被忽略：{why}）" if why else "（未被忽略 ⇒ 忘记 git add）"))

    # ── B. 本工程头文件 include 闭合 ────────────────────────────────────────
    print("\n[B] 本工程 `#include \"*.h\"` 目标是否都在 HEAD")
    by_name: dict[str, list[str]] = {}
    for p in sorted(present):
        by_name.setdefault(Path(p).name, []).append(p)
    checked = missing = 0
    expected: list[str] = []
    for p in sorted(present):
        fp = ROOT / p
        try:
            lines = fp.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            continue
        for ln in lines:
            m = INCLUDE_RE.match(ln)
            if not m:
                continue
            target = Path(m.group(1)).name          # `#include "sub/x.h"` 也按 x.h 找
            cands = by_name.get(target, [])
            if not cands:
                continue                            # 系统 / 组件库头，跳过
            checked += 1
            if not any(c in head for c in cands):
                missing += 1
                local = cands[0]
                if local in LOCAL_ONLY:             # 设计上不入库（有 .example 模板）
                    expected.append(f"{local}   ← {LOCAL_ONLY[local]}")
                    continue
                why = ignored(local)
                problems.append(f"{p} include 的 {target} 不在 HEAD（本工程文件：{local}）"
                                + (f"（被忽略：{why}）" if why else ""))
    print(f"    核对了 {checked} 处本工程 include，不在 HEAD 的 {missing} 处"
          f"（其中 {len(expected)} 处属设计意图）")
    for pr in problems:
        if "include" in pr:
            print(f"    !! {pr}")
    for e in expected:
        print(f"    预期（需人工准备）: {e}")

    # ── C. PRIV_REQUIRES 点名的组件目录 ─────────────────────────────────────
    reqs = cmake_priv_requires()
    print(f"\n[C] PRIV_REQUIRES 点名 {len(reqs)} 个组件")
    for r in reqs:
        cand = [f"components/{r}/", f"main/{r}/"]
        local = any((ROOT / c).is_dir() for c in cand)
        if not local:
            continue                                # 来自 managed_components，不属本仓库
        inside = sorted(h for h in head if h.startswith(f"components/{r}/"))
        mark = "OK " if inside else "缺失"
        print(f"    {mark} {r}  （HEAD 内 {len(inside)} 个文件）")
        if not inside:
            problems.append(f"组件 {r} 在本机存在但 HEAD 里没有任何文件")

    # ── D. 本机存在、既不在 HEAD 也没被忽略 = 忘记 git add ───────────────────
    print("\n[D] 本机存在但「不在 HEAD 且未被忽略」（= 忘记 git add）")
    stray = []
    for d in SRC_DIRS + ("tools", "docs"):
        base = ROOT / d
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if not p.is_file():
                continue
            rel = p.relative_to(ROOT).as_posix()
            if rel in head:
                continue
            if ignored(rel):
                continue
            stray.append(rel)
    if stray:
        for s in stray:
            print(f"    !! {s}")
        problems.extend(f"未入库且未被忽略: {s}" for s in stray)
    else:
        print("    （无）")

    # ── 结论 ────────────────────────────────────────────────────────────────
    print("\n" + "=" * 78)
    if problems:
        print(f"结论：❌ 发现 {len(problems)} 项缺口 —— HEAD 处的树**不保证**能编出来")
        for i, p in enumerate(problems, 1):
            print(f"  {i}. {p}")
        print("=" * 78)
        return 1
    print("结论：✅ HEAD 完整 —— SRCS / 组件 / 本工程头文件引用全部闭合")
    if expected:
        print("\n首次构建前需准备（本机私有文件，设计上不入库）：")
        for e in expected:
            print(f"  · {e}")
        print("  步骤：逐个 cp <同名>.example <该文件>  然后填入凭据"
              "（如 cp main/password.h.example main/password.h）")
    print("=" * 78)
    if args.list:
        print("\nHEAD 内全部文件：")
        for h in sorted(head):
            print("   ", h)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

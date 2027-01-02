#!/usr/bin/env python3
"""启用本仓库受控 Git 钩子（每次 commit 自动跑 --selftest）。

用法：
  python tools/install_hooks.py          # 设置 core.hooksPath=tools/git-hooks
  python tools/install_hooks.py --check  # 仅检查是否已启用（返回非零表示未启用）
"""
import argparse
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
HOOKS = ROOT / "tools" / "git-hooks"
EXPECTED = "tools/git-hooks"


def git(*args: str) -> str:
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()
    current = git("config", "--local", "--get", "core.hooksPath") if subprocess.run(
        ["git", "config", "--local", "--get", "core.hooksPath"], cwd=ROOT,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0 else ""
    if args.check:
        ok = current == EXPECTED and (HOOKS / "pre-commit").is_file()
        print(f"GIT_HOOKS: {'OK' if ok else 'NOT INSTALLED'} (core.hooksPath={current!r})")
        return 0 if ok else 1
    if not (HOOKS / "pre-commit").is_file():
        print("GIT_HOOKS_ERROR: 缺少 tools/git-hooks/pre-commit", file=sys.stderr)
        return 1
    git("config", "--local", "core.hooksPath", EXPECTED)
    print(f"GIT_HOOKS_INSTALLED: core.hooksPath={EXPECTED}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

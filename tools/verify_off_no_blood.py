#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OFF 构建回归门禁（M8-1.5 审计加固）：确认 ELF 无 Blood / lora_shadow 符号，且未引用 libblood.a。

用法:
    python tools/verify_off_no_blood.py --elf build/esp32S3_TFT2.8_project.elf \
        --ninja build/build.ninja

退出码: 0=通过, 1=发现残留/引用, 2=参数/工具缺失。
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys

BAD_SYM_RE = re.compile(r"(blood|lora_shadow)", re.IGNORECASE)


def find_nm(explicit: str | None) -> str:
    cands = [
        explicit,
        os.environ.get("NM"),
        shutil.which("xtensa-esp32s3-elf-nm"),
        r"C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin\xtensa-esp32s3-elf-nm.exe",
    ]
    for c in cands:
        if c and os.path.isfile(c):
            return c
    raise SystemExit("verify_off_no_blood: 找不到 xtensa-esp32s3-elf-nm（用 --nm 指定）")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True)
    ap.add_argument("--nm", default=None)
    ap.add_argument("--ninja", default=None,
                    help="可选 build/build.ninja：确认构建图未引用 libblood.a")
    args = ap.parse_args()
    if not os.path.isfile(args.elf):
        print(f"[OFF-GATE] FAIL: ELF 不存在: {args.elf}")
        return 2
    nm = find_nm(args.nm)
    out = subprocess.check_output([nm, args.elf], text=True, errors="ignore")
    bad = [l for l in out.splitlines() if BAD_SYM_RE.search(l)]
    if bad:
        print("[OFF-GATE] FAIL: ELF 含 blood/lora_shadow 符号:")
        for l in bad[:20]:
            print("  ", l)
        return 1
    if args.ninja:
        if not os.path.isfile(args.ninja):
            print(f"[OFF-GATE] FAIL: ninja 文件不存在: {args.ninja}")
            return 2
        txt = open(args.ninja, encoding="utf-8", errors="ignore").read()
        if "libblood.a" in txt:
            print("[OFF-GATE] FAIL: build.ninja 仍引用 libblood.a")
            return 1
    print(f"[OFF-GATE] PASS: {args.elf} 无 blood/lora_shadow 符号"
          + ("" if not args.ninja else "；build.ninja 未引用 libblood.a"))
    return 0


if __name__ == "__main__":
    sys.exit(main())

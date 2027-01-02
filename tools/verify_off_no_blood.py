#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OFF 构建回归门禁（M8-1.5 审计三/收尾加固）：确认 ELF 无 Blood / lora_shadow 符号、
build.ninja 未引用 libblood.a 且编译宏为期望的 OFF 组合、map 无残留 Blood 对象、
可选 app .bin 不含 Blood/影子字符串标记。

用法:
    python tools/verify_off_no_blood.py --elf build/esp32S3_TFT2.8_project.elf \
        --ninja build/build.ninja --bin build/esp32S3_TFT2.8_project.bin \
        --expect-shadow 0 --expect-lora-test 1

退出码: 0=通过, 1=发现残留/引用/宏不符, 2=参数/工具缺失。
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys

BAD_SYM_RE = re.compile(r"(blood|lora_shadow)", re.IGNORECASE)
BLOOD_COMPONENT_OBJS = [
    "blood_executor.c.obj",
    "blood_alloc.c.obj",
    "blood_trap.c.obj",
    "blood_rtos.c.obj",
]
# 匹配 -DAPP_LORA_SHADOW=<n> / -DAPP_LORA_TEST=<n>，不匹配 _SELFTEST/_CONS_* 等后缀宏
SHADOW_MACRO_RE = re.compile(r"-DAPP_LORA_SHADOW=(\d+)\b")
TEST_MACRO_RE = re.compile(r"-DAPP_LORA_TEST=(\d+)\b")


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
                    help="build/build.ninja：确认构建图未引用 libblood.a、无真实桥接对象、编译宏为期望 OFF 组合")
    ap.add_argument("--expect-shadow", choices=["0", "1"], default=None,
                    help="期望 build.ninja 中 -DAPP_LORA_SHADOW 的有效值（OFF 门禁通常传 0）")
    ap.add_argument("--expect-lora-test", choices=["0", "1"], default=None,
                    help="期望 build.ninja 中 -DAPP_LORA_TEST 的有效值")
    ap.add_argument("--expect-http-telemetry", choices=["0"], default=None,
                    help="额外校验 HTTP 只读遥测 OFF：ELF/map/build.ninja 无 http_telemetry 符号与宏")
    ap.add_argument("--map", default=None,
                    help="可选的 .map 文件（默认取 <elf 去掉扩展名>.map，存在才查）")
    ap.add_argument("--bin", default=None,
                    help="可选的 app .bin：扫描是否残留 Blood/影子字符串标记")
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
        for obj in BLOOD_COMPONENT_OBJS:
            if obj in txt:
                print(f"[OFF-GATE] FAIL: build.ninja 仍编译真实 Blood 桥接对象 {obj}")
                return 1
        shadow_vals = sorted(set(SHADOW_MACRO_RE.findall(txt)))
        test_vals = sorted(set(TEST_MACRO_RE.findall(txt)))
        if not shadow_vals or not test_vals:
            print(f"[OFF-GATE] FAIL: build.ninja 未找到有效编译宏 "
                  f"(APP_LORA_SHADOW={shadow_vals} APP_LORA_TEST={test_vals})")
            return 1
        if "1" in shadow_vals:
            print(f"[OFF-GATE] FAIL: build.ninja 中 APP_LORA_SHADOW 出现 1（非 OFF）：{shadow_vals}")
            return 1
        if args.expect_shadow is not None and shadow_vals != [args.expect_shadow]:
            print(f"[OFF-GATE] FAIL: APP_LORA_SHADOW 期望 {args.expect_shadow}，实际 {shadow_vals}")
            return 1
        if args.expect_lora_test is not None and test_vals != [args.expect_lora_test]:
            print(f"[OFF-GATE] FAIL: APP_LORA_TEST 期望 {args.expect_lora_test}，实际 {test_vals}")
            return 1
    else:
        shadow_vals = test_vals = None
    # .map 残留检查（防止增量构建保留上一轮 ON 的旧 map）
    mpath = args.map
    if mpath is None:
        base, _ = os.path.splitext(args.elf)
        if os.path.isfile(base + ".map"):
            mpath = base + ".map"
    if mpath is not None:
        if os.path.isfile(mpath):
            mtxt = open(mpath, encoding="utf-8", errors="ignore").read()
            if "libblood.a" in mtxt:
                print(f"[OFF-GATE] FAIL: map 仍含 libblood.a 引用: {mpath}")
                return 1
            for obj in BLOOD_COMPONENT_OBJS:
                if obj in mtxt:
                    print(f"[OFF-GATE] FAIL: map 仍含真实 Blood 桥接对象 {obj}: {mpath}")
                    return 1
        elif args.map is not None:
            print(f"[OFF-GATE] FAIL: 指定的 map 不存在: {mpath}")
            return 2
    http_checked = False
    if args.expect_http_telemetry == "0":
        http_bad = [l for l in out.splitlines() if "http_telemetry" in l.lower()]
        if http_bad:
            print("[OFF-GATE] FAIL: ELF 含 http_telemetry 符号:")
            for l in http_bad[:10]:
                print("  ", l)
            return 1
        if args.ninja and "-DAPP_HTTP_TELEMETRY=1" in txt:
            print("[OFF-GATE] FAIL: build.ninja 中 APP_HTTP_TELEMETRY=1（非 OFF）")
            return 1
        if mpath and os.path.isfile(mpath) and "http_telemetry" in mtxt:
            print("[OFF-GATE] FAIL: map 残留 http_telemetry 符号")
            return 1
        http_checked = True
    bin_checked = False
    if args.bin:
        if not os.path.isfile(args.bin):
            print(f"[OFF-GATE] FAIL: bin 不存在: {args.bin}")
            return 2
        data = open(args.bin, "rb").read()
        # 这些字符串在 ON 固件中由日志 TAG/任务名/导出符号名产生；OFF 固件不得残留。
        markers = [b"libblood", b"lora_shadow", b"LORASH", b"blood_executor",
                   b"blood_bridge", b"blood_lp_"]
        hits = [m.decode() for m in markers if m in data]
        if hits:
            print("[OFF-GATE] FAIL: .bin 残留 Blood/影子字符串标记: " + ", ".join(hits))
            return 1
        if args.expect_http_telemetry == "0":
            http_markers = [b"HTTP_TLM", b"http_telemetry", b"/api/sensor"]
            hh = [m.decode() for m in http_markers if m in data]
            if hh:
                print("[OFF-GATE] FAIL: .bin 残留 HTTP 遥测字符串标记: " + ", ".join(hh))
                return 1
        bin_checked = True
    extra = ""
    if args.ninja:
        extra = (f"；build.ninja 未引用 libblood.a、无真实桥接对象、"
                 f"APP_LORA_SHADOW={shadow_vals} APP_LORA_TEST={test_vals}")
    if mpath and os.path.isfile(mpath):
        extra += "；map 无残留"
    if bin_checked:
        extra += "；.bin 无 Blood/影子字符串标记"
    if http_checked:
        extra += "；无 http_telemetry 符号/标记"
    print(f"[OFF-GATE] PASS: {args.elf} 无 blood/lora_shadow 符号" + extra)
    return 0


if __name__ == "__main__":
    sys.exit(main())

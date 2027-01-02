#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""构建/发布配置门禁（2027-01-02 审计响应）。

背景：APP_EC11_TEST / APP_EC11_AUTOSHOW 等是 CMake CACHE 变量，不带 -D 的
增量构建会沿用旧值；曾因正式固件误沿用 APP_EC11_TEST=0 导致 ③ 测试屏与 SW
切屏入口被编译掉。本脚本读取构建目录的 CMakeCache.txt，校验关键开关实际值并
显式打印，供本地发布检查与 CI 发布护栏使用。

用法：
    python tools/check_build_config.py --cache build/CMakeCache.txt \
        --expect APP_EC11_TEST=1 --expect APP_EC11_AUTOSHOW=0 [...]
    python tools/check_build_config.py --selftest
退出码：0 = 全部匹配；1 = 缺失或不匹配；2 = 用法/文件错误。
"""
from __future__ import annotations

import argparse
import pathlib
import sys
import tempfile

_TRUE = {"1", "on", "true", "yes", "y"}
_FALSE = {"0", "off", "false", "no", "n", "notfound"}


def parse_cache(text: str) -> dict[str, str]:
    """解析 CMakeCache.txt 为 {KEY: VALUE}；只收 `KEY:TYPE=VALUE` 行。"""
    out: dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith("//"):
            continue
        if ":" not in line or "=" not in line:
            continue
        key_part, _, value = line.partition("=")
        key, _, _type = key_part.partition(":")
        key = key.strip()
        if key and _type:
            out[key] = value.strip()
    return out


def normalize(value: str) -> str:
    v = value.strip().lower()
    if v in _TRUE:
        return "1"
    if v in _FALSE:
        return "0"
    return v


def check(cache: dict[str, str], expects: list[tuple[str, str]]) -> list[str]:
    """返回问题描述列表（空 = 全部通过）。"""
    errs: list[str] = []
    for key, want in expects:
        if key not in cache:
            errs.append(f"CMakeCache 缺少 {key}（未按预期配置）")
            continue
        got = cache[key]
        if normalize(got) != normalize(want):
            errs.append(f"{key}={got!r} 与期望 {want!r} 不符")
    return errs


def _selftest() -> int:
    text = "\n".join([
        "# comment",
        "// comment 2",
        "APP_EC11_TEST:STRING=1",
        "APP_EC11_AUTOSHOW:STRING=OFF",
        "APP_LORA_SHADOW:STRING=ON",
        "APP_MQTT_REPORT:STRING=0",
        "SOME_BLOB:INTERNAL=a=b:c",
        "",
    ])
    cache = parse_cache(text)
    assert cache["APP_EC11_TEST"] == "1"
    assert cache["APP_EC11_AUTOSHOW"] == "OFF"
    assert cache["SOME_BLOB"] == "a=b:c"
    assert check(cache, [("APP_EC11_TEST", "1"), ("APP_EC11_AUTOSHOW", "0")]) == []
    assert check(cache, [("APP_LORA_SHADOW", "1"), ("APP_MQTT_REPORT", "0")]) == []
    assert check(cache, [("APP_EC11_TEST", "0")])  # mismatch
    assert check(cache, [("MISSING_KEY", "1")])    # missing
    # round-trip through temp file
    with tempfile.TemporaryDirectory() as td:
        p = pathlib.Path(td) / "CMakeCache.txt"
        p.write_text(text, encoding="utf-8")
        assert check(parse_cache(p.read_text(encoding="utf-8")),
                     [("APP_EC11_TEST", "1")]) == []
    print("BUILD_CONFIG_SELFTEST: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="校验 CMakeCache 中的发布关键开关")
    ap.add_argument("--cache", type=pathlib.Path, help="CMakeCache.txt 路径")
    ap.add_argument("--expect", action="append", default=[], metavar="KEY=VALUE",
                    help="期望的缓存变量值（可重复）")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return _selftest()
    if args.cache is None or not args.expect:
        ap.print_usage(sys.stderr)
        return 2
    if not args.cache.is_file():
        print(f"[build-config] ERROR: 找不到 {args.cache}", file=sys.stderr)
        return 2
    cache = parse_cache(args.cache.read_text(encoding="utf-8", errors="replace"))
    expects: list[tuple[str, str]] = []
    for item in args.expect:
        if "=" not in item:
            print(f"[build-config] ERROR: 参数需为 KEY=VALUE：{item!r}", file=sys.stderr)
            return 2
        k, _, v = item.partition("=")
        expects.append((k.strip(), v.strip()))
    errs = check(cache, expects)
    for key, want in expects:
        got = cache.get(key, "<missing>")
        ok = not any(e.startswith(key) for e in errs)
        print(f"[build-config] {'OK  ' if ok else 'FAIL'} {key}={got} (期望 {want})")
    if errs:
        for e in errs:
            print(f"[build-config] ERROR: {e}", file=sys.stderr)
        return 1
    print("[build-config] PASS: 发布关键开关与 CMakeCache 实际值一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())

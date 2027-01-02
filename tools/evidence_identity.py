#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""固化「提交 ↔ 固件产物」证据身份（2027-01-02 审计响应）。

自动采集 git 提交 SHA、正式固件 ELF/BIN SHA256、libblood.a SHA256 与发布开关，
写入 machine-readable 的 EVIDENCE_IDENTITY.json 与可读的 EVIDENCE_IDENTITY.md，
使文档/Release 不必手工维护「当前提交 / 实测 ELF」哈希，避免与发布产物漂移。

用法：
    python tools/evidence_identity.py --out-json build/EVIDENCE_IDENTITY.json --out-md build/EVIDENCE_IDENTITY.md
    python tools/evidence_identity.py --check build/EVIDENCE_IDENTITY.json
    python tools/evidence_identity.py --selftest
退出码：0 = 成功/一致；1 = 身份不一致或产物缺失；2 = 用法错误。
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
ELF_REL = "build/esp32S3_TFT2.8_project.elf"
BIN_REL = "build/esp32S3_TFT2.8_project.bin"
LIBBLOOD_REL = "tests/blood/esp32s3_app/blood/libblood.a"
CACHE_REL = "build/CMakeCache.txt"
FLAG_KEYS = (
    "APP_EC11_TEST", "APP_EC11_AUTOSHOW", "APP_LORA_TEST", "APP_LORA_SHADOW",
    "APP_LORA_CORE", "APP_MQTT_REPORT", "APP_RUN_LVGL_BENCHMARK",
    "APP_HTTP_TELEMETRY",
)
IGNORE_FOR_CHECK = {"generated_at"}


def sha256_file(path: pathlib.Path) -> str | None:
    if not path.is_file():
        return None
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def artifact(root: pathlib.Path, rel: str) -> dict:
    p = root / rel
    digest = sha256_file(p)
    return {"path": rel, "sha256": digest, "bytes": p.stat().st_size if digest else None}


def git_value(root: pathlib.Path, *args: str) -> str | None:
    try:
        out = subprocess.check_output(["git", *args], cwd=root, text=True, stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        return None
    return out.strip() or None


def parse_cache_flags(path: pathlib.Path) -> dict[str, str]:
    out: dict[str, str] = {}
    if not path.is_file():
        return out
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith("//") or "=" not in line:
            continue
        k_part, _, v = line.partition("=")
        key, sep, _type = k_part.partition(":")
        if sep and key.strip() in FLAG_KEYS:
            out[key.strip()] = v.strip()
    return {k: out.get(k, "<missing>") for k in FLAG_KEYS}


def collect(root: pathlib.Path, build_dir: pathlib.Path | None = None) -> dict:
    """采集身份；build_dir 给定时用它替代 root/build（便于独立构建目录/CI）。"""
    bd = build_dir if build_dir is not None else root / "build"
    commit = git_value(root, "rev-parse", "HEAD")
    dirty = git_value(root, "status", "--porcelain", "--untracked-files=no")
    cache = bd / "CMakeCache.txt" if bd != root / "build" else root / CACHE_REL
    return {
        "commit": commit,
        "commit_short": commit[:8] if commit else None,
        "vcs_tracked_dirty": bool(dirty),
        "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "elf": {
            "path": str((bd / "esp32S3_TFT2.8_project.elf").relative_to(root)).replace("\\", "/")
            if (bd / "esp32S3_TFT2.8_project.elf").is_relative_to(root) else str(bd / "esp32S3_TFT2.8_project.elf"),
            "sha256": sha256_file(bd / "esp32S3_TFT2.8_project.elf"),
            "bytes": (bd / "esp32S3_TFT2.8_project.elf").stat().st_size
            if (bd / "esp32S3_TFT2.8_project.elf").is_file() else None,
        },
        "bin": {
            "path": str((bd / "esp32S3_TFT2.8_project.bin").relative_to(root)).replace("\\", "/")
            if (bd / "esp32S3_TFT2.8_project.bin").is_relative_to(root) else str(bd / "esp32S3_TFT2.8_project.bin"),
            "sha256": sha256_file(bd / "esp32S3_TFT2.8_project.bin"),
            "bytes": (bd / "esp32S3_TFT2.8_project.bin").stat().st_size
            if (bd / "esp32S3_TFT2.8_project.bin").is_file() else None,
        },
        "libblood": artifact(root, LIBBLOOD_REL),
        "flags": parse_cache_flags(cache),
    }


def compare(current: dict, recorded: dict) -> list[str]:
    errs: list[str] = []
    for key in ("commit", "vcs_tracked_dirty"):
        if current.get(key) != recorded.get(key):
            errs.append(f"{key} 不一致：当前={current.get(key)!r} 记录={recorded.get(key)!r}")
    for key in ("elf", "bin", "libblood"):
        a = (current.get(key) or {}).get("sha256")
        b = (recorded.get(key) or {}).get("sha256")
        if not a:
            errs.append(f"{key} 产物缺失或无法读取")
        elif a != b:
            errs.append(f"{key} SHA256 不一致：当前={a} 记录={b}")
    if current.get("flags") != recorded.get("flags"):
        errs.append("flags 不一致")
    return errs


def render_md(ident: dict) -> str:
    def row(label: str, val) -> str:
        return f"| {label} | `{val}` |" if val is not None else f"| {label} | <missing> |"

    lines = [
        "# 固件证据身份（自动生成，勿手改）",
        "",
        f"> 生成时间：{ident.get('generated_at')}｜事实源：`EVIDENCE_IDENTITY.json`",
        "",
        "| 项 | 值 |",
        "|---|---|",
        row("commit", ident.get("commit")),
        row("vcs_tracked_dirty", ident.get("vcs_tracked_dirty")),
        row("ELF SHA256", (ident.get("elf") or {}).get("sha256")),
        row("BIN SHA256", (ident.get("bin") or {}).get("sha256")),
        row("libblood.a SHA256", (ident.get("libblood") or {}).get("sha256")),
        "",
        "## 发布开关",
        "",
        "| 开关 | 值 |",
        "|---|---|",
    ]
    for k, v in (ident.get("flags") or {}).items():
        lines.append(f"| `{k}` | `{v}` |")
    return "\n".join(lines) + "\n"


def selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        (root / "build").mkdir()
        (root / "tests/blood/esp32s3_app/blood").mkdir(parents=True)
        for rel in (ELF_REL, BIN_REL, LIBBLOOD_REL):
            (root / rel).write_bytes(b"fixture:" + rel.encode())
        (root / CACHE_REL).write_text(
            "# comment\nAPP_EC11_TEST:STRING=1\nAPP_LORA_SHADOW:STRING=1\n", encoding="utf-8")
        a = collect(root)
        assert a["commit"] is None and a["vcs_tracked_dirty"] is False
        assert a["elf"]["sha256"] and a["bin"]["sha256"] and a["libblood"]["sha256"]
        assert a["flags"]["APP_EC11_TEST"] == "1" and a["flags"]["APP_MQTT_REPORT"] == "<missing>"
        assert compare(a, json.loads(json.dumps(a))) == []
        b = json.loads(json.dumps(a))
        b["elf"]["sha256"] = "0" * 64
        assert any("elf SHA256" in e for e in compare(a, b))
        assert "ELF SHA256" in render_md(a)
    print("EVIDENCE_IDENTITY_SELFTEST: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=pathlib.Path, default=ROOT)
    ap.add_argument("--build-dir", type=pathlib.Path, help="覆盖默认 <root>/build")
    ap.add_argument("--out-json", type=pathlib.Path)
    ap.add_argument("--out-md", type=pathlib.Path)
    ap.add_argument("--check", type=pathlib.Path, help="与已有 EVIDENCE_IDENTITY.json 核对，不一致返回 1")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    ident = collect(args.root.resolve(), args.build_dir.resolve() if args.build_dir else None)
    if args.check:
        if not args.check.is_file():
            print(f"[evidence] ERROR: 找不到 {args.check}", file=sys.stderr)
            return 2
        recorded = json.loads(args.check.read_text(encoding="utf-8"))
        errs = compare(ident, recorded)
        for e in errs:
            print(f"[evidence] ERROR: {e}", file=sys.stderr)
        if errs:
            return 1
        print(f"[evidence] PASS: commit/ELF/BIN/libblood/flags 与 {args.check} 一致")
        return 0
    if args.out_json:
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json.dumps(ident, indent=2, sort_keys=True, ensure_ascii=False) + "\n", encoding="utf-8")
    if args.out_md:
        args.out_md.parent.mkdir(parents=True, exist_ok=True)
        args.out_md.write_text(render_md(ident), encoding="utf-8")
    missing = [k for k in ("elf", "bin", "libblood") if not (ident.get(k) or {}).get("sha256")]
    if missing:
        print(f"[evidence] ERROR: 缺少产物：{', '.join(missing)}", file=sys.stderr)
        return 1
    print(f"[evidence] OK commit={ident['commit_short']} ELF={ident['elf']['sha256'][:8]} "
          f"BIN={ident['bin']['sha256'][:8]} libblood={ident['libblood']['sha256'][:8]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

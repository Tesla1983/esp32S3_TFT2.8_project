#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Blood → ESP32-S3 静态库统一构建入口（M3 工程化收口）。

完整链路：
    blood check / blood build --emit ir (wasm32, -mno-simd128)
      -> ir2xtensa 改写 + esp-clang 编译所有非 rt 分片
      -> rt_surgery 手术 + 编译 rt 分片
      -> xtensa-esp32s3-elf-ar 打包 libblood.a
      -> 写 build_manifest.json（输入/输出哈希、工具版本、分片清单）

用法：
    python tools/blood/build_esp32s3.py \
        --blood <blood 可执行文件> \
        --package tests/blood/probe \
        --entry m1_probe.main \
        --work .workbuddy/blood/build \
        --out tests/blood/esp32s3_app/blood/libblood.a

可选：--clang PATH（或环境变量 BLOOD_ESP_CLANG）、--ar PATH（或环境变量 BLOOD_XTENSA_AR）。
依赖：Python 3.10+；Blood 0.0.28（版本须与 toolchain.lock.json 一致）。
"""
from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from ir2xtensa import BloodIRError, find_clang  # noqa: E402
from rt_surgery import surgery  # noqa: E402
from build_shards import compile_shards, is_rt_shard  # noqa: E402
from ir2xtensa import compile_ll  # noqa: E402

LOCK_PATH = HERE / "toolchain.lock.json"


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_ar(explicit: str | None = None) -> str:
    cands: list[str] = []
    if explicit:
        cands.append(explicit)
    for env in ("BLOOD_XTENSA_AR", "XTENSA_ESP32S3_AR"):
        if os.environ.get(env):
            cands.append(os.environ[env])
    cands += [
        r"C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin\xtensa-esp32s3-elf-ar.exe",
        "/opt/esp/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin/xtensa-esp32s3-elf-ar",
        "/opt/esp/tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin/xtensa-esp32s3-elf-ar",
        shutil.which("xtensa-esp32s3-elf-ar") or "",
    ]
    for root in (os.environ.get("IDF_TOOLS_PATH", ""), "/opt/esp", "/opt/esp/tools"):
        if root and os.path.isdir(root):
            cands += sorted(glob.glob(os.path.join(root, "xtensa-esp-elf", "*", "xtensa-esp-elf", "bin",
                                                    "xtensa-esp32s3-elf-ar*")))
            cands += sorted(glob.glob(os.path.join(root, "tools", "xtensa-esp-elf", "*", "xtensa-esp-elf", "bin",
                                                    "xtensa-esp32s3-elf-ar*")))
    for c in cands:
        if c and os.path.isfile(c):
            return c
    raise BloodIRError("找不到 xtensa-esp32s3-elf-ar：请用 --ar 或环境变量 BLOOD_XTENSA_AR 指定")


def run(cmd: list[str], cwd: pathlib.Path, env: dict | None = None, what: str = "") -> str:
    cp = subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True, text=True,
                        encoding="utf-8", errors="replace")
    out = (cp.stdout or "") + (cp.stderr or "")
    if cp.returncode != 0:
        raise BloodIRError(f"{what or cmd[0]} 失败（RC={cp.returncode}）：\n{out[-2500:]}")
    return out


def load_lock() -> dict:
    return json.loads(LOCK_PATH.read_text(encoding="utf-8"))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Build Blood Xtensa static library for ESP32-S3")
    ap.add_argument("--blood", required=True, help="blood 可执行文件路径")
    ap.add_argument("--package", required=True, type=pathlib.Path, help="Blood 包目录（含 package.blood/lib.blood）")
    ap.add_argument("--entry", default="m1_probe.main", help="blood build 入口（默认 m1_probe.main）")
    ap.add_argument("--work", required=True, type=pathlib.Path, help="工作目录（IR / 对象 / 清单）")
    ap.add_argument("--out", required=True, type=pathlib.Path, help="输出 libblood.a 路径")
    ap.add_argument("--clang", default=None, help="esp-clang 路径")
    ap.add_argument("--ar", default=None, help="xtensa-ar 路径")
    ap.add_argument("--allow-version-mismatch", action="store_true",
                    help="允许 Blood 版本与 toolchain.lock.json 不一致（仅调试用）")
    args = ap.parse_args(argv)

    lock = load_lock()
    expected = lock["blood"]["version"]
    # 所有路径先转绝对路径：blood build -o 相对路径是相对 --package 的工作目录，
    # 不能把调用者的相对路径直接透传（会落到 package 目录下面）。
    args.package = args.package.resolve()
    args.work = args.work.resolve()
    args.out = args.out.resolve()
    blood = pathlib.Path(args.blood).resolve()
    if not blood.is_file():
        print(f"[blood-build] ERROR: blood 不存在: {blood}", file=sys.stderr)
        return 1

    try:
        clang = find_clang(args.clang)
        ar = find_ar(args.ar)

        ver_out = run([str(blood), "--version"], cwd=HERE, what="blood --version").strip()
        first_line = ver_out.splitlines()[0] if ver_out else ""
        # 严格版本匹配：`blood <semver> (#<commit>, store vintage #<vintage>)`
        # fullmatch：整行必须符合该格式，不接受行首前缀之外的额外内容（M3.1.1）。
        m = re.fullmatch(r"blood\s+(\S+)\s+\(#([0-9a-f]+),\s*store vintage #([0-9a-f]+)\)",
                         first_line.strip())
        if not m:
            raise BloodIRError(f"无法解析 blood --version 输出：{first_line!r}")
        got_ver, got_commit, got_vintage = m.group(1), m.group(2), m.group(3)
        lock_blood = lock["blood"]
        if got_ver != expected and not args.allow_version_mismatch:
            raise BloodIRError(
                f"Blood 版本不符：期望 {expected}（toolchain.lock.json），实际 {got_ver!r}；"
                "升级 Blood 必须先重新审计 IR 改写规则并重跑 M0–M7 实板验证")
        # commit/vintage 是各平台构建各自的哈希（Windows/Linux 包不同构建），
        # 只记录并与 lock 对照标记，不做失败条件（lock 的 SHA256 才是身份锚点）。
        commit_match = (got_commit == lock_blood.get("commit"))
        vintage_match = (got_vintage == lock_blood.get("store_vintage"))
        # clang 版本核验：tag（esp-21.1.3_20260408，Windows 输出带）或数值版本
        # （21.1.3，Linux 输出可能不带 tag）任一命中即可；匹配方式记录进 manifest。
        # CI 侧 esp-clang 发行包本身按 SHA256 固定下载，此核验是第二道保险。
        clang_ver_full = run([clang, "--version"], cwd=HERE, what="clang --version")
        clang_tag = lock["esp_clang"]["version"]
        clang_num = clang_tag.split("_")[0].replace("esp-", "")  # "21.1.3"
        clang_num_ver = tuple(int(x) for x in clang_num.split("."))
        clang_tag_match = None
        if clang_tag in clang_ver_full:
            clang_tag_match = "tag"
        else:
            # 数字版本逐分量精确匹配：从 "clang version X.Y.Z" 中提取并比较
            # 三个整数，避免子串误命中（如 121.1.3 包含 21.1.3）。（M3.1.1）
            cm = re.search(r"clang version (\d+)\.(\d+)\.(\d+)", clang_ver_full)
            if cm and tuple(int(x) for x in cm.groups()) == clang_num_ver:
                clang_tag_match = "numeric"
        if not clang_tag_match:
            raise BloodIRError(
                f"esp-clang 版本不符：期望 {clang_tag}（toolchain.lock.json），"
                f"实际 {clang_ver_full.splitlines()[0]!r}")

        # ── 1. blood check ──────────────────────────────────────────────────
        run([str(blood), "check"], cwd=args.package, what="blood check")
        print(f"[blood-build] check OK  ({args.package})")

        # ── 2. blood build --emit ir (wasm32, 关 SIMD) ──────────────────────
        ir_dir = args.work / "ir"
        if ir_dir.exists():
            shutil.rmtree(ir_dir)
        env = dict(os.environ)
        env["BLOOD_CPU"] = "-mno-simd128"
        run([str(blood), "build", args.entry, "--emit", "ir",
             "--target", "wasm32-unknown-unknown", "-o", str(ir_dir)],
            cwd=args.package, env=env, what="blood build --emit ir")
        ir_files = sorted(ir_dir.glob("*.ll"))
        if not ir_files:
            raise BloodIRError(f"blood build 未产出 IR：{ir_dir}")
        rt_files = [p for p in ir_files if is_rt_shard(p)]
        if len(rt_files) != 1:
            raise BloodIRError(f"期望恰好 1 个 rt 分片，实际 {len(rt_files)} 个: {[p.name for p in rt_files]}")
        print(f"[blood-build] IR: {len(ir_files)} shards (rt={rt_files[0].name})")

        # ── 3. 编译非 rt shard ──────────────────────────────────────────────
        shards_dir = args.work / "shards"
        if shards_dir.exists():
            shutil.rmtree(shards_dir)
        ctrl_stats: dict[str, int] = {}
        objs = compile_shards(ir_dir, shards_dir, clang,
                              log=lambda s: print(f"[blood-build] {s}"), stats=ctrl_stats)
        # std.Map 命中校验（fail-closed）：IR 一旦引用 std.Map，三类控制掩码原语都必须
        # 在分片里被识别并定向改写；任何一类未命中 => 说明改写器与真实 IR 形态脱节，拒绝出库。
        if any("std.Map" in p.read_text(encoding="utf-8") for p in ir_files if p not in rt_files):
            missing = [k for k in ("ctrl_match16", "ctrl_empty16", "ctrl_deleted16")
                       if ctrl_stats.get(k, 0) < 1]
            if missing:
                raise BloodIRError(
                    "std.Map 定向改写未命中（缺失控制原语：%s）=> 拒绝构建" % ", ".join(missing))
            print(f"[blood-build] std.Map ctrl rewrites: {ctrl_stats}")

        # ── 4. rt 手术 + 编译 ───────────────────────────────────────────────
        rt_ll = surgery(rt_files[0].read_text(encoding="utf-8"), rt_files[0].name)
        rt_obj = args.work / "rt.o"
        compile_ll(rt_ll, rt_obj, clang)

        # ── 5. ar 打包 ───────────────────────────────────────────────────────
        args.out.parent.mkdir(parents=True, exist_ok=True)
        if args.out.exists():
            args.out.unlink()
        run([ar, "rcs", str(args.out)] + [str(o) for o in objs] + [str(rt_obj)],
            cwd=HERE, what="xtensa ar")

        # ── 6. 构建清单 ──────────────────────────────────────────────────────
        clang_ver = run([clang, "--version"], cwd=HERE, what="clang --version").splitlines()[0]
        manifest = {
            "schema": 1,
            "built_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "blood": {"path": str(blood), "version_output": ver_out, "expected_version": expected},
            "clang": {"path": clang, "version": clang_ver},
            "ar": ar,
            "entry": args.entry,
            "target": "wasm32-unknown-unknown -> xtensa-esp32s3-unknown-elf",
            "blood_cpu": "-mno-simd128",
            "blood_xt_opt": os.environ.get("BLOOD_XT_OPT", "-O2"),
            "blood_version_parsed": {"version": got_ver, "commit": got_commit,
                                     "store_vintage": got_vintage,
                                     "commit_matches_lock": commit_match,
                                     "vintage_matches_lock": vintage_match},
            "clang_version_full": clang_ver_full.strip().splitlines(),
            "clang_tag_match": clang_tag_match,
            "shards": {
                "total_ir": len(ir_files),
                "compiled": len(objs),
                "ir_sha256": {p.name: sha256_file(p) for p in ir_files},
                "obj_sha256": {p.name: sha256_file(p) for p in objs + [rt_obj]},
                "ctrl_rewrite_hits": ctrl_stats,
            },
            "output": {"path": str(args.out), "size": args.out.stat().st_size,
                       "sha256": sha256_file(args.out)},
            "toolchain_lock_sha256": sha256_file(LOCK_PATH),
        }
        manifest_path = args.work / "build_manifest.json"
        manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
                                 encoding="utf-8")
        print(f"[blood-build] OK {args.out} ({args.out.stat().st_size} B) "
              f"sha256={manifest['output']['sha256'][:16]}...")
        print(f"[blood-build] manifest: {manifest_path}")
        return 0
    except BloodIRError as e:
        print(f"[blood-build] ERROR: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

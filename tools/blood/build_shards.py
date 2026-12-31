#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 Blood IR 目录里除 rt.ll 以外的所有 shard 改写并编译为 Xtensa .o。

用法：
    python tools/blood/build_shards.py <ir_dir> <out_dir> [--clang PATH]
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from ir2xtensa import BloodIRError, compile_ll, find_clang, rewrite  # noqa: E402


def is_rt_shard(p: pathlib.Path) -> bool:
    return "rt" == p.stem.split("-")[-1]


def compile_shards(ir_dir: pathlib.Path, out_dir: pathlib.Path, clang: str,
                   log=print) -> list[pathlib.Path]:
    """编译所有非 rt shard，返回生成的目标文件列表；任何分片失败即抛 BloodIRError。"""
    out_dir.mkdir(parents=True, exist_ok=True)
    objs: list[pathlib.Path] = []
    failed: list[tuple[str, str]] = []
    for p in sorted(ir_dir.glob("*.ll")):
        if p.name.endswith(".xt.ll") or is_rt_shard(p):
            continue
        obj = out_dir / (p.stem + ".o")
        try:
            ll = rewrite(p.read_text(encoding="utf-8"), p.name)
            compile_ll(ll, obj, clang)
            objs.append(obj)
        except BloodIRError as e:
            failed.append((p.name, str(e)))
    log(f"compiled {len(objs)} shards, failed {len(failed)}")
    if failed:
        for name, err in failed[:8]:
            log(f"=== FAIL {name}\n{err}")
        raise BloodIRError(f"{len(failed)} 个 shard 编译/门禁失败")
    return objs


def main(argv: list[str]) -> int:
    args = [a for a in argv[1:] if not a.startswith("--")]
    clang_arg = None
    if "--clang" in argv:
        i = argv.index("--clang")
        clang_arg = argv[i + 1]
        args = [a for a in args if a != clang_arg]
    if len(args) < 2:
        print("usage: build_shards.py <ir_dir> <out_dir> [--clang PATH]", file=sys.stderr)
        return 2
    try:
        clang = find_clang(clang_arg)
        compile_shards(pathlib.Path(args[0]), pathlib.Path(args[1]), clang)
    except BloodIRError as e:
        print(f"[blood-shards] ERROR: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

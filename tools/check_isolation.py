#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_isolation.py —— 跨版本线污染护栏（只读检查，绝不修改任何文件）。

为什么需要它
------------
两条版本线（主版本 / 2.0 精简版）共用**同一份工具链**与**同一套宿主机工具**，
但各自必须有独立的 build / sdkconfig / managed_components。一旦某个 build 目录
是从另一棵树拷来的、或 sdkconfig 被人跨线复制，编译产物会看起来正常、
体积也正常，但**烧下去的就是错线的固件** —— 这是最难发现的一类污染。

本脚本把「这棵树干不干净」变成一条命令可判的是非题。

用法
----
    python tools/check_isolation.py                 # 检查当前工作树
    python tools/check_isolation.py --all           # 检查两棵树 + 跨线一致性
    python tools/check_isolation.py --tree <路径>   # 检查指定树
    python tools/check_isolation.py --json          # 机器可读输出

退出码
------
    0 = 全部通过    1 = 存在 FAIL    2 = 用法/环境错误

🔴 设计纪律：本文件是「跨线共用文件」，两份必须 cmp 字节一致。
   改一份必须同步另一份（判据见 check_crossline_files 一节）。
"""

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

LABEL = "[isolation]"

# ── 每棵树的预期画像 ────────────────────────────────────────────────────────
# line = 版本线标识，与 .workbuddy/tree_identity.json 里的 "line" 对应
LINE_PROFILE = {
    "main": {
        "desc": "主版本（完整版：WiFi+NTP+MQTT+②主界面+③姿态仪）",
        "must_exist_src": ["wifi.c", "time_sync.c", "mqtt_report.c",
                           "sensor_drivers.c", "i2c_scan.c"],
        "must_not_exist_src": [],
    },
    "v2.0": {
        "desc": "2.0 精简版（只留陀螺仪+屏幕）",
        "must_exist_src": ["gui.c", "sensor_app.c", "WS2812_led.c"],
        "must_not_exist_src": ["wifi.c", "time_sync.c", "mqtt_report.c",
                               "sensor_drivers.c", "i2c_scan.c"],
    },
}

# 两条线共同的正确硬件配置（板同为 ESP32-S3R16N8 ⇒ 必须一致）
COMMON_HW_EXPECT = {
    "CONFIG_IDF_TARGET": '"esp32s3"',
    "CONFIG_SPIRAM_MODE_OCT": "y",
    "CONFIG_ESPTOOLPY_FLASHSIZE": '"16MB"',
}

# 必须每树独占（一旦跨树指向同一份就是污染）
MUST_BE_PRIVATE = ["build", "sdkconfig", "managed_components", "dependencies.lock"]

# 跨线共用文件：两份必须 cmp 一致（不是污染，反而是锚点）
CROSSLINE_IDENTICAL = [
    ("docs", "版本隔离禁令.md"),
    (".workbuddy", "run_idf.py"),
    ("tools", "check_isolation.py"),
]


def _norm_path(p):
    """把路径归一成可比较形式。

    ⚠️ 必须走 realpath + normcase，不能用 Path.resolve() 单侧处理：
    Windows 会把 `C:\\Users\\ADMINI~1` 这类 8.3 短名展开成长名，
    若只有一侧展开，同一条路径会被误判成"来自另一棵树"（假阳性）。
    """
    try:
        return os.path.normcase(os.path.realpath(str(p)))
    except OSError:
        return os.path.normcase(str(p))


def _read_text(p):
    try:
        return Path(p).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def _parse_kv_cfg(path):
    """把 sdkconfig 里 `KEY=value` 解析成 dict。忽略注释行。"""
    out = {}
    for line in _read_text(path).splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        if "=" in s:
            k, v = s.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def check_tree_identity(tree):
    """① 树身份戳：先确认自己站在哪棵树上。"""
    results = []
    idp = Path(tree) / ".workbuddy" / "tree_identity.json"
    if not idp.is_file():
        return [[ "FAIL", f"缺少树身份戳 {idp}",
                  "新建该文件：{\"line\": \"main\"|\"v2.0\", \"worktree\": \"<绝对路径>\"}" ]], None
    try:
        info = json.loads(_read_text(idp))
    except json.JSONDecodeError as e:
        return [[ "FAIL", f"tree_identity.json 解析失败：{e}", "修正 JSON 语法" ]], None

    line = info.get("line")
    declared = (info.get("worktree") or "").rstrip("\\/")
    actual = _norm_path(tree)

    if line not in LINE_PROFILE:
        results.append([ "FAIL", f"tree_identity.json 的 line={line!r} 非法",
                         f"合法值：{sorted(LINE_PROFILE)}" ])
    else:
        results.append([ "OK", f"版本线 = {line}（{LINE_PROFILE[line]['desc']}）", "" ])

    # 两侧都过 realpath/normcase，避免 8.3 短名造成的假阳性
    if _norm_path(declared) != actual:
        results.append([ "FAIL", "tree_identity.json 的 worktree 与本树实际路径不符",
                         f"声明={declared}  实际={actual}" ])
    else:
        results.append([ "OK", f"工作树路径自洽：{actual}", "" ])
    return results, line


def check_build_home(tree, line):
    """② build 目录归属：CMakeCache 记录的 home 必须是本树自己。"""
    cache = Path(tree) / "build" / "CMakeCache.txt"
    if not cache.is_file():
        return [[ "WARN", "尚无 build/CMakeCache.txt（未曾构建）", "首次构建后本项才有意义" ]]

    txt = _read_text(cache)
    home = None
    for ln in txt.splitlines():
        if ln.startswith("CMAKE_HOME_DIRECTORY:INTERNAL="):
            home = ln.split("=", 1)[1].strip()
            break
    if home is None:
        return [[ "WARN", "CMakeCache.txt 里没有 CMAKE_HOME_DIRECTORY", "" ]]

    if _norm_path(home) != _norm_path(tree):
        return [[ "FAIL", "🔴 build/ 是从另一棵树来的（或跨树拷贝过）",
                  f"CMakeCache 记录={home}   本树={tree}" ]]
    return [[ "OK", f"build/ 归属本树（{home}）", "" ]]


def check_sdkconfig(tree, line):
    """③ sdkconfig：硬件项必须与同款硬件的预期一致。"""
    path = Path(tree) / "sdkconfig"
    if not path.is_file():
        return [[ "WARN", "无 sdkconfig（未曾 configure）", "" ]]
    cfg = _parse_kv_cfg(path)
    results = []
    for key, want in COMMON_HW_EXPECT.items():
        got = cfg.get(key)
        if got is None:
            results.append([ "WARN", f"sdkconfig 缺少 {key}", "" ])
        elif got != want:
            results.append([ "FAIL", f"🔴 {key}={got}，应为 {want}",
                             "典型成因：跨线拷贝了另一棵树的 sdkconfig（陷阱 116 口径）" ])
        else:
            results.append([ "OK", f"{key}={got}", "" ])
    return results


def check_line_modules(tree, line):
    """④ 线属模块：该有的有、不该有的没有（防止源码跨线混入）。"""
    prof = LINE_PROFILE.get(line)
    if not prof:
        return [[ "WARN", f"未知版本线 {line}，跳过模块检查", "" ]]
    main_dir = Path(tree) / "main"
    if not main_dir.is_dir():
        return [[ "WARN", f"无 main/ 目录：{main_dir}", "" ]]
    have = {p.name for p in main_dir.glob("*.c")}

    results = []
    missing = [m for m in prof["must_exist_src"] if m not in have]
    if missing:
        results.append([ "FAIL", f"缺本线必有的模块：{', '.join(missing)}",
                         f"{line} 线应包含它们" ])

    leaked = [m for m in prof["must_not_exist_src"] if m in have]
    if leaked:
        results.append([ "FAIL", f"🔴 混入了他线模块：{', '.join(leaked)}",
                         f"{line} 线不该有这些 —— 典型成因：从另一棵树拷了源码" ])
    if not missing and not leaked:
        results.append([ "OK", f"线属模块画像吻合（{len(have)} 个 .c）", "" ])
    return results


def _is_under(child, root):
    """child 是否位于 root 之下（含 child == root）。

    🔴 不能用字符串 startswith：`E:\\proj` 会被 `E:\\proj_v2.0` 前缀命中，
    于是**兄弟目录被误判成子目录** —— 本项目两棵树恰好同名前缀
    （`esp32S3_TFT2.8_project` / `..._v2.0`），一脚命中。
    必须走 Path.is_relative_to()，它按路径分隔符边界判定。
    """
    try:
        return Path(_norm_path(child)).is_relative_to(Path(_norm_path(root)))
    except (ValueError, OSError):
        return False


def check_private_dirs(tree, other_tree):
    """⑤ 独占目录：不应通过符号链接/联接指向他树。"""
    results = []
    for name in MUST_BE_PRIVATE:
        p = Path(tree) / name
        if not p.exists():
            continue
        # 解析联接/符号链接的真实目标
        try:
            real = os.path.realpath(str(p))
        except OSError:
            real = str(p)
        if other_tree and _is_under(real, other_tree):
            results.append([ "FAIL", f"🔴 {name} 指向了另一棵树", real ])
    if not results:
        results.append([ "OK", f"独占项各归各树：{', '.join(MUST_BE_PRIVATE)}", "" ])
    return results


def check_crossline_files(tree, other_tree):
    """⑥ 跨线共用文件：两份必须字节一致（不一致说明有人单方面改了）。"""
    if not other_tree:
        return [[ "WARN", "未给出对照树，跳过跨线一致性", "" ]]
    results = []
    for d, name in CROSSLINE_IDENTICAL:
        a, b = Path(tree) / d / name, Path(other_tree) / d / name
        if not a.is_file() or not b.is_file():
            miss = [str(x) for x in (a, b) if not x.is_file()]
            results.append([ "WARN", f"{name} 缺失，无法比对", f"缺：{', '.join(miss)}" ])
            continue
        if a.read_bytes() == b.read_bytes():
            results.append([ "OK", f"{d}/{name} 两份字节一致", "" ])
        else:
            results.append([ "FAIL", f"🔴 {d}/{name} 两份不一致",
                             "它是跨线共用文件，改一份必须同步另一份" ])
    return results


# ── 主流程 ──────────────────────────────────────────────────────────────────
def inspect_tree(tree, other_tree=None, quiet=False):
    tree = str(Path(tree).resolve())
    rows, line = check_tree_identity(tree)
    if line not in LINE_PROFILE:
        line = None
    if line is None:
        return tree, None, rows

    for fn in (check_build_home, check_sdkconfig, check_line_modules):
        rows += fn(tree, line)
    rows += check_private_dirs(tree, other_tree)
    if other_tree:
        rows += check_crossline_files(tree, other_tree)
    return tree, line, rows


def print_report(tree, line, rows):
    print("=" * 78)
    print(f"{LABEL} 工作树：{tree}")
    if line:
        print(f"{LABEL} 版本线：{line} —— {LINE_PROFILE[line]['desc']}")
    print("=" * 78)
    for status, msg, extra in rows:
        mark = {"OK": "[ OK  ]", "WARN": "[WARN ]", "FAIL": "[FAIL ]"}.get(status, "[ ??  ]")
        print(f"{LABEL} {mark} {msg}")
        if extra:
            print(f"{LABEL}          ↳ {extra}")
    n_fail = sum(1 for r in rows if r[0] == "FAIL")
    n_warn = sum(1 for r in rows if r[0] == "WARN")
    verdict = "✅ 干净" if n_fail == 0 else f"🔴 发现 {n_fail} 项污染/失配"
    print(f"{LABEL} 小结：{verdict}（警告 {n_warn} 项）")
    print()
    return n_fail


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="跨版本线污染护栏（只读）",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tree", help="要检查的工作树路径（默认当前目录）")
    ap.add_argument("--other", help="对照的另一棵树路径")
    ap.add_argument("--all", action="store_true",
                    help="检查主版本与 2.0 两棵树，并做交叉比对")
    ap.add_argument("--json", action="store_true", help="机器可读输出")
    args = ap.parse_args(argv)

    WK = "E:/esp32S3_TFT2.8_project"
    WK2 = "E:/esp32S3_TFT2.8_project_v2.0"

    reports = []
    if args.all:
        pairs = [(WK, WK2), (WK2, WK)]
    else:
        tree = Path(args.tree or os.getcwd()).resolve()
        other = None
        if args.other:
            other = str(Path(args.other).resolve())
        elif str(tree).lower().replace("\\", "/") == WK.lower():
            other = WK2
        elif str(tree).lower().replace("\\", "/") == WK2.lower():
            other = WK
        pairs = [(str(tree), other)]

    if args.json:
        for t, o in pairs:
            _t, line, rows = inspect_tree(t, o)
            reports.append({"tree": _t, "line": line, "rows": rows})
        print(json.dumps(reports, ensure_ascii=False, indent=2))
        total = sum(1 for r in reports for row in r["rows"] if row[0] == "FAIL")
        return 1 if total else 0

    total_fail = 0
    for t, o in pairs:
        _t, line, rows = inspect_tree(t, o)
        total_fail += print_report(_t, line, rows)

    print("=" * 78)
    if total_fail:
        print(f"{LABEL} ❌ 总计 {total_fail} 项 FAIL —— 未通过隔离检查")
    else:
        print(f"{LABEL} ✅ 全部通过：未发现跨版本线污染")
    print("=" * 78)
    return 1 if total_fail else 0


if __name__ == "__main__":
    sys.exit(main())

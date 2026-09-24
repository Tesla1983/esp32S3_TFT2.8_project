#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""C 文件「封装度」审计器 —— 列出全部函数定义，并按【函数体实际调用的模块 API】
判断其职责归属，从而回答「哪些功能还没封装成模块」。

用法：
    python tools/audit_c_funcs.py                     # 默认审 main/main.c
    python tools/audit_c_funcs.py main/gui.c          # 指定文件
    python tools/audit_c_funcs.py main/main.c --scan  # 附带扫全 main/ + components/

判据说明（为什么看"调用面"而不是看函数名）：
    某函数若主体几乎全在操作 lsm6ds3_* / wifi_* / lvgl_port_* 等既有模块的接口，
    则其职责本就属于那个模块 ⇒ 留在应用编排文件里即"未封装"。

实现要点：
    * 用真正的 C 词法状态机剥注释（块注释里再有 /* 会静默吞代码，简单正则不可靠）
    * 函数签名可跨行；用花括号配对取完整函数体
    * 剥离 __attribute__((...)) 以免误取其为函数名

只依赖标准库。
"""
import re
import sys
from pathlib import Path

WIDTH = 100

# 模块 API 前缀 → 归属模块。按最长前缀优先匹配。
PREFIX = {
    "sensor_env_": "sensor_drivers",
    "ws2812_": "WS2812_led",
    "imu_source_": "imu_source",
    "gyro_tempcal_": "gyro_tempcal",
    "button_ctl_": "button_ctl",
    "boot_flow_": "boot_flow",
    "gui_boot_ui_": "gui_boot_ui",
    "gui_draw_": "gui_draw",
    "wifi_": "wifi",
    "time_sync_": "time_sync",
    "lcd_": "lcd",
    "lsm6ds3_": "LSM6DS3",
    "nvs_": "NVS",
    "esp_": "ESP-IDF",
    "lv_": "LVGL",
    "lvgl_port_": "esp_lvgl_port",
    "vTask": "FreeRTOS",
    "xTask": "FreeRTOS",
    "gpio_": "ESP-IDF",
    "spi_": "ESP-IDF",
    "i2c_": "ESP-IDF",
    "ringlog_": "ringlog",
    "diag_": "diag",
    "heartbeat_": "heartbeat",
    "twdt_": "twdt",
    "esp_task_wdt": "twdt",
}
ORDER = ["sensor_drivers", "WS2812_led", "imu_source", "gyro_tempcal", "button_ctl",
         "boot_flow", "gui_boot_ui", "gui_draw", "wifi", "time_sync", "lcd", "LSM6DS3",
         "NVS", "esp_lvgl_port", "LVGL", "FreeRTOS", "ESP-IDF",
         "ringlog", "diag", "heartbeat", "twdt"]

CTRL = {"if", "for", "while", "switch", "do", "else", "return", "sizeof",
        "break", "continue", "defined"}


def blank_comments(text: str) -> str:
    """把注释/字符串内容替换为空格，保留换行与列位置（列位置对正则 ^ 锚点很重要）。"""
    out, i, n, state = [], 0, len(text), 0  # 0=code 1=block 2=line 3=str 4=char
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == 0:
            if c == "/" and nxt == "*":
                state = 1
                out += [" ", " "]
                i += 2
                continue
            if c == "/" and nxt == "/":
                while i < n and text[i] != "\n":
                    out.append(" ")
                    i += 1
                continue
            if c == '"':
                state = 3
            elif c == "'":
                state = 4
            out.append(c)
            i += 1
            continue
        if state == 1:
            if c == "*" and nxt == "/":
                state = 0
                out += [" ", " "]
                i += 2
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        out.append(c)
        if c == "\\":
            out.append(text[i + 1] if i + 1 < n else "")
            i += 2
            continue
        if (state == 3 and c == '"') or (state == 4 and c == "'"):
            state = 0
        i += 1
    return "".join(out)


SIG = re.compile(
    r"(?m)^(?P<pre>(?:static\s+|inline\s+|_Noreturn\s+)*"
    r"[A-Za-z_][\w\s\*]*?\s*(?:__attribute__\s*\(\([^)]*\)\)\s*)?"
    r"\b(?P<name>[A-Za-z_]\w*)\s*\((?P<args>[^;{}]*)\))\s*\{"
)


def collect(code: str):
    funcs, seen = [], set()
    for m in SIG.finditer(code):
        name = m.group("name")
        if name in CTRL or name in seen:
            continue
        seen.add(name)
        start = code.count("\n", 0, m.start("pre")) + 1
        off = m.end() - 1
        depth, end_off = 0, None
        for k in range(off, len(code)):
            if code[k] == "{":
                depth += 1
            elif code[k] == "}":
                depth -= 1
                if depth == 0:
                    end_off = k
                    break
        end = code.count("\n", 0, end_off) + 1 if end_off else start
        funcs.append(dict(line=start, end=end, span=end - start + 1, name=name,
                          static=bool(re.match(r"static\b", m.group("pre").strip())),
                          body=code[m.start():end_off + 1] if end_off else ""))
    return funcs


def deps_of(body: str):
    hits = {}
    for call in set(re.findall(r"\b([a-z_][a-z0-9_]*)\s*\(", body)):
        best = None
        for p, mod in PREFIX.items():
            if call.startswith(p) and (best is None or len(p) > len(best[0])):
                best = (p, mod)
        if best:
            hits.setdefault(best[1], set()).add(call)
    return hits


def count_external_refs(name: str, files):
    """在其它 .c 文件里的调用次数（>0 说明已被别的模块使用）。"""
    pat = re.compile(r"\b" + re.escape(name) + r"\s*\(")
    return sum(len(pat.findall(p.read_text(encoding="utf-8", errors="replace")))
               for p in files if p.suffix == ".c")


def header_decls(name: str, headers):
    """声明该函数的头文件（空 = 无任何头文件声明）。"""
    pat = re.compile(r"\b" + re.escape(name) + r"\s*\(")
    return [h.as_posix() for h in headers
            if h.suffix == ".h" and pat.search(h.read_text(encoding="utf-8", errors="replace"))]


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    scan_all = "--scan" in sys.argv
    target = Path(args[0] if args else "main/main.c")
    if not target.exists():
        print(f"找不到文件: {target}")
        return 2

    raw = target.read_text(encoding="utf-8", errors="replace")
    code = blank_comments(raw)
    lines = raw.splitlines()
    funcs = collect(code)

    pool = []
    for pat in ("main/*.c", "components/*/*.c", "components/*/include/*.h", "main/*.h"):
        pool += list(Path(".").glob(pat))
    pool = [p for p in pool if p.as_posix() != target.as_posix()] if pool else []

    body_total = sum(f["span"] for f in funcs)
    print(f"# {target}  —— 总行 {len(lines)} ｜ 函数 {len(funcs)} 个 ｜ 函数体合计 "
          f"{body_total} 行（{body_total * 100 // max(len(lines), 1)}%）")
    print()
    print(f"{'行区间':<16}{'行数':>5} {'可见性':<8}{'外调':>5}  函数名 / 头文件声明")
    print("-" * WIDTH)
    for f in sorted(funcs, key=lambda x: -x["span"]):
        vis = "static" if f["static"] else "extern"
        ext = count_external_refs(f["name"], pool) if pool else 0
        hdrs = header_decls(f["name"], pool) if pool else []
        note = ""
        if not f["static"]:
            note = ("  ← 头文件: " + ",".join(hdrs)) if hdrs else "  ← 🔴 无任何头文件声明"
        print(f"L{f['line']}-{f['end']:<11}{f['span']:>5} {vis:<8}{ext:>5}  {f['name']}{note}")

    print()
    print("=" * WIDTH)
    print("逐函数模块调用面（判断职责归属的依据）")
    print("=" * WIDTH)
    for f in sorted(funcs, key=lambda x: -x["span"]):
        hits = deps_of(f["body"])
        parts = []
        for mod in ORDER:
            if mod in hits:
                s = sorted(hits[mod])
                shown = ",".join(s[:4]) + ("…" if len(s) > 4 else "")
                parts.append(f"{mod}({len(s)}:{shown})")
        print(f"L{f['line']:<5} {f['span']:>4}行  {f['name']}")
        print(f"        → {' | '.join(parts) if parts else '(无模块调用：纯编排/纯计算)'}")

    print()
    print("=" * WIDTH)
    print("顶层定义（非函数：宏 / 文件级 static 对象 / 类型）")
    print("=" * WIDTH)
    clines = code.splitlines()
    for i, line in enumerate(clines):
        s = line.strip()
        if re.match(r"^#define\s+[A-Za-z_]\w+", s):
            print(f"  L{i + 1:>5} #define   {s[8:80]}")
    for i, line in enumerate(clines):
        s = line.strip()
        if re.match(r"^static\s+[A-Za-z_][\w\s\*]*\s+\w+(\[[^\]]*\])?\s*(=|;)", s) and "(" not in s:
            print(f"  L{i + 1:>5} static    {s[:80]}")
        elif re.match(r"^typedef\s+(struct|enum|union)", s):
            print(f"  L{i + 1:>5} 类型      {s[:80]}")

    if scan_all:
        print()
        print("=" * WIDTH)
        print("全仓库 main/ + components/ 概览")
        print("=" * WIDTH)
        for p in sorted(set(pool)):
            if p.suffix != ".c":
                continue
            t = blank_comments(p.read_text(encoding="utf-8", errors="replace"))
            fs = collect(t)
            tot = t.count("\n") + 1
            print(f"  {p.as_posix():<42} {len(fs):>3} 函数  {tot:>5} 行")
    return 0


if __name__ == "__main__":
    sys.exit(main())

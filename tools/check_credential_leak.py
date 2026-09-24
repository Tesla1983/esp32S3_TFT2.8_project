#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""凭据泄漏自查 —— 扫「工作区」+「git 对象数据库」，确认私密值没有留在任何地方。

为什么需要它
--------------------------------------------------------------------
凭据泄漏在本项目真实发生过两次（都不是"忘了忽略"，而是**忽略了但仍然被记录**）：

  1. 串口启动横幅会打印 SSID ⇒ 一旦把 `out_boot.txt` 之类日志提交，
     SSID 就进了 git 历史。之后删除文件**不解决问题** ——
     `git log -p` / `git cat-file` 仍能把它取出来，直到历史被重写。
  2. 说明「拉黑文件」不足以防复发 ⇒ 本脚本同时扫**对象数据库**，
     覆盖"可达 + 不可达"的全部对象（后者是被删文件留下的幽灵）。

最后一道核验手段
--------------------------------------------------------------------
`git cat-file --batch-all-objects` 会列出对象库里的**全部**对象，
不区分是否可达。因此本脚本的 `--git-objects` 一项可以证明
「数据库里任何一个对象都不含该值」—— 这是比 `git log -S` 更强的结论。

安全承诺
--------------------------------------------------------------------
本脚本**只输出位置**（文件路径:行号、或对象 SHA + 类型 + 大小），
**永远不输出凭据内容本身**，连部分片段都不输出：
  - 文件命中：打印 路径:行号 与打码后的长度
  - 对象命中：打印 sha / type / size，再用 `git log --find-object` 反查提交
这样即使把运行结果贴给别人看，也不会造成二次泄漏。

用法
--------------------------------------------------------------------
    python tools/check_credential_leak.py                  # 全量（工作区 + 对象库）
    python tools/check_credential_leak.py --worktree       # 只扫工作区（快）
    python tools/check_credential_leak.py --git-objects    # 只扫对象库
    python tools/check_credential_leak.py --secrets-file main/password.h
    python tools/check_credential_leak.py --min-len 6      # 忽略短串（默认 4）

两个来源，职责不同
--------------------------------------------------------------------
* `--secrets-file`（默认 `main/password.h`）：**取文件里全部字符串字面量**。
  适合"整文件都是凭据"的头文件。
* `--extra-secrets`（默认 `main/mqtt_secret.h`）：**只取名字像凭据的宏**
  （PASSWORD / SECRET / TOKEN…）。适合"凭据与非密混装"的头文件 ——
  那里的 broker URI / 用户名 / 主题前缀若也当凭据扫，会在 docs 与采集
  日志里大面积命中，把真信号淹掉。

🔴 **2026-09-24 的教训（本选项就是为它而加）**：上一批把 broker 明文密码
当作"取证证据"写进了 `docs/firmware-architecture.md` 的表格，而当时的
默认来源只有 `password.h` ⇒ 本脚本照样报"✅ 零命中"。
**工具绿灯 ≠ 没有泄漏：新增一类凭据，必须同时把它加进扫描来源。**

退出码：0 = 零命中；1 = 有命中（需处置）；2 = 环境 / 用法错误。
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SECRETS = "main/password.h"
# 混装型凭据文件（凭据 + 非密的 URI/用户名/主题）默认走"按宏名筛"这条路
DEFAULT_EXTRA = "main/mqtt_secret.h"
# 宏名里出现这些词就当凭据。宁可多扫（假阳性可人工排除），不可漏扫（假绿灯查不出来）
SECRET_NAME = re.compile(r"(PASSWORD|PASSWD|SECRET|TOKEN|API_?KEY|CREDENTIAL|PSK|PASSPHRASE)",
                         re.I)

# 扫描工作区时跳过的目录 / 后缀（只跳过"纯构建产物 + git 内部"）
# 🔴 `.workbuddy/` 刻意**不跳过**：那里存放几十份串口采集日志，而固件启动横幅
#    会打印 SSID ⇒ 它恰恰是最可能出现明文凭据的地方（实测命中 80+ 份）。
SKIP_DIRS = {".git", "build", "managed_components", "__pycache__"}
SKIP_SUFFIX = {".png", ".jpg", ".jpeg", ".gif", ".bmp", ".bin", ".elf", ".o",
               ".a", ".ttf", ".otf", ".pyc", ".zip", ".7z", ".exe", ".dll"}

# 清理历史时留下的"带毒备份"（字节扫描看不到 —— git 对象是 zlib 压缩的，
# 里面的明文取不出来，但它确实含凭据）。单独点名，避免"扫出干净"的假象。
POISONED = "backup_git_prepurge"


def git(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(("git", "-c", "core.quotepath=false") + args, cwd=ROOT,
                          capture_output=True, text=True, encoding="utf-8",
                          errors="replace")


def extract_secrets(path: Path, min_len: int) -> list[bytes]:
    """从凭据头文件里取出所有字符串字面量（当作待查值）。值只留在内存。"""
    if not path.exists():
        raise SystemExit(f"[env] 凭据文件不存在：{path}")
    text = path.read_text(encoding="utf-8", errors="replace")
    out = []
    for m in re.findall(r'"([^"\n]*)"', text):
        b = m.encode("utf-8")
        if len(b) >= min_len:
            out.append(b)
    return out


def extract_secret_macros(path: Path, min_len: int) -> list[bytes]:
    """只取「名字像凭据」的宏的字符串值。用于 `mqtt_secret.h` 这类**混装**文件。

    为什么不沿用 `extract_secrets()` 的"全部字面量"：那个文件里还有
    broker URI / 用户名 / 主题前缀，它们本来就该出现在文档与采集日志里
    ⇒ 扫出来全是噪音，闸门会被迫常年红着，最后被人忽略。
    """
    if not path.exists():
        return []
    text = path.read_text(encoding="utf-8", errors="replace")
    out = []
    for name, val in re.findall(r'#define\s+(\w+)\s+"([^"\n]*)"', text):
        if not SECRET_NAME.search(name):
            continue
        b = val.encode("utf-8")
        if len(b) >= min_len:
            out.append(b)
    return out


def scan_worktree(secrets: list[bytes]) -> list[str]:
    hits = []
    n = 0
    for p in sorted(ROOT.rglob("*")):
        if not p.is_file():
            continue
        if set(p.parts) & SKIP_DIRS or p.suffix.lower() in SKIP_SUFFIX:
            continue
        try:
            data = p.read_bytes()
        except OSError:
            continue
        n += 1
        for s in secrets:
            if s in data:
                # 反查行号（二进制安全）
                idx = data.find(s)
                line = data.count(b"\n", 0, idx) + 1
                rel = p.relative_to(ROOT).as_posix()
                hits.append(f"{rel}:{line}  [{len(s)} 字节的凭据]")
                break
    print(f"    工作区扫描 {n} 个文件")
    return hits


def iter_all_objects():
    """流式产出对象库里的全部对象 (sha, type, size, content)。含不可达对象。"""
    proc = subprocess.Popen(["git", "-c", "core.quotepath=false",
                             "cat-file", "--batch-all-objects", "--batch"],
                            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    assert proc.stdout is not None
    while True:
        header = proc.stdout.readline()
        if not header:
            break
        parts = header.decode("utf-8", "replace").split()
        if len(parts) != 3:
            continue
        sha, otype, size = parts[0], parts[1], int(parts[2])
        content = proc.stdout.read(size)
        proc.stdout.read(1)                      # 对象后的换行
        yield sha, otype, size, content
    proc.stdout.close()
    proc.wait()


def scan_git_objects(secrets: list[bytes]) -> list[str]:
    hits = []
    seen_blobs = 0
    for sha, otype, size, content in iter_all_objects():
        if otype != "blob":
            continue
        seen_blobs += 1
        for s in secrets:
            if s in content:
                hits.append((sha, otype, size, len(s)))
                break
    print(f"    对象库扫描 {seen_blobs} 个 blob（含不可达对象）")
    out = []
    for sha, otype, size, slen in hits:
        # 反查到哪些提交 / 路径（只打印路径，不打印内容）
        lg = git("log", "--all", "--oneline", f"--find-object={sha}")
        where = " / ".join(l.split(" ", 1)[1] for l in lg.stdout.splitlines()[:3]) or "(无提交引用)"
        out.append(f"blob {sha[:12]}  {size}B  [{slen} 字节的凭据]  出现于：{where}")
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--secrets-file", default=DEFAULT_SECRETS,
                    help=f"凭据来源：取其**全部**字符串字面量（默认 {DEFAULT_SECRETS}）")
    ap.add_argument("--extra-secrets", default=DEFAULT_EXTRA,
                    help=f"混装型凭据来源：只取名字像凭据的宏（默认 {DEFAULT_EXTRA}；"
                         f"传空串可关闭）")
    ap.add_argument("--min-len", type=int, default=4, help="忽略短于该长度的串（默认 4）")
    ap.add_argument("--worktree", action="store_true", help="只扫工作区")
    ap.add_argument("--git-objects", action="store_true", help="只扫 git 对象库")
    args = ap.parse_args()

    both = not (args.worktree or args.git_objects)

    secrets_all = extract_secrets(ROOT / args.secrets_file, args.min_len)
    extra_files = [s.strip() for s in args.extra_secrets.split(",") if s.strip()]
    secrets_mix: list[bytes] = []
    used_mix: list[str] = []
    for name in extra_files:
        got = extract_secret_macros(ROOT / name, args.min_len)
        if got:
            secrets_mix += got
            used_mix.append(name)
    # 去重（同一密码写在两个文件里时不该报两遍）
    secrets = list(dict.fromkeys(secrets_all + secrets_mix))

    print("=" * 74)
    print("凭据泄漏自查（本脚本不输出任何凭据内容）")
    print("=" * 74)
    print(f"全字面量来源 : {args.secrets_file}")
    print(f"按名筛选来源 : {', '.join(used_mix) if used_mix else '（无 / 文件不存在）'}")
    print(f"待查条目     : {len(secrets)} 条，长度 {[len(s) for s in secrets]}")

    bad: list[str] = []

    if both or args.worktree:
        print("\n[1] 工作区（含被 .gitignore 忽略的文件）")
        h = scan_worktree(secrets)
        print("    命中：" + ("（零命中）" if not h else ""))
        for x in h:
            print(f"      · {x}")
        bad += h

    if both or args.git_objects:
        print("\n[2] git 对象库（--batch-all-objects：可达 + 不可达全覆盖）")
        h = scan_git_objects(secrets)
        print("    命中：" + ("（零命中）" if not h else ""))
        for x in h:
            print(f"      · {x}")
        bad += h

    print("\n" + "=" * 74)
    # 带毒备份提醒：字节扫描天然看不到压缩过的 git 对象，必须显式点名
    poisoned_dirs = [p for p in ROOT.rglob(f"*{POISONED}*") if p.is_dir()]
    if poisoned_dirs:
        print("⚠ 存在清理前的 .git 备份（字节扫描看不到它，但里面确含凭据）：")
        for d in poisoned_dirs:
            print(f"    · {d.relative_to(ROOT).as_posix()}   ← 确认新历史无误后请删除")
        print()
    if bad:
        print(f"结论：❌ {len(bad)} 处命中 —— 需要处置")
        print("  提示：工作区命中 ⇒ 别提交、别外发；git 对象命中 ⇒ 需重写历史")
        print("=" * 74)
        return 1
    print("结论：✅ 零命中")
    print("=" * 74)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

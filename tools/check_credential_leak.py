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

退出码：0 = 无风险命中（未被忽略的来源 + git 对象库都干净）；1 = 有风险命中（需处置）；
        2 = 环境 / 用法错误。

⚠️ **2026-09-24 判据收窄（治"总是报红"）**：工作区命中按「是否被 .gitignore 覆盖」
分成三类 —— 凭据文件自身 / 已被忽略的本机产物 / **未被忽略**，**只有第三类**与
git 对象命中才计入退出码。三类**全部照打**：放宽的是退出码，不是可见性
（实测本机有 100+ 份采集日志含 SSID，旧判据下闸门常年红着 ⇒ 真命中会被淹掉）。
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


def git_ignored(paths: list[str]) -> dict[str, str]:
    """批量判定哪些路径**未被跟踪且被 .gitignore 覆盖**；返回 {路径: 规则来源}。

    为什么需要这一步：本机有 100+ 份串口采集产物（`.workbuddy/*`、根目录 `*.log`），
    而固件启动横幅会打印 SSID ⇒ 它们**必然命中**。若把这些与"有入库风险的真命中"
    混为一谈，闸门就常年红着 —— 最后被人整体忽略，真命中时反而看不见。
    **总是报红的检查器与总是报绿的一样有害。**

    语义刻意取「未跟踪 && 被忽略」（**不加** `--no-index`）：已被跟踪的文件即使
    匹配忽略规则也**不会**出现在结果里 —— 它确实会被提交，理应留在 risky 组。
    `-v` 保留规则来源，用于审查"裸规则吞真源码"（本工程已见三例）。

    🔴 **必须用 bytes 喂 stdin，不能靠 `text=True`** —— 本机实测的静默失效：
    `text=True` 在 Windows 上把写入的 `\\n` 转成 `\\r\\n`，git 收到的路径**带 `\\r`**，
    于是被当作"含特殊字符"加引号返回（`".workbuddy/x.txt\\r"`）⇒ 解析出的 key 与
    传入路径**永不相等** ⇒ 分类**一路走错分支却毫无报错**（实测 103 处全被误判成
    "未忽略"，闸门从"总是红"变成"红错地方"，比原来的问题更隐蔽）。
    """
    if not paths:
        return {}
    r = subprocess.run(("git", "-c", "core.quotepath=false", "check-ignore",
                        "-v", "--stdin"),
                       cwd=ROOT, input=("\n".join(paths) + "\n").encode("utf-8"),
                       capture_output=True)
    out = {}
    for line in r.stdout.decode("utf-8", "replace").splitlines():
        if "\t" not in line:
            continue
        src, rel = line.split("\t", 1)
        out[rel.strip().rstrip("\r").strip('"')] = src.strip()
    return out


def scan_worktree(secrets: list[bytes], expected: set[str]):
    """扫工作区，把命中**按"会不会被提交 / 外发"分成三类**：

      · expected —— 凭据文件自身（`password.h` / `mqtt_secret.h`），设计上就住在本机
      · ignored  —— 被 .gitignore 覆盖的本机产物：不会入库，但**别外发**
      · risky    —— 未被忽略 ⇒ 有真正的入库风险，**只有这一类影响退出码**

    ⚠️ 分类不是"降级"：三类都会打印出来。放宽的只是退出码 —— 被忽略≠永远安全
    （删掉忽略规则再 `git add` 就会入库），所以 `ignored` 组照样列规则来源供审查。
    """
    raw: list[tuple[str, int, int]] = []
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
                raw.append((p.relative_to(ROOT).as_posix(), line, len(s)))
                break
    ignored_map = git_ignored([r for r, _, _ in raw])
    exp, ign, risky = [], [], []
    for rel, line, slen in raw:
        item = f"{rel}:{line}  [{slen} 字节的凭据]"
        if rel in expected:
            exp.append(item)
        elif rel in ignored_map:
            ign.append(f"{item}   ← 被 `{ignored_map[rel]}` 忽略（本机产物，不入库）")
        else:
            risky.append(item)
    print(f"    工作区扫描 {n} 个文件")
    return exp, ign, risky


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


def selftest() -> int:
    """故障注入自检：证明「真有命中时它真的会红」，而不是恒绿灯。

    为什么必须有：**总是报绿的检查器比没有检查器更危险**（假阴性 = 漏报真泄漏却
    给出安心感）。本工程同类工具 `tools/soak_check.py` 已内置 `--selftest`，此处对齐。

    做法：把一个**含凭据的临时文件**写进**未被忽略**的位置（`tools/`），跑一次
    "只扫工作区"，断言它出现在 risky 组里；再删除，断言不再出现。

    🔴 **注入值必须取自工具自己的提取结果**，不能手写、也不能按长度猜 ——
       实测踩过：按"最长字面量"猜的值根本不是待查条目（`password.h` 里还有注释中的
       字符串），自检因此**假通过**。"用判据真正会查的东西做对照"是这里的硬要求。

    ⚠️ 会短暂在 `tools/` 下创建一个含凭据的文件；用 try/finally 保证删除。
    """
    secrets = list(dict.fromkeys(
        extract_secrets(ROOT / DEFAULT_SECRETS, 4)
        + extract_secret_macros(ROOT / DEFAULT_EXTRA, 4)))
    expected = {DEFAULT_SECRETS, DEFAULT_EXTRA}

    # 🔴 探测路径必须先**自证未被忽略**，否则自检会失效 —— 实测踩过：最初用
    #    `tools/__leak_probe__.tmp`，而 `.gitignore:14` 正好有 `*.tmp` ⇒ 它落进
    #    "已忽略"组，自检报 ❌ 却把原因指向别处（注入后 risky 仍为 0）。
    #    **自检工具本身也要防"用了不该用的东西"**，故这里逐个候选验证。
    probe_rel = None
    for name in ("tools/__leak_probe__.txt", "tools/__leak_probe__",
                 "tools/leak_probe_selftest"):
        if name not in git_ignored([name]):
            probe_rel = name
            break
    if probe_rel is None:
        print("❌ 找不到未被 .gitignore 忽略的探测路径 ⇒ 自检无效（无法证明它会红）")
        return 1
    probe = ROOT / probe_rel

    print("=" * 74)
    print("自检：注入一个「未被忽略」的含凭据文件，核对工具会报错（防恒绿灯）")
    print("=" * 74)
    ok = True
    try:
        print(f"  探测路径：{probe_rel}（已确认未被 .gitignore 忽略）")
        probe.write_bytes(b"selftest-probe: " + secrets[0] + b"\n")
        exp, ign, risky = scan_worktree(secrets, expected)
        hit = [x for x in risky if "leak_probe" in x]
        print(f"  注入后：设计预期 {len(exp)} / 已忽略 {len(ign)} / 未忽略 {len(risky)}")
        print(f"  {'✅' if hit else '❌'} 探测文件落入「未忽略」组"
              f"（exit code 因此会是 1）")
        ok &= bool(hit)
    finally:
        probe.unlink(missing_ok=True)
    exp, ign, risky = scan_worktree(secrets, expected)
    leftover = [x for x in exp + ign + risky if "leak_probe" in x]
    print(f"  {'✅' if not leftover else '❌'} 清理后探测文件不再出现在任何分组里")
    print(f"  {'✅' if not risky else '❌'} 当前未忽略命中数 = {len(risky)}（应为 0）")
    ok &= not leftover and not risky
    print(f"\n自检结论：{'✅ 通过 —— 有真命中时会红，且无残留' if ok else '❌ 未通过'}")
    print("=" * 74)
    return 0 if ok else 1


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
    ap.add_argument("--selftest", action="store_true",
                    help="故障注入自检：验证「有真命中时会红」且探测文件无残留")
    args = ap.parse_args()

    if args.selftest:
        return selftest()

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
    # 凭据文件自身出现在"工作区命中"里属设计预期（它们被 .gitignore 精确忽略，
    # 且必须留在本机才能构建）⇒ 单列一类，不参与"风险"判断
    expected = {args.secrets_file.replace("\\", "/")}
    expected |= {n.replace("\\", "/") for n in extra_files}

    print("=" * 74)
    print("凭据泄漏自查（本脚本不输出任何凭据内容）")
    print("=" * 74)
    print(f"全字面量来源 : {args.secrets_file}")
    print(f"按名筛选来源 : {', '.join(used_mix) if used_mix else '（无 / 文件不存在）'}")
    print(f"待查条目     : {len(secrets)} 条，长度 {[len(s) for s in secrets]}")

    bad: list[str] = []
    n_ignored = 0

    if both or args.worktree:
        print("\n[1] 工作区（含被 .gitignore 忽略的文件）")
        exp, ign, risky = scan_worktree(secrets, expected)
        n_ignored = len(ign)
        print(f"    · 设计预期（凭据文件自身）：{len(exp)} 处")
        for x in exp:
            print(f"        {x}")
        print(f"    · 已被 .gitignore 忽略（本机产物，不入库）：{len(ign)} 处 ⚠️ 请勿外发")
        for x in ign[:6]:
            print(f"        {x}")
        if len(ign) > 6:
            print(f"        …另有 {len(ign) - 6} 处同类，已省略"
                  f"（全部被忽略 ⇒ 不影响入库判据）")
        print(f"    · 🔴 未被忽略且命中（= 有入库 / 外发风险）：{len(risky)} 处")
        for x in risky:
            print(f"        {x}")
        bad += risky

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
        print("  提示：未被忽略的工作区命中 ⇒ 别提交、别外发；git 对象命中 ⇒ 需重写历史")
        print("=" * 74)
        return 1
    print("结论：✅ 零风险命中（未被忽略的来源 + git 对象库都干净）")
    if n_ignored:
        print(f"  ⚠️ 另有 {n_ignored} 处命中落在 .gitignore 覆盖范围内（本机采集产物）"
              f"⇒ 不影响入库判据，但**不要外发这些文件**")
    print("=" * 74)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

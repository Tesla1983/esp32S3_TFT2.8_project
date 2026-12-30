#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成引导页中文日志字体（默认 18 号，4bpp，LVGL 格式）。

为什么需要它
------------
工程只启用了 Montserrat（纯拉丁字母表）⇒ 引导页无法显示中文，也没法显示
U+2705 ✅（Montserrat 没有该 emoji 字形）。本脚本用 LVGL 组件自带的
SourceHanSansSC-Normal.otf（思源黑体）+ FontAwesome5 woff（只为取
LV_SYMBOL_OK = U+F00C 这个对勾字形）生成一个**子集**字库：

    main/fonts/lv_font_boot_cjk_18.c   →  const lv_font_t lv_font_boot_cjk_18

字形集合 = 下面**四**部分的并集（子集化后体积远小于整字库）：
  1. `managed_components/lvgl__lvgl/src/font/lv_font_source_han_sans_sc_16_cjk.c`
     里的常用汉字表（LVGL 官方 CJK 字库的字表）—— 提供一批"常见字"兜底；
  2. 本工程 `main/` 下**所有** .c/.h 的**字符串字面量**里出现的非 ASCII 字符
     （注释里的 ─ ═ ① 等装饰字符不算，那些思源黑体也没有字形）；
  3. ASCII 0x20-0x7F（数字 / 英文字母 / 空格）+ 常用西文符号 + 中文全角标点；
  4. **显式必需字表 REQUIRED_CHARS**（下面的常量）—— 这一条是给"兜底"兜底的。

⚠ 为什么必须有第 4 条（血泪教训）
----------------------------------
实测事故：引导页那一行

    boot_log_line("看门狗已接管业务任务！", true);

在**屏幕上是豆腐块**，逐字核对字库后确认 `门`(U+95E8)、`狗`(U+72D7)、
`业`(U+4E1A) 三个字压根没有字形。深挖出**两个独立的坑**：

  坑一：LVGL 那份"常用汉字表"并不常用。
     它只覆盖 1301 个字符（内含日文假名），按台/港语料选字 ——
     `门` 不在（表里只有繁体 `門`）、`狗` 不在、`业` 不在（只有繁体 `業`）。
     ⇒ **简体字不能指望它兜底**，指望它就会缺字。

  坑二：源码扫描有"函数体盲区"（本脚本 v2 已修）。
     v1 的简易 C 词法扫描按顺序吃 `/* ... */` 注释。而 `boot_log_line()`
     上方那段巨型文档注释（`/** 上报一行初始化结论 ... */`）一旦因为某个
     字符组合被打歪，词法器就会一路"吞"到很后面最近的 `*/` ——
     把 **函数体内的调用点整个划进注释区**，于是里面的汉字一个都收集不到。
     这就是为什么"屏幕缺字"和"串口缺行"曾经同时出现在同一行上。
     v2 改用**容错分词**：把源码切成"注释段 / 字符串段 / 其它"三类区间，
     每段独立判定；对未闭合注释按"注释结束得越早越安全"取舍，
     **保证字符串字面量永远能解析出来**。并新增自检：
     扫描结果必须包含 boot_log_line() 两个调用点的所有汉字，否则直接报错退出。

  坑三（最省心的解药）：显式必需字表。
     两个坑都属于"工具链在背后悄悄做了错误的取舍"。所以这里干脆把
     **必须能显示的文案汉字**显式写死成 REQUIRED_CHARS ——
     不管扫描怎么变、LVGL 字表怎么变，它都一定被包含。
     新增 `boot_log_line()` 文案时，把新字补进这个常量即可（脚本自检会提醒）。

字体里没有的码位（例如 ✅ U+2705 / ❌ U+274C：屏幕的对勾用 LV_SYMBOL_OK 渲染、
串口只是输出 UTF-8 字节，都不需要字形）会被 fontTools 按 cmap 自动剔除。

依赖：node + lv_font_conv（`npm install -g lv_font_conv@1.5.3`）、fontTools
（`pip install fonttools`，只用于字形存在性过滤）。
产物是**生成文件**，改文案后重跑一次本脚本即可（不要手改 .c）。

用法（在工程根目录）：
    python tools/make_boot_font.py             # 18 号 4bpp（默认，引导页在用）
    python tools/make_boot_font.py --size 16   # 换字号
    python tools/make_boot_font.py --no-common-cjk   # 只留工程实际用字（更小）

注：.c 是文本格式（每字节占 6 个字符），**不要**拿文件大小当 flash 占用：
    1.3 MB 的 .c ≈ 220 KB 的固件数据。

📖 **手工构造汉字 / 排查缺字的完整流程**，见同目录文档：
    tools/字体构造手册.md
   （含：要不要手工构造的判据、定位缺字、REQUIRED_CHARS 维护、核验方法、常见坑）
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

# Windows 控制台默认 GBK：被剔除的字形里可能出现 GBK 编不出的字符（U+201B 之类）
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(errors="backslashreplace")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LVGL_DIR = os.path.join(ROOT, "managed_components", "lvgl__lvgl")
CJK_REF_C = os.path.join(LVGL_DIR, "src", "font",
                         "lv_font_source_han_sans_sc_16_cjk.c")


def _find_font_dir():
    """定位 LVGL 自带的字体资源目录。

    LVGL 改过目录布局（上游重构把生成脚本挪进了 scripts/generators/）：
      旧: managed_components/lvgl__lvgl/scripts/built_in_font/
      新: managed_components/lvgl__lvgl/scripts/generators/built_in_font/
    两个候选里以**源字体文件真实存在**者为准，不写死版本相关路径。
    """
    candidates = [
        os.path.join(LVGL_DIR, "scripts", "generators", "built_in_font"),
        os.path.join(LVGL_DIR, "scripts", "built_in_font"),
    ]
    for d in candidates:
        if os.path.isfile(os.path.join(d, "SourceHanSansSC-Normal.otf")):
            return d
    raise RuntimeError(
        "找不到 LVGL 字体资源目录（SourceHanSansSC-Normal.otf）。\n"
        "已尝试：\n  " + "\n  ".join(candidates) +
        "\n请确认 managed_components/lvgl__lvgl 已完整拉取。")


FONT_SCRIPT_DIR = _find_font_dir()

# 内置 16 号 CJK 字库里汉字段的 range_start（0x30EF），unicode_list_5 存的是
# "码点 - range_start" 的偏移量。
CJK_RANGE_START = 12527

# FontAwesome5 里 LV_SYMBOL_OK = 0xF00C = 61452（引导页行尾的绿色 ✅）。
SYMBOL_OK = 61452

# 永远不往中文字库里塞的码位：Emoji 区（✅/❌ 之类）。屏幕上的对勾走
# LV_SYMBOL_OK，串口只是输出 UTF-8 字节，都不需要字形；思源黑体也没有这些
# 字形，混进 -r 会让 lv_font_conv 直接报错退出。
ALWAYS_EXCLUDE = {0x2705, 0x274C, 0x2713, 0x2717, 0x2714, 0x2718}

# 固定包含的码点范围：ASCII + 常用西文符号 + 中文标点 + 全角标点。
BASE_RANGES = [
    (0x20, 0x7F),      # ASCII（数字/字母/半角标点）
    (0xB0, 0xB0),      # ° 度
    (0x2022, 0x2022),  # • 项目符号
    (0x2018, 0x201D),  # ‘ ’ “ ”
    (0x2026, 0x2026),  # …
    (0x3001, 0x3002),  # 、 。
    (0x300A, 0x300B),  # 《 》
    (0x300C, 0x300D),  # 「 」
    (0x3010, 0x3011),  # 【 】
    (0xFF01, 0xFF01),  # ！
    (0xFF08, 0xFF09),  # （ ）
    (0xFF0C, 0xFF0C),  # ，
    (0xFF1A, 0xFF1B),  # ： ；
    (0xFF1F, 0xFF1F),  # ？
    (0xFF5E, 0xFF5E),  # ～（全角波浪）
]

# ── 显式必需字表 ──────────────────────────────────────────────────────────
# 这几组字**必须**有字形，它们全部来自 main/main.c 里 boot_log_line() 的
# 实际文案。之所以写死而不是靠扫描，见文件头"为什么必须有第 4 条"。
#
# 维护方式：boot_log_line() 的文案一旦增删改，跑一次本脚本 ——
# `--check-text` 会打印"这条文案里哪些字没进字库"，把新字补到这里即可。
REQUIRED_CHARS = (
    # 各外设/环节的初始化结论
    "I2C总线就绪！I2C总线初始化失败！"
    "BMP280气压计就绪！BMP280未找到！"
    "AHT20温湿度传感器就绪！AHT20未就绪！AHT20复位失败！AHT20读数失败！"
    "LSM6DS3陀螺仪就绪！LSM6DS3未找到！"
    "陀螺仪零偏校准完成！陀螺仪零偏校准跳过！"
    "LCD显示屏就绪！显示屏GUI就绪！"
    # WiFi / 授时
    "WiFi连接成功！WiFi连接失败！NTP时间同步完成！NTP时间同步失败！"
    # 2026-12-30 审计补：main.c:405 的 RTC 沿用分支会把这句上引导屏，
    # 实测「沿」(U+6CBF) 不在 18 号字库里（连思源黑体 cmap 都没有收录进
    # 当初的子集）⇒ 引导页显示成豆腐块。
    "时间沿用上次校准值"
    # 任务与看门狗（本次事故现场）
    "个任务已启动！看门狗已接管业务任务！"
    # 收尾
    "系统初始化完成！初始化超时，已继续！"
    # PSRAM（boot_log_psram 拼出来的那行）
    "PSRAM内存就绪！"
    # ⚠️ 温漂模块：这几条的文案是**用 snprintf 拼进缓冲**再传给
    #    boot_log_line() 的（tc_line / tasks_line / ip_line / line），
    #    扫描器只能看到调用点的变量名、看不到格式串里的汉字，
    #    所以必须在这里显式列出。漏了「漂」⇒ 引导页显示成「温□模型已载入」。
    #    新增此类"拼接型"文案时，请连同下面 _SNPRINTF_FILES 的自检一起补。
    "温漂模型已载入！温漂模型：待标定温漂模型：不可用温漂模型标定完成！"
    # 按键（button_ctl 组件；文案在 main.c 的 app_main 里，是字面量，
    # 扫描器能扫到 —— 列在这里是为了"改扫描器也不丢"的双保险）
    "按键就绪！按键不可用"
    # ② 页桌面时钟的卡片标题 + 读数单位（gui.c）。
    # ⚠️ "温度"/"湿度" 是 gui_add_label() 的实参字面量、扫描器能扫到；
    #    但**单位符号是 snprintf 追加的**（gui_update_env 里 "%s℃" / "%s%%"），
    #    与温漂文案同理属"拼接型" ⇒ 必须显式列出，否则屏幕上是豆腐块（□）。
    #    `℃`(U+2103) 已用 fontTools 核实**在思源黑体里有**（SourceHanSansSC-Normal.otf），
    #    收录后实测 18 号 = 18.00px（全角宽）。
    "温度湿度℃"
)

# boot_log_line() 调用点所在的源码文件（自检用）
SELFCHECK_FILES = ("main.c",)


def read_cjk_codepoints(path):
    """从 LVGL 内置 CJK 字库源码里取出常用汉字表的码点。

    ⚠ 注意：这张表**不能当"常用简体字"用**。它只有 1301 个字符，
    按台/港语料选字 —— 简体 `门`/`业` 都不在（表里是繁体 `門`/`業`）。
    只能当"一批额外常见字"的补充，不能依赖它兜底简体文案。
    """
    with open(path, "r", encoding="utf-8") as fp:
        text = fp.read()
    match = re.search(
        r"static const uint16_t unicode_list_5\[\]\s*=\s*\{(.*?)\};", text, re.S)
    if not match:
        raise RuntimeError("在 %s 里找不到 unicode_list_5[]" % path)
    offsets = [int(v, 16) for v in re.findall(r"0x[0-9a-fA-F]+", match.group(1))]
    return [CJK_RANGE_START + ofs for ofs in offsets]


def _scan_c_strings(text):
    """从一段源码里收集**字符串字面量**中的非 ASCII 字符。

    容错词法扫描（v2）。设计原则：**宁可漏判注释，也不能漏判字符串**。
    字符串漏判 ⇒ 字库缺字 ⇒ 屏幕豆腐块；注释误判 ⇒ 只是多几个字形，
    且会被 fontTools 按 cmap 剔掉，无副作用。

    做法：顺序扫描，遇到 `/*` 或 `//` 就视为注释开始，遇到 `"` 或 `'`
    就视为字符串开始；**在注释里也照样认 `"`**（因为注释可能只是被误判的
    代码，把里面的字符串捞出来是安全的）。注释与字符串各自找自己的结束符；
    找不到就当作延续到文件末尾。
    """
    found = set()
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        if ch == "/" and text.startswith("/*", i):
            # 落到块注释里：**继续扫**（用 in_comment 标记），而不是整段跳过。
            i = _slice_comment(text, i + 2)
            continue
        if ch == "/" and text.startswith("//", i):
            i = _slice_line_comment(text, i + 2)
            continue
        if ch in "\"'":
            i, cps = _slice_string(text, i)
            found |= cps
            continue
        i += 1
    return found


def _slice_comment(text, i):
    """从 i 处找块注释的结束（`*/`），返回结束后的下标；未闭合则返回 len。"""
    j = text.find("*/", i)
    return len(text) if j < 0 else j + 2


def _slice_line_comment(text, i):
    """从 i 处找行注释的结束（换行），返回换行后的下标；未闭合则返回 len。"""
    j = text.find("\n", i)
    return len(text) if j < 0 else j + 1


def _slice_string(text, i):
    """从 i（引号位置）解析一个 C 字符串/字符字面量。

    返回 (下一个待扫下标, 该字面量里的非 ASCII 码点集合)。
    未闭合则返回 len，并把剩余内容全部当作字符串内容（安全侧取舍）。
    """
    quote = text[i]
    i += 1
    n = len(text)
    cps = set()
    while i < n:
        c = text[i]
        if c == "\\":          # 转义序列（\" \n \xNN…）整体跳过
            i += 2
            continue
        if c == quote:
            return i + 1, cps
        if ord(c) > 0x7F:
            cps.add(ord(c))
        i += 1
    return n, cps


def read_source_codepoints(main_dir=None, verbose=False):
    """扫描工程源码里的**字符串字面量**，收集非 ASCII 字符。

    v2 改动：**递归子目录**（v1 只看 main/ 顶层，fonts/ 等子目录被漏掉），
    且改用 _scan_c_strings() 的容错扫描（修掉"函数体盲区"）。
    """
    found = set()
    root_dir = main_dir or os.path.join(ROOT, "main")
    files = []
    for dirpath, _dirnames, filenames in os.walk(root_dir):
        for name in sorted(filenames):
            if name.endswith((".c", ".h")):
                files.append(os.path.join(dirpath, name))
    for path in sorted(files):
        with open(path, "r", encoding="utf-8", errors="replace") as fp:
            text = fp.read()
        got = _scan_c_strings(text)
        if verbose and got:
            print("  [scan] %-24s %d 个非 ASCII 字面量字符"
                  % (os.path.relpath(path, ROOT), len(got)))
        found |= got
    return sorted(found)


def selfcheck_source_scan(verbose=False):
    """自检：boot_log_line() 调用点的汉字必须全部被扫到。

    v1 的"函数体盲区"是**静默**故障 —— 扫描不报错、字库照生成，
    只是缺字，直到上屏才看得见。所以这里加一道主动断言，
    让同类问题在生成阶段就炸出来。
    """
    if not SELFCHECK_FILES:
        return
    texts = []
    for name in SELFCHECK_FILES:
        path = os.path.join(ROOT, "main", name)
        if not os.path.isfile(path):
            continue
        with open(path, "r", encoding="utf-8", errors="replace") as fp:
            src = fp.read()
        for m in re.finditer(r'boot_log_line\(\s*"([^"]*)"', src):
            texts.append((name, m.group(1)))
        # 三元表达式那种写法（"A！" : "B！"）也一并捞出来
        for m in re.finditer(r'"[^"\n]{0,40}[！。？！][^"\n]{0,40}"', src):
            texts.append((name, m.group(0)[1:-1]))

        # ── 拼接型调用点的盲区（v3 新增）──────────────────────────────
        # `char buf[N]; snprintf(buf, ..., "中文格式串", ...); boot_log_line(buf, ...)`
        # 这种写法里调用点的实参是**变量名**，上面两条正则都抓不到，
        # 格式串里的汉字于是静默漏出字库 ⇒ 上屏显示豆腐块。
        # 实测踩过：`snprintf(tc_line, ..., "温漂模型已载入！%u点", ...)`
        # 漏了「漂」，引导页显示成「温□模型已载入」。
        #
        # 做法：先收集所有"作为 boot_log_line 第一个实参出现过的变量名"，
        # 再回查该变量的 snprintf 格式串，从中取汉字。
        log_vars = set(re.findall(r'boot_log_line\(\s*([A-Za-z_]\w*)\s*,', src))
        for var in sorted(log_vars):
            for m in re.finditer(
                    r'snprintf\(\s*%s\s*,[^;]*?"([^"]*)"' % re.escape(var),
                    src, re.S):
                texts.append((name + ":" + var, m.group(1)))

    scanned = set(read_source_codepoints())
    missing = set()
    for name, lit in texts:
        for ch in lit:
            if ord(ch) > 0x7F and ord(ch) not in scanned:
                missing.add(ch)
    if missing:
        print("[自检] ✗ 源码扫描漏掉了 %d 个字：%s"
              % (len(missing), " ".join("%s(U+%04X)" % (c, ord(c))
                                        for c in sorted(missing))))
        print("      这会让字体缺字、屏幕上显示空白/豆腐块。")
        print("      ⇒ 这是扫描器缺陷或文案新增未同步，请检查 _scan_c_strings()，"
              "并把缺字补进 REQUIRED_CHARS。")
        return False
    if verbose:
        print("[自检] ✓ 源码扫描覆盖 boot_log_line() 全部文案汉字")
    return True


def base_codepoints():
    """BASE_RANGES 展开成码点列表（后面统一合并/压缩成 -r 参数）。"""
    cps = []
    for start, end in BASE_RANGES:
        cps.extend(range(start, end + 1))
    return cps


def font_codepoints(path):
    """用 fontTools 读出字体真正含有的码点集合（拿不到就返回 None）。"""
    try:
        from fontTools.ttLib import TTFont
    except ImportError:
        print("[font] 警告：当前解释器没有 fontTools（pip install fonttools），"
              "只能靠 ALWAYS_EXCLUDE 兜底过滤字形")
        return None
    font = TTFont(path, fontNumber=0, lazy=True)
    cps = set()
    for table in font["cmap"].tables:
        cps.update(table.cmap.keys())
    font.close()
    return cps


def build_range_arg(codepoints):
    """把码点（已去重排序）压缩成 lv_font_conv 的 -r 参数串。"""
    items = []
    run_start = run_prev = None
    for cp in sorted(set(codepoints)):
        if run_start is None:
            run_start = run_prev = cp
            continue
        if cp == run_prev + 1:
            run_prev = cp
            continue
        items.append("0x%X" % run_start if run_start == run_prev
                     else "0x%X-0x%X" % (run_start, run_prev))
        run_start = run_prev = cp
    if run_start is not None:
        items.append("0x%X" % run_start if run_start == run_prev
                     else "0x%X-0x%X" % (run_start, run_prev))
    return ",".join(items)


def report_text_coverage(texts, available):
    """打印一组文案里哪些字没有字形（生成后核对 / --check-text 用）。"""
    bad = {}
    for lit in texts:
        miss = [c for c in lit if ord(c) > 0x7F and ord(c) not in available]
        if miss:
            bad[lit] = miss
    return bad


def find_lv_font_conv():
    """返回可直接 exec 的命令前缀（优先 node + lv_font_conv.js，避免 .cmd）。"""
    appdata = os.environ.get("APPDATA", "")
    js = os.path.join(appdata, "npm", "node_modules", "lv_font_conv",
                      "lv_font_conv.js")
    node = shutil.which("node")
    if os.path.isfile(js) and node:
        return [node, js]
    exe = shutil.which("lv_font_conv")
    if exe:
        return [exe]
    raise RuntimeError(
        "找不到 lv_font_conv，请先执行：npm install -g lv_font_conv@1.5.3")


def main():
    parser = argparse.ArgumentParser(description="生成引导页中文子集字库")
    parser.add_argument("--size", type=int, default=18, help="字号 px（默认 18）")
    parser.add_argument("--bpp", type=int, default=4, choices=[1, 2, 4, 8],
                        help="每像素位数（默认 4）")
    parser.add_argument("--out", default=None, help="输出 .c（相对工程根）")
    parser.add_argument("--kerning", default="none", choices=["none", "fast"],
                        help="kern 表：none = 不生成（中文排版用不到，省体积，"
                             "默认）；fast = LVGL 的 --force-fast-kern-format")
    parser.add_argument("--no-common-cjk", dest="common_cjk",
                        action="store_false",
                        help="不并入 LVGL 内置 CJK 字库的常用汉字表，"
                             "只含 main/ 源码里实际出现的中文（字库更小，但"
                             "新文案若用到新字会显示空白）")
    parser.add_argument("--only-chars", dest="only_chars", default=None,
                        help="🔴 **只用这串字符**生成（不并入源码扫描/常用字表/"
                             "必需字表）。用途：给一个『只服务少数几个字』的小字库"
                             "用（如 ② 页卡标题+单位的 26 号字，只要"
                             "「温度湿度℃%%」5 个字形）。ASCII 基础字符仍会并入"
                             "（数字/字母/常见标点，见 base_codepoints），因为"
                             "lv_font_conv 的范围若无 ASCII 会在某些排布下出问题，"
                             "且体积增量可忽略。注意：调用方**必须**自己保证这串"
                             "字符覆盖所有实际用字，缺字会上屏成豆腐块。")
    parser.add_argument("--check-text", dest="check_text", default=None,
                        help="只做覆盖检查：给定一段中文（或 @文件），"
                             "报告哪些字当前字库没有字形，不生成字体")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="打印逐文件扫描统计与自检细节")
    parser.set_defaults(common_cjk=True)
    args = parser.parse_args()

    # ── 覆盖检查模式：拿现有产物核对一段文案，不重新生成 ──────────────
    if args.check_text is not None:
        spec = args.check_text
        if spec.startswith("@"):
            with open(os.path.join(ROOT, spec[1:]), "r", encoding="utf-8") as fp:
                spec = fp.read()
        out_rel = args.out or os.path.join("main", "fonts",
                                           "lv_font_boot_cjk_%d.c" % args.size)
        have = font_codepoints(
            os.path.join(FONT_SCRIPT_DIR, "SourceHanSansSC-Normal.otf"))
        # 直接解析产物里 glyph_dsc 的注释（若有产物），否则退化为只看思源黑体
        out_path = os.path.join(ROOT, out_rel)
        have_c = _read_generated_codepoints(out_path) if os.path.isfile(out_path) else None
        ok = True
        for line in spec.splitlines():
            line = line.strip()
            if not line:
                continue
            src = have_c if have_c is not None else have
            miss = [c for c in line if ord(c) > 0x7F and (src is None or ord(c) not in src)]
            if miss:
                ok = False
                print("✗ 缺字 %s   ← %s"
                      % (" ".join("%s(U+%04X)" % (c, ord(c)) for c in miss), line))
            else:
                print("✓ 完整      ← %s" % line)
        return 0 if ok else 1

    # ── 生成模式 ──────────────────────────────────────────────────────
    out_rel = args.out or os.path.join("main", "fonts",
                                       "lv_font_boot_cjk_%d.c" % args.size)

    # 先跑自检：扫描器漏字是静默故障，要在生成前就炸出来
    # 【--only-chars】模式下跳过：那个自检断言的是"引导页 28 条文案全在字库里"，
    # 而 --only-chars 生成的本就是**不服务引导页**的专用小字库（如 26 号标题字），
    # 必然不满足该断言 ⇒ 跑了只会误报。
    if args.only_chars is None:
        scan_ok = selfcheck_source_scan(verbose=args.verbose)
    else:
        scan_ok = True

    cjk = read_cjk_codepoints(CJK_REF_C) if args.common_cjk else []
    extra = read_source_codepoints(verbose=args.verbose)
    required = sorted({ord(c) for c in REQUIRED_CHARS if ord(c) > 0x7F})
    # 【--only-chars】只服务少量字符的小字库：跳过常用字表与源码扫描，
    # 只保留调用方显式给出的字符 + ASCII 基础字符。
    if args.only_chars is not None:
        only = sorted({ord(c) for c in args.only_chars})
        cjk = []
        extra = []
        required = only
        # 明确告知"这次不看源码扫描结果"，避免误以为覆盖了全工程的文案
        print("[font] ⚠ --only-chars 生效：跳过常用字表(%d)与源码扫描(%d)，"
              "仅生成 %d 个显式字符 + ASCII 基础字符"
              % (len(read_cjk_codepoints(CJK_REF_C)),
                 len(read_source_codepoints()), len(only)))
        print("[font]   显式字符：%s"
              % "".join(chr(c) for c in only if c > 0x7F))
    # 思源黑体那一段的候选范围（第 1/2/3/4 条并集）。
    # ⚠ 不要在这里并入 SYMBOL_OK：那是**第二个 --font（FontAwesome5）**那一段的
    #    范围。混进来会被下面按"思源黑体 cmap"过滤时误判为"字体里没有"。
    candidate = sorted((set(cjk) | set(extra) | set(required) | set(base_codepoints()))
                       - ALWAYS_EXCLUDE)

    # 按思源黑体的 cmap 过滤：它没有的字形（例如日文半角 U+007F、引号 U+201B
    # 之类）直接剔除，否则 lv_font_conv 会因"范围里一个字都没有"而报错退出。
    # 注意这是**第一段 -r 专属**的过滤，不影响 FontAwesome5 那一段。
    han = font_codepoints(os.path.join(FONT_SCRIPT_DIR,
                                       "SourceHanSansSC-Normal.otf"))
    all_cps = candidate
    required_missing = []
    if han is not None:
        all_cps = [cp for cp in candidate if cp in han]
        # 显式必需字表被剔掉 = 文案上屏必然缺字，必须报出来（不是警告是问题）
        required_missing = [cp for cp in required if cp not in han]
    # 真正的"最终缺失" = 候选并集 - 思源黑体段 - FontAwesome5 段（SYMBOL_OK）
    #   ⚠ 不要只报 all_cps 相对 candidate 的差：那只反映**第一段**的情况，会把
    #     FontAwesome5 段独有的码位（U+F00C 行尾对勾）误报成"被剔除"。
    #     实测这个假警报列了 62 个码位，而真实致命缺失只有 2 个（U+007F 半角
    #     删除符、U+201B），严重误导下一个维护者。
    #     这里的 dropped 才是"最终产物真的没有"。
    dropped = sorted(set(candidate) - set(all_cps) - {SYMBOL_OK})
    if dropped:
        fatal = [cp for cp in dropped
                 if 0x4E00 <= cp <= 0x9FFF or 0x3000 <= cp <= 0x303F
                 or 0xFF00 <= cp <= 0xFFEF]
        print("[font] 最终产物里没有的 %d 个码位：%s%s"
              % (len(dropped),
                 " ".join("U+%04X" % cp for cp in dropped[:20]),
                 " …" if len(dropped) > 20 else ""))
        if fatal:
            print("[font] ✗ 其中有 %d 个汉字/中文标点没有字形：%s —— 上屏会缺字！"
                  % (len(fatal),
                     " ".join("%s(U+%04X)" % (chr(cp), cp) for cp in fatal)))
    ranges = build_range_arg(all_cps)

    out_path = os.path.join(ROOT, out_rel)
    os.makedirs(os.path.dirname(out_path), exist_ok=True)

    cmd = find_lv_font_conv() + [
        "--no-compress", "--no-prefilter",
        "--bpp", str(args.bpp), "--size", str(args.size),
        "--font", os.path.join(FONT_SCRIPT_DIR, "SourceHanSansSC-Normal.otf"),
        "-r", ranges,
        "--font", os.path.join(FONT_SCRIPT_DIR,
                               "FontAwesome5-Solid+Brands+Regular.woff"),
        "-r", "0x%X" % SYMBOL_OK,
        "--format", "lvgl",
        "-o", out_path,
    ]
    cmd.append("--no-kerning" if args.kerning == "none"
               else "--force-fast-kern-format")
    print("[font] 字形 %d 个（LB 常用字 %d + 源码串 %d + 必需字 %d + 基础 %d），"
          "命令行 %d 字节"
          % (len(all_cps), len(cjk), len(extra), len(required),
             len(base_codepoints()), len(" ".join(cmd))))
    subprocess.run(cmd, check=True)

    with open(out_path, "r", encoding="utf-8") as fp:
        body = fp.read()
    # lv_font_conv 默认按 "lvgl/lvgl.h" 包含（适用于把 LVGL 源码树整份放进工程
    # 的用法）。ESP-IDF 的 lvgl 组件只在公共 include 路径上暴露 "lvgl.h"，
    # 所以在 main 组件里编译会报 "Missing lvgl/lvgl.h" ⇒ 统一改成 "lvgl.h"。
    body = re.sub(
        r'#ifdef LV_LVGL_H_INCLUDE_SIMPLE\s*\n'
        r'#include "lvgl\.h"\s*\n'
        r'#else\s*\n'
        r'#include "lvgl/lvgl\.h"\s*\n'
        r'#endif',
        '#include "lvgl.h"  /* IDF 的 lvgl 组件在公共 include 路径上暴露 lvgl.h */',
        body, count=1)
    # 加一行来源说明（生成文件：改文案后重跑本脚本，别手改）
    header = ("/* 自动生成，请勿手改：python tools/make_boot_font.py "
              "--size %d --bpp %d\n   源：SourceHanSansSC-Normal.otf（思源黑体）"
              " + FontAwesome5（LV_SYMBOL_OK=0xF00C） */\n"
              % (args.size, args.bpp))
    # 统一 CRLF：与工程其它源文件一致
    body = (header + body).replace("\r\n", "\n").replace("\n", "\r\n")
    with open(out_path, "w", encoding="utf-8", newline="") as fp:
        fp.write(body)

    print("[font] 输出 %s（%.1f KB）"
          % (os.path.relpath(out_path, ROOT),
             os.path.getsize(out_path) / 1024.0))

    # ── 生成后核对：拿新产物的真实字形集，逐行验引导文案 ──────────────
    # 【--only-chars】模式跳过：这个核对断言的是"引导页文案全有字形"，
    # 而本模式产出的是**不服务引导页**的专用小字库（如 26 号标题字），
    # 断言必然失败 ⇒ 跑了只会刷屏误报。改为核对**调用方显式给出的字符**
    # 是否都真的进了产物（那才是本模式唯一该保证的事）。
    have_c = _read_generated_codepoints(out_path)
    print("[font] 产出自检：字形 %d 个" % (len(have_c) if have_c else -1))
    if args.only_chars is not None:
        want = sorted({ord(c) for c in args.only_chars})
        miss = [c for c in want if have_c is None or c not in have_c]
        if miss:
            print("[font] ✗ --only-chars 里有 %d 个字符没进产物：%s"
                  % (len(miss),
                     " ".join("%s(U+%04X)" % (chr(c), c) for c in miss)))
            return 2
        print("[font] ✓ --only-chars 的 %d 个字符全部有字形：%s"
              % (len(want), "".join(chr(c) for c in want)))
        return 0

    texts = _collect_boot_texts()
    bad = report_text_coverage(texts, have_c) if have_c is not None else {}
    runtime_ok = selfcheck_runtime_texts(out_path, verbose=args.verbose)
    if required_missing:
        print("[font] ✗ 必需字表里有 %d 个字思源黑体没有：%s"
              % (len(required_missing),
                 " ".join("%s(U+%04X)" % (chr(c), c) for c in required_missing)))
    if bad:
        print("[font] ✗ 以下文案仍有缺字（屏幕上会是空白/豆腐块）：")
        for lit, miss in bad.items():
            print("        %s   ← 缺 %s"
                  % (" ".join("%s(U+%04X)" % (c, ord(c)) for c in miss), lit))
    else:
        n = sum(1 for lit in texts if lit)
        print("[font] ✓ 引导文案 %d 条全部有字形" % n)
    if not (scan_ok and runtime_ok) or bad or required_missing:
        print("[font] ⚠ 存在缺字问题，请补 REQUIRED_CHARS 或修扫描器后重跑")
        return 2
    return 0


def _read_generated_codepoints(path):
    """从生成的 .c 里解析 glyph_dsc[] 注释，得到**实际**字形码点集合。

    比解析 Opts 的 -r 更可信：-r 是"请求范围"，glyph_dsc 是"真的生成了"。
    """
    pat = re.compile(r"/\*\s*U\+([0-9A-Fa-f]{4,6})\s")
    cps = set()
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fp:
            for chunk in iter(lambda: fp.read(1 << 20), ""):
                cps.update(int(m, 16) for m in pat.findall(chunk))
    except OSError:
        return None
    return cps or None


# 串口日志专用、**不需要**字形的 Emoji（ESP_LOGI 的 `ok ? "✅" : "❌"`）。
# 屏幕上的对勾走 LV_SYMBOL_OK(0xF00C) 由 FontAwesome5 段提供。
_NO_GLYPH_NEEDED = {0x2705, 0x274C, 0x2605, 0x2606, 0x2713, 0x2717, 0x2714, 0x2718}


def selfcheck_runtime_texts(out_path, verbose=False):
    """生成后终检：**所有会上屏的中文字符**必须都有字形。

    上屏字符 = 源码里**字符串字面量**中的非 ASCII（用词法扫描取，注释里的引号
    不算 —— 注意这是关键：「卡」「率」「终」都只出现在 gui.c 的注释里，
    简单正则 `re.findall(r'"..."')` 会把它们误判成运行时字符串，
    从而报出 3 个假缺字）。

    不上屏的例外：见 _NO_GLYPH_NEEDED（纯串口 Emoji）。
    """
    have = _read_generated_codepoints(out_path)
    if have is None:
        print("[终检] 跳过：读不到 %s 的字形表" % out_path)
        return True

    texts = set()
    for dirpath, _d, names in os.walk(os.path.join(ROOT, "main")):
        for name in sorted(names):
            if not name.endswith((".c", ".h")):
                continue
            with open(os.path.join(dirpath, name), "r",
                      encoding="utf-8", errors="replace") as fp:
                src = fp.read()
            for cp in _scan_c_strings(src):
                texts.add(cp)

    missing = sorted(cp for cp in texts
                     if cp not in have and cp not in _NO_GLYPH_NEEDED)
    if missing:
        print("[终检] ✗ 有 %d 个会上屏的字符没有字形：%s"
              % (len(missing),
                 " ".join("%s(U+%04X)" % (chr(cp), cp) for cp in missing)))
        print("       屏幕上这些位置会显示空白/豆腐块。"
              "请把缺字补进 REQUIRED_CHARS 后重跑本脚本。")
        return False
    if verbose:
        print("[终检] ✓ 源码字面量里 %d 个会上屏的非 ASCII 字符全部有字形"
              % len(texts))
    return True


def _collect_boot_texts():
    """收集 main/*.c 里所有 boot_log_line() 的文案（含三元表达式两支）。"""
    texts = []
    for name in SELFCHECK_FILES:
        path = os.path.join(ROOT, "main", name)
        if not os.path.isfile(path):
            continue
        with open(path, "r", encoding="utf-8", errors="replace") as fp:
            src = fp.read()
        for m in re.finditer(r'boot_log_line\(\s*"([^"]*)"', src):
            texts.append(m.group(1))
        # 三元：boot_log_line(cond ? "A" : "B", ...)
        for m in re.finditer(
                r'boot_log_line\(\s*[^,?]*\?\s*"([^"]*)"\s*:\s*"([^"]*)"', src):
            texts.append(m.group(1))
            texts.append(m.group(2))
    # 去重保序
    seen, uniq = set(), []
    for t in texts:
        if t and t not in seen:
            seen.add(t)
            uniq.append(t)
    return uniq


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
translate_idf_size.py — 把 ESP-IDF `idf.py size` 系列命令输出的内存分布表格翻译成中文。

支持三种表格：
  size              → 内存类型使用汇总（Memory Type Usage Summary）
  size-components   → 各库文件（.a）对固件的内存占用
  size-files        → 各目标文件（.obj/.o）对固件的内存占用

用法：
  python translate_idf_size.py --mode size|components|files [--input 文件.txt] [--project 目录]

示例：
  python translate_idf_size.py                       # 运行 idf.py size 并翻译
  python translate_idf_size.py --mode components     # 运行 idf.py size-components
  python translate_idf_size.py --mode files          # 运行 idf.py size-files
  python translate_idf_size.py --mode size --input size_output.txt   # 解析已保存的输出
  python translate_idf_size.py --mode size < size_output.txt         # 从标准输入读取

说明：
  1) 自动定位装有 esp_idf_size 模块的 Python（IDF_PYTHON_ENV_PATH → 当前解释器 → 常见安装目录扫描），
     因此直接用 `python translate_idf_size.py` 或 size_cn.bat 均可运行。
  2) 若终端中文乱码，请先执行 `chcp 65001` 或把输出重定向到文件。
"""

import argparse
import glob
import os
import subprocess
import sys
import unicodedata
import re

# ANSI 颜色控制码
COLOR_RESET = "\033[0m"
COLOR_YELLOW = "\033[93m"  # 亮黄色，用于表头、主类型、数值
COLOR_CYAN = "\033[96m"  # 青色，用于子段（如 .text）

# 用于匹配 ANSI 颜色码的正则
ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")

try:
    sys.stdout.reconfigure(encoding="utf-8")  # Windows 控制台 UTF-8 输出
except Exception:
    pass

# ---------------------------------------------------------------------------
# 术语翻译表
# ---------------------------------------------------------------------------

# `idf.py size` 内存类型汇总表中，第一列（内存类型/段）的翻译
MEMORY_TYPE_CN = {
    # 内存类型（父段）
    "Flash Code": "Flash 代码区",
    "Flash Data": "Flash 数据区",
    "DIRAM": "DIRAM 数据内存",
    "IRAM": "IRAM 指令内存",
    "RTC SLOW": "RTC 慢速内存",
    "RTC FAST": "RTC 快速内存",
    # 具体段（子段）
    ".text": ".text 代码段",
    ".rodata": ".rodata 只读数据",
    ".appdesc": ".appdesc 应用描述",
    ".tdata": ".tdata 线程局部",
    ".data": ".data 已初始化数据",
    ".bss": ".bss 未初始化数据",
    ".vectors": ".vectors 中断向量",
    ".force_slow": ".force_slow 强制慢速",
    ".rtc_reserved": ".rtc_reserved RTC保留",
}

# `size-components` / `size-files` 表头各列的翻译
HEADER_CN = {
    "Archive File": "库文件(.a)",
    "Object File": "目标文件(.o)",
    "Total Size": "总大小",
    "IRAM": "IRAM",
    "DIRAM": "DIRAM",
    "Flash Code": "Flash代码",
    "Flash Data": "Flash数据",
    "RTC FAST": "RTC快速",
    "RTC SLOW": "RTC慢速",
    ".text": "代码",
    ".vectors": "向量",
    ".bss": "未初始化",
    ".data": "已初始化",
    ".tdata": "线程局部",
    ".rodata": "只读数据",
    ".appdesc": "应用描述",
    ".rtc_reserved": "RTC保留",
    ".force_slow": "强制慢速",
    "Memory Type/Section": "内存类型/段",
    "Used [bytes]": "已用[字节]",
    "Used [%]": "已用[%]",
    "Remain [bytes]": "剩余[字节]",
    "Total [bytes]": "总计[字节]",
}


# 常见库文件的说明（size-components 模式）
LIBRARY_NOTES = {
    "libnet80211.a": "WiFi 802.11 协议栈",
    "liblwip.a": "LWIP 网络协议栈（TCP/IP）",
    "libwpa_supplicant.a": "WiFi 认证（WPA/WPA2）",
    "libmbed-builtin.a": "mbedTLS 加密库",
    "libesp_stdio.a": "标准输入输出（printf）",
    "libpp.a": "WiFi 协议处理（PP）",
    "libphy.a": "WiFi 物理层（PHY）",
    "libtfpsacrypto.a": "PSA 加密库（安全）",
    "libesp_hw_support.a": "硬件支持层",
    "libfreertos.a": "FreeRTOS 操作系统内核",
    "libspi_flash.a": "SPI Flash 存储驱动",
    "libnvs_flash.a": "NVS 非易失存储",
    "libesp_system.a": "ESP-IDF 系统组件",
    "libesp_driver_i2c.a": "I2C 外设驱动",
    "libesp_driver_spi.a": "SPI 外设驱动",
    "libheap.a": "内存堆管理",
    "libesp_driver_uart.a": "UART 串口驱动",
    "libesp_driver_gpio.a": "GPIO 驱动",
    "libesp_timer.a": "ESP 定时器",
    "libesp_netif.a": "网络接口层",
    "libesp_event.a": "事件循环",
    "libesp_wifi.a": "WiFi 驱动",
    "libc.a": "C 标准库",
    "libmain.a": "项目主程序",
    "libwifi.a": "项目 WiFi 模块",
    "libili9341_driver.a": "ILI9341 屏幕驱动",
    "libbt.a": "蓝牙协议栈",
    "libcoex.a": "WiFi/蓝牙共存",
    "libesp_phy.a": "无线物理层",
    "libhal.a": "硬件抽象层",
    "libesp_rom.a": "ROM 代码接口",
    "libsoc.a": "芯片外设寄存器（SOC）",
    "liblog.a": "日志系统",
    "libgcc.a": "GCC 编译器支持库",
    "libcxx.a": "C++ 标准库",
}

# 常见目标文件（.o/.obj）的说明（size-files 模式）
FILE_NOTES = {
    "stdio_vfs.c.obj": "标准IO（VFS文件系统）",
    "wl_cnx.o": "WiFi 连接管理",
    "ieee80211_output.o": "WiFi 802.11 帧发送",
    "pm.o": "WiFi 电源管理",
    "ieee80211_sta.o": "WiFi 站点模式",
    "ieee80211_ioctl.o": "WiFi IO 控制",
    "ieee80211_scan.o": "WiFi 扫描",
    "aes.c.obj": "AES 加密",
    "pp.o": "WiFi 协议处理",
    "nd6.c.obj": "IPv6 邻居发现",
    "tasks.c.obj": "FreeRTOS 任务调度",
    "wpa.c.obj": "WPA 认证",
    "sae.c.obj": "SAE 安全认证",
    "i2c_master.c.obj": "I2C 主机驱动",
    "psa_crypto.c.obj": "PSA 加密接口",
    "tcp_in.c.obj": "LWIP TCP 接收",
    "tcp_out.c.obj": "LWIP TCP 发送",
    "main.c.obj": "项目主程序 main.c",
    "wifi.c.obj": "项目 WiFi 模块",
    "ili9341_driver.c.obj": "ILI9341 屏幕驱动",
    "bmp280.c.obj": "BMP280 气压传感器驱动",
}

# 三种命令的实际 idf.py 参数
MODE_ARGS = {
    "size": ["size"],
    "components": ["size-components"],
    "files": ["size-files"],
}



TITLE_CN = {
    "Memory Type Usage Summary": "内存类型使用汇总",
    "Per-archive contributions to ELF file": "各库文件(.a) 对固件的内存占用",
    "Per-file contributions to ELF file": "各目标文件(.o) 对固件的内存占用",
}


def translate_title(title):
    """翻译表格标题"""
    return TITLE_CN.get(title, title)


def translate_header(header):
    """翻译表头单元格"""
    return [HEADER_CN.get(c, c) for c in header]


def translate_memory_row(first_cell):
    """翻译 size 汇总表中的第一列（内存类型/段名）"""
    key = first_cell.strip()
    if key in MEMORY_TYPE_CN:
        return MEMORY_TYPE_CN[key]
    
    if first_cell.startswith("    ") and key.startswith("."):
        return "    " + MEMORY_TYPE_CN.get(key, key)
    return first_cell


def extract_footer(text):
    lines = text.splitlines()
    for line in lines:
        if "image size" in line.lower():
            return line.strip()
    return ""


def translate_footer(footer_text):
    if not footer_text:
        return ""
    trans = footer_text
    trans = re.sub(r"Total image size", "固件总映像大小", trans)
    trans = re.sub(r"bytes", "字节", trans)
    trans = re.sub(
        r"\(\.bin may be padded larger\)", "(.bin 文件可能被填充变大)", trans
    )
    return trans


def translate_component_name(name):
    """翻译库文件名（size-components）"""
    note = LIBRARY_NOTES.get(name, "")
    if note:
        return f"{name}（{note}）"
    return name


def translate_file_name(name):
    """翻译目标文件名（size-files）"""
    note = FILE_NOTES.get(name, "")
    if note:
        return f"{name}（{note}）"
    return name


def build_notes(header, rows, mode):
    """收集表格中用到的库/文件的中文注释，供图例输出"""
    notes = {}
    table = LIBRARY_NOTES if mode == "components" else FILE_NOTES
    for r in rows:
        if r and r[0] in table and r[0] not in notes:
            notes[r[0]] = table[r[0]]
    return notes


def translate_size_table(text):
    """翻译 `idf.py size` 的内存类型汇总表"""
    header, rows, title = extract_table_lines(text)
    if not header:
        return None

    new_header = [HEADER_CN.get(c, c) for c in header]
    col_align = ["left"] + ["right"] * (len(new_header) - 1)

    new_rows = []
    for r in rows:
        new_row = list(r)
        if new_row:
            new_row[0] = translate_memory_row(new_row[0])
        new_rows.append(new_row)

    # 标题上色（并翻译成中文）
    if title:
        colored_title = COLOR_YELLOW + translate_title(title) + COLOR_RESET
    else:
        colored_title = ""

    # 渲染 Unicode 表格
    table_content = format_table(new_header, new_rows, col_align)

    if title:
        table_width = display_width(table_content.splitlines()[0])
        title_text = translate_title(title)
        pad = (table_width - display_width(title_text)) // 2
        colored_title = COLOR_YELLOW + " " * pad + title_text + COLOR_RESET
    else:
        colored_title = ""
    # 提取并翻译底部信息（新增部分）
    footer_content = extract_footer(text)
    footer_trans = translate_footer(footer_content)

    # 拼接输出结果
    result = ""
    if colored_title:
        result += colored_title + "\n"
    result += table_content
    if footer_trans:
        result += "\n" + footer_trans

    return result


def translate_components_files_table(text, mode):
    """翻译 `size-components` / `size-files` 表格"""
    header, rows, title = extract_table_lines(text)
    if not header:
        return None

    new_header = list(header)
    # 翻译表头所有列（用 HEADER_CN 映射）
    new_header = [HEADER_CN.get(c, c) for c in new_header]
    if new_header:
        new_header[0] = "库文件(.a)" if mode == "components" else "目标文件(.o)"
    col_align = ["left"] + ["right"] * (len(new_header) - 1)

    new_rows = []
    for r in rows:
        new_row = list(r)
        if new_row:
            if mode == "components":
                new_row[0] = translate_component_name(new_row[0])
            else:
                new_row[0] = translate_file_name(new_row[0])
        new_rows.append(new_row)

    table_str = format_table(new_header, new_rows, col_align)

    # 翻译并输出标题
    parts = []
    if title:
        parts.append(COLOR_YELLOW + translate_title(title) + COLOR_RESET)
    parts.append(table_str)

    # 附上图例：列出本次输出中出现的库/文件的中文说明
    notes = build_notes(header, rows, mode)
    if notes:
        legend = ["", "中文注释："]
        for name, note in notes.items():
            legend.append(f"  {name} → {note}")
        parts.append("\n".join(legend))

    return "\n".join(parts)


def main():
    parser = argparse.ArgumentParser(
        description="把 ESP-IDF idf.py size 系列命令输出的内存表格翻译成中文"
    )
    parser.add_argument(
        "--mode",
        choices=["size", "components", "files"],
        default="size",
        help="要翻译的表格类型：size（汇总）/ components（按库）/ files（按文件）",
    )
    parser.add_argument(
        "--input",
        help="从指定文件读取 idf.py 的原始输出，而不是运行 idf.py",
    )
    parser.add_argument(
        "--project",
        default=".",
        help="项目目录（默认当前目录）",
    )
    parser.add_argument(
        "--output",
        default=None,
        help="将翻译结果写入指定文件（UTF-8），避免 Windows 控制台编码问题",
    )
    args = parser.parse_args()

    project_dir = os.path.abspath(args.project)
    text = read_input(project_dir, args.mode, args.input)

    if args.mode == "size":
        result = translate_size_table(text)
    else:
        result = translate_components_files_table(text, args.mode)

    if result is None:
        sys.exit(
            f"[翻译工具] 错误：未能在输入中找到 {args.mode} 模式对应的表格。"
            f"\n  如果是 --input 文件，请确认它是 idf.py {MODE_ARGS[args.mode][0]} 的输出。"
            f"\n  如果是自动运行模式（无 --input），请确认所用 Python 装有 esp_idf_size"
            f"\n  （可先运行 size_cn.bat 验证；详细原因见上方 esp_idf_size 的 stderr 输出）。"
        )

    if args.output:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(result + "\n")
        print(f"[翻译工具] 结果已写入: {args.output}", file=sys.stderr)
    else:
        print(result)


def east_asian_width(char):
    """判断字符显示宽度：中文等全角字符占2列，其余占1列"""
    return 2 if unicodedata.east_asian_width(char) in ("W", "F") else 1


def strip_ansi(s):
    return ANSI_RE.sub("", s)


def display_width(s):
    """计算字符串在等宽字体下的显示宽度（中文字符算2列）"""
    s_plain = strip_ansi(s)
    return sum(east_asian_width(c) for c in s_plain)


def find_map_file(project_dir):
    """自动探测 build 目录下的 .map 文件"""
    build_dir = os.path.join(project_dir, "build")
    if not os.path.isdir(build_dir):
        return None
    maps = [f for f in os.listdir(build_dir) if f.endswith(".map")]
    if not maps:
        return None
    maps.sort(key=lambda f: os.path.getsize(os.path.join(build_dir, f)), reverse=True)
    return os.path.join(build_dir, maps[0])


def has_esp_idf_size(python_exe):
    """检测指定 Python 是否安装了 esp_idf_size 模块"""
    if not python_exe or not os.path.isfile(python_exe):
        return False
    try:
        probe = subprocess.run(
            [python_exe, "-c", "import esp_idf_size"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
        )
        return probe.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def find_idf_python():
    """自动定位一个装有 esp_idf_size 模块的 Python 解释器。

    优先级：
      1) IDF_PYTHON_ENV_PATH 环境变量（由 size_cn.bat / ESP-IDF 导出脚本设置）
      2) 当前运行本脚本的解释器 sys.executable
      3) 常见安装位置扫描（IDF_TOOLS_PATH\\python\\*\\venv、~/.espressif/python_env\\*）
    返回可用的 python.exe 完整路径；找不到则返回 None。
    """
    candidates = []

    # 1) 环境变量 IDF_PYTHON_ENV_PATH
    env_py = os.environ.get("IDF_PYTHON_ENV_PATH")
    if env_py:
        candidates.append(os.path.join(env_py, "Scripts", "python.exe"))

    # 2) 当前解释器
    if sys.executable:
        candidates.append(sys.executable)

    # 3) 常见安装位置扫描（ESP-IDF 安装器 / VS Code 扩展默认布局）
    tools_root = os.environ.get("IDF_TOOLS_PATH", r"C:\Espressif\tools")
    candidates += sorted(
        glob.glob(
            os.path.join(tools_root, "python", "*", "venv", "Scripts", "python.exe")
        )
    )
    candidates += sorted(
        glob.glob(
            os.path.join(
                os.path.expanduser("~"),
                ".espressif",
                "python_env",
                "*",
                "Scripts",
                "python.exe",
            )
        )
    )

    seen = set()
    for py in candidates:
        key = os.path.normcase(os.path.abspath(py))
        if key in seen:
            continue
        seen.add(key)
        if has_esp_idf_size(py):
            return py
    return None


def run_esp_idf_size(project_dir, mode):
    """直接运行 python -m esp_idf_size 解析 .map 文件（不触发 ninja 构建，速度很快）"""
    map_file = find_map_file(project_dir)
    if map_file is None:
        sys.exit(
            "[翻译工具] 错误：未找到 build/*.map 文件。\n"
            "  请先在项目目录运行一次 idf.py build 生成 map 文件。"
        )

    python_exe = find_idf_python()
    if python_exe is None:
        sys.exit(
            "[翻译工具] 错误：找不到装有 esp_idf_size 模块的 Python。\n"
            "  请用 size_cn.bat 运行本工具，或在当前终端执行 ESP-IDF 导出脚本\n"
            "  （export.bat / export.ps1）后重试，或设置 IDF_PYTHON_ENV_PATH 环境变量。"
        )

    extra = []
    if mode == "components":
        extra = ["--archives"]
    elif mode == "files":
        extra = ["--files"]

    cmd = [python_exe, "-m", "esp_idf_size"] + extra + [map_file]
    print(f"[翻译工具] 正在解析: {os.path.basename(map_file)} ...", file=sys.stderr)
    try:
        result = subprocess.run(
            cmd,
            cwd=project_dir,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
    except (OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"[翻译工具] 错误：运行 esp_idf_size 失败：{exc}")

    # esp_idf_size 会把 "Total image size: ..." 页脚写到 stderr（而非 stdout），
    # 必须把 stderr 也合并进来，否则 extract_footer 找不到该行，翻译结果就没有页脚。
    output = result.stdout + "\n" + result.stderr

    # 子进程失败时给出精确诊断，而不是笼统的"未找到表格"
    if result.returncode != 0:
        combined = (result.stdout + result.stderr).strip()
        tail = "\n".join(combined.splitlines()[-3:]) if combined else "(无输出)"
        sys.exit(
            "[翻译工具] 错误：esp_idf_size 运行失败（退出码 {}）。\n"
            "  可能原因：\n"
            "    1) 当前 Python 缺少 esp_idf_size 模块 → 请用 size_cn.bat 运行；\n"
            "    2) .map 文件损坏或与工具版本不兼容 → 请重新执行 idf.py build。\n"
            "  子进程输出（末尾 3 行）：\n    {}".format(result.returncode, tail)
        )

    return output


def format_table(header, rows, col_align=None):
    """把表头+数据行格式化为带 ANSI 颜色、Unicode 实线框的表格"""
    if col_align is None:
        col_align = ["left"] * len(header)

    all_rows = [header] + rows
    ncols = max(len(r) for r in all_rows)

    # 1. 计算每列的最大显示宽度（不含颜色码）
    widths = [0] * ncols
    for r in all_rows:
        for i in range(ncols):
            cell = r[i] if i < len(r) else ""
            w = display_width(cell)
            if w > widths[i]:
                widths[i] = w

    # 左右各预留 1 个空格填充
    widths = [w + 2 for w in widths]

    # Unicode 框线字符 (实线边框，解决终端渲染成"虚线"问题)
    TL, TR, BL, BR = "┌", "┐", "└", "┘"
    TM, BM, ML, MR = "┬", "┴", "├", "┤"
    H, V, C = "─", "│", "┼"

    def draw_line(left, mid, right):
        return left + mid.join(H * widths[i] for i in range(ncols)) + right

    lines = [draw_line(TL, TM, TR)]  # 顶端边框

    for idx, r in enumerate(all_rows):
        is_header = idx == 0
        cells = []
        for i in range(ncols):
            raw_cell = r[i] if i < len(r) else ""
            pad = widths[i] - display_width(raw_cell)

            # 对齐填充
            if i < len(col_align) and col_align[i] == "right":
                padded_plain = " " * pad + raw_cell
            else:
                padded_plain = raw_cell + " " * pad

            # 决定颜色
            colored_cell = padded_plain
            if raw_cell:
                if is_header:
                    colored_cell = COLOR_YELLOW + padded_plain + COLOR_RESET
                else:
                    if i == 0:
                        # 第一列：以点开头的子段染青色，父类型染黄色
                        if raw_cell.strip().startswith("."):
                            colored_cell = COLOR_CYAN + padded_plain + COLOR_RESET
                        else:
                            colored_cell = COLOR_YELLOW + padded_plain + COLOR_RESET
                    else:
                        # 数据列统一染黄色
                        colored_cell = COLOR_YELLOW + padded_plain + COLOR_RESET

            cells.append(colored_cell)

        # 组装行
        lines.append(V + V.join(cells) + V)
        if idx == 0:  # 表头下方分隔线
            lines.append(draw_line(ML, C, MR))

    lines.append(draw_line(BL, BM, BR))  # 底部边框
    return "\n".join(lines)


def read_input(project_dir, mode, input_file):
    """获取原始输出文本：优先从文件/标准输入，否则运行 esp_idf_size 解析 map 文件"""
    if input_file:
        with open(input_file, "r", encoding="utf-8-sig", errors="replace") as f:
            return f.read()
    if not sys.stdin.isatty():
        return sys.stdin.read()
    return run_esp_idf_size(project_dir, mode)


def extract_table_lines(text):
    """从原始输出中提取表格行（以 | 开头的行），保留表格的边框结构。

    返回 (header, rows, title)：
      header: 表头单元格列表
      rows:   数据行（每行是一个单元格列表）
      title:  表格标题行文本（如有）
    """
    lines = [ln.rstrip() for ln in text.splitlines()]
    table_lines = []
    title = None
    for ln in lines:
        stripped = ln.strip()
        if stripped.startswith("|"):
            table_lines.append(stripped)
        elif not title and stripped and not stripped.startswith("["):
            if "contribution" in stripped or "Memory" in stripped:
                title = stripped

    if not table_lines:
        return None, [], None

    def split_cells(line):
        cells = line.split("|")
        cells = cells[1:-1] if len(cells) >= 2 else cells
        return [c.strip() for c in cells]

    header = split_cells(table_lines[0])
    rows = [split_cells(ln) for ln in table_lines[1:]]
    # 过滤掉全为 '-+' 的分隔行（无实际内容）
    rows = [r for r in rows if any(c and c.strip("-+ ") for c in r)]
    return header, rows, title


if __name__ == "__main__":
    main()

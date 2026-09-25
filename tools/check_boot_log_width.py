#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""量引导页中文日志行的像素宽度 —— 确认 18 号字不会被 DOTS 截断。

原理：直接问字体里每个字符的 advance（hmtx），按 lv_font_conv 的换算
（adv_w = advance * size / unitsPerEm）算出整行宽度，再和 gui.c 里的可用宽度
比：BOOT_LOG_W(240) - 2*BOOT_LOG_PAD(2) = 236 px。

用法（工程根目录）：python tools/check_boot_log_width.py
文案改了以后跑一次（LINES 与 main.c 的 boot_log_line() 调用点保持一致）。
"""

import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONT_SCRIPT_DIR = os.path.join(ROOT, "managed_components", "lvgl__lvgl",
                               "scripts", "built_in_font")
HAN_OTF = os.path.join(FONT_SCRIPT_DIR, "SourceHanSansSC-Normal.otf")
FA_WOFF = os.path.join(FONT_SCRIPT_DIR, "FontAwesome5-Solid+Brands+Regular.woff")

SIZE = 18        # 与 tools/make_boot_font.py --size 一致
MAX_PX = 236.0   # gui.c: BOOT_LOG_W - 2*BOOT_LOG_PAD
SYMBOL_OK = 0xF00C  # LV_SYMBOL_OK：成功行行尾的绿色 ✅

# 开机实际写入引导页的 13 行（与 main.c 的 boot_log_line() 调用点一一对应；
# PSRAM / 任务数两行按实测值代入格式符）
LINES = [
    "LCD显示屏就绪！",
    "PSRAM内存就绪！8MB",
    "显示屏GUI就绪！",
    "3个任务已启动！",
    "I2C总线就绪！",
    "BMP280气压计就绪！",
    "AHT20温湿度传感器就绪！",
    "LSM6DS3陀螺仪就绪！",
    "陀螺仪零偏校准完成！",
    "WiFi连接成功！",
    "IP地址 192.168.1.4",
    "NTP时间同步完成！",
    "系统初始化完成！",
]

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(errors="backslashreplace")


def load_advances(path, size):
    """{码点: 像素宽度}（未含字形返回 None 表示缺字）。"""
    from fontTools.ttLib import TTFont
    font = TTFont(path, fontNumber=0, lazy=True)
    upem = font["head"].unitsPerEm
    cmap = font.getBestCmap()
    hmtx = font["hmtx"]
    scale = float(size) / upem
    table = {cp: hmtx[name][0] * scale for cp, name in cmap.items()}
    font.close()
    return table


def main():
    han = load_advances(HAN_OTF, SIZE)
    fa = load_advances(FA_WOFF, SIZE)
    worst = 0.0
    bad = 0
    print("可用宽度 %.0f px（BOOT_LOG_W 240 - 2*PAD 2），字号 %d" % (MAX_PX, SIZE))
    for text in LINES:
        width = 0.0
        missing = []
        for ch in text + chr(SYMBOL_OK):  # 行尾对勾
            cp = ord(ch)
            adv = han.get(cp)
            if adv is None:
                adv = fa.get(cp)
            if adv is None:
                missing.append("U+%04X" % cp)
                adv = float(SIZE)     # 缺字按全角估，让超宽暴露出来
            width += adv
        warn = ""
        if missing:
            warn = "  缺字形: " + " ".join(missing)
        elif width > MAX_PX:
            warn = "  <= 超宽，会被截断"
            bad += 1
        worst = max(worst, width)
        print("  %6.1f px  %s%s" % (width, text, warn))
    print("最宽 %.1f px（余量 %.1f px），超宽行 %d 条"
          % (worst, MAX_PX - worst, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

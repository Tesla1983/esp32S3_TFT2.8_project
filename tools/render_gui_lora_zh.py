#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
④ LoRa 信息屏 UI 参考图生成器（主版本树，2026-11-14）

用途：把 main/gui_lora.c 的 240x320 屏面按**源码坐标**还原成 PNG，
      输出「中文译文版」与「ASCII 实貌 / 中文译文并排对照」两张图，
      供 docs/lora-第四屏UI中文参考.md 引用。

🔴 这是**文档示意图，不是实物截图，也不是固件改动**：
   · 板上固件用内置 Montserrat 字库，全屏 ASCII；中文字形不在字库里
     （lv_font_boot_cjk_18 缺简体字，见 gui_lora.h 顶部说明）。
   · 本脚本只画图，不编译、不烧录、不写 main/ 下任何文件。
   · 图中读数取自 .workbuddy/log_lora_poll_20261114.txt（40 s 冷启动，
     ELF 396bc5bce…），保证填的是实测值而不是编造的演示数据。

坐标 / 配色全部来自：
   main/gui_lora.c      —— 每个 label / panel / rule 的 x,y,w,h 与字号
   main/gui_theme.h     —— C_BG / C_PANEL / C_LINE / C_TEXT / C_DIM /
                           C_OK / C_WARN / C_ALERT / C_SENSOR_GREEN
   main/gui_lora.c:169-226 —— 运行期各字段的格式化字符串与状态判据

复现（IDF venv 自带 Pillow，裸 python 没有）：
  "C:/Espressif/tools/python/v6.1/venv/Scripts/python.exe" \
      tools/render_gui_lora_zh.py
可选：--out <目录>  默认 docs/images
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

# ── 逻辑画布与放大倍数（3x 出图，720x960，便于文档里放大看） ───────────────
W, H, S = 240, 320, 3

# ── 与 gui_theme.h 逐字一致 ────────────────────────────────────────────────
C_BG = "#0B0F14"
C_PANEL = "#151B22"
C_LINE = "#30363D"
C_TEXT = "#E6EDF3"
C_DIM = "#7D8590"
C_OK = "#2ECC71"
C_WARN = "#F1C40F"
C_ALERT = "#E74C3C"
C_GREEN = "#00FF00"

# ── 字体：MapleMono-CN 是等宽中文字体，最接近绿光终端风格 ──────────────────
FONT_REG = "C:/Windows/Fonts/MapleMono-CN-Regular.ttf"
FONT_MED = "C:/Windows/Fonts/MapleMono-CN-Medium.ttf"
_FONT_CACHE: dict[tuple[str, int], ImageFont.FreeTypeFont] = {}


def font(size_px: int, medium: bool = False) -> ImageFont.FreeTypeFont:
    """size_px 是 **输出像素**；调用方传逻辑字号 * S。"""
    path = FONT_MED if medium else FONT_REG
    key = (path, size_px)
    if key not in _FONT_CACHE:
        _FONT_CACHE[key] = ImageFont.truetype(path, size_px)
    return _FONT_CACHE[key]


def px(v: int) -> int:
    return v * S


def fit_size(s: str, base: int, max_w: int, medium: bool = False) -> int:
    """中文全角比 ASCII 宽得多，逐号回退直到不超出可用宽度（逻辑 px）。

    LVGL 里的对应物是「字库放不下就截断」；参考图必须完整可读，所以这里
    自动缩字号，并在 md 文档里注明译文行可能比固件原行小一号。
    """
    for size in range(base, 7, -1):
        if font(px(size), medium).getlength(s) <= px(max_w):
            return size
    return 8


class Screen:
    """把 gui_lora.c 的坐标原样映射到大画布。"""

    def __init__(self) -> None:
        self.im = Image.new("RGB", (px(W), px(H)), C_BG)
        self.d = ImageDraw.Draw(self.im)

    def text(self, x: int, y: int, s: str, size: int, color: str,
             medium: bool = False, anchor: str = "lt",
             max_w: int | None = None) -> None:
        if max_w is not None:
            size = fit_size(s, size, max_w, medium)
        self.d.text((px(x), px(y)), s, font=font(px(size), medium),
                    fill=color, anchor=anchor)

    def panel(self, x: int, y: int, w: int, h: int, radius: int = 6) -> None:
        box = (px(x), px(y), px(x + w) - 1, px(y + h) - 1)
        if radius:
            self.d.rounded_rectangle(box, radius=px(radius), fill=C_PANEL,
                                     outline=C_LINE, width=px(1))
        else:
            self.d.rectangle(box, fill=C_PANEL, outline=C_LINE, width=px(1))

    def rule(self, y: int) -> None:
        self.d.rectangle((px(8), px(y), px(W - 8) - 1, px(y + 1) - 1),
                         fill=C_LINE)

    def caption(self, x: int, y: int, s: str, size: int = 14) -> None:
        # 默认宽度到屏幕右安全边距 x=232，杜绝中文行被裁断
        self.text(x, y, s, size, C_DIM, max_w=W - 8 - x)


# ── 图中读数：40 s 冷启动日志 .workbuddy/log_lora_poll_20261114.txt ─────────
#    TX #7 @115200 AT+CRLF (4 B) / 全程零回显 / UART1 内部回环 PASS
STATE = {
    "baud": "115200",
    "probe": "7",
    "reply": "0",
    "rx_bytes": "0",
    "last": "--",
    "hex": "--",
    "ascii": "--",
    "link": "NO REPLY",
    "link_color": C_WARN,
    "lb": "LB:PASS",
    "lb_color": C_OK,
}

# ── 中文译文（型号 / 技术符号保留原文，其余逐项对照见 md 文档） ──────────────
ZH = {
    "title": "LoRa 模块信息",
    "line1": "TP1110-MK20 串口1 115200 8N1",
    "line2": "发送:17 接收:18 复位:16(高阻)",
    "link_cap": "链路状态",
    "link": "无回显",
    "lb": "回环:通过",
    "k_probe": "探测次数",
    "k_reply": "回显帧数",
    "k_bytes": "接收字节",
    "k_last": "最后回显",
    "k_hex": "字节",
    "k_asc": "字符",
    "safety": "复位高阻 · 供电3.3V · 先装天线",
    "key": "GPIO4 双击：进入 / 退出",
}

ASCII = {
    "title": "LORA TP1110-MK20",
    "line1": "UART1 115200 8N1",
    "line2": "TX:17 RX:18 RST:16(HI-Z)",
    "link_cap": "LINK",
    "link": "NO REPLY",
    "lb": "LB:PASS",
    "k_probe": "PROBE",
    "k_reply": "REPLY",
    "k_bytes": "RX B",
    "k_last": "LAST",
    "k_hex": "HEX",
    "k_asc": "ASC",
    "safety": "RST HI-Z  VCC 3V3  ANT FIRST",
    "key": "GPIO4 DBL: ENTER / EXIT",
}


def render_screen(zh: bool) -> Image.Image:
    """按 gui_lora.c:65-134 的顺序逐个元素绘制。"""
    t = ZH if zh else ASCII
    cap = 13 if zh else 14          # 中文全角更宽，caption 略缩一号
    sc = Screen()

    # 页眉（gui_lora.c:76-83）
    sc.panel(0, 0, W, 32, radius=0)
    # 标题右边界留 14px 给右上页码 4/4（ASCII 原串较长，自动缩一号）
    sc.text(8, 6, t["title"], 20, C_GREEN, medium=True, max_w=188)
    sc.text(W - 8, 9, "4/4", 14, C_DIM, anchor="rt")

    # 接线与串口格式（:86-90）
    sc.text(8, 36, t["line1"], 14, C_DIM, max_w=224)
    sc.caption(8, 52, t["line2"], 14)
    sc.rule(70)

    # 链路状态大卡（:93-99）
    sc.panel(8, 76, W - 16, 50)
    sc.caption(16, 80, t["link_cap"], cap)
    sc.text(16, 96, t["link"], 26, STATE["link_color"], medium=True,
            max_w=132)
    sc.text(150, 100, t["lb"], cap, STATE["lb_color"], max_w=82)
    sc.rule(132)

    # 计数四行（:102-117）caption 在 x=8，数值在 x=84
    for key, y_cap, y_val, val in (
        ("k_probe", 140, 138, STATE["probe"]),
        ("k_reply", 162, 160, STATE["reply"]),
        ("k_bytes", 184, 182, STATE["rx_bytes"]),
        ("k_last", 206, 204, STATE["last"]),
    ):
        sc.caption(8, y_cap, t[key], cap)
        sc.text(84, y_val, val, 20, C_TEXT, medium=True, max_w=148)
    sc.rule(230)

    # 最近一帧 HEX / ASCII（:120-126）。
    # 固件原值在 x=40；中文标签「字节/字符」比 HEX/ASC 宽，译文图右移到 48
    # 留出视觉间隔，避免读成「字节--」。
    val_x = 48 if zh else 40
    sc.caption(8, 236, t["k_hex"], cap)
    sc.text(val_x, 236, STATE["hex"], 14, C_DIM, max_w=232 - val_x)
    sc.caption(8, 256, t["k_asc"], cap)
    sc.text(val_x, 256, STATE["ascii"], 14, C_DIM, max_w=232 - val_x)

    # 安全标注与按键提示（:129-131）
    sc.caption(8, 276, t["safety"], 12 if zh else 14)
    sc.rule(294)
    sc.caption(8, 302, t["key"], 12 if zh else 14)
    return sc.im


def render_compare(zh_img: Image.Image, ascii_img: Image.Image) -> Image.Image:
    """左 = 固件实貌（ASCII），右 = 中文译文（文档参考）。"""
    gap, margin, top, cap_h, bottom = 32, 32, 96, 40, 92
    cw = zh_img.width
    out_w = margin * 2 + cw * 2 + gap
    out_h = top + cap_h + zh_img.height + bottom
    out = Image.new("RGB", (out_w, out_h), "#0D1218")
    d = ImageDraw.Draw(out)

    # 🔴 不用 ④ / emoji / 箭头：MapleMono-CN 缺这些字形，会渲染成方块
    d.text((margin, 22), "LoRa 信息屏（第四屏）· 中英文对照 240x320",
           font=font(38, True), fill=C_GREEN, anchor="lt")
    d.text((margin, 68), "读数取自 2026-11-14 冷启动日志 · ELF 396bc5bce…",
           font=font(22), fill=C_DIM, anchor="lt")

    left_x, right_x = margin, margin + cw + gap
    d.text((left_x, top + 4), "固件实貌  ASCII（板上真实渲染）",
           font=font(24, True), fill=C_TEXT, anchor="lt")
    d.text((right_x, top + 4), "中文译文  文档参考（非固件截图）",
           font=font(24, True), fill=C_TEXT, anchor="lt")

    y_img = top + cap_h
    out.paste(ascii_img, (left_x, y_img))
    out.paste(zh_img, (right_x, y_img))

    # 屏面细边框，避免深色图与深色底糊在一起
    for x in (left_x, right_x):
        d.rectangle((x - 1, y_img - 1, x + cw, y_img + zh_img.height),
                    outline=C_LINE, width=2)

    fy = y_img + zh_img.height + 22
    d.text((margin, fy),
           "注意：板上固件使用内置 Montserrat 字库，只能显示 ASCII；中文图仅为译文示意，未改固件、未重编烧录。",
           font=font(21), fill=C_WARN, anchor="lt")
    d.text((margin, fy + 32),
           "入口：GPIO4 外接按键双击进入 / 退出；单击仍为已验收的主界面与姿态页翻页。",
           font=font(21), fill=C_DIM, anchor="lt")
    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="docs/images",
                    help="输出目录（相对仓库根或绝对路径）")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    out = Path(args.out)
    if not out.is_absolute():
        out = root / out
    out.mkdir(parents=True, exist_ok=True)

    zh = render_screen(zh=True)
    ascii_ = render_screen(zh=False)
    cmp_ = render_compare(zh, ascii_)

    p1 = out / "gui_lora_zh.png"
    p2 = out / "gui_lora_compare.png"
    zh.save(p1, optimize=True)
    cmp_.save(p2, optimize=True)
    for p in (p1, p2):
        print(f"WROTE {p}  {p.stat().st_size} B")


if __name__ == "__main__":
    main()

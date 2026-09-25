# -*- coding: utf-8 -*-
"""状态栏 WiFi 图标：生成确定性位图（tier 图层）+ 红色斜杠掩膜，
输出 ①C 源码片段（供固件改动使用） ②逐像素 PNG ③整页对照 HTML 预览。

🔴 预览像素 = 设备像素：固件侧不调用任何弧线光栅器，直接使用本脚本产出的
   tier 表逐像素写颜色 ⇒ 审查通过的形状即为最终上屏形状，不存在二次偏差。

几何（定稿，见 .workbuddy/wifi_icon_tune.py 的候选 N）：
  盒 16x14；顶点（圆点圆心）像素中心坐标 (7.5, 11.5)
  弧半径 r = 4 / 7 / 10，描边半宽 0.5（≈1px 线），扇区 = 上方向 ±45°
  圆点半径 1.5（3x3 实心块）
  tier: 1=圆点 2=内弧 3=中弧 4=外弧（0=空）
"""
import math, zlib, struct, base64, pathlib, importlib.util, io, contextlib

# ── 几何参数（与固件常量一致）──
ICON_W, ICON_H = 16, 14
APEX = (7.5, 11.5)
RADII = (4.0, 7.0, 10.0)
HALF_W = 0.5
DOT_R = 1.5
FAN_DEG = 45.0
FAN_TOL = 0.5

def build_tier():
    g = [[0] * ICON_W for _ in range(ICON_H)]
    ax, ay = APEX
    for y in range(ICON_H):
        for x in range(ICON_W):
            dx = (x + 0.5) - ax
            dy = (y + 0.5) - ay
            d = math.hypot(dx, dy)
            if d <= DOT_R:
                g[y][x] = 1
                continue
            if dy < 0 and abs(dx) <= abs(dy) * math.tan(math.radians(FAN_DEG)) + FAN_TOL:
                for k, r in enumerate(RADII):
                    if abs(d - r) <= HALF_W:
                        g[y][x] = k + 2
                        break
    return g

def build_slash():
    """未连接斜杠掩膜：左上 → 右下（与常见"禁用"手势一致），1 = 画红斜杠。"""
    m = [[0] * ICON_W for _ in range(ICON_H)]
    steps = 60
    for i in range(steps + 1):
        t = i / steps
        x = int(round(t * (ICON_W - 1)))
        y = int(round(t * (ICON_H - 1)))
        if 0 <= x < ICON_W and 0 <= y < ICON_H:
            m[y][x] = 1
    return m

TIER = build_tier()
SLASH = build_slash()

# ── 配色（gui_theme.h）──
HEX = {"bg": "0B0F14", "panel": "151B22", "line": "30363D", "text": "E6EDF3",
       "dim": "7D8590", "ok": "2ECC71", "warn": "F1C40F", "alert": "E74C3C",
       "accent": "58A6FF", "green": "00FF00", "sky": "2E7BD6", "gnd": "8B5A2B"}
def rgb(h):
    return tuple(int(h[i:i + 2], 16) for i in (0, 2, 4))
C = {k: rgb(v) for k, v in HEX.items()}
DIAL_PAL = [C["sky"], C["gnd"], C["line"], C["bg"], C["text"], (0xB8, 0xC2, 0xCC),
            (0xCF, 0xD8, 0xE3), C["text"], C["green"], C["text"]]

def icon_rows(level, connected=True, slash=True):
    active = C["ok"] if connected else C["dim"]
    inactive = C["dim"]
    rows = []
    for y in range(ICON_H):
        row = []
        for x in range(ICON_W):
            t = TIER[y][x]
            row.append(C["panel"] if t == 0 else (active if t <= level + 1 else inactive))
        rows.append(row)
    if not connected and slash:
        for y in range(ICON_H):
            for x in range(ICON_W):
                if SLASH[y][x]:
                    rows[y][x] = C["alert"]
    return rows

# ── PNG（纯 stdlib 编码器）──
def png(w, h, rows):
    raw = bytearray()
    for r in rows:
        raw.append(0)
        for px in r:
            raw += bytes(px)
    def chunk(t, d):
        return (struct.pack(">I", len(d)) + t + d +
                struct.pack(">I", zlib.crc32(t + d) & 0xffffffff))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
            chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b""))

def scale(rows, k):
    out = []
    for r in rows:
        line = []
        for px in r:
            line += [px] * k
        for _ in range(k):
            out.append(line)
    return out

def b64(p):
    return "data:image/png;base64," + base64.b64encode(p).decode()

# ── ③ 页表盘：复用既有精确复刻渲染器（抑制其模块级输出）──
spec = importlib.util.spec_from_file_location("dial_sim", ".workbuddy/dial_sky_diff_sim.py")
ds = importlib.util.module_from_spec(spec)
with contextlib.redirect_stdout(io.StringIO()):
    spec.loader.exec_module(ds)
dial = ds.render(-8.0, 6.0)

def blank(w, h, col):
    return [[col] * w for _ in range(h)]

def rounded_rect(img, x0, y0, w, h, r, fill, border=None):
    """标准圆角矩形：cx/cy 为最近圆角圆心（非角区即像素自身 ⇒ dd=0 ⇒ 恒在内）。"""
    for y in range(y0, y0 + h):
        for x in range(x0, x0 + w):
            cx = min(max(x, x0 + r), x0 + w - 1 - r)
            cy = min(max(y, y0 + r), y0 + h - 1 - r)
            dd = (x - cx) ** 2 + (y - cy) ** 2
            if dd > r * r:
                continue
            corner = dd > 0
            edge = (dd >= (r - 1) ** 2) if corner else (
                x in (x0, x0 + w - 1) or y in (y0, y0 + h - 1))
            img[y][x] = border if (edge and border) else fill

def blit(img, src, pal, x0, y0):
    for y, row in enumerate(src):
        for x, v in enumerate(row):
            img[y0 + y][x0 + x] = pal[v]

def draw_icon(img, rows, x0, y0):
    for y, row in enumerate(rows):
        for x, px in enumerate(row):
            img[y0 + y][x0 + x] = px

ICON_X, ICON_Y = 6, 4   # 状态栏内：左对齐 x=6（与现状文本一致），22px 条带垂直居中

def page3(level=3, connected=True, slash=True):
    img = blank(240, 320, C["bg"])
    for y in range(22):
        img[y] = [C["panel"]] * 240
    rounded_rect(img, 6, 46, 228, 228, 20, C["line"])
    blit(img, dial, DIAL_PAL, 10, 50)
    draw_icon(img, icon_rows(level, connected, slash), ICON_X, ICON_Y)
    return png(240, 320, img)

def page2(level=3, connected=True, slash=True):
    img = blank(240, 320, C["bg"])
    for y in range(22):
        img[y] = [C["panel"]] * 240
    rounded_rect(img, 6, 232, 110, 52, 6, C["panel"], C["line"])
    rounded_rect(img, 124, 232, 110, 52, 6, C["panel"], C["line"])
    draw_icon(img, icon_rows(level, connected, slash), ICON_X, ICON_Y)
    return png(240, 320, img)

# ── C 源码片段（固件改动时直接取用）──
def c_array(name, grid, per_line=16):
    lines = ["static const uint8_t %s[%d][%d] = {" % (name, len(grid), len(grid[0]))]
    for row in grid:
        lines.append("    {" + ",".join("%d" % v for v in row) + "},")
    lines.append("};")
    return "\n".join(lines)

def build_snippet():
    tier = c_array("s_wifi_tier", TIER)
    slash = c_array("s_wifi_slash", SLASH)
    return f"""/* gui_wifi_icon.c —— 状态栏 WiFi 图标（自绘，位图由 .workbuddy/wifi_icon_gen.py 生成）
 *
 * tier 语义：0=空 1=圆点 2=内弧 3=中弧 4=外弧
 * 显示规则：tier <= level+1 用"有效色"，其余用"暗色"（保留扇面轮廓）
 *   level 3 强  (>= -55 dBm) 全亮
 *   level 2 中  (>= -67 dBm) 点亮 圆点+内弧+中弧
 *   level 1 弱  (>= -80 dBm) 点亮 圆点+内弧
 *   level 0 极弱 (<  -80 dBm) 只亮点
 *   未连接      : 全部暗色 + 红色斜杠
 */

#define WIFI_ICON_W {ICON_W}
#define WIFI_ICON_H {ICON_H}

{tier}

{slash}

/** 按 (level, connected) 重画图标画布（16x14 RGB565，448 B）。
 *  仅在"等级或连接态变化"时调用 —— 节流键必须是**等级**而不是原始 RSSI，
 *  否则每 1 dB 抖动都会触发一次重绘（现状文本就是这样，图标化后应顺带收敛）。 */
void wifi_icon_draw(uint16_t *buf, int level, bool connected) {{
  const uint16_t c_bg   = gui_d16(C_PANEL);
  const uint16_t c_on   = gui_d16(connected ? C_OK : C_DIM);
  const uint16_t c_off  = gui_d16(C_DIM);
  const uint16_t c_slash= gui_d16(C_ALERT);
  for (int y = 0; y < WIFI_ICON_H; y++) {{
    for (int x = 0; x < WIFI_ICON_W; x++) {{
      const uint8_t t = s_wifi_tier[y][x];
      uint16_t c = (t == 0) ? c_bg : ((t <= level + 1) ? c_on : c_off);
      if (!connected && s_wifi_slash[y][x]) {{
        c = c_slash;
      }}
      buf[(size_t)y * WIFI_ICON_W + (size_t)x] = c;
    }}
  }}
}}

/** RSSI -> 等级（0..3）。阈值与常见 Wi-Fi 分级一致，且覆盖 ESP32 实测范围。 */
static int wifi_icon_level(int rssi_dbm) {{
  if (rssi_dbm >= -55) return 3;
  if (rssi_dbm >= -67) return 2;
  if (rssi_dbm >= -80) return 1;
  return 0;
}}"""

# ── HTML 预览 ──
LEVELS = [
    ("强 · level 3", "≥ -55 dBm", 3, True, False),
    ("中 · level 2", "-56 ~ -67 dBm", 2, True, False),
    ("弱 · level 1", "-68 ~ -80 dBm", 1, True, False),
    ("极弱 · level 0", "< -80 dBm", 0, True, False),
    ("未连接（带斜杠）", "wifi_connected=false", 0, False, True),
    ("未连接（无斜杠）", "备选：不叠斜杠", 0, False, False),
]

def build_html():
    icon_imgs = []
    for (name, cond, lv, conn, sl) in LEVELS:
        rows = icon_rows(lv, conn, sl)
        p8 = b64(png(ICON_W * 8, ICON_H * 8, scale(rows, 8)))
        icon_imgs.append((name, cond, p8, lv, conn, sl))

    cells = "\n".join(
        f"""      <div class="cell">
        <img src="{p}" width="{ICON_W*8}" height="{ICON_H*8}" alt="{n}">
        <div class="cn">{n}</div>
        <div class="cc">{c}</div>
      </div>""" for (n, c, p, *_ ) in icon_imgs)

    tier_rows = "\n".join(
        "      <tr><td>%d</td><td><code>%s</code></td></tr>" %
        (y, ",".join(str(v) for v in TIER[y])) for y in range(ICON_H))
    slash_rows = "\n".join(
        "      <tr><td>%d</td><td><code>%s</code></td></tr>" %
        (y, ",".join(str(v) for v in SLASH[y])) for y in range(ICON_H))

    snippet = build_snippet().replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

    return f"""<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<title>状态栏 WiFi 图标 · 渲染审查（未改固件）</title>
<style>
  body {{ background:#0B0F14; color:#E6EDF3; font-family:"Microsoft YaHei",system-ui,sans-serif; margin:0; padding:24px 28px; }}
  h1 {{ font-size:20px; margin:0 0 4px; }}
  h2 {{ font-size:16px; margin:28px 0 10px; border-left:4px solid #58A6FF; padding-left:8px; }}
  .sub {{ color:#7D8590; font-size:13px; margin-bottom:6px; line-height:1.7; }}
  .wrap {{ display:flex; gap:26px; flex-wrap:wrap; align-items:flex-start; }}
  .shot {{ background:#000; padding:6px; border:1px solid #30363D; border-radius:4px; }}
  .shot img {{ display:block; image-rendering:pixelated; }}
  .cap {{ color:#7D8590; font-size:12px; margin-top:6px; }}
  .grid {{ display:flex; gap:18px; flex-wrap:wrap; }}
  .cell {{ background:#151B22; border:1px solid #30363D; border-radius:6px; padding:10px 12px; text-align:center; }}
  .cell img {{ image-rendering:pixelated; display:block; margin:0 auto 8px; }}
  .cn {{ font-size:13px; color:#E6EDF3; }}
  .cc {{ font-size:11px; color:#7D8590; margin-top:2px; }}
  table {{ border-collapse:collapse; font-size:12px; }}
  td,th {{ border:1px solid #30363D; padding:2px 8px; text-align:left; }}
  code {{ font-family:Consolas,monospace; color:#58A6FF; font-size:11px; }}
  pre {{ background:#151B22; border:1px solid #30363D; border-radius:6px; padding:12px; overflow:auto; font-size:12px; line-height:1.5; }}
  .ok {{ color:#2ECC71; }} .dim {{ color:#7D8590; }} .warn {{ color:#F1C40F; }}
  ul {{ line-height:1.8; font-size:13px; }}
</style></head><body>
<h1>状态栏 WiFi 图标 · 渲染审查图</h1>
<div class="sub">
  现状：状态栏 <code>s_lbl_wifi</code>（左上角，x=6，14 号 Montserrat）文本 <code>WIFI -62 dBm</code>，连接时 <span class="ok">C_OK 绿</span>、断开时 <span class="dim">C_DIM 灰</span>。<br>
  方案：改为 <b>16×14 自绘图标</b>（三层扇面弧 + 圆点），按 RSSI 分 4 级点亮；未连接时全灰并叠红色斜杠。<br>
  <b>本图为逐像素真实渲染</b>（图标与表盘像素由固件同算法生成；页面文字用浏览器字体近似，仅作位置参照）。<b>当前未修改任何固件</b>。
</div>

<h2>一、整页对照（240×320 @2×，图标在左上角状态栏）</h2>
<div class="wrap">
  <div>
    <div class="shot"><img src="{b64(page2(3, True, False))}" width="480" height="640"></div>
    <div class="cap">② 页 桌面时钟 · 方案（level 3 全亮）</div>
  </div>
  <div>
    <div class="shot"><img src="{b64(page3(3, True, False))}" width="480" height="640"></div>
    <div class="cap">③ 页 姿态仪 · 方案（level 3 全亮）</div>
  </div>
  <div>
    <div class="shot"><img src="{b64(page3(1, True, False))}" width="480" height="640"></div>
    <div class="cap">③ 页 · level 1（弱：只亮圆点 + 内弧）</div>
  </div>
  <div>
    <div class="shot"><img src="{b64(page2(0, False, True))}" width="480" height="640"></div>
    <div class="cap">② 页 · 未连接（全灰 + <span style="color:#E74C3C">红斜杠</span>）</div>
  </div>
</div>

<h2>二、图标六态（16×14 @8×，逐像素）</h2>
<div class="grid">
{cells}
</div>

<h2>三、RSSI 分级与配色</h2>
<table>
  <tr><th>等级</th><th>RSSI 判据</th><th>点亮 tier</th><th>有效色</th><th>未点亮</th></tr>
  <tr><td>3 强</td><td>≥ -55 dBm</td><td>圆点 + 内 + 中 + 外弧</td><td>C_OK #2ECC71</td><td>—</td></tr>
  <tr><td>2 中</td><td>-56 ~ -67 dBm</td><td>圆点 + 内 + 中弧</td><td>C_OK</td><td>外弧 C_DIM</td></tr>
  <tr><td>1 弱</td><td>-68 ~ -80 dBm</td><td>圆点 + 内弧</td><td>C_OK</td><td>中/外弧 C_DIM</td></tr>
  <tr><td>0 极弱</td><td>&lt; -80 dBm</td><td>圆点</td><td>C_OK</td><td>三弧 C_DIM</td></tr>
  <tr><td>未连接</td><td>wifi_connected=false</td><td>全部暗色 + 斜杠</td><td>C_DIM</td><td>斜杠 C_ALERT #E74C3C</td></tr>
</table>
<div class="sub" style="margin-top:8px">
  扇面轮廓恒以暗色保留（与手机状态栏一致）⇒ "几格信号"一眼可读；底图填 C_PANEL 与状态栏同色。
</div>

<h2>四、位图数据（tier 表 16×14，固件直接使用；0=空 1=点 2/3/4=内/中/外弧）</h2>
<div class="wrap">
  <table><tr><th>行</th><th>tier[行][列 0..15]</th></tr>{tier_rows}</table>
  <table><tr><th>行</th><th>slash[行][列 0..15]</th></tr>{slash_rows}</table>
</div>

<h2>五、固件改动要点（待你确认后再动手）</h2>
<ul>
  <li>新增 16×14 RGB565 画布（<b>448 B</b>，内部 RAM），置于状态栏 <code>x=6, y=4</code>（22px 条带垂直居中）。</li>
  <li><b>节流键改为"等级 + 连接态"</b>，不再用原始 RSSI：否则每 1 dB 抖动都重绘一次（现状文本的既有行为，图标化顺带收敛）。</li>
  <li>图标化后原文本位释放约 <b>90 px</b> 宽度。可选：图标右侧保留小号 dBm 数值（备选方案 B），或完全留白（方案 A，推荐）。</li>
  <li>不引入图片资源 / 新字体 / 弧线光栅器：只用上表 2 个 <code>uint8_t[14][16]</code>（共 <b>448 B</b> 只读数据）。</li>
  <li>改动落在 <code>gui.c</code> 状态栏与 <code>gui_update_status()</code>；按项目红线需重编 + 烧录 + 目视回归（长测门闩解除后才可做）。</li>
</ul>

<h2>六、待选：是否保留 dBm 数值（图标同为 8× 真实像素；右侧文字为浏览器字体模拟）</h2>
<div class="wrap">
  <div class="cell">
    <div style="display:flex;align-items:center;gap:0;background:#151B22;padding:8px">
      <img src="{b64(png(ICON_W*8, ICON_H*8, scale(icon_rows(3, True, False), 8)))}" width="{ICON_W*8}" height="{ICON_H*8}" style="image-rendering:pixelated">
    </div>
    <div class="cn">方案 A（推荐）：仅图标</div>
    <div class="cc">释放约 90 px 宽度，状态栏更干净</div>
  </div>
  <div class="cell">
    <div style="display:flex;align-items:center;gap:10px;background:#151B22;padding:8px">
      <img src="{b64(png(ICON_W*8, ICON_H*8, scale(icon_rows(3, True, False), 8)))}" width="{ICON_W*8}" height="{ICON_H*8}" style="image-rendering:pixelated">
      <span style="color:#7D8590;font-size:26px">-62 dBm</span>
    </div>
    <div class="cn">方案 B：图标 + dBm 数值</div>
    <div class="cc">保留精确读数（仍用 14 号 Montserrat，C_DIM 灰）</div>
  </div>
</div>

<h2>附：拟写入的 C 源码片段</h2>
<pre>{snippet}</pre>
</body></html>"""

if __name__ == "__main__":
    out_html = pathlib.Path(".workbuddy/preview_wifi_icon.html")
    out_html.write_text(build_html(), encoding="utf-8")
    out_c = pathlib.Path(".workbuddy/wifi_icon_snippet.c")
    out_c.write_text(build_snippet(), encoding="utf-8")
    print("已生成：", out_html, "(%d B)" % out_html.stat().st_size)
    print("已生成：", out_c, "(%d B)" % out_c.stat().st_size)
    print("\ntier 图预览（level 3：A=亮 / d=暗）：")
    for y in range(ICON_H):
        print("   " + "".join(("A" if (TIER[y][x] and TIER[y][x] <= 4) else ("d" if TIER[y][x] else ".")) for x in range(ICON_W)))
    print("\n图标占用像素：", sum(1 for r in TIER for v in r if v), " 斜杠像素：", sum(sum(r) for r in SLASH))

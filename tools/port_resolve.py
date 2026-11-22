#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""port_resolve.py —— 以 eFuse MAC 识别开发板（只读，绝不烧录）。

为什么以 MAC 为唯一身份判据
----------------------------
用户 2026-11-10 定：**板子的身份只认 eFuse MAC**，不认 COM 号、不认 USB 孔、
不认当前哪条通道在线。COM 口 / JTAG 只是「取数通道」，不是「身份」。

Espressif 官方依据（改代码前已核对）：
1. ESP-IoT-Solution《阻止 Windows 依据 USB 设备序列号递增 COM 编号》：
   「ESP32S3（usb-serial-jtag）… Serial 为设备 MAC 地址，每个设备均不同」
   ⇒ Windows PnP 里 `USB\\VID_303A&PID_1001\\<Serial>` 的 <Serial> 就是 MAC。
2. ESP-IDF v6.0.3《USB Serial/JTAG Controller Console》(esp32s3)：
   该控制器固定提供 CDC 串口 + JTAG 调试两功能，可并行；深睡/轻睡或 USB 引脚
   被重配时设备会从主机消失 ⇒ **通道缺席不等于板不在**。
3. ESP-IDF v6.0.3《JTAG Debugging》(esp32s3)：ESP32-S3 **不支持 SWD**，只有
   标准 JTAG；一根 USB 接 D+/D- 即可用内置 JTAG（board/esp32s3-builtin.cfg），
   或外接 ESP-Prog / FT2232H 类真 JTAG 适配器 ⇒ SWD-only 的 CMSIS-DAP 用不了。

因此本脚本主通道是 **Windows 全量 PnP 枚举（含 Status=Unknown 的历史节点）**，
完全不打开串口、不复位芯片、不依赖 pyserial。串口只是「板在线时」用于解析
当前 COM 号的附属信息；`--probe-serial` 才会调用 esptool（会硬复位，显式开启）。

登记表
------
`.workbuddy/board_map.json`（每树一份，`.gitignore` 已整目录排除、不入库）：
    { "_comment": "...", "main": "1c:db:d4:99:5b:f8", "v2.0": null }
键 = 版本线，值 = 该线板的 MAC；`_` 开头的键是说明，`null` = 尚未登记。

用法
----
    python tools/port_resolve.py --probe                 # 列出所有 MAC + 线属 + 通道状态
    python tools/port_resolve.py --probe --json          # 机器可读
    python tools/port_resolve.py --line main             # 输出该线板此刻的串口（拿不到就说拿不到）
    python tools/port_resolve.py --mac 1c:db:d4:99:5b:f8  # 反查这块板属于哪条线
    python tools/port_resolve.py --enroll v2.0 --mac ...   # 显式登记（写操作）
    python tools/port_resolve.py --probe-serial          # 附加：esptool chip_id 在线复核（会硬复位）
    python tools/port_resolve.py --jtag-mac              # 走 JTAG 直读 eFuse MAC（stdout 单值）
    python tools/port_resolve.py --jtag-enroll v2.0      # JTAG 实测 MAC 后登记（含 PnP 交叉校验）
    python tools/port_resolve.py --jtag-cfg interface/ftdi/esp32_devkitj_v1.cfg \
                                 --jtag-cfg target/esp32s3.cfg --jtag-mac  # 外部真 JTAG 适配器
    python tools/port_resolve.py --selftest              # 纯函数自测，不碰硬件

退出码
------
    0 = 成功（含 --probe 完成）   2 = 未发现任何 303A:1001 板
    3 = 发现板但 MAC 未登记       4 = 用法/登记表错误
    5 = 板已识别但当前无可用串口（历史/离线节点）
    6 = JTAG 通道不可用 / 读不到 eFuse MAC

🔴 纪律：本脚本只读，不含任何烧录 / 复位（除显式 --probe-serial）/ 改配置动作。
   设计上属「两树共用同一实现」；同步到另一棵树需按 docs/版本隔离禁令.md 经批准。
"""

import argparse
import datetime
import json
import re
import subprocess
import sys
from pathlib import Path

# ── 解析规则（全部是确定性纯函数，便于 --selftest 覆盖） ────────────────────
RE_COMPOSITE = re.compile(r"^USB\\VID_303A&PID_1001\\(?P<serial>[^\\]+)$", re.I)
RE_MI = re.compile(r"^USB\\VID_303A&PID_1001&MI_(?P<mi>\d+)\\", re.I)
RE_MAC_COLON = re.compile(r"^[0-9a-f]{2}(?::[0-9a-f]{2}){5}$")
RE_MAC_HEX = re.compile(r"^[0-9a-f]{12}$")
RE_PORT = re.compile(r"^COM\d+$", re.I)

# PowerShell：只输出 ASCII 字段，避免 5.1 管道 OEM 编码把中文 FriendlyName 弄乱。
# 字段：Status | InstanceId | Parent(DEVPKEY_Device_Parent) | COM(从 FriendlyName 提取) | Class
PS_SCRIPT = r"""
$ErrorActionPreference = 'SilentlyContinue'
Get-PnpDevice | Where-Object { $_.InstanceId -match 'VID_303A' } | ForEach-Object {
    $parent = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_Parent').Data
    $com = ''
    if ($_.FriendlyName -match '\(COM(\d+)\)') { $com = 'COM' + $Matches[1] }
    '{0}|{1}|{2}|{3}|{4}' -f $_.Status, $_.InstanceId, $parent, $com, $_.Class
}
"""


def norm_mac(value):
    """把 MAC 归一成小写冒号分隔；不是合法 MAC 返回 None（绝不猜）。"""
    if not isinstance(value, str):
        return None
    s = value.strip().lower()
    if RE_MAC_COLON.match(s):
        return s
    if RE_MAC_HEX.match(s):
        return ":".join(s[i:i + 2] for i in range(0, 12, 2))
    return None


def parse_pnp(text):
    """纯函数：把 PowerShell 输出解析成 {mac: board} 的字典。

    关联方式不靠字符串前缀猜：`MI_00` / `MI_02` 节点的 parent 字段
    （DEVPKEY_Device_Parent）直接指向复合设备节点，两侧 normcase 后精确相等。
    """
    composites = {}        # normcase(instance_id) -> mac
    composite_status = {}  # normcase(instance_id) -> Status
    nodes = []             # 原始节点，供第二轮关联

    for raw in text.splitlines():
        line = raw.strip()
        if not line or "|" not in line:
            continue
        parts = line.split("|")
        if len(parts) < 5:
            continue
        status, iid, parent, com, cls = (p.strip() for p in parts[:5])
        if "VID_303A" not in iid.upper():
            continue
        m = RE_COMPOSITE.match(iid)
        if m:
            mac = norm_mac(m.group("serial"))
            if mac:
                composites[_key(iid)] = mac
                composite_status[_key(iid)] = status
        nodes.append({
            "status": status, "instance_id": iid, "parent": parent,
            "com": com if RE_PORT.match(com) else "", "class": cls,
        })

    boards = {}
    for key, mac in composites.items():
        own = composite_status.get(key, "Unknown")
        boards[mac] = {
            "mac": mac,
            # 复合节点自身的 Status 也要算进在线判定：它的 parent 是根集线器，
            # 第二轮的 parent 关联永远走不到自己，不能只靠 MI 节点推断。
            "status": own,
            "online": own.upper() == "OK",
            "ports": [],
            "jtag_node": False,
            "jtag_online": False,
            "interfaces": [],
        }

    for n in nodes:
        key = _key(n["parent"])
        if key not in composites:
            continue
        board = boards[composites[key]]
        is_online = n["status"].upper() == "OK"
        if is_online:
            board["online"] = True
        mi = RE_MI.match(n["instance_id"])
        if not mi:
            board["status"] = n["status"] or board["status"]
            continue
        which = mi.group("mi")
        board["interfaces"].append({
            "mi": which, "status": n["status"],
            "class": n["class"], "com": n["com"],
        })
        if which == "00":
            if is_online and n["com"] and n["com"].upper() not in board["ports"]:
                board["ports"].append(n["com"].upper())
        elif which == "02":
            board["jtag_node"] = True
            if is_online:
                board["jtag_online"] = True
    return boards


def _key(value):
    """PnP instance id 比对：大小写不敏感 + 去首尾空白。"""
    return (value or "").strip().lower()


def load_registry(path):
    """纯函数式读取：返回 {line: mac}，跳过 `_` 说明键与 null 未登记项。"""
    p = Path(path)
    if not p.is_file():
        raise ValueError("登记表不存在：%s" % p)
    data = json.loads(p.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError("登记表必须是 JSON 对象")
    out = {}
    for line, mac in data.items():
        if line.startswith("_"):
            continue
        norm = norm_mac(mac) if mac else None
        if norm:
            out[line] = norm
    return out


def resolve_line(boards, registry):
    """给每块板挂上 line / registered 标记，返回 (boards, mac_to_line)。

    🔴 登记表的值在这里**再归一一次**：不能假定调用方已经跑过 norm_mac。
    否则登记表里一个大写 MAC 就会让「同板登记两线」的歧义检测漏报（假阴性），
    进而可能把固件烧到错线的板上。
    """
    mac_to_line = {}
    for line, raw in registry.items():
        if line.startswith("_"):
            continue
        mac = norm_mac(raw)
        if not mac:
            continue
        mac_to_line.setdefault(mac, []).append(line)
    for mac, b in boards.items():
        lines = mac_to_line.get(mac, [])
        b["line"] = lines[0] if len(lines) == 1 else (",".join(sorted(lines)) if lines else None)
        b["registered"] = bool(lines)
        b["ambiguous"] = len(lines) > 1   # 同一 MAC 登记给多条线 = 登记表错误
    return boards, mac_to_line


def pnp_probe():
    """只读探测：调 PowerShell 全量 PnP（含历史节点），不打开任何串口。"""
    try:
        r = subprocess.run(
            ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", PS_SCRIPT],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=90,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise RuntimeError("PowerShell PnP 枚举失败：%s" % exc)
    if r.returncode != 0:
        raise RuntimeError("PowerShell 退出码 %d：%s" % (r.returncode, (r.stderr or "")[:300]))
    return parse_pnp(r.stdout)


def soak_gate_active(home=None):
    """只读检查长测门闩是否存在（不读内容、不修改）。"""
    root = Path(home) if home else Path.home()
    return (root / ".workbuddy" / "soak-active").is_file()


def esptool_probe(python_exe=None, allowed_ports=None):
    """可选第二通道：只对**已按 PnP 识别出的 ESP 板端口**跑 esptool chip_id 读 MAC。

    ⚠️ 会触发硬复位（`--after hard_reset`，陷阱 108），JTAG 调试期间不要用。
    🔴 绝不遍历主机上全部串口：那会把无关的 CH340 / Pico 等板也硬复位一遍。
       `allowed_ports` 为空时直接跳过，返回说明。
    仅在显式 `--probe-serial` 时调用；失败不影响主判据。
    """
    if allowed_ports is not None and not allowed_ports:
        return {}, "无在线的 303A:1001 板端口，跳过串口复核（未打扰任何设备）"
    allow = None if allowed_ports is None else {p.upper() for p in allowed_ports}
    try:
        import serial.tools.list_ports  # noqa: F401  (仅 IDF venv 里有)
    except ImportError:
        return {}, "未安装 pyserial，跳过串口复核（请用 IDF venv python）"
    py = python_exe or sys.executable
    found, notes = {}, []
    for p in serial.tools.list_ports.comports():
        if allow is not None and p.device.upper() not in allow:
            continue
        try:
            r = subprocess.run(
                [py, "-m", "esptool", "--chip", "auto", "-p", p.device,
                 "--before", "default_reset", "--after", "hard_reset",
                 "--connect-attempts", "2", "chip_id"],
                capture_output=True, text=True, errors="replace", timeout=40,
            )
            m = re.search(r"MAC:\s*([0-9a-fA-F:]{17}|[0-9a-fA-F]{12})", r.stdout + r.stderr)
            if m:
                mac = norm_mac(m.group(1))
                if mac:
                    found[mac] = p.device
        except (OSError, subprocess.TimeoutExpired) as exc:
            notes.append("%s: %s" % (p.device, type(exc).__name__))
    return found, "; ".join(notes)


# ── JTAG 通道：直读芯片 eFuse MAC（只读，绝不烧录 / 擦除 / 改配置） ───────────
# 官方依据（改本段代码前已核对，见文件头第 3 条）：
#   soc/esp32s3/register/soc/efuse_reg.h：
#     EFUSE_RD_MAC_SPI_SYS_0_REG = 0x60007000+0x44 → MAC 低 32 位
#     EFUSE_RD_MAC_SPI_SYS_1_REG = 0x60007000+0x48 → [15:0] MAC 高 16 位
#   components/efuse/esp32s3/esp_efuse_table.c 的
#     MAC_FACTORY[] = {BLK1,40,8},{32,8},{24,8},{16,8},{8,8},{0,8}
#     ⇒ esp_efuse_read_field_blob() 按数组顺序填 dst 低位 ⇒ MAC 是 48 位
#       **大端**整数（mac[0] 在最高字节），绝不能按小端字序拼，否则会错线登记。
#   components/esp_hw_support/mac_addr.c：esp_efuse_mac_get_default() 即
#     esp_efuse_read_field_blob(ESP_EFUSE_MAC_FACTORY, mac, 48)。
DEFAULT_OPENOCD = (r"C:\Espressif\tools\openocd-esp32"
                   r"\v0.12.0-esp32-20260703\openocd-esp32\bin\openocd.exe")
DEFAULT_OPENOCD_SCRIPTS = (r"C:\Espressif\tools\openocd-esp32"
                           r"\v0.12.0-esp32-20260703\openocd-esp32\share\openocd\scripts")
DEFAULT_JTAG_CFG = "board/esp32s3-builtin.cfg"
REG_MAC_LOW = 0x60007044
REG_MAC_HIGH = 0x60007048
# OpenOCD mdw 输出形如："0x60007044: d4995bf8"
RE_MDW = re.compile(r"0x([0-9a-fA-F]{8})\s*:\s*(?:0x)?([0-9a-fA-F]{8})\b")
# 🔴 2026-11-10 真机实测（换线后 JTAG 已通）：把多条命令用分号串在**同一个 -c**
#    里时，halt 是异步的，后续 mdw 会静默不输出 —— 无 Error、rc=0、拿到 0/2 个
#    寄存器，极易被误判成「JTAG 通道不可用」。必须每条命令各占一个 -c 参数。
#    末尾用 shutdown（exit 在 OpenOCD 0.12 已废弃并会触发 DEPRECATED 警告）。
JTAG_CMDS = ["init",
             "halt",
             "mdw 0x%08x" % REG_MAC_LOW,
             "mdw 0x%08x" % REG_MAC_HIGH,
             "resume",
             "shutdown"]


def build_jtag_cmd(openocd=DEFAULT_OPENOCD, scripts=DEFAULT_OPENOCD_SCRIPTS,
                   cfgs=None):
    """组装 OpenOCD 命令行；cfg 可多份（外部 JTAG 适配器需 interface + target）。

    🔴 每条 Tcl 命令必须是独立的 ``-c`` 参数，不能合并成分号串（见 JTAG_CMDS 注释）。
    """
    cfgs = cfgs or [DEFAULT_JTAG_CFG]
    cmd = [openocd, "-s", scripts]
    for cfg in cfgs:
        cmd += ["-f", cfg]
    for tcl in JTAG_CMDS:
        cmd += ["-c", tcl]
    return cmd


def parse_mdw_words(text):
    """只从 OpenOCD 输出里取两个 MAC 寄存器的 32 位值。"""
    words = {}
    for addr, val in RE_MDW.findall(text or ""):
        a, v = int(addr, 16), int(val, 16)
        if a in (REG_MAC_LOW, REG_MAC_HIGH):
            words[a] = v
    return words


def mac_from_efuse_words(low32, high16):
    """按 IDF MAC_FACTORY[] 顺序还原 6 字节 MAC（48 位大端整数）。"""
    value = ((high16 & 0xFFFF) << 32) | (low32 & 0xFFFFFFFF)
    if value in (0, 0xFFFFFFFFFFFF):
        raise ValueError("eFuse MAC 全 0 / 全 F，读值不可信")
    return ":".join("%02x" % ((value >> (8 * (5 - i))) & 0xFF) for i in range(6))


def jtag_read_mac(openocd=DEFAULT_OPENOCD, scripts=DEFAULT_OPENOCD_SCRIPTS,
                  cfgs=None, timeout=60):
    """走 JTAG 直读 eFuse MAC。返回 (mac|None, detail)；失败不抛异常。

    ⚠️ 唯一副作用：halt/resume 会瞬时暂停 CPU，不改 flash / eFuse / 配置、
       不硬复位、不烧录。长测门闩开启时调用方必须先拒绝（会打断日志采集）。
    """
    cmd = build_jtag_cmd(openocd, scripts, cfgs)
    detail = {"cmd": cmd, "cfgs": cfgs or [DEFAULT_JTAG_CFG],
              "rc": None, "words": {}, "tail": [], "ok": False, "reason": ""}
    try:
        r = subprocess.run(cmd, capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=timeout)
    except (OSError, subprocess.TimeoutExpired) as exc:
        detail["reason"] = "OpenOCD 启动/超时失败：%s" % exc
        return None, detail
    text = (r.stdout or "") + (r.stderr or "")
    words = parse_mdw_words(text)
    detail["rc"] = r.returncode
    detail["words"] = {hex(k): "0x%08x" % v for k, v in words.items()}
    detail["tail"] = [l.strip()[:200] for l in text.splitlines()
                      if any(k in l for k in ("Error:", "Error :", "JTAG not supported",
                                              "could not find", "tap/device found",
                                              "Target not halted", "all ones",
                                              "all zeroes"))][-10:]
    if r.returncode != 0 or REG_MAC_LOW not in words or REG_MAC_HIGH not in words:
        detail["reason"] = ("JTAG 通道不可用或读不到 eFuse 寄存器"
                            "（rc=%s，收到 %d/2 个寄存器）" % (r.returncode, len(words)))
        return None, detail
    try:
        mac = mac_from_efuse_words(words[REG_MAC_LOW], words[REG_MAC_HIGH])
    except ValueError as exc:
        detail["reason"] = str(exc)
        return None, detail
    detail["ok"] = True
    return mac, detail


def write_enrollment(reg_path, line, mac, meta=None):
    """唯一的写表入口：登记前做重复 / 覆盖检查，返回 (ok, 说明)。"""
    try:
        raw = json.loads(reg_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return False, "读登记表失败：%s" % exc
    for other, existing in raw.items():
        if other.startswith("_") or other == line:
            continue
        if norm_mac(existing) == mac:
            return False, "该 MAC 已登记给 %s，拒绝重复登记" % other
    current = norm_mac(raw.get(line))
    if current and current != mac:
        return False, "%s 已登记 %s，拒绝覆盖（先人工确认再改）" % (line, raw[line])
    raw[line] = mac
    raw["_updated"] = datetime.date.today().isoformat()
    if meta:
        for k, v in meta.items():
            raw[k] = v
    try:
        reg_path.write_text(json.dumps(raw, ensure_ascii=False, indent=2) + "\n",
                            encoding="utf-8")
    except OSError as exc:
        return False, "写登记表失败：%s" % exc
    return True, "已登记 %s -> %s（%s）" % (line, mac, reg_path)


def selftest():
    """D9：确定性验证，覆盖正例 + 反例（防假阳性/假阴性），不碰硬件。"""
    cases = []

    def check(name, got, want):
        ok = got == want
        cases.append((name, ok, got, want))
        return ok

    # MAC 归一：合法 / 非法 / 空 / 非法长度 —— 非法一律 None，绝不猜
    check("mac 大写冒号", norm_mac("1C:DB:D4:99:5B:F8"), "1c:db:d4:99:5b:f8")
    check("mac 12位无分隔", norm_mac("1CDBD4995BF8"), "1c:db:d4:99:5b:f8")
    check("mac 带空白", norm_mac("  1c:db:d4:99:5b:f8  "), "1c:db:d4:99:5b:f8")
    check("mac 非法字符", norm_mac("1c:db:d4:99:5b:zz"), None)
    check("mac 长度不对", norm_mac("1c:db:d4:99:5b"), None)
    check("mac 非字符串", norm_mac(None), None)

    # 复合节点 + MI_00/MI_02 经 parent 精确关联
    sample = "\n".join([
        "Unknown|USB\\VID_303A&PID_1001&MI_00\\6&29CD5177&0&0000|USB\\VID_303A&PID_1001\\1C:DB:D4:99:5B:F8|COM3|Ports",
        "Unknown|USB\\VID_303A&PID_1001\\1C:DB:D4:99:5B:F8|USB\\ROOT_HUB30\\4&253a3254&0&0||USB",
        "Unknown|USB\\VID_303A&PID_1001&MI_02\\6&29CD5177&0&0002|USB\\VID_303A&PID_1001\\1C:DB:D4:99:5B:F8||USBDevice",
        # 反例：别家厂商 / 别的产品号，不得混进来
        "OK|USB\\VID_1A86&PID_7523\\6&21724893&0&2||COM9|Ports",
        "OK|USB\\VID_303A&PID_0002\\DEADBEEF||COM8|Ports",
    ])
    boards = parse_pnp(sample)
    check("PnP 只认 303A:1001 复合节点", sorted(boards), ["1c:db:d4:99:5b:f8"])
    b = boards["1c:db:d4:99:5b:f8"]
    check("历史节点 online=False", b["online"], False)
    check("离线节点不给端口", b["ports"], [])
    check("识别到 JTAG 接口节点", b["jtag_node"], True)
    check("JTAG 亦离线", b["jtag_online"], False)
    check("接口数=2", len(b["interfaces"]), 2)

    # 在线节点才给端口
    online = sample.replace("Unknown|USB\\VID_303A&PID_1001&MI_00", "OK|USB\\VID_303A&PID_1001&MI_00")
    bo = parse_pnp(online)["1c:db:d4:99:5b:f8"]
    check("在线 MI_00 解析出 COM", bo["ports"], ["COM3"])
    check("在线状态置位", bo["online"], True)

    # 多块板互不串味
    two = sample + "\nOK|USB\\VID_303A&PID_1001\\AA:BB:CC:DD:EE:FF|USB\\ROOT_HUB30\\x||USB"
    bt = parse_pnp(two)
    check("多板 MAC 各自独立", sorted(bt), ["1c:db:d4:99:5b:f8", "aa:bb:cc:dd:ee:ff"])
    check("第二块板不应继承第一块的端口", bt["aa:bb:cc:dd:ee:ff"]["ports"], [])

    # 登记表 / 线属反查
    reg = {"_comment": "x", "main": "1c:db:d4:99:5b:f8", "v2.0": None}
    check("登记表跳过说明键与 null", load_registry_dict(reg), {"main": "1c:db:d4:99:5b:f8"})
    resolved, _ = resolve_line(bt, load_registry_dict(reg))
    check("已登记 MAC 命中 main", resolved["1c:db:d4:99:5b:f8"]["line"], "main")
    check("未登记 MAC 标 None", resolved["aa:bb:cc:dd:ee:ff"]["line"], None)
    check("未登记 MAC registered=False", resolved["aa:bb:cc:dd:ee:ff"]["registered"], False)
    dup, _ = resolve_line(bt, {"main": "1c:db:d4:99:5b:f8", "other": "1C:DB:D4:99:5B:F8"})
    check("同 MAC 登记两线须报歧义", dup["1c:db:d4:99:5b:f8"]["ambiguous"], True)
    check("登记表大写 MAC 仍须报歧义", dup["1c:db:d4:99:5b:f8"]["ambiguous"], True)
    upper, _ = resolve_line(bt, {"main": "1CDBD4995BF8"})
    check("登记表未归一 MAC 仍能命中", upper["1c:db:d4:99:5b:f8"]["line"], "main")

    # 复合节点在线、但两个接口都是历史节点：判「在线」不等于「有可用端口」
    half = sample.replace("Unknown|USB\\VID_303A&PID_1001\\1C:DB:D4:99:5B:F8",
                          "OK|USB\\VID_303A&PID_1001\\1C:DB:D4:99:5B:F8")
    bh = parse_pnp(half)["1c:db:d4:99:5b:f8"]
    check("复合节点在线即 online=True", bh["online"], True)
    check("在线但接口离线仍不给端口", bh["ports"], [])

    # 端到端输出契约：--line 的 stdout 必须是单个端口名，人读表格一律 stderr。
    # 用 monkeypatch 注入构造的 PnP 文本，不碰硬件、不写文件。
    import contextlib
    import io
    online_full = (sample
                   .replace("Unknown|USB\\VID_303A&PID_1001&MI_00", "OK|USB\\VID_303A&PID_1001&MI_00")
                   .replace("|COM3|Ports", "|COM7|Ports"))
    orig_probe, orig_load = pnp_probe, load_registry
    globals()["pnp_probe"] = lambda: parse_pnp(online_full)
    globals()["load_registry"] = lambda p: {"main": "1c:db:d4:99:5b:f8"}
    try:
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(io.StringIO()):
            rc = main(["--line", "main"])
        check("--line 在线时 rc=0", rc, 0)
        check("--line stdout 只含端口名", buf.getvalue().strip(), "COM7")

        buf2 = io.StringIO()
        globals()["pnp_probe"] = lambda: parse_pnp(sample)   # 全离线
        with contextlib.redirect_stdout(buf2), contextlib.redirect_stderr(io.StringIO()):
            rc2 = main(["--line", "main"])
        check("--line 通道不通 rc=5", rc2, 5)
        check("--line 失败时 stdout 为空", buf2.getvalue().strip(), "")
    finally:
        globals()["pnp_probe"], globals()["load_registry"] = orig_probe, orig_load

    # 安全边界：长测门闩开启时 --probe-serial 必须被拒，且绝不调用 esptool。
    orig_gate, orig_esp = soak_gate_active, esptool_probe
    called = []
    globals()["soak_gate_active"] = lambda: True
    globals()["load_registry"] = lambda p: {"main": "1c:db:d4:99:5b:f8"}
    globals()["pnp_probe"] = lambda: parse_pnp(sample)
    globals()["esptool_probe"] = lambda *a, **k: (called.append(1) or ({}, ""))
    try:
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            rc = main(["--probe-serial"])
        check("长测门闩开启时拒绝串口探针", rc, 4)
        check("门闩开启时未调用 esptool", called, [])
    finally:
        globals()["soak_gate_active"], globals()["esptool_probe"] = orig_gate, orig_esp
        # 🔴 一并恢复：否则这两个 monkeypatch 会泄漏到后面的用例（本轮修掉的老缺陷）。
        globals()["load_registry"], globals()["pnp_probe"] = orig_load, orig_probe

    # 无候选端口时必须直接跳过，绝不遍历主机上其它（无关的）串口。
    empty_ports, note = esptool_probe(allowed_ports=[])
    check("无候选端口时不跑 esptool", empty_ports, {})
    check("无候选端口时给出跳过说明", "跳过串口复核" in note, True)

    # 门闩路径判定用临时目录构造正反例，不依赖真机门闩当前状态（保持确定性）。
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        check("门闩路径判定：无文件→False", soak_gate_active(td), False)
        d = Path(td) / ".workbuddy"
        d.mkdir()
        (d / "soak-active").write_text("x", encoding="utf-8")
        check("门闩路径判定：有文件→True", soak_gate_active(td), True)

    # ── JTAG 通道：eFuse MAC 字节序 + 登记安全 + 通道离线行为 ────────────────
    # 48 位大端来自 esp_efuse_table.c 的 MAC_FACTORY[] 顺序；拼反会错线登记。
    check("MAC 48位大端还原", mac_from_efuse_words(0xD4995BF8, 0x1CDB),
          "1c:db:d4:99:5b:f8")
    check("mdw 解析两个寄存器",
          parse_mdw_words("Info : foo\n0x60007044: d4995bf8\n0x60007048: 00001cdb\n"),
          {REG_MAC_LOW: 0xD4995BF8, REG_MAC_HIGH: 0x00001CDB})
    check("mdw 带 0x 值前缀也能解析",
          parse_mdw_words("0x60007044: 0xd4995bf8 0x60007048: 0x00001cdb"),
          {REG_MAC_LOW: 0xD4995BF8, REG_MAC_HIGH: 0x00001CDB})
    check("mdw 只有一行不能算成功",
          len(parse_mdw_words("0x60007044: d4995bf8")), 1)
    for name, lo, hi in (("全 0 MAC 必须拒绝", 0, 0),
                         ("全 F MAC 必须拒绝", 0xFFFFFFFF, 0xFFFF)):
        try:
            mac_from_efuse_words(lo, hi)
            rejected = False
        except ValueError:
            rejected = True
        check(name, rejected, True)
    check("外部 JTAG 多 cfg 正确拼装",
          build_jtag_cmd(cfgs=["interface/ftdi/a.cfg", "target/esp32s3.cfg"]).count("-f"), 2)
    check("JTAG 命令只含只读操作",
          all(k not in " ".join(JTAG_CMDS)
              for k in ("flash", "program_esp", "reset", "mww", "erase")),
          True)
    # 🔴 2026-11-10 真机缺陷回归：单串分号会让 mdw 静默不输出
    #    （rc=0、无 Error、0/2 寄存器），必须每条命令各占一个 -c。
    jc = build_jtag_cmd()
    cvals = [jc[i + 1] for i, x in enumerate(jc) if x == "-c"]
    check("每条 Tcl 命令独立 -c 且顺序不变", cvals, JTAG_CMDS)
    check("禁止把命令合并成分号串", all(";" not in x for x in jc), True)
    check("两个 mdw 寄存器地址都在命令里",
          all(any(("0x%08x" % a) in c for c in jc)
              for a in (REG_MAC_LOW, REG_MAC_HIGH)), True)
    check("末尾用 shutdown 而非废弃的 exit", jc[-1], "shutdown")
    check("真机 JTAG 读数还原 MAC（2026-11-10 实测）",
          mac_from_efuse_words(0xD4995BF8, 0x00001CDB), "1c:db:d4:99:5b:f8")

    # 写表：重复登记 / 覆盖已登记值一律拒绝（防错线）。
    with tempfile.TemporaryDirectory() as td:
        rp = Path(td) / "board_map.json"
        rp.write_text(json.dumps({"main": "1c:db:d4:99:5b:f8", "v2.0": None}),
                      encoding="utf-8")
        ok, _ = write_enrollment(rp, "v2.0", "aa:bb:cc:dd:ee:ff")
        check("新 MAC 可登记到空线", ok, True)
        check("登记值写入正确",
              json.loads(rp.read_text(encoding="utf-8"))["v2.0"], "aa:bb:cc:dd:ee:ff")
        ok2, _ = write_enrollment(rp, "main", "aa:bb:cc:dd:ee:ff")
        check("同 MAC 跨线重复登记被拒", ok2, False)
        ok3, _ = write_enrollment(rp, "v2.0", "11:22:33:44:55:66")
        check("已有登记不被静默覆盖", ok3, False)
        ok4, _ = write_enrollment(rp, "v2.0", "aa:bb:cc:dd:ee:ff",
                                  {"_jtag_verified": "x"})
        check("同值重登记幂等且写元数据", ok4, True)

    # JTAG 通道离线时 --jtag-mac 必须返回 6 且 stdout 为空（绝不猜 MAC）。
    orig_gate2, orig_jtag = soak_gate_active, jtag_read_mac
    globals()["soak_gate_active"] = lambda: False
    globals()["load_registry"] = lambda p: {"main": "1c:db:d4:99:5b:f8"}
    globals()["jtag_read_mac"] = lambda *a, **k: (None, {
        "cmd": ["openocd"], "cfgs": ["board/esp32s3-builtin.cfg"],
        "rc": 1, "words": {}, "tail": ["Error: esp_usb_jtag: could not find or open device!"],
        "ok": False, "reason": "JTAG 通道不可用"})
    try:
        with contextlib.redirect_stdout(io.StringIO()) as buf_j, \
             contextlib.redirect_stderr(io.StringIO()):
            rc_j = main(["--jtag-mac"])
        check("JTAG 离线时 --jtag-mac rc=6", rc_j, 6)
        check("JTAG 离线时 stdout 为空", buf_j.getvalue().strip(), "")
    finally:
        globals()["soak_gate_active"], globals()["jtag_read_mac"] = orig_gate2, orig_jtag
        globals()["load_registry"] = orig_load

    bad = [c for c in cases if not c[1]]
    for name, ok, got, want in cases:
        print("  %s %-32s got=%r want=%r" % ("PASS" if ok else "FAIL", name, got, want))
    print("selftest: %d/%d 通过" % (len(cases) - len(bad), len(cases)))
    return 0 if not bad else 1


def load_registry_dict(data):
    """selftest 用的内存版 load_registry（同一规则，避免写临时文件）。"""
    out = {}
    for line, mac in data.items():
        if line.startswith("_"):
            continue
        norm = norm_mac(mac) if mac else None
        if norm:
            out[line] = norm
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description="以 eFuse MAC 识别开发板（只读）")
    ap.add_argument("--probe", action="store_true", help="列出所有发现的 MAC + 线属 + 通道状态")
    ap.add_argument("--line", metavar="NAME", help="输出该版本线板的当前串口")
    ap.add_argument("--mac", metavar="MAC", help="反查该 MAC 属于哪条线")
    ap.add_argument("--enroll", metavar="NAME", help="登记版本线（须配合 --mac，唯一写操作）")
    ap.add_argument("--tree", metavar="PATH", help="指定工作树根（默认：脚本所在树的上一级）")
    ap.add_argument("--registry", metavar="PATH", help="指定登记表路径")
    ap.add_argument("--probe-serial", action="store_true", help="附加 esptool chip_id 复核（会硬复位）")
    ap.add_argument("--python", metavar="PATH", help="跑 esptool 的 python（默认 sys.executable）")
    ap.add_argument("--json", action="store_true", help="机器可读输出")
    ap.add_argument("--jtag-mac", action="store_true", help="走 JTAG 直读 eFuse MAC（stdout 单值）")
    ap.add_argument("--jtag-enroll", metavar="NAME", help="JTAG 实测 MAC 后登记到该版本线")
    ap.add_argument("--jtag-cfg", action="append", metavar="CFG",
                    help="OpenOCD -f 配置（可多次；默认 board/esp32s3-builtin.cfg）")
    ap.add_argument("--openocd", metavar="PATH", default=DEFAULT_OPENOCD)
    ap.add_argument("--openocd-scripts", metavar="PATH", default=DEFAULT_OPENOCD_SCRIPTS)
    ap.add_argument("--jtag-timeout", type=int, default=60, metavar="SEC")
    ap.add_argument("--selftest", action="store_true", help="纯函数自测，不碰硬件")
    args = ap.parse_args(argv)

    if args.selftest:
        return selftest()

    tree = Path(args.tree).resolve() if args.tree else Path(__file__).resolve().parent.parent
    reg_path = Path(args.registry).resolve() if args.registry else tree / ".workbuddy" / "board_map.json"

    try:
        registry = load_registry(reg_path)
    except (ValueError, OSError) as exc:
        print("ERROR: %s" % exc, file=sys.stderr)
        return 4

    if args.jtag_mac or args.jtag_enroll is not None:
        # 🔴 JTAG 的 halt/resume 会瞬时暂停固件；长测门闩开启时一律拒绝。
        if soak_gate_active():
            print("ERROR: 长测门闩存在，JTAG halt/resume 会打断日志采集，已拒绝",
                  file=sys.stderr)
            return 4
        mac, detail = jtag_read_mac(args.openocd, args.openocd_scripts,
                                    args.jtag_cfg, args.jtag_timeout)
        if args.json:
            print(json.dumps({"jtag_mac": mac, "detail": detail},
                             ensure_ascii=False, indent=2))
            return 0 if mac else 6
        if not mac:
            print("ERROR: JTAG 实测 MAC 失败：%s" % detail["reason"], file=sys.stderr)
            print("  OpenOCD : %s" % detail["cmd"][0], file=sys.stderr)
            print("  cfg     : %s" % ", ".join(detail["cfgs"]), file=sys.stderr)
            for line in detail["tail"]:
                print("  " + line, file=sys.stderr)
            return 6
        if args.jtag_enroll is None:
            print(mac)                      # stdout 单值，供脚本 / --enroll 串联
            print("JTAG eFuse 原始值 %s -> MAC %s" % (detail["words"], mac),
                  file=sys.stderr)
            return 0

        # 🔴 交叉校验：PnP 里若这块板已属于别的线，绝不改登记（防错线烧录）。
        try:
            boards = pnp_probe()
            boards, _ = resolve_line(boards, registry)
            b = boards.get(mac)
            if b and b["line"] and b["line"] != args.jtag_enroll:
                print("ERROR: 该 MAC 在 PnP 登记中属于 %s，拒绝登记为 %s"
                      % (b["line"], args.jtag_enroll), file=sys.stderr)
                return 4
            pnp_note = ("PnP 交叉校验：%s（一致）" % b["line"]) if b and b["line"] else \
                       "PnP 交叉校验：该板当前无 PnP 节点（外部 JTAG 接入的新板，按你指定的线属登记）"
        except RuntimeError as exc:
            pnp_note = "PnP 交叉校验不可用：%s（不阻断，按你指定的线属登记）" % exc
        meta = {"_jtag_verified": {
            "mac": mac,
            "date": datetime.date.today().isoformat(),
            "channel": "OpenOCD JTAG -> EFUSE_RD_MAC_SPI_SYS_0/1",
            "cfgs": detail["cfgs"],
            "words": detail["words"],
        }}
        ok, why = write_enrollment(reg_path, args.jtag_enroll, mac, meta)
        print(why if ok else "ERROR: %s" % why,
              file=sys.stdout if ok else sys.stderr)
        print(pnp_note, file=sys.stderr)
        print("JTAG eFuse 原始值：%s" % detail["words"], file=sys.stderr)
        return 0 if ok else 4

    if args.enroll is not None:
        mac = norm_mac(args.mac)
        if not mac:
            print("ERROR: --enroll 需要合法的 --mac", file=sys.stderr)
            return 4
        ok, why = write_enrollment(reg_path, args.enroll, mac)
        print(why if ok else "ERROR: %s" % why,
              file=sys.stdout if ok else sys.stderr)
        return 0 if ok else 4

    try:
        boards = pnp_probe()
    except RuntimeError as exc:
        print("ERROR: %s" % exc, file=sys.stderr)
        return 4
    if not boards:
        print("未发现任何 VID_303A&PID_1001 板节点（全量 PnP，含历史节点）", file=sys.stderr)
        return 2
    boards, _ = resolve_line(boards, registry)

    serial_ports = {}
    serial_note = ""
    if args.probe_serial:
        # 🔴 长测门闩开启时禁止 esptool 探针：chip_id 会硬复位，直接打断日志采集。
        if soak_gate_active():
            print("ERROR: 长测门闩存在（~/.workbuddy/soak-active），"
                  "--probe-serial 会硬复位打断长测，已拒绝", file=sys.stderr)
            return 4
        candidate_ports = [p for b in boards.values() for p in b["ports"]]
        serial_ports, serial_note = esptool_probe(args.python, allowed_ports=candidate_ports)

    payload = {
        "判据": "eFuse MAC（USB 描述符 Serial 即 MAC；不认 COM 号）",
        "登记表": str(reg_path),
        "登记": registry,
        "boards": list(boards.values()),
        "serial_probe": serial_ports,
        "serial_probe_note": serial_note,
    }

    if args.json:
        print(json.dumps(payload, ensure_ascii=False, indent=2))
        return 0

    # 🔴 查询模式（--line / --mac）stdout 必须是**单值**，供采集脚本直接取用：
    #    `PORT = subprocess.check_output([...]).decode().strip()`
    # 人读表格一律走 stderr，绝不污染 stdout，否则脚本会拿到一整张表当端口。
    query_mode = args.line is not None or args.mac is not None
    out = sys.stderr if query_mode else sys.stdout

    if args.probe_serial:
        suffix = "；esptool 复核：已执行" if serial_ports else "；esptool 复核：已跳过"
    else:
        suffix = ""
    print("判据：eFuse MAC（USB 描述符 Serial 即 MAC）｜登记表：%s" % reg_path, file=out)
    print("通道：全量 PnP（含 Status=Unknown 历史节点），未打开串口%s" % suffix, file=out)
    print("-" * 78, file=out)
    for mac in sorted(boards):
        b = boards[mac]
        line = b["line"] or "未登记"
        state = "在线" if b["online"] else "离线/历史节点"
        ports = ",".join(b["ports"]) if b["ports"] else "无"
        print("MAC %s  线属=%-8s  状态=%-12s  串口=%-6s  JTAG节点=%s"
              % (mac, line, state, ports, "有" if b["jtag_node"] else "无"), file=out)
        if b["ambiguous"]:
            print("    🔴 登记表错误：同一 MAC 登记给多条线", file=out)
        if mac in serial_ports:
            print("    esptool 在线复核一致：%s" % serial_ports[mac], file=out)
    if args.probe_serial and serial_note:
        print("    串口复核：%s" % serial_note, file=out)
    print("-" * 78, file=out)

    if args.mac is not None:
        mac = norm_mac(args.mac)
        if not mac:
            print("ERROR: --mac 不是合法 MAC", file=sys.stderr)
            return 4
        b = boards.get(mac)
        if not b:
            print("MAC %s：PnP 中未发现该板节点（未登记 ⇒ 不猜）" % mac, file=sys.stderr)
            return 3
        if not b["line"]:
            print("MAC %s 已发现但未登记 ⇒ 不猜线属" % mac, file=sys.stderr)
            return 3
        print(b["line"])          # stdout 单值：版本线名
        return 0

    if args.line is not None:
        hits = [b for b in boards.values() if b["line"] == args.line]
        if not hits:
            print("ERROR: 版本线 %s 的板未在 PnP 中发现（登记表 %s）"
                  % (args.line, registry.get(args.line, "未登记")), file=sys.stderr)
            return 3
        b = hits[0]
        if not b["ports"]:
            print("板已按 MAC 识别为 %s（%s），但串口/JTAG 接口未在线枚举 ⇒ 无可用端口；"
                  "不猜端口、不烧录" % (args.line, b["mac"]), file=sys.stderr)
            return 5
        print(b["ports"][0])
        return 0

    if not args.probe:
        # 默认无参数时等价于 --probe
        pass
    return 0 if any(b["registered"] for b in boards.values()) else 3


if __name__ == "__main__":
    sys.exit(main())

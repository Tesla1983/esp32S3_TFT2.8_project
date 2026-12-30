#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""24 h 整机长稳串口采集驱动（只读、单启动周期、自动接冻结判据）。

存在理由
========
`tools/soak_check.py`（已于 f28cfe9 冻结）负责**判读**日志，但正式 24 h 验收还缺一个
可复现、可审计的**采集**入口：此前只在 `.workbuddy/tmp/soak_capture.py` 有 30 行临时脚本，
没有身份绑定、门闩检查、磁盘预检、启动边界确认、中断留痕和判据联动。本脚本补齐这些，
且**不修改** `soak_check.py` 的任何判据（直接 import 其冻结的解析函数，单一真源）。

红线（凌驾一切）
================
1. 🔴 **只读串口**：115200 8N1，`dtr=False` / `rts=False`，不复位、不写 GPIO、
   不烧录、不碰 NVS/分区/驱动/注册表/系统服务。USB-serial-JTAG 运行时 RTS/DTR 失效，
   任何握线动作都可能破坏通道；复位只允许 `--before default_reset --after hard_reset`
   的烧录流程，**本脚本绝不触发复位**。
2. 🔴 **门闩优先**：`~/.workbuddy/soak-active` 存在 ⇒ 串口全拦，直接拒绝启动（RC=2）。
   本脚本不会自行开启/关闭门闩；如需防止他人在长测期间占用串口，由操作者按项目约定另行开启。
3. 🔴 **三层正交判据**：① MAC（`port_resolve.py --probe --json` 只读解析登记表，不认 COM 号）
   → ② 通道（打开该 MAC 对应的串口）→ ③ ELF SHA256（启动行须与 `--expect-sha` 前缀吻合）。
   任一层不通就停下报告，不以「COM3 能打开」替代 MAC 校验，也不以半导体身份替代 SHA 核对。
4. 🔴 **不静默拼接**：必须捕获到设备冷启动的 `ELF file SHA256` 行才起算时长（默认 60 s
   等待窗口）。采集中出现第二条合法 ELF SHA / 第二条 `rst:0x…` 启动记录 ⇒ 视为设备重启，
   默认立即停止并标异常（ `--no-stop-on-restart` 可继续采集供诊断，但判据必然 FAIL）。
   串口瞬断（USB 重枚举）允许**有界、全量留痕的同 MAC 复核重开**，不重置计时/观察器/
   日志文件；重开后一旦见新 ELF SHA / 新 `rst:0x…` / DIAG 时间戳倒退仍立即停止，
   绝不把两次运行偷偷拼成一份「24 h」日志。
5. 🔴 **时长口径**：计时从首个合法 ELF SHA 行开始，再额外采集 `--tail-margin-sec`
   （默认 120 s），确保「引导完成」后的稳态设备时间戳跨度真正 >= `--duration-hours`
   （默认 24 h），而不是把引导耗时算进 24 h。最终以 `soak_check.py` 的稳态跨度为唯一判据。
6. 🔴 **工具冻结 ≠ 整机验收通过**：本脚本只是采集 + 调用冻结判据；自动判据 PASS 只代表
   该日志满足已固化的判据，24–72 h / AP 断电 / 路由晚启动 / 弱信号 / NTP 恢复 / GUI+IMU
   并行等整机证据仍按 `docs/stability-acceptance.md` §5 保持「待执行」。

用法
====
    # 推荐用 IDF venv 的 python（含 pyserial 3.5）
    C:/Espressif/tools/python/v6.1/venv/Scripts/python.exe tools/soak_24h.py \
        --expect-sha b1d8bcfd

    # 仅做只读预检（不打开串口、不写日志）
    python tools/soak_24h.py --expect-sha b1d8bcfd --preflight-only

    # 短测烟测（明确非正式验收，判据退出码 4）
    python tools/soak_24h.py --expect-sha b1d8bcfd \
        --duration-hours 0.05 --allow-short --out .workbuddy/log_soak_smoke.txt

    # 自检（纯离线，不碰串口、不写仓库文件）
    python tools/soak_24h.py --selftest

产物
====
  · `--out`：原始设备字节流（按 `\\n` 分行落盘，不做转码/改写），直接喂给 `soak_check.py`。
  · `<out>.meta.json`：原子写入的运行元数据（身份、MAC、门闩、异常、进度、判据结论）。
  · `<out>.verdict.txt`：`soak_check.py` 的完整Stdout/Stderr。

退出码
======
  0 = 采集完成且严格判据 PASS（仅正式模式可能出现）
  1 = 采集完成但判据判 FAIL（含稳态时长不足）
  2 = 预检/用法错误（参数非法、门闩开启、MAC/COM 不符、磁盘不足、目标已存在、残留停止文件）
  3 = 等待窗口内未见合法 `ELF file SHA256`（采集起点晚于引导，不进入长稳计时）
  4 = 短测判据通过（--allow-short，非正式 24 h 验收）
  5 = 采集中断（串口断开 / 停止文件 / Ctrl-C，不自动重连）
  6 = 检测到设备重启并按 --stop-on-restart 停止（单启动周期证据已破坏）
  7 = 冻结判据脚本调用失败（未调用成功，不得据此认定通过）
"""

from __future__ import annotations

import argparse
import datetime as _dt
import json
import math
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time

# 冻结判据脚本的解析函数：单一真源，避免采集侧与判读侧各写一套正则导致漂移。
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from soak_check import (  # noqa: E402
    LOG_TS_RE,
    MAX_DURATION_HOURS,
    SHA_MARKER,
    _normalize_sha_prefix,
    _parse_duration_hours,
    _sha_of_boot_line,
)

SCRIPT_VERSION = "1.0.0"
ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"
DEFAULT_OUT = ROOT / ".workbuddy" / "log_soak24h.txt"
DEFAULT_STOP_FILE = ROOT / ".workbuddy" / "soak24h.stop"
CHECKER = TOOLS / "soak_check.py"
PORT_RESOLVER = TOOLS / "port_resolve.py"
LATCH_PATH = pathlib.Path.home() / ".workbuddy" / "soak-active"
EXPECTED_LINE = "main"
EXPECTED_MAIN_MAC = "1c:db:d4:99:5b:f8"  # 登记表当前值，仅用于提示；真值以 port_resolve 为准

RST_REASON_RE = re.compile(r"rst:0x([0-9a-fA-F]+)\s*\(\s*([A-Za-z_0-9]+)\s*\)")
RST_BARE_RE = re.compile(r"rst:0[xX][0-9a-fA-F]+\b")
BOOT_DONE_MARK = "引导完成"
ANOMALY_PATTERNS = (
    "Guru Meditation",
    "task_wdt",
    "assert failed",
    "abort()",
    "panic'ed",  # 排除 boot 配置横幅 `panic=1`
)
MAX_ANOMALIES = 50
MAX_PROGRESS = 300
# Windows USB-serial-JTAG 长时读偶发 ClearCommError WinError 22（设备未重枚举、
# 未重启）。允许有界次数复核 MAC 后重建串口句柄，不重置计时/观察器/日志文件；
# 一旦出现新 ELF SHA / 新 rst / 设备时间戳倒退仍立即停（不静默拼接）。
DEFAULT_MAX_SERIAL_REOPENS = 500   # 24 h 内 USB 瞬断可多次恢复；每次均 MAC 复核 + 全量留痕


# ── 纯函数（可离线自测）────────────────────────────────────────────────────────
def _iso_now() -> str:
    return _dt.datetime.now().astimezone().isoformat(timespec="seconds")


def _latch_active(latch_path: pathlib.Path = LATCH_PATH) -> bool:
    return latch_path.exists()


def _parse_duration_hours_positive(raw: str) -> float:
    """采集时长：有限正数且 <= MAX_DURATION_HOURS；0 仅在 --allow-short 下放行。"""
    v = _parse_duration_hours(raw)
    if v == 0:
        raise argparse.ArgumentTypeError(
            "--duration-hours 0 仅允许配合 --allow-short 做短测烟测（非正式验收）")
    return v


def _parse_mac(text: str) -> str:
    s = text.strip().lower().replace("-", ":")
    if not re.fullmatch(r"(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", s):
        raise argparse.ArgumentTypeError(f"--expect-mac 非法（应为 aa:bb:cc:dd:ee:ff）：{text!r}")
    return s


def _port_from_probe(probe: dict, port: str | None, expect_mac: str | None) -> dict:
    """从 port_resolve.py --probe --json 的只读结果中解析唯一归属串口。

    严格按 MAC 判定线属：给定的 COM 号必须属于登记在 EXPECTED_LINE 的板子；
    MAC 不匹配 / 多板歧义 / 无在线串口一律拒绝。
    """
    registry = probe.get("登记", {})
    if EXPECTED_LINE not in registry:
        raise RuntimeError(f"登记表缺少 {EXPECTED_LINE} 线属，拒绝凭 COM 号采集")
    mac = expect_mac or registry[EXPECTED_LINE]
    if expect_mac and expect_mac != registry[EXPECTED_LINE]:
        raise RuntimeError(
            f"--expect-mac {expect_mac} 与登记表 {EXPECTED_LINE}={registry[EXPECTED_LINE]} 不符")
    boards = probe.get("boards", [])
    hits = [b for b in boards if str(b.get("mac", "")).lower() == mac.lower()]
    if len(hits) != 1:
        raise RuntimeError(f"按 MAC {mac} 未唯一命中开发板（命中 {len(hits)} 块），拒绝采集")
    b = hits[0]
    if b.get("line") != EXPECTED_LINE or not b.get("registered") or b.get("ambiguous"):
        raise RuntimeError(f"MAC {mac} 线属/登记/歧义状态异常：{b}")
    if not b.get("online"):
        raise RuntimeError(f"MAC {mac}（{EXPECTED_LINE} 线）当前不在线")
    ports = [p for p in b.get("ports", []) if p]
    if len(ports) != 1:
        raise RuntimeError(f"MAC {mac} 对应串口不唯一：{ports}")
    actual_port = ports[0]
    if port and port.upper() != actual_port.upper():
        raise RuntimeError(
            f"指定端口 {port} 与 MAC {mac} 实际串口 {actual_port} 不符（不认 COM 号）")
    return {"mac": mac, "port": actual_port, "line": EXPECTED_LINE,
            "jtag_online": bool(b.get("jtag_online"))}


def _disk_free_mb(path: pathlib.Path) -> float:
    target = path if path.exists() else path.parent
    while not target.exists() and target != target.parent:
        target = target.parent
    return shutil.disk_usage(target).free / (1024 * 1024)


class SoakObserver:
    """逐行观察器：只做计数与事件识别，不修改日志字节。

    所有时间/身份/计数口径与 `soak_check.py` 对齐；被 observe() 消费的每一行
    都会原样写入磁盘，故观察器绝不影响判据输入。
    """

    def __init__(self, expect_sha: str, require_rst_record: bool = False):
        self.expect_sha = expect_sha
        self.require_rst_record = require_rst_record
        self.boot_records: list[str] = []
        self.sha_malformed: list[str] = []
        self.sha_formats: list[str] = []
        self.rst_records: list[str] = []
        self.rst_malformed: list[str] = []
        self.observed_sha: str | None = None
        self.sha_bound: bool = False
        self.sha_error: str | None = None
        self.boot_done_ms: int | None = None
        self.device_ms_first: int | None = None
        self.device_ms_last: int | None = None
        self.diag_ts_last: int | None = None
        self.e_count = 0
        self.w_count = 0
        self.diag_count = 0
        self.hb_count = 0
        self.anomalies: list[str] = []
        self.restart_detected = False
        self.restart_reason: str | None = None
        self._boot_identity_seen = False

    @property
    def ready(self) -> bool:
        """是否已完成冷启动身份绑定，可以起算 24 h 计时。"""
        if not self.sha_bound:
            return False
        if self.require_rst_record and not self.rst_records:
            return False
        return True

    def observe(self, text: str, now_ms: int | None = None) -> list[str]:
        """消费一行解码后的文本，返回本行新触发的关键事件标签。"""
        events: list[str] = []
        m = LOG_TS_RE.match(text)
        if m:
            t = int(m.group(2))
            # 🔴 只以 DIAG 时间戳作单调性基线（与冻结判据 soak_check.py 一致）：
            # 实测真实日志引导期多核并发打印会在非 DIAG 行出现 10~200 ms 倒退
            # （log_stability_run2.txt 14 处），用全部行判倒退会误停 24 h 采集。
            is_diag = "DIAG: 栈余量" in text
            if (is_diag and self.diag_ts_last is not None
                    and t <= self.diag_ts_last):
                self.restart_detected = True
                self.restart_reason = (
                    f"DIAG 时间戳倒退 {self.diag_ts_last} → {t} ms ⇒ 复位/拼接，单启动周期破坏")
                events.append("time_regression")
            if is_diag:
                self.diag_ts_last = t
            if self.device_ms_first is None:
                self.device_ms_first = t
            self.device_ms_last = t
            lvl = m.group(1)
            if lvl == "E":
                self.e_count += 1
            elif lvl == "W":
                self.w_count += 1

        sha = _sha_of_boot_line(text)
        if sha is not None:
            hx, fmt = sha
            if fmt == "非法格式":
                self.sha_malformed.append(text.strip()[:200])
                events.append("sha_malformed")
            else:
                self.boot_records.append(hx)
                self.sha_formats.append(fmt)
                if not self._boot_identity_seen:
                    self._boot_identity_seen = True
                    self.observed_sha = hx
                    if hx.lower().startswith(self.expect_sha) and len(self.expect_sha) <= len(hx):
                        self.sha_bound = True
                        events.append("sha_bound")
                    else:
                        self.sha_error = (
                            f"日志 ELF SHA {hx} 与期望前缀 {self.expect_sha} 不符")
                        events.append("sha_mismatch")
                else:
                    self.restart_detected = True
                    self.restart_reason = (
                        f"出现第 {len(self.boot_records)} 条合法 ELF file SHA256 启动记录"
                        f"（{hx}）⇒ 设备重启，单启动周期证据破坏")
                    events.append("restart")

        if RST_REASON_RE.search(text):
            self.rst_records.append(text.strip()[:200])
            if len(self.rst_records) > 1:
                self.restart_detected = True
                self.restart_reason = (
                    f"出现第 {len(self.rst_records)} 条 `rst:0x…` 启动记录 ⇒ 设备重启")
                events.append("restart")
        elif RST_BARE_RE.search(text):
            self.rst_malformed.append(text.strip()[:200])
            events.append("rst_malformed")

        if BOOT_DONE_MARK in text and m:
            self.boot_done_ms = int(m.group(2))
            events.append("boot_done")
        if "DIAG: 栈余量" in text:
            self.diag_count += 1
        if "HEARTBEAT" in text:
            self.hb_count += 1
        for pat in ANOMALY_PATTERNS:
            if pat in text and len(self.anomalies) < MAX_ANOMALIES:
                self.anomalies.append(text.strip()[:200])
                events.append("anomaly")
                break
        return events


def _summary_line(obs: SoakObserver, wall_s: float, lines: int, bytes_w: int) -> str:
    return (
        f"[进度] wall={wall_s / 3600:.2f}h lines={lines} bytes={bytes_w} "
        f"dev_ms={obs.device_ms_last or 0} E={obs.e_count} W={obs.w_count} "
        f"DIAG={obs.diag_count} HB={obs.hb_count} "
        f"sha={obs.observed_sha or '-'} 异常={len(obs.anomalies)}"
    )


def _write_meta_atomic(meta_path: pathlib.Path, data: dict) -> None:
    """原子写 sidecar，避免 24 h 中途被 kill 时留下半截 JSON。"""
    meta_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=str(meta_path.parent), prefix=".soak_meta_", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(data, f, ensure_ascii=False, indent=2)
            f.write("\n")
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, meta_path)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def _run_port_probe(python_exe: str) -> dict:
    cp = subprocess.run([python_exe, str(PORT_RESOLVER), "--probe", "--json"],
                        capture_output=True, text=True, encoding="utf-8", errors="replace",
                        timeout=60, check=False)
    if cp.returncode != 0:
        raise RuntimeError(f"port_resolve --probe --json 失败（RC={cp.returncode}）："
                           f"{cp.stderr.strip()[:400]}")
    return json.loads(cp.stdout)


def _open_serial_fast(port: str):
    """立即打开已知串口（只读，dtr/rts=False），不跑外部探测。

    🔴 用于 RESET 瞬断后的快速重开：port_resolve --probe --json 需 ~2 s，
    会错过 t≈914 ms 的 `ELF file SHA256` 启动行。先抢回句柄，MAC 复核在
    重开之后补做（发现不符即停），既保住启动证据又不放宽身份红线。
    """
    import serial
    s = serial.Serial()
    s.port = port
    s.baudrate = 115200
    s.bytesize = serial.EIGHTBITS
    s.parity = serial.PARITY_NONE
    s.stopbits = serial.STOPBITS_ONE
    s.timeout = 0.2
    s.dtr = False
    s.rts = False
    s.open()
    return s


def _reopen_with_retry(port: str, wait_sec: float = 10.0):
    """USB 瞬断后设备可能需 1~2 s 重新枚举，短时有界重试打开（不跑外部探测）。"""
    import serial
    deadline = time.monotonic() + wait_sec
    last_err = None
    while True:
        try:
            return _open_serial_fast(port)
        except Exception as e:
            last_err = e
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{wait_sec:g}s 内未能重开 {port}：{last_err}") from e
            time.sleep(0.15)


def _open_verified_serial(info: dict):
    """按 MAC 唯一归属打开串口（只读，dtr/rts=False）；返回新的 serial.Serial 实例。"""
    probe = _run_port_probe(sys.executable)
    fresh = _port_from_probe(probe, info["port"], info["mac"])
    return _open_serial_fast(fresh["port"]), fresh


# ── 预检（不打开串口）──────────────────────────────────────────────────────────
def preflight(args, probe: dict | None = None) -> dict:
    if _latch_active():
        raise RuntimeError("长测门闩已开启（~/.workbuddy/soak-active 存在）：串口全拦，"
                           "请先按项目约定关闭门闩再启动采集")
    if args.stop_file.exists():
        raise RuntimeError(f"检测到残留停止文件 {args.stop_file}：请先清理，避免本次采集被立即终止")
    if args.out.exists() and not args.overwrite:
        raise RuntimeError(f"目标日志已存在 {args.out}（禁止覆盖/追加拼接，"
                           "请换新路径或显式 --overwrite）")
    free = _disk_free_mb(args.out)
    if free < args.min_free_mb:
        raise RuntimeError(f"磁盘剩余空间不足：{free:.0f} MB < 要求 {args.min_free_mb} MB")
    info = _port_from_probe(probe if probe is not None else _run_port_probe(sys.executable),
                            args.port, args.expect_mac)
    try:
        import serial  # noqa: F401
        serial_ver = serial.__version__
    except ImportError as e:
        raise RuntimeError("当前 python 缺少 pyserial：请用 IDF venv "
                           "C:/Espressif/tools/python/v6.1/venv/Scripts/python.exe 运行") from e
    info.update({"free_mb": round(free, 1), "pyserial": serial_ver,
                 "latch_active": False, "expected_sha": args.expect_sha})
    return info


# ── 采集主流程 ─────────────────────────────────────────────────────────────────
def capture(args, info: dict) -> tuple[dict, int]:
    import serial

    obs = SoakObserver(args.expect_sha, args.require_rst_record)
    meta = {
        "schema_version": 1,
        "script_version": SCRIPT_VERSION,
        "started_at": _iso_now(),
        "command_line": " ".join(sys.argv),
        "python": sys.version.split()[0],
        "pyserial": info["pyserial"],
        "formal": (not args.allow_short) and (not args.attach_running),
        "attach_running": args.attach_running,
        "boot_evidence": ("运行中挂接（未重启设备，无 ELF SHA / 引导完成启动边界；"
                          "冻结判据严格模式将判 FAIL，属真实约束而非工具缺陷）"
                          if args.attach_running else "冷启动 ELF SHA 绑定"),
        "duration_hours": args.duration_hours,
        "tail_margin_sec": args.tail_margin_sec,
        "expect_sha": args.expect_sha,
        "port": info["port"],
        "mac": info["mac"],
        "line": info["line"],
        "latch_active": False,
        "disk_free_mb_start": info["free_mb"],
        "out": str(args.out),
        "lines": 0,
        "bytes": 0,
        "progress": [],
        "anomalies": [],
        "serial_reopens": [],
        "max_serial_reopens": args.max_serial_reopens,
        "stop_reason": None,
        "soak_check_rc": None,
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)

    try:
        ser, info = _open_verified_serial(info)
        # 串口确实打开成功后再删旧日志（仅显式 --overwrite），避免打开失败先丢证据
        if args.overwrite and args.out.exists():
            args.out.unlink()
    except Exception as e:
        meta["stop_reason"] = f"open_serial_failed: {e}"
        _write_meta_atomic(args.meta, meta)
        print(f"[错误] 打开串口 {info['port']} 失败：{e}", file=sys.stderr)
        return meta, 2

    t_open = time.monotonic()
    t_start: float | None = None
    last_report = t_open
    last_fsync = t_open
    buf = b""
    rc = 5
    stop_reason = "unknown"
    try:
        with open(args.out, "xb") as f:
            print(f"[采集] 串口={info['port']} MAC={info['mac']} 线={info['line']} "
                  f"SHA前缀={args.expect_sha} -> {args.out}", flush=True)
            while True:
                now = time.monotonic()
                # 时基检查放在循环顶部：即便设备持续吐字节无 0.2s 空窗，
                # 启动身份等待超时与目标时长到达也绝不会被「饿死」。
                if args.stop_file.exists():
                    stop_reason = f"stop_file: {args.stop_file}"
                    rc = 5
                    break
                if (not args.attach_running and t_start is None
                        and (now - t_open) >= args.boot_timeout_sec):
                    stop_reason = (f"冷启动身份等待超时 {args.boot_timeout_sec}s："
                                   "未见到合法 ELF file SHA256 启动行"
                                   "（采集起点晚于引导或串口无输出，不进入长稳计时）")
                    rc = 3
                    break
                if t_start is not None:
                    target_s = args.duration_hours * 3600.0 + args.tail_margin_sec
                    if (now - t_start) >= target_s:
                        stop_reason = "duration_reached"
                        rc = 0
                        break
                # 周期性进度与元数据检查点也放顶部：持续输出时同样留痕
                if (now - last_report) >= args.report_interval_min * 60:
                    f.flush()
                    line = _summary_line(obs, now - (t_start or t_open),
                                         meta["lines"], meta["bytes"])
                    print(line, flush=True)
                    if len(meta["progress"]) < MAX_PROGRESS:
                        meta["progress"].append(
                            {"elapsed_s": round(now - (t_start or t_open), 1), "text": line})
                    meta["anomalies"] = list(obs.anomalies)
                    _write_meta_atomic(args.meta, meta)
                    last_report = now
                try:
                    chunk = ser.read(4096)
                except KeyboardInterrupt:
                    stop_reason = "keyboard_interrupt"
                    rc = 5
                    break
                except Exception as e:
                    # 瞬时 USB 句柄故障：先复核 MAC 唯一归属再重开，同样例不得拼接。
                    if len(meta["serial_reopens"]) < args.max_serial_reopens:
                        try:
                            ser.close()
                        except Exception:
                            pass
                        try:
                            # 先抢回句柄（含 <=10s 重枚举等待），保住冷启动 ELF SHA 行
                            ser = _reopen_with_retry(info["port"], args.reopen_wait_sec)
                        except Exception as e2:
                            stop_reason = f"serial_reopen_failed: {e2}（原错误：{e}）"
                            rc = 5
                            break
                        rec = {"at": _iso_now(), "original_error": str(e),
                               "reopened_port": info["port"], "mac": info["mac"],
                               "mac_recheck": None}
                        meta["serial_reopens"].append(rec)
                        # 句柄已恢复，再补做 MAC 复核；不符则在下一轮循环顶部立即停
                        try:
                            fresh = _port_from_probe(_run_port_probe(sys.executable),
                                                     info["port"], info["mac"])
                            rec["mac_recheck"] = f"OK {fresh['mac']}@{fresh['port']}"
                        except Exception as e3:
                            rec["mac_recheck"] = f"FAIL {e3}"
                            stop_reason = f"重开后 MAC 复核失败：{e3}（原错误：{e}）"
                            rc = 5
                        print(f"[恢复] 串口瞬时读错误，已快速重开句柄 "
                              f"({len(meta['serial_reopens'])}/{args.max_serial_reopens})"
                              f"，MAC复核={rec['mac_recheck']}：{e}", flush=True)
                        if rc == 5:
                            break
                        continue
                    stop_reason = (f"serial_read_error: {e}"
                                   f"（已达重开上限 {args.max_serial_reopens}）")
                    rc = 5
                    break
                if chunk:
                    buf += chunk
                    while b"\n" in buf:
                        raw, buf = buf.split(b"\n", 1)
                        f.write(raw + b"\n")
                        meta["lines"] += 1
                        meta["bytes"] += len(raw) + 1
                        text = raw.decode("utf-8", errors="replace")
                        events = obs.observe(text, now_ms=int(now * 1000))
                        if obs.sha_error:
                            stop_reason = obs.sha_error
                            rc = 3
                            break
                        if obs.restart_detected and args.stop_on_restart:
                            stop_reason = obs.restart_reason
                            rc = 6
                            break
                        if events and ("sha_bound" in events or "restart" in events
                                       or "anomaly" in events or "sha_malformed" in events
                                       or "time_regression" in events):
                            print(f"[事件] t={now - t_open:.0f}s {events} "
                                  f"{text.strip()[:160]}", flush=True)
                    f.flush()
                    attach_ready = args.attach_running and obs.diag_ts_last is not None
                    if (obs.ready or attach_ready) and t_start is None:
                        t_start = now
                        if attach_ready and not obs.sha_bound:
                            print(f"[起算] 运行中挂接（不重启设备）：首条 DIAG t={obs.diag_ts_last} ms，"
                                  f"目标时长 {args.duration_hours} h + 尾余量 {args.tail_margin_sec} s；"
                                  "⚠️ 无冷启动边界证据，严格判据将如实判 FAIL", flush=True)
                        else:
                            print(f"[起算] 冷启动身份已绑定 {obs.observed_sha}，"
                                  f"目标稳态时长 {args.duration_hours} h + 尾余量 {args.tail_margin_sec} s",
                                  flush=True)
                    if rc in (3, 6):
                        break
                    if (now - last_fsync) >= 60:
                        os.fsync(f.fileno())
                        last_fsync = now
            if buf:
                f.write(buf)  # 不补换行，保留原始字节
                meta["bytes"] += len(buf)
                meta["lines"] += 1
            f.flush()
            os.fsync(f.fileno())
    except OSError as e:
        stop_reason = f"log_file_error: {e}"
        rc = 5
    finally:
        try:
            ser.close()
        except Exception:
            pass

    meta.update({
        "ended_at": _iso_now(),
        "wall_elapsed_s": round(time.monotonic() - t_open, 1),
        "steady_target_wall_s": (round(args.duration_hours * 3600.0, 1)
                                 if t_start is not None else None),
        "device_ms_first": obs.device_ms_first,
        "device_ms_last": obs.device_ms_last,
        "boot_done_ms": obs.boot_done_ms,
        "observed_sha": obs.observed_sha,
        "sha_formats": obs.sha_formats,
        "sha_malformed": obs.sha_malformed,
        "sha_bound": obs.sha_bound,
        "sha_error": obs.sha_error,
        "boot_records": len(obs.boot_records),
        "rst_records": len(obs.rst_records),
        "rst_malformed": obs.rst_malformed,
        "e_count": obs.e_count,
        "w_count": obs.w_count,
        "diag_count": obs.diag_count,
        "hb_count": obs.hb_count,
        "anomalies": list(obs.anomalies),
        "restart_detected": obs.restart_detected,
        "restart_reason": obs.restart_reason,
        "stop_reason": stop_reason,
        "disk_free_mb_end": round(_disk_free_mb(args.out), 1),
    })
    _write_meta_atomic(args.meta, meta)
    print(f"[结束] 原因={stop_reason} wall={meta['wall_elapsed_s']}s "
          f"lines={meta['lines']} E={obs.e_count} W={obs.w_count} "
          f"重启={obs.restart_detected} 异常={len(obs.anomalies)}", flush=True)
    return meta, rc


def run_checker(args, meta: dict) -> int:
    if args.no_auto_check:
        meta["soak_check_rc"] = None
        meta["soak_check_note"] = "--no-auto-check：未调用冻结判据，不得认定通过"
        _write_meta_atomic(args.meta, meta)
        return 7
    min_hours = "0" if args.allow_short else f"{args.duration_hours:g}"
    cmd = [sys.executable, str(CHECKER), "--log", str(args.out),
           "--expect-sha", args.expect_sha, "--min-duration-hours", min_hours]
    cp = subprocess.run(cmd, capture_output=True, text=True,
                        encoding="utf-8", errors="replace", check=False)
    verdict = cp.stdout + ("\n--- stderr ---\n" + cp.stderr if cp.stderr else "")
    args.verdict.write_text(verdict, encoding="utf-8")
    meta.update({
        "soak_check_cmd": cmd,
        "soak_check_rc": cp.returncode,
        "verdict_file": str(args.verdict),
    })
    _write_meta_atomic(args.meta, meta)
    print(f"\n{verdict}", flush=True)
    print(f"[判据] soak_check.py RC={cp.returncode}（完整输出见 {args.verdict}）", flush=True)
    return 0 if cp.returncode == 0 else (4 if cp.returncode == 4 else
                                         (7 if cp.returncode == 2 else 1))


# ── 离线自检 ───────────────────────────────────────────────────────────────────
def selftest() -> int:
    print("soak_24h 自检（纯离线，不碰串口、不写仓库文件）")
    ok = True

    def check(label: str, cond: bool) -> None:
        nonlocal ok
        ok &= bool(cond)
        print(f"   {'✅' if cond else '❌'} {label}")

    check("门闩路径解析正确", LATCH_PATH.name == "soak-active")
    check("时长 24 h 合法", _parse_duration_hours_positive("24") == 24.0)
    for bad in ("0", "-1", "nan", "inf", "1e308"):
        try:
            _parse_duration_hours_positive(bad)
            res = False
        except argparse.ArgumentTypeError:
            res = True
        check(f"时长 {bad} 被拒绝", res)
    check("SHA 前缀 0x 被拒绝", _raises(lambda: _normalize_sha_prefix("0x")))
    check("SHA 前缀 0xb1d8bcfd 归一化", _normalize_sha_prefix("0xb1d8bcfd") == "b1d8bcfd")

    probe = {"登记": {"main": EXPECTED_MAIN_MAC},
             "boards": [{"mac": EXPECTED_MAIN_MAC, "line": "main", "registered": True,
                         "ambiguous": False, "online": True, "ports": ["COM3"],
                         "jtag_online": True}]}
    info = _port_from_probe(probe, "COM3", None)
    check("MAC→COM 解析正确", info["mac"] == EXPECTED_MAIN_MAC and info["port"] == "COM3")
    check("COM 号与 MAC 不符时拒绝", _raises(lambda: _port_from_probe(probe, "COM9", None)))
    check("MAC 与登记表不符时拒绝",
          _raises(lambda: _port_from_probe(probe, None, "aa:bb:cc:dd:ee:ff")))
    probe_ambig = json.loads(json.dumps(probe))
    probe_ambig["boards"].append(dict(probe_ambig["boards"][0], ports=["COM7"]))
    check("同 MAC 多板歧义时拒绝", _raises(lambda: _port_from_probe(probe_ambig, None, None)))

    obs = SoakObserver("b1d8bcfd")
    obs.observe("I (914) app_init: ELF file SHA256:  b1d8bcfda...")
    check("首个合法 ELF SHA 完成身份绑定", obs.sha_bound and obs.ready and obs.observed_sha == "b1d8bcfda")
    obs.observe("I (2000) MAIN: 引导完成: 2310 ms（IMU 100% / WiFi+授时 100%）")
    obs.observe("I (3000) DIAG: 栈余量[wifi:2000B]")
    obs.observe("I (3000) HEARTBEAT: 心跳计数: hb_sensor_attitude=20")
    obs.observe("W (3000) wifi: authmode warning")
    obs.observe("E (3000) mqtt_client: No PING_RESP")
    check("设备时间戳/E/W/DIAG/HB/引导完成计数正确",
          obs.boot_done_ms == 2000 and obs.device_ms_first == 914
          and obs.device_ms_last == 3000 and obs.e_count == 1 and obs.w_count == 1
          and obs.diag_count == 1 and obs.hb_count == 1)
    check("未误判重启", not obs.restart_detected)
    obs.observe("I (950) app_init: ELF file SHA256:  b1d8bcfda...garbage")
    check("尾部垃圾 SHA 行记入 sha_malformed", len(obs.sha_malformed) == 1)
    obs.observe("I (960) app_init: ELF file SHA256:  b1d8bcfda...")
    check("第二条合法 SHA 触发重启判据",
          obs.restart_detected and len(obs.boot_records) == 2)
    obs2 = SoakObserver("b1d8bcfd")
    obs2.observe("I (400) boot: rst:0x1 (POWERON_RESET) 正常上电")
    obs2.observe("I (400) boot: rst:0x7 (TG0WDT_SYS_RESET) 异常复位")
    check("第二条 rst:0x 触发重启判据", obs2.restart_detected and len(obs2.rst_records) == 2)
    obs3 = SoakObserver("b1d8bcfd")
    obs3.observe("I (914) app_init: ELF file SHA256:  deadbeef0...")
    check("SHA 前缀不符时不绑定身份", not obs3.ready and obs3.sha_error is not None)
    obs4 = SoakObserver("b1d8bcfd", require_rst_record=True)
    obs4.observe("I (914) app_init: ELF file SHA256:  b1d8bcfda...")
    check("--require-rst-record 下缺 rst 不就绪", not obs4.ready)
    obs5 = SoakObserver("b1d8bcfd")
    obs5.observe("I (1000) DIAG: 栈余量")
    obs5.observe("I (500) wifi_init: tcp rx win")  # 非 DIAG 小倒退：实测并发打印固有，不判重启
    obs5.observe("I (1050) DIAG: 栈余量")
    check("非 DIAG 行时间抖动不误判重启", not obs5.restart_detected)
    obs5.observe("I (800) DIAG: 栈余量")
    check("DIAG 时间戳倒退触发尽早停止", obs5.restart_detected and "倒退" in (obs5.restart_reason or ""))

    with tempfile.TemporaryDirectory() as td:
        mp = pathlib.Path(td) / "sub" / "meta.json"
        _write_meta_atomic(mp, {"ok": True, "sha": "b1d8bcfda"})
        check("元数据原子写与 JSON 回读一致", json.loads(mp.read_text(encoding="utf-8"))["sha"] == "b1d8bcfda")
        check("进度摘要行格式正确", "wall=" in _summary_line(obs, 3600, 10, 2000))
    print("✅ 自检通过" if ok else "❌ 自检失败")
    return 0 if ok else 1


def _raises(fn) -> bool:
    try:
        fn()
        return False
    except Exception:
        return True


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="24 h 长稳只读串口采集 + 自动调用冻结判据")
    ap.add_argument("--expect-sha", required=False,
                    help="固件 ELF SHA256 前缀（8–64 位 Hex，必填；与设备启动行前缀一致）")
    ap.add_argument("--port", help="指定 COM 号；仍须与登记 MAC 唯一对应（不认裸 COM 号）")
    ap.add_argument("--expect-mac", type=_parse_mac,
                    help="复核 eFuse MAC（须与登记表 main 线一致）")
    ap.add_argument("--out", type=pathlib.Path, default=DEFAULT_OUT, help="原始日志路径")
    ap.add_argument("--meta", type=pathlib.Path, default=None, help="元数据路径（默认 <out>.meta.json）")
    ap.add_argument("--verdict", type=pathlib.Path, default=None,
                    help="判据输出路径（默认 <out>.verdict.txt）")
    ap.add_argument("--stop-file", type=pathlib.Path, default=DEFAULT_STOP_FILE,
                    help="优雅停止标记文件（存在即停止，脚本不会创建它）")
    ap.add_argument("--duration-hours", type=_parse_duration_hours_positive, default=24.0,
                    help="稳态目标小时数（默认 24；采集另加 --tail-margin-sec 尾余量）")
    ap.add_argument("--tail-margin-sec", type=float, default=120.0,
                    help="达到目标时长后继续采集的尾余量秒数（默认 120，防稳态跨度差几秒）")
    ap.add_argument("--boot-timeout-sec", type=float, default=60.0,
                    help="等待设备冷启动 ELF file SHA256 行的超时秒数（默认 60）")
    ap.add_argument("--report-interval-min", type=float, default=10.0,
                    help="进度与元数据检查点间隔分钟（默认 10）")
    ap.add_argument("--min-free-mb", type=float, default=512.0,
                    help="磁盘剩余空间下限 MB（默认 512）")
    ap.add_argument("--max-serial-reopens", type=int, default=DEFAULT_MAX_SERIAL_REOPENS,
                    help="瞬时 USB 串口读错误时按 MAC 复核重开句柄的上限（默认 500，0=禁止）")
    ap.add_argument("--reopen-wait-sec", type=float, default=10.0,
                    help="USB 瞬断后等待设备重新枚举的秒数（默认 10）")
    ap.add_argument("--attach-running", action="store_true",
                    help="挂接当前已连续运行的设备直接采 24 h（不重启、不等待冷启动 ELF SHA；"
                         "缺启动边界证据，冻结判据严格模式将如实判 FAIL，不得视为正式验收通过）")
    ap.add_argument("--require-rst-record", action="store_true",
                    help="额外要求采集到 `rst:0x…` 启动横幅（本机 USB 控制台窗口通常采不到，默认关）")
    ap.add_argument("--stop-on-restart", dest="stop_on_restart", action="store_true", default=True,
                    help="检测到设备重启立即停止（默认开，避免污染单启动周期）")
    ap.add_argument("--no-stop-on-restart", dest="stop_on_restart", action="store_false",
                    help="检测到重启仍继续采集供诊断（判据必然 FAIL）")
    ap.add_argument("--allow-short", action="store_true",
                    help="允许 --duration-hours < 24 的短测烟测（非正式验收，判据 RC=4）")
    ap.add_argument("--no-auto-check", action="store_true", help="采集后不调用 soak_check.py")
    ap.add_argument("--overwrite", action="store_true", help="显式允许覆盖同名旧日志（默认拒绝）")
    ap.add_argument("--preflight-only", action="store_true", help="仅只读预检，不打开串口/不写日志")
    ap.add_argument("--selftest", action="store_true", help="纯离线自检，不碰硬件")
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()

    if not args.expect_sha:
        print("错误：--expect-sha 必填（固件身份前缀，8–64 位 Hex）", file=sys.stderr)
        return 2
    try:
        args.expect_sha = _normalize_sha_prefix(args.expect_sha)
    except ValueError as e:
        print(f"错误：{e}", file=sys.stderr)
        return 2
    if not (0 < args.duration_hours <= MAX_DURATION_HOURS):
        print(f"错误：--duration-hours 须在 (0, {MAX_DURATION_HOURS:g}]", file=sys.stderr)
        return 2
    if args.duration_hours < 24 and not args.allow_short:
        print("错误：正式验收最低 24 h；短测烟测须显式 --allow-short", file=sys.stderr)
        return 2
    if args.allow_short and args.duration_hours >= 24:
        print("错误：--allow-short 仅用于 <24 h 的短测烟测", file=sys.stderr)
        return 2
    if args.attach_running and args.require_rst_record:
        print("错误：--attach-running 不重启设备，不能同时要求 --require-rst-record",
              file=sys.stderr)
        return 2
    if (args.tail_margin_sec < 0 or args.boot_timeout_sec <= 0
            or args.report_interval_min <= 0 or args.max_serial_reopens < 0
            or args.reopen_wait_sec <= 0):
        print("错误：尾余量/重开次数须 >=0，启动等待/进度间隔/重开等待须 >0", file=sys.stderr)
        return 2
    args.out = args.out.resolve()
    args.meta = (args.meta or pathlib.Path(str(args.out) + ".meta.json")).resolve()
    args.verdict = (args.verdict or pathlib.Path(str(args.out) + ".verdict.txt")).resolve()
    args.stop_file = args.stop_file.resolve()
    if not CHECKER.exists():
        print(f"错误：冻结判据脚本不存在 {CHECKER}", file=sys.stderr)
        return 2

    try:
        info = preflight(args)
    except Exception as e:
        print(f"[预检拒绝] {e}", file=sys.stderr)
        return 2
    print(f"[预检通过] 线={info['line']} MAC={info['mac']} 串口={info['port']} "
          f"磁盘可用={info['free_mb']} MB pyserial={info['pyserial']}", flush=True)
    if args.preflight_only:
        return 0

    meta, rc = capture(args, info)
    if rc == 0:
        return run_checker(args, meta)
    # 采集已异常结束：仍调用冻结判据留证（若日志可用），但退出码以采集异常为主。
    if args.out.exists() and args.out.stat().st_size > 0 and not args.no_auto_check:
        run_checker(args, meta)
    return rc


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\n[中断] Ctrl-C", file=sys.stderr)
        sys.exit(5)

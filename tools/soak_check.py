#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""长跑（soak）日志只读判据检查器 —— 一条命令给出全部判据的「通过 / 不通过」。

存在理由
========
8 h 长跑的判据散在 `docs/robustness-assessment.md` §P0-1 / §七·六 里（E 级=0、
无崩溃、栈水位下限、堆不单调下降、diag 行不中断…）。手敲一堆 grep 容易漏项，
而且**每次核对的项不一样** ⇒ 某次"全绿"可能只是这次恰好没查那一项。
本工具把判据固化成代码：同样的输入 ⇒ 同样的结论，缺项由 `_Static` 式的必查清单保证。

🔴 只读
======
本工具**只读**日志文件（以 `rb` 打开后仅解码），不写任何文件、不碰串口、
不调用 idf.py。长跑期间可以随便跑，不会打断采集。

用法
====
    # 默认 = 严格验收模式（2026-12-30 起）：必须给 --expect-sha；diag/堆/栈/心跳
    # 数据必须存在且达到最低采样数；栈余量/内部堆最大块/PSRAM 最大块按验收报告判据。
    python tools/soak_check.py --log .workbuddy/log_xxx.txt --expect-sha b1d8bcfd
    python tools/soak_check.py --log .workbuddy/log_xxx.txt --expect-sha b1d8bcfd --json
    python tools/soak_check.py --log .workbuddy/log_xxx.txt --legacy   # 历史宽松模式
    python tools/soak_check.py --selftest                       # 自检：故障注入，证明它会报错

    # 注入短测（批量「积累 → 上报 → 排空」，方案见 docs/errlog-burst-drill.md）
    python tools/soak_check.py --log .workbuddy/log_drill.txt \
        --exclude-mark DRILL --expect-overwritten --expect-drain

🔴 两个场景的判据**故意不同**（同一个阈值在两处含义相反）
=========================================================
  · **长跑**：`errlog 被覆盖 == 0` 是**失败**判据 —— 正常运行时环不该满。
  · **注入短测**：`被覆盖 > 0` 正是**要看到的现象**（批量注入把环灌满，
    `errlog_ack()`「只前进」撞上被覆盖游标、`el_clamp_cursor()` 记账，
    这些分支只在环满时才被激活）。故必须显式加 `--expect-overwritten`
    把该判据降级为说明，否则工具会对一次**成功**的压力测试报 ❌ —
    那会训练出"忽略红字"的习惯，比不检查更糟。

`--exclude-mark DRILL` 把注入行从 E/W 计数与崩溃扫描里剔除（注入正文刻意
带该标记），并**单独统计注入行数**用于对账（应 ≈ DRILL_TICKS × DRILL_PER_TICK）。
`--expect-drain` 要求 `errlog 待上报` 的**末值为 0** —— 这才是"排空"的判据：
注入停止后，上报方（1 条/拍）必须把环里剩下的全部走完，留下 `待上报=0`。

🔴 为什么要有 `--selftest`
=========================
一个「总是报绿灯」的检查器比没有检查器**更危险**（假阴性 = 漏报真故障却给出安心感）。
`--selftest` 把一份「满是缺陷」的合成日志喂进 `analyse()`，逐项核对每个缺陷都被判为
不通过；同时反向核对 `TWDT: … panic=1` 这条**配置横幅**不被误当成真崩溃。
新增长跑判据时，请同步往 `SELFTEST_LOG` 里加一条对应缺陷。

退出码
======
    0 = 严格模式全部判据通过
    1 = 有判据不通过（明细见输出）
    2 = 用法 / 文件错误
    3 = --legacy 趋势参考完成（**不是**验收通过；自动化脚本不得当 PASS 处理）

判据来源与阈值
==============
| 判据                     | 阈值                                   | 依据 |
|--------------------------|----------------------------------------|------|
| 固件身份                 | **严格模式必须提供** `--expect-sha` 且日志 ELF SHA 前缀匹配（缺失＝失败） | stability-acceptance §2/§6 |
| 有效时长                 | 稳态采样跨度 >= `--min-duration-hours`（默认 24 h；0=关闭，自检/短测用） | stability-acceptance §5 P1 |
| E 级日志                 | 项目自身 TAG == 0；上游网络组件 E 的**最后一次错误之后**必须有恢复证据（时序核对，不得借用更早的成功） | robustness §P0-1 第 1 条 |
| W 级日志                 | 白名单（启动期固有 + LORA 探针 ARQ 预期）之外 == 0；不整 TAG 豁免 | stability-acceptance §5 |
| 崩溃迹象                 | Guru/abort/assert/Backtrace/panic(真崩溃)/WDT/Prohibited 全 0；`rst:0xN (REASON)` 名含 WDT/BROWNOUT/PANIC/INTRUSTED 判异常复位 | 同上第 2 条 |
| diag 行                | 严格模式：**引导完成后**采样 >= 2 且最大间隔 <= 3000 ms、末尾不得中断 > 3000 ms | stability-acceptance §6 |
| 任务栈余量（按任务）     | wifi>=1536 / sensor>=4096 / usb>=1536 / app_main>=1536 B；未列名任务 >=512 B；缺失＝失败（严格）；启动期峰值单独留痕不混入稳态判据 | stability-acceptance §6 |
| 内部堆最大空闲块         | >= 31K(31744 B) 且不下降；历史最低最大块不低于 31744 B | stability-acceptance §6 |
| 内部堆「历史最低」       | 严格模式不得继续下探（末值 < 首值即失败） | stability-acceptance §6 |
| PSRAM 最大空闲块         | >= 7200K 且相对引导完成后基线不下降（排除启动期分配瞬态） | stability-acceptance §6 |
| 堆/栈/心跳采样数         | 严格模式各 >= 2 且**四个必查心跳源全部有计数增长**（attitude 频率 >=5 Hz） | stability-acceptance §6 |
| errlog 覆盖计数          | == 0（无记录被覆盖冲掉）；注入短测下加 `--expect-overwritten` 反转 | errlog 环容量契约 |
| MQTT 在飞                | <= 1                                   | 三道阻塞阀设计上界 |
| errlog 排空（仅注入短测）| `待上报` 末值 == 0（需 `--expect-drain`）| 「积累 → 上报 → 排空」闭环 |

⚠️ 覆盖边界（如实说明，勿让"全绿"超出实际范围）
==============================================
- **esp-mqtt 自建的客户端任务**无公开句柄 API ⇒ 不在 diag 栈水位里，
  其栈只能靠组件自身日志。故栈判据的准确表述是「**diag 已登记的全部任务**」。
- **W 级按白名单判**（2026-12-30 起）：启动期固有 W（wifi authmode 提示、TWDT 订阅前
  喂狗、esp_pthread condattr）与 LORA 探针 ARQ 预期告警（重传/未确认/回退广播）在
  `W_WHITELIST_PATTERNS` 白名单内；**白名单外的 W 在严格模式判失败**（不整 TAG 豁免，
  LORA 的真故障——帧写出失败/UART 异常/自检 FAIL——不在白名单内）。
- **服务器侧订阅**不在本工具范围内（本工具只看设备侧串口日志）。
  错误主题 `retain=0` ⇒ 服务器无订阅者时内容只在串口侧留痕，见 robustness §七·三。
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import statistics
import sys
from dataclasses import dataclass, field

# ── 默认路径（相对仓库根）─────────────────────────────────────────────────────
DEFAULT_LOG = ".workbuddy/log_soak8h.txt"

# ── 阈值（改这里就是改判据；每项与 docs/stability-acceptance.md §6 对应）──────
GAP_FAIL_MS = 3000          # diag 行间隔超过它即判"主循环中断"
# 按任务栈余量下限（2026-12-30 验收报告 §6；原统一 512 B 已收紧）
STACK_FLOORS_B = {
    "wifi": 1536,
    "sensor": 4096,
    "usb": 1536,
    "app_main": 1536,
}
STACK_FLOOR_DEFAULT_B = 512  # 未列名任务（如历史 mqtt 任务）的兜底下限
STACK_FLOOR_B = STACK_FLOOR_DEFAULT_B  # 兼容旧引用；实际按任务取 STACK_FLOORS_B
# 内存绝对下限 / 趋势（§6）
INT_HEAP_BLOCK_FLOOR_K = 31          # 内部堆最大空闲块 >= 31K (31744 B)
INT_HEAP_HIST_BLOCK_FLOOR_B = 31744  # 历史最低最大块 >= 31744 B
PSRAM_LARGEST_FLOOR_K = 7200         # PSRAM 最大空闲块 >= 7200K（基线实测 7296K）
# 严格验收模式的最低观测样本数
MIN_DIAG_SAMPLES = 2
MIN_HEAP_SAMPLES = 2
MIN_STACK_SAMPLES = 2
MIN_HB_SAMPLES = 2
INFLIGHT_MAX = 1            # MQTT 在飞条数上界
# 严格验收模式的**最低有效时长**（stability-acceptance §5 P1 矩阵：24–72 h）。
# 有效时长 = 稳态（「引导完成」之后）首个有效采样到最后一个有效采样。
# 自检/短测用 analyse(min_duration_ms=0) 显式关闭，CLI 用 --min-duration-hours 覆盖。
MIN_DURATION_HOURS_DEFAULT = 24.0

# ── W 级白名单（2026-12-30 第十次审计 P2-4：文档「其余 W/E 判 0」必须落实）─────
# 只豁免**逐条核对过**的固有/探针运行告警；未列名的 W 在严格模式判失败。
# 🔴 不整 TAG 豁免：LORA 的「帧写出失败 / uart_read_bytes 返回异常 / 自检 FAIL /
#    UART 驱动安装失败」等真故障**不在**白名单，E 级更是照常判（见 E 分层）。
W_WHITELIST_PATTERNS = [
    re.compile(r"wifi:.*authmode threshold"),                 # 启动期：OPEN→WPA2 提示
    # ⚠️ 上面那条 authmode 告警在串口上可能与同毫秒的 BOOT 行交叉写入，
    #    撕裂成 `W (t) wifi:I (t) BOOT: BMP280气压计就绪…`（run2 实测）——属捕获伪影。
    re.compile(r"wifi:I \(\d+\) BOOT: BMP280气压计就绪"),
    re.compile(r"TWDT: \[.*\] 尚未订阅 TWDT，喂狗跳过一次"),      # 启动期：订阅前的一次喂狗
    re.compile(r"esp_pthread: pthread_condattr"),             # 启动期：IDF pthread 限制（3 条）
    # LORA 探针运行期 ARQ 语义：重传/未确认/回退广播是探针的**预期行为**
    re.compile(r"LORA: .*(重传 #|未确认（|定向连续 3 帧失败)"),
]

# ── 异常复位原因识别（2026-12-30 第十次审计 P3：不能只盯 rst:0xc/0x7）──────────
# 解析 `rst:0xN (REASON)` 的 reason 名：命中这些关键词 = 异常复位（判失败）；
# 其余（POWERON_RESET / SW_RESET / DEEPSLEEP_RESET / SW_CPU_RESET 等）= 正常/预期。
# ⚠️ 崩溃后的 esp_restart 会打 `rst:0xc (SW_CPU_RESET)` —— 属正常名；真正的崩溃
#    由 `panic'ed` / Guru / Backtrace 模式兜住，不靠复位原因重复计罪。
RST_REASON_RE = re.compile(r"rst:0x[0-9a-fA-F]+\s*\(\s*([A-Za-z_0-9]+)\s*\)")
RST_ABNORMAL_NAME_RE = re.compile(r"WDT|BROWNOUT|PANIC|INTRUSTED")

# ── 崩溃类关键词 ──────────────────────────────────────────────────────────────
# 注意：`panic` 单价词会误命中 TWDT 配置横幅
#   `I (1710) TWDT: 超时=5 s, idle监控 CPU0=1 CPU1=1, panic=1`
# ⇒ 必须用带上下文的模式，而不是裸词。这一条是本工具最容易写错的地方。
CRASH_PATTERNS = [
    ("Guru Meditation", r"Guru Meditation"),
    ("abort()",         r"abort\(\)"),
    ("assert 失败",     r"assert failed|Assertion"),
    ("backtrace",       r"Backtrace:"),
    ("panic 复位",      r"panic'ed|Core\s+\d+ panic"),  # 复位原因由 RST_REASON_RE 分类
    ("TASK_WDT",        r"Task watchdog got triggered|TASK_WDT"),
    ("INT_WDT",         r"Interrupt wdt timeout|INT_WDT"),
    ("栈溢出",          r"stack smashing|Stack canary"),
    ("非法访存",        r"LoadProhibited|StoreProhibited|InstrFetchProhibited"),
    ("堆损坏",          r"CORRUPT HEAP|Heap corruption"),
]

LOG_TS_RE = re.compile(r"^\s*([EWI]) \((\d+)\)")
LOG_TAG_RE = re.compile(r"^\s*[EWI] \(\d+\)\s*([^:]*?)\s*:")

# ── 上游网络组件 TAG ──────────────────────────────────────────────────────────
# 🔴 为什么必须与"项目自身 TAG"分开判：这些组件的 E 级来自**公网链路瞬态**
#    （实测：`E (2490000) mqtt_client: No PING_RESP, disconnected`，keepalive
#    60 s 内没收到 PINGRESP，7.6 s 后自动重连成功），不是固件缺陷。
#    用「E 级 == 0」一刀切 ⇒ 8 小时公网长跑**必然**误报 ⇒ 训练出"忽略红字"。
#    改为分层：自身 TAG 的 E 仍要求 == 0；网络组件的 E 允许出现，但**必须有
#    恢复证据**（见到重连成功）—— 判据没有放松，只是换成了"链路自愈"这件事。
# 🔴 `transport_base` 是 **IDF `tcp_transport` 组件**（esp-tls / esp-mqtt 的底层
#    transport 层）的 TAG，**不是本项目代码**。8 h 长跑实测它报了 5 条
#   `Failed to open a new connection: 32774`，当时被误归入"项目自身" ⇒ 长跑
#   被判 ❌。已核对项目自身 TAG 全集（main/ 14 个 + components/ 3 个）：
#   GUI LCD_TEST SENSOR TWDT LCD TIME MAIN HEARTBEAT wifi_manager RINGLOG
#   BOOT DIAG ERRLOG I2C_SCAN BUTTON IMUSRC GYROCAL —— **不含 transport_base**。
#   误报（假红）与漏报（假绿）同样有害：都会训练出"忽略检查器"的习惯。
NETWORK_TAGS = {"mqtt_client", "wifi", "esp_netif", "esp-tls",
                "esp_http_client", "lwip", "sntp", "esp_sntp",
                "transport_base", "transport", "esp_transport"}


@dataclass
class Report:
    log: str = ""
    total_bytes: int = 0
    total_lines: int = 0
    nul_bytes: int = 0
    last_ts_ms: int = 0

    fw_sha: str = ""
    fw_sha_ok: bool | None = None

    e_count: int = 0
    w_count: int = 0
    e_lines: list[str] = field(default_factory=list)
    w_lines: list[str] = field(default_factory=list)
    e_by_tag: dict[str, int] = field(default_factory=dict)
    e_own: int = 0                    # 项目自身 TAG 的 E 级条数（**这才是失败判据**）
    e_own_lines: list[str] = field(default_factory=list)
    e_network: list[str] = field(default_factory=list)   # 上游网络组件的 E 级
    mqtt_connects: int = 0            # `已连上 broker` 次数（含首次）
    mqtt_disconnects: int = 0

    crashes: dict[str, int] = field(default_factory=dict)

    diag_n: int = 0
    diag_span_ms: int = 0
    diag_avg_ms: float = 0.0
    diag_equiv_hz: float = 0.0
    diag_max_ms: int = 0
    diag_gaps: list[tuple[int, int]] = field(default_factory=list)   # (t_before, interval)
    diag_2x_share: float = 0.0                                       # 2000ms 档位占比

    heap_int_first_k: int = 0
    heap_int_last_k: int = 0
    heap_int_min_ever_b: int = 0
    heap_int_min_ever_last_b: int = 0
    psram_first_k: int = 0
    psram_last_k: int = 0
    psram_largest_first_k: int = 0
    psram_largest_last_k: int = 0

    stacks: dict[str, dict] = field(default_factory=dict)   # name -> {first,last,min}

    hb_first: dict[str, int] = field(default_factory=dict)
    hb_last: dict[str, int] = field(default_factory=dict)
    hb_rates: dict[str, float] = field(default_factory=dict)

    # 【第四梯队 · R5】并发观测量（main.c 的 `└ 并发:` 行）。回答 R5 剩余两条：
    #   拍间隔峰值 → "跨核 IPI / 缓存抖动到底有没有可观测量级的影响"；
    #   锁极值/超时 → "LVGL 锁竞争的上界是多少、有没有真的取不到锁"。
    # 分两桶：常规拍 = 随机干扰；含汇聚块的拍 = 每 1 s 一次的确定性成本。
    conc_samples: int = 0
    conc_gap_plain_max_ms: int = 0   # 常规拍间隔峰值（目标 50 ms）
    conc_gap_report_max_ms: int = 0  # 含 1 Hz 汇聚块那一拍的间隔峰值
    conc_lock_max_us: int = 0       # LVGL 锁等待「本秒 max」峰值
    conc_lock_worst_us: int = 0     # LVGL 锁等待「开机以来极值」末值
    conc_lock_timeouts: int = 0     # 取锁超时累计末值（非 0 = 有调用点没拿到锁）

    mqtt_last: dict[str, int] = field(default_factory=dict)
    mqtt_samples: int = 0
    mqtt_connected_ever: bool = False
    mqtt_inflight_max: int = 0

    errlog_last: dict[str, str] = field(default_factory=dict)
    errlog_dropped: int = 0
    errlog_overwritten: int = 0
    errlog_written_max: int = 0          # 「写」累计值的峰值（注入场景应 ≈ 注入条数）
    errlog_pending_first: int | None = None
    errlog_pending_max: int = 0          # 「待上报」峰值（注入停止后应回落到 0 = 排空）
    errlog_dump_rows: int = 0            # 串口回吐的 `=== [errlog] ` 行数
    errlog_drill_rows: int = 0           # 其中含 --exclude-mark 标记的（= 注入行条数）
    excluded_lines: int = 0              # 因 --exclude-mark 被剔除的行数

    # ── 验收模式与观测/判据字段（2026-12-30 严格验收）──────────────────────────
    strict: bool = True
    boot_ts_ms: int = 0            # 日志里「引导完成」行的绝对时间戳（ms）
    diag_last_ts_ms: int = 0
    diag_boot_rows_n: int = 0      # 引导完成之前的 diag 行数（不参与稳态判据）
    steady_duration_ms: int = 0    # 有效时长 = 稳态首末 diag 采样之差
    heap_rows_n: int = 0
    heap_int_block_first_k: int = 0   # 内部堆当前最大空闲块（K，引导后基线首值）
    heap_int_block_last_k: int = 0
    heap_int_block_min_ever_first_b: int = 0
    heap_int_block_min_ever_last_b: int = 0
    heap_int_block_min_k: int = 0     # 引导后各样本当前最大块的最小值（K）
    psram_largest_min_k: int = 0      # 引导后各样本 PSRAM 最大块的最小值（K）
    stack_rows_n: int = 0
    stacks_boot_min: dict[str, int] = field(default_factory=dict)  # 启动期各任务最低余量（风险信息）
    w_whitelisted_n: int = 0          # 白名单内 W 条数（固有/探针预期）
    w_unknown_n: int = 0              # 白名单外 W 条数（严格模式判失败）
    w_unknown_lines: list[str] = field(default_factory=list)
    rst_abnormal: list[str] = field(default_factory=list)  # 异常复位原因行
    hb_rows_n: int = 0

    boot_done_ms: int = 0
    failures: list[str] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)


def _read_lines(path: pathlib.Path) -> tuple[list[str], int, int]:
    """按二进制读入再解码 —— 复位瞬间串口会混入 NUL，用文本模式读会被当二进制。"""
    raw = path.read_bytes()
    return raw.decode("utf-8", errors="replace").splitlines(), len(raw), raw.count(b"\x00")


def _kv_ints(s: str) -> dict[str, int]:
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", s)}


def analyse(path: pathlib.Path, expect_sha: str | None,
            exclude_marks: list[str] | None = None,
            expect_overwritten: bool = False,
            expect_drain: bool = False,
            strict: bool = True,
            min_duration_ms: int = 0) -> Report:
    lines, nbytes, nuls = _read_lines(path)
    r = Report(log=str(path), total_bytes=nbytes, total_lines=len(lines), nul_bytes=nuls,
               strict=strict)

    # ── 0. 标记过滤（注入短测用；统计必须在过滤前做）──────────────────────────
    # 注入行**刻意**带 `DRILL` 标记，`--exclude-mark` 把它们从 E/W 计数与崩溃
    # 扫描里剔除 —— 否则「注入 1500 条 E 级」会把"真实 E 级"淹掉，而后者才是
    # 这两条判据真正要盯的东西。注入行数另行统计（见 errlog 段）用于对账。
    marks = [m for m in (exclude_marks or []) if m]
    r.errlog_dump_rows = sum(1 for l in lines if "=== [errlog] " in l)
    if marks:
        r.errlog_drill_rows = sum(
            1 for l in lines
            if "=== [errlog] " in l and any(mk in l for mk in marks))
        kept = [l for l in lines if not any(mk in l for mk in marks)]
        r.excluded_lines = len(lines) - len(kept)
        lines = kept

    # 引导完成行：绝对时间戳（堆趋势基线排除启动期瞬态）与引导耗时显示
    for l in lines:
        if (m := re.search(r"\((\d+)\).*引导完成[:：]\s*(\d+)\s*ms", l)):
            r.boot_ts_ms = int(m.group(1))
            r.boot_done_ms = int(m.group(2))
            break

    # ── 1. 固件身份 ───────────────────────────────────────────────────────────
    for l in lines:
        m = re.search(r"ELF file SHA256:\s*([0-9a-fA-F]+)", l)
        if m and not r.fw_sha:
            r.fw_sha = m.group(1)
    if not r.fw_sha:
        msg = "日志中未见 `ELF file SHA256`（采集起点晚于引导打印？）"
        if strict:
            r.failures.append("日志中未见 `ELF file SHA256`（严格验收要求可追溯固件身份）")
        else:
            r.notes.append(msg)
    if expect_sha is not None and str(expect_sha).strip():
        pfx = str(expect_sha).strip().lower()
        pfx = pfx[2:] if pfx.startswith("0x") else pfx
        r.fw_sha_ok = bool(r.fw_sha) and r.fw_sha.lower().startswith(pfx)
        if not r.fw_sha_ok:
            r.failures.append(
                f"固件身份不符：日志 {r.fw_sha or '(未找到)'} vs 期望前缀 {expect_sha}"
            )
    elif strict:
        r.fw_sha_ok = False
        r.failures.append("严格验收模式必须提供 --expect-sha（固件身份未校验，不得判 PASS）")

    # ── 2. E / W 级（E 按 TAG 分层：项目自身 vs 上游网络组件；W 按白名单）──────
    r.mqtt_connects = sum(1 for l in lines if "MQTT: 已连上 broker" in l)
    r.mqtt_disconnects = sum(1 for l in lines if "MQTT: 与 broker 断开" in l)
    last_net_err_ts = 0
    # 恢复证据事件（带时序）：最后一次链路 E **之后**必须再见其一
    #   · `MQTT: 已连上 broker`（esp-mqtt 自愈）
    #   · `已连接，IP:`（Wi-Fi 层重连成功）
    #   · DIAG: mqtt 行 连接=1（采样口径的连接态）
    net_recover_events: list[int] = []
    for l in lines:
        s = l.strip()
        m = LOG_TS_RE.match(s)
        if not m:
            continue
        lvl = m.group(1)
        tag = None
        if lvl in ("E", "W"):
            tm = LOG_TAG_RE.match(s)
            tag = tm.group(1) if tm else "?"
        if lvl == "E":
            r.e_count += 1
            r.e_by_tag[tag] = r.e_by_tag.get(tag, 0) + 1
            if tag in NETWORK_TAGS:
                r.e_network.append(s[:200])
                last_net_err_ts = max(last_net_err_ts, int(m.group(2)))
            else:
                r.e_own += 1
                if len(r.e_own_lines) < 20:
                    r.e_own_lines.append(s[:200])
            if len(r.e_lines) < 20:
                r.e_lines.append(s[:200])
        elif lvl == "W":
            r.w_count += 1
            if len(r.w_lines) < 20:
                r.w_lines.append(s[:200])
            if any(p.search(s) for p in W_WHITELIST_PATTERNS):
                r.w_whitelisted_n += 1
            else:
                r.w_unknown_n += 1
                if len(r.w_unknown_lines) < 20:
                    r.w_unknown_lines.append(s[:200])
        r.last_ts_ms = max(r.last_ts_ms, int(m.group(2)))

    # 恢复证据事件采集（独立小扫描，与 E/W 循环解耦）
    for l in lines:
        s = l.strip()
        tm = re.search(r"\((\d+)\)", s)
        if not tm:
            continue
        t = int(tm.group(1))
        if "MQTT: 已连上 broker" in s or "已连接，IP" in s:
            net_recover_events.append(t)
        elif (m := re.search(r"DIAG: mqtt: (.+)$", s)) and \
                _kv_ints(m.group(1)).get("连接", 0) == 1:
            net_recover_events.append(t)

    if r.e_own > 0:
        r.failures.append(f"项目自身 TAG 的 E 级日志 {r.e_own} 条（判据 = 0）")
    if r.w_unknown_n > 0:
        r.failures.append(
            f"未经白名单的 W 级告警 {r.w_unknown_n} 条（判据 = 0；"
            f"固有/探针预期告警已列入 W_WHITELIST_PATTERNS）")
    if r.e_network:
        tags = "、".join(sorted({(LOG_TAG_RE.match(x) or [None, "?"])[1]  # type: ignore[index]
                                 for x in r.e_network}))
        recovered_after = [t for t in net_recover_events
                           if last_net_err_ts and t > last_net_err_ts]
        if recovered_after:
            r.notes.append(
                f"ℹ️ 上游网络组件 E 级 {len(r.e_network)} 条（TAG: {tags}），"
                f"最后一次链路错误 t={last_net_err_ts} ms **之后** t={max(recovered_after)} ms "
                f"再见恢复证据 ⇒ 链路自愈，不算失败")
        else:
            r.failures.append(
                f"上游网络组件 E 级 {len(r.e_network)} 条（TAG: {tags}），但最后一次"
                f"链路错误 t={last_net_err_ts} ms 之后**无任何恢复证据**"
                f"（`已连上 broker`/`已连接，IP`/mqtt 连接=1 均无）⇒ 链路未恢复")

    # ── 3. 崩溃迹象（必须用带上下文的模式，不能用裸 ping 'panic'）─────────────
    for name, pat in CRASH_PATTERNS:
        rx = re.compile(pat)
        n = sum(1 for l in lines if rx.search(l))
        r.crashes[name] = n
        if n:
            r.failures.append(f"崩溃迹象「{name}」命中 {n} 次")

    # 异常复位原因分类（第十次审计 P3：不能只盯 rst:0xc/0x7 两个裸值）
    for l in lines:
        if (m := RST_REASON_RE.search(l)) and \
                RST_ABNORMAL_NAME_RE.search(m.group(1)):
            r.rst_abnormal.append(l.strip()[:160])
    if r.rst_abnormal:
        r.failures.append(
            f"异常复位原因 {len(r.rst_abnormal)} 次（rst:0x… reason 含 "
            f"WDT/BROWNOUT/PANIC/INTRUSTED）：{r.rst_abnormal[:3]}")

    # ── 4. diag 行节奏（主循环存活判据；稳态基线自「引导完成」起算）────────────
    ts_all = [int(m.group(1)) for l in lines
              if (m := re.match(r"\s*I \((\d+)\) DIAG: 栈余量", l))]
    if r.boot_ts_ms:
        ts = [t for t in ts_all if t >= r.boot_ts_ms]
        r.diag_boot_rows_n = len(ts_all) - len(ts)
    else:
        ts = ts_all
        if strict:
            r.notes.append("未见「引导完成」行 ⇒ diag 基线无法排除启动期（按全量判）")
    r.diag_n = len(ts)
    r.diag_last_ts_ms = ts[-1] if ts else 0
    if len(ts) >= 2:
        d = [ts[i + 1] - ts[i] for i in range(len(ts) - 1)]
        r.diag_span_ms = ts[-1] - ts[0]
        r.steady_duration_ms = r.diag_span_ms
        r.diag_avg_ms = r.diag_span_ms / len(d)
        r.diag_equiv_hz = len(d) * 1000.0 / r.diag_span_ms if r.diag_span_ms else 0.0
        r.diag_max_ms = max(d)
        r.diag_gaps = [(ts[i], d[i]) for i in range(len(d)) if d[i] > GAP_FAIL_MS]
        r.diag_2x_share = sum(1 for x in d if x >= 1900) / len(d)
        if r.diag_gaps:
            r.failures.append(
                f"diag 行中断 {len(r.diag_gaps)} 处（>{GAP_FAIL_MS} ms），最大 {r.diag_max_ms} ms"
            )
        if strict and r.last_ts_ms and r.diag_last_ts_ms and \
                r.last_ts_ms - r.diag_last_ts_ms > GAP_FAIL_MS:
            r.failures.append(
                f"日志末尾 diag 中断：最后 diag 落后日志末尾 "
                f"{r.last_ts_ms - r.diag_last_ts_ms} ms（>{GAP_FAIL_MS} ms）"
            )
        # 最低有效时长（第十次审计 P2-2：采样数 ≥2 不等于跑够验收时长）
        if min_duration_ms > 0:
            msg = (f"有效时长 {r.steady_duration_ms / 3600000:.2f} h "
                   f"（稳态 {ts[0]}→{ts[-1]} ms）< 要求 {min_duration_ms / 3600000:.1f} h")
            if strict:
                r.failures.append(msg + "（验收时长不足，不得判 PASS）")
            else:
                r.notes.append("ℹ️ " + msg)
    else:
        if strict:
            r.failures.append(
                f"diag 采样点不足：{len(ts)} < {MIN_DIAG_SAMPLES}"
                f"（引导完成后有效采样；关键观测缺失）"
            )
        else:
            r.notes.append("diag 采样点不足 2 个 ⇒ 节奏判据未生效（长跑刚开始属正常）")

    # ── 5. 堆 / PSRAM（碎片化与泄漏判据：看「历史最低」与「最大空闲块」）───────
    heap_re = re.compile(
        r"DIAG: 栈余量\[([^\]]*)\] \| 堆 int=(\d+)K\(块(\d+)K\) "
        r"psram=(\d+)K\(块(\d+)K/块数(\d+)\) \| 历史最低 int=(\d+)B 块=(\d+)B"
    )
    heap_rows = []  # (ts, stack, intK, blkK, [psramK, psramBlkK, cnt, histIntB, histBlkB])
    for l in lines:
        if (m := heap_re.search(l)):
            tm = re.search(r"\((\d+)\)", l)
            heap_rows.append((int(tm.group(1)) if tm else 0,) + m.groups())
    r.heap_rows_n = len(heap_rows)
    if heap_rows:
        # 趋势基线从「引导完成」之后第一条 DIAG 起算，排除启动期 LVGL/任务初始化瞬态
        base_rows = ([row for row in heap_rows if row[0] >= r.boot_ts_ms]
                     if r.boot_ts_ms else heap_rows)
        if not base_rows:
            if strict:
                r.failures.append("「引导完成」之后没有任何堆样本（引导期基线不可用）")
            base_rows = heap_rows
        r.heap_rows_n = len(base_rows)
        f, la = base_rows[0], base_rows[-1]
        r.heap_int_first_k, r.heap_int_last_k = int(f[2]), int(la[2])
        r.heap_int_block_first_k, r.heap_int_block_last_k = int(f[3]), int(la[3])
        r.heap_int_min_ever_b, r.heap_int_min_ever_last_b = int(f[7]), int(la[7])
        r.heap_int_block_min_ever_first_b = int(f[8])
        r.heap_int_block_min_ever_last_b = int(la[8])
        r.psram_first_k, r.psram_last_k = int(f[4]), int(la[4])
        r.psram_largest_first_k, r.psram_largest_last_k = int(f[5]), int(la[5])
        r.heap_int_block_min_k = min(int(row[3]) for row in base_rows)
        r.psram_largest_min_k = min(int(row[5]) for row in base_rows)

        # 内部堆「历史最低 int」在本段内继续下探：严格验收直接失败（§6）
        if r.heap_int_min_ever_last_b < r.heap_int_min_ever_b:
            msg = (f"内部堆「历史最低」在本段内继续下探 {r.heap_int_min_ever_b} → "
                   f"{r.heap_int_min_ever_last_b} B（差 "
                   f"{r.heap_int_min_ever_b - r.heap_int_min_ever_last_b} B）")
            if strict:
                r.failures.append(msg + "（严格验收：内存水位不得下探）")
            else:
                r.notes.append(msg + "—— 需与首段对比判断是收敛过程还是泄漏")
        if r.heap_int_block_last_k < r.heap_int_block_first_k:
            r.failures.append(
                f"内部堆最大空闲块下降 {r.heap_int_block_first_k}K → "
                f"{r.heap_int_block_last_k}K（碎片化判据）"
            )
        if r.heap_int_block_min_ever_last_b < r.heap_int_block_min_ever_first_b:
            r.failures.append(
                f"内部堆历史最低最大块下降 {r.heap_int_block_min_ever_first_b} B → "
                f"{r.heap_int_block_min_ever_last_b} B"
            )
        if r.heap_int_block_min_k < INT_HEAP_BLOCK_FLOOR_K:
            r.failures.append(
                f"内部堆最大空闲块最低 {r.heap_int_block_min_k}K < "
                f"{INT_HEAP_BLOCK_FLOOR_K}K 下限"
            )
        if r.heap_int_block_min_ever_last_b < INT_HEAP_HIST_BLOCK_FLOOR_B:
            r.failures.append(
                f"内部堆历史最低最大块 {r.heap_int_block_min_ever_last_b} B < "
                f"{INT_HEAP_HIST_BLOCK_FLOOR_B} B 下限"
            )
        if r.psram_largest_last_k < r.psram_largest_first_k:
            r.failures.append(
                f"PSRAM 最大空闲块下降 {r.psram_largest_first_k}K → "
                f"{r.psram_largest_last_k}K（碎片化判据）"
            )
        if r.psram_largest_min_k < PSRAM_LARGEST_FLOOR_K:
            r.failures.append(
                f"PSRAM 最大空闲块最低 {r.psram_largest_min_k}K < "
                f"{PSRAM_LARGEST_FLOOR_K}K 下限"
            )
        if strict and r.heap_rows_n < MIN_HEAP_SAMPLES:
            r.failures.append(
                f"堆/PSRAM 采样点不足：{r.heap_rows_n} < {MIN_HEAP_SAMPLES}（关键观测缺失）"
            )
    else:
        if strict:
            r.failures.append("未解析到堆水位行（严格验收要求堆/PSRAM 数据必须存在）")
        else:
            r.notes.append("未解析到堆水位行 ⇒ 堆判据未生效")

    # ── 6. 各任务栈水位（稳态判据 + 启动期峰值单独留痕）─────────────────────────
    stack_rows = re.findall(r"\((\d+)\) DIAG: 栈余量\[([^\]]*)\]", "\n".join(lines))
    parsed = [(int(t), dict(re.findall(r"(\w+):(\d+)B", s))) for t, s in stack_rows]
    parsed = [(t, p) for t, p in parsed if p]
    if r.boot_ts_ms:
        steady = [(t, p) for t, p in parsed if t >= r.boot_ts_ms]
        boot_only = [(t, p) for t, p in parsed if t < r.boot_ts_ms]
    else:
        steady, boot_only = parsed, []
    r.stack_rows_n = len(steady)
    if steady:
        for name in steady[0][1]:
            vals = [p[name] for _, p in steady if name in p]
            if len(vals) < MIN_STACK_SAMPLES:
                if strict:
                    r.failures.append(
                        f"任务 {name} 栈水位采样点不足：{len(vals)} < {MIN_STACK_SAMPLES}"
                        "（引导完成后有效采样）"
                    )
                continue
            floor = STACK_FLOORS_B.get(name, STACK_FLOOR_DEFAULT_B)
            r.stacks[name] = {"first": int(vals[0]), "last": int(vals[-1]),
                              "min": min(int(v) for v in vals), "floor": floor}
            if r.stacks[name]["min"] < floor:
                r.failures.append(
                    f"任务 {name} 栈余量最低 {r.stacks[name]['min']} B < {floor} B"
                )
        # 启动期高水位是重要风险信息：单独记录（不参与稳态判据，也不丢掉）
        if boot_only:
            boot_names = boot_only[0][1].keys()
            for name in boot_names:
                bvals = [int(p[name]) for _, p in boot_only if name in p]
                if bvals:
                    r.stacks_boot_min[name] = min(bvals)
            r.notes.append(
                "启动期栈余量（前 " + str(len(boot_only)) + " 拍，风险留痕）："
                + " ".join(f"{k}={v}B" for k, v in sorted(r.stacks_boot_min.items())))
        if strict:
            if r.stack_rows_n < MIN_STACK_SAMPLES:
                r.failures.append(
                    f"栈水位采样点不足：{r.stack_rows_n} < {MIN_STACK_SAMPLES}"
                    "（引导完成后有效采样）"
                )
            for name in STACK_FLOORS_B:
                if name not in r.stacks:
                    r.failures.append(f"缺少任务 {name} 的栈水位数据（严格验收必查）")
    elif parsed:
        if strict:
            r.failures.append("「引导完成」之后没有任何栈样本（严格验收要求稳态数据）")
        boot_names = boot_only[0][1].keys() if boot_only else []
        for name in boot_names:
            bvals = [int(p[name]) for _, p in boot_only if name in p]
            if bvals:
                r.stacks_boot_min[name] = min(bvals)
    else:
        if strict:
            r.failures.append("未解析到栈水位行（严格验收要求任务栈数据必须存在）")
        else:
            r.notes.append("未解析到栈水位行 ⇒ 栈判据未生效")

    # ── 7. 心跳计数 → 实际频率 ────────────────────────────────────────────────
    hb_rows = [(int(m.group(1)), m.group(2))
               for l in lines
               if (m := re.search(r"\((\d+)\) HEARTBEAT: 心跳计数: (.+)$", l.strip()))]
    r.hb_rows_n = len(hb_rows)
    if len(hb_rows) >= MIN_HB_SAMPLES:
        t0, s0 = hb_rows[0]
        t1, s1 = hb_rows[-1]
        k0, k1 = _kv_ints(s0), _kv_ints(s1)
        r.hb_first, r.hb_last = k0, k1
        dt = (t1 - t0) / 1000.0
        if dt > 0:
            r.hb_rates = {k: (k1[k] - k0[k]) / dt for k in k1 if k in k0}
        if strict:
            req_hb = ("hb_sensor_attitude", "hb_env_aht20", "hb_env_bmp280", "hb_wifi_link")
            miss = [k for k in req_hb if k not in r.hb_first]
            if miss:
                r.failures.append(f"心跳计数缺少字段：{'/'.join(miss)}")
            # 第十次审计 P2-3：所有必查心跳源都必须**有增长**，缺一即失败
            # （attitude 停滞=假活；env/wifi 停滞=对应子系统挂死但主循环还活着）
            for k in req_hb:
                if k in k0 and k in k1 and k1[k] - k0[k] <= 0:
                    r.failures.append(f"心跳 {k} 计数无增长（{k0[k]} → {k1[k]}；停滞/假活判据）")
            if dt <= 0:
                r.failures.append("心跳行时间戳无推进（首末两条同一时刻）")
            # attitude 参考频率 20 Hz；低于 5 Hz 说明节拍劣化（容差覆盖到 1/4）
            att = r.hb_rates.get("hb_sensor_attitude", 0.0)
            if att > 0 and att < 5.0:
                r.failures.append(
                    f"hb_sensor_attitude 实际 {att:.2f} Hz < 5 Hz 下限（参考 20 Hz，节拍劣化）")
    else:
        if strict:
            r.failures.append(
                f"心跳行不足 {MIN_HB_SAMPLES} 条（严格验收要求心跳数据必须存在）"
            )
        else:
            r.notes.append("心跳行不足 2 条 ⇒ 频率判据未生效")

    # ── 7b. 并发观测量（【第四梯队 · R5】main.c 的 `└ 并发:` 行）──────────────
    # 行样本（v1.17 起）：
    #   I (12000) MAIN:   └ 并发: core1 拍间隔 常规 max=53 ms / 含汇聚块 max=87 ms
    #                   | LVGL 锁 max=120 us 极值=430 us 取锁=1180 超时=0
    # 分两桶的理由：每 1 Hz 窗口里恰好有一拍要跑汇聚块（打 7 行日志 + diag +
    # 心跳 + 本行），那一拍必然更长 ⇒ 混在一起统计会让确定性成本掩盖随机干扰。
    #   常规拍 = R5-1 要的量（跨核 IPI / 抢占）；含汇聚块 = 确定性成本，单列。
    # ⚠️ 该行只在 v1.17 及以后存在 ⇒ 老日志解析不到，只记说明、不算失败。
    conc = []
    for l in lines:
        m = re.search(r"└ 并发: core1 拍间隔 常规 max=(\d+) ms / 含汇聚块 max=(\d+) ms "
                      r"\| LVGL 锁 max=(\d+) us 极值=(\d+) us 取锁=(\d+) 超时=(\d+)", l)
        if m:
            conc.append(tuple(int(g) for g in m.groups()))
    if conc:
        r.conc_samples = len(conc)
        r.conc_gap_plain_max_ms = max(c[0] for c in conc)
        r.conc_gap_report_max_ms = max(c[1] for c in conc)
        r.conc_lock_max_us = max(c[2] for c in conc)
        r.conc_lock_worst_us = conc[-1][3]
        r.conc_lock_timeouts = conc[-1][5]
    else:
        r.notes.append("未解析到「└ 并发」行 ⇒ R5 观测量未生效（v1.17 以前的日志没有此行）")

    # ── 8. MQTT 统计 ──────────────────────────────────────────────────────────
    mq = [_kv_ints(m.group(1)) for l in lines
          if (m := re.search(r"DIAG: mqtt: (.+)$", l.strip()))]
    if mq:
        r.mqtt_samples = len(mq)
        r.mqtt_last = mq[-1]
        r.mqtt_inflight_max = max(m.get("在飞", 0) for m in mq)
        # 启动=1 且 连接=1 才算真的握过手（启动=0 是模块还没起）
        r.mqtt_connected_ever = any(m.get("连接", 0) == 1 for m in mq)
        if r.mqtt_inflight_max > INFLIGHT_MAX:
            r.failures.append(
                f"MQTT 在飞峰值 {r.mqtt_inflight_max} > {INFLIGHT_MAX}（阻塞阀上界被突破）"
            )
        if r.mqtt_last.get("失败", 0) > 0:
            r.notes.append(f"MQTT 发布失败累计 {r.mqtt_last['失败']} 次（见设备/服务器侧日志）")
    else:
        r.notes.append("未解析到 mqtt 统计行 ⇒ MQTT 判据未生效")

    # ── 9. errlog（错误档案环）────────────────────────────────────────────────
    el = [m.group(1) for l in lines
          if (m := re.search(r"DIAG: errlog: (.+)$", l.strip()))]
    if el:
        r.errlog_last = _kv_ints(el[-1])
        r.errlog_dropped = r.errlog_last.get("丢", 0)
        r.errlog_overwritten = r.errlog_last.get("被覆盖", 0)
        r.errlog_written_max = max(_kv_ints(s).get("写", 0) for s in el)
        pend = [_kv_ints(s).get("待上报", 0) for s in el]
        r.errlog_pending_first, r.errlog_pending_max = pend[0], max(pend)

        if r.errlog_overwritten > 0:
            msg = (f"errlog 有 {r.errlog_overwritten} 条记录被覆盖冲掉"
                   f"（环容量不足或消费者停滞）")
            if expect_overwritten:
                r.notes.append(
                    f"ℹ️ {msg} —— **注入短测场景**：这正是要看到的现象（批量注入把环"
                    "灌满，才激活 errlog_ack 的「只前进」撞被覆盖游标、"
                    "el_clamp_cursor 记账这些分支）；本次不作为失败判据")
            else:
                r.failures.append(msg)
        if r.errlog_dropped > 0:
            r.notes.append(f"errlog 计数丢弃 {r.errlog_dropped} 条（拿不到锁即丢计 dropped，属设计）")
        if r.e_count == 0 and r.errlog_last.get("写", 0) > 0:
            r.notes.append(
                f"⚠️ E 级计数 0 但 errlog 写={r.errlog_last.get('写')} —— "
                "说明进环的是 W 级或显式埋点，不是 E 级；两者口径不同，勿混判"
            )
        if r.e_count > 0 and r.errlog_last.get("写", 0) == 0:
            r.notes.append(
                f"🔴 串口侧有 {r.e_count} 条 E 级，但 errlog 环 `写=0` —— 说明这些 E 来自"
                "**未埋点的第三方组件**（环只收显式 errlog_add 的调用点，见 errlog.h 顶部"
                "「为什么不用 esp_log_set_vprintf() 钩子」）。⇒ **「环里没有错误」不等于"
                "「没有错误」**，串口与环是两个口径，必须分开读")

        # 排空判据：**只在注入短测里要求**。长跑里环本来就是空的（待上报恒 0），
        # 那条判据是恒真、零信息量的，加上去只会让报告变长。
        if expect_drain:
            if r.errlog_last.get("待上报", 0) > 0:
                r.failures.append(
                    f"errlog 未排空：末值「待上报」= {r.errlog_last.get('待上报')}"
                    f"（峰值 {r.errlog_pending_max}）—— 注入停止后上报方（1 条/拍）"
                    "应把环走空；停在非零说明上报侧停滞或被覆盖记账吞掉了"
                )
            else:
                r.notes.append(
                    f"✅ 已排空：待上报 峰 {r.errlog_pending_max} → 末 0；"
                    f"「写」峰值 {r.errlog_written_max}，串口回吐 {r.errlog_dump_rows} 条"
                    f"（其中注入 {r.errlog_drill_rows} 条）")

    # ── 10. 引导完成时刻 ──────────────────────────────────────────────────────
    for l in lines:
        if (m := re.search(r"\((\d+)\).*引导完成[:：]\s*(\d+)\s*ms", l)):
            r.boot_done_ms = int(m.group(2))
            break
    return r


def render(r: Report, expect_sha: str | None) -> str:
    out: list[str] = []
    A = out.append
    A("=" * 78)
    A("长跑日志只读判据检查（本工具只读，不写文件、不碰串口）")
    A("=" * 78)
    A(f"日志      : {r.log}")
    A(f"体积/行数 : {r.total_bytes} B / {r.total_lines} 行"
      f"（串口噪声 NUL = {r.nul_bytes} 个，复位瞬间混入属正常）")
    if r.excluded_lines:
        A(f"标记过滤  : 剔除 {r.excluded_lines} 行（--exclude-mark；"
          f"不参与 E/W 与崩溃判据；其中 errlog 回吐注入 {r.errlog_drill_rows} 条）")
    A(f"覆盖到 t  : {r.last_ts_ms} ms = {r.last_ts_ms / 60000:.1f} 分钟")
    if r.boot_done_ms:
        A(f"引导完成  : {r.boot_done_ms} ms")
    if r.steady_duration_ms:
        A(f"有效时长  : {r.steady_duration_ms / 3600000:.2f} h"
          f"（稳态采样跨度；验收要求见 --min-duration-hours）")
    A("")

    # 固件身份
    A(f"验收模式  : {'严格（默认：身份/观测缺项/阈值均判失败）' if r.strict else '历史宽松（--legacy）'}")
    if expect_sha and str(expect_sha).strip():
        mark = "✅" if r.fw_sha_ok else "❌"
        A(f"{mark} 固件身份 : {r.fw_sha or '(未找到)'}  期望前缀 = {expect_sha}")
    elif r.strict:
        A(f"❌ 固件身份 : {r.fw_sha or '(未找到)'}  （严格验收模式未提供 --expect-sha）")
    else:
        A(f"ℹ️  固件身份 : {r.fw_sha or '(未找到)'}  （未给 --expect-sha，不判）")
    A("")

    # E/W（分层显示）
    A(f"{'✅' if r.e_own == 0 else '❌'} E 级日志 : 共 {r.e_count} 条"
      f"（项目自身 {r.e_own} / 上游网络组件 {len(r.e_network)}）")
    for l in r.e_own_lines:
        A(f"      E(自身)> {l}")
    for l in r.e_network:
        A(f"      E(链路)> {l}")
    if r.e_network:
        A(f"      ↳ 判据：链路 E 允许出现，但**最后一次错误之后必须有恢复证据**。"
          f"`已连上 broker` {r.mqtt_connects} 次 / 断连 {r.mqtt_disconnects} 次")
    A(f"ℹ️  W 级日志 : 共 {r.w_count} 条"
      f"（白名单内 {r.w_whitelisted_n} / 白名单外 {r.w_unknown_n}"
      f"{' —— ❌ 严格模式判失败' if r.w_unknown_n else ''}）")
    for l in r.w_lines[:6]:
        A(f"      W(白名单)> {l}")
    for l in r.w_unknown_lines:
        A(f"      W(未列名)> {l}")
    A("")

    # 崩溃
    A("崩溃迹象扫描（带上下文模式，避免 'panic=1' 配置横幅误命中）:")
    bad = [k for k, v in r.crashes.items() if v]
    for k, v in r.crashes.items():
        A(f"   {'❌' if v else '✅'} {k:14s} = {v}")
    A("")

    # diag 节奏
    if r.diag_n >= 2:
        A("diag 行节奏（主循环存活判据）:")
        A(f"   采样点 {r.diag_n}  跨度 {r.diag_span_ms} ms  平均间隔 {r.diag_avg_ms:.0f} ms"
          f"  等效 {r.diag_equiv_hz:.2f} Hz")
        A(f"   最大间隔 {r.diag_max_ms} ms   >{GAP_FAIL_MS} ms 的中断 {len(r.diag_gaps)} 处"
          f"   {'✅' if not r.diag_gaps else '❌'}")
        A(f"   2×1000ms 档位占比 = {r.diag_2x_share * 100:.1f}%"
          "（机制：diag_periodic 是「不早于 1 s」节流而非定相调度 ⇒ 偶发跳一拍）")
        for t, d in r.diag_gaps[:10]:
            A(f"       ❌ t={t} ms 处中断 {d} ms")
    else:
        A(f"ℹ️  diag 行节奏 : 采样点 {r.diag_n} < 2，未生效")
    A("")

    # 堆
    A("堆 / PSRAM（趋势基线自引导完成后首条 DIAG 起算）:")
    A(f"   内部堆 int    : 首 {r.heap_int_first_k}K → 末 {r.heap_int_last_k}K")
    A(f"   内部堆最大块  : 首 {r.heap_int_block_first_k}K → 末 {r.heap_int_block_last_k}K"
      f"（引导后最低 {r.heap_int_block_min_k}K，下限 {INT_HEAP_BLOCK_FLOOR_K}K）")
    A(f"   历史最低 int  : 首段 {r.heap_int_min_ever_b} B → 末段 {r.heap_int_min_ever_last_b} B")
    A(f"   历史最低最大块: 首段 {r.heap_int_block_min_ever_first_b} B → 末段 "
      f"{r.heap_int_block_min_ever_last_b} B")
    A(f"   PSRAM         : 首 {r.psram_first_k}K → 末 {r.psram_last_k}K"
      f"；最大空闲块 首 {r.psram_largest_first_k}K → 末 {r.psram_largest_last_k}K"
      f"（引导后最低 {r.psram_largest_min_k}K，下限 {PSRAM_LARGEST_FLOOR_K}K）")
    A("")

    # 栈
    if r.stacks:
        A("各任务栈余量（按任务下限）:")
        for name, v in sorted(r.stacks.items()):
            floor = v.get("floor", STACK_FLOOR_DEFAULT_B)
            ok = "✅" if v["min"] >= floor else "❌"
            A(f"   {ok} {name:9s} 首 {v['first']:>6}B → 末 {v['last']:>6}B  最低 {v['min']:>6}B"
              f"  下限 {floor}B  {v['last'] - v['first']:+d}B")
    A("")

    # 心跳
    if r.hb_rates:
        A("心跳实际频率（判读看增量，不看单点值）:")
        for k, v in sorted(r.hb_rates.items()):
            A(f"   {k:22s} {v:.3f} Hz   （{r.hb_first.get(k, 0)} → {r.hb_last.get(k, 0)}）")
        A("   ℹ️ 参考值（v1.17 起心跳拆两源）：hb_sensor_attitude≈20 Hz；"
          "hb_env_aht20≈0.2 Hz；hb_env_bmp280≈0.2 Hz；hb_wifi_link≈0.1 Hz")
        A("   ℹ️ v1.16 及以前为 hb_env_measurement≈0.4 Hz（两器件共用一条，各喂一次）")
    A("")

    # 并发（【第四梯队 · R5】）
    if r.conc_samples:
        A(f"并发观测量（{r.conc_samples} 个样本；R5 剩余两条的量化判据）:")
        A(f"   core1 拍间隔：常规拍峰值 {r.conc_gap_plain_max_ms} ms（目标 50 ms）"
          f"；含汇聚块那拍峰值 {r.conc_gap_report_max_ms} ms")
        A(f"   LVGL 锁等待：本秒 max 峰值 {r.conc_lock_max_us} us，"
          f"开机以来极值 {r.conc_lock_worst_us} us")
        if r.conc_lock_timeouts:
            A(f"   ❌ 取锁超时累计 {r.conc_lock_timeouts} 次（有调用点没拿到锁）")
        else:
            A("   ✅ 取锁超时 0 次")
    A("")

    # MQTT
    A(f"MQTT（采样 {r.mqtt_samples} 点，连接过={'是' if r.mqtt_connected_ever else '否'}）:")
    if r.mqtt_last:
        A(f"   末值: 启动={r.mqtt_last.get('启动')} 连接={r.mqtt_last.get('连接')} "
          f"已上报={r.mqtt_last.get('已上报')} 失败={r.mqtt_last.get('失败')} "
          f"在飞={r.mqtt_last.get('在飞')}（在飞峰值 {r.mqtt_inflight_max}）")
    A("")

    # errlog
    if r.errlog_last:
        A("errlog（错误档案环）:")
        A(f"   末值: {r.errlog_last}")
        if r.errlog_written_max or r.errlog_dump_rows:
            A(f"   「写」峰值 {r.errlog_written_max}；串口回吐 {r.errlog_dump_rows} 条"
              f"（含注入 {r.errlog_drill_rows} 条）")
        if r.errlog_pending_first is not None:
            A(f"   「待上报」首 {r.errlog_pending_first} → 峰 {r.errlog_pending_max}"
              f" → 末 {r.errlog_last.get('待上报', '?')}")
    A("")

    if r.notes:
        A("说明 / 需人工判读:")
        for n in r.notes:
            A(f"   · {n}")
        A("")

    if r.failures:
        A("=" * 78)
        A(f"❌ 判据不通过 {len(r.failures)} 项:")
        for f in r.failures:
            A(f"   - {f}")
        A("=" * 78)
    elif not r.strict:
        A("=" * 78)
        A("📈 趋势参考完成（--legacy 历史宽松模式：**非正式验收结果**，不得用于验收判定；"
          "验收请用默认严格模式 + --expect-sha）")
        A("=" * 78)
    else:
        A("=" * 78)
        A("✅ 全部判据通过")
        A("=" * 78)
    return "\n".join(out)


# ── 自检（故障注入）───────────────────────────────────────────────────────────
# 存在理由：一个「总是报绿灯」的检查器比没有检查器更危险（假阴性最致命）。
# 因此本工具自带一份「满是缺陷」的合成日志，逐项对应一条判据，跑一遍必须全部命中。
# 同时反向核对「TWDT 配置横幅里的 panic=1」不得被误判 —— 那是本工具最容易写错之处。
SELFTEST_FAULT_KEYS = [
    ("固件身份不符",        "固件身份不符"),
    ("E 级计数",            "E 级日志 2 条"),
    ("崩溃 Guru Meditation", "Guru Meditation"),
    ("崩溃 backtrace",      "backtrace"),
    ("panic 复位",          "panic 复位"),
    ("异常复位原因(TG0WDT)", "异常复位原因"),
    ("非法访存",            "非法访存"),
    ("diag 行中断",         "diag 行中断"),
    ("PSRAM 块下降",        "PSRAM 最大空闲块下降"),
    ("栈余量 < 512B",       "栈余量最低 300 B"),
    ("MQTT 在飞超界",       "在飞峰值 3"),
    ("errlog 被覆盖",       "被覆盖冲掉"),
    ("网络 E 无恢复",       "无任何恢复证据"),
    ("未白名单 W",          "未经白名单的 W 级告警"),
    ("心跳 attitude 停滞",  "hb_sensor_attitude 计数无增长"),
    ("心跳 env 停滞",       "hb_env_aht20 计数无增长"),
    ("心跳 wifi 停滞",      "hb_wifi_link 计数无增长"),
]

SELFTEST_LOG = """\
I (400) boot: rst:0x1 (POWERON_RESET) 正常上电，不得判异常复位
I (900) app_init: ELF file SHA256: deadbeefbadc0ffee0000
I (1500) DIAG: 栈余量[wifi:100B] | 堆 int=50K(块10K) psram=6000K(块5000K/块数9) | 历史最低 int=90000B 块=9000B
I (1570) wifi:Password length matches WPA2 standards, authmode threshold changes from OPEN to WPA2
I (1710) TWDT: 超时=5 s, idle监控 CPU0=1 CPU1=1, panic=1
I (2000) MAIN: 引导完成: 2310 ms（IMU 100% / WiFi+授时 100%）
E (2500) MAIN: 传感器读取失败
I (3000) DIAG: 栈余量[mqtt:2660B wifi:2000B] | 堆 int=70K(块31K) psram=7500K(块7400K/块数2) | 历史最低 int=65431B 块=31744B
I (3000) DIAG: errlog: 写=5 丢=0 脱敏=0 待上报=0 被覆盖=2 | head=100/16384
I (3000) DIAG: mqtt: 启动=1 连接=1 已上报=3 失败=0 在飞=3
I (3000) HEARTBEAT: 心跳计数: hb_sensor_attitude=100 hb_env_aht20=10 hb_env_bmp280=10 hb_wifi_link=3
W (3500) LORA: R9 S9 SEQ=89 重传 #1
W (4000) FOO: 全新的未列名告警，严格模式必须判失败
Guru Meditation Error: Core  0 panic'ed (LoadProhibited). Exception was unhandled.
Backtrace: 0x40080000:0x3ffb0000
E (5000) MAIN: 崩溃后重启，rst:0x7 (TG0WDT_SYS_RESET)
I (10000) DIAG: 栈余量[mqtt:2660B wifi:300B] | 堆 int=69K(块31K) psram=7500K(块7000K/块数5) | 历史最低 int=61000B 块=31744B
I (10000) DIAG: errlog: 写=59 丢=0 脱敏=0 待上报=0 被覆盖=99 | head=16000/16384
I (10000) DIAG: mqtt: 启动=1 连接=0 已上报=9 失败=4 在飞=0
I (10000) HEARTBEAT: 心跳计数: hb_sensor_attitude=100 hb_env_aht20=10 hb_env_bmp280=10 hb_wifi_link=3
I (30000) DIAG: 栈余量[mqtt:2660B wifi:300B] | 堆 int=69K(块31K) psram=7500K(块7000K/块数5) | 历史最低 int=61000B 块=31744B
E (31000) mqtt_client: No PING_RESP, disconnected
"""


def _analyse_text(text: str, **kw) -> Report:
    """把内存文本当日志跑一遍（自检专用；写临时文件，用完即删）。"""
    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False,
                                     encoding="utf-8", newline="\n") as fh:
        fh.write(text)
        p = pathlib.Path(fh.name)
    try:
        return analyse(p, **kw)
    finally:
        p.unlink(missing_ok=True)


# 兼容旧名（自检内两处调用都走它）
analyse_from_text = _analyse_text


def selftest() -> int:
    """把合成缺陷日志喂给 analyse()，逐项核对是否都被判为「不通过」。

    能抓住本工具最两类致命错误：
      · 假阴性 —— 真缺陷没被报出来（比没有检查器更危险）
      · 假阳性 —— `panic=1` 配置横幅被当成真崩溃
    """
    import tempfile

    print("=" * 78)
    print("soak_check 自检：故障注入（不读真实日志、不写仓库文件、不碰串口）")
    print("=" * 78)
    r = _analyse_text(SELFTEST_LOG, expect_sha="710b9bb5a")

    joined = "\n".join(r.failures)
    ok = True
    print("逐项核对（注入的每个缺陷都必须出现在「判据不通过」清单里）:")
    for name, key in SELFTEST_FAULT_KEYS:
        hit = key in joined
        ok &= hit
        print(f"   {'✅' if hit else '❌'} {name:20s} 关键字 {key!r}")

    # 反向核对：`panic=1` 只出现在 TWDT 配置横幅里时，不得触发「panic 复位」
    fp = r.crashes.get("panic 复位", 0)
    # 本合成日志含 `panic'ed` 真崩溃 1 处；`rst:0x7 (TG0WDT_SYS_RESET)` 由
    # 「异常复位原因」分类单独报（不重复计入 panic 模式）；
    # `panic=1` 配置横幅不得计入。
    banner_only_ok = fp == 1
    print()
    print("反向核对（防假阳性）:")
    print(f"   panic 复位命中 {fp} 次 —— 本合成日志含 `panic'ed` 真崩溃 1 处，"
          f"`rst:0x7 (TG0WDT_SYS_RESET)` 归入「异常复位原因」，"
          f"`panic=1` 配置横幅（不应计入）")
    ok &= banner_only_ok
    print(f"   {'✅' if banner_only_ok else '❌'} 配置横幅未被额外计入（期望恰好 1 次，实际 {fp} 次）")

    # 正常复位原因不得判异常（rst:0x1 POWERON_RESET）
    rst_ok = not any("POWERON_RESET" in f for f in r.failures)
    ok &= rst_ok
    print(f"   {'✅' if rst_ok else '❌'} 正常复位 `rst:0x1 (POWERON_RESET)` 未被判异常复位")

    # 引导期基线：启动期 diag（wifi:100B）不得进入稳态栈判据（稳态最低是 300B）
    stack_ok = ("栈余量最低 300 B" in "\n".join(r.failures)) and \
               ("100 B" not in "\n".join(r.failures))
    ok &= stack_ok
    print(f"   {'✅' if stack_ok else '❌'} 引导期 diag 行（wifi:100B）未混入稳态栈判据")

    # 最低有效时长：同一份短日志，要求 1 h ⇒ 必须判「时长不足」
    rd = _analyse_text(SELFTEST_LOG, expect_sha="710b9bb5a", min_duration_ms=3_600_000)
    dur_ok = any("有效时长" in f for f in rd.failures)
    ok &= dur_ok
    print(f"   {'✅' if dur_ok else '❌'} 最低有效时长：短日志（27 s）要求 1 h ⇒ 判失败")

    # 网络恢复时序：错误发生在**最后一次**连接成功之后 ⇒ 不得借用更早的成功记录
    net_log = (
        "I (100) app_init: ELF file SHA256: 710b9bb5a\n"
        "I (2000) MQTT: 已连上 broker\n"
        "I (3000) MQTT: 已连上 broker\n"
        "E (5000) mqtt_client: No PING_RESP, disconnected\n"
        "I (6000) DIAG: mqtt: 启动=1 连接=0 已上报=3 失败=0 在飞=0\n"
    )
    rn = analyse_from_text(net_log, expect_sha="710b9bb5a", min_duration_ms=0)
    net_bad = any("无任何恢复证据" in f for f in rn.failures)
    ok &= net_bad
    print(f"   {'✅' if net_bad else '❌'} 网络恢复时序：错误在两次成功之后 ⇒ 判未恢复")

    net_log_ok = net_log + "I (8000) MQTT: 已连上 broker\n"
    rn2 = analyse_from_text(net_log_ok, expect_sha="710b9bb5a", min_duration_ms=0)
    net_good = not any("无任何恢复证据" in f for f in rn2.failures)
    ok &= net_good
    print(f"   {'✅' if net_good else '❌'} 网络恢复时序：错误之后再次连上 ⇒ 不判失败")

    # 严格缺项检查：只有一行普通日志（无身份/diag/堆/栈/心跳、未给 --expect-sha）
    # ⇒ 严格模式必须判失败（防止"缺数据仍全绿"）。
    missing = "I (1000) MAIN: hello\n"
    rm = _analyse_text(missing, expect_sha=None)
    mj = "\n".join(rm.failures)
    strict_keys = [
        ("严格模式缺 --expect-sha", "严格验收模式必须提供 --expect-sha"),
        ("严格模式缺 ELF SHA", "未见 `ELF file SHA256`"),
        ("严格模式缺 diag", "diag 采样点不足"),
        ("严格模式缺堆", "未解析到堆水位行"),
        ("严格模式缺栈", "未解析到栈水位行"),
        ("严格模式缺心跳", "心跳行不足"),
    ]
    print()
    print("严格模式缺项核对（缺任何必要数据不得 PASS）:")
    for name, key in strict_keys:
        hit = key in mj
        ok &= hit
        print(f"   {'✅' if hit else '❌'} {name:20s} 关键字 {key!r}")

    # --legacy 永不出 PASS（第十次审计 P2-1）：无失败项也只输出「趋势参考」
    rml = _analyse_text(missing, expect_sha=None, strict=False)
    outml = render(rml, None)
    legacy_ok = ("非正式验收结果" in outml) and ("全部判据通过" not in outml)
    ok &= legacy_ok
    print(f"   {'✅' if legacy_ok else '❌'} --legacy 无失败项 ⇒ 只出「趋势参考」，不出 PASS")

    print()
    print(f"判据不通过清单共 {len(r.failures)} 项:")
    for f in r.failures:
        print(f"   - {f}")
    print()
    print("=" * 78)
    print("✅ 自检通过：所有注入缺陷均被报出，且无假阳性" if ok else "❌ 自检失败：检查器存在漏报或误报")
    print("=" * 78)
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(
        description="长跑日志只读判据检查器（不写文件、不碰串口）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="退出码：0=严格模式全通过，1=有判据不通过，2=用法/文件错误，"
               "3=legacy 趋势参考（非验收通过）",
    )
    ap.add_argument("--log", default=DEFAULT_LOG, help=f"日志路径（默认 {DEFAULT_LOG}）")
    ap.add_argument("--expect-sha", default=None,
                    help="期望的固件 ELF SHA256 前缀（长跑期间固件必须冻结）")
    ap.add_argument("--json", action="store_true", help="输出 JSON（机器可读）")
    ap.add_argument("--selftest", action="store_true",
                    help="跑内置故障注入自检（证明检查器会报错，而非恒绿灯）")
    ap.add_argument("--exclude-mark", action="append", default=[], metavar="TEXT",
                    help="含该文本的行不参与 E/W 与崩溃判据（可重复）；"
                         "注入短测用 `--exclude-mark DRILL`")
    ap.add_argument("--expect-overwritten", action="store_true",
                    help="注入短测场景：把「errlog 被覆盖 == 0」由失败降级为说明"
                         "（环被灌满正是要验证的路径）")
    ap.add_argument("--expect-drain", action="store_true",
                    help="注入短测场景：要求「errlog 待上报」末值为 0（排空判据）")
    ap.add_argument("--legacy", action="store_true",
                    help="历史宽松模式：不强制 --expect-sha、缺少关键观测仅提示"
                         "（兼容旧短测日志；**永不输出 PASS、退出码恒为 3**，"
                         "验收必须用默认严格模式）")
    ap.add_argument("--min-duration-hours", type=float,
                    default=MIN_DURATION_HOURS_DEFAULT,
                    help=f"严格模式的最低有效时长（小时，稳态采样跨度）；"
                         f"0 = 关闭时长判据（自检/短测用）。默认 "
                         f"{MIN_DURATION_HOURS_DEFAULT}")
    args = ap.parse_args()

    if args.selftest:
        return selftest()

    path = pathlib.Path(args.log)
    if not path.exists():
        print(f"错误：日志文件不存在 {path}", file=sys.stderr)
        return 2
    try:
        r = analyse(path, args.expect_sha, args.exclude_mark,
                    args.expect_overwritten, args.expect_drain,
                    strict=not args.legacy,
                    min_duration_ms=int(args.min_duration_hours * 3_600_000)
                    if not args.legacy else 0)
    except OSError as e:
        print(f"错误：读取失败 {e}", file=sys.stderr)
        return 2

    if args.json:
        payload = {
            "log": r.log, "total_bytes": r.total_bytes, "total_lines": r.total_lines,
            "last_ts_ms": r.last_ts_ms, "fw_sha": r.fw_sha,
            "strict": r.strict, "fw_sha_ok": r.fw_sha_ok,
            "boot_ts_ms": r.boot_ts_ms, "steady_duration_ms": r.steady_duration_ms,
            "w_whitelisted_n": r.w_whitelisted_n, "w_unknown_n": r.w_unknown_n,
            "rst_abnormal": r.rst_abnormal,
            "e_count": r.e_count, "w_count": r.w_count, "w_lines": r.w_lines,
            "crashes": r.crashes, "diag": {
                "n": r.diag_n, "span_ms": r.diag_span_ms, "avg_ms": round(r.diag_avg_ms, 1),
                "equiv_hz": round(r.diag_equiv_hz, 3), "max_ms": r.diag_max_ms,
                "gaps": r.diag_gaps, "share_2x": round(r.diag_2x_share, 4),
            },
            "heap": {
                "rows": r.heap_rows_n,
                "int_first_k": r.heap_int_first_k, "int_last_k": r.heap_int_last_k,
                "int_block_first_k": r.heap_int_block_first_k,
                "int_block_last_k": r.heap_int_block_last_k,
                "int_block_min_k": r.heap_int_block_min_k,
                "int_min_ever_first_b": r.heap_int_min_ever_b,
                "int_min_ever_last_b": r.heap_int_min_ever_last_b,
                "int_block_min_ever_first_b": r.heap_int_block_min_ever_first_b,
                "int_block_min_ever_last_b": r.heap_int_block_min_ever_last_b,
                "psram_first_k": r.psram_first_k, "psram_last_k": r.psram_last_k,
                "psram_largest_first_k": r.psram_largest_first_k,
                "psram_largest_last_k": r.psram_largest_last_k,
                "psram_largest_min_k": r.psram_largest_min_k,
                "floors_k": {"int_block": INT_HEAP_BLOCK_FLOOR_K,
                             "psram_largest": PSRAM_LARGEST_FLOOR_K},
            },
            "stacks": r.stacks, "stack_rows": r.stack_rows_n,
            "stack_floors_b": STACK_FLOORS_B,
            "hb_rows": r.hb_rows_n,
            "hb_rates": {k: round(v, 4) for k, v in r.hb_rates.items()},
            "concurrency": {
                "samples": r.conc_samples,
                "loop_gap_plain_max_ms": r.conc_gap_plain_max_ms,
                "loop_gap_report_max_ms": r.conc_gap_report_max_ms,
                "lock_max_us": r.conc_lock_max_us,
                "lock_worst_us": r.conc_lock_worst_us,
                "lock_timeouts": r.conc_lock_timeouts,
            },
            "mqtt": {"last": r.mqtt_last, "samples": r.mqtt_samples,
                     "connected_ever": r.mqtt_connected_ever,
                     "inflight_max": r.mqtt_inflight_max},
            "errlog": r.errlog_last,
            "errlog_extra": {
                "written_max": r.errlog_written_max,
                "pending_first": r.errlog_pending_first,
                "pending_max": r.errlog_pending_max,
                "dump_rows": r.errlog_dump_rows,
                "drill_rows": r.errlog_drill_rows,
                "excluded_lines": r.excluded_lines,
            },
            "failures": r.failures, "notes": r.notes,
        }
        print(json.dumps(payload, ensure_ascii=False, indent=2))
    else:
        print(render(r, args.expect_sha))

    # 退出码（第十次审计 P2-1）：legacy **永不**代表验收成功
    #   0 = 严格模式全部判据通过
    #   1 = 有判据不通过（严格或 legacy 均可能）
    #   2 = 用法 / 文件错误
    #   3 = legacy 趋势参考完成（**不是**验收通过，自动化脚本不得当 PASS 处理）
    if not r.strict:
        return 3
    return 1 if r.failures else 0


if __name__ == "__main__":
    sys.exit(main())

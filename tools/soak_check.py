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
    0 = 严格模式正式验收全部判据通过（含 >= --min-duration-hours 有效时长、单一连续启动周期）
    1 = 有判据不通过（明细见输出）
    2 = 用法 / 文件错误（含 --expect-sha 前缀非法、--min-duration-hours 非法）
    3 = --legacy 趋势参考完成（**不是**验收通过；自动化脚本不得当 PASS 处理）
    4 = 短测模式判据通过（--min-duration-hours 0 **关闭了时长判据**；非正式 24 h 验收）

判据来源与阈值
==============
| 判据                     | 阈值                                   | 依据 |
|--------------------------|----------------------------------------|------|
| 固件身份                 | **严格模式必须提供** `--expect-sha`；去 `0x` 后须为 8–64 位十六进制（拒绝空前缀）；日志 `ELF file SHA256` 行须为合法格式（设备侧 `<9 或 15 位 Hex>...` 截断前缀，或完整 64 位 Hex），且与期望前缀匹配 | stability-acceptance §2/§6 |
| 单一连续启动周期         | 严格模式：仅 1 条 `ELF file SHA256` 启动记录、`rst:0x…` 至多 1 条（0 条为 USB 控制台就绪窗口的已知采集边界，须显式留痕且不得出现缺原因的畸形行）、稳态 DIAG 时间戳严格单调递增 | stability-acceptance §5 / ringlog.h §复位窗口 |
| 有效时长                 | 稳态采样跨度 >= `--min-duration-hours`（默认 24 h，须有限且 0 <= h <= 87600；0=短测模式，非正式验收；负数/NaN/Inf/超大＝用法错误；正数向上取整到毫秒） | stability-acceptance §5 P1 |
| 引导完成标记             | 严格模式必须存在「引导完成」行（否则稳态基线无法界定，判失败） | stability-acceptance §6 |
| E 级日志                 | 项目自身 TAG == 0；上游网络组件 E 按**组件类**分别要求最后一次错误之后出现**对应层**恢复证据（IP / MQTT / SNTP / HTTP），不得借用更早成功或跨层顶替；无可靠恢复证据的组件判「未验证」即失败 | robustness §P0-1 第 1 条 |
| W 级日志                 | 白名单（启动期固有 + LORA 探针 ARQ 预期）之外 == 0；不整 TAG 豁免；白名单内 LORA ARQ 持续异常单独统计并显著提示 | stability-acceptance §5 |
| 崩溃迹象                 | Guru/abort/assert/Backtrace/panic(真崩溃)/WDT/Prohibited 全 0；`rst:0xN (REASON)` 按 ESP32-S3 ROM 显式正常/异常原因表分类，未知原因在严格模式判失败 | 同上第 2 条 |
| diag 行                | 严格模式：**引导完成后**采样 >= 2 且最大间隔 <= 3000 ms、末尾不得中断 > 3000 ms | stability-acceptance §6 |
| 任务栈余量（按任务）     | wifi>=1536 / sensor>=4096 / usb>=1536 / app_main>=1536 B；未列名任务 >=512 B；缺失＝失败（严格）；启动期峰值单独留痕不混入稳态判据 | stability-acceptance §6 |
| 内部堆最大空闲块         | >= 31K(31744 B) 且不下降；历史最低最大块不低于 31744 B | stability-acceptance §6 |
| 内部堆「历史最低」       | 严格模式不得继续下探（末值 < 首值即失败） | stability-acceptance §6 |
| PSRAM 最大空闲块         | >= 7200K 且相对引导完成后基线不下降（排除启动期分配瞬态） | stability-acceptance §6 |
| 堆/栈/心跳采样数         | 严格模式各 >= 2；**四路必查心跳首/末及每条有效采样行字段均完整且计数全部增长**（attitude 频率 >=5 Hz） | stability-acceptance §6 |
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
  LORA 的真故障——帧写出失败/UART 异常/自检 FAIL——不在白名单内）。白名单内的 LORA ARQ
  重传/未确认/回退广播另做**持续异常统计**（见报告 `LORA ARQ 统计`），持续异常会给出显著
  「LoRa 探针链路持续异常」提示，但不阻塞整机验收。
- **服务器侧订阅**不在本工具范围内（本工具只看设备侧串口日志）。
  错误主题 `retain=0` ⇒ 服务器无订阅者时内容只在串口侧留痕，见 robustness §七·三。
"""

from __future__ import annotations

import argparse
import json
import math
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
MAX_DURATION_HOURS = 87600.0  # 10 年上限：防 1e308 * 3_600_000 溢出为 inf
SHA_PREFIX_RE = re.compile(r"^[0-9a-fA-F]{8,64}$")  # 去 0x 后必须 8..64 位十六进制
# 设备侧 `app_init` 的 ELF file SHA256 行**天生是截断前缀**（ESP-IDF
# components/esp_app_format/esp_app_desc.c:147 打印 `%s...`）：本机实测为
# 9 位 Hex + `...`（如 `b1d8bcfda...`），IDF v6.1 源码 buf[17] 对应 15 位 Hex + `...`。
# 完整 64 位只会出现在 panic 打印或构建/镜像工具输出里。
# 🔴 第十二次审计 P2-1：不能要求设备启动行恰好 64 位（那会让所有真实日志失效），
#    但必须校验**格式合法性**，拒绝 41/63/65 位、无省略号的短截断等畸形行。
SHA_MARKER = "ELF file SHA256:"
SHA_LINE_RE = re.compile(r"ELF file SHA256:\s*([0-9a-fA-F]+)(\.\.\.)?\s*$")
SHA_TRUNC_HEX_LENS = frozenset({9, 15})  # 本机实测 9 位；IDF v6.1 buf[17] 为 15 位
REQ_HB_FIELDS = ("hb_sensor_attitude", "hb_env_aht20",
                 "hb_env_bmp280", "hb_wifi_link")
# LORA 探针 ARQ 白名单告警的持续异常阈值（第十一次审计 P3-2）：
# 偶发重传/未确认属预期；持续异常只在报告中显著提示，不阻塞整机验收（可选模块）。
LORA_ARQ_WARN_LIMIT = 50          # 单类 ARQ 告警累计上限
LORA_ARQ_STREAK_LIMIT = 20        # 最长连续 ARQ 告警行数上限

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

# ── 复位原因显式分类表（2026-12-30 第十一次审计 P2-4）────────────────────────
# 依据 ESP-IDF v6.1 `components/esp_rom/esp32s3/include/esp32s3/rom/rtc.h`
# 的 `RESET_REASON` 枚举逐一归类，**不再用关键词子串猜测**：
#   · 正常/预期：初次上电、软件复位（含崩溃后 esp_restart 的 RTC_SW_CPU_RESET）、
#     深度睡眠唤醒、USB-UART/USB-JTAG 芯片复位（烧录/冷启动抓日志会触发）。
#   · 异常：所有 WDT、欠压、时钟/电源毛刺、eFuse CRC、入侵检测复位。
#   · 未列名：严格模式判失败（避免新原因名静默漏报）。
# ⚠️ 长跑期间**任何第二次启动**都独立判失败（P2-3），不靠复位原因判断是否重启。
RST_REASON_RE = re.compile(r"rst:0x([0-9a-fA-F]+)\s*\(\s*([A-Za-z_0-9]+)\s*\)")
# 第十二次审计 P2-2：缺括号原因名的 `rst:0xN` 同样是一次启动边界证据，
# 必须被捕获为「格式不完整」，不得因为不匹配 RST_REASON_RE 而静默漏过。
RST_BARE_RE = re.compile(r"rst:0[xX][0-9a-fA-F]+\b")
RST_NORMAL_REASONS = frozenset({
    "NO_MEAN", "POWERON_RESET", "RTC_SW_SYS_RESET", "DEEPSLEEP_RESET",
    "RTC_SW_CPU_RESET", "USB_UART_CHIP_RESET", "USB_JTAG_CHIP_RESET",
})
RST_ABNORMAL_REASONS = frozenset({
    "TG0WDT_SYS_RESET", "TG1WDT_SYS_RESET", "RTCWDT_SYS_RESET",
    "INTRUSION_RESET", "TG0WDT_CPU_RESET", "RTCWDT_CPU_RESET",
    "RTCWDT_BROWN_OUT_RESET", "RTCWDT_RTC_RESET", "TG1WDT_CPU_RESET",
    "SUPER_WDT_RESET", "GLITCH_RTC_RESET", "EFUSE_RESET",
    "POWER_GLITCH_RESET",
})
# LORA 白名单 ARQ 告警分类正则（用于持续异常统计，不改变"豁免"语义）
LORA_RETRANS_RE = re.compile(r"LORA: .*重传 #")
LORA_UNACKED_RE = re.compile(r"LORA: .*未确认（")
LORA_FALLBACK_RE = re.compile(r"LORA: .*定向连续 3 帧失败")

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
# 恢复证据必须**按错误组件分层匹配**（第十一次审计 P2-5）：
# Wi-Fi 重获 IP 不能证明 MQTT Broker 已恢复；MQTT 重连也不能替代 Wi-Fi 链路证据。
# 第十二次审计 P2-3：按「恢复证据类型」而非宽松的 generic 分组：
#   · ip   (wifi / esp_netif / lwip) —— lwIP 是最底层 IP 栈，重获 IP 即 IP 路径恢复；
#   · mqtt (mqtt_client / esp-tls / transport*) —— Broker 重连或 DIAG 连接=1；
#   · sntp (sntp / esp_sntp) —— 必须见 `TIME: 时间同步成功`，MQTT 重连不能顶替；
#   · http (esp_http_client) —— 本项目无 HTTP 成功埋点 ⇒ 无可靠恢复证据，
#     一旦出现该组 E 级即判「未验证」失败，绝不借用 MQTT 重连。
NET_WIFI_TAGS = {"wifi", "esp_netif", "lwip"}
NET_MQTT_TAGS = {"mqtt_client", "esp-tls", "transport_base",
                 "transport", "esp_transport"}
NET_SNTP_TAGS = {"sntp", "esp_sntp"}
NET_HTTP_TAGS = {"esp_http_client"}
NET_GROUP_ORDER = ("wifi", "mqtt", "sntp", "http")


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
    w_lora_retrans: int = 0           # 白名单内 LORA ARQ 重传次数
    w_lora_unacked: int = 0           # 白名单内 LORA ARQ 未确认次数
    w_lora_fallback: int = 0          # 白名单内 LORA 回退广播次数
    w_lora_streak_max: int = 0        # 最长连续 LORA ARQ 告警行数
    lora_abnormal: str = ""           # 非空 = 报告中显著的 LoRa 链路异常结论
    rst_abnormal: list[str] = field(default_factory=list)  # 异常复位原因行
    rst_unknown: list[str] = field(default_factory=list)   # 未归类复位原因行
    boot_records: list[str] = field(default_factory=list)  # ELF SHA 启动记录（合法格式）
    sha_malformed: list[str] = field(default_factory=list)  # 格式非法的 ELF SHA 行
    sha_formats: list[str] = field(default_factory=list)    # 合法身份行格式说明
    rst_records: list[str] = field(default_factory=list)   # 完整 rst:0xN (REASON) 记录
    rst_malformed: list[str] = field(default_factory=list)  # 缺原因名的 rst:0xN 行
    diag_non_monotonic: list[tuple[int, int]] = field(default_factory=list)
    net_group_e_count: dict[str, int] = field(default_factory=dict)
    net_group_recovered: dict[str, int] = field(default_factory=dict)
    short_test: bool = False          # 严格模式但 --min-duration-hours 0（关闭时长判据）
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


def _normalize_sha_prefix(raw: object) -> str:
    """校验 --expect-sha：去 0x 后必须是 8..64 位十六进制，拒绝空前缀/非法字符。

    第十一次审计 P2-1：`--expect-sha 0x` 去前缀后得到 `""`，
    Python 的 `str.startswith("")` 恒真 ⇒ 身份校验形同虚设。
    """
    if raw is None:
        raise ValueError("--expect-sha 不能为空")
    pfx = str(raw).strip().lower()
    if pfx.startswith("0x"):
        pfx = pfx[2:]
    if not SHA_PREFIX_RE.fullmatch(pfx):
        raise ValueError(
            f"--expect-sha 非法：{raw!r}（去 0x 后须为 8–64 位十六进制）")
    return pfx


def _parse_duration_hours(raw: str) -> float:
    """校验 --min-duration-hours：有限非负数且 <= MAX_DURATION_HOURS；0=短测模式。

    第十一次审计 P2-2：负数可绕过 `if min_duration_ms > 0`；nan/inf 转 int 会抛异常。
    第十二次审计 P3：`1e308` 虽是有限浮点数，乘 3_600_000 后溢出为 inf ⇒ 显式上限。
    """
    try:
        v = float(raw)
    except (TypeError, ValueError) as e:
        raise argparse.ArgumentTypeError(
            f"--min-duration-hours 非法：{raw!r}（须为有限非负数，<= {MAX_DURATION_HOURS:g} h）"
        ) from e
    if not math.isfinite(v) or v < 0 or v > MAX_DURATION_HOURS:
        raise argparse.ArgumentTypeError(
            f"--min-duration-hours 非法：{raw!r}（须为 0..{MAX_DURATION_HOURS:g} h 的有限数；"
            "0=短测模式）")
    return v


def _hours_to_ms(hours: float) -> int:
    """小时 → 毫秒；正数向上取整，避免 1e-10 h 这种极小正数被截成 0 误入短测模式。"""
    if hours == 0:
        return 0
    ms = hours * 3_600_000.0
    if not math.isfinite(ms):
        raise ValueError(f"--min-duration-hours 超出可表示范围：{hours!r}")
    return max(1, math.ceil(ms))


def _net_group_of(tag: str | None) -> str | None:
    if tag in NET_WIFI_TAGS:
        return "wifi"
    if tag in NET_MQTT_TAGS:
        return "mqtt"
    if tag in NET_SNTP_TAGS:
        return "sntp"
    if tag in NET_HTTP_TAGS:
        return "http"
    return None


def _sha_of_boot_line(line: str) -> tuple[str, str] | None:
    """解析设备启动行的 ELF file SHA256 声明，返回 `(hex前缀, 格式说明)`。

    只接受三种合法形态（严格模式外也用于记数）：
      · `<9 位 Hex>...`（本机 ESP32-S3 实测）
      · `<15 位 Hex>...`（IDF v6.1 esp_app_desc.c buf[17]）
      · `<64 位 Hex>`（完整 SHA，panic 或构建工具输出）
    其余（8/41/63/65 位、无省略号的短截断、尾部杂字符）返回原始 hex + "非法格式"
    由调用方判失败，防止串口撕裂/伪造的半截身份被当成有效固件。
    """
    m = SHA_LINE_RE.search(line)
    if not m:
        # 第十三次审计 P3-1：出现声明但连正则都匹配不上（尾部垃圾/截断到空/
        # 非 Hex 字符等严重损坏）必须记为格式异常，不能当作「没有声明」静默漏过。
        if SHA_MARKER in line:
            return "", "非法格式"
        return None
    hx, dots = m.group(1), bool(m.group(2))
    if dots and len(hx) in SHA_TRUNC_HEX_LENS:
        return hx, f"设备侧截断前缀 {len(hx)} 位 Hex + '...'"
    if not dots and len(hx) == 64:
        return hx, "完整 64 位 Hex"
    return hx, "非法格式"


def analyse(path: pathlib.Path, expect_sha: str | None,
            exclude_marks: list[str] | None = None,
            expect_overwritten: bool = False,
            expect_drain: bool = False,
            strict: bool = True,
            min_duration_ms: int = 0) -> Report:
    if min_duration_ms < 0:
        raise ValueError("--min-duration-hours 不得为负数")
    sha_pfx = _normalize_sha_prefix(expect_sha) if expect_sha is not None else None
    lines, nbytes, nuls = _read_lines(path)
    r = Report(log=str(path), total_bytes=nbytes, total_lines=len(lines), nul_bytes=nuls,
               strict=strict, short_test=(strict and min_duration_ms == 0))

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
    if strict and not r.boot_ts_ms:
        r.failures.append(
            "缺少「引导完成」标记（严格验收要求稳态基线自引导完成起算，不得退回全量样本）")

    # ── 1. 固件身份 + 单一连续启动周期（第十一/十二次审计 P2-1 / P2-2 / P2-3）────
    for l in lines:
        sha = _sha_of_boot_line(l)
        if sha is not None:
            hx, fmt = sha
            if fmt == "非法格式":
                r.sha_malformed.append(l.strip()[:160])
            else:
                r.boot_records.append(hx)
                r.sha_formats.append(fmt)
                if not r.fw_sha:
                    r.fw_sha = hx
        if RST_REASON_RE.search(l):
            r.rst_records.append(l.strip()[:160])
        elif RST_BARE_RE.search(l):
            r.rst_malformed.append(l.strip()[:160])
    if r.sha_malformed:
        msg = (f"`ELF file SHA256` 行格式非法 {len(r.sha_malformed)} 条"
               f"（设备侧合法形态为 9 或 15 位 Hex + '...'，或完整 64 位 Hex）："
               f"{r.sha_malformed[:2]}")
        if strict:
            r.failures.append(msg + "（身份数据被截断/破坏，不得判 PASS）")
        else:
            r.notes.append(msg)
    if not r.fw_sha:
        msg = "日志中未见合法的 `ELF file SHA256`（采集起点晚于引导打印？）"
        if strict:
            r.failures.append("日志中未见 `ELF file SHA256`（严格验收要求可追溯固件身份）")
        else:
            r.notes.append(msg)
    if sha_pfx is not None:
        r.fw_sha_ok = bool(r.fw_sha) and r.fw_sha.lower().startswith(sha_pfx)
        if not r.fw_sha_ok:
            r.failures.append(
                f"固件身份不符：日志 {r.fw_sha or '(未找到)'} vs 期望前缀 {expect_sha}"
            )
    elif strict:
        r.fw_sha_ok = False
        r.failures.append("严格验收模式必须提供 --expect-sha（固件身份未校验，不得判 PASS）")
    if strict:
        if len(r.boot_records) > 1:
            r.failures.append(
                f"日志含 {len(r.boot_records)} 条 `ELF file SHA256` 启动记录"
                "（多次启动拼接 ⇒ 非单次连续长跑，不得以累计跨度量 24 h）")
        if r.rst_malformed:
            r.failures.append(
                f"复位记录格式不完整 {len(r.rst_malformed)} 条"
                f"（有 `rst:0x…` 但缺少 `(REASON)` 原因名）：{r.rst_malformed[:2]}")
        if len(r.rst_records) > 1:
            r.failures.append(
                f"日志含 {len(r.rst_records)} 条 `rst:0x…` 启动记录"
                "（长跑期间发生复位/重启 ⇒ 非单次连续长跑）")
        elif not r.rst_records and not r.rst_malformed:
            # 🔴 不因 0 条 rst 判失败：main/ringlog.h:17-20 已实测 USB-serial-JTAG
            # 复位后约 300 ms 控制台未就绪，启动横幅 `rst:0x...` 在采集侧不可见
            # （真实证据：log_stability_run2.txt 无 rst 行）。但必须显式留痕，
            # 启动边界完整性改由「1 条 ELF SHA + 引导完成 + DIAG 单调性」保证。
            r.notes.append(
                "ℹ️ 未采集到 `rst:0x…` 启动横幅：USB-serial-JTAG 复位后约 300 ms "
                "控制台未就绪（ringlog.h §复位窗口已实测），属已知采集边界；"
                "启动边界由唯一 ELF SHA +「引导完成」+ DIAG 单调性共同保证")

    # ── 2. E / W 级（E 按 TAG 分层 + 按组件类匹配恢复证据；W 白名单 + LORA 持续统计）─
    r.mqtt_connects = sum(1 for l in lines if "MQTT: 已连上 broker" in l)
    r.mqtt_disconnects = sum(1 for l in lines if "MQTT: 与 broker 断开" in l)
    # 第十一次审计 P2-5：按组件类分别记录最后一次错误时刻，恢复证据不得跨层顶替
    last_net_err_ts_by_group: dict[str, int] = {}
    lora_arq_streak = 0
    for l in lines:
        s = l.strip()
        m = LOG_TS_RE.match(s)
        if not m:
            continue
        lvl = m.group(1)
        t = int(m.group(2))
        tag = None
        if lvl in ("E", "W"):
            tm = LOG_TAG_RE.match(s)
            tag = tm.group(1) if tm else "?"
        is_lora_arq = False
        if lvl == "E":
            r.e_count += 1
            r.e_by_tag[tag] = r.e_by_tag.get(tag, 0) + 1
            grp = _net_group_of(tag)
            if grp:
                r.e_network.append(s[:200])
                r.net_group_e_count[grp] = r.net_group_e_count.get(grp, 0) + 1
                last_net_err_ts_by_group[grp] = max(
                    last_net_err_ts_by_group.get(grp, 0), t)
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
                if LORA_RETRANS_RE.search(s):
                    r.w_lora_retrans += 1
                    is_lora_arq = True
                elif LORA_UNACKED_RE.search(s):
                    r.w_lora_unacked += 1
                    is_lora_arq = True
                elif LORA_FALLBACK_RE.search(s):
                    r.w_lora_fallback += 1
                    is_lora_arq = True
            else:
                r.w_unknown_n += 1
                if len(r.w_unknown_lines) < 20:
                    r.w_unknown_lines.append(s[:200])
        if is_lora_arq:
            lora_arq_streak += 1
            r.w_lora_streak_max = max(r.w_lora_streak_max, lora_arq_streak)
        else:
            lora_arq_streak = 0
        r.last_ts_ms = max(r.last_ts_ms, t)

    # 分层恢复证据事件（独立小扫描，与 E/W 循环解耦；第十二次审计 P2-3 细分四组）
    # 🔴 MQTT 重连不得顶替 SNTP 同步成功，也不得顶替 HTTP 请求成功。
    wifi_recover_events: list[int] = []
    mqtt_recover_events: list[int] = []
    sntp_recover_events: list[int] = []
    for l in lines:
        s = l.strip()
        tm = re.search(r"\((\d+)\)", s)
        if not tm:
            continue
        t = int(tm.group(1))
        if "已连接，IP" in s:
            wifi_recover_events.append(t)
        if "MQTT: 已连上 broker" in s:
            mqtt_recover_events.append(t)
        elif (m := re.search(r"DIAG: mqtt: (.+)$", s)) and \
                _kv_ints(m.group(1)).get("连接", 0) == 1:
            mqtt_recover_events.append(t)
        if "TIME: 时间同步成功" in s:
            sntp_recover_events.append(t)

    if r.e_own > 0:
        r.failures.append(f"项目自身 TAG 的 E 级日志 {r.e_own} 条（判据 = 0）")
    if r.w_unknown_n > 0:
        r.failures.append(
            f"未经白名单的 W 级告警 {r.w_unknown_n} 条（判据 = 0；"
            f"固有/探针预期告警已列入 W_WHITELIST_PATTERNS）")
    group_evidence = {
        "wifi": (wifi_recover_events, "`已连接，IP`（IP 层重获 IP，含 lwIP 路径）"),
        "mqtt": (mqtt_recover_events, "`MQTT: 已连上 broker` / `DIAG: mqtt 连接=1`"),
        "sntp": (sntp_recover_events, "`TIME: 时间同步成功`（NTP 明确同步成功）"),
        "http": ([], "无可靠 HTTP 成功证据（本项目未启用 esp_http_client，判未验证）"),
    }
    for grp in NET_GROUP_ORDER:
        # 第十三次审计 P3-2：设备日志时间戳允许从 0 开始；用 `in` 判存在性，
        # 否则 `E (0)` 的错误会被 `if not last_err` 当作「没有错误」跳过。
        if grp not in last_net_err_ts_by_group:
            continue
        last_err = last_net_err_ts_by_group[grp]
        events, need = group_evidence[grp]
        recovered_after = [t for t in events if t > last_err]
        if recovered_after:
            r.net_group_recovered[grp] = max(recovered_after)
            r.notes.append(
                f"ℹ️ 上游网络组件 [{grp}] E 级 {r.net_group_e_count[grp]} 条，"
                f"最后一次错误 t={last_err} ms **之后** t={max(recovered_after)} ms "
                f"再见对应层恢复证据（{need}）⇒ 该层自愈")
        else:
            r.failures.append(
                f"上游网络组件 [{grp}] E 级 {r.net_group_e_count[grp]} 条，但最后一次"
                f"错误 t={last_err} ms 之后**无任何恢复证据**"
                f"（需要 {need}）⇒ 该层未恢复/未验证")
    lora_total = r.w_lora_retrans + r.w_lora_unacked + r.w_lora_fallback
    if (lora_total >= LORA_ARQ_WARN_LIMIT or
            r.w_lora_streak_max >= LORA_ARQ_STREAK_LIMIT or
            r.w_lora_fallback >= 3):
        r.lora_abnormal = (
            f"⚠️ LoRa 探针链路持续异常：白名单内 ARQ 告警 {lora_total} 条"
            f"（重传 {r.w_lora_retrans} / 未确认 {r.w_lora_unacked} / "
            f"回退广播 {r.w_lora_fallback}），最长连续 {r.w_lora_streak_max} 行"
            "；属可选模块链路异常，不阻塞整机验收，但需人工检查天线/对端")
        r.notes.append(r.lora_abnormal)

    # ── 3. 崩溃迹象（必须用带上下文的模式，不能用裸 ping 'panic'）─────────────
    for name, pat in CRASH_PATTERNS:
        rx = re.compile(pat)
        n = sum(1 for l in lines if rx.search(l))
        r.crashes[name] = n
        if n:
            r.failures.append(f"崩溃迹象「{name}」命中 {n} 次")

    # 复位原因显式表分类（第十一次审计 P2-4：对照 IDF 6.1 ESP32-S3 rom/rtc.h）
    for l in lines:
        m = RST_REASON_RE.search(l)
        if not m:
            continue
        code, reason = m.group(1).lower(), m.group(2)
        if reason in RST_ABNORMAL_REASONS:
            r.rst_abnormal.append(l.strip()[:160])
        elif reason not in RST_NORMAL_REASONS:
            r.rst_unknown.append(l.strip()[:160])
    if r.rst_abnormal:
        r.failures.append(
            f"异常复位原因 {len(r.rst_abnormal)} 次（rst:0x… ∈ "
            f"RST_ABNORMAL_REASONS）：{r.rst_abnormal[:3]}")
    if r.rst_unknown:
        msg = (f"未归类的复位原因 {len(r.rst_unknown)} 次"
               f"（不在 ESP32-S3 ROM 正常/异常表里）：{r.rst_unknown[:3]}")
        if strict:
            r.failures.append(msg + "（严格验收不得静默放行未知原因）")
        else:
            r.notes.append(msg)

    # ── 4. diag 行节奏（主循环存活判据；稳态基线自「引导完成」起算）────────────
    ts_all = [int(m.group(1)) for l in lines
              if (m := re.match(r"\s*I \((\d+)\) DIAG: 栈余量", l))]
    if r.boot_ts_ms:
        ts = [t for t in ts_all if t >= r.boot_ts_ms]
        r.diag_boot_rows_n = len(ts_all) - len(ts)
    else:
        ts = ts_all
        r.notes.append("未见「引导完成」行 ⇒ diag 基线无法排除启动期（按全量判）")
    r.diag_n = len(ts)
    r.diag_last_ts_ms = ts[-1] if ts else 0
    if len(ts) >= 2:
        d = [ts[i + 1] - ts[i] for i in range(len(ts) - 1)]
        # 第十一次审计 P2-3：DIAG 时间戳是设备 uptime，重启会回退；负/零间隔
        # 绝不能只当"没超 3000ms"放过 ⇒ 判当前日志非单次连续长跑。
        r.diag_non_monotonic = [(ts[i], d[i]) for i in range(len(d)) if d[i] <= 0]
        if r.diag_non_monotonic:
            r.failures.append(
                f"DIAG 时间戳非严格单调递增 {len(r.diag_non_monotonic)} 处"
                f"（首处 t={r.diag_non_monotonic[0][0]} ms 间隔 "
                f"{r.diag_non_monotonic[0][1]} ms ⇒ 复位/拼接，非单次连续长跑）")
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
        # 🔴 第十二次审计自检发现的假阴性：此前只要 min_duration_ms > 0 就无条件
        #    报「时长不足」，从未比较 r.steady_duration_ms ⇒ 真跑满 24 h 也永远 PASS 不了。
        if min_duration_ms > 0 and r.steady_duration_ms < min_duration_ms:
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
            # 第十一次审计 P2-6：首条、末条以及**每条有效采样行**都必须字段完整，
            # 否则末条缺字段会让 `k in k0 and k in k1` 直接跳过增长判定。
            miss_first = [k for k in REQ_HB_FIELDS if k not in k0]
            miss_last = [k for k in REQ_HB_FIELDS if k not in k1]
            if miss_first:
                r.failures.append(f"首条心跳缺少字段：{'/'.join(miss_first)}")
            if miss_last:
                r.failures.append(f"末条心跳缺少字段：{'/'.join(miss_last)}")
            incomplete = [(t, [k for k in REQ_HB_FIELDS if k not in _kv_ints(s)])
                          for t, s in hb_rows]
            incomplete = [(t, miss) for t, miss in incomplete if miss]
            if incomplete:
                r.failures.append(
                    f"心跳采样行字段不完整 {len(incomplete)}/{len(hb_rows)} 条"
                    f"（首例 t={incomplete[0][0]} ms 缺 "
                    f"{'/'.join(incomplete[0][1])}）")
            # 所有必查心跳源都必须**有增长**，缺一即失败
            # （attitude 停滞=假活；env/wifi 停滞=对应子系统挂死但主循环还活着）
            for k in REQ_HB_FIELDS:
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
    A(f"启动记录  : ELF SHA {len(r.boot_records)} 条"
      f"{f'（格式非法 {len(r.sha_malformed)} 条）' if r.sha_malformed else ''}"
      f" / rst:0x… {len(r.rst_records)} 条"
      f"{f'（格式不完整 {len(r.rst_malformed)} 条）' if r.rst_malformed else ''}"
      f"   {'✅ 单一启动周期' if len(r.boot_records) == 1 and len(r.rst_records) <= 1 and not r.rst_malformed and not r.sha_malformed and not r.diag_non_monotonic else '❌ 启动边界异常/非单一连续运行'}")
    if r.sha_formats:
        A(f"身份行格式: {' / '.join(r.sha_formats)}")
    A("")

    # 固件身份与模式
    mode = ("历史宽松（--legacy）" if not r.strict else
            "短测（--min-duration-hours 0：**时长判据已关闭，非正式 24 h 验收**）"
            if r.short_test else "严格正式验收（身份/观测/时长/连续启动周期均判失败）")
    A(f"验收模式  : {mode}")
    if expect_sha is not None:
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
        A(f"      ↳ 判据：链路 E 允许出现，但**按错误组件分层、最后一次错误之后必须有对应层恢复证据**。"
          f"`已连上 broker` {r.mqtt_connects} 次 / 断连 {r.mqtt_disconnects} 次")
        for grp, n in r.net_group_e_count.items():
            rec = r.net_group_recovered.get(grp)
            A(f"         [{grp:7s}] E={n}  最后错误后对应层恢复="
              f"{'t=' + str(rec) + ' ms ✅' if rec else '无 ❌'}")
    A(f"ℹ️  W 级日志 : 共 {r.w_count} 条"
      f"（白名单内 {r.w_whitelisted_n} / 白名单外 {r.w_unknown_n}"
      f"{' —— ❌ 严格模式判失败' if r.w_unknown_n else ''}）")
    A(f"   LORA ARQ 统计（白名单内）: 重传={r.w_lora_retrans} 未确认={r.w_lora_unacked} "
      f"回退广播={r.w_lora_fallback} 最长连续={r.w_lora_streak_max}")
    if r.lora_abnormal:
        A(f"   {r.lora_abnormal}")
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
    elif r.short_test:
        A("=" * 78)
        A("🧪 短测判据通过（--min-duration-hours 0 已关闭时长判据；"
          "**不得视为 24 h 正式验收通过**）")
        A("=" * 78)
    else:
        A("=" * 78)
        A("✅ 全部判据通过（严格正式验收）")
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
I (900) app_init: ELF file SHA256: deadbeef0...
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
    import subprocess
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

    # 正向对照：稳态时长满足要求时不得再报「时长不足」（防止检查器永远不绿灯）
    rows = []
    for i in range(3702):
        t = 3000 + i * 1000
        rows.append(
            f"I ({t}) DIAG: 栈余量[wifi:2000B sensor:5000B usb:2000B app_main:2200B] "
            f"| 堆 int=88K(块31K) psram=7352K(块7296K/块数3) "
            f"| 历史最低 int=76539B 块=31744B\n"
            f"I ({t}) HEARTBEAT: 心跳计数: hb_sensor_attitude={200 + i * 20} "
            f"hb_env_aht20={10 + i // 5} hb_env_bmp280={10 + i // 5} "
            f"hb_wifi_link={3 + i // 10}\n")
    long_clean = ("I (400) boot: rst:0x1 (POWERON_RESET) 正常上电\n"
                  "I (900) app_init: ELF file SHA256: 710b9bb5a...\n"
                  "I (2000) MAIN: 引导完成: 2310 ms（IMU 100% / WiFi+授时 100%）\n"
                  + "".join(rows))
    rl = _analyse_text(long_clean, expect_sha="710b9bb5a", min_duration_ms=3_600_000)
    dur_pass = not any("有效时长" in f for f in rl.failures)
    ok &= dur_pass
    print(f"   {'✅' if dur_pass else '❌'} 最低有效时长：1.03 h 日志要求 1 h ⇒ 不报时长不足")

    # 网络恢复时序：错误发生在**最后一次**连接成功之后 ⇒ 不得借用更早的成功记录
    net_log = (
        "I (100) app_init: ELF file SHA256: 710b9bb5a...\n"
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

    # ══ 第十一次审计新增故障注入（P2-1..P2-6 / P3-1 / P3-2）══════════════════
    print()
    print("第十一次审计新增判据核对:")

    # 干净基线日志（用于正向对照，避免其他缺陷干扰）
    def clean_row(t: int, att: int, aht: int, bmp: int, wifi: int) -> str:
        return (f"I ({t}) DIAG: 栈余量[wifi:2000B sensor:5000B usb:2000B app_main:2200B] "
                f"| 堆 int=88K(块31K) psram=7352K(块7296K/块数3) "
                f"| 历史最低 int=76539B 块=31744B\n"
                f"I ({t}) HEARTBEAT: 心跳计数: hb_sensor_attitude={att} "
                f"hb_env_aht20={aht} hb_env_bmp280={bmp} hb_wifi_link={wifi}\n")

    CLEAN = ("I (400) boot: rst:0x1 (POWERON_RESET) 正常上电\n"
             "I (900) app_init: ELF file SHA256: 710b9bb5a...\n"
             "I (2000) MAIN: 引导完成: 2310 ms（IMU 100% / WiFi+授时 100%）\n"
             + clean_row(3000, 100, 10, 10, 3)
             + clean_row(4000, 120, 11, 11, 4))

    # P2-1：空/短/非法 SHA 前缀必须拒绝；合法前缀通过
    for bad in ("0x", "", "1234", "0xzzzzzzzz", None):
        try:
            _normalize_sha_prefix(bad)
            sha_ok = False
        except ValueError:
            sha_ok = True
        ok &= sha_ok
        print(f"   {'✅' if sha_ok else '❌'} --expect-sha {bad!r} ⇒ 拒绝空/非法前缀")
    sha_good = _normalize_sha_prefix("0xDeAdBeEf") == "deadbeef"
    ok &= sha_good
    print(f"   {'✅' if sha_good else '❌'} --expect-sha 0xDeAdBeEf ⇒ 归一化为 deadbeef")

    # P2-2：负数 / nan / inf 时长参数必须用法错误；0 保留为短测模式且不出正式 PASS
    for bad in ("-1", "nan", "inf", "-inf", "abc"):
        try:
            _parse_duration_hours(bad)
            dur_ok = False
        except argparse.ArgumentTypeError:
            dur_ok = True
        ok &= dur_ok
        print(f"   {'✅' if dur_ok else '❌'} --min-duration-hours {bad} ⇒ 用法错误")
    rs = _analyse_text(CLEAN, expect_sha="710b9bb5a", min_duration_ms=0)
    short_ok = (not rs.failures and rs.short_test and
                "短测判据通过" in render(rs, "710b9bb5a") and
                "全部判据通过（严格正式验收）" not in render(rs, "710b9bb5a"))
    ok &= short_ok
    print(f"   {'✅' if short_ok else '❌'} --min-duration-hours 0 ⇒ 短测模式，非 24h 正式 PASS")

    # P2-3：两次启动拼接 / DIAG 时间戳倒退 ⇒ 判不连续
    # 真实复位后设备 uptime 归零 ⇒ 第二段启动的时间戳会与第一段重叠/回退
    two_boots = (CLEAN +
                 "I (400) boot: rst:0x1 (POWERON_RESET) 第二次上电\n"
                 "I (900) app_init: ELF file SHA256: 710b9bb5a...\n"
                 "I (2000) MAIN: 引导完成: 2310 ms（IMU 100% / WiFi+授时 100%）\n"
                 + clean_row(3000, 100, 10, 10, 3)
                 + clean_row(4000, 120, 11, 11, 4))
    rt = _analyse_text(two_boots, expect_sha="710b9bb5a", min_duration_ms=0)
    boot_ok = ("2 条 `ELF file SHA256` 启动记录" in "\n".join(rt.failures) and
               "2 条 `rst:0x…` 启动记录" in "\n".join(rt.failures) and
               "DIAG 时间戳非严格单调递增" in "\n".join(rt.failures))
    ok &= boot_ok
    print(f"   {'✅' if boot_ok else '❌'} 两次启动拼接日志（ELF SHA + rst + 时间倒退）⇒ 验收失败")
    rollback = ("I (900) app_init: ELF file SHA256: 710b9bb5a...\n"
                "I (2000) MAIN: 引导完成: 2310 ms（IMU 100% / WiFi+授时 100%）\n"
                + clean_row(3000, 100, 10, 10, 3)
                + clean_row(2500, 120, 11, 11, 4))
    rr = _analyse_text(rollback, expect_sha="710b9bb5a", min_duration_ms=0)
    rb_ok = "DIAG 时间戳非严格单调递增" in "\n".join(rr.failures)
    ok &= rb_ok
    print(f"   {'✅' if rb_ok else '❌'} 单次启动内 DIAG 时间戳倒退 ⇒ 验收失败")

    # P2-4：ESP32-S3 ROM 异常复位原因表（含 INTRUSION/下划线/GLITCH/EFUSE）
    for reason in ("INTRUSION_RESET", "RTCWDT_BROWN_OUT_RESET",
                   "GLITCH_RTC_RESET", "POWER_GLITCH_RESET", "EFUSE_RESET"):
        rl = _analyse_text(
            f"I (900) app_init: ELF file SHA256: 710b9bb5a...\n"
            f"I (1000) boot: rst:0x14 ({reason}) 异常复位\n",
            expect_sha="710b9bb5a", min_duration_ms=0)
        hit = any("异常复位原因" in f for f in rl.failures)
        ok &= hit
        print(f"   {'✅' if hit else '❌'} {reason:24s} ⇒ 异常复位")
    ru = _analyse_text(CLEAN.replace("POWERON_RESET", "FUTURE_UNKNOWN_RESET"),
                       expect_sha="710b9bb5a", min_duration_ms=0)
    unk_ok = "未归类的复位原因" in "\n".join(ru.failures)
    ok &= unk_ok
    print(f"   {'✅' if unk_ok else '❌'} 未列名复位原因 ⇒ 严格模式不放行")

    # P2-5：网络恢复证据按组件匹配（Wi-Fi 拿 IP 不能顶替 MQTT 恢复）
    mqtt_err = "E (5000) mqtt_client: No PING_RESP, disconnected\n"
    rn_bad = _analyse_text(CLEAN + mqtt_err + "I (6000) wifi_manager: 已连接，IP: 192.168.1.5\n",
                           expect_sha="710b9bb5a", min_duration_ms=0)
    comp_bad = ("[mqtt]" in "\n".join(rn_bad.failures) and
                "无任何恢复证据" in "\n".join(rn_bad.failures))
    ok &= comp_bad
    print(f"   {'✅' if comp_bad else '❌'} mqtt_client E 后仅重获 IP ⇒ 不判 MQTT 恢复")
    rn_good = _analyse_text(CLEAN + mqtt_err + "I (6000) MQTT: 已连上 broker\n",
                            expect_sha="710b9bb5a", min_duration_ms=0)
    comp_good = not any("[mqtt]" in f for f in rn_good.failures)
    ok &= comp_good
    print(f"   {'✅' if comp_good else '❌'} mqtt_client E 后 Broker 重连 ⇒ 判 MQTT 恢复")

    # P2-6：末条心跳缺字段 / BMP280 停滞
    hb_miss_last = (CLEAN.replace("hb_env_bmp280=11 hb_wifi_link=4", "hb_wifi_link=4"))
    rhl = _analyse_text(hb_miss_last, expect_sha="710b9bb5a", min_duration_ms=0)
    last_ok = "末条心跳缺少字段：hb_env_bmp280" in "\n".join(rhl.failures)
    ok &= last_ok
    print(f"   {'✅' if last_ok else '❌'} 末条心跳缺 BMP280 ⇒ 验收失败")
    hb_stall = CLEAN.replace("hb_env_bmp280=11 hb_wifi_link=4",
                             "hb_env_bmp280=10 hb_wifi_link=4")
    rhs = _analyse_text(hb_stall, expect_sha="710b9bb5a", min_duration_ms=0)
    stall_ok = "hb_env_bmp280 计数无增长" in "\n".join(rhs.failures)
    ok &= stall_ok
    print(f"   {'✅' if stall_ok else '❌'} BMP280 心跳停滞 ⇒ 验收失败")

    # P3-1：缺少「引导完成」标记 ⇒ 严格模式失败
    rnb = _analyse_text(CLEAN.replace(
        "I (2000) MAIN: 引导完成: 2310 ms（IMU 100% / WiFi+授时 100%）\n", ""),
        expect_sha="710b9bb5a", min_duration_ms=0)
    nb_ok = "缺少「引导完成」标记" in "\n".join(rnb.failures)
    ok &= nb_ok
    print(f"   {'✅' if nb_ok else '❌'} 缺少「引导完成」标记 ⇒ 严格模式失败")

    # P3-2：LORA ARQ 白名单告警持续 ⇒ 显著异常提示，但不阻塞整机验收
    lora_many = CLEAN + "".join(
        f"W ({5000 + i}) LORA: R9 S9 SEQ={i} 未确认（重传上限）\n"
        for i in range(LORA_ARQ_WARN_LIMIT))
    rlo = _analyse_text(lora_many, expect_sha="710b9bb5a", min_duration_ms=0)
    lora_ok = (bool(rlo.lora_abnormal) and
               "LoRa 探针链路持续异常" in "\n".join(rlo.notes) and
               not any("未经白名单的 W" in f for f in rlo.failures))
    ok &= lora_ok
    print(f"   {'✅' if lora_ok else '❌'} LORA ARQ 持续告警 ⇒ 显著提示且不阻塞整机验收")

    # ══ 第十二次审计新增判据核对（P2-1 / P2-2 / P2-3 / P3）════════════════════
    print()
    print("第十二次审计新增判据核对:")

    # P2-1：设备侧合法截断 SHA（9/15 位 + '...'）与完整 64 位通过；畸形长度失败
    for label, sha_line, expect in (
        ("设备侧 9 位+...", "710b9bb5a...", "710b9bb5a"),
        ("IDF v6.1 15 位+...", "710b9bb5a123456...", "710b9bb5a"),
        ("完整 64 位 Hex", "710b9bb5a" + "0" * 55, "710b9bb5a"),
    ):
        rs = _analyse_text(CLEAN.replace("710b9bb5a...", sha_line),
                           expect_sha=expect, min_duration_ms=0)
        good = not any("ELF file SHA256" in f or "固件身份" in f for f in rs.failures)
        ok &= good
        print(f"   {'✅' if good else '❌'} ELF SHA {label} ⇒ 身份合法")
    for n in (8, 41, 63, 65):
        bad_sha = "a" * n
        rs = _analyse_text(CLEAN.replace("710b9bb5a...", bad_sha),
                           expect_sha="a" * 8, min_duration_ms=0)
        bad_ok = any("`ELF file SHA256` 行格式非法" in f for f in rs.failures)
        ok &= bad_ok
        print(f"   {'✅' if bad_ok else '❌'} ELF SHA {n} 位无省略号 ⇒ 判格式非法")
    rs = _analyse_text(CLEAN, expect_sha="710b9bb5a" + "0" * 55, min_duration_ms=0)
    long_ok = any("固件身份不符" in f for f in rs.failures)
    ok &= long_ok
    print(f"   {'✅' if long_ok else '❌'} 期望 64 位但日志仅 9 位截断 ⇒ 身份不符，不放行")

    # P2-2：0 条 rst 为已知采集边界（留痕不失败）；缺原因名 / 多条 rst 判失败
    no_rst = CLEAN.replace("I (400) boot: rst:0x1 (POWERON_RESET) 正常上电\n", "")
    rn0 = _analyse_text(no_rst, expect_sha="710b9bb5a", min_duration_ms=0)
    rst0_ok = (not rn0.failures and
               any("未采集到 `rst:0x…` 启动横幅" in n for n in rn0.notes))
    ok &= rst0_ok
    print(f"   {'✅' if rst0_ok else '❌'} 0 条 rst:0x… ⇒ 显式留痕且不误判失败（USB 采集窗口）")
    bare_rst = CLEAN.replace("rst:0x1 (POWERON_RESET)", "rst:0x1")
    rbm = _analyse_text(bare_rst, expect_sha="710b9bb5a", min_duration_ms=0)
    bare_ok = any("复位记录格式不完整" in f for f in rbm.failures)
    ok &= bare_ok
    print(f"   {'✅' if bare_ok else '❌'} 裸 `rst:0x1`（缺原因名）⇒ 验收失败")
    two_rst = CLEAN + "I (500) boot: rst:0x1 (POWERON_RESET) 第二次启动\n"
    r2 = _analyse_text(two_rst, expect_sha="710b9bb5a", min_duration_ms=0)
    twice_ok = any("2 条 `rst:0x…` 启动记录" in f for f in r2.failures)
    ok &= twice_ok
    print(f"   {'✅' if twice_ok else '❌'} 2 条 `rst:0x…` ⇒ 验收失败")

    # P2-3：SNTP / HTTP 不得被 MQTT 重连顶替；SNTP 须见 TIME 同步成功
    sntp_err = "E (5000) sntp: SNTP request failed\n"
    rs_bad = _analyse_text(CLEAN + sntp_err + "I (6000) MQTT: 已连上 broker\n",
                           expect_sha="710b9bb5a", min_duration_ms=0)
    sntp_bad = any("[sntp]" in f and "无任何恢复证据" in f for f in rs_bad.failures)
    ok &= sntp_bad
    print(f"   {'✅' if sntp_bad else '❌'} SNTP E 后仅 MQTT 重连 ⇒ 不判 SNTP 恢复")
    rs_good = _analyse_text(CLEAN + sntp_err + "I (6000) TIME: 时间同步成功: 2026-12-30 16:55:10\n",
                            expect_sha="710b9bb5a", min_duration_ms=0)
    sntp_good = not any("[sntp]" in f for f in rs_good.failures)
    ok &= sntp_good
    print(f"   {'✅' if sntp_good else '❌'} SNTP E 后 `TIME: 时间同步成功` ⇒ 判 NTP 恢复")
    http_err = "E (5000) esp_http_client: connection failed\n"
    rh_bad = _analyse_text(CLEAN + http_err + "I (6000) MQTT: 已连上 broker\n",
                           expect_sha="710b9bb5a", min_duration_ms=0)
    http_bad = any("[http]" in f and "未验证" in f for f in rh_bad.failures)
    ok &= http_bad
    print(f"   {'✅' if http_bad else '❌'} HTTP E 后仅 MQTT 重连 ⇒ 判未验证/失败")
    lwip_ok = _analyse_text(CLEAN + "E (5000) lwip: dhcp failed\n"
                            + "I (6000) wifi_manager: 已连接，IP: 192.168.1.5\n",
                            expect_sha="710b9bb5a", min_duration_ms=0)
    ip_good = not any("[wifi]" in f for f in lwip_ok.failures)
    ok &= ip_good
    print(f"   {'✅' if ip_good else '❌'} lwIP E 后重获 IP ⇒ 判 IP 层恢复")

    # P3：1e308 溢出 / 极小正数被截成 0
    dur_bound = (_hours_to_ms(1e-10) >= 1 and _hours_to_ms(0) == 0)
    ok &= dur_bound
    print(f"   {'✅' if dur_bound else '❌'} 1e-10 h 向上取整为 1 ms（不误入短测模式）")
    for bad in ("1e308", "1e9"):
        try:
            _parse_duration_hours(bad)
            dur_huge = False
        except argparse.ArgumentTypeError:
            dur_huge = True
        ok &= dur_huge
        print(f"   {'✅' if dur_huge else '❌'} --min-duration-hours {bad} ⇒ 用法错误")

    # ══ 第十三次审计边界核对（P3-1 / P3-2）════════════════════════════════════
    print()
    print("第十三次审计边界核对:")
    garbled = CLEAN.replace("710b9bb5a...", "710b9bb5a...garbage")
    rg = _analyse_text(garbled, expect_sha="710b9bb5a", min_duration_ms=0)
    garble_ok = any("`ELF file SHA256` 行格式非法" in f for f in rg.failures)
    ok &= garble_ok
    print(f"   {'✅' if garble_ok else '❌'} 合法 SHA 后追加非法字符 ⇒ 判格式异常（不静默忽略）")
    two_sha = CLEAN + "I (950) app_init: ELF file SHA256: \n"
    r2s = _analyse_text(two_sha, expect_sha="710b9bb5a", min_duration_ms=0)
    trunc_ok = (any("`ELF file SHA256` 行格式非法" in f for f in r2s.failures)
                and len(r2s.boot_records) == 1)
    ok &= trunc_ok
    print(f"   {'✅' if trunc_ok else '❌'} 1 条合法 + 1 条截断损坏 SHA ⇒ 严格模式失败且合法记录仍为 1")
    zero_err = "E (0) mqtt_client: No PING_RESP, disconnected\n"
    rz = _analyse_text(CLEAN + zero_err, expect_sha="710b9bb5a", min_duration_ms=0)
    zbad = any("[mqtt]" in f and "无任何恢复证据" in f for f in rz.failures)
    ok &= zbad
    print(f"   {'✅' if zbad else '❌'} E (0) mqtt_client 无恢复证据 ⇒ 不跳过 t=0 错误")
    rz_ok = _analyse_text(CLEAN + zero_err + "I (1000) MQTT: 已连上 broker\n",
                          expect_sha="710b9bb5a", min_duration_ms=0)
    zgood = not any("[mqtt]" in f for f in rz_ok.failures)
    ok &= zgood
    print(f"   {'✅' if zgood else '❌'} E (0) mqtt_client 后 t=1000 重连 ⇒ 判 MQTT 恢复")

    # CLI 端到端参数校验（退出码 2，无未捕获异常堆栈）
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False,
                                     encoding="utf-8", newline="\n") as fh:
        fh.write(CLEAN)
        cli_tmp = pathlib.Path(fh.name)
    try:
        for label, extra in (("--expect-sha 0x", ["--expect-sha", "0x"]),
                             ("--min-duration-hours -1", ["--min-duration-hours", "-1"]),
                             ("--min-duration-hours nan", ["--min-duration-hours", "nan"]),
                             ("--min-duration-hours inf", ["--min-duration-hours", "inf"]),
                             ("--min-duration-hours 1e308", ["--min-duration-hours", "1e308"])):
            p = subprocess.run(
                [sys.executable, str(pathlib.Path(__file__)), "--log", str(cli_tmp)] + extra,
                capture_output=True, text=True, check=False)
            cli_ok = (p.returncode == 2 and "Traceback" not in p.stderr and
                      ("错误：" in p.stderr or "error:" in p.stderr))
            ok &= cli_ok
            print(f"   {'✅' if cli_ok else '❌'} CLI {label:28s} ⇒ RC=2，无异常堆栈")
    finally:
        cli_tmp.unlink(missing_ok=True)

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
        epilog="退出码：0=严格正式验收通过，1=有判据不通过，2=用法/文件错误，"
               "3=legacy 趋势参考（非验收通过），4=短测通过（时长判据关闭，非正式验收）",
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
    ap.add_argument("--min-duration-hours", type=_parse_duration_hours,
                    default=MIN_DURATION_HOURS_DEFAULT,
                    help=f"严格模式的最低有效时长（小时，有限非负数，稳态采样跨度）；"
                         f"0 = 显式关闭时长判据（短测模式，**非正式验收**）。默认 "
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
                    min_duration_ms=_hours_to_ms(args.min_duration_hours)
                    if not args.legacy else 0)
    except (OSError, ValueError, OverflowError) as e:
        print(f"错误：{e}", file=sys.stderr)
        return 2

    if args.json:
        payload = {
            "log": r.log, "total_bytes": r.total_bytes, "total_lines": r.total_lines,
            "last_ts_ms": r.last_ts_ms, "fw_sha": r.fw_sha,
            "strict": r.strict, "short_test": r.short_test, "fw_sha_ok": r.fw_sha_ok,
            "boot_ts_ms": r.boot_ts_ms, "steady_duration_ms": r.steady_duration_ms,
            "boot_records_n": len(r.boot_records), "rst_records_n": len(r.rst_records),
            "diag_non_monotonic": r.diag_non_monotonic,
            "w_whitelisted_n": r.w_whitelisted_n, "w_unknown_n": r.w_unknown_n,
            "lora_arq": {
                "retrans": r.w_lora_retrans, "unacked": r.w_lora_unacked,
                "fallback": r.w_lora_fallback, "streak_max": r.w_lora_streak_max,
                "abnormal": r.lora_abnormal,
            },
            "net_group_e_count": r.net_group_e_count,
            "net_group_recovered": r.net_group_recovered,
            "rst_abnormal": r.rst_abnormal, "rst_unknown": r.rst_unknown,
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

    # 退出码（第十/十一次审计）：legacy 与短测**永不**代表正式验收成功
    #   0 = 严格正式验收全部判据通过（含 24h 时长与单一连续启动周期）
    #   1 = 有判据不通过（严格或 legacy 均可能）
    #   2 = 用法 / 文件错误
    #   3 = legacy 趋势参考完成（非正式验收）
    #   4 = 短测判据通过（时长判据已关闭，非正式验收）
    if not r.strict:
        return 3
    if r.failures:
        return 1
    return 4 if r.short_test else 0


if __name__ == "__main__":
    sys.exit(main())

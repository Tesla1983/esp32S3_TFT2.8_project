# 整机稳定性验收报告（历史基线 + 当前状态矩阵）

> ⚠️ **历史基线警告：下列 §1–§5 的冷启动、短时连续运行、故障注入与 16.33 h 采集
> 均属于旧固件 `d3d6644`，不自动继承到当前 `master`。** 严禁据此宣称当前 Blood/EC11
> 固件已通过整机长稳。
>
> **当前状态矩阵（2027-01-02）**
>
> | 项 | 值 |
> |---|---|
> | 机器事实源 | `build/EVIDENCE_IDENTITY.json`（CI/Release：`dist/EVIDENCE_IDENTITY.json`），由 `tools/evidence_identity.py` 自动生成；下表为其 2027-01-02 快照，冲突时以 JSON 为准 |
> | 当前提交 | mDNS 默认 ON 提交（由 `18ebd36` 推进，精确 SHA 见 `git log -1`） |
> | 实测 ELF | `e7cf8901e4df0243f8b7711ba003bf291bb70473f3495d8a13bec5771ef53116` |
> | 实测 BIN | `28c05b0d05669f95c9d8cb89557fefbb8b1a98b2260302489f3dd2c95fd2a8e7` |
> | `libblood.a` | `e7e086908732b2107da550add1e7eefd2b17fc698e2c1b2cfcd75afa7162e94a` |
> | 证据有效范围 | ✅ CI 构建/OFF 回归/Release 门禁；✅ Blood 影子旁路与 Map 修复单项板测；✅ EC11 按钮/旋钮真人实测；✅ 10 轮断电冷启动矩阵（Blood 集成后、旧 EC11 固件） |
> | 未覆盖 | ❌ 当前 ELF 的 24–72 h 长稳、AP 断电/NTP 恢复、弱信号、LoRa+Wi-Fi 并行长时 |
> | 发布门槛 | 正式 Release 前需以当前 ELF 完成 1 次 ≥24 h 长稳（`tools/soak_24h.py --duration-hours 24 --expect-sha e7cf8901e`）、≥10 次冷启动、LoRa+Wi-Fi 并行，并记录完整 ELF SHA 与异常复位计数；**当前未启动，按用户指令暂不执行** |

> 基线版本（下文 §1–§5 历史数据）：`master` 提交 `d3d6644`（2026-12-30）
> 正式固件：ELF `b1d8bcfda2318cede2bb6e3597184d41efb56dc06dea3a7707694c9c11136a27`，
> BIN `250714f9…`；三个演练开关（`WIFI_CMD_DRILL` / `WIFI_NVS_FAIL_DRILL` / `WIFI_NETIF_FAIL_DRILL`）均为 0，
> `sdkconfig.defaults` 基线 ESP-IDF 6.1。
> 配套：`docs/firmware-architecture.md`（v1.25/1.26，Wi-Fi 核心架构已冻结）、
> `docs/robustness-assessment.md`（2026-09 历史评估基线，其 72 h / 8 h 数据不继承给当前固件）。

## 1. 结论摘要

| 项 | 状态 |
|---|---|
| Wi-Fi 核心架构 | ✅ 已冻结（连续多轮审计闭环，不再扩展状态机/队列/任务所有权） |
| 当前固件冷启动 + 联网 | ✅ 通过（ELF SHA 与本地构建一致，已连 `192.168.1.5`，`Guru=0 task_wdt=0`） |
| 当前固件短时连续运行（6 min / 8 min 两轮） | ✅ 通过（无 E/W、无复位、无看门狗、无断线；堆/栈/PSRAM 稳态） |
| 故障注入专项（命令/队列/NVS/netif，构成当前 Wi-Fi 核心的前序提交） | ✅ 通过（见 §4，注意测试边界） |
| 24–72 h 长稳、AP 断电恢复、路由晚启动、弱信号、NTP 恢复、GUI/IMU/Wi-Fi 长时并行 | ⏳ 待执行（见 §5） |

> ⚠️ **不得把 2026-09 旧固件（`710b9bb5a…`）的 8 h / 72 h 长跑成绩当作当前固件结果。**
> 本报告只记录当前 `d3d6644` 固件可追溯的实测数据。

## 2. 固件身份判据

- 身份只认 `app_init` 打印的 **ELF file SHA256**（与本地 `build/esp32S3_TFT2.8_project.elf` 一致）；
  设备侧仅打印截断前缀（本机实测 `b1d8bcfda...`，9 位 Hex + `...`），故身份校验精度以
  日志实际给出的位数为准，`--expect-sha` 给完整 64 位会因无法完整核对而判不符；
  日志里的 `App version: c1ade21-dirty` 是因为该固件在提交 `d3d6644` 前于工作区构建（内容与 `d3d6644` 一致）。
- 每次测试记录：提交号、ELF SHA256、测试时长、完整串口日志文件名。

## 3. 已完成：当前固件连续运行采样（正式固件，COM3 115200）

### 3.1 冷启动 + 480 s 连续采样（`run2`）

- 日志：`.workbuddy/log_stability_run2.txt`（5801 行，584 910 B，设备时间戳 169 ms → 480 238 ms）
- 身份：`ELF file SHA256: b1d8bcfda...`（与 `d3d6644` 正式固件一致）
- 崩溃/看门狗：`Guru=0`、`task_wdt=0`、`assert=0`、`abort=0`（日志中 `panic=1` 是 TWDT 配置行，非崩溃）
- 告警日志：E 级 **0** 条、W 级 **0** 条
- Wi-Fi：启动 1 次连接成功（`已连接，IP: 192.168.1.5`）；480 s 内 `已断开`/`退避`/`重连` 均 **0**；
  RSSI 采样 477 次，范围 **-79 ~ -69 dBm**
- 主循环：MAIN 样本 477 个（约 0.99 次/s），其中 `IMU 20Hz` 476 条、首拍 `IMU 21Hz` 1 条（1 s 窗口边界抖动），无缺拍
- 时间：NTP 本次同步成功 1 次，TIME 行 2 条（启动校时）
- 任务栈最小余量（DIAG 348 次采样）：wifi **1864 B**、sensor **5732 B**、usb **1864 B**、app_main **2204 B**
- 堆/PSRAM 最低：内部堆 **84 K**（仅在启动阶段，稳态约 88 K）、最大空闲块恒定 **31 K**；
  PSRAM 可用最低 **7352 K**；历史最低内部堆 `76539 B`（与既有基线一致，无下探趋势）

### 3.2 运行中段 360 s 连续采样（`run1`，同固件 `d3d6644`）

- 日志：`.workbuddy/tmp/soak6min_d3d6644.log`（3478 行，设备时间戳 32 128 ms → 391 578 ms）
- 崩溃/看门狗/E/W：全部 **0**；无断线/重连/退避
- MAIN 样本 360 个（≈1.00 次/s），`IMU 20Hz` **360/360**；RSSI **-78 ~ -69 dBm**
- 任务栈最小余量：wifi 2024 B、sensor 5732 B、usb 1864 B、app_main 2204 B
- 堆/PSRAM 最低：内部堆 88 K、最大块 31 K、PSRAM 7352 K；历史最低 76539 B 未恶化

> 说明：两轮合计约 14 分钟连续运行（run1 为运行中段、run2 覆盖冷启动），均稳态、无异常日志。
> 当前仅有短时证据，**整机稳定性验收尚未完成**。

### 3.3 16.33 h 运行中挂接采集（2026-12-30 → 12-31，非正式验收）

- 日志 `.workbuddy/log_soak24h_attach.txt`（652,078 行 / 70.5 MB，sha256 `b4e39a78…`），
  `--attach-running` 挂接、设备连续运行 16.33 h；E=0、无崩溃/看门狗/复位/断网，
  四路心跳全增长，堆/PSRAM/栈全程稳态。
- 严格判据 RC=1：缺冷启动 `ELF file SHA256` /「引导完成」（挂接固有）、1 条未白名单 W
  （GYROCAL 恒温标定超时，环境性告警）、DIAG 直出丢 3 段共 38 s（心跳与 ringlog 连续证明
  设备未卡死，丢的是 USB 控制台直出通道）、16.33 h < 24 h（手工停止）。
- **不算正式 24 h 验收**；详细数据、证据链与 LoRa ARQ 持续异常见
  `docs/soak-attach-16h-20261231.md`。

## 4. 已完成：Wi-Fi 故障注入专项（构成冻结前核心）

以下专项在冻结前对应提交上执行（`WIFI_CMD_DRILL` / `WIFI_NVS_FAIL_DRILL`），当前 `d3d6644`
仅对演练失败分支做了等价的回滚函数统一（不动正式路径），正式固件重新冷启动 + 采样已验证。

| 专项 | 开关 | 关键结果 | 边界说明 |
|---|---|---|---|
| 跨任务命令/回执/队列/重同步 | `WIFI_CMD_DRILL=1` | `RESULT PASS`：enqueued=104 sent=104 lost=0 matched=95 reply_timeout=9 lock_timeout=29 stale_drained=1 stale_skipped=8；阶段 4/4b/4c/4d 均通过（4b 真实满队列 `filled=1 overflow_flag=1 drained_resync=1 usable_again=1`；4c 恢复 23.7 s；4d `resync_restart=1`） | 阶段 4c 宽限期 10 s 依据实测（正常关联 1.7~2.4 s、一次 4-way 握手失败尝试约 6.5 s 后重试成功） |
| NVS 不可用降级 | `WIFI_NVS_FAIL_DRILL=1/2` | 打印 NVS 降级日志、不擦 NVS、WiFi 改 RAM 存储仍连 `192.168.1.5`、`Guru=0 task_wdt=0` | **分支注入**（仅替换 `nvs_flash_init()` 返回值，不触碰真实 NVS 分区，避免丢 `gyrocal`） |
| STA netif 回滚 | `WIFI_NETIF_FAIL_DRILL=1` | `rollback_clr=ESP_OK`、`WIFI_NETIF_DRILL RESULT PASS`、随后连 `192.168.1.5` | **等价故障注入**：验证"挂接成功后主动回滚→重新创建"，不是真实 attach 内部失败/OOM |

## 5. 待执行验收矩阵（P1）

| 验收项 | 建议规模 | 观察指标 | 状态 |
|---|---|---|---|
| 连续运行长稳 | 24–72 h | 复位次数、TWDT/Guru、E/W 条数、堆最低值与最大块趋势、PSRAM 最大块、任务栈余量、心跳频率 | ⏳ |
| AP 断电再恢复 | ≥20 次 | 断开识别耗时、退避序列、重连次数、重新拿 IP、NTP 补校时 | ⏳ |
| 设备先启动 / 路由器后启动 | ≥10 次 | 首次连接恢复耗时、连续失败计数、最终联网 | ⏳ |
| 弱信号环境 | 多档 RSSI | 关联耗时、4-way 握手失败、退避恢复 | ⏳ |
| NTP 中断后恢复 | 多轮 | `time_sync_synced_this_boot()`、补校时耗时、系统时间是否异常跳变 | ⏳ |
| GUI / IMU / Wi-Fi 并行长时 | 与长稳合并或 ≥2 h | FIFO 溢出、LVGL 锁等待、任务节拍、TWDT | ⏳ |

**日志与身份留存规范**：每次测试保存完整串口日志（含 `app_init ELF file SHA256` 行）与测试耗时；
结果写入本报告或在 `docs/` 新增记录；长稳采集入口为 `tools/soak_24h.py`，判据为冻结的
`tools/soak_check.py`（`.workbuddy/tmp/soak_capture.py` / `parse_soak.py` 仅为历史本机临时脚本）。

**24 h 长稳采集脚本 `tools/soak_24h.py`（2026-12-30 新增，待审计后启用）**：
- 只读采集：115200 8N1、`dtr=False` / `rts=False`，不复位/不写 GPIO/不烧录；门闩
  `~/.workbuddy/soak-active` 存在即拒绝启动，本脚本不自开自关门闩。
- 三层绑定：① `port_resolve.py --probe --json` 按登记 MAC 定位唯一串口（不认裸 COM 号）
  ② 打开该通道 ③ 必须采到与 `--expect-sha` 前缀吻合的合法 `ELF file SHA256` 行才起算时长；
  采集中出现第二条合法 ELF SHA / 第二条 `rst:0x…` 即判重启并默认停止，串口断开不自动重连。
- 时长口径：从首个合法 ELF SHA 起算 `--duration-hours`（默认 24 h）+ `--tail-margin-sec`
  （默认 120 s），确保「引导完成」后的设备稳态跨度确实 >= 24 h；最终以 `soak_check.py`
  的稳态跨度为唯一判据。
- 产物：原始日志 `<out>`、原子写元数据 `<out>.meta.json`、判据全文 `<out>.verdict.txt`；
  结束自动调用冻结判据（退出码 0/1/3/4/5/6/7，见脚本头部说明）。
- 验证状态：`--selftest` 离线用例全过、无硬件端到端演练 4 场景全过、只读预检通过；
  2026-12-30 曾 4 次尝试从 Agent 后台任务启动，均在数分钟内因宿主侧
  `ClearCommError WinError 22`（USB-serial-JTAG 瞬断/重枚举）或后台进程中断退出；
  设备侧 0 E / 0 崩溃 / 0 复位 / DIAG 连续，**未取得 24 h 有效日志，整机验收仍待执行**。
- 实测加固（提交 `9531909` / `87ee977` / `178157a`）：瞬断时先快速重开句柄（≤10 s
  等待重枚举），再补做 MAC 唯一归属复核；默认允许 500 次 MAC 复核恢复并全量记入
  `meta.serial_reopens`，不重置计时/观察器/日志；DIAG 时间戳倒退或新 ELF SHA / 新
  `rst:0x…` 仍立即停止（RC=6），不静默拼接。
- 🔴 正式 24 h 采集建议**由用户本人在独立终端启动**（避开 Agent 后台任务生命周期）：
  ```bash
  C:/Espressif/tools/python/v6.1/venv/Scripts/python.exe tools/soak_24h.py --expect-sha b1d8bcfd
  ```
  🔴 该命令中的 `b1d8bcfd` 仅为历史 `d3d6644` 基线；**当前固件须用顶部矩阵中的
  `e7cf8901e`**（并加 `--duration-hours 24`），且结果只对该 ELF 有效。
  启动后按一次物理 RESET/EN 触发冷启动，确认输出 `[起算]` 与 `ELF file SHA256: b1d8bcfda...`。
  期间不要烧录/复位/占用 COM3；门闩 `on` 的 MAC 扫描会硬复位板子，勿在采集中途开启。

**soak_check.py 判读约定（2026-12-30 第十二次审计收口）**：
`--expect-sha`（固件身份前缀）为**严格验收模式必填项**——缺失即 FAIL；去 `0x` 后须为 8–64 位
十六进制（`--expect-sha 0x` 空前缀、短前缀、非法字符均判用法错误 RC=2），日志中未见合法的
`ELF file SHA256` 行同样 FAIL。**日志侧身份行格式白名单**：设备 `app_init` 按 ESP-IDF
`esp_app_desc.c:147` 打印的是截断前缀，本机实测合法形态为「9 位 Hex + `...`」（如
`b1d8bcfda...`），另兼容 IDF v6.1 源码的「15 位 Hex + `...`」与完整 64 位 Hex；8/41/63/65 位
等畸形行判身份数据异常 FAIL；出现 `ELF file SHA256:` 声明但严重损坏到正则无法解析的行同样
归入 `sha_malformed` 判 FAIL，不得当作「没有声明」静默忽略；也不得把被截断/撕裂的半截 SHA
当有效身份（也因此 `--expect-sha` 实际可核对位数不得超过日志给出的位数）。**单一连续启动周期**：严格模式要求日志仅 1 条合法
ELF SHA 启动记录、稳态 DIAG 时间戳严格单调递增；`rst:0x…` 至多 1 条，**0 条不判失败但必须
显式留痕**——`main/ringlog.h` §复位窗口已实测 USB-serial-JTAG 复位后约 300 ms 控制台未就绪，
启动横幅在采集侧不可见（如 `log_stability_run2.txt` 实测 0 条）；出现 `rst:0x…` 但缺
`(REASON)` 原因名的畸形行判 FAIL；多次启动拼接或时间倒退一律 FAIL，不得以累计跨度充当 24 h
连续运行。复位原因按 IDF v6.1 ESP32-S3 ROM `RESET_REASON` 显式正常/异常表分类（含
`INTRUSION_RESET` / `RTCWDT_BROWN_OUT_RESET` / `GLITCH_RTC_RESET` /
`POWER_GLITCH_RESET` / `EFUSE_RESET` 等），未列名原因严格模式亦 FAIL。
**最低有效时长**默认 24 h（稳态采样跨度，`--min-duration-hours` 须为 0..87600 的有限数，
负数/NaN/Inf/超大判 RC=2；正数向上取整到毫秒；仅当 `稳态跨度 < 要求` 才判 FAIL）；
0 = 显式关闭时长判据的「短测模式」，报告显著标注且 RC=4，**不得视为正式验收通过**——
8 分钟日志严格模式判「验收时长不足」是预期行为。严格模式还要求「引导完成」标记存在，否则稳态
基线无法界定即 FAIL。diag 节奏、堆/栈趋势基线均自「引导完成」后首条 DIAG 起算（栈另把启动期
峰值单独留痕，不混入稳态判据）。W 级按**白名单**判：启动期固有 W（authmode 提示及其串口撕裂
伪影、TWDT 订阅前喂狗、esp_pthread condattr）与 LORA 探针 ARQ 预期告警（重传/未确认/回退广播）
豁免，**白名单外 W 判失败**；LORA 真故障（帧写出失败/UART 异常/自检 FAIL）不在白名单。LORA
ARQ 白名单告警另做持续异常统计（重传/未确认/回退广播/最长连续行数），超过阈值时在报告中给
出显著「LoRa 探针链路持续异常」结论，但不阻塞整机验收。上游网络组件 E 按**错误组件分四组**
核对最后一次错误之后的**对应层**恢复证据：`wifi`（wifi/esp_netif/lwip，IP 层）须重获 IP；
`mqtt`（mqtt_client/esp-tls/transport*）须 Broker 重连或 `DIAG: mqtt 连接=1`；
`sntp`（sntp/esp_sntp）须见 `TIME: 时间同步成功`，MQTT 重连不得顶替；
`http`（esp_http_client）本项目无 HTTP 成功埋点，一旦出现 E 级即判「未验证」FAIL。
不得借用更早成功或跨层顶替；组内「最后一次 E 时刻」按字典存在性判定，时间戳为 0 的
`E (0)` 错误同样纳入恢复核对（不因 `0` 为假值而跳过）。四路必查心跳源在**首条、末条及每条有效采样行**字段均须完整且
计数全部增长。退出码：
0=严格正式验收通过、1=判据不通过、2=用法/文件错误、
**3=legacy 趋势参考（非验收通过）**、**4=短测通过（时长判据已关闭，非 24 h 正式验收）**。

> **工具冻结点**：`f28cfe9`（2026-12-30 第十三次审计收口）之后 `tools/soak_check.py` 冻结，
> 只接受真实日志暴露出的明确缺陷修复，不再扩张验收规则。**工具冻结 ≠ 整机验收通过**：
> 24–72 h 长稳、AP 断电恢复、路由晚启动、弱信号、NTP 恢复、GUI/IMU/Wi-Fi 长时并行均仍为
> 「待执行」（§5），自动判据通过只代表所用日志满足已固化的判据，不能替代真实整机证据。
> 已知低概率边界：同毫秒内的网络错误与恢复事件按时间戳严格大于比较（`t > last_err`），
> 可能出现保守误报；未出现实际证据前不为此重开检查器。

## 6. 通过判据（建议，与既有基线一致）

- `Guru Meditation` / `task_wdt` / `assert` / `abort` 计数为 0，且无 `rst:0x...` 异常复位记录；
- E 级日志 0 条（预期注入的故障演练除外），W 级无持续刷屏；
- 任务栈余量不持续下探（wifi ≥ 1.5 KB、sensor ≥ 4 KB、usb/app_main ≥ 1.5 KB 量级）；
- 内部堆最大空闲块不下降（当前基线恒定 31 K）、PSRAM 最大块不碎片化（≥7.2 M）；
- 心跳频率与设计一致（姿态/环境/Wi-Fi 链路），`IMU 20Hz` 不丢拍；
- 断线/AP 恢复场景最终 `CONNECTED` 并取得 IP，NTP 恢复后时间校正。

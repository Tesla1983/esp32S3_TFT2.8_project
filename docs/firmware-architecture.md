# ESP32-S3 固件架构设计（实时性与稳定性专项）

> 版本：**v1.9**（2026-09-24 傍晚：项目收尾审查 + 凭据泄漏处置 + 鲁棒性评估）｜ 基线：ESP-IDF 6.0.3 / FreeRTOS 双核 SMP / LVGL 9.6.0
> 适用工程：`esp32S3_TFT2.8_project`（240×320 ILI9341 + LSM6DS3 + AHT20 + BMP280 + WS2812 + WiFi/NTP）
> 配套文档：**`docs/log-reference.md`（串口日志判读手册）** —— 逐条翻译周期性/事件日志的含义与健康判据，配合日志分析用 ｜ `docs/jtag-debugging.md`（在线调试）｜ **`docs/robustness-assessment.md`（鲁棒性评估与测试建议）**

本文档基于**现有代码的实际状态**编写，先给出当前架构画像与风险清单，再给出目标架构设计。所有结论均可在文中标注的源码位置核对。

> **v1.9 变更摘要（2026-09-24 傍晚 · 收尾审查批）**：**本批未改任何固件源码** —— 固件身份保持
> `c276c91a29fe2282f228b7d1834bc61ce0378e08899f98e549075bd5862555f4`（与已烧录版本一致，**无需重新烧录回归**）。
> 改动集中在**仓库卫生**与**文档**，并新增 3 个只读自查工具。
>
> · 🔴 **仓库完整性：第 3 例同类缺陷，且比前两例更致命** —— `.gitignore` 里一条**裸规则 `wifi.h`**
>   把唯一存在的 `main/wifi.h`（纯接口头、177 行、**零凭据**）误伤成"从未入库"，而 `main.c` 与 `wifi.c`
>   都 `#include "wifi.h"` ⇒ **HEAD 处的树依旧编不出来**。已删该规则并把 `wifi.h` 入库。
>   （前两例：裸 `*docs` 吞掉整个 `docs/`；`make_boot_font.py` 被排除而其 SOP 文档已入库。）
> · 🔴 **私人 WiFi 名称曾进入 git 历史** —— 泄漏源不是"忘记忽略 `password.h`"，而是
>   **ESP-IDF 的 `wifi` 组件在 STA 连接成功时自行打印 `I (xxxx) wifi:connected with <SSID>...`**，
>   而 `.gitignore` 只挡 `*.log`、**挡不住 `.txt` 采集产物**（`out_boot.txt` / `out_stage1.txt` /
>   `benchmark_log.txt`）⇒ 8 个已删文件的**历史提交**里含 SSID（`5f57f09` 同时在 `master` 上）。
>   已用 `git filter-branch` 重写全部 refs 清除，并核验**三个分支的 HEAD 树逐字未变**；
>   最终判据 = 扫 git 对象库**全部** blob（`tools/check_credential_leak.py`）**零命中**。
>   密码（与 SSID 同文件）**从未泄漏**到任何提交。
> · **新增 3 个只读自查工具**（`tools/`，均为可复跑判据而非人眼审查）：
>   `check_head_buildable.py`（SRCS/组件/include 闭合）· `check_credential_leak.py`（工作区 + git 对象库）·
>   `audit_c_funcs.py`（函数封装度，v1.8 批已建）
> · **新增 `main/password.h.example` 模板**：凭据文件继续不入库，但仓库里保留模板 ⇒
>   clone 后 `cp` 一步即可构建，把"缺文件编不动"变成"照文档做一步"。
> · **新增 `docs/robustness-assessment.md`**：鲁棒性评估 —— 结论是**需要补测，但不需要测试工程**
>   （2 项 P0 + 4 项 P1 + 5 项明确不建议），含唯一的**代码级缺口**定位（见下条）。
> · 🔴 **新发现的一处代码缺口（尚未修，属建议项）**：`main.c` 启动路径上三处
>   `ESP_ERROR_CHECK` 依赖 **LCD 排线**（`lcd_init` / `lcd_test_solid_colors` / `lcd_test_color_bars`，L1820/1823/1824）
>   ⇒ 排线接触不良即 `abort` → **无限重启**；而 `lcd_init()` 内部本有完整错误返回与资源清理。
>   详见 `docs/robustness-assessment.md` §P0-2。
> · ⚠️ **长测适用边界**：72 h 长测采于 `09-21 07:56 → 09-24 08:03`，结论**不覆盖** P3 批（09-24 17:06 编译）
>   ⇒ 当前固件的长时稳定性**尚未验证**，建议重跑 8 h（见 §P0-1）。


> **v1.8 变更摘要（2026-09-24）**：**重构批按优先级表全部实施完毕 —— P0-1/P0-2/P1-1/P1-2/P2-1/P2-2/P3-1/P3-2 八项。**
> **零行为改动**：全部为纯搬移 / 条件化，无参数改动、无 sdkconfig 改动、无引脚电平速率改动。
> · 收尾另修一处**与本轮重构无关的既有缺陷**：构建必需的一批源文件**从未入库**（HEAD 处的树编不出来）——
>   详见 §7.6，**不涉及固件**（本节所有固件身份/告警结论均在该修复之前取得，无需回归）。
>
> ⚠️ **先看这条**：本轮之后本文档 §一 里**所有源码行号锚点都已漂移**（`main.c` / `gui.c` 各自被拆过两次）。
> 阅读约定不变且**比以往更重要**：行号是锚点不是契约，引用前一律 grep 核对语义。
> 按文件而非按行号找代码即可：文件级结构见下面的 v1.8 文件表。
>
> **v1.8 后的 `main/` 文件结构（新）**
>
> | 文件 | 行数 | 职责 |
> |---|---|---|
> | `main.c` | 2106 | 业务编排（`app_main` / `sensor_display_task` 401 行 / `wifi_task` / `usb_serial_jtag_task`） |
> | `gui.c` | 1299 | 三层页面对象编排 + ② 页时钟与状态栏刷新 + 页面切换 |
> | `gui_draw.c` / `.h` | 384 / 128 | ③ 页 ADI **自绘引擎**（只画像素、不建对象）；`DIAL_*` 几何常量与 `TILT_*` 的**唯一定义处** |
> | `gui_boot_ui.c` / `.h` | 217 / 60 | **引导页**（自持 11 个状态对象 + `BOOT_*` 版面常量；对外 5 个接口） |
> | `gui_theme.h` | 83 | 全局配色 `C_*`（`gui.c` 与 `gui_draw.c` 共同包含） |
> | `gui_widgets.h` | 26 | 公共小构件（`gui_add_label` = `static inline`，供 `gui.c` 与 `gui_boot_ui.c`） |
> | `sensor_drivers.c` / `.h` | 348 / 129 | AHT20 + BMP280 设备层（`sensor_env_*`） |
> | `boot_flow.c` / `.h` | 277 / 101 | 启动流程（`boot_flow_*`：进度 / 结论行 / WS2812 状态灯） |
> | `WS2812_led.c` / `.h` | 150 / 139 | WS2812 驱动封装（RGB 参数序、非线程安全） |
>
> · 🔴 **四个 GUI 模块的 `TAG` 全部是 `"GUI"`**（不按文件名分）—— 串口日志前缀是回归基线的一部分，不得改。
> · 🔴 **`sensor_display_task` 的主循环（按键 + IMU 采样 + 姿态解算）刻意不拆**：该段时序敏感，
>   拆成函数会改变编译器内联与寄存器分配，属"可能影响已验证稳定性"的改动，收益不足。

> **v1.7 变更摘要（2026-09-21 凌晨）**：**补齐 PSRAM 碎片观测 —— 此前 P0-3 的判据在固件里根本不存在，72 h 长测拿不到结论。** 无参数改动、无 sdkconfig 改动。
> · **发现的缺口**：周期 DIAG 行只打 `psram=%uK`（**总空闲量**），而 R8/P0-3 的判据是
>   **`largest_free_block` 持续下降而 free_size 稳定**（见 §R8 与 `diag.c` 自身注释）。
>   **只看总量恰好会掩盖碎片** ⇒ 该风险项长期无法被观测，跑再久也闭环不了；
> · **改动**（`main/diag.h` / `main/diag.c`，黑匣子 **v2 → v3**）：
>   ① PSRAM 采样由 `heap_caps_get_free_size(MALLOC_CAP_SPIRAM)` 改为
>      `heap_caps_get_info()` 一次取全 **总量 / 最大空闲块 / 空闲块数**；
>   ② 黑匣子新增 `heap_spiram_min_largest_block` / `heap_spiram_min_free_blocks`
>      两个**历史最差**字段（碎片判据的跨重启基线）；
>   ③ 周期行、开机「历史最低」行与 `diag_dump()` 同步补上这两项；
>   ④ 顺带修正 `diag.h` 一处过期注释（仍写 `sizeof = 68 B / 17 个 uint32_t`，
>      那是 `DIAG_MAX_TASKS=5` 时代的数字；按当前 8 应为 80 B/20 字段 ⇒ **本次后 88 B/22 字段**）；
> · **新诊断行格式**：
>   `栈余量[...] | 堆 int=82K(块31K) psram=7660K(块7552K/块数2) | 历史最低 int=…B 块=…B psram块=…B 块数=…`
> · **配套工具**：`.workbuddy/trend_heap.py` 由 E 盘快照移入本 worktree ——
>   其正则正是按上面这个格式写的，**二者是匹配的一对**；覆盖泄漏/碎片/栈/复位四类判据；
> · **纪律**：未改任何运行参数、未动任务/栈/周期、未改 sdkconfig，仅新增只读采样
>   与两个 RTC 字段（延续 `diag.c` 自 v1 起的「只增不改」原则）；
> · ⚠️ **黑匣子版本升到 3** ⇒ 烧录后旧历史按「无效」重新初始化（设计如此，非故障）；
> · ⏸️ **P0-3 仍处暂停**：本次只补齐了观测能力，**72 h 采集本身仍需用户手动放行**。
>
> **v1.6.4 变更摘要（2026-09-21 00:10）**：**新增配套文档 `docs/log-reference.md`（串口日志判读手册）。无代码改动、无参数改动。**
> · 动机：日志判读知识此前散落在本文各章与源码注释里，现场对照日志时不便检索；
> · 内容：行结构解剖（含 `=== [ringlog]` 回吐语义）、开机期逐行含义、**稳态 1 Hz 节拍五行的字段表与健康值**、
>   事件驱动日志（WiFi / 传感器 / 温漂标定 / 告警）、健康位定义、**"症状 → 看哪一行"反查表**、
>   判读纪律（看增量不看绝对值 / 看增量集合不看周期 / 跟历史最低比）与"可忽略的预期内警告"清单；
> · 全部格式串与阈值取自当前源码并标注 `文件:行号`。本文只讲"日志在说什么"，**设计取舍仍以本文为准**。
>
> **v1.6.3 变更摘要（2026-09-21 00:00）**：**心跳计数口径对齐（纯注释）+ 上板回归。无行为改动、无参数改动。**
> · **症状**：`main.c` 的心跳日志注释写「`hb_env_measurement` 约每 5s +1（环境量 0.2Hz）」，与实现不符 ——
>   该源在**一个 5 s 周期内被喂两次**（AHT20 与 BMP280 各完成一次各喂一次，`main.c:1845/1864`）⇒ **计数 0.4 Hz**；
> · **处置（只改注释）**：改 `main.c` 日志注释块 + `heartbeat.c` 表头；**特意不动** `expect_ms=5000` ——
>   它表达"测量周期 5 s"本身没错，且只参与编译期 `_Static_assert`，与停滞判据（用 `budget_ms`）正交；
> · ✅ **回归验证** `log_hb_rate_check.txt`（30 s / 26 窗口）：`hb_sensor_attitude` **恒 +20**、
>   `hb_env_measurement` 增量集合 **{0, 2}**（+2 严格每 5000 ms 一次，均值 0.38/s）、
>   `hb_wifi_link` 增量 **{0,1}**；假活告警 0、E 级 0、`ringlog 丢=0 lag=0`、`FIFO pub=100/s ovf/err=0`；
>   固件 **1 574 272 B 与改前逐字节同尺寸** ⇒ 反证本次只动了注释；
> · 📌 **文档本就无误**（§2 soak 表已记录实测业务速率 20.0000 / **0.4000** / 0.1000 Hz），本次只对齐代码侧注释。
>
> **v1.6.2 变更摘要（2026-09-20 深夜 23:25）**：**崩溃红灯通过人工目视验收；演练开关已收回出货值。** 无功能改动、无参数改动。
> · ✅ **人工目视确认通过**：① 崩溃后引导阶段为**红色常亮**（非黄）；② 结束阶段为**慢脉冲**（亮 1.5 s / 灭 1.5 s × 5），与"初始化失败红"（常亮 10 s + 250 ms 快闪）**肉眼可区分**；③ 亮度 40 下红/黄/绿三色观感正常；
> · 🔒 **演练已收回**：`APP_TWDT_STARVE_DRILL` 由 **2** 改回 **0** 并重新烧录（固件 **1 574 272 B**，与 v1.6 出货版**同尺寸** ⇒ 模式 2 代码在 `drill=0` 时被完全编译掉），随后跑零误报回归 `log_v162_final.txt`（`USB` 复位 → 0 误报、绿灯、0 E 级、无演练注入、引导 2280 ms）；
> · 📌 **v1.6 崩溃红灯整条链路闭环**：设计 → 实现 → 真崩溃注入 → 可重复演示 → 人工目视验收 → 收回演练。
>
> **v1.6.1 变更摘要（2026-09-20 深夜 23:20）**：**为「崩溃红灯」增设可重复目视演示通道；无功能改动、无参数改动。**
> · `APP_TWDT_STARVE_DRILL` 新增**模式 2（可重复演示）**：不用 `RTC_NOINIT` 门闩，改用「**复位原因自限**」——
>   上次复位若是本演练造成的 TWDT 崩溃（`reason=6`）则跳过，否则注入 ⇒ **每次复位都能重演、且不会无限重启**；
> · 起因：模式 1 的 `RTC_NOINIT` 门闩**只置位不清除**且跨 USB 复位存活 ⇒ 用它做人工演示会**静默不触发**（演示者白等）；
> · 证据：`log_crash_led_visual.txt`（模式 2 实测：注入 1 次、崩溃 1 次、boot#2 `reason=6` → 红灯，boot#2 全程健康）；
> · ✅ 红灯观感已**人工目视确认通过（见 v1.6.2）**。
>
> **v1.6 变更摘要（2026-09-20 深夜 23:05）**：**新增「崩溃红灯」—— 崩溃复位后在启动阶段用 WS2812 红灯指示。** 无参数改动、无 sdkconfig 改动。
> · 范围按用户拍板取**最保守档「仅软件故障」**：`PANIC` / `INT_WDT` / `TASK_WDT` / `WDT` 四项（§8.5·2 给出为何不含电源类，以及为何不含"全部非正常复位"）；
> · 判因位置在**复位之后**（`ws2812_boot_led_begin()`），**不在崩溃瞬间** —— panic 路径不经过 `esp_restart()`，且 panic 上下文里驱动外设会挂死（§8.5·1 四条源码级事实）；
> · 开关 `APP_WS2812_CRASH_LED`（默认 1；置 0 完全退回原行为），`WS2812_CRASH_PULSE_MS` / `WS2812_CRASH_CYCLES` 控制节奏；
> · 证据：`log_crash_led_drill.txt`（真 TWDT 崩溃 → `reason=6` → 红灯判因 + 慢脉冲）、`log_crash_led_regress.txt` / `log_crash_led_final.txt`（零误报回归）；
> · ✅ **红灯观感已人工目视确认通过（v1.6.2）**：崩溃后红常亮、慢脉冲节奏、与"初始化失败红"肉眼可区分，三项均正常。
>
> **v1.5.1 变更摘要（2026-09-20 晚 22:25）**：**人工目视确认回填，无代码改动、无参数改动。**
> · ✅ **P0-2 目视确认通过**：单击切页流畅、表盘位置正确；第三页 26 号三行大字**未越界、未压线**；WS2812 灯色（黄/绿/红）、亮度 40、10 s+5 s 时序观感正常；
> · ✅ **P1-4(b) 目视确认通过**：健康标记 `!` 与左右标签间距、页面③短码与居中标题间距**均正常**；
> · ⏸️ **P0-3 72 h PSRAM 碎片趋势：继续暂停**，等用户手动确认后才运行（用户明确指令）。
>
> **v1.5 变更摘要（2026-09-20 深夜）**：**v1.4 之后又闭环了 4 项、并产出 1 组评估结论。**
> 本批全部改动都遵循同一条纪律：**新增观测/自愈能力，不改动已验证的运行参数**。
>
> | # | 项 | 结果 | 证据 |
> |---|---|---|---|
> | 1 | **P0-1 TWDT 饥饿注入实测** | ✅ 唯一未验安全断言闭环（`reason=6`） | `APP_TWDT_STARVE_DRILL` + `log_p01_twdt_drill.txt` |
> | 2 | **P0-2 按键第三页面 + WS2812 状态灯** | ✅ **闭环**：代码 + 启动侧日志 + **人工目视确认**（v1.5.1） | §8.4 / `log_p02b_led_fix.txt` |
> | 3 | **P1-5 R7 WiFi 重连状态机** | ✅ **闭环**：4 态状态机 + 指数退避 + 连接看门狗 + 日志节流 | §R7 闭环结果、`log_p15_drill1/2.txt` |
> | 4 | **P1-4 阶段 3 缩减版** | ✅ **闭环**：`usb` 迁 core0 + 传感器健康位接入 GUI（含目视确认，v1.5.1） | §R5/§R6 闭环、`log_p14_health*.txt` |
> | 5 | **P2 三项评估** | 📋 只出结论、**不改动参数**（见 §九） | §九 |
>
> **本批新增的两个"演练开关"**（与既有的 `APP_PANIC_DRILL` / `APP_TWDT_STARVE_DRILL` 同一套故障注入方法论，
> 默认 0、验收后已全部还原为 0 并重新烧录）：
> `WIFI_RECONNECT_DRILL`（定义在 `main/wifi.h`，0/1/2 三档）、`APP_HEALTH_DRILL`（定义在 `main/main.c`，0/1/2 三档）。
>
> 本轮**未做**的事（按用户明确决策，不是遗漏）：
> · **P0-3 72h PSRAM 碎片趋势** —— 用户要求**手动确认后才允许运行**，本轮**暂停**（v1.5.1 再次确认：**继续暂停**）；
> · 阶段 3 的 `env_task` / `ui_task` 拆分、姿态 seqlock —— 判定收益递减（R5/R6 已用低成本手段闭环）；
> · `CONFIG_LV_USE_PERF_MONITOR` —— 开它才能让 LVGL benchmark 出数，但需重建 sdkconfig，与"不改动已验证参数"冲突（源码级原因见 §九·1）。
>
> 同时校正锚点：`main.c` 2104 → **2403** 行、`gui.c` 1168 → **1371** 行、`wifi.c` → **402** 行（P1-5 后新增约 260 行）。
> **仍按 v1.4 的阅读约定：行号是锚点不是契约，引用前请 grep 核对语义。**

> **v1.4 变更摘要（2026-09-20 晚）**：**把 v1.3 之后已落地但未入档的三处事实补进来**。
> 起因：v1.3 写就于当日 15:45，此后代码继续演进，文档与实物出现三处偏差。
>
> | # | v1.3 的记述 | v1.4 更正为 | 证据 |
> |---|---|---|---|
> | 1 | **R9 / 阶段 5「FIFO/中断」是"有代码但被注释"的灰区，必须二选一** | **已选方案 B 并落地**：`components/imu_source/` FIFO 100 Hz 硬件批采 + GPIO46 INT1 水印中断；主循环 SPI 占用归零；启动失败自动回退直读 | `main.c:1197`（`imu_source_init`）、§R9 闭环结果 |
> | 2 | 风险清单只有 R1~R10，无其它能力项 | 新增 **`components/gyro_tempcal/`**（陀螺零偏-温度补偿，压制 yaw 慢漂 **91.4%**）与 **`components/button_ctl/`**（按键组件化 + 事件投递语义） | §八 |
> | 3 | 阶段 3 未启动 | **部分完成**：IMU 采样已从 `sensor_display_task` 拆出为独立任务 `imu_source_task`（同核、优先级更低）；env/ui 拆分、usb 迁 core0、姿态 seqlock **仍未做** | §1.1 任务表、§四·阶段 3 |
>
> 同时**再次校正行号**：`main.c` 1852 → **2104** 行、`gui.c` 1168 行。
> 本次复核并修正的锚点：`wifi_task` 762→**841**、`sensor_display_task` 879→**958**、
> `usb_serial_jtag_task` 1308→**1734**、`app_main` 1558→**1826**、
> `app_main` 末尾 `vTaskDelete` 1810→**2089**、`vTaskDelayUntil` 1304→**1730**。
>
> 🔴 **阅读约定（v1.4 起）**：文中行号是**锚点**，不是契约。代码演进后锚点必然漂移，
> 引用时应回 `grep` 核对**语义**而非直接信任数字。凡标注「修复前基线」的行号一律**故意保留旧值**，
> 用于对照当时的代码形态，**不要试图让它们指向现存代码**。

> **v1.3 变更摘要（2026-09-20）**：**全文源码行号校正**。
> - 文档写就后 `main.c` / `gui.c` 继续演进（`main.c` 现 **1852** 行、`gui.c` 现 **1168** 行），
>   原先引用的行号**已大面积失准**（如 `main.c:653` 原指 `wifi_task`，实际已移至 762）。
> - 本次逐项 grep 核实并修正 **22 处**引用（任务表 §1.1、§1.3 稳健性清单、R2/R3/R4/R6/R7/R9 证据）。
> - 其中 **R3/R4 的证据描述的是"阶段 1 修复前"的代码形态**（阻塞式等待、`dt = 0.05f` 硬编码），
>   这些代码已被状态机与实测 dt 重构掉，故**显式标注"修复前"并给出对应现址**，不再假装行号有效。
> - 校正后的引用全部满足"该行内容 == 文档声称的语义"。

> **v1.2 变更摘要（2026-09-20）**：**阶段 0 的最后一项（0.5 日志环形缓冲）已完成**。
> 至此 **阶段 0 / 1 / 2 全部关闭，无遗留项**。
> - 新增 `main/ringlog.c` / `ringlog.h`：32 KB PSRAM 环形区 + 只增读游标回吐，
>   写入路径**零阻塞**，回吐挂在**已有的** `usb_serial_jtag_task`（无新增任务）。
> - **明确不用 `esp_log_set_vprintf()` 钩子**：官方要求回调可重入且多任务并发，
>   接环形缓冲会引入死锁/无限递归（理由见 §「R10 闭环结果」）。
>   串口通道**逐字节不变**，回归证据链不受影响。
> - 实现中**实测抓到并修复两个真实缺陷**（未写满一圈时窗口回绕导致静默不吐；
>   每轮重吐整窗导致 932 KB 冗余输出），修复后 191 条记录**恰好各吐一次**。
> - 板测：零 TWDT / 零重启 / 零 E 级 / 零停机 / `dropped`=0；IMU 177/177 窗口增量恒 20。
>   回绕路径板测覆盖不到（写满 32 KB 需 ~440 s），另附**离线等价用例** 4 场景。
>
> **v1.1 变更摘要（2026-09-20）**：阶段 0、1、2 **已全部完成并上板验收**。
> - **R1（看门狗覆盖面不足）→ ✅ 闭环**：三级看门狗齐备，`CONFIG_ESP_TASK_WDT_PANIC=y` 已开启，
>   经 **360 s 短测 + 8 h 过夜 soak** 双验证，零误报、零意外重启、IMU 28,796/28,796 窗口零缺拍。
> - **R2（栈水位）→ ✅ 闭环**：8 h 实测四项栈余量恒定，最紧 `usb` 1,836 B。
> - **R8（长期运行）→ 部分闭环**：8 h 堆/PSRAM **零漂移**；长周期 PSRAM 碎片仍待 72 h 级验证。
> - 四项风险条目的「修复前证据」予以保留并标注，新增「闭环结果」小节。
> - 当前剩余工作见 §6.2「下一批三件事」。
>
> **重要认知修正**：原设计假设"TWDT 可按源设置不同超时预算"，**该假设不成立** ——
> TWDT 只有**一个全局超时**（源码级证明见 §R1 闭环结果），
> 这是 L3 心跳必须**自研软件闸门**而非复用 TWDT 的根本原因。

---

## 一、当前架构画像（实测）

### 1.1 任务与优先级

| 任务 | 核 | 优先级 | 栈 | 周期 | TWDT 订阅 | 源码 |
|---|---|---|---|---|---|---|
| `wifi_task` | PRO_CPU(0) | 4 | 4096 | 事件驱动 + 500 ms 保活切片 | ✅ | `main.c:841` / 创建于 `main.c:1902` |
| `sensor_display_task` | APP_CPU(1) | 3 | 8192 | 50 ms（`vTaskDelayUntil`） | ✅ | `main.c:958` / 创建于 `main.c:1905` |
| **`imu_source_task`**〔v1.4 新增〕 | APP_CPU(1) | **2** | 4096 | INT1 水印驱动（≈500 ms/批）+ 1000 ms 超时兜底 | —（有意不订阅，见下） | `imu_source.c:439` |
| `usb_serial_jtag_task` | **PRO_CPU(0)**〔v1.5 由 APP_CPU 迁入，P1-4a〕 | 2 | 4096 | 200 ms 读超时（`portMAX_DELAY` 已于阶段 2 移除） | ✅ | `main.c:2010` / 创建于 `main.c:2198` |
| `app_main` | 0 | 1 | 3584 | 引导看门狗循环后 `vTaskDelete` | — | `main.c:1826` / 删除于 `main.c:2089` |
| LVGL 端口任务 | 由 `esp_lvgl_port` 自建（**未绑定核**，`task_affinity = -1`） | — | — | `LV_DEF_REFR_PERIOD` | — | `gui.c:702`（`lvgl_port_init`）|
| IDLE0 / IDLE1 | 0 / 1 | 0 | — | — | ✅（自动） | IDF 自动创建 |

**TWDT 订阅面**：3 个显式订阅的业务任务 + 2 个自动订阅的空闲任务。
`app_main` 在 `vTaskDelete(NULL)` 前不订阅（生命周期短，无需）。

> **`imu_source_task` 为什么不订阅 TWDT**：它的实时性要求远低于直觉值 ——
> 硬件 FIFO 可存 682 帧 ≈ **6.8 s**，水印 50 帧即 500 ms 才需读一次，
> 即使被拖到 2 s 才读也远未溢出（裕度 10 倍以上）。而把它放在主循环**之下**
> 换来一条更重要的保障：**它再怎么出 bug 也饿不死主循环与同核 idle**，
> 系统最坏是"IMU 数据变旧"而不是重启。这与"优先级必须高于主循环才能及时排空"
> 的早期设计（曾因排空循环无出口 ⇒ 5 s 内 idle 得不到时间片 ⇒ TWDT 复位，
> 设备每 1~5 s 重启一次）**恰好相反**，详见 `imu_source.h` 的 `IMU_SOURCE_TASK_PRIO`。

**关键宏**：`CONFIG_FREERTOS_HZ=100`（1 tick = 10 ms），`CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`。

### 1.2 数据流

```
〔v1.4 主路径：FIFO + INT1，`APP_IMU_FIFO_SOURCE=1`，见 §八〕
LSM6DS3 硬件FIFO(ODR 104Hz，写入基准 100Hz)
   --水印50帧--> GPIO46 INT1 --> lsm6ds3_int1_isr(main.c:308) --vTaskNotifyGiveFromISR-->
   imu_source_task --SPI 40MHz/Mode3/10MHz 批量读(≈300B/批, 2次/s)--> 解帧+换算+扣零偏
   --> 无锁环形缓冲(seq 序号发布) --> [主循环每拍纯内存读 imu_source_get_latest()]
   --> 互补滤波(alpha=0.98, dt=实测) --> gui_update_attitude/gyro
   --> [lvgl_port_lock] --> LVGL 脏区 --> SPI DMA --> LCD

〔v1.4 回退路径：FIFO 启动失败时自动走回 v1.3 形态〕
LSM6DS3 --SPI 14B单事务（主循环自己发）--> lsm6ds3_read_all() --> （后续同上）

AHT20/BMP280 --I2C(100kHz)--> 5s 边界触发 --> 非阻塞轮询 --> env_publish --> GUI 卡片
WiFi 事件 --> esp_event 回调 --> wifi_task 轮询 --> gui_update_status(1s 节流)

〔v1.4 新增〕陀螺温漂补偿：主循环每拍 (温度, 零偏) --> gyro_tempcal_feed()
   --> 采满自动拟合/稳态回退 --> NVS 落盘 + 立即投入修正
[阶段 2 新增] 各业务任务 success 分支 --> heartbeat_mark(HB_xxx) --> 1Hz 诊断节拍比对预算 --> 假活告警
[阶段 2 新增] 各业务任务每拍 --> twdt_feed(task_out_handle) --> 预检 status --> esp_task_wdt_reset()
```

> **v1.4 的关键变化**：主循环已**完全不再发 SPI 事务**取 IMU。
> 事务次数从 20 次/s（14 B 小事务）降到 **2 次/s**（300 B 大事务），
> 且小事务的 CS 拉低/命令字节开销被摊薄。这同时消掉了"主循环节奏被 SPI 绑架"
> 与"SPI 排队拖慢刷屏"两个耦合（两处都由与 LCD 共享 `LCD_HOST` 引起）。

### 1.3 已有的稳健性设计（值得保留）

代码里已经沉淀了不少正确做法，架构演进必须保留：

- **`vTaskDelayUntil` 绝对节拍**：`main.c:1304`，避免累积漂移（设计说明见 `main.c:1067`）。
- **非阻塞传感器轮询**：AHT20 触发/读数分离（`main.c:722` 触发、`main.c:540` 轮询状态机），单次转换 80 ms 不再阻塞 50 ms 主循环。此前的阻塞式等待已被重构掉（重构说明见 `main.c:486`）。
  **〔阶段 1 扩展〕** BMP280 也改为同构的 `start_measurement()` + `poll_measurement()` 状态机，
  环境量通道彻底无阻塞（无需新增驱动 API）（`main.c:496` 起注释、`main.c:1288` 调用点）。
- **任务创建返回值检查**：三个任务的成功数上报到引导页，避免"任务没起来只能翻日志"（`main.c:1641-1660`）。
- **引导页看门狗三重机制**：动画下限 floor（每 100 ms +3%）、完成判定（两半边 100% 且 ≥2000 ms）、超时兜底（16000 ms）——`main.c:1724-1772`。
- **`SPI 总线所有权明确**：`lcd.c` 唯一初始化，`ESP_ERR_INVALID_STATE` 复用分支（`lcd.c:62`）。
- **绘制缓冲三方一致强约束**：`LCD_DRAW_BUFF_LINES 40` 同时约束 SPI `max_transfer_sz`、LVGL `buffer_size`、自检 DMA 缓冲。
- **〔阶段 2 新增〕喂狗点=语义关口**：心跳喂狗点一律置于 **success 分支内**（如姿态源的"帧读回 → 解算 → GUI 已接受"三件事都发生），绝不放循环末尾 —— 放末尾会退化成纯任务存活检测。
- **〔阶段 2 新增〕"从未成功"是合法态**：`s_last_ok_us == 0` 时永不判停滞（没配路由器 / 没插传感器），**宁漏报不误报**。
- **〔阶段 2 新增〕预算有编译期下界**：`_Static_assert` 强制各源预算 **≥ 4× 预期产出周期**，防止后续调参把余量改没。
- **〔阶段 2 新增〕句柄单一来源**：`twdt.c` 是唯一订阅封装点，入参即 `xTaskCreate*` 的 out 参数，全程无 `xTaskGetHandle()`（见 §已知陷阱 3）。

---

## 二、实时性与稳定性风险清单

按严重度排序。每条附**证据**与**后果**。

### R1 — 任务看门狗覆盖面不足（~~严重~~ → ✅ 已闭环，2026-09-20）

> **2026-09-19 修订**：原标题为「任务看门狗形同虚设」，措辞过重，容易被误读为"完全没有看门狗保护"。
> 依据 ESP-IDF v6.0.3 官方《Watchdogs》手册核对后更正为「覆盖面不足」，并补充了超时预算的量化分析。
> 详见 §阶段 2 的「前置评估」小节。
>
> **2026-09-20 状态更新：本风险已完全闭环**（阶段 1 → 2(a) → 2(b) → 2(c) 全部上板验收）。
> 下方「证据」保留为**修复前的历史基线**，当前状态见本节末「闭环结果」。

**证据（2026-09-19 修复前基线）**

```
sdkconfig:2055  CONFIG_ESP_TASK_WDT_EN=y
sdkconfig:2057  CONFIG_ESP_TASK_WDT_INIT=y
sdkconfig:2059  # CONFIG_ESP_TASK_WDT_PANIC is not set     ← 已改为 =y
sdkconfig:2061  CONFIG_ESP_TASK_WDT_TIMEOUT_S=5
sdkconfig:2063  CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y
sdkconfig:2065  CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1=y
```

且 `main/` 全目录 **grep `esp_task_wdt` 零命中**，即应用侧既没有 `esp_task_wdt_add()`，也没有对 `sensor_display_task` / `wifi_task` 调用 `esp_task_wdt_reset()`。

**准确的风险描述**（三层，逐层递进）

1. **空闲任务层已在保护**。手册："`CONFIG_ESP_TASK_WDT_INIT` — the TWDT is initialized automatically during startup"，
   且两个 `CHECK_IDLE_TASK_CPU*=y` 已订阅空闲任务 ⇒ 这一层**当前是生效的**。

2. **但业务任务层是盲区**。TWDT 的机制是"看谁在喂狗"。本项目三个常驻任务
   （`wifi_task` prio 4 / `sensor_display_task` prio 3 / `usb_serial_jtag_task` prio 2）
   **全部落在 APP_CPU（core 1）**，且各自都会定期阻塞让出（10 s / 50 ms / 10 ms 轮询）
   ⇒ **core 1 的空闲任务持续在跑、持续喂狗**。
   因此：**主循环还在转 ⇒ TWDT 永不超时；真的卡死时，卡住的任务往往仍持 CPU 却在喂狗**。
   "喂狗即安全"在本项目失效。

3. **超时后不重启**。`PANIC is not set` ⇒ 手册："simply print a warning and a backtrace
   before continuing running the app"。所以即使真触发了，也**不会自动恢复**。

**修复结论**：R1 的修复重点**不是"开 panic"**，而是
① 消除会让主循环长时间不让出的阻塞路径（阶段 1）；② 补 L3 应用级心跳以捕捉"假活"
（阶段 2.4，这是本项目唯一能覆盖主要故障模式的手段）。
**上述两步完成并验收后**，2(c) 的 `PANIC` 才具备开启条件 —— 实测确认此顺序正确（见下）。

---

#### R1 闭环结果（2026-09-20，全部上板验收）

| 子阶段 | 内容 | 验收结论 |
|---|---|---|
| **阶段 1** | `dt` 改 `esp_timer_get_time()` + 钳制；BMP280 改异步状态机 | ✅ 最坏单拍 3060 → **1010 ms**；积分步长不再系统性偏小。见 `.workbuddy/stage1_验收报告.md` |
| **2(a)** | 三个业务任务订阅 TWDT（`twdt.c` 唯一封装点） | ✅ `s_subscribed=3`、TWDT 0 次、`E` 级 0 条 |
| **2(b)** | L3 应用级心跳闸门（`heartbeat.c`，纯软件） | ✅ 三路计数器正常，防"假活"手段落地 |
| **2(c)** | `CONFIG_ESP_TASK_WDT_PANIC=y` | ✅ **360 s 短测 + 8 h 过夜 soak 双双通过** |

**关键修正：TWDT 只有「一个」全局超时（原设计假设被推翻）**

源码依据 `task_wdt_impl_timergroup.c`：`wdt_hal_config_stage(..., config->timeout_ms * 2, ...)`，
`timeout_ms` 来自**全局唯一**的 `esp_task_wdt_config_t`；`esp_task_wdt.h` **无 per-task / per-user 超时参数**。
且 `esp_task_wdt_reset_user()` = `if (all_reset) task_wdt_timer_feed();` —— **所有条目本轮都喂过才喂硬件**。

⇒ **任一源产出周期慢于全局 timeout ⇒ 计时器永远喂不上 ⇒ 无条件周期性误报**。
`esp_task_wdt_add_user()` **做不了"多档超时"**（实测：30 s 预算的源 3 s 就报、120 s 的每 ~5 s 报）。
要"每源独立预算"**必须自研软件闸门** —— 这正是 2(b) L3 心跳采用自研实现、而非复用 TWDT 的原因。

**超时预算（阶段 1 修复后实测）**

| 项目 | 实测值 | 相对 5 s 阈值余量 |
|---|---|---|
| 最坏单拍不让出 | **≈1010 ms**（1 次 I2C 事务锁超时 1000 ms + ~10 ms） | **~5×** |
| 最坏喂狗间隔 | **500 ms**（`wifi_task` 稳态切片；原为 10000 ms 整段） | **~10×** |

**8 小时过夜 soak 结果（2026-09-20 02:33–10:33，10.19 MB / 28,807 行，零串口中断）**

| 判据 | 实测 |
|---|---|
| TWDT 触发 / 意外重启 / panic / `E` 级 / 假活告警 | **全 0** |
| 启动横幅数 | **1** ⇒ 8 h 零重启 |
| **IMU 每秒窗口增量** | **28,796 / 28,796 恰为 20**，增量分布是**单值** `{20: 28796}` |
| 业务速率 | 20.0000 / 0.4000 / 0.1000 Hz，与 360 s 基线**完全一致** |
| 资源 | 堆 98K→98K、最大块 31K、PSRAM 7719K **零漂移**；栈余量恒为常数 |
| 黑匣子 `TWDT超时` | **59，零增长**（历史遗留值，最直接反证） |

> 完整报告见 `.workbuddy/soak_report.md`；前置审计见 `.workbuddy/panic_audit.md`。
> ⚠️ 本次为**长稳性验证**，非故障注入。"PANIC 能被触发"仍属逻辑推断，未做人为阻塞注入实测。

### R2 — 栈深度全凭估算，无运行时水位监测（高 → ✅ 已闭环）

**证据（修复前）**：`SENSOR_TASK_STACK_SIZE 8192`（`main.c:72`）、`WIFI_TASK_STACK_SIZE 4096`（`main.c:71`），但全工程 grep `xTaskGetStackHighWaterMark` **零命中**。

**后果**：`sensor_display_task` 里跑 `atan2f`/`sqrtf`、`snprintf`、多层 LVGL 调用链，8 KB 是拍脑袋值。栈溢出在 FreeRTOS 下表现为**随机踩踏相邻内存**，症状是诡异的变量被改写或 `Guru Meditation`，极难定位。没有水位数据，就无法知道余量是 3 KB 还是 200 B。

另：`CONFIG_ESP_MAIN_TASK_STACK_SIZE=3584`（`sdkconfig.backup:1972`），而 `app_main` 承担看门狗循环 + 按钮注册 + `snprintf`，余量同样未知。

> **✅ 2026-09-20 闭环（阶段 0.2 落地 + 8 h soak 验证）**
>
> 已实现**显式句柄登记**的栈水位上报（`diag.c:288-298`，规避按名字反查坑），1 Hz 打印。
> **8 小时实测全程最小值（恒定，无漂移）**：
>
> | 任务 | 栈余量 | 占比（对分配栈） |
> |---|---|---|
> | `wifi_task` | **2,104 B** | 4096 B 的 51% 剩余 |
> | `sensor_display_task` | **6,224 B** | 8192 B 的 76% 剩余 |
> | `usb_serial_jtag_task` | **1,836 B** | — |
> | `app_main` | **2,240 B** | 3584 B 的 63% 剩余 |
>
> 结论：**8 h 内四项水位全部为固定常数**（非最小值触底后波动，而是自始至终未变），
> 无栈溢出趋势。余量最紧的是 `usb_serial_jtag_task`（1,836 B），仍有安全裕度。
> 原"8 KB 是拍脑袋值"的担忧已被实测排除。

### R3 — 50 ms 主循环内含最长 200 ms 的阻塞（高）

**证据**（⚠️ 以下为**阶段 1 修复前**的代码形态，该阻塞已被状态机重构掉，原行号不再指向现存代码；对应现址：节拍 `main.c:1058`、环境量分支 `main.c:1268`）：原先节拍 50 ms；每 100 拍进入环境量分支，其中 `vTaskDelay(2)`（20 ms）+ 最多 3 次 `vTaskDelay(1)`（30 ms），叠加 `bmp280_read_float` 的 I2C 事务（100 kHz 下读 6 字节 + 开销，量级 1~2 ms）与 AHT20 触发事务。

**后果**：每 5 s 有一拍实际耗时可达 **50~60 ms**（超预算 10~20%），此时 `vTaskDelayUntil` 会**立即返回**以追赶进度，姿态解算出现一次时间抖动；更关键的是 `dt` 仍被硬编码为 `0.05f`（阶段 1 前位于 `main.c:896`，现址 `main.c:1066` 留有重构说明、`main.c:1110` 为现实现），**实际积分步长与名义值不符**，导致该拍姿态角度多算。虽然 yaw 是纯积分，误差会永久累积。当前缓解是"每 5 s 只错一拍"，但架构上应当消除。

> **注意**：此风险的根因是"**循环内阻塞**"，不是"tick 粒度粗"。在 `CONFIG_FREERTOS_HZ=100` 下，`vTaskDelay(2)` 恰好是 20 ms 属巧合而非设计（阶段 1 前位于 `main.c:1049` 的注释亦承认依赖 HZ=100，该注释现移至 `main.c:497`/`1284`）。**修复方向是消除阻塞（§3.3 状态机），而非提升 tick 率**——后者反而会打破现有 `vTaskDelay(1)="/10 ms"` 的隐含约定。

### R4 — 姿态解算用名义 dt，无真实时间戳（高）

**证据**（修复前形态）：`const float dt = 0.05f;` 为编译期常量、直接 `roll + gx * dt`。现址：`main.c:1066` 起为重构说明，`main.c:1114` 为改用实测 dt 后的积分式。

**后果**：任何调度抖动（R3、长事务、WiFi 射频抢占）都会使积分步长失真。`alpha=0.98` 的互补滤波对步长不敏感（低频校正），但**陀螺积分项对步长线性敏感**——20 Hz 下抖动 10 ms 即 20% 角度误差。且 yaw 无磁力计校正，误差永久保留。同时 `gui_update_status` 里上报的 `imu_rate_hz`（`main.c:1200`）说明采样率本身就会波动，却未反馈到 `dt`。

> **修复方案与 tick 率解耦**：用 `xTaskGetTickCount()` 测量真实 delta 并钳制到 [5 ms, 100 ms] 即可。此方案在 HZ=100（10 ms 粒度）与 HZ=1000（1 ms 粒度）下**都正确**，只是抖动上界不同。因此**无需改动 `CONFIG_FREERTOS_HZ`**。

### R5 — 无线任务与传感器任务在核分配上互相干扰（中 → 🔶 部分闭环，2026-09-20 深夜）

**证据**：`wifi_task` 在 PRO_CPU(0) prio 4；`sensor_display_task` 在 APP_CPU(1) prio 3；`usb_serial_jtag_task` 在 APP_CPU(1) prio 2。

**后果**：
1. WiFi 任务优先级高于传感器任务，但**在另一个核**，所以不直接抢占；然而 WiFi 的射频中断（`CONFIG_ESP_INT_WDT` 存在，说明中断路径敏感）与 SNTP 回调会产生跨核 IPI 与缓存抖动，间接影响 APP_CPU。
2. `usb_serial_jtag_task`（prio 2）与 `sensor_display_task`（prio 3）**同核**：USB 回显若被大量数据灌满，会挤占传感器任务的调度窗口。虽然是低优先级，但 USB Serial/JTAG 驱动的中断处理不受任务优先级约束。
3. **LVGL 任务由 `esp_lvgl_port` 创建，核与优先级未显式指定**（`gui.c:701` 用默认 `ESP_LVGL_PORT_INIT_CONFIG()`）。它需要与 `sensor_display_task` 争抢 `lvgl_port_lock`，而 `sensor_display_task` 每 50 ms 都要拿这把锁刷 GUI——**锁竞争路径未做延迟上界分析**。

> **🔶 2026-09-20 深夜部分闭环 —— 第 2 条已消除（P1-4a）**
>
> `usb_serial_jtag_task` 由 `APP_CPU_NUM` 迁到 `PRO_CPU_NUM`（`xTaskCreatePinnedToCore` 的最后一个实参，
> **只改核绑定**：优先级 2、栈 4096、200 ms 读超时全部未动）。迁移后的分工：
>
> | 核 | 任务 | 性质 |
> |---|---|---|
> | core0 (PRO) | `wifi_task` prio 4、**`usb_serial_jtag_task` prio 2** | 无线 + 日志汇 |
> | core1 (APP) | `sensor_display_task` prio 3、`imu_source_task`、LVGL 任务 | **纯实时链** |
>
> 理由：`usb_serial_jtag_task` 是一个**日志汇**（USB 控制台回显 + ringlog 回吐），突发时会连续占用
> CPU 一段时间；此前与实时链同挤 core1，正是本条风险的形态。迁移后：
> · core1 不再被日志突发打断；· core0 上 WiFi 优先级(4) > 日志汇(2)，无线不被拖慢。
>
> 实测（`log_p14_health.txt`）：`USB_SERIAL_JTAG task started on core 0`、
> 栈余量 `usb:1780B`（迁移前 1900 B，同量级）、零 E 级、零 TWDT、引导耗时 2330 ms **与迁移前完全一致**。
>
> **仍未处理**：第 1 条（跨核 IPI/缓存抖动，无观测手段量化）与第 3 条（LVGL 锁竞争上界）。
> 两者都**没有可观测的故障现象**，按 §四·阶段 3 的再评估建议，**先补量化判据再决定是否动手**。

### R6 — 错误处理策略不统一，存在"静默降级"与"硬崩"两极（中 → ✅ 已闭环，2026-09-20 深夜）

**证据**：
- 硬崩派：`wifi.c:68-107` 连续 7 处 `ESP_ERROR_CHECK`（`nvs_flash_erase/init`、`esp_netif_init`、`esp_event_loop_create_default`、`esp_wifi_init`、`esp_wifi_set_mode/config/start`）。**任何一处失败直接 abort 重启**。
- 静默派：`main.c:905` BMP280 `init_desc` 失败仅 `ESP_LOGW` + `return`（在引导页留一行红字）；`main.c:923` `bmp280_init` 失败 `goto after_bmp280`（`main.c:937` 标签）继续跑。

**后果**：`wifi.c:74-107` 的 6 处 `ESP_ERROR_CHECK` 属"任一失败即 abort 重启"，在**稳定运行的设备上**这个策略其实可以接受（这些是启动期一次性初始化，失败本就无法继续）。**但需要注意**：它们运行在 `wifi_task` 内，abort 会重启整个系统——而 WiFi 初始化失败本可以降级为"无网络，其他功能照常"，代价不对等。

> **关于 `nvs_flash_erase()` 的更正**：`wifi.c:64-70` 的正确写法是：
> ```c
> esp_err_t ret = nvs_flash_init();
> if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
>     ESP_ERROR_CHECK(nvs_flash_erase());
>     ESP_ERROR_CHECK(nvs_flash_init());
> }
> ```
> **擦除已被条件判断保护**，只在 NVS 分区确实损坏/版本不匹配时才执行——这正是 ESP-IDF 官方推荐写法，**不存在"无条件擦除"问题**。此处不构成风险，仅建议补一行 `ESP_LOGW` 记录擦除原因（便于事后判断为何丢了配置）。原文档措辞过重，特此更正。

传感器侧的静默降级虽然避免了崩溃，但**降级状态没有上报到任何可观测的地方**（除引导页一次性文字），主界面只能靠"卡片数值不更新"间接判断 —— ~~这一条仍然成立~~。

> **✅ 2026-09-20 深夜闭环（P1-4b）—— 降级状态现在有两条上报通道**
>
> §3.5-3 原计划是一个独立接口 `gui_set_sensor_health()`。实现时改为**随 `gui_status_t` 一起传递**
> （新增 `uint8_t sensor_health` 位图 + `GUI_HEALTH_*` 位定义），好处有三：
> ① 少一条接口；② 与状态栏在**同一次刷新**内写入，天然不会出现"RSSI 是这一秒的、健康位是上一秒的"错位；
> ③ 自动复用既有的更新节流键，不多出一次全屏重画。
>
> **位定义与判据**（`main/gui.h`）：
>
> | 位 | 含义 | 判据 | 时会语义 |
> |---|---|---|---|
> | `GUI_HEALTH_IMU_DOWN` | IMU 读取失败 / FIFO 停摆 | `heartbeat_liveness()` 里 `HB_SENSOR_ATTITUDE` 停滞 | 可自愈 |
> | `GUI_HEALTH_IMU_OVERRUN` | FIFO 溢出（批读跟不上） | `imu_source_get_status().overrun_count` **本秒内是否增长** | 可自愈 |
> | `GUI_HEALTH_BMP280_DOWN` | BMP280 不存在/无应答 | `s_bmp280_present` | **永久**（事实） |
> | `GUI_HEALTH_AHT20_DOWN` | AHT20 不存在/无应答 | `s_aht20_present` | **永久**（事实） |
> | `GUI_HEALTH_ENV_STALL` | 环境量停滞（两器件都不出数） | `HB_ENV_MEASUREMENT` 停滞 | 可自愈 |
>
> 🔴 **溢出判据刻意用"本秒内计数是否增长"，而不是"累计值 > 0"**：累计值一旦 >0 就永远非 0，
> 会把一次瞬时溢出永久显示成故障。两类判据的时会语义不同，代码里已注释标明，不要混。
>
> **显示策略（关键取舍：正常路径逐像素不变）**：
> · 状态栏正中一个红色 `!`（14 号，"!" 字形宽约 4px；两侧标签约占 113px + 110px，中间余量约 11px）；
> · 姿态仪全屏页③左上角一个**故障短码**（`!IMU` / `!OVF` / `!BMP280` / `!AHT20` / `!ENV`，按严重度取最高位）；
> · **健康（0）时两处标签文本均为空串 ⇒ 标签宽度 0 ⇒ 布局与接入前完全一致**。
>   这正是"为了加观测而改了已验收界面"这一风险被消除的方式 —— 不需要肉眼比对就能论证布局不变。
> · 屏幕上只有一个 `!` / 一个短码，**完整位图只在串口日志里**（变化时打一条，不是每秒打）。
>
> **实测证据**：
> · `log_p14_health.txt`：正常板上 `I (3546) MAIN: 传感器健康位: 0x00 全部正常（首次检查）`，**仅一条**（变化触发不刷屏）；
> · `log_p14_health_drill.txt`：演练注入 `APP_HEALTH_DRILL=1` 后 `W (3516) MAIN: 传感器健康位: 0x04 BMP280_MISSING`，
>   LVGL 标记更新路径连续运行 25 s **零 E 级、零断言**、栈余量/堆水位不变。
>
> ⚠️ **`APP_HEALTH_DRILL` 存在的理由值得记下来**：正常板子上三个器件都在 ⇒ `sensor_health` 恒为 0
> ⇒ **标记路径永远不会被执行**。这正是"正常布局零改动"的实现代价。不做一次注入，
> 就无法区分"链路正确但没触发"与"链路根本没接上"。验收后该开关已还原为 0 并重新烧录。
>
> ✅ **人工目视确认通过（v1.5.1，2026-09-20）**：`!` 与左右两个标签的实际间距、以及页面③上短码与居中标题的间距**均正常**。
> （原为待确认项：两者都基于 14 号字宽估算，正常状态下标记不可见、无法在日志里验证；已由用户现场核对。）

### R7 — 无重连/自愈的状态机，WiFi 异常靠"补授时"兜底（中 → ✅ 已闭环，2026-09-20 深夜）

**修复前证据**：`main.c:823` 起保活循环 `vTaskDelay(pdMS_TO_TICKS(10000))`，内部在授时未成功时最多重试 12 次。

**后果**：只处理了"授时失败"一种异常。WiFi 掉线、DHCP 租约过期、IP 变化、AP 重启等场景**无重连逻辑**（`wifi.c` 有 `wifi_reconnect()` 接口但主循环未调用）。长期运行（数天）后 WiFi 断连是常态。

> **✅ 闭环结果 —— P1-5 重连状态机（`main/wifi.c`，2026-09-20 深夜）**
>
> **原实现为什么不够**：`wifi.c` 只在断开事件里做一件事 —— 无条件 `esp_wifi_connect()`。
> 它有四个与"长时间无人值守"直接相关的缺陷：
>
> | # | 缺陷 | 后果 |
> |---|---|---|
> | 1 | **无退避** | AP 不可达时以驱动允许的最高频率空转：日志刷屏 + 射频长时间满功率 + 耗电上升 |
> | 2 | **返回码被丢弃** | 一旦 `esp_wifi_connect()` 返回 `ESP_ERR_WIFI_STATE` 之类错误，**再没有任何东西会重试** ⇒ 永久离线，且日志上看不出异常 |
> | 3 | **无状态可见性** | 外部只有布尔 `s_connected`，无法区分"正在连 / 在退避等 / 已放弃" |
> | 4 | **破坏"主动断开"语义** | `wifi_disconnect()` 之后会被自动重连立刻拉回来，调用者无法真正停下来 |
>
> **新状态机（4 态）**：`IDLE → CONNECTING → CONNECTED`，失败路径统一进 `BACKOFF`。
> · 退避 = `min(500ms << 连续失败次数, 30s)`，**成功一次即完全归零**；
> · **连接看门狗** 45 s：停在 `CONNECTING` 且期间**既无 GOT_IP 也无 DISCONNECTED** ⇒ 判本次失败并重连
>   （驱动该报却没报的少数场景；不兜底则状态机永远卡在 CONNECTING ⇒ 静默离线的又一种"假活"）；
> · 日志节流：重连尝试 INFO 只在前 5 次与每 10 次打一条，"已断开"W 逐条打（其频率已被退避压到 ≤2 次/分钟）。
>
> **🔴 关键设计取舍：不新增任务、不新增定时器。**
> 状态机时钟由 `wifi_task` **既有的**两个循环提供（引导期 100 ms 轮询、稳态 500 ms 分片，两处都调
> `wifi_reconnect_tick()`）。`wifi_task` 本来就被 TWDT 订阅（喂狗间隔 ≤500 ms），
> 因此"状态机时钟停了"必然被 L1 看门狗抓住，无需再加一层心跳 —— 沿用"只增不改"原则。
>
> **两次故障注入实测**（`WIFI_RECONNECT_DRILL`，定义在 `main/wifi.h`）：
>
> *演练 1 = 开机 30 s 后强制断开一次*（`.workbuddy/log_p15_drill1.txt`，验证恢复路径）：
> ```
> t=31056  【P1-5 演练】强制断开一次（自动重连保持打开）
> t=31066  已断开：reason=8（当时状态 CONNECTED）      ← 状态可见性生效
> t=31076  退避 500 ms 后重连（连续失败 1 次）          ← 首次退避 = 基线值
> t=32066  发起连接（第 1 次，连续失败 1 次）           ← 退避到点后重连
> t=33446  已连接，IP: 192.168.1.4（本次共发起 1 次连接）← 恢复，计数归零
> ```
> 断开→恢复 **2380 ms**；此后 RSSI/时间/`hb_wifi_link` 正常推进、IMU 心跳无中断、零 E 级。
>
> *演练 2 = 用不存在的 SSID 启动*（`.workbuddy/log_p15_drill2.txt`，验证退避曲线 + 节流）：
>
> | 连续失败 | 退避（日志） | 实测相邻两次断开间隔 | 反推 |
> |---|---|---|---|
> | 1 | 500 ms | 2910 ms | 500 + 扫描失败 ~2410 |
> | 2 | 1000 ms | 3500 ms | 1000 + ~2500 |
> | 3 | 2000 ms | 4600 ms | 2000 + ~2600 |
> | 4 | 4000 ms | 6500 ms | 4000 + ~2500 |
> | 5 | 8000 ms | 10500 ms | 8000 + ~2500 |
> | 6 | *(节流，未打印)* | **18500 ms** | 16000 + ~2500 ← 反推验证 |
> | 7 | 30000 ms（封顶） | 32500 ms | 30000 + ~2500 |
> | 8~10 | *(节流)* | 32500 ms | 恒定封顶 |
>
> 📌 **节流后仍能独立验证退避曲线**：即使日志被节流，"断开事件的时间间隔"也能反推出退避值
> （18500 = 16000+2500、32500 = 30000+2500）—— 这是本次实测最有价值的一点。
>
> **实测收益**：AP 永久不可达时，日志频率从"每 ~2.5 s 一条"（旧实现 = 每次扫描失败就重连）
> 降到"每 ~32.5 s 两条"，**降低 13 倍且稳定封顶**；190 s 内经历 **11 次**重连全过程，
> **零 E 级、零 panic、零 TWDT**，IMU 心跳 3740 帧（≈19.8 Hz）零影响。
>
> **心跳契约同时被反向验证**：整场演练 `hb_wifi_link` 计数恒为 **0**、`假活告警` 触发 **0** 次 ——
> 符合 `heartbeat.h` 的"**从未成功过 ⇒ 不报**"约定（宁漏报不误报）。这条契约此前只有代码，
> 现在有了"从未成功过"场景的真实数据。

### R8 — 内存布局缺乏长期运行验证（中 → 部分闭环：长期运行已验，PSRAM 碎片仍未验）

**证据**：`sdkconfig.defaults:32` `CONFIG_LV_USE_CLIB_MALLOC=y`、`:34` `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`、`:13` `CONFIG_SPIRAM_RODATA=y`。

**后果**：CLIB malloc + PSRAM 是正确方向（已修复 `ESP_ERR_NO_MEM` at `wifi.c:88`），但产生了新的风险面：
1. LVGL 对象频繁创建/删除（`gui_boot_log` 里 `lv_obj_delete` + `memmove`，`gui.c` 日志行上限 14 行）会在 PSRAM 上造成**碎片**。
2. **无 heap 水位/碎片监测**：全工程 grep `heap_caps_get_free_size` / `heap_caps_get_largest_free_block` 零命中。长期运行后碎片化导致分配失败无法预警。
3. `CONFIG_SPIRAM_RODATA=y` 把只读数据放 PSRAM，**PSRAM 访问延迟远高于内部 RAM**，且 Octal PSRAM@80 MHz 存在带宽争用（与 LCD SPI DMA 共享外部总线时序窗口）。

> **✅ 2026-09-20 部分闭环（阶段 0.1 落地 + 8 h soak 验证）**
>
> 第 2 点的"无水位监测"已修复：`diag.c:304-317` 上报 `free_size` / `largest_free_block` / 历史最低值。
> **8 小时实测**：
>
> | 资源 | 全程最小值 | 首 → 末 | 漂移 |
> |---|---|---|---|
> | 内部堆 | 96 K（mean 98 K） | 98 K → 98 K | **+0 K** |
> | 内部最大块 | 31 K | 31 K → 31 K | **+0 K** |
> | PSRAM | 7,719 K | 7,719 K → 7,719 K | **+0 K** |
> | 单步下跌 >8 K 的次数 | **0** | — | — |
>
> **分段均值（首/中/末 10%）完全相同**（int=98.00K、块=31.00K）⇒ **8 h 无堆泄漏**。
> 内部最大块恒定 31 K ⇒ **无碎片化恶化**（这是本风险最关心的指标）。
>
> **仍未覆盖**：8 h 不足以暴露 PSRAM 的**长周期**碎片累积（LVGL 对象的创建/删除
> 若存在慢速累积，可能需要数天乃至断电重启周期的量级）。
> ⇒ 建议后续把 soak 延长到 72 h 或用 `heap_caps_print_heap_info()` 周期性快照做趋势分析。
> 第 3 点（PSRAM 带宽争用）本次未测，属性能议题而非稳定性议题。

### R9 — 中断路径已被注释，IMU 退化为轮询（低~~，但影响架构选择~~ → ✅ 已闭环，2026-09-20 晚）

**证据（v1.3 时的形态，已不再是现状）**：`main.c:1354-1360` GPIO ISR 注册全部注释；`main.c:232` `lsm6ds3_int1_isr` 定义被 `__attribute__((unused))` 标记；FIFO 任务 `main.c:1383` 创建被注释；`main.c:1127` 起 `lsm6ds3_fifo` 整个函数体被注释。

**当时的后果**：20 Hz 软件轮询。对姿态仪够用，但**丧失了抖动改善手段**——若未来要求更高采样率或确定性采样，FIFO + 中断是唯一正解，而这条路径是"有代码但未启用"的灰区，需明确决策。

---

#### R9 闭环结果（2026-09-20 晚，已上板验收）

**决策：选方案 B（FIFO + INT1 硬件批采）并落地为独立组件 `components/imu_source/`。**
不再是"有代码被注释"，而是**新的默认路径**（`APP_IMU_FIFO_SOURCE=1`，`main.c:99`）。

| 项目 | 实现 |
|---|---|
| 传感器 ODR | **104 Hz**（写 `CTRL1_XL`/`CTRL2_G`） |
| FIFO 写入基准率 | **100 Hz**（写 `FIFO_CTRL5[6:3]`） |
| 水印 | **50 帧** ⇒ 约 500 ms 一批，即 **2 次/s** SPI 大事务（≈300 B） |
| INT1 | **GPIO46**，ISR 只做 `vTaskNotifyGiveFromISR`（IRAM 安全、无阻塞） |
| 消费者接口 | `imu_source_get_latest()`：**无锁、无阻塞、纯内存**；seq 双读校验消除撕裂 |
| 任务 | `imu_source_task`，APP_CPU、**优先级 2（低于主循环）**、栈 4096 |
| 失败处理 | `init()` 返回错误 ⇒ **自动回退**直读路径；运行时用 `s_imu_fifo_ready` 判定**是否真的产出过数据**（编译期开关只表达"想用 FIFO"） |
| 温度 | FIFO **不含**温度通道 ⇒ 批读时顺带读一次 `OUT_TEMP_L`，**批内 50 帧共用同一温度**（温度是慢变量，500 ms 内变化 <0.01 ℃，物理上正确而非近似） |

> ⚠️ **实施中踩到并修掉的两个真实缺陷**（均导致过设备级故障，已写入组件头注释）：
>
> 1. **两个访问者撞车 ⇒ 每 1~5 s 重启一次**。FIFO 任务与主循环直读回退路径**同时**
>    使用同一个 `spi_device_t` 句柄（FIFO 任务已开跑、而主循环的 `s_imu_fifo_ready`
>    还是 false ⇒ 这一拍仍走直读）⇒ `assert(ret_trans == trans_desc)` 在 `spi_master.c` 触发。
>    backtrace 指向 `sensor_display_task`，**看起来像主循环自己崩了**。
>    ⇒ 引入**递归互斥量**（`imu_source_lock_bus/unlock_bus`），凡碰 `lsm6ds3_t*` 的代码一律持锁，
>    锁失败**跳过本拍**而非硬访问。
> 2. **优先级方向搞反 ⇒ 紧循环饿死 idle**。早期把任务优先级设为 4（高于主循环）以求"及时排空"，
>    一旦排空循环退出条件写错即形成无出口紧循环 ⇒ CPU1 idle 5 s 拿不到时间片 ⇒ TWDT 复位。
>    ⇒ 降为 2（低于主循环），并给排空加**硬上限**（`IMU_SOURCE_MAX_DRAIN_ROUNDS=2`）。

> 📌 **对 R9「确定性采样」诉求的兑现程度**：唤醒由**硬件水印中断**触发，
> 抖动从软件轮询的 ±10 ms 量级降到 µs 级。但**姿态解算仍在主循环按 20 Hz 消费**，
> 取的是"最新一帧"而非逐帧消费 —— 这是刻意的（见 §八·设计取舍），
> 所以严格说来是"**采样确定性已获得，解算节拍仍由主循环决定**"。

**实测（板测，验收通过）**：FIFO 路径确认可用 `t=2870 ms`；稳态 `pub≈104/s`、
`bat=2/s`、`ovf=0`、`err=0`、`lvl=0`、`max=330`。见 §七 产物索引。

### R10 — 观测性缺失（中）

**证据**：仅靠 `ESP_LOGI` 串口输出（1 Hz 一行）。无运行时统计、无黑匣子、无故障记录。

**后果**：现场问题（偶发卡顿、计数器溢出、栈水位）无法回溯。`usb_serial_jtag_task` 只在连着电脑时可用；独立运行（USB 未接）时**完全无日志**，因为 USB Serial/JTAG 依赖主机枚举。

---

## 三、目标架构设计

设计原则：**在现有代码基础上渐进演进，不推翻重写**。

### 3.1 分层与职责边界

```
┌─────────────────────────────────────────────────────────┐
│ 应用编排层  app_main / supervisor                        │
│  · 启动序列与依赖排序  · 看门狗装配  · 健康聚合           │
├─────────────────────────────────────────────────────────┤
│ 领域服务层（纯逻辑，无阻塞调用）                          │
│  attitude_service (互补滤波/未来 Mahony)                  │
│  env_service (AHT20/BMP280 非阻塞状态机)                  │
│  time_service (SNTP + 时区)                              │
├─────────────────────────────────────────────────────────┤
│ 设备抽象层 DAL（每个设备一个 task 或纯轮询）              │
│  imu_dev  env_dev  display_dev  led_dev  net_dev         │
│  · 统一 esp_err_t + 错误分类  · 统一重试/退避策略         │
├─────────────────────────────────────────────────────────┤
│ 平台层 ESP-IDF 6.0.3 ｜ 总线仲裁 ｜ 内存策略 ｜ 看门狗     │
└─────────────────────────────────────────────────────────┘
```

**约束**：领域服务层不得直接调用 `vTaskDelay`/`xSemaphoreTake` 阻塞 API；阻塞只允许出现在 DAL 与 ESP-IDF 边界。

### 3.2 任务模型（目标）

保留三任务骨架，做**四处收敛**：

| 任务 | 核 | 优先级 | 周期 | 职责 | 变更点 |
|---|---|---|---|---|---|
| `imu_task` | APP_CPU(1) | **5** | 10 ms 或 FIFO 中断驱动 | SPI 读 IMU → 解算 → 发布姿态 | 从 `sensor_display_task` **拆分**出来，独立核上高优先级，消除 GUI 刷新的耦合 |
| `env_task` | APP_CPU(1) | 2 | 1 s 状态机 | AHT20/BMP280 非阻塞状态机 | 从 `sensor_display_task` 拆出，**彻底移除循环内 `vTaskDelay`**（改为 tick 分频状态机） |
| `ui_task` | APP_CPU(1) | 3 | 20 ms | 消费姿态/环境/状态，加锁刷 GUI | 从 `sensor_display_task` 拆出，成为唯一 LVGL 调用者 |
| `wifi_task` | PRO_CPU(0) | 4 | 事件驱动 | 连接/重连状态机 + SNTP | 增加重连状态机 |
| `usb_serial_jtag_task` | PRO_CPU(0) | 1 | 10 ms | 日志回显 | **迁到 core 0**，避免与实时任务同核 |

**核分配理由**：APP_CPU 承担全部实时链（IMU→UI），PRO_CPU 承担网络与日志。WiFi 协议栈默认可运行在 core 0，两者天然隔离。UI 与 IMU 同核但优先级错开（IMU prio 5 > UI prio 3），保证采样节拍不被 150×150 画布软光栅打扰。

> 若坚持"最小改动"，也可暂不拆分 `sensor_display_task`，但**必须**至少完成 §3.3 的 dt 真实化与 §3.4 的看门狗装配——这两项是稳定性刚需，与任务拆分解耦。

### 3.3 时间基准与 dt 真实化（解决 R3/R4）

**原则**：积分步长取真实经过时间，且做上下限钳制。

```c
/* 每拍记录上一拍 tick，用真实 delta 做积分，名义 period 仅用于调度 */
static TickType_t s_last_imu_tick;
#define IMU_DT_MIN_S 0.005f   /* 5 ms 下限，防 tick 抖动放大 */
#define IMU_DT_MAX_S 0.100f   /* 100 ms 上限，防长阻塞把 yaw 打飞 */

static inline float imu_dt_seconds(TickType_t now, TickType_t prev) {
    TickType_t d = now - prev;                    /* TickType_t 无符号，天然处理回绕 */
    float dt = (float)d * (float)portTICK_PERIOD_MS / 1000.0f;
    if (dt < IMU_DT_MIN_S) dt = IMU_DT_MIN_S;
    if (dt > IMU_DT_MAX_S) dt = IMU_DT_MAX_S;
    return dt;
}
```

**配套建议（重要：**不推荐**在现网运行稳定的前提下改动）**：将 `CONFIG_FREERTOS_HZ` 从 100 提升到 1000，属**可选优化，不是必需项**。

> **决策前提**：项目当前已烧录到真实 ESP32-S3 硬件并运行稳定（`sdkconfig.defaults` 中未覆盖 `FREERTOS_HZ`，实际值 100）。**"稳定"是最高优先级的既有资产**——凡是会改变系统时序基线的改动，都必须有明确收益才动。
>
> **结论：不建议现在改 `FREERTOS_HZ`。** 理由：
> 1. **§3.3 的 dt 真实化已经覆盖了主要风险**。R4（积分用名义步长）的根因是 `dt` 是编译期常量，而非 tick 粒度粗。改成真实测量 + 钳制后，无论 tick 是 10 ms 还是 1 ms，积分步长都是准的。tick 提升只是把**抖动**从 ±10 ms 降到 ±1 ms，属锦上添花。
> 2. **收益与风险不成比例**。改为 1000 会改变整个系统的时基：所有 `vTaskDelay(n)` 语义变化（现存 `main.c:697`（BMP280 转换轮询）与 `main.c:736`（I2C 让出总线）两处 `vTaskDelay(1)` 会从 10 ms 变 1 ms，其中 BMP280 轮询总等待从 30 ms 崩到 3 ms，**必须**同步改 `pdMS_TO_TICKS(10)`；另有一处原在 AHT20 轮询内，已随阶段 1 状态机重构移除）、`configTICK_RATE_HZ` 影响 `pdMS_TO_TICKS` 全部换算、上下文切换开销上升、LVGL 端口的刷新周期换算也受影响。在"已经稳定"的系统上动时基，等于把全部时序假设重新验证一遍。
> 3. **可测量的判据不足**。目前没有 tick 抖动的量化数据。若阶段 0 的观测能力落地后，测得 50 ms 节拍的实际抖动确实构成问题（如采样率长期偏离 20 Hz 超过 ±1 Hz），再评估也不迟。
>
> **若未来确实需要（有数据支撑时）**：改动清单是 `sdkconfig.defaults` 加 `CONFIG_FREERTOS_HZ=1000` **外加**全文复核所有 `vTaskDelay(1)` / `pdMS_TO_TICKS()` / `portTICK_PERIOD_MS` 换算。文档 §3.3 的 dt 钳制逻辑**与 tick 率解耦**，两种配置下都正确。

**消除 R3 的阻塞**：把环境量采集改为显式状态机，每拍只推进一个状态，绝不 `vTaskDelay`：

```c
typedef enum { ENV_IDLE, ENV_AHT_TRIG, ENV_AHT_WAIT, ENV_BMP_TRIG, ENV_BMP_WAIT, ENV_DONE } env_state_t;

/* 在 50 ms 主循环里：每拍 switch 推进一个状态；AHT 等待用"命中次数"而非 delay */
case ENV_AHT_WAIT:
    if (++s_env_wait_ticks >= AHT20_MEASURE_MIN_TICKS) {  /* 80ms / 50ms ≈ 2 拍 */
        ... poll ...
        s_env_state = ENV_BMP_TRIG;
    }
    break;
```

### 3.4 看门狗与故障恢复（解决 R1） ✅ 已落地

> **落地状态（2026-09-20）**：本节设计**已全部实现并上板验收**，
> 三级看门狗齐备，8 h 过夜 soak 零误报。详见 §R1 闭环结果。
> 实现文件：`main/twdt.c` + `main/twdt.h`（L1 订阅封装）、`main/heartbeat.c` + `main/heartbeat.h`（L3 心跳闸门）。

> **官方依据**（ESP-IDF v6.0.3《Watchdogs》· esp32s3）：
> - "`CONFIG_ESP_TASK_WDT_INIT` — the TWDT is initialized automatically during startup"
> - "`CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0` — CPU0 Idle task is subscribed to the TWDT during startup"
> - "On a TWDT timeout the default behaviour is to simply print a warning and a backtrace before continuing running the app."
> - "`esp_task_wdt_init()` must only be called after the scheduler is started."
> - 另注意手册提示：**擦除大块 Flash 耗时长，会触发 TWDT 超时**，必要时先调大 `TIMEOUT_S`。
>   本项目目前无运行时大块擦除（NVS 擦除仅发生在启动早期、且是条件路径），暂不受影响。

三级看门狗。**⚠️ 修正**：下表原始版本的"必须全部启用"过于绝对，且与本项目实际故障模式不匹配
（见 §阶段 2 前置评估：TWDT 对本项目存在天然盲区）。**L3 应视为必做项，而非可选补充**。

| 层级 | 手段 | 配置 | 监控对象 | 状态 |
|---|---|---|---|---|
| L1 任务级 | `esp_task_wdt_add()` + 每拍 `esp_task_wdt_reset()` | `CONFIG_ESP_TASK_WDT_TIMEOUT_S=5` | `wifi_task` / `sensor_display_task` / `usb_serial_jtag_task` | ✅ 已落地（`twdt.c`） |
| L1 全局 | `CONFIG_ESP_TASK_WDT_PANIC=y` | 同上 | 使超时触发 panic → 重启 | ✅ **已开启**（360 s + 8 h soak 双验证） |
| L2 中断级 | `CONFIG_ESP_INT_WDT`（已 y，实测 `TIMEOUT_MS=800`） | 保持 | 中断长时间关中断 | ✅ 既有 |
| **L3 应用级** | 心跳/健康寄存器（**自研软件闸门**，非 TWDT） | 自定义：姿态 2000 / 环境 30000 / WiFi 60000 ms | 任务逻辑卡死但仍在 reset 的"假活"——**本项目的核心盲区** | ✅ 已落地（`heartbeat.c`） |

> **修正**：原表写 `CONFIG_ESP_INT_WDT` timeout 300 ms，实测 `sdkconfig:2051` 为 **800 ms**，以实测为准。

> 🔴 **L1 实现时的决定性约束**：TWDT **只有「一个」全局超时**，
> 无法用 `esp_task_wdt_add_user()` 做"每源独立预算"（源码级证明见 §R1 闭环结果）。
> 因此 L1 只承担"任务级还在转吗"（超时 → 告警/复位），
> "每源产出周期是否新鲜"**必须**由 L3 自研闸门承担。二者职责不可混用。

**L1 装配代码骨架**（实际实现见 `main/twdt.c`，此处保留原设计意图）：

```c
/* 在任务体开头 */
esp_task_wdt_config_t wdt_cfg = {
    .timeout_ms = 5000,
    .idle_core_mask = (1 << portNUM_PROCESSORS) - 1,
    .trigger_panic = true,
};
/* 注意：ESP-IDF 开启 CONFIG_ESP_TASK_WDT_INIT 后已自动初始化，
   esp_task_wdt_init() 会返回 ESP_ERR_INVALID_STATE，需容忍 */
esp_err_t r = esp_task_wdt_init(&wdt_cfg);
if (r != ESP_OK && r != ESP_ERR_INVALID_STATE) { /* 上报 */ }
esp_task_wdt_add(NULL);   /* NULL = 当前任务 */
/* ... 循环内每拍 ... */
esp_task_wdt_reset();
```

**L3 应用级心跳**（防"假活"）：✅ **已实现，且比原设计更严格**。
原设计是 `imu_task` 递增计数、`ui_task` 每 20 拍比对；实际实现为
`heartbeat.c` 的**多源独立预算闸门**：每源维护 `s_last_ok_us` / `s_count` / `s_stalled`，
判定挂在**已有的 1 Hz 诊断节拍**上，每个停滞回合只报一次。

> **v1.6.3 口径澄清（纯注释）**：**心跳计数的"增量周期"不一定等于"业务事件周期"** ——
> 一个业务事件可能被**多个 success 点各喂一次**。实例：`HB_ENV_MEASUREMENT` 的测量周期是 5 s，
> 但 AHT20 与 BMP280 各完成一次各喂一次 ⇒ **计数按 0.4 Hz 增长**（实测 20.0000 / **0.4000** / 0.1000 Hz）。
> 判读增量时应看 **`{0, 2}` 分布**；**若出现 +1，那就是"只有一路器件在出数"的真实故障**，不是口径问题。
> 这也解释了为何 `s_desc[HB_ENV_MEASUREMENT].expect_ms = 5000` 无需修改：它描述测量周期，
> 而停滞判据用 `budget_ms`（30 s），二者正交。分析工具：`.workbuddy/hb_delta.py <log>`。


三条核心纪律（实现时不可违反）：
1. **喂狗点必须在 success 分支内（语义关口）**，绝不放循环末尾 —— 放末尾就退化成 L2。
   姿态源的喂狗点定义是"帧读回 → 解算 → GUI 已接受"**三件事都发生**。
2. **`s_last_ok_us == 0` ⇒ 永不判停滞**："从未成功"是合法态（没配路由器 / 没插传感器），
   **宁漏报不误报**。
3. 预算用 `_Static_assert` 强制 **≥ 4× 预期产出周期**，防止后续调参时把余量改没。

**关键风险提示：已随实施一并消除。** 原提示为"开启 `TASK_WDT_PANIC` 后，
任何一次 LVGL 锁超时或 I2C 死等都会导致重启，因此必须与 §3.6 的超时策略同时落地"。
实际执行顺序即为：**阶段 1（消阻塞）→ 2(a) 订阅 → 2(b) 心跳 → 2(c) 开 panic**，
且 2(c) 前做了**逐路径阻塞审计**（`main.c` / `wifi.c` / `gui.c` / `lcd_test.c` / `time_sync.c`），
确认三处 `portMAX_DELAY` 全部消除、无整段长 `vTaskDelay`、无等于阈值的等待、无运行时 flash 擦写。审计见 `.workbuddy/panic_audit.md`。

### 3.5 错误处理与降级策略（解决 R6）

统一为**错误分类 + 分级响应**：

| 类别 | 判据 | 响应 | 示例 |
|---|---|---|---|
| **致命** | 无法继续提供核心功能 | 记录到 NVS 黑匣子 → 受控重启 | LCD 初始化失败、I2C 总线无法建立、PSRAM 未识别 |
| **可降级** | 功能子集失效 | 标记 `_present=false`，GUI 显示灰/红，**周期性重试探测** | BMP280 未找到、AHT20 无应答 |
| **瞬态** | 单次事务失败 | 计数 + 退避重试，超阈值升级为可降级 | SPI 读 IMU 失败、I2C NACK |

**必须修正的具体问题**：

1. **`wifi.c:68` 的 `ESP_ERROR_CHECK(nvs_flash_erase())` 移除**。改为：
   ```c
   esp_err_t r = nvs_flash_init();
   if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
       ESP_LOGW(TAG, "NVS 需要重建 (0x%x)，记录原因后擦除", r);
       ESP_ERROR_CHECK(nvs_flash_erase());   /* 只在必要时擦 */
       r = nvs_flash_init();
   }
   ESP_ERROR_CHECK(r);
   ```
   并且擦除前**用 RTC_NOINIT 内存或 NVS 自身记录本次擦除原因**，否则掉电重启后无法判断为何丢配置。

2. **`wifi.c:74-107` 的 7 处 `ESP_ERROR_CHECK` 改为分级**：`esp_netif_init` / `esp_event_loop_create_default` 属致命；`esp_wifi_set_config` / `esp_wifi_start` 属可降级（重试 + 上报）。

3. **传感器降级状态上报到 GUI**：新增 `gui_set_sensor_health(mask)`，主界面传感器卡片边框按健康位着色（绿/黄/红）。当前"卡片数值不更新"的表达方式对用户不友好。

### 3.6 锁与超时纪律（解决 R5 的锁竞争）

| 资源 | 保护方式 | 超时策略 |
|---|---|---|
| SPI2 总线 | 由 `spi_master` 驱动内部仲裁（多设备 + `queue_size`） | 驱动层已处理；**禁止**在应用层加自己的总线锁 |
| LVGL | `lvgl_port_lock/unlock` | **禁止用 0 超时**；统一 100 ms，失败即放弃本帧并计数（`gui.c:734` 已是 1000 ms，可收紧到 100 ms 以缩短阻塞） |
| I2C | `i2cdev` 内部互斥 | AHT20/BMP280 都在 `env_task` 单任务内，**无跨任务竞争**——这是拆任务的红利，务必保持 |
| 共享姿态数据 | **无锁单写单读**（`float` 在 32 位对齐下原子）或 `双缓冲 + 序号` | 避免为 3 个 float 引入互斥 |

**细化**：`imu_task` → `ui_task` 传递姿态，推荐**双缓冲 + seqlock**，而非直接共享变量：

```c
typedef struct { float roll, pitch, yaw, gx, gy, gz; uint32_t seq; } attitude_snapshot_t;
static attitude_snapshot_t s_snap[2];
static volatile uint32_t s_snap_idx;

/* 写者（imu_task）：递增 seq 到奇数 / 写 / 递增到偶数 */
/* 读者（ui_task）：读 seq 两次，一致则采纳；不一致重读一次，失败则用上一帧 */
```

这样 UI 任务永远不会读到半更新的姿态（撕裂），且**不引入任何阻塞**。

### 3.7 内存与长期运行（解决 R8）

1. **固定峰值，避免运行时分配**：LVGL 引导页日志行的 `lv_obj_delete` + `memmove` 模式应在进入主界面后**不再发生**（引导页销毁时一次性释放）。主界面控件全部在 `gui_init()` 建好，之后只 `lv_label_set_text` 与 `lv_obj_invalidate`。
2. **加 heap 监测**（最低成本版本，串口 1 Hz 输出一行）：
   ```c
   ESP_LOGI(TAG, "heap int=%u maxblk=%u psram=%u",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
   ```
   **判据**：`largest_free_block` 持续下降而 `free_size` 稳定 ⇒ 碎片化，需介入。
3. **重新评估 `CONFIG_SPIRAM_RODATA=y`**：把常量表放 PSRAM 节省了内部 RAM，但对**高频访问的只读数据**（如 ADI 表盘逐行绘制用的常量、字体轮廓）不利。建议：LVGL 字体与 UI 常量**留在内部 RAM**（Flash 映射即可，不占 RAM），仅把大块缓冲区（45 KB canvas）放 PSRAM。
4. **排查 `wifi.c:68` 的 NVS 擦除对持久化的影响**（见 §3.5）。

### 3.8 观感性与黑匣子（解决 R10）

1. **日志缓冲策略**：`usb_serial_jtag_task` 依赖 USB 枚举，独立运行时不可用。**不涉及 UART0**（见 §五之二）；采用**环形缓冲 + 事后回读**——日志写入 PSRAM 环形区，USB 接入后由 `usb_serial_jtag_task` 批量吐出。
2. **RTC_NOINIT 黑匣子**：利用 `RTC_NOINIT_ATTR` 在深睡/软重启间保留一段结构体，记录 `reset_reason`、上次 panic 的 PC/LR、TWDT 超时次数、任务栈水位最低值。重启后 `app_main` 首行读出并打印。
3. **任务栈水位定期上报**：`xTaskGetStackHighWaterMark(NULL)` 每秒记一次最小值，运行 24 h 后读黑匣子即可定标真实栈需求（当前 4096/8192 是估算值）。这是 Expert 规范中"栈大小必须计算而非猜测"的落地手段。

### 3.9 中断/FIFO 路径的明确决策（解决 R9）✅ 已决策并落地

> **2026-09-20 晚结论：选方案 B，已落地为 `components/imu_source/`。**
> 灰区已消除，本节其余内容保留为**决策依据的历史记录**。实现细节与实测见 §R9 闭环结果、§八。

~~当前 FIFO 与 INT1 路径处于"有代码、被注释"的灰区，必须二选一：~~

- **方案 A（推荐维持）**：明确**不启用**中断/FIFO，删除或隔离 `main.c:1127-1262` 的注释代码（移到 `docs/` 或 `#if 0` 并注明理由），采样率锁定 20 Hz。理由是姿态仪对 20 Hz 足够，FIFO 引入的复杂度（水印、溢出恢复、`lsm6ds3_fifo.c` 的 9 个 API）与收益不成比例。
- **方案 B（若要求确定性采样）—— 实际采用**：启用 INT1 → 中断只做**通知**（落地为 `vTaskNotifyGiveFromISR`，比原设想的 `xSemaphoreGiveFromISR` 更轻），采样任务阻塞在通知上，配置 FIFO 水印批量读取。这样唤醒是硬件确定的，抖动从 ±10 ms 降到 µs 级。**INT1 已确认为 GPIO46**（`main.c:60`），与 SPI2 SCLK(GPIO12) 无冲突。

> **与原设计的偏离（两处，都是有意的）**：
> 1. 水印取 **50 帧（≈500 ms）** 而非原设想的 5 帧 —— 5 帧太小，SPI 事务数省不下来；
>    50 帧使事务数从 20 次/s 降到 2 次/s，才是本方案的主要收益来源。
> 2. 唤醒用**任务通知**而非信号量 —— 少一个内核对象、少一次内存分配，语义完全够用。
>
> **仍未做的**：§3.2 原计划把消费侧也拆成独立 `imu_task`（prio 5）。实际落地的是
> "**生产侧**独立成任务（`imu_source_task`），**消费侧**仍在 `sensor_display_task`"。
> 代价是解算节拍仍受主循环影响；收益是改动面小得多、且避免了新增一个高优先级任务。见 §四·阶段 3。

---

## 四、实施路线图

按依赖顺序排列，每阶段可独立交付并验证。

### 阶段 0 — 观测能力先行（无功能变更，风险最低）

| 任务 | 产出 | 验证 |
|---|---|---|
| 0.1 加 heap 水位日志（§3.7-2） | 1 Hz 串口行 | 目视 |
| 0.2 加任务栈水位上报（§3.8-3） | 1 Hz 串口行 | 目视 |
| 0.3 加 `RTC_NOINIT` 黑匣子（§3.8-2） | 结构体 + 启动打印 | 断电重启验证保留 |
| 0.4 记录 `esp_reset_reason()` | 启动打印 | 目视 |
| 0.5 加日志环形缓冲（§3.8-1） | PSRAM 环形区 + 回读接口 | USB 接入后可吐出历史 |

**为什么先做**：后续所有优化都需要基线数据。没有水位数据就改栈、没有 heap 趋势就调内存，都是盲改。

> **阶段 0 完成情况（2026-09-19 核对代码后更新）**
>
> | 子项 | 落地位置 | 状态 |
> |---|---|---|
> | 0.1 heap 水位/碎片 | `diag.c:304-317`（`free_size` + `largest_free_block` + 历史最低） | ✅ 已完成 |
> | 0.2 任务栈水位 | `diag.c:288-298`（显式句柄登记，规避名字反查坑） | ✅ 已完成 |
> | 0.3 `RTC_NOINIT` 黑匣子 | `diag.h` v2，magic+version+checksum 校验 | ✅ 已完成 |
> | 0.4 `esp_reset_reason()` | `diag.c` 全 16 成员枚举（**可读全 16 项，但 S3 只可能产生其中 11 项** —— 见 §8.5·2） | ✅ 已完成 |
> | 0.5 日志环形缓冲 | `ringlog.c` / `ringlog.h`，32 KB PSRAM 环形区 + 游标回吐 | ✅ **已完成（2026-09-20）** |
>
> 实测证据（`out2.log`）：栈余量 wifi 2104 / sensor 6256 / usb 1836 / app_main 2160 B；
> PSRAM 历史最低 7 906 272 B；TWDT 超时 0 次；零 assert / 零 panic。
> **因此下一优先级是阶段 1，而非阶段 0。**
>
> **2026-09-20 复测（8 h soak，阶段 1/2 全部落地后的固件）**：
> 栈余量 wifi 2104 / sensor **6224** / usb 1836 / app_main **2240** B —— 与阶段 0 基线**基本一致**
> （sensor 略降 32 B、app_main 升 80 B，均为阶段 1 改动所致，量级在噪声内）；
> 全程**恒定不漂移** ⇒ 无栈溢出趋势。堆 int 98 K（最大块 31 K）、PSRAM 7719 K，
> **8 h 零漂移**（首/中/末 10% 分段均值完全相同）。详见 `.workbuddy/soak_report.md` §七。

### 阶段 1 — 时间基准与阻塞消除（解决 R3/R4，直接提升实时性）

| 任务 | 文件 | 注意 |
|---|---|---|
| 1.1 `dt` 真实化 + 钳制（§3.3） | ✅ 已完成（原址 `main.c:896`，现 `main.c:1066`/`1110`/`1114`） | 替换 `const float dt = 0.05f`；**与 tick 率无关，见 §3.3 决策前提** |
| 1.2 环境量改状态机，移除循环内 `vTaskDelay`（§3.3） | ✅ 已完成（原址 `main.c:1028-1071`，现 `main.c:1268` 起） | 保持 5 s 占空比不变 |
| 1.3 BMP280 轮询时间常量显式化 | ✅ 已完成 | 原 `vTaskDelay(2)`/`vTaskDelay(1)`（阶段 1 前位于 `main.c:1049-1055`）依赖 HZ=100 的隐含语义，改为状态机 + `pdMS_TO_TICKS()` 已消除对 tick 率的隐式耦合（**这是提升健壮性，不是改 tick 率**） |

> **本阶段不动 `CONFIG_FREERTOS_HZ`**（原 1.1 项已移除，理由见 §3.3）。

**验证**：串口 `imu_rate_hz` 应稳定在 20±1；50 ms 节拍的最大偏差可用 GPIO 翻转 + 示波器测（或软件记录 `xTaskGetTickCount()` delta 的 max）。**这一组数据同时用来判断是否真的需要提升 tick 率**（§3.3 决策前提第 3 条）。

### 阶段 2 — 看门狗与故障恢复（解决 R1） ✅ 已完成

> **前置认知**：当时系统在硬件上运行稳定，说明**尚未遇到**会导致任务卡死的触发条件。但这不等于风险不存在——R1 的严重性在于"一旦发生就无自动恢复"，属**低频高损害**问题。看门狗的价值是**为未来未知的卡死场景兜底**，而非修复已知 bug。
>
> 因此本阶段的定位是**保险**，不是修复。
>
> **2026-09-20 结果：本阶段 2(a)/2(b)/2(c) 已全部完成并上板验收**，`PANIC` 已开启并通过 8 h 过夜 soak（零误报）。唯一未做的是 2.5（经复核判定**保持现状即可**）。

| 任务 | 改动现有路径 | 说明 | 状态 |
|---|---|---|---|
| 2.1 三任务 `esp_task_wdt_add/reset` | 是（新增喂狗调用） | 纯观测 → 实际落地为 `twdt.c` 封装 + 带超时的切片等待 | ✅ **2(a) 已完成** |
| 2.2 修复超时根因（主要是 I2C；LVGL 锁经核验为有界非阻塞） | 视统计结果 | 结合阶段 1 完成 3060→1010 ms | ✅ 随阶段 1 完成 |
| 2.3 开 `CONFIG_ESP_TASK_WDT_PANIC=y` | 是（**改变故障行为**） | 在 2.2 完成后执行 + 逐路径阻塞审计 | ✅ **2(c) 已完成**（360 s + 8 h soak 双验证） |
| 2.4 L3 应用级心跳（§3.4） | 否（纯新增） | 防"假活"；实测为**本项目唯一**有效手段 | ✅ **2(b) 已完成**（`heartbeat.c`） |
| 2.5 修正 `wifi.c` 的 7 处 `ESP_ERROR_CHECK`（§3.5） | 是 | 经复核**保持现状即可**（见下） | ⏸️ 不实施 |

> **2.5 的独立价值**：`wifi.c:68` 的 `ESP_ERROR_CHECK(nvs_flash_erase())` 与看门狗无关，**建议单独评估**。它的问题是"擦除失败即重启 + 擦除成功即丢凭据"，属明确的健壮性缺陷。不过实际看代码（`wifi.c:64-70`），它已经过条件判断——只在 `ESP_ERR_NVS_NO_FREE_PAGES` / `ESP_ERR_NVS_NEW_VERSION_FOUND` 时才擦，**是正确处理**。原 R6 中"危险操作"的措辞过重，此处更正：**保持现状即可**，仅建议补一行日志记录擦除原因。

#### 阶段 2 前置评估：看门狗到底需不需要动？（2026-09-19，依据 ESP-IDF v6.0.3 官方手册核对）

> **2026-09-20 结果回填**：本评估的**结论已被执行并验证** —— "需要，只做 2.1 + 2.4，2.3 推迟" 的路线成立，
> 且 2.3 在 2.1/2.4 验收后开启，经 360 s + 8 h 双回归确认无误报。
> **但 ③ 的量化推演有两处需修正**，见下方标注。

**结论：需要，但只需做 2.1（观测）+ 2.4（心跳），2.3 应推迟。**（✅ 后续按此执行，2.3 已于 2(a)/2(b) 后开启）

**① 先纠正一个认知：TWDT 其实已经在运行了**

官方手册（《Watchdogs》v6.0.3, esp32s3）明确："`CONFIG_ESP_TASK_WDT_INIT` — the TWDT is initialized automatically during startup"，
且 `CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0/CPU1` 已订阅空闲任务。

核对本项目：`sdkconfig:2055` `TASK_WDT_EN=y`、`:2057` `TASK_WDT_INIT=y`、
`:2063/:2065` 两个 `CHECK_IDLE_TASK_CPU*=y` ⇒ **两个空闲任务此刻已在被看门狗监控**。

> ⚠️ **此处更正原 R1 的表述**。原文档写"任务看门狗形同虚设"，容易被误读为"完全没在看门狗保护之下"。
> 准确说法是：**空闲任务级的保护已在生效**（这正是手册说的"primarily watches the Idle Tasks of each CPU"）；
> 缺的是"逐任务显式订阅"那一层。

**② 为什么当前不开 panic 反而更糟——量化推演**

手册原文："On a TWDT timeout the default behaviour is to simply print a warning and a backtrace before continuing running the app."

也就是说现在超时只会打印警告，**不重启**。而 R1 关心的"卡死无自动恢复"，
在**这个系统上根本不会被 TWDT 捕捉到**，原因如下：

关键事实：`wifi_task`(prio 4)、`sensor_display_task`(prio 3)、`usb_serial_jtag_task`(prio 2)
**全都落在 APP_CPU（core 1）**，而三者都会定期阻塞让出（分别是 10 s / 50 ms / 10 ms 轮询）⇒
**core 1 的空闲任务一直在跑，一直在喂狗**。

所以真实情况是：**只要主循环还在转，TWDT 就永远不会超时；而当主循环真的卡死时，
被卡住的任务本身很可能仍持有 CPU 并在喂狗**。"喂狗即安全"在这里失效了。

**③ 基于实测代码的超时预算**

> **⚠️ 2026-09-20 修正**：下表是**阶段 1 修复前**的推演值。阶段 1 落地后实测最坏单拍为 **1010 ms**
> （原推演的 3020/4020 ms 已被消除）。**"开 panic 后任何越界 ≥5000 ms 立即重启"这一行仍是成立的逻辑**，
> 但已无任何已知路径能凑到该量级 —— 这正是 2(c) 得以开启的依据。

**（修复前基线，保留作对照）**

| 场景 | 连续不让出时长 | 是否触发 5000 ms |
|---|---|---|
| 正常运行（实测） | 50 ms（`vTaskDelayUntil`，`main.c:1079`） | 否 |
| BMP280 I2C 取锁失败 | 20 + 3×1000 = **3020 ms**（修复前位于 `main.c:1049-1074`） | 否，余量 1980 ms |
| BMP + AHT 同时取锁失败 | 3020 + 1000 = **4020 ms** | 否，但已临界 |
| 开 panic 后的任何越界 | ≥ 5000 ms | **是 ⇒ 立即重启** |

**（阶段 1 修复后实测，2(c) 的决策依据）**

| 场景 | 连续不让出时长 | 相对 5000 ms |
|---|---|---|
| 最坏单拍（1 次 I2C 事务锁超时 + 开销） | **≈1010 ms** | 余量 **~5×** |
| 最坏喂狗间隔（`wifi_task` 稳态切片 20×500 ms） | **500 ms** | 余量 **~10×** |

数值依据：`sdkconfig:3678` `CONFIG_I2CDEV_TIMEOUT=1000`；`i2cdev.c:311`（取设备互斥锁）、
`i2cdev.c:652`（事务）均以该值作超时；`CONFIG_FREERTOS_HZ=100` ⇒ `vTaskDelay(2)` = 20 ms。

> **推论（已执行）**：阶段 2.2 把 3020 ms 的阻塞消掉之前，直接开 2.3（panic）**收益极小、风险很大**——
> 因为真正能凑出 5000 ms 的场景，恰恰是 I2C/LVGL 这类**可以自愈的**瞬态故障，
> 开 panic 只会把"偶发一次慢"升级成"重启丢数据"。
> ⇒ 因此严格按"阶段 1 → 2.1 → 2.4 → 2.3"顺序执行，最终 2(c) 验证通过。
>
> **补充修正**：原推演预期阻塞根因是"I2C + LVGL 锁"。实际审计发现 **LVGL 锁全部是有界超时且超时后非阻塞返回**
> （`lvgl_port_lock(100/1000)`，无零参 `portMAX_DELAY` 形式），**并非阻塞源**；真正的唯一长阻塞是 I2C 事务超时。
> 另发现 `wifi_wait_connected()`（使用 `portMAX_DELAY`）**定义存在但零调用点** —— 属潜在定时炸弹，已记录。

**④ 修正后的阶段 2 建议顺序**（✅ 已按此执行完毕）

1. **先做阶段 1**（消除 3020 ms 阻塞路径）——这是 2.3 的前置，不可跳 ✅
2. **2.1 逐任务订阅**：`esp_task_wdt_add()` + 每拍 `esp_task_wdt_reset()`，
   订阅 `sensor_display_task` 与 `wifi_task` 两个**业务任务**（空闲任务已被自动订阅）
   - ⚠️ 手册明确：`esp_task_wdt_init()` 在 `CONFIG_ESP_TASK_WDT_INIT=y` 下会返回
     `ESP_ERR_INVALID_STATE`，**必须容忍该返回值**，不可 `ESP_ERROR_CHECK` ✅ 已按此实现
   - 实际订阅了**三个**任务（含 `usb_serial_jtag_task`），未只订阅两个 ✅
3. **2.4 L3 心跳**：这是本项目**唯一能捕捉"假活"的手段**。因为 §② 已证明
   空闲任务一直在喂狗，TWDT 对本项目的主要故障模式（业务逻辑卡死但循环仍在转）**天然盲区**。
   **优先级应从"附带项"提升到与 2.1 并列。** ✅ 已落地为 `heartbeat.c`
4. **2.3 开 panic**：等 2.1 跑够、`diag_notify_twdt_timeout` 计数为 0 之后再决定。
   考虑到本设备的定位（桌面姿态仪，重启代价是短暂黑屏），**届时可以接受**；
   但**必须在阶段 1 之后**。✅ 已开启并验证

> **关于"跑 24 h"**：实际以 **360 s 短测 + 8 h 过夜 soak** 组合替代 24 h 连续观测。
> 8 h soak 时长虽短于 24 h，但覆盖了完整的温度漂移周期与 NTP 每小时同步节拍，
> 且零增长的 `TWDT超时` 计数提供了跨会话累积视角，判定强度足够。

**⑤ 需要修正的实现细节**（✅ 已全部按此实现）

- 订阅时**必须用 `xTaskCreatePinnedToCore` 回填的句柄**，禁止 `xTaskGetHandle("名字")` 反查
  （本项目三个任务名均 ≥16 字符，见 §「已知陷阱」第 5 条，曾导致无限重启循环）
  ✅ 已实现为 `twdt.c` 的唯一封装点，入参即 `xTaskCreate*` 的 out 参数，全程无 `xTaskGetHandle()`
- `esp_task_wdt_reset()` 的位置要放在**每拍都会执行到的路径**上（`main.c:1079` 的
  `vTaskDelayUntil` 之前），不要放进 `if (tick_now % 20 == 0)` 这类条件分支里
  ✅ 已实现，并**额外增加喂狗前 `esp_task_wdt_status(NULL)` 预检** ——
  否则 IDF 内部 `reset()` 会打 `E task not found`（`task_wdt.c:707`）

**⑥ 实际实现中发现的两处新约束（原评估未预见）**

1. **🔴 TWDT 只有「一个」全局超时，无法按源分档**。原 2.1 方案默认可以给不同任务设不同预算，
   实为不可行 —— 源码级证明见 §R1 闭环结果。**这是 L3 必须自研、不能复用 TWDT 的根本原因。**
2. **订阅 TWDT 后，循环内 `portMAX_DELAY` 必须全部清除**。原先"无数据就永久阻塞"是安全的，
   订阅后变成"永久不再喂狗 ⇒ 稳定的周期性误报"。实际切片了三处：
   `usb_serial_jtag_read_bytes(portMAX_DELAY)` → 200 ms；
   WiFi 稳态 `vTaskDelay(10000)` → 20×500 ms；
   NTP `time_sync_wait(5000)` → `time_sync_wait_feeding(5000, 500, cb)`（新增该 API）。

### 阶段 3 — 架构收敛（解决 R5，工作量最大）🔶 **按"缩减版"完成（v1.5 更新）**

| 任务 | 说明 | 状态 |
|---|---|---|
| 3.1 拆分 `sensor_display_task` → `imu_task` / `env_task` / `ui_task` | 按 §3.2 核与优先级 | **不再执行**：**生产侧**已拆出 `imu_source_task`（FIFO 批采，见 R9 闭环）；拆的是**生产者**而非原计划的消费者。`env_task` / `ui_task` **决定不拆**（见下方再评估） |
| 3.2 `usb_serial_jtag_task` 迁到 core 0 | 与实时链隔离 | ✅ **已完成（P1-4a，2026-09-20 深夜）**：只改核绑定，优先级/栈/周期未动。实测 core1 = 纯实时链，`usb` 栈余量 1780 B，引导耗时不变 |
| 3.3 姿态传递改 seqlock 双缓冲（§3.6） | 消除撕裂 | 🔶 **部分具备，决定不做**：`imu_source` 内部已是"seq 序号 + 双读校验"的无锁发布；`imu_source` → GUI 之间仍是直接共享。**决定不引入 seqlock**（理由见下） |
| 3.4 传感器健康位接入 GUI（§3.5-3） | 新增 `gui_set_sensor_health()` | ✅ **已完成（P1-4b，2026-09-20 深夜）**：改为并入 `gui_status_t.sensor_health` 位图；状态栏 `!` + 页面③短码 + 变化触发日志。见 §R6 闭环结果 |

> **为什么最终只做"缩减版"（v1.5 定论）**：原计划拆三个任务，实际先拆了"最痛的那一个"——
> 主循环的 SPI 占用（R9）。剩下的 `env_task` / `ui_task` 拆分与姿态 seqlock
> **收益递减**：环境量 5 s 一次、UI 本就独占 LVGL 锁，而拆任务会引入新的跨任务数据传递需求
> （正是 seqlock 那一项）。**关键判据是：当前并不存在可观测的锁竞争故障** ——
> 8 h soak + 多轮故障注入中，`sensor_display_task` 从未因抢 `lvgl_port_lock` 超时
> （代码里的 `lvgl_port_lock(100)` 超时分支零命中），IMU 20 Hz 零缺拍。
> 因此决定：**先补量化判据（是否存在可观测的锁竞争/调度饥饿），再决定是否动手**，
> 而不是照原计划机械执行。
>
> 本阶段实际交付的是**两项低成本高收益项**：R5 第 2 条（usb 迁核）与 R6（健康位可见化）。
> 这两项的共同点：**改动面极小、没有新增任务、没有新增锁、且都能被日志直接验证**。

### 阶段 4 — 长期运行与自愈（解决 R7/R8）

| 任务 | 说明 | 状态 |
|---|---|---|
| 4.1 `wifi_task` 重连状态机（§R7） | 掉线/租约过期/IP 变化 → 退避重连 | ✅ **已完成（P1-5，2026-09-20 深夜）**：4 态状态机 + 指数退避（500 ms→30 s 封顶）+ 连接看门狗 + 日志节流。两次故障注入实测通过，见 §R7 闭环结果 |
| 4.2 heap 碎片监测告警 | 结合阶段 0 数据 | 🔶 观测已具备（`diag.c` 报 `largest_free_block` + 历史最低），**主动告警仍未做** —— 等 4.3 的长周期数据决定阈值 |
| 4.3 24 h~7 d 老化测试 | 判据：`largest_free_block` 不单调下降、无 TWDT、栈水位 > 30% 余量 | ⏸️ **暂停中（P0-3）**：72 h PSRAM 碎片趋势采集**需用户手动确认后才运行**（用户明确要求；v1.5.1 再次确认**保持暂停**）；8 h 级已完成，零漂移 |

### 阶段 5 — 明确 FIFO/中断决策（解决 R9）✅ 已完成（2026-09-20 晚）

**结论：选方案 B（FIFO + INT1 硬件批采），落地为 `components/imu_source/`。**
灰区已消除，实现与实测见 §R9 闭环结果。选定方案与偏离原设计的理由见 §3.9。

---

## 五、待确认项（需人工核实）

以下无法从代码单方面确定，需现场核对：

> **当前状态：无阻塞项。** 原来列出的四项均已澄清（见 §五之二）。以下为**非阻塞的后续事项**，有需求时再处理即可。
>
> **v1.6.2 更新**：第 4 条（崩溃红灯观感）已由用户**现场目视确认通过** ⇒ 本节 1~4 项**全部闭环**，当前**无任何待人工核实项**。

1. **W25Q128 未连接（明确状态）**：`Readme.md:101-110` 六个针脚全空白，模块**尚未接线**，属预期的未来扩展点而非缺陷。接入前需决定挂哪条总线——当前 SPI2 已挂 LCD + LSM6DS3，可加第三个设备（`spi_bus_add_device`），但需评估 40 MHz 总线上的时序余量与 CS 分配。**当前无驱动代码，也未纳入任何阶段**。
2. **按键电平不做核实（按现状使用）**：`main.c:1798-1802` 维持 `active_level = 1` + `disable_pull = false`。用户确认按当前高低电平判断即可，**不列为风险项**。
3. **`CONFIG_FREERTOS_HZ` 保持 100（不做改动）**：项目已烧录至真实 ESP32-S3 且运行稳定，tick 率改动的收益/风险比不成立，**已从路线图移除**，理由详见 §3.3 决策前提。
   **v1.5 补充**：§9.3 已给出**逐等待点的量化核对**（主循环 50 ms / WiFi 100/500 ms / USB 200 ms / 1 s 分片 ⇒ 全部是 10 ms 整数倍，量化损失为 0），
   并指出改 HZ 会作废现有 8 h soak 时序基线。**结论：保持 100。**
4. **✅ 崩溃红灯的观感已人工目视确认通过（v1.6.2，2026-09-20 深夜）**：日志只能证明"判因与分支被执行"，**不能证明"眼睛看到的对"**，故由用户现场核对。**三点全部正常**：
   ① 崩溃后的引导阶段确为**红色常亮**（而非黄）；② 结束阶段为**慢脉冲**（1.5 s 亮 / 1.5 s 灭 × 5），与"初始化失败红"（常亮 10 s + 250 ms 快闪）**肉眼可区分**；③ 亮度 40 下红/黄/绿三色观感正常。
   证据：`log_crash_led_drill.txt`（模式 1）+ `log_crash_led_visual.txt`（模式 2 可重复演示，即本次验收用的那一次）。

---

## 五之二、已核实项（原风险排查结论更正）

### INT1 引脚 = GPIO46（已核实）

`main.c:59` `#define PIN_LSM6DS3_INT1 GPIO_NUM_46` 与 `Readme.md:95` 「INT2 | GND | GPIO 46(INT1) | GND」一致。**GPIO46 是唯一正确值**，与 SPI2 的 SCLK(GPIO12) 无冲突。

> ⚠️ 注意 `Readme.md:96` 仍有一行「INT1 | SCL | GPIO 12」——该行的丝印 `SCL` 实际是屏幕/总线的 SPI 时钟通道，**不是** LSM6DS3 的中断脚。阅读接线表时不要误把这一行当成 INT1。§3.9 方案 B 使用 GPIO46，无引脚冲突，可放心启用。

### `main/wifi.h` 确实存在（已被 `.gitignore` 隐藏）

`.gitignore:79` 单独列了一行 `wifi.h`（注意：是**无路径前缀的裸模式**，匹配任意目录下的 `wifi.h`，比 `main/password.h` 那种带路径写法影响面更大）。

因此 `wifi.h` 与 `main/password.h`（`.gitignore:86`）都属于**刻意不入库的本地私有文件**，内容包含 WiFi 凭据等敏感信息，工具的文件枚举（`Glob`）不会列出它们。之前把它当成"文件缺失"是**我的排查失误**——应当先看 `.gitignore` 再下结论。

**这条更正对架构设计有实际影响**：`wifi.c` 对外接口（`wifi_init` / `wifi_wait_connected_timeout` / `wifi_is_connected` / `wifi_get_rssi` / `wifi_reconnect`）都声明在 `wifi.h` 里。做阶段 3 的 `wifi_task` 重连状态机时，新增接口应继续加在 `wifi.h`，**不要**因为枚举不到该文件而另建头文件，否则会出现两份重复声明。

### UART0 不纳入本次设计

原 §3.8-1 提出的"增加 UART0 独立日志通道"建议**撤回**，按用户要求不涉及 UART0（GPIO43/44）的改动。§3.8 的其余手段（`RTC_NOINIT` 黑匣子、任务栈水位上报）不依赖 UART0，仍然有效且是阶段 0 的核心内容。

> 若未来独立运行（USB 未接）时仍需日志，可考虑**环形缓冲 + 事后回读**：日志写入 PSRAM 环形区，USB 接入后由 `usb_serial_jtag_task` 批量吐出，不占用 UART0。

### 三点设计前提（用户明确）

1. **按键电平按现状判断**：`active_level = 1` 维持不变，不做外部电路核实。`button_event_cb`（`main.c:1525`）的改造（to-do #2 的翻页功能）直接基于当前判定逻辑实现。
2. **W25Q128 未接线**：模块尚未手动连接，属未来扩展。**不纳入当前架构设计**，也不阻塞任何阶段。
3. **`CONFIG_FREERTOS_HZ` 保持 100**：项目已烧录至真实 ESP32-S3 硬件且**运行稳定**。tick 率改动会动到整个系统时基，在稳定性已验证的前提下，**除非有量化数据证明必要，否则不改**。§3.3 的 dt 真实化方案与 tick 率解耦，在 HZ=100 下同样彻底解决 R3/R4。

---

## 六、优先级总结

### 6.1 最高原则：不破坏已验证的稳定性

项目当前已烧录至真实 ESP32-S3 硬件并**运行稳定**。这是最重要的既有资产。因此本次架构设计的红线是：

> **任何改动都必须有明确收益，且不触碰系统时基（tick 率）、不改动已验证的硬件配置（引脚/电平/总线速率）。**

据此已主动**移除**两项原本列入建议的改动：
- ~~`CONFIG_FREERTOS_HZ` 100 → 1000~~（理由见 §3.3 决策前提）
- ~~按键电平核实~~（按现状使用）

### 6.2 若只能做三件事

> **2026-09-20 更新**：原三条**已全部完成**（阶段 1 + 2.1 + 2.4 + 2.3 全部落地并上板验收）。
> 因此当前的三件事顺延为下方"下一批"。

**（已完成）原三条**

1. ~~**阶段 1 的 dt 真实化 + 消除 50 ms 循环内阻塞**~~ ✅ 完成（最坏单拍 3060 → 1010 ms）
2. ~~**阶段 2.4 的 L3 应用级心跳**~~ ✅ 完成（`heartbeat.c`，本项目唯一能捕捉"假活"的手段）
3. ~~**阶段 2.1 的逐任务 `esp_task_wdt_add/reset`（不开 panic）**~~ ✅ 完成（`twdt.c`，三个任务订阅）
   —— 且 **2.3 开 panic 也已在此之后完成**（360 s + 8 h soak 双验证通过）

**（当前）下一批三件事**

1. ~~**阶段 0.5 日志环形缓冲**~~ ✅ **已完成（2026-09-20）**，见下方「R10 闭环结果」。
   至此**阶段 0/1/2 全部关闭**，无遗留项。
2. ~~**阶段 5 / R9：明确 FIFO/中断决策**~~ ✅ **已完成（2026-09-20 晚）**——
   选方案 B 并落地为 `components/imu_source/`。**已从待办中移除**。
   ~~**阶段 3 架构收敛**（R5）~~ **部分完成**：生产侧已拆出 `imu_source_task`，
   余项（`env_task`/`ui_task`/usb 迁 core0/健康位接 GUI）见 §四·阶段 3 的**再评估**建议。
3. **长时间尺度内存趋势**（R8 剩余项）——把 soak 延长到 72 h 或加周期性
   `heap_caps_print_heap_info()` 快照，覆盖 PSRAM 长周期碎片累积。
   （0.5 落地后，环形区为 PSRAM 增加了一个**常驻 32 KB 静态占用**，该占用量恒定、
   不参与碎片化，已计入基线。）

**（v1.4 新增待办 —— 2026-09-20 深夜全部处置完毕）**

4. ~~**PANIC 故障注入实测**~~ ✅ **已完成**（P0-1）：注入 `t=20950ms` → TWDT 超时 `t=26070ms`
   → `E task_wdt: Aborting.` → `rst:0xc (RTC_SW_CPU_RST)` → 复位后 `DIAG: 重启原因: 任务看门狗 (reason=6)`。
   **唯一未验证的安全断言至此闭环**；`RTC_NOINIT` 门闩有效（仅注入一次，无无限重启）。证据：`.workbuddy/log_p01_twdt_drill.txt`。
5. ~~**按 `main.c` 末尾 to-do 实现两个功能**~~ ✅ **代码完成**（P0-2）：① 按键单击切第三页面（铺满姿态仪、不含其它传感器元素）；
   ② WS2812 初始化状态灯（进度黄 / 成功绿 / 失败红 ⇒ 保持 10 s ⇒ 闪 5 s ⇒ 熄灭）。
   ⚠️ 过程中**实测抓到并修复一个真实缺陷**（`LED_STRIP_MEMORY_BLOCK_WORDS=1024` 在非 DMA 模式下使 RMT
   请求 22 个通道位 ⇒ `no free tx channels` ⇒ 灯完全不亮），并去掉 `ESP_ERROR_CHECK` 改为降级返回
   —— 保留原写法的话**开机即 abort**（首次烧录实测确认了这条加固的必要性）。见 §8.4。
   ✅ **人工目视确认通过（v1.5.1）**：翻页观感流畅、第三页大字读数**未越界**、灯色/亮度/10 s+5 s 时序观感正常。
6. ~~**R7 WiFi 重连状态机**~~ ✅ **已完成**（P1-5）：见 §R7 闭环结果。

**（v1.5 新增待办）**

7. **P0-3 72 h PSRAM 碎片趋势采集** —— ⏸️ **暂停，等用户手动确认后才运行**（用户明确指令；v1.5.1 再次确认**保持暂停**）。
   8 h 级已验证零漂移；72 h 级脚本与判据（`.workbuddy/trend_heap.py`）已就绪。
8. ~~**`GUI_HEALTH` 标记的实际间距目视确认**~~ ✅ **已确认通过（v1.5.1）**：`!` 与左右标签的间距、页面③短码与居中标题的间距
   **均正常**（原待确认原因：基于 14 号字宽**估算**、正常状态下标记不可见 ⇒ 无法在日志里验证）。

> **阶段 2.3（开 panic）已完成**，不再是待决项。补充说明：本次仅做了**长稳性验证**，
> "PANIC 能被触发"仍属逻辑推断（`task_wdt_isr()` → `task_wdt_timeout_handling(cpus_fail, panic)` → abort），
> **未做故障注入实测**。如需闭环该断言，需单独做一次人为阻塞注入。
>
> 📌 **v1.5+ 可用的脚手架**：`main.c` 已有 `APP_PANIC_DRILL` 开关（默认 0，不参与编译）
> 与 `panic_drill_null_write()`（`__attribute__((noinline))`，避免被优化掉）。
> 它走的是**空指针写**路径，验证的是"panic → abort → 复位"这条**通用**链路；
> 若要专门验证 **TWDT → panic** 这条**特定**链路，需另做"饥饿注入"
> （⚠️ 注入必须用 `vTaskDelay` 让出 CPU —— 忙等会让 IWDT(800 ms) 抢先，
> 复位原因会变成 5 而非 6）。

### R10 闭环结果 —— 日志环形缓冲（阶段 0.5，2026-09-20）

**问题**：所有诊断结论都建立在串口日志上，但有三个硬约束使现场留存不可靠：
① USB 不插就没有日志；② 重启即丢失（RTC 黑匣子只有 68 B 计数，没有上下文）；
③ 复位后 ~300 ms 内 USB 控制台未就绪，该窗口的 `rst:0x` 与启动横幅**采集侧必然错过**
（已在 8 h soak 中实测确认）。

**方案**：`ringlog.c/.h` —— 32 KB PSRAM 环形区，日志**产生时**另存一份，
USB 接入后由**已有的** `usb_serial_jtag_task` 批量回吐。

**🔴 关键技术决策：不用 `esp_log_set_vprintf()` 钩子。**
官方该 API 明确要求 "callback must be re-entrant as it can be invoked in
parallel from multiple tasks context"（本项目三任务并发打日志）⇒ 双核并发必须加锁，
而该钩子可能运行在临界区上下文中 ⇒ **在临界区里抢自旋锁 = 死锁**；
且若钩子内任何一步打日志 ⇒ **无限递归爆栈**。两条都是接口契约层面的事实，无法规避。
⇒ 改为**双通道**：`esp_log_set_vprintf()` **一个字不改**（串口输出逐字节不变，
回归证据链不受影响），环形缓冲走显式 `ringlog_write*()`；
写入路径**零阻塞**（`xSemaphoreTake(..., 0)`，拿不到即丢弃），结构上不可能成为 TWDT 误报源。

**存活证明（自诊断设施凭什么不会把 CPU 喂死）**：
外部证据两条 —— L1 = 三任务 TWDT 订阅（没被复位 ⇒ 喂狗路径在推进）、
L3 = 三源心跳（产出仍新鲜）；内部证据一条 —— **折返检查**：
`ringlog_pump()` 每次前移 `s_alive_tick`，超过 2000 ms 未折返即判定写入者走失并**主动停机**
（避免产生"沉默的假日志"）。三条链互相独立、互为见证。

**实现中抓到的两个真实缺陷（均已被板测 / 离线用例捕获并修复）**：

| # | 缺陷 | 症状 | 根因 | 修复 |
|---|---|---|---|---|
| 1 | 窗口起点用 `head - CAP` | USB 插着、`written`=190、`head`=13651，但 `dumped` **恒为 0**、串口一条回吐都没有（**静默失败**） | 未写满一圈时 `head < CAP`，`head - CAP` 在 uint32 下回绕成极大值 ⇒ 循环条件首轮即假 | 改 `from = (head > CAP) ? head - CAP : 0` |
| 2 | 每轮重吐整个窗口 | 180 s 产生 **932 KB** 串口输出（正常 85 KB），同一批 `t=421ms` 记录重复十余次 | 无读游标，每轮都从窗口起点重扫 | 引入**只增读游标** `s_read_pos`，只吐 `[read_pos, head)`；游标只推进到"最后一条成功吐出的末尾"（限速截断时下一轮接着吐，**不漏不重**） |

> 缺陷 2 的修复使输出从 932 KB 回落到 103 KB，且 `dumped`(190) 与 `written`(190)
> **逐条相等**、191 条回吐记录去重后仍为 191 ⇒ **每条记录恰好吐一次**。

**板测结果（180 s，`.workbuddy/log_ringlog3.txt`）**：

| 判据 | 实测 |
|---|---|
| TWDT 触发 / abort / Guru / `rst:0x` / E 级 / 假活告警 | **全 0** |
| 启动横幅数 | **1**（⇒ 零重启） |
| **IMU 心跳增量** | **177/177 窗口恰为 20**（分布单值 `{20:177}`）|
| ringlog 状态 | 全程"运行中"，**停机 0 次**；`dropped` 恒 **0**（零锁竞争） |
| 回吐正确性 | 191 条全部唯一、`dumped`==`written`；`lag=0` 在 158/159 样本 |
| PSRAM | 7685 K，**零漂移**（比基线少 32 KB = 环形区，符合预期） |
| 业务指标 | 压力 173/178 非零（5 个 0 全在开机头 7 s，已知瞬态）；IMU 稳定 20 Hz |

**离线用例覆盖板测到不了的路径**（`.workbuddy/tests/test_ringlog_wrap.py`）：
板测 180 s 时 `head` 仅 13651、**从未回绕过**（写满 32 KB 约需 440 s），
故回绕路径用离线等价复刻验证 4 个场景：**回绕后不重复 / 覆盖追赶只丢一次 /
增量只吐新增 / 限速 55 轮不漏不重 / 跨接缝正文完整拼回**。

**坦诚说明的能力边界**：环形区本身也要等到 `ringlog_init()`（t≈400 ms）才开始工作，
因此**复位后最早 ~400 ms 的窗口仍无法从环形区补回**。本模块解决的是
"USB 未接时的现场留存"与"运行中复位的历史上下文"，**不是**复位最开头那 300 ms。
（该窗口仍只能靠 RTC 黑匣子的 `esp_reset_reason()` 兜底。）

### 6.3 改动风险评估

| 阶段 | 是否改动现有运行路径 | 风险 | 建议 | 实际结果 |
|---|---|---|---|---|
| 0 观测能力 | 否（纯新增） | 低 | ✅ 已完成 | ✅ **0.1~0.5 全部落地**（0.5 于 2026-09-20 闭环） |
| 1 时间基准 | 是（`main.c` 主循环内部） | 中 | 改后需回归验证姿态与采样率 | ✅ **已回归**（最坏单拍 3060→1010 ms，20 Hz 无退化） |
| 2 看门狗 | 是（新增喂狗点） | 中高 | 必须分步；**2.3 开 panic 必须等阶段 1 之后** | ✅ **2(a)/2(b)/2(c) 全部完成**，360 s + 8 h soak 双验证 |
| 3 架构收敛 | 是（任务拆分，覆盖全部 GUI 路径） | 高 | 建议 1、2 稳定运行数日后启动 | 🔶 **按"缩减版"完成**：只做 usb 迁 core0 + 健康位接 GUI（低风险两项），不做 env/ui 拆分、不引入 seqlock |
| 5 FIFO/中断决策 | 是（IMU 取数路径整体更换） | 中高 | 必须先定 A/B；选 B 则需解决 SPI 互斥 | ✅ **已完成**（方案 B），`imu_source` 落地并板测通过 |
| **P1-5 R7 重连状态机** | 是（`wifi.c` 断开事件处理 + `wifi_task` 两处循环各加一个 tick） | 中 | 必须先有故障注入手段，否则"改完看起来没坏"等于没验 | ✅ **已完成**，两次注入实测（恢复路径 + 退避曲线）全通过 |
| **P1-4a usb 迁 core0** | 是（只改 `xTaskCreatePinnedToCore` 最后一个实参） | 低 | 优先级/栈/周期必须一起不动 | ✅ **已完成**，栈余量同量级、引导耗时不变 |
| **v1.6 崩溃红灯** | 是（`ws2812_boot_led_begin/finish` 各加一个分支） | 低 | 必须**纯增量**：非崩溃路径逐时序不变；必须做**零误报回归**（正常烧录不得亮红灯） | ✅ **已闭环**：真崩溃注入（`log_crash_led_{drill,visual}.txt`）+ 三次零误报回归（`log_crash_led_{regress,final}.txt`、`log_v162_final.txt`）+ **人工目视确认通过（v1.6.2）** |
| **P1-4b 健康位接 GUI** | 是（`gui_status_t` 加字段 + 状态栏/页面③各加一个**空文本**标签） | 低 | 健康时必须零宽度 ⇒ 正常布局逐像素不变 | ✅ **已完成**：0x00 与 0x04 两条路径均实测，**间距经目视确认正常**（v1.5.1） |
| **P0-1 TWDT 饥饿注入** | 是（仅演练构建，出厂固件不含） | 低（演练）/ 中（还原动作） | 必须用 `RTC_NOINIT` 门闩 + 验收后改回 0 重新烧录 | ✅ **已完成并已还原**，`reason=6` 实测闭环 |
| **P0-2 第三页面 + WS2812** | 是（GUI 新增页面 + 新增灯光组件接线） | 中 | 复用同一 ADI 画布（`lv_obj_set_parent` 迁移），不新增缓冲 | ✅ **闭环**（代码 + 启动侧验证 + **人工目视确认**，v1.5.1） |
| **P2 三项评估** | **否**（只出结论，不动任何参数） | 无 | 任何"优化"都必须先有量化判据 | ✅ 结论见 §九；**未改动 sdkconfig / 屏参 / HZ** |

架构收敛（阶段 3）虽是最彻底的方案，但改动面覆盖三个任务与全部 GUI 交互路径。
**v1.4 更新**：其中**风险最高、收益也最明确**的部分（IMU 取数从主循环剥离，即 R9）已随阶段 5 一并落地；
剩余部分（`env_task`/`ui_task` 拆分、usb 迁 core0）**收益递减**，见 §四·阶段 3 的再评估建议 ——
**建议先补量化判据（是否存在可观测的锁竞争/调度饥饿），再决定是否动手**，而不是照原计划机械执行。

---

## 七、产物索引

### 7.1 v1.3 批（阶段 0 / 1 / 2 验证产物，2026-09-20）

| 文件 | 内容 |
|---|---|
| `.workbuddy/stage1_验收报告.md` | 阶段 1 上板验收（dt 真实化 + 阻塞消除） |
| `.workbuddy/panic_audit.md` | 阶段 2(c) 的**逐路径阻塞审计**（开 panic 前的必备动作） |
| `.workbuddy/soak_report.md` | **8 h 过夜 soak 完整报告**（8 h soak 数据的出处） |
| `.workbuddy/log_soak8h.txt` | 8 h 原始串口日志（10.19 MB / 28,807 行） |
| `.workbuddy/soak_capture.py` | soak 采集脚本（加固版：增量落盘 + 自动重连） |
| `main/twdt.c` / `twdt.h` | L1 TWDT 订阅封装（唯一封装点） |
| `main/heartbeat.c` / `heartbeat.h` | L3 应用级心跳闸门（含存活证明接口） |
| `main/ringlog.c` / `ringlog.h` | **阶段 0.5 日志环形缓冲**（32 KB PSRAM + 游标回吐） |
| `.workbuddy/log_ringlog3.txt` | 阶段 0.5 板测日志（180 s，修复后版本） |
| `.workbuddy/tests/test_ringlog_wrap.py` | **回绕路径离线用例**（板测覆盖不到，4 场景） |
| `.workbuddy/diag.h` / `diag.c` | 阶段 0 观测（栈水位 / 堆水位 / RTC 黑匣子） |

### 7.2 v1.4 批（阶段 5 / 新组件 / 工具链，2026-09-20 晚）

| 文件 | 内容 |
|---|---|
| `components/imu_source/`（`imu_source.c/.h`） | **R9 闭环**：FIFO + INT1 硬件批采、无锁 seq 发布、递归总线锁、启动失败自动回退 |
| `components/gyro_tempcal/`（`gyro_tempcal.c/.h`） | 陀螺零偏-温度补偿（会话采集 + 最小二乘 + 稳态回退），NVS 落盘 |
| `components/button_ctl/`（`button_ctl.c/.h`） | 板载按键组件化，**边沿/状态事件投递语义**见组件头 §事件投递语义 |
| `main/main.c`（2104 行） | 集成上述三者；新增按键事件有界排空、FIFO 回退路径、`APP_PANIC_DRILL` 脚手架 |
| `tools/字体构造手册.md` | 引导页字库手工构造 6 步 SOP + 坑速查 + sparse cmap 查法 |
| `tools/make_boot_font.py` | 字体子集生成器（词法扫描 + `REQUIRED_CHARS` + 双重自检） |
| `tools/test_gyro_tempcal_fit.py` | 温漂最小二乘拟合的离线用例 |
| `.workbuddy/trend_heap.py` | 堆/PSRAM/栈趋势判定（泄漏 / 碎片 / 栈 / 复位四类判据） |
| `.workbuddy/log_query.py` + `tests/test_log_query.py` | 本地复刻 `grep_log` 语义（`last_n_only` = 搜索窗口，38 例全绿） |

### 7.3 v1.5 批（P0-1 / P0-2 / P1-4 / P1-5 / P2，2026-09-20 深夜）

| 文件 | 内容 |
|---|---|
| `main/wifi.c` / `wifi.h` | **P1-5**：4 态重连状态机、指数退避、连接看门狗、日志节流、状态快照 API（`wifi_get_state` 等）、`WIFI_RECONNECT_DRILL` 开关 |
| `main/main.c`（2340 行） | P1-4a/P1-4b 接线、`APP_HEALTH_DRILL`、P0-1 的 `APP_TWDT_STARVE_DRILL`、P0-2 的按键翻页与 WS2812 时序 |
| `main/gui.h` / `gui.c` | P1-4b：`GUI_HEALTH_*` 位定义 + `gui_status_t.sensor_health` + 状态栏 `!` / 页面③短码（健康时零宽度） |
| `main/WS2812_led.c` | P0-2：`LED_STRIP_MEMORY_BLOCK_WORDS` 1024→**0**（真实缺陷修复）+ 去掉 `ESP_ERROR_CHECK` 改降级返回 |
| `.workbuddy/log_p01_twdt_drill.txt` | P0-1 证据链：注入 → TWDT 超时 → abort → `reason=6` |
| `.workbuddy/log_p02_page_led.txt` | P0-2 第一次烧录：暴露 `ESP_ERR_NOT_FOUND`（灯不亮，加固逻辑生效未崩） |
| `.workbuddy/log_p02b_led_fix.txt` | P0-2 修复后：RMT 后端创建成功 + 绿灯时序 |
| `.workbuddy/log_p15_regress.txt` | P1-5 还原后回归（模式 0） |
| `.workbuddy/log_p15_drill1.txt` | **P1-5 演练 1**：强制断开 → 退避 → 重连成功 → 计数归零 |
| `.workbuddy/log_p15_drill2.txt` | **P1-5 演练 2**：错误 SSID ⇒ 退避 500→30000 ms 逐级升级 + 日志节流 |
| `.workbuddy/log_p14_health.txt` | P1-4 正常路径：`0x00 全部正常（首次检查）` |
| `.workbuddy/log_p14_health_drill.txt` | P1-4 演练：注入 `0x04 BMP280_MISSING`，标记路径零 E 级 |
| `.workbuddy/log_p14_final.txt` | **出厂固件回归**：三个任务核绑定 + WiFi + 健康位 + 引导 2330 ms 全项一致 |
| `.workbuddy/log_p2_lvgl_bench.txt` | P2：benchmark 跑通但 `scenes=0`（源码级原因见 §九·1） |

### 7.4 v1.6 批（崩溃红灯，2026-09-20 深夜）

| 文件 | 内容 |
|---|---|
| `main/main.c`（WS2812 段） | **v1.6**：`#include "esp_system.h"`、`APP_WS2812_CRASH_LED` + `WS2812_CRASH_PULSE_MS` + `WS2812_CRASH_CYCLES`、`ws2812_crash_reset()`、`begin()`/`finish()` 的崩溃分支 |
| `main/diag.c` | 交叉说明：`diag_is_cold_boot()`（冷启动二分）与 `ws2812_crash_reset()`（软件故障二分）**正交且刻意不相交** |
| `main/main.c`（演练段） | **v1.6.1**：`APP_TWDT_STARVE_DRILL` 增**模式 2**「可重复演示」（复位原因自限，替代 `RTC_NOINIT` 门闩） |
| `.workbuddy/log_crash_led_regress.txt` | **零误报回归**：`USB` 复位 → 无崩溃日志、绿灯、0 E 级 |
| `.workbuddy/log_crash_led_drill.txt` | **真崩溃闭环**：TWDT 注入 → `reason=6` → `检测到崩溃复位` + `崩溃红灯：慢脉冲 5 × 1500ms`（含门闩只注入一次、boot#2 全项健康） |
| `.workbuddy/log_crash_led_final.txt` | **出货固件回归**：演练宏归 0，零误报、绿灯、0 E 级、引导 2320 ms |
| `.workbuddy/log_crash_led_visual.txt` | **v1.6.1 模式 2 演示**：注入 1 次 → TWDT 真崩溃 → boot#2 `reason=6` 红灯；boot#2 全程健康（28 s 心跳正常） |
| `.workbuddy/log_v162_final.txt` | **v1.6.2 收回演练后的出货固件回归**：`USB` 复位 → 0 误报、绿灯、0 E 级、无演练注入、引导 2280 ms |
| `.workbuddy/log_hb_rate_check.txt` | **v1.6.3 心跳口径回归**：26 窗口 `sensor` 恒 **+20**、`env` 增量 **{0,2}**（严格 5 s 一次）、`wifi` **{0,1}**；假活告警 0 / E 级 0 / `lag=0` |

---

### 7.5 v1.8 批（重构批：6 次模块抽取/拆段 + benchmark 条件化，2026-09-24）

| 产物 | 内容 |
|---|---|
| `main/gui_draw.c/.h`、`main/gui_theme.h` | **P2-1**：③ 页 ADI 自绘引擎出 gui.c（gui.c 1997→1506）；几何常量 → gui_draw.h、配色 → gui_theme.h |
| `.workbuddy/p2ref/gen_eqtest.py`、`.workbuddy/p2ref/eqtest/` | **P2-1 像素级对拍**：宿主机 x86 编译"新实现 vs 从 `gui.c.pre` 逐字切片的老实现"，同一组 (roll,pitch,valid) 渲染后 `memcmp` 48400×2 字节。**cases=520 mismatch=0**，gcc `warning=0` |
| `.workbuddy/p2ref/main.c.pre`、`split_sensor_task.py` | **P2-2**：`sensor_display_task` 831→401 行，拆出 `bringup`/`poll_env`/`report_1hz`；脚本含**注释状态机自检** |
| `main/gui_boot_ui.c/.h`、`main/gui_widgets.h` | **P3-1**：引导页整块出 gui.c（gui.c 1506→1299）；新增 API 仅 `gui_boot_ui_set_active(bool)` |
| `.workbuddy/p2ref/split_gui_boot.py` | P3-1 机械变换脚本：区间**按内容标记定位**（非硬编码行号）+ 注释守恒式 + 词法状态机末态自检 |
| `.workbuddy/p2ref/verify_pure_move.py` / `eqverify_report.txt` | 🔴 **纯搬移的机械等价性证明**（技能 `refactor-equivalence-proof` 的 C 特化版）：花括号配对取单元 → 剥注释/缩进 → 套显式 rename map → 断言基线单元在目标文件里**连续出现**。**P2+P3 合计 79/79 PASS**，rename map 23 条全部命中 |
| `.workbuddy/p2ref/log_shape_diff.py` | 日志消息模板集合对比（**必须配阴性对照**：同固件两轮互比） |
| `.workbuddy/p2ref/check_bench_flags.py` | **P3-2**：读 `compile_commands.json` 核验 benchmark 开关 ON/OFF 两态下 main.c 的 `-I`/`-D` 是否按预期翻转 |
| `main/CMakeLists.txt` | **P3-2**：`APP_RUN_LVGL_BENCHMARK` cache 变量（默认 0）；`-Wno-error=cpp` 改为挂在 `CONFIG_LV_USE_DEMO_BENCHMARK`（= 那条 `#warning` 的真正来源） |
| `.workbuddy/log_p3verify_a.txt` / `_b.txt` | P3 固件 30 s 冷启动 ×2：`E (`=0、崩溃 0、`ADI 画布 220x220 RGB565 = 96800 B` 逐字保留、IMU 20Hz、FIFO `ovf=0(+0) err=0(+0)`、堆 int=83K/psram=7582K、ringlog `丢=0` |

**P3 固件身份**：bin **1 601 232 B**；ELF SHA256 `c276c91a29fe2282f228b7d1834bc61ce0378e08899f98e549075bd5862555f4`（`Hash of data verified`）。
**告警**：0 error；12 warning 全为 LVGL 9.6 的 `lv_obj_add_flag`/`remove_flag` 弃用告警，与改动前基线**同量**（add=3 / remove=9）。

### 7.6 v1.8 收尾：仓库完整性修复（非固件改动）

P3 交付收尾扫 `git status` 时发现的**独立于本轮重构的既有缺陷**：**HEAD 处的树根本编不出来。**

| 现象 | 证据 | 处置 |
|---|---|---|
| `main/CMakeLists.txt` 的 `SRCS` 点名 `diag.c` / `twdt.c` / `heartbeat.c` / `ringlog.c`，`PRIV_REQUIRES` 点名 `gyro_tempcal` / `imu_source` / `button_ctl`，**但这些文件在 HEAD 里不存在** | `git ls-tree -r --name-only HEAD -- <path>` 空输出；`git check-ignore -v` 无输出（⇒ **不是被忽略，只是从未 `git add`**） | `git add` 全部：4×(`.c`+`.h`) + 3 个组件目录（154 KB，只含 `.c/.h/CMakeLists.txt`） |
| 3 个字体 `.c`（`lv_font_boot_cjk_26` / `lv_font_dseg7_26` / `lv_font_dseg7_69`）同样在 `SRCS` 里却未跟踪；字库再生成的输入 `DSEG7Classic-Bold.ttf`(23 KB) 也未跟踪 | 同上 | `git add` |
| `.gitignore` 点名排除了 `tools/make_boot_font.py`，而 `tools/字体构造手册.md`（该脚本的完整 SOP）已入库 ⇒ **手册描述的工具在仓库里不存在**（与 v1.7 修裸 `*docs` 同类） | `git check-ignore -v tools/make_boot_font.py` 命中；同目录 `check_boot_log_width.py` 一行是死规则（文件已不存在） | 删这两行；`git add tools/make_boot_font.py` |
| `.workbuddy/`（11 MB / 150+ 文件）未被 `.gitignore` 覆盖 | `git ls-files .workbuddy` 为空（从未入库）；主体是 `tmp/` 2.2M · `ui_preview/` · `log_*` · `backup_*` · 中途快照 | 新增 `/.workbuddy/` 整目录忽略（长期结论已落在 `docs/` 与 `tools/`） |

**规模**：本轮补入 **3 838 行源代码** + 3 个字体 `.c`(≈159 KB) + `.ttf` + 2 个 `tools/` 文件。
**未做**：未提交（只 `git add`）；提交落在 worktree 分支 `workbuddy/master-4d2ac383`，`master` 不受影响。
**教训**（已入 `tools/陷阱速查.md` 54–57）：`git check-ignore` 无输出 **≠** 已入库，判据要用构建脚本的 `SRCS`/`PRIV_REQUIRES` + `git ls-tree`。
（追记：上述改动已随后续提交入库，见 §7.7。）

### 7.7 v1.9 批（项目收尾审查 + 凭据泄漏处置 + 鲁棒性评估，2026-09-24 傍晚）

**本批未改固件源码** ⇒ 固件身份不变（`c276c91a…`），无需重新编译烧录。
判据：`stat` 显示 `main/*.c` 时间戳（17:05:51）**早于** `build/*.elf`（17:06:12）。

| # | 事项 | 证据 / 判据 | 产物 |
|---|---|---|---|
| 1 | **仓库完整性第 3 例**：裸规则 `wifi.h` 误伤 `main/wifi.h`（纯接口头、零凭据）⇒ HEAD 编不出来 | `git check-ignore -v main/wifi.h` 命中 `.gitignore:79`；`git log --all --full-history -- main/wifi.h` 空 | 删该规则 + `git add main/wifi.h` |
| 2 | **凭据泄漏（历史级）**：ESP-IDF 的 `wifi` 组件自行打印 `connected with <SSID>`，而 `.gitignore` 只挡 `*.log`、挡不住 `.txt` 采集产物 ⇒ 8 个已删文件的历史提交含 SSID | 扫全部 refs 的全部 blob；命中 `5f57f09`（**同时在 `master` 上**）与 `5a63ac5`（挂在 `refs/cline/checkpoints/*`） | `git filter-branch` 重写全部 refs + 清 `refs/cline/`（93 个）+ 删 `refs/original` + `reflog expire` + `gc --prune=now` |
| 3 | **泄漏清除的最终判据** | 扫 git 对象库**全部** blob（183 个，`--batch-all-objects`，含不可达）⇒ **零命中**；且三个分支的 **HEAD tree hash 与重写前逐字一致**（`master 15ab041` / `workbuddy 5863902` / `copilot e087c1f`）⇒ 工作区未动 | `tools/check_credential_leak.py --git-objects` |
| 4 | **可构建性：从"缺文件"变为"照文档做一步"** | 新增 `main/password.h.example` 模板；凭据文件继续不入库 | `main/password.h.example` |
| 5 | **新增只读自查工具 ×2** | 均以机器判据替代人眼审查 | `tools/check_head_buildable.py`（SRCS/组件/include 闭合）· `tools/check_credential_leak.py`（工作区 + 对象库） |
| 6 | **鲁棒性评估** | 结论：需要补测、不需要测试工程（2 P0 + 4 P1 + 5 不建议） | `docs/robustness-assessment.md` |

**本批暴露的两处「必须知道」的边界**：
1. 🔴 **72 h 长测不覆盖当前固件** —— 采集窗口 `09-21 07:56 → 09-24 08:03`，收官报告只声明验证了「阶段 5 + P0/P1/P2 批」，
   而 P3 批在 `09-24 17:06` 才编译 ⇒ **当前固件的长时稳定性尚未验证**（建议重跑 8 h，见鲁棒性文档 §P0-1）。
2. 🔴 **一处代码级缺口（未修）** —— `main.c` L1820/L1823/L1824 用 `ESP_ERROR_CHECK` 包了三个依赖 **LCD 排线**
   的调用（`lcd_init` / `lcd_test_solid_colors` / `lcd_test_color_bars`）⇒ 排线接触不良即 `abort` → **无限重启**；
   而 `lcd_init()` 内部本有完整错误返回与 `err:` 资源清理，是**调用方把这条错误路径废掉了**。
   另：`lcd_test_*` 是测试彩条却跑在生产启动路径上（P3-2 已给 LVGL benchmark 做过同类处理，此处应一致）。

**历史重写的影响面（供后续校核）**：全部 refs 被重写 ⇒ **旧提交 SHA 全部失效**（`rev-list --all --count` 305 → 32，
减少部分是 93 个编辑器检查点 ref + `--prune-empty` 移除的空提交）。这是**不可逆**操作，
清理前的完整 `.git` 已备份在 `.workbuddy/backup_git_prepurge/`（该目录被忽略、不入库）；
⚠️ 备份本身**含该凭据**（以压缩的 git 对象形式存在，字节扫描看不到），确认无误后应删除。

---

## 八、v1.4 新增能力（v1.3 文档未覆盖）

本节补记 v1.3（15:45）之后新增的两项能力，以及一处重要的**设计取舍**说明。
IMU 采样源的实现细节见 §R9 闭环结果，此处不重复。

### 8.1 陀螺零偏-温度补偿（`components/gyro_tempcal/`）

**它解决的是 R4 遗留的尾巴**：R4 只解决了"积分步长用实测 dt"，
但没有解决"零偏本身随温度漂移"。而 **yaw 是纯积分、无磁力计校正** ⇒
1 dps 的残余零偏 = **每分钟 60° 的航向漂移**，界面上的 yaw 几分钟就转到无意义的角度。

**模型**：每轴一阶线性 `bias(T) = b0 + k·(T − T_ref)`，系数由**最小二乘闭式解**拟合。

> 🔴 **本模块的真实定位必须说清楚：它在当前产品工况下实际是一个「零偏标定器」，不是完整温漂模型。**
>
> - 斜率 `k` 要能被辨识，标定点必须跨越足够温差（`MIN_SPAN_C = 10 ℃`）；
> - 但产品长期通电 ⇒ 重启时芯片已处于**热平衡** ⇒ 实测 50 个样本温度跨度仅 **0.3 ℃**（甚至 0.03 ℃）；
> - ⇒ 稳态回退路径把 **`k` 置 0**，只标定 `bias_ref`（当前温度下的残余零偏）。
>
> **`k=0` 不是缺陷**：温度不变时 `k·(T−T_ref)` 恒为 0，取任何值都不影响输出。
> 真正被消费、也真正有价值的就是 `bias_ref`。
>
> ⚠️ **两条不可再据此宣传的早期意图**（均已被实机证伪，见 `.workbuddy/memory/2026-09-20.md` §20.6）：
> ① "冷启动本身就是一次天然温度扫描" —— 只在**冷态上电**时成立；
> ② "多开几次机就会覆盖更宽温度区间、系数逐步收敛" —— **当前实现做不到**，
> 因为 `try_commit()` 成功后调用 `reset_accumulators()` 清空点序列 ⇒ 每次开机都从同温度新点重算
> ⇒ 新模型**覆盖**旧模型 ⇒ 无跨开机累积。
> 要让 `k` 真正收敛，靠的是**人为制造温变**（产线夹具），属产品流程问题，不是代码问题。

**实测效果**：压掉 **91.4%** 的 yaw 慢漂（−3.706 → +0.318 deg/min），与实测漂移吻合 93.6%。
落盘到 NVS，拟合通过后**立即**投入修正，无需重启。

### 8.2 按键组件化与事件投递语义（`components/button_ctl/`）

**解决两件事**：① 把原堆在 `app_main` 末尾的 ~45 行按键代码摘出来；
② **把"回调运行在谁的任务里"这条并发前提写成 API 契约**。

| 主题 | 约定 |
|---|---|
| 回调线程 | 运行在 **`iot_button` 组件的内部任务**，**不是**主循环/LVGL 任务 |
| 回调内禁止 | 耗时操作、任何阻塞调用、**直接调 LVGL API**（会踩线程安全，画面撕裂/断言/偶发死机且极难复现）|
| 正确姿势 | 回调**只做转发**（投队列），真正的动作放主循环 —— 本模块提供 `button_ctl_poll_event()` |
| 阈值 | 长按 **1000 ms** / 短按 **300 ms**，是**实物板上实测调准的，不要改**；`0` 会被 `iot_button` 解读为"用驱动默认值"，必须显式填 |

> 🔴 **边沿事件 vs 状态事件（API 契约，不是实现细节）**
>
> - **边沿事件**（单击/双击/按下/抬起/按压结束/长按开始/长按抬起）：
>   每次发生投一条队列消息，**保序、不合并、不丢**（队列深度 16）。
> - **状态事件**（长按保持 `LONG_HOLD`）：驱动侧按住期间 **每 20 ms 重复触发（50 Hz）**，
>   它是"此刻仍处于长按"这个**状态的刷新**，不是"又按了一下"。
>   ⇒ **不进入队列**：驱动侧只累加计数，`poll` 时在队列为空时**合并成一条**返回。
>
> **踩过的坑（务必别改回去）**：把 50 Hz 的状态按"一条消息"塞进深度 16 的**有界队列**，
> 而消费方（主循环 50 ms/拍 = 20 Hz）跟不上 ⇒ 净积压 30 条/s ⇒ 长按约 **0.5 s 后队列必满**。
> **更坏的是**：队列被过期的 HOLD 占满后，松手瞬间驱动的 `长按抬起 / 抬起 / 按压结束`
> 三条**边沿**事件会被 `xQueueSend(...,0)` **全部丢掉** —— 一个没人要的状态事件，
> 把真正有信息量的收尾事件挤掉了。
> ⇒ 修复后验收：`长按开始`/`长按抬起` **8/8 成对**，W 级告警从估算 1392 条降到 **0 条**。
> ⇒ 由此推出两条铁律：**不可用 `LONG_HOLD` 的条数统计"长按了几个周期"**（条数取决于你 poll 多快，
> 不是事实量）；**主循环不要写 `while (poll(...))` 无界循环**（长按期间每次调用都可能返回一条）。

### 8.3 一处重要的设计取舍：为什么是"取最新帧"而不是"逐帧消费"

`imu_source_get_latest()` 的语义是给**当前最新那一帧**，连续两次调用若中间无新数据会返回同一帧。
这是刻意的，理由：

- 主循环要的是"**此刻**的姿态"，不是"历史队列里的下一帧"；
- 解算 `dt` 用**实测时间差**（阶段 1 的成果），所以偶尔跨帧完全无害；
- 反过来，若严格逐帧消费，一旦主循环偶尔落后（如某拍 I2C 事务超时 1 s），
  就会**永远追不上** 100 Hz 的生产速率，越积越多。

**代价（如实记录）**：极端情况下读者可能读到"写者刚写了前半"的撕裂数据 ⇒
用 **seq 双读校验**消除（读前取一次、读完再取一次，两次相同才采纳，否则本拍跳过）。
20 Hz 读 / 100 Hz 写下，这种情况概率极低，跳过一拍对姿态解算毫无影响。
**注意**：这解决的是**帧内撕裂**；`imu_source` → GUI 之间的**结构体级**共享仍未做 seqlock ——
**v1.5 定论：决定不引入**（无观测到的锁竞争故障，见 §四·阶段 3）。

### 8.4 按键第三页面 + WS2812 初始化状态灯（P0-2，2026-09-20）

**需求**：① 按键单击在「主界面 ↔ 姿态仪全屏页」之间切换，第三页**铺满姿态仪、不含其它传感器元素**；
② WS2812 初始化状态灯：进度黄 → 结果色（成功绿 / 失败红）→ 保持 10 s → 闪 5 s → 熄灭。

**第三页面的关键设计取舍：迁移而非重建。**
ADI 表盘是一个 `lv_canvas`（150×150 RGB565 缓冲）。如果为第三页再建一个画布，
就要把 45 KB 的绘制缓冲和整套渲染逻辑复制一份。实现改为
**`lv_obj_set_parent()` 把同一个画布对象在 `s_scr_main` / `s_scr_attitude` 之间迁移**：

| 方案 | PSRAM 占用 | 渲染器 | 风险 |
|---|---|---|---|
| 复制画布 | +45 KB | 两份，需同步 | 两份状态不一致 |
| **迁移对象（采用）** | **+0** | 复用同一份 | 迁移时需重设 `align` |

代价是切页时要按目标页重设对齐（主界面 `TOP_MID,0,DIAL_TOP`；第三页 `TOP_MID,0,28`），
以及进入第三页时要补刷一次大字读数（隐藏期间节流缓存不更新）。两者都已在 `gui_page_show()` 内处理。
`gui_page_show()` 做了引导期屏蔽 + 幂等 + LVGL 加锁保护，因此从任意位置重复调用都安全。

**旧页面语义**：`gui_page_get()` 在引导页期间返回 `GUI_PAGE_MAIN`（因为引导页结束后必然进主界面），
避免调用方拿到一个"根本不存在"的第三态。

**WS2812：本次实测抓到并修复一个真实缺陷。**
`led_strip` 组件走 RMT 后端。首次烧录的日志是 `E WS2812: 创建LED灯带对象失败(ESP_ERR_NOT_FOUND)`，
灯完全不亮。根因在**组件源码层**（非本工程代码）：
`LED_STRIP_MEMORY_BLOCK_WORDS` 配成 **1024** 时，在**非 DMA** 模式下换算出的通道位请求
会占满全部 TX 通道位 ⇒ RMT 驱动回 `no free tx channels` ⇒ `ESP_ERR_NOT_FOUND`。
按官方示例的非 DMA 分支改为 **0**（让驱动自选）后恢复正常。

同时把 `configure_led()` 里的 `ESP_ERROR_CHECK` 换成**降级返回 NULL**：
直觉上"灯不重要，别为它崩机"，于是先按"不崩"写；**首次烧录实测确认了这条加固确有必要**
——保留原写法的话开机早期 `ESP_ERROR_CHECK` 失败会**直接 abort 整机**，
而那时屏幕/传感器/网络都还没起来，故障现象会完全误导排查方向。

最终时序（实测，`log_p02b_led_fix.txt`）：进度期黄 → 成功绿、保持 10 s → 闪 5 s（亮 250 ms / 灭 250 ms）→ 熄灭。
亮度 40/255（这是"状态指示"不是照明，全亮刺眼）。

> ✅ **人工目视确认通过（v1.5.1，2026-09-20）** —— 原待确认项（日志只能证明"时序代码被执行了"，不能证明"眼睛看到的对"）：
> · 单击**流畅切页**、切页后表盘位置**正确**；
> · 第三页三行大字（26 号，行高 36，y=190/232/274，末行底 310 < 320）**未越界、未压线**；
> · 灯色（黄/绿/红）、亮度 40、10 s/5 s 时序观感**正常**。

### 8.5 崩溃红灯：复位后判因指示（v1.6，2026-09-20）

**需求**：系统崩溃时用板载 WS2812 显示红色。
**结论**：**能做，但唯一可靠的落点是"复位之后"，不是"崩溃瞬间"。**

#### 8.5·1 为什么不能在"崩溃瞬间"点灯（源码级事实）

| # | 事实 | 出处 |
|---|---|---|
| 1 | panic 路径**不经过** `esp_restart()` | `esp_system/panic.c` → `panic_restart()`；而 `port/panic_handler.c` 的 `panic_restart()` 直接调 **`esp_restart_noos()`** |
| 2 | `esp_register_shutdown_handler()` 注册的回调在崩溃时**一次都不执行** | 该回调只在 `esp_restart()` 内经 `esp_sys_event_trigger(ESP_SYS_EVENT_SHUTDOWN)` 触发 |
| 3 | 官方**无** panic 用户回调可挂 | `CONFIG_ESP_SYSTEM_PANIC` 只有 print+reboot / print+halt / silent-reboot / gdbstub 四选一（另有 coredump） |
| 4 | 在 panic 里点灯会**挂死**，反而丢现场 | `led_strip_refresh()` → `rmt_tx_wait_all_done(chan, -1)`（`esp_driver_rmt/src/rmt_tx.c`）**以 `portMAX_DELAY` 等信号量**，而 panic 上下文中断已关、调度已停 |

⇒ 方案据此定义为：**复位后读 `esp_reset_reason()` 判因，再决定启动灯色。**

#### 8.5·2 范围选择：为什么是"仅软件故障"四项

用户拍板取最保守档。另两档被**刻意排除**：

| 档 | 集合 | 判定 | 理由 |
|---|---|---|---|
| ① **仅软件故障** | `PANIC` / `INT_WDT` / `TASK_WDT` / `WDT` | ✅ **采纳** | 四项全部只由真实故障产生 ⇒ **零误报** |
| ② ＋电源异常 | ＋`BROWNOUT`（`PWR_GLITCH` 在 S3 不可达） | ❌ 排除 | 与 `diag_is_cold_boot()` 的"冷启动"语义**冲突**（同一事件被贴两个标签）；阈值 `LVL_SEL_7` = 2.44 V 只捕捉深跌；**从未实测到**（28 份日志 0 次）；无软件手段可验证 |
| ③ 全部非正常复位 | ＋`UNKNOWN` ＋`DEEPSLEEP` ＋5 项死枚举 | ❌ 排除 | `DEEPSLEEP` 是**正常**深睡唤醒 ⇒ 必然误报；`UNKNOWN` 是兜底桶（`diag.c` 自注"多出现在 soft-reset 后寄存器读取异常"） |

**🔴 关键校正：`esp_reset_reason_t` 的枚举表 ≠ 本芯片可达集。**
`port/soc/esp32s3/reset_reason.c` 只映射 16 项中的 **11 项**，`ESP_RST_EXT` / `JTAG` / `EFUSE` / `SDIO` / `CPU_LOCKUP` **在 S3 上永不产生**
（`CPU_LOCKUP` 仅 c5/c61/h4/p4 有映射；S3 的双异常走 panic 处理器的 `default` 分支 ⇒ 报 `ESP_RST_PANIC`）。
**实测校对**：27 份实抓日志里 esptool 硬复位**全部**是 `ESP_RST_USB(11)`，一次 `EXT` 都没有 —— 此前"EN 脚复位 = `EXT`"的说法据此更正。

**为何必须含 `INT_WDT`**：崩溃类原因有一半靠 **RTC hint** 传递（`esp_reset_reason_set_hint()` 写 `RTC_CNTL_STORE6_REG`），
而 S3 的 `get_reset_reason()` **只采纳 `{PANIC, BROWNOUT, TASK_WDT, INT_WDT}` 四种**；且 IWDT(800 ms) 会**抢在** TWDT(5 s) 之前触发，
只收 `TASK_WDT` 会把一部分 TWDT 饥饿漏判（与 P0-1 演练记录的是同一个坑，见 §6.2）。

**🔴 前提条件（不得破坏）**：本方案依赖 **`CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y`** ——
若配成 `PRINT_HALT` / `GDBSTUB`，panic 后芯片走 `"CPU halted."` 分支**停住不重启**，"复位后判因"将**永久拿不到那次复位**。
（本机 `PANIC_REBOOT_DELAY_SECONDS=0`、`TASK_WDT_PANIC=y`、`COREDUMP_TO_NONE=y`，均已满足。）

#### 8.5·3 实现（`main/main.c` WS2812 段）

| 位置 | 行为 |
|---|---|
| `ws2812_crash_reset()` | 把 `esp_reset_reason()` 归入"软件故障类"（上述 4 项） |
| `ws2812_boot_led_begin()` | 正常 = **黄**（原行为）；崩溃 = **红常亮**，并打 `W 检测到崩溃复位（reason=N）：引导灯改为红色常亮` |
| `ws2812_boot_led_finish()` | 正常 = 原有"结果色保持 10 s + 快闪 5 s"；崩溃 = **慢脉冲 1.5 s × 5（共 15 s）后直接 `return`** |

**三个刻意的设计点**：
- **不让位**：崩溃分支在 `finish()` 里 `return`，不执行常规结果色 —— 否则"崩溃后又初始化失败"会被常规红灯覆盖，丢掉"这次是崩溃"的信息；
- **可区分**：崩溃 = 慢脉冲（1.5 s 级），初始化失败 = 常亮 10 s + 快闪（250 ms 级），两种红色不会混淆；
- **不改变编排时延**：慢脉冲总计 15 s，与常规结果灯 15 s **等长**，`app_main` 末尾的阻塞时长不变。

> 顺带在 `diag.c` 的 `diag_is_cold_boot()` 上加了交叉说明：**"冷启动"二分与"是否软件故障"二分是两个正交分类，刻意不相交**
> （冷启动集 `{POWERON, EXT, BROWNOUT, PWR_GLITCH}` vs 崩溃集 `{PANIC, INT_WDT, TASK_WDT, WDT}`），
> 以免后人把两者合并。

#### 8.5·4 验证结果

| 日志 | 场景 | 结果 |
|---|---|---|
| `log_crash_led_regress.txt` | 正常烧录复位（`USB`） | ✅ **零误报**：无崩溃日志、绿灯、0 E 级、引导 2300 ms |
| `log_crash_led_drill.txt` | `APP_TWDT_STARVE_DRILL=1`：20 s 停喂 → TWDT **真崩溃** | ✅ boot#1 注入 → `E (26006) task_wdt: Aborting.` → boot#2：`重启原因: 任务看门狗 (reason=6)` + **`W (997) 检测到崩溃复位（reason=6）：引导灯改为红色常亮`** + **`W (4147) 崩溃红灯：慢脉冲 5 × 1500ms`**；门闩只注入 1 次；boot#2 之后堆/栈/心跳/ringlog 全部正常 |
| `log_crash_led_final.txt` | 出货固件（演练宏归 0） | ✅ 零误报、绿灯、0 E 级、引导 2320 ms |
| `log_v162_final.txt` | **v1.6.2 收回演练后的出货固件回归**（`APP_TWDT_STARVE_DRILL=0`） | ✅ 零误报、绿灯、0 E 级、**无演练注入**、引导 2280 ms（与 `log_crash_led_final.txt` 同量级） |
| `log_crash_led_visual.txt` | `APP_TWDT_STARVE_DRILL=2`（**可重复演示模式**，复位原因自限） | ✅ 注入 **1 次** → `E (26006) task_wdt: Aborting.` → boot#2：`reason=6` + **`W (997) 检测到崩溃复位（reason=6）：引导灯改为红色常亮`** + **`W (4117) 崩溃红灯：慢脉冲 5 × 1500ms`**；boot#1 零误报；boot#2 稳定跑到窗口末（`hb_sensor_attitude`/`hb_env_measurement`/`hb_wifi_link` 全正常）；E 级仅那条**故意**触发的 TWDT |

#### 8.5·5 已知边界与后续可选项

- ✅ **观感已确认（v1.6.2）**：崩溃后引导阶段**红色常亮**、结束阶段**慢脉冲**（1.5 s/1.5 s × 5）、与"初始化失败红"**肉眼可区分**、亮度 40 下红/黄/绿观感正常 —— 三项均由用户现场确认；
- **人工演示通道（v1.6.1）**：用 `APP_TWDT_STARVE_DRILL=2` —— **每次复位重演一次**，无需重新烧录；
  切勿用模式 1 做演示（`RTC_NOINIT` 门闩残留会导致**静默不触发**，见 `MEMORY.md` 陷阱 34）；
- **仅覆盖软件故障**：电源类（`BROWNOUT`）与非正常复位全集**刻意不覆盖**，理由见 §8.5·2；
- **可选下一步（本次未做）**：① 改成"常驻红直到按键确认"（需接 `button_ctl`）；② 把崩溃原因同步显示到 LCD 状态栏。

---

## 九、P2 三项评估结论（2026-09-20 深夜）

> **本节的纪律**：**只出结论，不改动任何已验证的运行参数。**
> 三处被评估对象 —— LVGL 屏参、PSRAM 配置、`CONFIG_FREERTOS_HZ` —— 全部**保持原值**
> （sdkconfig 本次**未重新生成**，只读核对）。
> 每条结论都给出「要不要做 / 代价 / 风险」三要素，并注明证据等级。

### 9.1 LVGL GUI 优化空间 → **结论：不要动**

**已核对的现状**（`main/lcd.h`、`main/gui.c`、`build/config/sdkconfig.h`）：

| 参数 | 值 | 说明 |
|---|---|---|
| 屏幕 | 240×320 RGB565 | 满帧 = 153,600 B |
| SPI 像素时钟 | **40 MHz** | 理论上限 ≈ 5 MB/s ⇒ **满帧刷新 ≈ 30.7 ms（≈32.5 FPS 上限）** |
| 绘制缓冲 | `240 × 40 px × 2`（双缓冲） | 即 19,200 B × 2 = **38.4 KB 内部 DMA RAM** |
| LVGL 刷新周期 | `CONFIG_LV_DEF_REFR_PERIOD = 33` ms | ≈30 Hz |
| 姿态刷新率 | 20 Hz | 表盘脏矩形 ≈ 150×150 ⇒ 每次 ≈ 45 KB ⇒ **约 9 ms 刷屏** |
| `LV_ATTRIBUTE_FAST_MEM_USE_IRAM` | **y** | 热点代码已在 IRAM |

**推断**：SPI 带宽**远未打满** —— 20 Hz × 45 KB = 900 KB/s，仅为 5 MB/s 的 **18%**。
实测侧证据一致：8 h soak 期间 IMU 稳定 20 Hz、零缺拍，`lvgl_port_lock(100)`
超时分支**零命中**，栈/堆水位为常数。

**逐项评估**：

| 可选优化 | 收益 | 代价 / 风险 | 判决 |
|---|---|---|---|
| 提高 SPI 时钟 40→60/80 MHz | 刷屏时间近半 | ILI9341 规格上限 ≈62.5 MHz（tcyc ≥16 ns）；超规格运行依赖模块个体差异 | ❌ **不做**：拿硬件风险换一个**不需要**的指标 |
| 姿态节流再粗化（现 0.5°） | 减少脏矩形次数 | 观感变差 | ❌ 不做（现有量化已够） |
| 姿态降到 15 Hz | 省 ~25% 渲染 | 表盘观感变滞 | ❌ 不做（余量充足） |
| 绘制缓冲挪到 PSRAM | 释放 38.4 KB 内部 RAM | DMA 需 GDMA + 更慢；当前 `buff_dma=true` 用内部 RAM 是**正确**做法 | ❌ 不做 |
| 开 `CONFIG_LV_USE_PERF_MONITOR` | 屏幕 FPS/CPU 浮层 | 需重建 sdkconfig；本身有运行开销 | 🔶 **仅测量场景**，见下 |

> **📌 一条值得单独记下的结论：LVGL 官方 benchmark 在本工程下"跑了但不出数"，是配置使然，不是脚手架坏了。**
>
> 本工程 `main.c` 已内置 `APP_RUN_LVGL_BENCHMARK` 脚手架（含 FPS/CPU 汇总回调）。
> 本次实测（`log_p2_lvgl_bench.txt`）：benchmark **正常启动**（`t=1380ms LVGL benchmark 启动: 240x320 ... 16 个场景`），
> 跑满约 69 s 后回调触发，但 **`scenes=0 均值 FPS=0 CPU=0%`**。
>
> **源码级原因**（`managed_components/lvgl__lvgl/demos/benchmark/lv_demo_benchmark.c`）：
> · 第 62 行 `#if LV_USE_PERF_MONITOR` 包住了 `sysmon_perf_observer_cb`；
> · 第 516-523 行：该开关为 0 时**不注册 observer**，场景标题直接显示 `"LV_USE_PERF_MONITOR is not enabled"`；
> · 而 `summary->valid_scene_cnt` 只在 observer 产出的性能数据上累加（`summary_create()` 要求 `measurement_cnt > 1`）。
> ⇒ `CONFIG_LV_USE_PERF_MONITOR=n` ⇒ **observer 从不触发** ⇒ `valid_scene_cnt` 恒为 0 ⇒ 均值全 0。
>
> 要拿到引擎级 FPS/CPU，必须开 `CONFIG_LV_USE_PERF_MONITOR=y`（Kconfig 项 ⇒ 需删 `sdkconfig` 重建，
> 且它会给每帧加一个浮层渲染）。**按用户"不改动已验证运行参数"的决策，本次不开** ——
> 因此 §9.1 的结论建立在**上述带宽推算 + soak 实测**两条独立证据上，而不是 benchmark 数字。
> 这条源码级结论本身有价值：它把"benchmark 出数为啥是 0"从"玄学"变成了可复现的配置事实。

### 9.2 PSRAM 带宽争用 → **结论：不是当前瓶颈；真正的约束是内部 DRAM**

**先纠正一个容易沿用的错误直觉**：本项目早期文档（R8）写过
"Octal PSRAM@80 MHz 存在带宽争用（与 LCD SPI DMA 共享外部总线时序窗口）"。
**这条在 ESP32-S3 上不成立**：S3 的 Octal PSRAM 挂在**专用的 SPI0/1 控制器与独立引脚组**上，
而 LCD 走的是 `SPI2_HOST`（`lcd.h:33`，与 LSM6DS3 共用）。
两者**不共享总线**，因此不存在"LCD DMA 抢 PSRAM 时序窗口"这种争用。

**PSRAM 真正参与的地方只有两处**（都不是带宽问题，而是**访问延迟**）：
1. `CONFIG_SPIRAM_RODATA=y` ⇒ 只读数据（含 LVGL 字模位图表）落 PSRAM ⇒ 每次字形查找可能缺 cache；
   缓解手段已经就位：32 KB 数据 cache + `LV_ATTRIBUTE_FAST_MEM_USE_IRAM=y`（热点**代码**在 IRAM）。
2. LVGL 大块分配（`> CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL = 4096`）落 PSRAM ⇒ 对象遍历时访问延迟高。
   实测 PSRAM 空闲 **7.66 MB 稳定零漂移**，无分配失败。

**真正紧张的是内部 DRAM** —— 本次拿到了一组**对照实测**（同一固件骨架，仅切换 `APP_RUN_IMU_GUI`）：

| 场景 | 内部堆空闲 | 最大可分配块 | `app_main` 栈余量 |
|---|---|---|---|
| **GUI 关闭**（对照组） | **222 KB** | **144 KB** | 6192 B |
| **GUI 开启**（生产） | **82 KB** | **31 KB** | 2224 B |
| 差值 | **−140 KB** | **−113 KB** | −3968 B |

⇒ **LVGL 及其双 DMA 绘制缓冲约占用 140 KB 内部 DRAM**，是三方（WiFi 静态 TX/RX 缓冲、
LCD DMA 缓冲、LVGL 缓冲）中最晚进场、也最大的一方。这也解释了 `sdkconfig.defaults`
里那两条看似"绕远"的配置为何必要：`ESP_ERR_NO_MEM at wifi.c:88` 的真实成因就是内部 DRAM 被 LVGL 挤空。

**判决**：
| 可选动作 | 判决 |
|---|---|
| 调 PSRAM 速度/模式 | ❌ 不做（80 MHz / OCT 已是该模组上限，且不是瓶颈） |
| 关 `SPIRAM_RODATA` 把 rodata 拉回内部 | ❌ 不做（会挤内部 DRAM，方向相反） |
| 把 LVGL 大对象显式钉到 PSRAM | 🔶 **方向正确但目前无需求**（已有 `ALWAYSINTERNAL=4096` 这道闸门） |
| **在文档/注释里纠正"PSRAM 与 LCD 共享总线"的旧表述** | ✅ **已做**（本节即为更正） |

### 9.3 `CONFIG_FREERTOS_HZ` 评估 → **结论：保持 100，不改**

**现状**：`CONFIG_FREERTOS_HZ = 100`（10 ms tick，只读核对 `build/config/sdkconfig.h`；不在 `sdkconfig.defaults` 中）。

**量化核对 —— 工程内所有周期性等待是否被 10 ms 粒度破坏**：

| 等待点 | 值 | tick 数 | 量化损失 |
|---|---|---|---|
| 主循环节拍 | 50 ms | 5 | **0**（整除） |
| WiFi 引导期轮询 | 100 ms | 10 | 0 |
| WiFi 稳态分片 | 500 ms | 50 | 0 |
| USB 读超时 | 200 ms | 20 | 0 |
| 1 s 分片（NTP/心跳） | 1000 ms | 100 | 0 |
| I2C 轮询 | `vTaskDelay(1)` | 1 | 10 ms（精度是粒度上限，符合预期） |

⇒ **全部周期都是 10 ms 的整数倍，把 HZ 提到 1000 不会改善任何一个等待窗口的精度**。

**额外事实**：LVGL 的 tick 由 `esp_lvgl_port` **自己的定时器**驱动，不依赖 FreeRTOS tick ⇒
`LV_DEF_REFR_PERIOD=33 ms` 的 33 不是 10 的整数倍**也不受影响**。

**判决**：
| 动作 | 收益 | 代价 / 风险 | 判决 |
|---|---|---|---|
| 100 → 1000 Hz | 无（上表证明） | tick ISR 开销 ×10；**`CONFIG_FREERTOS_HZ` 不在 `sdkconfig.defaults` 里 ⇒ 改动须重建 sdkconfig**；且**现有 8 h soak 验证全部作废**（时序基线变了） | ❌ **不做** |
| 100 → 更低 | 省一点 tick 开销 | 50 ms 节拍只剩 ≤2 tick，量化误差立刻可见 | ❌ 不做 |

⇒ 与 §五·3 的既有结论一致，本次补充了**逐等待点的量化依据**（原结论只有"收益/风险比不成立"这句定性判断）。

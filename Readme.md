# ESP32-S3 嵌入式环境监测与显示系统（主版本）

## 📖 项目概述

本项目是 ESP32-S3（ESP-IDF v6.1，TFT 2.8" 240×320）上的实时环境/姿态监测与多屏显示系统，
采用工业级绿光 CRT/LED 单色终端风 UI，支持板载 WS2812 状态指示。

**正式功能（默认编译）**
- 温湿度（AHT20）/ 气压（BMP280）采集、LSM6DS3 六轴姿态与 FIFO 100 Hz 采集（无锁单核环 + 序号快照）；
- Wi-Fi STA + NTP 授时 + 退避重连，三级看门狗 + 应用心跳假活检测，ringlog/errlog/diag/心跳/黑匣子；
- LoRa / TP1110-MK20（UART1，帧协议 v1 + 停止-等待 ARQ，与 RA6E2 对端定向通信）；
- EC11 旋钮常驻输入服务（PCNT 四倍频 + 静态 core1/prio2 任务、LVGL encoder indev、③ 测试屏）；
- Blood 影子旁路（`APP_LORA_SHADOW=1`）：C 主线保持权威解析，Blood 0.0.28 在独立 Executor 中旁路差分并异常熔断，
  `-DAPP_LORA_SHADOW=0` 可完全关闭（OFF 回归验证无 Blood 符号）。

**可选/诊断功能与证据体系**
- HTTP 只读环境遥测（`APP_HTTP_TELEMETRY`，**默认开启：仅限局域网使用**）：手机同 Wi-Fi 访问
  `http://esp32s3-env-<MAC末4位>.local/`（mDNS，`espressif/mdns` 1.14.0 精确锁定）或
  `http://<设备IP>/`，也可 `GET /api/sensor` 读取温湿度/气压 JSON；由 `sensor_app` 独立快照
  供数、httpd 固定 core0/prio2、`Cache-Control: no-store`。🔴 明文 HTTP 无认证，仅限可信
  局域网；不可信网络请显式 `-DAPP_HTTP_TELEMETRY=0` 关闭（OFF 构建零 HTTP 遥测符号）。
- ③ EC11 测试屏（`APP_EC11_TEST=1`）、④ LoRa 信息屏（`APP_LORA_TEST=1`）、SELFTEST 分歧桶注入；
- 自动化：CI 发布开关单一来源、5 项离线 `--selftest` 提交钩子、配置门禁、Release 正文模板与
  `EVIDENCE_IDENTITY.json` 证据身份固化；整机长稳验收边界见 `docs/stability-acceptance.md`。

**✨ 关键特性：**

- 🌡️ 实时采集温湿度与气压数据（AHT20 + BMP280）
- 🖥️ 2.8寸彩屏高清晰度数据展示（ILI9341）
- 💡 板载RGB灯状态指示
- ⚡ SPI高速数据传输，响应迅速
- 🎯 六轴姿态解算与实时显示（LSM6DS3，20 Hz）
- 🌐 WiFi + NTP 授时（掉电后自动恢复时间）
- 🛡️ **三级看门狗 + 应用级心跳**（见下）

## 🛡️ 稳定性设计（机制长期有效；8 h 长跑成绩属 2026-09-20 历史固件）

系统具备三级故障防护；下列 **8 小时过夜长跑**成绩对应 **2026-09-20 时点固件**，不可直接算到当前固件：

> **当前固件基线与证据范围**：以 **`docs/stability-acceptance.md` 顶部状态矩阵**为唯一事实源
> （旧 `d3d6644` / ELF `b1d8bcfd…` 及 16.33 h 挂接采集属历史基线，不继承到当前固件）。
> Wi-Fi 核心架构已冻结（见 `docs/firmware-architecture.md` v1.25）；旧版鲁棒性评估已标为历史基线
> （`docs/robustness-assessment.md`）。

### 🪝 提交前自检钩子（每次 commit 自动跑 `--selftest`）

新 clone 或新开发环境需执行一次启用（本机仓库配置 `core.hooksPath` 不随 commit 传播）：

```bash
python tools/install_hooks.py          # 设置 core.hooksPath=tools/git-hooks
python tools/install_hooks.py --check  # 应输出 GIT_HOOKS: OK
git config --get core.hooksPath        # 应输出：tools/git-hooks
```

启用后每次 `git commit` 自动运行与 CI `tool-selftest` 同套的 6 项离线自检
（`soak_check.py` / `soak_24h.py` / `check_build_config.py` / `render_release_body.py` /
`evidence_identity.py` / `test_imu_seq_wrap.py` 的 `--selftest`，约 4 s），
任一失败即阻止提交；不碰串口/硬件/网络。
构建配置期若检测到未启用，CMake 也会打印提醒。

### 📦 固件自动构建与发布（GitHub Actions / Releases）

- `.github/workflows/firmware.yml`：push `master` / PR 时在 `espressif/idf:v6.1` 容器自动编译
  （`APP_EC11_TEST=1`、`APP_LORA_TEST=1`、`APP_EC11_AUTOSHOW=0`、`APP_MQTT_REPORT=0`，凭据用
  `*.example` 占位），产物（`*-merged.bin` 整包、app bin、bootloader、分区表、ELF.gz、
  `identity.txt`、`EVIDENCE_IDENTITY.json` / `.md`、`SHA256SUMS.txt`）作为 Actions Artifact 上传。
- 推送 `v*` / `fw-*` 标签（或在 Actions 页面 `workflow_dispatch` 填写 `release_tag`）会创建
  GitHub Release，可直接下载固件整包（烧录 `write_flash 0x0 <merged.bin>`）与源码包；
  同一工作流还会跑 6 项离线自检（`soak_check.py` / `soak_24h.py` /
  `check_build_config.py` / `render_release_body.py` / `evidence_identity.py` /
  `test_imu_seq_wrap.py --selftest`）。
- CI 产物使用占位凭据（不含真实 WiFi/MQTT 凭据），仅用于公开可复现构建；CI 绿灯不代表整机稳定性验收通过。

| 层级         | 机制                                          | 作用                      |
| ---------- | ------------------------------------------- | ----------------------- |
| L1 任务级     | 三个业务任务订阅任务看门狗（TWDT，5 s 超时）                  | 任务级"还在转吗"               |
| L1 全局      | `CONFIG_ESP_TASK_WDT_PANIC=y`，超时即 panic 重启  | 卡死自动恢复                  |
| L2 中断级     | `CONFIG_ESP_INT_WDT`（800 ms）                | 中断长时间关中断                |
| **L3 应用级** | **自研心跳闸门**（姿态 2 s / 环境 30 s / WiFi 60 s 预算） | 业务级"产出还新鲜吗"——**捕捉"假活"** |

> **L3 为何必须自研**：TWDT 只有**一个全局超时**，无法为不同数据源设不同预算
>
> （源码级证明：`task_wdt_impl_timergroup.c` 用全局 `config->timeout_ms` 配置硬件；
>
> `esp_task_wdt_reset_user()` 要求所有条目本轮都喂过才喂硬件）。
>
> 因此在 1 Hz 诊断节拍上自研软件闸门，每源独立预算、独立停滞告警。

**8 小时长跑实测（2026-09-20 历史固件）**：TWDT 误报 **0**、意外重启 **0**、`E` 级日志 **0**、假活告警 **0**、

IMU 在 **28,796/28,796** 个 1 秒窗口内增量恒为 20（**零缺拍**）、

堆与 PSRAM **零漂移**。

## 📝 现场留存（日志环形缓冲，2026-09-20 落地）

所有诊断结论都依赖串口日志，但串口有三个硬约束：**USB 不插就没有日志**、

**重启即丢失上下文**（RTC 黑匣子只有计数）、**复位后 ~300 ms 采集侧必然错过**。

为此新增 **32 KB PSRAM 日志环形区**（`main/ringlog.c`）：

- 日志在**产生时**另存一份到 PSRAM（约 92 秒滚动窗口），USB 接入后批量回吐
- **串口输出逐字节不变** —— 未用 `esp_log_set_vprintf()` 钩子

  （官方要求回调可重入且多任务并发，接环形缓冲会引入死锁/无限递归），

  改走显式第二通道，回归证据链不受影响
- **写入路径零阻塞**（拿不到锁即丢弃），不新增任务，回吐挂在既有 USB 任务上
- **存活证明**：折返检查 2 s + TWDT 订阅 + L3 心跳三重互为见证；异常时主动停机而非静默

**板测（15 分钟，环形区实跑满 2 圈）**：零 TWDT / 零重启 / 零 E 级 / 零停机、

丢帧 **0**、回吐 **910 条全部唯一**（无重复无丢失）、`lag=0` 占 855/856 样本、

PSRAM 零漂移、IMU 897/897 窗口增量恒 20。

📄 详细文档：

- [`docs/firmware-architecture.md`](docs/firmware-architecture.md) — 架构与风险清单（含各阶段闭环结果）
- [`docs/jtag-debugging.md`](docs/jtag-debugging.md) — 内置 USB-JTAG 在线调试指南
- [`.workbuddy/soak_report.md`](.workbuddy/soak_report.md) — 8 h 长跑完整报告

---

# ESP32-S3 开发板引脚映射 (Pinout)

## 物理排针映射表 (从上到下)

> 🔴 **本表只说明「物理上引出了哪根脚」，不等于「该脚可用」。**
> 本板是 ESP32-S3R16N8（16MB Flash + **8MB Octal PSRAM**，`CONFIG_SPIRAM_MODE_OCT=y`），
> **GPIO26 ~ 37 全部被 Flash / PSRAM 总线占用**；其中 35 / 36 / 37 虽引出到右侧排针，
> 也**不能接外设**。接任何新模块前，先看下文「GPIO 可用性判定」小节。

| 左侧引脚 (Left) | 右侧引脚 (Right) | 功能 / 备注 (Notes)             |
| :---------- | :----------- | :-------------------------- |
| 3V3         | GND          | 电源输出 / 地                    |
| 3V3         | TX (GPIO 43) | 3.3V 输出 / UART0 TX          |
| RST         | RX (GPIO 44) | 复位 / UART0 RX               |
| GPIO 4      | GPIO 1       | 左：外接按键（用户接线，高有效）/ 右：空闲 |
| GPIO 5      | GPIO 2       | 左：🔴 EC11 A(S1) 占用 / 右：空闲 |
| GPIO 6      | GPIO 42      | 左：🔴 EC11 SW(KEY) 占用 / 右：空闲（JTAG 复用） |
| GPIO 7      | GPIO 41      | 左：LSM6DS3 CS / 右：空闲（JTAG 复用） |
| GPIO 15     | GPIO 40      | 左：🔴 EC11 B(S2) 占用 / 右：空闲（JTAG 复用） |
| GPIO 16     | GPIO 39      | 左：LoRa RST（**高阻不驱动**）/ 右：空闲（JTAG 复用） |
| GPIO 17     | GPIO 38      | 左：LoRa UART1 TX 原生脚 / 右：空闲 |
| GPIO 18     | GPIO 37      | 左：LoRa UART1 RX 原生脚 / 右：🔴 PSRAM 占用 |
| GPIO 8      | GPIO 36      | 左：SPI MISO（LSM6DS3 SDO）/ 右：🔴 PSRAM 占用 |
| GPIO 3      | GPIO 35      | 左：I2C SCL + Strapping / 右：🔴 PSRAM 占用 |
| GPIO 46     | GPIO 0       | 左：LSM6DS3 INT1 + Strapping / 右：Strapping (Boot) |
| GPIO 9      | GPIO 45      | 左：I2C SDA / 右：Strapping (VDD_SPI) |
| GPIO 10     | GPIO 48      | 左：LCD CS / 右：🔴 板载 WS2812 |
| GPIO 11     | GPIO 47      | 左：LCD MOSI / 右：空闲 |
| GPIO 12     | GPIO 21      | 左：LCD SCLK / 右：空闲 |
| GPIO 13     | GPIO 20      | 左：LCD RST / 右：🔴 USB D+（用板载 USB 时勿作 GPIO） |
| GPIO 14     | GPIO 19      | 左：LCD DC / 右：🔴 USB D−（用板载 USB 时勿作 GPIO） |
| 5V          | GND          | 5V 电源输入 / 地                 |
| GND         | GND          | 地                           |

## 关键功能分类 (AI 快速参考)

- **电源引脚 (Power)**:
  - 3V3 (左侧第1、2脚): 3.3V 输出
  - 5V (左侧第21脚): 5V 输入/输出
  - GND (左侧第22脚，右侧第1、21、22脚): 地
- **通信接口 (UART)**:
  - UART0 TX: 右侧第2脚 (GPIO 43)
  - UART0 RX: 右侧第3脚 (GPIO 44)，console 占用（`CONFIG_ESP_CONSOLE_UART_NUM=0`）
  - UART1 TX/RX **IOMUX 原生脚**: GPIO 17 / GPIO 18（`soc/uart_pins.h` 的
    `U1TXD_GPIO_NUM` / `U1RXD_GPIO_NUM`）；UART2 无原生脚，可经 GPIO Matrix 映射到任意空闲 IO
- **外接输入模块 (用户自行接线)**:
  - GPIO 4: 外接按键模块（高电平有效，`button_ctl` 驱动）
  - GPIO 5 / 15 / 6: EC11 编码器 A(S1) / B(S2) / SW(KEY)（SW 低有效 + 内部上拉）；
    2026-11-13 起采集层**无条件常驻**，两种构建都占用
- **Strapping / 启动引脚 (Boot Strapping)**:
  - GPIO 0 (右侧第14脚): 低电平进入下载模式，高电平正常运行
  - GPIO 3 (左侧第13脚):  JTAG 信号源选择
  - GPIO 45 (右侧第15脚): 电压选择 (VDD_SPI)
  - GPIO 46 (左侧第14脚): 启动模式/ROM 打印控制
- **板载外设 (On-board)**:
  - GPIO 48 (右侧第16脚): 板载 RGB LED (通常为 WS2812)
  - USB Type-C 接口 (板载): 可直接用于 USB Serial/JTAG 调试或供电
- **🔴 存储总线保留 (Flash / Octal PSRAM，不可接外设)**:
  - GPIO 26 ~ 32: SPI Flash / PSRAM 总线，未引出排针
  - GPIO 33 ~ 37: Octal PSRAM 的 SPIIO4 ~ IO7 + SPIDQS；本板 `CONFIG_SPIRAM_MODE_OCT=y`
    ⇒ **35 / 36 / 37 虽引出到右侧排针，仍不可用**
- **USB 数据脚 (内置 USB-Serial-JTAG)**:
  - GPIO 19 (D−) / GPIO 20 (D+): 使用板载 USB 口时不可另作 GPIO

## 🔴 GPIO 可用性判定（接外设前必读）

> 上面的排针表只说明「物理上引出了哪根脚」。本板芯片是 **ESP32-S3R16N8**
> （16MB Flash + **8MB Octal PSRAM**），有相当一部分脚**引出来了但不能用**。
> 接任何新模块之前，先对一遍下面的表。

### 官方依据

ESP-IDF《GPIO API Reference》(esp32s3) 原文：

> "GPIO26 ~ GPIO32 are usually used for SPI flash and PSRAM and not recommended
> for other uses. When using Octal flash or Octal PSRAM or both, GPIO33 ~ GPIO37
> are connected to SPIIO4 ~ SPIIO7 and SPIDQS. Therefore, on boards embedded with
> ESP32-S3R8 / ESP32-S3R8V chip, GPIO33 ~ GPIO37 are also not recommended for
> other uses."

该页 IO dump 里这些脚标为 `RESERVED`，官方释义："the IO is occupied by either
SPI flash or PSRAM. It is strongly not recommended to reconfigure them for other
application purposes."

> 引文后半句点名 R8 / R8V，是因为那两款芯片内置 Octal PSRAM；
> **判据是「是否启用 Octal PSRAM」，不是具体型号**。本板虽是 ESP32-S3R16N8，
> 但 `CONFIG_SPIRAM_MODE_OCT=y`，同样落入这条限制。

本项目 `sdkconfig` 佐证：`CONFIG_SPIRAM_MODE_OCT=y`、`CONFIG_SPIRAM_CS_IO=26`、
`CONFIG_SPIRAM_CLK_IO=30`、`CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y`。

⇒ **GPIO26 ~ 37 一律不接外设。** 26 ~ 32 没引出排针，看不出来；
**35 / 36 / 37 引出来了，是排针表最容易踩的坑** —— 接上外设会干扰 PSRAM 总线，
轻则外设读不到，重则系统起不来。

### 已被占用

| 类别 | GPIO | 说明 |
| :-- | :-- | :-- |
| 🔴 Flash / Octal PSRAM | 26 – 37 | 存储总线 `RESERVED`，不可另作他用 |
| 🔴 板载外设 | 48 | GPIO48 = 板载 WS2812（`WS2812_led.c:15`） |
| 🔴 外接模块 | 4 | GPIO4 = **用户自行接线的外接按键模块**（高有效，`main.c:103` 定义 / `main.c:1005-1009` 初始化）；源码注释与旧文档里的「板载按键」误称已于 2026-11-10 修正 |
| 🔴 项目外设（显示 / IMU / I2C） | 3, 7, 8, 9, 10, 11, 12, 13, 14, 46 | I2C SCL/SDA (3/9，`sensor_drivers.c:18-19`)、LCD/SPI2 (8=MISO/LSM6DS3 SDO、10=CS、11=MOSI、12=SCLK、13=RST、14=DC，`lcd.h:33-39`)、LSM6DS3 CS (7) / INT1 (46，`sensor_app.c:74-78`) |
| 🔴 项目外设（EC11 输入） | 5, 6, 15 | EC11 编码器（`main/ec11_probe.c:65-67`）：A=5(S1) / B=15(S2) / SW=6(KEY)，SW **低有效** + 内部上拉。2026-11-13 起采集层**无条件常驻**，两种构建都占用，不是「测试屏专属」脚 |
| ⚠️ Strapping | 0, 3, 45, 46 | 启动配置脚，上电电平有约束；本项目已稳定占用 3 / 46，勿改动其外围电路 |
| ⚠️ USB / UART0 | 19, 20 / 43, 44 | 19/20 = 内置 USB-Serial-JTAG 的 D−/D+；43/44 = UART0 TX/RX |

### 空闲可用（可接新外设）

| 位置 | GPIO |
| :-- | :-- |
| 左侧排针 | 无（16 / 17 / 18 已于 2026-11-14 接 LoRa，见下文） |
| 右侧排针 | **1, 2, 21, 38, 39, 40, 41, 42, 47** |

补充说明：

- 🔴 **本表 2026-11-14 按源码实扫复核**：5 / 6 / 15 原列为空闲，现已被 EC11 常驻输入服务占用
  （`main/ec11_probe.c:65-67`），勿再用于新外设；1 / 2 按排针表归到**右侧**（旧表误写左侧）。
  复核范围：`main/`、`components/`、`sdkconfig`、本文件排针表。
- 🔴 **16 / 17 / 18 已于 2026-11-14 18:23 接线占用**（用户确认），已从空闲清单移除 ⇒
  现剩 **9 个空闲脚**（全部在右侧排针）。`APP_LORA_TEST=1` 构建由 `main/lora_probe.c`
  占用 UART1；默认构建不占 UART1，但**物理接线仍在**，勿把这三脚另派他用。
- 🟢 **UART1 已被 LoRa 占用**：17(TX) / 18(RX) 是官方 IOMUX 原生脚
  （`soc/uart_pins.h` 的 `U1TXD_GPIO_NUM 17` / `U1RXD_GPIO_NUM 18`），
  `uart_set_pin(UART_NUM_1, 17, 18, ...)` 可绕过 GPIO Matrix。
  UART0（43/44）已被 console 占用；后续新增串口设备只剩 **UART2**（无 IOMUX 默认脚，
  可经 Matrix 映射到剩余空闲脚）。
- ⚠️ **GPIO39 ~ 42 是外部 JTAG 默认复用脚**（MTCK / MTDO / MTDI / MTMS）。本项目用内置
  USB-Serial-JTAG（`board/esp32s3-builtin.cfg`），故这四脚空闲；若将来改接外部 JTAG
  调试器，它们会被占用，需另选引脚。
- ⚠️ GPIO16 是 UART0 的 CTS IOMUX 保留位；本项目 UART0 只作 console、未启用硬件流控，
  故可安全作普通 IO。若将来开启 UART0 流控需挪走。
- **GPIO21 确实空闲**：`CONFIG_I2CDEV_DEFAULT_SDA_PIN=21` / `SCL_PIN=22` 只是
  `esp-idf-lib/i2cdev` 组件的**默认值**，本项目在 `sensor_drivers.c:18-19` 定义、
  `:345` 与 `:380-381` 显式传入 SDA=9 / SCL=3，默认值不生效（且 ESP32-S3 没有 GPIO22）。
- 🔴 **GPIO4 归属已澄清（用户 2026-11-10 确认）**：该按键是**用户自行接线的
  外接模块**，不是板上焊死的器件；源码注释与旧版文档里的「板载按键」均为误称，
  已于 2026-11-10 全部修正。
  主版本固件通过 `button_ctl` 占用此脚 ⇒ **本线上 GPIO4 仍不可作空闲脚**，
  除非先拔掉按键并改固件禁用 `button_ctl`（改固件须重编 + 烧录回归）。
  2.0 线固件已删 `button_ctl`、不读此脚 ⇒ **拔掉外接按键后，GPIO4 在 2.0 线可用**。
- 🔴 **电位红线**：ESP32-S3 的 GPIO **不是 5V 容忍**（绝对最大 3.6V）。外接模块一律
  接 **3.3V**；模块若自带上拉到 VCC，接 3.3V 后输出高电平才是 3.3V。接 5V 会把
  高压灌进 GPIO。
- 🔴 **中断红线**：全局 GPIO ISR 服务已由 `sensor_app.c:565` 用
  `gpio_install_isr_service(ESP_INTR_FLAG_IRAM)` 安装（供 GPIO46 的 LSM6DS3 INT1），
  `iot_button` 也在 GPIO4 挂了 handler。新增中断时**不要重复 install**
  （返回 `ESP_ERR_INVALID_STATE` 要容忍，照抄 `sensor_app.c:566-567` 写法），
  且 handler 必须 `IRAM_ATTR`、ISR 内禁止 `ESP_LOGx` / 访问 flash。

## 🔌 硬件接线指南

### 2.8寸 ILI9341 TFT屏幕

| 屏幕针脚 | esp32S3针脚 |
| :--- | :-------- |
| CS   | 10        |
| DC   | 14        |
| RST  | 13        |
| SDA  | 11        |
| SCK  | 12        |
| VCC  | 3.3V      |
| GND  | GND       |

### AHT20 + BMP280 模块传感器

| 模块针脚 | esp32S3针脚 |
| :--- | :-------- |
| SDA  | 9         |
| SCL  | 3         |

### 板载 RGB 💡

| 接口       | esp32S3针脚 |
| :------- | :-------- |
| RGB_GPIO | 48        |

### GY-LSM6DS3 陀螺仪模块

> 旧表把「模组左右两侧丝印 + ESP32 引脚 + GND」挤成四列，`GND` 行与 `INT1` 的
> `GPIO46` 发生错位，容易读成「GND 接 GPIO46」。2026-11-14 按 `sensor_app.c:74-78`
> 与 `lcd.h:33-39` 核对后重排如下。

| 模组丝印 | ESP32-S3 | 说明 |
| :-- | :-- | :-- |
| VIN | 5V0 | 模组电源 |
| 3V3 | 3V3 | 模组 3.3V |
| GND | GND | 共地 |
| SCL | GPIO 12 | SPI SCLK（与 LCD 共用 SPI2） |
| SDA | GPIO 11 | SPI MOSI |
| SAO | GPIO 8 | SPI MISO / LSM6DS3 SDO |
| CS | GPIO 7 | LSM6DS3 片选 |
| INT1 | GPIO 46 | FIFO 水印中断（`sensor_app.c:78`） |

模组另一面丝印 `DCS` / `INT2` / `SCX` / `SDX` 在旧表左列**没有给出 ESP32 引脚**，
按未接线处理（`INT2` 悬空不影响 FIFO 水印路径）；若实物另有接线，须现场复核后再改本表。

### W25Q128 模块 （待连接）

| 接口  | 针脚 |
| :-- | :- |
| VCC |    |
| CS  |    |
| DO  |    |
| GND |    |
| CLK |    |
| DI  |    |

### TP1110-MK20 LoRa 模块（AT 串口型，**已接线 / UART1 自检已上板 / 空口未通**）

> 🔴 **状态（2026-11-14 18:23 起）**：用户已完成 ESP32-S3 侧接线（17/18/16），
> 主节点 UART1 自检 + ④ 信息屏已实现、重编、烧录、冷启动验证；**模块尚无任何回显**，
> 因此还没有做空口收发。结论与排查方向见本节末尾「实测结论」。
> 凡改固件必须重编 + 烧录 + 冷启动核对 `app_init` 的 ELF SHA256（本项目红线）。

**模块引脚表**（依据用户提供的 TP1110-MK20 模组图，21 mm × 48.5 mm）：

| 管脚 | 名称 | 类型 | 功能说明（原表） |
| :-- | :-- | :-- | :-- |
| 1 | WAKE | I/O | GPIO 可定义 |
| 2 | RST | I | 模块复位，**低电平有效**，拉低至少 **5 ms**（模块内部有上拉及滤波电容） |
| 3 | AT_RXD | I | AT 串口接收，从 DTE 的 TXD 端收数据，**3.3V TTL**，默认 **115200 bps** |
| 4 | AT_TXD | O | AT 串口发送，发到 DTE 的 RXD 端，**3.3V TTL**，默认 **115200 bps** |
| 5 | RI | I/O | GPIO 可定义 |
| 6 | VCC | P | 电源输入 **2.6–5.5V，典型 5.0V** |
| 7 | GND | P | 地 |
| 8 / 9 / 10 | 固定孔 | / | 机械固定孔，可焊接孔固定或螺母垫圈固定，**不接电气** |

⚠️ 这是 **AT 指令串口模块**，不是 SPI 的 SX127x：不需要 MOSI / MISO / SCK / NSS / DIO
那一套，最少只需 **2 根 GPIO**（TXD/RXD），加上复位脚也才 3 根。

**推荐接线（UART1 + RST，三根都在左侧排针连续）**

| ESP32-S3 | 模块管脚 | 说明 |
| :-- | :-- | :-- |
| GPIO 17 | 3 `AT_RXD` | `UART1_TX`，官方 IOMUX 原生脚（`U1TXD_GPIO_NUM 17`） |
| GPIO 18 | 4 `AT_TXD` | `UART1_RX`，官方 IOMUX 原生脚（`U1RXD_GPIO_NUM 18`） |
| GPIO 16 | 2 `RST` | 🔴 **本轮保持上电默认高阻输入、固件完全不配置**；模块内部上拉自行拉高 |
| 独立 3.3V | 6 `VCC` | 见下方供电红线 |
| GND | 7 `GND` | **必须共地** |

固件侧：`uart_set_pin(UART_NUM_1, 17, 18, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE)`
可直连 IOMUX、绕过 GPIO Matrix；UART0(43/44) 已被 console 占用，UART1 归 LoRa、UART2 空闲。
`WAKE`(1) / `RI`(5) 悬空。

🔴 **为什么 RST 不驱动**：模块 RST 内部已有上拉到 VCC，空闲即高、模块能自行启动；
把 GPIO16 留成高阻输入就没有任何灌电流路径。若配置成推挽输出拉高/拉低，一旦 VCC
误接 5V，RST 上拉会把超过 3.6V 的电平经管脚灌进 ESP32-S3。等确认供电确为 3.3V
且拿到模块手册后，再按「开漏 + 拉低 ≥5 ms」补复位能力。

**🔴 硬件安全红线（按本项目禁令逐条核算）**

- **VCC 一律接 3.3V，不接「典型 5.0V」**：ESP32-S3 的 GPIO **不是 5V 容忍**
  （绝对最大 3.6V）。模块串口是 3.3V TTL，且 `RST` 由模块**内部上拉** —— 上拉电源是
  模块内部 3.3V 还是 VCC，图中未说明，按最坏情况处理 ⇒ 统一 3.3V 供电。
  3.3V 落在模块允许的 2.6–5.5V 范围内，可正常工作。
- **RST 用开漏（`GPIO_MODE_OUTPUT_OD`），禁止推挽强灌**：按内部上拉 10 kΩ 量级估算，
  拉低电流约 0.3 mA，远低于 500 mA 红线；不要为了「更可靠」改成推挽输出高电平。
- **供电单独走一路**：官方《TP1110-MK20 模组技术规格书 V1.1》§3.2 标注
  **峰值供电电流 120 mA**（推荐 5V；本项目用 3.3V）。板载 3.3V 已同时供 TFT 背光
  （硬件常亮，`lcd.h:40`）、WS2812、IMU 与 WiFi，叠加发射峰值会逼近 USB 500 mA 上限
  ⇒ 建议给 LoRa 单独一路 3.3V（**留 ≥200 mA 余量**）并共地；规格书建议模组电源输入端
  就近并联 **47 µF 陶瓷电容**，本项目另加 0.1 µF 退耦。总电流超过 500 mA 的方案不做。
- **先装天线再上电发射**：空载发射可能损伤模块射频功放。
- TX 线串小阻值电阻（如 100 Ω）抑制谐波兼限流；`WAKE` / `RI` 若要接 GPIO，
  须先确认同为 3.3V 电平。

**已实现（2026-11-14，主版本树，`-DAPP_LORA_TEST=1`）**

| 文件 / 位置 | 作用 |
| :-- | :-- |
| `main/CMakeLists.txt` | `APP_LORA_TEST` CACHE 开关（默认 0）；`lora_probe.c` / `gui_lora.c` **无条件**编入、内部 `#if` 门控；`esp_driver_uart` 无条件进依赖表 |
| `main/lora_probe.c/.h` | UART1 自检：8N1、通用 AT 握手、原始 HEX+ASCII 回显、临界区快照、芯片内部回环自检、GPIO18 空闲电平只读诊断、**固定 115200 + 3 种帧格式轮换**（用户 20:08 确认默认 115200，波特率维度已删）、收到回显即锁定、连续 6 次零回显自动解锁 |
| `main/gui_lora.c/.h` | ④ LoRa 信息屏，240×320 全 ASCII 绿光 CRT：链路状态 / `LB:PASS` / 探测计数 / 最近一帧 HEX+ASCII / 波特率 / 安全标注 |
| `main/gui.h` / `gui.c` | 新增 `GUI_PAGE_LORA`，统一走 `gui_page_show()`；屏不存在则拒绝切入 |
| `main/sensor_app.c` | **GPIO4 外接按键双击**进 / 出 ④ 屏（单击保持已验收的 ②↔③ 翻页）；④ 屏可见时 20 Hz 刷新 |
| `main/main.c` | `lora_probe_start()` 无条件调用（OFF 构建为空 stub） |

📄 **④ 屏 UI 中文译文参考图**（2026-11-14）：`docs/lora-第四屏UI中文参考.md`，
内含 `docs/images/gui_lora_zh.png`（中文译文版）与 `gui_lora_compare.png`（中英并排对照）。
🔴 该图是**文档排版示意，不是实物截图、不是固件改动**：板上固件用内置 Montserrat
字库只能显示 ASCII，中文图未改固件、未重编烧录。出图脚本 `tools/render_gui_lora_zh.py`
按 `gui_lora.c` 的坐标与 `gui_theme.h` 配色 1:1 还原，可重生成。

🟢 **AT 指令以官方手册为准**（2026-11-14 用户提供
`H:\IDM\13-TP1110-MK20\13-TP1110-MK20\01软件\TP1110-MK20-使用说明书-V1.1.pdf`）：
`at+<命令>` 执行 / `at+<命令>?` 查询 / `at+<命令>=<参数>` 配置，`\r\n` 结尾，大小写
不敏感。**手册里没有裸 `AT` 命令**，这正是一个多月零回显的根因：模块出厂默认在
**数据透传模式**（§4.4），只认 `+++` 切模式，而 `+++` 必须带 CRLF 才被识别。

> 📌 常用指令速查见 `docs/TP1110-MK20-AT指令.md`。

**实测结论（2026-11-14 21:00 —— 已打通，最新）**

板上固件 ELF `5970c5b353d119c9e1236fd3324d1919bab4cfc2a819ab8b96ebe36962974029` /
BIN `7524c044cad500a2a97222cefe0cde543c3415471a3d207947eb30037aa54136`，
`app_init` 打印 `5970c5b35…` 已交叉核对。

- ✅ **AT 链路已通**：`+++\r\n` 立即回 `OK\r\n`（`HEX 4F 4B 0D 0A`），随后 6 条查询
  全部有响应，连续两轮稳定重复；0 条 E 级、无崩溃、LVGL 锁超时=0。
- 📋 **模块自报的真实参数**（非推测）：

  | 查询 | 返回 | 含义 |
  | :-- | :-- | :-- |
  | `AT+VER?` | `V1.0.6_T250908_…` | 固件 V1.0.6，2025-09-08 构建 |
  | `AT+UART?` | `UART: banud:115200` | 串口 115200（模块把 `baud` 拼成了 `banud`） |
  | `AT+EUI?` | `FF0500004171` | 模块 ESN |
  | `AT+FREQ?` | `FREQ:470.110MHz` | 频点 470.110 MHz（手册默认） |
  | `AT+PWR?` | `20 dBm` | **发射功率 20 dBm（0–20 的上限）** |
  | `AT+SYMBOL?` | `19.2 kbps@9.6 khz` | 空口速率 19.2 kbps（手册默认） |

- 🔴 **根因是两个命令错误叠加，不是接线**：此前累计 55 次探测零回显是因为
  ① 发的是裸 `AT\r\n` / `AT\r` —— **这不是该模块的命令**（手册全是 `at+xxx`）；
  ② `+++` 发成 3 字节无 CRLF —— 必须 `+++\r\n` 才被识别。
  `GPIO18 空闲电平=1` 这条早期证据本来就已经指向「模块和 RX 线都没问题」。
- ⚠️ 历史那次 `[LOCKED] @38400` 定性为：某组合碰巧让模块回了一个字节。
  锁定 / 自动解锁机制已随本次改造**整段删除**，改为固定序列循环。
- 🔧 固件结构大幅简化：取消波特率×帧格式轮询与锁定解锁，固定 115200 循环
  `+++ → AT+VER? → AT+UART? → AT+EUI? → AT+FREQ? → AT+PWR? → AT+SYMBOL?`
  （7 条 × 3.2 s ≈ 22 s 一轮），每轮重发 `+++` 可自愈。
- ⚠️ **当前固件把模块留在 AT 模式**（每 22 s 重新进一次），适合读参数；
  下一步做空口收发需二选一：AT 模式用 `AT+SEND=<addr>,<len>,<hex>`，
  或发 `AT+EXIT=1` 回透传模式直接串口收发。

**后续工作（空口收发，尚未开始）**

1. 决定工作模式：AT 模式用 `AT+SEND=<addr>,<len>,<hex>`（接收方输出
   `+NNMI:<len>,<data>`），或发 `AT+EXIT=1` 回透传模式后直接串口收发。
2. 两端参数必须一致：频点 `470.110MHz`（`AT+FREQ?`）、空口速率 `19.2 kbps`
   （`AT+SYMBOL?`）；地址用 `AT+ADDR=<n>` 错开，发送用 `AT+SEND=0` 广播最省事。
3. 🔴 发射功率当前是 **20 dBm（上限）**，发射瞬间电流按 ≥200 mA 预留；
   VCC 固定 3.3V、天线先装再上电。
4. 改固件后照常：重编 → 烧录 → 冷启动核对 `app_init` ELF SHA256 →
   `tools/check_isolation.py --all`。

---

### 按键 模块（**外接**，用户自行接线）

> 🔴 **GPIO4 的按键不是板载器件**，是用户自己接的外接模块（2026-11-10 用户确认）。
> 源码注释与旧文档中的「板载 KEY / 板载按键」均为误称（2026-11-10 已全部修正）；
> 板载/外接归属一律以本文件的接线小节为准，勿据源码注释判断。
> 拔掉该模块后 GPIO4 在硬件层面即释放；但本线固件仍通过 `button_ctl` 驱动它，
> 要改接其它外设须先禁用该组件并**重编 + 烧录回归**。

| 接口  | esp32S3针脚 | 说明 |
| :-- | :-------- | :-- |
| OUT | GPIO4 | **外接按键模块**，**高电平有效**（按下 = 高电平） |

#### 一、复用入口

| 项 | 位置 |
| :-- | :-- |
| 本项目封装 | `components/button_ctl/`（`include/button_ctl.h` 是唯一对外头文件） |
| 底层驱动 | `managed_components/espressif__button`（`iot_button`）**v4.2.1** |
| 上层依赖 | 你的组件 CMake 里 **`PRIV_REQUIRES button_ctl`** 即可；源码只 `#include "button_ctl.h"`，**不需要** include `iot_button.h` |
| CMake 门道 | 底层驱动 `button` 由本模块用 **`REQUIRES`**（不是 `PRIV_REQUIRES`）传递下来 —— 因为公开头文件里用到了 `button_handle_t`（`button_ctl_get_handle()` 的返回类型），使用方必须能解析。与 `imu_source` 对 LSM6DS3 的处理同理 |

> 💡 本模块刻意把驱动的 `button_event_t` 换成了自己的 `button_ctl_event_t`
> —— 将来换按键驱动时只改一张映射表，上层代码不动。

#### 二、阈值参数（实物开发板实测调准，**不要随手改**）

| 参数 | 值 | 说明 |
| :-- | :-- | :-- |
| 长按判定 | **1000 ms** | 到点触发 `LONG_START`，**只在起始触发一次** |
| 短按判定 | **300 ms** | 一次完整按下抬起的上限 |
| 🔴 **双击判定窗口** | **300 ms** | **不是独立参数**，复用的就是短按阈值 |
| tick 间隔 | 5 ms | `CONFIG_BUTTON_PERIOD_TIME_MS=5` ⇒ 300 ms = 60 ticks |
| 长按保持刷新 | 20 ms（50 Hz） | 状态事件，不进队列，见第四节 |

> 🔴 **最容易踩的隐性耦合**：`iot_button` 里**没有**"双击时间"这个参数。
> 双击判定（`iot_button.c` 的 `PRESS_REPEAT_DOWN_CHECK` 分支）用的就是
> `short_press_ticks` —— 抬手后若在其计数耗尽前出现第二次按下，即判为双击。
> ⇒ **改短按阈值会连带改变双击窗口**（例如短按改成 200 ms，双击同步收紧到 200 ms）。
> 若只想单独调双击手感而保持单击判定，必须在应用层自行计时，不能只动这一个值。

#### 三、三步接入（可直接照抄）

**① 初始化**（`app_main` 里一次即可；**失败不杀任务**，按键只是可选功能）：

```c
#include "button_ctl.h"

const button_ctl_cfg_t cfg = {
    .gpio_num          = 4,     /* 0 = 用 BUTTON_CTL_DEFAULT_GPIO */
    .long_press_ms     = 0,     /* 0 = 用 BUTTON_CTL_LONG_PRESS_MS  (1000) */
    .short_press_ms    = 0,     /* 0 = 用 BUTTON_CTL_SHORT_PRESS_MS (300) */
    .active_level      = true,  /* 外接按键模块高有效，必须显式给 */
    .enable_power_save = false, /* 本项目不睡眠 */
};
esp_err_t ret = button_ctl_init(&cfg, NULL, NULL);
if (ret != ESP_OK) {
    ESP_LOGW(TAG, "按键初始化失败(%s)：降级跳过，不影响其它模块",
             esp_err_to_name(ret));
}
```

> ⚠️ 结构体里 `0` 是**有意义的值**：传给 iot_button 时 `long_press_time == 0`
> 表示"用驱动默认值"。本模块会在填 `button_config_t` 之前把 0 换成 1000/300，
> 所以上层填 0 = 用本项目实测值，语义直观。

**② 主循环取事件**（非阻塞，运行在你自己的任务上下文，安全）：

```c
button_ctl_event_t evt;
/* ⚠️ 必须是"有界"循环：长按期间 poll 会持续返回 LONG_HOLD，
   `while (button_ctl_poll_event(...))` 无界循环会被它牵着走。 */
for (int n = 0; n < 8 && button_ctl_poll_event(&evt); ++n) {
    switch (evt) {
    case BUTTON_CTL_EVT_CLICK:            /* 单击：本项目 = 翻页 */
        gui_page_toggle();
        break;
    case BUTTON_CTL_EVT_DOUBLE_CLICK:     /* 双击 */
    case BUTTON_CTL_EVT_LONG_START:       /* 长按开始 */
    case BUTTON_CTL_EVT_LONG_UP:          /* 长按抬起 */
        ESP_LOGI(TAG, "按键事件：%s", button_ctl_event_name(evt));
        break;
    default:
        break;
    }
}
```

**③** 事件文案统一用 `button_ctl_event_name(evt)`，**不要**自己再写一份中文字表（避免两处漂移）。

#### 四、两条契约（改代码前必读）

**1. 回调运行在 `iot_button` 的内部任务**，不是主循环、也不是 LVGL 任务。回调里**禁止**：

- 耗时 / 阻塞调用（`vTaskDelay`、等信号量、I2C 读传感器）；
- **直接调 LVGL API** —— 本项目走 `esp_lvgl_port`，必须持 LVGL 锁才能调，裸调会画面撕裂 / 断言 / 偶发死机且极难复现。

正确姿势：回调**只做转发**（投队列），真正的动作放主循环 —— 本模块的 `button_ctl_poll_event()` 就是为此存在的。本项目传 `cb = NULL`，只走 poll 路径。

**2. 边沿事件与状态事件的投递方式不同**（这是 API 契约，不是实现细节）：

| 类别 | 事件 | 投递方式 |
| :-- | :-- | :-- |
| 边沿 | 单击 / 双击 / 按下 / 抬起 / 按压结束 / 长按开始 / 长按抬起 | 每次一条，**保序、不合并、不丢**（队列深度 16） |
| 状态 | 长按保持 `LONG_HOLD` | 驱动侧 50 Hz 刷新；**不进队列**，只累加计数，poll 时**合并成一条**返回 |

⇒ **不能用 `LONG_HOLD` 的条数统计"长按了几下"或"保持了几个周期"**：条数取决于你 poll 多快，不是事实量。

> 📌 为什么这么设计（实测踩过的坑，别改回去）：把 50 Hz 的状态按"一条消息"塞进深度 16 的有界队列，
> 而消费方主循环 50 ms/拍 = 20 Hz 跟不上 ⇒ 净积压 30 条/s ⇒ **长按约 0.5 s 后队列必满**。
> 更坏的是：队列被过期的 HOLD 占满后，松手瞬间 `长按抬起 / 抬起 / 按压结束` 三条**边沿**事件会被
> `xQueueSend(..., 0)` **全部丢掉** —— 一个没人要的状态事件，把真正有信息量的收尾事件挤掉了。
> 修复后验收：`长按开始` / `长按抬起` **8/8 成对**，W 级告警从 1392 条降到 **0 条**。

#### 五、当前的功能绑定

| 事件 | 本项目动作 | 位置 |
| :-- | :-- | :-- |
| 单击 `EVT_CLICK` | **翻页**：主界面 ↔ 姿态仪全屏页 | `sensor_app.c` → `gui_page_toggle()` |
| 双击 `EVT_DOUBLE_CLICK` | **仅记日志，未绑定动作** | 同上 |
| 长按开始 / 长按抬起 | **仅记日志** | 同上 |
| 按下 / 抬起 / 按压结束 | 静默跳过（中间态，量大且无信息量） | 同上 |

⚠️ **电位与中断注意**：GPIO4 是普通 IO（无 strapping 限制），与另一路中断 GPIO46（LSM6DS3 INT1）不冲突；
但 **GPIO 中断服务是全局单例**，`iot_button` 启用中断时会注册自己的 handler —— `main.c` 的 FIFO 段已用
`ESP_ERR_INVALID_STATE` 容忍"已被安装"，两边顺序安全。

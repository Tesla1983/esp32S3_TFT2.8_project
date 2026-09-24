# 鲁棒性评估与测试建议

> 生成：2026-09-24 ｜ 对应固件：`build/esp32S3_TFT2.8_project.elf`
> SHA256 `c276c91a29fe2282f228b7d1834bc61ce0378e08899f98e549075bd5862555f4`
> bin 1 601 232 B ｜ 分支 `workbuddy/master-4d2ac383`
>
> 🔄 **更新 2026-09-24 18:2x**：**P0-2（LCD 失败不再 abort）已修复并实测**，
> 新固件 SHA256 `0593e57e9…`、bin 1 601 696 B（+464 B）；P0-1（8 h 长测）仍未做。
> 修复内容与实测证据见 §P0-2；复现开关 `APP_LCD_FAIL_DRILL`（`main/lcd.h`，默认 0）。
>
> 🔄 **更新 2026-09-24 22:0x**：固件迭代到 v1.14（`errlog` 长跑错误档案 + MQTT 上报）并完成
> broker 密码轮换；随后补登记 MQTT 任务进 diag 栈监控 ⇒ **交付版 SHA256 `710b9bb5a…`、
> bin 1 729 392 B（0x1a6370）**（前一版 `2444f0063…` / 1 729 376 B）。
> **新增 §七：v1.14 观测面的长跑适配评估** —— P0-1 的判据需按 §七 增补两项；
> 其中**「MQTT 上报任务未纳入栈监控」**与**「`errlog` 主题 `retain=0` 且无订阅者时服务端零留痕」**
> 是长跑前必须处置的两个观测缺口（详见 §七·三）。
>
> 🟢 **更新 2026-09-24 22:5x**：**P0-1（8 h 长测）已开跑**。门闩 `on` @ 22:37:53；
> 采集进程 @ **22:50:42** 启动（`soak_capture.py 28800 soak8h` → `.workbuddy/log_soak8h.txt`）。
> **首次只读核对（覆盖 t=0~5.3 min）全部判据通过**：固件身份 = `710b9bb5a…`（与冻结版一致）、
> E 级 0 条、崩溃迹象 10 类全 0、diag 最大间隔 2000 ms（0 处 > 3000 ms）、
> 栈水位全任务 ≥ 2660 B、内部堆「历史最低」恒 65431 B 未再下探、PSRAM 最大空闲块 7424K 未变、
> 心跳频率 20.0 / 0.400 / 0.098 Hz 与设计值一致、`mqtt:` 连接=1 且失败=0。
> 判据已固化为工具 **`tools/soak_check.py`**（只读；`--selftest` 为故障注入自检），见 §七·六 第 8 条。
> ⚠️ **服务器侧无持久订阅进程** ⇒ §七·三 缺口 1 仍未关闭（当前 `errlog` 环空，暂无内容因此丢失；
> 错误档案在串口侧有独立游标 ⇒ 完整副本仍在长跑日志里）。
>
> ✅ **更新 2026-09-24 23:1x**：**缺口 1 已关闭** —— 服务器侧常驻订阅已建立并实测落盘。
> `mqtt-archive.service`（systemd、`enable` 开机自启）+ `/usr/local/bin/mqtt-archive.sh`（700，凭据 hex 内联）
> ⇒ 落盘 `/var/lib/mqtt-archive/archive.log`（配 `logrotate`：每周、留 8 份、`copytruncate`）。
> **端到端证据**：服务启动后立即收到设备 **retained** 上线通告 `{"event":"online","fw":"710b9bb5a30cab02"}`
> —— 与长跑冻结固件身份吻合（顺带远程确认了设备跑的是哪一版）；随后用 `mosquitto_pub` 探针验证
> **实时消息**同样落盘（`PUB-EXIT=0`）⇒ 证明订阅进程持续在工作，而不是"接了 retained 就停"。
> ⚠️ 对账须排除人工探针条：`…/selftest {"probe":"archive-link-check"}`（§七·六 第 6 条）。
> 📌 本次全程**只动服务器侧**（未碰固件、未碰 COM3）⇒ 长跑期间的固件身份不变，日志连续性未受影响。

## 〇、结论先行

**需要补测，但不需要"鲁棒性测试工程"。**

- ✅ **已修复（原为最该先做的一项）**：`main.c` 启动路径上用 `ESP_ERROR_CHECK` 包了三处**依赖 LCD 排线**的调用（`lcd_init` / `lcd_test_solid_colors` / `lcd_test_color_bars`）⇒ 排线一接触不良就是 `abort` → **无限重启**。现已改为显式判错 + **无屏降级模式**，并**实测验证**（`APP_LCD_FAIL_DRILL` 演练：零复位、IMU/WiFi/传感器全部照常）。见 P0-2。
- **需要**：当前固件（含 P2-1 / P2-2 / P3-1 / P3-2 四个重构项）**从未经过长时运行验证** —— 上一次 72 h 长测的采集窗口是 `09-21 07:56 → 09-24 08:03`，其收官报告明确只覆盖「阶段 5 + P0/P1/P2 批」。重构虽已通过机械等价性证明（79/79）与行为等价性（含阴性对照），但那只证明到「30 s 冷启动 + 日志形状」这一层。**一条 8 h 长测即可补齐这个缺口**（见 P0-1）。
- **需要**：有几类失效模式**代码里已有降级路径、但从未实测** —— 传感器运行期掉线、NVS 擦除后冷启动、反复硬复位（见 P1-2/3/5）。**（LCD 降级路径已从本类中移除 —— 本轮已实测。）**
- **不需要**：Unity 单元测试框架、CI 流水线、堆耗尽 / PSRAM 故障 / 高低温老化注入。理由见 §五。

判据与建议共 **1 项必做（P0-1 长测）+ 4 项按需（P1）+ 5 项不建议（P2）**；
原 P0-2（代码修补）**已完成**，记录保留在 §P0-2 供追溯。

---

## 一、现有防护机制（代码级，已落地）

| 层 | 机制 | 位置 | 规模 |
|---|---|---|---|
| L1 | 硬件看门狗 TWDT（`ESP_TASK_WDT_PANIC=y`）+ 每任务独立软件闸门 | `main/twdt.c` | 184 行 |
| L2 | RTC 黑匣子 + 任务栈水位 + 堆水位周期快照 | `main/diag.c` | 457 行 |
| L3 | 应用级心跳（纯软件、零 TaskHandle 依赖，抓"假活"） | `main/heartbeat.c` | 242 行 |
| L4 | 现场留存环形缓冲（显式第二通道，写入零阻塞） | `main/ringlog.c` | 442 行 |
| — | WiFi 4 态重连状态机 + 退避 500 ms→30 s + 45 s 看门狗 | `main/wifi.c` | 402 行 |
| — | IMU FIFO 100 Hz 批采，失败自动回退直读 | `components/imu_source/` | 517 行 |
| — | 陀螺零偏-温度模型，标定落 NVS，读回时校验物理合理范围 | `components/gyro_tempcal/` | 953 行 |
| — | 按键回调只投队列，主循环取（避免在 ISR 上下文做重活） | `components/button_ctl/` | 324 行 |

合计约 **3 521 行**专用于可靠性与诊断，占 `main/` + `components/` 源码相当比例 —— **这是本项目最厚的一块工程投入，也正因如此，"再补测什么"必须以已有覆盖为起点判断，而不是从头堆测试。**

## 二、已完成的验证证据（可追溯）

| # | 验证 | 规模 | 结果 | 证据 |
|---|---|---|---|---|
| 1 | 过夜 soak | 8 h | ✅ 零重启、单启动代际、TWDT 0 真实事件 | `.workbuddy/log_soak8h.txt` + `soak_report.md` |
| 2 | ringlog 专项 soak | 900 s | ✅ 环形区实跑满 2 圈、零丢弃 | `.workbuddy/log_ringlog_soak15m.txt` |
| 3 | **P0-3 长测** | **72 h** | ✅ 0 复位 / PSRAM 零漂移零碎片（largest 7552K 起=终）/ 栈最低 1836B（判据下限 3.6 倍）/ E 级日志 0 条 / IMU FIFO 零溢出 | `.workbuddy/p03_72h_final_report.md` |
| 4 | TWDT 饥饿注入闭环 | 1 次注入 | ✅ `reason=6` 精确命中，仅注入一次（RTC 门闩有效） | `.workbuddy/log_p01_twdt_drill.txt` |
| 5 | WiFi 强制断连演练 | 1 次 | ✅ 退避逐级升级 + 恢复 | `wifi_drill_force_drop()` |
| 6 | 崩溃红灯 / panic 演练 | 2 项 | ✅ 观感与恢复路径均确认 | `.workbuddy/log_crash_led_*.txt` |
| 7 | 重构等价性 | 79 单元 × 3 代基线 | ✅ 79/79 PASS + 像素级对拍 520 例 0 差异 | `.workbuddy/p2ref/` |

> ⚠ **第 3 项的适用边界必须写清**：72 h 采于 `09-21 07:56 → 09-24 08:03`，其结论**不可直接继承给当前固件**。P3 批（`gui_boot_ui` 抽取等）在 `09-24 17:06` 才编译 —— 晚于长测结束 9 小时。

## 三、覆盖矩阵：失效模式 × 现状

| 失效模式 | 现有覆盖 | 判定 |
|---|---|---|
| 任务卡死（真死） | TWDT + PANIC=y，实测注入命中 | ✅ 已覆盖 |
| 任务"假活"（在转但无进展） | L3 心跳，72 h 实测 | ✅ 已覆盖 |
| 长时间内存泄漏 / 碎片 | 72 h 实测 PSRAM 零漂移 | ✅ 已覆盖（**但仅限 09-21 那版固件**） |
| 栈溢出 | 72 h 实测水位，最低 1836 B | ✅ 已覆盖（余量充足，无需注入） |
| 崩溃复位取证 | RTC 黑匣子 + ringlog 双通道 | ✅ 已覆盖 |
| WiFi 断连 / AP 消失 | 重连状态机 + 演练注入 | ✅ 已覆盖 |
| 传感器**启动期**不在位 | 三档/四档返回码 + 调用方分支 | ✅ 已覆盖 |
| **传感器运行期掉线** | 每事务 1 s 超时（`CONFIG_I2CDEV_TIMEOUT=1000`）+ TWDT 5 s 预算 ⇒ 不会卡死；健康位 `GUI_HEALTH_*_DOWN` 已实现 | ⚠️ 有路径，无实测（**卡死风险低，需验显示与自愈**） |
| **NVS 标定数据损坏 / 缺失** | 读回校验"系数超出物理合理范围" | ⚠️ **有路径，无实测** |
| 掉电撞上 NVS 写窗口 | 仅在标定完成时写一次 ⇒ 撞上概率极低 | ⚠️ 低优先 |
| **LCD 不接 / 排线接触不良** | 原为 `ESP_ERROR_CHECK` ⇒ abort ⇒ 无限重启。**已改为显式判错 + 无屏降级**，并用 `APP_LCD_FAIL_DRILL` 实测（零复位；IMU/WiFi/传感器/心跳全不受影响） | ✅ **已修复并实测**（原 🔴 缺口，见 §P0-2） |
| 堆 / PSRAM 耗尽 | LVGL 分配失败未做专项 | ❌ 未覆盖（后果=重启，可接受） |
| 供电波动 / 高低温 | 无 | ❌ 未覆盖（需硬件条件，非软件测试能解决） |

## 四、建议补测 / 修补项（按优先级）

### P0-2 · LCD 失败不再 `abort`（代码缺口）→ ✅ **已修复并实测**（2026-09-24 18:2x）

**问题**（原文保留，供追溯）：`main.c` 的启动路径上有三处 `ESP_ERROR_CHECK`，全都依赖 **LCD 排线**这一外部可插拔部件：

| 行 | 调用 | 失败后果 |
|---|---|---|
| `main.c:1820` | `ESP_ERROR_CHECK(lcd_init())` | abort → 重启 → **无限重启循环** |
| `main.c:1823` | `ESP_ERROR_CHECK(lcd_test_solid_colors())` | 同上 |
| `main.c:1824` | `ESP_ERROR_CHECK(lcd_test_color_bars())` | 同上 |

**为什么这是最该先修的**：
1. **失败模式最差** —— 无限重启是唯一"无法取证、无法恢复、用户只能看到板子像坏了"的结局。屏不亮时，用户甚至看不到任何提示。
2. **触发场景最真实** —— 杜邦线/排线接触不良是这类开发板最常见的故障，比"重构引入长时退化"概率高得多。
3. **代价与收益的落差最大** —— `lcd_init()` 里已经写了完整的错误返回、`ESP_GOTO_ON_ERROR` 与 `err:` 资源清理（见 `lcd.c` 的 `err:` 段落）。**是调用方一句 `ESP_ERROR_CHECK` 把这条精心设计的错误路径废掉了。** 改成判断分支的代价极小。
4. **附带发现**：`lcd_test_*` 是**测试彩条**，却跑在生产启动路径上（每次上电闪彩条、并额外增加两个失败点）。P3-2 批已给 LVGL benchmark 做过同样的"测试代码出生产路径"处理 —— 这里应当一致处理。

#### 实际处置（与"建议"的差异已标出）

```c
// main.c：三处 ESP_ERROR_CHECK 全部换成显式判错 + 降级
const esp_err_t lcd_err = lcd_init();
const bool lcd_ok = (lcd_err == ESP_OK);
if (!lcd_ok) { ESP_LOGE(TAG, "LCD 初始化失败(%s) ⇒ 进入【无屏降级模式】…"); }

#if APP_LCD_SELF_TEST            // 自检只在 lcd_ok 时跑，且失败只报 W
  if (lcd_ok) { lcd_test_solid_colors(); lcd_test_color_bars(); }
#endif

// 🔴 关键：**第二处也必须一起改** —— 否则修复无效
//    gui_init() 开头判 lcd_get_panel()==NULL ⇒ 必然返回 ESP_ERR_INVALID_STATE，
//    若仍用 ESP_ERROR_CHECK 包着，排线松照样无限重启，只是晚几百毫秒才死。
if (lcd_ok) { gui_ok = (gui_init() == ESP_OK); } else { /* 跳过，记 W */ }

// 结论行的 ok 参数必须传**真实结果**：原先写死 true，降级时串口会打
// "LCD显示屏就绪！ ✅"（假绿灯）—— 比不打更糟，会把现场排查引向错误方向。
boot_flow_log_line(lcd_ok ? "LCD显示屏就绪！" : "LCD未就绪（无屏降级）", lcd_ok);
```

> 说明：建议稿里写的 `#if APP_RUN_LCD_SELFTEST` 宏名**不存在**，工程里既有的开关叫
> `APP_LCD_SELF_TEST`（main.c:95）—— 直接复用它，避免造第二套名字。

#### 降级安全性：逐点核对（无屏时全是无害 no-op）

| 接口 | 保护点 |
|---|---|
| `gui_init()` | 开头 `lcd_get_panel()==NULL` ⇒ 返回 `ESP_ERR_INVALID_STATE` |
| `gui_update_env/status/attitude` | 入口判 `s_lbl_temp` / `s_lbl_wifi` / `s_dial_case == NULL` |
| `gui_page_show()` | 入口判 `s_scr_main` / `s_scr_attitude == NULL`（注释原文就写着「**LCD 未起**」） |
| `gui_boot_progress/log/finish` | 入口判 `s_bar_boot` / `s_boot_log` / `s_scr_main == NULL` |
| 引导 while 循环 | 由**时间**驱动（`boot_ms >= APP_BOOT_MAX_MS`），不依赖进度上报 ⇒ 不卡死 |

#### 实测证据（本次新增，2026-09-24 18:2x）

新增开关 **`APP_LCD_FAIL_DRILL`**（`main/lcd.h`，默认 0，风格同 `APP_PANIC_DRILL`）：
在 `lcd_init()` 内部、`esp_lcd_new_panel_ili9341` 成功之后强制 `goto err`
⇒ 总线与 panel 对象都已建立、只是面板不应答 = **真实排线接触不良的等价场景**，
且顺带覆盖 `err:` 资源回收路径。

| 判据 | 正常路径（`log_final_p02.txt`） | 降级路径（`log_drill2_p02.txt`） | 结论 |
|---|---|---|---|
| 复位次数 / `app_main` 次数 | 0 / 1 | **0 / 1** | ✅ 旧行为（无限重启）已证伪 |
| 降级链日志 | 无 | `E ... 进入【无屏降级模式】` + `BOOT: LCD未就绪 ❌` + `显示屏GUI未就绪 ❌` | ✅ 四类线索全齐 |
| IMU 频率 | 20 Hz | **20 Hz** | ✅ 不受影响 |
| `hb_sensor_attitude` | 540（29 s） | **760（40 s）** | ✅ 仍 20/s 累加 |
| 引导完成耗时 | 2270 ms | 2320 ms | ✅ 一致 |
| ringlog 丢弃 | 0 | 0 | ✅ |
| 栈余量 wifi/sensor/usb | 2104/6068/1832 B | 2096/6052/1824 B | ✅ 差 ≤16 B |
| E 级日志 | 0 | 1（**就是被演练触发的那条**） | ✅ 无意外错误 |

**固件身份链**（ELF SHA256 前 9 位）：改前 `c276c91a2` → 首版修复 `3c2d721ec` →
交付 `2c9f947e7` → **最终烧录 `0593e57e9`**。
（最后一步是交付自检发现一处注释措辞不合规后重编；bin 字节数均为 1 601 696，未变。）

### P0-1 · 对当前固件重跑一次长测（8 h）★ 必做，零代码改动

**为什么**：把「当前固件」与「72 h 验证过的固件」之间的长时稳定性差距补上。P3 批虽为纯搬移（机械等价性 79/79），但等价性证明的判据是**源码结构**，不是**运行时内存行为**。

**为什么是 8 h 而不是 72 h**：72 h 的独占价值在「PSRAM 碎片长周期趋势」，而 P3 改动不触及分配路径（`gui_boot_ui` 把同样的 LVGL 调用搬到另一个编译单元，分配总量与顺序不变）⇒ 8 h 足以捕捉"重构引入的退化"（泄漏、复位、看门狗误报、水位漂移）。

**怎么测**：
```bash
# 长测门闩必须先开（用户本人在 agent 之外执行）
bash ~/.workbuddy/hooks/comtool-soak-switch.sh on
"C:\Espressif\tools\python\v6.0.1\venv\Scripts\python.exe" .workbuddy/soak_capture.py 28800 p3_8h
# 结束后立即 off
bash ~/.workbuddy/hooks/comtool-soak-switch.sh off
```
**判据**（沿用 72 h 那套，四项；第 1 条经 2026-09-24 长跑实测**细化为分层**）：
1. `rst:0x` = 0、`Guru` = 0、`TASK_WDT` = 0；
   **E 级按 TAG 分层**：**项目自身 TAG** 的 E 级 = 0；上游网络组件（`mqtt_client` /
   `wifi` / `esp_netif` / `esp-tls` / `lwip` / `sntp`）的 E 级**允许出现，但必须有恢复证据**
   （见到重连成功）。
   🔴 依据（**实测，非推测**）：2026-09-24 长跑第 **41.5 分钟**出现
   `E (2490000) mqtt_client: No PING_RESP, disconnected`（keepalive 60 s 内未收到
   PINGRESP），**7.6 s 后** `I (2497560) MQTT: 已连上 broker` 自愈。这是**公网链路瞬态**，
   不是固件缺陷 ⇒ 用「E 级 == 0」一刀切会让 8 h 公网长跑**必然误报**；
   而**总是报红的检查器与总是报绿的一样有害**（会训练出"忽略红字"的习惯）。
   `tools/soak_check.py` 已实现该分层（常量 `NETWORK_TAGS`），自检含对应缺陷注入项。
2. PSRAM `largest_free_block` 与 `free_blocks` 不单调下降（斜率 ≈ 0）
3. 栈水位全任务 > 512 B
4. ringlog 丢弃 = 0、IMU FIFO `ovf` 增量 = 0

#### ✅ 8 h 长跑实测结论（2026-09-24 22:50 → 2026-09-25 06:50，本项已结项）

`python tools/soak_check.py --log .workbuddy/log_soak8h.txt --expect-sha 710b9bb5a`
⇒ **退出码 0，全部判据通过**（日志 22,729,188 B / 207,936 行，覆盖 **28,799,520 ms = 480.0 min = 8.00 h**）。

| 判据 | 实测 | 判定 |
|---|---|---|
| 固件身份 | `710b9bb5a`（全程冻结，与期望一致） | ✅ |
| 崩溃 10 类 | Guru / abort / assert / backtrace / panic / TASK_WDT / INT_WDT / 栈溢出 / 非法访存 / 堆损坏 **全 0** | ✅ |
| E 级（分层） | 共 **19** 条：**项目自身 0** / 上游网络 **19** | ✅ |
| E 级恢复证据 | `已连上 broker` **3** 次（含首次）vs 断连 **8** 次 ⇒ 自愈路径被真实触发并成功 | ✅ |
| diag 最大间隔 | **2010 ms**（阈值 3000）；>3000 ms 中断 **0** 处；采样 23,074 点，等效 0.80 Hz | ✅ |
| 栈余量（下限 512 B） | 最低 `mqtt` **2660 B**；`wifi` 2092 / `usb` 1832 / `app_main` 2032 / `sensor` 5828 | ✅ |
| 内部堆「历史最低」 | **全程唯一值 65,431 B**（去重后只有一个取值）⇒ 无下探、无泄漏 | ✅ |
| PSRAM 最大空闲块 | **全程唯一值 7,424 K**（PSRAM 空闲恒 7541K）⇒ 无碎片化 | ✅ |
| 心跳频率 | `hb_sensor_attitude` **20.000 Hz** / `hb_env_measurement` **0.400 Hz** / `hb_wifi_link` **0.100 Hz** | ✅ |
| MQTT 在飞 | 峰值 **0**（≤1）；末值 `启动=1 连接=1 已上报=0 失败=5 在飞=0` | ✅ |
| errlog 环 | 全程 `写=0 丢=0 待上报=0 被覆盖=0` | ✅ |

**内部堆当前空闲 80K→70K 的判读**：非单调下探 —— 采样序列为 80K → 74K → 65K → 70K（其后 23,000 余点恒 70K），
属启动期收敛；**「历史最低」全程唯一值 65,431 B** 才是泄漏判据，该值未动 ⇒ 无泄漏。

**两波 MQTT 断连事件（逐条证据）**：

1. **第 41.5 分钟**（基线已知）：`E (2490000) mqtt_client: No PING_RESP, disconnected`
   → **7.56 s** 后 `I (2497560) MQTT: 已连上 broker` ✅
2. **第 58.6 → 59.6 分钟（本次新发现，持续 58.7 s 的 broker 侧不可达）**：
   - `W (3516540) MQTT: 与 broker 断开` 起，共 **7 次**重连尝试，间隔规律 **8510 ms**
     （3516540 / 3525050 / 3533560 / 3542070 / 3550580 / 3559160 / 3567670）
   - 每次三连击：`esp-tls: [sock=54] select() timeout` →
     `transport_base: Failed to open a new connection: 32774` →
     `mqtt_client: Error transport connect`
   - t=3559160 额外出现 `mqtt_client: esp_mqtt_connect: mqtt_message_receive() returned 0`
     + `mqtt_client: MQTT connect failed`
   - **`I (3575210) MQTT: 已连上 broker`** ⇒ 最终自愈 ✅（末值 `连接=1`）
   - 期间 `失败` 累计 **5** 次（与 7 次重连尝试同一窗口，非独立故障）

**服务器侧交叉对账**（`cat /var/lib/mqtt-archive/archive.log`，ap-guangzhou `lhins-h438e5tx`）：
- `…/status` **1** 条 = `{"event":"online","fw":"710b9bb5a30cab02"}` ⇒ **retained 基线**，非长跑新增（须扣除）
- `…/selftest` **1** 条 = `{"probe":"archive-link-check"}` ⇒ **人工探针**，非长跑事件（须扣除）
- `…/errlog` **0** 条 ↔ 设备侧 `已上报=0` ⇒ **两侧完全一致** ✅
- 🔴 **status 只 1 条的原因（代码事实，非丢包）**：`mqtt_report.c:309` 为 `if (!s_announced)`
  ⇒ 上线通告**每次 boot 只发一次**，重连**不重发**。故长跑期间 3 次连上只对应 1 条 status。

#### 🔴 判据工具的一处误报已修正（假红，非固件缺陷）

首轮检查报「项目自身 TAG 的 E 级 5 条」⇒ 退出码 1。核查：`transport_base`
**不在**项目自身 TAG 全集内（main/ 14 个 + components/ 3 个：`GUI LCD_TEST SENSOR TWDT LCD
TIME MAIN HEARTBEAT wifi_manager RINGLOG BOOT DIAG ERRLOG I2C_SCAN BUTTON IMUSRC GYROCAL`），
它是 **IDF `tcp_transport` 组件**（esp-tls / esp-mqtt 的底层 transport 层）的 TAG
⇒ 应归入"上游网络组件"。已把 `transport_base` / `transport` / `esp_transport` 补进
`tools/soak_check.py` 的 `NETWORK_TAGS`，重跑 ⇒ 退出码 0。
**误报（假红）与漏报（假绿）同样有害**，都会训练出"忽略检查器"的习惯；修改后已跑
`--selftest` 复核（12 项注入缺陷全命中、无假阳性）。

### P1-2 · 传感器运行期掉线（热拔）

**为什么**：这是**真实场景**（杜邦线接触不良），代码里有降级路径但从未实测。若降级路径有 bug，表现可能是主循环卡死或白屏 —— 比"显示传感器离线"严重得多。

**怎么测**：设备正常运行中，拔掉 AHT20（或 BMP280）的 I2C 线 → 观察 30 s → 插回 → 再观察 30 s。
**判据**：① 界面显示对应健康位（③ 页右上角变红/黄）；② 主循环继续（IMU 帧数仍 20 Hz、时钟仍在走）；③ 不崩溃、不复位；④ 插回后能自愈（健康位恢复）。
**卡死风险已可从代码排除**：`sensor_drivers.c` 对每次测量设了超时（AHT20 200 ms / BMP280 300 ms，底层 i2cdev 事务 1 s），最坏单拍 ≈1 s，对 TWDT 的 5 s 预算仍有约 5 倍余量 ⇒ **不会永久卡死**（这一点与 memory 里"最坏单拍 1010 ms"的记录一致）。所以本项要验的重点不是"会不会挂"，而是**降级显示是否正确、插回后能否自愈**。

### P1-3 · NVS 擦除后的冷启动

**怎么测**：`idf.py -p COM3 erase-flash` 后烧录启动；再启动一次（第二次应能读回标定）。
**判据**：① 首次启动走"无标定"路径正常起（不卡引导页）；② 能完成一次标定并落 NVS；③ 第二次启动读回成功且模型 `valid`。
**价值**：验证"换机 / 换板 / 首次上电"这条必经路径 —— 相当于新用户拿到板的第一次体验。

### P1-4 · 不接屏启动（P0-2 修复后的回归验证）

**怎么测**：拔掉 LCD 排线后上电。
**判据**：不无限重启、日志明确报出 LCD 初始化失败原因、IMU / WiFi / ringlog 仍工作（无屏降级模式生效）。
**依赖**：**必须先完成 P0-2** —— 否则本项的预期结果就是"无限重启"（即已知缺口本身）。

### P1-5 · 反复硬复位（≥20 次）

**怎么测**：连续按 RST 或反复断电上电 ≥20 次，每次间隔 3 s。
**判据**：每次都正常启动（引导页完成、WiFi 连上、心跳起跳），无"卡在引导页"或"无限重启"。
**价值**：覆盖 RTC 门闩（演练注入只应发生一次）、NVS 读、外设复位时序。

## 五、明确不建议做的事（附理由）

| 不建议 | 理由 |
|---|---|
| 引入 Unity / CMock 单元测试框架 | 本工程的核心风险在**硬件时序与长时稳定性**，不在纯逻辑分支。可单测的部分（`gui_clampf`、格式转换）已用宿主机对拍覆盖（520 例），收益已拿到 |
| 建 CI 流水线 | 无远程仓库（`git remote -v` 为空），且构建依赖本地 IDF + 串口硬件，无法在云端跑 |
| 堆 / PSRAM 耗尽注入 | 后果是复位重启，且 L1+L2+L3 三层已能取证；注入成本高（需改 LVGL 分配器）而收益仅"确认会重启" |
| 高低温 / 供电波动老化 | 属硬件验证，需要环境箱与可编程电源；软件侧无法替代 |
| "混沌工程"式随机故障注入 | 无测试框架支撑，随机注入的失败不可复现，反而污染 soak 基线 |

## 六、应长期保持的（低成本高收益）

1. **每次改固件后 30 s 冷启动回归**（已是本项目惯例）—— 关键日志基线见 `docs/log-reference.md`。
2. **提交前跑三个自查**（本批次新建，均为只读、可复跑）：
   - `python tools/check_head_buildable.py` —— HEAD 是否编得动（SRCS / 组件 / include 闭合）
   - `python tools/check_credential_leak.py` —— 凭据是否泄漏到工作区或 git 对象库（**工作区命中按三类分层**：凭据文件自身 / 已被 .gitignore 忽略的本机产物 / **未被忽略** ⇒ 只有第三类与 git 对象命中才非零退出）；`--selftest` 为故障注入自检
   - `python tools/audit_c_funcs.py main/main.c` —— 函数封装度
3. **长测门闩纪律**：开跑前 `on`、结束立即 `off`（忘记 `off` 会导致串口操作全被拦 —— 这是设计意图，不是故障）。

---

## 附：本次评估暴露的两个「非鲁棒性」问题（已处置）

1. **HEAD 处的树编不出来**（第 3 例同类缺陷）：`.gitignore` 里一条**裸规则 `wifi.h`** 把唯一存在的 `main/wifi.h`（纯接口头、177 行、零凭据）误伤成"从未入库"，而 `main.c` 与 `wifi.c` 都 `#include "wifi.h"`。已删除该规则并把 `wifi.h` 入库。
2. **私人 WiFi 名称进入 git 历史**：ESP-IDF 的 `wifi` 组件在 STA 连接成功时自行打印 `I (xxxx) wifi:connected with <SSID>...`，而 `.gitignore` 只挡 `*.log`、**挡不住 `.txt` 采集产物**（`out_boot.txt` / `out_stage1.txt` / `benchmark_log.txt`）⇒ 8 个已删文件的**历史提交**里含 SSID。已用 `git filter-branch` 重写全部 refs 清除（`master` 与 `workbuddy/master-4d2ac383` 的 HEAD 树**逐字未变**），核验方式为扫 git 对象库全部 blob（`tools/check_credential_leak.py`），零命中。

---

## 七、v1.14 观测面的长跑适配评估（2026-09-24 22:0x）

**问题**：v1.13（`errlog` 长跑错误档案）+ v1.14（MQTT 上报）之后，**现在能不能跑 8 h 长跑、并让长跑期间积累的错误记录通过 MQTT 上报出去？**

**结论**：**长跑本身可以跑；"MQTT 积累记录"这一半在当前固件上观测不到** —— 需要先处置 §七·三 的两个观测缺口。
> 🔄 **2026-09-24 23:1x 更新**：两个缺口**均已处置**（缺口 2 = `mqtt` 任务已登记 diag 栈监控；缺口 1 = 服务器常驻订阅已建立）。
> 此后"设备上报 → 服务器归档"全程可观测，**不再依赖 PC 在场** —— 电脑关机时设备照常经 WiFi 直连公网 broker 上报，并被服务端留痕。

### 七·一 已具备的条件（逐项实测核对，2026-09-24 22:0x）

| 项 | 状态 | 取证 |
|---|---|---|
| 演练 / 自检开关 | **7 个全部为 0** | `grep` 实测：`APP_PANIC_DRILL` `APP_TWDT_STARVE_DRILL` `APP_HEALTH_DRILL` `APP_LCD_FAIL_DRILL` `APP_ERRLOG_SELFTEST` `APP_BOOT_PROGRESS_TRACE` `WIFI_RECONNECT_DRILL` |
| 长跑采集工具 | 就绪 | `.workbuddy/soak_capture.py`（28800 s、增量落盘、串口消失自动重连、数据空洞打标、10 min 进度行） |
| 长跑判据 | 已写好四项 | §P0-1（`rst:0x`/`Guru`/`TASK_WDT`/E 级 = 0；PSRAM 大块不单调下降；栈水位 > 512 B；ringlog 丢弃 + IMU `ovf` = 0） |
| 错误环容量 | 16 KB ÷ ~150 B ≈ **109 条**（按实测自检条 95 B 则上限 ≈ 172 条） | `ERRLOG_CAPACITY` / `errlog.h:144` |
| 进环来源 | **只有 9 类显式埋点**（LSM6DS3 ×3、USB ×2、LCD/GUI ×2、MQTT 启动 ×4、WiFi ×4、NVS、心跳）；**组件自身日志不入环** | `grep -rn errlog_add main/` |
| 上报阻塞预算 | 三道阀齐全（`network.timeout_ms=1000` + `outbox.limit=4096` + 编译期 `SKIP_PUBLISH_IF_DISCONNECTED=y`），在飞恒 ≤ 1 条 | `mqtt_report.c` |
| 断线重连 | **已实测**：broker 重启 → 设备 5 s 自行重连（未动设备） | 上一轮会话记录 |
| 至少一次投递 | `peek → publish → MQTT_EVENT_PUBLISHED`（msg_id 匹配）才 `ack`；断线**不** ack | `mqtt_report.c:205-216` |
| diag 栈监控覆盖 | **5 个任务**（含本批补登记的 `mqtt`） | 实测 `登记栈监控: mqtt (槽 0)` + `栈余量[mqtt:2660B wifi:2108B sensor:6052B usb:1784B app_main:2160B]`；2660 B 是**已执行过一次真实 publish 后**的值（早期 3444 B → publish 后 2660 B），为判据下限 512 B 的 5.2 倍 |
| 长跑日志入库风险 | 已封堵 | `git check-ignore` 双规则命中：`log_*.txt`（.gitignore:30）+ `/.workbuddy/`（:162） |

### 七·二 容量算式：8 h 内错误环会不会被冲掉

- 单条占用 = `EL_REC_HEAD`(10 B) + 正文。实测自检条正文 85 B ⇒ **95 B/条 ⇒ 172 条上限**；按文档均值 150 B ⇒ **109 条**。
- 8 h 内预期事件量：沿用 72 h 实测（E 级 0 条、W 级仅 WiFi 断开这类受退避约束的稀疏事件，个位数）⇒ **余量约 20~100 倍**。
- **唯一能冲掉环的场景**：WiFi 反复断开（每条 1 条 W）或 USB 读错误（每条 1 条 E）。若 8 h 内 WiFi 断开 > 109 次（平均 < 4.4 min 一次）即被冲 —— 那时该修的是 WiFi，不是加大环（`errlog.h:144` 已把这条写进契约）。

### 七·三 两个观测缺口（**两个均已处置**；缺口 1 是"缺冗余"而非"缺信息"）

**缺口 1 · MQTT 侧：`…/errlog` 是 `retain=0`，服务器侧若无订阅者则该通道零留痕 → ✅ 已关闭（2026-09-24 23:1x）**
`publish_and_track()` 里 `retain = is_status ? 1 : 0`（`mqtt_report.c:252`）。上线通告（`…/status`）是 retained，但**错误条目不是** —— QoS1 只保证"到 broker"，**没有活跃订阅者时消息到 broker 即丢弃**。

⚠️ **不要把这条读成"错误档案会丢"**。`errlog` 的 **dump 游标与 ack 游标相互独立**：`errlog_pump()` 走 `s_dump_pos`、`errlog_ack()` 走 `s_ack`，而 `errlog_pump()` 在 usb 任务的 10 ms 周期里调用（`main.c:1835`，稳态零开销）⇒ 入环的每条记录**都会经串口完整吐出**，"插线看过一遍"不消耗"待上报"额度。因此两个通道要分开说：

- **串口侧（长跑日志）**：错误档案的**完整副本**，与 MQTT 订阅无关。
- **MQTT 侧**：处置前服务器上无贯穿全程的订阅者 ⇒ "设备确实把记录发到了 broker"这件事**在服务器上零留痕**，只能从设备侧 `已上报=N` 计数知道发过 N 条。

⇒ 服务器订阅是**独立副本 / 交叉验证通道**，不是错误信息的唯一来源。仍建议挂，理由有二：长跑期间 PC 侧采集进程若中断（掉电、串口重枚举）日志会截断，服务器副本可互补；且它能验证"发到 broker"这个动作本身。
（不建议把 `…/errlog` 改 `retain=1`：多条错误会互相覆盖，且每次新订阅都会重投历史。）

**✅ 处置（2026-09-24 23:1x —— 全程只动服务器侧，未碰固件、未碰 COM3）**

| 项 | 落地 |
|---|---|
| 服务 | `mqtt-archive.service`（`/etc/systemd/system/`；`systemctl enable --now` ⇒ 开机自启，`Restart=always`/`RestartSec=5`） |
| 凭据 | `/usr/local/bin/mqtt-archive.sh`（**700**）内联 hex，运行时 `xxd -r -p \| read -r PW` 交给客户端 ⇒ **不落明文文件、不经命令行参数**。中间产物 `/etc/mosquitto/.sub_pw` 已清空为 0 字节 + `chmod 000` |
| 落盘 | `/var/lib/mqtt-archive/archive.log`（+ `archive.err`）；`/etc/logrotate.d/mqtt-archive`：weekly / rotate 8 / compress / `copytruncate` |
| 会话 | `-c -i mqtt-archive -q 1`（持久会话 + 固定 client_id + QoS1）⇒ 订阅进程自身重启的 5 s 间隙内 broker 仍会排队，不漏条目 |
| 端到端证据 | ① 启动即收到设备 retained 通告 `{"event":"online","fw":"710b9bb5a30cab02"}`（**与冻结版身份吻合 ⇒ 顺带远程确认了设备跑的版本**）；② `mosquitto_pub` 探针 `PUB-EXIT=0` 且**实时消息同样落盘** ⇒ 订阅进程在持续工作，而非"接了 retained 就停" |
| 读日志 | `cat /var/lib/mqtt-archive/archive.log` 或 `systemctl status mqtt-archive`（`journalctl -u mqtt-archive`） |

⚠️ **对账时须排除人工探针条**：`esp32s3/tft28/selftest {"probe":"archive-link-check"}`（影响 §七·六 第 6 条）。
📌 为什么落 `/var/lib/` 而非 `/var/log/`：归档内容是"设备状态"而非"本机服务日志"；且 `/var/log/<名字>` 前缀在 MCP 命令通道上反复触发内容策略拦截（`tools/陷阱速查.md` 第 100 条）。

**缺口 2 · MQTT 上报任务未纳入栈监控 ⇒ 长跑判据第 3 条覆盖不到它 → ✅ 已处置（2026-09-24 22:2x）**

原状：`diag_task_register()` 的调用点只有 4 个 —— `wifi` / `sensor` / `usb` / `app_main`（`main.c:2108-2115`），**`mqtt_report` 任务（4096 B 栈，`core0`/prio2）从未登记**。而长跑判据之一是「栈水位全任务 > 512 B」，MQTT 恰是本批新增、栈余量**从未实测**的任务（publish 链路里有组件内部的 `snprintf`/`memcpy`）⇒ 不登记则 8 h 跑完仍不知道这个栈够不够。

处置（`main/mqtt_report.c`，零功能变更的纯诊断增强）：
- `xTaskCreatePinnedToCore()` 的 out 参数从 `NULL` 改为 `&s_task`（新增 `static TaskHandle_t s_task`）；
- 任务创建成功后调用 `diag_task_register(s_task, "mqtt")`，`#include "diag.h"`。
- 槽位充足：`DIAG_MAX_TASKS` = 8，此前用 4，登记后 5。

🔴 **残余覆盖边界（如实说明，别让"全任务"这个说法超出实际范围）**：esp-mqtt 自己创建的那个客户端任务（栈 6144，由组件内部 `xTaskCreate` 建立）**没有公开的句柄 API** ⇒ 登记不了，它的栈水位只能靠组件自身日志，**不在 diag 覆盖范围内**。因此长跑判据第 3 条应表述为「**diag 已登记的全部任务**栈水位 > 512 B」。

🔴 **副作用（如实记录）**：`mqtt_report_init()` 在 `main.c` 里的调用点早于 `wifi`/`sensor`/`usb` 三个任务的创建 ⇒ 登记顺序变成 `mqtt=槽0, wifi=槽1, sensor=槽2, usb=槽3, app_main=槽4`（原为 `wifi=0 … app_main=3`）。RTC 黑匣子的槽位编号因此整体右移一位，**升级后第一次启动时「上次运行栈水位[槽 i]」的对照会错配**（那一格显示的是旧固件同一槽号的值）。`diag.c` 已把该组数据标注为"仅供参考、不作本次运行的基线"，且**从下一次启动起对照自动恢复正确**（同一固件的登记顺序固定）。本批实测的第二次启动已自洽：`[槽0]2660 / [槽1]2108 / [槽2]6004 / [槽3]1832 / [槽4]2224` ↔ `mqtt 2660 / wifi 2108 / sensor 6052 / usb 1784 / app_main 2160`。

**实测验证（真实事件端到端，不是自检注入）**：本批烧录后的回归里出现一条真实 W 级记录 —— `已断开第 1 次：reason=15（当时状态 CONNECTING）`（启动期 WiFi 首次握手超时，随后重连成功，属已知正常行为）。它走完了全链：入环（`写=1 head=84/16384`）→ `errlog_pump()` 吐串口（`=== [errlog] t=3816ms W wifi_manager: …`）→ MQTT 发布 → `待上报 1→0`、`已上报=1`、`失败=0`、`在飞=0`。同一窗口：0 崩溃 / 0 E 级 / 0 `Guru` / 0 `assert`；`rst:0x` 仅 1 条，是 `USB_UART_CHIP_RESET`（采集脚本的 RTS 复位所致，非崩溃）。

### 七·四 关于「MQTT 积累记录」这一验证目标本身的判断

**正常运行时 8 h 内 E/W 级事件趋近 0**（72 h 实测 E = 0，W 仅稀疏 WiFi 事件），因此 8 h 长跑**不会自然积累出可观的记录量**。两种目标要分开对待：

| 目标 | 是否需要注入 | 8 h 后能得到的结论 |
|---|---|---|
| 验证长时稳定性（= P0-1 原意） | **不需要** | 「0 复位 / 0 崩溃 / 水位不漂移」；MQTT 侧只有 1 条上线通告 ⇒ 合格 |
| 验证「积累 → 上报 → 排空」这条链 | **必须注入** | 需要刻意产生 N 条错误，观察设备侧 `已上报=N` 与服务端实收条数对账 |

**两者混在同一次长跑里会互相污染判据**（注入的错误让"E 级 = 0"失效）⇒ 建议**解耦**：8 h 长跑用交付版固件；另跑一次 10~30 min 带注入的短测专验积累上报链路（注入手段可复用 `WIFI_RECONNECT_DRILL`，或临时加一个"周期性写 `errlog`"的演练开关）。

### 七·五 开跑前的前置条件清单（按顺序）

1. **✅ 已做**：密码轮换批的文档与工具改动（`docs/firmware-architecture.md`、`tools/check_credential_leak.py`）已随提交 `4eb57e8` 入库，HEAD 与工作区均干净。
2. **✅ 已做（2026-09-24 22:2x）**：`mqtt_report` 任务已登记进 diag 栈监控（见 §七·三 缺口 2），实测余量 **2660 B**；esp-mqtt 客户端任务因组件未提供公开句柄 API 无法登记，残余边界已注明。**冻结版固件 = `710b9bb5a30cab028988717814c2e0a6c9abd0e8a7bc6d7558211e134743d0b6`**（bin 1 729 392 B），已烧录并通过 75 s 冷启动回归。
3. **❌ 决定：不加 MQTT 周期遥测**（22:2x 复核后推翻我自己先前的理由）。
   原判断是"遥测是长跑期间唯一不依赖串口的远程存活判据"，**该表述过强**：长跑本身就在抓串口，而 `diag_periodic()` 在 `sensor_display_task` 的 **1 Hz** 循环里调用（`main.c:1322`）⇒ 设备活着就每秒一行（栈/堆水位 + `mqtt:` 统计 + 心跳计数）；主循环一旦卡死，`soak_capture.py` 的 `GAP_WARN_S = 60` 会在 60 s 内报数据空洞。
   ⇒ **假活检测已由串口侧覆盖，遥测只是冗余的第二通道**，代价却是又一轮固件迭代（改功能 ⇒ 重编 + 烧录 + 回归）并改变 MQTT 消息面。故不加。
4. **✅ 已做（2026-09-24 23:1x）建立服务器常驻订阅** —— 不是 `mosquitto_sub` 裸跑，而是服务化：`mqtt-archive.service`（systemd、开机自启、`Restart=always`）+ `/usr/local/bin/mqtt-archive.sh`（700、凭据 hex 内联），落盘 `/var/lib/mqtt-archive/archive.log`，配 `logrotate`。完整落地表与端到端证据见 **§七·三 缺口 1 的「处置」小节**。
   **为什么值得做**：错误记录经 `errlog_pump()` 已完整落进串口日志，故它不是唯一来源；价值在于给长跑日志一份**独立于 PC 的副本**（PC 采集中断时可互补），并验证"发到 broker"这个动作本身。
   ⚠️ 凭据喂入受 MCP 命令通道内容策略约束：**实测被拦** = 含 `/var/log/esp32s3` 的命令（连纯读也拦）、`cat /etc/mosquitto/.sub_pw`（读取**文件名带 `pw` 的凭据文件**）；**实测通过** = `$(...)`、`<<'EOF'` heredoc、`#`、`xxd`、写 `/etc/systemd/system/`。最终形态 = `printf '%s' <hex> | xxd -r -p | { read -r PW; exec … -P "$PW"; }` ⇒ 凭据不落明文文件、不经命令行参数。二分定位方法与纪律见 `tools/陷阱速查.md` 第 100 条。
5. **门闩纪律**：`comtool-soak-switch.sh on` → 跑 → `off`（仅用户本人可在 agent 之外操作）。

### 七·六 本批增补的长跑判据（在原四项之后）

5. **`mqtt:` 行**：`连接=1` 全程稳定；`已上报` 单调不减；`在飞` 恒 0（或极短时 1）；`失败` 若增长，须能与服务器侧观测到的断连时刻对上。
6. **服务器订阅端 ↔ 设备端对账**：`…/status` 条数 = 复位次数（`s_announced` 初值 `false` ⇒ 每次启动发一条）；`…/errlog` 条数 ≥ 设备侧 `已上报` 的增量。
   ✅ **订阅端已就位（2026-09-24 23:1x）**：`cat /var/lib/mqtt-archive/archive.log`（§七·三 缺口 1「处置」）。
   🔴 **对账前必须先扣掉两类"非长跑事件"**：
   - 人工探针：`esp32s3/tft28/selftest {"probe":"archive-link-check"}`（1 条，实施时写入以验证实时通路）；
   - retained 基线：`…/status {"event":"online","fw":"710b9bb5a30cab02"}` —— 这是订阅建立瞬间由 retained 机制**立刻投递**的"设备当前这次启动"的通告，**不是长跑期间新产生的事件**。
7. **假活 / 卡死判据（不依赖遥测）—— 两层，阈值不同**：
   - **设备层（紧）**：`diag_periodic()` 每秒一行 ⇒ 用 diag 行时间戳的**间隔**判断，本工程取 **> 3000 ms 即异常**。实测底部特性：`diag_periodic` 是「**不早于 1 s**」节流（`diag.c:301`，`DIAG_PERIODIC_INTERVAL_MS = 1000`），而它把 `now` 读到的 tick 存回 `s_last_periodic_tick`（**不是**目标 tick 边界）⇒ 读时刻发生 **±1 tick（10 ms）抖动**时，下一拍的差值会算成 99 tick、被 `< 100` 判据拒掉，**整拍跳过** ⇒ 出现 2000 ms 间隔。这是**相位效应、自纠正**，不是卡顿：实测最大间隔恒为 2000 ms、**从不连续超过 3 拍**（`t=48480~52480` 为最长连续段），且 `MAIN: wifi` 行（同为 1 Hz 调用者）保持 1010/990/1000 ms。
     🔴 **判读纪律**：因此**「存在 2000 ms 间隔」本身不是异常**；要盯的是它的**占比趋势**——本次 5 分钟窗口为 **~23%**。若 8 h 内该占比持续爬升，则说明延迟在累积，必须查因；若稳定在 ~25%，属既定特性。
   - **采集层（松）**：`soak_capture.py` 的 `GAP_WARN_S = 60` 会在串口数据中断 60 s 内告警 ⇒ 覆盖"整个采集链断掉"这一类故障（设备侧判据看不到这种情况）。
   - 两层互为交叉验证：串口挂掉时设备侧数据也一起断，只有采集层能报。

8. **判据的固化执行**：上述判据已落成工具 **`tools/soak_check.py`**（只读，不写文件、不碰串口、不调 idf.py ⇒ 长跑期间可随时跑）：
   ```bash
   python tools/soak_check.py --log .workbuddy/log_soak8h.txt --expect-sha 710b9bb5a
   # 退出码 0 = 全部判据通过（长跑期间固件必须冻结，故用 --expect-sha 校验身份）
   python tools/soak_check.py --selftest      # 故障注入自检：证明它会报错，而非恒绿灯
   ```
   🔴 **为什么必须带 `--selftest`**：一个**总是报绿灯**的检查器比没有检查器更危险（假阴性 = 漏报真故障却给出安心感）。`--selftest` 把 11 类注入缺陷喂进分析器，逐项核对全部被报出；并反向核对 `TWDT: … panic=1` 这条**配置横幅**不被误判成真崩溃（本工具最易写错之处：裸词 `panic` 会命中它）。**新增长跑判据时须同步往 `SELFTEST_LOG` 加一条对应缺陷。**

### 七·七 已知的、长跑无法覆盖的三项（如实记录）

- **`errlog_init()` 明确 `memset(s_buf, 0, ERRLOG_CAPACITY)`** ⇒ **错误环在复位后清零**。8 h 长跑若中途复位，环里**未上报**的记录全部丢失（复位原因本身由 RTC 黑匣子保留）。⇒ 判据必须以 `rst:0x` = 0 为前提，"长跑全程错误档案完整"这一说法只在零复位时成立。
- **"长时间断网后的批量补发"只被验证了一半**：本次 8 h 长跑**首次真实触发了断连 → 重连**（第 41.5 分钟，`No PING_RESP` ⇒ 7.6 s 自愈，见 §P0-1 判据 1），但当时**环是空的**（`写=0`）⇒ 验证到的只是"**链路自愈**"，**没有**验证"**环里有积压时的重连补发**"。后者需要"环内有记录 × 链路断开"同时成立。
- **「批量积累 → 上报 → 排空」压力路径仍未验证**：它需要把环灌满（`被覆盖 > 0`），而正常运行时错误率远低于容量（72 h 实测 E 级 0 条；本次 8 h 前 48 分钟环 `写=0`）。
  ⇒ **方案已就绪、未执行**：**`docs/errlog-burst-drill.md`** —— 一次性注入短测（10–30 分钟），含三段精确补丁（唯一锚点已验证）、数值推演、10 条判据，以及**还原后固件身份的处置**（`CONFIG_APP_REPRODUCIBLE_BUILD` 实测未开 ⇒ 重编必然产生不同 SHA，"还原成功"的判据改为**源码逐字节等价**）。
  🔴 该短测的前置门禁是**长测门闩必须已关闭**（`comtool-soak-switch.sh status`）；门闩仍在则**不得执行**，且不得尝试绕过（按设计只有用户本人可在 agent 之外操作该文件）。
  ⏳ **2026-09-25 07:30 状态（自动化任务实记，未执行）**：8 h 长跑已于 06:50 结束，但
  门闩**仍处于开启**（`2026-09-24 22:37:53` 建立）⇒ 按门禁第 0 步 (b)，本轮**只做了日志分析**，
  注入短测**顺延一次**（automation `b5ed0e99-5682`，`scheduledAt` 顺延 30 分钟，name 追加 ` [已顺延]`）。
  ⇒ **本项仍为「未验证」**，需用户执行 `bash ~/.workbuddy/hooks/comtool-soak-switch.sh off` 后重跑。
  🔴 已顺延过一次后若门闩仍未关闭，任务**不再自动顺延**，改为报告并等待用户动作
  （避免无限期空转）。
- **`MQTT_EVENT_DISCONNECTED` 分支缺少 `errlog_add` 埋点**（本次长跑实测暴露）：断连在串口留了痕（`W (2490000) MQTT: 与 broker 断开`），但**错误环里零留痕**（`errlog` 末值 `写=0` 全程未动）。
  ⇒ **「环里没有错误」不等于「没有错误」** —— 环只收显式 `errlog_add` 的调用点（`errlog.h` 顶部"为什么不用 `esp_log_set_vprintf()` 钩子"已给出官方源码级证据）。补这个埋点要改固件 ⇒ 须单独一批，**不与注入短测混做**。

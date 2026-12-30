# ESP32-S3 内置 USB-JTAG 调试指南

> 本文档记录**已在本机实测验证通过**的 JTAG 调试流程。
> 验证日期：2026-09-19，硬件：ESP32-S3R16N8，ESP-IDF v6.0.3。
> **2026-12-30 更新**：当前工具链已升级为 **ESP-IDF v6.1**（`E:\esp\.espressif\v6.1\esp-idf`，
> Python venv `C:\Espressif\tools\python\v6.1\venv`）；本文的环境变量与路径已同步更新，
> 下方 2026-09-19 的实测记录保留为历史验证。
>
> ⚠️ 与常见教程的差异：本链路**不需要** `openocd-20260703` / `gdb 17.1`。
> 实测 `openocd v0.12.0-esp32-20260304` + `gdb 16.3_20250913` 完全可用，
> 且**首次连接即成功**，无需"失败后重试一次"。

---

## 1. 拓扑与端口

板载 USB 线一根同时承载**两个逻辑接口**，这是整套流程的关键前提：

| USB 接口 | 设备名 | Windows 驱动 | 用途 |
|---|---|---|---|
| `MI_00` | USB 串行设备 | `usbser` | **COM3** —— 日志/烧录口 |
| `MI_02` | USB JTAG/serial debug unit | `WinUSB` | JTAG 调试口（OpenOCD 用） |

- 厂商/产品号统一为 `VID_303A&PID_1001`（Espressif）。
- **`MI_02` 已由 Windows 原生绑定 WinUSB，无需 Zadig 替换驱动。**
- 两个接口**物理独立**，可同时工作；但见下方铁律。

### 铁律：调试期不要打开串口

```
pyserial 打开 COM3 ⇒ 触发 DTR/RTS ⇒ 芯片复位 rst:0x15 (USB_UART_CHIP_RESET)
                ⇒ 正在进行的 GDB 会话被打断
```

且 **COM3 同一时刻只能被一个进程占用**。因此：

- **"串口抓日志"与"JTAG 在线调试"互斥，不可并行。**
- 需要看日志时，先结束 GDB/OpenOCD 会话再开串口。

> 💡 附带好处：JTAG 能**直接读取 RTC 段变量**（如本文档第 6 节的 `s_blackbox`），
> 不占用串口、不打扰程序运行，比打印日志更强的观测手段。

---

## 2. 环境准备（PowerShell）

### 2.1 必需环境变量

`export.ps1` 在本机不可靠，直接手工设置（与 `.workbuddy/run_idf.py` 的常量一致）：

```powershell
$env:IDF_PATH            = "E:\esp\.espressif\v6.1\esp-idf"
$env:IDF_TOOLS_PATH      = "C:\Espressif\tools"
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\tools\python\v6.1\venv"
$env:ESP_IDF_VERSION     = "6.1"

# ★ 必须以反斜杠结尾！原因见 2.2
$env:ESP_ROM_ELF_DIR     = "C:\Espressif\tools\esp-rom-elfs\20241011\"
```

#### ⚠️ 辨析：IDF 本体与 Python 工具包是两套独立的版本号

当前工具链（2026-12-30）：**IDF 本体 `v6.1`** + **Python 环境 `v6.1\venv`**（两者恰好同号，但仍是两套独立编号）。

| | 版本号 | 含义 | 位置 |
|---|---|---|---|
| **IDF 本体** | `v6.1` | ESP-IDF 框架版本 | `E:\esp\.espressif\v6.1\esp-idf` |
| **Python 工具包** | `v6.1` | Espressif 独立发布的 python 环境版本 | `C:\Espressif\tools\python\v6.1\` |

**两套编号由 Espressif 分别发布，互不同步**（2026-09 时曾出现 IDF `v6.0.3` + Python `v6.0.1` 的组合，就是例子）。
本机 `C:\Espressif\tools\python\` 现有目录：

```
C:\Espressif\tools\python\
├── v6.0      ← 旧版（Python 3.11.7）
├── v6.0.1    ← 旧 IDF 6.0.3 时代在用
└── v6.1      ← 存在（当前 IDF 6.1 配套，★ 当前在用）
```

若路径写错（如写成不存在的版本目录），会立刻报：

```
python_env\... doesn't exist
```

> 这与本机另一个已知现象同源：`C:\Espressif\python_env\` 也不存在，
> 所以**不能直接调 `idf.py`**，必须显式指定 venv 的 python.exe（或走 `.workbuddy/run_idf.py`）。

**不要擅自改用旧 venv（`v6.0` / `v6.0.1`）**：

- 当前 `v6.1` 与 IDF 6.1 配套并已通过 build / flash 验证，
  构建系统已将其钉死在 `build/CMakeCache.txt`：
  ```
  _Python3_EXECUTABLE:INTERNAL=C:/Espressif/tools/python/v6.1/venv/Scripts/python.exe
  ```
- 换 venv 会触发 CMake 重新配置，属**无收益的变量引入**，
  违反本项目"不破坏已验证稳定性"的约束。

**别靠猜版本号，直接让文件系统回答：**

```powershell
# 列出所有可用的 python 工具版本
Get-ChildItem C:\Espressif\tools\python -Directory

# 确认某个版本可用（venv 下应有 Scripts\python.exe）
Test-Path C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe
```

> 📌 同类陷阱：ESP-IDF **工具链**装在 `C:\Espressif\tools`（由 `IDF_TOOLS_PATH` 指定），
> 而 `E:\esp\.espressif\` 下只有 `v6.1\esp-idf` 源码、**没有 tools**。
> 所以查找 openocd / gdb / esp-rom-elfs 时必须搜 `C:\Espressif`，
> 只搜 `E:\esp` 会误判成"未安装"。详见 §2.4。

### 2.2 `ESP_ROM_ELF_DIR` 的两个坑（务必读完，否则 GDB 会直接崩）

**症状**：GDB 在加载符号阶段报

```
add-symbol-file E:/.../components/esp_romesp32s3_rev0_rom.elf: No such file or directory.
_gdb_test.gdb:12: Error in sourced command file:
[Inferior 1 (Remote target) detached]
```

注意那个**粘连的路径** `esp_romesp32s3_rev0_rom.elf` —— 缺少了 `/`。**整个 GDB 会话会在此中止。**

**根因有两处，是叠加的**：

1. **拼接无分隔符。** IDF 的 `components/esp_rom/gen_gdbinit.py:60` 写的是

   ```python
   r.append(indent(f'add-symbol-file {rom_elfs_dir}{rom_file}', ...))
   ```

   是 `f'{dir}{file}'` 直接相连 —— 所以该变量**必须自带结尾斜杠**。
   官方 `tools.json` 也印证了这点：

   ```json
   "export_vars": { "ESP_ROM_ELF_DIR": "${TOOL_PATH}/" }
   ```

2. **值本身指错了目录。** 该变量应指向 **`esp-rom-elfs` 工具包**，
   而不是 IDF 源码里的 `components/esp_rom` —— 后者**只有源码，没有任何 `.elf`**。

本机正确值：

```
C:\Espressif\tools\esp-rom-elfs\20241011\
```

> ⚠️ **改完变量必须重新生成 gdbinit**，否则构建目录里留存的仍是旧路径：
> ```powershell
> Remove-Item build\gdbinit\symbols -ErrorAction SilentlyContinue
> & $py "$env:IDF_PATH\tools\idf.py" reconfigure
> ```
> 验证：`Select-String -Path build\gdbinit\symbols -Pattern "add-symbol-file"`，
> 应看到 `.../esp-rom-elfs/.../esp32s3_rev0_rom.elf`。

### 2.3 GDB 必须在 PATH 上

**症状**：`idf.py gdb` 直接崩溃

```
FileNotFoundError: [WinError 2] 系统找不到指定的文件。
```

**根因**：`tools/idf_py_actions/debug_ext.py:267` 构造的是**裸命令名**——

```python
gdb_name = project_desc.get('monitor_toolprefix', '') + 'gdb'   # => "xtensa-esp32s3-elf-gdb"
```

它只能靠 `PATH` 解析。而且 **`gdb` 子命令没有 `--gdb` 选项**可用于指定绝对路径
（CLI 上只有 `--batch` / `--gdb-tui` / `--gdbinit` / `-x` / `-ex`）。

**修复**：把 GDB 的 `bin` 前置到 `PATH`：

```powershell
$env:PATH = "C:\Espressif\tools\xtensa-esp-elf-gdb\16.3_20250913\xtensa-esp-elf-gdb\bin;" + `
           "C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin;" + `
           $env:PATH
```

### 2.4 本机工具位置速查

| 组件 | 路径 |
|---|---|
| OpenOCD | `C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260304\openocd-esp32\` |
| ├ 可执行 | `...\openocd-esp32\bin\openocd.exe` |
| └ 脚本目录 | `...\openocd-esp32\share\openocd\scripts\` |
| GDB | `C:\Espressif\tools\xtensa-esp-elf-gdb\16.3_20250913\xtensa-esp-elf-gdb\bin` |
| ROM ELF | `C:\Espressif\tools\esp-rom-elfs\20241011\` |
| Python | `C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe` |

> 📌 **注意两处易混点**：
> 1. **工具链根目录**：ESP-IDF 工具装在 **`C:\Espressif\tools`**，
>    而 `E:\esp\.espressif\` 下只有 `v6.1\esp-idf`（IDF 源码）、**没有 tools** ——
>    查找 openocd / gdb / esp-rom-elfs 时必须搜 `C:\Espressif`。
> 2. **Python 版本号**：`v6.1` 是 python 工具包的版本，与 IDF 本体版本是两套独立编号
>    （当前恰好同为 v6.1），不可互相推断。详见 §2.1 的辨析。

---

## 3. 启动 OpenOCD（终端 1）

`board/esp32s3-builtin.cfg` 内容极简，它 source 了 `interface/esp_usb_jtag.cfg`，
其中 `vid_pid 0x303a 0x1001` 正是本板 USB-JTAG 的身份：

```powershell
$OCD = "C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260304\openocd-esp32\bin\openocd.exe"
$SCR = "C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260304\openocd-esp32\share\openocd\scripts"

& $OCD -s $SCR -f board/esp32s3-builtin.cfg
```

**成功标志**（实测输出）：

```
Info : esp_usb_jtag: Device found. Base speed 40000KHz, div range 1 to 255
Info : JTAG tap: esp32s3.tap0 tap/device found: 0x120034e5 (mfg: 0x272 (Tensilica), part: 0x2003, ver: 0x1)
Info : JTAG tap: esp32s3.tap1 tap/device found: 0x120034e5 (mfg: 0x272 (Tensilica), part: 0x2003, ver: 0x1)
Info : [esp32s3.cpu0] Examination succeed
Info : [esp32s3.cpu1] Examination succeed
Info : Listening on port 3333 for gdb connections
```

> **注释**：`-s <dir>` 指定脚本搜索路径，`-f board/esp32s3-builtin.cfg` 用相对路径引用板级配置。
> 双核（`cpu0`/`cpu1`）都会被识别，`tap0`/`tap1` 分别对应。

可选 —— 用 `idf.py` 代管（`OPENOCD_COMMANDS` 在 IDF 6.x 下已不生效，建议直接用上面的原生命令）：

```powershell
& $py "$env:IDF_PATH\tools\idf.py" -p COM3 openocd
```

> 保持此终端**持续运行**，不要关闭。

---

## 4. 连接 GDB（终端 2）

### 4.1 先做一件事：比对 ELF 哈希

**否则断点与行号不可信。** 从 app 启动日志读取（需先在非调试期用串口抓一次）：

```
I (883) app_init: ELF file SHA256:  531f01030...
```

与本地实算值比对：

```powershell
(Get-FileHash build\esp32S3_TFT2.8_project.elf -Algorithm SHA256).Hash
```

两者必须一致。不一致说明日志来自旧固件，重新烧录后再调试。

> 💡 **反向用法（更常用）**：本地算出的 64 位完整哈希，与日志里的**前 9 位**前缀比对即可 ——
> 日志只打印前 9 位（`8afd02a56...`），但这已足够唯一确认。**烧录后立即抓一次启动日志，
> 记下这个前缀**，是后续所有调试的可信前提。
> 项目里 `app_init` 的 `ELF file SHA256` 是**唯一可信的固件新旧判据**
> （`__DATE__`/`__TIME__` 不可信：ninja 不重编 app_desc 单元）。

### 4.2 自备 gdbinit

**关键约束**：`idf.py gdb --gdbinit <file>` 会**替换** IDF 的 `04_connect`，
所以**连接序列必须完整写在你的文件里**，不能依赖 `build/gdbinit/connect`。

IDF 预置的 4 个片段仍会自动加载（`01_symbols` / `02_prefix_map` / `03_py_extensions` / `04_connect`），
其中 `04_connect` 被你的文件顶替。

`_gdb_test.gdb`（本文档使用的完整示例）：

```gdb
set pagination off
set confirm off
set print pretty on
set remotetimeout 20

# [1] 加载应用符号
file C:/Users/Administrator/WorkBuddy/Worktrees/esp32S3_TFT2.8_project/master-4d2ac383/build/esp32S3_TFT2.8_project.elf

# [2] 连接 OpenOCD（端口 3333）
target remote :3333

# [3] 复位并停住
monitor reset halt
maintenance flush register-cache

# [4] 当前 PC 与栈回溯
info registers pc
bt

# [5] 断点能力验证
thbreak app_main
continue
info frame
bt 5

# [6] 读变量（含 RTC 黑匣子）
info locals
print s_blackbox

# [7] 断点列表
info breakpoints

monitor resume
detach
quit
```

调用：

```powershell
$py = "C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe"
& $py "$env:IDF_PATH\tools\idf.py" -p COM3 gdb --batch --gdbinit _gdb_test.gdb
```

- `--batch`：处理完 gdbinit 后退出（适合脚本化验证）
- 交互式调试去掉 `--batch`，并删掉末尾的 `detach` / `quit`

---

## 5. 实测通过项

| 能力 | 实测证据 |
|---|---|
| JTAG 识别 | `tap/device found: 0x120034e5`，双核 examination succeed |
| GDB 连接 | `target remote :3333` 成功 |
| `reset halt` | PC = `0x40000400 <_ResetVector>` |
| **硬件断点** | `Hardware assisted breakpoint 1 at 0x42011b30` |
| **命中断点** | `Thread 2 "main" hit Temporary breakpoint 1` |
| **行号正确** | `main.c:1308  void app_main(void) {` |
| **栈回溯** | `app_main` → `main_task (app_startup.c:206)` → `vPortTaskWrapper (port.c:147)` |
| **变量读取** | 见下节 |
| RTOS 感知 | OpenOCD 打印 `Detected FreeRTOS version: (10.5.1)` |

---

## 6. 实战：用 JTAG 直接读 RTC 黑匣子

这是 JTAG 相对串口日志的**独有优势** —— 无需打印、不占串口、可随时快照。

在 `app_main` 断点停下后执行 `print s_blackbox`，实测输出：

```
$1 = {
  magic = 1145651527,          /* 0x44494147 = "DIAG" */
  version = 2,
  boot_count = 2,              /* 累计第 2 次 */
  session_boot_count = 2,      /* 本次会话第 2 次 */
  last_reset_reason = 11,      /* ESP_RST_USB */
  panic_count = 0,
  twdt_timeout_count = 0,
  stack_low_water = {2104, 6256, 1836, 2160, 0, 0, 0, 0},
  stack_low_water_valid = 15,  /* 0b1111，4 个槽位全有效 */
  heap_internal_min_free = 99075,
  heap_spiram_min_free = 7906272,
  heap_internal_min_largest_block = 31744,
  checksum = 1446
}
```

这与同期串口日志的输出**逐项一致**，可作为交叉验证手段。

常用 GDB 命令：

```gdb
print s_blackbox                  # 整个结构体
print s_blackbox.boot_count       # 单个字段
print *diag_blackbox_get()        # 走接口读
info threads                      # 任务列表（需 freertos_gdb 扩展方可用其增强命令）
thread 2                          # 切到指定任务
bt                                # 栈回溯
```

---

## 7. 已知告警（均无害）

| 告警 | 影响 | 说明 |
|---|---|---|
| `python extension "freertos_gdb" not found.` | 仅影响 GDB 内 **FreeRTOS 专用命令**（如增强版任务列表） | 缺 `esp-idf-gdb-extension` 包。**断点/回溯/变量均不受影响**。OpenOCD 侧的 RTOS 感知仍正常（会打印 FreeRTOS 版本） |
| `could not convert 'main' from the host encoding (CP1252) to UTF-32.` | 无 | GDB 16.3 在中文 Windows 上的已知编码告警，`app_main` 仍被正确识别 |
| `warning: Overlapping regions in memory map: ignoring` | 无 | 内存映射重叠提示，IDF 常规现象 |

---

## 7.5 用 JTAG 验证看门狗子系统（2026-09-20 新增）

阶段 2 落地后（业务任务订阅 TWDT + L3 心跳闸门 + `PANIC` 开启），
可**在线**直读看门狗子系统状态，与串口日志做**独立交叉验证**：

```
(gdb) print s_subscribed          # twdt.c：已订阅任务数，应为 3
(gdb) print s_twdt_isr_fired      # twdt.c：ISR 置位的 IRAM 标志，应为 false
(gdb) print s_last_ok_us          # heartbeat.c：各源最后一次成功产出的时间戳
(gdb) print s_count               # heartbeat.c：各源累计成功产出次数
(gdb) print s_stalled             # heartbeat.c：各源当前停滞标志，应全 false
(gdb) print s_blackbox            # diag.c：TWDT超时计数（历史累计，见下）
```

> ⚠️ **读 `s_blackbox` 的纪律**：`twdt_timeout_count` 是 **RTC_NOINIT 持久累计值**，
> 跨断电/烧录保留，**不是本次运行的值**。判读方式为「**看是否增长**」而非「看绝对值」。
> 本项目该值为 **59**（历史遗留：早先 `esp_task_wdt_add_user` 实验的 9 次误报 + 更早调试），
> 8 h soak 期间**零增长** —— 这是"看门狗未误报"的最强反证之一。
> 另注意 GDB attach 时若刚做过 `monitor reset run`，**读数可能全零**（见技能记录的陷阱）。

> **调试期不碰串口**（§1 铁律）：JTAG 在线读与串口采集**不可并行**。
> 8 h soak 是串口路径，全程未开 GDB；两者是**互补的独立证据链**，不是同时进行的。

---

## 8. 排障速查

| 现象 | 原因 | 处理 |
|---|---|---|
| `add-symbol-file ... No such file or directory`，路径粘连成 `esp_romesp32s3...` | `ESP_ROM_ELF_DIR` 缺尾斜杠 / 指向了 `components/esp_rom` | 见 §2.2，改值后**必须** `reconfigure` |
| `FileNotFoundError: [WinError 2]` | GDB 不在 `PATH` | 见 §2.3 |
| `python_env\... doesn't exist` | `IDF_PYTHON_ENV_PATH` 指错（如指向不存在/已过期的版本目录） | 见 §2.1 辨析；当前为 `C:\Espressif\tools\python\v6.1\venv` |
| `auto_probe failed` | 首次连接偶发 | 重试一次即可（本机实测未遇到） |
| 调试中途复位、GDB 断线 | 有进程打开了 COM3 | 关闭串口工具/`_monitor.py`，见 §1 铁律 |
| `Error: The specified debug interface was not found` | `MI_02` 驱动被改 | 恢复为 WinUSB（本机原生即是，不需 Zadig） |
| 断点位置/行号错乱 | 本地 ELF 与在跑的固件不一致 | 见 §4.1，比对 SHA256 |
| OpenOCD 起不来、端口被占 | 上一次 OpenOCD 未退出 | 结束残留进程，确认 3333/4444 空闲 |
| 设备管理器出现「未知 USB 设备(设备描述符请求失败)」、`VID_0000&PID_0002` | **USB 线缆差分线（D-/D+）虚接或断线**（2026-09-29 实测：D- 信号不稳定） | 换线，见 §8.1 |

### 8.1 物理层：先排除线缆（软件排障前必做）

上表其余条目都是软件层，唯独这条是硬件层，**必须最先排除**——否则会在驱动、配置上白查一轮。

**判据（三选一命中即高度怀疑线缆）**

1. 设备管理器出现 `VID_0000&PID_0002`，状态 `CM_PROB_FAILED_POST_START`，名称「未知 USB 设备(设备描述符请求失败)」；
2. PnP 里 `VID_303A&PID_1001` 的实例**全部**是 `CM_PROB_PHANTOM`（曾在位、现在不在），而设备明明插着；
3. OpenOCD 报 `esp_usb_jtag: could not find or open device!`，但驱动确认是 WinUSB。

> 用这条命令查状态，区分"没插"和"插了但枚举失败"：
> ```powershell
> Get-PnpDevice | Where-Object { $_.InstanceId -match '303A' } |
>   Select-Object FriendlyName, Status, InstanceId
> # Status=Unknown + CM_PROB_PHANTOM → 不在位；若旁边另有 VID_0000&PID_0002 的 Error 设备 → 线的问题
> ```

**机理**：ESP32-S3 内置 USB 是**全速（FS，12 Mbps）**，数据靠 D+/D- 差分对传输，主机靠 D+ 上拉识别速度。D- 虚接或断裂时，差分信号退化为单端，接收端无法正确判决，描述符请求的 CRC 校验失败 → 主机拿不到 VID/PID，只能填占位值 `0000/0002`。

**🔴 换线后别急着收工：能枚举 ≠ JTAG 可用**

枚举只交换几个控制传输包（短、慢、有重试）；JTAG 走的是**持续 bulk 传输**，对信号完整性敏感得多。接触不良的线常表现为"COM3 出来了，但 OpenOCD 连上就掉、扫描链错乱、GDB 读写超时"。

**换线后按三步验收**

```powershell
# ① 三个接口都在位、无黄色叹号（COM3 / Composite / USB JTAG debug unit）
Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match '303A' } |
  Select-Object FriendlyName, Status

# ② OpenOCD 能枚举到 TAP（本机历史值 0x120034e5）
openocd -f board/esp32s3-builtin.cfg -c "init; exit"

# ③ 稳定性：连上后跑几分钟 GDB，观察是否掉线（见 §4.2）
```

**选线建议**：尽量短、带屏蔽层、确认四芯全通（重点量 D-）。只通电源和 D+ 的线会表现出"设备有电、枚举一半"这类迷惑症状。

**实测样例（2026-09-30，换线后三步全通过）**

```text
① 三个接口 Status=OK：COM3(usbser) / Composite(usbccgp) / USB JTAG debug unit(WinUSB)
   VID_0000&PID_0002 错误设备已消失

② Info : esp_usb_jtag: Device found. Base speed 40000KHz
   Info : JTAG tap: esp32s3.tap0 tap/device found: 0x120034e5 (mfg: 0x272 (Tensilica), part: 0x2003, ver: 0x1)
   Info : JTAG tap: esp32s3.tap1 tap/device found: 0x120034e5
   Info : [esp32s3.cpu0/cpu1] Examination succeed

③ 保持链路 ~50 s、三次 scan_chain，IdCode 恒为 0x120034e5 且 Expected 一致，
   零 JTAG error / usb read failed / reconnect；targets 显示 cpu0/cpu1 均 running
```

⚠️ **连接会复位一次芯片**：首次访问 JTAG 时 OpenOCD 会打印
`Debug controller was reset.` / `Core was reset.`——这是 ESP32-S3 examine 阶段的正常行为。
**后果是应用会重启一遍**，想抓"运行中的现场"时必须先连好再等它跑起来，别指望 attach 到既有状态。

> 附：JTAG 一旦连上，即反证 eFuse 的 `DIS_USB_JTAG` 未熔断（熔了就连不上），
> 无需再跑 `espefuse.py summary`（那个走串口，会额外复位一次）。

### 8.2 驱动重装无效的情形：先看绑定，再看线缆（2026-11-10 实测）

**日志位置先别找错**：`C:\Users\Administrator\AppData\Local\eim\logs\eim.log` 是
2026-10-20 安装 IDF 6.1 的源码树遍历日志，里面没有驱动安装记录；驱动记录在
**`eim_gui.log`**。成功原文：`2026-08-03 19:36:30 INFO - Driver installed successfully:
ESP32 USB JTAG Driver`；2026-11-10 22:43–22:50 四次点击都只回
`Driver is already installed: ESP32 USB JTAG Driver`（**跳过，未重新绑定**）。

EIM 用的官方包（本机唯一版本、无更新版）：
`https://dl.espressif.com/dl/idf-driver/idf-driver-esp32-usb-jtag-2021-07-15.zip`
（5 446 239 B，SHA256 `84e741db…`），解压出 `USB_JTAG_debug_unit.inf/.cat`，
匹配 `USB\VID_303A&PID_1001&MI_02`；系统驱动库中为 **`oem86.inf`**，
签名者 `Espressif Systems (Shanghai) Co., Ltd.`、Provider `libwdi`、版本 `6.1.7600.16386`。

**判据：驱动绑定本来就是对的，重装解决不了离线**

| 节点 | Service / Provider | HasProblem |
|---|---|---|
| `MI_00` CDC 串口 | `usbser` / Microsoft | False |
| 复合设备 `…\1C:DB:D4:99:5B:F8` | `usbccgp` / Microsoft | False |
| `MI_02` JTAG unit | `WinUSB` / libwdi（`oem86.inf`） | False |

**换线前（当日早些时候）**：三条 `303A` 节点 `Status=Unknown`（历史/离线），另有
`USB\VID_0000&PID_0002\…&2` **ProblemCode=43**（设备描述符请求失败），
且挂在与复合设备同一 `USB\ROOT_HUB30` 下 ⇒ 命中 §8.1 的线缆判据。
`pnputil /add-driver <INF> /install` 只回「包已存在于驱动库 → oem86.inf」，
OpenOCD 复测仍 `esp_usb_jtag: could not find or open device!`（RC=1）。

🔴 **结论**：`MI_02` 绑定 WinUSB 且 `HasProblem=False` 时，
**不要再重装驱动**，直接按 §8.1 换数据线、插芯片原生 USB 口（D−=GPIO19 / D+=GPIO20）、
断电重启板子。驱动安装无法修复物理层描述符失败。

✅ **换线后验证通过（2026-11-10 23:16，用户已换线）**：三条 `303A` 节点全
`Status=OK`（`MI_02` = WinUSB / ProblemCode=0，COM3 回归）；OpenOCD
`board/esp32s3-builtin.cfg` 找到两个 TAP `0x120034e5`、`cpu0/cpu1 Examination succeed`；
`mdw` 读到 eFuse 原始值 `0x60007044=0xd4995bf8` / `0x60007048=0x00001cdb`
⇒ MAC `1c:db:d4:99:5b:f8`。**驱动零改动即恢复，反证根因在线缆、不在驱动**。

🔴 **安全边界**：设备级重绑与 `pnputil /scan-devices` 需**管理员权限**（当前
Agent 会话非管理员，RC=5 被拒）。**禁用/重置 USB 集线器、删除驱动包、
改注册表、动系统服务一律不做**（硬件安全禁令第 0 条，锚定行为本身）。
需要重绑时，由用户本人在提权 PowerShell 里运行
`.workbuddy/tmp/jtag_driver/reinstall_jtag_driver.ps1`（只做 `add-driver /install`
+ `/scan-devices` + 只读快照 + OpenOCD 复测，不删任何东西）。

### 8.3 OpenOCD 批处理读寄存器：`-c` 必须逐条拆开（2026-11-10 实测）

🔴 **同一个 `-c` 里用分号串命令会让 `mdw` 静默不输出**：`halt` 是异步的，
后续 `mdw` 在 target 未就绪时执行，OpenOCD 既不报错也不打印结果，
`rc=0`、只拿到 0/2 个寄存器 —— 极易被误判成「JTAG 通道不可用」。

| 写法 | 结果 |
|---|---|
| `-c "init; halt; mdw 0x60007044; mdw 0x60007048; resume; exit"` | ❌ 无任何 mdw 输出 |
| `-c "init" -c "halt" -c "mdw 0x60007044" -c "mdw 0x60007048" -c "resume" -c "shutdown"` | ✅ 两行寄存器值 |

末尾用 `shutdown`（`exit` 在 0.12 已废弃并触发 DEPRECATED 警告）。
该契约已固化进 `tools/port_resolve.py` 的 `JTAG_CMDS` 与 `--selftest` 回归用例。

---

## 9. 完整流程速览

```powershell
# ── 终端 1：OpenOCD（保持运行）──
& "C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260304\openocd-esp32\bin\openocd.exe" `
  -s "C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260304\openocd-esp32\share\openocd\scripts" `
  -f board/esp32s3-builtin.cfg

# ── 终端 2：GDB ──
$env:IDF_PATH            = "E:\esp\.espressif\v6.1\esp-idf"
$env:IDF_TOOLS_PATH      = "C:\Espressif\tools"
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\tools\python\v6.1\venv"   # 与 IDF 版本为两套独立编号，见 §2.1
$env:ESP_IDF_VERSION     = "6.1"
$env:ESP_ROM_ELF_DIR     = "C:\Espressif\tools\esp-rom-elfs\20241011\"
$env:PATH = "C:\Espressif\tools\xtensa-esp-elf-gdb\16.3_20250913\xtensa-esp-elf-gdb\bin;" + `
           "C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin;" + $env:PATH

& "C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe" `
  "$env:IDF_PATH\tools\idf.py" -p COM3 gdb --gdbinit _gdb_test.gdb
```

> 若需先把上面的环境变量固化，可写成 `_env.ps1` 并在两个终端各自 `& .\_env.ps1` 导入。

---

## 附：文档验证记录

- 验证日期：2026-09-19（初版）/ **2026-09-20（新增 §7.5 看门狗子系统在线验证）**
- 硬件：ESP32-S3R16N8（16 MB Flash + 8 MB Octal PSRAM）
- ESP-IDF：v6.0.3 / target `esp32s3`
- 固件 ELF SHA256：`531f01030795ed3463eb3408282503127aa74f8acd7bb172f1fb51a17ba6d11c`
  （§7.5 对应固件为 `473ca2719...`，即阶段 2 完成后的版本）
- 结果：**全链路通过**，`EXITCODE=0`，硬件断点命中、行号正确、变量与黑匣子可读

> **与阶段 2 的衔接**：本指南提供的在线调试能力，是阶段 2(c) 开启 `PANIC` 后
> **验证证据链仍然可用**的关键手段之一（另一条是 `esp_reset_reason()` 存黑匣子）。
> 源码级依据：`task_wdt.c` 的 `task_wdt_isr()` 中
> `esp_task_wdt_isr_user_handler()` **在** `task_wdt_timeout_handling(cpus_fail, panic)` **之前**调用
> ⇒ 即使 panic 触发 abort，IRAM 标志位也一定已置上，GDB 事后仍能读到现场。

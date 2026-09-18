# ESP32 AI Loop MCP 接入记录（第十二轮 · 2026-09-18）

## 1. 结论速览
| 项 | 值 |
| --- | --- |
| Server | `cmd0s/esp32-ai-loop-mcp-server` v0.1.0（FastMCP 4.0.5，stdio） |
| 安装 | `uv tool install --from git+…@bc75616`（**PyPI 上没有该包**，simple 索引 404） |
| 可执行 | `C:\Users\Administrator\.local\bin\esp32-ai-loop-mcp-server.exe` |
| 启动器 | 项目根 `run_esp32_ai_loop_mcp.cmd`（注入 IDF 环境后用 `-C` 指定工程） |
| Cline 配置 | `%APPDATA%\Code\User\globalStorage\hybridtalentcomputing.cline-chinese\settings\cline_chinese_mcp_settings.json` |
| 日志 | `E:\esp32S3_TFT2.8_project\logs\serial.log`（`.gitignore` 的 `*.log` 已覆盖） |

## 2. 安装（实测命令）
```powershell
# 首次直连 files.pythonhosted.org 会超时（本机走代理 127.0.0.1:3067）⇒ 用国内镜像
$env:UV_DEFAULT_INDEX='https://pypi.tuna.tsinghua.edu.cn/simple'
uv tool install --from "git+https://github.com/cmd0s/esp32-ai-loop-mcp-server@bc756162f52c2050bbb1ab82dc0b51735cc21bf2" --python 3.12 esp32-ai-loop-mcp-server
uv tool list     # -> esp32-ai-loop-mcp-server v0.1.0
```

## 3. 启动器 `run_esp32_ai_loop_mcp.cmd`
```bat
@echo off
setlocal
set "IDF_PATH=E:\esp\.espressif\v6.0.3\esp-idf"
set "IDF_TOOLS_PATH=C:\Espressif\tools"
set "IDF_PYTHON_ENV_PATH=C:\Espressif\tools\python\v6.0.1\venv"
set "ESP_IDF_VERSION=6.0.3"
call "%IDF_PATH%\export.bat" 1>nul
"%USERPROFILE%\.local\bin\esp32-ai-loop-mcp-server.exe" -C "E:\esp32S3_TFT2.8_project" %*
```
为什么必须这样写（全部实测）：
1. server 用 `shutil.which("idf.py")` 找 IDF，**不会**自己激活环境；Cline 进程里 `IDF_PATH` 为空且 `idf.py` 不在 PATH。
2. `idf.py.exe` 来自 `C:\Espressif\tools\tools\idf-exe\1.0.3\`（由 `export.bat` 加进 PATH），venv 的 `Scripts` 里没有它。
3. **`ESP_IDF_VERSION` 必须显式设置**：不设时 `idf_component_manager/idf_extensions.py:385` 崩
   `TypeError: expected string or bytes-like object, got 'NoneType'`。
4. stdout 必须干净（MCP 用 stdout 传 JSON-RPC）⇒ `call export.bat 1>nul`；export.bat 的提示本身走 stderr，保留用于诊断。
5. `-C` 用绝对路径（默认 `.` 取决于 server 进程 cwd）。

## 4. Cline 配置片段（`cline_chinese_mcp_settings.json`）
```json
"esp32-ai-loop": {
  "command": "cmd.exe",
  "args": ["/d", "/c", "E:\\esp32S3_TFT2.8_project\\run_esp32_ai_loop_mcp.cmd"],
  "cwd": "E:/esp32S3_TFT2.8_project",
  "disabled": false,
  "autoApprove": ["list_ports","build","start_monitor","close_monitor","monitor_status","tail_log","grep_log"],
  "timeout": 600
}
```
- `flash` / `reset` / `clean` / `set_target` **未**自动批准（会真实改变硬件/build 配置）。
- 原有 `esp-idf`（IDF 自带 `idf.py mcp-server`）指向不存在的 `E:/esp/.espressif/v6.0.1/esp-idf` ⇒ 已 `disabled: true`（条目保留）。
- 备份：同目录 `cline_chinese_mcp_settings.json.bak`。改完要在 Cline 的 MCP 面板 **Restart** 才生效。

## 5. 工具清单（`tools/list` 实测）
| 工具 | 参数 | 备注 |
| --- | --- | --- |
| `list_ports` | — | 返回 ports + `autodetect`（COM3 / VID 0x303A / `is_known_esp:true`） |
| `start_monitor` | `port, baud, log_path, truncate, reset_on_connect` | 常驻线程，RTS 复位后抓启动日志；默认 115200 |
| `close_monitor` | — | 释放 COM3 |
| `monitor_status` | — | running/port/uptime_s/last_error |
| `tail_log` | `lines, log_path` | 尾部若干行 |
| `grep_log` | **`pattern`**, `lines, case_insensitive, last_n_only, log_path` | 正则匹配，返回 matches |
| `build` | — | `idf.py build`，返回 returncode/stdout/stderr/ok |
| `flash` | `port, target` | **自动让 monitor 释放并回收 COM3** |
| `clean` | — | |
| `set_target` | **`target`** | 会改 sdkconfig，慎用 |
| `reset` | `port` | RTS 脉冲 |

## 6. 联调验证（2026-09-18，全部通过）
用独立 stdio 探针直接发 JSON-RPC（不依赖 Cline UI）：
- `initialize` → `server=esp32-ai-loop`、`protocolVersion 2024-11-05`；`tools/list` → **11 个工具**。
- `list_ports` → `autodetect: COM3`、`is_known_esp: true`（VID 0x303A / PID 0x1001 = USB-Serial/JTAG）。
- `build` → `idf-exe\1.0.3\idf.py.EXE build`、`returncode:0`、bin **0x135060**（= 第十一轮固件）。
- `start_monitor(truncate=true)` → COM3 连接成功，日志落 `logs/serial.log`；`tail_log` / `grep_log` 抓到
  `AHT20 就绪 (status=0x18)`、`引导完成: 2280 ms`。
- `flash`（monitor 运行中）→ 三段 `Hash of data verified` + `Hard resetting via RTS pin... Done`；
  `monitor_status` 仍 `running/connected`、`last_error:null`，并抓到复位后新日志（`23:07:09 引导完成: 2280 ms`）。
- `close_monitor` OK；无残留进程。

## 7. 使用约定 / 坑
1. **COM3 独占**：MCP monitor 常驻时，手动 `idf.py flash`、`python _monitor.py` 会失败 ⇒ 先 `close_monitor`，
   或干脆 build/flash/日志都走 MCP。
2. **MCP 进程重启后 monitor 消失**，需重新 `start_monitor`；`serial.log` 追加保留（`truncate=true` 可清空重抓冷启动）。
3. `start_monitor(reset_on_connect=true)` 会 RTS 脉冲复位，之后 `flash` 自带硬复位 ⇒ 两次启动日志都会进 log。
4. Alpha 软件（0.1.0 / 2 commits），已 pin commit；升级需重跑 `uv tool install --from git+…@<新commit>`。
5. 若 Cline 报 `idf.py not found` ⇒ 检查脚本里的 IDF 三变量 + `ESP_IDF_VERSION` 是否齐全。

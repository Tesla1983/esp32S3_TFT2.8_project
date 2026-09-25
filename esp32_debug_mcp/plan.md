# ⛔ 状态：**设计草案，未立项、未实现（v1.17 明确标注）**

本目录**只有这一份目录结构草图**，没有任何代码；`esp32-debug-mcp/` 这个包
**不存在**于本机、也不在任何依赖里。

> **为什么保留而不是删掉**：它是一个"把 GDB / OpenOCD / esptool / idf.py 封装成
> MCP 工具"的形态设计，作为**技术选项留档**有价值（例如将来真要做多芯片调试面板时，
> 这份分层——`mcp_server`（协议薄层）/ `debug_backend`（硬件交互）/ `database`（芯片
> 静态数据）——可以直接复用）。
>
> **为什么暂不实现（v1.17 结论）**：本项目当前的调试需求已经用**更薄的工具**满足了，
> 再做一层 MCP 只会增加维护面而收益为零 ——
> · 构建/烧录：`.workbuddy/run_idf.py`（唯一受支持的 idf.py 入口）
> · 复位：`.workbuddy/reset_cycles.py`（走 esptool `--before default_reset`，
>   实测 20/20；原因见该文件头与陷阱库第 108 条）
> · 日志：`.workbuddy/soak_capture.py` + `tools/log_query.py` + `tools/soak_check.py`
> · 官方文档问答：`espressif-docs` MCP
> · 在线调试：OpenOCD + GDB 直连（见 `docs/jtag-debugging.md`）
>
> ⚠️ 因此**不要**把下面的目录树当作"已有能力"引用；引用前先看这一行状态。

---

以下为原始设计草案（未实现）：

```
esp32-debug-mcp/
│
├── README.md
├── LICENSE
├── pyproject.toml
├── requirements.txt
│
├── config/                          # 多芯片配置文件
│   ├── esp32.toml
│   └── esp32s3.toml
│
├── database/                        # 按芯片型号组织的静态数据
│   ├── esp32/
│   │   ├── registers.json
│   │   └── peripherals.json
│   └── esp32s3/
│       ├── registers.json
│       └── peripherals.json
│
├── mcp_server/                      # MCP 服务器层（仅处理协议和工具注册）
│   ├── __init__.py
│   ├── main.py                      # MCP 入口（启动服务器）
│   ├── server.py                    # MCP 协议处理（请求/响应封装）
│   │
│   └── tools/                       # 工具定义（薄层，调用 debug_backend）
│       ├── __init__.py
│       ├── debug.py                 # 调试相关工具（断点、内存读取等）
│       ├── flash.py                 # 烧录工具
│       ├── build.py                 # 构建工具
│       └── monitor.py               # 串口监控工具
│
├── debug_backend/                   # 纯调试后端（所有硬件交互与工具调用）
│   ├── __init__.py
│   │
│   ├── gdb/                         # GDB 相关
│   │   ├── __init__.py
│   │   ├── client.py                # GDB 通信（传输层，发送/接收原始数据）
│   │   ├── commands.py              # GDB 命令封装（语义层，返回结构化数据）
│   │   └── parser.py                # GDB 输出解析器
│   │
│   ├── openocd/                     # OpenOCD 相关
│   │   ├── __init__.py
│   │   ├── client.py                # OpenOCD Telnet 通信（传输层）
│   │   ├── launcher.py              # 启动/管理 OpenOCD 进程
│   │   └── commands.py              # OpenOCD 命令封装
│   │
│   ├── espidf/                      # ESP-IDF 工具封装
│   │   ├── __init__.py
│   │   ├── build.py                 # 调用 idf.py build
│   │   ├── flash.py                 # 调用 idf.py flash
│   │   └── panic.py                 # 崩溃解析（Backtrace 解析、寄存器转储）
│   │
│   └── process_utils.py             # 通用子进程管理（启动/终止/超时控制）
│
└── tests/                           # 测试（目录结构与源码镜像）
    ├── __init__.py
    ├── debug_backend/
    │   ├── __init__.py
    │   ├── gdb/
    │   │   ├── __init__.py
    │   │   ├── test_client.py
    │   │   ├── test_commands.py
    │   │   └── test_parser.py
    │   ├── openocd/
    │   │   ├── __init__.py
    │   │   ├── test_client.py
    │   │   ├── test_launcher.py
    │   │   └── test_commands.py
    │   └── espidf/
    │       ├── __init__.py
    │       ├── test_build.py
    │       └── test_panic.py
    └── mcp_server/
        ├── __init__.py
        ├── test_server.py
        └── tools/
            ├── __init__.py
            ├── test_debug.py
            └── test_flash.py
```

（草案结束 — 未实现，见文件头状态说明）

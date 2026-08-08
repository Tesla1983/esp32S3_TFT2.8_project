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
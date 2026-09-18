# ESP32-S3 环境监测 + 2.8" TFT 姿态仪（ESP-IDF v6.0.3）

## 项目概述
- ESP32-S3：240MHz、16MB flash、8MB OCT PSRAM；2.8" ILI9341 TFT(240x320) 姿态仪；板载 WS2812 + WiFi STA + 阿里 NTP（CST-8）。
- 传感器：AHT20 温湿度(I2C 0x38)、BMP280 气压(I2C 0x77)、LSM6DS3 六轴 IMU(SPI2，与屏幕共总线，CS=GPIO7)。
- GUI：LVGL 9.5.0 + esp_lvgl_port 2.9.0；引导页（百分比进度条）→ 淡入姿态仪主界面。
- **第十三轮（2026-09-18，本轮）：未改任何源码，只做 OpenOCD+GDB 调试链路的 P1 最小闭环验证**
  （仓库零改动，脚本/日志在 `%TEMP%\esp_p1\`）；固件仍 = 第十一轮 `0x135060`（运行固件 ELF SHA256 `a74e84e1…` = 本地 ELF）。

## 目录结构（已核实）
- 根：`CMakeLists.txt`、`sdkconfig.defaults`(权威)、`sdkconfig`、`partitionTable.csv`、`dependencies.lock`、
  `_monitor.py`、`run_esp32_ai_loop_mcp.cmd`、`logs/serial.log`、`out_boot*.txt`。
- `components/LSM6DS3/`：自研 SPI 驱动；`managed_components/`：esp-idf-lib__bmp280、__i2cdev、aht20、lvgl、esp_lvgl_port。
- `main/`：main.c(1276)、gui.c(1030)、time_sync.c、lcd.c、lcd_test.c、wifi.c、WS2812_led.c、i2c_scan.c、password.h。
- `AGENT/`：`agents.md`(本文件)、`progress.md`(头部=最新)、`mcp_setup.md`、`gui_plan.md`、`out_*.txt`。

## ESP-IDF 版本 / 构建 / 烧录
- **v6.0.3**；IDF_PATH=`E:\esp\.espressif\v6.0.3\esp-idf`、IDF_TOOLS_PATH=`C:\Espressif\tools`、
  IDF_PYTHON_ENV_PATH=`C:\Espressif\tools\python\v6.0.1\venv`、`ESP_IDF_VERSION=6.0.3`
  （**本机无全局 IDF 环境变量，任何 shell 都必须显式注入这 4 个**）。
- 首选 MCP `build`/`flash`/`start_monitor`/`tail_log`/`grep_log`；手动兜底
  `cmd /c "call %IDF_PATH%\export.bat >nul 2>&1 && cd /d E:\esp32S3_TFT2.8_project && idf.py build"`（cmd 内用 `set "VAR=value"`）。
- 产物 bin `0x135060`；烧录 `idf.py -p COM3 flash`；COM3 = 板载 USB-Serial/JTAG(MI_00)，**同时只能一个进程占用**。
- 串口日志：`python _monitor.py COM3 22 out.txt`（raw 字节、自带 DTR/RTS 复位）；MCP 侧落 `logs/serial.log`。
- 依赖：aht20 ^2.0.0、bmp280 ^1.0.7、led_strip ^3.0.3、esp_lcd_ili9341 ^2.1.0、esp_lvgl_port ^2.9.0、lvgl ^9.5.0。

## 当前配置要点
- flash 16MB/80MHz；PSRAM OCT 80MHz + USE_MALLOC + RODATA + TRY_ALLOCATE_WIFI_LWIP（**rodata 落 PSRAM**）。
- **LVGL 必须 CLIB malloc**（`CONFIG_LV_USE_CLIB_MALLOC=y`）+ `SPIRAM_MALLOC_ALWAYSINTERNAL=4096`，否则 WiFi 静态 buffer 挤爆 → 0x101 → 重启循环。
- SNTP：`LWIP_SNTP_MAX_SERVERS=3`，**去掉** `LWIP_SNTP_STARTUP_DELAY` 及其 MAXIMUM 依赖项（sdkconfig 与 defaults 两处一致）。
- `CONFIG_FREERTOS_HZ=100`：`pdMS_TO_TICKS(5)==0`，5ms 级节奏写 `vTaskDelay(1)`(=10ms)。
- 分区：nvs 24K@0x9000、phy_init 4K@0xf000、factory **4M**@0x10000（无 OTA）。
- LCD：`LCD_PIXEL_CLK_HZ 40MHz`、`LCD_DRAW_BUFF_LINES 40`(=SPI max_transfer_sz，**必须一致**)、MADCTL 三宏 true、240x320、`LCD_PIN_BL=-1`。
- 调试相关：`ESP_DEBUG_OCDAWARE=y`（panic 停住不重启）、`COREDUMP=NONE`、2 硬件断点 + 2 watchpoint、
  `FREERTOS_USE_TRACE_FACILITY` 未开（**不影响 GDB 看任务名**，见"调试链路"节）。

## 当前状态（固件 = 第十一轮 `0x135060`，已烧录实机验证）
- 开关：`APP_LCD_SELF_TEST 0`、`APP_RUN_LVGL_BENCHMARK 0`、`APP_RUN_IMU_GUI 1`、`APP_BOOT_SCREEN 1`。
- 引导页：`gui_init()` 先建引导页 → IMU 半边 55%（校准 45→100）+ WiFi 半边 50% → `app_main` 兼看门狗
  （100ms/拍、floor+3%、MIN 2000/MAX 16000ms）→ `gui_boot_finish()`（清节流键 + FADE_IN 250ms）；回退 `APP_BOOT_SCREEN 0`。
- 时间：`time_sync.c`（TAG `TIME`）SNTP 3 台阿里/国内源；`app_main` 最先 `time_sync_apply_tz()`；
  `wifi_task` 拿 IP 后 `time_sync_start()` + `time_sync_wait(5000)`（失败每 10s 补，≤12 次）。
- AHT20 引导三步：软复位 `0xBA`（查返回值）→ `aht20_wait_ready()`（读 `0x71` 判 `bit3=1 && bit7=0`）→
  `aht20_first_read()`（≤200ms）⇒ 切页第一帧就有温湿度。
- LSM6DS3 首帧偶发 `0x40`：把"读 WHO_AM_I + `lsm6ds3_configure()`"放进同一重试循环（`LSM6DS3_WHO_RETRY=3`、隔 50ms）。
- 任务：wifi(4K,P4,CPU0)、LVGL port(7K,P4)、sensor_display(8K,P3,**CPU1**)、usb_serial_jtag(4K,P2)、app_main 兼引导看门狗。
- 实机（第十二轮 MCP 复验）：`1253ms BMP280` → `1373ms AHT20 0x18` → `1413ms LSM6DS3` → `1923ms 陀螺零偏` → `引导完成: 2280 ms`。

## 调试链路（第十三轮 P1 实测打通，每条结论都有日志证据）
- 工具链：openocd-esp32 `v0.12.0-esp32-20260703` + `xtensa-esp32s3-elf-gdb 17.1` + ROM elf `20260528`；
  **内置 USB-JTAG 的 MI_02 已绑 WinUSB ⇒ 直接 `board/esp32s3-builtin.cfg`，无需 Zadig**；COM3 = MI_00 = 日志口。
- 起法：终端1 `set OPENOCD_COMMANDS=-f board/esp32s3-builtin.cfg -c init -c "reset;halt"` + `idf.py -p COM3 openocd`；
  终端2 `idf.py -p COM3 gdb`。
- **首次 gdb 连接会被拒**（OpenOCD 侧：flasher stub -302 → `auto_probe failed` → `attempted 'gdb' connection rejected`；
  GDB 侧只见 `Remote connection closed`）：加 `-c init -c "reset;halt"` 可一次成功（实测），否则**重试一次**也一定能连上。
- `idf.py gdb --gdbinit <自备文件>` 会**替换** IDF 的 `04_connect`（`debug_ext.py:293`）⇒ 连接序列必须写在自己的文件里。
- 实测能力：`thbreak` 硬件断点 + **行号断点在 flash 可用**；`info threads` 显示任务名/核心（OpenOCD+GDB 侧 `freertos_gdb`
  感知，**不需要** `FREERTOS_USE_TRACE_FACILITY`）；PSRAM 读值 OK（如 `dev_handle=0x3c1173d8`）；detach 后 OpenOCD 复位两核并运行。
- 断言习惯：接 GDB 前先比对 app 日志里的 `ELF file SHA256` 与本地 ELF 实算值（不一致则断点/行号不可信）。

## 核心规则 / 已知坑
1. 改源码只用编辑工具或 `[IO.File]::ReadAllText/WriteAllText(...,UTF8)`；引用位置用符号名不用行号；全项目 CRLF、无 BOM。
2. LVGL 9.5：`lv_color_t` 无 `.full`（用 `lv_color_to_u16()`）；切页用 `lv_screen_load*()`；内置 sprintf 无 `%f`；`lv_line` 点数组必须 static。
3. 显示所有权互斥：`lcd_test_*` 与 LVGL 共用 panel IO 回调，`gui_init()` 接管后不能再跑自检。
4. esptool 写入固定 dio ≠ QIO 未生效（运行模式由 ROM/efuse + bootloader `qio_mode` 决定）；PPA 在 S3 是死配置。
5. app >1MB 必须用 4MB factory 分区；`main/i2c_scan.c` 在 `SRCS` 里但**无调用**（旧文档写"未编译"有误）。
6. 无中文字库（界面必须 ASCII）、无触摸屏、yaw 无磁力计（漂移靠零偏校准压制）。
7. 表盘/角度：LVGL 0°=3 点钟、顺时针为正；ADI 表盘 0° 自定在 12 点钟、canvas 自绘（`heap_caps_malloc(45000, MALLOC_CAP_SPIRAM)`）。
8. 只改界面时不动 sdkconfig 性能项（PA 缓冲、`LV_DRAW_*`、direct_mode 按要求推迟）。
9. `gui_add_label()` 的颜色必须来自 `color` 形参（曾写死绿色 ⇒ 13 个调用点颜色被静默忽略）。
10. AHT20 无低功耗模式：省电靠少触发（5s，占空比 ~2%）+ 不阻塞，轮询未完成**静默**返回 `ESP_ERR_NOT_FINISHED`；
    BMP280 用 `FORCED`（勿 NORMAL 自转）；**引导初始化只开机跑一次**，勿搬进主循环。
11. 引导页：进度统一走 `boot_report()`（`APP_BOOT_SCREEN 0` 时展开为空语句）；`gui_boot_progress()` 自带节流 +
    `lvgl_port_lock(100)`；切页前必须清全部节流键（`gui_invalidate_caches()`）。
12. MCP 约定：build/flash/日志优先走 MCP（`flash` 内部已让 monitor 让位）；手动 `idf.py`/`_monitor.py` 与常驻 monitor **抢 COM3** ⇒ 先 `close_monitor`。
13. **调试期别开串口**：pyserial/MCP 打开 COM3 会立刻触发 `rst:0x15 (USB_UART_CHIP_RESET)`（DTR/RTS 断言）⇒ 打断调试会话；先开串口再接 GDB。
14. **别指望 OpenOCD 关看门狗**：ESP 相关 cfg 里**无任何 wdt 处理**（只有 `esp halted_event_handler`）；halt 期 WDT 行为待实测（P5）。
15. **Xtensa 函数入口处 `info args` 不可靠**（实测 `usStackDepth=0`、`pcName=0x4000 ""` 都是未就位值）；读参数用 `$a2..$a7` 或先 stepi；
    断点优先选"行锚点"或带条件（`thbreak xTaskCreatePinnedToCore` 首个命中来自 `esp_ipc_init()`，不是 app_main）。
16. **I2C 双速率（待验证可疑点）**：`bmp280.c` 用 `I2C_FREQ_HZ=1000000`、AHT20 用 100000 Hz，而 `i2cdev.c` 按设备设
    `scl_speed_hz` ⇒ 同一总线混跑（GDB 实测 `0xf4240`）；LSM6DS3 走 SPI2（与 LCD 共总线），**与 I2C 无关**。

## 待办（按优先级）
1. **断点工程化落地（待用户拍板方案①/②）**：`debug/` 资产（connect、gen_bp.py、bp_*.gdb、run_debug.cmd）+ `main.c` 纯注释锚点，
   并写入本轮 3 条修正（首次连接重试 / `-c "reset;halt"`、开 COM3 即复位、`info args` 陷阱）。
2. **P2–P5**：多断点/条件断点上限压测 → 并发验证（GDB 会话 + COM3 日志）→ 错误分支复现（AHT20/BMP280/LSM6DS3 失败路径、
   WiFi `reason=15` 掉线、`-127 dBm` 无效 RSSI）→ panic 演练（`ESP_DEBUG_OCDAWARE` + halt 期 WDT 行为）。
3. **修 A4**：启动日志 `PSRAM: 总容量=8388608 B, 可用=8388608 B` 两值相同 ⇒ "可用"实为总容量（改取值或改文案）。
4. 目视确认：引导页进度/文案、250ms 淡入切页、状态栏 `IMU 20Hz HH:MM` 与气压卡 `MM:SS`。
5. MCP 收尾（第十二轮遗留）：Cline 面板 Restart 后再观察；决定 `flash` 是否 autoApprove、删除失效 `esp-idf` 条目。
6. v2：LSM6DS3 FIFO + GPIO46 INT1（`lsm6ds3_fifo()` 已注释保留，限 burst ≤10 帧）；静止检测 + yaw 自动复零、Madgwick/Mahony。
7. 低功耗阶段 2（待确认）：Wi-Fi PS + `CONFIG_PM_ENABLE` + `esp_pm_configure(light_sleep_enable=false)`（light sleep 断 USB-JTAG，不做）。
8. 可选：中文字库子集；`sdkconfig.defaults` 过期注释清理；`idf_component.yml` 里 `espressif/aht20`（代码用手写 raw 封装）可删。

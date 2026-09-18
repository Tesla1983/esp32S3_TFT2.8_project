# ESP32-S3 环境监测 + 2.8" TFT 姿态仪（ESP-IDF v6.0.3）

## 项目概述
- ESP32-S3：240MHz、16MB flash、8MB OCT PSRAM；2.8" ILI9341 TFT(240x320) 姿态仪；WS2812 + WiFi STA + 阿里 NTP（CST-8）。
- 传感器：AHT20 温湿度(I2C 0x38)、BMP280 气压(I2C 0x77)、LSM6DS3 六轴 IMU(SPI2，与屏幕共总线，CS=GPIO7)。
- GUI：LVGL 9.5.0 + esp_lvgl_port 2.9.0；引导页（进度条 + 18pt 中文日志行）→ 淡入姿态仪主界面。
- **本轮（第十八轮，2026-09-19）：陀螺仪零偏校准从 `main/main.c` 下沉到 LSM6DS3 驱动**，
  `main.c` 不再持有 `gyro_bias[3]`、不再硬编码 `8.75e-3f`/`0.061e-3f`；固件 `0x1677e0`（1472480 B），实机验证通过。

## 目录结构（已核实）
- 根：`CMakeLists.txt`、`sdkconfig.defaults`(权威)、`sdkconfig`、`partitionTable.csv`、`dependencies.lock`、
  `_monitor.py`、`logs/serial.log`、`out_boot*.txt`、`tools/make_boot_font.py`、`tools/check_boot_log_width.py`。
- `components/LSM6DS3/`：自研 SPI 驱动（lsm6ds3.c 968 / lsm6ds3.h 432 / lsm6ds3_internal.h 23 / lsm6ds3_reg.h 268 行）。
- `managed_components/`：bmp280、i2cdev、aht20、lvgl、esp_lvgl_port。
- `main/`：main.c(1407)、gui.c(1158)、gui.h(130)、time_sync.c、lcd.c、lcd_test.c、wifi.c、WS2812_led.c、i2c_scan.c、password.h。
- `AGENT/`：`agents.md`(本文件)、`progress.md`(头部=最新)、`mcp_setup.md`、`gui_plan.md`。
- `debug/`：`verify_clean_boot.cmd`（12s 串口抓取 + `rst:0x3`/`app_main` 断言，改动后必跑）、`connect.gdb`、`run_debug.cmd`、`env.cmd`。

## ESP-IDF 版本 / 构建 / 烧录
- **v6.0.3**；本机无全局 IDF 环境变量，shell 必须显式注入：`IDF_PATH=E:\esp\.espressif\v6.0.3\esp-idf`、
  `IDF_TOOLS_PATH=C:\Espressif\tools`、`IDF_PYTHON_ENV_PATH=C:\Espressif\tools\python\v6.0.1\venv`、`ESP_IDF_VERSION=6.0.3`。
  （当前工作 shell 里 `idf.py --version` 能直接出版本号，说明已注入。）
- 构建 `idf.py build`；烧录 `idf.py -p COM3 flash`；串口日志 `python _monitor.py COM3 12 out.log`。
- COM3 = 板载 USB-Serial/JTAG(MI_00)，**同时只能一个进程占用**；`debug\verify_clean_boot.cmd` 内部走 `_monitor.py`。
- 依赖：aht20 ^2.0.0、bmp280 ^1.0.7、led_strip ^3.0.3、esp_lcd_ili9341 ^2.1.0、esp_lvgl_port ^2.9.0、lvgl ^9.5.0。

## 当前配置要点
- flash 16MB/80MHz；PSRAM OCT 80MHz + USE_MALLOC + RODATA + TRY_ALLOCATE_WIFI_LWIP（rodata 落 PSRAM）。
- **LVGL 必须 CLIB malloc**（`CONFIG_LV_USE_CLIB_MALLOC=y`）+ `SPIRAM_MALLOC_ALWAYSINTERNAL=4096`。
- SNTP：`LWIP_SNTP_MAX_SERVERS=3`，去掉 `LWIP_SNTP_STARTUP_DELAY` 及其 MAXIMUM 依赖项。
- `CONFIG_FREERTOS_HZ=100`：`pdMS_TO_TICKS(5)==0`，5ms 级节奏写 `vTaskDelay(1)`(=10ms)。
- 分区：nvs 24K@0x9000、phy_init 4K@0xf000、factory **4M**@0x10000（无 OTA）。
- LCD：`LCD_PIXEL_CLK_HZ 40MHz`、`LCD_DRAW_BUFF_LINES 40`(=SPI max_transfer_sz，必须一致)、MADCTL 三宏 true、240x320、`LCD_PIN_BL=-1`。
- 调试：`ESP_DEBUG_OCDAWARE=y`（panic 停住不重启）、`COREDUMP=NONE`、2 硬件断点 + 2 watchpoint。

## LSM6DS3 驱动 API（本轮新增"陀螺仪零偏校准"一节）
- 换算：`lsm6ds3_accel_from_raw()`(→g)、`lsm6ds3_gyro_from_raw()`(→dps、**不扣零偏**)；灵敏度自动跟随量程
  （`dev->accel_mg_per_lsb` / `dev->gyro_mdps_per_lsb`；默认 ±2g / ±245dps 与 `lsm6ds3_configure()` 对应）。
- 校准：`lsm6ds3_gyro_calib_defaults()` + `lsm6ds3_calibrate_gyro(dev,cfg,out)`（预热 200ms → 30 样本@10ms → 均值 →
  单轴 3 dps 限幅）。失败码：`ESP_ERR_TIMEOUT`(有效样本≤半数) / `ESP_ERR_INVALID_STATE`(超限=校准时被移动)。
- 零偏：`lsm6ds3_gyro_bias_set()/get()`、`lsm6ds3_gyro_is_calibrated()`、`lsm6ds3_gyro_apply_bias()`、
  `lsm6ds3_read_gyro_calibrated()`；零偏以 **dps** 存 `dev->gyro_bias_dps[3]`（换量程仍有效），`calloc` 初始化 ⇒ 默认未校准。
- 驱动内**不打日志**：进度通过 `cfg->progress(pct, ctx)` 回调（只在百分比变化时回调）；`main.c` 用
  `gyro_calib_progress()` 把 0..100 桥接成 IMU 环节 55%..100% 的 `boot_report()`。
- 主循环取数路径：`lsm6ds3_read_all()`（1 次事务读温度+陀螺+加速度）→ `from_raw` → `gyro_apply_bias`。
  不要改成 `lsm6ds3_read_gyro_calibrated()`：那是"再读一次 SPI"的等价版本，会多一次事务与 LCD 抢总线。

## 当前状态（固件 `0x1677e0`，已烧录实机验证）
- 开关：`APP_LCD_SELF_TEST 0`、`APP_RUN_LVGL_BENCHMARK 0`、`APP_RUN_IMU_GUI 1`、`APP_BOOT_SCREEN 1`。
- 引导页：`gui_init()` 建引导页 → IMU 半边 55% 起（校准进度由驱动回调驱动）+ WiFi 半边 50% → `app_main` 兼看门狗
  （100ms/拍、floor+3%、MIN 2000/MAX 16000ms）→ `gui_boot_finish()`（清节流键 + FADE_IN 250ms）。
- 时间：`time_sync.c`（TAG `TIME`）SNTP 3 源；`app_main` 最先 `time_sync_apply_tz()`，拿 IP 后 `time_sync_start()`。
- 中文引导日志：18pt 黑体点阵（`tools/make_boot_font.py` 生成，`tools/check_boot_log_width.py` 保证 ≤236px，
  当前最宽 234.3px = "AHT20温湿度传感器就绪！"）；**改 `main` 里中文文案必须重跑这两个脚本**。
- 任务：wifi(4K,P4,CPU0)、LVGL port(7K,P4)、sensor_display(8K,P3,CPU1)、usb_serial_jtag(4K,P2)、app_main 兼引导看门狗。
- 本轮实测链路：`1390ms BMP280` → `1590ms AHT20(0x18)` → `1620ms LSM6DS3(0x69)` →
  `2200ms 陀螺零偏 X 2.01 Y -1.58 Z -0.93 dps (n=30)` + `BOOT: 陀螺仪零偏校准完成！ ✅` → `3000ms WiFi+NTP` →
  `3570ms 系统初始化完成` → `3820ms 引导完成: 2340ms`；IMU 稳定 20Hz，静置 10s yaw 漂移仅 ~1.2°（零偏已扣）。

## 调试链路（第十三轮打通，仍可用）
- 工具链：openocd-esp32 `v0.12.0-esp32-20260703` + `xtensa-esp32s3-elf-gdb 17.1`；内置 USB-JTAG 的 MI_02 已绑 WinUSB
  ⇒ 直接 `board/esp32s3-builtin.cfg`，无需 Zadig；COM3 = MI_00 = 日志口。
- 起法：终端1 `set OPENOCD_COMMANDS=-f board/esp32s3-builtin.cfg -c init -c "reset;halt"` + `idf.py -p COM3 openocd`；
  终端2 `idf.py -p COM3 gdb`。首次连接可能被拒（`auto_probe failed`），重试一次即可。
- `idf.py gdb --gdbinit <自备文件>` 会**替换** IDF 的 `04_connect` ⇒ 连接序列写在自己文件里。
- 接 GDB 前先比对 app 日志的 `ELF file SHA256` 与本地 ELF 实算值，否则断点/行号不可信。

## 核心规则 / 已知坑
1. 改源码只用编辑工具或 `[IO.File]::ReadAllText/WriteAllText(...,UTF8)`；引用位置用符号名不用行号；全项目 CRLF、无 BOM。
2. LVGL 9.5：`lv_color_t` 无 `.full`（用 `lv_color_to_u16()`）；切页用 `lv_screen_load*()`；内置 sprintf 无 `%f`；`lv_line` 点数组必须 static。
3. 显示所有权互斥：`lcd_test_*` 与 LVGL 共用 panel IO 回调，`gui_init()` 接管后不能再跑自检。
4. esptool 写入固定 dio ≠ QIO 未生效（运行模式由 ROM/efuse + bootloader `qio_mode` 决定）；PPA 在 S3 是死配置。
5. app >1MB 必须用 4MB factory 分区；`main/i2c_scan.c` 在 `SRCS` 里但**无调用**。
6. 无触摸屏；yaw 无磁力计（漂移靠零偏校准压制，仍会随温度慢漂）。
7. 表盘/角度：LVGL 0°=3 点钟、顺时针为正；ADI 表盘 0° 自定在 12 点钟、canvas 自绘（PSRAM 45KB）。
8. 只改界面时不动 sdkconfig 性能项（PA 缓冲、`LV_DRAW_*`、direct_mode 按要求推迟）。
9. `gui_add_label()` 的颜色必须来自 `color` 形参（曾写死绿色 ⇒ 13 个调用点颜色被静默忽略）。
10. AHT20 无低功耗模式：省电靠少触发（5s）+ 不阻塞，轮询未完成**静默**返回 `ESP_ERR_NOT_FINISHED`；
    BMP280 用 `FORCED`（勿 NORMAL 自转）；**引导初始化只开机跑一次**，勿搬进主循环。
11. 引导页：进度统一走 `boot_report()`（`APP_BOOT_SCREEN 0` 时展开为空语句）；`gui_boot_progress()` 自带节流 +
    `lvgl_port_lock(100)`；切页前必须清全部节流键（`gui_invalidate_caches()`）。
12. MCP/手动 `idf.py`、`_monitor.py` 与常驻 monitor **抢 COM3** ⇒ 先 close_monitor。
13. **调试期别开串口**：pyserial 打开 COM3 会触发 `rst:0x15 (USB_UART_CHIP_RESET)` 打断调试会话。
14. Xtensa 函数入口处 `info args` 不可靠（读 `$a2..$a7` 或先 stepi）；断点优先选行锚点/带条件。
15. I2C 双速率：`bmp280.c` 1MHz 与 AHT20 100kHz 混跑同一总线（`i2cdev.c` 按设备设 `scl_speed_hz`）；
    LSM6DS3 走 SPI2（与 LCD 共总线），与 I2C 无关。
16. **任何"毫秒→tick"延时都必须处理 `pdMS_TO_TICKS()` 返回 0 的情况**（退回 1 tick）：100Hz tick 下
    否则会退化成无延时突发读 —— 陀螺读到的全是上电瞬态（实测 ±100 dps，校准必然失败）。
17. 新增驱动 API 后**不要在驱动里打日志/不依赖调用点的 GUI**：用返回值 + 回调表达状态，便于复用与单测。

## 待办（按优先级）
1. 姿态算法升级（Madgwick/Mahony）或加磁力计，进一步压制 yaw 漂移。
2. LSM6DS3 FIFO + INT1（`main.c` 里 `lsm6ds3_fifo()` 已注释保留）作为 v2 采样路径。
3. 温度补偿零偏（陀螺零偏随温度漂移，可复用 `lsm6ds3_frame_t.temperature_raw`）。
4. 调试链路 P5：halt 期间看门狗行为实测。

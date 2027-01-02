# ── 编译期开关：③ EC11 测试屏（2026-11-13 起不再是「输入服务」开关）────────
# 🔴 2026-11-13 架构调整：EC11 采集层 ec11_probe.c 与 LVGL 桥接 ec11_indev.c
#    **无条件常驻**（默认构建也跑），APP_EC11_TEST 只控制「③ 测试屏 +
#    其 SW 切屏入口」。这样任何页面/未来菜单页都能复用同一套输入服务。
# 默认 0 ⇒ 不建 ③ 测试屏、不消费 SW 语义事件队列；输入服务仍照常运行，
#           但焦点组为空 ⇒ 现有固件可见行为不变（红线：不破坏已验证稳定性）。
# 打开：idf.py -DAPP_EC11_TEST=1 build
# 接线：KEY(SW)=GPIO6 / S1(A)=GPIO5 / S2(B)=GPIO15（2026-11-12 用户实测确认，
#    即 A=GPIO5 / B=GPIO15 / SW=GPIO6；GPIO4 让给外接按键模块）。
#    GPIO4 外接按钮在两种构建里都照常初始化，②↔③ 翻页功能保持可用。
#    详见 docs/ec11-屏幕测试与按键入口.md、docs/ec11-常驻输入服务.md。
set(APP_EC11_TEST "0" CACHE STRING
    "编译 ③ EC11 测试屏 + 其 SW 切屏入口（输入服务无条件常驻，不受此开关影响）")

# 诊断开关（默认 0）：上电后自动切到 ③ EC11 测试屏一次，用于「无人按键」
# 时验证 lv_screen_load / 首帧刷新 / 持续刷新链路。正常交付必须保持 0，
# 否则「按下后才进入第三屏」的语义会被破坏。
set(APP_EC11_AUTOSHOW "0" CACHE STRING
    "诊断用：上电自动切到 ③ EC11 测试屏一次（正常保持 0）")

# 2027-01-02 审计响应：CACHE 变量只接受 0/1，并在每次配置显式输出实际生效值，
# 避免「沿用旧缓存」静默产出与预期不符的固件（发布门禁用 tools/check_build_config.py）。
if(NOT APP_EC11_TEST MATCHES "^[01]$")
    message(FATAL_ERROR "APP_EC11_TEST 只能为 0 或 1（实际='${APP_EC11_TEST}'）")
endif()
if(NOT APP_EC11_AUTOSHOW MATCHES "^[01]$")
    message(FATAL_ERROR "APP_EC11_AUTOSHOW 只能为 0 或 1（实际='${APP_EC11_AUTOSHOW}'）")
endif()
message(STATUS "EC11 开关（CMake CACHE）：APP_EC11_TEST=${APP_EC11_TEST} APP_EC11_AUTOSHOW=${APP_EC11_AUTOSHOW}（正式固件：TEST=1/AUTOSHOW=0）")

# ── TP1110-MK20 LoRa / UART1 自检 + ④ 信息屏（2026-11-14）──────────────
# 默认 1（2027-01-01 起正式固件含 LoRa 链路与 Blood 影子旁路；见 docs/blood-shadow-bypass.md S3）：
#   lora_probe.c / gui_lora.c 编译真实任务与④信息屏，UART1(GPIO17/18) 被占用。
# 回退关闭：idf.py -DAPP_LORA_TEST=0 build（空 stub，不占 UART1、不建任务/屏，行为同旧 OFF）。
# 接线：GPIO17(U1TXD)→模块 AT_RXD / GPIO18(U1RXD)←AT_TXD / GPIO16→RST
#       🔴 RST 本轮保持高阻不驱动；VCC 仅 3.3V；先装天线。
#       🔴 两个文件**无条件**进 SRCS、宏**无条件**定义 0/1、
#          esp_driver_uart **无条件**进依赖表：与 EC11 同样的理由
#          （条件 SRCS / 条件 requires 在增量重配时不刷新，见下方注释）。
# 开关定义已上移至根 CMakeLists.txt（project() 之前），供 blood_bridge 组件读取；
# 见根文件 set(APP_LORA_TEST ...)。

# ── M8-1.5 Blood LoRa 接收链影子旁路（2027-01-01，默认 1=正式固件 ON 候选）──
# 2027-01-01 S3 定稿后正式固件默认接入 ON 候选（调度：lora core1/p3 + Executor
# core1/p2 + consumer core1/p1；S2B 2h 长稳通过）。
# 回退 OFF：-DAPP_LORA_SHADOW=0 重编（lora_shadow.c 空 stub、不链接 blood_bridge/
#           libblood.a、无 Blood 符号；OFF 基线 ELF 1bf40ce3…）。
# APP_LORA_SHADOW CACHE 变量已在根 CMakeLists.txt（project() 之前）定义，供 blood_bridge
# 组件与 main 共同读取（避免组件依赖图缓存看不到主组件后设的变量）。
set(APP_LORA_SHADOW_LIBBLOOD "${CMAKE_SOURCE_DIR}/tests/blood/esp32s3_app/blood/libblood.a"
    CACHE FILEPATH "APP_LORA_SHADOW=1 时链接的 Blood 静态库（由 tools/blood/build_esp32s3.py 生成）")
set(APP_LORA_SHADOW_SELFTEST "0" CACHE STRING
    "SELFTEST 测试构建（默认 0，交付必须 0）：1=malformed 帧 + 队列满 dropped 熔断/drain 注入；2/3/4=再强制 field_diff/ok_rej/rej_ok 分歧桶（验证 DIFF 日志与红线熔断）")

# ── MQTT 上报通道（2026-11-26 起默认关闭）──────────────────────────────
# 背景：broker（203.195.211.64:1883）已下线，未关闭时客户端每 60 s 重连一次
# 并打 `esp-tls: Connection reset by peer`，把"串口日志 = 回归基线"这条资产污染了。
# 默认 0 ⇒ mqtt_report.c 里只留 3 个空 stub（与 APP_LORA_TEST 同一手法），
# main.c / diag.c 的调用点零改动；代码本体保留，作为学习材料。
# 独立可运行的教学范例：examples/mqtt_learn/（不在本工程构建范围内）。
set(APP_MQTT_REPORT "0" CACHE STRING
    "编译 MQTT 错误上报通道（默认关闭；需要有 broker 才打开）")

# ── HTTP 只读环境遥测（2027-01-02；默认开启：仅限局域网使用）────────────
# 1 = 手机同 Wi-Fi 浏览器访问 http://<hostname>.local/ 或 http://<设备IP>/ 与
#     GET /api/sensor（mDNS 由锁定的 espressif/mdns 1.14.0 提供；
#     httpd 任务 core0/prio2/4096B，由 wifi_task 在拿到 IP 后幂等启停）。
# 0 = http_telemetry.c 为空编译单元（OFF 构建零 HTTP 遥测符号）。
# 🔴 明文 HTTP 无认证，仅限可信局域网；不可信网络请显式 -DAPP_HTTP_TELEMETRY=0。
set(APP_HTTP_TELEMETRY "1" CACHE STRING
    "编译 HTTP 只读温湿度遥测（默认 1=正式固件开启；0=关闭，零 HTTP 遥测符号）")
if(NOT APP_HTTP_TELEMETRY MATCHES "^[01]$")
    message(FATAL_ERROR "APP_HTTP_TELEMETRY 只能为 0 或 1（实际='${APP_HTTP_TELEMETRY}'）")
endif()
message(STATUS "HTTP 遥测开关：APP_HTTP_TELEMETRY=${APP_HTTP_TELEMETRY}（默认 1，仅限局域网）")

set(APP_SRCS
    "i2c_scan.c" "WS2812_led.c" "wifi.c" "lcd.c" "lcd_test.c"
    "gui_boot_ui.c" "gui_draw.c" "gui.c" "time_sync.c"
    "diag.c" "twdt.c" "heartbeat.c" "ringlog.c" "errlog.c"
    "mqtt_report.c"
    "sensor_drivers.c" "sensor_app.c" "boot_flow.c"
    "http_telemetry.c"
    "main.c"
    # ── EC11 常驻输入服务（2026-11-13）── **无条件**编入，与 APP_EC11_TEST 无关。
    #    ec11_probe.c：10 ms 采集任务 + 快照/事件队列/步数累加器（唯一驱动持有者）
    #    ec11_indev.c：LVGL encoder indev + 空焦点组（GUI 侧唯一出口）
    #    焦点组为空 ⇒ LVGL encoder 处理直接 return ⇒ 现有 UI 零副作用。
    #    2027-01-02 重写为纯 ESP-IDF+C；原 Goose EC11 旁路（goose_ec11 组件 +
    #    goose_ec11_bridge.c + ③ 屏 GOOSE 行）已整体移除，不再使用。
    "ec11_probe.c" "ec11_indev.c"
    # ③ EC11 测试屏：**无条件**编入。文件内部用 #if APP_EC11_TEST 门控，
    # 默认构建下只留 4 个空 stub ⇒ 不建屏、不引 EC11 逻辑、不改变运行行为。
    # 不放到下面的 if(APP_EC11_TEST) 里，是为了避开「条件 SRCS + 缓存依赖图」
    # 那类增量重配不刷新的问题（2026-11-12 已实测踩过一次）。
    "gui_ec11.c"
    # ④ LoRa 信息屏 + UART1 自检：**无条件**编入，文件内部用
    # #if APP_LORA_TEST 门控（OFF 时 8 个空 stub）⇒ 避开条件 SRCS 陷阱。
    # lora_proto：空口应用层帧（SOF/SEQ/CRC16/ACK），纯函数、无全局状态，
    # 与 RA6E2 侧 src/lora/lora_proto.c 逐字节同构（两树刻意复制，改必同步）。
    "lora_probe.c" "gui_lora.c" "lora_proto.c" "lora_shadow.c"
    # LVGL 自定义分配器（CONFIG_LV_USE_CUSTOM_MALLOC=y 时必须提供 5 个 *_core）：
    # 把界面对象全部放 PSRAM，内部堆不再被几百个小块劈碎（2026-11-26 !HEAP 修复）。
    "lvgl_mem_psram.c"
    "fonts/lv_font_boot_cjk_18.c"
    "fonts/lv_font_boot_cjk_26.c"
    "fonts/lv_font_dseg7_69.c"
    "fonts/lv_font_dseg7_26.c"
)

# mqtt 放 PRIV 而非 REQUIRES：mqtt_report.h 不暴露任何 esp_mqtt 类型
# （只有自己的 struct 与 bool），按项目纪律"公开头文件里出现的类型，其
# 来源组件才放 REQUIRES" ⇒ 私有即可。
# esp_app_format：只为 mqtt_report.c 里的 esp_app_get_description()
# （上线通告里带固件身份，便于远程确认"跑的是哪一版"）。
# 只在 .c 里用到 ⇒ 私有依赖。漏了它的症状是
# `fatal error: esp_app_desc.h: No such file`。
set(APP_PRIV_REQUIRES
    lvgl esp_lvgl_port LSM6DS3 gyro_tempcal imu_source
    button_ctl esp_driver_gpio
    mqtt
    esp_app_format
    bmp280 i2cdev
    esp_lcd esp_driver_spi
    # UART1 自检用 driver/uart.h；组件无条件列入，OFF 构建只是多一条
    # （已被 UART0 console 使用、本来就会链接的）依赖，无额外体积。
    esp_driver_uart
    esp_event esp_netif esp_wifi nvs_flash esp_psram
    # HTTP 只读遥测：esp_http_server/soc 无条件列入（IDF 依赖图缓存陷阱同 ec11/blood_bridge），
    # OFF 时 http_telemetry.c 为空编译单元、不引用任何 httpd 符号。
    esp_http_server soc
    # heap：lvgl_mem_psram.c 用 heap_caps_malloc/heap_caps_get_info。
    heap
    esp_timer esp_driver_usb_serial_jtag
    # 🔴 ec11 必须**无条件**列在依赖里：ESP-IDF 对组件依赖图有缓存，
    #    把 requires 放进 if() 里做条件 append，增量重配时只有 SRCS 会刷新，
    #    依赖表仍是旧值 ⇒ ec11_probe.c 编进来了却找不到 ec11.h
    #    （2026-11-12 实测：fatal error: ec11.h: No such file or directory）。
    #    组件本身不被 main 引用时不会链接进 app，默认构建行为不变。
    ec11
    # M8-1.5：blood_bridge **无条件**进依赖表（IDF 依赖图缓存陷阱：条件 append 在增量
    # 重配时不刷新，ON 构建会报 __idf_blood_bridge not built）。OFF 时该组件在自身
    # CMakeLists 里只注册空占位源（不链接 Blood、无符号）；ON 时才编译真实桥接。
    blood_bridge
)

# 🔴 原先这里的 `if(APP_EC11_TEST) list(APPEND APP_SRCS "ec11_probe.c")` 已删除：
#    采集层改为无条件常驻（见上方 APP_SRCS）。保留空的 if 块只会制造
#    「条件 SRCS + 增量重配」陷阱，故整段移除。

idf_component_register(SRCS ${APP_SRCS}
                       INCLUDE_DIRS "." "fonts"
                       PRIV_REQUIRES ${APP_PRIV_REQUIRES})

# 🔴 无条件定义 0/1（不是只在 ON 时定义）：gui.c / sensor_app.c /
#    gui_ec11.c 都靠 `#if APP_EC11_TEST` 做条件编译，若 OFF 时宏完全不存在，
#    部分编译器开 -Wundef 会告警，且与 main.c 的兜底 #define 语义不一致。
# 有效影子旁路 = APP_LORA_SHADOW AND APP_LORA_TEST（LoRa 任务关闭时影子没有数据源，
# 整体按 OFF 编译：无 Blood 链接/符号，也不需要 libblood.a —— 审计修正 2027-01-01）
if(APP_LORA_SHADOW AND APP_LORA_TEST)
    set(APP_LORA_SHADOW_ACTIVE 1)
else()
    set(APP_LORA_SHADOW_ACTIVE 0)
endif()

target_compile_definitions(${COMPONENT_LIB} PRIVATE
                           APP_EC11_TEST=${APP_EC11_TEST}
                           APP_EC11_AUTOSHOW=${APP_EC11_AUTOSHOW}
                           APP_LORA_TEST=${APP_LORA_TEST}
                           APP_LORA_SHADOW=${APP_LORA_SHADOW_ACTIVE}
                           APP_LORA_SHADOW_SELFTEST=${APP_LORA_SHADOW_SELFTEST}
                           APP_LORA_CORE=${APP_LORA_CORE}
                           APP_LORA_SHADOW_CONS_CORE=${APP_LORA_SHADOW_CONS_CORE}
                           APP_LORA_SHADOW_CONS_PRIO=${APP_LORA_SHADOW_CONS_PRIO}
                           APP_MQTT_REPORT=${APP_MQTT_REPORT}
                           APP_HTTP_TELEMETRY=${APP_HTTP_TELEMETRY})
if(APP_LORA_TEST)
    message(STATUS "APP_LORA_TEST=ON：UART1(GPIO17/18) LoRa 自检 + ④ 信息屏启用；RST(GPIO16) 保持高阻不驱动")
else()
    message(STATUS "APP_LORA_TEST=OFF：LoRa 自检与 ④ 信息屏均为空 stub，UART1 不占用")
endif()
if(APP_LORA_SHADOW_ACTIVE)
    if(NOT EXISTS "${APP_LORA_SHADOW_LIBBLOOD}")
        message(FATAL_ERROR "APP_LORA_SHADOW=1 且 APP_LORA_TEST=1 需要 libblood.a：${APP_LORA_SHADOW_LIBBLOOD} 不存在（先用 tools/blood/build_esp32s3.py 生成）")
    endif()
    # 影子旁路：链接 Blood 静态库（m7 probe 包，0.0.28 锁定）。
    # Executor 调度参数（core1/p2，非默认 p6）由 blood_bridge 组件内部在 APP_LORA_SHADOW=1
    # 时以编译宏注入。
    target_link_libraries(${COMPONENT_LIB} INTERFACE "${APP_LORA_SHADOW_LIBBLOOD}")
    message(STATUS "APP_LORA_SHADOW=ON（有效=1）：Blood LoRa 接收链影子旁路启用（正式固件 ON 候选，S3 定稿）；libblood=${APP_LORA_SHADOW_LIBBLOOD}")
else()
    message(STATUS "APP_LORA_SHADOW 未启用（SHADOW=${APP_LORA_SHADOW} TEST=${APP_LORA_TEST}）：影子按 OFF 编译，不链接 Blood/无 Blood 符号；libblood 无需存在")
endif()
if(APP_MQTT_REPORT)
    message(STATUS "APP_MQTT_REPORT=ON：MQTT 上报通道编入（需要可达的 broker）")
else()
    message(STATUS "APP_MQTT_REPORT=OFF：MQTT 上报为空 stub，不建客户端、不连网（范例见 examples/mqtt_learn/）")
endif()
if(APP_EC11_TEST)
    message(STATUS "APP_EC11_TEST=ON：③ EC11 测试屏 + SW 切屏入口启用；EC11 常驻输入服务无条件运行")
else()
    message(STATUS "APP_EC11_TEST=OFF：③ 测试屏关闭；EC11 常驻输入服务仍无条件运行（空焦点组，UI 零影响）")
endif()
if(APP_EC11_AUTOSHOW)
    message(WARNING "APP_EC11_AUTOSHOW=ON 是诊断模式：上电自动进 ③ 屏，交付前须置回 0")
endif()

# ── LVGL 官方 demos/benchmark：可选（2026-09-24 P3-2）─────────────────────────
# 默认 0 ⇒ main.c 的 `#include "lv_demo_benchmark.h"` 整段不参与编译，
# 也不给本组件加 demos/benchmark 的 include 目录（少一个编译期依赖）。
# 打开：idf.py -DAPP_RUN_LVGL_BENCHMARK=1 build
set(APP_RUN_LVGL_BENCHMARK "0" CACHE STRING
    "编译 LVGL 官方 demos/benchmark（需配合 CONFIG_LV_USE_DEMO_BENCHMARK=y）")

if(APP_RUN_LVGL_BENCHMARK)
    message(STATUS "APP_RUN_LVGL_BENCHMARK=ON：main.c 将编译 LVGL benchmark")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE APP_RUN_LVGL_BENCHMARK=1)
    idf_component_get_property(LVGL_COMPONENT_DIR lvgl__lvgl COMPONENT_DIR)
    if(LVGL_COMPONENT_DIR)
        target_include_directories(${COMPONENT_LIB} PRIVATE
                                   "${LVGL_COMPONENT_DIR}/demos/benchmark")
    endif()
endif()

# lvgl 的 benchmark demo 在编译期发一条 `#warning`（128kB RAM 建议）。
# ESP-IDF 6 把预处理期警告当错误，所以只给 **lvgl 组件**放这一类警告，
# 不放松本项目自己的告警等级。
#
# 🔴 条件必须挂在 CONFIG_LV_USE_DEMO_BENCHMARK（= 那条 #warning 的**真正来源**）
#    上，而不是挂在上面的 APP_RUN_LVGL_BENCHMARK：
#      前者决定 lvgl 组件要不要编译 demos/benchmark/lv_demo_benchmark.c；
#      后者只决定**我们的 main.c** 用不用 benchmark。
#    误导后果：关掉 APP_RUN_LVGL_BENCHMARK 后 demo 仍被编译 ⇒ 那条 #warning 仍在
#    ⇒ 构建反而炸。这正是把它分开的理由（P3-2 实施时确认过的因果链）。
# 自检：managed_components/lvgl__lvgl/demos/benchmark/lv_demo_benchmark.c:34
if(CONFIG_LV_USE_DEMO_BENCHMARK)
    idf_component_get_property(LVGL_COMPONENT_LIB lvgl__lvgl COMPONENT_LIB)
    if(LVGL_COMPONENT_LIB)
        target_compile_options(${LVGL_COMPONENT_LIB} PRIVATE -Wno-error=cpp)
    endif()
endif()

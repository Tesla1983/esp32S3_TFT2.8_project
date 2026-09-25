idf_component_register(SRCS "i2c_scan.c" "WS2812_led.c" "wifi.c" "lcd.c" "lcd_test.c"
                            "gui_boot_ui.c" "gui_draw.c" "gui.c" "time_sync.c"
                            "diag.c" "twdt.c" "heartbeat.c" "ringlog.c" "errlog.c"
                            "mqtt_report.c"
                            "sensor_drivers.c" "sensor_app.c" "boot_flow.c"
                            "main.c"
                            "fonts/lv_font_boot_cjk_18.c"
                            "fonts/lv_font_boot_cjk_26.c"
                            "fonts/lv_font_dseg7_69.c"
                            "fonts/lv_font_dseg7_26.c"
                    INCLUDE_DIRS "." "fonts"
                    PRIV_REQUIRES lvgl esp_lvgl_port LSM6DS3 gyro_tempcal imu_source
                                  button_ctl
                                  # mqtt 放 PRIV 而非 REQUIRES：mqtt_report.h 不
                                  # 暴露任何 esp_mqtt 类型（只有自己的 struct 与
                                  # bool），按项目纪律"公开头文件里出现的类型，其
                                  # 来源组件才放 REQUIRES" ⇒ 私有即可。
                                  mqtt
                                  # esp_app_format：只为 mqtt_report.c 里的
                                  # esp_app_get_description()（上线通告里带固件
                                  # 身份，便于远程确认"跑的是哪一版"）。
                                  # 只在 .c 里用到 ⇒ 私有依赖。漏了它的症状是
                                  # `fatal error: esp_app_desc.h: No such file`。
                                  esp_app_format
                                  bmp280 i2cdev
                                  esp_lcd esp_driver_spi
                                  esp_event esp_netif esp_wifi nvs_flash esp_psram
                                  esp_timer esp_driver_usb_serial_jtag)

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

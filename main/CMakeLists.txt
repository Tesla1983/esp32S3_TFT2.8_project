idf_component_register(SRCS "i2c_scan.c" "WS2812_led.c" "wifi.c" "lcd.c" "lcd_test.c" "gui.c" "time_sync.c" "main.c"
                            "fonts/lv_font_boot_cjk_18.c"
                    INCLUDE_DIRS "." "fonts"
                    PRIV_REQUIRES lvgl esp_lvgl_port LSM6DS3
                                  esp_lcd esp_driver_spi button
                                  esp_event esp_netif esp_wifi nvs_flash esp_psram
                                  esp_driver_usb_serial_jtag)

# LVGL benchmark emits a RAM recommendation #warning. ESP-IDF 6 treats
# preprocessor warnings as errors, so suppress only this warning class for
# the LVGL component rather than weakening warning checks for the project.
idf_component_get_property(LVGL_COMPONENT_LIB lvgl__lvgl COMPONENT_LIB)
idf_component_get_property(LVGL_COMPONENT_DIR lvgl__lvgl COMPONENT_DIR)
if(LVGL_COMPONENT_LIB)
    target_compile_options(${LVGL_COMPONENT_LIB} PRIVATE -Wno-error=cpp)
endif()
if(LVGL_COMPONENT_DIR)
    target_include_directories(${COMPONENT_LIB} PRIVATE
                               "${LVGL_COMPONENT_DIR}/demos/benchmark")
endif()

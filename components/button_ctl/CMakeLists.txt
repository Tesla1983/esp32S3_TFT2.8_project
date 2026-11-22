# button_ctl —— 外接按键模块（GPIO4）封装见 include/button_ctl.h
#
# button 放 REQUIRES（而非 PRIV_REQUIRES）：公开头文件 button_ctl.h 里
# 用到了 button_handle_t（button_ctl_get_handle() 的返回类型），
# 该类型来自 button_types.h。使用方（main.c）需要能解析它，
# 放 PRIV_REQUIRES 会要求 main 自己恰好也 REQUIRES button 才能编过，
# 语义上不成立 —— 与 imu_source 对 LSM6DS3 的处理同理。
idf_component_register(
    SRCS "button_ctl.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_gpio
    REQUIRES button
)

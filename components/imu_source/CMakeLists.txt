# LSM6DS3 必须放 REQUIRES（而非 PRIV_REQUIRES）：imu_source.h 的
# imu_source_init() 形参类型 lsm6ds3_t 来自该组件，属于公开头文件的一部分，
# 使用方（main.c）需要能解析该类型；放 PRIV_REQUIRES 会依赖 main 自己
# 恰好也 REQUIRES LSM6DS3 才能编过，语义上不成立。
idf_component_register(
    SRCS "imu_source.c"
    INCLUDE_DIRS "include"
    REQUIRES LSM6DS3 esp_timer
)

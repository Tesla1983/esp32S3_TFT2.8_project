idf_component_register(
    SRCS "gyro_tempcal.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash esp_timer
    PRIV_REQUIRES LSM6DS3
)

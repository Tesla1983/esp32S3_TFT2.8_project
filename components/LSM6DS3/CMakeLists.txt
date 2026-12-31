idf_component_register(
    SRCS "lsm6ds3_fifo.c" "lsm6ds3.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_spi freertos
)
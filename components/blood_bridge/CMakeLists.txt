idf_component_register(
    SRCS "blood_alloc.c" "blood_trap.c" "blood_rtos.c" "blood_executor.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES freertos heap
)

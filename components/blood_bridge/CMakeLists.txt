idf_component_register(
    SRCS "blood_alloc.c" "blood_trap.c" "blood_rtos.c" "blood_executor.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES freertos heap esp_timer
    # libblood.a 在链接行尾：组件对象必须全量入链，否则运行时垫片（m1_rtos_*/WASI shim）
    # 因无人直接引用而不被拉入，链接期 undefined。
    WHOLE_ARCHIVE
)

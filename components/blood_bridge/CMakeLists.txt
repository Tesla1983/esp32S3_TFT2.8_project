# Blood → ESP32-S3 运行时桥接组件
#
# M8-1.5：APP_LORA_SHADOW 是项目级 CACHE 开关（根 CMakeLists.txt 在 project() 前定义）。
#   · 主工程 OFF（默认）：只注册空占位源 blood_bridge_off.c —— 不编译真实桥接、
#     不链接 libblood.a、最终固件无 Blood 符号/行为变化；
#   · 主工程 ON（APP_LORA_SHADOW=1）：真实桥接 + WHOLE_ARCHIVE，并由 main 链接 libblood.a；
#     Executor 显式配置 core1 / priority 2（不沿用默认 p6，按 M8-1.5 设计与审计要求）；
#   · 独立测试工程（tests/blood/esp32s3_app）不定义 APP_LORA_SHADOW ⇒ 关闭占位分支，
#     保持既有真实桥接与默认调度参数（测试内部自行用 blood_executor_test_set_sched）。
if(DEFINED APP_LORA_SHADOW AND NOT APP_LORA_SHADOW)
    idf_component_register(
        SRCS "blood_bridge_off.c"
        INCLUDE_DIRS "include"
    )
else()
    idf_component_register(
        SRCS "blood_alloc.c" "blood_trap.c" "blood_rtos.c" "blood_executor.c"
        INCLUDE_DIRS "include"
        PRIV_REQUIRES freertos heap esp_timer
        # libblood.a 在链接行尾：组件对象必须全量入链，否则运行时垫片（m1_rtos_*/WASI shim）
        # 因无人直接引用而不被拉入，链接期 undefined。
        WHOLE_ARCHIVE
    )
    if(DEFINED APP_LORA_SHADOW)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE
            BLOOD_EXECUTOR_CORE=1 BLOOD_EXECUTOR_PRIORITY=2)
    endif()
endif()

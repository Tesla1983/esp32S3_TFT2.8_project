# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# M8-1.5 Blood LoRa 接收链影子旁路（全工程可见的 CACHE 开关，默认 0）。
# 放在 project() 之前，保证组件 CMakeLists（components/blood_bridge）也能读取到：
# OFF 时 blood_bridge 仅注册空占位源（不链接 Blood、无符号）；ON 时才编译真实桥接。
set(APP_LORA_SHADOW "0" CACHE STRING
    "编译 Blood LoRa 接收链影子旁路（默认关闭；ON 需同时 APP_LORA_TEST=1 与 libblood.a）")

# M8-1.5 S2A：调度候选矩阵可配置参数（仅测试构建改，默认=已验证的 S1B 参数）
set(APP_LORA_CORE "-1" CACHE STRING
    "lora_probe 任务绑定核心：-1=不绑定（xTaskCreate），0=PRO_CPU，1=APP_CPU")
set(APP_LORA_SHADOW_EXEC_CORE "1" CACHE STRING "Blood Executor 任务核心（S2A A/B 用）")
set(APP_LORA_SHADOW_EXEC_PRIO "2" CACHE STRING "Blood Executor 任务优先级（S2A A/B 用）")
set(APP_LORA_SHADOW_CONS_CORE "1" CACHE STRING "影子消费者任务核心（S2A A/B 用）")
set(APP_LORA_SHADOW_CONS_PRIO "1" CACHE STRING "影子消费者任务优先级（S2A A/B 用）")

project(esp32S3_TFT2.8_project)

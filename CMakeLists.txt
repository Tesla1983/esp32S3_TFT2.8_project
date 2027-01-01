# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# M8-1.5 Blood LoRa 接收链影子旁路（全工程可见的 CACHE 开关）。
# 2027-01-01 S3 定稿后正式固件默认接入 ON 候选（S2A 选定调度 + S2B 2h 长稳通过）；
# OFF 仅作回退：-DAPP_LORA_SHADOW=0 重编（不链接 Blood、无 Blood 符号，OFF 行为不变）。
# 放在 project() 之前，保证组件 CMakeLists（components/blood_bridge）也能读取到。
set(APP_LORA_SHADOW "1" CACHE STRING
    "编译 Blood LoRa 接收链影子旁路（默认 1=正式固件 ON 候选；0=回退 OFF，需 APP_LORA_TEST=1 与 libblood.a）")
# TP1110-MK20 LoRa / UART1 自检 + ④ 信息屏开关（必须定义在 project() 前，供 blood_bridge 组件读取；
# 有效影子 = APP_LORA_SHADOW AND APP_LORA_TEST：LoRa 关闭时影子/Blood 整体不编入）
set(APP_LORA_TEST "1" CACHE STRING
    "编译 UART1 LoRa 自检任务 + ④ LoRa 信息屏（默认 1=正式固件；0=空 stub 回退）")

# M8-1.5 S2A：调度候选矩阵可配置参数（默认值=选定并冻结的正式配置）
set(APP_LORA_CORE "1" CACHE STRING
    "lora_probe 任务绑定核心：-1=不绑定（xTaskCreate），0=PRO_CPU，1=APP_CPU（正式配置=1）")
set(APP_LORA_SHADOW_EXEC_CORE "1" CACHE STRING "Blood Executor 任务核心（正式配置=1）")
set(APP_LORA_SHADOW_EXEC_PRIO "2" CACHE STRING "Blood Executor 任务优先级（正式配置=2）")
set(APP_LORA_SHADOW_CONS_CORE "1" CACHE STRING "影子消费者任务核心（正式配置=1）")
set(APP_LORA_SHADOW_CONS_PRIO "1" CACHE STRING "影子消费者任务优先级（正式配置=1）")

project(esp32S3_TFT2.8_project)

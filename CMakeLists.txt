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

# 2027-01-02 审计：调度参数范围校验（必须放在 project() 前，防越界值进入编译）。
# ESP-IDF v6.1 FreeRTOSConfig.h: configMAX_PRIORITIES=25 ⇒ 合法任务优先级 1..24（0=idle）；
# S3 双核 core 只能是 -1(不绑定)/0(PRO_CPU)/1(APP_CPU)，静态固定核任务不支持 -1。
foreach(_core_var IN ITEMS APP_LORA_CORE APP_LORA_SHADOW_EXEC_CORE APP_LORA_SHADOW_CONS_CORE)
    if(NOT "${${_core_var}}" MATCHES "^-?[01]$")
        message(FATAL_ERROR "${_core_var} 必须为 -1/0/1（当前='${${_core_var}}'）")
    endif()
endforeach()
foreach(_pinned_var IN ITEMS APP_LORA_SHADOW_EXEC_CORE APP_LORA_SHADOW_CONS_CORE)
    if("${${_pinned_var}}" STREQUAL "-1")
        message(FATAL_ERROR "${_pinned_var} 用于 xTaskCreateStaticPinnedToCore，不支持 -1（需 0 或 1）")
    endif()
endforeach()
foreach(_prio_var IN ITEMS APP_LORA_SHADOW_EXEC_PRIO APP_LORA_SHADOW_CONS_PRIO)
    if(NOT "${${_prio_var}}" MATCHES "^[0-9]+$")
        message(FATAL_ERROR "${_prio_var} 必须为正整数 1..24（当前='${${_prio_var}}'）")
    elseif("${${_prio_var}}" LESS 1 OR "${${_prio_var}}" GREATER 24)
        message(FATAL_ERROR "${_prio_var} 超出 1..24（IDF v6.1 configMAX_PRIORITIES=25，0=idle；当前='${${_prio_var}}'）")
    endif()
endforeach()
message(STATUS "LoRa/Blood 调度参数：APP_LORA_CORE=${APP_LORA_CORE} "
               "EXEC=${APP_LORA_SHADOW_EXEC_CORE}/p${APP_LORA_SHADOW_EXEC_PRIO} "
               "CONS=${APP_LORA_SHADOW_CONS_CORE}/p${APP_LORA_SHADOW_CONS_PRIO}")

project(esp32S3_TFT2.8_project)

# 2027-01-02：本地提交钩子提醒（不自动改 git 配置，仅构建期提示）。
# 每次 commit 自动跑 5 项离线 --selftest（与 CI tool-selftest 同套）：
#   python tools/install_hooks.py && python tools/install_hooks.py --check
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" config --local --get core.hooksPath
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _repo_hooks_path
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _hooks_rc)
    if(NOT _hooks_rc EQUAL 0 OR NOT _repo_hooks_path STREQUAL "tools/git-hooks")
        message(STATUS "[hooks] 未启用提交前 selftest 钩子；建议执行：python tools/install_hooks.py && python tools/install_hooks.py --check")
    endif()
endif()

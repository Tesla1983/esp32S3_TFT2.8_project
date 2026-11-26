# mqtt_learn —— 独立教学工程（不参与主固件构建）
#
# 本工程只用主工程的入口脚本来编译（它负责清 MSYSTEM、补齐 IDF 环境变量）：
#   python .workbuddy/run_idf.py -C examples/mqtt_learn -p COM3 build
#   python .workbuddy/run_idf.py -C examples/mqtt_learn -p COM3 flash monitor
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(mqtt_learn)

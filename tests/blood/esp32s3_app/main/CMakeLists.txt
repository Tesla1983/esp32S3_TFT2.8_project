idf_component_register(SRCS "main.c" "lora_proto.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_timer esp_app_format heap freertos blood_bridge)
# Blood M1 静态库（Xtensa 对象：Blood IR → esp-clang -c → ar）
target_link_libraries(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/../blood/libblood.a")

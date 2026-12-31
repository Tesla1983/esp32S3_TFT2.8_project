idf_component_register(SRCS "main.c" "lora_proto.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_timer esp_app_format heap freertos blood_bridge)
# M7 公平性能对比：C 参照与 Blood 同为 -O2（IDF 默认 Debug 是 -Og）
set_source_files_properties(lora_proto.c PROPERTIES COMPILE_OPTIONS "-O2")
# Blood M1 静态库（Xtensa 对象：Blood IR → esp-clang -c → ar）
target_link_libraries(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/../blood/libblood.a")

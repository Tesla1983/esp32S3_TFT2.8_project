/* blood_bridge_off.c — APP_LORA_SHADOW=0 占位源。
 * 主工程默认构建时 blood_bridge 组件只注册本文件：不编译真实桥接、不链接 libblood.a、
 * 不向最终固件引入任何 Blood 符号（见 components/blood_bridge/CMakeLists.txt 说明）。 */
typedef int blood_bridge_off_translation_unit_t;

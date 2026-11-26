# 依赖表说明（每一项都是 .c 里真的用到的）：
#   esp_wifi / esp_netif / esp_event / nvs_flash —— §8 连 WiFi
#   mqtt                                        —— esp-mqtt 客户端
#   esp_timer                                   —— §4/§7 的等待超时
idf_component_register(SRCS "mqtt_learn_main.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash
                                     mqtt esp_timer)

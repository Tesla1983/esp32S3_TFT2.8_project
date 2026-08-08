#ifndef CONFIG_LED_H
#define CONFIG_LED_H

#include "led_strip.h"
#include "esp_err.h"

led_strip_handle_t configure_led(void);

#endif 

esp_err_t ws2812_init(void);

esp_err_t ws2812_clear(void);

esp_err_t ws2812_set_color(uint8_t r, uint8_t g, uint8_t b);

esp_err_t ws2812_set_brightness(uint8_t brightness);

esp_err_t ws2812_set_color_brightness(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness);
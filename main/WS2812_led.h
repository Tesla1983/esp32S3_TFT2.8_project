#ifndef CONFIG_LED_H
#define CONFIG_LED_H

#include "led_strip.h"
#include "esp_err.h"

led_strip_handle_t configure_led(void);


esp_err_t ws2812_init(void);

esp_err_t ws2812_clear(void);

esp_err_t ws2812_set_color(uint8_t r, uint8_t g, uint8_t b);

esp_err_t ws2812_set_brightness(uint8_t brightness);

esp_err_t ws2812_set_color_brightness(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness);



#define LED_COLOR_RED      255, 0, 0
#define LED_COLOR_GREEN    0, 255, 0
#define LED_COLOR_BLUE     0, 0, 255
#define LED_COLOR_YELLOW   255, 255, 0



#endif 
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ili9341_driver.h"
#include "wifi.h"
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "MAIN";

typedef struct {
  uint16_t color;
  const char *color_name;
} color_enty_t;

static const color_enty_t colors[] = {
    {ILI9341_RED, "RED"},       {ILI9341_GREEN, "GREEN"},
    {ILI9341_BLUE, "BLUE"},     {ILI9341_YELLOW, "YELLOW"},
    {ILI9341_CYAN, "CYAN"},     {ILI9341_PURPLE, "PURPLE"},
    {ILI9341_ORANGE, "ORANGE"}, {ILI9341_GRAY, "GRAY"},
    {ILI9341_BROWN, "BROWN"},
};

void app_main(void) {
  srand(esp_random());
  ili9341_init();

  int count = sizeof(colors) / sizeof(colors[0]);

  while (1) {
    int index = rand() % count;
    ESP_LOGI(TAG, "Random color: %s", colors[index].color_name);
    ili9341_fill_screen(colors[index].color);
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ili9341_driver.h"
#include <stdio.h>
#include "wifi.h"

static const char *TAG = "MAIN";

void app_main(void) {

  ili9341_init();
  uint32_t randomly_fill_screen[] = {ILI9341_RED, ILI9341_GREEN, ILI9341_BLUE, 
    ILI9341_YELLOW, ILI9341_CYAN, ILI9341_PURPLE,ILI9341_ORANGE,ILI9341_GRAY,ILI9341_BROWN};


  while (1) {
    ili9341_fill_screen(randomly_fill_screen[rand() % (sizeof(randomly_fill_screen) / sizeof(randomly_fill_screen[0]))]);
    vTaskDelay(pdMS_TO_TICKS(1000));
    ESP_LOGI(TAG, "Main loop running...");
  }
}

#include "led.h"
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

volatile wifi_state_t g_wifi_state = WIFI_STATE_DISCONNECTED;

void led_init(void)
{
    gpio_reset_pin(CONFIG_LED_GPIO_NUM);
    gpio_set_direction(CONFIG_LED_GPIO_NUM, GPIO_MODE_OUTPUT);
    gpio_set_level(CONFIG_LED_GPIO_NUM, 0);
}

void led_task(void *arg)
{
    (void)arg;
    uint8_t level = 0;

    for (;;) {
        switch (g_wifi_state) {
            case WIFI_STATE_CONNECTING:
                level ^= 1;
                gpio_set_level(CONFIG_LED_GPIO_NUM, level);
                vTaskDelay(pdMS_TO_TICKS(200));
                break;

            case WIFI_STATE_CONNECTED:
                gpio_set_level(CONFIG_LED_GPIO_NUM, 1);
                level = 1;
                vTaskDelay(pdMS_TO_TICKS(100));
                break;

            case WIFI_STATE_DISCONNECTED:
                level ^= 1;
                gpio_set_level(CONFIG_LED_GPIO_NUM, level);
                vTaskDelay(pdMS_TO_TICKS(1000));
                break;

            default:
                vTaskDelay(pdMS_TO_TICKS(100));
                break;
        }
    }
}

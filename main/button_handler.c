#include "button_handler.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "btn_hdl";

static TaskHandle_t s_task = NULL;
static button_event_cb_t s_cb = NULL;
static int s_gpio = -1;
static volatile bool s_running = false;

static void button_task(void *arg)
{
    bool prev_pressed = false;
    TickType_t press_start = 0;
    bool fired_wifi = false;
    bool fired_factory = false;

    while (s_running) {
        bool pressed = (gpio_get_level((gpio_num_t)s_gpio) == 0);
        TickType_t now = xTaskGetTickCount();

        if (pressed && !prev_pressed) {
            press_start = now;
            fired_wifi = false;
            fired_factory = false;
        } else if (pressed && prev_pressed) {
            uint32_t held_ms = (uint32_t)pdTICKS_TO_MS(now - press_start);
            if (!fired_factory && held_ms >= 10000) {
                fired_factory = true;
                ESP_LOGW(TAG, "BOOT button held 10s -> Factory Reset");
                if (s_cb) s_cb(BUTTON_EVENT_FACTORY_RESET);
            } else if (!fired_wifi && held_ms >= 5000) {
                fired_wifi = true;
                ESP_LOGW(TAG, "BOOT button held 5s -> Wi-Fi Setup Reset (keep holding to 10s for Factory Reset)");
            }
        } else if (!pressed && prev_pressed) {
            uint32_t held_ms = (uint32_t)pdTICKS_TO_MS(now - press_start);
            if (fired_factory) {
                // Already handled
            } else if (fired_wifi) {
                if (s_cb) s_cb(BUTTON_EVENT_WIFI_RESET);
            } else if (held_ms >= 50 && held_ms < 2000) {
                ESP_LOGI(TAG, "BOOT button short press -> Toggle LED");
                if (s_cb) s_cb(BUTTON_EVENT_SHORT_PRESS);
            }
        }

        prev_pressed = pressed;
        vTaskDelay(pdMS_TO_TICKS(40));
    }

    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t button_handler_init(int gpio_num, button_event_cb_t cb)
{
    if (gpio_num < 0) return ESP_OK;
    if (s_task) button_handler_deinit();

    s_gpio = gpio_num;
    s_cb = cb;

    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << gpio_num),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) return err;

    s_running = true;
    BaseType_t ok = xTaskCreate(button_task, "btn_task", 2560, NULL, 4, &s_task);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

void button_handler_deinit(void)
{
    s_running = false;
    while (s_task != NULL) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    s_gpio = -1;
}

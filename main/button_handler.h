#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BUTTON_EVENT_SHORT_PRESS = 0,   // < 2s: Toggle LED
    BUTTON_EVENT_WIFI_RESET  = 1,   // 5s hold: Clear Wi-Fi & enter SoftAP setup
    BUTTON_EVENT_FACTORY_RESET = 2, // 10s hold: Full factory reset
} button_event_t;

typedef void (*button_event_cb_t)(button_event_t evt);

esp_err_t button_handler_init(int gpio_num, button_event_cb_t cb);
void      button_handler_deinit(void);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CONFIG_MAX_LED_COUNT 300

typedef enum {
    LED_ORDER_GRB  = 0,  // Standard WS2812B
    LED_ORDER_RGB  = 1,  // RGB WS2811/WS2812
    LED_ORDER_GRBW = 2,  // SK6812 RGBW (GRB + W)
    LED_ORDER_RGBW = 3,  // SK6812 RGBW (RGB + W)
} led_color_order_t;

typedef struct {
    char     wifi_ssid[33];
    char     wifi_pass[65];
    char     hostname[33];

    uint8_t  led_pin;
    uint16_t led_count;
    uint8_t  color_order;      // led_color_order_t
    uint8_t  max_brightness;   // 1..255
    uint8_t  boot_on;          // 0 or 1
    uint8_t  default_r;
    uint8_t  default_g;
    uint8_t  default_b;
    uint8_t  default_brightness; // 1..255

    uint16_t default_timer_min; // 0 = disabled
    uint8_t  timer_deep_sleep;  // 0 = LED off only, 1 = fade out & deep sleep
    int8_t   wakeup_pin;        // -1 = disabled, or valid target RTC wakeup GPIO
    char     timezone[48];      // POSIX TZ string
} app_config_t;

// Target-agnostic hardware capability helpers
const char    *app_config_target_name(void);
uint8_t        app_config_default_led_pin(void);
int            app_config_boot_button_pin(void);
const uint8_t *app_config_valid_gpios(size_t *count_out);
const uint8_t *app_config_wakeup_gpios(size_t *count_out);
bool           app_config_is_valid_gpio(int pin);
bool           app_config_is_valid_wakeup_gpio(int pin);

esp_err_t app_config_init(void);
void      app_config_get(app_config_t *out);
bool      app_config_has_wifi(void);

esp_err_t app_config_save_wifi(const char *ssid, const char *pass, const char *hostname);
esp_err_t app_config_clear_wifi(void);

esp_err_t app_config_save_led(uint8_t pin,
                              uint16_t count,
                              uint8_t color_order,
                              uint8_t max_brightness,
                              uint8_t boot_on,
                              uint16_t default_timer_min,
                              uint8_t timer_deep_sleep,
                              int8_t wakeup_pin,
                              const char *timezone);

esp_err_t app_config_save_default_color(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness);
esp_err_t app_config_factory_reset(void);

#ifdef __cplusplus
}
#endif

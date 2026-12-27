#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LED_EFFECT_SOLID        = 0,
    LED_EFFECT_RAINBOW      = 1,
    LED_EFFECT_RAINBOW_WAVE = 2,
    LED_EFFECT_BREATH       = 3,
} led_effect_t;

typedef enum {
    LED_SRC_INIT   = 0,
    LED_SRC_WEB    = 1,
    LED_SRC_MATTER = 2,
    LED_SRC_BUTTON = 3,
    LED_SRC_TIMER  = 4,
} led_change_source_t;

typedef struct {
    bool         on;
    uint8_t      r;
    uint8_t      g;
    uint8_t      b;
    uint8_t      brightness;       // 1..255
    uint16_t     color_temp_mireds; // 153..500
    led_effect_t effect;
    uint8_t      effect_speed;     // 1..36
    uint16_t     effect_wait_ms;   // 20..1000
} led_state_t;

typedef void (*led_state_cb_t)(const led_state_t *state, led_change_source_t src);

esp_err_t led_controller_init(const app_config_t *cfg);
esp_err_t led_controller_reconfigure(uint8_t pin, uint16_t count, uint8_t color_order, uint8_t max_brightness);
void      led_controller_register_cb(led_state_cb_t cb);

void      led_controller_get_state(led_state_t *out);
void      led_controller_set_on(bool on, led_change_source_t src);
void      led_controller_set_rgb(uint8_t r, uint8_t g, uint8_t b, led_change_source_t src);
void      led_controller_set_brightness(uint8_t brightness, led_change_source_t src);
void      led_controller_set_hsv(uint16_t hue_360, uint8_t sat_255, led_change_source_t src);
void      led_controller_set_xy(uint16_t x_u16, uint16_t y_u16, led_change_source_t src);
void      led_controller_set_color_temp(uint16_t mireds, led_change_source_t src);
void      led_controller_set_effect(led_effect_t effect, uint8_t speed, uint16_t wait_ms, led_change_source_t src);

void      led_controller_set_ap_indicator(bool enable);
void      led_controller_flash_feedback(uint8_t r, uint8_t g, uint8_t b, int blinks);
void      led_controller_fade_out(uint32_t duration_ms);

// Color helpers
void      led_rgb_to_hsv(uint8_t r, uint8_t g, uint8_t b, uint16_t *h_360, uint8_t *s_255, uint8_t *v_255);
void      led_hsv_to_rgb(uint16_t h_360, uint8_t s_255, uint8_t v_255, uint8_t *r, uint8_t *g, uint8_t *b);
void      led_mireds_to_rgb(uint16_t mireds, uint8_t *r, uint8_t *g, uint8_t *b);

#ifdef __cplusplus
}
#endif

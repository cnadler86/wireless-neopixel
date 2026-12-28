#include "led_controller.h"

#include <math.h>
#include <string.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <led_strip.h>

static const char *TAG = "led_ctrl";

#define MAX_CALLBACKS 4

static SemaphoreHandle_t s_mutex = NULL;
static led_strip_handle_t s_strip = NULL;
static TaskHandle_t s_fx_task = NULL;

static uint8_t  s_pin = 8;
static uint16_t s_count = 1;
static uint8_t  s_color_order = LED_ORDER_GRB;
static uint8_t  s_max_brightness = 255;
static bool     s_is_rgbw = false;
static bool     s_ap_indicator = false;

static led_state_t s_state = {
    .on = true,
    .r = 100,
    .g = 100,
    .b = 100,
    .brightness = 255,
    .color_temp_mireds = 250,
    .effect = LED_EFFECT_SOLID,
    .effect_speed = 2,
    .effect_wait_ms = 100,
};

static led_state_cb_t s_cbs[MAX_CALLBACKS] = {0};
static int s_cb_count = 0;

static void notify_cbs(const led_state_t *st, led_change_source_t src)
{
    for (int i = 0; i < s_cb_count; i++) {
        if (s_cbs[i]) {
            s_cbs[i](st, src);
        }
    }
}

static uint8_t scale_channel(uint8_t c, uint8_t bright, uint8_t max_b)
{
    uint32_t v = (uint32_t)c * bright * max_b;
    return (uint8_t)((v + 32512U) / (255U * 255U));
}

static void write_pixel_locked(uint32_t idx, uint8_t r, uint8_t g, uint8_t b, uint8_t bright)
{
    if (!s_strip || idx >= s_count) return;
    uint8_t sr = scale_channel(r, bright, s_max_brightness);
    uint8_t sg = scale_channel(g, bright, s_max_brightness);
    uint8_t sb = scale_channel(b, bright, s_max_brightness);

    if (s_is_rgbw) {
        uint8_t w = sr < sg ? (sr < sb ? sr : sb) : (sg < sb ? sg : sb);
        led_strip_set_pixel_rgbw(s_strip, idx, sr - w, sg - w, sb - w, w);
    } else {
        led_strip_set_pixel(s_strip, idx, sr, sg, sb);
    }
}

static void render_solid_locked(uint8_t r, uint8_t g, uint8_t b, uint8_t bright)
{
    if (!s_strip) return;
    if (bright == 0) {
        led_strip_clear(s_strip);
        return;
    }
    for (uint32_t i = 0; i < s_count; i++) {
        write_pixel_locked(i, r, g, b, bright);
    }
    led_strip_refresh(s_strip);
}

static void render_current_locked(void)
{
    if (!s_strip) return;
    if (s_ap_indicator) return; // AP pulse task owns output
    if (!s_state.on) {
        led_strip_clear(s_strip);
        return;
    }
    if (s_state.effect == LED_EFFECT_SOLID) {
        render_solid_locked(s_state.r, s_state.g, s_state.b, s_state.brightness);
    }
}

static void wheel_to_rgb(uint8_t pos, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (pos < 85) {
        *r = (uint8_t)(pos * 3);
        *g = (uint8_t)(255 - pos * 3);
        *b = 0;
    } else if (pos < 170) {
        pos -= 85;
        *r = (uint8_t)(255 - pos * 3);
        *g = 0;
        *b = (uint8_t)(pos * 3);
    } else {
        pos -= 170;
        *r = 0;
        *g = (uint8_t)(pos * 3);
        *b = (uint8_t)(255 - pos * 3);
    }
}

static esp_err_t create_strip_locked(uint8_t pin, uint16_t count, uint8_t color_order)
{
    if (s_strip) {
        led_strip_clear(s_strip);
        led_strip_del(s_strip);
        s_strip = NULL;
        gpio_reset_pin((gpio_num_t)s_pin);
    }

    led_color_component_format_t fmt = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    led_model_t model = LED_MODEL_WS2812;
    s_is_rgbw = false;

    switch (color_order) {
        case LED_ORDER_RGB:
            fmt = LED_STRIP_COLOR_COMPONENT_FMT_RGB;
            break;
        case LED_ORDER_GRBW:
            fmt = LED_STRIP_COLOR_COMPONENT_FMT_GRBW;
            model = LED_MODEL_SK6812;
            s_is_rgbw = true;
            break;
        case LED_ORDER_RGBW:
            fmt = LED_STRIP_COLOR_COMPONENT_FMT_RGBW;
            model = LED_MODEL_SK6812;
            s_is_rgbw = true;
            break;
        case LED_ORDER_GRB:
        default:
            fmt = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
            break;
    }

    led_strip_config_t strip_cfg = {
        .strip_gpio_num = pin,
        .max_leds = count,
        .led_model = model,
        .color_component_format = fmt,
        .flags = { .invert_out = false },
    };

    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000, // 10 MHz
        .mem_block_symbols = 64,
        .flags = { .with_dma = false },
    };

    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err == ESP_OK) {
        s_pin = pin;
        s_count = count;
        s_color_order = color_order;
        ESP_LOGI(TAG, "RMT LED strip initialized: pin=%u, count=%u, order=%u", pin, count, color_order);
    } else {
        ESP_LOGE(TAG, "Failed to init RMT LED strip on GPIO %u: %s", pin, esp_err_to_name(err));
    }
    return err;
}

static void effects_task(void *arg)
{
    uint16_t step_pos = 0;
    uint16_t breath_phase = 0;

    while (1) {
        uint32_t wait_ms = 100;

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_strip) {
            if (s_ap_indicator) {
                // Soft blue pulsing while in AP setup mode
                float s = 0.5f - 0.5f * cosf((float)breath_phase * 0.08f);
                uint8_t br = (uint8_t)(12 + s * 110);
                render_solid_locked(0, 90, 255, br);
                breath_phase = (breath_phase + 1) % 79;
                wait_ms = 40;
            } else if (s_state.on && s_state.effect != LED_EFFECT_SOLID) {
                wait_ms = s_state.effect_wait_ms;
                if (wait_ms < 20) wait_ms = 20;

                if (s_state.effect == LED_EFFECT_RAINBOW) {
                    uint8_t r, g, b;
                    wheel_to_rgb((uint8_t)(step_pos & 0xFF), &r, &g, &b);
                    s_state.r = r;
                    s_state.g = g;
                    s_state.b = b;
                    render_solid_locked(r, g, b, s_state.brightness);
                    step_pos = (step_pos + s_state.effect_speed) & 0xFF;
                } else if (s_state.effect == LED_EFFECT_RAINBOW_WAVE) {
                    for (uint32_t i = 0; i < s_count; i++) {
                        uint8_t pos = (uint8_t)((step_pos + (i * 256U) / (s_count ? s_count : 1)) & 0xFF);
                        uint8_t r, g, b;
                        wheel_to_rgb(pos, &r, &g, &b);
                        write_pixel_locked(i, r, g, b, s_state.brightness);
                    }
                    led_strip_refresh(s_strip);
                    step_pos = (step_pos + s_state.effect_speed) & 0xFF;
                } else if (s_state.effect == LED_EFFECT_BREATH) {
                    float s = 0.5f - 0.5f * cosf((float)breath_phase * 0.0628318f);
                    uint8_t br = (uint8_t)(s * (float)s_state.brightness);
                    if (br < 2 && s_state.brightness > 0) br = 2;
                    render_solid_locked(s_state.r, s_state.g, s_state.b, br);
                    breath_phase = (breath_phase + s_state.effect_speed) % 100;
                }
            }
        }
        xSemaphoreGive(s_mutex);

        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
}

esp_err_t led_controller_init(const app_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;

    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_max_brightness = cfg->max_brightness ? cfg->max_brightness : 255;
    s_state.on = (cfg->boot_on != 0);
    s_state.r = cfg->default_r;
    s_state.g = cfg->default_g;
    s_state.b = cfg->default_b;
    s_state.brightness = cfg->default_brightness ? cfg->default_brightness : 255;
    s_state.effect = LED_EFFECT_SOLID;

    esp_err_t err = create_strip_locked(cfg->led_pin, cfg->led_count, cfg->color_order);
    if (err == ESP_OK) {
        render_current_locked();
    }
    xSemaphoreGive(s_mutex);

    if (err == ESP_OK) {
        xTaskCreate(effects_task, "led_fx", 3072, NULL, 5, &s_fx_task);
    }
    return err;
}

esp_err_t led_controller_reconfigure(uint8_t pin, uint16_t count, uint8_t color_order, uint8_t max_brightness)
{
    if (!app_config_is_valid_gpio(pin)) return ESP_ERR_INVALID_ARG;
    if (count < 1 || count > APP_CONFIG_MAX_LED_COUNT) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_max_brightness = max_brightness ? max_brightness : 255;
    esp_err_t err = create_strip_locked(pin, count, color_order);
    if (err == ESP_OK) {
        render_current_locked();
    }
    xSemaphoreGive(s_mutex);
    return err;
}

void led_controller_register_cb(led_state_cb_t cb)
{
    if (!cb || s_cb_count >= MAX_CALLBACKS) return;
    s_cbs[s_cb_count++] = cb;
}

void led_controller_get_state(led_state_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_mutex);
}

void led_controller_set_on(bool on, led_change_source_t src)
{
    led_state_t snap;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.on = on;
    render_current_locked();
    snap = s_state;
    xSemaphoreGive(s_mutex);
    notify_cbs(&snap, src);
}

void led_controller_set_rgb(uint8_t r, uint8_t g, uint8_t b, led_change_source_t src)
{
    led_state_t snap;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.r = r;
    s_state.g = g;
    s_state.b = b;
    if (s_state.effect == LED_EFFECT_RAINBOW || s_state.effect == LED_EFFECT_RAINBOW_WAVE) {
        s_state.effect = LED_EFFECT_SOLID;
    }
    render_current_locked();
    snap = s_state;
    xSemaphoreGive(s_mutex);
    notify_cbs(&snap, src);
}

void led_controller_set_brightness(uint8_t brightness, led_change_source_t src)
{
    led_state_t snap;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.brightness = brightness;
    render_current_locked();
    snap = s_state;
    xSemaphoreGive(s_mutex);
    notify_cbs(&snap, src);
}

void led_controller_set_hsv(uint16_t hue_360, uint8_t sat_255, led_change_source_t src)
{
    uint8_t r, g, b;
    led_hsv_to_rgb(hue_360, sat_255, 255, &r, &g, &b);
    led_controller_set_rgb(r, g, b, src);
}

void led_controller_set_xy(uint16_t x_u16, uint16_t y_u16, led_change_source_t src)
{
    // CIE 1931 xy (0..65535 -> 0.0..1.0) to linear sRGB
    float x = (float)x_u16 / 65536.0f;
    float y = (float)y_u16 / 65536.0f;
    if (y < 0.001f) y = 0.001f;
    float z = 1.0f - x - y;
    float Y = 1.0f;
    float X = (Y / y) * x;
    float Z = (Y / y) * z;

    float rf =  1.656492f * X - 0.354851f * Y - 0.255038f * Z;
    float gf = -0.707196f * X + 1.655397f * Y + 0.036152f * Z;
    float bf =  0.051713f * X - 0.121364f * Y + 1.011530f * Z;

    if (rf < 0.0f) rf = 0.0f;
    if (gf < 0.0f) gf = 0.0f;
    if (bf < 0.0f) bf = 0.0f;

    float maxc = fmaxf(rf, fmaxf(gf, bf));
    if (maxc > 1.0f) {
        rf /= maxc;
        gf /= maxc;
        bf /= maxc;
    }

    // Gamma correction
    float gr = (rf <= 0.0031308f) ? (12.92f * rf) : (1.055f * powf(rf, 1.0f / 2.4f) - 0.055f);
    float gg = (gf <= 0.0031308f) ? (12.92f * gf) : (1.055f * powf(gf, 1.0f / 2.4f) - 0.055f);
    float gb = (bf <= 0.0031308f) ? (12.92f * bf) : (1.055f * powf(bf, 1.0f / 2.4f) - 0.055f);

    uint8_t r = (uint8_t)(fminf(fmaxf(gr, 0.0f), 1.0f) * 255.0f + 0.5f);
    uint8_t g = (uint8_t)(fminf(fmaxf(gg, 0.0f), 1.0f) * 255.0f + 0.5f);
    uint8_t b = (uint8_t)(fminf(fmaxf(gb, 0.0f), 1.0f) * 255.0f + 0.5f);
    led_controller_set_rgb(r, g, b, src);
}

void led_controller_set_color_temp(uint16_t mireds, led_change_source_t src)
{
    if (mireds < 153) mireds = 153;
    if (mireds > 500) mireds = 500;
    uint8_t r, g, b;
    led_mireds_to_rgb(mireds, &r, &g, &b);

    led_state_t snap;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.color_temp_mireds = mireds;
    s_state.r = r;
    s_state.g = g;
    s_state.b = b;
    if (s_state.effect == LED_EFFECT_RAINBOW || s_state.effect == LED_EFFECT_RAINBOW_WAVE) {
        s_state.effect = LED_EFFECT_SOLID;
    }
    render_current_locked();
    snap = s_state;
    xSemaphoreGive(s_mutex);
    notify_cbs(&snap, src);
}

void led_controller_set_effect(led_effect_t effect, uint8_t speed, uint16_t wait_ms, led_change_source_t src)
{
    if (speed < 1) speed = 1;
    if (speed > 36) speed = 36;
    if (wait_ms < 20) wait_ms = 20;
    if (wait_ms > 1000) wait_ms = 1000;

    led_state_t snap;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.effect = effect;
    s_state.effect_speed = speed;
    s_state.effect_wait_ms = wait_ms;
    render_current_locked();
    snap = s_state;
    xSemaphoreGive(s_mutex);
    notify_cbs(&snap, src);
}

void led_controller_set_ap_indicator(bool enable)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_ap_indicator = enable;
    if (!enable) {
        render_current_locked();
    }
    xSemaphoreGive(s_mutex);
}

void led_controller_flash_feedback(uint8_t r, uint8_t g, uint8_t b, int blinks)
{
    for (int i = 0; i < blinks; i++) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        render_solid_locked(r, g, b, 180);
        xSemaphoreGive(s_mutex);
        vTaskDelay(pdMS_TO_TICKS(150));

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_strip) led_strip_clear(s_strip);
        xSemaphoreGive(s_mutex);
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    render_current_locked();
    xSemaphoreGive(s_mutex);
}

void led_controller_fade_out(uint32_t duration_ms)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.effect = LED_EFFECT_SOLID;
    uint8_t start_br = s_state.on ? s_state.brightness : 0;
    uint8_t r = s_state.r, g = s_state.g, b = s_state.b;
    xSemaphoreGive(s_mutex);

    const int steps = 32;
    uint32_t step_ms = duration_ms / steps;
    if (step_ms < 10) step_ms = 10;

    for (int i = steps; i >= 0; i--) {
        uint8_t br = (uint8_t)((start_br * i) / steps);
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        render_solid_locked(r, g, b, br);
        xSemaphoreGive(s_mutex);
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }

    led_controller_set_on(false, LED_SRC_TIMER);
}

void led_rgb_to_hsv(uint8_t r, uint8_t g, uint8_t b, uint16_t *h_360, uint8_t *s_255, uint8_t *v_255)
{
    uint8_t maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
    uint8_t minc = r < g ? (r < b ? r : b) : (g < b ? g : b);
    uint8_t delta = maxc - minc;

    if (v_255) *v_255 = maxc;
    if (s_255) *s_255 = (maxc == 0) ? 0 : (uint8_t)((uint32_t)delta * 255U / maxc);

    if (h_360) {
        if (delta == 0) {
            *h_360 = 0;
        } else {
            int h = 0;
            if (maxc == r) {
                h = 60 * ((int)g - (int)b) / (int)delta;
            } else if (maxc == g) {
                h = 120 + 60 * ((int)b - (int)r) / (int)delta;
            } else {
                h = 240 + 60 * ((int)r - (int)g) / (int)delta;
            }
            if (h < 0) h += 360;
            *h_360 = (uint16_t)(h % 360);
        }
    }
}

void led_hsv_to_rgb(uint16_t h_360, uint8_t s_255, uint8_t v_255, uint8_t *r, uint8_t *g, uint8_t *b)
{
    h_360 %= 360;
    if (s_255 == 0) {
        *r = *g = *b = v_255;
        return;
    }
    uint8_t region = h_360 / 60;
    uint16_t rem = (h_360 % 60) * 255 / 60;

    uint8_t p = (uint8_t)(((uint32_t)v_255 * (255 - s_255)) / 255);
    uint8_t q = (uint8_t)(((uint32_t)v_255 * (255 - ((uint32_t)s_255 * rem) / 255)) / 255);
    uint8_t t = (uint8_t)(((uint32_t)v_255 * (255 - ((uint32_t)s_255 * (255 - rem)) / 255)) / 255);

    switch (region) {
        case 0: *r = v_255; *g = t;     *b = p;     break;
        case 1: *r = q;     *g = v_255; *b = p;     break;
        case 2: *r = p;     *g = v_255; *b = t;     break;
        case 3: *r = p;     *g = q;     *b = v_255; break;
        case 4: *r = t;     *g = p;     *b = v_255; break;
        default:*r = v_255; *g = p;     *b = q;     break;
    }
}

void led_mireds_to_rgb(uint16_t mireds, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (mireds < 100) mireds = 100;
    float temp = (1000000.0f / (float)mireds) / 100.0f; // Kelvin / 100
    float rf, gf, bf;

    if (temp <= 66.0f) {
        rf = 255.0f;
        gf = 99.4708025861f * logf(temp) - 161.1195681661f;
        if (temp <= 19.0f) {
            bf = 0.0f;
        } else {
            bf = 138.5177312231f * logf(temp - 10.0f) - 305.0447927307f;
        }
    } else {
        rf = 329.698727446f * powf(temp - 60.0f, -0.1332047592f);
        gf = 288.1221695283f * powf(temp - 60.0f, -0.0755148492f);
        bf = 255.0f;
    }

    *r = rf < 0.0f ? 0 : (rf > 255.0f ? 255 : (uint8_t)(rf + 0.5f));
    *g = gf < 0.0f ? 0 : (gf > 255.0f ? 255 : (uint8_t)(gf + 0.5f));
    *b = bf < 0.0f ? 0 : (bf > 255.0f ? 255 : (uint8_t)(bf + 0.5f));
}

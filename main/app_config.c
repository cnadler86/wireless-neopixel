#include "app_config.h"

#include <string.h>
#include <sdkconfig.h>
#include <esp_log.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "app_config";
static const char *NVS_NS = "np_cfg";

static SemaphoreHandle_t s_mutex = NULL;
static app_config_t s_cfg;

// Target-specific safe GPIO tables (excluding SPI flash & USB D-/D+ pins)
#if CONFIG_IDF_TARGET_ESP32C3
static const char *s_target_name = "ESP32-C3";
static const uint8_t s_default_led_pin = 8;
static const int s_boot_btn_pin = 9;
static const uint8_t s_valid_gpios[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 21};
static const uint8_t s_wakeup_gpios[] = {0, 1, 2, 3, 4, 5};
#elif CONFIG_IDF_TARGET_ESP32S3
static const char *s_target_name = "ESP32-S3";
static const uint8_t s_default_led_pin = 48;
static const int s_boot_btn_pin = 0;
static const uint8_t s_valid_gpios[] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
    21, 38, 39, 40, 41, 42, 45, 46, 47, 48
};
static const uint8_t s_wakeup_gpios[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 21
};
#elif CONFIG_IDF_TARGET_ESP32C6
static const char *s_target_name = "ESP32-C6";
static const uint8_t s_default_led_pin = 8;
static const int s_boot_btn_pin = 9;
static const uint8_t s_valid_gpios[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 14, 15, 18, 19, 20, 21, 22, 23
};
static const uint8_t s_wakeup_gpios[] = {0, 1, 2, 3, 4, 5, 6, 7};
#else
static const char *s_target_name = CONFIG_IDF_TARGET;
static const uint8_t s_default_led_pin = 2;
static const int s_boot_btn_pin = 0;
static const uint8_t s_valid_gpios[] = {
    2, 4, 5, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33
};
static const uint8_t s_wakeup_gpios[] = {0, 2, 4, 12, 13, 14, 15, 25, 26, 27, 32, 33};
#endif

const char *app_config_target_name(void)
{
    return s_target_name;
}

uint8_t app_config_default_led_pin(void)
{
    return s_default_led_pin;
}

int app_config_boot_button_pin(void)
{
    return s_boot_btn_pin;
}

const uint8_t *app_config_valid_gpios(size_t *count_out)
{
    if (count_out) *count_out = sizeof(s_valid_gpios) / sizeof(s_valid_gpios[0]);
    return s_valid_gpios;
}

const uint8_t *app_config_wakeup_gpios(size_t *count_out)
{
    if (count_out) *count_out = sizeof(s_wakeup_gpios) / sizeof(s_wakeup_gpios[0]);
    return s_wakeup_gpios;
}

bool app_config_is_valid_gpio(int pin)
{
    for (size_t i = 0; i < sizeof(s_valid_gpios) / sizeof(s_valid_gpios[0]); i++) {
        if ((int)s_valid_gpios[i] == pin) return true;
    }
    return false;
}

bool app_config_is_valid_wakeup_gpio(int pin)
{
    if (pin == -1) return true;
    for (size_t i = 0; i < sizeof(s_wakeup_gpios) / sizeof(s_wakeup_gpios[0]); i++) {
        if ((int)s_wakeup_gpios[i] == pin) return true;
    }
    return false;
}

static void set_defaults(app_config_t *c)
{
    memset(c, 0, sizeof(*c));
    strncpy(c->hostname, "wifi-neopixel", sizeof(c->hostname) - 1);
    c->led_pin = s_default_led_pin;
    c->led_count = 1;
    c->color_order = LED_ORDER_GRB;
    c->max_brightness = 255;
    c->boot_on = 1;
    c->default_r = 100;
    c->default_g = 100;
    c->default_b = 100;
    c->default_brightness = 255;
    c->default_timer_min = 0;
    c->timer_deep_sleep = 0;
    c->wakeup_pin = -1;
    strncpy(c->timezone, "CET-1CEST,M3.5.0,M10.5.0/3", sizeof(c->timezone) - 1);
}

static void read_str(nvs_handle_t h, const char *key, char *dst, size_t max_len)
{
    size_t len = max_len;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        // keep default
    }
}

esp_err_t app_config_init(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    set_defaults(&s_cfg);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        read_str(h, "wifi_ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
        read_str(h, "wifi_pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
        read_str(h, "hostname", s_cfg.hostname, sizeof(s_cfg.hostname));
        read_str(h, "timezone", s_cfg.timezone, sizeof(s_cfg.timezone));

        uint8_t u8 = 0;
        uint16_t u16 = 0;
        int8_t i8 = -1;

        if (nvs_get_u8(h, "led_pin", &u8) == ESP_OK && app_config_is_valid_gpio(u8)) {
            s_cfg.led_pin = u8;
        }
        if (nvs_get_u16(h, "led_count", &u16) == ESP_OK && u16 >= 1 && u16 <= APP_CONFIG_MAX_LED_COUNT) {
            s_cfg.led_count = u16;
        }
        if (nvs_get_u8(h, "color_order", &u8) == ESP_OK && u8 <= LED_ORDER_RGBW) {
            s_cfg.color_order = u8;
        }
        if (nvs_get_u8(h, "max_bright", &u8) == ESP_OK && u8 >= 1) {
            s_cfg.max_brightness = u8;
        }
        if (nvs_get_u8(h, "boot_on", &u8) == ESP_OK) {
            s_cfg.boot_on = u8 ? 1 : 0;
        }
        if (nvs_get_u8(h, "def_r", &u8) == ESP_OK) s_cfg.default_r = u8;
        if (nvs_get_u8(h, "def_g", &u8) == ESP_OK) s_cfg.default_g = u8;
        if (nvs_get_u8(h, "def_b", &u8) == ESP_OK) s_cfg.default_b = u8;
        if (nvs_get_u8(h, "def_bright", &u8) == ESP_OK && u8 >= 1) s_cfg.default_brightness = u8;
        if (nvs_get_u16(h, "def_timer", &u16) == ESP_OK) {
            s_cfg.default_timer_min = u16;
        }
        if (nvs_get_u8(h, "deep_sleep", &u8) == ESP_OK) {
            s_cfg.timer_deep_sleep = u8 ? 1 : 0;
        }
        if (nvs_get_i8(h, "wake_pin", &i8) == ESP_OK && app_config_is_valid_wakeup_gpio(i8)) {
            s_cfg.wakeup_pin = i8;
        }

        nvs_close(h);
        ESP_LOGI(TAG, "[%s] Loaded config: ssid='%s', host='%s', pin=%u, count=%u, order=%u, deep_sleep=%u",
                 s_target_name, s_cfg.wifi_ssid, s_cfg.hostname, s_cfg.led_pin, s_cfg.led_count,
                 s_cfg.color_order, s_cfg.timer_deep_sleep);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "[%s] No saved config found, using defaults (pin=%u, count=%u)",
                 s_target_name, s_cfg.led_pin, s_cfg.led_count);
    } else {
        ESP_LOGW(TAG, "nvs_open failed: %s", esp_err_to_name(err));
    }

    if (s_cfg.hostname[0] == '\0') {
        strncpy(s_cfg.hostname, "wifi-neopixel", sizeof(s_cfg.hostname) - 1);
    }

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

void app_config_get(app_config_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mutex);
}

bool app_config_has_wifi(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool has = (s_cfg.wifi_ssid[0] != '\0');
    xSemaphoreGive(s_mutex);
    return has;
}

esp_err_t app_config_save_wifi(const char *ssid, const char *pass, const char *hostname)
{
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_mutex);
        return err;
    }

    strncpy(s_cfg.wifi_ssid, ssid, sizeof(s_cfg.wifi_ssid) - 1);
    s_cfg.wifi_ssid[sizeof(s_cfg.wifi_ssid) - 1] = '\0';

    if (pass) {
        strncpy(s_cfg.wifi_pass, pass, sizeof(s_cfg.wifi_pass) - 1);
        s_cfg.wifi_pass[sizeof(s_cfg.wifi_pass) - 1] = '\0';
    } else {
        s_cfg.wifi_pass[0] = '\0';
    }

    if (hostname && hostname[0] != '\0') {
        strncpy(s_cfg.hostname, hostname, sizeof(s_cfg.hostname) - 1);
        s_cfg.hostname[sizeof(s_cfg.hostname) - 1] = '\0';
    }

    err = nvs_set_str(h, "wifi_ssid", s_cfg.wifi_ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "wifi_pass", s_cfg.wifi_pass);
    if (err == ESP_OK) err = nvs_set_str(h, "hostname", s_cfg.hostname);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Saved Wi-Fi config: ssid='%s', host='%s'", s_cfg.wifi_ssid, s_cfg.hostname);
    return err;
}

esp_err_t app_config_clear_wifi(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_erase_key(h, "wifi_ssid");
        nvs_erase_key(h, "wifi_pass");
        err = nvs_commit(h);
        nvs_close(h);
    }
    s_cfg.wifi_ssid[0] = '\0';
    s_cfg.wifi_pass[0] = '\0';
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Cleared Wi-Fi credentials");
    return err;
}

esp_err_t app_config_save_led(uint8_t pin,
                              uint16_t count,
                              uint8_t color_order,
                              uint8_t max_brightness,
                              uint8_t boot_on,
                              uint16_t default_timer_min,
                              uint8_t timer_deep_sleep,
                              int8_t wakeup_pin,
                              const char *timezone)
{
    if (!app_config_is_valid_gpio(pin)) return ESP_ERR_INVALID_ARG;
    if (count < 1 || count > APP_CONFIG_MAX_LED_COUNT) return ESP_ERR_INVALID_ARG;
    if (color_order > LED_ORDER_RGBW) return ESP_ERR_INVALID_ARG;
    if (max_brightness < 1) max_brightness = 1;
    if (!app_config_is_valid_wakeup_gpio(wakeup_pin)) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_mutex);
        return err;
    }

    s_cfg.led_pin = pin;
    s_cfg.led_count = count;
    s_cfg.color_order = color_order;
    s_cfg.max_brightness = max_brightness;
    s_cfg.boot_on = boot_on ? 1 : 0;
    s_cfg.default_timer_min = default_timer_min;
    s_cfg.timer_deep_sleep = timer_deep_sleep ? 1 : 0;
    s_cfg.wakeup_pin = wakeup_pin;
    if (timezone && timezone[0] != '\0') {
        strncpy(s_cfg.timezone, timezone, sizeof(s_cfg.timezone) - 1);
        s_cfg.timezone[sizeof(s_cfg.timezone) - 1] = '\0';
    }

    err = nvs_set_u8(h, "led_pin", s_cfg.led_pin);
    if (err == ESP_OK) err = nvs_set_u16(h, "led_count", s_cfg.led_count);
    if (err == ESP_OK) err = nvs_set_u8(h, "color_order", s_cfg.color_order);
    if (err == ESP_OK) err = nvs_set_u8(h, "max_bright", s_cfg.max_brightness);
    if (err == ESP_OK) err = nvs_set_u8(h, "boot_on", s_cfg.boot_on);
    if (err == ESP_OK) err = nvs_set_u16(h, "def_timer", s_cfg.default_timer_min);
    if (err == ESP_OK) err = nvs_set_u8(h, "deep_sleep", s_cfg.timer_deep_sleep);
    if (err == ESP_OK) err = nvs_set_i8(h, "wake_pin", s_cfg.wakeup_pin);
    if (err == ESP_OK) err = nvs_set_str(h, "timezone", s_cfg.timezone);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Saved LED config: pin=%u, count=%u, order=%u, max=%u, deep_sleep=%u, wake=%d",
             pin, count, color_order, max_brightness, timer_deep_sleep, wakeup_pin);
    return err;
}

esp_err_t app_config_save_default_color(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    if (brightness < 1) brightness = 1;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_mutex);
        return err;
    }

    s_cfg.default_r = r;
    s_cfg.default_g = g;
    s_cfg.default_b = b;
    s_cfg.default_brightness = brightness;

    err = nvs_set_u8(h, "def_r", r);
    if (err == ESP_OK) err = nvs_set_u8(h, "def_g", g);
    if (err == ESP_OK) err = nvs_set_u8(h, "def_b", b);
    if (err == ESP_OK) err = nvs_set_u8(h, "def_bright", brightness);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Saved default color/brightness: R=%u G=%u B=%u Br=%u", r, g, b, brightness);
    return err;
}

esp_err_t app_config_factory_reset(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    set_defaults(&s_cfg);
    xSemaphoreGive(s_mutex);
    ESP_LOGW(TAG, "App config factory reset complete");
    return ESP_OK;
}

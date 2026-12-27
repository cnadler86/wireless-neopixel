#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <soc/soc_caps.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include "app_config.h"
#include "button_handler.h"
#include "github_ota.h"
#include "led_controller.h"
#include "matter_bridge.h"
#include "timer_manager.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "app_main";

#define AP_FALLBACK_MAGIC 0xA55AF00DU
static RTC_NOINIT_ATTR uint32_t s_ap_fallback_magic;

static void on_led_state_changed(const led_state_t *state, led_change_source_t src)
{
    web_server_broadcast_state();
    if (src != LED_SRC_MATTER) {
        matter_bridge_sync_from_led(state);
    }
}

static void on_timer_tick(uint32_t remaining_sec)
{
    (void)remaining_sec;
    web_server_broadcast_state();
}

static void on_timer_timeout(bool deep_sleep)
{
    ESP_LOGI(TAG, "Timer expired -> fading out LEDs (deep_sleep=%d)", deep_sleep);
    led_controller_fade_out(800);

    if (deep_sleep) {
        app_config_t cfg;
        app_config_get(&cfg);

        ESP_LOGI(TAG, "Entering deep sleep (wakeup_pin=%d)...", cfg.wakeup_pin);
        web_server_stop();
        wifi_manager_stop_for_sleep();

        if (cfg.wakeup_pin >= 0 && app_config_is_valid_wakeup_gpio(cfg.wakeup_pin)) {
            gpio_num_t wp = (gpio_num_t)cfg.wakeup_pin;
#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
            gpio_config_t io = {};
            io.pin_bit_mask = (1ULL << wp);
            io.mode = GPIO_MODE_INPUT;
            io.pull_up_en = GPIO_PULLUP_ENABLE;
            io.pull_down_en = GPIO_PULLDOWN_DISABLE;
            gpio_config(&io);
            esp_deep_sleep_enable_gpio_wakeup(1ULL << wp, ESP_GPIO_WAKEUP_GPIO_LOW);
            ESP_LOGI(TAG, "Deep sleep GPIO wakeup enabled on GPIO %d (active low)", cfg.wakeup_pin);
#elif SOC_PM_SUPPORT_EXT0_WAKEUP
            rtc_gpio_init(wp);
            rtc_gpio_set_direction(wp, RTC_GPIO_MODE_INPUT_ONLY);
            rtc_gpio_pullup_en(wp);
            rtc_gpio_pulldown_dis(wp);
            esp_sleep_enable_ext0_wakeup(wp, 0);
            ESP_LOGI(TAG, "Deep sleep EXT0 wakeup enabled on GPIO %d (active low)", cfg.wakeup_pin);
#endif
        }

        vTaskDelay(pdMS_TO_TICKS(100));
        esp_deep_sleep_start();
    }
}

static void do_full_factory_reset(void)
{
    ESP_LOGW(TAG, "Performing full factory reset...");
    led_controller_flash_feedback(255, 0, 0, 4);
    app_config_factory_reset();
    s_ap_fallback_magic = 0;
    matter_bridge_factory_reset(); // reboots if Matter is running
    esp_restart();
}

static void sync_boot_button_binding(void);

static void on_button_event(button_event_t evt)
{
    if (evt == BUTTON_EVENT_SHORT_PRESS) {
        led_state_t st;
        led_controller_get_state(&st);
        led_controller_set_on(!st.on, LED_SRC_BUTTON);
    } else if (evt == BUTTON_EVENT_WIFI_RESET) {
        led_controller_flash_feedback(0, 80, 255, 3);
        app_config_clear_wifi();
        s_ap_fallback_magic = 0;
        esp_restart();
    } else if (evt == BUTTON_EVENT_FACTORY_RESET) {
        do_full_factory_reset();
    }
}

static void sync_boot_button_binding(void)
{
    app_config_t cfg;
    app_config_get(&cfg);
    int boot_pin = app_config_boot_button_pin();
    if (cfg.led_pin == boot_pin) {
        button_handler_deinit();
        ESP_LOGW(TAG, "NeoPixel uses GPIO %d -> BOOT button handler disabled", boot_pin);
    } else {
        button_handler_init(boot_pin, on_button_event);
    }
}

static void on_wifi_got_ip(const char *ip_str)
{
    app_config_t cfg;
    app_config_get(&cfg);
    ESP_LOGI(TAG, "=== Web UI ready: http://%s/  |  Config & Matter QR: http://%s/config ===", ip_str, ip_str);
    wifi_manager_register_http_mdns(cfg.hostname);
    matter_bridge_on_network_ready();
}

static void on_wifi_sta_failed(void)
{
    ESP_LOGW(TAG, "Wi-Fi STA failed repeatedly -> rebooting into temporary SoftAP setup mode");
    s_ap_fallback_magic = AP_FALLBACK_MAGIC;
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

// Lightweight USB-Serial-JTAG CLI for diagnostics & end-to-end verification
static void serial_cli_task(void *arg)
{
    char line[160];
    int pos = 0;

    while (1) {
        int ch = fgetc(stdin);
        if (ch == EOF) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (pos == 0) continue;
            line[pos] = '\0';
            pos = 0;

            if (strcmp(line, "status") == 0) {
                app_config_t cfg;
                led_state_t st;
                wifi_status_t ws;
                matter_info_t mi;
                app_config_get(&cfg);
                led_controller_get_state(&st);
                wifi_manager_get_status(&ws);
                matter_bridge_get_info(&mi);
                printf("\n--- STATUS ---\n");
                printf("Mode: %s | SSID: %s | IP: %s | RSSI: %d\n",
                       ws.mode == WIFI_MGR_MODE_AP ? "AP" : "STA",
                       ws.mode == WIFI_MGR_MODE_AP ? ws.ap_ssid : ws.ssid,
                       ws.ip_str, ws.rssi);
                printf("LED: pin=%u count=%u order=%u on=%d rgb=(%u,%u,%u) br=%u fx=%d\n",
                       cfg.led_pin, cfg.led_count, cfg.color_order, st.on, st.r, st.g, st.b, st.brightness, st.effect);
                printf("Timer: active=%d rem=%lus deep_sleep=%d\n",
                       timer_manager_is_active(), (unsigned long)timer_manager_get_remaining(), timer_manager_get_deep_sleep());
                printf("Matter: started=%d commissioned=%d fabrics=%u win=%d qr=%s code=%s\n",
                       mi.started, mi.commissioned, mi.fabric_count, mi.window_open, mi.qr_payload, mi.manual_code);
                printf("Heap: free=%lu B min=%lu B\n",
                       (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size());
                printf("--------------\n");
            } else if (strncmp(line, "color ", 6) == 0) {
                int r, g, b;
                if (sscanf(line + 6, "%d %d %d", &r, &g, &b) == 3) {
                    led_controller_set_on(true, LED_SRC_WEB);
                    led_controller_set_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b, LED_SRC_WEB);
                    printf("OK color=(%d,%d,%d)\n", r, g, b);
                }
            } else if (strncmp(line, "pin ", 4) == 0) {
                int p, n = 1;
                if (sscanf(line + 4, "%d %d", &p, &n) >= 1) {
                    app_config_t cfg;
                    app_config_get(&cfg);
                    if (app_config_save_led((uint8_t)p, (uint16_t)n, cfg.color_order, cfg.max_brightness,
                                            cfg.boot_on, cfg.default_timer_min, cfg.timer_deep_sleep,
                                            cfg.wakeup_pin, cfg.timezone) == ESP_OK &&
                        led_controller_reconfigure((uint8_t)p, (uint16_t)n, cfg.color_order, cfg.max_brightness) == ESP_OK) {
                        sync_boot_button_binding();
                        printf("OK pin=%d count=%d\n", p, n);
                    } else {
                        printf("ERR invalid pin/count\n");
                    }
                }
            } else if (strncmp(line, "wifi ", 5) == 0) {
                char ssid[33] = {0}, pass[65] = {0};
                int matched = sscanf(line + 5, "%32s %64s", ssid, pass);
                if (matched >= 1) {
                    app_config_t cfg;
                    app_config_get(&cfg);
                    app_config_save_wifi(ssid, matched == 2 ? pass : "", cfg.hostname);
                    s_ap_fallback_magic = 0;
                    printf("OK saved wifi '%s', rebooting...\n", ssid);
                    vTaskDelay(pdMS_TO_TICKS(400));
                    esp_restart();
                }
            } else if (strcmp(line, "ap") == 0) {
                app_config_clear_wifi();
                s_ap_fallback_magic = 0;
                printf("OK cleared wifi, rebooting to AP...\n");
                vTaskDelay(pdMS_TO_TICKS(400));
                esp_restart();
            } else if (strcmp(line, "reboot") == 0) {
                esp_restart();
            } else if (strcmp(line, "help") == 0) {
                printf("Commands: status | color R G B | pin GPIO [COUNT] | wifi SSID [PASS] | ap | reboot\n");
            }
        } else if (pos < (int)sizeof(line) - 1) {
            line[pos++] = (char)ch;
        }
    }
}

extern "C" void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // Confirm OTA image valid to prevent rollback after successful boot
    esp_ota_mark_app_valid_cancel_rollback();
    github_ota_init();

    esp_reset_reason_t reset_reason = esp_reset_reason();
    esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();
    ESP_LOGI(TAG, "=== wifi_neopixel booting (reset=%d, wakeup=%d, heap=%lu B) ===",
             reset_reason, wake_cause, (unsigned long)esp_get_free_heap_size());

    if (reset_reason == ESP_RST_POWERON || reset_reason == ESP_RST_EXT || reset_reason == ESP_RST_DEEPSLEEP) {
        s_ap_fallback_magic = 0;
    }

    ESP_ERROR_CHECK(app_config_init());
    app_config_t cfg;
    app_config_get(&cfg);

    ESP_ERROR_CHECK(led_controller_init(&cfg));
    led_controller_register_cb(on_led_state_changed);

    ESP_ERROR_CHECK(timer_manager_init(on_timer_tick, on_timer_timeout));
    if (cfg.default_timer_min > 0) {
        timer_manager_set_delay_min(cfg.default_timer_min, cfg.timer_deep_sleep != 0);
    }

    sync_boot_button_binding();

    web_server_cbs_t web_cbs = {
        .on_factory_reset = do_full_factory_reset,
        .on_led_reconfigured = sync_boot_button_binding,
    };

    bool force_ap = (s_ap_fallback_magic == AP_FALLBACK_MAGIC);
    s_ap_fallback_magic = 0;

    if (!app_config_has_wifi() || force_ap) {
        ESP_LOGI(TAG, "Starting in SoftAP Setup Mode (force_ap=%d)", force_ap);
        led_controller_set_ap_indicator(true);
        ESP_ERROR_CHECK(wifi_manager_start_ap(cfg.hostname));
        ESP_ERROR_CHECK(web_server_start(true, &web_cbs));
    } else {
        ESP_LOGI(TAG, "Starting in STA + Matter Mode (SSID='%s')", cfg.wifi_ssid);
        ESP_ERROR_CHECK(wifi_manager_prepare_sta(&cfg, on_wifi_got_ip, on_wifi_sta_failed));

        led_state_t st;
        led_controller_get_state(&st);
        ESP_ERROR_CHECK(matter_bridge_start(&st));

        ESP_ERROR_CHECK(web_server_start(false, &web_cbs));
        ESP_ERROR_CHECK(wifi_manager_connect_sta());
    }

    xTaskCreate(serial_cli_task, "serial_cli", 3072, NULL, 2, NULL);
    ESP_LOGI(TAG, "=== System ready (free heap: %lu B) ===", (unsigned long)esp_get_free_heap_size());
}

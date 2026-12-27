#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_MGR_MODE_NONE = 0,
    WIFI_MGR_MODE_AP   = 1,
    WIFI_MGR_MODE_STA  = 2,
} wifi_mgr_mode_t;

typedef struct {
    wifi_mgr_mode_t mode;
    bool            connected;
    char            ssid[33];
    char            ip_str[16];
    char            ap_ssid[33];
    char            hostname[33];
    int8_t          rssi;
} wifi_status_t;

typedef struct {
    char    ssid[33];
    int8_t  rssi;
    uint8_t authmode;
} wifi_scan_item_t;

typedef void (*wifi_got_ip_cb_t)(const char *ip_str);
typedef void (*wifi_sta_failed_cb_t)(void);

esp_err_t wifi_manager_init_base(void);
esp_err_t wifi_manager_start_ap(const char *hostname);
esp_err_t wifi_manager_prepare_sta(const app_config_t *cfg, wifi_got_ip_cb_t on_ip, wifi_sta_failed_cb_t on_fail);
esp_err_t wifi_manager_connect_sta(void);
void      wifi_manager_set_timezone(const char *tz);
void      wifi_manager_set_power_save(bool enable);
void      wifi_manager_register_http_mdns(const char *hostname);
void      wifi_manager_stop_for_sleep(void);

void      wifi_manager_get_status(wifi_status_t *out);
int       wifi_manager_scan(wifi_scan_item_t *items, int max_items);

#ifdef __cplusplus
}
#endif

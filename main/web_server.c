#include "web_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <qrcode.h>

#include "app_config.h"
#include "github_ota.h"
#include "led_controller.h"
#include "matter_bridge.h"
#include "timer_manager.h"
#include "wifi_manager.h"

static const char *TAG = "web_srv";

extern const uint8_t index_html_start[]  asm("_binary_index_html_start");
extern const uint8_t index_html_end[]    asm("_binary_index_html_end");
extern const uint8_t config_html_start[] asm("_binary_config_html_start");
extern const uint8_t config_html_end[]   asm("_binary_config_html_end");
extern const uint8_t setup_html_start[]  asm("_binary_setup_html_start");
extern const uint8_t setup_html_end[]    asm("_binary_setup_html_end");

static httpd_handle_t s_server = NULL;
static bool s_ap_mode = false;
static web_server_cbs_t s_cbs = {0};

static void delayed_reboot_task(void *arg)
{
    uint32_t ms = (uint32_t)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(ms ? ms : 800));
    esp_restart();
}

static void schedule_reboot(uint32_t ms)
{
    xTaskCreate(delayed_reboot_task, "reboot_t", 2048, (void *)(uintptr_t)ms, 5, NULL);
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status_str)
{
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }
    if (status_str) {
        httpd_resp_set_status(req, status_str);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, txt, strlen(txt));
    free(txt);
    return err;
}

static esp_err_t send_ok_msg(httpd_req_t *req, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    if (msg) cJSON_AddStringToObject(root, "message", msg);
    return send_json(req, root, NULL);
}

static esp_err_t send_err_msg(httpd_req_t *req, const char *http_status, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "error");
    cJSON_AddStringToObject(root, "message", msg ? msg : "error");
    return send_json(req, root, http_status);
}

static cJSON *read_json_body(httpd_req_t *req)
{
    int len = req->content_len;
    if (len <= 0 || len > 2048) return NULL;

    char *buf = malloc(len + 1);
    if (!buf) return NULL;

    int received = 0;
    while (received < len) {
        int r = httpd_req_recv(req, buf + received, len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(buf);
            return NULL;
        }
        received += r;
    }
    buf[len] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static char *build_state_json_str(void)
{
    led_state_t st;
    app_config_t cfg;
    led_controller_get_state(&st);
    app_config_get(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "on", st.on);
    cJSON_AddNumberToObject(root, "r", st.r);
    cJSON_AddNumberToObject(root, "g", st.g);
    cJSON_AddNumberToObject(root, "b", st.b);
    cJSON_AddNumberToObject(root, "brightness", st.brightness);
    cJSON_AddNumberToObject(root, "ct", st.color_temp_mireds);
    cJSON_AddNumberToObject(root, "effect", st.effect);
    cJSON_AddNumberToObject(root, "effect_speed", st.effect_speed);
    cJSON_AddNumberToObject(root, "effect_wait_ms", st.effect_wait_ms);
    cJSON_AddBoolToObject(root, "timer_active", timer_manager_is_active());
    cJSON_AddNumberToObject(root, "timer_remaining", timer_manager_get_remaining());
    cJSON_AddBoolToObject(root, "timer_deep_sleep", timer_manager_get_deep_sleep());
    cJSON_AddBoolToObject(root, "default_deep_sleep", cfg.timer_deep_sleep != 0);

    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return txt;
}

// --- Static page handlers ---

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    if (s_ap_mode) {
        return httpd_resp_send(req, (const char *)setup_html_start, setup_html_end - setup_html_start);
    }
    return httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start);
}

static esp_err_t config_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, (const char *)config_html_start, config_html_end - config_html_start);
}

// --- Config & System API ---

static esp_err_t api_config_get(httpd_req_t *req)
{
    app_config_t cfg;
    app_config_get(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "wifi_ssid", cfg.wifi_ssid);
    cJSON_AddStringToObject(root, "hostname", cfg.hostname);
    cJSON_AddNumberToObject(root, "led_pin", cfg.led_pin);
    cJSON_AddNumberToObject(root, "led_count", cfg.led_count);
    cJSON_AddNumberToObject(root, "color_order", cfg.color_order);
    cJSON_AddNumberToObject(root, "max_brightness", cfg.max_brightness);
    cJSON_AddNumberToObject(root, "boot_on", cfg.boot_on);
    cJSON_AddNumberToObject(root, "default_r", cfg.default_r);
    cJSON_AddNumberToObject(root, "default_g", cfg.default_g);
    cJSON_AddNumberToObject(root, "default_b", cfg.default_b);
    cJSON_AddNumberToObject(root, "default_brightness", cfg.default_brightness);
    cJSON_AddNumberToObject(root, "default_timer_min", cfg.default_timer_min);
    cJSON_AddNumberToObject(root, "timer_deep_sleep", cfg.timer_deep_sleep);
    cJSON_AddNumberToObject(root, "wakeup_pin", cfg.wakeup_pin);
    cJSON_AddStringToObject(root, "timezone", cfg.timezone);

    // Target-agnostic hardware metadata for dynamic UI rendering
    cJSON_AddStringToObject(root, "chip", app_config_target_name());
    cJSON_AddNumberToObject(root, "default_led_pin", app_config_default_led_pin());
    cJSON_AddNumberToObject(root, "boot_btn_pin", app_config_boot_button_pin());

    size_t gpio_cnt = 0;
    const uint8_t *gpios = app_config_valid_gpios(&gpio_cnt);
    cJSON *j_gpios = cJSON_CreateArray();
    for (size_t i = 0; i < gpio_cnt; i++) {
        cJSON_AddItemToArray(j_gpios, cJSON_CreateNumber(gpios[i]));
    }
    cJSON_AddItemToObject(root, "valid_gpios", j_gpios);

    size_t wake_cnt = 0;
    const uint8_t *wakes = app_config_wakeup_gpios(&wake_cnt);
    cJSON *j_wakes = cJSON_CreateArray();
    for (size_t i = 0; i < wake_cnt; i++) {
        cJSON_AddItemToArray(j_wakes, cJSON_CreateNumber(wakes[i]));
    }
    cJSON_AddItemToObject(root, "wakeup_gpios", j_wakes);

    return send_json(req, root, NULL);
}

static esp_err_t api_config_led_post(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (!root) return send_err_msg(req, "400 Bad Request", "Invalid JSON");

    app_config_t cur;
    app_config_get(&cur);

    int pin = cJSON_IsNumber(cJSON_GetObjectItem(root, "led_pin")) ? cJSON_GetObjectItem(root, "led_pin")->valueint : cur.led_pin;
    int count = cJSON_IsNumber(cJSON_GetObjectItem(root, "led_count")) ? cJSON_GetObjectItem(root, "led_count")->valueint : cur.led_count;
    int order = cJSON_IsNumber(cJSON_GetObjectItem(root, "color_order")) ? cJSON_GetObjectItem(root, "color_order")->valueint : cur.color_order;
    int max_b = cJSON_IsNumber(cJSON_GetObjectItem(root, "max_brightness")) ? cJSON_GetObjectItem(root, "max_brightness")->valueint : cur.max_brightness;
    int boot_on = cJSON_IsNumber(cJSON_GetObjectItem(root, "boot_on")) ? cJSON_GetObjectItem(root, "boot_on")->valueint : cur.boot_on;
    int def_tmr = cJSON_IsNumber(cJSON_GetObjectItem(root, "default_timer_min")) ? cJSON_GetObjectItem(root, "default_timer_min")->valueint : cur.default_timer_min;
    int ds = cJSON_IsNumber(cJSON_GetObjectItem(root, "timer_deep_sleep")) ? cJSON_GetObjectItem(root, "timer_deep_sleep")->valueint : cur.timer_deep_sleep;
    int wake = cJSON_IsNumber(cJSON_GetObjectItem(root, "wakeup_pin")) ? cJSON_GetObjectItem(root, "wakeup_pin")->valueint : cur.wakeup_pin;
    const char *tz = cJSON_IsString(cJSON_GetObjectItem(root, "timezone")) ? cJSON_GetObjectItem(root, "timezone")->valuestring : cur.timezone;

    if (!app_config_is_valid_gpio(pin)) {
        cJSON_Delete(root);
        return send_err_msg(req, "400 Bad Request", "Ungueltiger GPIO-Pin fuer dieses Board");
    }
    if (count < 1 || count > APP_CONFIG_MAX_LED_COUNT) {
        cJSON_Delete(root);
        return send_err_msg(req, "400 Bad Request", "LED-Anzahl muss zwischen 1 und 300 liegen");
    }

    esp_err_t err = app_config_save_led((uint8_t)pin, (uint16_t)count, (uint8_t)order, (uint8_t)max_b,
                                        (uint8_t)boot_on, (uint16_t)def_tmr, (uint8_t)ds, (int8_t)wake, tz);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "NVS Speichern fehlgeschlagen");
    }

    wifi_manager_set_timezone(tz);
    err = led_controller_reconfigure((uint8_t)pin, (uint16_t)count, (uint8_t)order, (uint8_t)max_b);
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "RMT Rekonfiguration fehlgeschlagen");
    }

    if (s_cbs.on_led_reconfigured) {
        s_cbs.on_led_reconfigured();
    }
    web_server_broadcast_state();

    return send_ok_msg(req, "LED config applied");
}

static esp_err_t api_save_color_post(httpd_req_t *req)
{
    led_state_t st;
    led_controller_get_state(&st);

    uint8_t r = st.r, g = st.g, b = st.b, bright = st.brightness;
    if (req->content_len > 0) {
        cJSON *root = read_json_body(req);
        if (root) {
            cJSON *jr = cJSON_GetObjectItem(root, "r");
            cJSON *jg = cJSON_GetObjectItem(root, "g");
            cJSON *jb = cJSON_GetObjectItem(root, "b");
            cJSON *jbr = cJSON_GetObjectItem(root, "brightness");
            if (cJSON_IsNumber(jr)) r = (uint8_t)(jr->valueint < 0 ? 0 : (jr->valueint > 255 ? 255 : jr->valueint));
            if (cJSON_IsNumber(jg)) g = (uint8_t)(jg->valueint < 0 ? 0 : (jg->valueint > 255 ? 255 : jg->valueint));
            if (cJSON_IsNumber(jb)) b = (uint8_t)(jb->valueint < 0 ? 0 : (jb->valueint > 255 ? 255 : jb->valueint));
            if (cJSON_IsNumber(jbr)) bright = (uint8_t)(jbr->valueint < 1 ? 1 : (jbr->valueint > 255 ? 255 : jbr->valueint));
            cJSON_Delete(root);
        }
    }

    esp_err_t err = app_config_save_default_color(r, g, b, bright);
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "Speichern fehlgeschlagen");
    }
    matter_bridge_sync_defaults(r, g, b, bright);
    return send_ok_msg(req, "Color and brightness saved");
}

static esp_err_t api_system_get(httpd_req_t *req)
{
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "chip", app_config_target_name());
    cJSON_AddStringToObject(root, "version", desc ? desc->version : "1.0.0");
    cJSON_AddNumberToObject(root, "free_heap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "min_free_heap", (double)esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));
    cJSON_AddStringToObject(root, "partition", running ? running->label : "unknown");
    cJSON_AddStringToObject(root, "wifi_ssid", ws.mode == WIFI_MGR_MODE_AP ? ws.ap_ssid : ws.ssid);
    cJSON_AddStringToObject(root, "ip", ws.ip_str);
    cJSON_AddNumberToObject(root, "rssi", ws.rssi);
    cJSON_AddStringToObject(root, "mode", ws.mode == WIFI_MGR_MODE_AP ? "ap" : "sta");
    return send_json(req, root, NULL);
}

// --- Wi-Fi API ---

static esp_err_t api_wifi_scan_get(httpd_req_t *req)
{
    wifi_scan_item_t items[15];
    int n = wifi_manager_scan(items, 15);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", items[i].ssid);
        cJSON_AddNumberToObject(o, "rssi", items[i].rssi);
        cJSON_AddBoolToObject(o, "auth", items[i].authmode != 0);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(req, arr, NULL);
}

static esp_err_t api_wifi_save_post(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (!root) return send_err_msg(req, "400 Bad Request", "Invalid JSON");

    cJSON *j_ssid = cJSON_GetObjectItem(root, "ssid");
    cJSON *j_pass = cJSON_GetObjectItem(root, "password");
    cJSON *j_host = cJSON_GetObjectItem(root, "hostname");

    if (!cJSON_IsString(j_ssid) || j_ssid->valuestring[0] == '\0') {
        cJSON_Delete(root);
        return send_err_msg(req, "400 Bad Request", "SSID darf nicht leer sein");
    }

    const char *pass = cJSON_IsString(j_pass) ? j_pass->valuestring : "";
    const char *host = cJSON_IsString(j_host) ? j_host->valuestring : "wifi-neopixel";

    esp_err_t err = app_config_save_wifi(j_ssid->valuestring, pass, host);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "Konnte WLAN nicht speichern");
    }

    esp_err_t resp = send_ok_msg(req, "Saved, rebooting...");
    schedule_reboot(900);
    return resp;
}

static esp_err_t api_wifi_reset_post(httpd_req_t *req)
{
    app_config_clear_wifi();
    esp_err_t resp = send_ok_msg(req, "Wi-Fi cleared, rebooting to AP...");
    schedule_reboot(700);
    return resp;
}

// --- Matter API + SVG QR Code ---

static esp_err_t api_matter_status_get(httpd_req_t *req)
{
    matter_info_t info;
    matter_bridge_get_info(&info);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "started", info.started);
    cJSON_AddBoolToObject(root, "commissioned", info.commissioned);
    cJSON_AddNumberToObject(root, "fabric_count", info.fabric_count);
    cJSON_AddBoolToObject(root, "window_open", info.window_open);
    cJSON_AddStringToObject(root, "qr_payload", info.qr_payload);
    cJSON_AddStringToObject(root, "manual_code", info.manual_code);
    cJSON_AddNumberToObject(root, "discriminator", info.discriminator);
    cJSON_AddNumberToObject(root, "passcode", (double)info.passcode);
    return send_json(req, root, NULL);
}

// Thread-safe context for esp_qrcode_generate callback (HTTP server is single-threaded)
static httpd_req_t *s_qr_req = NULL;

static void qr_svg_display_cb(esp_qrcode_handle_t qrcode)
{
    if (!s_qr_req) return;
    int size = esp_qrcode_get_size(qrcode);
    int border = 4;
    int total = size + border * 2;

    char hdr[192];
    int n = snprintf(hdr, sizeof(hdr),
                     "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 %d %d\" shape-rendering=\"crispEdges\">"
                     "<rect width=\"100%%\" height=\"100%%\" fill=\"#ffffff\"/>"
                     "<path fill=\"#000000\" d=\"",
                     total, total);
    httpd_resp_send_chunk(s_qr_req, hdr, n);

    char chunk[256];
    int pos = 0;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (esp_qrcode_get_module(qrcode, x, y)) {
                int w = snprintf(chunk + pos, sizeof(chunk) - pos, "M%d %dh1v1h-1z", x + border, y + border);
                if (pos + w >= (int)sizeof(chunk) - 24) {
                    httpd_resp_send_chunk(s_qr_req, chunk, pos);
                    pos = 0;
                    w = snprintf(chunk, sizeof(chunk), "M%d %dh1v1h-1z", x + border, y + border);
                }
                pos += w;
            }
        }
    }
    if (pos > 0) {
        httpd_resp_send_chunk(s_qr_req, chunk, pos);
    }

    const char *tail = "\"/></svg>";
    httpd_resp_send_chunk(s_qr_req, tail, strlen(tail));
    httpd_resp_send_chunk(s_qr_req, NULL, 0);
}

static esp_err_t api_matter_qr_svg_get(httpd_req_t *req)
{
    matter_info_t info;
    matter_bridge_get_info(&info);
    if (!info.started || info.qr_payload[0] == '\0') {
        httpd_resp_set_type(req, "image/svg+xml");
        const char *ph = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 200 200\">"
                         "<rect width=\"200\" height=\"200\" fill=\"#f1f5f9\"/>"
                         "<text x=\"100\" y=\"105\" text-anchor=\"middle\" font-family=\"sans-serif\" font-size=\"13\" fill=\"#475569\">Matter inaktiv (AP)</text></svg>";
        return httpd_resp_send(req, ph, strlen(ph));
    }

    httpd_resp_set_type(req, "image/svg+xml");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    s_qr_req = req;
    esp_qrcode_config_t cfg = {
        .display_func = qr_svg_display_cb,
        .max_qrcode_version = 6,
        .qrcode_ecc_level = ESP_QRCODE_ECC_MED,
    };
    esp_err_t err = esp_qrcode_generate(&cfg, info.qr_payload);
    s_qr_req = NULL;
    return err;
}

static esp_err_t api_matter_open_window_post(httpd_req_t *req)
{
    esp_err_t err = matter_bridge_open_commissioning_window(900);
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "Konnte Pairing-Fenster nicht oeffnen");
    }
    return send_ok_msg(req, "Window opened");
}

static esp_err_t api_matter_reset_post(httpd_req_t *req)
{
    esp_err_t err = matter_bridge_reset_fabrics();
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "Matter Reset fehlgeschlagen");
    }
    return send_ok_msg(req, "Matter fabrics cleared");
}

// --- OTA Update & System Actions ---

static esp_err_t api_ota_post(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        return send_err_msg(req, "400 Bad Request", "Leere OTA-Datei");
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        return send_err_msg(req, "500 Internal Server Error", "Keine OTA-Partition gefunden");
    }

    ESP_LOGI(TAG, "Starting OTA update to partition '%s' (%d bytes)...", update_part->label, req->content_len);

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return send_err_msg(req, "500 Internal Server Error", "esp_ota_begin fehlgeschlagen");
    }

    uint8_t *buf = malloc(1024);
    if (!buf) {
        esp_ota_abort(ota_handle);
        return send_err_msg(req, "500 Internal Server Error", "Kein RAM fuer OTA-Puffer");
    }

    int remaining = req->content_len;
    while (remaining > 0) {
        int to_read = remaining > 1024 ? 1024 : remaining;
        int r = httpd_req_recv(req, (char *)buf, to_read);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ESP_LOGE(TAG, "OTA recv error: %d", r);
            free(buf);
            esp_ota_abort(ota_handle);
            return send_err_msg(req, "500 Internal Server Error", "Empfangsfehler bei OTA");
        }
        err = esp_ota_write(ota_handle, buf, r);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            free(buf);
            esp_ota_abort(ota_handle);
            return send_err_msg(req, "500 Internal Server Error", "Flash-Schreibfehler");
        }
        remaining -= r;
    }
    free(buf);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        return send_err_msg(req, "400 Bad Request", "Ungueltige Firmware-Datei");
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return send_err_msg(req, "500 Internal Server Error", "Boot-Partition konnte nicht gesetzt werden");
    }

    ESP_LOGI(TAG, "OTA update succeeded! Scheduling reboot...");
    esp_err_t resp = send_ok_msg(req, "OTA OK, rebooting...");
    schedule_reboot(900);
    return resp;
}

static const char *gh_ota_state_str(github_ota_state_t s)
{
    switch (s) {
        case GH_OTA_CHECKING:    return "checking";
        case GH_OTA_AVAILABLE:   return "available";
        case GH_OTA_UP_TO_DATE:  return "up_to_date";
        case GH_OTA_DOWNLOADING: return "downloading";
        case GH_OTA_REBOOTING:   return "rebooting";
        case GH_OTA_ERROR:       return "error";
        default:                 return "idle";
    }
}

static esp_err_t api_ota_github_status_get(httpd_req_t *req)
{
    github_ota_status_t st;
    github_ota_get_status(&st);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", gh_ota_state_str(st.state));
    cJSON_AddStringToObject(root, "repo", GITHUB_OTA_REPO);
    cJSON_AddStringToObject(root, "current_version", st.current_version);
    cJSON_AddStringToObject(root, "latest_version", st.latest_version);
    cJSON_AddStringToObject(root, "published_at", st.published_at);
    cJSON_AddStringToObject(root, "notes", st.notes);
    cJSON_AddStringToObject(root, "error", st.error_msg);
    cJSON_AddNumberToObject(root, "progress", st.progress_pct);
    cJSON_AddNumberToObject(root, "bytes_read", (double)st.bytes_read);
    cJSON_AddNumberToObject(root, "total_bytes", (double)st.total_bytes);
    return send_json(req, root, NULL);
}

static esp_err_t api_ota_github_check_post(httpd_req_t *req)
{
    esp_err_t err = github_ota_start_check();
    if (err == ESP_ERR_INVALID_STATE) {
        return send_err_msg(req, "409 Conflict", "Update-Check oder Download laeuft bereits");
    }
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "Check konnte nicht gestartet werden");
    }
    return send_ok_msg(req, "Checking GitHub release...");
}

static esp_err_t api_ota_github_install_post(httpd_req_t *req)
{
    esp_err_t err = github_ota_start_install();
    if (err == ESP_ERR_INVALID_STATE) {
        return send_err_msg(req, "409 Conflict", "Bitte zuerst nach Update suchen (oder Update laeuft bereits)");
    }
    if (err != ESP_OK) {
        return send_err_msg(req, "500 Internal Server Error", "OTA-Start fehlgeschlagen");
    }
    return send_ok_msg(req, "GitHub OTA started");
}

static esp_err_t api_reboot_post(httpd_req_t *req)
{
    esp_err_t resp = send_ok_msg(req, "Rebooting...");
    schedule_reboot(600);
    return resp;
}

static void factory_reset_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    if (s_cbs.on_factory_reset) {
        s_cbs.on_factory_reset();
    } else {
        app_config_factory_reset();
        esp_restart();
    }
    vTaskDelete(NULL);
}

static esp_err_t api_factory_reset_post(httpd_req_t *req)
{
    esp_err_t resp = send_ok_msg(req, "Factory reset initiated...");
    xTaskCreate(factory_reset_task, "fact_rst", 3072, NULL, 5, NULL);
    return resp;
}

// --- WebSocket ---

static void ws_send_state_to_fd(int fd, const char *txt)
{
    if (!s_server || !txt) return;
    httpd_ws_frame_t pkt = {
        .final = true,
        .fragmented = false,
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)txt,
        .len = strlen(txt),
    };
    httpd_ws_send_frame_async(s_server, fd, &pkt);
}

static void ws_broadcast_work(void *arg)
{
    if (!s_server) return;
    size_t fds = 4;
    int client_fds[4];
    if (httpd_get_client_list(s_server, &fds, client_fds) != ESP_OK || fds == 0) {
        return;
    }

    char *txt = build_state_json_str();
    if (!txt) return;

    for (size_t i = 0; i < fds; i++) {
        if (httpd_ws_get_fd_info(s_server, client_fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) {
            ws_send_state_to_fd(client_fds[i], txt);
        }
    }
    free(txt);
}

void web_server_broadcast_state(void)
{
    if (!s_server) return;
    httpd_queue_work(s_server, ws_broadcast_work, NULL);
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        ESP_LOGI(TAG, "WebSocket client connected (fd=%d)", httpd_req_to_sockfd(req));
        char *txt = build_state_json_str();
        if (txt) {
            ws_send_state_to_fd(httpd_req_to_sockfd(req), txt);
            free(txt);
        }
        return ESP_OK;
    }

    httpd_ws_frame_t ws_pkt;
    memset(&ws_pkt, 0, sizeof(ws_pkt));
    ws_pkt.type = HTTPD_WS_TYPE_TEXT;

    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
    if (ret != ESP_OK || ws_pkt.len == 0 || ws_pkt.len > 512) {
        return ret;
    }

    uint8_t *buf = calloc(1, ws_pkt.len + 1);
    if (!buf) return ESP_ERR_NO_MEM;
    ws_pkt.payload = buf;

    ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) {
        free(buf);
        return ret;
    }

    if (ws_pkt.type == HTTPD_WS_TYPE_TEXT) {
        cJSON *root = cJSON_Parse((const char *)buf);
        if (root) {
            cJSON *jtype = cJSON_GetObjectItem(root, "type");
            if (cJSON_IsString(jtype)) {
                const char *t = jtype->valuestring;
                led_state_t st;
                led_controller_get_state(&st);

                if (strcmp(t, "toggle") == 0) {
                    led_controller_set_on(!st.on, LED_SRC_WEB);
                } else if (strcmp(t, "rgb") == 0) {
                    int r = cJSON_IsNumber(cJSON_GetObjectItem(root, "r")) ? cJSON_GetObjectItem(root, "r")->valueint : st.r;
                    int g = cJSON_IsNumber(cJSON_GetObjectItem(root, "g")) ? cJSON_GetObjectItem(root, "g")->valueint : st.g;
                    int b = cJSON_IsNumber(cJSON_GetObjectItem(root, "b")) ? cJSON_GetObjectItem(root, "b")->valueint : st.b;
                    led_controller_set_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b, LED_SRC_WEB);
                } else if (strcmp(t, "brightness") == 0) {
                    cJSON *jv = cJSON_GetObjectItem(root, "value");
                    if (cJSON_IsNumber(jv)) {
                        int v = jv->valueint;
                        if (v < 1) v = 1;
                        if (v > 255) v = 255;
                        led_controller_set_brightness((uint8_t)v, LED_SRC_WEB);
                    }
                } else if (strcmp(t, "ct") == 0) {
                    cJSON *jm = cJSON_GetObjectItem(root, "mireds");
                    if (cJSON_IsNumber(jm)) {
                        led_controller_set_color_temp((uint16_t)jm->valueint, LED_SRC_WEB);
                    }
                } else if (strcmp(t, "effect") == 0) {
                    int fx = cJSON_IsNumber(cJSON_GetObjectItem(root, "effect")) ? cJSON_GetObjectItem(root, "effect")->valueint : st.effect;
                    int sp = cJSON_IsNumber(cJSON_GetObjectItem(root, "speed")) ? cJSON_GetObjectItem(root, "speed")->valueint : st.effect_speed;
                    int wm = cJSON_IsNumber(cJSON_GetObjectItem(root, "wait_ms")) ? cJSON_GetObjectItem(root, "wait_ms")->valueint : st.effect_wait_ms;
                    if (fx >= 0 && fx <= LED_EFFECT_BREATH) {
                        led_controller_set_effect((led_effect_t)fx, (uint8_t)sp, (uint16_t)wm, LED_SRC_WEB);
                    }
                } else if (strcmp(t, "timer") == 0) {
                    cJSON *jtt = cJSON_GetObjectItem(root, "timer_type");
                    cJSON *jds = cJSON_GetObjectItem(root, "deep_sleep");
                    bool ds = cJSON_IsBool(jds) ? cJSON_IsTrue(jds) : false;
                    if (cJSON_IsString(jtt)) {
                        if (strcmp(jtt->valuestring, "cancel") == 0) {
                            timer_manager_cancel();
                        } else if (strcmp(jtt->valuestring, "delay") == 0) {
                            cJSON *jv = cJSON_GetObjectItem(root, "value");
                            if (cJSON_IsNumber(jv) && jv->valueint > 0) {
                                timer_manager_set_delay_min((uint32_t)jv->valueint, ds);
                            }
                        } else if (strcmp(jtt->valuestring, "time") == 0) {
                            cJSON *jv = cJSON_GetObjectItem(root, "value");
                            int hh = 0, mm = 0;
                            if (cJSON_IsString(jv) && sscanf(jv->valuestring, "%d:%d", &hh, &mm) == 2) {
                                timer_manager_set_time_hm(hh, mm, ds);
                            }
                        }
                    }
                }
            }
            cJSON_Delete(root);
        }
    }

    free(buf);
    return ESP_OK;
}

// Captive portal redirect handler for AP mode
static esp_err_t captive_redirect_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_server_start(bool ap_mode, const web_server_cbs_t *cbs)
{
    if (s_server) return ESP_OK;
    s_ap_mode = ap_mode;
    if (cbs) s_cbs = *cbs;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 26;
    cfg.stack_size = 6144;
    cfg.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        { "/",                        HTTP_GET,  root_get_handler,            NULL, false, false, NULL },
        { "/config",                  HTTP_GET,  config_get_handler,          NULL, false, false, NULL },
        { "/api/config",              HTTP_GET,  api_config_get,              NULL, false, false, NULL },
        { "/api/config/led",          HTTP_POST, api_config_led_post,         NULL, false, false, NULL },
        { "/api/save_color",          HTTP_POST, api_save_color_post,         NULL, false, false, NULL },
        { "/api/system",              HTTP_GET,  api_system_get,              NULL, false, false, NULL },
        { "/api/wifi/scan",           HTTP_GET,  api_wifi_scan_get,           NULL, false, false, NULL },
        { "/api/wifi/save",           HTTP_POST, api_wifi_save_post,          NULL, false, false, NULL },
        { "/api/wifi/reset",          HTTP_POST, api_wifi_reset_post,         NULL, false, false, NULL },
        { "/api/matter/status",       HTTP_GET,  api_matter_status_get,       NULL, false, false, NULL },
        { "/api/matter/qr.svg",       HTTP_GET,  api_matter_qr_svg_get,       NULL, false, false, NULL },
        { "/api/matter/open_window",  HTTP_POST, api_matter_open_window_post, NULL, false, false, NULL },
        { "/api/matter/reset",        HTTP_POST, api_matter_reset_post,       NULL, false, false, NULL },
        { "/api/ota",                 HTTP_POST, api_ota_post,                NULL, false, false, NULL },
        { "/api/ota/github/status",   HTTP_GET,  api_ota_github_status_get,   NULL, false, false, NULL },
        { "/api/ota/github/check",    HTTP_POST, api_ota_github_check_post,   NULL, false, false, NULL },
        { "/api/ota/github/install",  HTTP_POST, api_ota_github_install_post, NULL, false, false, NULL },
        { "/api/reboot",              HTTP_POST, api_reboot_post,             NULL, false, false, NULL },
        { "/api/factory_reset",       HTTP_POST, api_factory_reset_post,      NULL, false, false, NULL },
        { "/ws",                      HTTP_GET,  ws_handler,                  NULL, true,  false, NULL },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }

    if (ap_mode) {
        const httpd_uri_t cap = { "/*", HTTP_GET, captive_redirect_handler, NULL, false, false, NULL };
        httpd_register_uri_handler(s_server, &cap);
    }

    ESP_LOGI(TAG, "HTTP/WS server started on port 80 (ap_mode=%d)", ap_mode);
    return ESP_OK;
}

void web_server_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}

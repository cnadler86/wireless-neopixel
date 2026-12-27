#include "github_ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include <sdkconfig.h>
#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_https_ota.h>
#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "wifi_manager.h"

static const char *TAG = "gh_ota";

static SemaphoreHandle_t s_mutex = NULL;
static github_ota_status_t s_st;
static volatile bool s_busy = false;

static void set_error(const char *msg)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_st.state = GH_OTA_ERROR;
    strncpy(s_st.error_msg, msg ? msg : "Unbekannter Fehler", sizeof(s_st.error_msg) - 1);
    s_st.error_msg[sizeof(s_st.error_msg) - 1] = '\0';
    xSemaphoreGive(s_mutex);
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} http_buf_t;

static esp_err_t manifest_http_ev(esp_http_client_event_t *evt)
{
    http_buf_t *hb = (http_buf_t *)evt->user_data;
    if (!hb) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        size_t avail = hb->cap - 1 - hb->len;
        size_t copy = (size_t)evt->data_len < avail ? (size_t)evt->data_len : avail;
        if (copy > 0) {
            memcpy(hb->buf + hb->len, evt->data, copy);
            hb->len += copy;
            hb->buf[hb->len] = '\0';
        }
    }
    return ESP_OK;
}

static void check_task(void *arg)
{
    ESP_LOGI(TAG, "Checking GitHub release manifest: %s (free heap: %lu B)",
             GITHUB_OTA_MANIFEST_URL, (unsigned long)esp_get_free_heap_size());

    char *resp_buf = calloc(1, 2048);
    if (!resp_buf) {
        set_error("Nicht genug RAM fuer Update-Check");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    http_buf_t hb = { .buf = resp_buf, .len = 0, .cap = 2048 };

    esp_http_client_config_t cfg = {
        .url = GITHUB_OTA_MANIFEST_URL,
        .user_agent = "wifi-neopixel-esp",
        .timeout_ms = 12000,
        .disable_auto_redirect = false,
        .max_redirection_count = 5,
        .event_handler = manifest_http_ev,
        .user_data = &hb,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(resp_buf);
        set_error("HTTP-Client Init fehlgeschlagen");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Manifest fetch failed: %s", esp_err_to_name(err));
        free(resp_buf);
        set_error("GitHub nicht erreichbar (TLS/Netzwerkfehler)");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    if (status == 404) {
        free(resp_buf);
        set_error("Noch kein GitHub-Release mit latest.json vorhanden");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    if (status != 200 || hb.len == 0) {
        ESP_LOGE(TAG, "Manifest HTTP status=%d len=%u", status, (unsigned)hb.len);
        free(resp_buf);
        set_error("Ungueltige Antwort von GitHub");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    cJSON *root = cJSON_Parse(resp_buf);
    free(resp_buf);
    if (!root) {
        set_error("latest.json konnte nicht geparst werden");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    cJSON *j_ver = cJSON_GetObjectItem(root, "version");
    cJSON *j_pub = cJSON_GetObjectItem(root, "published_at");
    cJSON *j_notes = cJSON_GetObjectItem(root, "notes");
    cJSON *j_assets = cJSON_GetObjectItem(root, "assets");
    cJSON *j_url = j_assets ? cJSON_GetObjectItem(j_assets, CONFIG_IDF_TARGET) : NULL;

    if (!cJSON_IsString(j_ver) || !cJSON_IsString(j_url) || j_url->valuestring[0] == '\0') {
        cJSON_Delete(root);
        set_error("Kein OTA-Binary fuer Target '" CONFIG_IDF_TARGET "' im Release");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strncpy(s_st.latest_version, j_ver->valuestring, sizeof(s_st.latest_version) - 1);
    s_st.latest_version[sizeof(s_st.latest_version) - 1] = '\0';

    if (cJSON_IsString(j_pub)) {
        strncpy(s_st.published_at, j_pub->valuestring, sizeof(s_st.published_at) - 1);
    } else {
        s_st.published_at[0] = '\0';
    }
    if (cJSON_IsString(j_notes)) {
        strncpy(s_st.notes, j_notes->valuestring, sizeof(s_st.notes) - 1);
    } else {
        s_st.notes[0] = '\0';
    }
    strncpy(s_st.download_url, j_url->valuestring, sizeof(s_st.download_url) - 1);
    s_st.download_url[sizeof(s_st.download_url) - 1] = '\0';
    s_st.error_msg[0] = '\0';
    s_st.progress_pct = 0;

    if (strcmp(s_st.current_version, s_st.latest_version) == 0) {
        s_st.state = GH_OTA_UP_TO_DATE;
    } else {
        s_st.state = GH_OTA_AVAILABLE;
    }
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "GitHub OTA check OK: current='%s', latest='%s', url='%s'",
             s_st.current_version, s_st.latest_version, s_st.download_url);

    cJSON_Delete(root);
    s_busy = false;
    vTaskDelete(NULL);
}

static void install_task(void *arg)
{
    char url[256];
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strncpy(url, s_st.download_url, sizeof(url) - 1);
    url[sizeof(url) - 1] = '\0';
    s_st.state = GH_OTA_DOWNLOADING;
    s_st.progress_pct = 0;
    s_st.bytes_read = 0;
    s_st.total_bytes = 0;
    s_st.error_msg[0] = '\0';
    xSemaphoreGive(s_mutex);

    if (url[0] == '\0') {
        set_error("Keine Download-URL vorhanden (erst pruefen)");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Starting manual GitHub HTTPS OTA from: %s (free heap: %lu B)",
             url, (unsigned long)esp_get_free_heap_size());
    wifi_manager_set_power_save(false);

    esp_http_client_config_t http_cfg = {
        .url = url,
        .user_agent = "wifi-neopixel-esp",
        .timeout_ms = 20000,
        .disable_auto_redirect = false,
        .max_redirection_count = 5,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
    };

    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    esp_https_ota_handle_t ota_handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_begin failed: %s", esp_err_to_name(err));
        set_error("HTTPS-OTA Start fehlgeschlagen");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    int total = esp_https_ota_get_image_size(ota_handle);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_st.total_bytes = total > 0 ? (uint32_t)total : 0;
    xSemaphoreGive(s_mutex);

    while (1) {
        err = esp_https_ota_perform(ota_handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        int read = esp_https_ota_get_image_len_read(ota_handle);
        int pct = (total > 0) ? (int)((int64_t)read * 100 / total) : 0;
        if (pct > 99) pct = 99;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_st.bytes_read = read > 0 ? (uint32_t)read : 0;
        s_st.progress_pct = pct;
        xSemaphoreGive(s_mutex);
    }

    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(ota_handle)) {
        ESP_LOGE(TAG, "HTTPS-OTA download failed: %s", esp_err_to_name(err));
        esp_https_ota_abort(ota_handle);
        set_error("Download unterbrochen oder unvollstaendig");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    err = esp_https_ota_finish(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_finish failed: %s", esp_err_to_name(err));
        set_error("Firmware-Verifizierung fehlgeschlagen");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_st.progress_pct = 100;
    s_st.state = GH_OTA_REBOOTING;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "GitHub HTTPS OTA successful! Rebooting in 1.5s...");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

void github_ota_init(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memset(&s_st, 0, sizeof(s_st));
    s_st.state = GH_OTA_IDLE;
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc && desc->version[0]) {
        strncpy(s_st.current_version, desc->version, sizeof(s_st.current_version) - 1);
    } else {
        strncpy(s_st.current_version, "1.0.0", sizeof(s_st.current_version) - 1);
    }
    xSemaphoreGive(s_mutex);
}

void github_ota_get_status(github_ota_status_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_mutex);
}

esp_err_t github_ota_start_check(void)
{
    if (s_busy) return ESP_ERR_INVALID_STATE;
    s_busy = true;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_st.state = GH_OTA_CHECKING;
    s_st.error_msg[0] = '\0';
    xSemaphoreGive(s_mutex);

    if (xTaskCreate(check_task, "gh_ota_chk", 6144, NULL, 4, NULL) != pdPASS) {
        s_busy = false;
        set_error("Konnte Check-Task nicht starten");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t github_ota_start_install(void)
{
    if (s_busy) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool has_url = (s_st.download_url[0] != '\0');
    xSemaphoreGive(s_mutex);
    if (!has_url) return ESP_ERR_INVALID_STATE;

    s_busy = true;
    if (xTaskCreate(install_task, "gh_ota_inst", 6144, NULL, 5, NULL) != pdPASS) {
        s_busy = false;
        set_error("Konnte OTA-Task nicht starten");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

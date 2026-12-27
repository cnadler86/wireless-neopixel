#include "wifi_manager.h"

#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mdns.h>

static const char *TAG = "wifi_mgr";

static SemaphoreHandle_t s_mutex = NULL;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;

static wifi_mgr_mode_t s_mode = WIFI_MGR_MODE_NONE;
static bool s_connected = false;
static char s_ssid[33] = {0};
static char s_ip_str[16] = {0};
static char s_ap_ssid[33] = {0};
static char s_hostname[33] = "wifi-neopixel";
static int s_retry_count = 0;
static bool s_ever_connected = false;
static bool s_sntp_started = false;
static bool s_mdns_service_added = false;

static wifi_got_ip_cb_t s_on_ip = NULL;
static wifi_sta_failed_cb_t s_on_fail = NULL;

static TaskHandle_t s_dns_task = NULL;
static volatile bool s_dns_running = false;

#define MAX_INITIAL_RETRIES 8

// Minimal Captive Portal DNS server: responds to all A queries with 192.168.4.1
static void captive_dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket creation failed");
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS socket bind failed");
        close(sock);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Captive portal DNS server started on port 53");
    uint8_t buf[512];

    while (s_dns_running) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&client, &clen);
        if (len < 12) continue;

        // Build simple DNS A-record response pointing to 192.168.4.1
        buf[2] = 0x81; // QR=1, Opcode=0, AA=0, TC=0, RD=1
        buf[3] = 0x80; // RA=1, RCODE=0
        buf[6] = 0x00;
        buf[7] = 0x01; // ANCOUNT = 1
        buf[8] = 0x00;
        buf[9] = 0x00; // NSCOUNT = 0
        buf[10] = 0x00;
        buf[11] = 0x00; // ARCOUNT = 0

        // Skip question section to append answer
        int idx = 12;
        while (idx < len && buf[idx] != 0) {
            idx += buf[idx] + 1;
        }
        idx += 5; // null byte + QTYPE(2) + QCLASS(2)
        if (idx > len || idx + 16 > (int)sizeof(buf)) continue;

        uint8_t answer[16] = {
            0xC0, 0x0C,             // Name pointer to offset 12
            0x00, 0x01,             // Type A
            0x00, 0x01,             // Class IN
            0x00, 0x00, 0x00, 0x3C, // TTL 60s
            0x00, 0x04,             // RDLENGTH 4
            192, 168, 4, 1          // 192.168.4.1
        };
        memcpy(&buf[idx], answer, sizeof(answer));
        sendto(sock, buf, idx + sizeof(answer), 0, (struct sockaddr *)&client, clen);
    }

    close(sock);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static void start_sntp(void)
{
    if (s_sntp_started) return;
    s_sntp_started = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.cloudflare.com");
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP initialized");
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_CONNECTED) {
            ESP_LOGI(TAG, "Wi-Fi STA connected to AP");
            if (s_sta_netif) {
                esp_netif_create_ip6_linklocal(s_sta_netif);
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
            ESP_LOGW(TAG, "Wi-Fi STA disconnected (reason=%d, retry=%d)", disc ? disc->reason : -1, s_retry_count);
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_connected = false;
            s_ip_str[0] = '\0';
            xSemaphoreGive(s_mutex);

            if (!s_ever_connected && ++s_retry_count >= MAX_INITIAL_RETRIES) {
                ESP_LOGE(TAG, "Initial Wi-Fi connection failed %d times", s_retry_count);
                if (s_on_fail) s_on_fail();
                return;
            }
            // Note: In STA+Matter mode, CHIP ConnectivityManager drives automatic reconnection.
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "Got IPv4 address: %s", ip);

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_connected = true;
        s_ever_connected = true;
        s_retry_count = 0;
        strncpy(s_ip_str, ip, sizeof(s_ip_str) - 1);
        xSemaphoreGive(s_mutex);

        start_sntp();
        if (s_on_ip) s_on_ip(ip);
    } else if (base == IP_EVENT && id == IP_EVENT_GOT_IP6) {
        ip_event_got_ip6_t *ev = (ip_event_got_ip6_t *)data;
        ESP_LOGI(TAG, "Got IPv6 address: " IPV6STR, IPV62STR(ev->ip6_info.ip));
    }
}

esp_err_t wifi_manager_init_base(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    return ESP_OK;
}

void wifi_manager_set_timezone(const char *tz)
{
    if (tz && tz[0] != '\0') {
        setenv("TZ", tz, 1);
        tzset();
        ESP_LOGI(TAG, "Timezone set to: %s", tz);
    }
}

esp_err_t wifi_manager_start_ap(const char *hostname)
{
    ESP_ERROR_CHECK(wifi_manager_init_base());

    if (hostname && hostname[0] != '\0') {
        strncpy(s_hostname, hostname, sizeof(s_hostname) - 1);
    }

    if (!s_sta_netif) s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_ap_netif)  s_ap_netif  = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "NeoPixel-Setup-%02X%02X", mac[4], mac[5]);

    wifi_config_t ap_cfg = {0};
    strncpy((char *)ap_cfg.ap.ssid, s_ap_ssid, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = strlen(s_ap_ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    // APSTA allows scanning nearby Wi-Fi networks while hosting the setup AP
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_mode = WIFI_MGR_MODE_AP;
    s_connected = false;
    strncpy(s_ip_str, "192.168.4.1", sizeof(s_ip_str) - 1);
    xSemaphoreGive(s_mutex);

    s_dns_running = true;
    xTaskCreate(captive_dns_task, "cap_dns", 3072, NULL, 4, &s_dns_task);

    ESP_LOGI(TAG, "SoftAP started: SSID='%s' IP=192.168.4.1 (open network)", s_ap_ssid);
    return ESP_OK;
}

esp_err_t wifi_manager_prepare_sta(const app_config_t *cfg, wifi_got_ip_cb_t on_ip, wifi_sta_failed_cb_t on_fail)
{
    if (!cfg || cfg->wifi_ssid[0] == '\0') return ESP_ERR_INVALID_ARG;

    ESP_ERROR_CHECK(wifi_manager_init_base());
    wifi_manager_set_timezone(cfg->timezone);

    s_on_ip = on_ip;
    s_on_fail = on_fail;
    s_retry_count = 0;
    s_ever_connected = false;

    strncpy(s_ssid, cfg->wifi_ssid, sizeof(s_ssid) - 1);
    strncpy(s_hostname, cfg->hostname[0] ? cfg->hostname : "wifi-neopixel", sizeof(s_hostname) - 1);

    if (!s_sta_netif) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
    }
    if (s_sta_netif) {
        esp_netif_set_hostname(s_sta_netif, s_hostname);
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_GOT_IP6, &wifi_event_handler, NULL));

    wifi_config_t sta_cfg = {0};
    strncpy((char *)sta_cfg.sta.ssid, cfg->wifi_ssid, sizeof(sta_cfg.sta.ssid) - 1);
    strncpy((char *)sta_cfg.sta.password, cfg->wifi_pass, sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.threshold.authmode = (cfg->wifi_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta_cfg.sta.pmf_cfg.capable = true;
    sta_cfg.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    // Start with PS_NONE so mDNS/Matter commissioning has zero multicast packet loss;
    // matter_bridge enables WIFI_PS_MIN_MODEM once commissioned and window is closed.
    esp_wifi_set_ps(WIFI_PS_NONE);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_mode = WIFI_MGR_MODE_STA;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Wi-Fi STA prepared for SSID '%s' (hostname='%s')", s_ssid, s_hostname);
    return ESP_OK;
}

esp_err_t wifi_manager_connect_sta(void)
{
    ESP_LOGI(TAG, "Connecting to Wi-Fi SSID '%s'...", s_ssid);
    esp_err_t err = esp_wifi_connect();
    if (err == ESP_ERR_WIFI_CONN) {
        ESP_LOGI(TAG, "Wi-Fi STA already connecting/connected (driven by Matter)");
        return ESP_OK;
    }
    return err;
}

void wifi_manager_set_power_save(bool enable)
{
    wifi_ps_type_t ps = enable ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
    esp_wifi_set_ps(ps);
    ESP_LOGI(TAG, "Wi-Fi power save set to %s", enable ? "MIN_MODEM" : "NONE");
}

void wifi_manager_register_http_mdns(const char *hostname)
{
    if (s_mdns_service_added) return;
    // Note: esp_matter initializes mdns_init() and sets its own hostname for Matter DNS-SD.
    // Do NOT overwrite mdns_hostname_set here; only ensure mdns is initialized and add _http._tcp.
    esp_err_t err = mdns_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "mdns_init returned %s", esp_err_to_name(err));
        return;
    }
    const char *inst = (hostname && hostname[0]) ? hostname : "wifi-neopixel";
    mdns_txt_item_t txt[] = {
        { "path", "/" },
        { "config", "/config" },
    };
    if (mdns_service_add(inst, "_http", "_tcp", 80, txt, 2) == ESP_OK) {
        s_mdns_service_added = true;
        ESP_LOGI(TAG, "Registered mDNS _http._tcp service '%s'", inst);
    }
}

void wifi_manager_stop_for_sleep(void)
{
    s_dns_running = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
}

void wifi_manager_get_status(wifi_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    out->mode = s_mode;
    out->connected = s_connected;
    strncpy(out->ssid, s_ssid, sizeof(out->ssid) - 1);
    strncpy(out->ip_str, s_ip_str, sizeof(out->ip_str) - 1);
    strncpy(out->ap_ssid, s_ap_ssid, sizeof(out->ap_ssid) - 1);
    strncpy(out->hostname, s_hostname, sizeof(out->hostname) - 1);
    xSemaphoreGive(s_mutex);

    if (out->connected) {
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            out->rssi = ap_info.rssi;
        }
    }
}

static int cmp_scan_rssi(const void *a, const void *b)
{
    const wifi_scan_item_t *ia = (const wifi_scan_item_t *)a;
    const wifi_scan_item_t *ib = (const wifi_scan_item_t *)b;
    return (int)ib->rssi - (int)ia->rssi;
}

int wifi_manager_scan(wifi_scan_item_t *items, int max_items)
{
    if (!items || max_items <= 0) return 0;

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
        return 0;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) return 0;
    if (ap_num > 20) ap_num = 20;

    wifi_ap_record_t *recs = calloc(ap_num, sizeof(wifi_ap_record_t));
    if (!recs) return 0;

    if (esp_wifi_scan_get_ap_records(&ap_num, recs) != ESP_OK) {
        free(recs);
        return 0;
    }

    int count = 0;
    for (int i = 0; i < ap_num && count < max_items; i++) {
        if (recs[i].ssid[0] == '\0') continue;
        // Deduplicate by SSID, keeping strongest RSSI
        int dup = -1;
        for (int j = 0; j < count; j++) {
            if (strcmp(items[j].ssid, (const char *)recs[i].ssid) == 0) {
                dup = j;
                break;
            }
        }
        if (dup >= 0) {
            if (recs[i].rssi > items[dup].rssi) {
                items[dup].rssi = recs[i].rssi;
                items[dup].authmode = (uint8_t)recs[i].authmode;
            }
            continue;
        }
        strncpy(items[count].ssid, (const char *)recs[i].ssid, sizeof(items[count].ssid) - 1);
        items[count].ssid[sizeof(items[count].ssid) - 1] = '\0';
        items[count].rssi = recs[i].rssi;
        items[count].authmode = (uint8_t)recs[i].authmode;
        count++;
    }

    free(recs);
    qsort(items, count, sizeof(wifi_scan_item_t), cmp_scan_rssi);
    return count;
}

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GITHUB_OTA_REPO         "cnadler86/wireless-neopixel"
#define GITHUB_OTA_MANIFEST_URL "https://github.com/" GITHUB_OTA_REPO "/releases/latest/download/latest.json"

typedef enum {
    GH_OTA_IDLE = 0,
    GH_OTA_CHECKING,
    GH_OTA_AVAILABLE,
    GH_OTA_UP_TO_DATE,
    GH_OTA_DOWNLOADING,
    GH_OTA_REBOOTING,
    GH_OTA_ERROR,
} github_ota_state_t;

typedef struct {
    github_ota_state_t state;
    char     current_version[32];
    char     latest_version[32];
    char     published_at[32];
    char     notes[160];
    char     download_url[256];
    char     error_msg[96];
    int      progress_pct;       // 0..100
    uint32_t bytes_read;
    uint32_t total_bytes;
} github_ota_status_t;

void      github_ota_init(void);
void      github_ota_get_status(github_ota_status_t *out);
esp_err_t github_ota_start_check(void);
esp_err_t github_ota_start_install(void);

#ifdef __cplusplus
}
#endif

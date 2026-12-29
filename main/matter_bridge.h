#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "led_controller.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     started;
    bool     commissioned;
    uint8_t  fabric_count;
    bool     window_open;
    char     qr_payload[64];
    char     manual_code[32];
    uint16_t discriminator;
    uint32_t passcode;
} matter_info_t;

esp_err_t matter_bridge_start(const led_state_t *initial_state);
void      matter_bridge_on_network_ready(void);
void      matter_bridge_sync_from_led(const led_state_t *state);
void      matter_bridge_sync_defaults(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness);
void      matter_bridge_get_info(matter_info_t *out);
esp_err_t matter_bridge_open_commissioning_window(uint16_t timeout_sec);
esp_err_t matter_bridge_reset_fabrics(void);
void      matter_bridge_factory_reset(void);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*web_action_cb_t)(void);

typedef struct {
    web_action_cb_t on_factory_reset;
    web_action_cb_t on_led_reconfigured;
} web_server_cbs_t;

esp_err_t web_server_start(bool ap_mode, const web_server_cbs_t *cbs);
void      web_server_stop(void);
void      web_server_broadcast_state(void);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*timer_tick_cb_t)(uint32_t remaining_sec);
typedef void (*timer_timeout_cb_t)(bool deep_sleep);

esp_err_t timer_manager_init(timer_tick_cb_t on_tick, timer_timeout_cb_t on_timeout);
esp_err_t timer_manager_set_delay_min(uint32_t minutes, bool deep_sleep);
esp_err_t timer_manager_set_delay_sec(uint32_t seconds, bool deep_sleep);
esp_err_t timer_manager_set_time_hm(int hour, int minute, bool deep_sleep);
void      timer_manager_cancel(void);

bool      timer_manager_is_active(void);
uint32_t  timer_manager_get_remaining(void);
bool      timer_manager_get_deep_sleep(void);

#ifdef __cplusplus
}
#endif

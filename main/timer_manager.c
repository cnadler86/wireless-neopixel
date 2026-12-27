#include "timer_manager.h"

#include <time.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

static const char *TAG = "timer_mgr";

static SemaphoreHandle_t s_mutex = NULL;
static esp_timer_handle_t s_timer = NULL;
static timer_tick_cb_t s_on_tick = NULL;
static timer_timeout_cb_t s_on_timeout = NULL;

static bool s_active = false;
static uint32_t s_remaining = 0;
static bool s_deep_sleep = false;

static void timeout_worker_task(void *arg)
{
    bool deep_sleep = (bool)(uintptr_t)arg;
    if (s_on_timeout) {
        s_on_timeout(deep_sleep);
    }
    vTaskDelete(NULL);
}

static void timer_cb(void *arg)
{
    bool trigger_timeout = false;
    bool ds = false;
    uint32_t rem = 0;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_active && s_remaining > 0) {
        s_remaining--;
        rem = s_remaining;
        if (s_remaining == 0) {
            s_active = false;
            ds = s_deep_sleep;
            trigger_timeout = true;
            esp_timer_stop(s_timer);
        }
    } else {
        s_active = false;
        esp_timer_stop(s_timer);
    }
    xSemaphoreGive(s_mutex);

    if (s_on_tick) {
        s_on_tick(rem);
    }

    if (trigger_timeout) {
        ESP_LOGI(TAG, "Timer expired (deep_sleep=%d)", ds);
        xTaskCreate(timeout_worker_task, "tmr_timeout", 3072, (void *)(uintptr_t)ds, 5, NULL);
    }
}

esp_err_t timer_manager_init(timer_tick_cb_t on_tick, timer_timeout_cb_t on_timeout)
{
    s_on_tick = on_tick;
    s_on_timeout = on_timeout;
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    const esp_timer_create_args_t args = {
        .callback = timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "led_off_tmr",
        .skip_unhandled_events = true,
    };
    return esp_timer_create(&args, &s_timer);
}

esp_err_t timer_manager_set_delay_sec(uint32_t seconds, bool deep_sleep)
{
    if (seconds == 0 || seconds > 86400) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_timer_stop(s_timer);
    s_remaining = seconds;
    s_deep_sleep = deep_sleep;
    s_active = true;
    esp_err_t err = esp_timer_start_periodic(s_timer, 1000000ULL);
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Started timer: %lu s (deep_sleep=%d)", (unsigned long)seconds, deep_sleep);
    if (s_on_tick) s_on_tick(seconds);
    return err;
}

esp_err_t timer_manager_set_delay_min(uint32_t minutes, bool deep_sleep)
{
    if (minutes == 0 || minutes > 1440) {
        return ESP_ERR_INVALID_ARG;
    }
    return timer_manager_set_delay_sec(minutes * 60, deep_sleep);
}

esp_err_t timer_manager_set_time_hm(int hour, int minute, bool deep_sleep)
{
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        return ESP_ERR_INVALID_ARG;
    }

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    // Check if SNTP has synchronized (year > 2020)
    if (tm_now.tm_year < (2020 - 1900)) {
        ESP_LOGW(TAG, "System time not synchronized yet via SNTP");
        return ESP_ERR_INVALID_STATE;
    }

    struct tm tm_target = tm_now;
    tm_target.tm_hour = hour;
    tm_target.tm_min = minute;
    tm_target.tm_sec = 0;
    tm_target.tm_isdst = -1;

    time_t target = mktime(&tm_target);
    if (target <= now) {
        target += 24 * 3600;
    }

    uint32_t diff = (uint32_t)(target - now);
    ESP_LOGI(TAG, "Scheduled time timer for %02d:%02d (%lu s from now)", hour, minute, (unsigned long)diff);
    return timer_manager_set_delay_sec(diff, deep_sleep);
}

void timer_manager_cancel(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_timer) {
        esp_timer_stop(s_timer);
    }
    s_active = false;
    s_remaining = 0;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Timer cancelled");
    if (s_on_tick) s_on_tick(0);
}

bool timer_manager_is_active(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool a = s_active;
    xSemaphoreGive(s_mutex);
    return a;
}

uint32_t timer_manager_get_remaining(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t r = s_remaining;
    xSemaphoreGive(s_mutex);
    return r;
}

bool timer_manager_get_deep_sleep(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ds = s_deep_sleep;
    xSemaphoreGive(s_mutex);
    return ds;
}

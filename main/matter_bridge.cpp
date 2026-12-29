#include "matter_bridge.h"

#include <string.h>
#include <esp_log.h>
#include <esp_matter.h>
#include <esp_matter_console.h>
#include <app/server/CommissioningWindowManager.h>
#include <app/server/Dnssd.h>
#include <app/server/Server.h>
#include <setup_payload/OnboardingCodesUtil.h>
#include "wifi_manager.h"

using namespace esp_matter;
using namespace esp_matter::attribute;
using namespace esp_matter::endpoint;
using namespace chip::app::Clusters;

static const char *TAG = "matter_br";

static uint16_t s_light_endpoint_id = 0;
static bool s_started = false;
static bool s_updating_from_led = false;

// Track Matter's current state so we avoid echo loops and redundant updates
static bool     s_has_synced = false;
static bool     s_last_on = true;
static uint8_t  s_last_br = 254;
static uint8_t  s_last_hue = 0;      // 0..254
static uint8_t  s_last_sat = 0;      // 0..254
static uint16_t s_last_x = 24939;
static uint16_t s_last_y = 24701;

static uint8_t to_matter_level(uint8_t bright)
{
    return bright > 254 ? 254 : (bright < 1 ? 1 : bright);
}

static void refresh_operational_dnssd(void)
{
    auto &srv = chip::Server::GetInstance();
    if (srv.GetFabricTable().FabricCount() > 0 &&
        !srv.GetCommissioningWindowManager().IsCommissioningWindowOpen()) {
        chip::app::DnssdServer::Instance().StartServer(chip::Dnssd::CommissioningMode::kDisabled);
    }
}

static void push_matter_defaults_on_chip_thread(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness, bool set_on, bool on_val)
{
    s_updating_from_led = true;

    if (set_on) {
        esp_matter_attr_val_t val = esp_matter_bool(on_val);
        attribute::update(s_light_endpoint_id, OnOff::Id, OnOff::Attributes::OnOff::Id, &val);
        s_last_on = on_val;
    }

    uint8_t level = to_matter_level(brightness);
    esp_matter_attr_val_t val = esp_matter_nullable_uint8(level);
    attribute::update(s_light_endpoint_id, LevelControl::Id, LevelControl::Attributes::StartUpCurrentLevel::Id, &val);
    val = esp_matter_nullable_uint8(level);
    attribute::update(s_light_endpoint_id, LevelControl::Id, LevelControl::Attributes::OnLevel::Id, &val);
    val = esp_matter_nullable_uint8(level);
    attribute::update(s_light_endpoint_id, LevelControl::Id, LevelControl::Attributes::CurrentLevel::Id, &val);
    s_last_br = level;

    uint16_t h360 = 0;
    uint8_t s255 = 0, v255 = 0;
    led_rgb_to_hsv(r, g, b, &h360, &s255, &v255);
    uint8_t mh = (uint8_t)((uint32_t)h360 * 254U / 360U);
    uint8_t ms = (uint8_t)((uint32_t)s255 * 254U / 255U);

    val = esp_matter_uint8(mh);
    attribute::update(s_light_endpoint_id, ColorControl::Id, ColorControl::Attributes::CurrentHue::Id, &val);
    val = esp_matter_uint8(ms);
    attribute::update(s_light_endpoint_id, ColorControl::Id, ColorControl::Attributes::CurrentSaturation::Id, &val);
    s_last_hue = mh;
    s_last_sat = ms;
    s_has_synced = true;

    s_updating_from_led = false;
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    switch (event->Type) {
        case chip::DeviceLayer::DeviceEventType::kInterfaceIpAddressChanged:
            ESP_LOGI(TAG, "Matter: Interface IP address changed");
            if (s_started) {
                refresh_operational_dnssd();
            }
            break;
        case chip::DeviceLayer::DeviceEventType::kCommissioningSessionStarted:
            ESP_LOGI(TAG, "Matter: Commissioning session started (PASE)");
            break;
        case chip::DeviceLayer::DeviceEventType::kCommissioningSessionStopped:
            ESP_LOGI(TAG, "Matter: Commissioning session stopped");
            break;
        case chip::DeviceLayer::DeviceEventType::kCommissioningComplete:
            ESP_LOGI(TAG, "Matter: Commissioning complete!");
            // Keep PS_NONE so Apple Home / Matter multicast DNS-SD stays reliable
            wifi_manager_set_power_save(false);
            led_controller_flash_feedback(0, 255, 80, 2);
            break;
        case chip::DeviceLayer::DeviceEventType::kFailSafeTimerExpired:
            ESP_LOGW(TAG, "Matter: Commissioning failed, fail safe timer expired");
            break;
        case chip::DeviceLayer::DeviceEventType::kCommissioningWindowOpened:
            ESP_LOGI(TAG, "Matter: Commissioning window opened");
            wifi_manager_set_power_save(false);
            break;
        case chip::DeviceLayer::DeviceEventType::kCommissioningWindowClosed:
            ESP_LOGI(TAG, "Matter: Commissioning window closed");
            if (chip::Server::GetInstance().GetFabricTable().FabricCount() == 0) {
                // Keep uncommissioned devices always discoverable on-network
                ESP_LOGI(TAG, "Matter: Still uncommissioned -> auto-reopening On-Network window");
                chip::DeviceLayer::SystemLayer().ScheduleLambda([]() {
                    auto &srv = chip::Server::GetInstance();
                    auto &mgr = srv.GetCommissioningWindowManager();
                    if (srv.GetFabricTable().FabricCount() == 0 && !mgr.IsCommissioningWindowOpen()) {
                        CHIP_ERROR cerr = mgr.OpenBasicCommissioningWindow(
                            chip::System::Clock::Seconds32(900),
                            chip::CommissioningWindowAdvertisement::kDnssdOnly);
                        if (cerr != CHIP_NO_ERROR) {
                            ESP_LOGW(TAG, "Auto-reopen commissioning window failed: %" CHIP_ERROR_FORMAT, cerr.Format());
                        }
                    }
                });
            } else {
                wifi_manager_set_power_save(false);
                refresh_operational_dnssd();
            }
            break;
        case chip::DeviceLayer::DeviceEventType::kFabricCommitted:
            ESP_LOGI(TAG, "Matter: Fabric committed");
            break;
        case chip::DeviceLayer::DeviceEventType::kFabricRemoved:
            ESP_LOGI(TAG, "Matter: Fabric removed");
            if (chip::Server::GetInstance().GetFabricTable().FabricCount() == 0) {
                chip::CommissioningWindowManager &mgr = chip::Server::GetInstance().GetCommissioningWindowManager();
                if (!mgr.IsCommissioningWindowOpen()) {
                    CHIP_ERROR cerr = mgr.OpenBasicCommissioningWindow(
                        chip::System::Clock::Seconds32(900),
                        chip::CommissioningWindowAdvertisement::kDnssdOnly);
                    if (cerr != CHIP_NO_ERROR) {
                        ESP_LOGW(TAG, "Reopen commissioning window failed: %" CHIP_ERROR_FORMAT, cerr.Format());
                    }
                }
            }
            break;
        default:
            break;
    }
}

static esp_err_t app_identification_cb(identification::callback_type_t type,
                                       uint16_t endpoint_id,
                                       uint8_t effect_id,
                                       uint8_t effect_variant,
                                       void *priv_data)
{
    ESP_LOGI(TAG, "Matter identify callback: type=%d, ep=%u, effect=%u", type, endpoint_id, effect_id);
    if (type == identification::START) {
        led_controller_flash_feedback(255, 255, 255, 3);
    }
    return ESP_OK;
}

static esp_err_t app_attribute_update_cb(attribute::callback_type_t type,
                                         uint16_t endpoint_id,
                                         uint32_t cluster_id,
                                         uint32_t attribute_id,
                                         esp_matter_attr_val_t *val,
                                         void *priv_data)
{
    if (type != PRE_UPDATE) {
        return ESP_OK;
    }
    if (endpoint_id != s_light_endpoint_id || !val || s_updating_from_led) {
        return ESP_OK;
    }

    if (cluster_id == OnOff::Id && attribute_id == OnOff::Attributes::OnOff::Id) {
        s_last_on = val->val.b;
        ESP_LOGI(TAG, "Matter -> OnOff: %d", val->val.b);
        led_controller_set_on(val->val.b, LED_SRC_MATTER);
    } else if (cluster_id == LevelControl::Id && attribute_id == LevelControl::Attributes::CurrentLevel::Id) {
        uint8_t level = val->val.u8;
        if (level == 0xFF) {
            return ESP_OK; // ignore Matter null sentinel
        }
        if (level < 1) level = 1;
        if (level > 254) level = 254;
        s_last_br = level;
        ESP_LOGI(TAG, "Matter -> Level: %u", level);
        led_controller_set_brightness(level, LED_SRC_MATTER);
    } else if (cluster_id == ColorControl::Id) {
        if (attribute_id == ColorControl::Attributes::CurrentHue::Id) {
            s_last_hue = val->val.u8;
            uint16_t h360 = (uint16_t)((uint32_t)s_last_hue * 360U / 254U);
            uint8_t s255 = (uint8_t)((uint32_t)s_last_sat * 255U / 254U);
            ESP_LOGI(TAG, "Matter -> Hue=%u (h=%u, s=%u)", s_last_hue, h360, s255);
            led_controller_set_hsv(h360, s255, LED_SRC_MATTER);
        } else if (attribute_id == ColorControl::Attributes::CurrentSaturation::Id) {
            s_last_sat = val->val.u8;
            uint16_t h360 = (uint16_t)((uint32_t)s_last_hue * 360U / 254U);
            uint8_t s255 = (uint8_t)((uint32_t)s_last_sat * 255U / 254U);
            ESP_LOGI(TAG, "Matter -> Sat=%u (h=%u, s=%u)", s_last_sat, h360, s255);
            led_controller_set_hsv(h360, s255, LED_SRC_MATTER);
        } else if (attribute_id == ColorControl::Attributes::CurrentX::Id) {
            s_last_x = val->val.u16;
            led_controller_set_xy(s_last_x, s_last_y, LED_SRC_MATTER);
        } else if (attribute_id == ColorControl::Attributes::CurrentY::Id) {
            s_last_y = val->val.u16;
            led_controller_set_xy(s_last_x, s_last_y, LED_SRC_MATTER);
        } else if (attribute_id == ColorControl::Attributes::ColorTemperatureMireds::Id) {
            ESP_LOGI(TAG, "Matter -> ColorTemp: %u mireds", val->val.u16);
            led_controller_set_color_temp(val->val.u16, LED_SRC_MATTER);
        }
    }

    return ESP_OK;
}

esp_err_t matter_bridge_start(const led_state_t *initial_state)
{
    if (s_started) return ESP_OK;

    node::config_t node_config;
    node_t *node = node::create(&node_config, app_attribute_update_cb, app_identification_cb);
    if (!node) {
        ESP_LOGE(TAG, "Failed to create Matter node");
        return ESP_FAIL;
    }

    uint16_t h360 = 0;
    uint8_t s255 = 0, v255 = 255;
    bool init_on = true;
    uint8_t init_br = 254;
    if (initial_state) {
        init_on = initial_state->on;
        init_br = to_matter_level(initial_state->brightness);
        led_rgb_to_hsv(initial_state->r, initial_state->g, initial_state->b, &h360, &s255, &v255);
    }
    s_last_on = init_on;
    s_last_br = init_br;
    s_last_hue = (uint8_t)((uint32_t)h360 * 254U / 360U);
    s_last_sat = (uint8_t)((uint32_t)s255 * 254U / 255U);
    s_has_synced = false;

    extended_color_light::config_t light_config;
    light_config.on_off.on_off = init_on;
    light_config.on_off_lighting.start_up_on_off = nullptr;
    light_config.level_control.current_level = init_br;
    light_config.level_control.on_level = init_br;
    light_config.level_control_lighting.start_up_current_level = init_br;
    light_config.color_control.color_mode = (uint8_t)ColorControl::ColorMode::kCurrentHueAndCurrentSaturation;
    light_config.color_control.enhanced_color_mode = (uint8_t)ColorControl::EnhancedColorMode::kCurrentHueAndCurrentSaturation;
    light_config.color_control_color_temperature.color_temperature_mireds = 250;
    light_config.color_control_color_temperature.color_temp_physical_min_mireds = 153;
    light_config.color_control_color_temperature.color_temp_physical_max_mireds = 500;
    light_config.color_control_color_temperature.couple_color_temp_to_level_min_mireds = 153;
    light_config.color_control_color_temperature.start_up_color_temperature_mireds = nullptr;

    endpoint_t *ep = extended_color_light::create(node, &light_config, ENDPOINT_FLAG_NONE, nullptr);
    if (!ep) {
        ESP_LOGE(TAG, "Failed to create Extended Color Light endpoint");
        return ESP_FAIL;
    }

    // Add Hue/Saturation feature to Color Control cluster for universal ecosystem support
    cluster_t *cc_cluster = cluster::get(ep, ColorControl::Id);
    if (cc_cluster) {
        cluster::color_control::feature::hue_saturation::config_t hs_cfg;
        hs_cfg.current_hue = s_last_hue;
        hs_cfg.current_saturation = s_last_sat;
        cluster::color_control::feature::hue_saturation::add(cc_cluster, &hs_cfg);
    }

    s_light_endpoint_id = endpoint::get_id(ep);
    ESP_LOGI(TAG, "Created Extended Color Light endpoint id=%u", s_light_endpoint_id);

    // Guard against CHIP cluster init callbacks overwriting app defaults from stale chip-kvs
    s_updating_from_led = true;
    esp_err_t err = esp_matter::start(app_event_cb);
    s_updating_from_led = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_matter::start failed: %s", esp_err_to_name(err));
        return err;
    }

    s_started = true;

    // Force Matter's persisted startup & live attributes to match our NVS boot defaults
    if (initial_state) {
        led_state_t snap = *initial_state;
        chip::DeviceLayer::SystemLayer().ScheduleLambda([snap]() {
            push_matter_defaults_on_chip_thread(snap.r, snap.g, snap.b, snap.brightness, true, snap.on);
            ESP_LOGI(TAG, "Synced boot defaults to Matter (on=%d, level=%u, rgb=%u,%u,%u)",
                     snap.on, to_matter_level(snap.brightness), snap.r, snap.g, snap.b);
        });
    }

    // Print On-Network onboarding codes to serial log
    PrintOnboardingCodes(chip::RendezvousInformationFlags(chip::RendezvousInformationFlag::kOnNetwork));
    return ESP_OK;
}

void matter_bridge_on_network_ready(void)
{
    if (!s_started) return;
    chip::DeviceLayer::SystemLayer().ScheduleLambda([]() {
        auto &server = chip::Server::GetInstance();
        auto &mgr = server.GetCommissioningWindowManager();
        if (server.GetFabricTable().FabricCount() == 0 && !mgr.IsCommissioningWindowOpen()) {
            wifi_manager_set_power_save(false);
            CHIP_ERROR err = mgr.OpenBasicCommissioningWindow(
                chip::System::Clock::Seconds32(900),
                chip::CommissioningWindowAdvertisement::kDnssdOnly);
            if (err == CHIP_NO_ERROR) {
                ESP_LOGI(TAG, "Matter: Auto-opened 15-min On-Network commissioning window");
            } else {
                ESP_LOGW(TAG, "Matter: OpenBasicCommissioningWindow returned %" CHIP_ERROR_FORMAT, err.Format());
            }
        } else if (server.GetFabricTable().FabricCount() > 0) {
            // Stay in PS_NONE so Apple Home mDNS/CASE reconnect works reliably after power-on
            wifi_manager_set_power_save(false);
            refresh_operational_dnssd();
            ESP_LOGI(TAG, "Matter: Refreshed operational DNS-SD server (PS_NONE)");
        }
    });
}

void matter_bridge_sync_from_led(const led_state_t *state)
{
    if (!s_started || !state) return;

    led_state_t snap = *state;
    chip::DeviceLayer::SystemLayer().ScheduleLambda([snap]() {
        s_updating_from_led = true;

        if (!s_has_synced || s_last_on != snap.on) {
            esp_matter_attr_val_t val = esp_matter_bool(snap.on);
            attribute::update(s_light_endpoint_id, OnOff::Id, OnOff::Attributes::OnOff::Id, &val);
            s_last_on = snap.on;
        }

        uint8_t level = to_matter_level(snap.brightness);
        if (!s_has_synced || s_last_br != level) {
            esp_matter_attr_val_t val = esp_matter_nullable_uint8(level);
            attribute::update(s_light_endpoint_id, LevelControl::Id, LevelControl::Attributes::CurrentLevel::Id, &val);
            s_last_br = level;
        }

        uint16_t h360 = 0;
        uint8_t s255 = 0, v255 = 0;
        led_rgb_to_hsv(snap.r, snap.g, snap.b, &h360, &s255, &v255);
        uint8_t mh = (uint8_t)((uint32_t)h360 * 254U / 360U);
        uint8_t ms = (uint8_t)((uint32_t)s255 * 254U / 255U);

        if (!s_has_synced || s_last_hue != mh) {
            esp_matter_attr_val_t val = esp_matter_uint8(mh);
            attribute::update(s_light_endpoint_id, ColorControl::Id, ColorControl::Attributes::CurrentHue::Id, &val);
            s_last_hue = mh;
        }
        if (!s_has_synced || s_last_sat != ms) {
            esp_matter_attr_val_t val = esp_matter_uint8(ms);
            attribute::update(s_light_endpoint_id, ColorControl::Id, ColorControl::Attributes::CurrentSaturation::Id, &val);
            s_last_sat = ms;
        }

        s_has_synced = true;
        s_updating_from_led = false;
    });
}

void matter_bridge_sync_defaults(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    if (!s_started) return;

    chip::DeviceLayer::SystemLayer().ScheduleLambda([r, g, b, brightness]() {
        push_matter_defaults_on_chip_thread(r, g, b, brightness, false, false);
        ESP_LOGI(TAG, "Updated Matter startup defaults (level=%u, rgb=%u,%u,%u)",
                 to_matter_level(brightness), r, g, b);
    });
}

void matter_bridge_get_info(matter_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->started = s_started;
    if (!s_started) return;

    esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);

    auto &server = chip::Server::GetInstance();
    out->fabric_count = server.GetFabricTable().FabricCount();
    out->commissioned = (out->fabric_count > 0);
    out->window_open = server.GetCommissioningWindowManager().IsCommissioningWindowOpen();

    chip::RendezvousInformationFlags flags(chip::RendezvousInformationFlag::kOnNetwork);
    chip::PayloadContents payload;
    if (GetPayloadContents(payload, flags) == CHIP_NO_ERROR) {
        out->discriminator = payload.discriminator.GetLongValue();
        out->passcode = payload.setUpPINCode;

        char qr_buf[64] = {0};
        chip::MutableCharSpan qr_span(qr_buf, sizeof(qr_buf) - 1);
        if (GetQRCode(qr_span, payload) == CHIP_NO_ERROR) {
            strncpy(out->qr_payload, qr_span.data(), sizeof(out->qr_payload) - 1);
        }

        char manual_buf[32] = {0};
        chip::MutableCharSpan manual_span(manual_buf, sizeof(manual_buf) - 1);
        if (GetManualPairingCode(manual_span, payload) == CHIP_NO_ERROR) {
            // Format 11-digit code as XXXX-XXX-XXXX for readability
            if (manual_span.size() == 11) {
                snprintf(out->manual_code, sizeof(out->manual_code), "%.4s-%.3s-%.4s",
                         manual_span.data(), manual_span.data() + 4, manual_span.data() + 7);
            } else {
                strncpy(out->manual_code, manual_span.data(), sizeof(out->manual_code) - 1);
            }
        }
    }
}

esp_err_t matter_bridge_open_commissioning_window(uint16_t timeout_sec)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;
    if (timeout_sec < 180) timeout_sec = 180;
    if (timeout_sec > 900) timeout_sec = 900;

    esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
    auto &mgr = chip::Server::GetInstance().GetCommissioningWindowManager();
    if (mgr.IsCommissioningWindowOpen()) {
        return ESP_OK;
    }
    CHIP_ERROR err = mgr.OpenBasicCommissioningWindow(
        chip::System::Clock::Seconds32(timeout_sec),
        chip::CommissioningWindowAdvertisement::kDnssdOnly);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "OpenBasicCommissioningWindow failed: %" CHIP_ERROR_FORMAT, err.Format());
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Opened On-Network commissioning window for %u s", timeout_sec);
    return ESP_OK;
}

esp_err_t matter_bridge_reset_fabrics(void)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;

    esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
    auto &server = chip::Server::GetInstance();
    server.GetFabricTable().DeleteAllFabrics();
    auto &mgr = server.GetCommissioningWindowManager();
    if (!mgr.IsCommissioningWindowOpen()) {
        CHIP_ERROR cerr = mgr.OpenBasicCommissioningWindow(
            chip::System::Clock::Seconds32(900),
            chip::CommissioningWindowAdvertisement::kDnssdOnly);
        if (cerr != CHIP_NO_ERROR) {
            ESP_LOGW(TAG, "Reopen commissioning window after reset failed: %" CHIP_ERROR_FORMAT, cerr.Format());
        }
    }
    ESP_LOGW(TAG, "All Matter fabrics removed; commissioning window reopened");
    return ESP_OK;
}

void matter_bridge_factory_reset(void)
{
    if (s_started) {
        esp_matter::factory_reset();
    }
}

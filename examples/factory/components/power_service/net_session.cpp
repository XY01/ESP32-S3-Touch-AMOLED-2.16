#include "net_session.h"
#include "power_service.h"
#include "power_internal.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "system_status.hpp"
#include "tailscale_service.hpp"

namespace {

constexpr char TAG[] = "net_session";
constexpr char NVS_NAMESPACE[] = "power";
constexpr char NVS_KEY_NET_MODE[] = "net_mode";

constexpr uint32_t TS_STOP_WAIT_TIMEOUT_MS = 4000;
constexpr uint32_t TS_STOP_POLL_MS = 50;

const char *const CLIENT_NAMES[NET_CLIENT_COUNT] = {
    "Jot",
    "Orca",
    "OrcaBg",
    "WLAN",
    "ManualTS",
    "Serial",
};

struct State {
    portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    std::atomic_bool initialized{false};
    net_mode_t mode = NET_MODE_ON_DEMAND;
    net_level_t client_levels[NET_CLIENT_COUNT] = {};
    int64_t linger_deadline_us = 0;
    net_session_state_t state = NET_SESSION_OFF;
    net_level_t target_level = NET_LEVEL_NONE;
    uint32_t active_wifi_mask = 0;
    uint32_t active_ts_mask = 0;
    uint8_t active_lease_count = 0;
    bool has_saved_ssid = false;
    bool kicked_on_connect = false;
    bool autostart_applied = false;
    esp_timer_handle_t linger_timer = nullptr;
    esp_event_handler_instance_t ip_evt = nullptr;
    esp_event_handler_instance_t wifi_evt = nullptr;
};

State s_ns;

bool wifi_has_ipv4()
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta == nullptr) {
        return false;
    }
    esp_netif_ip_info_t ip = {};
    return esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0;
}

net_level_t compute_desired_locked(uint32_t *out_wifi_mask, uint32_t *out_ts_mask, uint8_t *out_count)
{
    uint32_t wifi_mask = 0;
    uint32_t ts_mask = 0;
    uint8_t count = 0;
    net_level_t max_level = NET_LEVEL_NONE;

    for (int i = 0; i < NET_CLIENT_COUNT; ++i) {
        const net_level_t lvl = s_ns.client_levels[i];
        if (lvl != NET_LEVEL_NONE) {
            ++count;
            wifi_mask |= (1u << i);
            if (lvl == NET_LEVEL_TAILSCALE) {
                ts_mask |= (1u << i);
            }
            if (lvl > max_level) {
                max_level = lvl;
            }
        }
    }

    if (s_ns.mode == NET_MODE_ALWAYS_ON && max_level < NET_LEVEL_WIFI) {
        max_level = NET_LEVEL_WIFI;
    }

    if (out_wifi_mask != nullptr) {
        *out_wifi_mask = wifi_mask;
    }
    if (out_ts_mask != nullptr) {
        *out_ts_mask = ts_mask;
    }
    if (out_count != nullptr) {
        *out_count = count;
    }
    return max_level;
}

void stop_linger_timer()
{
    if (s_ns.linger_timer != nullptr) {
        (void)esp_timer_stop(s_ns.linger_timer);
    }
}

void arm_linger_timer(uint32_t delay_ms)
{
    if (s_ns.linger_timer == nullptr) {
        return;
    }
    (void)esp_timer_stop(s_ns.linger_timer);
    if (delay_ms == 0) {
        return;
    }
    (void)esp_timer_start_once(s_ns.linger_timer, static_cast<uint64_t>(delay_ms) * 1000ULL);
}

void linger_timer_cb(void *arg)
{
    (void)arg;
    brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_LINGER_EXPIRED);
}

void net_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == IP_EVENT && (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_STA_LOST_IP)) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_SYNC);
    } else if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_STOP ||
                                      id == WIFI_EVENT_STA_DISCONNECTED)) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_SYNC);
    }
}

esp_err_t load_mode_from_nvs(net_mode_t *out_mode)
{
    *out_mode = NET_MODE_ON_DEMAND;
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    uint8_t val = 0;
    err = nvs_get_u8(nvs, NVS_KEY_NET_MODE, &val);
    nvs_close(nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    *out_mode = (val == NET_MODE_ALWAYS_ON) ? NET_MODE_ALWAYS_ON : NET_MODE_ON_DEMAND;
    return ESP_OK;
}

esp_err_t save_mode_to_nvs(net_mode_t mode)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(nvs, NVS_KEY_NET_MODE, static_cast<uint8_t>(mode));
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

void update_snapshot_state(net_session_state_t st, net_level_t target, bool has_ssid)
{
    portENTER_CRITICAL(&s_ns.lock);
    s_ns.state = st;
    s_ns.target_level = target;
    s_ns.has_saved_ssid = has_ssid;
    portEXIT_CRITICAL(&s_ns.lock);
}

void apply_wifi_ps_for_screen(bool screen_off)
{
    brookesia::system_status::Snapshot sys = {};
    if (brookesia::system_status::get_snapshot(sys) && sys.wifi_enabled) {
        (void)esp_wifi_set_ps(screen_off ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM);
    }
}

void log_state_change(net_session_state_t prev, net_session_state_t next, uint32_t wifi_mask)
{
    if (prev == next) {
        return;
    }
    char clients[64] = {};
    net_session_format_clients(wifi_mask, clients, sizeof(clients));
    ESP_LOGI(TAG, "state %s -> %s (leases=%s)",
             net_session_state_label(prev),
             net_session_state_label(next),
             clients);
}

} // namespace

namespace brookesia::power_internal {

void net_session_on_screen_state_changed(bool screen_off)
{
    apply_wifi_ps_for_screen(screen_off);
}

void net_session_mgr_step(uint32_t bits)
{
    if (!s_ns.initialized.load()) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    uint32_t wifi_mask = 0;
    uint32_t ts_mask = 0;
    uint8_t lease_count = 0;
    net_session_state_t prev_state = NET_SESSION_OFF;
    int64_t linger_deadline = 0;
    net_mode_t mode = NET_MODE_ON_DEMAND;

    portENTER_CRITICAL(&s_ns.lock);
    const net_level_t desired = compute_desired_locked(&wifi_mask, &ts_mask, &lease_count);
    s_ns.active_wifi_mask = wifi_mask;
    s_ns.active_ts_mask = ts_mask;
    s_ns.active_lease_count = lease_count;
    s_ns.target_level = desired;
    prev_state = s_ns.state;
    mode = s_ns.mode;
    if ((bits & EVT_NET_LINGER_EXPIRED) && desired == NET_LEVEL_NONE) {
        if (s_ns.linger_deadline_us > 0 && now_us >= s_ns.linger_deadline_us) {
            s_ns.linger_deadline_us = 0;
        }
    }
    linger_deadline = s_ns.linger_deadline_us;
    portEXIT_CRITICAL(&s_ns.lock);

    brookesia::system_status::Snapshot sys = {};
    (void)brookesia::system_status::get_snapshot(sys);
    brookesia::tailscale_service::Snapshot ts = {};
    (void)brookesia::tailscale_service::get_snapshot(ts);
    const bool has_ssid = brookesia::system_status::has_saved_wifi_credentials();

    if (desired >= NET_LEVEL_WIFI) {
        stop_linger_timer();
        portENTER_CRITICAL(&s_ns.lock);
        s_ns.linger_deadline_us = 0;
        portEXIT_CRITICAL(&s_ns.lock);

        if (!sys.wifi_enabled) {
            ESP_LOGI(TAG, "Starting Wi-Fi STA (on-demand, target=%d)", static_cast<int>(desired));
            const esp_err_t err = brookesia::system_status::set_wifi_runtime_enabled(true);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "set_wifi_runtime_enabled(true) failed: %s", esp_err_to_name(err));
            } else {
                (void)esp_wifi_set_ps(power_service_is_screen_off() ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM);
            }
            (void)brookesia::system_status::get_snapshot(sys);
        }

        if (!has_ssid) {
            s_ns.kicked_on_connect = false;
            update_snapshot_state(NET_SESSION_NO_WIFI_CREDS, desired, false);
            log_state_change(prev_state, NET_SESSION_NO_WIFI_CREDS, wifi_mask);
            return;
        }

        const bool has_ip = sys.wifi_enabled && sys.wifi_connected && wifi_has_ipv4();
        if (!has_ip) {
            s_ns.kicked_on_connect = false;
            update_snapshot_state(NET_SESSION_STARTING_WIFI, desired, true);
            log_state_change(prev_state, NET_SESSION_STARTING_WIFI, wifi_mask);
            return;
        }

        if (desired == NET_LEVEL_WIFI) {
            s_ns.kicked_on_connect = false;
            if (ts.enabled) {
                ESP_LOGI(TAG, "No Tailscale leases left; stopping Tailscale (keeping Wi-Fi)");
                (void)brookesia::tailscale_service::set_enabled(false);
            }
            update_snapshot_state(NET_SESSION_WIFI_READY, desired, true);
            log_state_change(prev_state, NET_SESSION_WIFI_READY, wifi_mask);
            return;
        }

        /* desired == NET_LEVEL_TAILSCALE */
        if (!ts.enabled) {
            ESP_LOGI(TAG, "Starting Tailscale VPN (Wi-Fi ready)");
            (void)brookesia::tailscale_service::set_enabled(true);
            (void)brookesia::tailscale_service::get_snapshot(ts);
        }

        if (ts.state == brookesia::tailscale_service::State::CONNECTED) {
            if (!s_ns.kicked_on_connect) {
                s_ns.kicked_on_connect = true;
                brookesia::tailscale_service::kick_priority_peer();
            }
            update_snapshot_state(NET_SESSION_TS_READY, desired, true);
            log_state_change(prev_state, NET_SESSION_TS_READY, wifi_mask);
        } else {
            s_ns.kicked_on_connect = false;
            update_snapshot_state(NET_SESSION_STARTING_TS, desired, true);
            log_state_change(prev_state, NET_SESSION_STARTING_TS, wifi_mask);
        }
        return;
    }

    /* desired == NET_LEVEL_NONE */
    s_ns.kicked_on_connect = false;
    if (mode == NET_MODE_ON_DEMAND && linger_deadline > now_us) {
        update_snapshot_state(NET_SESSION_LINGERING, NET_LEVEL_NONE, has_ssid);
        log_state_change(prev_state, NET_SESSION_LINGERING, wifi_mask);
        return;
    }

    /* Linger expired (or 0): sequential teardown Tailscale -> wait OFF -> Wi-Fi OFF. */
    stop_linger_timer();
    portENTER_CRITICAL(&s_ns.lock);
    s_ns.linger_deadline_us = 0;
    portEXIT_CRITICAL(&s_ns.lock);

    const bool need_ts_stop = ts.enabled || ts.state != brookesia::tailscale_service::State::OFF;
    const bool need_wifi_stop = sys.wifi_enabled;

    if (!need_ts_stop && !need_wifi_stop) {
        update_snapshot_state(NET_SESSION_OFF, NET_LEVEL_NONE, has_ssid);
        log_state_change(prev_state, NET_SESSION_OFF, wifi_mask);
        return;
    }

    update_snapshot_state(NET_SESSION_STOPPING, NET_LEVEL_NONE, has_ssid);
    log_state_change(prev_state, NET_SESSION_STOPPING, wifi_mask);

    if (need_ts_stop) {
        ESP_LOGI(TAG, "Sequential teardown step 1: stopping Tailscale...");
        (void)brookesia::tailscale_service::set_enabled(false);
        const int64_t wait_start = esp_timer_get_time();
        while ((esp_timer_get_time() - wait_start) < static_cast<int64_t>(TS_STOP_WAIT_TIMEOUT_MS) * 1000LL) {
            vTaskDelay(pdMS_TO_TICKS(TS_STOP_POLL_MS));
            portENTER_CRITICAL(&s_ns.lock);
            const net_level_t recheck = compute_desired_locked(nullptr, nullptr, nullptr);
            portEXIT_CRITICAL(&s_ns.lock);
            if (recheck >= NET_LEVEL_WIFI) {
                ESP_LOGI(TAG, "New lease arrived mid-teardown; keeping Wi-Fi warm and re-syncing");
                notify_mgr(EVT_NET_SYNC);
                return;
            }
            (void)brookesia::tailscale_service::get_snapshot(ts);
            if (ts.state == brookesia::tailscale_service::State::OFF) {
                break;
            }
        }
        if (ts.state != brookesia::tailscale_service::State::OFF) {
            ESP_LOGW(TAG, "Tailscale did not reach OFF within %lu ms (state=%s)",
                     static_cast<unsigned long>(TS_STOP_WAIT_TIMEOUT_MS),
                     brookesia::tailscale_service::state_label(ts.state));
        }
    }

    portENTER_CRITICAL(&s_ns.lock);
    const net_level_t final_check = compute_desired_locked(&wifi_mask, &ts_mask, &lease_count);
    portEXIT_CRITICAL(&s_ns.lock);
    if (final_check >= NET_LEVEL_WIFI) {
        ESP_LOGI(TAG, "New lease arrived before Wi-Fi stop; keeping Wi-Fi up");
        notify_mgr(EVT_NET_SYNC);
        return;
    }

    (void)brookesia::system_status::get_snapshot(sys);
    if (sys.wifi_enabled) {
        ESP_LOGI(TAG, "Sequential teardown step 2: stopping Wi-Fi STA...");
        const esp_err_t err = brookesia::system_status::set_wifi_runtime_enabled(false);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "set_wifi_runtime_enabled(false) failed: %s", esp_err_to_name(err));
        }
    }

    update_snapshot_state(NET_SESSION_OFF, NET_LEVEL_NONE, has_ssid);
    log_state_change(NET_SESSION_STOPPING, NET_SESSION_OFF, wifi_mask);
}

uint32_t net_session_mgr_suggested_wait_ms()
{
    net_session_state_t st = NET_SESSION_OFF;
    portENTER_CRITICAL(&s_ns.lock);
    st = s_ns.state;
    portEXIT_CRITICAL(&s_ns.lock);

    switch (st) {
    case NET_SESSION_STARTING_WIFI:
    case NET_SESSION_STARTING_TS:
    case NET_SESSION_STOPPING:
    case NET_SESSION_NO_WIFI_CREDS:
        return 250;
    case NET_SESSION_LINGERING:
    case NET_SESSION_WIFI_READY:
    case NET_SESSION_TS_READY:
        return 1000;
    case NET_SESSION_OFF:
    default:
        return 5000;
    }
}

} // namespace brookesia::power_internal

extern "C" {

esp_err_t net_session_init(void)
{
    if (s_ns.initialized.load()) {
        return ESP_OK;
    }

    net_mode_t saved_mode = NET_MODE_ON_DEMAND;
    (void)load_mode_from_nvs(&saved_mode);

    const esp_timer_create_args_t timer_args = {
        .callback = linger_timer_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ns_linger",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_ns.linger_timer);
    if (err != ESP_OK) {
        return err;
    }

    (void)esp_event_handler_instance_register(
        IP_EVENT, ESP_EVENT_ANY_ID, net_event_handler, nullptr, &s_ns.ip_evt);
    (void)esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, net_event_handler, nullptr, &s_ns.wifi_evt);

    portENTER_CRITICAL(&s_ns.lock);
    s_ns.mode = saved_mode;
    s_ns.has_saved_ssid = brookesia::system_status::has_saved_wifi_credentials();
    portEXIT_CRITICAL(&s_ns.lock);

    s_ns.initialized.store(true);

    err = power_service_ensure_mgr_task();
    if (err != ESP_OK) {
        return err;
    }

    brookesia::tailscale_service::Config ts_cfg = {};
    if (brookesia::tailscale_service::get_config(ts_cfg) == ESP_OK && ts_cfg.auto_start) {
        s_ns.autostart_applied = true;
        ESP_LOGI(TAG, "Tailscale auto_start enabled in NVS; acquiring boot lease");
        (void)net_session_acquire(NET_CLIENT_MANUAL_TS, NET_LEVEL_TAILSCALE);
    } else if (saved_mode == NET_MODE_ALWAYS_ON) {
        ESP_LOGI(TAG, "Initialized (mode=Always On)");
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_SYNC);
    } else {
        ESP_LOGI(TAG, "Initialized (mode=On-Demand, radio OFF)");
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_SYNC);
    }
    return ESP_OK;
}

esp_err_t net_session_acquire(net_client_t client, net_level_t level)
{
    if (client < 0 || client >= NET_CLIENT_COUNT ||
            (level != NET_LEVEL_NONE && level != NET_LEVEL_WIFI && level != NET_LEVEL_TAILSCALE)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (level == NET_LEVEL_NONE) {
        return net_session_release(client, NET_SESSION_DEFAULT_LINGER_MS);
    }

    bool cancel_linger = false;
    portENTER_CRITICAL(&s_ns.lock);
    s_ns.client_levels[client] = level;
    if (s_ns.linger_deadline_us != 0) {
        s_ns.linger_deadline_us = 0;
        cancel_linger = true;
    }
    compute_desired_locked(&s_ns.active_wifi_mask, &s_ns.active_ts_mask, &s_ns.active_lease_count);
    portEXIT_CRITICAL(&s_ns.lock);

    if (cancel_linger) {
        stop_linger_timer();
    }
    if (s_ns.initialized.load()) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_SYNC);
    }
    return ESP_OK;
}

esp_err_t net_session_release(net_client_t client, uint32_t linger_ms)
{
    if (client < 0 || client >= NET_CLIENT_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }

    const int64_t now_us = esp_timer_get_time();
    bool should_arm = false;
    uint32_t arm_ms = 0;

    portENTER_CRITICAL(&s_ns.lock);
    const net_level_t prev_lvl = s_ns.client_levels[client];
    s_ns.client_levels[client] = NET_LEVEL_NONE;
    const net_level_t desired = compute_desired_locked(
        &s_ns.active_wifi_mask, &s_ns.active_ts_mask, &s_ns.active_lease_count);
    if (desired == NET_LEVEL_NONE && s_ns.mode == NET_MODE_ON_DEMAND) {
        if (linger_ms == 0) {
            /* Only clear linger immediately if this release actually dropped a lease
             * or there was no longer linger already armed. */
            if (prev_lvl != NET_LEVEL_NONE && s_ns.linger_deadline_us <= now_us) {
                s_ns.linger_deadline_us = 0;
                arm_ms = 0;
                should_arm = true;
            }
        } else {
            const int64_t candidate = now_us + static_cast<int64_t>(linger_ms) * 1000LL;
            if (candidate > s_ns.linger_deadline_us) {
                s_ns.linger_deadline_us = candidate;
                arm_ms = linger_ms;
                should_arm = true;
            }
        }
    }
    portEXIT_CRITICAL(&s_ns.lock);

    if (should_arm) {
        if (arm_ms > 0) {
            arm_linger_timer(arm_ms);
        } else {
            stop_linger_timer();
        }
    }
    if (s_ns.initialized.load()) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_SYNC);
    }
    return ESP_OK;
}

esp_err_t net_session_set_mode(net_mode_t mode)
{
    if (mode != NET_MODE_ON_DEMAND && mode != NET_MODE_ALWAYS_ON) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = save_mode_to_nvs(mode);
    if (err != ESP_OK) {
        return err;
    }

    portENTER_CRITICAL(&s_ns.lock);
    s_ns.mode = mode;
    if (mode == NET_MODE_ALWAYS_ON) {
        s_ns.linger_deadline_us = 0;
    }
    portEXIT_CRITICAL(&s_ns.lock);

    if (mode == NET_MODE_ALWAYS_ON) {
        stop_linger_timer();
    }
    ESP_LOGI(TAG, "Network mode set to %s", net_session_mode_label(mode));
    if (s_ns.initialized.load()) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_NET_SYNC);
    }
    return ESP_OK;
}

net_mode_t net_session_get_mode(void)
{
    net_mode_t mode = NET_MODE_ON_DEMAND;
    portENTER_CRITICAL(&s_ns.lock);
    mode = s_ns.mode;
    portEXIT_CRITICAL(&s_ns.lock);
    return mode;
}

esp_err_t net_session_user_force_off(void)
{
    bool was_always_on = false;
    portENTER_CRITICAL(&s_ns.lock);
    s_ns.client_levels[NET_CLIENT_WLAN_UI] = NET_LEVEL_NONE;
    s_ns.client_levels[NET_CLIENT_MANUAL_TS] = NET_LEVEL_NONE;
    s_ns.linger_deadline_us = 0;
    if (s_ns.mode == NET_MODE_ALWAYS_ON) {
        s_ns.mode = NET_MODE_ON_DEMAND;
        was_always_on = true;
    }
    compute_desired_locked(&s_ns.active_wifi_mask, &s_ns.active_ts_mask, &s_ns.active_lease_count);
    portEXIT_CRITICAL(&s_ns.lock);

    stop_linger_timer();
    if (was_always_on) {
        (void)save_mode_to_nvs(NET_MODE_ON_DEMAND);
    }
    if (s_ns.initialized.load()) {
        brookesia::power_internal::notify_mgr(
            brookesia::power_internal::EVT_NET_SYNC | brookesia::power_internal::EVT_NET_LINGER_EXPIRED);
    }
    return ESP_OK;
}

void net_session_notify_autostart_changed(bool auto_start)
{
    if (!s_ns.initialized.load()) {
        return;
    }
    if (auto_start) {
        s_ns.autostart_applied = true;
        (void)net_session_acquire(NET_CLIENT_MANUAL_TS, NET_LEVEL_TAILSCALE);
    } else if (s_ns.autostart_applied) {
        s_ns.autostart_applied = false;
        (void)net_session_release(NET_CLIENT_MANUAL_TS, NET_SESSION_DEFAULT_LINGER_MS);
    }
}

esp_err_t net_session_wait_ready(
    net_level_t level,
    uint32_t timeout_ms,
    const volatile bool *abort_flag)
{
    if (level == NET_LEVEL_NONE) {
        return ESP_OK;
    }
    if (!s_ns.initialized.load()) {
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t start_us = esp_timer_get_time();
    const int64_t timeout_us = static_cast<int64_t>(timeout_ms > 0 ? timeout_ms : 15000U) * 1000LL;

    for (;;) {
        if (abort_flag != nullptr && *abort_flag) {
            return ESP_ERR_INVALID_STATE;
        }

        if (!brookesia::system_status::has_saved_wifi_credentials()) {
            return ESP_ERR_NOT_FOUND;
        }

        brookesia::system_status::Snapshot sys = {};
        (void)brookesia::system_status::get_snapshot(sys);
        const bool wifi_ok = sys.wifi_enabled && sys.wifi_connected && wifi_has_ipv4();

        if (level == NET_LEVEL_WIFI && wifi_ok) {
            return ESP_OK;
        }

        if (level == NET_LEVEL_TAILSCALE) {
            brookesia::tailscale_service::Snapshot ts = {};
            (void)brookesia::tailscale_service::get_snapshot(ts);
            if (wifi_ok && ts.state == brookesia::tailscale_service::State::CONNECTED) {
                return ESP_OK;
            }
            if (ts.state == brookesia::tailscale_service::State::NEEDS_LOGIN ||
                ts.state == brookesia::tailscale_service::State::AUTH_FAILED) {
                return ESP_ERR_INVALID_STATE;
            }
        }

        if ((esp_timer_get_time() - start_us) >= timeout_us) {
            return ESP_ERR_TIMEOUT;
        }

        vTaskDelay(pdMS_TO_TICKS(150));
    }
}

bool net_session_get_snapshot(net_session_snapshot_t *out)
{
    if (out == nullptr) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    const int64_t now_us = esp_timer_get_time();

    portENTER_CRITICAL(&s_ns.lock);
    out->initialized = s_ns.initialized.load();
    out->mode = s_ns.mode;
    out->state = s_ns.state;
    out->target_level = s_ns.target_level;
    out->active_lease_count = s_ns.active_lease_count;
    out->active_wifi_mask = s_ns.active_wifi_mask;
    out->active_ts_mask = s_ns.active_ts_mask;
    if (s_ns.linger_deadline_us > now_us) {
        out->linger_remaining_ms = static_cast<uint32_t>((s_ns.linger_deadline_us - now_us) / 1000LL);
    }
    out->has_saved_ssid = s_ns.has_saved_ssid;
    portEXIT_CRITICAL(&s_ns.lock);

    brookesia::system_status::Snapshot sys = {};
    if (brookesia::system_status::get_snapshot(sys)) {
        out->wifi_enabled = sys.wifi_enabled;
        out->wifi_connected = sys.wifi_connected;
    }
    brookesia::tailscale_service::Snapshot ts = {};
    if (brookesia::tailscale_service::get_snapshot(ts)) {
        out->ts_enabled = ts.enabled;
        out->ts_connected = (ts.state == brookesia::tailscale_service::State::CONNECTED);
    }
    return out->initialized;
}

const char *net_session_state_label(net_session_state_t state)
{
    switch (state) {
    case NET_SESSION_OFF:           return "OFF";
    case NET_SESSION_STARTING_WIFI: return "STARTING_WIFI";
    case NET_SESSION_WIFI_READY:    return "WIFI_READY";
    case NET_SESSION_STARTING_TS:   return "STARTING_TS";
    case NET_SESSION_TS_READY:      return "TS_READY";
    case NET_SESSION_LINGERING:     return "LINGERING";
    case NET_SESSION_STOPPING:      return "STOPPING";
    case NET_SESSION_NO_WIFI_CREDS: return "NO_WIFI_CREDS";
    default:                        return "UNKNOWN";
    }
}

const char *net_session_mode_label(net_mode_t mode)
{
    return (mode == NET_MODE_ALWAYS_ON) ? "Always On" : "On-Demand";
}

void net_session_format_clients(uint32_t mask, char *out, size_t out_size)
{
    if (out == nullptr || out_size == 0) {
        return;
    }
    if (mask == 0) {
        strlcpy(out, "Idle", out_size);
        return;
    }
    out[0] = '\0';
    size_t pos = 0;
    for (int i = 0; i < NET_CLIENT_COUNT; ++i) {
        if ((mask & (1u << i)) == 0) {
            continue;
        }
        const int n = snprintf(out + pos, out_size - pos, "%s%s",
                               pos > 0 ? ", " : "", CLIENT_NAMES[i]);
        if (n <= 0 || static_cast<size_t>(n) >= out_size - pos) {
            break;
        }
        pos += static_cast<size_t>(n);
    }
}

} // extern "C"

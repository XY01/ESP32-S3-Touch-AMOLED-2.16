/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tailscale_service.hpp"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "microlink.h"
#include "microlink_internal.h"
#include "nvs.h"
#include "storage_service.h"
#include "system_status.hpp"

namespace brookesia::tailscale_service {

namespace {

constexpr char TAG[] = "tailscale_svc";

constexpr char NVS_NAMESPACE[] = "tailscale";
constexpr char NVS_KEY_AUTH_KEY[] = "auth_key";
constexpr char NVS_KEY_DEVICE_NAME[] = "dev_name";
constexpr char NVS_KEY_AUTO_START[] = "auto_start";

constexpr char SD_CFG_PATH[] = STORAGE_SERVICE_MOUNT_POINT "/tailscale.cfg";
constexpr char SD_KEY_PATH[] = STORAGE_SERVICE_MOUNT_POINT "/tailscale_key.txt";
constexpr char DEFAULT_PRIORITY_PEER_IP[] = "100.92.148.41";

constexpr uint32_t WORKER_STACK_BYTES = 6144;
constexpr UBaseType_t WORKER_PRIO = 4;

enum NotificationBits : uint32_t {
    NOTIFY_SYNC = (1u << 0),
    NOTIFY_REBIND = (1u << 1),
    NOTIFY_RESTART = (1u << 2),
    NOTIFY_RESET_KEYS = (1u << 3),
};

void trim_inplace(char *s)
{
    if (s == nullptr) {
        return;
    }
    size_t len = strlen(s);
    while (len > 0 && isspace(static_cast<unsigned char>(s[len - 1]))) {
        s[--len] = '\0';
    }
    size_t start = 0;
    while (s[start] != '\0' && isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    if (start > 0) {
        memmove(s, s + start, len - start + 1);
    }
}

void format_auth_key_hint(const char *key, char *out, size_t out_size)
{
    if (out == nullptr || out_size == 0) {
        return;
    }
    if (key == nullptr || key[0] == '\0') {
        out[0] = '\0';
        return;
    }
    const size_t len = strlen(key);
    if (len <= 12) {
        snprintf(out, out_size, "Configured (%u)", static_cast<unsigned>(len));
        return;
    }
    const size_t prefix_len = (strncmp(key, "tskey-", 6) == 0) ? 6 : 4;
    snprintf(out, out_size, "%.*s...%s",
             static_cast<int>(prefix_len), key, key + (len - 4));
}

bool is_valid_hostname(const char *name)
{
    if (name == nullptr || name[0] == '\0') {
        return true; // Empty means default MAC-based hostname
    }
    const size_t len = strlen(name);
    if (len > 47) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        const bool ok = isalnum(ch) || ch == '-';
        if (!ok) {
            return false;
        }
    }
    return name[0] != '-' && name[len - 1] != '-';
}

bool wifi_has_ipv4()
{
    brookesia::system_status::Snapshot sys = {};
    if (brookesia::system_status::get_snapshot(sys) && (!sys.wifi_enabled || !sys.wifi_connected)) {
        return false;
    }
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta == nullptr) {
        return false;
    }
    esp_netif_ip_info_t ip = {};
    return esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0;
}

State map_ml_state(microlink_state_t s)
{
    switch (s) {
    case ML_STATE_IDLE:
        return State::STARTING;
    case ML_STATE_WIFI_WAIT:
        return State::WAITING_WIFI;
    case ML_STATE_CONNECTING:
        return State::CONNECTING;
    case ML_STATE_REGISTERING:
        return State::REGISTERING;
    case ML_STATE_CONNECTED:
        return State::CONNECTED;
    case ML_STATE_RECONNECTING:
        return State::RECONNECTING;
    case ML_STATE_AUTH_FAILED:
        return State::AUTH_FAILED;
    case ML_STATE_NEEDS_LOGIN:
        return State::NEEDS_LOGIN;
    case ML_STATE_ERROR:
    default:
        return State::ERROR;
    }
}

class Service {
public:
    esp_err_t init()
    {
        if (initialized_.load()) {
            return ESP_OK;
        }
        if (cfg_mutex_ == nullptr) {
            cfg_mutex_ = xSemaphoreCreateMutex();
            if (cfg_mutex_ == nullptr) {
                return ESP_ERR_NO_MEM;
            }
        }
        if (worker_mutex_ == nullptr) {
            worker_mutex_ = xSemaphoreCreateMutex();
            if (worker_mutex_ == nullptr) {
                return ESP_ERR_NO_MEM;
            }
        }
        if (ml_mutex_ == nullptr) {
            ml_mutex_ = xSemaphoreCreateMutex();
            if (ml_mutex_ == nullptr) {
                return ESP_ERR_NO_MEM;
            }
        }

        load_config_from_nvs();

        esp_err_t err = esp_event_handler_instance_register(
            IP_EVENT, IP_EVENT_STA_GOT_IP, &Service::net_event_handler, this, &ip_event_handle_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Register IP event handler failed: %s", esp_err_to_name(err));
            return err;
        }
        err = esp_event_handler_instance_register(
            WIFI_EVENT, WIFI_EVENT_STA_STOP, &Service::net_event_handler, this, &wifi_event_handle_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Register Wi-Fi event handler failed: %s", esp_err_to_name(err));
            esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_handle_);
            ip_event_handle_ = nullptr;
            return err;
        }

        initialized_.store(true);
        publish_config_to_snapshot();

        // Defer auto-start to net_session_init() so Wi-Fi and Tailscale are
        // coordinated together when config_.auto_start is true.
        ESP_LOGI(TAG, "Initialized (auto_start=%s; waiting for net_session)",
                 config_.auto_start ? "true" : "false");
        return ESP_OK;
    }

    esp_err_t set_enabled(bool enabled)
    {
        if (!initialized_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        // Query network/IP state before entering the spinlock: esp_netif APIs
        // perform blocking lwIP tcpip_thread IPC and must never run with
        // interrupts disabled.
        const bool has_ip = enabled ? wifi_has_ipv4() : false;
        desired_enabled_.store(enabled);
        portENTER_CRITICAL(&snap_mux_);
        snapshot_.enabled = enabled;
        if (enabled && snapshot_.state == State::OFF) {
            snapshot_.state = has_ip ? State::STARTING : State::WAITING_WIFI;
            strlcpy(snapshot_.status_detail,
                    has_ip ? "Starting..." : "Connect Wi-Fi in WLAN",
                    sizeof(snapshot_.status_detail));
        } else if (!enabled && snapshot_.state != State::OFF) {
            snapshot_.state = State::STOPPING;
            strlcpy(snapshot_.status_detail, "Stopping...", sizeof(snapshot_.status_detail));
        }
        portEXIT_CRITICAL(&snap_mux_);

        return notify_worker(NOTIFY_SYNC);
    }

    bool get_snapshot(Snapshot &out)
    {
        portENTER_CRITICAL(&snap_mux_);
        out = snapshot_;
        portEXIT_CRITICAL(&snap_mux_);
        return out.initialized;
    }

    esp_err_t get_config(Config &out)
    {
        if (!initialized_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        xSemaphoreTake(cfg_mutex_, portMAX_DELAY);
        out = config_;
        xSemaphoreGive(cfg_mutex_);
        return ESP_OK;
    }

    esp_err_t set_auth_key(const char *auth_key)
    {
        if (!initialized_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        char cleaned[sizeof(Config::auth_key)] = {};
        if (auth_key != nullptr) {
            strlcpy(cleaned, auth_key, sizeof(cleaned));
            trim_inplace(cleaned);
        }

        nvs_handle_t nvs = 0;
        esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
        if (err != ESP_OK) {
            return err;
        }
        if (cleaned[0] == '\0') {
            err = nvs_erase_key(nvs, NVS_KEY_AUTH_KEY);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK;
            }
        } else {
            err = nvs_set_str(nvs, NVS_KEY_AUTH_KEY, cleaned);
        }
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
        if (err != ESP_OK) {
            return err;
        }

        xSemaphoreTake(cfg_mutex_, portMAX_DELAY);
        strlcpy(config_.auth_key, cleaned, sizeof(config_.auth_key));
        xSemaphoreGive(cfg_mutex_);

        publish_config_to_snapshot();
        ESP_LOGI(TAG, "Auth key %s in NVS", cleaned[0] ? "updated" : "cleared");

        if (desired_enabled_.load()) {
            notify_worker(NOTIFY_RESTART);
        }
        return ESP_OK;
    }

    esp_err_t set_device_name(const char *device_name)
    {
        if (!initialized_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        char cleaned[sizeof(Config::device_name)] = {};
        if (device_name != nullptr) {
            strlcpy(cleaned, device_name, sizeof(cleaned));
            trim_inplace(cleaned);
        }
        if (!is_valid_hostname(cleaned)) {
            return ESP_ERR_INVALID_ARG;
        }

        nvs_handle_t nvs = 0;
        esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
        if (err != ESP_OK) {
            return err;
        }
        if (cleaned[0] == '\0') {
            err = nvs_erase_key(nvs, NVS_KEY_DEVICE_NAME);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK;
            }
        } else {
            err = nvs_set_str(nvs, NVS_KEY_DEVICE_NAME, cleaned);
        }
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
        if (err != ESP_OK) {
            return err;
        }

        xSemaphoreTake(cfg_mutex_, portMAX_DELAY);
        strlcpy(config_.device_name, cleaned, sizeof(config_.device_name));
        xSemaphoreGive(cfg_mutex_);

        publish_config_to_snapshot();
        ESP_LOGI(TAG, "Device name updated: %s",
                 cleaned[0] ? cleaned : microlink_default_device_name());

        if (desired_enabled_.load()) {
            notify_worker(NOTIFY_RESTART);
        }
        return ESP_OK;
    }

    esp_err_t set_auto_start(bool auto_start)
    {
        if (!initialized_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        nvs_handle_t nvs = 0;
        esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
        if (err != ESP_OK) {
            return err;
        }
        err = nvs_set_u8(nvs, NVS_KEY_AUTO_START, auto_start ? 1 : 0);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
        if (err != ESP_OK) {
            return err;
        }

        xSemaphoreTake(cfg_mutex_, portMAX_DELAY);
        config_.auto_start = auto_start;
        xSemaphoreGive(cfg_mutex_);

        publish_config_to_snapshot();
        ESP_LOGI(TAG, "Auto-start set to %s", auto_start ? "on" : "off");
        return ESP_OK;
    }

    esp_err_t import_config_from_sd(char *summary, size_t summary_size)
    {
        if (!initialized_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        auto set_summary = [&](const char *msg) {
            if (summary != nullptr && summary_size > 0) {
                strlcpy(summary, msg, summary_size);
            }
        };

        storage_service_lease_t lease = {};
        esp_err_t err = storage_service_acquire(&lease);
        if (err != ESP_OK) {
            set_summary("SD card unavailable");
            return err;
        }

        FILE *f = fopen(SD_CFG_PATH, "rb");
        bool is_cfg_file = (f != nullptr);
        if (f == nullptr) {
            f = fopen(SD_KEY_PATH, "rb");
        }
        if (f == nullptr) {
            storage_service_release(&lease);
            set_summary("No tailscale.cfg on SD");
            return ESP_ERR_NOT_FOUND;
        }

        char new_key[sizeof(Config::auth_key)] = {};
        char new_name[sizeof(Config::device_name)] = {};
        bool got_key = false;
        bool got_name = false;
        bool got_auto = false;
        bool new_auto = false;

        char line[192] = {};
        while (fgets(line, sizeof(line), f) != nullptr) {
            trim_inplace(line);
            if (line[0] == '\0' || line[0] == '#') {
                continue;
            }
            char *eq = strchr(line, '=');
            if (eq != nullptr && is_cfg_file) {
                *eq = '\0';
                char *k = line;
                char *v = eq + 1;
                trim_inplace(k);
                trim_inplace(v);
                // Strip optional surrounding quotes.
                const size_t vlen = strlen(v);
                if (vlen >= 2 && ((v[0] == '"' && v[vlen - 1] == '"') ||
                                  (v[0] == '\'' && v[vlen - 1] == '\''))) {
                    v[vlen - 1] = '\0';
                    ++v;
                }
                if (strcmp(k, "auth_key") == 0) {
                    strlcpy(new_key, v, sizeof(new_key));
                    got_key = true;
                } else if (strcmp(k, "device_name") == 0) {
                    strlcpy(new_name, v, sizeof(new_name));
                    got_name = true;
                } else if (strcmp(k, "auto_start") == 0) {
                    new_auto = (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 ||
                                strcmp(v, "yes") == 0 || strcmp(v, "on") == 0);
                    got_auto = true;
                }
            } else if (!got_key && strncmp(line, "tskey-", 6) == 0) {
                strlcpy(new_key, line, sizeof(new_key));
                got_key = true;
            }
        }
        fclose(f);
        storage_service_release(&lease);

        if (!got_key && !got_name && !got_auto) {
            set_summary("No valid fields in file");
            return ESP_ERR_INVALID_ARG;
        }
        if (got_name && !is_valid_hostname(new_name)) {
            set_summary("Invalid device_name in file");
            return ESP_ERR_INVALID_ARG;
        }
        if (got_key) {
            err = set_auth_key(new_key);
            if (err != ESP_OK) {
                set_summary("Failed to save auth key");
                return err;
            }
        }
        if (got_name) {
            err = set_device_name(new_name);
            if (err != ESP_OK) {
                set_summary("Failed to save device name");
                return err;
            }
        }
        if (got_auto) {
            err = set_auto_start(new_auto);
            if (err != ESP_OK) {
                set_summary("Failed to save auto-start");
                return err;
            }
        }

        if (got_key && got_name) {
            set_summary("Imported key & device name");
        } else if (got_key) {
            set_summary("Imported auth key to NVS");
        } else if (got_name) {
            set_summary("Imported device name");
        } else {
            set_summary("Imported Tailscale config");
        }
        return ESP_OK;
    }

    static void format_endpoint(uint32_t ip_hbo, uint16_t port, char *out, size_t out_size)
    {
        if (out == nullptr || out_size == 0) {
            return;
        }
        if (ip_hbo == 0 || port == 0) {
            out[0] = '\0';
            return;
        }
        snprintf(out, out_size, "%lu.%lu.%lu.%lu:%u",
                 static_cast<unsigned long>((ip_hbo >> 24) & 0xFFu),
                 static_cast<unsigned long>((ip_hbo >> 16) & 0xFFu),
                 static_cast<unsigned long>((ip_hbo >> 8) & 0xFFu),
                 static_cast<unsigned long>(ip_hbo & 0xFFu),
                 static_cast<unsigned>(port));
    }

    static int find_peer_slot_locked(microlink_t *ml, const char *hostname, const char *fallback_ip, bool *out_by_name)
    {
        if (out_by_name != nullptr) {
            *out_by_name = false;
        }
        if (ml == nullptr) {
            return -1;
        }
        uint32_t target_ip = 0;
        if (hostname != nullptr && hostname[0] != '\0') {
            target_ip = microlink_resolve(ml, hostname);
            if (target_ip != 0 && out_by_name != nullptr) {
                *out_by_name = true;
            }
        }
        if (target_ip == 0 && fallback_ip != nullptr && fallback_ip[0] != '\0') {
            target_ip = microlink_parse_ip(fallback_ip);
        }
        if (target_ip == 0) {
            return -1;
        }
        for (int i = 0; i < ml->peer_count && i < ML_MAX_PEERS; ++i) {
            const ml_peer_t *p = &ml->peers[i];
            if (p->active && p->vpn_ip == target_ip) {
                return i;
            }
        }
        return -1;
    }

    esp_err_t get_peer_diagnostics(
        const char *hostname,
        const char *fallback_ip,
        PeerDiagnostics &out)
    {
        out = {};
        if (!initialized_.load() || ml_mutex_ == nullptr) {
            return ESP_ERR_INVALID_STATE;
        }
        xSemaphoreTake(ml_mutex_, portMAX_DELAY);
        microlink_t *ml = ml_;
        if (ml != nullptr) {
            out.ts_connected = microlink_is_connected(ml);
            out.derp_connected = ml->derp.connected;
            out.wg_netif_up = (ml->wg_netif != nullptr);
            out.vpn_ip = microlink_get_vpn_ip(ml);
            if (out.vpn_ip != 0) {
                microlink_ip_to_str(out.vpn_ip, out.vpn_ip_str);
            }
            out.peer_count = ml->peer_count;
            int direct = 0;
            for (int i = 0; i < ml->peer_count && i < ML_MAX_PEERS; ++i) {
                if (ml->peers[i].active && ml->peers[i].has_direct_path) {
                    ++direct;
                }
            }
            out.direct_peer_count = direct;

            bool by_name = false;
            const int idx = find_peer_slot_locked(ml, hostname, fallback_ip, &by_name);
            if (idx >= 0) {
                const ml_peer_t *p = &ml->peers[idx];
                out.peer_found = true;
                out.resolved_by_name = by_name;
                out.peer_ip = p->vpn_ip;
                microlink_ip_to_str(p->vpn_ip, out.peer_ip_str);
                strlcpy(out.peer_hostname, p->hostname, sizeof(out.peer_hostname));
                out.peer_online = p->online;
                out.peer_direct_path = p->has_direct_path;
                format_endpoint(p->best_ip, p->best_port, out.peer_endpoint, sizeof(out.peer_endpoint));
                out.wg_peer_index = p->wg_peer_index;
                out.wg_session_up = ml_wg_mgr_peer_is_up(ml, p->vpn_ip);
                if (p->last_hs_kick_ms != 0) {
                    const uint64_t now_ms = ml_get_time_ms();
                    out.has_last_hs_kick = true;
                    out.last_hs_kick_age_ms = (now_ms >= p->last_hs_kick_ms)
                                                  ? static_cast<uint32_t>(now_ms - p->last_hs_kick_ms)
                                                  : 0;
                }
            }
        }
        xSemaphoreGive(ml_mutex_);
        return out.ts_connected ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

    esp_err_t ensure_peer_ready(
        const char *hostname,
        const char *fallback_ip,
        uint32_t timeout_ms,
        const volatile bool *abort_flag,
        char *out_ip_str,
        size_t out_ip_str_size)
    {
        if (!initialized_.load() || ml_mutex_ == nullptr) {
            return ESP_ERR_INVALID_STATE;
        }
        if (out_ip_str == nullptr || out_ip_str_size < 16) {
            return ESP_ERR_INVALID_ARG;
        }
        out_ip_str[0] = '\0';

        const TickType_t start_tick = xTaskGetTickCount();
        const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms : 15000);
        uint32_t next_handshake_ms = 0;
        bool triggered_once = false;

        for (;;) {
            if (abort_flag != nullptr && *abort_flag) {
                return ESP_ERR_INVALID_STATE;
            }

            bool connected = false;
            bool peer_found = false;
            bool peer_up = false;
            bool peer_online = false;
            bool peer_direct = false;
            bool derp_up = false;
            int peer_count = 0;
            int wg_idx = -1;
            uint32_t peer_ip = 0;
            char ep[24] = {};
            const uint32_t elapsed_ms = pdTICKS_TO_MS(xTaskGetTickCount() - start_tick);

            xSemaphoreTake(ml_mutex_, portMAX_DELAY);
            microlink_t *ml = ml_;
            if (ml != nullptr && microlink_is_connected(ml)) {
                connected = true;
                derp_up = ml->derp.connected;
                peer_count = ml->peer_count;
                bool by_name = false;
                const int idx = find_peer_slot_locked(ml, hostname, fallback_ip, &by_name);
                if (idx >= 0) {
                    const ml_peer_t *p = &ml->peers[idx];
                    peer_found = true;
                    peer_ip = p->vpn_ip;
                    peer_online = p->online;
                    peer_direct = p->has_direct_path;
                    wg_idx = p->wg_peer_index;
                    format_endpoint(p->best_ip, p->best_port, ep, sizeof(ep));
                    peer_up = ml_wg_mgr_peer_is_up(ml, peer_ip);
                    if (!peer_up && (!triggered_once || elapsed_ms >= next_handshake_ms)) {
                        esp_err_t hs_err = ml_wg_mgr_post_request(
                            ml, ml_peer_update_t::ML_PEER_REQ_HANDSHAKE, peer_ip);
                        ml_wg_mgr_wake(ml);
                        if (hs_err != ESP_OK) {
                            ESP_LOGW(TAG, "Handshake request failed: %s", esp_err_to_name(hs_err));
                        }
                        triggered_once = true;
                        next_handshake_ms = elapsed_ms + 4000;
                    }
                }
            }
            xSemaphoreGive(ml_mutex_);

            if (!connected) {
                Snapshot snap = {};
                portENTER_CRITICAL(&snap_mux_);
                snap = snapshot_;
                portEXIT_CRITICAL(&snap_mux_);
                const bool fatal =
                    !desired_enabled_.load() ||
                    snap.state == State::OFF ||
                    snap.state == State::STOPPING ||
                    snap.state == State::AUTH_FAILED ||
                    snap.state == State::NEEDS_LOGIN ||
                    snap.state == State::ERROR;
                if (fatal) {
                    return ESP_ERR_INVALID_STATE;
                }
                if ((xTaskGetTickCount() - start_tick) >= timeout_ticks) {
                    ESP_LOGW(TAG, "Timed out waiting for Tailscale CONNECTED (state=%s)",
                             state_label(snap.state));
                    return ESP_ERR_TIMEOUT;
                }
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            if (!peer_found || peer_ip == 0) {
                ESP_LOGW(TAG, "Peer %s (fallback=%s) not in peer table (peer_count=%d)",
                         hostname ? hostname : "",
                         fallback_ip ? fallback_ip : "",
                         peer_count);
                return ESP_ERR_NOT_FOUND;
            }
            if (peer_up) {
                microlink_ip_to_str(peer_ip, out_ip_str);
                ESP_LOGI(TAG, "Peer %s ready (%s) in %lu ms (direct=%d ep=%s derp=%d)",
                         hostname && hostname[0] ? hostname : out_ip_str,
                         out_ip_str, static_cast<unsigned long>(elapsed_ms),
                         static_cast<int>(peer_direct), ep[0] ? ep : "none",
                         static_cast<int>(derp_up));
                return ESP_OK;
            }
            if ((xTaskGetTickCount() - start_tick) >= timeout_ticks) {
                char ip_buf[16] = {};
                microlink_ip_to_str(peer_ip, ip_buf);
                ESP_LOGW(TAG,
                         "Peer %s (%s) WG handshake timed out after %lu ms "
                         "(online=%d direct=%d ep=%s wg_idx=%d derp=%d peers=%d)",
                         hostname && hostname[0] ? hostname : ip_buf,
                         ip_buf,
                         static_cast<unsigned long>(elapsed_ms),
                         static_cast<int>(peer_online),
                         static_cast<int>(peer_direct),
                         ep[0] ? ep : "none",
                         wg_idx,
                         static_cast<int>(derp_up),
                         peer_count);
                xSemaphoreTake(ml_mutex_, portMAX_DELAY);
                if (ml_ != nullptr) {
                    const uint64_t now_ms = ml_get_time_ms();
                    char stun_ep[24] = {};
                    format_endpoint(ml_->stun_public_ip, ml_->stun_public_port, stun_ep, sizeof(stun_ep));
                    ESP_LOGW(TAG,
                             "  self: home_derp=%u derp_conn=%d local_port=%u stun=%s",
                             static_cast<unsigned>(ml_->derp_home_region),
                             static_cast<int>(ml_->derp.connected),
                             static_cast<unsigned>(ml_->disco_local_port),
                             stun_ep[0] ? stun_ep : "none");
                    bool by_name = false;
                    const int pidx = find_peer_slot_locked(ml_, hostname, fallback_ip, &by_name);
                    if (pidx >= 0) {
                        const ml_peer_t *p = &ml_->peers[pidx];
                        ESP_LOGW(TAG,
                                 "  peer_dbg: idx=%d derp=%u disco=%02x%02x%02x%02x%02x%02x%02x%02x "
                                 "ping_age=%lld pong_age=%lld upg_age=%lld eps=%d",
                                 pidx,
                                 static_cast<unsigned>(p->derp_region),
                                 p->disco_key[0], p->disco_key[1], p->disco_key[2], p->disco_key[3],
                                 p->disco_key[4], p->disco_key[5], p->disco_key[6], p->disco_key[7],
                                 p->last_ping_sent_ms ? static_cast<long long>(now_ms - p->last_ping_sent_ms) : -1LL,
                                 p->last_pong_recv_ms ? static_cast<long long>(now_ms - p->last_pong_recv_ms) : -1LL,
                                 p->last_upgrade_ms ? static_cast<long long>(now_ms - p->last_upgrade_ms) : -1LL,
                                 p->endpoint_count);
                        for (int ei = 0; ei < p->endpoint_count && ei < ML_MAX_ENDPOINTS; ++ei) {
                            char ebuf[24] = {};
                            format_endpoint(p->endpoints[ei].ip, p->endpoints[ei].port, ebuf, sizeof(ebuf));
                            ESP_LOGW(TAG, "    ep[%d]: %s v6=%d ping_age=%lld",
                                     ei, ebuf, static_cast<int>(p->endpoints[ei].is_ipv6),
                                     p->endpoints[ei].last_ping_ms
                                         ? static_cast<long long>(now_ms - p->endpoints[ei].last_ping_ms)
                                         : -1LL);
                        }
                    }
                    int direct_shown = 0;
                    for (int di = 0; di < ml_->peer_count && di < ML_MAX_PEERS && direct_shown < 6; ++di) {
                        const ml_peer_t *dp = &ml_->peers[di];
                        if (!dp->active || !dp->has_direct_path) {
                            continue;
                        }
                        char dep[24] = {};
                        format_endpoint(dp->best_ip, dp->best_port, dep, sizeof(dep));
                        ESP_LOGW(TAG, "  other_direct: %s derp=%u ep=%s eps=%d",
                                 dp->hostname, static_cast<unsigned>(dp->derp_region),
                                 dep, dp->endpoint_count);
                        ++direct_shown;
                    }
                }
                xSemaphoreGive(ml_mutex_);
                return ESP_ERR_TIMEOUT;
            }

            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }

    void kick_priority_peer()
    {
        if (!initialized_.load() || ml_mutex_ == nullptr) {
            return;
        }
        if (xSemaphoreTake(ml_mutex_, pdMS_TO_TICKS(50)) != pdTRUE) {
            return;
        }
        microlink_t *ml = ml_;
        if (ml != nullptr && microlink_is_connected(ml)) {
            const uint32_t target_ip = microlink_parse_ip(DEFAULT_PRIORITY_PEER_IP);
            if (target_ip != 0 && !ml_wg_mgr_peer_is_up(ml, target_ip)) {
                for (int i = 0; i < ml->peer_count && i < ML_MAX_PEERS; ++i) {
                    if (ml->peers[i].active && ml->peers[i].vpn_ip == target_ip) {
                        esp_err_t hs_err = ml_wg_mgr_post_request(
                            ml, ml_peer_update_t::ML_PEER_REQ_HANDSHAKE, target_ip);
                        ml_wg_mgr_wake(ml);
                        if (hs_err != ESP_OK) {
                            ESP_LOGW(TAG, "Priority peer kick failed: %s", esp_err_to_name(hs_err));
                        } else {
                            ESP_LOGI(TAG, "Kicked WG handshake for priority peer %s",
                                     DEFAULT_PRIORITY_PEER_IP);
                        }
                        break;
                    }
                }
            }
        }
        xSemaphoreGive(ml_mutex_);
    }

    esp_err_t reset_keys()
    {
        if (!initialized_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        desired_enabled_.store(false);
        portENTER_CRITICAL(&snap_mux_);
        snapshot_.enabled = false;
        snapshot_.state = State::STOPPING;
        snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail), "Resetting node keys...");
        portEXIT_CRITICAL(&snap_mux_);

        return notify_worker(NOTIFY_RESET_KEYS);
    }

private:
    void load_config_from_nvs()
    {
        xSemaphoreTake(cfg_mutex_, portMAX_DELAY);
        config_ = {};
        nvs_handle_t nvs = 0;
        if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
            size_t len = sizeof(config_.auth_key);
            if (nvs_get_str(nvs, NVS_KEY_AUTH_KEY, config_.auth_key, &len) != ESP_OK) {
                config_.auth_key[0] = '\0';
            }
            len = sizeof(config_.device_name);
            if (nvs_get_str(nvs, NVS_KEY_DEVICE_NAME, config_.device_name, &len) != ESP_OK) {
                config_.device_name[0] = '\0';
            }
            uint8_t auto_flag = 0;
            if (nvs_get_u8(nvs, NVS_KEY_AUTO_START, &auto_flag) == ESP_OK) {
                config_.auto_start = (auto_flag != 0);
            }
            nvs_close(nvs);
        }
        xSemaphoreGive(cfg_mutex_);
    }

    void publish_config_to_snapshot()
    {
        Config copy = {};
        xSemaphoreTake(cfg_mutex_, portMAX_DELAY);
        copy = config_;
        xSemaphoreGive(cfg_mutex_);

        const char *effective_name =
            copy.device_name[0] ? copy.device_name : microlink_default_device_name();

        char hint[sizeof(Snapshot::auth_key_hint)] = {};
        format_auth_key_hint(copy.auth_key, hint, sizeof(hint));

        portENTER_CRITICAL(&snap_mux_);
        snapshot_.initialized = initialized_.load();
        snapshot_.auto_start = copy.auto_start;
        snapshot_.has_auth_key = (copy.auth_key[0] != '\0');
        strlcpy(snapshot_.auth_key_hint, hint, sizeof(snapshot_.auth_key_hint));
        strlcpy(snapshot_.device_name, effective_name, sizeof(snapshot_.device_name));
        portEXIT_CRITICAL(&snap_mux_);
    }

    esp_err_t notify_worker(uint32_t bits)
    {
        pending_bits_.fetch_or(bits, std::memory_order_acq_rel);

        if (worker_mutex_ == nullptr || xSemaphoreTake(worker_mutex_, portMAX_DELAY) != pdTRUE) {
            return ESP_ERR_INVALID_STATE;
        }
        if (worker_task_ != nullptr) {
            xTaskNotify(worker_task_, bits, eSetBits);
            xSemaphoreGive(worker_mutex_);
            return ESP_OK;
        }

        TaskHandle_t created = nullptr;
        if (xTaskCreate(worker_entry, "ts_ctrl", WORKER_STACK_BYTES, this, WORKER_PRIO, &created) != pdPASS) {
            xSemaphoreGive(worker_mutex_);
            ESP_LOGE(TAG, "Failed to create Tailscale control task");
            portENTER_CRITICAL(&snap_mux_);
            snapshot_.state = State::ERROR;
            strlcpy(snapshot_.status_detail, "Out of memory", sizeof(snapshot_.status_detail));
            portEXIT_CRITICAL(&snap_mux_);
            return ESP_ERR_NO_MEM;
        }

        worker_task_ = created;
        xTaskNotify(created, bits, eSetBits);
        xSemaphoreGive(worker_mutex_);
        return ESP_OK;
    }

    static void net_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
    {
        (void)data;
        auto *self = static_cast<Service *>(arg);
        if (self == nullptr || !self->desired_enabled_.load()) {
            return;
        }
        if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            self->notify_worker(NOTIFY_SYNC | NOTIFY_REBIND);
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
            self->notify_worker(NOTIFY_SYNC);
        }
    }

    static void on_ml_state(microlink_t *ml, microlink_state_t state, void *user_data)
    {
        auto *self = static_cast<Service *>(user_data);
        if (self != nullptr) {
            self->update_from_microlink(ml, state);
        }
    }

    static void on_ml_peer(microlink_t *ml, const microlink_peer_info_t *peer, void *user_data)
    {
        (void)peer;
        auto *self = static_cast<Service *>(user_data);
        if (self != nullptr && ml != nullptr) {
            self->refresh_peer_stats(ml);
        }
    }

    void refresh_peer_stats(microlink_t *ml)
    {
        if (ml == nullptr) {
            return;
        }
        const int count = microlink_get_peer_count(ml);
        int direct = 0;
        for (int i = 0; i < count; ++i) {
            microlink_peer_info_t info = {};
            if (microlink_get_peer_info(ml, i, &info) == ESP_OK && info.direct_path) {
                ++direct;
            }
        }
        portENTER_CRITICAL(&snap_mux_);
        snapshot_.peer_count = count;
        snapshot_.direct_peer_count = direct;
        portEXIT_CRITICAL(&snap_mux_);
    }

    void update_from_microlink(microlink_t *ml, microlink_state_t ml_state)
    {
        const State mapped = map_ml_state(ml_state);
        uint32_t vpn_ip = 0;
        char ip_str[16] = {};
        char auth_url[MICROLINK_AUTH_URL_MAX] = {};
        char detail[64] = {};

        if (ml != nullptr) {
            vpn_ip = microlink_get_vpn_ip(ml);
            if (vpn_ip != 0) {
                microlink_ip_to_str(vpn_ip, ip_str);
            }
            if (ml_state == ML_STATE_NEEDS_LOGIN) {
                if (microlink_get_auth_url(ml, auth_url, sizeof(auth_url)) == ESP_OK) {
                    ESP_LOGW(TAG, "Tailscale interactive login URL: %s", auth_url);
                    snprintf(detail, sizeof(detail), "Scan QR or open URL");
                } else {
                    snprintf(detail, sizeof(detail), "Waiting for login URL...");
                }
            }
        }

        switch (mapped) {
        case State::CONNECTED:
            snprintf(detail, sizeof(detail), "%s", ip_str[0] ? ip_str : "Connected");
            ESP_LOGI(TAG, "Tailscale connected: %s (free internal=%u B, PSRAM=%u B)",
                     ip_str[0] ? ip_str : "--",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
            break;
        case State::AUTH_FAILED:
            snprintf(detail, sizeof(detail), "Auth key expired or rejected");
            break;
        case State::CONNECTING:
            snprintf(detail, sizeof(detail), "Connecting to control plane...");
            break;
        case State::REGISTERING:
            snprintf(detail, sizeof(detail), "Registering node...");
            break;
        case State::RECONNECTING:
            snprintf(detail, sizeof(detail), "Reconnecting...");
            break;
        case State::WAITING_WIFI:
            snprintf(detail, sizeof(detail), "Waiting for Wi-Fi IP...");
            break;
        case State::ERROR:
            snprintf(detail, sizeof(detail), "Connection error");
            break;
        default:
            break;
        }

        portENTER_CRITICAL(&snap_mux_);
        if (desired_enabled_.load()) {
            snapshot_.state = mapped;
            snapshot_.vpn_ip = vpn_ip;
            strlcpy(snapshot_.vpn_ip_str, ip_str, sizeof(snapshot_.vpn_ip_str));
            if (mapped == State::NEEDS_LOGIN && auth_url[0] != '\0') {
                strlcpy(snapshot_.auth_url, auth_url, sizeof(snapshot_.auth_url));
            } else if (mapped != State::NEEDS_LOGIN) {
                snapshot_.auth_url[0] = '\0';
            }
            if (detail[0] != '\0') {
                strlcpy(snapshot_.status_detail, detail, sizeof(snapshot_.status_detail));
            }
        }
        portEXIT_CRITICAL(&snap_mux_);

        if (mapped == State::CONNECTED && ml != nullptr) {
            refresh_peer_stats(ml);
            kick_priority_peer();
        }
    }

    void stop_and_destroy_ml()
    {
        microlink_t *instance = nullptr;
        if (ml_mutex_ != nullptr) {
            xSemaphoreTake(ml_mutex_, portMAX_DELAY);
            instance = ml_;
            ml_ = nullptr;
            xSemaphoreGive(ml_mutex_);
        } else {
            instance = ml_;
            ml_ = nullptr;
        }
        if (instance == nullptr) {
            return;
        }
        ESP_LOGI(TAG, "Stopping MicroLink...");
        microlink_set_state_callback(instance, nullptr, nullptr);
        microlink_set_peer_callback(instance, nullptr, nullptr);
        microlink_destroy(instance);

        // Clear active auth key buffer from memory after teardown.
        memset(active_auth_key_, 0, sizeof(active_auth_key_));
        active_device_name_[0] = '\0';

        portENTER_CRITICAL(&snap_mux_);
        snapshot_.vpn_ip = 0;
        snapshot_.vpn_ip_str[0] = '\0';
        snapshot_.auth_url[0] = '\0';
        snapshot_.peer_count = 0;
        snapshot_.direct_peer_count = 0;
        portEXIT_CRITICAL(&snap_mux_);

        ESP_LOGI(TAG, "MicroLink stopped (free internal=%u B, PSRAM=%u B)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    }

    void start_ml()
    {
        if (ml_ != nullptr) {
            return;
        }

        Config copy = {};
        xSemaphoreTake(cfg_mutex_, portMAX_DELAY);
        copy = config_;
        xSemaphoreGive(cfg_mutex_);

        // MicroLink stores const char* pointers from microlink_config_t;
        // keep owned buffers alive until stop_and_destroy_ml().
        strlcpy(active_auth_key_, copy.auth_key, sizeof(active_auth_key_));
        strlcpy(active_device_name_, copy.device_name, sizeof(active_device_name_));

        microlink_config_t ml_cfg = {};
        ml_cfg.auth_key = active_auth_key_[0] ? active_auth_key_ : nullptr;
        ml_cfg.device_name = active_device_name_[0] ? active_device_name_ : nullptr;
        ml_cfg.enable_derp = true;
        ml_cfg.enable_stun = true;
        ml_cfg.enable_disco = true;
        ml_cfg.max_peers = 16;
        ml_cfg.priority_peer_ip = microlink_parse_ip(DEFAULT_PRIORITY_PEER_IP);

        ESP_LOGI(TAG, "Starting MicroLink (device=%s, auth=%s)",
                 ml_cfg.device_name ? ml_cfg.device_name : microlink_default_device_name(),
                 ml_cfg.auth_key ? "auth-key" : "interactive-login");

        portENTER_CRITICAL(&snap_mux_);
        snapshot_.state = State::STARTING;
        snapshot_.auth_url[0] = '\0';
        snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail), "Initializing VPN...");
        portEXIT_CRITICAL(&snap_mux_);

        microlink_t *created = microlink_init(&ml_cfg);
        if (created == nullptr) {
            ESP_LOGE(TAG, "microlink_init failed");
            portENTER_CRITICAL(&snap_mux_);
            snapshot_.state = State::ERROR;
            snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail), "Init failed");
            portEXIT_CRITICAL(&snap_mux_);
            return;
        }

        if (ml_mutex_ != nullptr) {
            xSemaphoreTake(ml_mutex_, portMAX_DELAY);
            ml_ = created;
            xSemaphoreGive(ml_mutex_);
        } else {
            ml_ = created;
        }

        microlink_set_state_callback(created, &Service::on_ml_state, this);
        microlink_set_peer_callback(created, &Service::on_ml_peer, this);

        const esp_err_t err = microlink_start(created);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "microlink_start failed: %s", esp_err_to_name(err));
            stop_and_destroy_ml();
            portENTER_CRITICAL(&snap_mux_);
            snapshot_.state = State::ERROR;
            snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail),
                     "Start failed (%s)", esp_err_to_name(err));
            portEXIT_CRITICAL(&snap_mux_);
            return;
        }

        update_from_microlink(created, microlink_get_state(created));
    }

    static void worker_entry(void *arg)
    {
        static_cast<Service *>(arg)->worker_loop();
    }

    void worker_loop()
    {
        for (;;) {
            uint32_t notified = 0;
            const TickType_t wait_ticks = (ml_ != nullptr) ? pdMS_TO_TICKS(2000) : pdMS_TO_TICKS(1000);
            xTaskNotifyWait(0, 0xFFFFFFFFu, &notified, wait_ticks);
            const uint32_t bits = notified | pending_bits_.exchange(0, std::memory_order_acq_rel);

            if (bits & NOTIFY_RESET_KEYS) {
                stop_and_destroy_ml();
                const esp_err_t err = microlink_factory_reset();
                ESP_LOGI(TAG, "microlink_factory_reset: %s", esp_err_to_name(err));
                portENTER_CRITICAL(&snap_mux_);
                snapshot_.enabled = false;
                snapshot_.state = State::OFF;
                snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail),
                         err == ESP_OK ? "Node keys reset" : "Key reset failed");
                portEXIT_CRITICAL(&snap_mux_);
            }

            if ((bits & NOTIFY_RESTART) && ml_ != nullptr) {
                stop_and_destroy_ml();
            }

            const bool want = desired_enabled_.load();
            if (!want) {
                if (ml_ != nullptr) {
                    stop_and_destroy_ml();
                }
                portENTER_CRITICAL(&snap_mux_);
                snapshot_.state = State::OFF;
                if (snapshot_.status_detail[0] == '\0' ||
                        strcmp(snapshot_.status_detail, "Stopping...") == 0) {
                    snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail), "Off");
                }
                portEXIT_CRITICAL(&snap_mux_);

                // Exit worker cleanly when Tailscale is off and no work is queued.
                if (xSemaphoreTake(worker_mutex_, portMAX_DELAY) == pdTRUE) {
                    if (pending_bits_.load(std::memory_order_acquire) == 0 && !desired_enabled_.load()) {
                        worker_task_ = nullptr;
                        xSemaphoreGive(worker_mutex_);
                        vTaskDelete(nullptr);
                        return;
                    }
                    xSemaphoreGive(worker_mutex_);
                }
                continue;
            }

            const bool has_ip = wifi_has_ipv4();
            if (!has_ip) {
                if (ml_ != nullptr) {
                    ESP_LOGI(TAG, "Wi-Fi unavailable; pausing MicroLink until IP returns");
                    stop_and_destroy_ml();
                }
                portENTER_CRITICAL(&snap_mux_);
                snapshot_.state = State::WAITING_WIFI;
                snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail), "Connect Wi-Fi in WLAN");
                portEXIT_CRITICAL(&snap_mux_);
                continue;
            }

            if (ml_ == nullptr) {
                start_ml();
            } else if (bits & NOTIFY_REBIND) {
                ESP_LOGI(TAG, "Wi-Fi IP updated; rebinding MicroLink sockets");
                microlink_rebind(ml_);
            }

            if (ml_ != nullptr) {
                const microlink_state_t st = microlink_get_state(ml_);
                if (st == ML_STATE_CONNECTED) {
                    refresh_peer_stats(ml_);
                    uint32_t vpn_ip = microlink_get_vpn_ip(ml_);
                    if (vpn_ip != 0) {
                        char ip_str[16] = {};
                        microlink_ip_to_str(vpn_ip, ip_str);
                        portENTER_CRITICAL(&snap_mux_);
                        snapshot_.state = State::CONNECTED;
                        snapshot_.vpn_ip = vpn_ip;
                        strlcpy(snapshot_.vpn_ip_str, ip_str, sizeof(snapshot_.vpn_ip_str));
                        snapshot_.auth_url[0] = '\0';
                        snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail), "%s", ip_str);
                        portEXIT_CRITICAL(&snap_mux_);
                    }
                } else if (st == ML_STATE_NEEDS_LOGIN) {
                    char url[MICROLINK_AUTH_URL_MAX] = {};
                    if (microlink_get_auth_url(ml_, url, sizeof(url)) == ESP_OK && url[0] != '\0') {
                        portENTER_CRITICAL(&snap_mux_);
                        snapshot_.state = State::NEEDS_LOGIN;
                        strlcpy(snapshot_.auth_url, url, sizeof(snapshot_.auth_url));
                        snprintf(snapshot_.status_detail, sizeof(snapshot_.status_detail), "Scan QR or open URL");
                        portEXIT_CRITICAL(&snap_mux_);
                    }
                }
            }
        }
    }

    SemaphoreHandle_t cfg_mutex_ = nullptr;
    SemaphoreHandle_t worker_mutex_ = nullptr;
    SemaphoreHandle_t ml_mutex_ = nullptr;
    portMUX_TYPE snap_mux_ = portMUX_INITIALIZER_UNLOCKED;

    esp_event_handler_instance_t ip_event_handle_ = nullptr;
    esp_event_handler_instance_t wifi_event_handle_ = nullptr;

    std::atomic_bool initialized_{false};
    std::atomic_bool desired_enabled_{false};
    std::atomic<uint32_t> pending_bits_{0};

    TaskHandle_t worker_task_ = nullptr;

    Config config_ = {};
    Snapshot snapshot_ = {};

    microlink_t *ml_ = nullptr;
    char active_auth_key_[sizeof(Config::auth_key)] = {};
    char active_device_name_[sizeof(Config::device_name)] = {};
};

Service &service()
{
    static Service instance;
    return instance;
}

} // namespace

esp_err_t init()
{
    return service().init();
}

esp_err_t set_enabled(bool enabled)
{
    return service().set_enabled(enabled);
}

bool get_snapshot(Snapshot &snapshot)
{
    return service().get_snapshot(snapshot);
}

esp_err_t get_config(Config &config)
{
    return service().get_config(config);
}

esp_err_t set_auth_key(const char *auth_key)
{
    return service().set_auth_key(auth_key);
}

esp_err_t set_device_name(const char *device_name)
{
    return service().set_device_name(device_name);
}

esp_err_t set_auto_start(bool auto_start)
{
    return service().set_auto_start(auto_start);
}

esp_err_t import_config_from_sd(char *summary, size_t summary_size)
{
    return service().import_config_from_sd(summary, summary_size);
}

esp_err_t reset_keys()
{
    return service().reset_keys();
}

esp_err_t ensure_peer_ready(
    const char *hostname,
    const char *fallback_ip,
    uint32_t timeout_ms,
    const volatile bool *abort_flag,
    char *out_ip_str,
    size_t out_ip_str_size)
{
    return service().ensure_peer_ready(
        hostname, fallback_ip, timeout_ms, abort_flag, out_ip_str, out_ip_str_size);
}

esp_err_t get_peer_diagnostics(
    const char *hostname,
    const char *fallback_ip,
    PeerDiagnostics &out)
{
    return service().get_peer_diagnostics(hostname, fallback_ip, out);
}

void kick_priority_peer()
{
    service().kick_priority_peer();
}

const char *state_label(State state)
{
    switch (state) {
    case State::OFF:
        return "Off";
    case State::STARTING:
        return "Starting...";
    case State::WAITING_WIFI:
        return "No Wi-Fi";
    case State::CONNECTING:
        return "Connecting...";
    case State::REGISTERING:
        return "Registering...";
    case State::NEEDS_LOGIN:
        return "Login QR";
    case State::CONNECTED:
        return "Connected";
    case State::RECONNECTING:
        return "Reconnecting...";
    case State::AUTH_FAILED:
        return "Auth failed";
    case State::STOPPING:
        return "Stopping...";
    case State::ERROR:
    default:
        return "Error";
    }
}

} // namespace brookesia::tailscale_service

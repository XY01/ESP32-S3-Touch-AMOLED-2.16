/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "jot_ts_bridge.h"

#include <cstring>

#include "Settings.hpp"
#include "system_status.hpp"
#include "tailscale_service.hpp"

extern "C" void jot_ts_get_net_status(jot_net_status_t *out)
{
    if (out == nullptr) {
        return;
    }
    memset(out, 0, sizeof(*out));

    brookesia::system_status::Snapshot sys = {};
    if (brookesia::system_status::get_snapshot(sys)) {
        out->wifi_enabled = sys.wifi_enabled;
        out->wifi_connected = sys.wifi_connected;
    }

    brookesia::tailscale_service::Snapshot ts = {};
    if (brookesia::tailscale_service::get_snapshot(ts)) {
        out->ts_enabled = ts.enabled;
        strlcpy(out->ts_ip_str, ts.vpn_ip_str, sizeof(out->ts_ip_str));
        strlcpy(out->ts_label, brookesia::tailscale_service::state_label(ts.state), sizeof(out->ts_label));
        switch (ts.state) {
        case brookesia::tailscale_service::State::OFF:
        case brookesia::tailscale_service::State::STOPPING:
            out->ts_state = JOT_TS_OFF;
            break;
        case brookesia::tailscale_service::State::WAITING_WIFI:
            out->ts_state = JOT_TS_WAITING_WIFI;
            break;
        case brookesia::tailscale_service::State::NEEDS_LOGIN:
            out->ts_state = JOT_TS_NEEDS_LOGIN;
            break;
        case brookesia::tailscale_service::State::CONNECTED:
            out->ts_state = JOT_TS_CONNECTED;
            break;
        case brookesia::tailscale_service::State::AUTH_FAILED:
        case brookesia::tailscale_service::State::ERROR:
            out->ts_state = JOT_TS_ERROR;
            break;
        case brookesia::tailscale_service::State::STARTING:
        case brookesia::tailscale_service::State::CONNECTING:
        case brookesia::tailscale_service::State::REGISTERING:
        case brookesia::tailscale_service::State::RECONNECTING:
        default:
            out->ts_state = JOT_TS_CONNECTING;
            break;
        }
    } else {
        out->ts_state = JOT_TS_OFF;
        strlcpy(out->ts_label, "Off", sizeof(out->ts_label));
    }
}

extern "C" esp_err_t jot_ts_set_enabled(bool enabled)
{
    return brookesia::tailscale_service::set_enabled(enabled);
}

extern "C" esp_err_t jot_ts_ensure_peer_ready(
    const char *hostname,
    const char *fallback_ip,
    uint32_t timeout_ms,
    const volatile bool *abort_flag,
    char *out_ip_str,
    size_t out_ip_str_size)
{
    return brookesia::tailscale_service::ensure_peer_ready(
        hostname, fallback_ip, timeout_ms, abort_flag, out_ip_str, out_ip_str_size);
}

extern "C" bool jot_open_wlan_settings(int return_app_id)
{
    return esp_brookesia::apps::Settings::openWlan(return_app_id);
}

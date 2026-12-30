/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    JOT_TS_OFF = 0,
    JOT_TS_WAITING_WIFI,
    JOT_TS_CONNECTING,
    JOT_TS_NEEDS_LOGIN,
    JOT_TS_CONNECTED,
    JOT_TS_ERROR,
} jot_ts_state_t;

typedef struct {
    bool wifi_enabled;
    bool wifi_connected;
    bool ts_enabled;
    jot_ts_state_t ts_state;
    char ts_ip_str[16];
    char ts_label[24];
} jot_net_status_t;

typedef struct {
    bool ts_connected;
    bool derp_connected;
    bool wg_netif_up;
    char vpn_ip_str[16];
    int peer_count;
    int direct_peer_count;
    bool peer_found;
    bool resolved_by_name;
    char peer_ip_str[16];
    char peer_hostname[64];
    bool peer_online;
    bool peer_direct_path;
    char peer_endpoint[24];
    int wg_peer_index;
    bool wg_session_up;
    bool has_last_hs_kick;
    uint32_t last_hs_kick_age_ms;
} jot_peer_diag_t;

void jot_ts_get_net_status(jot_net_status_t *out);
void jot_ts_get_wifi_ip(char *out, size_t out_size);
esp_err_t jot_ts_get_peer_diag(const char *hostname, const char *fallback_ip, jot_peer_diag_t *out);
esp_err_t jot_ts_set_enabled(bool enabled);
esp_err_t jot_ts_ensure_peer_ready(
    const char *hostname,
    const char *fallback_ip,
    uint32_t timeout_ms,
    const volatile bool *abort_flag,
    char *out_ip_str,
    size_t out_ip_str_size);
bool jot_open_wlan_settings(int return_app_id);

#ifdef __cplusplus
}
#endif

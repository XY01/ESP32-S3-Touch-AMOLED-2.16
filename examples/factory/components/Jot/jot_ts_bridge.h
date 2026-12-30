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

void jot_ts_get_net_status(jot_net_status_t *out);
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

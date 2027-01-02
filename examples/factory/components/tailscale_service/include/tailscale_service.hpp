/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace brookesia::tailscale_service {

enum class State : uint8_t {
    OFF = 0,
    STARTING,
    WAITING_WIFI,
    CONNECTING,
    REGISTERING,
    NEEDS_LOGIN,
    CONNECTED,
    RECONNECTING,
    AUTH_FAILED,
    STOPPING,
    ERROR,
};

struct Config {
    char auth_key[128] = {};
    char device_name[48] = {};
    bool auto_start = false;
};

struct Snapshot {
    bool initialized = false;
    bool enabled = false;
    bool auto_start = false;
    State state = State::OFF;
    uint32_t vpn_ip = 0;
    char vpn_ip_str[16] = {};
    char device_name[48] = {};
    bool has_auth_key = false;
    char auth_key_hint[24] = {};
    char auth_url[256] = {};
    int peer_count = 0;
    int direct_peer_count = 0;
    char status_detail[64] = {};
};

/**
 * Initialize Tailscale service settings and Wi-Fi/IP event listeners.
 *
 * Loads NVS-persisted configuration without allocating MicroLink or spawning
 * VPN tasks unless auto_start was explicitly enabled by the user.
 */
esp_err_t init();

/**
 * Enable or disable on-demand Tailscale connectivity.
 *
 * Non-blocking: starts or stops MicroLink asynchronously on a transient
 * lifecycle worker so LVGL callbacks never block.
 */
esp_err_t set_enabled(bool enabled);

/** Return a thread-safe snapshot of current Tailscale state and settings. */
bool get_snapshot(Snapshot &snapshot);

/** Return the current NVS-persisted configuration (including auth key). */
esp_err_t get_config(Config &config);

/**
 * Persist a Tailscale auth key in NVS (namespace "tailscale").
 * Passing nullptr or an empty string clears the stored key (enabling
 * interactive login URL / QR code registration).
 */
esp_err_t set_auth_key(const char *auth_key);

/**
 * Persist a custom device hostname in NVS.
 * Passing nullptr or an empty string reverts to the default MAC-based name.
 */
esp_err_t set_device_name(const char *device_name);

/** Persist whether Tailscale starts automatically on boot (default false). */
esp_err_t set_auto_start(bool auto_start);

/**
 * Import auth_key and/or device_name from /sdcard/tailscale.cfg or
 * /sdcard/tailscale_key.txt into NVS.
 */
esp_err_t import_config_from_sd(char *summary, size_t summary_size);

/**
 * Stop Tailscale (if active) and erase MicroLink's stored node keys and peer
 * cache via microlink_factory_reset(). Does not erase the saved auth key.
 */
esp_err_t reset_keys();

/**
 * Resolve a tailnet hostname via MicroLink MagicDNS (falling back to
 * fallback_ip if non-empty), trigger a WireGuard handshake if needed,
 * and wait up to timeout_ms (or until *abort_flag becomes true) for an
 * active WireGuard session to that peer.
 */
esp_err_t ensure_peer_ready(
    const char *hostname,
    const char *fallback_ip,
    uint32_t timeout_ms,
    const volatile bool *abort_flag,
    char *out_ip_str,
    size_t out_ip_str_size);

struct PeerDiagnostics {
    bool ts_connected = false;
    bool derp_connected = false;
    bool wg_netif_up = false;
    uint32_t vpn_ip = 0;
    char vpn_ip_str[16] = {};
    int peer_count = 0;
    int direct_peer_count = 0;
    bool peer_found = false;
    bool resolved_by_name = false;
    uint32_t peer_ip = 0;
    char peer_ip_str[16] = {};
    char peer_hostname[64] = {};
    bool peer_online = false;
    bool peer_direct_path = false;
    char peer_endpoint[24] = {};
    int wg_peer_index = -1;
    bool wg_session_up = false;
    uint32_t last_hs_kick_age_ms = 0;
    bool has_last_hs_kick = false;
};

/**
 * Snapshot MicroLink peer table and WireGuard session state for diagnostics.
 * Never logs or exposes any auth keys or tokens.
 */
esp_err_t get_peer_diagnostics(
    const char *hostname,
    const char *fallback_ip,
    PeerDiagnostics &out);

/**
 * Request an eager WireGuard handshake with the configured priority peer
 * (100.92.148.41) if Tailscale is connected and the session is not yet up.
 */
void kick_priority_peer();

/** Short human-readable label for a State value. */
const char *state_label(State state);

} // namespace brookesia::tailscale_service

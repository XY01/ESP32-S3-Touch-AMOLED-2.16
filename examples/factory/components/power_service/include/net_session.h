#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NET_CLIENT_JOT = 0,          /* Jot mini app (foreground) */
    NET_CLIENT_ORCA,             /* Orca mini app (foreground) */
    NET_CLIENT_ORCA_BG,          /* orca_notify background poll */
    NET_CLIENT_WLAN_UI,          /* Settings -> WLAN page scan/join/redirect */
    NET_CLIENT_MANUAL_TS,        /* Settings -> Tailscale manual session toggle */
    NET_CLIENT_SERIAL_DIAG,      /* jot_health / jot_lists_check / orca_health */
    NET_CLIENT_COUNT
} net_client_t;

typedef enum {
    NET_LEVEL_NONE = 0,
    NET_LEVEL_WIFI = 1,          /* Wi-Fi STA + IPv4 only */
    NET_LEVEL_TAILSCALE = 2,     /* Wi-Fi STA + MicroLink VPN + priority-peer WG kick */
} net_level_t;

typedef enum {
    NET_MODE_ON_DEMAND = 0,      /* Default: radio off when no leases + linger expired */
    NET_MODE_ALWAYS_ON = 1,      /* Persisted override: keep Wi-Fi on */
} net_mode_t;

typedef enum {
    NET_SESSION_OFF = 0,         /* Wi-Fi STA stopped, MicroLink destroyed */
    NET_SESSION_STARTING_WIFI,   /* esp_wifi_start() / associating / DHCP */
    NET_SESSION_WIFI_READY,      /* Wi-Fi has IPv4 (target == NET_LEVEL_WIFI) */
    NET_SESSION_STARTING_TS,     /* MicroLink connecting/registering */
    NET_SESSION_TS_READY,        /* MicroLink CONNECTED (VPN IP assigned) */
    NET_SESSION_LINGERING,       /* 0 active leases; countdown active before teardown */
    NET_SESSION_STOPPING,        /* Sequential teardown: Tailscale -> Wi-Fi */
    NET_SESSION_NO_WIFI_CREDS,   /* Lease held, Wi-Fi started, no saved SSID yet */
} net_session_state_t;

#define NET_SESSION_DEFAULT_LINGER_MS   25000U  /* 25 s app-switch linger */
#define NET_SESSION_BG_POLL_LINGER_MS    3000U  /* 3 s fast teardown after battery bg poll */

typedef struct {
    bool initialized;
    net_mode_t mode;
    net_session_state_t state;
    net_level_t target_level;
    uint8_t active_lease_count;      /* Number of clients holding level > NONE */
    uint32_t active_wifi_mask;       /* Bitmask of (1u << net_client_t) needing >= WIFI */
    uint32_t active_ts_mask;         /* Bitmask of (1u << net_client_t) needing TAILSCALE */
    uint32_t linger_remaining_ms;    /* >0 when in NET_SESSION_LINGERING */
    bool has_saved_ssid;
    bool wifi_enabled;
    bool wifi_connected;
    bool ts_enabled;
    bool ts_connected;
} net_session_snapshot_t;

esp_err_t net_session_init(void);

/** Non-blocking: acquire/upgrade client's lease and start Wi-Fi (+ Tailscale) immediately. */
esp_err_t net_session_acquire(net_client_t client, net_level_t level);

/**
 * Non-blocking: release client's lease.
 * If active leases drop to 0 (and mode == ON_DEMAND), arms linger_ms countdown
 * (keeps max of existing remaining vs linger_ms so short polls never clip a 25 s linger).
 */
esp_err_t net_session_release(net_client_t client, uint32_t linger_ms);

/** Persist On-Demand vs Always-On mode in NVS ("power" / "net_mode") and apply immediately. */
esp_err_t net_session_set_mode(net_mode_t mode);
net_mode_t net_session_get_mode(void);

/**
 * Explicit user "Turn Wi-Fi Off Now" action from WlanPage:
 * clears NET_CLIENT_MANUAL_TS / NET_CLIENT_WLAN_UI, cancels linger,
 * switches ALWAYS_ON back to ON_DEMAND, and triggers immediate teardown if no app lease.
 */
esp_err_t net_session_user_force_off(void);

/** Notify net_session that tailscale_service auto_start changed in Settings. */
void net_session_notify_autostart_changed(bool auto_start);

/**
 * Block caller worker task until target `level` is ready (WIFI has IPv4, or TS is CONNECTED),
 * or `*abort_flag` becomes true, or unrecoverable state (no saved SSID -> ESP_ERR_NOT_FOUND,
 * TS NEEDS_LOGIN/AUTH_FAILED -> ESP_ERR_INVALID_STATE), or `timeout_ms` elapses (ESP_ERR_TIMEOUT).
 * NEVER call from the LVGL task!
 */
esp_err_t net_session_wait_ready(
    net_level_t level,
    uint32_t timeout_ms,
    const volatile bool *abort_flag);

bool net_session_get_snapshot(net_session_snapshot_t *out);
const char *net_session_state_label(net_session_state_t state);
const char *net_session_mode_label(net_mode_t mode);
void net_session_format_clients(uint32_t mask, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

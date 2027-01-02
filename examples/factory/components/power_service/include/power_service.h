#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    POWER_SCREEN_ACTIVE = 0,
    POWER_SCREEN_DIMMED = 1,
    POWER_SCREEN_OFF    = 2,
} power_screen_state_t;

typedef enum {
    POWER_WAKE_NONE = 0,
    POWER_WAKE_TOUCH,
    POWER_WAKE_PWR_BTN,
    POWER_WAKE_NOTIFICATION,
    POWER_WAKE_SERIAL,
    POWER_WAKE_API,
} power_wake_reason_t;

typedef enum {
    POWER_INHIBIT_QR_LOGIN = (1u << 0),
    POWER_INHIBIT_APP_BUSY = (1u << 1),
} power_inhibit_flag_t;

typedef enum {
    ORCA_BG_OFF = 0,
    ORCA_BG_USB_ONLY = 1,
    ORCA_BG_BATTERY_5M = 2,
} orca_bg_mode_t;

typedef struct {
    bool started;
    power_screen_state_t screen_state;
    uint8_t brightness_pct;
    uint16_t timeout_sec;       /* 0 = Never */
    uint32_t idle_ms;
    uint32_t inhibit_mask;
    uint32_t cpu_mhz;
    orca_bg_mode_t bg_mode;
    power_wake_reason_t last_wake_reason;
} power_service_snapshot_t;

/**
 * Load NVS "power" preferences early (brightness, screen timeout, bg sync mode).
 * Safe to call right after nvs_flash_init() and before turning on the AMOLED.
 */
esp_err_t power_service_init_early(void);

/**
 * Start ESP-PM DFS (240 <-> 40 MHz XTAL, light_sleep_enable=false), hook touch
 * wake/swallow callbacks and GPIO16 PWR button IRQ, and launch the shared
 * pwr_mgr control task. Call after display, apps, system_status, tailscale_service,
 * and net_session_init() are ready.
 */
esp_err_t power_service_start(lv_display_t *display, lv_indev_t *touch_indev);

/** Screen timeout in seconds (0 = Never; valid cycle: 15, 30, 60, 120, 300, 0). */
uint16_t power_service_get_timeout_sec(void);
esp_err_t power_service_set_timeout_sec(uint16_t timeout_sec);
uint16_t power_service_cycle_timeout_sec(void);
const char *power_service_format_timeout(uint16_t timeout_sec);

/** Saved AMOLED brightness (20..100%, default 80%). */
uint8_t power_service_get_brightness(void);
esp_err_t power_service_set_brightness(uint8_t brightness_pct, bool persist);

/** orca_notify background sync mode (NVS "power" / "bg_sync", default USB Only). */
orca_bg_mode_t power_service_get_bg_mode(void);
esp_err_t power_service_set_bg_mode(orca_bg_mode_t mode);
orca_bg_mode_t power_service_cycle_bg_mode(void);
const char *power_service_bg_mode_label(orca_bg_mode_t mode);

/** Set or clear a screen-awake inhibitor flag (e.g. Tailscale QR overlay). */
void power_service_set_inhibit(power_inhibit_flag_t flag, bool active);

/** Record user/UI activity, resetting the idle timer (and un-dimming if dimmed). */
void power_service_note_activity(void);

/** Request immediate wake from DIMMED/SCREEN_OFF (safe from any task). */
void power_service_wake(power_wake_reason_t reason);

/** Request immediate transition to SCREEN_OFF (for PWR button / serial testing). */
void power_service_sleep_now(void);

/** Fast lock-free query for background tasks (orca_notify, net_session, etc.). */
bool power_service_is_screen_off(void);
power_screen_state_t power_service_get_screen_state(void);
const char *power_service_screen_state_label(power_screen_state_t state);
const char *power_service_wake_reason_label(power_wake_reason_t reason);
bool power_service_get_snapshot(power_service_snapshot_t *out);

/** Query AXP2101 VBUS/charging/battery snapshot (C-compatible). */
bool power_service_get_battery_info(bool *out_vbus, bool *out_charging, int *out_pct, bool *out_valid);

/** Shared helper: ensure the pwr_mgr task exists (used internally by net_session/power_service). */
esp_err_t power_service_ensure_mgr_task(void);

#ifdef __cplusplus
}
#endif

/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*orca_notify_launch_cb_t)(void);

/**
 * Start the PSRAM-stack background summary poller task.
 * Safe to call once from app_main after NVS/status/tailscale init.
 * The task NEVER calls NVS or filesystem APIs.
 */
esp_err_t orca_notify_start(void);

/**
 * Attach the tappable amber notification pill to lv_layer_top().
 * Must be called under the LVGL lock.
 */
esp_err_t orca_notify_attach_pill(lv_display_t *display, orca_notify_launch_cb_t on_tap);

/** Abort any in-flight background poll and wait briefly so Orca/Jot never overlap sockets. */
void orca_notify_pause_and_wait(uint32_t timeout_ms);

/** Update the shared badge count (called by foreground Orca polls as well). */
void orca_notify_set_badge_count(int actionable_count);

/**
 * Record (uid, event_id) in the 32-entry dedup ring.
 * Returns true if this ask is genuinely new (and the ring was already seeded).
 */
bool orca_notify_check_and_seed_ask(const char *uid, const char *event_id, bool silent_seed);

/** Mark the dedup ring as seeded after the initial sync completes. */
void orca_notify_mark_seeded(void);

/** Reset the dedup ring (e.g., if token/host changes). */
void orca_notify_reset_dedup(void);

/** Return current cached actionable count shown on the home pill. */
int orca_notify_get_badge_count(void);

/** Query charging/battery status through C linkage (implemented in system_status bridge). */
bool orca_sys_get_power(bool *out_charging, int *out_battery_pct, bool *out_battery_valid);

#ifdef __cplusplus
}
#endif

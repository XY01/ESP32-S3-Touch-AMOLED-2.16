/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "orca_notify.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_session.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "jot_backend.h"
#include "jot_ts_bridge.h"
#include "mbedtls/platform_util.h"
#include "net_session.h"
#include "orca_backend.h"
#include "orca_client.h"
#include "power_service.h"

static const char *TAG = "orca_notify";

#define ORCA_NOTIFY_STACK_BYTES      6144
#define ORCA_NOTIFY_PRIO             2
#define ORCA_DEDUP_RING_SIZE         32
#define ORCA_POLL_CHARGING_MS        30000
#define ORCA_POLL_BATTERY_5M_MS      300000
#define ORCA_POLL_BATTERY_OPP_MS     60000
#define ORCA_POLL_MIN_BATTERY_PCT    15
#define ORCA_POLL_MIN_WAKE_BATT_PCT  20
#define ORCA_POLL_TICK_ACTIVE_MS     1000
#define ORCA_POLL_TICK_SLEEP_MS      5000
#define ORCA_PILL_UPDATE_MS          1000

static TaskHandle_t s_notify_task = NULL;
static portMUX_TYPE s_dedup_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_dedup_ring[ORCA_DEDUP_RING_SIZE];
static uint8_t s_dedup_head = 0;
static uint8_t s_dedup_count = 0;
static bool s_dedup_seeded = false;

static atomic_int s_badge_count = 0;
static atomic_bool s_poll_in_flight = false;
static volatile bool s_abort_poll = false;
static int64_t s_last_rev = -1;

static lv_obj_t *s_pill = NULL;
static lv_obj_t *s_pill_lbl = NULL;
static lv_timer_t *s_pill_timer = NULL;
static orca_notify_launch_cb_t s_launch_cb = NULL;
static int s_rendered_count = -1;
static bool s_rendered_hidden = true;

static uint32_t hash_ask(const char *uid, const char *event_id)
{
    uint32_t h = 2166136261u;
    if (uid) {
        while (*uid) {
            h ^= (uint8_t)(*uid++);
            h *= 16777619u;
        }
    }
    h ^= (uint8_t)'|';
    h *= 16777619u;
    if (event_id) {
        while (*event_id) {
            h ^= (uint8_t)(*event_id++);
            h *= 16777619u;
        }
    }
    return h ? h : 1u;
}

bool orca_notify_check_and_seed_ask(const char *uid, const char *event_id, bool silent_seed)
{
    if (!uid || !uid[0]) {
        return false;
    }
    const uint32_t h = hash_ask(uid, event_id ? event_id : "");
    bool is_new = false;

    portENTER_CRITICAL(&s_dedup_mux);
    bool found = false;
    for (uint8_t i = 0; i < s_dedup_count; ++i) {
        if (s_dedup_ring[i] == h) {
            found = true;
            break;
        }
    }
    if (!found) {
        s_dedup_ring[s_dedup_head] = h;
        s_dedup_head = (uint8_t)((s_dedup_head + 1) % ORCA_DEDUP_RING_SIZE);
        if (s_dedup_count < ORCA_DEDUP_RING_SIZE) {
            s_dedup_count++;
        }
        if (s_dedup_seeded && !silent_seed) {
            is_new = true;
        }
    }
    portEXIT_CRITICAL(&s_dedup_mux);
    return is_new;
}

void orca_notify_mark_seeded(void)
{
    portENTER_CRITICAL(&s_dedup_mux);
    s_dedup_seeded = true;
    portEXIT_CRITICAL(&s_dedup_mux);
}

void orca_notify_reset_dedup(void)
{
    portENTER_CRITICAL(&s_dedup_mux);
    memset(s_dedup_ring, 0, sizeof(s_dedup_ring));
    s_dedup_head = 0;
    s_dedup_count = 0;
    s_dedup_seeded = false;
    portEXIT_CRITICAL(&s_dedup_mux);
    s_last_rev = -1;
}

void orca_notify_set_badge_count(int actionable_count)
{
    if (actionable_count < 0) {
        actionable_count = 0;
    }
    atomic_store(&s_badge_count, actionable_count);
}

int orca_notify_get_badge_count(void)
{
    return atomic_load(&s_badge_count);
}

void orca_notify_pause_and_wait(uint32_t timeout_ms)
{
    s_abort_poll = true;
    const uint32_t step = 25;
    uint32_t waited = 0;
    while (atomic_load(&s_poll_in_flight) && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(step));
        waited += step;
    }
}

static bool s_holding_usb_lease = false;

static void release_usb_lease_if_held(void)
{
    if (s_holding_usb_lease) {
        s_holding_usb_lease = false;
        (void)net_session_release(NET_CLIENT_ORCA_BG, NET_SESSION_DEFAULT_LINGER_MS);
    }
}

static bool should_poll_now(orca_config_t *out_cfg, uint32_t *out_interval_ms,
                            bool *out_wake_poll_sleep, bool *out_on_usb)
{
    *out_wake_poll_sleep = false;
    *out_on_usb = false;

    const orca_bg_mode_t bg_mode = power_service_get_bg_mode();
    if (bg_mode == ORCA_BG_OFF || orca_backend_is_active() || jot_backend_is_active()) {
        release_usb_lease_if_held();
        return false;
    }
    if (audio_session_get_owner() != AUDIO_OWNER_NONE) {
        return false;
    }

    orca_backend_get_config_ram(out_cfg);
    if (!out_cfg->token[0] || !out_cfg->host[0] || out_cfg->port == 0) {
        release_usb_lease_if_held();
        mbedtls_platform_zeroize(out_cfg, sizeof(*out_cfg));
        return false;
    }

    bool ext_power = false;
    int battery_pct = -1;
    bool battery_valid = false;
    (void)orca_sys_get_power(&ext_power, &battery_pct, &battery_valid);
    *out_on_usb = ext_power;

    if (ext_power) {
        /* Keep Tailscale warm on USB power without 30 s radio cycling. */
        if (!s_holding_usb_lease) {
            s_holding_usb_lease = true;
            (void)net_session_acquire(NET_CLIENT_ORCA_BG, NET_LEVEL_TAILSCALE);
        }
        *out_interval_ms = ORCA_POLL_CHARGING_MS;
        return true;
    }

    /* Battery power: release warm USB lease immediately. */
    release_usb_lease_if_held();

    if (bg_mode == ORCA_BG_USB_ONLY) {
        /* Only poll opportunistically if radio is already connected (e.g. Always-On / linger). */
        jot_net_status_t net = {};
        jot_ts_get_net_status(&net);
        if (!net.wifi_connected || net.ts_state != JOT_TS_CONNECTED) {
            mbedtls_platform_zeroize(out_cfg, sizeof(*out_cfg));
            return false;
        }
        if (battery_valid && battery_pct < ORCA_POLL_MIN_BATTERY_PCT) {
            mbedtls_platform_zeroize(out_cfg, sizeof(*out_cfg));
            return false;
        }
        *out_interval_ms = ORCA_POLL_BATTERY_OPP_MS;
        return true;
    }

    /* ORCA_BG_BATTERY_5M: wake radio every 5 min (without waking screen) if battery >= 20%. */
    if (battery_valid && battery_pct < ORCA_POLL_MIN_WAKE_BATT_PCT) {
        mbedtls_platform_zeroize(out_cfg, sizeof(*out_cfg));
        return false;
    }
    *out_interval_ms = ORCA_POLL_BATTERY_5M_MS;
    *out_wake_poll_sleep = true;
    return true;
}

static void orca_notify_task(void *arg)
{
    (void)arg;
    /* Let boot settle before first silent sync check. */
    vTaskDelay(pdMS_TO_TICKS(8000));

    int64_t next_poll_us = 0;
    while (true) {
        const uint32_t tick_ms = (power_service_is_screen_off() && !s_holding_usb_lease)
                                     ? ORCA_POLL_TICK_SLEEP_MS
                                     : ORCA_POLL_TICK_ACTIVE_MS;
        vTaskDelay(pdMS_TO_TICKS(tick_ms));

        orca_config_t cfg;
        uint32_t interval_ms = ORCA_POLL_BATTERY_5M_MS;
        bool wake_poll_sleep = false;
        bool on_usb = false;
        if (!should_poll_now(&cfg, &interval_ms, &wake_poll_sleep, &on_usb)) {
            continue;
        }

        const int64_t now_us = esp_timer_get_time();
        if (next_poll_us != 0 && now_us < next_poll_us) {
            mbedtls_platform_zeroize(&cfg, sizeof(cfg));
            continue;
        }
        next_poll_us = now_us + (int64_t)interval_ms * 1000LL;

        /* Double-check right before opening a TLS socket. */
        if (orca_backend_is_active() || jot_backend_is_active() ||
                audio_session_get_owner() != AUDIO_OWNER_NONE) {
            mbedtls_platform_zeroize(&cfg, sizeof(cfg));
            continue;
        }

        s_abort_poll = false;
        atomic_store(&s_poll_in_flight, true);

        bool temp_lease = false;
        if (wake_poll_sleep || on_usb) {
            if (wake_poll_sleep) {
                temp_lease = true;
                (void)net_session_acquire(NET_CLIENT_ORCA_BG, NET_LEVEL_TAILSCALE);
            }
            const esp_err_t net_err = net_session_wait_ready(
                NET_LEVEL_TAILSCALE, 20000, &s_abort_poll);
            if (net_err != ESP_OK) {
                if (temp_lease) {
                    (void)net_session_release(NET_CLIENT_ORCA_BG, NET_SESSION_BG_POLL_LINGER_MS);
                }
                mbedtls_platform_zeroize(&cfg, sizeof(cfg));
                atomic_store(&s_poll_in_flight, false);
                continue;
            }
        }

        orca_client_t *client = orca_client_create();
        if (client != NULL) {
            orca_summary_t *sum = (orca_summary_t *)heap_caps_calloc(
                1, sizeof(orca_summary_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!sum) {
                sum = (orca_summary_t *)calloc(1, sizeof(orca_summary_t));
            }
            if (sum != NULL) {
                bool not_mod = false;
                int status = 0;
                char err_msg[ORCA_ERR_MSG_MAX] = {};
                const esp_err_t err = orca_client_get_summary(
                    client, &cfg, s_last_rev, false, &s_abort_poll,
                    sum, &not_mod, &status, err_msg, sizeof(err_msg));

                if (err == ESP_OK && !not_mod) {
                    s_last_rev = sum->rev;
                    orca_notify_set_badge_count(sum->needs_you_actionable);
                    bool should_alert = false;
                    if (sum->latest_ask.valid && sum->needs_you_actionable > 0) {
                        const bool is_new = orca_notify_check_and_seed_ask(
                            sum->latest_ask.uid, sum->latest_ask.event_id, false);
                        if (is_new) {
                            should_alert = true;
                        }
                    }
                    orca_notify_mark_seeded();

                    if (should_alert &&
                            !orca_backend_is_active() && !jot_backend_is_active()) {
                        ESP_LOGI(TAG, "New Orca ask: %s #%d",
                                 sum->latest_ask.bot, sum->latest_ask.number);
                        if (cfg.chime_enabled) {
                            (void)audio_session_play_chime();
                        }
                        if (power_service_is_screen_off()) {
                            power_service_wake(POWER_WAKE_NOTIFICATION);
                        }
                    }
                } else if (err != ESP_OK && !s_abort_poll) {
                    ESP_LOGD(TAG, "Bg summary poll skipped/failed: %s (http=%d)",
                             err_msg[0] ? err_msg : esp_err_to_name(err), status);
                }
                free(sum);
            }
            orca_client_destroy(client);
        }

        if (temp_lease) {
            (void)net_session_release(NET_CLIENT_ORCA_BG, NET_SESSION_BG_POLL_LINGER_MS);
        }
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        atomic_store(&s_poll_in_flight, false);
    }
}

esp_err_t orca_notify_start(void)
{
    if (s_notify_task != NULL) {
        return ESP_OK;
    }

    /* Place task stack in PSRAM (CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y).
     * Only the ~0.5 KB TCB resides in internal SRAM. */
    const BaseType_t rc = xTaskCreateWithCaps(
        orca_notify_task,
        "orca_notify",
        ORCA_NOTIFY_STACK_BYTES,
        NULL,
        ORCA_NOTIFY_PRIO,
        &s_notify_task,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rc != pdPASS) {
        s_notify_task = NULL;
        ESP_LOGW(TAG, "Failed creating PSRAM orca_notify task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Background poller started (PSRAM stack=%u B, 30s charge / 60s batt>=15%%)",
             (unsigned)ORCA_NOTIFY_STACK_BYTES);
    return ESP_OK;
}

static void pill_click_cb(lv_event_t *e)
{
    (void)e;
    if (s_launch_cb != NULL) {
        s_launch_cb();
    }
}

static void pill_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_pill == NULL || s_pill_lbl == NULL) {
        return;
    }

    const int count = atomic_load(&s_badge_count);
    const bool hide = (count <= 0) || orca_backend_is_active();
    if (hide == s_rendered_hidden && (hide || count == s_rendered_count)) {
        return;
    }

    s_rendered_hidden = hide;
    s_rendered_count = count;
    if (hide) {
        lv_obj_add_flag(s_pill, LV_OBJ_FLAG_HIDDEN);
    } else {
        char buf[24];
        snprintf(buf, sizeof(buf), LV_SYMBOL_BELL " %d Orca", count);
        lv_label_set_text(s_pill_lbl, buf);
        lv_obj_clear_flag(s_pill, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_pill);
    }
}

esp_err_t orca_notify_attach_pill(lv_display_t *display, orca_notify_launch_cb_t on_tap)
{
    s_launch_cb = on_tap;
    lv_obj_t *top = display ? lv_display_get_layer_top(display) : lv_layer_top();
    if (top == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_pill != NULL) {
        return ESP_OK;
    }

    s_pill = lv_button_create(top);
    if (s_pill == NULL) {
        return ESP_ERR_NO_MEM;
    }
    lv_obj_remove_style_all(s_pill);
    lv_obj_set_size(s_pill, LV_SIZE_CONTENT, 28);
    lv_obj_set_style_min_width(s_pill, 78, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(s_pill, 12, LV_PART_MAIN);
    lv_obj_set_style_radius(s_pill, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_pill, lv_color_hex(0x3B280D), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_pill, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_pill, lv_color_hex(0xFFB74D), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(s_pill, 0, LV_PART_MAIN);
    lv_obj_align(s_pill, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_add_flag(s_pill, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_pill, pill_click_cb, LV_EVENT_CLICKED, NULL);

    s_pill_lbl = lv_label_create(s_pill);
    lv_label_set_text(s_pill_lbl, "");
    lv_obj_set_style_text_font(s_pill_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_pill_lbl, lv_color_hex(0xFFB74D), LV_PART_MAIN);
    lv_obj_center(s_pill_lbl);

    if (s_pill_timer == NULL) {
        s_pill_timer = lv_timer_create(pill_timer_cb, ORCA_PILL_UPDATE_MS, NULL);
    }
    s_rendered_hidden = true;
    s_rendered_count = -1;
    return ESP_OK;
}

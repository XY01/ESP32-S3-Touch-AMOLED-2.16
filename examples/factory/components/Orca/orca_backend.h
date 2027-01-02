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
#include "orca_client.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ORCA_COMPOSER_IDLE = 0,
    ORCA_COMPOSER_RECORDING,
    ORCA_COMPOSER_TRANSCRIBING,
    ORCA_COMPOSER_REVIEW,
    ORCA_COMPOSER_SENDING,
    ORCA_COMPOSER_ERROR_TRANSCRIBE,
    ORCA_COMPOSER_ERROR_SEND,
} orca_composer_state_t;

typedef enum {
    ORCA_STT_STAGE_CONNECTING = 0,
    ORCA_STT_STAGE_UPLOADING,
    ORCA_STT_STAGE_TRANSCRIBING,
} orca_stt_stage_t;

typedef enum {
    ORCA_HEALTH_UNKNOWN = 0,
    ORCA_HEALTH_CHECKING,
    ORCA_HEALTH_OK,
    ORCA_HEALTH_ERROR,
} orca_health_state_t;

typedef struct {
    bool has_token;
    char token_hint[40];
    char host[ORCA_HOST_MAX];
    char fallback_ip[ORCA_IP_MAX];
    uint16_t port;
    bool auto_ts;
    bool chime_enabled;
    bool bg_poll_enabled;
    bool exclude_xrg;

    orca_health_state_t health_state;
    uint32_t health_rev;
    char health_summary[64];
    char health_detail[ORCA_ERR_MSG_MAX];

    bool online;
    bool loading_feed;
    int64_t rev;
    int needs_you_count;
    int needs_you_actionable;
    int in_flight_count;
    int waiting_count;
    int live_worker_count;
    int hosts_online;
    int hosts_total;
    uint8_t offline_count;
    char offline_hosts[ORCA_MAX_HEALTH_HOSTS][ORCA_HOST_NAME_MAX];
    uint8_t needs_you_len;
    uint8_t in_flight_len;
    uint32_t lists_rev;
    bool initial_sync_done;

    bool detail_loading;
    bool detail_loaded;
    char detail_uid[ORCA_UID_MAX];
    uint32_t detail_rev;

    orca_composer_state_t composer;
    uint32_t composer_rev;
    uint32_t elapsed_ms;
    uint8_t audio_level;
    uint8_t progress_pct;
    orca_stt_stage_t progress_stage;

    char draft_text[ORCA_TEXT_MAX];
    bool draft_spoken;
    char transcription_id[ORCA_UID_MAX];
    char error_msg[ORCA_ERR_MSG_MAX];
    bool error_is_auth;
    bool error_is_wifi;
    int last_http_status;
    bool reply_sent_ok;
    uint32_t reply_sent_rev;

    char notice_msg[ORCA_ERR_MSG_MAX];
    bool notice_is_error;
    uint32_t notice_rev;

    bool last_op_was_option;
} orca_snapshot_t;

/**
 * Initialize Orca's NVS-loaded RAM config and mutex.
 * Call once from app_main (internal SRAM stack) before orca_notify_start().
 */
esp_err_t orca_backend_init(void);

/** Start Orca's foreground worker task (10 KB internal stack). */
esp_err_t orca_backend_open(void);

/** Resume Orca's foreground worker and re-acquire its net_session lease. */
esp_err_t orca_backend_resume(void);

/** Cancel any recording/op and stop Orca's foreground worker task. */
void orca_backend_close(void);

/** Cancel active recording if the app pauses. */
void orca_backend_pause(void);

/** True while the Orca app is open/active. */
bool orca_backend_is_active(void);

/** Read-only RAM copy of current config (safe from PSRAM-stack tasks; no NVS!). */
void orca_backend_get_config_ram(orca_config_t *out_cfg);

void orca_backend_get_snapshot(orca_snapshot_t *out);
size_t orca_backend_get_needs_you(orca_ask_item_t *out, size_t max_items);
size_t orca_backend_get_in_flight(orca_in_flight_item_t *out, size_t max_items);
bool orca_backend_get_detail(orca_ask_detail_t *out);

void orca_backend_refresh_now(void);
void orca_backend_load_detail(const char *uid);
void orca_backend_clear_detail(void);

void orca_backend_record_start(const char *uid, const char *event_id);
void orca_backend_record_stop(void);
void orca_backend_record_cancel(void);
void orca_backend_cancel_op(void);
void orca_backend_retry_transcribe(void);
void orca_backend_update_draft(const char *uid, const char *event_id, const char *text, bool mark_spoken);
void orca_backend_discard_draft(void);
void orca_backend_back_to_review(void);
void orca_backend_send_draft_reply(void);
void orca_backend_send_option_reply(const orca_reply_req_t *req);

void orca_backend_import_sd(void);
void orca_backend_request_health_check(void);
void orca_backend_test_chime(void);

esp_err_t orca_backend_save_token(const char *token);
esp_err_t orca_backend_clear_token(void);
esp_err_t orca_backend_get_token_status(bool *out_set, size_t *out_len);
esp_err_t orca_backend_set_token_only(const char *raw_token, size_t *out_len);
esp_err_t orca_backend_save_server(const char *host, uint16_t port, const char *fallback_ip);
esp_err_t orca_backend_set_flags(bool auto_ts, bool chime, bool bg_poll, bool exclude_xrg);
esp_err_t orca_backend_run_health_check(orca_health_t *out);
void orca_backend_get_effective_server(char *host, size_t host_size, uint16_t *port,
                                       char *fallback_ip, size_t ip_size);

/** Register orca_token / orca_token_status / orca_health with the shared USB-Serial/JTAG console. */
void orca_serial_register(void);

#ifdef __cplusplus
}
#endif

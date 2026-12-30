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
#include "jot_client.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    JOT_STATE_SETUP_NEEDED = 0,
    JOT_STATE_IDLE,
    JOT_STATE_RECORDING,
    JOT_STATE_TRANSCRIBING,
    JOT_STATE_ERROR_TRANSCRIBE,
    JOT_STATE_REVIEW,
    JOT_STATE_SENDING_ROUTING,
    JOT_STATE_ERROR_CAPTURE,
    JOT_STATE_ROUTED,
} jot_state_t;

typedef enum {
    JOT_HEALTH_UNKNOWN = 0,
    JOT_HEALTH_CHECKING,
    JOT_HEALTH_OK,
    JOT_HEALTH_ERROR,
} jot_health_state_t;

#define JOT_HISTORY_MAX         12
#define JOT_HISTORY_SNIPPET_MAX 256

typedef struct {
    uint32_t seq;
    int64_t created_unix_s;
    uint32_t uptime_s;
    char snippet[JOT_HISTORY_SNIPPET_MAX];
    jot_note_result_t note;
} jot_history_entry_t;

typedef struct {
    jot_state_t state;
    uint32_t state_rev;
    uint32_t elapsed_ms;
    uint8_t audio_level;
    uint8_t progress_pct;
    jot_progress_stage_t progress_stage;

    bool has_token;
    char token_hint[40];
    char host[JOT_HOST_MAX];
    char fallback_ip[JOT_IP_MAX];
    uint16_t port;
    char device_id[JOT_DEVICE_ID_MAX];
    bool auto_ts;

    jot_health_state_t health_state;
    uint32_t health_rev;
    char health_summary[64];
    char health_detail[JOT_ERR_MSG_MAX];

    bool keep_note_pending;
    bool refresh_pending;
    bool error_is_auth;
    bool error_is_wifi;
    int last_http_status;
    char error_msg[JOT_ERR_MSG_MAX];
    char notice_msg[JOT_ERR_MSG_MAX];
    bool notice_is_error;
    uint32_t notice_rev;

    uint32_t history_rev;
    uint8_t history_count;
    uint32_t history_busy_seq;
    bool history_refresh_pending;
    bool history_keep_pending;

    char transcript[JOT_TEXT_MAX];
    jot_note_result_t note;
} jot_snapshot_t;

esp_err_t jot_backend_start(void);
void jot_backend_pause(void);
void jot_backend_stop(void);

void jot_backend_get_snapshot(jot_snapshot_t *out);

void jot_backend_record_start(void);
void jot_backend_record_stop(void);
void jot_backend_record_cancel(void);
void jot_backend_cancel_op(void);
void jot_backend_retry_transcribe(void);
void jot_backend_discard_to_idle(void);
void jot_backend_update_transcript(const char *text);
void jot_backend_send_capture(void);
void jot_backend_back_to_review(void);
void jot_backend_refresh_note(void);
void jot_backend_undo_outcome(uint8_t index);
void jot_backend_keep_note(void);
void jot_backend_import_sd(void);

size_t jot_backend_get_history(jot_history_entry_t *out, size_t max_entries);
void jot_backend_refresh_history_note(uint32_t seq);
void jot_backend_undo_history_outcome(uint32_t seq, uint8_t outcome_idx);
void jot_backend_keep_history_note(uint32_t seq);

esp_err_t jot_backend_save_token(const char *token);
esp_err_t jot_backend_clear_token(void);
esp_err_t jot_backend_get_token_status(bool *out_set, size_t *out_len);
esp_err_t jot_backend_set_token_only(const char *raw_token, size_t *out_len);
esp_err_t jot_backend_save_server(const char *host, uint16_t port, const char *fallback_ip);
void jot_backend_request_health_check(void);
esp_err_t jot_backend_run_health_check(jot_health_t *out);
void jot_backend_get_effective_server(char *host, size_t host_size, uint16_t *port, char *fallback_ip, size_t ip_size);

esp_err_t jot_serial_console_start(void);

#ifdef __cplusplus
}
#endif

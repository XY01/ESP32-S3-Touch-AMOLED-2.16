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

    bool bot_state_valid;
    int bot_unread;
    int bot_needs;
    int bot_open_turns;

    char transcript[JOT_TEXT_MAX];
    jot_note_result_t note;
} jot_snapshot_t;

#define JOT_BOT_MAX_MSGS        60

typedef enum {
    JOT_BOT_UI_IDLE = 0,
    JOT_BOT_UI_RECORDING,
    JOT_BOT_UI_TRANSCRIBING,
    JOT_BOT_UI_REVIEW,
    JOT_BOT_UI_SENDING,
    JOT_BOT_UI_ERROR_TRANSCRIBE,
    JOT_BOT_UI_ERROR_SEND,
} jot_bot_ui_state_t;

typedef struct {
    bool active;
    bool has_state;
    jot_bot_state_t state;
    uint32_t state_rev;

    bool loading_initial;
    bool loading_older;
    bool loading_recent;
    bool has_more;
    bool loaded_once;
    bool last_load_was_older;
    bool last_send_was_option;
    uint32_t msgs_rev;
    uint16_t msg_count;

    jot_bot_ui_state_t composer;
    uint32_t composer_rev;
    uint32_t elapsed_ms;
    uint8_t audio_level;
    uint8_t progress_pct;
    jot_progress_stage_t progress_stage;

    char draft_text[JOT_TEXT_MAX];
    bool draft_spoken;
    char transcription_id[JOT_ID_MAX];
    char reply_to_id[JOT_ID_MAX];
    char error_msg[JOT_ERR_MSG_MAX];
    bool error_is_auth;
    bool error_is_wifi;
    int last_http_status;
    char chat_error_msg[JOT_ERR_MSG_MAX];
} jot_bot_snapshot_t;

esp_err_t jot_backend_start(void);
esp_err_t jot_backend_resume(void);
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

/**
 * @brief Read-only snapshot of Jot's STT server configuration (host/ip/port/token).
 *
 * Safe to call even when the Jot app is closed. Reads NVS "jot" in READONLY
 * mode when Jot is inactive; caller must zeroize out_cfg with
 * mbedtls_platform_zeroize() after use.
 */
esp_err_t jot_backend_get_stt_config(jot_config_t *out_cfg);

/** @brief Return true while the Jot app backend is active/open. */
bool jot_backend_is_active(void);

void jot_backend_bot_open(void);
void jot_backend_bot_close(void);
void jot_backend_bot_get_snapshot(jot_bot_snapshot_t *out);
size_t jot_backend_bot_get_messages(jot_bot_message_t *out, size_t max_msgs);
void jot_backend_bot_poll_state(void);
void jot_backend_bot_fetch_latest(void);
void jot_backend_bot_load_older(void);
void jot_backend_bot_record_start(void);
void jot_backend_bot_record_stop(void);
void jot_backend_bot_record_cancel(void);
void jot_backend_bot_cancel_op(void);
void jot_backend_bot_retry_transcribe(void);
void jot_backend_bot_set_reply_to(const char *question_id);
void jot_backend_bot_update_draft(const char *text, bool mark_spoken);
void jot_backend_bot_send_draft(void);
void jot_backend_bot_send_option(const char *question_id, const char *option_text);
void jot_backend_bot_discard_draft(void);
void jot_backend_bot_back_to_review(void);

typedef struct {
    bool active;
    bool loading_lists;
    bool lists_loaded_once;
    uint32_t lists_rev;
    uint16_t list_count;
    char lists_error_msg[JOT_ERR_MSG_MAX];

    bool in_detail;
    char active_list_id[JOT_ID_MAX];
    jot_list_summary_t active_list;
    bool loading_detail;
    bool detail_loaded_once;
    uint32_t entries_rev;
    uint16_t entry_count;
    uint16_t pending_patch_count;
    char detail_error_msg[JOT_ERR_MSG_MAX];
} jot_lists_snapshot_t;

void jot_backend_lists_open(void);
void jot_backend_lists_close(void);
void jot_backend_lists_refresh(void);
void jot_backend_lists_open_detail(const char *list_id);
void jot_backend_lists_close_detail(void);
void jot_backend_lists_refresh_detail(void);
void jot_backend_lists_set_entry_done(const char *entry_id, bool done);
void jot_backend_lists_get_snapshot(jot_lists_snapshot_t *out);
size_t jot_backend_lists_get_summaries(jot_list_summary_t *out, size_t max_lists);
size_t jot_backend_lists_get_entries(jot_list_entry_t *out, size_t max_entries);

typedef bool (*jot_serial_line_cb_t)(const char *cmd, const char *arg, void (*reply_fn)(const char *));

esp_err_t jot_serial_console_start(void);
void jot_serial_register_handler(jot_serial_line_cb_t cb);

#ifdef __cplusplus
}
#endif

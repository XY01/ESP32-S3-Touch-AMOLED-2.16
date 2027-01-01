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

#define JOT_TOKEN_MAX       256
#define JOT_HOST_MAX        80
#define JOT_IP_MAX          16
#define JOT_DEVICE_ID_MAX   32
#define JOT_ID_MAX          64
#define JOT_TEXT_MAX        2048
#define JOT_SHORT_TEXT_MAX  128
#define JOT_CLIENT_REF_MAX  64
#define JOT_ERR_MSG_MAX     128
#define JOT_MAX_OUTCOMES    8

#define JOT_BOT_STATE_MAX   24
#define JOT_BOT_LINE_MAX    128
#define JOT_BOT_NAME_MAX    48
#define JOT_BOT_AT_MAX      40
#define JOT_BOT_BODY_MAX    1536
#define JOT_BOT_OPT_MAX     64
#define JOT_BOT_MAX_OPTIONS 6

#define JOT_LIST_NAME_MAX     64
#define JOT_LIST_ICON_MAX     32
#define JOT_ENTRY_TEXT_MAX    256
#define JOT_ENTRY_DETAIL_MAX  256
#define JOT_LIST_MAX_LISTS    32
#define JOT_LIST_MAX_ENTRIES  120

typedef struct {
    char token[JOT_TOKEN_MAX];
    char host[JOT_HOST_MAX];
    char fallback_ip[JOT_IP_MAX];
    uint16_t port;
    char device_id[JOT_DEVICE_ID_MAX];
    bool auto_ts;
} jot_config_t;

typedef struct {
    char target_type[24];
    char target_id[JOT_ID_MAX];
    char title[JOT_SHORT_TEXT_MAX];
    char for_name[48];
    char list_name[48];
    bool undone;
    bool undo_pending;
} jot_outcome_t;

typedef struct {
    char note_id[JOT_ID_MAX];
    char status[24];
    bool kept_as_note;
    bool still_classifying;
    bool routing_failed;
    uint8_t outcome_count;
    uint8_t extra_outcome_count;
    jot_outcome_t outcomes[JOT_MAX_OUTCOMES];
} jot_note_result_t;

typedef enum {
    JOT_PROGRESS_CONNECTING = 0,
    JOT_PROGRESS_UPLOADING,
    JOT_PROGRESS_TRANSCRIBING,
    JOT_PROGRESS_SENDING,
    JOT_PROGRESS_ROUTING,
} jot_progress_stage_t;

typedef void (*jot_progress_cb_t)(jot_progress_stage_t stage, uint8_t pct, void *user_data);

typedef struct jot_client jot_client_t;

jot_client_t *jot_client_create(void);
void jot_client_close(jot_client_t *client);
void jot_client_destroy(jot_client_t *client);

typedef struct {
    bool wifi_connected;
    char wifi_ip[16];
    bool ts_enabled;
    int ts_state;
    char ts_label[24];
    bool ts_connected;
    bool derp_connected;
    bool wg_netif_up;
    char ts_vpn_ip[16];
    int peer_count;
    int direct_peer_count;
    bool peer_found;
    bool resolved_by_name;
    char peer_ip[16];
    char peer_hostname[64];
    bool peer_online;
    bool peer_direct_path;
    char peer_endpoint[24];
    int wg_peer_index;
    bool wg_session_up;
    bool peer_ready_ok;
    esp_err_t peer_ready_err;
    uint32_t peer_ready_ms;
    bool tcp_ok;
    int tcp_errno;
    uint32_t tcp_ms;
    bool tls_attempted;
    bool tls_ok;
    esp_err_t tls_last_err;
    int tls_mbedtls_err;
    int tls_cert_flags;
    int http_status;
    uint32_t http_ms;
    bool auth_checked;
    int auth_http_status;
    bool ok;
    char summary[64];
    char detail[JOT_ERR_MSG_MAX];
} jot_health_t;

esp_err_t jot_client_check_health(
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    jot_health_t *out);

esp_err_t jot_client_transcribe_wav(
    jot_client_t *client,
    const jot_config_t *cfg,
    const uint8_t *wav_data,
    size_t wav_len,
    const volatile bool *abort_flag,
    jot_progress_cb_t progress_cb,
    void *progress_ctx,
    char *out_text,
    size_t out_text_size,
    char *out_job_id,
    size_t out_job_id_size,
    bool *out_empty_speech,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_capture_and_route(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *text,
    const char *client_ref,
    const volatile bool *abort_flag,
    jot_progress_cb_t progress_cb,
    void *progress_ctx,
    jot_note_result_t *out_result,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_refresh_note(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *note_id,
    const volatile bool *abort_flag,
    jot_note_result_t *out_result,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_undo_outcome(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *note_id,
    const char *target_type,
    const char *target_id,
    const volatile bool *abort_flag,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_keep_note(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *note_id,
    const volatile bool *abort_flag,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

typedef struct {
    bool enabled;
    char bot_id[JOT_ID_MAX];
    char bot_handle[JOT_BOT_NAME_MAX];
    char bot_display_name[JOT_BOT_NAME_MAX];
    char state[JOT_BOT_STATE_MAX];
    char line[JOT_BOT_LINE_MAX];
    int needs;
    int unread;
    int open_turns;
} jot_bot_state_t;

typedef struct {
    char id[JOT_ID_MAX];
    char at[JOT_BOT_AT_MAX];
    bool mine;
    bool answered;
    char kind[16];
    char body[JOT_BOT_BODY_MAX];
    char reply_to_id[JOT_ID_MAX];
    char turn_id[JOT_ID_MAX];
    uint8_t option_count;
    char options[JOT_BOT_MAX_OPTIONS][JOT_BOT_OPT_MAX];
} jot_bot_message_t;

typedef struct {
    char chat_id[JOT_ID_MAX];
    bool has_more;
    bool has_state;
    jot_bot_state_t state;
    int unread;
    char oldest_at[JOT_BOT_AT_MAX];
    size_t msg_count;
} jot_bot_chat_page_t;

esp_err_t jot_client_bot_get_state(
    jot_client_t *client,
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    jot_bot_state_t *out_state,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_bot_get_chat(
    jot_client_t *client,
    const jot_config_t *cfg,
    int limit,
    const char *before_at,
    const volatile bool *abort_flag,
    jot_bot_message_t *out_msgs,
    size_t max_msgs,
    jot_bot_chat_page_t *out_page,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_bot_send_message(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *body,
    bool spoken,
    const char *transcription_id,
    const char *reply_to,
    const volatile bool *abort_flag,
    jot_bot_message_t *out_msg,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_bot_mark_read(
    jot_client_t *client,
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

typedef struct {
    char id[JOT_ID_MAX];
    char name[JOT_LIST_NAME_MAX];
    char icon[JOT_LIST_ICON_MAX];
    char owner_id[JOT_ID_MAX];
    bool family_default;
    int open_count;
    int done_count;
} jot_list_summary_t;

typedef struct {
    char id[JOT_ID_MAX];
    char list_id[JOT_ID_MAX];
    char text[JOT_ENTRY_TEXT_MAX];
    char detail[JOT_ENTRY_DETAIL_MAX];
    bool done;
    char done_by[JOT_BOT_NAME_MAX];
    char done_at[JOT_BOT_AT_MAX];
    double rank;
    bool patch_pending;
} jot_list_entry_t;

esp_err_t jot_client_get_lists(
    jot_client_t *client,
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    jot_list_summary_t *out_lists,
    size_t max_lists,
    size_t *out_count,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_probe_lists(
    const jot_config_t *cfg,
    int *out_http_status,
    size_t *out_body_len,
    char *out_schema,
    size_t out_schema_size,
    size_t *out_parsed_count,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_get_list_detail(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *list_id,
    const volatile bool *abort_flag,
    jot_list_summary_t *out_summary,
    jot_list_entry_t *out_entries,
    size_t max_entries,
    size_t *out_count,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t jot_client_patch_entry_done(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *entry_id,
    bool done,
    const volatile bool *abort_flag,
    jot_list_entry_t *out_entry,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

#ifdef __cplusplus
}
#endif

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

#ifdef __cplusplus
}
#endif

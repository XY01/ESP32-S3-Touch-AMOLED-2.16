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

#define ORCA_DEFAULT_HOST         "bradsmint-desktop.tailec0914.ts.net"
#define ORCA_DEFAULT_IP           "100.92.148.41"
#define ORCA_DEFAULT_PORT         8448

#define ORCA_TOKEN_MAX            256
#define ORCA_HOST_MAX             80
#define ORCA_IP_MAX               16
#define ORCA_ERR_MSG_MAX          128
#define ORCA_CLIENT_REF_MAX       64

#define ORCA_UID_MAX              64
#define ORCA_EVENT_ID_MAX         32
#define ORCA_HOST_NAME_MAX        24
#define ORCA_BOT_NAME_MAX         36
#define ORCA_TITLE_MAX            140
#define ORCA_GIST_MAX             260
#define ORCA_FULL_TEXT_MAX        3072
#define ORCA_DONE_MEANS_MAX       256
#define ORCA_QUESTION_MAX         160
#define ORCA_REPLY_LABEL_MAX      68
#define ORCA_REPLY_DETAIL_MAX     84
#define ORCA_AGENT_MAX            24
#define ORCA_WORKSPACE_MAX        96
#define ORCA_STATE_MAX            24
#define ORCA_PR_URL_MAX           128
#define ORCA_TEXT_MAX             2048

#define ORCA_MAX_NEEDS_YOU        16
#define ORCA_MAX_IN_FLIGHT        24
#define ORCA_MAX_DECISIONS        4
#define ORCA_MAX_REPLIES          6
#define ORCA_MAX_HEALTH_HOSTS     6

typedef struct {
    char token[ORCA_TOKEN_MAX];
    char host[ORCA_HOST_MAX];
    char fallback_ip[ORCA_IP_MAX];
    uint16_t port;
    bool auto_ts;
    bool chime_enabled;
    bool bg_poll_enabled;
    bool exclude_xrg;
} orca_config_t;

typedef struct {
    char name[ORCA_HOST_NAME_MAX];
    bool online;
    uint16_t bots;
    int64_t last_ok_at; /* Unix seconds */
    char error[48];
} orca_health_host_t;

typedef struct {
    bool wifi_connected;
    char wifi_ip[16];
    bool ts_enabled;
    char ts_label[24];
    bool ts_connected;
    bool derp_connected;
    char ts_vpn_ip[16];
    bool peer_found;
    char peer_ip[16];
    char peer_hostname[64];
    bool peer_online;
    bool peer_direct_path;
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
    bool summary_ok;
    int needs_you_count;
    int needs_you_actionable;
    int in_flight_count;
    int live_worker_count;
    int hosts_online;
    int hosts_total;
    int64_t rev;
    uint32_t cache_age_ms;
    uint8_t host_count;
    orca_health_host_t hosts[ORCA_MAX_HEALTH_HOSTS];
    bool ok;
    char summary[64];
    char detail[ORCA_ERR_MSG_MAX];
} orca_health_t;

typedef struct {
    bool valid;
    char uid[ORCA_UID_MAX];
    char event_id[ORCA_EVENT_ID_MAX];
    char host[ORCA_HOST_NAME_MAX];
    char bot[ORCA_BOT_NAME_MAX];
    int number;
    char title[ORCA_TITLE_MAX];
    int64_t updated_at; /* Unix seconds */
} orca_latest_ask_t;

typedef struct {
    int64_t rev;
    int needs_you_count;
    int needs_you_actionable;
    int in_flight_count;
    int live_worker_count;
    int hosts_online;
    int hosts_total;
    orca_latest_ask_t latest_ask;
} orca_summary_t;

typedef struct {
    char label[ORCA_REPLY_LABEL_MAX];
    char detail[ORCA_REPLY_DETAIL_MAX];
    bool recommended;
} orca_reply_option_t;

typedef struct {
    char question[ORCA_QUESTION_MAX];
    bool multi;
    uint8_t reply_count;
    orca_reply_option_t replies[ORCA_MAX_REPLIES];
} orca_decision_t;

typedef struct {
    char uid[ORCA_UID_MAX];
    int number;
    char host[ORCA_HOST_NAME_MAX];
    char bot[ORCA_BOT_NAME_MAX];
    char title[ORCA_TITLE_MAX];
    char gist[ORCA_GIST_MAX];
    char question_event_id[ORCA_EVENT_ID_MAX];
    int64_t updated_at; /* Unix seconds */
    uint32_t age_s;
    bool has_more_text;
    bool has_pending_reply;
    char pending_preview[96];
    uint8_t decision_count;
    orca_decision_t decisions[ORCA_MAX_DECISIONS];
} orca_ask_item_t;

typedef struct {
    orca_ask_item_t item;
    char full_text[ORCA_FULL_TEXT_MAX];
    char done_means[ORCA_DONE_MEANS_MAX];
} orca_ask_detail_t;

typedef struct {
    char id[ORCA_UID_MAX];
    bool is_worker;
    char host[ORCA_HOST_NAME_MAX];
    char bot[ORCA_BOT_NAME_MAX];
    int item_number;
    char title[ORCA_TITLE_MAX];
    char state[ORCA_STATE_MAX];
    char agent[ORCA_AGENT_MAX];
    char workspace[ORCA_WORKSPACE_MAX];
    int64_t started_at; /* Unix seconds */
    uint32_t elapsed_s;
    char pr_url[ORCA_PR_URL_MAX];
} orca_in_flight_item_t;

typedef struct {
    int64_t rev;
    uint8_t offline_count;
    char offline_hosts[ORCA_MAX_HEALTH_HOSTS][ORCA_HOST_NAME_MAX];
    uint8_t count;
} orca_list_meta_t;

typedef struct {
    char question[ORCA_QUESTION_MAX];
    uint8_t label_count;
    char labels[ORCA_MAX_REPLIES][ORCA_REPLY_LABEL_MAX];
} orca_reply_answer_t;

typedef struct {
    char uid[ORCA_UID_MAX];
    char client_ref[ORCA_CLIENT_REF_MAX];
    char question_event_id[ORCA_EVENT_ID_MAX];
    char mode[16]; /* "option", "multi_option", "voice", "text" */
    char text[ORCA_TEXT_MAX];
    bool spoken;
    char transcription_id[ORCA_UID_MAX];
    uint8_t answer_count;
    orca_reply_answer_t answers[ORCA_MAX_DECISIONS];
} orca_reply_req_t;

typedef struct {
    bool ok;
    char status[32];
    char request_id[ORCA_UID_MAX];
    int64_t rev;
} orca_reply_resp_t;

typedef struct orca_client orca_client_t;

orca_client_t *orca_client_create(void);
void orca_client_close(orca_client_t *client);
void orca_client_destroy(orca_client_t *client);

bool orca_host_is_excluded(const char *host, bool exclude_xrg);

esp_err_t orca_client_check_health(
    const orca_config_t *cfg,
    const volatile bool *abort_flag,
    orca_health_t *out);

esp_err_t orca_client_get_summary(
    orca_client_t *client,
    const orca_config_t *cfg,
    int64_t since_rev,
    bool keep_alive,
    const volatile bool *abort_flag,
    orca_summary_t *out_summary,
    bool *out_not_modified,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t orca_client_get_needs_you(
    orca_client_t *client,
    const orca_config_t *cfg,
    const volatile bool *abort_flag,
    orca_ask_item_t *out_items,
    size_t max_items,
    orca_list_meta_t *out_meta,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t orca_client_get_needs_you_detail(
    orca_client_t *client,
    const orca_config_t *cfg,
    const char *uid,
    const volatile bool *abort_flag,
    orca_ask_detail_t *out_detail,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t orca_client_get_in_flight(
    orca_client_t *client,
    const orca_config_t *cfg,
    const volatile bool *abort_flag,
    orca_in_flight_item_t *out_items,
    size_t max_items,
    orca_list_meta_t *out_meta,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

esp_err_t orca_client_send_reply(
    orca_client_t *client,
    const orca_config_t *cfg,
    const orca_reply_req_t *req,
    const volatile bool *abort_flag,
    orca_reply_resp_t *out_resp,
    int *out_http_status,
    char *out_error,
    size_t out_error_size);

#ifdef __cplusplus
}
#endif

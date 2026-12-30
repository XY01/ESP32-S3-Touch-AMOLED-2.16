/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "jot_client.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "jot_ts_bridge.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "jot_client";
static const char *MEM_TAG = "jot_mem";

#define JOT_HTTP_RX_BUF_SIZE        4096
#define JOT_HTTP_TX_BUF_SIZE        2048
#define JOT_RESP_BUF_SIZE           (16 * 1024)
#define JOT_UPLOAD_SLICE_BYTES      4096
#define JOT_HTTP_TIMEOUT_MS         20000
#define JOT_PEER_TIMEOUT_MS         15000
#define JOT_TRANSCRIBE_POLL_MS      1000
#define JOT_TRANSCRIBE_MAX_WAIT_MS  45000
#define JOT_ROUTE_POLL_MS           1500
#define JOT_ROUTE_MAX_WAIT_MS       30000
#define JOT_MAX_WAV_BYTES           (25 * 1024 * 1024)

struct jot_client {
    esp_http_client_handle_t http;
    char resolved_ip[JOT_IP_MAX];
    char active_host[JOT_HOST_MAX];
    uint16_t active_port;
    uint32_t token_hash;
    bool connected_once;
};

static void *psram_malloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = malloc(size);
    }
    return p;
}

static uint32_t fnv1a_hash(const char *s)
{
    uint32_t h = 2166136261u;
    if (!s) {
        return h;
    }
    while (*s) {
        h ^= (uint8_t)(*s++);
        h *= 16777619u;
    }
    return h;
}

static void log_mem_watermark(const char *phase)
{
    const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t min_int = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(MEM_TAG, "[%s] free_int=%u B min_int=%u B free_psram=%u B",
             phase, (unsigned)free_int, (unsigned)min_int, (unsigned)free_psram);
}

static void set_error(char *out, size_t out_size, const char *msg)
{
    if (out && out_size > 0) {
        strlcpy(out, msg ? msg : "Unknown error", out_size);
    }
}

static bool is_aborted(const volatile bool *abort_flag)
{
    return abort_flag && *abort_flag;
}

static bool delay_cancelable(uint32_t ms, const volatile bool *abort_flag)
{
    uint32_t remaining = ms;
    while (remaining > 0) {
        if (is_aborted(abort_flag)) {
            return false;
        }
        const uint32_t slice = remaining > 100 ? 100 : remaining;
        vTaskDelay(pdMS_TO_TICKS(slice));
        remaining -= slice;
    }
    return !is_aborted(abort_flag);
}

static bool is_safe_path_token(const char *s)
{
    if (!s || !s[0]) {
        return false;
    }
    for (const char *p = s; *p; ++p) {
        const unsigned char c = (unsigned char)*p;
        const bool ok = isalnum(c) || c == '.' || c == '_' || c == '~' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool is_blank_string(const char *s)
{
    if (!s) {
        return true;
    }
    while (*s) {
        if (!isspace((unsigned char)*s)) {
            return false;
        }
        ++s;
    }
    return true;
}

static void json_copy_id(const cJSON *obj, const char *key, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    out[0] = '\0';
    if (!obj || !key) {
        return;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item) {
        return;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        strlcpy(out, item->valuestring, out_len);
    } else if (cJSON_IsNumber(item)) {
        snprintf(out, out_len, "%.0f", item->valuedouble);
    }
}

static void json_copy_str(const cJSON *obj, const char *key, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    out[0] = '\0';
    if (!obj || !key) {
        return;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        strlcpy(out, item->valuestring, out_len);
    }
}

static void format_http_error(int status, const char *resp_body, char *out_err, size_t out_err_size)
{
    if (status == 401 || status == 403) {
        snprintf(out_err, out_err_size,
                 "Auth rejected (HTTP %d) - check token in Jot settings", status);
        return;
    }

    if (resp_body && resp_body[0]) {
        cJSON *root = cJSON_Parse(resp_body);
        if (root) {
            char detail[96] = {};
            json_copy_str(root, "error", detail, sizeof(detail));
            if (!detail[0]) {
                json_copy_str(root, "message", detail, sizeof(detail));
            }
            if (!detail[0]) {
                json_copy_str(root, "detail", detail, sizeof(detail));
            }
            cJSON_Delete(root);
            if (detail[0]) {
                snprintf(out_err, out_err_size, "HTTP %d: %s", status, detail);
                return;
            }
        }
    }

    snprintf(out_err, out_err_size, "Server returned HTTP %d", status);
}

static void format_peer_error(esp_err_t err, char *out_err, size_t out_err_size)
{
    switch (err) {
    case ESP_ERR_TIMEOUT:
        set_error(out_err, out_err_size, "Cannot reach Minty over Tailscale");
        break;
    case ESP_ERR_NOT_FOUND:
        set_error(out_err, out_err_size, "Minty peer address not found");
        break;
    case ESP_ERR_INVALID_STATE:
    default: {
        jot_net_status_t net = {};
        jot_ts_get_net_status(&net);
        if (!net.wifi_connected) {
            set_error(out_err, out_err_size, "Wi-Fi disconnected");
        } else if (net.ts_state == JOT_TS_NEEDS_LOGIN) {
            set_error(out_err, out_err_size, "Tailscale needs login in Settings");
        } else if (net.ts_state == JOT_TS_OFF) {
            set_error(out_err, out_err_size, "Tailscale VPN is off");
        } else {
            set_error(out_err, out_err_size, "Tailscale not ready yet");
        }
        break;
    }
    }
}

jot_client_t *jot_client_create(void)
{
    jot_client_t *c = (jot_client_t *)psram_malloc(sizeof(jot_client_t));
    if (!c) {
        return NULL;
    }
    memset(c, 0, sizeof(*c));
    return c;
}

void jot_client_close(jot_client_t *client)
{
    if (!client) {
        return;
    }
    if (client->http) {
        esp_http_client_cleanup(client->http);
        client->http = NULL;
        client->connected_once = false;
        log_mem_watermark("client_closed");
    }
    client->resolved_ip[0] = '\0';
}

void jot_client_destroy(jot_client_t *client)
{
    if (!client) {
        return;
    }
    jot_client_close(client);
    free(client);
}

static esp_err_t ensure_http_handle(
    jot_client_t *client,
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    jot_progress_cb_t progress_cb,
    void *progress_ctx,
    char *out_err,
    size_t out_err_size)
{
    if (!client || !cfg || !cfg->token[0] || !cfg->host[0] || cfg->port == 0) {
        set_error(out_err, out_err_size, "Jot server/token not configured");
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t thash = fnv1a_hash(cfg->token);
    if (client->http &&
            strcmp(client->active_host, cfg->host) == 0 &&
            client->active_port == cfg->port &&
            client->token_hash == thash) {
        return ESP_OK;
    }

    jot_client_close(client);

    if (progress_cb) {
        progress_cb(JOT_PROGRESS_CONNECTING, 0, progress_ctx);
    }

    char ip_str[JOT_IP_MAX] = {};
    esp_err_t peer_err = jot_ts_ensure_peer_ready(
        cfg->host, cfg->fallback_ip, JOT_PEER_TIMEOUT_MS, abort_flag, ip_str, sizeof(ip_str));
    if (is_aborted(abort_flag)) {
        set_error(out_err, out_err_size, "Cancelled");
        return ESP_ERR_INVALID_STATE;
    }
    if (peer_err != ESP_OK) {
        format_peer_error(peer_err, out_err, out_err_size);
        return peer_err;
    }

    log_mem_watermark("pre_tls");

    esp_http_client_config_t http_cfg = {
        .host = ip_str,
        .port = (int)cfg->port,
        .path = "/api/transcribe",
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .tls_version = ESP_HTTP_CLIENT_TLS_VER_TLS_1_2,
        .timeout_ms = JOT_HTTP_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .max_authorization_retries = -1,
        .buffer_size = JOT_HTTP_RX_BUF_SIZE,
        .buffer_size_tx = JOT_HTTP_TX_BUF_SIZE,
        .skip_cert_common_name_check = false,
        .common_name = cfg->host,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
        .keep_alive_idle = 15,
        .keep_alive_interval = 5,
        .keep_alive_count = 3,
    };

    esp_http_client_handle_t http = esp_http_client_init(&http_cfg);
    if (!http) {
        set_error(out_err, out_err_size, "HTTP client init failed");
        return ESP_ERR_NO_MEM;
    }

    char host_hdr[JOT_HOST_MAX + 12];
    if (cfg->port == 443) {
        snprintf(host_hdr, sizeof(host_hdr), "%s", cfg->host);
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", cfg->host, (unsigned)cfg->port);
    }
    esp_err_t err = esp_http_client_set_header(http, "Host", host_hdr);
    if (err == ESP_OK) {
        const size_t auth_len = 7 + strlen(cfg->token) + 1;
        char *auth_hdr = (char *)psram_malloc(auth_len);
        if (!auth_hdr) {
            err = ESP_ERR_NO_MEM;
        } else {
            snprintf(auth_hdr, auth_len, "Bearer %s", cfg->token);
            err = esp_http_client_set_header(http, "Authorization", auth_hdr);
            mbedtls_platform_zeroize(auth_hdr, auth_len);
            free(auth_hdr);
        }
    }
    if (err != ESP_OK) {
        esp_http_client_cleanup(http);
        set_error(out_err, out_err_size, "Failed to set HTTP headers");
        return err;
    }

    client->http = http;
    strlcpy(client->resolved_ip, ip_str, sizeof(client->resolved_ip));
    strlcpy(client->active_host, cfg->host, sizeof(client->active_host));
    client->active_port = cfg->port;
    client->token_hash = thash;
    client->connected_once = false;

    ESP_LOGI(TAG, "TLS client prepared for %s:%u via %s", cfg->host, (unsigned)cfg->port, ip_str);
    return ESP_OK;
}

static esp_err_t read_response_body(
    esp_http_client_handle_t http,
    char *resp_buf,
    size_t resp_cap,
    const volatile bool *abort_flag,
    int *out_status,
    size_t *out_len)
{
    int64_t content_len = esp_http_client_fetch_headers(http);
    if (content_len < 0) {
        return ESP_FAIL;
    }
    const int status = esp_http_client_get_status_code(http);
    if (out_status) {
        *out_status = status;
    }

    size_t total = 0;
    while (total + 1 < resp_cap) {
        if (is_aborted(abort_flag)) {
            return ESP_ERR_INVALID_STATE;
        }
        const int want = (int)(resp_cap - 1 - total);
        const int r = esp_http_client_read(http, resp_buf + total, want);
        if (r < 0) {
            return ESP_FAIL;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }
    resp_buf[total] = '\0';

    /* Drain any trailing bytes so keep-alive stays synchronized. */
    (void)esp_http_client_flush_response(http, NULL);
    if (out_len) {
        *out_len = total;
    }
    return ESP_OK;
}

static esp_err_t execute_simple_request(
    jot_client_t *client,
    const jot_config_t *cfg,
    esp_http_client_method_t method,
    const char *path,
    const char *content_type,
    const char *body,
    size_t body_len,
    const volatile bool *abort_flag,
    jot_progress_cb_t progress_cb,
    void *progress_ctx,
    char *resp_buf,
    size_t resp_cap,
    int *out_status,
    char *out_err,
    size_t out_err_size)
{
    if (out_status) {
        *out_status = 0;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (is_aborted(abort_flag)) {
            set_error(out_err, out_err_size, "Cancelled");
            return ESP_ERR_INVALID_STATE;
        }

        const bool was_reused = (client->http != NULL && client->connected_once);
        esp_err_t err = ensure_http_handle(
            client, cfg, abort_flag, progress_cb, progress_ctx, out_err, out_err_size);
        if (err != ESP_OK) {
            return err;
        }

        esp_http_client_handle_t http = client->http;
        err = esp_http_client_set_method(http, method);
        if (err == ESP_OK) {
            err = esp_http_client_set_url(http, path);
        }
        if (err == ESP_OK) {
            if (content_type && content_type[0]) {
                err = esp_http_client_set_header(http, "Content-Type", content_type);
            } else {
                (void)esp_http_client_delete_header(http, "Content-Type");
            }
        }
        if (err != ESP_OK) {
            jot_client_close(client);
            set_error(out_err, out_err_size, "Failed to prepare HTTP request");
            return err;
        }

        err = esp_http_client_open(http, (int)body_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "http open failed (%s) on %s (attempt=%d reused=%d)",
                     esp_err_to_name(err), path, attempt + 1, (int)was_reused);
            jot_client_close(client);
            if (attempt == 0 && was_reused) {
                continue;
            }
            set_error(out_err, out_err_size, "TLS connection to Minty failed");
            return err;
        }

        if (body && body_len > 0) {
            size_t sent = 0;
            while (sent < body_len) {
                if (is_aborted(abort_flag)) {
                    jot_client_close(client);
                    set_error(out_err, out_err_size, "Cancelled");
                    return ESP_ERR_INVALID_STATE;
                }
                const size_t chunk = (body_len - sent) > JOT_UPLOAD_SLICE_BYTES
                                         ? JOT_UPLOAD_SLICE_BYTES
                                         : (body_len - sent);
                const int w = esp_http_client_write(http, body + sent, (int)chunk);
                if (w <= 0) {
                    ESP_LOGW(TAG, "http write failed on %s (attempt=%d)", path, attempt + 1);
                    jot_client_close(client);
                    if (attempt == 0 && was_reused) {
                        goto retry_next;
                    }
                    set_error(out_err, out_err_size, "Failed sending request body");
                    return ESP_FAIL;
                }
                sent += (size_t)w;
            }
        }

        size_t resp_len = 0;
        err = read_response_body(http, resp_buf, resp_cap, abort_flag, out_status, &resp_len);
        if (err != ESP_OK) {
            jot_client_close(client);
            if (is_aborted(abort_flag)) {
                set_error(out_err, out_err_size, "Cancelled");
                return ESP_ERR_INVALID_STATE;
            }
            if (attempt == 0 && was_reused) {
                continue;
            }
            set_error(out_err, out_err_size, "Failed reading server response");
            return err;
        }

        client->connected_once = true;
        return ESP_OK;

retry_next:
        continue;
    }

    set_error(out_err, out_err_size, "Connection to Minty failed");
    return ESP_FAIL;
}

static void parse_outcomes(const cJSON *root, jot_note_result_t *out)
{
    out->outcome_count = 0;
    out->extra_outcome_count = 0;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "outcomes");
    if (!cJSON_IsArray(arr)) {
        return;
    }

    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) {
            continue;
        }
        if (out->outcome_count >= JOT_MAX_OUTCOMES) {
            out->extra_outcome_count++;
            continue;
        }
        jot_outcome_t *dst = &out->outcomes[out->outcome_count++];
        memset(dst, 0, sizeof(*dst));
        json_copy_str(item, "target_type", dst->target_type, sizeof(dst->target_type));
        json_copy_id(item, "target_id", dst->target_id, sizeof(dst->target_id));
        json_copy_str(item, "title", dst->title, sizeof(dst->title));
        json_copy_str(item, "for_name", dst->for_name, sizeof(dst->for_name));
        json_copy_str(item, "list_name", dst->list_name, sizeof(dst->list_name));
    }
}

static bool parse_note_json(const char *json_str, jot_note_result_t *out)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        return false;
    }
    char note_id[JOT_ID_MAX] = {};
    json_copy_id(root, "id", note_id, sizeof(note_id));
    if (note_id[0]) {
        strlcpy(out->note_id, note_id, sizeof(out->note_id));
    }
    json_copy_str(root, "status", out->status, sizeof(out->status));
    parse_outcomes(root, out);
    out->still_classifying = (strcmp(out->status, "classifying") == 0);
    out->routing_failed = (strcmp(out->status, "failed") == 0);
    cJSON_Delete(root);
    return true;
}

static esp_err_t write_all_http(
    esp_http_client_handle_t http,
    const uint8_t *data,
    size_t len,
    const volatile bool *abort_flag)
{
    size_t sent = 0;
    while (sent < len) {
        if (is_aborted(abort_flag)) {
            return ESP_ERR_INVALID_STATE;
        }
        const size_t chunk = (len - sent) > JOT_UPLOAD_SLICE_BYTES
                                 ? JOT_UPLOAD_SLICE_BYTES
                                 : (len - sent);
        const int w = esp_http_client_write(http, (const char *)(data + sent), (int)chunk);
        if (w <= 0) {
            return ESP_FAIL;
        }
        sent += (size_t)w;
    }
    return ESP_OK;
}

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
    size_t out_error_size)
{
    if (out_text && out_text_size > 0) {
        out_text[0] = '\0';
    }
    if (out_empty_speech) {
        *out_empty_speech = false;
    }
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!client || !cfg || !wav_data || wav_len <= 44 || wav_len > JOT_MAX_WAV_BYTES) {
        set_error(out_error, out_error_size, "Invalid audio buffer");
        return ESP_ERR_INVALID_ARG;
    }

    char *resp_buf = (char *)psram_malloc(JOT_RESP_BUF_SIZE);
    char *prefix = (char *)psram_malloc(256);
    if (!resp_buf || !prefix) {
        free(resp_buf);
        free(prefix);
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    char boundary[48];
    char suffix[64];
    char ct_hdr[96];
    snprintf(boundary, sizeof(boundary), "----JotWav%08lx%08lx",
             (unsigned long)esp_random(), (unsigned long)esp_random());
    const int prefix_len = snprintf(
        prefix, 256,
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"audio\"; filename=\"note.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        boundary);
    const int suffix_len = snprintf(suffix, sizeof(suffix), "\r\n--%s--\r\n", boundary);
    if (prefix_len <= 0 || prefix_len >= 256 || suffix_len <= 0 || suffix_len >= (int)sizeof(suffix)) {
        free(resp_buf);
        free(prefix);
        set_error(out_error, out_error_size, "Multipart format error");
        return ESP_FAIL;
    }
    const int total_len = prefix_len + (int)wav_len + suffix_len;
    snprintf(ct_hdr, sizeof(ct_hdr), "multipart/form-data; boundary=%s", boundary);

    esp_err_t err = ESP_FAIL;
    int status = 0;

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (is_aborted(abort_flag)) {
            set_error(out_error, out_error_size, "Cancelled");
            err = ESP_ERR_INVALID_STATE;
            goto cleanup;
        }
        const bool was_reused = (client->http != NULL && client->connected_once);
        err = ensure_http_handle(client, cfg, abort_flag, progress_cb, progress_ctx,
                                 out_error, out_error_size);
        if (err != ESP_OK) {
            goto cleanup;
        }

        esp_http_client_handle_t http = client->http;
        if (esp_http_client_set_method(http, HTTP_METHOD_POST) != ESP_OK ||
                esp_http_client_set_url(http, "/api/transcribe") != ESP_OK ||
                esp_http_client_set_header(http, "Content-Type", ct_hdr) != ESP_OK) {
            jot_client_close(client);
            set_error(out_error, out_error_size, "Failed to prepare upload");
            err = ESP_FAIL;
            goto cleanup;
        }

        if (progress_cb) {
            progress_cb(JOT_PROGRESS_UPLOADING, 0, progress_ctx);
        }

        err = esp_http_client_open(http, total_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Upload open failed (%s), attempt=%d reused=%d",
                     esp_err_to_name(err), attempt + 1, (int)was_reused);
            jot_client_close(client);
            if (attempt == 0 && was_reused) {
                continue;
            }
            set_error(out_error, out_error_size, "TLS connection to Minty failed");
            goto cleanup;
        }

        err = write_all_http(http, (const uint8_t *)prefix, (size_t)prefix_len, abort_flag);
        size_t sent = 0;
        while (err == ESP_OK && sent < wav_len) {
            if (is_aborted(abort_flag)) {
                err = ESP_ERR_INVALID_STATE;
                break;
            }
            const size_t chunk = (wav_len - sent) > JOT_UPLOAD_SLICE_BYTES
                                     ? JOT_UPLOAD_SLICE_BYTES
                                     : (wav_len - sent);
            const int w = esp_http_client_write(http, (const char *)(wav_data + sent), (int)chunk);
            if (w <= 0) {
                err = ESP_FAIL;
                break;
            }
            sent += (size_t)w;
            if (progress_cb) {
                const uint8_t pct = (uint8_t)((sent * 100ULL) / wav_len);
                progress_cb(JOT_PROGRESS_UPLOADING, pct, progress_ctx);
            }
        }
        if (err == ESP_OK) {
            err = write_all_http(http, (const uint8_t *)suffix, (size_t)suffix_len, abort_flag);
        }
        if (err != ESP_OK) {
            jot_client_close(client);
            if (is_aborted(abort_flag)) {
                set_error(out_error, out_error_size, "Cancelled");
                goto cleanup;
            }
            if (attempt == 0 && was_reused) {
                continue;
            }
            set_error(out_error, out_error_size, "Audio upload failed");
            goto cleanup;
        }

        log_mem_watermark("post_upload");

        size_t resp_len = 0;
        err = read_response_body(http, resp_buf, JOT_RESP_BUF_SIZE, abort_flag, &status, &resp_len);
        if (err != ESP_OK) {
            jot_client_close(client);
            if (is_aborted(abort_flag)) {
                set_error(out_error, out_error_size, "Cancelled");
                goto cleanup;
            }
            if (attempt == 0 && was_reused) {
                continue;
            }
            set_error(out_error, out_error_size, "Upload response failed");
            goto cleanup;
        }

        client->connected_once = true;
        break;
    }

    if (out_http_status) {
        *out_http_status = status;
    }
    if (status != 200 && status != 201) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        err = ESP_FAIL;
        goto cleanup;
    }

    char job_id[JOT_ID_MAX] = {};
    char job_status[24] = {};
    cJSON *root = cJSON_Parse(resp_buf);
    if (!root) {
        set_error(out_error, out_error_size, "Invalid transcribe response JSON");
        err = ESP_FAIL;
        goto cleanup;
    }
    json_copy_id(root, "id", job_id, sizeof(job_id));
    json_copy_str(root, "status", job_status, sizeof(job_status));
    if (strcmp(job_status, "done") == 0) {
        json_copy_str(root, "text", out_text, out_text_size);
        cJSON_Delete(root);
        if (is_blank_string(out_text) && out_empty_speech) {
            *out_empty_speech = true;
        }
        err = ESP_OK;
        goto cleanup;
    }
    if (strcmp(job_status, "failed") == 0) {
        char detail[96] = {};
        json_copy_str(root, "error", detail, sizeof(detail));
        if (!detail[0]) {
            json_copy_str(root, "message", detail, sizeof(detail));
        }
        cJSON_Delete(root);
        snprintf(out_error, out_error_size, "Transcribe failed%s%s",
                 detail[0] ? ": " : "", detail[0] ? detail : "");
        err = ESP_FAIL;
        goto cleanup;
    }
    cJSON_Delete(root);

    if (!is_safe_path_token(job_id)) {
        set_error(out_error, out_error_size, "Missing transcribe job ID");
        err = ESP_FAIL;
        goto cleanup;
    }

    if (progress_cb) {
        progress_cb(JOT_PROGRESS_TRANSCRIBING, 0, progress_ctx);
    }

    char poll_path[128];
    snprintf(poll_path, sizeof(poll_path), "/api/transcribe/%s", job_id);
    const int64_t deadline_us = esp_timer_get_time() + ((int64_t)JOT_TRANSCRIBE_MAX_WAIT_MS * 1000LL);

    for (;;) {
        if (!delay_cancelable(JOT_TRANSCRIBE_POLL_MS, abort_flag)) {
            set_error(out_error, out_error_size, "Cancelled");
            err = ESP_ERR_INVALID_STATE;
            goto cleanup;
        }

        err = execute_simple_request(
            client, cfg, HTTP_METHOD_GET, poll_path, NULL, NULL, 0,
            abort_flag, progress_cb, progress_ctx, resp_buf, JOT_RESP_BUF_SIZE,
            &status, out_error, out_error_size);
        if (out_http_status) {
            *out_http_status = status;
        }
        if (err != ESP_OK) {
            goto cleanup;
        }
        if (status != 200) {
            format_http_error(status, resp_buf, out_error, out_error_size);
            err = ESP_FAIL;
            goto cleanup;
        }

        root = cJSON_Parse(resp_buf);
        if (!root) {
            set_error(out_error, out_error_size, "Invalid transcribe poll JSON");
            err = ESP_FAIL;
            goto cleanup;
        }
        json_copy_str(root, "status", job_status, sizeof(job_status));
        if (strcmp(job_status, "done") == 0) {
            json_copy_str(root, "text", out_text, out_text_size);
            cJSON_Delete(root);
            if (is_blank_string(out_text) && out_empty_speech) {
                *out_empty_speech = true;
            }
            err = ESP_OK;
            goto cleanup;
        }
        if (strcmp(job_status, "failed") == 0) {
            char detail[96] = {};
            json_copy_str(root, "error", detail, sizeof(detail));
            if (!detail[0]) {
                json_copy_str(root, "message", detail, sizeof(detail));
            }
            cJSON_Delete(root);
            snprintf(out_error, out_error_size, "Transcribe failed%s%s",
                     detail[0] ? ": " : "", detail[0] ? detail : "");
            err = ESP_FAIL;
            goto cleanup;
        }
        cJSON_Delete(root);

        if (esp_timer_get_time() >= deadline_us) {
            set_error(out_error, out_error_size, "Transcription timed out");
            err = ESP_ERR_TIMEOUT;
            goto cleanup;
        }
    }

cleanup:
    free(prefix);
    free(resp_buf);
    return err;
}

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
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!client || !cfg || !text || !text[0] || !client_ref || !out_result) {
        set_error(out_error, out_error_size, "Invalid capture request");
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_result, 0, sizeof(*out_result));

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(payload, "text", text);
    cJSON_AddStringToObject(payload, "client_ref", client_ref);
    cJSON_AddStringToObject(payload, "device_id", cfg->device_id[0] ? cfg->device_id : "wavo01");
    char *body = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);

    char *resp_buf = (char *)psram_malloc(JOT_RESP_BUF_SIZE);
    if (!body || !resp_buf) {
        cJSON_free(body);
        free(resp_buf);
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    if (progress_cb) {
        progress_cb(JOT_PROGRESS_SENDING, 0, progress_ctx);
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_POST, "/api/capture", "application/json",
        body, strlen(body), abort_flag, progress_cb, progress_ctx,
        resp_buf, JOT_RESP_BUF_SIZE, &status, out_error, out_error_size);
    cJSON_free(body);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp_buf);
        return err;
    }
    if (status != 200 && status != 201) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        free(resp_buf);
        return ESP_FAIL;
    }

    if (!parse_note_json(resp_buf, out_result)) {
        free(resp_buf);
        set_error(out_error, out_error_size, "Invalid capture response JSON");
        return ESP_FAIL;
    }

    if (!out_result->still_classifying || !is_safe_path_token(out_result->note_id)) {
        free(resp_buf);
        return ESP_OK;
    }

    if (progress_cb) {
        progress_cb(JOT_PROGRESS_ROUTING, 0, progress_ctx);
    }

    char note_path[128];
    snprintf(note_path, sizeof(note_path), "/api/notes/%s", out_result->note_id);
    const int64_t deadline_us = esp_timer_get_time() + ((int64_t)JOT_ROUTE_MAX_WAIT_MS * 1000LL);

    while (out_result->still_classifying) {
        if (!delay_cancelable(JOT_ROUTE_POLL_MS, abort_flag)) {
            /* Note was already saved; keep note_id and surface as still classifying. */
            break;
        }
        err = execute_simple_request(
            client, cfg, HTTP_METHOD_GET, note_path, NULL, NULL, 0,
            abort_flag, progress_cb, progress_ctx, resp_buf, JOT_RESP_BUF_SIZE,
            &status, out_error, out_error_size);
        if (out_http_status) {
            *out_http_status = status;
        }
        if (err == ESP_OK && status == 200) {
            (void)parse_note_json(resp_buf, out_result);
        } else {
            ESP_LOGW(TAG, "Route poll returned err=%s http=%d; keeping note %s",
                     esp_err_to_name(err), status, out_result->note_id);
            break;
        }
        if (esp_timer_get_time() >= deadline_us) {
            break;
        }
    }

    free(resp_buf);
    return ESP_OK;
}

esp_err_t jot_client_refresh_note(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *note_id,
    const volatile bool *abort_flag,
    jot_note_result_t *out_result,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (!client || !cfg || !is_safe_path_token(note_id) || !out_result) {
        set_error(out_error, out_error_size, "Invalid note ID");
        return ESP_ERR_INVALID_ARG;
    }
    char *resp_buf = (char *)psram_malloc(JOT_RESP_BUF_SIZE);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    char path[128];
    snprintf(path, sizeof(path), "/api/notes/%s", note_id);
    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_GET, path, NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, JOT_RESP_BUF_SIZE,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err == ESP_OK && status == 200) {
        if (!parse_note_json(resp_buf, out_result)) {
            set_error(out_error, out_error_size, "Invalid note JSON");
            err = ESP_FAIL;
        }
    } else if (err == ESP_OK) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        err = ESP_FAIL;
    }
    free(resp_buf);
    return err;
}

esp_err_t jot_client_undo_outcome(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *note_id,
    const char *target_type,
    const char *target_id,
    const volatile bool *abort_flag,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (!client || !cfg ||
            !is_safe_path_token(note_id) ||
            !is_safe_path_token(target_type) ||
            !is_safe_path_token(target_id)) {
        set_error(out_error, out_error_size, "Invalid outcome identifier");
        return ESP_ERR_INVALID_ARG;
    }

    char *resp_buf = (char *)psram_malloc(4096);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    char path[224];
    snprintf(path, sizeof(path), "/api/notes/%s/outcomes/%s/%s/undo",
             note_id, target_type, target_id);
    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_POST, path, NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, 4096,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err == ESP_OK && status != 200 && status != 204) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        err = ESP_FAIL;
    }
    free(resp_buf);
    return err;
}

esp_err_t jot_client_keep_note(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *note_id,
    const volatile bool *abort_flag,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (!client || !cfg || !is_safe_path_token(note_id)) {
        set_error(out_error, out_error_size, "Invalid note ID");
        return ESP_ERR_INVALID_ARG;
    }

    char *resp_buf = (char *)psram_malloc(4096);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    char path[144];
    snprintf(path, sizeof(path), "/api/notes/%s/keep-note", note_id);
    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_POST, path, NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, 4096,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err == ESP_OK && status != 200 && status != 204) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        err = ESP_FAIL;
    }
    free(resp_buf);
    return err;
}

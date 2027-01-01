/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "orca_client.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "jot_ts_bridge.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "orca_client";
static const char *MEM_TAG = "orca_mem";

#define ORCA_HTTP_RX_BUF_SIZE   4096
#define ORCA_HTTP_TX_BUF_SIZE   2048
#define ORCA_RESP_BUF_SIZE      (24 * 1024)
#define ORCA_HTTP_TIMEOUT_MS    15000
#define ORCA_PEER_TIMEOUT_MS    12000

typedef struct {
    bool valid;
    esp_err_t last_error;
    int mbedtls_code;
    int cert_flags;
    int sock_errno;
} orca_tls_err_info_t;

struct orca_client {
    esp_http_client_handle_t http;
    char resolved_ip[ORCA_IP_MAX];
    char active_host[ORCA_HOST_MAX];
    uint16_t active_port;
    uint32_t token_hash;
    bool keep_alive;
    orca_tls_err_info_t last_err;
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

static void log_mem(const char *phase)
{
    ESP_LOGI(MEM_TAG, "[%s] free_int=%u B min_int=%u B free_psram=%u B",
             phase,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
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

static bool is_safe_path_token(const char *s)
{
    if (!s || !s[0]) {
        return false;
    }
    for (const char *p = s; *p; ++p) {
        const unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '.' || c == '_' || c == '~' || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool str_contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    const size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

bool orca_host_is_excluded(const char *host, bool exclude_xrg)
{
    if (!exclude_xrg || !host || !host[0]) {
        return false;
    }
    return str_contains_ci(host, "xrg");
}

static void json_copy_str(const cJSON *obj, const char *key, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (!obj || !key) {
        return;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        strlcpy(out, item->valuestring, out_size);
    }
}

static void json_copy_id(const cJSON *obj, const char *key, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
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
        strlcpy(out, item->valuestring, out_size);
    } else if (cJSON_IsNumber(item)) {
        snprintf(out, out_size, "%.0f", item->valuedouble);
    }
}

static int json_get_int(const cJSON *obj, const char *key, int def_val)
{
    if (!obj || !key) {
        return def_val;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(item) ? item->valueint : def_val;
}

static int64_t json_get_i64(const cJSON *obj, const char *key, int64_t def_val)
{
    if (!obj || !key) {
        return def_val;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(item) ? (int64_t)item->valuedouble : def_val;
}

static bool json_get_bool(const cJSON *obj, const char *key, bool def_val)
{
    if (!obj || !key) {
        return def_val;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsBool(item) ? cJSON_IsTrue(item) : def_val;
}

static uint32_t compute_age_s(int64_t ts_unix_s)
{
    if (ts_unix_s <= 0) {
        return 0;
    }
    const int64_t now_s = (int64_t)time(NULL);
    /* Only compute from wall clock if SNTP has set a sane post-2023 time. */
    if (now_s < 1700000000LL || now_s < ts_unix_s) {
        return 0;
    }
    const int64_t diff = now_s - ts_unix_s;
    return (diff > (int64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)diff;
}

static esp_err_t orca_http_event_cb(esp_http_client_event_t *evt)
{
    if (!evt || !evt->user_data) {
        return ESP_OK;
    }
    orca_tls_err_info_t *info = (orca_tls_err_info_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ERROR && evt->data) {
        esp_tls_error_handle_t h = (esp_tls_error_handle_t)evt->data;
        info->valid = true;
        info->last_error = h->last_error;
        info->mbedtls_code = h->esp_tls_error_code;
        info->cert_flags = h->esp_tls_flags;
        info->sock_errno = errno;
        ESP_LOGW(TAG, "HTTP_EVENT_ERROR: last_err=0x%x(%s) tls_code=-0x%x cert_flags=0x%x errno=%d",
                 (unsigned)info->last_error, esp_err_to_name(info->last_error),
                 (unsigned)(info->mbedtls_code < 0 ? -info->mbedtls_code : info->mbedtls_code),
                 (unsigned)info->cert_flags, info->sock_errno);
    }
    return ESP_OK;
}

static void format_peer_error(const orca_config_t *cfg, esp_err_t err, char *out_err, size_t out_err_size)
{
    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);
    jot_peer_diag_t diag = {};
    if (cfg) {
        (void)jot_ts_get_peer_diag(cfg->host, cfg->fallback_ip, &diag);
    }

    switch (err) {
    case ESP_ERR_TIMEOUT:
        if (diag.peer_found && !diag.peer_online) {
            set_error(out_err, out_err_size, "WG timeout (Minty offline)");
        } else if (diag.peer_found && !diag.derp_connected && !diag.peer_direct_path) {
            set_error(out_err, out_err_size, "WG timeout (no DERP/direct path)");
        } else {
            set_error(out_err, out_err_size, "WG handshake timed out");
        }
        break;
    case ESP_ERR_NOT_FOUND:
        snprintf(out_err, out_err_size, "Minty missing from tailnet (%d peers)", diag.peer_count);
        break;
    case ESP_ERR_INVALID_STATE:
    default:
        if (!net.wifi_connected) {
            set_error(out_err, out_err_size, "Wi-Fi disconnected");
        } else if (net.ts_state == JOT_TS_NEEDS_LOGIN) {
            set_error(out_err, out_err_size, "Tailscale needs login");
        } else if (net.ts_state == JOT_TS_OFF) {
            set_error(out_err, out_err_size, "Tailscale VPN is off");
        } else {
            snprintf(out_err, out_err_size, "Tailscale not ready (%s)",
                     net.ts_label[0] ? net.ts_label : "connecting");
        }
        break;
    }
}

static void format_transport_error(
    esp_err_t open_err,
    const orca_tls_err_info_t *info,
    uint16_t port,
    char *out_err,
    size_t out_err_size)
{
    if (info && info->valid) {
        if (info->last_error == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST) {
            if (info->sock_errno == ECONNREFUSED) {
                snprintf(out_err, out_err_size, "TCP %u refused by Minty", (unsigned)port);
            } else if (info->sock_errno == EHOSTUNREACH || info->sock_errno == ENETUNREACH) {
                snprintf(out_err, out_err_size, "TCP %u unreachable (errno %d)",
                         (unsigned)port, info->sock_errno);
            } else {
                snprintf(out_err, out_err_size, "TCP %u connect failed (errno %d)",
                         (unsigned)port, info->sock_errno);
            }
            return;
        }
        if (info->last_error == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT) {
            snprintf(out_err, out_err_size, "TCP %u connect timed out", (unsigned)port);
            return;
        }
        if (info->last_error == ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT) {
            set_error(out_err, out_err_size, "TLS handshake timed out");
            return;
        }
        if (info->last_error == ESP_ERR_ESP_TLS_TCP_CLOSED_FIN) {
            snprintf(out_err, out_err_size, "TCP %u closed by Minty", (unsigned)port);
            return;
        }
        if (info->cert_flags != 0) {
            snprintf(out_err, out_err_size, "TLS cert verify failed (0x%x)",
                     (unsigned)info->cert_flags);
            return;
        }
        if (info->mbedtls_code != 0) {
            const int code = info->mbedtls_code < 0 ? -info->mbedtls_code : info->mbedtls_code;
            snprintf(out_err, out_err_size, "TLS handshake failed (-0x%x)", (unsigned)code);
            return;
        }
    }
    snprintf(out_err, out_err_size, "Bridge connect failed (%s)", esp_err_to_name(open_err));
}

static void format_http_error(int status, const char *resp_body, char *out_err, size_t out_err_size)
{
    if (status == 401 || status == 403) {
        snprintf(out_err, out_err_size,
                 "Auth rejected (HTTP %d) - check Orca token", status);
        return;
    }
    if (resp_body && resp_body[0]) {
        cJSON *root = cJSON_Parse(resp_body);
        if (root) {
            char detail[96] = {};
            json_copy_str(root, "error", detail, sizeof(detail));
            if (!detail[0]) {
                json_copy_str(root, "detail", detail, sizeof(detail));
            }
            if (!detail[0]) {
                json_copy_str(root, "message", detail, sizeof(detail));
            }
            cJSON_Delete(root);
            if (detail[0]) {
                snprintf(out_err, out_err_size, "HTTP %d: %s", status, detail);
                return;
            }
        }
    }
    snprintf(out_err, out_err_size, "Bridge returned HTTP %d", status);
}

static bool probe_tcp_connect(const char *ip_str, uint16_t port, uint32_t timeout_ms,
                              int *out_errno, uint32_t *out_ms)
{
    if (out_errno) {
        *out_errno = 0;
    }
    if (out_ms) {
        *out_ms = 0;
    }
    const int64_t t0 = esp_timer_get_time();
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        if (out_errno) {
            *out_errno = errno;
        }
        return false;
    }
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    }
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip_str, &addr.sin_addr) != 1) {
        if (out_errno) {
            *out_errno = EINVAL;
        }
        close(sock);
        return false;
    }
    int rc = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    int err = 0;
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        struct timeval tv = {
            .tv_sec = (time_t)(timeout_ms / 1000),
            .tv_usec = (suseconds_t)((timeout_ms % 1000) * 1000),
        };
        int sel = select(sock + 1, NULL, &wfds, NULL, &tv);
        if (sel > 0) {
            socklen_t len = sizeof(err);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
                ok = true;
            } else if (err == 0) {
                err = ECONNRESET;
            }
        } else if (sel == 0) {
            err = ETIMEDOUT;
        } else {
            err = errno;
        }
    } else {
        err = errno;
    }
    close(sock);
    if (out_ms) {
        *out_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000LL);
    }
    if (out_errno) {
        *out_errno = ok ? 0 : err;
    }
    return ok;
}

orca_client_t *orca_client_create(void)
{
    orca_client_t *c = (orca_client_t *)psram_malloc(sizeof(orca_client_t));
    if (!c) {
        return NULL;
    }
    memset(c, 0, sizeof(*c));
    return c;
}

void orca_client_close(orca_client_t *client)
{
    if (!client) {
        return;
    }
    if (client->http) {
        esp_http_client_cleanup(client->http);
        client->http = NULL;
        log_mem("orca_client_closed");
    }
    client->resolved_ip[0] = '\0';
}

void orca_client_destroy(orca_client_t *client)
{
    if (!client) {
        return;
    }
    orca_client_close(client);
    free(client);
}

static esp_err_t ensure_http_handle(
    orca_client_t *client,
    const orca_config_t *cfg,
    bool keep_alive,
    const volatile bool *abort_flag,
    char *out_err,
    size_t out_err_size)
{
    if (!client || !cfg || !cfg->token[0] || !cfg->host[0] || cfg->port == 0) {
        set_error(out_err, out_err_size, "Orca bridge/token not configured");
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t thash = fnv1a_hash(cfg->token);
    if (client->http &&
            strcmp(client->active_host, cfg->host) == 0 &&
            client->active_port == cfg->port &&
            client->token_hash == thash &&
            client->keep_alive == keep_alive) {
        return ESP_OK;
    }

    orca_client_close(client);

    char ip_str[ORCA_IP_MAX] = {};
    esp_err_t peer_err = jot_ts_ensure_peer_ready(
        cfg->host, cfg->fallback_ip, ORCA_PEER_TIMEOUT_MS, abort_flag, ip_str, sizeof(ip_str));
    if (is_aborted(abort_flag)) {
        set_error(out_err, out_err_size, "Cancelled");
        return ESP_ERR_INVALID_STATE;
    }
    if (peer_err != ESP_OK) {
        format_peer_error(cfg, peer_err, out_err, out_err_size);
        return peer_err;
    }

    memset(&client->last_err, 0, sizeof(client->last_err));
    esp_http_client_config_t http_cfg = {
        .host = ip_str,
        .port = (int)cfg->port,
        .path = "/api/orca/summary",
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .tls_version = ESP_HTTP_CLIENT_TLS_VER_TLS_1_2,
        .timeout_ms = ORCA_HTTP_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .max_authorization_retries = -1,
        .buffer_size = ORCA_HTTP_RX_BUF_SIZE,
        .buffer_size_tx = ORCA_HTTP_TX_BUF_SIZE,
        .skip_cert_common_name_check = false,
        .common_name = cfg->host,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = orca_http_event_cb,
        .user_data = &client->last_err,
        .keep_alive_enable = keep_alive,
        .keep_alive_idle = 15,
        .keep_alive_interval = 5,
        .keep_alive_count = 3,
    };

    esp_http_client_handle_t http = esp_http_client_init(&http_cfg);
    if (!http) {
        set_error(out_err, out_err_size, "HTTP client init failed");
        return ESP_ERR_NO_MEM;
    }

    char host_hdr[ORCA_HOST_MAX + 12];
    if (cfg->port == 443) {
        snprintf(host_hdr, sizeof(host_hdr), "%s", cfg->host);
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", cfg->host, (unsigned)cfg->port);
    }
    esp_err_t err = esp_http_client_set_header(http, "Host", host_hdr);
    if (err == ESP_OK) {
        err = esp_http_client_set_header(http, "Accept", "application/json");
    }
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
        set_error(out_err, out_err_size, "Failed setting HTTP headers");
        return err;
    }

    client->http = http;
    strlcpy(client->resolved_ip, ip_str, sizeof(client->resolved_ip));
    strlcpy(client->active_host, cfg->host, sizeof(client->active_host));
    client->active_port = cfg->port;
    client->token_hash = thash;
    client->keep_alive = keep_alive;
    return ESP_OK;
}

static esp_err_t read_response_body(
    esp_http_client_handle_t http,
    char *buf,
    size_t buf_size,
    size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!buf || buf_size == 0) {
        return ESP_OK;
    }
    buf[0] = '\0';
    size_t total = 0;
    while (total + 1 < buf_size) {
        const int r = esp_http_client_read(http, buf + total, (int)(buf_size - 1 - total));
        if (r < 0) {
            return ESP_FAIL;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }
    buf[total] = '\0';
    if (out_len) {
        *out_len = total;
    }
    return ESP_OK;
}

static esp_err_t perform_json_request(
    orca_client_t *client,
    const orca_config_t *cfg,
    esp_http_client_method_t method,
    const char *path,
    const char *req_body,
    bool keep_alive,
    const volatile bool *abort_flag,
    char *resp_buf,
    size_t resp_buf_size,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (resp_buf && resp_buf_size > 0) {
        resp_buf[0] = '\0';
    }

    const size_t body_len = req_body ? strlen(req_body) : 0;

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (is_aborted(abort_flag)) {
            set_error(out_error, out_error_size, "Cancelled");
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t err = ensure_http_handle(client, cfg, keep_alive, abort_flag, out_error, out_error_size);
        if (err != ESP_OK) {
            return err;
        }

        memset(&client->last_err, 0, sizeof(client->last_err));
        (void)esp_http_client_set_url(client->http, path);
        (void)esp_http_client_set_method(client->http, method);
        if (body_len > 0) {
            (void)esp_http_client_set_header(client->http, "Content-Type", "application/json");
        } else {
            (void)esp_http_client_delete_header(client->http, "Content-Type");
        }

        err = esp_http_client_open(client->http, (int)body_len);
        if (err != ESP_OK) {
            const orca_tls_err_info_t saved = client->last_err;
            orca_client_close(client);
            if (attempt == 0 && keep_alive && !is_aborted(abort_flag)) {
                continue;
            }
            format_transport_error(err, &saved, cfg->port, out_error, out_error_size);
            return err;
        }

        if (body_len > 0) {
            size_t sent = 0;
            while (sent < body_len) {
                const int w = esp_http_client_write(client->http, req_body + sent,
                                                    (int)(body_len - sent));
                if (w <= 0) {
                    err = ESP_FAIL;
                    break;
                }
                sent += (size_t)w;
            }
            if (err != ESP_OK) {
                orca_client_close(client);
                set_error(out_error, out_error_size, "Failed sending request body");
                return err;
            }
        }

        const int64_t clen = esp_http_client_fetch_headers(client->http);
        const int status = esp_http_client_get_status_code(client->http);
        if (status <= 0) {
            const orca_tls_err_info_t saved = client->last_err;
            orca_client_close(client);
            if (attempt == 0 && keep_alive && !is_aborted(abort_flag)) {
                continue;
            }
            format_transport_error(ESP_FAIL, &saved, cfg->port, out_error, out_error_size);
            return ESP_FAIL;
        }
        if (out_http_status) {
            *out_http_status = status;
        }
        if (status != 304 && clen >= 0 && resp_buf && resp_buf_size > 0) {
            size_t rlen = 0;
            if (read_response_body(client->http, resp_buf, resp_buf_size, &rlen) != ESP_OK) {
                orca_client_close(client);
                set_error(out_error, out_error_size, "Failed reading response");
                return ESP_FAIL;
            }
        }
        if (!keep_alive) {
            orca_client_close(client);
        }
        return ESP_OK;
    }

    set_error(out_error, out_error_size, "Bridge request failed");
    return ESP_FAIL;
}

esp_err_t orca_client_check_health(
    const orca_config_t *cfg,
    const volatile bool *abort_flag,
    orca_health_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->wg_peer_index = -1;
    if (!cfg || !cfg->host[0] || cfg->port == 0) {
        strlcpy(out->summary, "Bad config", sizeof(out->summary));
        strlcpy(out->detail, "Orca host/port missing", sizeof(out->detail));
        return ESP_ERR_INVALID_ARG;
    }

    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);
    out->wifi_connected = net.wifi_connected;
    jot_ts_get_wifi_ip(out->wifi_ip, sizeof(out->wifi_ip));
    out->ts_enabled = net.ts_enabled;
    strlcpy(out->ts_label, net.ts_label, sizeof(out->ts_label));

    if (!net.wifi_connected) {
        strlcpy(out->summary, "No Wi-Fi", sizeof(out->summary));
        strlcpy(out->detail, "Wi-Fi disconnected", sizeof(out->detail));
        return ESP_ERR_INVALID_STATE;
    }

    jot_peer_diag_t diag = {};
    (void)jot_ts_get_peer_diag(cfg->host, cfg->fallback_ip, &diag);
    out->ts_connected = diag.ts_connected;
    out->derp_connected = diag.derp_connected;
    strlcpy(out->ts_vpn_ip, diag.vpn_ip_str, sizeof(out->ts_vpn_ip));
    out->peer_found = diag.peer_found;
    strlcpy(out->peer_ip, diag.peer_ip_str, sizeof(out->peer_ip));
    strlcpy(out->peer_hostname, diag.peer_hostname, sizeof(out->peer_hostname));
    out->peer_online = diag.peer_online;
    out->peer_direct_path = diag.peer_direct_path;
    out->wg_peer_index = diag.wg_peer_index;
    out->wg_session_up = diag.wg_session_up;

    if (!diag.ts_connected) {
        snprintf(out->summary, sizeof(out->summary), "TS: %s",
                 net.ts_label[0] ? net.ts_label : "Off");
        format_peer_error(cfg, ESP_ERR_INVALID_STATE, out->detail, sizeof(out->detail));
        return ESP_ERR_INVALID_STATE;
    }

    char ip_str[ORCA_IP_MAX] = {};
    const int64_t wg_t0 = esp_timer_get_time();
    out->peer_ready_err = jot_ts_ensure_peer_ready(
        cfg->host, cfg->fallback_ip, ORCA_PEER_TIMEOUT_MS, abort_flag, ip_str, sizeof(ip_str));
    out->peer_ready_ms = (uint32_t)((esp_timer_get_time() - wg_t0) / 1000LL);

    (void)jot_ts_get_peer_diag(cfg->host, cfg->fallback_ip, &diag);
    out->derp_connected = diag.derp_connected;
    out->peer_found = diag.peer_found;
    strlcpy(out->peer_ip, diag.peer_ip_str[0] ? diag.peer_ip_str : ip_str, sizeof(out->peer_ip));
    out->peer_online = diag.peer_online;
    out->peer_direct_path = diag.peer_direct_path;
    out->wg_peer_index = diag.wg_peer_index;
    out->wg_session_up = diag.wg_session_up;

    if (out->peer_ready_err != ESP_OK) {
        strlcpy(out->summary, out->peer_ready_err == ESP_ERR_NOT_FOUND ? "Peer missing" : "WG timeout",
                sizeof(out->summary));
        format_peer_error(cfg, out->peer_ready_err, out->detail, sizeof(out->detail));
        return out->peer_ready_err;
    }
    out->peer_ready_ok = true;

    const char *target_ip = ip_str[0] ? ip_str : out->peer_ip;
    out->tcp_ok = probe_tcp_connect(target_ip, cfg->port, 5000, &out->tcp_errno, &out->tcp_ms);
    if (!out->tcp_ok) {
        snprintf(out->summary, sizeof(out->summary), "TCP %u fail", (unsigned)cfg->port);
        if (out->tcp_errno == ECONNREFUSED) {
            snprintf(out->detail, sizeof(out->detail), "TCP %u refused by Minty (bridge down?)",
                     (unsigned)cfg->port);
        } else if (out->tcp_errno == ETIMEDOUT) {
            snprintf(out->detail, sizeof(out->detail), "TCP %u connect timed out", (unsigned)cfg->port);
        } else {
            snprintf(out->detail, sizeof(out->detail), "TCP %u failed (errno %d)",
                     (unsigned)cfg->port, out->tcp_errno);
        }
        return ESP_FAIL;
    }

    orca_tls_err_info_t err_info = {};
    out->tls_attempted = true;
    const int64_t http_t0 = esp_timer_get_time();

    esp_http_client_config_t http_cfg = {
        .host = target_ip,
        .port = (int)cfg->port,
        .path = "/api/orca/health",
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .tls_version = ESP_HTTP_CLIENT_TLS_VER_TLS_1_2,
        .timeout_ms = 10000,
        .disable_auto_redirect = true,
        .max_authorization_retries = -1,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .skip_cert_common_name_check = false,
        .common_name = cfg->host,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = orca_http_event_cb,
        .user_data = &err_info,
    };

    esp_http_client_handle_t http = esp_http_client_init(&http_cfg);
    if (!http) {
        strlcpy(out->summary, "No memory", sizeof(out->summary));
        strlcpy(out->detail, "HTTP client init failed", sizeof(out->detail));
        return ESP_ERR_NO_MEM;
    }

    char host_hdr[ORCA_HOST_MAX + 12];
    if (cfg->port == 443) {
        snprintf(host_hdr, sizeof(host_hdr), "%s", cfg->host);
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", cfg->host, (unsigned)cfg->port);
    }
    (void)esp_http_client_set_header(http, "Host", host_hdr);
    (void)esp_http_client_set_method(http, HTTP_METHOD_GET);

    esp_err_t herr = esp_http_client_open(http, 0);
    if (herr != ESP_OK) {
        out->http_ms = (uint32_t)((esp_timer_get_time() - http_t0) / 1000LL);
        out->tls_last_err = err_info.last_error;
        out->tls_mbedtls_err = err_info.mbedtls_code;
        out->tls_cert_flags = err_info.cert_flags;
        esp_http_client_cleanup(http);
        strlcpy(out->summary, err_info.cert_flags ? "TLS cert fail" : "TLS failed", sizeof(out->summary));
        format_transport_error(herr, &err_info, cfg->port, out->detail, sizeof(out->detail));
        return herr;
    }

    out->tls_ok = true;
    (void)esp_http_client_fetch_headers(http);
    out->http_status = esp_http_client_get_status_code(http);

    char *body = (char *)psram_malloc(2048);
    if (body) {
        size_t rlen = 0;
        (void)read_response_body(http, body, 2048, &rlen);
        if (out->http_status == 200 && body[0]) {
            cJSON *root = cJSON_Parse(body);
            if (root) {
                out->rev = json_get_i64(root, "rev", 0);
                out->cache_age_ms = (uint32_t)json_get_int(root, "cache_age_ms", 0);
                const cJSON *hosts = cJSON_GetObjectItemCaseSensitive(root, "hosts");
                if (cJSON_IsObject(hosts)) {
                    const cJSON *hitem = NULL;
                    cJSON_ArrayForEach(hitem, hosts) {
                        if (out->host_count >= ORCA_MAX_HEALTH_HOSTS) {
                            break;
                        }
                        if (!cJSON_IsObject(hitem) || !hitem->string) {
                            continue;
                        }
                        orca_health_host_t *dst = &out->hosts[out->host_count++];
                        strlcpy(dst->name, hitem->string, sizeof(dst->name));
                        dst->online = json_get_bool(hitem, "online", false);
                        dst->bots = (uint16_t)json_get_int(hitem, "bots", 0);
                        dst->last_ok_at = json_get_i64(hitem, "last_ok_at", 0);
                        json_copy_str(hitem, "error", dst->error, sizeof(dst->error));
                    }
                } else if (cJSON_IsArray(hosts)) {
                    const cJSON *hitem = NULL;
                    cJSON_ArrayForEach(hitem, hosts) {
                        if (out->host_count >= ORCA_MAX_HEALTH_HOSTS) {
                            break;
                        }
                        if (!cJSON_IsObject(hitem)) {
                            continue;
                        }
                        orca_health_host_t *dst = &out->hosts[out->host_count++];
                        json_copy_str(hitem, "name", dst->name, sizeof(dst->name));
                        dst->online = json_get_bool(hitem, "online", false);
                        dst->bots = (uint16_t)json_get_int(hitem, "bots", 0);
                        dst->last_ok_at = json_get_i64(hitem, "last_ok_at", 0);
                        json_copy_str(hitem, "error", dst->error, sizeof(dst->error));
                    }
                }
                cJSON_Delete(root);
            }
        }
    }
    out->http_ms = (uint32_t)((esp_timer_get_time() - http_t0) / 1000LL);

    if (out->http_status == 200 && cfg->token[0]) {
        out->auth_checked = true;
        (void)esp_http_client_close(http);
        const size_t auth_len = 7 + strlen(cfg->token) + 1;
        char *auth_hdr = (char *)psram_malloc(auth_len);
        if (auth_hdr) {
            snprintf(auth_hdr, auth_len, "Bearer %s", cfg->token);
            (void)esp_http_client_set_url(http, "/api/orca/summary?since_rev=-1");
            (void)esp_http_client_set_header(http, "Authorization", auth_hdr);
            mbedtls_platform_zeroize(auth_hdr, auth_len);
            free(auth_hdr);
            if (esp_http_client_open(http, 0) == ESP_OK) {
                (void)esp_http_client_fetch_headers(http);
                out->auth_http_status = esp_http_client_get_status_code(http);
                if (out->auth_http_status == 200 && body) {
                    size_t slen = 0;
                    (void)read_response_body(http, body, 2048, &slen);
                    if (body[0]) {
                        cJSON *sroot = cJSON_Parse(body);
                        if (sroot) {
                            out->summary_ok = true;
                            const int64_t srev = json_get_i64(sroot, "rev", out->rev);
                            if (srev != 0 || out->rev == 0) {
                                out->rev = srev;
                            }
                            out->needs_you_count = json_get_int(sroot, "needs_you_count", 0);
                            out->needs_you_actionable = json_get_int(
                                sroot, "needs_you_actionable", out->needs_you_count);
                            out->in_flight_count = json_get_int(sroot, "in_flight_count", 0);
                            out->live_worker_count = json_get_int(sroot, "live_worker_count", 0);
                            out->hosts_online = json_get_int(sroot, "hosts_online", 0);
                            out->hosts_total = json_get_int(sroot, "hosts_total", 0);
                            cJSON_Delete(sroot);
                        }
                    }
                }
            }
        }
    }

    esp_http_client_cleanup(http);

    if (out->http_status != 200) {
        snprintf(out->summary, sizeof(out->summary), "HTTP %d", out->http_status);
        format_http_error(out->http_status, body, out->detail, sizeof(out->detail));
        free(body);
        return ESP_FAIL;
    }
    free(body);

    if (out->auth_checked && (out->auth_http_status == 401 || out->auth_http_status == 403)) {
        snprintf(out->summary, sizeof(out->summary), "Auth %d", out->auth_http_status);
        snprintf(out->detail, sizeof(out->detail),
                 "Bridge reachable, token rejected (HTTP %d)", out->auth_http_status);
        return ESP_FAIL;
    }

    out->ok = true;
    snprintf(out->summary, sizeof(out->summary), "OK (%lums)", (unsigned long)out->http_ms);
    snprintf(out->detail, sizeof(out->detail), "Orca bridge OK via %s:%u (rev %lld)",
             target_ip, (unsigned)cfg->port, (long long)out->rev);
    return ESP_OK;
}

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
    size_t out_error_size)
{
    if (out_not_modified) {
        *out_not_modified = false;
    }
    if (!out_summary) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[64];
    snprintf(path, sizeof(path), "/api/orca/summary?since_rev=%lld", (long long)since_rev);

    char *resp = (char *)psram_malloc(2048);
    if (!resp) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = perform_json_request(
        client, cfg, HTTP_METHOD_GET, path, NULL, keep_alive,
        abort_flag, resp, 2048, &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp);
        return err;
    }
    if (status == 304) {
        free(resp);
        if (out_not_modified) {
            *out_not_modified = true;
        }
        return ESP_OK;
    }
    if (status != 200) {
        format_http_error(status, resp, out_error, out_error_size);
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) {
        set_error(out_error, out_error_size, "Bad summary JSON");
        return ESP_FAIL;
    }

    memset(out_summary, 0, sizeof(*out_summary));
    out_summary->rev = json_get_i64(root, "rev", 0);
    out_summary->needs_you_count = json_get_int(root, "needs_you_count", 0);
    out_summary->needs_you_actionable = json_get_int(root, "needs_you_actionable",
                                                     out_summary->needs_you_count);
    out_summary->in_flight_count = json_get_int(root, "in_flight_count", 0);
    out_summary->live_worker_count = json_get_int(root, "live_worker_count", 0);
    out_summary->hosts_online = json_get_int(root, "hosts_online", 0);
    out_summary->hosts_total = json_get_int(root, "hosts_total", 0);

    const cJSON *la = cJSON_GetObjectItemCaseSensitive(root, "latest_ask");
    if (cJSON_IsObject(la)) {
        char host[ORCA_HOST_NAME_MAX] = {};
        json_copy_str(la, "host", host, sizeof(host));
        if (!orca_host_is_excluded(host, cfg->exclude_xrg)) {
            out_summary->latest_ask.valid = true;
            json_copy_id(la, "uid", out_summary->latest_ask.uid, sizeof(out_summary->latest_ask.uid));
            json_copy_id(la, "event_id", out_summary->latest_ask.event_id,
                         sizeof(out_summary->latest_ask.event_id));
            strlcpy(out_summary->latest_ask.host, host, sizeof(out_summary->latest_ask.host));
            json_copy_str(la, "bot", out_summary->latest_ask.bot, sizeof(out_summary->latest_ask.bot));
            out_summary->latest_ask.number = json_get_int(la, "number", 0);
            json_copy_str(la, "title", out_summary->latest_ask.title,
                          sizeof(out_summary->latest_ask.title));
            out_summary->latest_ask.updated_at = json_get_i64(la, "updated_at", 0);
        }
    }

    cJSON_Delete(root);
    return ESP_OK;
}

static void parse_offline_hosts(const cJSON *root, orca_list_meta_t *meta, bool exclude_xrg)
{
    if (!meta) {
        return;
    }
    meta->rev = json_get_i64(root, "rev", 0);
    meta->offline_count = 0;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "hosts_offline");
    if (!cJSON_IsArray(arr)) {
        return;
    }
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsString(it) || !it->valuestring) {
            continue;
        }
        if (orca_host_is_excluded(it->valuestring, exclude_xrg)) {
            continue;
        }
        if (meta->offline_count >= ORCA_MAX_HEALTH_HOSTS) {
            break;
        }
        strlcpy(meta->offline_hosts[meta->offline_count++], it->valuestring, ORCA_HOST_NAME_MAX);
    }
}

static void parse_ask_item(const cJSON *obj, orca_ask_item_t *dst)
{
    memset(dst, 0, sizeof(*dst));
    json_copy_id(obj, "uid", dst->uid, sizeof(dst->uid));
    dst->number = json_get_int(obj, "number", 0);
    json_copy_str(obj, "host", dst->host, sizeof(dst->host));
    json_copy_str(obj, "bot", dst->bot, sizeof(dst->bot));
    json_copy_str(obj, "title", dst->title, sizeof(dst->title));
    json_copy_str(obj, "gist", dst->gist, sizeof(dst->gist));
    json_copy_id(obj, "question_event_id", dst->question_event_id, sizeof(dst->question_event_id));
    dst->updated_at = json_get_i64(obj, "updated_at", 0); /* Unix seconds */
    const int age_raw = json_get_int(obj, "age_s", -1);
    dst->age_s = (age_raw >= 0) ? (uint32_t)age_raw : compute_age_s(dst->updated_at);
    dst->has_more_text = json_get_bool(obj, "has_more_text", false);

    const cJSON *pr = cJSON_GetObjectItemCaseSensitive(obj, "pending_reply");
    if (cJSON_IsBool(pr)) {
        dst->has_pending_reply = cJSON_IsTrue(pr);
    } else if (cJSON_IsObject(pr)) {
        dst->has_pending_reply = true;
        json_copy_str(pr, "preview", dst->pending_preview, sizeof(dst->pending_preview));
    }

    const cJSON *decs = cJSON_GetObjectItemCaseSensitive(obj, "decisions");
    if (cJSON_IsArray(decs)) {
        const cJSON *d = NULL;
        cJSON_ArrayForEach(d, decs) {
            if (!cJSON_IsObject(d) || dst->decision_count >= ORCA_MAX_DECISIONS) {
                continue;
            }
            orca_decision_t *dd = &dst->decisions[dst->decision_count++];
            json_copy_str(d, "question", dd->question, sizeof(dd->question));
            dd->multi = json_get_bool(d, "multi", false);
            const cJSON *reps = cJSON_GetObjectItemCaseSensitive(d, "replies");
            if (cJSON_IsArray(reps)) {
                const cJSON *r = NULL;
                cJSON_ArrayForEach(r, reps) {
                    if (dd->reply_count >= ORCA_MAX_REPLIES) {
                        break;
                    }
                    if (cJSON_IsObject(r)) {
                        orca_reply_option_t *ro = &dd->replies[dd->reply_count++];
                        json_copy_str(r, "label", ro->label, sizeof(ro->label));
                        json_copy_str(r, "detail", ro->detail, sizeof(ro->detail));
                        ro->recommended = json_get_bool(r, "recommended", false);
                    } else if (cJSON_IsString(r) && r->valuestring) {
                        orca_reply_option_t *ro = &dd->replies[dd->reply_count++];
                        strlcpy(ro->label, r->valuestring, sizeof(ro->label));
                    }
                }
            }
        }
    }
}

esp_err_t orca_client_get_needs_you(
    orca_client_t *client,
    const orca_config_t *cfg,
    const volatile bool *abort_flag,
    orca_ask_item_t *out_items,
    size_t max_items,
    orca_list_meta_t *out_meta,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (!out_items || max_items == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (out_meta) {
        memset(out_meta, 0, sizeof(*out_meta));
    }

    char *resp = (char *)psram_malloc(ORCA_RESP_BUF_SIZE);
    if (!resp) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = perform_json_request(
        client, cfg, HTTP_METHOD_GET, "/api/orca/needs-you?limit=16&host=all",
        NULL, true, abort_flag, resp, ORCA_RESP_BUF_SIZE, &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp);
        return err;
    }
    if (status != 200) {
        format_http_error(status, resp, out_error, out_error_size);
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) {
        set_error(out_error, out_error_size, "Bad needs-you JSON");
        return ESP_FAIL;
    }

    parse_offline_hosts(root, out_meta, cfg->exclude_xrg);

    size_t count = 0;
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(items)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, items) {
            if (!cJSON_IsObject(it) || count >= max_items) {
                break;
            }
            char host[ORCA_HOST_NAME_MAX] = {};
            json_copy_str(it, "host", host, sizeof(host));
            if (orca_host_is_excluded(host, cfg->exclude_xrg)) {
                continue;
            }
            parse_ask_item(it, &out_items[count++]);
        }
    }
    if (out_meta) {
        out_meta->count = (uint8_t)count;
    }
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t orca_client_get_needs_you_detail(
    orca_client_t *client,
    const orca_config_t *cfg,
    const char *uid,
    const volatile bool *abort_flag,
    orca_ask_detail_t *out_detail,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (!out_detail || !is_safe_path_token(uid)) {
        set_error(out_error, out_error_size, "Invalid item id");
        return ESP_ERR_INVALID_ARG;
    }
    char path[128];
    snprintf(path, sizeof(path), "/api/orca/needs-you/%s", uid);

    char *resp = (char *)psram_malloc(ORCA_RESP_BUF_SIZE);
    if (!resp) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = perform_json_request(
        client, cfg, HTTP_METHOD_GET, path, NULL, true,
        abort_flag, resp, ORCA_RESP_BUF_SIZE, &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp);
        return err;
    }
    if (status != 200) {
        format_http_error(status, resp, out_error, out_error_size);
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) {
        set_error(out_error, out_error_size, "Bad detail JSON");
        return ESP_FAIL;
    }

    memset(out_detail, 0, sizeof(*out_detail));
    const cJSON *item_obj = cJSON_GetObjectItemCaseSensitive(root, "item");
    if (!cJSON_IsObject(item_obj)) {
        item_obj = root;
    }
    parse_ask_item(item_obj, &out_detail->item);
    json_copy_str(root, "full_text", out_detail->full_text, sizeof(out_detail->full_text));
    if (!out_detail->full_text[0] && item_obj != root) {
        json_copy_str(item_obj, "full_text", out_detail->full_text, sizeof(out_detail->full_text));
    }
    json_copy_str(root, "done_means", out_detail->done_means, sizeof(out_detail->done_means));
    if (!out_detail->done_means[0] && item_obj != root) {
        json_copy_str(item_obj, "done_means", out_detail->done_means, sizeof(out_detail->done_means));
    }

    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t orca_client_get_in_flight(
    orca_client_t *client,
    const orca_config_t *cfg,
    const volatile bool *abort_flag,
    orca_in_flight_item_t *out_items,
    size_t max_items,
    orca_list_meta_t *out_meta,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (!out_items || max_items == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (out_meta) {
        memset(out_meta, 0, sizeof(*out_meta));
    }

    char *resp = (char *)psram_malloc(ORCA_RESP_BUF_SIZE);
    if (!resp) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = perform_json_request(
        client, cfg, HTTP_METHOD_GET, "/api/orca/in-flight?limit=24",
        NULL, true, abort_flag, resp, ORCA_RESP_BUF_SIZE, &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp);
        return err;
    }
    if (status != 200) {
        format_http_error(status, resp, out_error, out_error_size);
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) {
        set_error(out_error, out_error_size, "Bad in-flight JSON");
        return ESP_FAIL;
    }

    parse_offline_hosts(root, out_meta, cfg->exclude_xrg);

    size_t count = 0;
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(items)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, items) {
            if (!cJSON_IsObject(it) || count >= max_items) {
                break;
            }
            char host[ORCA_HOST_NAME_MAX] = {};
            json_copy_str(it, "host", host, sizeof(host));
            if (orca_host_is_excluded(host, cfg->exclude_xrg)) {
                continue;
            }
            orca_in_flight_item_t *dst = &out_items[count++];
            memset(dst, 0, sizeof(*dst));
            json_copy_id(it, "id", dst->id, sizeof(dst->id));
            char kind[16] = {};
            json_copy_str(it, "kind", kind, sizeof(kind));
            strlcpy(dst->host, host, sizeof(dst->host));
            json_copy_str(it, "bot", dst->bot, sizeof(dst->bot));
            dst->item_number = json_get_int(it, "item_number", 0);
            json_copy_str(it, "title", dst->title, sizeof(dst->title));
            json_copy_str(it, "state", dst->state, sizeof(dst->state));
            dst->is_worker = (strcmp(kind, "worker") == 0) ||
                             (kind[0] == '\0' && strcmp(dst->state, "working") == 0);
            json_copy_str(it, "agent", dst->agent, sizeof(dst->agent));
            json_copy_str(it, "workspace", dst->workspace, sizeof(dst->workspace));
            dst->started_at = json_get_i64(it, "started_at", 0); /* Unix seconds */
            const int el_raw = json_get_int(it, "elapsed_s", -1);
            dst->elapsed_s = (el_raw >= 0) ? (uint32_t)el_raw : compute_age_s(dst->started_at);
            json_copy_str(it, "pr_url", dst->pr_url, sizeof(dst->pr_url));
        }
    }
    if (out_meta) {
        out_meta->count = (uint8_t)count;
    }
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t orca_client_send_reply(
    orca_client_t *client,
    const orca_config_t *cfg,
    const orca_reply_req_t *req,
    const volatile bool *abort_flag,
    orca_reply_resp_t *out_resp,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (!req || !is_safe_path_token(req->uid)) {
        set_error(out_error, out_error_size, "Invalid item id");
        return ESP_ERR_INVALID_ARG;
    }
    if (out_resp) {
        memset(out_resp, 0, sizeof(*out_resp));
    }

    cJSON *body = cJSON_CreateObject();
    if (!body) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(body, "client_ref", req->client_ref);
    cJSON_AddStringToObject(body, "question_event_id", req->question_event_id);
    cJSON_AddStringToObject(body, "mode", req->mode[0] ? req->mode : "text");
    cJSON_AddStringToObject(body, "text", req->text);
    cJSON_AddBoolToObject(body, "spoken", req->spoken);
    if (req->transcription_id[0]) {
        cJSON_AddStringToObject(body, "transcription_id", req->transcription_id);
    }
    cJSON *answers = cJSON_AddArrayToObject(body, "answers");
    if (answers) {
        for (uint8_t i = 0; i < req->answer_count && i < ORCA_MAX_DECISIONS; ++i) {
            cJSON *ao = cJSON_CreateObject();
            if (!ao) {
                continue;
            }
            cJSON_AddStringToObject(ao, "question", req->answers[i].question);
            cJSON *labels = cJSON_AddArrayToObject(ao, "labels");
            if (labels) {
                for (uint8_t j = 0; j < req->answers[i].label_count && j < ORCA_MAX_REPLIES; ++j) {
                    cJSON_AddItemToArray(labels, cJSON_CreateString(req->answers[i].labels[j]));
                }
            }
            cJSON_AddItemToArray(answers, ao);
        }
    }

    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!payload) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    char path[128];
    snprintf(path, sizeof(path), "/api/orca/needs-you/%s/reply", req->uid);

    char *resp = (char *)psram_malloc(2048);
    if (!resp) {
        cJSON_free(payload);
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = perform_json_request(
        client, cfg, HTTP_METHOD_POST, path, payload, true,
        abort_flag, resp, 2048, &status, out_error, out_error_size);
    cJSON_free(payload);

    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp);
        return err;
    }
    if (status < 200 || status >= 300) {
        format_http_error(status, resp, out_error, out_error_size);
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root && out_resp) {
        out_resp->ok = json_get_bool(root, "ok", true);
        json_copy_str(root, "status", out_resp->status, sizeof(out_resp->status));
        json_copy_id(root, "request_id", out_resp->request_id, sizeof(out_resp->request_id));
        out_resp->rev = json_get_i64(root, "rev", 0);
    }
    cJSON_Delete(root);
    return ESP_OK;
}

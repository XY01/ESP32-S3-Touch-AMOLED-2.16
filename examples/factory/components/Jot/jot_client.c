/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "jot_client.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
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
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "jot_ts_bridge.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "jot_client";
static const char *MEM_TAG = "jot_mem";

#define JOT_HTTP_RX_BUF_SIZE        4096
#define JOT_HTTP_TX_BUF_SIZE        2048
#define JOT_RESP_BUF_SIZE           (16 * 1024)
#define JOT_BOT_RESP_BUF_SIZE       (64 * 1024)
#define JOT_LISTS_RESP_BUF_SIZE     (32 * 1024)
#define JOT_LIST_DETAIL_BUF_SIZE    (64 * 1024)
#define JOT_UPLOAD_SLICE_BYTES      4096
#define JOT_HTTP_TIMEOUT_MS         20000
#define JOT_PEER_TIMEOUT_MS         15000
#define JOT_TRANSCRIBE_POLL_MS      1000
#define JOT_TRANSCRIBE_MAX_WAIT_MS  45000
#define JOT_ROUTE_POLL_MS           1500
#define JOT_ROUTE_MAX_WAIT_MS       30000
#define JOT_MAX_WAV_BYTES           (25 * 1024 * 1024)

typedef struct {
    bool valid;
    esp_err_t last_error;
    int mbedtls_code;
    int cert_flags;
    int sock_errno;
} jot_tls_err_info_t;

struct jot_client {
    esp_http_client_handle_t http;
    char resolved_ip[JOT_IP_MAX];
    char active_host[JOT_HOST_MAX];
    uint16_t active_port;
    uint32_t token_hash;
    bool connected_once;
    jot_tls_err_info_t last_err;
};

static esp_err_t jot_http_event_cb(esp_http_client_event_t *evt)
{
    if (!evt || !evt->user_data) {
        return ESP_OK;
    }
    jot_tls_err_info_t *info = (jot_tls_err_info_t *)evt->user_data;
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

static void format_peer_error(const jot_config_t *cfg, esp_err_t err, char *out_err, size_t out_err_size)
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
            set_error(out_err, out_err_size, "WG handshake timed out (Minty offline)");
        } else if (diag.peer_found && !diag.derp_connected && !diag.peer_direct_path) {
            set_error(out_err, out_err_size, "WG handshake timed out (no DERP or direct path)");
        } else if (diag.peer_found) {
            snprintf(out_err, out_err_size, "WG handshake timed out (%s, wg=%d)",
                     diag.peer_direct_path ? "direct" : "DERP", diag.wg_peer_index);
        } else {
            set_error(out_err, out_err_size, "WG handshake timed out reaching Minty");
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
            set_error(out_err, out_err_size, "Tailscale needs login in Settings");
        } else if (net.ts_state == JOT_TS_OFF) {
            set_error(out_err, out_err_size, "Tailscale VPN is off");
        } else if (net.ts_state == JOT_TS_ERROR) {
            snprintf(out_err, out_err_size, "Tailscale error (%s)",
                     net.ts_label[0] ? net.ts_label : "check Settings");
        } else {
            snprintf(out_err, out_err_size, "Tailscale not ready (%s)",
                     net.ts_label[0] ? net.ts_label : "connecting");
        }
        break;
    }
}

static void format_transport_error(
    esp_err_t open_err,
    const jot_tls_err_info_t *info,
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
        if (info->last_error == ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED ||
                info->last_error == ESP_ERR_MBEDTLS_X509_CRT_PARSE_FAILED ||
                info->mbedtls_code != 0) {
            const int code = info->mbedtls_code < 0 ? -info->mbedtls_code : info->mbedtls_code;
            snprintf(out_err, out_err_size, "TLS handshake failed (-0x%x)", (unsigned)code);
            return;
        }
        if (info->last_error != ESP_OK) {
            snprintf(out_err, out_err_size, "TLS error: %s", esp_err_to_name(info->last_error));
            return;
        }
    }
    snprintf(out_err, out_err_size, "Minty connect failed (%s)", esp_err_to_name(open_err));
}

static bool probe_tcp_connect(const char *ip_str, uint16_t port, uint32_t timeout_ms, int *out_errno, uint32_t *out_ms)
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

esp_err_t jot_client_check_health(
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    jot_health_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->wg_peer_index = -1;
    if (!cfg || !cfg->host[0] || cfg->port == 0) {
        strlcpy(out->summary, "Bad config", sizeof(out->summary));
        strlcpy(out->detail, "Server host/port missing", sizeof(out->detail));
        return ESP_ERR_INVALID_ARG;
    }

    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);
    out->wifi_connected = net.wifi_connected;
    jot_ts_get_wifi_ip(out->wifi_ip, sizeof(out->wifi_ip));
    out->ts_enabled = net.ts_enabled;
    out->ts_state = (int)net.ts_state;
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
    out->wg_netif_up = diag.wg_netif_up;
    strlcpy(out->ts_vpn_ip, diag.vpn_ip_str, sizeof(out->ts_vpn_ip));
    out->peer_count = diag.peer_count;
    out->direct_peer_count = diag.direct_peer_count;
    out->peer_found = diag.peer_found;
    out->resolved_by_name = diag.resolved_by_name;
    strlcpy(out->peer_ip, diag.peer_ip_str, sizeof(out->peer_ip));
    strlcpy(out->peer_hostname, diag.peer_hostname, sizeof(out->peer_hostname));
    out->peer_online = diag.peer_online;
    out->peer_direct_path = diag.peer_direct_path;
    strlcpy(out->peer_endpoint, diag.peer_endpoint, sizeof(out->peer_endpoint));
    out->wg_peer_index = diag.wg_peer_index;
    out->wg_session_up = diag.wg_session_up;

    if (!diag.ts_connected) {
        snprintf(out->summary, sizeof(out->summary), "TS: %s",
                 net.ts_label[0] ? net.ts_label : "Off");
        format_peer_error(cfg, ESP_ERR_INVALID_STATE, out->detail, sizeof(out->detail));
        return ESP_ERR_INVALID_STATE;
    }

    char ip_str[JOT_IP_MAX] = {};
    const int64_t wg_t0 = esp_timer_get_time();
    out->peer_ready_err = jot_ts_ensure_peer_ready(
        cfg->host, cfg->fallback_ip, 12000, abort_flag, ip_str, sizeof(ip_str));
    out->peer_ready_ms = (uint32_t)((esp_timer_get_time() - wg_t0) / 1000LL);

    /* Refresh peer diagnostics after handshake attempt. */
    (void)jot_ts_get_peer_diag(cfg->host, cfg->fallback_ip, &diag);
    out->derp_connected = diag.derp_connected;
    out->peer_found = diag.peer_found;
    out->resolved_by_name = diag.resolved_by_name;
    strlcpy(out->peer_ip, diag.peer_ip_str[0] ? diag.peer_ip_str : ip_str, sizeof(out->peer_ip));
    strlcpy(out->peer_hostname, diag.peer_hostname, sizeof(out->peer_hostname));
    out->peer_online = diag.peer_online;
    out->peer_direct_path = diag.peer_direct_path;
    strlcpy(out->peer_endpoint, diag.peer_endpoint, sizeof(out->peer_endpoint));
    out->wg_peer_index = diag.wg_peer_index;
    out->wg_session_up = diag.wg_session_up;

    if (out->peer_ready_err != ESP_OK) {
        if (out->peer_ready_err == ESP_ERR_NOT_FOUND) {
            strlcpy(out->summary, "Peer missing", sizeof(out->summary));
        } else {
            strlcpy(out->summary, "WG timeout", sizeof(out->summary));
        }
        format_peer_error(cfg, out->peer_ready_err, out->detail, sizeof(out->detail));
        return out->peer_ready_err;
    }
    out->peer_ready_ok = true;

    const char *target_ip = ip_str[0] ? ip_str : out->peer_ip;
    out->tcp_ok = probe_tcp_connect(target_ip, cfg->port, 5000, &out->tcp_errno, &out->tcp_ms);
    if (!out->tcp_ok) {
        snprintf(out->summary, sizeof(out->summary), "TCP %u fail", (unsigned)cfg->port);
        if (out->tcp_errno == ECONNREFUSED) {
            snprintf(out->detail, sizeof(out->detail), "TCP %u refused by Minty", (unsigned)cfg->port);
        } else if (out->tcp_errno == ETIMEDOUT) {
            snprintf(out->detail, sizeof(out->detail), "TCP %u connect timed out", (unsigned)cfg->port);
        } else {
            snprintf(out->detail, sizeof(out->detail), "TCP %u failed (errno %d)",
                     (unsigned)cfg->port, out->tcp_errno);
        }
        return ESP_FAIL;
    }

    jot_tls_err_info_t err_info = {};
    out->tls_attempted = true;
    const int64_t http_t0 = esp_timer_get_time();

    esp_http_client_config_t http_cfg = {
        .host = target_ip,
        .port = (int)cfg->port,
        .path = "/api/health",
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
        .event_handler = jot_http_event_cb,
        .user_data = &err_info,
    };

    esp_http_client_handle_t http = esp_http_client_init(&http_cfg);
    if (!http) {
        strlcpy(out->summary, "No memory", sizeof(out->summary));
        strlcpy(out->detail, "HTTP client init failed", sizeof(out->detail));
        return ESP_ERR_NO_MEM;
    }

    char host_hdr[JOT_HOST_MAX + 12];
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
    int64_t clen = esp_http_client_fetch_headers(http);
    out->http_status = esp_http_client_get_status_code(http);
    char body[128] = {};
    if (clen >= 0) {
        int r = esp_http_client_read(http, body, sizeof(body) - 1);
        if (r > 0) {
            body[r] = '\0';
        }
    }
    out->http_ms = (uint32_t)((esp_timer_get_time() - http_t0) / 1000LL);

    if (out->http_status == 200 && cfg->token[0]) {
        /* Check token auth on /api/notes without logging token or response body. */
        out->auth_checked = true;
        (void)esp_http_client_close(http);
        const size_t auth_len = 7 + strlen(cfg->token) + 1;
        char *auth_hdr = (char *)psram_malloc(auth_len);
        if (auth_hdr) {
            snprintf(auth_hdr, auth_len, "Bearer %s", cfg->token);
            (void)esp_http_client_set_url(http, "/api/notes");
            (void)esp_http_client_set_header(http, "Authorization", auth_hdr);
            mbedtls_platform_zeroize(auth_hdr, auth_len);
            free(auth_hdr);
            if (esp_http_client_open(http, 0) == ESP_OK) {
                (void)esp_http_client_fetch_headers(http);
                out->auth_http_status = esp_http_client_get_status_code(http);
            }
        }
    }

    esp_http_client_cleanup(http);

    if (out->http_status != 200) {
        snprintf(out->summary, sizeof(out->summary), "HTTP %d", out->http_status);
        format_http_error(out->http_status, body, out->detail, sizeof(out->detail));
        return ESP_FAIL;
    }

    if (out->auth_checked && (out->auth_http_status == 401 || out->auth_http_status == 403)) {
        snprintf(out->summary, sizeof(out->summary), "Auth %d", out->auth_http_status);
        snprintf(out->detail, sizeof(out->detail),
                 "Minty reachable, but token rejected (HTTP %d)", out->auth_http_status);
        return ESP_FAIL;
    }

    out->ok = true;
    snprintf(out->summary, sizeof(out->summary), "Ready (%lums)", (unsigned long)out->http_ms);
    snprintf(out->detail, sizeof(out->detail), "Minty OK via %s (%s, tcp=%lums, tls+http=%lums)",
             target_ip, out->peer_direct_path ? "direct" : "DERP",
             (unsigned long)out->tcp_ms, (unsigned long)out->http_ms);
    return ESP_OK;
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
        format_peer_error(cfg, peer_err, out_err, out_err_size);
        return peer_err;
    }

    log_mem_watermark("pre_tls");

    memset(&client->last_err, 0, sizeof(client->last_err));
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
        .event_handler = jot_http_event_cb,
        .user_data = &client->last_err,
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

        memset(&client->last_err, 0, sizeof(client->last_err));
        err = esp_http_client_open(http, (int)body_len);
        if (err != ESP_OK) {
            jot_tls_err_info_t err_copy = client->last_err;
            ESP_LOGW(TAG, "http open failed (%s) on %s (attempt=%d reused=%d)",
                     esp_err_to_name(err), path, attempt + 1, (int)was_reused);
            jot_client_close(client);
            if (attempt == 0 && was_reused) {
                continue;
            }
            format_transport_error(err, &err_copy, cfg->port, out_err, out_err_size);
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
    char *out_job_id,
    size_t out_job_id_size,
    bool *out_empty_speech,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (out_text && out_text_size > 0) {
        out_text[0] = '\0';
    }
    if (out_job_id && out_job_id_size > 0) {
        out_job_id[0] = '\0';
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

        memset(&client->last_err, 0, sizeof(client->last_err));
        err = esp_http_client_open(http, total_len);
        if (err != ESP_OK) {
            jot_tls_err_info_t err_copy = client->last_err;
            ESP_LOGW(TAG, "Upload open failed (%s), attempt=%d reused=%d",
                     esp_err_to_name(err), attempt + 1, (int)was_reused);
            jot_client_close(client);
            if (attempt == 0 && was_reused) {
                continue;
            }
            format_transport_error(err, &err_copy, cfg->port, out_error, out_error_size);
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
    if (out_job_id && out_job_id_size > 0 && job_id[0]) {
        strlcpy(out_job_id, job_id, out_job_id_size);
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

static bool json_copy_bool(const cJSON *obj, const char *key, bool def)
{
    if (!obj || !key) {
        return def;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item) {
        return def;
    }
    if (cJSON_IsBool(item)) {
        return cJSON_IsTrue(item);
    }
    return def;
}

static int json_copy_int(const cJSON *obj, const char *key, int def)
{
    if (!obj || !key) {
        return def;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (item && cJSON_IsNumber(item)) {
        return item->valueint;
    }
    return def;
}

static void url_encode_query_value(const char *src, char *dst, size_t dst_size)
{
    static const char HEX[] = "0123456789ABCDEF";
    if (!dst || dst_size == 0) {
        return;
    }
    size_t j = 0;
    if (src) {
        for (size_t i = 0; src[i] && j + 1 < dst_size; ++i) {
            const unsigned char c = (unsigned char)src[i];
            if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
                dst[j++] = (char)c;
            } else {
                if (j + 3 >= dst_size) {
                    break;
                }
                dst[j++] = '%';
                dst[j++] = HEX[(c >> 4) & 0x0Fu];
                dst[j++] = HEX[c & 0x0Fu];
            }
        }
    }
    dst[j] = '\0';
}

static void parse_bot_info(const cJSON *bot_obj, jot_bot_state_t *out)
{
    if (!cJSON_IsObject(bot_obj) || !out) {
        return;
    }
    json_copy_id(bot_obj, "id", out->bot_id, sizeof(out->bot_id));
    json_copy_str(bot_obj, "handle", out->bot_handle, sizeof(out->bot_handle));
    json_copy_str(bot_obj, "display_name", out->bot_display_name, sizeof(out->bot_display_name));
}

static void parse_bot_state_obj(const cJSON *obj, jot_bot_state_t *out)
{
    if (!cJSON_IsObject(obj) || !out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->enabled = json_copy_bool(obj, "enabled", true);
    parse_bot_info(cJSON_GetObjectItemCaseSensitive(obj, "bot"), out);
    json_copy_str(obj, "state", out->state, sizeof(out->state));
    json_copy_str(obj, "line", out->line, sizeof(out->line));
    out->needs = json_copy_int(obj, "needs", 0);
    out->unread = json_copy_int(obj, "unread", 0);
    out->open_turns = json_copy_int(obj, "open_turns", 0);
    if (out->needs < 0) {
        out->needs = 0;
    }
    if (out->unread < 0) {
        out->unread = 0;
    }
    if (out->open_turns < 0) {
        out->open_turns = 0;
    }
}

static bool parse_bot_message_obj(const cJSON *item, jot_bot_message_t *out)
{
    if (!cJSON_IsObject(item) || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    json_copy_id(item, "id", out->id, sizeof(out->id));
    if (!out->id[0]) {
        return false;
    }
    json_copy_id(item, "at", out->at, sizeof(out->at));
    out->mine = json_copy_bool(item, "mine", false);
    out->answered = json_copy_bool(item, "answered", false);
    json_copy_str(item, "kind", out->kind, sizeof(out->kind));
    if (!out->kind[0]) {
        strlcpy(out->kind, "message", sizeof(out->kind));
    }
    json_copy_str(item, "body", out->body, sizeof(out->body));
    json_copy_id(item, "reply_to_id", out->reply_to_id, sizeof(out->reply_to_id));
    if (!out->reply_to_id[0]) {
        json_copy_id(item, "reply_to", out->reply_to_id, sizeof(out->reply_to_id));
    }
    json_copy_id(item, "turn_id", out->turn_id, sizeof(out->turn_id));

    const cJSON *opts = cJSON_GetObjectItemCaseSensitive(item, "options");
    if (cJSON_IsArray(opts)) {
        const cJSON *opt = NULL;
        cJSON_ArrayForEach(opt, opts) {
            if (out->option_count >= JOT_BOT_MAX_OPTIONS) {
                break;
            }
            char *dst = out->options[out->option_count];
            dst[0] = '\0';
            if (cJSON_IsString(opt) && opt->valuestring) {
                strlcpy(dst, opt->valuestring, JOT_BOT_OPT_MAX);
            } else if (cJSON_IsObject(opt)) {
                json_copy_str(opt, "label", dst, JOT_BOT_OPT_MAX);
                if (!dst[0]) {
                    json_copy_str(opt, "text", dst, JOT_BOT_OPT_MAX);
                }
                if (!dst[0]) {
                    json_copy_str(opt, "body", dst, JOT_BOT_OPT_MAX);
                }
                if (!dst[0]) {
                    json_copy_str(opt, "title", dst, JOT_BOT_OPT_MAX);
                }
            }
            if (dst[0]) {
                out->option_count++;
            }
        }
    }
    return true;
}

esp_err_t jot_client_bot_get_state(
    jot_client_t *client,
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    jot_bot_state_t *out_state,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!client || !cfg || !out_state) {
        set_error(out_error, out_error_size, "Invalid bot state request");
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_state, 0, sizeof(*out_state));

    char *resp_buf = (char *)psram_malloc(4096);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_GET, "/api/bot/state", NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, 4096,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp_buf);
        return err;
    }
    if (status != 200) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        free(resp_buf);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp_buf);
    free(resp_buf);
    if (!root) {
        set_error(out_error, out_error_size, "Invalid bot state JSON");
        return ESP_FAIL;
    }
    parse_bot_state_obj(root, out_state);
    cJSON_Delete(root);
    return ESP_OK;
}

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
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!client || !cfg || !out_page) {
        set_error(out_error, out_error_size, "Invalid bot chat request");
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_page, 0, sizeof(*out_page));
    if (limit <= 0) {
        limit = 20;
    } else if (limit > 40) {
        limit = 40;
    }

    char path[200];
    if (before_at && before_at[0]) {
        char enc[128];
        url_encode_query_value(before_at, enc, sizeof(enc));
        snprintf(path, sizeof(path), "/api/bot/chat?limit=%d&before=%s", limit, enc);
    } else {
        snprintf(path, sizeof(path), "/api/bot/chat?limit=%d", limit);
    }

    char *resp_buf = (char *)psram_malloc(JOT_BOT_RESP_BUF_SIZE);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_GET, path, NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, JOT_BOT_RESP_BUF_SIZE,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp_buf);
        return err;
    }
    if (status != 200) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        free(resp_buf);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp_buf);
    if (!root) {
        ESP_LOGW(TAG, "Failed parsing /api/bot/chat JSON (len=%u)", (unsigned)strlen(resp_buf));
        free(resp_buf);
        set_error(out_error, out_error_size, "Invalid bot chat JSON");
        return ESP_FAIL;
    }
    free(resp_buf);

    json_copy_id(root, "chat_id", out_page->chat_id, sizeof(out_page->chat_id));
    out_page->has_more = json_copy_bool(root, "has_more", false);
    out_page->unread = json_copy_int(root, "unread", 0);
    if (out_page->unread < 0) {
        out_page->unread = 0;
    }

    const cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "state");
    if (cJSON_IsObject(st)) {
        parse_bot_state_obj(st, &out_page->state);
        out_page->has_state = true;
    } else if (cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(root, "bot"))) {
        parse_bot_info(cJSON_GetObjectItemCaseSensitive(root, "bot"), &out_page->state);
        out_page->state.enabled = true;
        out_page->state.unread = out_page->unread;
    }
    const cJSON *top_bot = cJSON_GetObjectItemCaseSensitive(root, "bot");
    if (cJSON_IsObject(top_bot) && !out_page->state.bot_display_name[0]) {
        parse_bot_info(top_bot, &out_page->state);
    }

    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(items)) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, items) {
            if (!cJSON_IsObject(item)) {
                continue;
            }
            char item_at[JOT_BOT_AT_MAX] = {};
            json_copy_id(item, "at", item_at, sizeof(item_at));
            if (item_at[0] && (!out_page->oldest_at[0] || strcmp(item_at, out_page->oldest_at) < 0)) {
                strlcpy(out_page->oldest_at, item_at, sizeof(out_page->oldest_at));
            }
            char type[24] = {};
            json_copy_str(item, "type", type, sizeof(type));
            if (strcmp(type, "message") != 0) {
                continue;
            }
            if (out_msgs && out_page->msg_count < max_msgs) {
                if (parse_bot_message_obj(item, &out_msgs[out_page->msg_count])) {
                    out_page->msg_count++;
                }
            }
        }
    }

    cJSON_Delete(root);
    return ESP_OK;
}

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
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!client || !cfg || !body || is_blank_string(body)) {
        set_error(out_error, out_error_size, "Message is empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (out_msg) {
        memset(out_msg, 0, sizeof(*out_msg));
    }

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(payload, "body", body);
    cJSON_AddBoolToObject(payload, "spoken", spoken);
    if (transcription_id && transcription_id[0]) {
        cJSON_AddStringToObject(payload, "transcription_id", transcription_id);
    }
    if (reply_to && reply_to[0]) {
        cJSON_AddStringToObject(payload, "reply_to", reply_to);
    }
    cJSON *ctx_arr = cJSON_CreateArray();
    if (ctx_arr) {
        cJSON_AddItemToObject(payload, "context", ctx_arr);
    }
    char *json_body = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);

    char *resp_buf = (char *)psram_malloc(8192);
    if (!json_body || !resp_buf) {
        cJSON_free(json_body);
        free(resp_buf);
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_POST, "/api/bot/chat/messages", "application/json",
        json_body, strlen(json_body), abort_flag, NULL, NULL,
        resp_buf, 8192, &status, out_error, out_error_size);
    cJSON_free(json_body);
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

    if (out_msg && resp_buf[0]) {
        cJSON *root = cJSON_Parse(resp_buf);
        if (root) {
            const cJSON *msg_obj = cJSON_GetObjectItemCaseSensitive(root, "message");
            if (!cJSON_IsObject(msg_obj)) {
                msg_obj = root;
            }
            (void)parse_bot_message_obj(msg_obj, out_msg);
            cJSON_Delete(root);
        }
    }
    free(resp_buf);
    return ESP_OK;
}

esp_err_t jot_client_bot_mark_read(
    jot_client_t *client,
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!client || !cfg) {
        set_error(out_error, out_error_size, "Invalid mark-read request");
        return ESP_ERR_INVALID_ARG;
    }

    char *resp_buf = (char *)psram_malloc(2048);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_POST, "/api/bot/chat/read", NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, 2048,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err == ESP_OK && status != 200 && status != 201 && status != 204) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        err = ESP_FAIL;
    }
    free(resp_buf);
    return err;
}

static bool parse_list_summary_obj(const cJSON *obj, jot_list_summary_t *out)
{
    if (!cJSON_IsObject(obj) || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    json_copy_id(obj, "id", out->id, sizeof(out->id));
    if (!out->id[0]) {
        return false;
    }
    json_copy_str(obj, "name", out->name, sizeof(out->name));
    if (!out->name[0]) {
        strlcpy(out->name, "(untitled)", sizeof(out->name));
    }
    json_copy_str(obj, "icon", out->icon, sizeof(out->icon));
    json_copy_id(obj, "owner_id", out->owner_id, sizeof(out->owner_id));
    out->family_default = json_copy_bool(obj, "family_default", false);
    out->open_count = json_copy_int(obj, "open_count", 0);
    out->done_count = json_copy_int(obj, "done_count", 0);
    if (out->open_count < 0) {
        out->open_count = 0;
    }
    if (out->done_count < 0) {
        out->done_count = 0;
    }
    return true;
}

static bool parse_list_entry_obj(const cJSON *obj, jot_list_entry_t *out)
{
    if (!cJSON_IsObject(obj) || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    json_copy_id(obj, "id", out->id, sizeof(out->id));
    if (!out->id[0]) {
        return false;
    }
    json_copy_id(obj, "list_id", out->list_id, sizeof(out->list_id));
    json_copy_str(obj, "text", out->text, sizeof(out->text));
    json_copy_str(obj, "detail", out->detail, sizeof(out->detail));
    out->done = json_copy_bool(obj, "done", false);
    json_copy_str(obj, "done_by", out->done_by, sizeof(out->done_by));
    json_copy_id(obj, "done_at", out->done_at, sizeof(out->done_at));
    const cJSON *rank_item = cJSON_GetObjectItemCaseSensitive(obj, "rank");
    if (rank_item && cJSON_IsNumber(rank_item)) {
        out->rank = rank_item->valuedouble;
    }
    out->patch_pending = false;
    return true;
}

static size_t collect_lists_from_json(
    const cJSON *root,
    jot_list_summary_t *out_lists,
    size_t max_lists)
{
    const cJSON *items = NULL;
    if (cJSON_IsArray(root)) {
        items = root;
    } else if (cJSON_IsObject(root)) {
        items = cJSON_GetObjectItemCaseSensitive(root, "items");
    }
    size_t count = 0;
    if (cJSON_IsArray(items)) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, items) {
            if (count >= max_lists) {
                break;
            }
            if (parse_list_summary_obj(item, &out_lists[count])) {
                count++;
            }
        }
    }
    return count;
}

static void describe_json_keys(const cJSON *obj, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (!cJSON_IsObject(obj)) {
        return;
    }
    size_t pos = 0;
    const cJSON *child = obj->child;
    while (child != NULL && pos + 2 < out_size) {
        if (pos > 0) {
            out[pos++] = ',';
        }
        const char *k = child->string ? child->string : "?";
        const size_t klen = strlen(k);
        const size_t avail = out_size - 1 - pos;
        const size_t copy = klen < avail ? klen : avail;
        memcpy(out + pos, k, copy);
        pos += copy;
        child = child->next;
    }
    out[pos] = '\0';
}

esp_err_t jot_client_get_lists(
    jot_client_t *client,
    const jot_config_t *cfg,
    const volatile bool *abort_flag,
    jot_list_summary_t *out_lists,
    size_t max_lists,
    size_t *out_count,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (!client || !cfg || !out_lists || max_lists == 0) {
        set_error(out_error, out_error_size, "Invalid lists request");
        return ESP_ERR_INVALID_ARG;
    }

    char *resp_buf = (char *)psram_malloc(JOT_LISTS_RESP_BUF_SIZE);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_GET, "/api/lists", NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, JOT_LISTS_RESP_BUF_SIZE,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GET /api/lists failed: %s (http=%d)", esp_err_to_name(err), status);
        free(resp_buf);
        return err;
    }
    const size_t body_len = strlen(resp_buf);
    if (status != 200) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        ESP_LOGW(TAG, "GET /api/lists http=%d len=%u", status, (unsigned)body_len);
        free(resp_buf);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp_buf);
    free(resp_buf);
    if (!root) {
        ESP_LOGW(TAG, "GET /api/lists invalid JSON (len=%u)", (unsigned)body_len);
        set_error(out_error, out_error_size, "Invalid lists JSON");
        return ESP_FAIL;
    }

    const size_t count = collect_lists_from_json(root, out_lists, max_lists);
    if (count == 0) {
        char keys[96] = {};
        describe_json_keys(root, keys, sizeof(keys));
        ESP_LOGW(TAG, "GET /api/lists parsed 0 items (len=%u type=%d keys=[%s])",
                 (unsigned)body_len, root->type, keys);
    } else {
        ESP_LOGI(TAG, "GET /api/lists ok (len=%u count=%u)", (unsigned)body_len, (unsigned)count);
    }
    cJSON_Delete(root);
    if (out_count) {
        *out_count = count;
    }
    return ESP_OK;
}

esp_err_t jot_client_probe_lists(
    const jot_config_t *cfg,
    int *out_http_status,
    size_t *out_body_len,
    char *out_schema,
    size_t out_schema_size,
    size_t *out_parsed_count,
    char *out_error,
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (out_body_len) {
        *out_body_len = 0;
    }
    if (out_schema && out_schema_size > 0) {
        out_schema[0] = '\0';
    }
    if (out_parsed_count) {
        *out_parsed_count = 0;
    }
    if (!cfg || !cfg->token[0] || !cfg->host[0] || cfg->port == 0) {
        set_error(out_error, out_error_size, "Jot server/token not configured");
        return ESP_ERR_INVALID_ARG;
    }

    jot_client_t *client = jot_client_create();
    char *resp_buf = (char *)psram_malloc(JOT_LISTS_RESP_BUF_SIZE);
    jot_list_summary_t *parsed = (jot_list_summary_t *)psram_malloc(
        JOT_LIST_MAX_LISTS * sizeof(jot_list_summary_t));
    if (!client || !resp_buf || !parsed) {
        free(parsed);
        free(resp_buf);
        jot_client_destroy(client);
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_GET, "/api/lists", NULL, NULL, 0,
        NULL, NULL, NULL, resp_buf, JOT_LISTS_RESP_BUF_SIZE,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    jot_client_destroy(client);
    if (err != ESP_OK) {
        free(parsed);
        free(resp_buf);
        return err;
    }

    const size_t body_len = strlen(resp_buf);
    if (out_body_len) {
        *out_body_len = body_len;
    }
    if (status != 200) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        free(parsed);
        free(resp_buf);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp_buf);
    free(resp_buf);
    if (!root) {
        if (out_schema && out_schema_size > 0) {
            strlcpy(out_schema, "invalid_json", out_schema_size);
        }
        free(parsed);
        set_error(out_error, out_error_size, "Invalid lists JSON");
        return ESP_FAIL;
    }

    char top_keys[96] = {};
    char elem_keys[96] = {};
    const char *root_type = cJSON_IsArray(root) ? "array" : (cJSON_IsObject(root) ? "object" : "other");
    const cJSON *arr = NULL;
    if (cJSON_IsArray(root)) {
        arr = root;
    } else if (cJSON_IsObject(root)) {
        describe_json_keys(root, top_keys, sizeof(top_keys));
        arr = cJSON_GetObjectItemCaseSensitive(root, "items");
        if (!cJSON_IsArray(arr)) {
            arr = cJSON_GetObjectItemCaseSensitive(root, "lists");
        }
    }
    int arr_len = -1;
    if (cJSON_IsArray(arr)) {
        arr_len = cJSON_GetArraySize(arr);
        if (arr_len > 0) {
            const cJSON *first = cJSON_GetArrayItem(arr, 0);
            describe_json_keys(first, elem_keys, sizeof(elem_keys));
        }
    }
    const size_t count = collect_lists_from_json(root, parsed, JOT_LIST_MAX_LISTS);
    if (out_parsed_count) {
        *out_parsed_count = count;
    }
    if (out_schema && out_schema_size > 0) {
        snprintf(out_schema, out_schema_size, "root=%s keys=[%s] arr_len=%d item_keys=[%s]",
                 root_type, top_keys, arr_len, elem_keys);
    }
    cJSON_Delete(root);
    free(parsed);
    return ESP_OK;
}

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
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (!client || !cfg || !is_safe_path_token(list_id)) {
        set_error(out_error, out_error_size, "Invalid list ID");
        return ESP_ERR_INVALID_ARG;
    }

    char path[128];
    snprintf(path, sizeof(path), "/api/lists/%s", list_id);

    char *resp_buf = (char *)psram_malloc(JOT_LIST_DETAIL_BUF_SIZE);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_GET, path, NULL, NULL, 0,
        abort_flag, NULL, NULL, resp_buf, JOT_LIST_DETAIL_BUF_SIZE,
        &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp_buf);
        return err;
    }
    if (status != 200) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        free(resp_buf);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp_buf);
    free(resp_buf);
    if (!root) {
        set_error(out_error, out_error_size, "Invalid list detail JSON");
        return ESP_FAIL;
    }

    if (out_summary) {
        (void)parse_list_summary_obj(root, out_summary);
    }

    size_t count = 0;
    const cJSON *entries = cJSON_GetObjectItemCaseSensitive(root, "entries");
    if (cJSON_IsArray(entries) && out_entries && max_entries > 0) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, entries) {
            if (count >= max_entries) {
                break;
            }
            if (parse_list_entry_obj(item, &out_entries[count])) {
                count++;
            }
        }
    }
    cJSON_Delete(root);
    if (out_count) {
        *out_count = count;
    }
    return ESP_OK;
}

esp_err_t jot_client_patch_entry_done(
    jot_client_t *client,
    const jot_config_t *cfg,
    const char *entry_id,
    bool done,
    const volatile bool *abort_flag,
    jot_list_entry_t *out_entry,
    int *out_http_status,
    char *out_error,
    size_t out_error_size)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!client || !cfg || !is_safe_path_token(entry_id)) {
        set_error(out_error, out_error_size, "Invalid entry ID");
        return ESP_ERR_INVALID_ARG;
    }
    if (out_entry) {
        memset(out_entry, 0, sizeof(*out_entry));
    }

    char path[128];
    snprintf(path, sizeof(path), "/api/entries/%s", entry_id);

    const char *json_body = done ? "{\"done\":true}" : "{\"done\":false}";

    char *resp_buf = (char *)psram_malloc(4096);
    if (!resp_buf) {
        set_error(out_error, out_error_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    int status = 0;
    esp_err_t err = execute_simple_request(
        client, cfg, HTTP_METHOD_PATCH, path, "application/json",
        json_body, strlen(json_body), abort_flag, NULL, NULL,
        resp_buf, 4096, &status, out_error, out_error_size);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK) {
        free(resp_buf);
        return err;
    }
    if (status != 200 && status != 204) {
        format_http_error(status, resp_buf, out_error, out_error_size);
        free(resp_buf);
        return ESP_FAIL;
    }

    if (out_entry && resp_buf[0]) {
        cJSON *root = cJSON_Parse(resp_buf);
        if (root) {
            if (!parse_list_entry_obj(root, out_entry)) {
                const cJSON *entry_obj = cJSON_GetObjectItemCaseSensitive(root, "entry");
                if (cJSON_IsObject(entry_obj)) {
                    (void)parse_list_entry_obj(entry_obj, out_entry);
                }
            }
            cJSON_Delete(root);
        }
    }
    free(resp_buf);
    return ESP_OK;
}

/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "orca_backend.h"

#include <stdatomic.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "jot_backend.h"
#include "net_session.h"

static const char *TAG = "orca_serial";

static void (*s_reply_fn)(const char *) = NULL;
static atomic_bool s_health_task_active = false;

static void orca_replyf(const char *fmt, ...)
{
    if (!s_reply_fn) {
        return;
    }
    char buf[192];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    s_reply_fn(buf);
}

static void handle_token_status(void)
{
    bool is_set = false;
    size_t len = 0;
    const esp_err_t err = orca_backend_get_token_status(&is_set, &len);
    if (err != ESP_OK) {
        orca_replyf("Orca token error: status failed (%s)\n", esp_err_to_name(err));
        return;
    }
    if (is_set) {
        orca_replyf("Orca token status: set (%u bytes)\n", (unsigned)len);
    } else {
        orca_replyf("Orca token status: not set (0 bytes)\n");
    }
}

static void orca_health_task(void *arg)
{
    (void)arg;
    orca_health_t *h = (orca_health_t *)heap_caps_calloc(1, sizeof(orca_health_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h) {
        h = (orca_health_t *)calloc(1, sizeof(orca_health_t));
    }
    if (!h) {
        orca_replyf("Orca health error: out of memory\n");
        atomic_store(&s_health_task_active, false);
        vTaskDelete(NULL);
        return;
    }

    char host[ORCA_HOST_MAX] = {};
    char fallback_ip[ORCA_IP_MAX] = {};
    uint16_t port = 0;
    bool tok_set = false;
    size_t tok_len = 0;
    orca_backend_get_effective_server(host, sizeof(host), &port, fallback_ip, sizeof(fallback_ip));
    (void)orca_backend_get_token_status(&tok_set, &tok_len);

    orca_replyf("=== Orca Health Check ===\n");
    orca_replyf("target: %s:%u (fallback=%s) token=%s (%u bytes)\n",
                host, (unsigned)port, fallback_ip, tok_set ? "set" : "not set", (unsigned)tok_len);

    (void)net_session_acquire(NET_CLIENT_SERIAL_DIAG, NET_LEVEL_TAILSCALE);
    (void)net_session_wait_ready(NET_LEVEL_TAILSCALE, 20000, NULL);
    (void)orca_backend_run_health_check(h);
    (void)net_session_release(NET_CLIENT_SERIAL_DIAG, 10000);

    orca_replyf("wifi: connected=%d ip=%s\n",
                (int)h->wifi_connected, h->wifi_ip[0] ? h->wifi_ip : "-");
    orca_replyf("tailscale: enabled=%d state=%s connected=%d vpn_ip=%s derp=%d\n",
                (int)h->ts_enabled, h->ts_label[0] ? h->ts_label : "-",
                (int)h->ts_connected, h->ts_vpn_ip[0] ? h->ts_vpn_ip : "-",
                (int)h->derp_connected);
    orca_replyf("peer: found=%d ip=%s online=%d direct=%d wg_idx=%d wg_up=%d\n",
                (int)h->peer_found, h->peer_ip[0] ? h->peer_ip : "-",
                (int)h->peer_online, (int)h->peer_direct_path,
                h->wg_peer_index, (int)h->wg_session_up);
    orca_replyf("wg_wait: ok=%d err=%s ms=%lu\n",
                (int)h->peer_ready_ok, esp_err_to_name(h->peer_ready_err),
                (unsigned long)h->peer_ready_ms);
    orca_replyf("tcp_%u: ok=%d errno=%d ms=%lu\n",
                (unsigned)port, (int)h->tcp_ok, h->tcp_errno, (unsigned long)h->tcp_ms);
    orca_replyf("tls_http: attempted=%d ok=%d last_err=%s mbedtls=-0x%x cert_flags=0x%x http=%d ms=%lu\n",
                (int)h->tls_attempted, (int)h->tls_ok,
                esp_err_to_name(h->tls_last_err),
                (unsigned)(h->tls_mbedtls_err < 0 ? -h->tls_mbedtls_err : h->tls_mbedtls_err),
                (unsigned)h->tls_cert_flags, h->http_status, (unsigned long)h->http_ms);
    if (h->auth_checked) {
        orca_replyf("auth: http=%d\n", h->auth_http_status);
    }
    if (h->summary_ok) {
        orca_replyf("summary: rev=%lld needs_you=%d actionable=%d in_flight=%d workers=%d hosts=%d/%d\n",
                    (long long)h->rev, h->needs_you_count, h->needs_you_actionable,
                    h->in_flight_count, h->live_worker_count,
                    h->hosts_online, h->hosts_total);
    }
    if (h->host_count > 0) {
        for (uint8_t i = 0; i < h->host_count; ++i) {
            orca_replyf("host[%u]: %s online=%d bots=%u last_ok=%lld%s%s\n",
                        (unsigned)i, h->hosts[i].name, (int)h->hosts[i].online,
                        (unsigned)h->hosts[i].bots,
                        (long long)h->hosts[i].last_ok_at,
                        h->hosts[i].error[0] ? " err=" : "",
                        h->hosts[i].error[0] ? h->hosts[i].error : "");
        }
    }
    orca_replyf("mem: free_int=%u min_int=%u free_psram=%u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    orca_replyf("result: %s | %s | %s\n",
                h->ok ? "OK" : "FAIL", h->summary, h->detail);
    orca_replyf("=========================\n");

    free(h);
    atomic_store(&s_health_task_active, false);
    vTaskDelete(NULL);
}

static bool orca_serial_handle_cmd(const char *cmd, const char *arg, void (*reply_fn)(const char *))
{
    s_reply_fn = reply_fn;

    if (strcasecmp(cmd, "orca_token_status") == 0) {
        handle_token_status();
        return true;
    }
    if (strcasecmp(cmd, "orca_health") == 0) {
        bool expected = false;
        if (!atomic_compare_exchange_strong(&s_health_task_active, &expected, true)) {
            orca_replyf("Orca health check already running\n");
            return true;
        }
        if (xTaskCreate(orca_health_task, "orca_health", 10240, NULL, 3, NULL) != pdPASS) {
            atomic_store(&s_health_task_active, false);
            orca_replyf("Orca health error: task create failed\n");
        }
        return true;
    }
    if (strcasecmp(cmd, "orca_token") == 0) {
        if (!arg || *arg == '\0') {
            handle_token_status();
            return true;
        }
        size_t saved_len = 0;
        const esp_err_t err = orca_backend_set_token_only(arg, &saved_len);
        if (err == ESP_OK) {
            orca_replyf("Orca token saved (%u bytes)\n", (unsigned)saved_len);
        } else if (err == ESP_ERR_INVALID_SIZE) {
            orca_replyf("Orca token error: too long (max %u bytes)\n",
                        (unsigned)(ORCA_TOKEN_MAX - 1));
        } else if (err == ESP_ERR_INVALID_ARG) {
            orca_replyf("Orca token error: invalid/empty\n");
        } else {
            orca_replyf("Orca token error: save failed (%s)\n", esp_err_to_name(err));
        }
        return true;
    }
    return false;
}

void orca_serial_register(void)
{
    jot_serial_register_handler(orca_serial_handle_cmd);
    ESP_LOGI(TAG, "Orca serial commands registered (orca_token | orca_token_status | orca_health)");
}

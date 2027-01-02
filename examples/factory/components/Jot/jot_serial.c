/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "jot_backend.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "driver/usb_serial_jtag.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "net_session.h"
#include "power_service.h"

static const char *TAG = "jot_serial";

#define JOT_SERIAL_LINE_MAX 384

static TaskHandle_t s_console_task = NULL;
static atomic_bool s_health_task_active = false;
static atomic_bool s_lists_task_active = false;
static jot_serial_line_cb_t s_ext_handler = NULL;

static void jot_serial_write(const char *text)
{
    if (!text) {
        return;
    }
    const size_t len = strlen(text);
    size_t offset = 0;
    while (offset < len) {
        const int n = usb_serial_jtag_write_bytes(text + offset, len - offset, pdMS_TO_TICKS(1000));
        if (n <= 0) {
            return;
        }
        offset += (size_t)n;
    }
}

static void jot_serial_reply(const char *fmt, ...)
{
    char buf[160];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    jot_serial_write(buf);
}

static void handle_token_status(void)
{
    bool is_set = false;
    size_t len = 0;
    const esp_err_t err = jot_backend_get_token_status(&is_set, &len);
    if (err != ESP_OK) {
        jot_serial_reply("Jot token error: status failed (%s)\n", esp_err_to_name(err));
        return;
    }
    if (is_set) {
        jot_serial_reply("Jot token status: set (%u bytes)\n", (unsigned)len);
    } else {
        jot_serial_reply("Jot token status: not set (0 bytes)\n");
    }
}

static void jot_health_task(void *arg)
{
    (void)arg;
    jot_health_t *h = (jot_health_t *)heap_caps_calloc(1, sizeof(jot_health_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h) {
        h = (jot_health_t *)calloc(1, sizeof(jot_health_t));
    }
    if (!h) {
        jot_serial_reply("Jot health error: out of memory\n");
        atomic_store(&s_health_task_active, false);
        vTaskDelete(NULL);
        return;
    }

    char host[JOT_HOST_MAX] = {};
    char fallback_ip[JOT_IP_MAX] = {};
    uint16_t port = 0;
    bool tok_set = false;
    size_t tok_len = 0;
    jot_backend_get_effective_server(host, sizeof(host), &port, fallback_ip, sizeof(fallback_ip));
    (void)jot_backend_get_token_status(&tok_set, &tok_len);

    jot_serial_reply("=== Jot Health Check ===\n");
    jot_serial_reply("target: %s:%u (fallback=%s) token=%s (%u bytes)\n",
                     host, (unsigned)port, fallback_ip, tok_set ? "set" : "not set", (unsigned)tok_len);

    (void)net_session_acquire(NET_CLIENT_SERIAL_DIAG, NET_LEVEL_TAILSCALE);
    (void)net_session_wait_ready(NET_LEVEL_TAILSCALE, 20000, NULL);
    (void)jot_backend_run_health_check(h);
    (void)net_session_release(NET_CLIENT_SERIAL_DIAG, 10000);

    jot_serial_reply("wifi: connected=%d ip=%s\n",
                     (int)h->wifi_connected, h->wifi_ip[0] ? h->wifi_ip : "-");
    jot_serial_reply("tailscale: enabled=%d state=%s connected=%d vpn_ip=%s derp=%d wg_netif=%d peers=%d direct=%d\n",
                     (int)h->ts_enabled, h->ts_label[0] ? h->ts_label : "-",
                     (int)h->ts_connected, h->ts_vpn_ip[0] ? h->ts_vpn_ip : "-",
                     (int)h->derp_connected, (int)h->wg_netif_up,
                     h->peer_count, h->direct_peer_count);
    jot_serial_reply("peer: found=%d by_name=%d ip=%s host=%s online=%d direct=%d ep=%s wg_idx=%d wg_up=%d\n",
                     (int)h->peer_found, (int)h->resolved_by_name,
                     h->peer_ip[0] ? h->peer_ip : "-",
                     h->peer_hostname[0] ? h->peer_hostname : "-",
                     (int)h->peer_online, (int)h->peer_direct_path,
                     h->peer_endpoint[0] ? h->peer_endpoint : "-",
                     h->wg_peer_index, (int)h->wg_session_up);
    jot_serial_reply("wg_wait: ok=%d err=%s ms=%lu\n",
                     (int)h->peer_ready_ok, esp_err_to_name(h->peer_ready_err),
                     (unsigned long)h->peer_ready_ms);
    jot_serial_reply("tcp_%u: ok=%d errno=%d ms=%lu\n",
                     (unsigned)port, (int)h->tcp_ok, h->tcp_errno, (unsigned long)h->tcp_ms);
    jot_serial_reply("tls_http: attempted=%d ok=%d last_err=%s mbedtls=-0x%x cert_flags=0x%x http=%d ms=%lu\n",
                     (int)h->tls_attempted, (int)h->tls_ok,
                     esp_err_to_name(h->tls_last_err),
                     (unsigned)(h->tls_mbedtls_err < 0 ? -h->tls_mbedtls_err : h->tls_mbedtls_err),
                     (unsigned)h->tls_cert_flags, h->http_status, (unsigned long)h->http_ms);
    if (h->auth_checked) {
        jot_serial_reply("auth: http=%d\n", h->auth_http_status);
    }
    jot_serial_reply("result: %s | %s | %s\n",
                     h->ok ? "OK" : "FAIL", h->summary, h->detail);
    jot_serial_reply("========================\n");

    free(h);
    atomic_store(&s_health_task_active, false);
    vTaskDelete(NULL);
}

static void handle_health_check(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_health_task_active, &expected, true)) {
        jot_serial_reply("Jot health check already running\n");
        return;
    }
    if (xTaskCreate(jot_health_task, "jot_health", 10240, NULL, 3, NULL) != pdPASS) {
        atomic_store(&s_health_task_active, false);
        jot_serial_reply("Jot health error: task create failed\n");
    }
}

static void jot_lists_task(void *arg)
{
    (void)arg;
    jot_config_t *cfg = (jot_config_t *)heap_caps_calloc(1, sizeof(jot_config_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!cfg) {
        cfg = (jot_config_t *)calloc(1, sizeof(jot_config_t));
    }
    if (!cfg) {
        jot_serial_reply("Jot lists error: out of memory\n");
        atomic_store(&s_lists_task_active, false);
        vTaskDelete(NULL);
        return;
    }

    (void)jot_backend_get_stt_config(cfg);
    int http_status = 0;
    size_t body_len = 0;
    size_t parsed_count = 0;
    char schema[224] = {};
    char err_msg[JOT_ERR_MSG_MAX] = {};

    (void)net_session_acquire(NET_CLIENT_SERIAL_DIAG, NET_LEVEL_TAILSCALE);
    (void)net_session_wait_ready(NET_LEVEL_TAILSCALE, 20000, NULL);
    const esp_err_t err = jot_client_probe_lists(
        cfg, &http_status, &body_len, schema, sizeof(schema),
        &parsed_count, err_msg, sizeof(err_msg));
    (void)net_session_release(NET_CLIENT_SERIAL_DIAG, 10000);
    mbedtls_platform_zeroize(cfg, sizeof(*cfg));
    free(cfg);

    jot_serial_reply("=== Jot Lists Check ===\n");
    jot_serial_reply("err=%s http=%d body_len=%u parsed=%u\n",
                     esp_err_to_name(err), http_status,
                     (unsigned)body_len, (unsigned)parsed_count);
    if (schema[0]) {
        jot_serial_reply("schema: %s\n", schema);
    }
    if (err_msg[0]) {
        jot_serial_reply("detail: %s\n", err_msg);
    }
    jot_serial_reply("=======================\n");

    atomic_store(&s_lists_task_active, false);
    vTaskDelete(NULL);
}

static void handle_lists_check(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_lists_task_active, &expected, true)) {
        jot_serial_reply("Jot lists check already running\n");
        return;
    }
    if (xTaskCreate(jot_lists_task, "jot_lists_chk", 10240, NULL, 3, NULL) != pdPASS) {
        atomic_store(&s_lists_task_active, false);
        jot_serial_reply("Jot lists error: task create failed\n");
    }
}

static void process_line(char *line)
{
    if (!line) {
        return;
    }

    char *p = line;
    while (*p && isspace((unsigned char)*p)) {
        ++p;
    }
    if (*p == '\0') {
        return;
    }

    char *cmd_end = p;
    while (*cmd_end && !isspace((unsigned char)*cmd_end)) {
        ++cmd_end;
    }
    const char *arg = cmd_end;
    if (*cmd_end != '\0') {
        *cmd_end = '\0';
        arg = cmd_end + 1;
        while (*arg && isspace((unsigned char)*arg)) {
            ++arg;
        }
    }

    if (strcasecmp(p, "jot_token_status") == 0) {
        handle_token_status();
    } else if (strcasecmp(p, "jot_health") == 0) {
        handle_health_check();
    } else if (strcasecmp(p, "jot_lists_check") == 0) {
        handle_lists_check();
    } else if (strcasecmp(p, "power_status") == 0) {
        power_service_snapshot_t pwr = {};
        (void)power_service_get_snapshot(&pwr);
        net_session_snapshot_t ns = {};
        (void)net_session_get_snapshot(&ns);
        char clients[64] = {};
        net_session_format_clients(ns.active_wifi_mask, clients, sizeof(clients));
        jot_serial_reply("=== Power Status ===\n");
        jot_serial_reply("screen=%s bright=%u%% timeout=%us idle_ms=%lu inhibit=0x%lx wake=%s cpu_mhz=%lu\n",
                         power_service_screen_state_label(pwr.screen_state),
                         (unsigned)pwr.brightness_pct,
                         (unsigned)pwr.timeout_sec,
                         (unsigned long)pwr.idle_ms,
                         (unsigned long)pwr.inhibit_mask,
                         power_service_wake_reason_label(pwr.last_wake_reason),
                         (unsigned long)pwr.cpu_mhz);
        jot_serial_reply("net_mode=%s state=%s leases=%u (%s) linger_ms=%lu has_ssid=%d wifi_en=%d wifi_conn=%d ts_en=%d ts_conn=%d\n",
                         net_session_mode_label(ns.mode),
                         net_session_state_label(ns.state),
                         (unsigned)ns.active_lease_count,
                         clients,
                         (unsigned long)ns.linger_remaining_ms,
                         (int)ns.has_saved_ssid,
                         (int)ns.wifi_enabled,
                         (int)ns.wifi_connected,
                         (int)ns.ts_enabled,
                         (int)ns.ts_connected);
        bool vbus = false, charging = false, batt_valid = false;
        int batt_pct = -1;
        (void)power_service_get_battery_info(&vbus, &charging, &batt_pct, &batt_valid);
        jot_serial_reply("bg_sync=%s vbus=%d charging=%d batt=%d%% valid=%d free_int=%u min_int=%u free_psram=%u\n",
                         power_service_bg_mode_label(pwr.bg_mode),
                         (int)vbus, (int)charging, batt_pct, (int)batt_valid,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        jot_serial_reply("====================\n");
    } else if (strcasecmp(p, "power_sleep") == 0) {
        power_service_sleep_now();
        jot_serial_reply("power_sleep requested\n");
    } else if (strcasecmp(p, "power_wake") == 0) {
        power_service_wake(POWER_WAKE_SERIAL);
        jot_serial_reply("power_wake requested\n");
    } else if (strcasecmp(p, "net_mode") == 0) {
        if (strcasecmp(arg, "on_demand") == 0) {
            (void)net_session_set_mode(NET_MODE_ON_DEMAND);
            jot_serial_reply("net_mode set to On-Demand\n");
        } else if (strcasecmp(arg, "always_on") == 0) {
            (void)net_session_set_mode(NET_MODE_ALWAYS_ON);
            jot_serial_reply("net_mode set to Always On\n");
        } else {
            jot_serial_reply("net_mode=%s (usage: net_mode <on_demand|always_on>)\n",
                             net_session_mode_label(net_session_get_mode()));
        }
    } else if (strcasecmp(p, "jot_token") == 0) {
        if (*arg == '\0') {
            handle_token_status();
            return;
        }
        size_t saved_len = 0;
        const esp_err_t err = jot_backend_set_token_only(arg, &saved_len);
        if (err == ESP_OK) {
            jot_serial_reply("Jot token saved (%u bytes)\n", (unsigned)saved_len);
        } else if (err == ESP_ERR_INVALID_SIZE) {
            jot_serial_reply("Jot token error: too long (max %u bytes)\n", (unsigned)(JOT_TOKEN_MAX - 1));
        } else if (err == ESP_ERR_INVALID_ARG) {
            jot_serial_reply("Jot token error: invalid/empty\n");
        } else {
            jot_serial_reply("Jot token error: save failed (%s)\n", esp_err_to_name(err));
        }
    } else if (s_ext_handler != NULL) {
        (void)s_ext_handler(p, arg, jot_serial_write);
    }
}

static void jot_console_task(void *arg)
{
    (void)arg;
    char line[JOT_SERIAL_LINE_MAX];
    size_t len = 0;
    bool overflow = false;

    while (true) {
        uint8_t byte = 0;
        const int n = usb_serial_jtag_read_bytes(&byte, 1, portMAX_DELAY);
        if (n != 1) {
            continue;
        }
        if (byte == '\r' || byte == '\n') {
            if (overflow) {
                overflow = false;
                len = 0;
                mbedtls_platform_zeroize(line, sizeof(line));
                jot_serial_reply("Jot token error: line too long\n");
            } else if (len > 0) {
                line[len] = '\0';
                process_line(line);
                len = 0;
                mbedtls_platform_zeroize(line, sizeof(line));
            }
        } else if (!overflow) {
            if (len + 1 < sizeof(line)) {
                line[len++] = (char)byte;
            } else {
                overflow = true;
                len = 0;
                mbedtls_platform_zeroize(line, sizeof(line));
            }
        }
    }
}

esp_err_t jot_serial_console_start(void)
{
    if (s_console_task != NULL) {
        return ESP_OK;
    }
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        config.tx_buffer_size = 1024;
        config.rx_buffer_size = 512;
        const esp_err_t err = usb_serial_jtag_driver_install(&config);
        if (err != ESP_OK) {
            return err;
        }
    }
    if (xTaskCreate(jot_console_task, "jot_console", 4096, NULL, 3, &s_console_task) != pdPASS) {
        s_console_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Jot serial console ready (jot_token | jot_token_status | jot_health | orca_*)");
    return ESP_OK;
}

void jot_serial_register_handler(jot_serial_line_cb_t cb)
{
    s_ext_handler = cb;
}

/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "jot_backend.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "driver/usb_serial_jtag.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "jot_serial";

#define JOT_SERIAL_LINE_MAX 384

static TaskHandle_t s_console_task = NULL;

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
    ESP_LOGI(TAG, "Jot serial token console ready (jot_token | jot_token_status)");
    return ESP_OK;
}

/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "orca_backend.h"

#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "audio_session.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "jot_backend.h"
#include "jot_client.h"
#include "jot_ts_bridge.h"
#include "mbedtls/platform_util.h"
#include "net_session.h"
#include "nvs.h"
#include "orca_notify.h"
#include "power_service.h"
#include "storage_service.h"

static const char *TAG = "orca_backend";
static const char *MEM_TAG = "orca_mem";

#define ORCA_NVS_NAMESPACE         "orca"
#define ORCA_NVS_KEY_TOKEN         "token"
#define ORCA_NVS_KEY_HOST          "host"
#define ORCA_NVS_KEY_IP            "ip"
#define ORCA_NVS_KEY_PORT          "port"
#define ORCA_NVS_KEY_AUTO_TS       "auto_ts"
#define ORCA_NVS_KEY_CHIME         "chime"
#define ORCA_NVS_KEY_BG_POLL       "bg_poll"
#define ORCA_NVS_KEY_EXCL_XRG      "excl_xrg"

#define ORCA_SD_CFG_PATH           STORAGE_SERVICE_MOUNT_POINT "/orca.cfg"
#define ORCA_SD_TOKEN_PATH         STORAGE_SERVICE_MOUNT_POINT "/orca_token.txt"

#define ORCA_SAMPLE_RATE           16000
#define ORCA_BIT_WIDTH             16
#define ORCA_TDM_SLOTS             4
#define ORCA_MIC1_SLOT             0
#define ORCA_MIC2_SLOT             2
#define ORCA_READ_FRAMES           256
#define ORCA_SETTLE_READS          6
#define ORCA_BYTES_PER_SEC         (ORCA_SAMPLE_RATE * 2)
#define ORCA_MAX_REC_SECONDS       90
#define ORCA_MIN_REC_BYTES         9600
#define ORCA_MIN_CAP_BYTES         (10 * ORCA_BYTES_PER_SEC + 44)
#define ORCA_PSRAM_RESERVE_BYTES   (1536 * 1024)
#define ORCA_DEFAULT_MIC_ANALOG_DB 36.0f
#define ORCA_DEFAULT_MIC_DIG_DB    6.0f

#define ORCA_WORKER_STACK_BYTES    10240
#define ORCA_WORKER_PRIO           4
#define ORCA_WORKER_DONE_BIT       BIT0

#define ORCA_FG_POLL_IDLE_MS       5000
#define ORCA_FG_POLL_FAST_MS       2000
#define ORCA_FG_FAST_WINDOW_MS     20000

typedef enum {
    CMD_POLL = 1,
    CMD_REFRESH_FORCE,
    CMD_LOAD_DETAIL,
    CMD_RECORD_START,
    CMD_RETRY_TRANSCRIBE,
    CMD_SEND_REPLY,
    CMD_IMPORT_SD,
    CMD_HEALTH_CHECK,
    CMD_TEST_CHIME,
    CMD_EXIT,
} orca_cmd_type_t;

typedef struct {
    orca_cmd_type_t type;
} orca_cmd_t;

static SemaphoreHandle_t s_mutex = NULL;
static QueueHandle_t s_cmd_queue = NULL;
static EventGroupHandle_t s_events = NULL;
static TaskHandle_t s_worker_task = NULL;
static orca_client_t *s_client = NULL;

static orca_config_t s_cfg;
static bool s_cfg_loaded = false;
static orca_snapshot_t *s_snap = NULL;
static orca_ask_item_t *s_asks = NULL;
static orca_in_flight_item_t *s_inflight = NULL;
static orca_ask_detail_t *s_detail = NULL;
static uint8_t *s_wav_buf = NULL;
static size_t s_wav_len = 0;

static char s_pending_detail_uid[ORCA_UID_MAX];
static char s_draft_uid[ORCA_UID_MAX];
static char s_draft_event_id[ORCA_EVENT_ID_MAX];
static char s_draft_client_ref[ORCA_CLIENT_REF_MAX];
static orca_reply_req_t *s_pending_reply = NULL;
static bool s_send_is_option = false;

static volatile bool s_stop_record_req = false;
static volatile bool s_cancel_record_req = false;
static volatile bool s_abort_op_req = false;
static atomic_bool s_orca_active = false;
static atomic_bool s_recording_active = false;
static atomic_bool s_health_running = false;
static atomic_uint s_elapsed_ms = 0;
static atomic_uint s_audio_level = 0;
static atomic_uint s_progress_pct = 0;
static atomic_int s_progress_stage = ORCA_STT_STAGE_CONNECTING;
static int64_t s_fast_poll_until_us = 0;
static int64_t s_next_poll_us = 0;
static int64_t s_last_rev = -1;

static void *psram_calloc(size_t n, size_t sz)
{
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = calloc(n, sz);
    }
    return p;
}

static void log_mem(const char *phase)
{
    ESP_LOGI(MEM_TAG, "[%s] free_int=%u B min_int=%u B free_psram=%u B",
             phase,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

static void lock_state(void)
{
    if (s_mutex) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
}

static void unlock_state(void)
{
    if (s_mutex) {
        xSemaphoreGive(s_mutex);
    }
}

static void trim_inplace(char *s)
{
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    size_t start = 0;
    while (s[start] && isspace((unsigned char)s[start])) {
        ++start;
    }
    if (start > 0) {
        memmove(s, s + start, len - start + 1);
    }
}

static void strip_quotes_inplace(char *s)
{
    if (!s) {
        return;
    }
    const size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                     (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        memmove(s, s + 1, len - 1);
    }
}

static void sanitize_token_inplace(char *s)
{
    if (!s) {
        return;
    }
    trim_inplace(s);
    strip_quotes_inplace(s);
    trim_inplace(s);
    if (strncasecmp(s, "Bearer ", 7) == 0) {
        memmove(s, s + 7, strlen(s + 7) + 1);
        trim_inplace(s);
    }
}

static void format_token_hint(const char *token, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    if (!token || !token[0]) {
        strlcpy(out, "Not set", out_size);
        return;
    }
    const size_t len = strlen(token);
    if (len <= 10) {
        snprintf(out, out_size, "Configured (%u)", (unsigned)len);
        return;
    }
    snprintf(out, out_size, "%.4s...%s (%u)", token, token + len - 4, (unsigned)len);
}

static void load_config_defaults(orca_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    strlcpy(cfg->host, ORCA_DEFAULT_HOST, sizeof(cfg->host));
    strlcpy(cfg->fallback_ip, ORCA_DEFAULT_IP, sizeof(cfg->fallback_ip));
    cfg->port = ORCA_DEFAULT_PORT;
    cfg->auto_ts = true;
    cfg->chime_enabled = true;
    cfg->bg_poll_enabled = true;
    cfg->exclude_xrg = true; /* Decision #6: exclude XRG PC work bots by default */
}

static void read_config_nvs(orca_config_t *loaded)
{
    load_config_defaults(loaded);
    nvs_handle_t h = 0;
    if (nvs_open(ORCA_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(loaded->token);
        if (nvs_get_str(h, ORCA_NVS_KEY_TOKEN, loaded->token, &len) != ESP_OK) {
            loaded->token[0] = '\0';
        }
        len = sizeof(loaded->host);
        if (nvs_get_str(h, ORCA_NVS_KEY_HOST, loaded->host, &len) != ESP_OK || !loaded->host[0]) {
            strlcpy(loaded->host, ORCA_DEFAULT_HOST, sizeof(loaded->host));
        }
        len = sizeof(loaded->fallback_ip);
        if (nvs_get_str(h, ORCA_NVS_KEY_IP, loaded->fallback_ip, &len) != ESP_OK || !loaded->fallback_ip[0]) {
            strlcpy(loaded->fallback_ip, ORCA_DEFAULT_IP, sizeof(loaded->fallback_ip));
        }
        uint16_t port = ORCA_DEFAULT_PORT;
        if (nvs_get_u16(h, ORCA_NVS_KEY_PORT, &port) == ESP_OK && port > 0) {
            loaded->port = port;
        }
        uint8_t v = 1;
        if (nvs_get_u8(h, ORCA_NVS_KEY_AUTO_TS, &v) == ESP_OK) {
            loaded->auto_ts = (v != 0);
        }
        v = 1;
        if (nvs_get_u8(h, ORCA_NVS_KEY_CHIME, &v) == ESP_OK) {
            loaded->chime_enabled = (v != 0);
        }
        v = 1;
        if (nvs_get_u8(h, ORCA_NVS_KEY_BG_POLL, &v) == ESP_OK) {
            loaded->bg_poll_enabled = (v != 0);
        }
        v = 1;
        if (nvs_get_u8(h, ORCA_NVS_KEY_EXCL_XRG, &v) == ESP_OK) {
            loaded->exclude_xrg = (v != 0);
        }
        nvs_close(h);
    }
}

static esp_err_t persist_config_nvs(const orca_config_t *cfg)
{
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(ORCA_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (cfg->token[0]) {
        err = nvs_set_str(h, ORCA_NVS_KEY_TOKEN, cfg->token);
    } else {
        err = nvs_erase_key(h, ORCA_NVS_KEY_TOKEN);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, ORCA_NVS_KEY_HOST, cfg->host);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, ORCA_NVS_KEY_IP, cfg->fallback_ip);
    }
    if (err == ESP_OK) {
        err = nvs_set_u16(h, ORCA_NVS_KEY_PORT, cfg->port);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(h, ORCA_NVS_KEY_AUTO_TS, cfg->auto_ts ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(h, ORCA_NVS_KEY_CHIME, cfg->chime_enabled ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(h, ORCA_NVS_KEY_BG_POLL, cfg->bg_poll_enabled ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(h, ORCA_NVS_KEY_EXCL_XRG, cfg->exclude_xrg ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void publish_config_locked(void)
{
    if (!s_snap) {
        return;
    }
    s_snap->has_token = (s_cfg.token[0] != '\0');
    format_token_hint(s_cfg.token, s_snap->token_hint, sizeof(s_snap->token_hint));
    strlcpy(s_snap->host, s_cfg.host, sizeof(s_snap->host));
    strlcpy(s_snap->fallback_ip, s_cfg.fallback_ip, sizeof(s_snap->fallback_ip));
    s_snap->port = s_cfg.port;
    s_snap->auto_ts = s_cfg.auto_ts;
    s_snap->chime_enabled = s_cfg.chime_enabled;
    s_snap->bg_poll_enabled = (power_service_get_bg_mode() != ORCA_BG_OFF);
    s_snap->exclude_xrg = s_cfg.exclude_xrg;
}

static void post_notice_locked(const char *msg, bool is_error)
{
    if (!s_snap || !msg) {
        return;
    }
    strlcpy(s_snap->notice_msg, msg, sizeof(s_snap->notice_msg));
    s_snap->notice_is_error = is_error;
    s_snap->notice_rev++;
}

static void set_composer_locked(orca_composer_state_t st)
{
    if (!s_snap) {
        return;
    }
    s_snap->composer = st;
    s_snap->composer_rev++;
}

static void free_wav_buffer(void)
{
    free(s_wav_buf);
    s_wav_buf = NULL;
    s_wav_len = 0;
}

static void enqueue_cmd(orca_cmd_type_t type)
{
    if (!s_cmd_queue || !s_worker_task) {
        return;
    }
    orca_cmd_t cmd = { .type = type };
    (void)xQueueSend(s_cmd_queue, &cmd, 0);
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void write_wav_header(uint8_t hdr[44], uint32_t data_bytes)
{
    const uint32_t sr = ORCA_SAMPLE_RATE;
    const uint16_t ch = 1;
    const uint16_t bits = ORCA_BIT_WIDTH;
    const uint32_t br = sr * ch * (bits / 8);
    const uint16_t ba = ch * (bits / 8);
    memcpy(hdr + 0, "RIFF", 4);
    write_le32(hdr + 4, 36 + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    write_le32(hdr + 16, 16);
    write_le16(hdr + 20, 1);
    write_le16(hdr + 22, ch);
    write_le32(hdr + 24, sr);
    write_le32(hdr + 28, br);
    write_le16(hdr + 32, ba);
    write_le16(hdr + 34, bits);
    memcpy(hdr + 36, "data", 4);
    write_le32(hdr + 40, data_bytes);
}

static inline int16_t clamp_i16(int32_t sample)
{
    if (sample > INT16_MAX) {
        return INT16_MAX;
    }
    if (sample < INT16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)sample;
}

static inline int16_t soft_limit_norm(float y, float knee, float ceiling)
{
    const float ay = fabsf(y);
    float out = y;
    if (ay > knee) {
        const float excess = ay - knee;
        const float headroom = ceiling - knee;
        const float limited = knee + headroom * (excess / (excess + headroom));
        out = (y < 0.0f) ? -limited : limited;
    }
    return clamp_i16((int32_t)lroundf(out * 32767.0f));
}

static uint8_t pcm_to_level(const int16_t *samples, size_t count)
{
    if (!samples || count == 0) {
        return 0;
    }
    double sum_sq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double s = (double)samples[i] / 32768.0;
        sum_sq += s * s;
    }
    const double rms = sqrt(sum_sq / (double)count);
    const double db = 20.0 * log10(rms + 1e-6);
    double norm = (db + 58.0) / 54.0;
    if (norm < 0.0) {
        norm = 0.0;
    } else if (norm > 1.0) {
        norm = 1.0;
    }
    return (uint8_t)(norm * 100.0);
}

static void read_vrec_mic_gains(float *analog_db, float *digital_db)
{
    *analog_db = ORCA_DEFAULT_MIC_ANALOG_DB;
    *digital_db = ORCA_DEFAULT_MIC_DIG_DB;
    nvs_handle_t h = 0;
    if (nvs_open("vrec", NVS_READONLY, &h) == ESP_OK) {
        int16_t v = 0;
        if (nvs_get_i16(h, "mic_ag", &v) == ESP_OK && v >= 0 && v <= 375) {
            *analog_db = (float)v / 10.0f;
        }
        if (nvs_get_i16(h, "mic_dg", &v) == ESP_OK && v >= 0 && v <= 240) {
            *digital_db = (float)v / 10.0f;
        }
        nvs_close(h);
    }
}

static void generate_client_ref(char *out, size_t out_size)
{
    const uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    snprintf(out, out_size, "wavo01-%lu-%06lx",
             (unsigned long)ms, (unsigned long)(esp_random() & 0xFFFFFFu));
}

static void stt_progress_cb(jot_progress_stage_t stage, uint8_t pct, void *user_data)
{
    (void)user_data;
    orca_stt_stage_t mapped = ORCA_STT_STAGE_CONNECTING;
    if (stage == JOT_PROGRESS_UPLOADING) {
        mapped = ORCA_STT_STAGE_UPLOADING;
    } else if (stage == JOT_PROGRESS_TRANSCRIBING) {
        mapped = ORCA_STT_STAGE_TRANSCRIBING;
    }
    atomic_store(&s_progress_stage, (int)mapped);
    atomic_store(&s_progress_pct, pct);
}

static void do_import_from_sd(bool silent_if_missing)
{
    storage_service_lease_t lease = {};
    if (storage_service_acquire(&lease) != ESP_OK) {
        if (!silent_if_missing) {
            lock_state();
            post_notice_locked("SD card unavailable", true);
            unlock_state();
        }
        return;
    }

    FILE *f = fopen(ORCA_SD_CFG_PATH, "rb");
    bool is_cfg_file = (f != NULL);
    if (!f) {
        f = fopen(ORCA_SD_TOKEN_PATH, "rb");
    }
    if (!f) {
        storage_service_release(&lease);
        if (!silent_if_missing) {
            lock_state();
            post_notice_locked("No orca_token.txt on SD", true);
            unlock_state();
        }
        return;
    }

    orca_config_t updated;
    lock_state();
    updated = s_cfg;
    unlock_state();

    char *line = (char *)psram_calloc(1, 384);
    if (!line) {
        fclose(f);
        storage_service_release(&lease);
        return;
    }

    bool got_token = false;
    bool got_other = false;
    while (fgets(line, 384, f) != NULL) {
        trim_inplace(line);
        if (!line[0] || line[0] == '#') {
            continue;
        }
        char *eq = is_cfg_file ? strchr(line, '=') : NULL;
        if (eq) {
            *eq = '\0';
            char *k = line;
            char *v = eq + 1;
            trim_inplace(k);
            trim_inplace(v);
            strip_quotes_inplace(v);
            if (strcmp(k, "token") == 0) {
                sanitize_token_inplace(v);
                if (v[0]) {
                    strlcpy(updated.token, v, sizeof(updated.token));
                    got_token = true;
                }
            } else if (strcmp(k, "host") == 0 && v[0]) {
                strlcpy(updated.host, v, sizeof(updated.host));
                got_other = true;
            } else if (strcmp(k, "ip") == 0 && v[0]) {
                strlcpy(updated.fallback_ip, v, sizeof(updated.fallback_ip));
                got_other = true;
            } else if (strcmp(k, "port") == 0) {
                const long p = strtol(v, NULL, 10);
                if (p > 0 && p <= 65535) {
                    updated.port = (uint16_t)p;
                    got_other = true;
                }
            }
        } else if (!got_token) {
            sanitize_token_inplace(line);
            if (line[0]) {
                strlcpy(updated.token, line, sizeof(updated.token));
                got_token = true;
                if (!is_cfg_file) {
                    break;
                }
            }
        }
    }

    mbedtls_platform_zeroize(line, 384);
    free(line);
    fclose(f);
    storage_service_release(&lease);

    if (!got_token && !got_other) {
        mbedtls_platform_zeroize(&updated, sizeof(updated));
        if (!silent_if_missing) {
            lock_state();
            post_notice_locked("No valid fields in SD file", true);
            unlock_state();
        }
        return;
    }

    if (persist_config_nvs(&updated) != ESP_OK) {
        mbedtls_platform_zeroize(&updated, sizeof(updated));
        lock_state();
        post_notice_locked("Failed saving Orca config", true);
        unlock_state();
        return;
    }

    lock_state();
    s_cfg = updated;
    publish_config_locked();
    post_notice_locked(got_token ? "Imported Orca token to NVS" : "Imported Orca config", false);
    unlock_state();
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    s_last_rev = -1;
    orca_notify_reset_dedup();
    ESP_LOGI(TAG, "Imported Orca config from SD (token=%s, other=%d)",
             got_token ? "updated" : "unchanged", (int)got_other);
}

static void do_poll(bool force_lists)
{
    orca_config_t cfg;
    orca_backend_get_config_ram(&cfg);
    if (!cfg.token[0]) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    const net_level_t req_level = cfg.auto_ts ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI;
    (void)net_session_acquire(NET_CLIENT_ORCA, req_level);

    net_session_snapshot_t ns = {};
    (void)net_session_get_snapshot(&ns);
    const bool need_wait = force_lists || (s_snap && !s_snap->initial_sync_done);
    const bool is_starting = (ns.state == NET_SESSION_STARTING_WIFI ||
                              ns.state == NET_SESSION_STARTING_TS ||
                              ns.state == NET_SESSION_LINGERING);

    if (force_lists || (need_wait && is_starting)) {
        lock_state();
        if (s_snap) {
            s_snap->loading_feed = true;
            s_snap->lists_rev++;
        }
        unlock_state();
    }

    s_abort_op_req = false;
    if (need_wait) {
        const esp_err_t wait_err = net_session_wait_ready(req_level, 15000, &s_abort_op_req);
        if (wait_err != ESP_OK) {
            mbedtls_platform_zeroize(&cfg, sizeof(cfg));
            lock_state();
            if (s_snap) {
                s_snap->online = false;
                s_snap->loading_feed = false;
                if (!s_abort_op_req && force_lists) {
                    post_notice_locked(
                        wait_err == ESP_ERR_NOT_FOUND
                            ? "No Wi-Fi configured - tap WLAN"
                            : "Network not ready",
                        true);
                }
            }
            unlock_state();
            return;
        }
    } else {
        jot_net_status_t net = {};
        jot_ts_get_net_status(&net);
        if (!net.wifi_connected || (cfg.auto_ts && net.ts_state != JOT_TS_CONNECTED)) {
            mbedtls_platform_zeroize(&cfg, sizeof(cfg));
            lock_state();
            if (s_snap) {
                s_snap->online = false;
                s_snap->loading_feed = false;
            }
            unlock_state();
            return;
        }
    }

    orca_summary_t *sum = (orca_summary_t *)psram_calloc(1, sizeof(orca_summary_t));
    if (!sum) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    bool not_mod = false;
    int status = 0;
    char err_msg[ORCA_ERR_MSG_MAX] = {};
    const int64_t query_rev = force_lists ? -1 : s_last_rev;
    esp_err_t err = orca_client_get_summary(
        s_client, &cfg, query_rev, true, &s_abort_op_req,
        sum, &not_mod, &status, err_msg, sizeof(err_msg));

    if (err != ESP_OK) {
        free(sum);
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        if (s_snap) {
            s_snap->online = false;
            s_snap->loading_feed = false;
            s_snap->error_is_auth = (status == 401 || status == 403);
            s_snap->last_http_status = status;
            if (force_lists) {
                post_notice_locked(err_msg[0] ? err_msg : "Bridge unreachable", true);
            }
            s_snap->lists_rev++;
        }
        unlock_state();
        return;
    }

    if (not_mod && !force_lists) {
        free(sum);
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        if (s_snap) {
            s_snap->online = true;
            s_snap->loading_feed = false;
        }
        unlock_state();
        return;
    }

    /* Fetch full lists when rev changed or forced. */
    orca_ask_item_t *new_asks = (orca_ask_item_t *)psram_calloc(
        ORCA_MAX_NEEDS_YOU, sizeof(orca_ask_item_t));
    orca_in_flight_item_t *new_if = (orca_in_flight_item_t *)psram_calloc(
        ORCA_MAX_IN_FLIGHT, sizeof(orca_in_flight_item_t));
    if (!new_asks || !new_if) {
        free(new_asks);
        free(new_if);
        free(sum);
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    orca_list_meta_t ask_meta = {};
    orca_list_meta_t if_meta = {};
    esp_err_t e1 = orca_client_get_needs_you(
        s_client, &cfg, &s_abort_op_req, new_asks, ORCA_MAX_NEEDS_YOU,
        &ask_meta, &status, err_msg, sizeof(err_msg));
    esp_err_t e2 = ESP_OK;
    if (e1 == ESP_OK) {
        e2 = orca_client_get_in_flight(
            s_client, &cfg, &s_abort_op_req, new_if, ORCA_MAX_IN_FLIGHT,
            &if_meta, &status, err_msg, sizeof(err_msg));
    }

    if (e1 == ESP_OK && e2 == ESP_OK) {
        s_last_rev = sum->rev;
        bool has_new_ask = false;
        char new_ask_toast[ORCA_ERR_MSG_MAX] = {};
        int actionable = 0;
        int live_workers = 0;

        for (uint8_t i = 0; i < ask_meta.count; ++i) {
            if (!new_asks[i].has_pending_reply) {
                actionable++;
            }
            const bool is_new = orca_notify_check_and_seed_ask(
                new_asks[i].uid, new_asks[i].question_event_id, false);
            if (is_new && !new_asks[i].has_pending_reply && !has_new_ask) {
                has_new_ask = true;
                snprintf(new_ask_toast, sizeof(new_ask_toast), "New ask: %s #%d",
                         new_asks[i].bot, new_asks[i].number);
            }
        }
        orca_notify_mark_seeded();
        orca_notify_set_badge_count(actionable);

        int active_if = 0;
        int waiting_if = 0;
        for (uint8_t i = 0; i < if_meta.count; ++i) {
            if (strcmp(new_if[i].state, "waiting") == 0) {
                waiting_if++;
            } else {
                active_if++;
                if (new_if[i].is_worker) {
                    live_workers++;
                }
            }
        }

        lock_state();
        if (s_asks && s_inflight && s_snap) {
            memcpy(s_asks, new_asks, ORCA_MAX_NEEDS_YOU * sizeof(orca_ask_item_t));
            memcpy(s_inflight, new_if, ORCA_MAX_IN_FLIGHT * sizeof(orca_in_flight_item_t));
            s_snap->online = true;
            s_snap->loading_feed = false;
            s_snap->initial_sync_done = true;
            s_snap->rev = sum->rev;
            s_snap->needs_you_count = (int)ask_meta.count;
            s_snap->needs_you_actionable = actionable;
            s_snap->in_flight_count = active_if;
            s_snap->waiting_count = waiting_if;
            s_snap->live_worker_count = live_workers;
            s_snap->hosts_online = sum->hosts_online;
            s_snap->hosts_total = sum->hosts_total;
            s_snap->offline_count = ask_meta.offline_count;
            memcpy(s_snap->offline_hosts, ask_meta.offline_hosts, sizeof(s_snap->offline_hosts));
            s_snap->needs_you_len = ask_meta.count;
            s_snap->in_flight_len = if_meta.count;
            s_snap->error_is_auth = false;
            s_snap->lists_rev++;
            if (has_new_ask && new_ask_toast[0]) {
                post_notice_locked(new_ask_toast, false);
            }
        }
        unlock_state();

        if (has_new_ask && cfg.chime_enabled && !atomic_load(&s_recording_active)) {
            (void)audio_session_play_chime();
        }
    } else {
        lock_state();
        if (s_snap) {
            s_snap->online = false;
            s_snap->loading_feed = false;
            s_snap->error_is_auth = (status == 401 || status == 403);
            s_snap->last_http_status = status;
            if (force_lists) {
                post_notice_locked(err_msg[0] ? err_msg : "Fetch failed", true);
            }
            s_snap->lists_rev++;
        }
        unlock_state();
    }

    free(new_asks);
    free(new_if);
    free(sum);
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
}

static void do_load_detail(void)
{
    char uid[ORCA_UID_MAX] = {};
    lock_state();
    strlcpy(uid, s_pending_detail_uid, sizeof(uid));
    if (s_snap) {
        s_snap->detail_loading = true;
        s_snap->detail_loaded = false;
        strlcpy(s_snap->detail_uid, uid, sizeof(s_snap->detail_uid));
        s_snap->detail_rev++;
    }
    unlock_state();

    if (!uid[0]) {
        return;
    }

    orca_config_t cfg;
    orca_backend_get_config_ram(&cfg);
    orca_ask_detail_t *det = (orca_ask_detail_t *)psram_calloc(1, sizeof(orca_ask_detail_t));
    if (!det) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    int status = 0;
    char err_msg[ORCA_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = orca_client_get_needs_you_detail(
        s_client, &cfg, uid, &s_abort_op_req, det, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    lock_state();
    if (s_snap && s_detail && strcmp(s_snap->detail_uid, uid) == 0) {
        s_snap->detail_loading = false;
        if (err == ESP_OK) {
            *s_detail = *det;
            s_snap->detail_loaded = true;
        } else {
            post_notice_locked(err_msg[0] ? err_msg : "Could not load full text", true);
        }
        s_snap->detail_rev++;
    }
    unlock_state();
    free(det);
}

static void do_transcribe_wav(void)
{
    if (!s_wav_buf || s_wav_len <= 44) {
        lock_state();
        set_composer_locked(ORCA_COMPOSER_IDLE);
        post_notice_locked("No audio recorded", true);
        unlock_state();
        return;
    }

    /* CRITICAL MEMORY/SOCKET RULE: close Orca :8448 TLS socket BEFORE opening Jot :8446! */
    orca_client_close(s_client);

    jot_config_t *jcfg = (jot_config_t *)psram_calloc(1, sizeof(jot_config_t));
    if (!jcfg) {
        lock_state();
        strlcpy(s_snap->error_msg, "Out of memory", sizeof(s_snap->error_msg));
        set_composer_locked(ORCA_COMPOSER_ERROR_TRANSCRIBE);
        unlock_state();
        return;
    }
    (void)jot_backend_get_stt_config(jcfg);
    if (!jcfg->token[0]) {
        mbedtls_platform_zeroize(jcfg, sizeof(*jcfg));
        free(jcfg);
        lock_state();
        s_snap->error_is_auth = true;
        strlcpy(s_snap->error_msg, "Jot STT token missing - set via jot_token",
                sizeof(s_snap->error_msg));
        set_composer_locked(ORCA_COMPOSER_ERROR_TRANSCRIBE);
        unlock_state();
        return;
    }

    s_abort_op_req = false;
    atomic_store(&s_progress_stage, ORCA_STT_STAGE_CONNECTING);
    atomic_store(&s_progress_pct, 0);
    atomic_store(&s_elapsed_ms, 0);
    lock_state();
    s_snap->error_msg[0] = '\0';
    s_snap->error_is_auth = false;
    s_snap->error_is_wifi = false;
    s_snap->last_http_status = 0;
    set_composer_locked(ORCA_COMPOSER_TRANSCRIBING);
    unlock_state();

    (void)net_session_acquire(NET_CLIENT_ORCA, NET_LEVEL_TAILSCALE);
    const esp_err_t net_err = net_session_wait_ready(NET_LEVEL_TAILSCALE, 15000, &s_abort_op_req);
    if (net_err != ESP_OK) {
        mbedtls_platform_zeroize(jcfg, sizeof(*jcfg));
        free(jcfg);
        lock_state();
        if (s_abort_op_req) {
            set_composer_locked(ORCA_COMPOSER_IDLE);
        } else {
            s_snap->error_is_wifi = true;
            strlcpy(s_snap->error_msg,
                    net_err == ESP_ERR_NOT_FOUND
                        ? "No Wi-Fi configured - tap WLAN"
                        : "Network not ready",
                    sizeof(s_snap->error_msg));
            set_composer_locked(ORCA_COMPOSER_ERROR_TRANSCRIBE);
        }
        unlock_state();
        return;
    }

    char *text_buf = (char *)psram_calloc(1, ORCA_TEXT_MAX);
    jot_client_t *jclient = jot_client_create();
    if (!text_buf || !jclient) {
        free(text_buf);
        jot_client_destroy(jclient);
        mbedtls_platform_zeroize(jcfg, sizeof(*jcfg));
        free(jcfg);
        lock_state();
        strlcpy(s_snap->error_msg, "Out of memory", sizeof(s_snap->error_msg));
        set_composer_locked(ORCA_COMPOSER_ERROR_TRANSCRIBE);
        unlock_state();
        return;
    }

    log_mem("orca_pre_stt");
    char job_id[JOT_ID_MAX] = {};
    bool empty_speech = false;
    int http_status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    const int64_t t0 = esp_timer_get_time();

    esp_err_t err = jot_client_transcribe_wav(
        jclient, jcfg, s_wav_buf, s_wav_len, &s_abort_op_req,
        stt_progress_cb, NULL,
        text_buf, ORCA_TEXT_MAX, job_id, sizeof(job_id),
        &empty_speech, &http_status, err_msg, sizeof(err_msg));

    /* Immediately destroy Jot :8446 client so only 1 TLS socket ever exists. */
    jot_client_destroy(jclient);
    mbedtls_platform_zeroize(jcfg, sizeof(*jcfg));
    free(jcfg);
    log_mem("orca_post_stt");

    atomic_store(&s_elapsed_ms, (uint32_t)((esp_timer_get_time() - t0) / 1000LL));

    if (err == ESP_OK && empty_speech) {
        free_wav_buffer();
        lock_state();
        set_composer_locked(ORCA_COMPOSER_IDLE);
        post_notice_locked("No speech detected - try again", false);
        unlock_state();
    } else if (err == ESP_OK) {
        free_wav_buffer();
        lock_state();
        strlcpy(s_snap->draft_text, text_buf, sizeof(s_snap->draft_text));
        strlcpy(s_snap->transcription_id, job_id, sizeof(s_snap->transcription_id));
        s_snap->draft_spoken = true;
        generate_client_ref(s_draft_client_ref, sizeof(s_draft_client_ref));
        set_composer_locked(ORCA_COMPOSER_REVIEW);
        unlock_state();
    } else if (s_abort_op_req) {
        free_wav_buffer();
        lock_state();
        set_composer_locked(ORCA_COMPOSER_IDLE);
        post_notice_locked("Cancelled", false);
        unlock_state();
    } else {
        lock_state();
        s_snap->last_http_status = http_status;
        s_snap->error_is_auth = (http_status == 401 || http_status == 403);
        strlcpy(s_snap->error_msg, err_msg[0] ? err_msg : "STT upload failed",
                sizeof(s_snap->error_msg));
        set_composer_locked(ORCA_COMPOSER_ERROR_TRANSCRIBE);
        unlock_state();
    }

    free(text_buf);
}

static void do_record_start(void)
{
    free_wav_buffer();
    /* Close TLS socket before recording so audio never overlaps HTTPS. */
    orca_client_close(s_client);

    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t want_max = (size_t)ORCA_MAX_REC_SECONDS * ORCA_BYTES_PER_SEC + 44;
    if (largest <= ORCA_PSRAM_RESERVE_BYTES + ORCA_MIN_CAP_BYTES) {
        lock_state();
        post_notice_locked("Low PSRAM for recording", true);
        set_composer_locked(ORCA_COMPOSER_IDLE);
        unlock_state();
        return;
    }
    size_t cap = largest - ORCA_PSRAM_RESERVE_BYTES;
    if (cap > want_max) {
        cap = want_max;
    }
    const size_t max_pcm_bytes = cap - 44;

    s_wav_buf = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t raw_bytes = ORCA_READ_FRAMES * ORCA_TDM_SLOTS * sizeof(int16_t);
    int16_t *raw = (int16_t *)heap_caps_malloc(raw_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t *mono = (int16_t *)heap_caps_malloc(ORCA_READ_FRAMES * sizeof(int16_t),
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_wav_buf || !raw || !mono) {
        free(raw);
        free(mono);
        free_wav_buffer();
        lock_state();
        post_notice_locked("Out of memory for recording", true);
        set_composer_locked(ORCA_COMPOSER_IDLE);
        unlock_state();
        return;
    }

    if (audio_session_acquire(AUDIO_OWNER_ORCA) != ESP_OK) {
        free(raw);
        free(mono);
        free_wav_buffer();
        lock_state();
        post_notice_locked("Audio device busy", true);
        set_composer_locked(ORCA_COMPOSER_IDLE);
        unlock_state();
        return;
    }

    float analog_db = ORCA_DEFAULT_MIC_ANALOG_DB;
    float digital_db = ORCA_DEFAULT_MIC_DIG_DB;
    read_vrec_mic_gains(&analog_db, &digital_db);

    esp_err_t ret = session_codec_init();
    if (ret == ESP_OK) {
        ret = session_codec_set_voice_fs(
            ORCA_SAMPLE_RATE, ORCA_BIT_WIDTH, ORCA_TDM_SLOTS,
            ES7210_TDM_ALL_SLOTS_MASK, ES7210_PHYSICAL_FRONT_MIC_MASK);
    }
    if (ret == ESP_OK) {
        (void)session_codec_mute_set(true);
        ret = session_codec_set_in_channel_gain(ES7210_PHYSICAL_FRONT_MIC_MASK, analog_db);
    }
    if (ret == ESP_OK) {
        ret = session_codec_set_adc_digital_gain(ES7210_PHYSICAL_FRONT_MIC_MASK, digital_db);
    }
    if (ret != ESP_OK) {
        (void)session_codec_dev_stop();
        (void)audio_session_release(AUDIO_OWNER_ORCA);
        free(raw);
        free(mono);
        free_wav_buffer();
        lock_state();
        post_notice_locked("Microphone init failed", true);
        set_composer_locked(ORCA_COMPOSER_IDLE);
        unlock_state();
        return;
    }

    s_stop_record_req = false;
    s_cancel_record_req = false;
    atomic_store(&s_recording_active, true);
    atomic_store(&s_elapsed_ms, 0);
    atomic_store(&s_audio_level, 0);
    lock_state();
    set_composer_locked(ORCA_COMPOSER_RECORDING);
    unlock_state();
    log_mem("orca_rec_start");

    for (int i = 0; i < ORCA_SETTLE_READS && !s_stop_record_req && !s_cancel_record_req; ++i) {
        size_t discard = 0;
        (void)session_i2s_read(raw, raw_bytes, &discard, 1000);
    }

    size_t pcm_bytes = 0;
    while (!s_stop_record_req && !s_cancel_record_req &&
           pcm_bytes + (ORCA_READ_FRAMES * 2) <= max_pcm_bytes) {
        size_t bytes_read = 0;
        ret = session_i2s_read(raw, raw_bytes, &bytes_read, 1000);
        if (ret != ESP_OK || bytes_read < raw_bytes) {
            if (s_stop_record_req || s_cancel_record_req) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        for (size_t i = 0; i < ORCA_READ_FRAMES; ++i) {
            const int32_t m1 = raw[i * ORCA_TDM_SLOTS + ORCA_MIC1_SLOT];
            const int32_t m2 = raw[i * ORCA_TDM_SLOTS + ORCA_MIC2_SLOT];
            const int32_t sum = m1 + m2;
            mono[i] = (sum >= -26214 && sum <= 26214)
                          ? (int16_t)sum
                          : soft_limit_norm((float)sum / 32768.0f, 0.80f, 0.98f);
        }
        memcpy(s_wav_buf + 44 + pcm_bytes, mono, ORCA_READ_FRAMES * sizeof(int16_t));
        pcm_bytes += ORCA_READ_FRAMES * sizeof(int16_t);
        atomic_store(&s_audio_level, pcm_to_level(mono, ORCA_READ_FRAMES));
        atomic_store(&s_elapsed_ms, (uint32_t)(((uint64_t)pcm_bytes * 1000ULL) / ORCA_BYTES_PER_SEC));
    }

    (void)session_codec_dev_stop();
    (void)audio_session_release(AUDIO_OWNER_ORCA);
    free(mono);
    free(raw);
    atomic_store(&s_audio_level, 0);
    atomic_store(&s_recording_active, false);

    if (s_cancel_record_req) {
        free_wav_buffer();
        lock_state();
        set_composer_locked(ORCA_COMPOSER_IDLE);
        unlock_state();
        return;
    }
    if (pcm_bytes < ORCA_MIN_REC_BYTES) {
        free_wav_buffer();
        lock_state();
        set_composer_locked(ORCA_COMPOSER_IDLE);
        post_notice_locked("Speak a bit longer", false);
        unlock_state();
        return;
    }

    write_wav_header(s_wav_buf, (uint32_t)pcm_bytes);
    s_wav_len = 44 + pcm_bytes;
    do_transcribe_wav();
}

static void do_send_reply(void)
{
    orca_reply_req_t *req = (orca_reply_req_t *)psram_calloc(1, sizeof(orca_reply_req_t));
    if (!req) {
        return;
    }
    bool is_option = false;
    lock_state();
    is_option = s_send_is_option;
    if (is_option && s_pending_reply != NULL) {
        *req = *s_pending_reply;
    } else if (s_snap != NULL) {
        strlcpy(req->uid, s_draft_uid, sizeof(req->uid));
        strlcpy(req->question_event_id, s_draft_event_id, sizeof(req->question_event_id));
        if (!s_draft_client_ref[0]) {
            generate_client_ref(s_draft_client_ref, sizeof(s_draft_client_ref));
        }
        strlcpy(req->client_ref, s_draft_client_ref, sizeof(req->client_ref));
        strlcpy(req->mode, s_snap->draft_spoken ? "voice" : "text", sizeof(req->mode));
        strlcpy(req->text, s_snap->draft_text, sizeof(req->text));
        req->spoken = s_snap->draft_spoken;
        strlcpy(req->transcription_id, s_snap->transcription_id, sizeof(req->transcription_id));
    }
    s_snap->last_op_was_option = is_option;
    s_snap->error_msg[0] = '\0';
    s_snap->error_is_auth = false;
    s_snap->error_is_wifi = false;
    s_snap->last_http_status = 0;
    set_composer_locked(ORCA_COMPOSER_SENDING);
    unlock_state();

    if (!req->client_ref[0]) {
        generate_client_ref(req->client_ref, sizeof(req->client_ref));
    }

    orca_config_t cfg;
    orca_backend_get_config_ram(&cfg);
    s_abort_op_req = false;
    orca_reply_resp_t resp = {};
    int status = 0;
    char err_msg[ORCA_ERR_MSG_MAX] = {};

    esp_err_t err = orca_client_send_reply(
        s_client, &cfg, req, &s_abort_op_req, &resp, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    lock_state();
    if (err == ESP_OK) {
        /* Mark item as pending optimistically in local cache. */
        if (s_asks && s_snap) {
            for (uint8_t i = 0; i < s_snap->needs_you_len; ++i) {
                if (strcmp(s_asks[i].uid, req->uid) == 0) {
                    s_asks[i].has_pending_reply = true;
                    strlcpy(s_asks[i].pending_preview, req->text,
                            sizeof(s_asks[i].pending_preview));
                    break;
                }
            }
            s_snap->draft_text[0] = '\0';
            s_snap->draft_spoken = false;
            s_snap->transcription_id[0] = '\0';
            s_draft_client_ref[0] = '\0';
            s_snap->reply_sent_ok = true;
            s_snap->reply_sent_rev++;
            s_snap->lists_rev++;
            post_notice_locked("Reply sent - awaiting bot", false);
        }
        set_composer_locked(ORCA_COMPOSER_IDLE);
        s_fast_poll_until_us = esp_timer_get_time() + (int64_t)ORCA_FG_FAST_WINDOW_MS * 1000LL;
        s_next_poll_us = esp_timer_get_time() + 1500LL * 1000LL;
    } else if (s_abort_op_req) {
        set_composer_locked(is_option ? ORCA_COMPOSER_IDLE : ORCA_COMPOSER_REVIEW);
        post_notice_locked("Cancelled", false);
    } else {
        s_snap->last_http_status = status;
        s_snap->error_is_auth = (status == 401 || status == 403);
        strlcpy(s_snap->error_msg, err_msg[0] ? err_msg : "Reply send failed",
                sizeof(s_snap->error_msg));
        set_composer_locked(ORCA_COMPOSER_ERROR_SEND);
    }
    unlock_state();
    free(req);
}

static void do_health_check(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_health_running, &expected, true)) {
        return;
    }
    lock_state();
    if (s_snap) {
        s_snap->health_state = ORCA_HEALTH_CHECKING;
        strlcpy(s_snap->health_summary, "Checking...", sizeof(s_snap->health_summary));
        s_snap->health_detail[0] = '\0';
        s_snap->health_rev++;
    }
    unlock_state();

    orca_client_close(s_client);

    orca_health_t *h = (orca_health_t *)psram_calloc(1, sizeof(orca_health_t));
    if (h) {
        (void)orca_backend_run_health_check(h);
        lock_state();
        if (s_snap) {
            s_snap->health_state = h->ok ? ORCA_HEALTH_OK : ORCA_HEALTH_ERROR;
            strlcpy(s_snap->health_summary, h->summary, sizeof(s_snap->health_summary));
            strlcpy(s_snap->health_detail, h->detail, sizeof(s_snap->health_detail));
            s_snap->health_rev++;
        }
        unlock_state();
        free(h);
    }
    atomic_store(&s_health_running, false);
}

static void orca_worker_task(void *arg)
{
    (void)arg;
    log_mem("orca_worker_start");

    /* Wait briefly for any in-flight background poll to finish before touching sockets. */
    orca_notify_pause_and_wait(2000);

    orca_config_t cfg;
    orca_backend_get_config_ram(&cfg);
    if (!cfg.token[0]) {
        do_import_from_sd(true);
    }
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    s_next_poll_us = 0;
    s_fast_poll_until_us = 0;

    orca_cmd_t cmd;
    while (true) {
        const BaseType_t got = xQueueReceive(s_cmd_queue, &cmd, pdMS_TO_TICKS(500));
        if (got == pdTRUE) {
            switch (cmd.type) {
            case CMD_POLL:
                do_poll(false);
                break;
            case CMD_REFRESH_FORCE:
                do_poll(true);
                s_next_poll_us = esp_timer_get_time() + (int64_t)ORCA_FG_POLL_IDLE_MS * 1000LL;
                break;
            case CMD_LOAD_DETAIL:
                do_load_detail();
                break;
            case CMD_RECORD_START:
                do_record_start();
                break;
            case CMD_RETRY_TRANSCRIBE:
                do_transcribe_wav();
                break;
            case CMD_SEND_REPLY:
                do_send_reply();
                break;
            case CMD_IMPORT_SD:
                do_import_from_sd(false);
                do_poll(true);
                break;
            case CMD_HEALTH_CHECK:
                do_health_check();
                break;
            case CMD_TEST_CHIME:
                (void)audio_session_play_chime();
                break;
            case CMD_EXIT:
                goto done;
            default:
                break;
            }
        } else {
            /* Periodic foreground summary poll while idle/browsing. */
            lock_state();
            const bool busy = (s_snap && s_snap->composer != ORCA_COMPOSER_IDLE);
            const bool has_tok = (s_cfg.token[0] != '\0');
            unlock_state();
            if (!busy && has_tok) {
                const int64_t now_us = esp_timer_get_time();
                if (now_us >= s_next_poll_us) {
                    const uint32_t period_ms = (now_us < s_fast_poll_until_us)
                                                   ? ORCA_FG_POLL_FAST_MS
                                                   : ORCA_FG_POLL_IDLE_MS;
                    s_next_poll_us = now_us + (int64_t)period_ms * 1000LL;
                    do_poll(false);
                }
            }
        }
    }

done:
    orca_client_close(s_client);
    free_wav_buffer();
    s_worker_task = NULL;
    log_mem("orca_worker_exit");
    xEventGroupSetBits(s_events, ORCA_WORKER_DONE_BIT);
    vTaskDelete(NULL);
}

esp_err_t orca_backend_init(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }
    orca_config_t loaded;
    read_config_nvs(&loaded);
    lock_state();
    s_cfg = loaded;
    s_cfg_loaded = true;
    unlock_state();
    mbedtls_platform_zeroize(&loaded, sizeof(loaded));

    ESP_LOGI(TAG, "Orca config initialized: host=%s:%u ip=%s token=%s chime=%d bg=%d excl_xrg=%d",
             s_cfg.host, (unsigned)s_cfg.port, s_cfg.fallback_ip,
             s_cfg.token[0] ? "set" : "missing",
             (int)s_cfg.chime_enabled, (int)s_cfg.bg_poll_enabled, (int)s_cfg.exclude_xrg);
    return ESP_OK;
}

esp_err_t orca_backend_open(void)
{
    if (s_worker_task != NULL) {
        return ESP_OK;
    }
    if (!s_cfg_loaded) {
        (void)orca_backend_init();
    }
    if (!s_cmd_queue) {
        s_cmd_queue = xQueueCreate(16, sizeof(orca_cmd_t));
    }
    if (!s_events) {
        s_events = xEventGroupCreate();
    }
    if (!s_snap) {
        s_snap = (orca_snapshot_t *)psram_calloc(1, sizeof(orca_snapshot_t));
    }
    if (!s_asks) {
        s_asks = (orca_ask_item_t *)psram_calloc(ORCA_MAX_NEEDS_YOU, sizeof(orca_ask_item_t));
    }
    if (!s_inflight) {
        s_inflight = (orca_in_flight_item_t *)psram_calloc(ORCA_MAX_IN_FLIGHT, sizeof(orca_in_flight_item_t));
    }
    if (!s_detail) {
        s_detail = (orca_ask_detail_t *)psram_calloc(1, sizeof(orca_ask_detail_t));
    }
    if (!s_pending_reply) {
        s_pending_reply = (orca_reply_req_t *)psram_calloc(1, sizeof(orca_reply_req_t));
    }
    if (!s_client) {
        s_client = orca_client_create();
    }
    if (!s_cmd_queue || !s_events || !s_snap || !s_asks || !s_inflight ||
            !s_detail || !s_pending_reply || !s_client) {
        return ESP_ERR_NO_MEM;
    }

    xEventGroupClearBits(s_events, ORCA_WORKER_DONE_BIT);
    s_stop_record_req = false;
    s_cancel_record_req = false;
    s_abort_op_req = false;

    lock_state();
    memset(s_snap, 0, sizeof(*s_snap));
    publish_config_locked();
    s_snap->loading_feed = (s_cfg.token[0] != '\0');
    unlock_state();

    /* Immediately start Wi-Fi (+ Tailscale) on Orca open before spawning orca_wrk. */
    (void)net_session_acquire(
        NET_CLIENT_ORCA, s_cfg.auto_ts ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI);

    atomic_store(&s_orca_active, true);
    if (xTaskCreatePinnedToCore(
            orca_worker_task, "orca_wrk", ORCA_WORKER_STACK_BYTES,
            NULL, ORCA_WORKER_PRIO, &s_worker_task, PRO_CPU_NUM) != pdPASS) {
        s_worker_task = NULL;
        atomic_store(&s_orca_active, false);
        (void)net_session_release(NET_CLIENT_ORCA, NET_SESSION_DEFAULT_LINGER_MS);
        return ESP_ERR_NO_MEM;
    }

    enqueue_cmd(CMD_REFRESH_FORCE);
    return ESP_OK;
}

esp_err_t orca_backend_resume(void)
{
    if (!s_snap || !s_cmd_queue || !s_events) {
        return orca_backend_open();
    }
    if (!s_client) {
        s_client = orca_client_create();
        if (!s_client) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* Immediately re-acquire lease (cancels 25 s linger if still warm). */
    (void)net_session_acquire(
        NET_CLIENT_ORCA, s_cfg.auto_ts ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI);
    atomic_store(&s_orca_active, true);

    if (s_worker_task == NULL) {
        xEventGroupClearBits(s_events, ORCA_WORKER_DONE_BIT);
        s_stop_record_req = false;
        s_cancel_record_req = false;
        s_abort_op_req = false;
        if (xTaskCreatePinnedToCore(
                orca_worker_task, "orca_wrk", ORCA_WORKER_STACK_BYTES,
                NULL, ORCA_WORKER_PRIO, &s_worker_task, PRO_CPU_NUM) != pdPASS) {
            s_worker_task = NULL;
            atomic_store(&s_orca_active, false);
            return ESP_ERR_NO_MEM;
        }
    }
    enqueue_cmd(CMD_REFRESH_FORCE);
    return ESP_OK;
}

void orca_backend_pause(void)
{
    if (atomic_load(&s_recording_active)) {
        s_cancel_record_req = true;
        for (int i = 0; i < 50 && audio_session_get_owner() == AUDIO_OWNER_ORCA; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    /* Stop orca_wrk on Home swipe to free 10 KB internal SRAM and stop 5 s bg polling,
     * while preserving PSRAM snapshot/asks/inflight/detail for instant resume. */
    if (s_worker_task != NULL) {
        s_abort_op_req = true;
        orca_cmd_t exit_cmd = { .type = CMD_EXIT };
        (void)xQueueSend(s_cmd_queue, &exit_cmd, pdMS_TO_TICKS(100));
        (void)xEventGroupWaitBits(s_events, ORCA_WORKER_DONE_BIT, pdTRUE, pdFALSE,
                                  pdMS_TO_TICKS(2000));
    }
    atomic_store(&s_orca_active, false);
    (void)net_session_release(NET_CLIENT_ORCA, NET_SESSION_DEFAULT_LINGER_MS);
}

void orca_backend_close(void)
{
    if (s_worker_task != NULL) {
        s_cancel_record_req = true;
        s_abort_op_req = true;
        orca_cmd_t exit_cmd = { .type = CMD_EXIT };
        (void)xQueueSend(s_cmd_queue, &exit_cmd, pdMS_TO_TICKS(100));
        (void)xEventGroupWaitBits(s_events, ORCA_WORKER_DONE_BIT, pdTRUE, pdFALSE,
                                  pdMS_TO_TICKS(4000));
    }
    atomic_store(&s_orca_active, false);
    (void)net_session_release(NET_CLIENT_ORCA, NET_SESSION_DEFAULT_LINGER_MS);
    orca_client_destroy(s_client);
    s_client = NULL;
    free_wav_buffer();
    lock_state();
    free(s_asks);
    s_asks = NULL;
    free(s_inflight);
    s_inflight = NULL;
    free(s_detail);
    s_detail = NULL;
    free(s_pending_reply);
    s_pending_reply = NULL;
    free(s_snap);
    s_snap = NULL;
    unlock_state();
    log_mem("orca_closed");
}

bool orca_backend_is_active(void)
{
    return atomic_load(&s_orca_active);
}

void orca_backend_get_config_ram(orca_config_t *out_cfg)
{
    if (!out_cfg) {
        return;
    }
    if (s_mutex) {
        lock_state();
        *out_cfg = s_cfg;
        unlock_state();
    } else {
        load_config_defaults(out_cfg);
    }
}

void orca_backend_get_snapshot(orca_snapshot_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    lock_state();
    if (s_snap) {
        *out = *s_snap;
    }
    unlock_state();
    out->elapsed_ms = (uint32_t)atomic_load(&s_elapsed_ms);
    out->audio_level = (uint8_t)atomic_load(&s_audio_level);
    out->progress_pct = (uint8_t)atomic_load(&s_progress_pct);
    out->progress_stage = (orca_stt_stage_t)atomic_load(&s_progress_stage);
}

size_t orca_backend_get_needs_you(orca_ask_item_t *out, size_t max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    lock_state();
    size_t n = 0;
    if (s_asks && s_snap) {
        n = s_snap->needs_you_len;
        if (n > max_items) {
            n = max_items;
        }
        memcpy(out, s_asks, n * sizeof(orca_ask_item_t));
    }
    unlock_state();
    return n;
}

size_t orca_backend_get_in_flight(orca_in_flight_item_t *out, size_t max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    lock_state();
    size_t n = 0;
    if (s_inflight && s_snap) {
        n = s_snap->in_flight_len;
        if (n > max_items) {
            n = max_items;
        }
        memcpy(out, s_inflight, n * sizeof(orca_in_flight_item_t));
    }
    unlock_state();
    return n;
}

bool orca_backend_get_detail(orca_ask_detail_t *out)
{
    if (!out) {
        return false;
    }
    lock_state();
    const bool ok = (s_detail && s_snap && s_snap->detail_loaded);
    if (ok) {
        *out = *s_detail;
    }
    unlock_state();
    return ok;
}

void orca_backend_refresh_now(void)
{
    enqueue_cmd(CMD_REFRESH_FORCE);
}

void orca_backend_load_detail(const char *uid)
{
    if (!uid || !uid[0]) {
        return;
    }
    lock_state();
    strlcpy(s_pending_detail_uid, uid, sizeof(s_pending_detail_uid));
    unlock_state();
    enqueue_cmd(CMD_LOAD_DETAIL);
}

void orca_backend_clear_detail(void)
{
    lock_state();
    s_pending_detail_uid[0] = '\0';
    if (s_snap) {
        s_snap->detail_loading = false;
        s_snap->detail_loaded = false;
        s_snap->detail_uid[0] = '\0';
        s_snap->detail_rev++;
    }
    unlock_state();
}

void orca_backend_record_start(const char *uid, const char *event_id)
{
    lock_state();
    strlcpy(s_draft_uid, uid ? uid : "", sizeof(s_draft_uid));
    strlcpy(s_draft_event_id, event_id ? event_id : "", sizeof(s_draft_event_id));
    unlock_state();
    enqueue_cmd(CMD_RECORD_START);
}

void orca_backend_record_stop(void)
{
    s_stop_record_req = true;
}

void orca_backend_record_cancel(void)
{
    s_cancel_record_req = true;
}

void orca_backend_cancel_op(void)
{
    s_abort_op_req = true;
}

void orca_backend_retry_transcribe(void)
{
    enqueue_cmd(CMD_RETRY_TRANSCRIBE);
}

void orca_backend_update_draft(const char *uid, const char *event_id, const char *text, bool mark_spoken)
{
    lock_state();
    if (uid && uid[0]) {
        strlcpy(s_draft_uid, uid, sizeof(s_draft_uid));
    }
    if (event_id) {
        strlcpy(s_draft_event_id, event_id, sizeof(s_draft_event_id));
    }
    if (s_snap) {
        strlcpy(s_snap->draft_text, text ? text : "", sizeof(s_snap->draft_text));
        if (!mark_spoken) {
            s_snap->draft_spoken = false;
            s_snap->transcription_id[0] = '\0';
        }
        if (s_snap->draft_text[0]) {
            generate_client_ref(s_draft_client_ref, sizeof(s_draft_client_ref));
            set_composer_locked(ORCA_COMPOSER_REVIEW);
        } else {
            set_composer_locked(ORCA_COMPOSER_IDLE);
        }
    }
    unlock_state();
}

void orca_backend_discard_draft(void)
{
    free_wav_buffer();
    lock_state();
    if (s_snap) {
        s_snap->draft_text[0] = '\0';
        s_snap->draft_spoken = false;
        s_snap->transcription_id[0] = '\0';
        s_snap->error_msg[0] = '\0';
        s_snap->error_is_auth = false;
        s_snap->error_is_wifi = false;
        s_snap->last_http_status = 0;
        s_draft_client_ref[0] = '\0';
        set_composer_locked(ORCA_COMPOSER_IDLE);
    }
    unlock_state();
}

void orca_backend_back_to_review(void)
{
    lock_state();
    if (s_snap) {
        set_composer_locked(s_snap->last_op_was_option ? ORCA_COMPOSER_IDLE : ORCA_COMPOSER_REVIEW);
    }
    unlock_state();
}

void orca_backend_send_draft_reply(void)
{
    lock_state();
    s_send_is_option = false;
    unlock_state();
    enqueue_cmd(CMD_SEND_REPLY);
}

void orca_backend_send_option_reply(const orca_reply_req_t *req)
{
    if (!req || !req->uid[0]) {
        return;
    }
    lock_state();
    if (s_pending_reply) {
        *s_pending_reply = *req;
        if (!s_pending_reply->client_ref[0]) {
            generate_client_ref(s_pending_reply->client_ref, sizeof(s_pending_reply->client_ref));
        }
    }
    s_send_is_option = true;
    unlock_state();
    enqueue_cmd(CMD_SEND_REPLY);
}

void orca_backend_import_sd(void)
{
    enqueue_cmd(CMD_IMPORT_SD);
}

void orca_backend_request_health_check(void)
{
    enqueue_cmd(CMD_HEALTH_CHECK);
}

void orca_backend_test_chime(void)
{
    enqueue_cmd(CMD_TEST_CHIME);
}

esp_err_t orca_backend_save_token(const char *token)
{
    orca_config_t updated;
    orca_backend_get_config_ram(&updated);
    if (token) {
        strlcpy(updated.token, token, sizeof(updated.token));
        sanitize_token_inplace(updated.token);
    } else {
        updated.token[0] = '\0';
    }
    esp_err_t err = persist_config_nvs(&updated);
    if (err == ESP_OK) {
        lock_state();
        s_cfg = updated;
        publish_config_locked();
        post_notice_locked(s_cfg.token[0] ? "Orca token saved" : "Orca token cleared", false);
        unlock_state();
        s_last_rev = -1;
        orca_notify_reset_dedup();
        if (s_worker_task && s_cfg.token[0]) {
            enqueue_cmd(CMD_REFRESH_FORCE);
        }
    }
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    return err;
}

esp_err_t orca_backend_clear_token(void)
{
    return orca_backend_save_token("");
}

esp_err_t orca_backend_get_token_status(bool *out_set, size_t *out_len)
{
    if (!out_set || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_set = false;
    *out_len = 0;
    orca_config_t cfg;
    read_config_nvs(&cfg);
    const size_t len = strlen(cfg.token);
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    *out_set = (len > 0);
    *out_len = len;
    return ESP_OK;
}

esp_err_t orca_backend_set_token_only(const char *raw_token, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!raw_token) {
        return ESP_ERR_INVALID_ARG;
    }
    char cleaned[ORCA_TOKEN_MAX];
    const size_t raw_len = strlen(raw_token);
    if (raw_len >= sizeof(cleaned)) {
        return ESP_ERR_INVALID_SIZE;
    }
    strlcpy(cleaned, raw_token, sizeof(cleaned));
    sanitize_token_inplace(cleaned);
    if (!cleaned[0]) {
        mbedtls_platform_zeroize(cleaned, sizeof(cleaned));
        return ESP_ERR_INVALID_ARG;
    }
    const size_t tok_len = strlen(cleaned);
    esp_err_t err = orca_backend_save_token(cleaned);
    mbedtls_platform_zeroize(cleaned, sizeof(cleaned));
    if (err == ESP_OK && out_len) {
        *out_len = tok_len;
    }
    return err;
}

esp_err_t orca_backend_save_server(const char *host, uint16_t port, const char *fallback_ip)
{
    orca_config_t updated;
    orca_backend_get_config_ram(&updated);
    if (host && host[0]) {
        strlcpy(updated.host, host, sizeof(updated.host));
        trim_inplace(updated.host);
    }
    if (port > 0) {
        updated.port = port;
    }
    if (fallback_ip && fallback_ip[0]) {
        strlcpy(updated.fallback_ip, fallback_ip, sizeof(updated.fallback_ip));
        trim_inplace(updated.fallback_ip);
    }
    esp_err_t err = persist_config_nvs(&updated);
    if (err == ESP_OK) {
        lock_state();
        s_cfg = updated;
        publish_config_locked();
        post_notice_locked("Bridge settings saved", false);
        unlock_state();
        s_last_rev = -1;
        orca_notify_reset_dedup();
    }
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    return err;
}

esp_err_t orca_backend_set_flags(bool auto_ts, bool chime, bool bg_poll, bool exclude_xrg)
{
    orca_config_t updated;
    orca_backend_get_config_ram(&updated);
    const bool excl_changed = (updated.exclude_xrg != exclude_xrg);
    updated.auto_ts = auto_ts;
    updated.chime_enabled = chime;
    updated.bg_poll_enabled = bg_poll;
    updated.exclude_xrg = exclude_xrg;
    esp_err_t err = persist_config_nvs(&updated);
    if (err == ESP_OK) {
        lock_state();
        s_cfg = updated;
        publish_config_locked();
        unlock_state();
        /* Sync bg_poll toggle with power_service bg_sync mode (preserving BATTERY_5M if enabled). */
        const orca_bg_mode_t cur_bg = power_service_get_bg_mode();
        if (!bg_poll && cur_bg != ORCA_BG_OFF) {
            (void)power_service_set_bg_mode(ORCA_BG_OFF);
        } else if (bg_poll && cur_bg == ORCA_BG_OFF) {
            (void)power_service_set_bg_mode(ORCA_BG_USB_ONLY);
        }
        if (excl_changed) {
            s_last_rev = -1;
            if (s_worker_task) {
                enqueue_cmd(CMD_REFRESH_FORCE);
            }
        }
    }
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    return err;
}

void orca_backend_get_effective_server(
    char *host, size_t host_size, uint16_t *port, char *fallback_ip, size_t ip_size)
{
    orca_config_t cfg;
    read_config_nvs(&cfg);
    if (host && host_size > 0) {
        strlcpy(host, cfg.host, host_size);
    }
    if (port) {
        *port = cfg.port;
    }
    if (fallback_ip && ip_size > 0) {
        strlcpy(fallback_ip, cfg.fallback_ip, ip_size);
    }
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
}

esp_err_t orca_backend_run_health_check(orca_health_t *out)
{
    orca_config_t cfg;
    read_config_nvs(&cfg);
    esp_err_t err = orca_client_check_health(&cfg, &s_abort_op_req, out);
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    return err;
}

/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "jot_backend.h"

#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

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
#include "jot_ts_bridge.h"
#include "mbedtls/platform_util.h"
#include "net_session.h"
#include "nvs.h"
#include "power_service.h"
#include "storage_service.h"

static const char *TAG = "jot_backend";
static const char *MEM_TAG = "jot_mem";

#define JOT_NVS_NAMESPACE         "jot"
#define JOT_NVS_KEY_TOKEN         "token"
#define JOT_NVS_KEY_HOST          "host"
#define JOT_NVS_KEY_IP            "ip"
#define JOT_NVS_KEY_PORT          "port"
#define JOT_NVS_KEY_DEVICE_ID     "dev_id"
#define JOT_NVS_KEY_AUTO_TS       "auto_ts"

/* Separate NVS namespace so history writes never touch the stored Jot token. */
#define JOT_HIST_NVS_NAMESPACE    "jot_hist"
#define JOT_HIST_NVS_KEY_META     "meta"
#define JOT_HIST_VERSION          1
#define JOT_MIN_VALID_UNIX_S      1700000000LL

#define JOT_DEFAULT_HOST          "bradsmint-desktop.tailec0914.ts.net"
#define JOT_DEFAULT_IP            "100.92.148.41"
#define JOT_DEFAULT_PORT          8446
#define JOT_DEFAULT_DEVICE_ID     "wavo01"

#define JOT_SD_CFG_PATH           STORAGE_SERVICE_MOUNT_POINT "/jot.cfg"
#define JOT_SD_TOKEN_PATH         STORAGE_SERVICE_MOUNT_POINT "/jot_token.txt"

#define JOT_SAMPLE_RATE           16000
#define JOT_BIT_WIDTH             16
#define JOT_TDM_SLOTS             4
#define JOT_MIC1_SLOT             0
#define JOT_MIC2_SLOT             2
#define JOT_READ_FRAMES           256
#define JOT_SETTLE_READS          6
#define JOT_BYTES_PER_SEC         (JOT_SAMPLE_RATE * 2)
#define JOT_MAX_REC_SECONDS       90
#define JOT_MIN_REC_BYTES         9600      /* 300 ms */
#define JOT_MIN_CAP_BYTES         (10 * JOT_BYTES_PER_SEC + 44)
#define JOT_PSRAM_RESERVE_BYTES   (1536 * 1024)
#define JOT_DEFAULT_MIC_ANALOG_DB 36.0f
#define JOT_DEFAULT_MIC_DIG_DB    6.0f

#define JOT_WORKER_STACK_BYTES    10240
#define JOT_WORKER_PRIO           4
#define JOT_WORKER_DONE_BIT       BIT0

typedef enum {
    CMD_AUTO_INIT = 1,
    CMD_RECORD_START,
    CMD_RETRY_TRANSCRIBE,
    CMD_SEND_CAPTURE,
    CMD_REFRESH_NOTE,
    CMD_UNDO_OUTCOME,
    CMD_KEEP_NOTE,
    CMD_IMPORT_SD,
    CMD_HEALTH_CHECK,
    CMD_HIST_REFRESH,
    CMD_HIST_UNDO,
    CMD_HIST_KEEP,
    CMD_BOT_POLL_STATE,
    CMD_BOT_FETCH_CHAT,
    CMD_BOT_RECORD_START,
    CMD_BOT_RETRY_TRANSCRIBE,
    CMD_BOT_SEND_MESSAGE,
    CMD_BOT_CLOSE,
    CMD_LISTS_FETCH,
    CMD_LISTS_FETCH_DETAIL,
    CMD_LISTS_PATCH_ENTRY,
    CMD_EXIT,
} jot_cmd_type_t;

typedef struct {
    jot_cmd_type_t type;
    uint8_t index;
    uint32_t seq;
} jot_cmd_t;

typedef struct {
    uint16_t version;
    uint16_t count;
    uint16_t head;
    uint16_t reserved;
    uint32_t next_seq;
} jot_hist_meta_t;

static SemaphoreHandle_t s_mutex = NULL;
static QueueHandle_t s_cmd_queue = NULL;
static EventGroupHandle_t s_events = NULL;
static TaskHandle_t s_worker_task = NULL;
static jot_client_t *s_client = NULL;

static jot_config_t s_cfg;
static jot_snapshot_t *s_snap = NULL;
static jot_history_entry_t *s_history = NULL;
static jot_hist_meta_t s_hist_meta = { .version = JOT_HIST_VERSION, .next_seq = 1 };
static uint32_t s_current_note_seq = 0;
static uint8_t *s_wav_buf = NULL;
static size_t s_wav_len = 0;
static char s_client_ref[JOT_CLIENT_REF_MAX];

static volatile bool s_stop_record_req = false;
static volatile bool s_cancel_record_req = false;
static volatile bool s_abort_op_req = false;
static atomic_uint s_elapsed_ms = 0;
static atomic_uint s_audio_level = 0;
static atomic_uint s_progress_pct = 0;
static atomic_int s_progress_stage = JOT_PROGRESS_CONNECTING;
static atomic_bool s_health_running = false;
static atomic_bool s_jot_active = false;

static jot_bot_snapshot_t *s_bot_snap = NULL;
static jot_bot_message_t *s_bot_msgs = NULL;
static size_t s_bot_msg_count = 0;
static char s_bot_oldest_at[JOT_BOT_AT_MAX];
static int s_bot_prev_unread = -1;
static int s_bot_prev_open_turns = 0;
static atomic_bool s_bot_poll_queued = false;
static atomic_bool s_bot_rec_active = false;
static char s_bot_opt_reply_to[JOT_ID_MAX];
static char s_bot_opt_body[JOT_BOT_OPT_MAX];
static char s_bot_send_draft_reply_to[JOT_ID_MAX];

#define JOT_LIST_PATCH_Q_MAX 24

typedef struct {
    char list_id[JOT_ID_MAX];
    char entry_id[JOT_ID_MAX];
    bool target_done;
    bool prev_done;
} jot_list_patch_op_t;

static jot_lists_snapshot_t *s_lists_snap = NULL;
static jot_list_summary_t *s_lists = NULL;
static size_t s_list_count = 0;
static jot_list_entry_t *s_list_entries = NULL;
static size_t s_list_entry_count = 0;
static jot_list_patch_op_t *s_list_patch_q = NULL;
static size_t s_list_patch_head = 0;
static size_t s_list_patch_count = 0;
static char s_list_detail_req_id[JOT_ID_MAX];

static void log_mem(const char *phase)
{
    ESP_LOGI(MEM_TAG, "[%s] free_int=%u B min_int=%u B free_psram=%u B",
             phase,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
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
    const uint32_t sample_rate = JOT_SAMPLE_RATE;
    const uint16_t channels = 1;
    const uint16_t bits = JOT_BIT_WIDTH;
    const uint32_t byte_rate = sample_rate * channels * (bits / 8);
    const uint16_t block_align = channels * (bits / 8);

    memcpy(hdr + 0, "RIFF", 4);
    write_le32(hdr + 4, 36 + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    write_le32(hdr + 16, 16);
    write_le16(hdr + 20, 1);
    write_le16(hdr + 22, channels);
    write_le32(hdr + 24, sample_rate);
    write_le32(hdr + 28, byte_rate);
    write_le16(hdr + 32, block_align);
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
    strlcpy(s_snap->device_id, s_cfg.device_id, sizeof(s_snap->device_id));
    s_snap->auto_ts = s_cfg.auto_ts;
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

static void set_state_locked(jot_state_t st)
{
    if (!s_snap) {
        return;
    }
    s_snap->state = st;
    s_snap->state_rev++;
}

static bool ensure_bot_alloc_locked(void)
{
    if (!s_bot_snap) {
        s_bot_snap = (jot_bot_snapshot_t *)heap_caps_calloc(
            1, sizeof(jot_bot_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_bot_snap) {
            s_bot_snap = (jot_bot_snapshot_t *)calloc(1, sizeof(jot_bot_snapshot_t));
        }
    }
    if (!s_bot_msgs) {
        s_bot_msgs = (jot_bot_message_t *)heap_caps_calloc(
            JOT_BOT_MAX_MSGS, sizeof(jot_bot_message_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_bot_msgs) {
            s_bot_msgs = (jot_bot_message_t *)calloc(JOT_BOT_MAX_MSGS, sizeof(jot_bot_message_t));
        }
    }
    return s_bot_snap != NULL && s_bot_msgs != NULL;
}

static void set_bot_composer_locked(jot_bot_ui_state_t st)
{
    if (!s_bot_snap) {
        return;
    }
    s_bot_snap->composer = st;
    s_bot_snap->composer_rev++;
}

static bool is_all_digits(const char *s)
{
    if (!s || !s[0]) {
        return false;
    }
    for (const char *p = s; *p; ++p) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
    }
    return true;
}

static int compare_bot_at(const char *a, const char *b)
{
    const bool a_empty = (!a || !a[0]);
    const bool b_empty = (!b || !b[0]);
    if (a_empty && b_empty) {
        return 0;
    }
    if (a_empty) {
        return 1;
    }
    if (b_empty) {
        return -1;
    }
    if (is_all_digits(a) && is_all_digits(b)) {
        const size_t la = strlen(a);
        const size_t lb = strlen(b);
        if (la != lb) {
            return (la < lb) ? -1 : 1;
        }
    }
    return strcmp(a, b);
}

static void sort_bot_messages_locked(void)
{
    if (!s_bot_msgs || s_bot_msg_count < 2) {
        return;
    }
    /* Insertion sort (<=60 items) preserving relative order on equal timestamps. */
    jot_bot_message_t *tmp = (jot_bot_message_t *)heap_caps_malloc(
        sizeof(jot_bot_message_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) {
        tmp = (jot_bot_message_t *)malloc(sizeof(jot_bot_message_t));
    }
    if (!tmp) {
        return;
    }
    for (size_t i = 1; i < s_bot_msg_count; ++i) {
        *tmp = s_bot_msgs[i];
        size_t j = i;
        while (j > 0 && compare_bot_at(s_bot_msgs[j - 1].at, tmp->at) > 0) {
            s_bot_msgs[j] = s_bot_msgs[j - 1];
            --j;
        }
        s_bot_msgs[j] = *tmp;
    }
    free(tmp);
}

static void publish_bot_state_locked(const jot_bot_state_t *st)
{
    if (!st) {
        return;
    }
    if (s_bot_snap) {
        if (!s_bot_snap->has_state || memcmp(&s_bot_snap->state, st, sizeof(*st)) != 0) {
            s_bot_snap->state = *st;
            s_bot_snap->has_state = true;
            s_bot_snap->state_rev++;
        }
    }
    if (s_snap) {
        s_snap->bot_state_valid = true;
        s_snap->bot_unread = st->unread;
        s_snap->bot_needs = st->needs;
        s_snap->bot_open_turns = st->open_turns;
    }
}

static bool merge_bot_messages_locked(
    const jot_bot_message_t *incoming,
    size_t count,
    bool is_older_page,
    bool *out_added_bot_reply)
{
    if (out_added_bot_reply) {
        *out_added_bot_reply = false;
    }
    if (!s_bot_msgs || !incoming || count == 0) {
        return false;
    }
    bool changed = false;
    for (size_t k = 0; k < count; ++k) {
        const jot_bot_message_t *m = &incoming[k];
        if (!m->id[0]) {
            continue;
        }
        int existing = -1;
        for (size_t i = 0; i < s_bot_msg_count; ++i) {
            if (strcmp(s_bot_msgs[i].id, m->id) == 0) {
                existing = (int)i;
                break;
            }
        }
        if (existing >= 0) {
            if (memcmp(&s_bot_msgs[existing], m, sizeof(*m)) != 0) {
                s_bot_msgs[existing] = *m;
                changed = true;
            }
        } else {
            if (s_bot_msg_count >= JOT_BOT_MAX_MSGS) {
                if (is_older_page) {
                    continue;
                }
                /* Evict oldest item to make room for newer messages. */
                memmove(&s_bot_msgs[0], &s_bot_msgs[1],
                        (JOT_BOT_MAX_MSGS - 1) * sizeof(jot_bot_message_t));
                s_bot_msg_count = JOT_BOT_MAX_MSGS - 1;
            }
            s_bot_msgs[s_bot_msg_count++] = *m;
            changed = true;
            if (!m->mine && out_added_bot_reply) {
                *out_added_bot_reply = true;
            }
        }
    }
    if (changed) {
        sort_bot_messages_locked();
        if (s_bot_snap) {
            s_bot_snap->msg_count = (uint16_t)s_bot_msg_count;
            s_bot_snap->msgs_rev++;
        }
    }
    return changed;
}

static void free_wav_buffer(void)
{
    free(s_wav_buf);
    s_wav_buf = NULL;
    s_wav_len = 0;
}

static void copy_snippet_utf8(const char *src, char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    while (*src && isspace((unsigned char)*src)) {
        ++src;
    }
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) {
        --len;
    }
    if (len >= dst_size) {
        len = dst_size - 1;
        /* Avoid cutting a multi-byte UTF-8 sequence mid-character. */
        while (len > 0 && ((unsigned char)src[len] & 0xC0u) == 0x80u) {
            --len;
        }
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void clear_transient_outcome_flags(jot_note_result_t *note)
{
    if (!note) {
        return;
    }
    for (uint8_t i = 0; i < note->outcome_count && i < JOT_MAX_OUTCOMES; ++i) {
        note->outcomes[i].undo_pending = false;
    }
}

static bool ensure_history_alloc(void)
{
    if (s_history != NULL) {
        return true;
    }
    s_history = (jot_history_entry_t *)heap_caps_calloc(
        JOT_HISTORY_MAX, sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_history) {
        s_history = (jot_history_entry_t *)calloc(JOT_HISTORY_MAX, sizeof(jot_history_entry_t));
    }
    return s_history != NULL;
}

static int find_history_slot_locked(uint32_t seq)
{
    if (!s_history || seq == 0) {
        return -1;
    }
    for (uint16_t i = 0; i < s_hist_meta.count && i < JOT_HISTORY_MAX; ++i) {
        if (s_history[i].seq == seq) {
            return (int)i;
        }
    }
    return -1;
}

static int find_history_slot_by_note_id_locked(const char *note_id)
{
    if (!s_history || !note_id || !note_id[0]) {
        return -1;
    }
    int best_slot = -1;
    uint32_t best_seq = 0;
    for (uint16_t i = 0; i < s_hist_meta.count && i < JOT_HISTORY_MAX; ++i) {
        if (strcmp(s_history[i].note.note_id, note_id) == 0 && s_history[i].seq >= best_seq) {
            best_seq = s_history[i].seq;
            best_slot = (int)i;
        }
    }
    return best_slot;
}

static esp_err_t persist_history_slot(uint16_t slot, const jot_history_entry_t *entry, const jot_hist_meta_t *meta)
{
    if (!entry || !meta || slot >= JOT_HISTORY_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    jot_history_entry_t *clean = (jot_history_entry_t *)heap_caps_malloc(
        sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!clean) {
        clean = (jot_history_entry_t *)malloc(sizeof(jot_history_entry_t));
    }
    if (!clean) {
        return ESP_ERR_NO_MEM;
    }
    *clean = *entry;
    clear_transient_outcome_flags(&clean->note);

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(JOT_HIST_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        char key[8];
        snprintf(key, sizeof(key), "e%u", (unsigned)slot);
        err = nvs_set_blob(h, key, clean, sizeof(*clean));
        if (err == ESP_OK) {
            err = nvs_set_blob(h, JOT_HIST_NVS_KEY_META, meta, sizeof(*meta));
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    free(clean);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed persisting history slot %u: %s", (unsigned)slot, esp_err_to_name(err));
    }
    return err;
}

static void load_history_from_nvs(void)
{
    if (!ensure_history_alloc()) {
        ESP_LOGW(TAG, "Failed to allocate Jot history buffer");
        return;
    }

    jot_hist_meta_t meta = { .version = JOT_HIST_VERSION, .next_seq = 1 };
    jot_history_entry_t *tmp = (jot_history_entry_t *)heap_caps_calloc(
        JOT_HISTORY_MAX, sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) {
        tmp = (jot_history_entry_t *)calloc(JOT_HISTORY_MAX, sizeof(jot_history_entry_t));
    }
    if (!tmp) {
        return;
    }

    nvs_handle_t h = 0;
    if (nvs_open(JOT_HIST_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t meta_sz = sizeof(meta);
        if (nvs_get_blob(h, JOT_HIST_NVS_KEY_META, &meta, &meta_sz) != ESP_OK ||
                meta_sz != sizeof(meta) ||
                meta.version != JOT_HIST_VERSION ||
                meta.count > JOT_HISTORY_MAX ||
                meta.head >= JOT_HISTORY_MAX) {
            memset(&meta, 0, sizeof(meta));
            meta.version = JOT_HIST_VERSION;
            meta.next_seq = 1;
        } else {
            uint32_t max_seq = 0;
            for (uint16_t i = 0; i < meta.count; ++i) {
                char key[8];
                snprintf(key, sizeof(key), "e%u", (unsigned)i);
                size_t esz = sizeof(jot_history_entry_t);
                if (nvs_get_blob(h, key, &tmp[i], &esz) == ESP_OK && esz == sizeof(jot_history_entry_t)) {
                    tmp[i].snippet[JOT_HISTORY_SNIPPET_MAX - 1] = '\0';
                    tmp[i].note.note_id[JOT_ID_MAX - 1] = '\0';
                    tmp[i].note.status[sizeof(tmp[i].note.status) - 1] = '\0';
                    if (tmp[i].note.outcome_count > JOT_MAX_OUTCOMES) {
                        tmp[i].note.outcome_count = JOT_MAX_OUTCOMES;
                    }
                    clear_transient_outcome_flags(&tmp[i].note);
                    if (tmp[i].seq > max_seq) {
                        max_seq = tmp[i].seq;
                    }
                } else {
                    memset(&tmp[i], 0, sizeof(tmp[i]));
                }
            }
            if (meta.next_seq <= max_seq) {
                meta.next_seq = max_seq + 1;
            }
        }
        nvs_close(h);
    }

    lock_state();
    memcpy(s_history, tmp, JOT_HISTORY_MAX * sizeof(jot_history_entry_t));
    s_hist_meta = meta;
    if (s_snap) {
        s_snap->history_count = (uint8_t)s_hist_meta.count;
        s_snap->history_rev++;
    }
    unlock_state();
    free(tmp);

    ESP_LOGI(TAG, "History loaded: %u notes", (unsigned)meta.count);
}

static uint32_t record_history_entry(const char *text, const jot_note_result_t *note)
{
    if (!note || !ensure_history_alloc()) {
        return 0;
    }

    jot_history_entry_t *entry = (jot_history_entry_t *)heap_caps_calloc(
        1, sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!entry) {
        entry = (jot_history_entry_t *)calloc(1, sizeof(jot_history_entry_t));
    }
    if (!entry) {
        return 0;
    }

    time_t now = time(NULL);
    entry->created_unix_s = (now > JOT_MIN_VALID_UNIX_S) ? (int64_t)now : 0;
    entry->uptime_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
    copy_snippet_utf8(text, entry->snippet, sizeof(entry->snippet));
    entry->note = *note;
    clear_transient_outcome_flags(&entry->note);

    uint16_t slot = 0;
    jot_hist_meta_t meta_copy;
    lock_state();
    const uint32_t seq = s_hist_meta.next_seq ? s_hist_meta.next_seq : 1;
    entry->seq = seq;
    s_hist_meta.next_seq = seq + 1;
    if (s_hist_meta.count < JOT_HISTORY_MAX) {
        slot = s_hist_meta.count++;
    } else {
        slot = s_hist_meta.head;
        s_hist_meta.head = (uint16_t)((s_hist_meta.head + 1) % JOT_HISTORY_MAX);
    }
    s_history[slot] = *entry;
    meta_copy = s_hist_meta;
    if (s_snap) {
        s_snap->history_count = (uint8_t)s_hist_meta.count;
        s_snap->history_rev++;
    }
    unlock_state();

    (void)persist_history_slot(slot, entry, &meta_copy);
    free(entry);
    return seq;
}

static void load_config_defaults(jot_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    strlcpy(cfg->host, JOT_DEFAULT_HOST, sizeof(cfg->host));
    strlcpy(cfg->fallback_ip, JOT_DEFAULT_IP, sizeof(cfg->fallback_ip));
    cfg->port = JOT_DEFAULT_PORT;
    strlcpy(cfg->device_id, JOT_DEFAULT_DEVICE_ID, sizeof(cfg->device_id));
    cfg->auto_ts = true;
}

static void read_config_nvs_into(jot_config_t *loaded)
{
    load_config_defaults(loaded);
    nvs_handle_t h = 0;
    if (nvs_open(JOT_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(loaded->token);
        if (nvs_get_str(h, JOT_NVS_KEY_TOKEN, loaded->token, &len) != ESP_OK) {
            loaded->token[0] = '\0';
        }
        len = sizeof(loaded->host);
        if (nvs_get_str(h, JOT_NVS_KEY_HOST, loaded->host, &len) != ESP_OK || !loaded->host[0]) {
            strlcpy(loaded->host, JOT_DEFAULT_HOST, sizeof(loaded->host));
        }
        len = sizeof(loaded->fallback_ip);
        if (nvs_get_str(h, JOT_NVS_KEY_IP, loaded->fallback_ip, &len) != ESP_OK || !loaded->fallback_ip[0]) {
            strlcpy(loaded->fallback_ip, JOT_DEFAULT_IP, sizeof(loaded->fallback_ip));
        }
        uint16_t port = JOT_DEFAULT_PORT;
        if (nvs_get_u16(h, JOT_NVS_KEY_PORT, &port) == ESP_OK && port > 0) {
            loaded->port = port;
        }
        len = sizeof(loaded->device_id);
        if (nvs_get_str(h, JOT_NVS_KEY_DEVICE_ID, loaded->device_id, &len) != ESP_OK || !loaded->device_id[0]) {
            strlcpy(loaded->device_id, JOT_DEFAULT_DEVICE_ID, sizeof(loaded->device_id));
        }
        uint8_t auto_ts = 1;
        if (nvs_get_u8(h, JOT_NVS_KEY_AUTO_TS, &auto_ts) == ESP_OK) {
            loaded->auto_ts = (auto_ts != 0);
        }
        nvs_close(h);
    }
}

static void load_config_from_nvs(void)
{
    jot_config_t loaded;
    read_config_nvs_into(&loaded);

    lock_state();
    s_cfg = loaded;
    publish_config_locked();
    if (s_snap) {
        set_state_locked(s_cfg.token[0] ? JOT_STATE_IDLE : JOT_STATE_SETUP_NEEDED);
    }
    unlock_state();
    mbedtls_platform_zeroize(&loaded, sizeof(loaded));

    ESP_LOGI(TAG, "Config loaded: host=%s port=%u ip=%s dev=%s token=%s auto_ts=%d",
             s_cfg.host, (unsigned)s_cfg.port, s_cfg.fallback_ip, s_cfg.device_id,
             s_cfg.token[0] ? "set" : "missing", (int)s_cfg.auto_ts);
}

static esp_err_t persist_config_to_nvs(const jot_config_t *cfg)
{
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(JOT_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (cfg->token[0]) {
        err = nvs_set_str(h, JOT_NVS_KEY_TOKEN, cfg->token);
    } else {
        err = nvs_erase_key(h, JOT_NVS_KEY_TOKEN);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, JOT_NVS_KEY_HOST, cfg->host);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, JOT_NVS_KEY_IP, cfg->fallback_ip);
    }
    if (err == ESP_OK) {
        err = nvs_set_u16(h, JOT_NVS_KEY_PORT, cfg->port);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, JOT_NVS_KEY_DEVICE_ID, cfg->device_id);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(h, JOT_NVS_KEY_AUTO_TS, cfg->auto_ts ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void read_vrec_mic_gains(float *analog_db, float *digital_db)
{
    *analog_db = JOT_DEFAULT_MIC_ANALOG_DB;
    *digital_db = JOT_DEFAULT_MIC_DIG_DB;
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

static esp_err_t do_import_from_sd(bool silent_if_missing)
{
    storage_service_lease_t lease = {};
    esp_err_t err = storage_service_acquire(&lease);
    if (err != ESP_OK) {
        if (!silent_if_missing) {
            lock_state();
            post_notice_locked("SD card unavailable", true);
            unlock_state();
        }
        return err;
    }

    FILE *f = fopen(JOT_SD_CFG_PATH, "rb");
    bool is_cfg_file = (f != NULL);
    if (!f) {
        f = fopen(JOT_SD_TOKEN_PATH, "rb");
    }
    if (!f) {
        storage_service_release(&lease);
        if (!silent_if_missing) {
            lock_state();
            post_notice_locked("No jot_token.txt on SD", true);
            unlock_state();
        }
        return ESP_ERR_NOT_FOUND;
    }

    jot_config_t updated;
    lock_state();
    updated = s_cfg;
    unlock_state();

    bool got_token = false;
    bool got_other = false;
    char *line = (char *)heap_caps_malloc(384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!line) {
        line = (char *)malloc(384);
    }
    if (!line) {
        fclose(f);
        storage_service_release(&lease);
        return ESP_ERR_NO_MEM;
    }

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
            } else if (strcmp(k, "device_id") == 0 && v[0]) {
                strlcpy(updated.device_id, v, sizeof(updated.device_id));
                got_other = true;
            } else if (strcmp(k, "auto_ts") == 0) {
                updated.auto_ts = (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0 ||
                                   strcasecmp(v, "yes") == 0 || strcasecmp(v, "on") == 0);
                got_other = true;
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
        return ESP_ERR_INVALID_ARG;
    }

    err = persist_config_to_nvs(&updated);
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(&updated, sizeof(updated));
        lock_state();
        post_notice_locked("Failed saving config to NVS", true);
        unlock_state();
        return err;
    }

    lock_state();
    s_cfg = updated;
    publish_config_locked();
    if (s_snap && s_snap->state == JOT_STATE_SETUP_NEEDED && s_cfg.token[0]) {
        set_state_locked(JOT_STATE_IDLE);
    }
    post_notice_locked(got_token ? "Imported token to NVS" : "Imported server config", false);
    unlock_state();
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    ESP_LOGI(TAG, "Imported Jot config from SD (token=%s, other=%d)",
             got_token ? "updated" : "unchanged", (int)got_other);
    return ESP_OK;
}

static void progress_cb(jot_progress_stage_t stage, uint8_t pct, void *user_data)
{
    (void)user_data;
    atomic_store(&s_progress_stage, (int)stage);
    atomic_store(&s_progress_pct, pct);
}

static void generate_client_ref(const char *dev_id, char *out, size_t out_size)
{
    const uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    snprintf(out, out_size, "%s-%lu-%06lx",
             dev_id && dev_id[0] ? dev_id : JOT_DEFAULT_DEVICE_ID,
             (unsigned long)ms,
             (unsigned long)(esp_random() & 0xFFFFFFu));
}

static void copy_cfg_snapshot(jot_config_t *out)
{
    lock_state();
    *out = s_cfg;
    unlock_state();
}

static esp_err_t wait_for_jot_net(const jot_config_t *cfg, bool *out_no_creds, char *out_err, size_t out_err_size)
{
    if (out_no_creds) {
        *out_no_creds = false;
    }
    const net_level_t level = (cfg && cfg->auto_ts) ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI;
    (void)net_session_acquire(NET_CLIENT_JOT, level);
    const esp_err_t err = net_session_wait_ready(level, 15000, &s_abort_op_req);
    if (err == ESP_OK) {
        return ESP_OK;
    }
    if (err == ESP_ERR_NOT_FOUND) {
        if (out_no_creds) {
            *out_no_creds = true;
        }
        if (out_err && out_err_size > 0) {
            strlcpy(out_err, "No Wi-Fi configured - tap WLAN", out_err_size);
        }
    } else if (err == ESP_ERR_TIMEOUT) {
        if (out_err && out_err_size > 0) {
            strlcpy(out_err, "Network connection timed out", out_err_size);
        }
    } else {
        if (out_err && out_err_size > 0) {
            strlcpy(out_err, "Tailscale/Wi-Fi not ready", out_err_size);
        }
    }
    return err;
}

static void do_transcribe_wav(bool for_bot)
{
    if (!s_wav_buf || s_wav_len <= 44) {
        lock_state();
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        post_notice_locked("No audio recorded", true);
        unlock_state();
        return;
    }

    jot_config_t cfg;
    copy_cfg_snapshot(&cfg);
    if (!cfg.token[0]) {
        lock_state();
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_SETUP_NEEDED);
        }
        post_notice_locked("Jot token required", true);
        unlock_state();
        return;
    }

    s_abort_op_req = false;
    atomic_store(&s_progress_stage, JOT_PROGRESS_CONNECTING);
    atomic_store(&s_progress_pct, 0);
    atomic_store(&s_elapsed_ms, 0);
    lock_state();
    if (for_bot && s_bot_snap) {
        s_bot_snap->error_msg[0] = '\0';
        s_bot_snap->error_is_auth = false;
        s_bot_snap->error_is_wifi = false;
        s_bot_snap->last_http_status = 0;
        set_bot_composer_locked(JOT_BOT_UI_TRANSCRIBING);
    } else {
        s_snap->error_msg[0] = '\0';
        s_snap->error_is_auth = false;
        s_snap->error_is_wifi = false;
        s_snap->last_http_status = 0;
        set_state_locked(JOT_STATE_TRANSCRIBING);
    }
    unlock_state();

    bool no_creds = false;
    char net_err[JOT_ERR_MSG_MAX] = {};
    if (wait_for_jot_net(&cfg, &no_creds, net_err, sizeof(net_err)) != ESP_OK) {
        if (s_abort_op_req) {
            lock_state();
            if (for_bot && s_bot_snap) {
                set_bot_composer_locked(JOT_BOT_UI_IDLE);
            } else {
                set_state_locked(JOT_STATE_IDLE);
            }
            unlock_state();
            mbedtls_platform_zeroize(&cfg, sizeof(cfg));
            return;
        }
        lock_state();
        if (for_bot && s_bot_snap) {
            s_bot_snap->error_is_auth = false;
            s_bot_snap->error_is_wifi = true;
            s_bot_snap->last_http_status = 0;
            strlcpy(s_bot_snap->error_msg, net_err[0] ? net_err : "Wi-Fi is disconnected", sizeof(s_bot_snap->error_msg));
            set_bot_composer_locked(JOT_BOT_UI_ERROR_TRANSCRIBE);
        } else {
            s_snap->error_is_auth = false;
            s_snap->error_is_wifi = true;
            s_snap->last_http_status = 0;
            strlcpy(s_snap->error_msg, net_err[0] ? net_err : "Wi-Fi is disconnected", sizeof(s_snap->error_msg));
            set_state_locked(JOT_STATE_ERROR_TRANSCRIBE);
        }
        unlock_state();
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    char *text_buf = (char *)heap_caps_malloc(JOT_TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!text_buf) {
        text_buf = (char *)malloc(JOT_TEXT_MAX);
    }
    if (!text_buf) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        if (for_bot && s_bot_snap) {
            strlcpy(s_bot_snap->error_msg, "Out of memory", sizeof(s_bot_snap->error_msg));
            set_bot_composer_locked(JOT_BOT_UI_ERROR_TRANSCRIBE);
        } else {
            strlcpy(s_snap->error_msg, "Out of memory", sizeof(s_snap->error_msg));
            set_state_locked(JOT_STATE_ERROR_TRANSCRIBE);
        }
        unlock_state();
        return;
    }
    text_buf[0] = '\0';

    char job_id[JOT_ID_MAX] = {};
    bool empty_speech = false;
    int http_status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    const int64_t t0 = esp_timer_get_time();

    esp_err_t err = jot_client_transcribe_wav(
        s_client, &cfg, s_wav_buf, s_wav_len, &s_abort_op_req, progress_cb, NULL,
        text_buf, JOT_TEXT_MAX, job_id, sizeof(job_id),
        &empty_speech, &http_status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    atomic_store(&s_elapsed_ms, (uint32_t)((esp_timer_get_time() - t0) / 1000LL));

    if (err == ESP_OK && empty_speech) {
        free_wav_buffer();
        if (!for_bot) {
            jot_client_close(s_client);
        }
        lock_state();
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        post_notice_locked("No speech detected - tap to try again", false);
        unlock_state();
    } else if (err == ESP_OK) {
        lock_state();
        if (for_bot && s_bot_snap) {
            strlcpy(s_bot_snap->draft_text, text_buf, sizeof(s_bot_snap->draft_text));
            strlcpy(s_bot_snap->transcription_id, job_id, sizeof(s_bot_snap->transcription_id));
            s_bot_snap->draft_spoken = true;
            set_bot_composer_locked(JOT_BOT_UI_REVIEW);
        } else {
            strlcpy(s_snap->transcript, text_buf, sizeof(s_snap->transcript));
            generate_client_ref(s_cfg.device_id, s_client_ref, sizeof(s_client_ref));
            memset(&s_snap->note, 0, sizeof(s_snap->note));
            set_state_locked(JOT_STATE_REVIEW);
        }
        unlock_state();
    } else if (s_abort_op_req) {
        free_wav_buffer();
        if (!for_bot) {
            jot_client_close(s_client);
        }
        lock_state();
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        post_notice_locked("Cancelled", false);
        unlock_state();
    } else {
        lock_state();
        if (for_bot && s_bot_snap) {
            s_bot_snap->last_http_status = http_status;
            s_bot_snap->error_is_auth = (http_status == 401 || http_status == 403);
            s_bot_snap->error_is_wifi = false;
            strlcpy(s_bot_snap->error_msg, err_msg[0] ? err_msg : "Upload failed",
                    sizeof(s_bot_snap->error_msg));
            set_bot_composer_locked(JOT_BOT_UI_ERROR_TRANSCRIBE);
        } else {
            s_snap->last_http_status = http_status;
            s_snap->error_is_auth = (http_status == 401 || http_status == 403);
            s_snap->error_is_wifi = false;
            strlcpy(s_snap->error_msg, err_msg[0] ? err_msg : "Upload failed", sizeof(s_snap->error_msg));
            set_state_locked(JOT_STATE_ERROR_TRANSCRIBE);
        }
        unlock_state();
    }

    free(text_buf);
}

static void do_record_start(bool for_bot)
{
    free_wav_buffer();

    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t want_max = (size_t)JOT_MAX_REC_SECONDS * JOT_BYTES_PER_SEC + 44;
    if (largest <= JOT_PSRAM_RESERVE_BYTES + JOT_MIN_CAP_BYTES) {
        lock_state();
        post_notice_locked("Low memory for recording", true);
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        unlock_state();
        return;
    }
    size_t cap = largest - JOT_PSRAM_RESERVE_BYTES;
    if (cap > want_max) {
        cap = want_max;
    }
    const size_t max_pcm_bytes = cap - 44;

    s_wav_buf = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_wav_buf) {
        lock_state();
        post_notice_locked("PSRAM allocation failed", true);
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        unlock_state();
        return;
    }

    const size_t raw_bytes = JOT_READ_FRAMES * JOT_TDM_SLOTS * sizeof(int16_t);
    int16_t *raw = (int16_t *)heap_caps_malloc(raw_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t *mono = (int16_t *)heap_caps_malloc(JOT_READ_FRAMES * sizeof(int16_t),
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    bool acquired = false;
    size_t pcm_bytes = 0;

    if (!raw || !mono) {
        free(raw);
        free(mono);
        free_wav_buffer();
        lock_state();
        post_notice_locked("Out of internal memory", true);
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        unlock_state();
        return;
    }

    esp_err_t ret = audio_session_acquire(AUDIO_OWNER_JOT);
    if (ret != ESP_OK) {
        free(raw);
        free(mono);
        free_wav_buffer();
        lock_state();
        post_notice_locked("Audio device busy", true);
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        unlock_state();
        return;
    }
    acquired = true;

    float analog_db = JOT_DEFAULT_MIC_ANALOG_DB;
    float digital_db = JOT_DEFAULT_MIC_DIG_DB;
    read_vrec_mic_gains(&analog_db, &digital_db);

    ret = session_codec_init();
    if (ret == ESP_OK) {
        ret = session_codec_set_voice_fs(
            JOT_SAMPLE_RATE, JOT_BIT_WIDTH, JOT_TDM_SLOTS,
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
        ESP_LOGE(TAG, "ES7210 init failed: %s", esp_err_to_name(ret));
        (void)session_codec_dev_stop();
        (void)audio_session_release(AUDIO_OWNER_JOT);
        free(raw);
        free(mono);
        free_wav_buffer();
        lock_state();
        post_notice_locked("Microphone init failed", true);
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        unlock_state();
        return;
    }

    s_stop_record_req = false;
    s_cancel_record_req = false;
    atomic_store(&s_bot_rec_active, for_bot);
    atomic_store(&s_elapsed_ms, 0);
    atomic_store(&s_audio_level, 0);
    lock_state();
    if (for_bot && s_bot_snap) {
        set_bot_composer_locked(JOT_BOT_UI_RECORDING);
    } else {
        set_state_locked(JOT_STATE_RECORDING);
    }
    unlock_state();
    log_mem(for_bot ? "bot_record_start" : "record_start");

    ESP_LOGI(TAG, "Recording started (%s): 16kHz mono (cap=%u B, analog=%.1fdB, digital=+%.1fdB)",
             for_bot ? "bot" : "jot", (unsigned)cap, (double)analog_db, (double)digital_db);

    for (int i = 0; i < JOT_SETTLE_READS && !s_stop_record_req && !s_cancel_record_req; ++i) {
        size_t discard = 0;
        (void)session_i2s_read(raw, raw_bytes, &discard, 1000);
    }

    while (!s_stop_record_req && !s_cancel_record_req && pcm_bytes + (JOT_READ_FRAMES * 2) <= max_pcm_bytes) {
        size_t bytes_read = 0;
        ret = session_i2s_read(raw, raw_bytes, &bytes_read, 1000);
        if (ret != ESP_OK || bytes_read < raw_bytes) {
            if (s_stop_record_req || s_cancel_record_req) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        for (size_t i = 0; i < JOT_READ_FRAMES; ++i) {
            const int32_t m1 = raw[i * JOT_TDM_SLOTS + JOT_MIC1_SLOT];
            const int32_t m2 = raw[i * JOT_TDM_SLOTS + JOT_MIC2_SLOT];
            const int32_t sum = m1 + m2;
            mono[i] = (sum >= -26214 && sum <= 26214)
                          ? (int16_t)sum
                          : soft_limit_norm((float)sum / 32768.0f, 0.80f, 0.98f);
        }
        memcpy(s_wav_buf + 44 + pcm_bytes, mono, JOT_READ_FRAMES * sizeof(int16_t));
        pcm_bytes += JOT_READ_FRAMES * sizeof(int16_t);
        atomic_store(&s_audio_level, pcm_to_level(mono, JOT_READ_FRAMES));
        atomic_store(&s_elapsed_ms, (uint32_t)(((uint64_t)pcm_bytes * 1000ULL) / JOT_BYTES_PER_SEC));
    }

    if (acquired) {
        (void)session_codec_dev_stop();
        (void)audio_session_release(AUDIO_OWNER_JOT);
    }
    free(mono);
    free(raw);
    atomic_store(&s_audio_level, 0);
    atomic_store(&s_bot_rec_active, false);

    if (s_cancel_record_req) {
        free_wav_buffer();
        lock_state();
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        unlock_state();
        return;
    }

    if (pcm_bytes < JOT_MIN_REC_BYTES) {
        free_wav_buffer();
        lock_state();
        if (for_bot && s_bot_snap) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        } else {
            set_state_locked(JOT_STATE_IDLE);
        }
        post_notice_locked("Hold or speak a bit longer", false);
        unlock_state();
        return;
    }

    write_wav_header(s_wav_buf, (uint32_t)pcm_bytes);
    s_wav_len = 44 + pcm_bytes;
    ESP_LOGI(TAG, "Captured %u bytes PCM (%u ms)", (unsigned)pcm_bytes,
             (unsigned)(((uint64_t)pcm_bytes * 1000ULL) / JOT_BYTES_PER_SEC));

    do_transcribe_wav(for_bot);
}

static void do_send_capture(void)
{
    jot_config_t cfg;
    char *text_copy = (char *)heap_caps_malloc(JOT_TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!text_copy) {
        text_copy = (char *)malloc(JOT_TEXT_MAX);
    }
    if (!text_copy) {
        return;
    }
    char ref_copy[JOT_CLIENT_REF_MAX];
    lock_state();
    cfg = s_cfg;
    strlcpy(text_copy, s_snap->transcript, JOT_TEXT_MAX);
    if (!s_client_ref[0]) {
        generate_client_ref(cfg.device_id, s_client_ref, sizeof(s_client_ref));
    }
    strlcpy(ref_copy, s_client_ref, sizeof(ref_copy));
    s_snap->error_msg[0] = '\0';
    s_snap->error_is_auth = false;
    s_snap->error_is_wifi = false;
    s_snap->last_http_status = 0;
    set_state_locked(JOT_STATE_SENDING_ROUTING);
    unlock_state();

    s_abort_op_req = false;
    atomic_store(&s_progress_stage, JOT_PROGRESS_SENDING);
    atomic_store(&s_progress_pct, 0);

    jot_note_result_t res;
    memset(&res, 0, sizeof(res));
    int http_status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};

    esp_err_t err = jot_client_capture_and_route(
        s_client, &cfg, text_copy, ref_copy, &s_abort_op_req, progress_cb, NULL,
        &res, &http_status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    if (err == ESP_OK) {
        free_wav_buffer();
        jot_client_close(s_client);
        const uint32_t seq = record_history_entry(text_copy, &res);
        lock_state();
        s_snap->note = res;
        s_current_note_seq = seq;
        set_state_locked(JOT_STATE_ROUTED);
        unlock_state();
    } else if (s_abort_op_req) {
        jot_client_close(s_client);
        lock_state();
        post_notice_locked("Cancelled", false);
        set_state_locked(JOT_STATE_REVIEW);
        unlock_state();
    } else {
        lock_state();
        s_snap->last_http_status = http_status;
        s_snap->error_is_auth = (http_status == 401 || http_status == 403);
        s_snap->error_is_wifi = false;
        strlcpy(s_snap->error_msg, err_msg[0] ? err_msg : "Send failed", sizeof(s_snap->error_msg));
        set_state_locked(JOT_STATE_ERROR_CAPTURE);
        unlock_state();
    }
    free(text_copy);
}

static void do_refresh_note(void)
{
    jot_config_t cfg;
    char note_id[JOT_ID_MAX];
    lock_state();
    cfg = s_cfg;
    strlcpy(note_id, s_snap->note.note_id, sizeof(note_id));
    s_snap->refresh_pending = true;
    unlock_state();

    if (!note_id[0]) {
        lock_state();
        s_snap->refresh_pending = false;
        unlock_state();
        return;
    }

    jot_note_result_t res;
    memset(&res, 0, sizeof(res));
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = jot_client_refresh_note(
        s_client, &cfg, note_id, &s_abort_op_req, &res, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    jot_client_close(s_client);

    lock_state();
    s_snap->refresh_pending = false;
    if (err == ESP_OK) {
        res.kept_as_note = s_snap->note.kept_as_note;
        s_snap->note = res;
        s_snap->state_rev++;
    } else {
        post_notice_locked(err_msg[0] ? err_msg : "Refresh failed", true);
    }
    unlock_state();

    if (err == ESP_OK) {
        int slot = -1;
        jot_history_entry_t *persist_copy = NULL;
        jot_hist_meta_t meta_copy;
        lock_state();
        slot = find_history_slot_locked(s_current_note_seq);
        if (slot < 0) {
            slot = find_history_slot_by_note_id_locked(note_id);
        }
        if (slot >= 0) {
            bool prev_kept = s_history[slot].note.kept_as_note;
            s_history[slot].note = res;
            s_history[slot].note.kept_as_note = prev_kept;
            clear_transient_outcome_flags(&s_history[slot].note);
            meta_copy = s_hist_meta;
            s_snap->history_rev++;
            persist_copy = (jot_history_entry_t *)heap_caps_malloc(
                sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (persist_copy) {
                *persist_copy = s_history[slot];
            }
        }
        unlock_state();
        if (persist_copy) {
            (void)persist_history_slot((uint16_t)slot, persist_copy, &meta_copy);
            free(persist_copy);
        }
    }
}

static void do_undo_outcome(uint8_t idx)
{
    jot_config_t cfg;
    char note_id[JOT_ID_MAX];
    char target_type[24];
    char target_id[JOT_ID_MAX];

    lock_state();
    if (idx >= s_snap->note.outcome_count || s_snap->note.outcomes[idx].undone) {
        unlock_state();
        return;
    }
    cfg = s_cfg;
    strlcpy(note_id, s_snap->note.note_id, sizeof(note_id));
    strlcpy(target_type, s_snap->note.outcomes[idx].target_type, sizeof(target_type));
    strlcpy(target_id, s_snap->note.outcomes[idx].target_id, sizeof(target_id));
    s_snap->note.outcomes[idx].undo_pending = true;
    s_snap->state_rev++;
    unlock_state();

    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = jot_client_undo_outcome(
        s_client, &cfg, note_id, target_type, target_id, &s_abort_op_req,
        &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    jot_client_close(s_client);

    int slot = -1;
    jot_history_entry_t *persist_copy = NULL;
    jot_hist_meta_t meta_copy;
    lock_state();
    if (idx < s_snap->note.outcome_count) {
        s_snap->note.outcomes[idx].undo_pending = false;
        if (err == ESP_OK) {
            s_snap->note.outcomes[idx].undone = true;
            post_notice_locked("Undone", false);
            slot = find_history_slot_locked(s_current_note_seq);
            if (slot < 0) {
                slot = find_history_slot_by_note_id_locked(note_id);
            }
            if (slot >= 0) {
                for (uint8_t i = 0; i < s_history[slot].note.outcome_count; ++i) {
                    if (strcmp(s_history[slot].note.outcomes[i].target_type, target_type) == 0 &&
                            strcmp(s_history[slot].note.outcomes[i].target_id, target_id) == 0) {
                        s_history[slot].note.outcomes[i].undone = true;
                        break;
                    }
                }
                meta_copy = s_hist_meta;
                s_snap->history_rev++;
                persist_copy = (jot_history_entry_t *)heap_caps_malloc(
                    sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (persist_copy) {
                    *persist_copy = s_history[slot];
                }
            }
        } else {
            post_notice_locked(err_msg[0] ? err_msg : "Undo failed", true);
        }
        s_snap->state_rev++;
    }
    unlock_state();
    if (persist_copy) {
        (void)persist_history_slot((uint16_t)slot, persist_copy, &meta_copy);
        free(persist_copy);
    }
}

static void do_keep_note(void)
{
    jot_config_t cfg;
    char note_id[JOT_ID_MAX];

    lock_state();
    if (!s_snap->note.note_id[0] || s_snap->note.kept_as_note) {
        unlock_state();
        return;
    }
    cfg = s_cfg;
    strlcpy(note_id, s_snap->note.note_id, sizeof(note_id));
    s_snap->keep_note_pending = true;
    s_snap->state_rev++;
    unlock_state();

    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = jot_client_keep_note(
        s_client, &cfg, note_id, &s_abort_op_req, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    jot_client_close(s_client);

    int slot = -1;
    jot_history_entry_t *persist_copy = NULL;
    jot_hist_meta_t meta_copy;
    lock_state();
    s_snap->keep_note_pending = false;
    if (err == ESP_OK) {
        s_snap->note.kept_as_note = true;
        s_snap->note.still_classifying = false;
        post_notice_locked("Kept as Note", false);
        slot = find_history_slot_locked(s_current_note_seq);
        if (slot < 0) {
            slot = find_history_slot_by_note_id_locked(note_id);
        }
        if (slot >= 0) {
            s_history[slot].note.kept_as_note = true;
            s_history[slot].note.still_classifying = false;
            meta_copy = s_hist_meta;
            s_snap->history_rev++;
            persist_copy = (jot_history_entry_t *)heap_caps_malloc(
                sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (persist_copy) {
                *persist_copy = s_history[slot];
            }
        }
    } else {
        post_notice_locked(err_msg[0] ? err_msg : "Keep as Note failed", true);
    }
    s_snap->state_rev++;
    unlock_state();
    if (persist_copy) {
        (void)persist_history_slot((uint16_t)slot, persist_copy, &meta_copy);
        free(persist_copy);
    }
}

static bool prepare_history_net(jot_config_t *out_cfg)
{
    copy_cfg_snapshot(out_cfg);
    if (!out_cfg->token[0]) {
        mbedtls_platform_zeroize(out_cfg, sizeof(*out_cfg));
        lock_state();
        post_notice_locked("Jot token required", true);
        unlock_state();
        return false;
    }
    bool no_creds = false;
    char net_err[JOT_ERR_MSG_MAX] = {};
    if (wait_for_jot_net(out_cfg, &no_creds, net_err, sizeof(net_err)) != ESP_OK) {
        mbedtls_platform_zeroize(out_cfg, sizeof(*out_cfg));
        if (!s_abort_op_req) {
            lock_state();
            post_notice_locked(net_err[0] ? net_err : "Wi-Fi is disconnected", true);
            unlock_state();
        }
        return false;
    }
    return true;
}

static void do_history_refresh(uint32_t seq)
{
    jot_config_t cfg;
    if (!prepare_history_net(&cfg)) {
        return;
    }

    char note_id[JOT_ID_MAX] = {};
    lock_state();
    int slot = find_history_slot_locked(seq);
    if (slot >= 0) {
        strlcpy(note_id, s_history[slot].note.note_id, sizeof(note_id));
        s_snap->history_busy_seq = seq;
        s_snap->history_refresh_pending = true;
        s_snap->history_rev++;
    }
    unlock_state();

    if (!note_id[0]) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        s_snap->history_refresh_pending = false;
        s_snap->history_busy_seq = 0;
        s_snap->history_rev++;
        unlock_state();
        return;
    }

    jot_note_result_t res;
    memset(&res, 0, sizeof(res));
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = jot_client_refresh_note(
        s_client, &cfg, note_id, &s_abort_op_req, &res, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    jot_client_close(s_client);

    jot_history_entry_t *persist_copy = NULL;
    jot_hist_meta_t meta_copy;
    lock_state();
    s_snap->history_refresh_pending = false;
    s_snap->history_busy_seq = 0;
    slot = find_history_slot_locked(seq);
    if (err == ESP_OK && slot >= 0) {
        res.kept_as_note = s_history[slot].note.kept_as_note;
        clear_transient_outcome_flags(&res);
        s_history[slot].note = res;
        meta_copy = s_hist_meta;
        persist_copy = (jot_history_entry_t *)heap_caps_malloc(
            sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (persist_copy) {
            *persist_copy = s_history[slot];
        }
        if (s_snap->note.note_id[0] && strcmp(s_snap->note.note_id, note_id) == 0) {
            s_snap->note = res;
            s_snap->state_rev++;
        }
        post_notice_locked("Updated note", false);
    } else if (err != ESP_OK) {
        post_notice_locked(err_msg[0] ? err_msg : "Refresh failed", true);
    }
    s_snap->history_rev++;
    unlock_state();

    if (persist_copy) {
        (void)persist_history_slot((uint16_t)slot, persist_copy, &meta_copy);
        free(persist_copy);
    }
}

static void do_history_undo(uint32_t seq, uint8_t idx)
{
    jot_config_t cfg;
    if (!prepare_history_net(&cfg)) {
        return;
    }

    char note_id[JOT_ID_MAX] = {};
    char target_type[24] = {};
    char target_id[JOT_ID_MAX] = {};
    lock_state();
    int slot = find_history_slot_locked(seq);
    if (slot >= 0 && idx < s_history[slot].note.outcome_count && !s_history[slot].note.outcomes[idx].undone) {
        strlcpy(note_id, s_history[slot].note.note_id, sizeof(note_id));
        strlcpy(target_type, s_history[slot].note.outcomes[idx].target_type, sizeof(target_type));
        strlcpy(target_id, s_history[slot].note.outcomes[idx].target_id, sizeof(target_id));
        s_history[slot].note.outcomes[idx].undo_pending = true;
        s_snap->history_rev++;
    }
    unlock_state();

    if (!note_id[0]) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = jot_client_undo_outcome(
        s_client, &cfg, note_id, target_type, target_id, &s_abort_op_req,
        &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    jot_client_close(s_client);

    jot_history_entry_t *persist_copy = NULL;
    jot_hist_meta_t meta_copy;
    lock_state();
    slot = find_history_slot_locked(seq);
    if (slot >= 0 && idx < s_history[slot].note.outcome_count) {
        s_history[slot].note.outcomes[idx].undo_pending = false;
        if (err == ESP_OK) {
            s_history[slot].note.outcomes[idx].undone = true;
            meta_copy = s_hist_meta;
            persist_copy = (jot_history_entry_t *)heap_caps_malloc(
                sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (persist_copy) {
                *persist_copy = s_history[slot];
            }
            if (s_snap->note.note_id[0] && strcmp(s_snap->note.note_id, note_id) == 0) {
                for (uint8_t i = 0; i < s_snap->note.outcome_count; ++i) {
                    if (strcmp(s_snap->note.outcomes[i].target_type, target_type) == 0 &&
                            strcmp(s_snap->note.outcomes[i].target_id, target_id) == 0) {
                        s_snap->note.outcomes[i].undone = true;
                        break;
                    }
                }
                s_snap->state_rev++;
            }
            post_notice_locked("Undone", false);
        } else {
            post_notice_locked(err_msg[0] ? err_msg : "Undo failed", true);
        }
        s_snap->history_rev++;
    }
    unlock_state();

    if (persist_copy) {
        (void)persist_history_slot((uint16_t)slot, persist_copy, &meta_copy);
        free(persist_copy);
    }
}

static void do_history_keep(uint32_t seq)
{
    jot_config_t cfg;
    if (!prepare_history_net(&cfg)) {
        return;
    }

    char note_id[JOT_ID_MAX] = {};
    lock_state();
    int slot = find_history_slot_locked(seq);
    if (slot >= 0 && s_history[slot].note.note_id[0] && !s_history[slot].note.kept_as_note) {
        strlcpy(note_id, s_history[slot].note.note_id, sizeof(note_id));
        s_snap->history_busy_seq = seq;
        s_snap->history_keep_pending = true;
        s_snap->history_rev++;
    }
    unlock_state();

    if (!note_id[0]) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = jot_client_keep_note(
        s_client, &cfg, note_id, &s_abort_op_req, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    jot_client_close(s_client);

    jot_history_entry_t *persist_copy = NULL;
    jot_hist_meta_t meta_copy;
    lock_state();
    s_snap->history_keep_pending = false;
    s_snap->history_busy_seq = 0;
    slot = find_history_slot_locked(seq);
    if (err == ESP_OK && slot >= 0) {
        s_history[slot].note.kept_as_note = true;
        s_history[slot].note.still_classifying = false;
        meta_copy = s_hist_meta;
        persist_copy = (jot_history_entry_t *)heap_caps_malloc(
            sizeof(jot_history_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (persist_copy) {
            *persist_copy = s_history[slot];
        }
        if (s_snap->note.note_id[0] && strcmp(s_snap->note.note_id, note_id) == 0) {
            s_snap->note.kept_as_note = true;
            s_snap->note.still_classifying = false;
            s_snap->state_rev++;
        }
        post_notice_locked("Kept as Note", false);
    } else if (err != ESP_OK) {
        post_notice_locked(err_msg[0] ? err_msg : "Keep as Note failed", true);
    }
    s_snap->history_rev++;
    unlock_state();

    if (persist_copy) {
        (void)persist_history_slot((uint16_t)slot, persist_copy, &meta_copy);
        free(persist_copy);
    }
}

static void do_bot_mark_read_locked_net(const jot_config_t *cfg)
{
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    esp_err_t err = jot_client_bot_mark_read(
        s_client, cfg, &s_abort_op_req, &status, err_msg, sizeof(err_msg));
    if (err == ESP_OK) {
        lock_state();
        if (s_bot_snap) {
            s_bot_snap->state.unread = 0;
            s_bot_snap->state_rev++;
        }
        if (s_snap) {
            s_snap->bot_unread = 0;
        }
        s_bot_prev_unread = 0;
        unlock_state();
    } else {
        ESP_LOGW(TAG, "bot mark_read failed: %s (http=%d)",
                 err_msg[0] ? err_msg : esp_err_to_name(err), status);
    }
}

static void do_bot_fetch_chat(uint8_t mode)
{
    /* mode: 0 = initial/latest (limit=20), 1 = recent merge (limit=10), 2 = load older (limit=20) */
    jot_config_t cfg;
    if (!prepare_history_net(&cfg)) {
        lock_state();
        if (s_bot_snap) {
            s_bot_snap->loading_initial = false;
            s_bot_snap->loading_older = false;
            s_bot_snap->loading_recent = false;
            strlcpy(s_bot_snap->chat_error_msg, "Network or token unavailable",
                    sizeof(s_bot_snap->chat_error_msg));
            s_bot_snap->msgs_rev++;
        }
        unlock_state();
        return;
    }

    char before_at[JOT_BOT_AT_MAX] = {};
    const bool is_older = (mode == 2);
    const int limit = (mode == 1) ? 10 : 20;

    lock_state();
    if (!ensure_bot_alloc_locked()) {
        unlock_state();
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }
    const bool was_loaded = s_bot_snap->loaded_once;
    const bool had_error = (s_bot_snap->chat_error_msg[0] != '\0');
    bool notify_start = false;
    if (is_older) {
        strlcpy(before_at, s_bot_oldest_at, sizeof(before_at));
        if (!before_at[0] && s_bot_msg_count > 0) {
            strlcpy(before_at, s_bot_msgs[0].at, sizeof(before_at));
        }
        s_bot_snap->loading_older = true;
        notify_start = true;
    } else if (mode == 1) {
        s_bot_snap->loading_recent = true;
        notify_start = had_error;
    } else {
        s_bot_snap->loading_initial = true;
        notify_start = (!was_loaded || had_error);
    }
    s_bot_snap->chat_error_msg[0] = '\0';
    if (notify_start) {
        s_bot_snap->msgs_rev++;
    }
    unlock_state();

    if (is_older && !before_at[0]) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        if (s_bot_snap) {
            s_bot_snap->loading_older = false;
            s_bot_snap->has_more = false;
            s_bot_snap->msgs_rev++;
        }
        unlock_state();
        return;
    }

    jot_bot_message_t *page_msgs = (jot_bot_message_t *)heap_caps_calloc(
        (size_t)limit, sizeof(jot_bot_message_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!page_msgs) {
        page_msgs = (jot_bot_message_t *)calloc((size_t)limit, sizeof(jot_bot_message_t));
    }
    if (!page_msgs) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        if (s_bot_snap) {
            s_bot_snap->loading_initial = false;
            s_bot_snap->loading_older = false;
            s_bot_snap->loading_recent = false;
            strlcpy(s_bot_snap->chat_error_msg, "Out of memory", sizeof(s_bot_snap->chat_error_msg));
            s_bot_snap->msgs_rev++;
        }
        unlock_state();
        return;
    }

    jot_bot_chat_page_t page;
    memset(&page, 0, sizeof(page));
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;

    esp_err_t err = jot_client_bot_get_chat(
        s_client, &cfg, limit, is_older ? before_at : NULL,
        &s_abort_op_req, page_msgs, (size_t)limit, &page,
        &status, err_msg, sizeof(err_msg));

    bool should_mark_read = false;
    lock_state();
    if (s_bot_snap) {
        s_bot_snap->loading_initial = false;
        s_bot_snap->loading_older = false;
        s_bot_snap->loading_recent = false;
        if (err == ESP_OK) {
            const bool prev_has_more = s_bot_snap->has_more;
            const bool prev_loaded = s_bot_snap->loaded_once;
            bool added_bot_reply = false;
            const bool msgs_changed = merge_bot_messages_locked(
                page_msgs, page.msg_count, is_older, &added_bot_reply);
            if (!is_older) {
                if (!s_bot_snap->loaded_once) {
                    s_bot_snap->has_more = page.has_more;
                }
            } else {
                s_bot_snap->has_more = page.has_more;
            }
            if (page.oldest_at[0] &&
                    (!s_bot_oldest_at[0] || compare_bot_at(page.oldest_at, s_bot_oldest_at) < 0)) {
                strlcpy(s_bot_oldest_at, page.oldest_at, sizeof(s_bot_oldest_at));
            }
            if (!s_bot_oldest_at[0] && s_bot_msg_count > 0) {
                strlcpy(s_bot_oldest_at, s_bot_msgs[0].at, sizeof(s_bot_oldest_at));
            }
            s_bot_snap->last_load_was_older = is_older;
            s_bot_snap->loaded_once = true;
            s_bot_snap->chat_error_msg[0] = '\0';
            if (page.has_state) {
                publish_bot_state_locked(&page.state);
                s_bot_prev_unread = page.state.unread;
                s_bot_prev_open_turns = page.state.open_turns;
            } else {
                if (s_bot_prev_unread < 0) {
                    s_bot_prev_unread = page.unread;
                }
                if (page.state.bot_display_name[0] && !s_bot_snap->state.bot_display_name[0]) {
                    strlcpy(s_bot_snap->state.bot_display_name, page.state.bot_display_name,
                            sizeof(s_bot_snap->state.bot_display_name));
                    s_bot_snap->state_rev++;
                }
                if (s_snap) {
                    s_snap->bot_unread = page.unread;
                }
            }
            if (!msgs_changed &&
                    (is_older || !prev_loaded || had_error ||
                     prev_has_more != s_bot_snap->has_more)) {
                s_bot_snap->msgs_rev++;
            }
            const int unread_now = page.has_state ? page.state.unread : page.unread;
            should_mark_read = s_bot_snap->active && !is_older &&
                               (added_bot_reply || unread_now > 0);
        } else if (!s_abort_op_req) {
            strlcpy(s_bot_snap->chat_error_msg,
                    err_msg[0] ? err_msg : "Failed loading chat",
                    sizeof(s_bot_snap->chat_error_msg));
            s_bot_snap->msgs_rev++;
        }
    }
    unlock_state();
    free(page_msgs);

    if (should_mark_read && !s_abort_op_req) {
        do_bot_mark_read_locked_net(&cfg);
    }
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
}

static void do_bot_poll_state(bool force_allow_fetch)
{
    atomic_store(&s_bot_poll_queued, false);
    jot_config_t cfg;
    copy_cfg_snapshot(&cfg);
    if (!cfg.token[0]) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }
    s_abort_op_req = false;
    if (wait_for_jot_net(&cfg, NULL, NULL, 0) != ESP_OK) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    jot_bot_state_t st;
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;
    esp_err_t err = jot_client_bot_get_state(
        s_client, &cfg, &s_abort_op_req, &st, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "bot state poll failed: %s (http=%d)",
                 err_msg[0] ? err_msg : esp_err_to_name(err), status);
        return;
    }

    bool should_fetch_recent = false;
    bool bot_active = false;
    lock_state();
    if (s_bot_snap) {
        bot_active = s_bot_snap->active;
        const int prev_unread = s_bot_prev_unread;
        const int prev_open = s_bot_prev_open_turns;
        publish_bot_state_locked(&st);
        if (force_allow_fetch && bot_active && s_bot_snap->loaded_once) {
            if ((prev_unread >= 0 && st.unread > prev_unread) ||
                    (prev_open > 0 && st.open_turns == 0)) {
                should_fetch_recent = true;
            }
        }
        s_bot_prev_unread = st.unread;
        s_bot_prev_open_turns = st.open_turns;
    }
    unlock_state();

    if (should_fetch_recent && !s_abort_op_req) {
        do_bot_fetch_chat(1);
    }
}

static void do_bot_send_message(bool is_option)
{
    jot_config_t cfg;
    if (!prepare_history_net(&cfg)) {
        lock_state();
        if (s_bot_snap) {
            s_bot_snap->last_send_was_option = is_option;
            strlcpy(s_bot_snap->error_msg, "Network or token unavailable",
                    sizeof(s_bot_snap->error_msg));
            if (is_option) {
                post_notice_locked("Network or token unavailable", true);
                set_bot_composer_locked(JOT_BOT_UI_IDLE);
            } else {
                set_bot_composer_locked(JOT_BOT_UI_ERROR_SEND);
            }
        }
        unlock_state();
        return;
    }

    char *body_copy = (char *)heap_caps_malloc(JOT_TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body_copy) {
        body_copy = (char *)malloc(JOT_TEXT_MAX);
    }
    if (!body_copy) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }

    bool spoken = false;
    char trans_id[JOT_ID_MAX] = {};
    char reply_to[JOT_ID_MAX] = {};

    lock_state();
    if (!ensure_bot_alloc_locked()) {
        unlock_state();
        free(body_copy);
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }
    if (is_option) {
        strlcpy(body_copy, s_bot_opt_body, JOT_TEXT_MAX);
        strlcpy(reply_to, s_bot_opt_reply_to, sizeof(reply_to));
        spoken = false;
    } else {
        strlcpy(body_copy, s_bot_snap->draft_text, JOT_TEXT_MAX);
        spoken = s_bot_snap->draft_spoken;
        if (spoken) {
            strlcpy(trans_id, s_bot_snap->transcription_id, sizeof(trans_id));
        }
        strlcpy(reply_to, s_bot_send_draft_reply_to, sizeof(reply_to));
    }
    s_bot_snap->error_msg[0] = '\0';
    s_bot_snap->error_is_auth = false;
    s_bot_snap->error_is_wifi = false;
    s_bot_snap->last_http_status = 0;
    s_bot_snap->last_send_was_option = is_option;
    set_bot_composer_locked(JOT_BOT_UI_SENDING);
    unlock_state();

    jot_bot_message_t *created = (jot_bot_message_t *)heap_caps_calloc(
        1, sizeof(jot_bot_message_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!created) {
        created = (jot_bot_message_t *)calloc(1, sizeof(jot_bot_message_t));
    }
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    s_abort_op_req = false;

    esp_err_t err = jot_client_bot_send_message(
        s_client, &cfg, body_copy, spoken, trans_id, reply_to,
        &s_abort_op_req, created, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    free(body_copy);

    if (err == ESP_OK) {
        if (!is_option) {
            free_wav_buffer();
        }
        lock_state();
        if (created && created->id[0]) {
            (void)merge_bot_messages_locked(created, 1, false, NULL);
        }
        if (reply_to[0] && s_bot_msgs) {
            for (size_t i = 0; i < s_bot_msg_count; ++i) {
                if (strcmp(s_bot_msgs[i].id, reply_to) == 0) {
                    s_bot_msgs[i].answered = true;
                    if (s_bot_snap) {
                        s_bot_snap->msgs_rev++;
                    }
                    break;
                }
            }
        }
        if (s_bot_snap) {
            if (!is_option) {
                s_bot_snap->draft_text[0] = '\0';
                s_bot_snap->draft_spoken = false;
                s_bot_snap->transcription_id[0] = '\0';
                s_bot_snap->reply_to_id[0] = '\0';
                s_bot_send_draft_reply_to[0] = '\0';
            }
            s_bot_snap->last_load_was_older = false;
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        }
        unlock_state();
        free(created);

        /* Immediately refresh state so open_turns triggers 3s polling. */
        do_bot_poll_state(false);
    } else if (s_abort_op_req) {
        free(created);
        lock_state();
        if (s_bot_snap) {
            set_bot_composer_locked(is_option ? JOT_BOT_UI_IDLE : JOT_BOT_UI_REVIEW);
        }
        post_notice_locked("Cancelled", false);
        unlock_state();
    } else {
        free(created);
        lock_state();
        if (s_bot_snap) {
            s_bot_snap->last_http_status = status;
            s_bot_snap->error_is_auth = (status == 401 || status == 403);
            s_bot_snap->error_is_wifi = false;
            strlcpy(s_bot_snap->error_msg,
                    err_msg[0] ? err_msg : "Send failed",
                    sizeof(s_bot_snap->error_msg));
            if (is_option) {
                post_notice_locked(s_bot_snap->error_msg, true);
                set_bot_composer_locked(JOT_BOT_UI_IDLE);
            } else {
                set_bot_composer_locked(JOT_BOT_UI_ERROR_SEND);
            }
        }
        unlock_state();
    }
}

static bool ensure_lists_alloc_locked(void)
{
    if (!s_lists_snap) {
        s_lists_snap = (jot_lists_snapshot_t *)heap_caps_calloc(
            1, sizeof(jot_lists_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_lists_snap) {
            s_lists_snap = (jot_lists_snapshot_t *)calloc(1, sizeof(jot_lists_snapshot_t));
        }
    }
    if (!s_lists) {
        s_lists = (jot_list_summary_t *)heap_caps_calloc(
            JOT_LIST_MAX_LISTS, sizeof(jot_list_summary_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_lists) {
            s_lists = (jot_list_summary_t *)calloc(JOT_LIST_MAX_LISTS, sizeof(jot_list_summary_t));
        }
    }
    if (!s_list_entries) {
        s_list_entries = (jot_list_entry_t *)heap_caps_calloc(
            JOT_LIST_MAX_ENTRIES, sizeof(jot_list_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_list_entries) {
            s_list_entries = (jot_list_entry_t *)calloc(JOT_LIST_MAX_ENTRIES, sizeof(jot_list_entry_t));
        }
    }
    if (!s_list_patch_q) {
        s_list_patch_q = (jot_list_patch_op_t *)heap_caps_calloc(
            JOT_LIST_PATCH_Q_MAX, sizeof(jot_list_patch_op_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_list_patch_q) {
            s_list_patch_q = (jot_list_patch_op_t *)calloc(JOT_LIST_PATCH_Q_MAX, sizeof(jot_list_patch_op_t));
        }
    }
    return s_lists_snap != NULL && s_lists != NULL &&
           s_list_entries != NULL && s_list_patch_q != NULL;
}

static bool has_pending_patch_for_entry_locked(const char *entry_id)
{
    if (!s_list_patch_q || !entry_id || !entry_id[0]) {
        return false;
    }
    for (size_t i = 0; i < s_list_patch_count; ++i) {
        const size_t idx = (s_list_patch_head + i) % JOT_LIST_PATCH_Q_MAX;
        if (strcmp(s_list_patch_q[idx].entry_id, entry_id) == 0) {
            return true;
        }
    }
    return false;
}

static int find_list_entry_locked(const char *entry_id)
{
    if (!s_list_entries || !entry_id || !entry_id[0]) {
        return -1;
    }
    for (size_t i = 0; i < s_list_entry_count; ++i) {
        if (strcmp(s_list_entries[i].id, entry_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void reposition_toggled_entry_locked(int idx, bool new_done)
{
    if (!s_list_entries || idx < 0 || (size_t)idx >= s_list_entry_count) {
        return;
    }
    jot_list_entry_t tmp = s_list_entries[idx];
    /* Remove from current position */
    if ((size_t)idx + 1 < s_list_entry_count) {
        memmove(&s_list_entries[idx], &s_list_entries[idx + 1],
                (s_list_entry_count - (size_t)idx - 1) * sizeof(jot_list_entry_t));
    }
    /* Find insertion point: first checked entry (for done=true, goes to top of Done;
     * for done=false, goes to bottom of unchecked). */
    size_t insert_at = s_list_entry_count - 1;
    for (size_t i = 0; i < s_list_entry_count - 1; ++i) {
        if (s_list_entries[i].done) {
            insert_at = i;
            break;
        }
    }
    (void)new_done;
    if (insert_at < s_list_entry_count - 1) {
        memmove(&s_list_entries[insert_at + 1], &s_list_entries[insert_at],
                (s_list_entry_count - 1 - insert_at) * sizeof(jot_list_entry_t));
    }
    s_list_entries[insert_at] = tmp;
}

static void sync_active_list_counts_locked(void)
{
    if (!s_lists_snap || !s_list_entries) {
        return;
    }
    int open_cnt = 0;
    int done_cnt = 0;
    for (size_t i = 0; i < s_list_entry_count; ++i) {
        if (s_list_entries[i].done) {
            done_cnt++;
        } else {
            open_cnt++;
        }
    }
    s_lists_snap->active_list.open_count = open_cnt;
    s_lists_snap->active_list.done_count = done_cnt;
    s_lists_snap->entry_count = (uint16_t)s_list_entry_count;
    if (s_lists && s_lists_snap->active_list_id[0]) {
        for (size_t i = 0; i < s_list_count; ++i) {
            if (strcmp(s_lists[i].id, s_lists_snap->active_list_id) == 0) {
                s_lists[i].open_count = open_cnt;
                s_lists[i].done_count = done_cnt;
                break;
            }
        }
    }
}

static void do_lists_fetch(void)
{
    jot_config_t cfg;
    if (!prepare_history_net(&cfg)) {
        lock_state();
        if (s_lists_snap) {
            s_lists_snap->loading_lists = false;
            strlcpy(s_lists_snap->lists_error_msg, "Network or token unavailable",
                    sizeof(s_lists_snap->lists_error_msg));
            s_lists_snap->lists_rev++;
        }
        unlock_state();
        return;
    }

    lock_state();
    if (!ensure_lists_alloc_locked()) {
        unlock_state();
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }
    s_lists_snap->loading_lists = true;
    s_lists_snap->lists_error_msg[0] = '\0';
    s_lists_snap->lists_rev++;
    unlock_state();

    jot_list_summary_t *tmp = (jot_list_summary_t *)heap_caps_calloc(
        JOT_LIST_MAX_LISTS, sizeof(jot_list_summary_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) {
        tmp = (jot_list_summary_t *)calloc(JOT_LIST_MAX_LISTS, sizeof(jot_list_summary_t));
    }
    if (!tmp) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        if (s_lists_snap) {
            s_lists_snap->loading_lists = false;
            strlcpy(s_lists_snap->lists_error_msg, "Out of memory",
                    sizeof(s_lists_snap->lists_error_msg));
            s_lists_snap->lists_rev++;
        }
        unlock_state();
        return;
    }

    size_t count = 0;
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    esp_err_t err = jot_client_get_lists(
        s_client, &cfg, &s_abort_op_req, tmp, JOT_LIST_MAX_LISTS,
        &count, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    lock_state();
    if (s_lists_snap && s_lists) {
        s_lists_snap->loading_lists = false;
        if (err == ESP_OK) {
            memcpy(s_lists, tmp, count * sizeof(jot_list_summary_t));
            s_list_count = count;
            s_lists_snap->list_count = (uint16_t)count;
            s_lists_snap->lists_loaded_once = true;
            s_lists_snap->lists_error_msg[0] = '\0';
        } else if (!s_abort_op_req) {
            strlcpy(s_lists_snap->lists_error_msg,
                    err_msg[0] ? err_msg : "Failed loading lists",
                    sizeof(s_lists_snap->lists_error_msg));
        }
        s_lists_snap->lists_rev++;
    }
    unlock_state();
    free(tmp);
}

static void do_lists_fetch_detail(void)
{
    char target_id[JOT_ID_MAX] = {};
    lock_state();
    strlcpy(target_id, s_list_detail_req_id, sizeof(target_id));
    unlock_state();
    if (!target_id[0]) {
        return;
    }

    jot_config_t cfg;
    if (!prepare_history_net(&cfg)) {
        lock_state();
        if (s_lists_snap && strcmp(s_lists_snap->active_list_id, target_id) == 0) {
            s_lists_snap->loading_detail = false;
            strlcpy(s_lists_snap->detail_error_msg, "Network or token unavailable",
                    sizeof(s_lists_snap->detail_error_msg));
            s_lists_snap->entries_rev++;
        }
        unlock_state();
        return;
    }

    lock_state();
    if (!ensure_lists_alloc_locked()) {
        unlock_state();
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        return;
    }
    if (strcmp(s_lists_snap->active_list_id, target_id) == 0) {
        s_lists_snap->loading_detail = true;
        s_lists_snap->detail_error_msg[0] = '\0';
        s_lists_snap->entries_rev++;
    }
    unlock_state();

    jot_list_entry_t *tmp = (jot_list_entry_t *)heap_caps_calloc(
        JOT_LIST_MAX_ENTRIES, sizeof(jot_list_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) {
        tmp = (jot_list_entry_t *)calloc(JOT_LIST_MAX_ENTRIES, sizeof(jot_list_entry_t));
    }
    if (!tmp) {
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
        lock_state();
        if (s_lists_snap && strcmp(s_lists_snap->active_list_id, target_id) == 0) {
            s_lists_snap->loading_detail = false;
            strlcpy(s_lists_snap->detail_error_msg, "Out of memory",
                    sizeof(s_lists_snap->detail_error_msg));
            s_lists_snap->entries_rev++;
        }
        unlock_state();
        return;
    }

    jot_list_summary_t summary;
    memset(&summary, 0, sizeof(summary));
    size_t count = 0;
    int status = 0;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    esp_err_t err = jot_client_get_list_detail(
        s_client, &cfg, target_id, &s_abort_op_req, &summary,
        tmp, JOT_LIST_MAX_ENTRIES, &count, &status, err_msg, sizeof(err_msg));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    lock_state();
    if (s_lists_snap && s_list_entries &&
            strcmp(s_lists_snap->active_list_id, target_id) == 0) {
        s_lists_snap->loading_detail = false;
        if (err == ESP_OK) {
            memcpy(s_list_entries, tmp, count * sizeof(jot_list_entry_t));
            s_list_entry_count = count;
            if (summary.id[0]) {
                s_lists_snap->active_list = summary;
            }
            s_lists_snap->entry_count = (uint16_t)count;
            s_lists_snap->detail_loaded_once = true;
            s_lists_snap->detail_error_msg[0] = '\0';
            if (s_lists && summary.id[0]) {
                for (size_t i = 0; i < s_list_count; ++i) {
                    if (strcmp(s_lists[i].id, summary.id) == 0) {
                        s_lists[i] = summary;
                        break;
                    }
                }
            }
            /* Re-apply any still-pending local PATCH overrides so UI doesn't flicker. */
            for (size_t i = 0; i < s_list_patch_count; ++i) {
                const size_t qidx = (s_list_patch_head + i) % JOT_LIST_PATCH_Q_MAX;
                const jot_list_patch_op_t *op = &s_list_patch_q[qidx];
                if (strcmp(op->list_id, target_id) == 0) {
                    const int eidx = find_list_entry_locked(op->entry_id);
                    if (eidx >= 0) {
                        s_list_entries[eidx].done = op->target_done;
                        s_list_entries[eidx].patch_pending = true;
                    }
                }
            }
            if (s_list_patch_count > 0) {
                sync_active_list_counts_locked();
            }
            s_lists_snap->lists_rev++;
        } else if (!s_abort_op_req) {
            strlcpy(s_lists_snap->detail_error_msg,
                    err_msg[0] ? err_msg : "Failed loading list",
                    sizeof(s_lists_snap->detail_error_msg));
        }
        s_lists_snap->entries_rev++;
    }
    unlock_state();
    free(tmp);
}

static void enqueue_cmd(jot_cmd_type_t type, uint8_t index);

static void do_lists_patch_one(void)
{
    jot_list_patch_op_t op;
    bool have_op = false;
    lock_state();
    if (s_list_patch_q && s_list_patch_count > 0) {
        op = s_list_patch_q[s_list_patch_head];
        s_list_patch_head = (s_list_patch_head + 1) % JOT_LIST_PATCH_Q_MAX;
        s_list_patch_count--;
        have_op = true;
    }
    unlock_state();
    if (!have_op) {
        return;
    }

    jot_config_t cfg;
    char err_msg[JOT_ERR_MSG_MAX] = {};
    int status = 0;
    jot_list_entry_t updated;
    memset(&updated, 0, sizeof(updated));
    esp_err_t err = ESP_FAIL;

    if (!prepare_history_net(&cfg)) {
        strlcpy(err_msg, "Network or token unavailable", sizeof(err_msg));
        err = ESP_FAIL;
    } else {
        /* Pass NULL abort_flag so closing the overlay never drops Brad's check/uncheck. */
        err = jot_client_patch_entry_done(
            s_client, &cfg, op.entry_id, op.target_done, NULL,
            &updated, &status, err_msg, sizeof(err_msg));
        mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    }

    bool more_queued = false;
    lock_state();
    if (s_lists_snap) {
        const bool has_more_for_entry = has_pending_patch_for_entry_locked(op.entry_id);
        const bool same_list = (strcmp(s_lists_snap->active_list_id, op.list_id) == 0);
        const int eidx = same_list ? find_list_entry_locked(op.entry_id) : -1;

        if (err == ESP_OK) {
            if (eidx >= 0 && !has_more_for_entry) {
                if (updated.id[0]) {
                    s_list_entries[eidx] = updated;
                } else {
                    s_list_entries[eidx].done = op.target_done;
                }
                s_list_entries[eidx].patch_pending = false;
                sync_active_list_counts_locked();
                s_lists_snap->entries_rev++;
                s_lists_snap->lists_rev++;
            }
            if (same_list && !has_more_for_entry) {
                s_lists_snap->detail_error_msg[0] = '\0';
            }
        } else {
            const char *msg = err_msg[0] ? err_msg : "Failed updating item";
            if (eidx >= 0 && !has_more_for_entry) {
                s_list_entries[eidx].done = op.prev_done;
                s_list_entries[eidx].patch_pending = false;
                reposition_toggled_entry_locked(eidx, op.prev_done);
                sync_active_list_counts_locked();
            }
            if (same_list) {
                strlcpy(s_lists_snap->detail_error_msg, msg,
                        sizeof(s_lists_snap->detail_error_msg));
            }
            post_notice_locked(msg, true);
            s_lists_snap->entries_rev++;
            s_lists_snap->lists_rev++;
        }
        s_lists_snap->pending_patch_count = (uint16_t)s_list_patch_count;
        more_queued = (s_list_patch_count > 0);
    }
    unlock_state();

    if (more_queued) {
        enqueue_cmd(CMD_LISTS_PATCH_ENTRY, 0);
    }
}

static void jot_worker_task(void *arg)
{
    (void)arg;
    log_mem("worker_started");

    jot_cmd_t cmd;
    while (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) == pdTRUE) {
        if (cmd.type == CMD_EXIT) {
            break;
        }
        switch (cmd.type) {
        case CMD_AUTO_INIT:
            load_config_from_nvs();
            load_history_from_nvs();
            if (!s_cfg.token[0]) {
                (void)do_import_from_sd(true);
            }
            if (atomic_load(&s_jot_active)) {
                (void)net_session_acquire(
                    NET_CLIENT_JOT, s_cfg.auto_ts ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI);
            }
            break;
        case CMD_RECORD_START:
            do_record_start(false);
            break;
        case CMD_RETRY_TRANSCRIBE:
            do_transcribe_wav(false);
            break;
        case CMD_SEND_CAPTURE:
            do_send_capture();
            break;
        case CMD_REFRESH_NOTE:
            do_refresh_note();
            break;
        case CMD_UNDO_OUTCOME:
            do_undo_outcome(cmd.index);
            break;
        case CMD_KEEP_NOTE:
            do_keep_note();
            break;
        case CMD_IMPORT_SD:
            (void)do_import_from_sd(false);
            break;
        case CMD_HEALTH_CHECK: {
            jot_health_t health;
            (void)jot_backend_run_health_check(&health);
            break;
        }
        case CMD_HIST_REFRESH:
            do_history_refresh(cmd.seq);
            break;
        case CMD_HIST_UNDO:
            do_history_undo(cmd.seq, cmd.index);
            break;
        case CMD_HIST_KEEP:
            do_history_keep(cmd.seq);
            break;
        case CMD_BOT_POLL_STATE:
            do_bot_poll_state(true);
            break;
        case CMD_BOT_FETCH_CHAT:
            do_bot_fetch_chat(cmd.index);
            break;
        case CMD_BOT_RECORD_START:
            do_record_start(true);
            break;
        case CMD_BOT_RETRY_TRANSCRIBE:
            do_transcribe_wav(true);
            break;
        case CMD_BOT_SEND_MESSAGE:
            do_bot_send_message(cmd.index != 0);
            break;
        case CMD_BOT_CLOSE:
            jot_client_close(s_client);
            free_wav_buffer();
            break;
        case CMD_LISTS_FETCH:
            do_lists_fetch();
            break;
        case CMD_LISTS_FETCH_DETAIL:
            do_lists_fetch_detail();
            break;
        case CMD_LISTS_PATCH_ENTRY:
            do_lists_patch_one();
            break;
        default:
            break;
        }
    }

    jot_client_close(s_client);
    free_wav_buffer();
    log_mem("worker_exit");
    s_worker_task = NULL;
    xEventGroupSetBits(s_events, JOT_WORKER_DONE_BIT);
    vTaskDelete(NULL);
}

static void enqueue_cmd(jot_cmd_type_t type, uint8_t index)
{
    if (!s_cmd_queue) {
        return;
    }
    jot_cmd_t cmd = { .type = type, .index = index, .seq = 0 };
    (void)xQueueSend(s_cmd_queue, &cmd, 0);
}

static void enqueue_hist_cmd(jot_cmd_type_t type, uint32_t seq, uint8_t index)
{
    if (!s_cmd_queue || seq == 0) {
        return;
    }
    jot_cmd_t cmd = { .type = type, .index = index, .seq = seq };
    (void)xQueueSend(s_cmd_queue, &cmd, 0);
}

esp_err_t jot_backend_start(void)
{
    if (s_worker_task) {
        return ESP_OK;
    }
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }
    if (!s_cmd_queue) {
        s_cmd_queue = xQueueCreate(24, sizeof(jot_cmd_t));
    }
    if (!s_events) {
        s_events = xEventGroupCreate();
    }
    if (!s_snap) {
        s_snap = (jot_snapshot_t *)heap_caps_calloc(1, sizeof(jot_snapshot_t),
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_snap) {
            s_snap = (jot_snapshot_t *)calloc(1, sizeof(jot_snapshot_t));
        }
    }
    if (!s_client) {
        s_client = jot_client_create();
    }
    if (!s_mutex || !s_cmd_queue || !s_events || !s_snap || !s_client) {
        return ESP_ERR_NO_MEM;
    }

    xEventGroupClearBits(s_events, JOT_WORKER_DONE_BIT);
    s_stop_record_req = false;
    s_cancel_record_req = false;
    s_abort_op_req = false;
    load_config_from_nvs();
    lock_state();
    memset(s_snap, 0, sizeof(*s_snap));
    publish_config_locked();
    unlock_state();

    /* Immediately request Wi-Fi (+ Tailscale) on app open without waiting for Record. */
    (void)net_session_acquire(
        NET_CLIENT_JOT, s_cfg.auto_ts ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI);

    if (xTaskCreatePinnedToCore(
            jot_worker_task, "jot_wrk", JOT_WORKER_STACK_BYTES,
            NULL, JOT_WORKER_PRIO, &s_worker_task, PRO_CPU_NUM) != pdPASS) {
        s_worker_task = NULL;
        (void)net_session_release(NET_CLIENT_JOT, NET_SESSION_DEFAULT_LINGER_MS);
        return ESP_ERR_NO_MEM;
    }

    atomic_store(&s_jot_active, true);
    enqueue_cmd(CMD_AUTO_INIT, 0);
    return ESP_OK;
}

esp_err_t jot_backend_resume(void)
{
    if (!s_snap || !s_cmd_queue || !s_events) {
        return jot_backend_start();
    }
    if (!s_client) {
        s_client = jot_client_create();
        if (!s_client) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* Re-acquire network lease immediately (cancels 25 s linger if still warm). */
    (void)net_session_acquire(
        NET_CLIENT_JOT, s_cfg.auto_ts ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI);
    atomic_store(&s_jot_active, true);

    if (!s_worker_task) {
        xEventGroupClearBits(s_events, JOT_WORKER_DONE_BIT);
        s_stop_record_req = false;
        s_cancel_record_req = false;
        s_abort_op_req = false;
        /* Preserve s_snap (including unsent REVIEW draft), s_history, s_bot_snap, s_lists_snap! */
        if (xTaskCreatePinnedToCore(
                jot_worker_task, "jot_wrk", JOT_WORKER_STACK_BYTES,
                NULL, JOT_WORKER_PRIO, &s_worker_task, PRO_CPU_NUM) != pdPASS) {
            s_worker_task = NULL;
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void jot_backend_pause(void)
{
    atomic_store(&s_jot_active, false);
    if (s_worker_task) {
        lock_state();
        const bool recording = (s_snap && s_snap->state == JOT_STATE_RECORDING) ||
                               atomic_load(&s_bot_rec_active);
        unlock_state();
        if (recording) {
            s_cancel_record_req = true;
            for (int i = 0; i < 50 && audio_session_get_owner() == AUDIO_OWNER_JOT; ++i) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
        s_abort_op_req = true;
        jot_cmd_t exit_cmd = { .type = CMD_EXIT, .index = 0, .seq = 0 };
        (void)xQueueSend(s_cmd_queue, &exit_cmd, pdMS_TO_TICKS(100));
        (void)xEventGroupWaitBits(s_events, JOT_WORKER_DONE_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(2000));
    }
    (void)net_session_release(NET_CLIENT_JOT, NET_SESSION_DEFAULT_LINGER_MS);
}

void jot_backend_stop(void)
{
    atomic_store(&s_jot_active, false);
    if (s_worker_task) {
        s_cancel_record_req = true;
        s_abort_op_req = true;
        jot_cmd_t exit_cmd = { .type = CMD_EXIT, .index = 0, .seq = 0 };
        (void)xQueueSend(s_cmd_queue, &exit_cmd, pdMS_TO_TICKS(100));
        (void)xEventGroupWaitBits(s_events, JOT_WORKER_DONE_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(4000));
    }
    (void)net_session_release(NET_CLIENT_JOT, NET_SESSION_DEFAULT_LINGER_MS);
    jot_client_destroy(s_client);
    s_client = NULL;
    free_wav_buffer();
    lock_state();
    free(s_history);
    s_history = NULL;
    s_current_note_seq = 0;
    free(s_bot_msgs);
    s_bot_msgs = NULL;
    s_bot_msg_count = 0;
    free(s_bot_snap);
    s_bot_snap = NULL;
    s_bot_oldest_at[0] = '\0';
    s_bot_prev_unread = -1;
    s_bot_prev_open_turns = 0;
    free(s_lists_snap);
    s_lists_snap = NULL;
    free(s_lists);
    s_lists = NULL;
    s_list_count = 0;
    free(s_list_entries);
    s_list_entries = NULL;
    s_list_entry_count = 0;
    free(s_list_patch_q);
    s_list_patch_q = NULL;
    s_list_patch_head = 0;
    s_list_patch_count = 0;
    s_list_detail_req_id[0] = '\0';
    unlock_state();
    atomic_store(&s_bot_poll_queued, false);
    atomic_store(&s_bot_rec_active, false);
    s_client_ref[0] = '\0';
}

void jot_backend_get_snapshot(jot_snapshot_t *out)
{
    if (!out) {
        return;
    }
    if (!s_snap) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock_state();
    *out = *s_snap;
    unlock_state();
    out->elapsed_ms = (uint32_t)atomic_load(&s_elapsed_ms);
    out->audio_level = (uint8_t)atomic_load(&s_audio_level);
    out->progress_pct = (uint8_t)atomic_load(&s_progress_pct);
    out->progress_stage = (jot_progress_stage_t)atomic_load(&s_progress_stage);
}

void jot_backend_record_start(void)
{
    enqueue_cmd(CMD_RECORD_START, 0);
}

void jot_backend_record_stop(void)
{
    s_stop_record_req = true;
}

void jot_backend_record_cancel(void)
{
    s_cancel_record_req = true;
}

void jot_backend_cancel_op(void)
{
    s_abort_op_req = true;
}

void jot_backend_retry_transcribe(void)
{
    enqueue_cmd(CMD_RETRY_TRANSCRIBE, 0);
}

void jot_backend_discard_to_idle(void)
{
    free_wav_buffer();
    jot_client_close(s_client);
    s_client_ref[0] = '\0';
    atomic_store(&s_elapsed_ms, 0);
    atomic_store(&s_audio_level, 0);
    lock_state();
    s_snap->transcript[0] = '\0';
    memset(&s_snap->note, 0, sizeof(s_snap->note));
    s_snap->error_msg[0] = '\0';
    s_snap->error_is_auth = false;
    s_snap->error_is_wifi = false;
    s_snap->last_http_status = 0;
    s_current_note_seq = 0;
    set_state_locked(s_cfg.token[0] ? JOT_STATE_IDLE : JOT_STATE_SETUP_NEEDED);
    unlock_state();
}

void jot_backend_update_transcript(const char *text)
{
    if (!s_snap || !text) {
        return;
    }
    lock_state();
    strlcpy(s_snap->transcript, text, sizeof(s_snap->transcript));
    s_snap->state_rev++;
    unlock_state();
}

void jot_backend_send_capture(void)
{
    enqueue_cmd(CMD_SEND_CAPTURE, 0);
}

void jot_backend_back_to_review(void)
{
    lock_state();
    set_state_locked(JOT_STATE_REVIEW);
    unlock_state();
}

void jot_backend_refresh_note(void)
{
    enqueue_cmd(CMD_REFRESH_NOTE, 0);
}

void jot_backend_undo_outcome(uint8_t index)
{
    enqueue_cmd(CMD_UNDO_OUTCOME, index);
}

void jot_backend_keep_note(void)
{
    enqueue_cmd(CMD_KEEP_NOTE, 0);
}

void jot_backend_import_sd(void)
{
    enqueue_cmd(CMD_IMPORT_SD, 0);
}

size_t jot_backend_get_history(jot_history_entry_t *out, size_t max_entries)
{
    if (!out || max_entries == 0) {
        return 0;
    }
    size_t n = 0;
    lock_state();
    if (s_history) {
        const size_t total = (s_hist_meta.count <= JOT_HISTORY_MAX) ? s_hist_meta.count : JOT_HISTORY_MAX;
        for (size_t i = 0; i < total && n < max_entries; ++i) {
            if (s_history[i].seq == 0) {
                continue;
            }
            out[n++] = s_history[i];
        }
    }
    unlock_state();

    /* Sort newest first (highest seq first); max 12 items so insertion sort is trivial. */
    for (size_t i = 1; i < n; ++i) {
        jot_history_entry_t key = out[i];
        size_t j = i;
        while (j > 0 && out[j - 1].seq < key.seq) {
            out[j] = out[j - 1];
            --j;
        }
        out[j] = key;
    }
    return n;
}

void jot_backend_refresh_history_note(uint32_t seq)
{
    enqueue_hist_cmd(CMD_HIST_REFRESH, seq, 0);
}

void jot_backend_undo_history_outcome(uint32_t seq, uint8_t outcome_idx)
{
    enqueue_hist_cmd(CMD_HIST_UNDO, seq, outcome_idx);
}

void jot_backend_keep_history_note(uint32_t seq)
{
    enqueue_hist_cmd(CMD_HIST_KEEP, seq, 0);
}

esp_err_t jot_backend_save_token(const char *token)
{
    jot_config_t updated;
    lock_state();
    updated = s_cfg;
    unlock_state();

    if (token) {
        strlcpy(updated.token, token, sizeof(updated.token));
        sanitize_token_inplace(updated.token);
    } else {
        updated.token[0] = '\0';
    }

    esp_err_t err = persist_config_to_nvs(&updated);
    if (err == ESP_OK) {
        lock_state();
        s_cfg = updated;
        publish_config_locked();
        if (s_snap->state == JOT_STATE_SETUP_NEEDED && s_cfg.token[0]) {
            set_state_locked(JOT_STATE_IDLE);
        } else if (!s_cfg.token[0] && s_snap->state == JOT_STATE_IDLE) {
            set_state_locked(JOT_STATE_SETUP_NEEDED);
        }
        post_notice_locked(s_cfg.token[0] ? "Token saved" : "Token cleared", false);
        unlock_state();
    }
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    return err;
}

esp_err_t jot_backend_clear_token(void)
{
    return jot_backend_save_token("");
}

esp_err_t jot_backend_get_token_status(bool *out_set, size_t *out_len)
{
    if (out_set) {
        *out_set = false;
    }
    if (out_len) {
        *out_len = 0;
    }
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(JOT_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    size_t required = 0;
    err = nvs_get_str(h, JOT_NVS_KEY_TOKEN, NULL, &required);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    const size_t len = (required > 0) ? (required - 1) : 0;
    if (out_set) {
        *out_set = (len > 0);
    }
    if (out_len) {
        *out_len = len;
    }
    return ESP_OK;
}

esp_err_t jot_backend_set_token_only(const char *raw_token, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!raw_token) {
        return ESP_ERR_INVALID_ARG;
    }

    char token[JOT_TOKEN_MAX + 64];
    const size_t raw_len = strlen(raw_token);
    if (raw_len >= sizeof(token)) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(token, raw_token, raw_len + 1);
    sanitize_token_inplace(token);

    const size_t len = strlen(token);
    if (len == 0) {
        mbedtls_platform_zeroize(token, sizeof(token));
        return ESP_ERR_INVALID_ARG;
    }
    if (len >= JOT_TOKEN_MAX) {
        mbedtls_platform_zeroize(token, sizeof(token));
        return ESP_ERR_INVALID_SIZE;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)token[i];
        if (c < 0x20 || c == 0x7F) {
            mbedtls_platform_zeroize(token, sizeof(token));
            return ESP_ERR_INVALID_ARG;
        }
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(JOT_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, JOT_NVS_KEY_TOKEN, token);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }

    if (err == ESP_OK) {
        lock_state();
        if (s_snap != NULL) {
            memcpy(s_cfg.token, token, len + 1);
            publish_config_locked();
            if (s_snap->state == JOT_STATE_SETUP_NEEDED) {
                set_state_locked(JOT_STATE_IDLE);
            }
            post_notice_locked("Token saved", false);
        }
        unlock_state();
        if (out_len) {
            *out_len = len;
        }
    }

    mbedtls_platform_zeroize(token, sizeof(token));
    return err;
}

esp_err_t jot_backend_save_server(const char *host, uint16_t port, const char *fallback_ip)
{
    jot_config_t updated;
    lock_state();
    updated = s_cfg;
    unlock_state();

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

    esp_err_t err = persist_config_to_nvs(&updated);
    if (err == ESP_OK) {
        lock_state();
        s_cfg = updated;
        publish_config_locked();
        post_notice_locked("Server settings saved", false);
        unlock_state();
    }
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    return err;
}

void jot_backend_get_effective_server(
    char *host, size_t host_size, uint16_t *port, char *fallback_ip, size_t ip_size)
{
    jot_config_t cfg;
    if (s_snap != NULL && s_mutex != NULL) {
        copy_cfg_snapshot(&cfg);
    } else {
        read_config_nvs_into(&cfg);
    }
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

esp_err_t jot_backend_run_health_check(jot_health_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_health_running, &expected, true)) {
        memset(out, 0, sizeof(*out));
        strlcpy(out->summary, "Checking...", sizeof(out->summary));
        strlcpy(out->detail, "Health check already running", sizeof(out->detail));
        return ESP_ERR_INVALID_STATE;
    }

    if (s_snap != NULL && s_mutex != NULL) {
        lock_state();
        s_snap->health_state = JOT_HEALTH_CHECKING;
        strlcpy(s_snap->health_summary, "Checking...", sizeof(s_snap->health_summary));
        s_snap->health_detail[0] = '\0';
        s_snap->health_rev++;
        unlock_state();
    }

    jot_config_t cfg;
    if (s_snap != NULL && s_mutex != NULL) {
        copy_cfg_snapshot(&cfg);
    } else {
        read_config_nvs_into(&cfg);
    }

    esp_err_t err = jot_client_check_health(&cfg, &s_abort_op_req, out);
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));

    if (s_snap != NULL && s_mutex != NULL) {
        lock_state();
        s_snap->health_state = out->ok ? JOT_HEALTH_OK : JOT_HEALTH_ERROR;
        strlcpy(s_snap->health_summary, out->summary, sizeof(s_snap->health_summary));
        strlcpy(s_snap->health_detail, out->detail, sizeof(s_snap->health_detail));
        s_snap->health_rev++;
        unlock_state();
    }

    atomic_store(&s_health_running, false);
    return err;
}

void jot_backend_request_health_check(void)
{
    if (atomic_load(&s_health_running)) {
        return;
    }
    enqueue_cmd(CMD_HEALTH_CHECK, 0);
}

void jot_backend_bot_open(void)
{
    lock_state();
    if (!ensure_bot_alloc_locked()) {
        unlock_state();
        return;
    }
    s_bot_snap->active = true;
    s_bot_snap->chat_error_msg[0] = '\0';
    s_bot_snap->msgs_rev++;
    s_bot_snap->state_rev++;
    const bool need_initial = !s_bot_snap->loaded_once;
    unlock_state();

    s_abort_op_req = false;
    enqueue_cmd(CMD_BOT_FETCH_CHAT, need_initial ? 0 : 1);
    jot_backend_bot_poll_state();
}

void jot_backend_bot_close(void)
{
    bool rec = atomic_load(&s_bot_rec_active);
    if (rec) {
        s_cancel_record_req = true;
        for (int i = 0; i < 50 && audio_session_get_owner() == AUDIO_OWNER_JOT; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    s_abort_op_req = true;
    lock_state();
    if (s_bot_snap) {
        s_bot_snap->active = false;
        s_bot_snap->loading_initial = false;
        s_bot_snap->loading_older = false;
        s_bot_snap->loading_recent = false;
        if (s_bot_snap->composer == JOT_BOT_UI_RECORDING ||
                s_bot_snap->composer == JOT_BOT_UI_TRANSCRIBING ||
                s_bot_snap->composer == JOT_BOT_UI_SENDING) {
            set_bot_composer_locked(JOT_BOT_UI_IDLE);
        }
    }
    unlock_state();
    atomic_store(&s_bot_poll_queued, false);
    enqueue_cmd(CMD_BOT_CLOSE, 0);
}

void jot_backend_bot_get_snapshot(jot_bot_snapshot_t *out)
{
    if (!out) {
        return;
    }
    lock_state();
    if (s_bot_snap) {
        *out = *s_bot_snap;
    } else {
        memset(out, 0, sizeof(*out));
    }
    unlock_state();
    out->elapsed_ms = (uint32_t)atomic_load(&s_elapsed_ms);
    out->audio_level = (uint8_t)atomic_load(&s_audio_level);
    out->progress_pct = (uint8_t)atomic_load(&s_progress_pct);
    out->progress_stage = (jot_progress_stage_t)atomic_load(&s_progress_stage);
}

size_t jot_backend_bot_get_messages(jot_bot_message_t *out, size_t max_msgs)
{
    if (!out || max_msgs == 0) {
        return 0;
    }
    size_t n = 0;
    lock_state();
    if (s_bot_msgs && s_bot_msg_count > 0) {
        n = s_bot_msg_count < max_msgs ? s_bot_msg_count : max_msgs;
        memcpy(out, s_bot_msgs, n * sizeof(jot_bot_message_t));
    }
    unlock_state();
    return n;
}

void jot_backend_bot_poll_state(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_bot_poll_queued, &expected, true)) {
        return;
    }
    enqueue_cmd(CMD_BOT_POLL_STATE, 0);
}

void jot_backend_bot_fetch_latest(void)
{
    enqueue_cmd(CMD_BOT_FETCH_CHAT, 0);
}

void jot_backend_bot_load_older(void)
{
    enqueue_cmd(CMD_BOT_FETCH_CHAT, 2);
}

void jot_backend_bot_record_start(void)
{
    lock_state();
    if (s_bot_snap) {
        strlcpy(s_bot_send_draft_reply_to, s_bot_snap->reply_to_id,
                sizeof(s_bot_send_draft_reply_to));
    }
    unlock_state();
    enqueue_cmd(CMD_BOT_RECORD_START, 0);
}

void jot_backend_bot_record_stop(void)
{
    s_stop_record_req = true;
}

void jot_backend_bot_record_cancel(void)
{
    s_cancel_record_req = true;
}

void jot_backend_bot_cancel_op(void)
{
    s_abort_op_req = true;
}

void jot_backend_bot_retry_transcribe(void)
{
    enqueue_cmd(CMD_BOT_RETRY_TRANSCRIBE, 0);
}

void jot_backend_bot_set_reply_to(const char *question_id)
{
    lock_state();
    if (s_bot_snap) {
        strlcpy(s_bot_snap->reply_to_id, question_id ? question_id : "",
                sizeof(s_bot_snap->reply_to_id));
        strlcpy(s_bot_send_draft_reply_to, s_bot_snap->reply_to_id,
                sizeof(s_bot_send_draft_reply_to));
        s_bot_snap->composer_rev++;
    }
    unlock_state();
}

void jot_backend_bot_update_draft(const char *text, bool mark_spoken)
{
    lock_state();
    if (!ensure_bot_alloc_locked()) {
        unlock_state();
        return;
    }
    strlcpy(s_bot_snap->draft_text, text ? text : "", sizeof(s_bot_snap->draft_text));
    if (!mark_spoken) {
        s_bot_snap->draft_spoken = false;
        s_bot_snap->transcription_id[0] = '\0';
    }
    if (s_bot_snap->draft_text[0]) {
        set_bot_composer_locked(JOT_BOT_UI_REVIEW);
    } else {
        set_bot_composer_locked(JOT_BOT_UI_IDLE);
    }
    unlock_state();
}

void jot_backend_bot_send_draft(void)
{
    enqueue_cmd(CMD_BOT_SEND_MESSAGE, 0);
}

void jot_backend_bot_send_option(const char *question_id, const char *option_text)
{
    if (!option_text || !option_text[0]) {
        return;
    }
    lock_state();
    if (!ensure_bot_alloc_locked()) {
        unlock_state();
        return;
    }
    strlcpy(s_bot_opt_reply_to, question_id ? question_id : "", sizeof(s_bot_opt_reply_to));
    strlcpy(s_bot_opt_body, option_text, sizeof(s_bot_opt_body));
    set_bot_composer_locked(JOT_BOT_UI_SENDING);
    unlock_state();
    enqueue_cmd(CMD_BOT_SEND_MESSAGE, 1);
}

void jot_backend_bot_discard_draft(void)
{
    lock_state();
    if (s_bot_snap) {
        s_bot_snap->draft_text[0] = '\0';
        s_bot_snap->draft_spoken = false;
        s_bot_snap->transcription_id[0] = '\0';
        s_bot_snap->reply_to_id[0] = '\0';
        s_bot_send_draft_reply_to[0] = '\0';
        s_bot_snap->error_msg[0] = '\0';
        s_bot_snap->error_is_auth = false;
        s_bot_snap->error_is_wifi = false;
        s_bot_snap->last_http_status = 0;
        set_bot_composer_locked(JOT_BOT_UI_IDLE);
    }
    unlock_state();
}

void jot_backend_bot_back_to_review(void)
{
    lock_state();
    if (s_bot_snap) {
        set_bot_composer_locked(JOT_BOT_UI_REVIEW);
    }
    unlock_state();
}

void jot_backend_lists_open(void)
{
    lock_state();
    if (!ensure_lists_alloc_locked()) {
        unlock_state();
        return;
    }
    s_lists_snap->active = true;
    s_lists_snap->in_detail = false;
    s_lists_snap->active_list_id[0] = '\0';
    s_lists_snap->lists_error_msg[0] = '\0';
    s_lists_snap->detail_error_msg[0] = '\0';
    s_lists_snap->lists_rev++;
    s_lists_snap->entries_rev++;
    unlock_state();

    s_abort_op_req = false;
    enqueue_cmd(CMD_LISTS_FETCH, 0);
}

void jot_backend_lists_close(void)
{
    lock_state();
    if (s_lists_snap) {
        s_lists_snap->active = false;
        s_lists_snap->in_detail = false;
        s_lists_snap->loading_lists = false;
        s_lists_snap->loading_detail = false;
    }
    unlock_state();
}

void jot_backend_lists_refresh(void)
{
    s_abort_op_req = false;
    enqueue_cmd(CMD_LISTS_FETCH, 0);
}

void jot_backend_lists_open_detail(const char *list_id)
{
    if (!list_id || !list_id[0]) {
        return;
    }
    lock_state();
    if (!ensure_lists_alloc_locked()) {
        unlock_state();
        return;
    }
    s_lists_snap->in_detail = true;
    strlcpy(s_lists_snap->active_list_id, list_id, sizeof(s_lists_snap->active_list_id));
    strlcpy(s_list_detail_req_id, list_id, sizeof(s_list_detail_req_id));
    memset(&s_lists_snap->active_list, 0, sizeof(s_lists_snap->active_list));
    if (s_lists) {
        for (size_t i = 0; i < s_list_count; ++i) {
            if (strcmp(s_lists[i].id, list_id) == 0) {
                s_lists_snap->active_list = s_lists[i];
                break;
            }
        }
    }
    s_list_entry_count = 0;
    s_lists_snap->entry_count = 0;
    s_lists_snap->detail_loaded_once = false;
    s_lists_snap->loading_detail = true;
    s_lists_snap->detail_error_msg[0] = '\0';
    s_lists_snap->entries_rev++;
    unlock_state();

    s_abort_op_req = false;
    enqueue_cmd(CMD_LISTS_FETCH_DETAIL, 0);
}

void jot_backend_lists_close_detail(void)
{
    lock_state();
    if (s_lists_snap) {
        s_lists_snap->in_detail = false;
        s_lists_snap->active_list_id[0] = '\0';
        s_lists_snap->loading_detail = false;
        s_lists_snap->detail_error_msg[0] = '\0';
        s_lists_snap->entries_rev++;
        s_lists_snap->lists_rev++;
    }
    unlock_state();
}

void jot_backend_lists_refresh_detail(void)
{
    bool has_id = false;
    lock_state();
    if (s_lists_snap && s_lists_snap->in_detail && s_lists_snap->active_list_id[0]) {
        strlcpy(s_list_detail_req_id, s_lists_snap->active_list_id, sizeof(s_list_detail_req_id));
        has_id = true;
    }
    unlock_state();
    if (has_id) {
        s_abort_op_req = false;
        enqueue_cmd(CMD_LISTS_FETCH_DETAIL, 0);
    }
}

void jot_backend_lists_set_entry_done(const char *entry_id, bool done)
{
    if (!entry_id || !entry_id[0]) {
        return;
    }
    bool need_enqueue = false;
    lock_state();
    if (!ensure_lists_alloc_locked() || !s_lists_snap->in_detail) {
        unlock_state();
        return;
    }
    const int eidx = find_list_entry_locked(entry_id);
    if (eidx < 0) {
        unlock_state();
        return;
    }
    const bool prev_done = s_list_entries[eidx].done;
    if (prev_done == done) {
        unlock_state();
        return;
    }
    if (s_list_patch_count >= JOT_LIST_PATCH_Q_MAX) {
        post_notice_locked("Too many pending updates - wait a moment", true);
        unlock_state();
        return;
    }

    const size_t tail = (s_list_patch_head + s_list_patch_count) % JOT_LIST_PATCH_Q_MAX;
    jot_list_patch_op_t *op = &s_list_patch_q[tail];
    strlcpy(op->list_id, s_lists_snap->active_list_id, sizeof(op->list_id));
    strlcpy(op->entry_id, entry_id, sizeof(op->entry_id));
    op->target_done = done;
    op->prev_done = prev_done;
    need_enqueue = (s_list_patch_count == 0);
    s_list_patch_count++;

    s_list_entries[eidx].done = done;
    s_list_entries[eidx].patch_pending = true;
    reposition_toggled_entry_locked(eidx, done);
    sync_active_list_counts_locked();
    s_lists_snap->pending_patch_count = (uint16_t)s_list_patch_count;
    s_lists_snap->detail_error_msg[0] = '\0';
    s_lists_snap->entries_rev++;
    s_lists_snap->lists_rev++;
    unlock_state();

    if (need_enqueue) {
        enqueue_cmd(CMD_LISTS_PATCH_ENTRY, 0);
    }
}

void jot_backend_lists_get_snapshot(jot_lists_snapshot_t *out)
{
    if (!out) {
        return;
    }
    lock_state();
    if (s_lists_snap) {
        *out = *s_lists_snap;
    } else {
        memset(out, 0, sizeof(*out));
    }
    unlock_state();
}

size_t jot_backend_lists_get_summaries(jot_list_summary_t *out, size_t max_lists)
{
    if (!out || max_lists == 0) {
        return 0;
    }
    size_t n = 0;
    lock_state();
    if (s_lists && s_list_count > 0) {
        n = s_list_count < max_lists ? s_list_count : max_lists;
        memcpy(out, s_lists, n * sizeof(jot_list_summary_t));
    }
    unlock_state();
    return n;
}

size_t jot_backend_lists_get_entries(jot_list_entry_t *out, size_t max_entries)
{
    if (!out || max_entries == 0) {
        return 0;
    }
    size_t n = 0;
    lock_state();
    if (s_list_entries && s_list_entry_count > 0) {
        n = s_list_entry_count < max_entries ? s_list_entry_count : max_entries;
        memcpy(out, s_list_entries, n * sizeof(jot_list_entry_t));
    }
    unlock_state();
    return n;
}

bool jot_backend_is_active(void)
{
    return atomic_load(&s_jot_active);
}

esp_err_t jot_backend_get_stt_config(jot_config_t *out_cfg)
{
    if (!out_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    if (atomic_load(&s_jot_active) && s_mutex != NULL) {
        lock_state();
        *out_cfg = s_cfg;
        unlock_state();
        return ESP_OK;
    }
    read_config_nvs_into(out_cfg);
    return ESP_OK;
}

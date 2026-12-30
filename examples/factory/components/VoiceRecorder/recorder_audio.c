/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "recorder_audio.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "audio_session.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "factory_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "storage_service.h"

static const char *TAG = "recorder_audio";

#define SD_RECORDINGS_DIR     STORAGE_SERVICE_MOUNT_POINT "/recordings"
#define SPIFFS_BASE_DIR       FACTORY_SPIFFS_MOUNT_POINT
#define SPIFFS_PARTITION_LBL  "storage"

#define REC_NVS_NAMESPACE     "vrec"
#define REC_NVS_KEY_MIC_AG    "mic_ag"
#define REC_NVS_KEY_MIC_DG    "mic_dg"
#define REC_NVS_KEY_PLAY_VOL  "play_vol"
#define REC_NVS_KEY_PLAY_BST  "play_bst"

#define REC_SAMPLE_RATE       CODEC_VOICE_SAMPLE_RATE
#define REC_BIT_WIDTH         CODEC_DEFAULT_BIT_WIDTH
#define REC_TDM_SLOTS         CODEC_VOICE_INPUT_CHANNELS
#define REC_MIC1_SLOT         0
#define REC_MIC2_SLOT         2
#define REC_MIC_ANALOG_DEF_IX 8     /* 36.0 dB (ES7210 GAIN_36DB; avoids es7210 get_db(33.0) quirk) */
#define REC_MIC_DIGITAL_DEF   6.0f  /* ES7210 ADC1/2 direct digital boost (+6.0 dB) */
#define REC_MIC_DIGITAL_MIN   0.0f
#define REC_MIC_DIGITAL_MAX   24.0f
#define REC_PLAY_VOL_DEF      90    /* ES8311 default speaker volume (%) */
#define REC_PLAY_BOOST_DEF    12.0f /* Default soft-limited voice playback boost (+12 dB) */
#define REC_PLAY_BOOST_MIN    0.0f
#define REC_PLAY_BOOST_MAX    24.0f
#define REC_PLAY_DAC_TRIM_DB  2.5f  /* Compensate ES8311 hw_gain (2.39 dB) so 100% = 0 dB (0xBF) */
#define REC_SETTLE_READS      8     /* ~85 ms discard while ES7210 MICBIAS/HPF settles */
#define REC_READ_FRAMES       256
#define REC_RING_BYTES        (256 * 1024) /* Power of two: ~5.46s @ 24kHz mono 16-bit */
#define REC_RING_MASK         (REC_RING_BYTES - 1)
#define REC_SPIFFS_RESERVE    (96 * 1024)
#define REC_SPIFFS_MIN_FREE   (160 * 1024)
#define REC_WRITE_CHUNK       4096

#define PLAY_CHUNK_FRAMES     512

/* Valid ES7210 analog PGA gain steps avoiding es7210.c get_db(33.0)->30dB quirk. */
static const float k_mic_analog_steps[] = {
    0.0f, 6.0f, 12.0f, 18.0f, 24.0f, 27.0f, 30.0f, 34.5f, 36.0f, 37.5f,
};
#define MIC_ANALOG_STEP_COUNT ((int)(sizeof(k_mic_analog_steps) / sizeof(k_mic_analog_steps[0])))

enum {
    EVT_REC_CAP_READY = BIT0,
    EVT_REC_CAP_FAIL  = BIT1,
    EVT_REC_CAP_DONE  = BIT2,
    EVT_REC_WR_DONE   = BIT3,

    EVT_PLAY_RUN      = BIT4,
    EVT_PLAY_STOP     = BIT5,
    EVT_PLAY_PAUSED   = BIT6,
    EVT_PLAY_DONE     = BIT7,
};

typedef enum {
    IO_CMD_SCAN = 1,
    IO_CMD_DELETE,
    IO_CMD_EXIT,
} io_cmd_type_t;

typedef struct {
    io_cmd_type_t type;
    char path[RECORDER_PATH_MAX];
} io_cmd_t;

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint32_t data_offset;
    uint32_t data_size;
} wav_info_t;

static EventGroupHandle_t s_events = NULL;
static SemaphoreHandle_t s_mutex = NULL;
static QueueHandle_t s_io_queue = NULL;
static TaskHandle_t s_io_task = NULL;

static atomic_int s_state = RECORDER_STATE_IDLE;
static atomic_uint s_elapsed_ms = 0;
static atomic_uint s_duration_ms = 0;
static atomic_uint s_peak_level = 0;
static atomic_uint s_scan_gen = 0;
static atomic_bool s_rec_stop_req = false;
static atomic_bool s_rec_write_abort = false;
static atomic_int s_seek_target_ms = -1;

/* User-adjustable audio settings (stored in tenths of dB where fractional). */
static bool s_settings_loaded = false;
static atomic_int s_mic_analog_idx = REC_MIC_ANALOG_DEF_IX;
static atomic_int s_mic_digital_db_x10 = (int)(REC_MIC_DIGITAL_DEF * 10.0f);
static atomic_int s_play_boost_db_x10 = (int)(REC_PLAY_BOOST_DEF * 10.0f);
static atomic_int s_play_vol = REC_PLAY_VOL_DEF;
static atomic_uint s_rec_gain_gen = 0;

static int find_nearest_analog_idx(float db)
{
    int best = REC_MIC_ANALOG_DEF_IX;
    float best_diff = 1e9f;
    for (int i = 0; i < MIC_ANALOG_STEP_COUNT; ++i) {
        const float diff = fabsf(k_mic_analog_steps[i] - db);
        if (diff < best_diff) {
            best_diff = diff;
            best = i;
        }
    }
    return best;
}

static void save_settings_to_nvs(void)
{
    nvs_handle_t h = 0;
    if (nvs_open(REC_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    const int idx = atomic_load(&s_mic_analog_idx);
    const int16_t ag_x10 = (int16_t)lroundf(k_mic_analog_steps[idx] * 10.0f);
    const int16_t dg_x10 = (int16_t)atomic_load(&s_mic_digital_db_x10);
    const int16_t vol = (int16_t)atomic_load(&s_play_vol);
    const int16_t bst_x10 = (int16_t)atomic_load(&s_play_boost_db_x10);

    (void)nvs_set_i16(h, REC_NVS_KEY_MIC_AG, ag_x10);
    (void)nvs_set_i16(h, REC_NVS_KEY_MIC_DG, dg_x10);
    (void)nvs_set_i16(h, REC_NVS_KEY_PLAY_VOL, vol);
    (void)nvs_set_i16(h, REC_NVS_KEY_PLAY_BST, bst_x10);
    (void)nvs_commit(h);
    nvs_close(h);
}

static void load_settings_from_nvs(void)
{
    if (s_settings_loaded) {
        return;
    }
    s_settings_loaded = true;

    int ag_idx = REC_MIC_ANALOG_DEF_IX;
    int dg_x10 = (int)lroundf(REC_MIC_DIGITAL_DEF * 10.0f);
    int vol = REC_PLAY_VOL_DEF;
    int bst_x10 = (int)lroundf(REC_PLAY_BOOST_DEF * 10.0f);

    nvs_handle_t h = 0;
    if (nvs_open(REC_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        int16_t v = 0;
        if (nvs_get_i16(h, REC_NVS_KEY_MIC_AG, &v) == ESP_OK) {
            ag_idx = find_nearest_analog_idx((float)v / 10.0f);
        }
        if (nvs_get_i16(h, REC_NVS_KEY_MIC_DG, &v) == ESP_OK) {
            int clamped = (int)v;
            if (clamped < (int)(REC_MIC_DIGITAL_MIN * 10.0f)) {
                clamped = (int)(REC_MIC_DIGITAL_MIN * 10.0f);
            } else if (clamped > (int)(REC_MIC_DIGITAL_MAX * 10.0f)) {
                clamped = (int)(REC_MIC_DIGITAL_MAX * 10.0f);
            }
            dg_x10 = clamped;
        }
        if (nvs_get_i16(h, REC_NVS_KEY_PLAY_VOL, &v) == ESP_OK) {
            int clamped = (int)v;
            if (clamped < 0) {
                clamped = 0;
            } else if (clamped > 100) {
                clamped = 100;
            }
            vol = clamped;
        }
        if (nvs_get_i16(h, REC_NVS_KEY_PLAY_BST, &v) == ESP_OK) {
            int clamped = (int)v;
            if (clamped < (int)(REC_PLAY_BOOST_MIN * 10.0f)) {
                clamped = (int)(REC_PLAY_BOOST_MIN * 10.0f);
            } else if (clamped > (int)(REC_PLAY_BOOST_MAX * 10.0f)) {
                clamped = (int)(REC_PLAY_BOOST_MAX * 10.0f);
            }
            bst_x10 = clamped;
        }
        nvs_close(h);
    }

    atomic_store(&s_mic_analog_idx, ag_idx);
    atomic_store(&s_mic_digital_db_x10, dg_x10);
    atomic_store(&s_play_vol, vol);
    atomic_store(&s_play_boost_db_x10, bst_x10);
    (void)session_codec_volume_set(vol, NULL);

    ESP_LOGI(TAG, "Loaded audio settings: mic_analog=%.1fdB mic_dig=+%.1fdB play_vol=%d%% play_boost=+%.1fdB",
             (double)k_mic_analog_steps[ag_idx], (double)dg_x10 / 10.0,
             vol, (double)bst_x10 / 10.0);
}

/* Ring buffer shared between capture task (producer) and writer task (consumer). */
static uint8_t *s_ring_buf = NULL;
static atomic_size_t s_ring_head = 0;
static atomic_size_t s_ring_tail = 0;

/* Protected by s_mutex. */
static recorder_entry_t s_entries[RECORDER_MAX_ENTRIES];
static size_t s_entry_count = 0;
static recorder_storage_t s_preferred_storage = RECORDER_STORAGE_NONE;
static char s_active_path[RECORDER_PATH_MAX];
static char s_last_saved_path[RECORDER_PATH_MAX];
static char s_notice_text[RECORDER_NOTICE_MAX];
static bool s_notice_pending = false;
static bool s_notice_is_error = false;

static void post_notice(const char *msg, bool is_error)
{
    if (!s_mutex || !msg) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strlcpy(s_notice_text, msg, sizeof(s_notice_text));
    s_notice_is_error = is_error;
    s_notice_pending = true;
    xSemaphoreGive(s_mutex);
}

static void set_active_path(const char *path)
{
    if (!s_mutex) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (path) {
        strlcpy(s_active_path, path, sizeof(s_active_path));
    } else {
        s_active_path[0] = '\0';
    }
    xSemaphoreGive(s_mutex);
}

static bool is_sd_path(const char *path)
{
    return path && strncmp(path, STORAGE_SERVICE_MOUNT_POINT "/",
                           sizeof(STORAGE_SERVICE_MOUNT_POINT)) == 0;
}

static bool has_wav_extension(const char *name)
{
    if (!name) {
        return false;
    }
    const char *dot = strrchr(name, '.');
    return dot && strcasecmp(dot, ".wav") == 0;
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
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

static void build_wav_header(uint8_t hdr[44], uint32_t sample_rate,
                             uint16_t channels, uint16_t bits, uint32_t data_bytes)
{
    const uint32_t byte_rate = sample_rate * channels * (bits / 8);
    const uint16_t block_align = channels * (bits / 8);

    memcpy(hdr + 0, "RIFF", 4);
    write_le32(hdr + 4, 36 + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    write_le32(hdr + 16, 16);
    write_le16(hdr + 20, 1); /* PCM */
    write_le16(hdr + 22, channels);
    write_le32(hdr + 24, sample_rate);
    write_le32(hdr + 28, byte_rate);
    write_le16(hdr + 32, block_align);
    write_le16(hdr + 34, bits);
    memcpy(hdr + 36, "data", 4);
    write_le32(hdr + 40, data_bytes);
}

static bool parse_wav_file(FILE *f, wav_info_t *info)
{
    uint8_t riff[12];
    if (fseek(f, 0, SEEK_SET) != 0 || fread(riff, 1, 12, f) != 12) {
        return false;
    }
    if (memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        return false;
    }

    bool have_fmt = false;
    bool have_data = false;
    memset(info, 0, sizeof(*info));

    for (int iter = 0; iter < 32 && !(have_fmt && have_data); ++iter) {
        uint8_t chdr[8];
        if (fread(chdr, 1, 8, f) != 8) {
            break;
        }
        const uint32_t chunk_size = read_le32(chdr + 4);
        const long chunk_start = ftell(f);
        if (chunk_start < 0) {
            break;
        }

        if (memcmp(chdr, "fmt ", 4) == 0 && chunk_size >= 16) {
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, f) != 16) {
                return false;
            }
            const uint16_t audio_fmt = read_le16(fmt + 0);
            info->channels = read_le16(fmt + 2);
            info->sample_rate = read_le32(fmt + 4);
            info->bits_per_sample = read_le16(fmt + 14);
            if (audio_fmt != 1 || info->bits_per_sample != 16 ||
                (info->channels != 1 && info->channels != 2) ||
                info->sample_rate < 8000 || info->sample_rate > 48000) {
                return false;
            }
            have_fmt = true;
        } else if (memcmp(chdr, "data", 4) == 0) {
            info->data_offset = (uint32_t)chunk_start;
            info->data_size = chunk_size;
            have_data = true;
            break;
        }

        /* Advance to next chunk (chunks are 2-byte aligned). */
        const uint32_t skip = chunk_size + (chunk_size & 1U);
        if (fseek(f, chunk_start + (long)skip, SEEK_SET) != 0) {
            break;
        }
    }

    return have_fmt && have_data && info->data_size > 0;
}

static uint32_t compute_duration_ms(const wav_info_t *info)
{
    const uint64_t bytes_per_sec =
        (uint64_t)info->sample_rate * info->channels * (info->bits_per_sample / 8);
    if (bytes_per_sec == 0) {
        return 0;
    }
    return (uint32_t)(((uint64_t)info->data_size * 1000ULL) / bytes_per_sec);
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
    const double db = 20.0 * log10(rms + 1e-6); /* ~ -60 dB .. 0 dB */
    double norm = (db + 58.0) / 54.0;
    if (norm < 0.0) {
        norm = 0.0;
    } else if (norm > 1.0) {
        norm = 1.0;
    }
    return (uint8_t)(norm * 100.0);
}

static void update_peak_level(uint8_t level)
{
    unsigned cur = atomic_load(&s_peak_level);
    while (level > cur && !atomic_compare_exchange_weak(&s_peak_level, &cur, level)) {
    }
}

static int compare_entries_desc(const void *a, const void *b)
{
    const recorder_entry_t *ea = (const recorder_entry_t *)a;
    const recorder_entry_t *eb = (const recorder_entry_t *)b;
    return strcasecmp(eb->name, ea->name);
}

static void scan_directory(const char *dir_path, recorder_storage_t storage,
                           recorder_entry_t *list, size_t *count)
{
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return;
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL && *count < RECORDER_MAX_ENTRIES) {
        if (ent->d_name[0] == '.' || !has_wav_extension(ent->d_name)) {
            continue;
        }
        /* Ignore files in SPIFFS subdirectories like fonts/ */
        if (storage == RECORDER_STORAGE_SPIFFS && strchr(ent->d_name, '/') != NULL) {
            continue;
        }
        char full_path[RECORDER_PATH_MAX];
        const int n = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full_path)) {
            continue;
        }
        struct stat st;
        if (stat(full_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 44) {
            continue;
        }
        FILE *f = fopen(full_path, "rb");
        if (!f) {
            continue;
        }
        wav_info_t info;
        const bool ok = parse_wav_file(f, &info);
        fclose(f);
        if (!ok) {
            continue;
        }

        recorder_entry_t *dst = &list[*count];
        memset(dst, 0, sizeof(*dst));
        strlcpy(dst->path, full_path, sizeof(dst->path));
        strlcpy(dst->name, ent->d_name, sizeof(dst->name));
        dst->duration_ms = compute_duration_ms(&info);
        dst->size_bytes = (uint32_t)st.st_size;
        dst->sample_rate = info.sample_rate;
        dst->channels = info.channels;
        dst->storage = storage;
        (*count)++;
    }
    closedir(dir);
}

static void perform_scan(void)
{
    recorder_entry_t *tmp = heap_caps_calloc(RECORDER_MAX_ENTRIES, sizeof(recorder_entry_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) {
        tmp = calloc(RECORDER_MAX_ENTRIES, sizeof(recorder_entry_t));
    }
    if (!tmp) {
        return;
    }

    size_t count = 0;
    recorder_storage_t preferred = RECORDER_STORAGE_NONE;

    storage_service_lease_t lease = {};
    if (storage_service_acquire(&lease) == ESP_OK) {
        preferred = RECORDER_STORAGE_SD;
        scan_directory(SD_RECORDINGS_DIR, RECORDER_STORAGE_SD, tmp, &count);
        storage_service_release(&lease);
    }

    if (esp_spiffs_mounted(SPIFFS_PARTITION_LBL)) {
        if (preferred == RECORDER_STORAGE_NONE) {
            preferred = RECORDER_STORAGE_SPIFFS;
        }
        scan_directory(SPIFFS_BASE_DIR, RECORDER_STORAGE_SPIFFS, tmp, &count);
    }

    if (count > 1) {
        qsort(tmp, count, sizeof(recorder_entry_t), compare_entries_desc);
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memcpy(s_entries, tmp, count * sizeof(recorder_entry_t));
    s_entry_count = count;
    s_preferred_storage = preferred;
    xSemaphoreGive(s_mutex);

    free(tmp);
    atomic_fetch_add(&s_scan_gen, 1);
    ESP_LOGI(TAG, "Scanned %u recordings (preferred=%d)", (unsigned)count, (int)preferred);
}

static void perform_delete(const char *path)
{
    if (!path || !path[0]) {
        return;
    }

    char active[RECORDER_PATH_MAX] = {};
    recorder_audio_get_active_path(active, sizeof(active));
    if (active[0] && strcmp(active, path) == 0) {
        recorder_audio_stop_playback();
    }

    storage_service_lease_t lease = {};
    const bool use_sd = is_sd_path(path);
    if (use_sd && storage_service_acquire(&lease) != ESP_OK) {
        post_notice("SD card unavailable", true);
        return;
    }

    const int rc = unlink(path);
    if (use_sd) {
        storage_service_release(&lease);
    }

    if (rc == 0) {
        ESP_LOGI(TAG, "Deleted recording: %s", path);
        post_notice("Recording deleted", false);
    } else {
        ESP_LOGW(TAG, "Delete failed (%s): errno=%d", path, errno);
        post_notice("Could not delete file", true);
    }
    perform_scan();
}

static void io_worker_task(void *arg)
{
    (void)arg;
    io_cmd_t cmd;
    while (xQueueReceive(s_io_queue, &cmd, portMAX_DELAY) == pdTRUE) {
        if (cmd.type == IO_CMD_EXIT) {
            break;
        }
        if (cmd.type == IO_CMD_SCAN) {
            perform_scan();
        } else if (cmd.type == IO_CMD_DELETE) {
            perform_delete(cmd.path);
        }
    }
    s_io_task = NULL;
    vTaskDelete(NULL);
}

static bool build_next_recording_path(const char *dir, char *out_path, size_t out_len)
{
    struct stat st;
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    if (tm_now.tm_year + 1900 >= 2024) {
        for (int suffix = 0; suffix < 100; ++suffix) {
            int n;
            if (suffix == 0) {
                n = snprintf(out_path, out_len, "%s/REC_%04d%02d%02d_%02d%02d%02d.wav",
                             dir, tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
            } else {
                n = snprintf(out_path, out_len, "%s/REC_%04d%02d%02d_%02d%02d%02d_%d.wav",
                             dir, tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, suffix);
            }
            if (n > 0 && (size_t)n < out_len && stat(out_path, &st) != 0) {
                return true;
            }
        }
    }

    for (int idx = 1; idx <= 9999; ++idx) {
        const int n = snprintf(out_path, out_len, "%s/REC_%04d.wav", dir, idx);
        if (n > 0 && (size_t)n < out_len && stat(out_path, &st) != 0) {
            return true;
        }
    }
    return false;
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

/* C1-smooth soft-knee limiter: linear up to |y| <= knee, smoothly saturates toward ceiling. */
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

static void rec_capture_task(void *arg)
{
    (void)arg;
    const size_t raw_bytes = REC_READ_FRAMES * REC_TDM_SLOTS * sizeof(int16_t);
    int16_t *raw = heap_caps_malloc(raw_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t *mono = heap_caps_malloc(REC_READ_FRAMES * sizeof(int16_t),
                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    bool acquired = false;

    if (!raw || !mono) {
        ESP_LOGE(TAG, "Capture buffer allocation failed");
        post_notice("Out of memory", true);
        xEventGroupSetBits(s_events, EVT_REC_CAP_FAIL | EVT_REC_CAP_DONE);
        goto cleanup;
    }

    esp_err_t ret = audio_session_acquire(AUDIO_OWNER_VOICE_RECORDER);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Audio session busy for recording: %s", esp_err_to_name(ret));
        post_notice("Audio device busy", true);
        xEventGroupSetBits(s_events, EVT_REC_CAP_FAIL | EVT_REC_CAP_DONE);
        goto cleanup;
    }
    acquired = true;

    unsigned applied_gain_gen = atomic_load(&s_rec_gain_gen);
    float analog_db = k_mic_analog_steps[atomic_load(&s_mic_analog_idx)];
    float digital_db = (float)atomic_load(&s_mic_digital_db_x10) / 10.0f;

    ret = session_codec_init();
    if (ret == ESP_OK) {
        ret = session_codec_set_voice_fs(
            REC_SAMPLE_RATE,
            REC_BIT_WIDTH,
            REC_TDM_SLOTS,
            ES7210_TDM_ALL_SLOTS_MASK,
            ES7210_PHYSICAL_FRONT_MIC_MASK
        );
    }
    if (ret == ESP_OK) {
        /* Mute speaker DAC output while capturing so PA noise does not bleed into mics. */
        (void)session_codec_mute_set(true);
        ret = session_codec_set_in_channel_gain(ES7210_PHYSICAL_FRONT_MIC_MASK, analog_db);
    }
    if (ret == ESP_OK) {
        ret = session_codec_set_adc_digital_gain(ES7210_PHYSICAL_FRONT_MIC_MASK, digital_db);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Configure ES7210 capture failed: %s", esp_err_to_name(ret));
        post_notice("Microphone init failed", true);
        xEventGroupSetBits(s_events, EVT_REC_CAP_FAIL | EVT_REC_CAP_DONE);
        goto cleanup;
    }

    ESP_LOGI(TAG, "Capture active: %u Hz, %u-bit, TDM slots 0+2 (MIC1+MIC2), analog=+%.1fdB, digital=+%.1fdB",
             (unsigned)REC_SAMPLE_RATE, (unsigned)REC_BIT_WIDTH,
             (double)analog_db, (double)digital_db);

    /* Discard initial ADC startup frames while MICBIAS and HPF settle. */
    for (int i = 0; i < REC_SETTLE_READS && !atomic_load(&s_rec_stop_req); ++i) {
        size_t discard_bytes = 0;
        (void)session_i2s_read(raw, raw_bytes, &discard_bytes, 1000);
    }

    xEventGroupSetBits(s_events, EVT_REC_CAP_READY);

    uint64_t captured_frames = 0;
    int32_t session_peak = 0;
    while (!atomic_load(&s_rec_stop_req) && !atomic_load(&s_rec_write_abort)) {
        const unsigned cur_gen = atomic_load(&s_rec_gain_gen);
        if (cur_gen != applied_gain_gen) {
            applied_gain_gen = cur_gen;
            analog_db = k_mic_analog_steps[atomic_load(&s_mic_analog_idx)];
            digital_db = (float)atomic_load(&s_mic_digital_db_x10) / 10.0f;
            (void)session_codec_set_in_channel_gain(ES7210_PHYSICAL_FRONT_MIC_MASK, analog_db);
            (void)session_codec_set_adc_digital_gain(ES7210_PHYSICAL_FRONT_MIC_MASK, digital_db);
            ESP_LOGI(TAG, "Updated live capture gain: analog=+%.1fdB, digital=+%.1fdB",
                     (double)analog_db, (double)digital_db);
        }

        size_t bytes_read = 0;
        ret = session_i2s_read(raw, raw_bytes, &bytes_read, 1000);
        if (ret != ESP_OK || bytes_read < raw_bytes) {
            if (atomic_load(&s_rec_stop_req)) {
                break;
            }
            ESP_LOGW(TAG, "I2S read failed: %s (%u bytes)", esp_err_to_name(ret),
                     (unsigned)bytes_read);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        for (size_t i = 0; i < REC_READ_FRAMES; ++i) {
            const int32_t m1 = raw[i * REC_TDM_SLOTS + REC_MIC1_SLOT];
            const int32_t m2 = raw[i * REC_TDM_SLOTS + REC_MIC2_SLOT];
            /* Sum both in-phase front mics without /2 attenuation (+6 dB coherent speech gain),
             * softly limiting only extreme peaks above -1.9 dBFS (0.80) to avoid flat-top clipping. */
            const int32_t sum = m1 + m2;
            const int16_t s = (sum >= -26214 && sum <= 26214)
                                  ? (int16_t)sum
                                  : soft_limit_norm((float)sum / 32768.0f, 0.80f, 0.98f);
            mono[i] = s;
            const int32_t mag = s < 0 ? -(int32_t)s : (int32_t)s;
            if (mag > session_peak) {
                session_peak = mag;
            }
        }

        update_peak_level(pcm_to_level(mono, REC_READ_FRAMES));

        const size_t mono_bytes = REC_READ_FRAMES * sizeof(int16_t);
        const size_t head = atomic_load_explicit(&s_ring_head, memory_order_relaxed);
        const size_t tail = atomic_load_explicit(&s_ring_tail, memory_order_acquire);
        const size_t used = head - tail;
        const size_t free_space = REC_RING_BYTES - used;

        if (free_space >= mono_bytes) {
            const size_t first = REC_RING_BYTES - (head & REC_RING_MASK);
            if (first >= mono_bytes) {
                memcpy(s_ring_buf + (head & REC_RING_MASK), mono, mono_bytes);
            } else {
                memcpy(s_ring_buf + (head & REC_RING_MASK), mono, first);
                memcpy(s_ring_buf, (const uint8_t *)mono + first, mono_bytes - first);
            }
            atomic_store_explicit(&s_ring_head, head + mono_bytes, memory_order_release);
            captured_frames += REC_READ_FRAMES;
            atomic_store(&s_elapsed_ms,
                         (uint32_t)((captured_frames * 1000ULL) / REC_SAMPLE_RATE));
        } else {
            ESP_LOGW(TAG, "Recording ring buffer overflow");
        }
    }

    ESP_LOGI(TAG, "Capture finished: %llu frames, peak=%ld/32768",
             (unsigned long long)captured_frames, (long)session_peak);

cleanup:
    if (acquired) {
        (void)session_codec_dev_stop();
        (void)audio_session_release(AUDIO_OWNER_VOICE_RECORDER);
    }
    free(mono);
    free(raw);
    atomic_store(&s_peak_level, 0);
    xEventGroupSetBits(s_events, EVT_REC_CAP_DONE);
    vTaskDelete(NULL);
}

static void rec_writer_task(void *arg)
{
    (void)arg;
    storage_service_lease_t lease = {};
    bool have_sd = false;
    FILE *file = NULL;
    char path[RECORDER_PATH_MAX] = {};
    uint8_t *io_buf = NULL;
    uint32_t data_bytes = 0;
    uint32_t max_data_bytes = UINT32_MAX - 1024;
    bool hit_space_limit = false;
    bool write_failed = false;

    const EventBits_t cap_bits = xEventGroupWaitBits(
        s_events, EVT_REC_CAP_READY | EVT_REC_CAP_FAIL,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(2000)
    );
    if (!(cap_bits & EVT_REC_CAP_READY) || (cap_bits & EVT_REC_CAP_FAIL)) {
        atomic_store(&s_rec_write_abort, true);
        goto finish;
    }

    if (storage_service_acquire(&lease) == ESP_OK) {
        have_sd = true;
        mkdir(SD_RECORDINGS_DIR, 0775);
        if (!build_next_recording_path(SD_RECORDINGS_DIR, path, sizeof(path))) {
            storage_service_release(&lease);
            have_sd = false;
        }
    }

    if (!have_sd) {
        if (!esp_spiffs_mounted(SPIFFS_PARTITION_LBL)) {
            post_notice("No storage available", true);
            atomic_store(&s_rec_write_abort, true);
            goto finish;
        }
        size_t total = 0;
        size_t used = 0;
        if (esp_spiffs_info(SPIFFS_PARTITION_LBL, &total, &used) != ESP_OK ||
            total <= used || (total - used) < REC_SPIFFS_MIN_FREE) {
            post_notice("Internal storage full", true);
            atomic_store(&s_rec_write_abort, true);
            goto finish;
        }
        max_data_bytes = (uint32_t)(total - used - REC_SPIFFS_RESERVE);
        if (!build_next_recording_path(SPIFFS_BASE_DIR, path, sizeof(path))) {
            post_notice("Cannot create filename", true);
            atomic_store(&s_rec_write_abort, true);
            goto finish;
        }
    }

    file = fopen(path, "wb");
    if (!file) {
        ESP_LOGE(TAG, "Failed to open %s (errno=%d)", path, errno);
        post_notice("Cannot open file", true);
        atomic_store(&s_rec_write_abort, true);
        goto finish;
    }

    set_active_path(path);
    uint8_t header[44];
    build_wav_header(header, REC_SAMPLE_RATE, 1, REC_BIT_WIDTH, 0);
    if (fwrite(header, 1, sizeof(header), file) != sizeof(header)) {
        write_failed = true;
        atomic_store(&s_rec_write_abort, true);
        goto finish;
    }

    io_buf = heap_caps_malloc(REC_WRITE_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!io_buf) {
        io_buf = malloc(REC_WRITE_CHUNK);
    }
    if (!io_buf) {
        write_failed = true;
        atomic_store(&s_rec_write_abort, true);
        goto finish;
    }

    ESP_LOGI(TAG, "Recording to %s (%s)", path, have_sd ? "SD" : "SPIFFS");

    for (;;) {
        const size_t head = atomic_load_explicit(&s_ring_head, memory_order_acquire);
        const size_t tail = atomic_load_explicit(&s_ring_tail, memory_order_relaxed);
        const size_t avail = head - tail;
        const bool cap_done =
            (xEventGroupGetBits(s_events) & EVT_REC_CAP_DONE) != 0;

        if (avail == 0) {
            if (cap_done) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (!cap_done && avail < 2048) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        size_t to_write = avail > REC_WRITE_CHUNK ? REC_WRITE_CHUNK : avail;
        to_write &= ~(size_t)1U; /* Keep 16-bit sample alignment */
        if (to_write == 0) {
            if (cap_done) {
                break;
            }
            continue;
        }

        if (data_bytes + to_write > max_data_bytes) {
            to_write = (max_data_bytes > data_bytes) ? ((max_data_bytes - data_bytes) & ~(size_t)1U) : 0;
            hit_space_limit = true;
            atomic_store(&s_rec_stop_req, true);
        }

        if (to_write > 0) {
            const size_t first = REC_RING_BYTES - (tail & REC_RING_MASK);
            if (first >= to_write) {
                memcpy(io_buf, s_ring_buf + (tail & REC_RING_MASK), to_write);
            } else {
                memcpy(io_buf, s_ring_buf + (tail & REC_RING_MASK), first);
                memcpy(io_buf + first, s_ring_buf, to_write - first);
            }
            atomic_store_explicit(&s_ring_tail, tail + to_write, memory_order_release);

            if (fwrite(io_buf, 1, to_write, file) != to_write) {
                ESP_LOGE(TAG, "WAV write failed at %lu bytes", (unsigned long)data_bytes);
                write_failed = true;
                atomic_store(&s_rec_write_abort, true);
                break;
            }
            data_bytes += (uint32_t)to_write;
        } else {
            atomic_store_explicit(&s_ring_tail, head, memory_order_release);
            if (cap_done) {
                break;
            }
        }
    }

finish:
    /* Ensure capture task is completely finished before freeing the ring buffer. */
    xEventGroupWaitBits(s_events, EVT_REC_CAP_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(2500));

    free(io_buf);
    if (s_ring_buf) {
        heap_caps_free(s_ring_buf);
        s_ring_buf = NULL;
    }

    bool saved = false;
    if (file) {
        if (!write_failed && data_bytes >= (REC_SAMPLE_RATE * 2 / 10)) {
            uint8_t final_hdr[44];
            build_wav_header(final_hdr, REC_SAMPLE_RATE, 1, REC_BIT_WIDTH, data_bytes);
            if (fseek(file, 0, SEEK_SET) == 0 &&
                fwrite(final_hdr, 1, sizeof(final_hdr), file) == sizeof(final_hdr) &&
                fflush(file) == 0) {
                saved = true;
            }
        }
        fclose(file);
        file = NULL;

        if (!saved && path[0]) {
            unlink(path);
        }
    }

    if (have_sd) {
        storage_service_release(&lease);
    }

    set_active_path(NULL);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (saved) {
        strlcpy(s_last_saved_path, path, sizeof(s_last_saved_path));
    } else {
        s_last_saved_path[0] = '\0';
    }
    xSemaphoreGive(s_mutex);

    if (saved) {
        const char *base = strrchr(path, '/');
        char msg[RECORDER_NOTICE_MAX];
        if (hit_space_limit) {
            snprintf(msg, sizeof(msg), "Storage full - saved %s", base ? base + 1 : path);
        } else {
            snprintf(msg, sizeof(msg), "Saved %s", base ? base + 1 : path);
        }
        post_notice(msg, false);
        ESP_LOGI(TAG, "Saved %s (%lu bytes)", path, (unsigned long)(data_bytes + 44));
        recorder_audio_request_scan();
    } else if (write_failed) {
        post_notice("Write error - recording lost", true);
    } else if (path[0] && !atomic_load(&s_rec_write_abort)) {
        post_notice("Recording too short", false);
    }

    atomic_store(&s_state, RECORDER_STATE_IDLE);
    xEventGroupSetBits(s_events, EVT_REC_WR_DONE);
    vTaskDelete(NULL);
}

static void play_task(void *arg)
{
    char *path = (char *)arg;
    storage_service_lease_t lease = {};
    const bool use_sd = is_sd_path(path);
    bool have_lease = false;
    FILE *file = NULL;
    int16_t *pcm = NULL;
    bool owns_codec = false;

    if (use_sd) {
        if (storage_service_acquire(&lease) != ESP_OK) {
            post_notice("SD card unavailable", true);
            goto done;
        }
        have_lease = true;
    }

    file = fopen(path, "rb");
    if (!file) {
        ESP_LOGW(TAG, "Cannot open %s for playback", path);
        post_notice("File not found", true);
        goto done;
    }

    wav_info_t info;
    if (!parse_wav_file(file, &info)) {
        ESP_LOGW(TAG, "Unsupported WAV header in %s", path);
        post_notice("Unsupported WAV file", true);
        goto done;
    }

    const uint32_t frame_bytes = info.channels * sizeof(int16_t);
    const uint32_t duration_ms = compute_duration_ms(&info);
    atomic_store(&s_duration_ms, duration_ms);
    atomic_store(&s_elapsed_ms, 0);
    set_active_path(path);

    if (fseek(file, (long)info.data_offset, SEEK_SET) != 0) {
        post_notice("Read error", true);
        goto done;
    }

    /* Allocate stereo output buffer; mono reads occupy the first half and expand in-place. */
    const size_t stereo_buf_bytes = PLAY_CHUNK_FRAMES * 2 * sizeof(int16_t);
    pcm = heap_caps_malloc(stereo_buf_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!pcm) {
        pcm = malloc(stereo_buf_bytes);
    }
    if (!pcm) {
        post_notice("Out of memory", true);
        goto done;
    }

    uint32_t data_pos = 0;
    const size_t read_chunk_bytes = PLAY_CHUNK_FRAMES * frame_bytes;

    ESP_LOGI(TAG, "Playing %s (%lu Hz, %uch, %lu ms)", path,
             (unsigned long)info.sample_rate, (unsigned)info.channels,
             (unsigned long)duration_ms);

    while (data_pos < info.data_size) {
        EventBits_t flags = xEventGroupGetBits(s_events);
        if (flags & EVT_PLAY_STOP) {
            break;
        }

        while (!(flags & (EVT_PLAY_RUN | EVT_PLAY_STOP))) {
            if (owns_codec) {
                (void)session_codec_set_dac_gain_offset_db(0.0f);
                (void)session_codec_dev_stop();
                (void)audio_session_release(AUDIO_OWNER_VOICE_RECORDER);
                owns_codec = false;
            }
            atomic_store(&s_peak_level, 0);
            atomic_store(&s_state, RECORDER_STATE_PAUSED);
            xEventGroupSetBits(s_events, EVT_PLAY_PAUSED);
            xEventGroupWaitBits(s_events, EVT_PLAY_RUN | EVT_PLAY_STOP,
                                pdFALSE, pdFALSE, portMAX_DELAY);
            flags = xEventGroupClearBits(s_events, EVT_PLAY_PAUSED);
        }
        if (flags & EVT_PLAY_STOP) {
            break;
        }

        /* Handle seek request if any. */
        const int seek_ms = atomic_exchange(&s_seek_target_ms, -1);
        if (seek_ms >= 0) {
            uint64_t target_frames = ((uint64_t)seek_ms * info.sample_rate) / 1000ULL;
            uint32_t target_pos = (uint32_t)(target_frames * frame_bytes);
            if (target_pos > info.data_size) {
                target_pos = info.data_size;
            }
            target_pos -= target_pos % frame_bytes;
            if (fseek(file, (long)(info.data_offset + target_pos), SEEK_SET) == 0) {
                data_pos = target_pos;
                atomic_store(&s_elapsed_ms,
                             (uint32_t)(((uint64_t)(data_pos / frame_bytes) * 1000ULL) /
                                        info.sample_rate));
            }
            if (data_pos >= info.data_size) {
                break;
            }
        }

        if (!owns_codec) {
            esp_err_t ret = audio_session_acquire(AUDIO_OWNER_VOICE_RECORDER);
            if (ret != ESP_OK) {
                post_notice("Speaker busy", true);
                break;
            }
            owns_codec = true;
            ret = session_codec_init();
            if (ret == ESP_OK) {
                (void)session_codec_set_dac_gain_offset_db(REC_PLAY_DAC_TRIM_DB);
                ret = session_codec_set_fs(info.sample_rate, 16, I2S_SLOT_MODE_STEREO);
            }
            if (ret != ESP_OK) {
                (void)session_codec_set_dac_gain_offset_db(0.0f);
                post_notice("Speaker init failed", true);
                break;
            }
            atomic_store(&s_state, RECORDER_STATE_PLAYING);
        }

        const uint32_t remaining = info.data_size - data_pos;
        const size_t want = remaining < read_chunk_bytes ? remaining : read_chunk_bytes;
        const size_t got = fread(pcm, 1, want, file);
        const size_t frames = got / frame_bytes;
        if (frames == 0) {
            break;
        }
        data_pos += (uint32_t)(frames * frame_bytes);

        const float boost_db = (float)atomic_load(&s_play_boost_db_x10) / 10.0f;
        const bool apply_boost = (boost_db > 0.05f);
        const float boost_gain = apply_boost ? powf(10.0f, boost_db / 20.0f) : 1.0f;
        const float boost_scale = boost_gain / 32768.0f;

        /* Board has a single speaker on ES8311: duplicate mono to L+R backwards in-place. */
        if (info.channels == 1) {
            for (size_t i = frames; i-- > 0;) {
                int16_t s = pcm[i];
                if (apply_boost) {
                    s = soft_limit_norm((float)s * boost_scale, 0.65f, 0.96f);
                }
                pcm[2 * i] = s;
                pcm[2 * i + 1] = s;
            }
            update_peak_level(pcm_to_level(pcm, frames * 2));
        } else {
            for (size_t i = 0; i < frames; ++i) {
                int16_t mix = (int16_t)(((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2);
                if (apply_boost) {
                    mix = soft_limit_norm((float)mix * boost_scale, 0.65f, 0.96f);
                }
                pcm[2 * i] = mix;
                pcm[2 * i + 1] = mix;
            }
            update_peak_level(pcm_to_level(pcm, frames * 2));
        }

        const size_t out_bytes = frames * 2 * sizeof(int16_t);
        size_t written = 0;
        if (session_i2s_write(pcm, out_bytes, &written, 1000) != ESP_OK) {
            ESP_LOGW(TAG, "I2S playback write failed");
            post_notice("Playback error", true);
            break;
        }

        atomic_store(&s_elapsed_ms,
                     (uint32_t)(((uint64_t)(data_pos / frame_bytes) * 1000ULL) / info.sample_rate));
    }

done:
    if (owns_codec) {
        (void)session_codec_set_dac_gain_offset_db(0.0f);
        (void)session_codec_dev_stop();
        (void)audio_session_release(AUDIO_OWNER_VOICE_RECORDER);
    }
    free(pcm);
    if (file) {
        fclose(file);
    }
    if (have_lease) {
        storage_service_release(&lease);
    }
    free(path);
    atomic_store(&s_peak_level, 0);
    atomic_store(&s_seek_target_ms, -1);
    atomic_store(&s_state, RECORDER_STATE_IDLE);
    set_active_path(NULL);
    xEventGroupSetBits(s_events, EVT_PLAY_DONE);
    vTaskDelete(NULL);
}

esp_err_t recorder_audio_init(void)
{
    if (!s_events) {
        s_events = xEventGroupCreate();
        ESP_RETURN_ON_FALSE(s_events, ESP_ERR_NO_MEM, TAG, "Event group creation failed");
        xEventGroupSetBits(s_events, EVT_REC_CAP_DONE | EVT_REC_WR_DONE | EVT_PLAY_DONE);
    }
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_mutex, ESP_ERR_NO_MEM, TAG, "Mutex creation failed");
    }
    if (!s_io_queue) {
        s_io_queue = xQueueCreate(8, sizeof(io_cmd_t));
        ESP_RETURN_ON_FALSE(s_io_queue, ESP_ERR_NO_MEM, TAG, "IO queue creation failed");
    }
    if (!s_io_task) {
        const BaseType_t ret = xTaskCreatePinnedToCore(
            io_worker_task, "rec_io", 6 * 1024, NULL, 3, &s_io_task, PRO_CPU_NUM
        );
        ESP_RETURN_ON_FALSE(ret == pdPASS, ESP_ERR_NO_MEM, TAG, "IO task creation failed");
    }
    load_settings_from_nvs();
    return ESP_OK;
}

void recorder_audio_get_settings(recorder_audio_settings_t *out)
{
    if (!out) {
        return;
    }
    load_settings_from_nvs();
    const int idx = atomic_load(&s_mic_analog_idx);
    out->mic_analog_db = k_mic_analog_steps[idx];
    out->mic_digital_db = (float)atomic_load(&s_mic_digital_db_x10) / 10.0f;
    out->playback_volume = session_codec_volume_get();
    out->playback_boost_db = (float)atomic_load(&s_play_boost_db_x10) / 10.0f;
}

float recorder_audio_step_mic_analog_db(int step_delta)
{
    load_settings_from_nvs();
    int idx = atomic_load(&s_mic_analog_idx) + step_delta;
    if (idx < 0) {
        idx = 0;
    } else if (idx >= MIC_ANALOG_STEP_COUNT) {
        idx = MIC_ANALOG_STEP_COUNT - 1;
    }
    atomic_store(&s_mic_analog_idx, idx);
    atomic_fetch_add(&s_rec_gain_gen, 1);
    save_settings_to_nvs();
    return k_mic_analog_steps[idx];
}

float recorder_audio_set_mic_digital_db(float db)
{
    load_settings_from_nvs();
    if (db < REC_MIC_DIGITAL_MIN) {
        db = REC_MIC_DIGITAL_MIN;
    } else if (db > REC_MIC_DIGITAL_MAX) {
        db = REC_MIC_DIGITAL_MAX;
    }
    const int x10 = (int)lroundf(db * 10.0f);
    atomic_store(&s_mic_digital_db_x10, x10);
    atomic_fetch_add(&s_rec_gain_gen, 1);
    save_settings_to_nvs();
    return (float)x10 / 10.0f;
}

int recorder_audio_set_playback_volume(int volume)
{
    load_settings_from_nvs();
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    atomic_store(&s_play_vol, volume);
    (void)session_codec_volume_set(volume, NULL);
    save_settings_to_nvs();
    return volume;
}

float recorder_audio_set_playback_boost_db(float db)
{
    load_settings_from_nvs();
    if (db < REC_PLAY_BOOST_MIN) {
        db = REC_PLAY_BOOST_MIN;
    } else if (db > REC_PLAY_BOOST_MAX) {
        db = REC_PLAY_BOOST_MAX;
    }
    const int x10 = (int)lroundf(db * 10.0f);
    atomic_store(&s_play_boost_db_x10, x10);
    save_settings_to_nvs();
    return (float)x10 / 10.0f;
}

void recorder_audio_reset_settings(void)
{
    s_settings_loaded = true;
    atomic_store(&s_mic_analog_idx, REC_MIC_ANALOG_DEF_IX);
    atomic_store(&s_mic_digital_db_x10, (int)lroundf(REC_MIC_DIGITAL_DEF * 10.0f));
    atomic_store(&s_play_vol, REC_PLAY_VOL_DEF);
    atomic_store(&s_play_boost_db_x10, (int)lroundf(REC_PLAY_BOOST_DEF * 10.0f));
    atomic_fetch_add(&s_rec_gain_gen, 1);
    (void)session_codec_volume_set(REC_PLAY_VOL_DEF, NULL);
    save_settings_to_nvs();
}

void recorder_audio_deinit(void)
{
    (void)recorder_audio_stop_all();
}

esp_err_t recorder_audio_start_record(void)
{
    ESP_RETURN_ON_ERROR(recorder_audio_init(), TAG, "Init failed");
    ESP_RETURN_ON_ERROR(recorder_audio_stop_all(), TAG, "Stop active audio failed");

    s_ring_buf = heap_caps_malloc(REC_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring_buf) {
        post_notice("Out of memory", true);
        return ESP_ERR_NO_MEM;
    }

    atomic_store(&s_ring_head, 0);
    atomic_store(&s_ring_tail, 0);
    atomic_store(&s_rec_stop_req, false);
    atomic_store(&s_rec_write_abort, false);
    atomic_store(&s_elapsed_ms, 0);
    atomic_store(&s_duration_ms, 0);
    atomic_store(&s_peak_level, 0);
    atomic_store(&s_state, RECORDER_STATE_RECORDING);

    xEventGroupClearBits(s_events, EVT_REC_CAP_READY | EVT_REC_CAP_FAIL |
                                   EVT_REC_CAP_DONE | EVT_REC_WR_DONE);

    if (xTaskCreatePinnedToCore(rec_capture_task, "rec_cap", 6 * 1024,
                                NULL, 5, NULL, PRO_CPU_NUM) != pdPASS) {
        heap_caps_free(s_ring_buf);
        s_ring_buf = NULL;
        atomic_store(&s_state, RECORDER_STATE_IDLE);
        xEventGroupSetBits(s_events, EVT_REC_CAP_DONE | EVT_REC_WR_DONE);
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(rec_writer_task, "rec_wr", 6 * 1024,
                                NULL, 4, NULL, PRO_CPU_NUM) != pdPASS) {
        atomic_store(&s_rec_stop_req, true);
        xEventGroupWaitBits(s_events, EVT_REC_CAP_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000));
        heap_caps_free(s_ring_buf);
        s_ring_buf = NULL;
        atomic_store(&s_state, RECORDER_STATE_IDLE);
        xEventGroupSetBits(s_events, EVT_REC_WR_DONE);
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t recorder_audio_stop_record(char *saved_path, size_t path_len)
{
    if (saved_path && path_len > 0) {
        saved_path[0] = '\0';
    }
    if (!s_events) {
        return ESP_OK;
    }
    atomic_store(&s_rec_stop_req, true);
    const EventBits_t bits = xEventGroupWaitBits(
        s_events, EVT_REC_CAP_DONE | EVT_REC_WR_DONE,
        pdFALSE, pdTRUE, pdMS_TO_TICKS(4000)
    );
    if ((bits & (EVT_REC_CAP_DONE | EVT_REC_WR_DONE)) != (EVT_REC_CAP_DONE | EVT_REC_WR_DONE)) {
        return ESP_ERR_TIMEOUT;
    }
    if (saved_path && path_len > 0 && s_mutex) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        strlcpy(saved_path, s_last_saved_path, path_len);
        xSemaphoreGive(s_mutex);
    }
    return ESP_OK;
}

esp_err_t recorder_audio_play(const char *path)
{
    ESP_RETURN_ON_FALSE(path && path[0], ESP_ERR_INVALID_ARG, TAG, "Invalid path");
    ESP_RETURN_ON_ERROR(recorder_audio_init(), TAG, "Init failed");
    ESP_RETURN_ON_ERROR(recorder_audio_stop_all(), TAG, "Stop previous audio failed");

    char *path_copy = strdup(path);
    ESP_RETURN_ON_FALSE(path_copy, ESP_ERR_NO_MEM, TAG, "Out of memory");

    atomic_store(&s_elapsed_ms, 0);
    atomic_store(&s_duration_ms, 0);
    atomic_store(&s_peak_level, 0);
    atomic_store(&s_seek_target_ms, -1);
    atomic_store(&s_state, RECORDER_STATE_PLAYING);

    xEventGroupClearBits(s_events, EVT_PLAY_STOP | EVT_PLAY_PAUSED | EVT_PLAY_DONE);
    xEventGroupSetBits(s_events, EVT_PLAY_RUN);

    if (xTaskCreatePinnedToCore(play_task, "rec_play", 6 * 1024,
                                path_copy, 5, NULL, PRO_CPU_NUM) != pdPASS) {
        free(path_copy);
        atomic_store(&s_state, RECORDER_STATE_IDLE);
        xEventGroupSetBits(s_events, EVT_PLAY_DONE);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t recorder_audio_pause_playback(void)
{
    if (!s_events) {
        return ESP_OK;
    }
    xEventGroupClearBits(s_events, EVT_PLAY_RUN);
    const EventBits_t bits = xEventGroupWaitBits(
        s_events, EVT_PLAY_PAUSED | EVT_PLAY_DONE,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(1500)
    );
    return (bits & (EVT_PLAY_PAUSED | EVT_PLAY_DONE)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t recorder_audio_resume_playback(void)
{
    if (!s_events || (xEventGroupGetBits(s_events) & (EVT_PLAY_STOP | EVT_PLAY_DONE))) {
        return ESP_ERR_INVALID_STATE;
    }
    xEventGroupSetBits(s_events, EVT_PLAY_RUN);
    return ESP_OK;
}

esp_err_t recorder_audio_seek_ms(uint32_t target_ms)
{
    atomic_store(&s_seek_target_ms, (int)target_ms);
    atomic_store(&s_elapsed_ms, target_ms);
    return ESP_OK;
}

esp_err_t recorder_audio_stop_playback(void)
{
    if (!s_events) {
        return ESP_OK;
    }
    xEventGroupSetBits(s_events, EVT_PLAY_STOP);
    const EventBits_t bits = xEventGroupWaitBits(
        s_events, EVT_PLAY_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000)
    );
    if (!(bits & EVT_PLAY_DONE)) {
        return ESP_ERR_TIMEOUT;
    }
    xEventGroupClearBits(s_events, EVT_PLAY_RUN | EVT_PLAY_STOP | EVT_PLAY_PAUSED);
    return ESP_OK;
}

esp_err_t recorder_audio_stop_all(void)
{
    esp_err_t r1 = recorder_audio_stop_record(NULL, 0);
    esp_err_t r2 = recorder_audio_stop_playback();
    return r1 != ESP_OK ? r1 : r2;
}

esp_err_t recorder_audio_request_scan(void)
{
    ESP_RETURN_ON_ERROR(recorder_audio_init(), TAG, "Init failed");
    io_cmd_t cmd = { .type = IO_CMD_SCAN };
    return xQueueSend(s_io_queue, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t recorder_audio_request_delete(const char *path)
{
    ESP_RETURN_ON_FALSE(path && path[0], ESP_ERR_INVALID_ARG, TAG, "Invalid path");
    ESP_RETURN_ON_ERROR(recorder_audio_init(), TAG, "Init failed");
    io_cmd_t cmd = { .type = IO_CMD_DELETE };
    strlcpy(cmd.path, path, sizeof(cmd.path));
    return xQueueSend(s_io_queue, &cmd, pdMS_TO_TICKS(100)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

uint32_t recorder_audio_get_scan_generation(void)
{
    return (uint32_t)atomic_load(&s_scan_gen);
}

size_t recorder_audio_copy_entries(recorder_entry_t *out, size_t max_entries,
                                   recorder_storage_t *preferred_storage)
{
    if (!s_mutex) {
        if (preferred_storage) {
            *preferred_storage = RECORDER_STORAGE_NONE;
        }
        return 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const size_t n = s_entry_count < max_entries ? s_entry_count : max_entries;
    if (out && n > 0) {
        memcpy(out, s_entries, n * sizeof(recorder_entry_t));
    }
    if (preferred_storage) {
        *preferred_storage = s_preferred_storage;
    }
    xSemaphoreGive(s_mutex);
    return n;
}

recorder_state_t recorder_audio_get_state(void)
{
    return (recorder_state_t)atomic_load(&s_state);
}

uint32_t recorder_audio_get_elapsed_ms(void)
{
    return (uint32_t)atomic_load(&s_elapsed_ms);
}

uint32_t recorder_audio_get_duration_ms(void)
{
    return (uint32_t)atomic_load(&s_duration_ms);
}

uint8_t recorder_audio_take_level(void)
{
    return (uint8_t)atomic_exchange(&s_peak_level, 0);
}

void recorder_audio_get_active_path(char *out, size_t len)
{
    if (!out || len == 0) {
        return;
    }
    out[0] = '\0';
    if (!s_mutex) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strlcpy(out, s_active_path, len);
    xSemaphoreGive(s_mutex);
}

bool recorder_audio_take_notice(char *out, size_t len, bool *is_error)
{
    if (!s_mutex || !out || len == 0) {
        return false;
    }
    bool had = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_notice_pending) {
        strlcpy(out, s_notice_text, len);
        if (is_error) {
            *is_error = s_notice_is_error;
        }
        s_notice_pending = false;
        had = true;
    }
    xSemaphoreGive(s_mutex);
    return had;
}

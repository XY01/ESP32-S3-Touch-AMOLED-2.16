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

#define RECORDER_MAX_ENTRIES   64
#define RECORDER_PATH_MAX      128
#define RECORDER_NAME_MAX      48
#define RECORDER_NOTICE_MAX    80

typedef enum {
    RECORDER_STATE_IDLE = 0,
    RECORDER_STATE_RECORDING,
    RECORDER_STATE_PLAYING,
    RECORDER_STATE_PAUSED,
} recorder_state_t;

typedef enum {
    RECORDER_STORAGE_NONE = 0,
    RECORDER_STORAGE_SD,
    RECORDER_STORAGE_SPIFFS,
} recorder_storage_t;

typedef struct {
    char path[RECORDER_PATH_MAX];
    char name[RECORDER_NAME_MAX];
    uint32_t duration_ms;
    uint32_t size_bytes;
    uint32_t sample_rate;
    uint16_t channels;
    recorder_storage_t storage;
} recorder_entry_t;

esp_err_t recorder_audio_init(void);
void recorder_audio_deinit(void);

esp_err_t recorder_audio_start_record(void);
esp_err_t recorder_audio_stop_record(char *saved_path, size_t path_len);

esp_err_t recorder_audio_play(const char *path);
esp_err_t recorder_audio_pause_playback(void);
esp_err_t recorder_audio_resume_playback(void);
esp_err_t recorder_audio_seek_ms(uint32_t target_ms);
esp_err_t recorder_audio_stop_playback(void);

esp_err_t recorder_audio_stop_all(void);

esp_err_t recorder_audio_request_scan(void);
esp_err_t recorder_audio_request_delete(const char *path);

uint32_t recorder_audio_get_scan_generation(void);
size_t recorder_audio_copy_entries(recorder_entry_t *out, size_t max_entries,
                                   recorder_storage_t *preferred_storage);

recorder_state_t recorder_audio_get_state(void);
uint32_t recorder_audio_get_elapsed_ms(void);
uint32_t recorder_audio_get_duration_ms(void);
uint8_t recorder_audio_take_level(void);
void recorder_audio_get_active_path(char *out, size_t len);
bool recorder_audio_take_notice(char *out, size_t len, bool *is_error);

#ifdef __cplusplus
}
#endif

/*
 * SPDX-FileCopyrightText: 2015-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_err.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "dev_audio_codec.h"

#include "audio_session.h"

static const char *TAG = "audio_session";

/* ES7210 direct digital gain registers (0xBF = 0 dB, 0.5 dB/step when ALC is off). */
#define ES7210_REG_ADC4_DIG_GAIN 0x1B
#define ES7210_REG_ADC3_DIG_GAIN 0x1C
#define ES7210_REG_ADC2_DIG_GAIN 0x1D
#define ES7210_REG_ADC1_DIG_GAIN 0x1E

/* ES8311 DAC digital volume register (0xBF = 0.0 dB, 0.5 dB/step, max safe cap 0xCF = +8.0 dB). */
#define ES8311_REG_DAC_VOL       0x32
#define ES8311_DAC_VOL_REG_MAX   0xCF

static esp_codec_dev_handle_t play_dev_handle;
static esp_codec_dev_handle_t record_dev_handle;

static bool _is_audio_init = false;
static bool _is_playback_open = false;
static int _volume_intensity = CODEC_DEFAULT_VOLUME;
static float _dac_gain_offset_db = 0.0f;
static portMUX_TYPE _audio_session_mux = portMUX_INITIALIZER_UNLOCKED;
static audio_owner_t _audio_session_owner = AUDIO_OWNER_NONE;

static int apply_dac_volume(int volume)
{
    int ret = esp_codec_dev_set_out_vol(play_dev_handle, volume);
    if (ret != ESP_CODEC_DEV_OK) {
        return ret;
    }
    if (volume > 0 && fabsf(_dac_gain_offset_db) > 0.01f) {
        int reg_val = 0;
        if (esp_codec_dev_read_reg(play_dev_handle, ES8311_REG_DAC_VOL, &reg_val) == ESP_CODEC_DEV_OK) {
            long adjusted = (long)reg_val + lroundf(_dac_gain_offset_db * 2.0f);
            if (adjusted < 0) {
                adjusted = 0;
            } else if (adjusted > ES8311_DAC_VOL_REG_MAX) {
                adjusted = ES8311_DAC_VOL_REG_MAX;
            }
            ret = esp_codec_dev_write_reg(play_dev_handle, ES8311_REG_DAC_VOL, (int)adjusted);
        }
    }
    return ret;
}


/**************************************************************************************************
 *
 * Extra Board Function
 *
 **************************************************************************************************/

static void update_result(esp_err_t *result, esp_err_t candidate)
{
    if (*result == ESP_OK && candidate != ESP_OK) {
        *result = candidate;
    }
}

static bool is_valid_audio_owner(audio_owner_t owner)
{
    return owner > AUDIO_OWNER_NONE && owner < AUDIO_OWNER_MAX;
}

const char *audio_owner_name(audio_owner_t owner)
{
    switch (owner) {
    case AUDIO_OWNER_NONE:
        return "None";
    case AUDIO_OWNER_SPEC_ANALYZER:
        return "SpecAnalyzer";
    case AUDIO_OWNER_VOICE_RECORDER:
        return "VoiceRecorder";
    case AUDIO_OWNER_JOT:
        return "Jot";
    case AUDIO_OWNER_ORCA:
        return "Orca";
    case AUDIO_OWNER_DIAGNOSTICS:
        return "Diagnostics";
    case AUDIO_OWNER_MAX:
    default:
        return "Invalid";
    }
}

audio_owner_t audio_session_get_owner(void)
{
    audio_owner_t owner;
    portENTER_CRITICAL(&_audio_session_mux);
    owner = _audio_session_owner;
    portEXIT_CRITICAL(&_audio_session_mux);
    return owner;
}

esp_err_t audio_session_acquire(audio_owner_t owner)
{
    if (!is_valid_audio_owner(owner)) {
        ESP_LOGE(TAG, "Invalid audio owner: %d", (int)owner);
        return ESP_ERR_INVALID_ARG;
    }

    // A background worker can still be draining the last I2S transfer.
    // Never replace its token while it can still write or close the codec.
    const TickType_t start = xTaskGetTickCount();
    audio_owner_t current_owner;
    for (;;) {
        portENTER_CRITICAL(&_audio_session_mux);
        current_owner = _audio_session_owner;
        if (current_owner == AUDIO_OWNER_NONE) {
            _audio_session_owner = owner;
        }
        portEXIT_CRITICAL(&_audio_session_mux);
        if (current_owner == AUDIO_OWNER_NONE || current_owner == owner ||
                xTaskGetTickCount() - start >= pdMS_TO_TICKS(500)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (current_owner != AUDIO_OWNER_NONE) {
        ESP_LOGW(TAG, "Audio session busy: requested=%s, current=%s",
                 audio_owner_name(owner),
                 audio_owner_name(current_owner));
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Audio session acquired by %s", audio_owner_name(owner));
    return ESP_OK;
}

esp_err_t audio_session_release(audio_owner_t owner)
{
    if (!is_valid_audio_owner(owner)) {
        ESP_LOGE(TAG, "Invalid audio owner: %d", (int)owner);
        return ESP_ERR_INVALID_ARG;
    }

    audio_owner_t current_owner;
    portENTER_CRITICAL(&_audio_session_mux);
    current_owner = _audio_session_owner;
    if (current_owner == owner) {
        _audio_session_owner = AUDIO_OWNER_NONE;
    }
    portEXIT_CRITICAL(&_audio_session_mux);

    if (current_owner != owner) {
        ESP_LOGE(TAG, "Audio session release rejected: requested=%s, current=%s",
                 audio_owner_name(owner),
                 audio_owner_name(current_owner));
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Audio session released by %s", audio_owner_name(owner));
    return ESP_OK;
}

esp_err_t session_i2s_read(void *audio_buffer, size_t len, size_t *bytes_read, uint32_t timeout_ms)
{
    /* esp_codec_dev has no caller timeout parameter; its I2S data
     * interface uses a fixed 1000 ms read wait. */
    (void)timeout_ms;
    if (bytes_read) {
        *bytes_read = 0;
    }
    ESP_RETURN_ON_FALSE(record_dev_handle && audio_buffer, ESP_ERR_INVALID_STATE, TAG, "Capture codec is not initialized");
    esp_err_t ret = ESP_OK;
    ret = esp_codec_dev_read(record_dev_handle, audio_buffer, len);
    if (ret == ESP_OK && bytes_read) {
        *bytes_read = len;
    }
    return ret;
}

esp_err_t session_i2s_write(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms)
{
    /* esp_codec_dev has no caller timeout parameter; its I2S data
     * interface uses a fixed 1000 ms write wait. */
    (void)timeout_ms;
    if (bytes_written) {
        *bytes_written = 0;
    }
    ESP_RETURN_ON_FALSE(play_dev_handle && audio_buffer, ESP_ERR_INVALID_STATE, TAG, "Player is not initialized");
    esp_err_t ret = ESP_OK;
    ret = esp_codec_dev_write(play_dev_handle, audio_buffer, len);
    if (ret == ESP_OK && bytes_written) {
        *bytes_written = len;
    }
    return ret;
}

esp_err_t session_codec_set_fs(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch)
{
    ESP_RETURN_ON_FALSE(play_dev_handle && record_dev_handle, ESP_ERR_INVALID_STATE,
                        TAG, "Codec is not initialized");
    ESP_RETURN_ON_ERROR(session_codec_dev_stop(), TAG, "Close codec devices failed");

    esp_codec_dev_sample_info_t output_fs = {
        .sample_rate = rate,
        .channel = ch,
        .bits_per_sample = bits_cfg,
    };

    int ret = esp_codec_dev_open(play_dev_handle, &output_fs);
    if (ret == ESP_CODEC_DEV_OK) {
        ret = esp_codec_dev_set_out_mute(play_dev_handle, false);
    }
    if (ret == ESP_CODEC_DEV_OK) {
        ret = apply_dac_volume(_volume_intensity);
    }
    if (ret != ESP_CODEC_DEV_OK) {
        (void)session_codec_dev_stop();
        return ESP_FAIL;
    }

    _is_playback_open = true;
    ESP_LOGI(TAG, "Board Manager playback ready: %lu Hz/%lu-bit/%dch",
             (unsigned long)rate, (unsigned long)bits_cfg, (int)ch);
    return ESP_OK;
}

esp_err_t session_codec_set_voice_fs(uint32_t rate, uint32_t bits_cfg,
                                       uint8_t record_channels,
                                       uint16_t record_tdm_slot_mask,
                                       uint16_t record_mic_gain_mask)
{
    ESP_RETURN_ON_FALSE(play_dev_handle && record_dev_handle, ESP_ERR_INVALID_STATE,
                        TAG, "Codec is not initialized");
    ESP_RETURN_ON_FALSE(record_channels > 0 && record_channels <= 16 &&
                        record_tdm_slot_mask != 0 &&
                        (record_tdm_slot_mask >> record_channels) == 0 &&
                        record_mic_gain_mask != 0 &&
                        (record_mic_gain_mask >> 4) == 0,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid record channel selection");
    ESP_RETURN_ON_ERROR(session_codec_dev_stop(), TAG, "Close codec devices failed");

    esp_codec_dev_sample_info_t output_fs = {
        .sample_rate = rate,
        .channel = I2S_SLOT_MODE_STEREO,
        .bits_per_sample = bits_cfg,
    };
    esp_codec_dev_sample_info_t input_fs = {
        .sample_rate = rate,
        .channel = record_channels,
        .channel_mask = record_tdm_slot_mask,
        .bits_per_sample = bits_cfg,
    };

    int ret = esp_codec_dev_open(play_dev_handle, &output_fs);
    if (ret == ESP_CODEC_DEV_OK) {
        ret = esp_codec_dev_set_out_mute(play_dev_handle, false);
    }
    if (ret == ESP_CODEC_DEV_OK) {
        ret = apply_dac_volume(_volume_intensity);
    }
    if (ret != ESP_CODEC_DEV_OK) {
        (void)session_codec_dev_stop();
        return ESP_FAIL;
    }

    ret = esp_codec_dev_open(record_dev_handle, &input_fs);
    if (ret == ESP_CODEC_DEV_OK) {
        ret = esp_codec_dev_set_in_channel_gain(
                  record_dev_handle, record_mic_gain_mask,
                  CODEC_DEFAULT_ADC_VOLUME
              );
    }
    if (ret == ESP_CODEC_DEV_OK) {
        if (session_codec_set_adc_digital_gain(0x0F, 0.0f) != ESP_OK) {
            ret = ESP_CODEC_DEV_DRV_ERR;
        }
    }
    if (ret != ESP_CODEC_DEV_OK) {
        (void)session_codec_dev_stop();
        return ESP_FAIL;
    }

    _is_playback_open = true;
    ESP_LOGI(TAG,
             "Board Manager voice ready: %lu Hz/%lu-bit, slots=0x%x, mics=0x%x, gain=%.1fdB",
             (unsigned long)rate, (unsigned long)bits_cfg,
             (unsigned int)record_tdm_slot_mask, (unsigned int)record_mic_gain_mask,
             (double)CODEC_DEFAULT_ADC_VOLUME);
    return ESP_OK;
}

esp_err_t session_codec_set_in_channel_gain(uint16_t channel_mask, float db)
{
    ESP_RETURN_ON_FALSE(record_dev_handle, ESP_ERR_INVALID_STATE, TAG, "Capture codec is not initialized");
    ESP_RETURN_ON_FALSE(channel_mask != 0 && (channel_mask >> 4) == 0,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid mic channel mask: 0x%x", channel_mask);
    int ret = esp_codec_dev_set_in_channel_gain(record_dev_handle, channel_mask, db);
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Set ES7210 analog gain failed: mask=0x%x db=%.1f ret=%d",
                 (unsigned int)channel_mask, (double)db, ret);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t session_codec_set_adc_digital_gain(uint16_t channel_mask, float db)
{
    ESP_RETURN_ON_FALSE(record_dev_handle, ESP_ERR_INVALID_STATE, TAG, "Capture codec is not initialized");
    ESP_RETURN_ON_FALSE(channel_mask != 0 && (channel_mask >> 4) == 0,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid mic channel mask: 0x%x", channel_mask);

    long reg_val = lroundf((db + 95.5f) * 2.0f);
    if (reg_val < 0) {
        reg_val = 0;
    } else if (reg_val > 0xFF) {
        reg_val = 0xFF;
    }

    static const int k_adc_gain_regs[4] = {
        ES7210_REG_ADC1_DIG_GAIN,
        ES7210_REG_ADC2_DIG_GAIN,
        ES7210_REG_ADC3_DIG_GAIN,
        ES7210_REG_ADC4_DIG_GAIN,
    };

    for (int ch = 0; ch < 4; ++ch) {
        if ((channel_mask & (1U << ch)) == 0) {
            continue;
        }
        int ret = esp_codec_dev_write_reg(record_dev_handle, k_adc_gain_regs[ch], (int)reg_val);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "Set ES7210 digital gain failed: ch=%d reg=0x%02x val=0x%02lx ret=%d",
                     ch + 1, k_adc_gain_regs[ch], (unsigned long)reg_val, ret);
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

bool session_codec_pa_is_enabled(void)
{
    /* The Board Manager owns the PA GPIO, so its latch is intentionally not
     * read through a second GPIO driver registration. Track whether the output
     * codec (and thus PA_CTRL) is currently open. */
    return play_dev_handle != NULL && _is_playback_open;
}

esp_err_t session_codec_volume_set(int volume, int *volume_set)
{
    ESP_RETURN_ON_FALSE(play_dev_handle, ESP_ERR_INVALID_STATE, TAG, "Player is not initialized");
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    _volume_intensity = volume;
    if (_is_playback_open) {
        ESP_RETURN_ON_FALSE(apply_dac_volume(volume) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "Set Codec volume failed");
    }

    if (volume_set) {
        *volume_set = volume;
    }

    ESP_LOGI(TAG, "Setting volume: %d (offset=%.1fdB, open=%d)",
             volume, (double)_dac_gain_offset_db, (int)_is_playback_open);

    return ESP_OK;
}

esp_err_t session_codec_set_dac_gain_offset_db(float offset_db)
{
    if (offset_db < -12.0f) {
        offset_db = -12.0f;
    } else if (offset_db > 12.0f) {
        offset_db = 12.0f;
    }
    _dac_gain_offset_db = offset_db;
    if (play_dev_handle && _is_playback_open) {
        if (apply_dac_volume(_volume_intensity) != ESP_CODEC_DEV_OK) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

int session_codec_volume_get(void)
{
    return _volume_intensity;
}

esp_err_t session_codec_mute_set(bool enable)
{
    ESP_RETURN_ON_FALSE(play_dev_handle, ESP_ERR_INVALID_STATE, TAG, "Player is not initialized");
    if (!_is_playback_open) {
        return ESP_OK;
    }
    return esp_codec_dev_set_out_mute(play_dev_handle, enable);
}

esp_err_t session_codec_dev_stop(void)
{
    esp_err_t ret = ESP_OK;

    /* Close capture before playback. Both codec devices share one duplex I2S
     * data interface; this is the same ordering used by the P4 reference and
     * avoids leaving the TX side pending behind an active RX side. */
    if (record_dev_handle) {
        update_result(&ret, esp_codec_dev_close(record_dev_handle) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL);
    }
    if (play_dev_handle) {
        update_result(&ret, esp_codec_dev_close(play_dev_handle) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL);
    }
    _is_playback_open = false;

    if (play_dev_handle) {
        ESP_LOGI(TAG, "Board Manager audio stopped");
    }
    return ret;
}

esp_err_t session_codec_dev_resume(void)
{
    return session_codec_set_fs(CODEC_DEFAULT_SAMPLE_RATE, CODEC_DEFAULT_BIT_WIDTH, CODEC_DEFAULT_CHANNEL);
}

esp_err_t session_codec_init(void)
{
    if (_is_audio_init) {
        return ESP_OK;
    }

    dev_audio_codec_handles_t *dac = NULL;
    dev_audio_codec_handles_t *adc = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(
                            ESP_BOARD_DEVICE_NAME_AUDIO_DAC, (void **)&dac),
                        TAG, "Board Manager DAC unavailable");
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(
                            ESP_BOARD_DEVICE_NAME_AUDIO_ADC, (void **)&adc),
                        TAG, "Board Manager ADC unavailable");
    play_dev_handle = dac->codec_dev;
    record_dev_handle = adc->codec_dev;
    ESP_RETURN_ON_FALSE(play_dev_handle && record_dev_handle, ESP_ERR_INVALID_STATE,
                        TAG, "Board Manager codec handles unavailable");

    esp_err_t ret = session_codec_set_fs(
        CODEC_DEFAULT_SAMPLE_RATE,
        CODEC_DEFAULT_BIT_WIDTH,
        CODEC_DEFAULT_CHANNEL
    );
    if (ret != ESP_OK) {
        return ret;
    }

    /* Close codec immediately after init so NS4150B PA (GPIO46) and I2S0 MCLK
     * stay powered down at boot until an audio consumer opens the device. */
    (void)session_codec_dev_stop();

    _is_audio_init = true;
    return ESP_OK;

}

static esp_err_t write_chime_segment(int16_t *stereo_buf, size_t buf_frames,
                                     uint32_t sample_rate, float freq_hz,
                                     uint32_t duration_ms, float amp)
{
    const uint32_t total_frames = (sample_rate * duration_ms) / 1000U;
    const uint32_t fade_frames = (sample_rate * 10U) / 1000U;
    const float two_pi = 6.28318530718f;
    const float pi = 3.14159265359f;
    uint32_t written_frames = 0;

    while (written_frames < total_frames) {
        size_t chunk = total_frames - written_frames;
        if (chunk > buf_frames) {
            chunk = buf_frames;
        }
        for (size_t i = 0; i < chunk; ++i) {
            const uint32_t idx = written_frames + (uint32_t)i;
            float env = 1.0f;
            if (fade_frames > 0) {
                if (idx < fade_frames) {
                    env = 0.5f * (1.0f - cosf(pi * (float)idx / (float)fade_frames));
                } else if (idx >= total_frames - fade_frames) {
                    const uint32_t tail = total_frames - 1U - idx;
                    env = 0.5f * (1.0f - cosf(pi * (float)tail / (float)fade_frames));
                }
            }
            float s = 0.0f;
            if (freq_hz > 0.0f) {
                s = sinf(two_pi * freq_hz * (float)idx / (float)sample_rate) * env * amp;
            }
            const int16_t pcm = (int16_t)lroundf(s * 32767.0f);
            stereo_buf[i * 2] = pcm;
            stereo_buf[i * 2 + 1] = pcm;
        }
        size_t bw = 0;
        esp_err_t ret = session_i2s_write(stereo_buf, chunk * 2U * sizeof(int16_t), &bw, 1000);
        if (ret != ESP_OK) {
            return ret;
        }
        written_frames += (uint32_t)chunk;
    }
    return ESP_OK;
}

esp_err_t audio_session_play_chime(void)
{
    bool acquired = false;
    portENTER_CRITICAL(&_audio_session_mux);
    if (_audio_session_owner == AUDIO_OWNER_NONE) {
        _audio_session_owner = AUDIO_OWNER_ORCA;
        acquired = true;
    }
    portEXIT_CRITICAL(&_audio_session_mux);
    if (!acquired) {
        return ESP_ERR_INVALID_STATE;
    }

    const int cur_vol = session_codec_volume_get();
    if (cur_vol <= 0) {
        (void)audio_session_release(AUDIO_OWNER_ORCA);
        return ESP_OK;
    }

    /* 256 stereo 16-bit frames = 1024 bytes. */
    const size_t buf_frames = 256;
    int16_t *buf = (int16_t *)malloc(buf_frames * 2U * sizeof(int16_t));
    if (!buf) {
        (void)audio_session_release(AUDIO_OWNER_ORCA);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = session_codec_init();
    if (ret == ESP_OK) {
        ret = session_codec_set_fs(CODEC_DEFAULT_SAMPLE_RATE, CODEC_DEFAULT_BIT_WIDTH,
                                   I2S_SLOT_MODE_STEREO);
    }
    if (ret == ESP_OK) {
        /* Gentle amplitude so chime is clear without being jarring. */
        const float amp = (cur_vol > 75) ? 0.24f : 0.30f;
        ret = write_chime_segment(buf, buf_frames, CODEC_DEFAULT_SAMPLE_RATE, 880.0f, 80, amp);
        if (ret == ESP_OK) {
            ret = write_chime_segment(buf, buf_frames, CODEC_DEFAULT_SAMPLE_RATE, 0.0f, 25, 0.0f);
        }
        if (ret == ESP_OK) {
            ret = write_chime_segment(buf, buf_frames, CODEC_DEFAULT_SAMPLE_RATE, 1175.0f, 110, amp);
        }
        if (ret == ESP_OK) {
            /* Short trailing silence avoids cutting the final envelope before PA off. */
            (void)write_chime_segment(buf, buf_frames, CODEC_DEFAULT_SAMPLE_RATE, 0.0f, 20, 0.0f);
        }
    }

    free(buf);
    (void)session_codec_dev_stop();
    (void)audio_session_release(AUDIO_OWNER_ORCA);
    return ret;
}

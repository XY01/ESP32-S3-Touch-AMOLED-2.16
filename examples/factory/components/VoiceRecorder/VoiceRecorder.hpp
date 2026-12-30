/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "factory_io.h"
#include "recorder_audio.h"
#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

class VoiceRecorder : public systems::phone::App {
public:
    static VoiceRecorder *requestInstance(bool use_status_bar = false,
                                          bool use_navigation_bar = false);
    ~VoiceRecorder() override;

protected:
    VoiceRecorder(bool use_status_bar, bool use_navigation_bar);

    bool run(void) override;
    bool back(void) override;
    bool close(void) override;
    bool init(void) override;
    bool deinit(void) override;
    bool pause(void) override;
    bool resume(void) override;

private:
    static constexpr size_t WAVE_BAR_COUNT = 28;
    static constexpr uint32_t UI_REFRESH_MS = 50;

    static VoiceRecorder *_instance;

    lv_obj_t *_root = nullptr;
    lv_obj_t *_tab_record = nullptr;
    lv_obj_t *_tab_record_label = nullptr;
    lv_obj_t *_tab_library = nullptr;
    lv_obj_t *_tab_library_label = nullptr;
    lv_obj_t *_tab_options = nullptr;
    lv_obj_t *_tab_options_label = nullptr;
    lv_obj_t *_storage_badge = nullptr;
    lv_obj_t *_tileview = nullptr;
    lv_obj_t *_tile_record = nullptr;
    lv_obj_t *_tile_library = nullptr;
    lv_obj_t *_tile_options = nullptr;

    /* Record tile widgets */
    lv_obj_t *_status_label = nullptr;
    lv_obj_t *_timer_label = nullptr;
    lv_obj_t *_wave_bars[WAVE_BAR_COUNT] = {};
    lv_obj_t *_record_btn = nullptr;
    lv_obj_t *_record_btn_inner = nullptr;
    lv_obj_t *_rec_gain_label = nullptr;

    /* Library & playback tile widgets */
    lv_obj_t *_list_container = nullptr;
    lv_obj_t *_empty_label = nullptr;
    lv_obj_t *_player_title = nullptr;
    lv_obj_t *_player_time = nullptr;
    lv_obj_t *_seek_slider = nullptr;
    lv_obj_t *_play_pause_btn = nullptr;
    lv_obj_t *_play_pause_label = nullptr;
    lv_obj_t *_stop_btn = nullptr;
    lv_obj_t *_vol_label = nullptr;

    /* Audio options tile widgets */
    lv_obj_t *_opt_mic_analog_val = nullptr;
    lv_obj_t *_opt_mic_digital_val = nullptr;
    lv_obj_t *_opt_play_vol_val = nullptr;
    lv_obj_t *_opt_play_boost_val = nullptr;

    /* Delete confirmation modal */
    lv_obj_t *_confirm_overlay = nullptr;
    lv_obj_t *_confirm_name = nullptr;

    lv_timer_t *_timer = nullptr;

    /* State cache */
    recorder_entry_t _entries[RECORDER_MAX_ENTRIES] = {};
    lv_obj_t *_row_cards[RECORDER_MAX_ENTRIES] = {};
    lv_obj_t *_row_play_btns[RECORDER_MAX_ENTRIES] = {};
    lv_obj_t *_row_play_icons[RECORDER_MAX_ENTRIES] = {};
    size_t _entry_count = 0;
    recorder_storage_t _preferred_storage = RECORDER_STORAGE_NONE;
    uint32_t _last_scan_gen = 0;
    recorder_state_t _shown_state = RECORDER_STATE_IDLE;
    int _active_tile = 0;
    bool _seeking = false;
    uint8_t _wave_history[WAVE_BAR_COUNT] = {};
    uint32_t _notice_until_tick = 0;
    bool _notice_is_error = false;
    char _notice_text[RECORDER_NOTICE_MAX] = {};
    char _selected_path[RECORDER_PATH_MAX] = {};
    char _selected_title[RECORDER_NAME_MAX] = {};
    char _pending_delete_path[RECORDER_PATH_MAX] = {};
    uint32_t _selected_duration_ms = 0;

    void createUi(void);
    void destroyUi(void);
    void updateTabs(int active_col);
    void updateStorageBadge(void);
    void rebuildList(void);
    void refreshRowHighlights(void);
    void updateRecordVisuals(recorder_state_t state, uint32_t elapsed_ms, uint8_t level);
    void updatePlayerVisuals(recorder_state_t state, uint32_t elapsed_ms, uint32_t duration_ms);
    void updateVolumeLabel(void);
    void updateOptionsLabels(void);
    void showDeleteConfirm(const char *path, const char *display_name);
    void hideDeleteConfirm(void);
    void selectEntry(size_t index, bool start_playback);

    static void timer_cb(lv_timer_t *timer);
    static void tileview_event_cb(lv_event_t *e);
    static void tab_click_cb(lv_event_t *e);
    static void record_btn_cb(lv_event_t *e);
    static void row_play_cb(lv_event_t *e);
    static void row_delete_cb(lv_event_t *e);
    static void play_pause_cb(lv_event_t *e);
    static void stop_btn_cb(lv_event_t *e);
    static void seek_slider_cb(lv_event_t *e);
    static void volume_step_cb(lv_event_t *e);
    static void mic_analog_step_cb(lv_event_t *e);
    static void mic_digital_step_cb(lv_event_t *e);
    static void play_boost_step_cb(lv_event_t *e);
    static void reset_options_cb(lv_event_t *e);
    static void open_options_cb(lv_event_t *e);
    static void confirm_cancel_cb(lv_event_t *e);
    static void confirm_delete_cb(lv_event_t *e);
};

} // namespace esp_brookesia::apps

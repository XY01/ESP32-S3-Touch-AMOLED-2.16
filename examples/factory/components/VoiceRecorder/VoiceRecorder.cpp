/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "VoiceRecorder.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "audio_session.h"
#include "esp_brookesia.hpp"
#include "lvgl.h"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:VoiceRecorder"
#include "esp_lib_utils.h"

#define APP_NAME "Recorder"

LV_IMG_DECLARE(img_app_voicerecorder);

namespace {

constexpr uint32_t COL_BG           = 0x080C12;
constexpr uint32_t COL_HEADER_BG    = 0x0E141F;
constexpr uint32_t COL_CARD         = 0x151C28;
constexpr uint32_t COL_CARD_ACTIVE  = 0x16263A;
constexpr uint32_t COL_CARD_PRESSED = 0x222D40;
constexpr uint32_t COL_BORDER       = 0x263144;
constexpr uint32_t COL_ACCENT       = 0x48BCFF;
constexpr uint32_t COL_REC_RED      = 0xE53946;
constexpr uint32_t COL_REC_RING_BG  = 0x2B141A;
constexpr uint32_t COL_TEXT_PRIMARY = 0xFFFFFF;
constexpr uint32_t COL_TEXT_MUTED   = 0x8D9BB0;
constexpr uint32_t COL_AMBER        = 0xFFB74D;

constexpr int TOP_BAR_H     = 58;
constexpr int BOTTOM_GEST_H = 22;
constexpr int CONTENT_H     = FACTORY_LCD_V_RES - TOP_BAR_H - BOTTOM_GEST_H;

void set_label_if_changed(lv_obj_t *label, const char *text)
{
    if (!label || !text) {
        return;
    }
    const char *cur = lv_label_get_text(label);
    if (!cur || std::strcmp(cur, text) != 0) {
        lv_label_set_text(label, text);
    }
}

void format_display_name(const char *filename, char *out, size_t out_len)
{
    if (!filename || !out || out_len == 0) {
        return;
    }
    /* Pretty-print REC_YYYYMMDD_HHMMSS.wav as "YYYY-MM-DD  HH:MM:SS" */
    if (std::strncmp(filename, "REC_", 4) == 0 && std::strlen(filename) >= 19) {
        bool digits_ok = true;
        for (int i : {4, 5, 6, 7, 8, 9, 10, 11, 13, 14, 15, 16, 17, 18}) {
            if (!std::isdigit(static_cast<unsigned char>(filename[i]))) {
                digits_ok = false;
                break;
            }
        }
        if (digits_ok && filename[12] == '_') {
            std::snprintf(out, out_len, "%.4s-%.2s-%.2s  %.2s:%.2s:%.2s",
                          filename + 4, filename + 8, filename + 10,
                          filename + 13, filename + 15, filename + 17);
            return;
        }
    }

    /* Strip .wav suffix for clean presentation. */
    std::snprintf(out, out_len, "%s", filename);
    char *dot = std::strrchr(out, '.');
    if (dot) {
        *dot = '\0';
    }
}

void format_mm_ss(uint32_t ms, char *out, size_t out_len)
{
    const uint32_t total_sec = ms / 1000U;
    const uint32_t mins = total_sec / 60U;
    const uint32_t secs = total_sec % 60U;
    std::snprintf(out, out_len, "%02lu:%02lu",
                  static_cast<unsigned long>(mins),
                  static_cast<unsigned long>(secs));
}

void format_size(uint32_t bytes, char *out, size_t out_len)
{
    if (bytes >= 1024U * 1024U) {
        const uint32_t mb10 = (bytes * 10U) / (1024U * 1024U);
        std::snprintf(out, out_len, "%lu.%lu MB",
                      static_cast<unsigned long>(mb10 / 10U),
                      static_cast<unsigned long>(mb10 % 10U));
    } else {
        const uint32_t kb = (bytes + 512U) / 1024U;
        std::snprintf(out, out_len, "%lu KB", static_cast<unsigned long>(kb));
    }
}

} // namespace

namespace esp_brookesia::apps {

VoiceRecorder *VoiceRecorder::_instance = nullptr;

VoiceRecorder *VoiceRecorder::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new VoiceRecorder(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

VoiceRecorder::VoiceRecorder(bool use_status_bar, bool use_navigation_bar)
    : App(APP_NAME, &img_app_voicerecorder, true, use_status_bar, use_navigation_bar)
{
}

VoiceRecorder::~VoiceRecorder()
{
    (void)deinit();
    _instance = nullptr;
}

bool VoiceRecorder::init(void)
{
    ESP_UTILS_LOGD("Init");
    return recorder_audio_init() == ESP_OK;
}

bool VoiceRecorder::deinit(void)
{
    ESP_UTILS_LOGD("Deinit");
    (void)close();
    recorder_audio_deinit();
    return true;
}

bool VoiceRecorder::run(void)
{
    ESP_UTILS_LOGD("Run");
    if (recorder_audio_init() != ESP_OK) {
        return false;
    }

    _active_tile = 0;
    _seeking = false;
    _last_scan_gen = 0;
    _shown_state = RECORDER_STATE_IDLE;
    _notice_until_tick = 0;
    _notice_text[0] = '\0';
    _selected_path[0] = '\0';
    _selected_title[0] = '\0';
    _selected_duration_ms = 0;
    std::memset(_wave_history, 0, sizeof(_wave_history));

    createUi();
    (void)recorder_audio_request_scan();

    _timer = lv_timer_create(timer_cb, UI_REFRESH_MS, this);
    if (!_timer) {
        destroyUi();
        return false;
    }
    return true;
}

bool VoiceRecorder::pause(void)
{
    ESP_UTILS_LOGD("Pause");
    if (_timer) {
        lv_timer_pause(_timer);
    }
    (void)recorder_audio_stop_all();
    return true;
}

bool VoiceRecorder::resume(void)
{
    ESP_UTILS_LOGD("Resume");
    if (_timer) {
        lv_timer_resume(_timer);
    }
    (void)recorder_audio_request_scan();
    updateVolumeLabel();
    updateOptionsLabels();
    return true;
}

bool VoiceRecorder::back(void)
{
    ESP_UTILS_LOGD("Back");
    if (_confirm_overlay && !lv_obj_has_flag(_confirm_overlay, LV_OBJ_FLAG_HIDDEN)) {
        hideDeleteConfirm();
        return true;
    }
    if (_active_tile != 0 && _tileview) {
        lv_tileview_set_tile_by_index(_tileview, 0, 0, LV_ANIM_ON);
        updateTabs(0);
        return true;
    }
    notifyCoreClosed();
    return true;
}

bool VoiceRecorder::close(void)
{
    ESP_UTILS_LOGD("Close");
    (void)pause();
    destroyUi();
    return true;
}

void VoiceRecorder::destroyUi(void)
{
    if (_timer) {
        lv_timer_del(_timer);
        _timer = nullptr;
    }
    if (_root) {
        lv_obj_del(_root);
        _root = nullptr;
    }
    _tab_record = nullptr;
    _tab_record_label = nullptr;
    _tab_library = nullptr;
    _tab_library_label = nullptr;
    _tab_options = nullptr;
    _tab_options_label = nullptr;
    _storage_badge = nullptr;
    _tileview = nullptr;
    _tile_record = nullptr;
    _tile_library = nullptr;
    _tile_options = nullptr;
    _status_label = nullptr;
    _timer_label = nullptr;
    std::memset(_wave_bars, 0, sizeof(_wave_bars));
    _record_btn = nullptr;
    _record_btn_inner = nullptr;
    _rec_gain_label = nullptr;
    _list_container = nullptr;
    _empty_label = nullptr;
    _player_title = nullptr;
    _player_time = nullptr;
    _seek_slider = nullptr;
    _play_pause_btn = nullptr;
    _play_pause_label = nullptr;
    _stop_btn = nullptr;
    _vol_label = nullptr;
    _opt_mic_analog_val = nullptr;
    _opt_mic_digital_val = nullptr;
    _opt_play_vol_val = nullptr;
    _opt_play_boost_val = nullptr;
    _confirm_overlay = nullptr;
    _confirm_name = nullptr;
    std::memset(_row_cards, 0, sizeof(_row_cards));
    std::memset(_row_play_btns, 0, sizeof(_row_play_btns));
    std::memset(_row_play_icons, 0, sizeof(_row_play_icons));
}

void VoiceRecorder::createUi(void)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    _root = lv_obj_create(scr);
    lv_obj_remove_style_all(_root);
    lv_obj_set_size(_root, FACTORY_LCD_H_RES, FACTORY_LCD_V_RES);
    lv_obj_set_pos(_root, 0, 0);
    lv_obj_set_style_bg_color(_root, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_root, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(_root, LV_OBJ_FLAG_SCROLLABLE);

    /* ---------- Top Tab Bar ---------- */
    lv_obj_t *header = lv_obj_create(_root);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, FACTORY_LCD_H_RES, TOP_BAR_H);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_color(header, lv_color_hex(COL_HEADER_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(header, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(header, 1, LV_PART_MAIN);
    lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_color(header, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    _tab_record = lv_button_create(header);
    lv_obj_set_size(_tab_record, 112, 40);
    lv_obj_align(_tab_record, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_set_style_radius(_tab_record, 20, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_tab_record, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(_tab_record, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_tab_record, tab_click_cb, LV_EVENT_CLICKED, this);

    _tab_record_label = lv_label_create(_tab_record);
    lv_label_set_text(_tab_record_label, "Record");
    lv_obj_set_style_text_font(_tab_record_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_center(_tab_record_label);

    _tab_library = lv_button_create(header);
    lv_obj_set_size(_tab_library, 178, 40);
    lv_obj_align(_tab_library, LV_ALIGN_LEFT_MID, 130, 0);
    lv_obj_set_style_radius(_tab_library, 20, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_tab_library, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(_tab_library, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_tab_library, tab_click_cb, LV_EVENT_CLICKED, this);

    _tab_library_label = lv_label_create(_tab_library);
    lv_label_set_text(_tab_library_label, "Recordings");
    lv_obj_set_style_text_font(_tab_library_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_center(_tab_library_label);

    _tab_options = lv_button_create(header);
    lv_obj_set_size(_tab_options, 102, 40);
    lv_obj_align(_tab_options, LV_ALIGN_LEFT_MID, 314, 0);
    lv_obj_set_style_radius(_tab_options, 20, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_tab_options, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(_tab_options, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_tab_options, tab_click_cb, LV_EVENT_CLICKED, this);

    _tab_options_label = lv_label_create(_tab_options);
    lv_label_set_text(_tab_options_label, "Options");
    lv_obj_set_style_text_font(_tab_options_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_center(_tab_options_label);

    _storage_badge = lv_label_create(header);
    lv_label_set_text(_storage_badge, "...");
    lv_obj_set_style_text_font(_storage_badge, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_storage_badge, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_storage_badge, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_storage_badge, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(_storage_badge, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(_storage_badge, 9, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(_storage_badge, 5, LV_PART_MAIN);
    lv_obj_align(_storage_badge, LV_ALIGN_RIGHT_MID, -10, 0);

    /* ---------- Swipable Tileview ---------- */
    _tileview = lv_tileview_create(_root);
    lv_obj_set_size(_tileview, FACTORY_LCD_H_RES, CONTENT_H);
    lv_obj_set_pos(_tileview, 0, TOP_BAR_H);
    lv_obj_set_style_bg_color(_tileview, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_tileview, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_scrollbar_mode(_tileview, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(_tileview, tileview_event_cb, LV_EVENT_VALUE_CHANGED, this);

    _tile_record = lv_tileview_add_tile(_tileview, 0, 0, LV_DIR_RIGHT);
    _tile_library = lv_tileview_add_tile(_tileview, 1, 0,
                                         static_cast<lv_dir_t>(LV_DIR_LEFT | LV_DIR_RIGHT));
    _tile_options = lv_tileview_add_tile(_tileview, 2, 0, LV_DIR_LEFT);
    lv_obj_remove_flag(_tile_record, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(_tile_library, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(_tile_options, LV_OBJ_FLAG_SCROLLABLE);

    /* ---------- Tile 0: Record Page ---------- */
    _status_label = lv_label_create(_tile_record);
    lv_label_set_text(_status_label, "Tap to record");
    lv_label_set_long_mode(_status_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(_status_label, 420);
    lv_obj_set_style_text_align(_status_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_status_label, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(_status_label, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_align(_status_label, LV_ALIGN_TOP_MID, 0, 12);

    _timer_label = lv_label_create(_tile_record);
    lv_label_set_text(_timer_label, "00:00.0");
    lv_obj_set_style_text_font(_timer_label, &lv_font_montserrat_44, LV_PART_MAIN);
    lv_obj_set_style_text_color(_timer_label, lv_color_hex(COL_TEXT_PRIMARY), LV_PART_MAIN);
    lv_obj_align(_timer_label, LV_ALIGN_TOP_MID, 0, 42);

    /* Waveform container */
    lv_obj_t *wave_box = lv_obj_create(_tile_record);
    lv_obj_remove_style_all(wave_box);
    lv_obj_set_size(wave_box, 428, 102);
    lv_obj_align(wave_box, LV_ALIGN_TOP_MID, 0, 102);
    lv_obj_set_style_bg_color(wave_box, lv_color_hex(0x101622), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(wave_box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(wave_box, 18, LV_PART_MAIN);
    lv_obj_set_style_border_width(wave_box, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(wave_box, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_flex_flow(wave_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wave_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(wave_box, 6, LV_PART_MAIN);
    lv_obj_remove_flag(wave_box, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
        lv_obj_t *bar = lv_obj_create(wave_box);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 8, 6);
        lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, lv_color_hex(0x2A364B), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_remove_flag(bar, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
        _wave_bars[i] = bar;
    }

    /* Main circular Record / Stop button */
    _record_btn = lv_button_create(_tile_record);
    lv_obj_set_size(_record_btn, 108, 108);
    lv_obj_align(_record_btn, LV_ALIGN_TOP_MID, 0, 220);
    lv_obj_set_style_radius(_record_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_record_btn, lv_color_hex(COL_REC_RING_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_record_btn, lv_color_hex(0x471B24), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(_record_btn, 4, LV_PART_MAIN);
    lv_obj_set_style_border_color(_record_btn, lv_color_hex(COL_REC_RED), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_record_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_record_btn, record_btn_cb, LV_EVENT_CLICKED, this);

    _record_btn_inner = lv_obj_create(_record_btn);
    lv_obj_remove_style_all(_record_btn_inner);
    lv_obj_set_size(_record_btn_inner, 68, 68);
    lv_obj_center(_record_btn_inner);
    lv_obj_set_style_radius(_record_btn_inner, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_record_btn_inner, lv_color_hex(COL_REC_RED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_record_btn_inner, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(_record_btn_inner, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    /* Tappable Mic Gain pill linking to Options */
    lv_obj_t *gain_pill = lv_button_create(_tile_record);
    lv_obj_set_size(gain_pill, LV_SIZE_CONTENT, 32);
    lv_obj_align(gain_pill, LV_ALIGN_TOP_MID, 0, 340);
    lv_obj_set_style_radius(gain_pill, 16, LV_PART_MAIN);
    lv_obj_set_style_bg_color(gain_pill, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_color(gain_pill, lv_color_hex(COL_CARD_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(gain_pill, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(gain_pill, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(gain_pill, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(gain_pill, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(gain_pill, 4, LV_PART_MAIN);
    lv_obj_add_event_cb(gain_pill, open_options_cb, LV_EVENT_CLICKED, this);

    _rec_gain_label = lv_label_create(gain_pill);
    lv_label_set_text(_rec_gain_label, "Mic 36.0 dB  |  +6 dB  " LV_SYMBOL_SETTINGS);
    lv_obj_set_style_text_font(_rec_gain_label, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_rec_gain_label, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_center(_rec_gain_label);

    lv_obj_t *swipe_hint = lv_label_create(_tile_record);
    lv_label_set_text(swipe_hint, "Swipe left for recordings & options  " LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(swipe_hint, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(swipe_hint, lv_color_hex(0x5E6C84), LV_PART_MAIN);
    lv_obj_align(swipe_hint, LV_ALIGN_BOTTOM_MID, 0, -4);

    /* ---------- Tile 1: Recordings & Speaker Playback Page ---------- */
    _list_container = lv_obj_create(_tile_library);
    lv_obj_remove_style_all(_list_container);
    lv_obj_set_size(_list_container, FACTORY_LCD_H_RES - 24, 260);
    lv_obj_set_pos(_list_container, 12, 8);
    lv_obj_set_flex_flow(_list_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(_list_container, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(_list_container, 6, LV_PART_MAIN);
    lv_obj_set_scroll_dir(_list_container, LV_DIR_VER);
    lv_obj_add_flag(_list_container, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_set_scrollbar_mode(_list_container, LV_SCROLLBAR_MODE_AUTO);

    _empty_label = lv_label_create(_tile_library);
    lv_label_set_text(_empty_label, LV_SYMBOL_AUDIO "\n\nNo recordings yet\nSwipe right to record");
    lv_obj_set_style_text_align(_empty_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_empty_label, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(_empty_label, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_align(_empty_label, LV_ALIGN_TOP_MID, 0, 82);

    /* Bottom Speaker Playback Dock */
    lv_obj_t *dock = lv_obj_create(_tile_library);
    lv_obj_remove_style_all(dock);
    lv_obj_set_size(dock, FACTORY_LCD_H_RES - 24, 120);
    lv_obj_set_pos(dock, 12, 274);
    lv_obj_set_style_bg_color(dock, lv_color_hex(0x111723), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dock, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(dock, 16, LV_PART_MAIN);
    lv_obj_set_style_border_width(dock, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(dock, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_pad_hor(dock, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(dock, 10, LV_PART_MAIN);
    lv_obj_remove_flag(dock, LV_OBJ_FLAG_SCROLLABLE);

    _player_title = lv_label_create(dock);
    lv_label_set_text(_player_title, "Tap a recording to play");
    lv_label_set_long_mode(_player_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(_player_title, 282);
    lv_obj_set_style_text_font(_player_title, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(_player_title, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_align(_player_title, LV_ALIGN_TOP_LEFT, 0, 0);

    _player_time = lv_label_create(dock);
    lv_label_set_text(_player_time, "00:00 / 00:00");
    lv_obj_set_style_text_font(_player_time, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_player_time, lv_color_hex(COL_ACCENT), LV_PART_MAIN);
    lv_obj_align(_player_time, LV_ALIGN_TOP_RIGHT, 0, 2);

    _seek_slider = lv_slider_create(dock);
    lv_obj_set_size(_seek_slider, lv_pct(100), 10);
    lv_obj_set_ext_click_area(_seek_slider, 14);
    lv_obj_align(_seek_slider, LV_ALIGN_TOP_MID, 0, 32);
    lv_slider_set_range(_seek_slider, 0, 1000);
    lv_slider_set_value(_seek_slider, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_seek_slider, lv_color_hex(0x2A3548), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_seek_slider, lv_color_hex(COL_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(_seek_slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_pad_all(_seek_slider, 5, LV_PART_KNOB);
    lv_obj_remove_flag(_seek_slider, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(_seek_slider, seek_slider_cb, LV_EVENT_PRESSED, this);
    lv_obj_add_event_cb(_seek_slider, seek_slider_cb, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(_seek_slider, seek_slider_cb, LV_EVENT_RELEASED, this);
    lv_obj_add_event_cb(_seek_slider, seek_slider_cb, LV_EVENT_PRESS_LOST, this);

    /* Playback control buttons row */
    _play_pause_btn = lv_button_create(dock);
    lv_obj_set_size(_play_pause_btn, 120, 42);
    lv_obj_align(_play_pause_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_radius(_play_pause_btn, 21, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_play_pause_btn, lv_color_hex(COL_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_play_pause_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_play_pause_btn, play_pause_cb, LV_EVENT_CLICKED, this);

    _play_pause_label = lv_label_create(_play_pause_btn);
    lv_label_set_text(_play_pause_label, LV_SYMBOL_PLAY "  Play");
    lv_obj_set_style_text_font(_play_pause_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(_play_pause_label, lv_color_hex(0x06101B), LV_PART_MAIN);
    lv_obj_center(_play_pause_label);

    _stop_btn = lv_button_create(dock);
    lv_obj_set_size(_stop_btn, 52, 42);
    lv_obj_align(_stop_btn, LV_ALIGN_BOTTOM_LEFT, 130, 0);
    lv_obj_set_style_radius(_stop_btn, 21, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_stop_btn, lv_color_hex(0x232D3F), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_stop_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_stop_btn, stop_btn_cb, LV_EVENT_CLICKED, this);

    lv_obj_t *stop_icon = lv_label_create(_stop_btn);
    lv_label_set_text(stop_icon, LV_SYMBOL_STOP);
    lv_obj_set_style_text_font(stop_icon, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(stop_icon, lv_color_white(), LV_PART_MAIN);
    lv_obj_center(stop_icon);

    /* Speaker Volume Controls (-  80%  +) */
    lv_obj_t *vol_down = lv_button_create(dock);
    lv_obj_set_size(vol_down, 46, 42);
    lv_obj_align(vol_down, LV_ALIGN_BOTTOM_RIGHT, -124, 0);
    lv_obj_set_style_radius(vol_down, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(vol_down, lv_color_hex(0x232D3F), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(vol_down, 0, LV_PART_MAIN);
    lv_obj_set_user_data(vol_down, reinterpret_cast<void *>(static_cast<intptr_t>(-10)));
    lv_obj_add_event_cb(vol_down, volume_step_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *vol_down_lbl = lv_label_create(vol_down);
    lv_label_set_text(vol_down_lbl, LV_SYMBOL_MINUS);
    lv_obj_set_style_text_font(vol_down_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_center(vol_down_lbl);

    _vol_label = lv_label_create(dock);
    lv_obj_set_width(_vol_label, 72);
    lv_obj_set_style_text_align(_vol_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_vol_label, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_vol_label, lv_color_hex(COL_TEXT_PRIMARY), LV_PART_MAIN);
    lv_obj_align(_vol_label, LV_ALIGN_BOTTOM_RIGHT, -50, -11);

    lv_obj_t *vol_up = lv_button_create(dock);
    lv_obj_set_size(vol_up, 46, 42);
    lv_obj_align(vol_up, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_radius(vol_up, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(vol_up, lv_color_hex(0x232D3F), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(vol_up, 0, LV_PART_MAIN);
    lv_obj_set_user_data(vol_up, reinterpret_cast<void *>(static_cast<intptr_t>(10)));
    lv_obj_add_event_cb(vol_up, volume_step_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *vol_up_lbl = lv_label_create(vol_up);
    lv_label_set_text(vol_up_lbl, LV_SYMBOL_PLUS);
    lv_obj_set_style_text_font(vol_up_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_center(vol_up_lbl);

    /* ---------- Tile 2: Audio Options Page ---------- */
    auto add_option_row = [this](int y, const char *title, const char *subtitle,
                                 uint32_t value_color, lv_event_cb_t cb,
                                 intptr_t dec_arg, intptr_t inc_arg) -> lv_obj_t * {
        lv_obj_t *card = lv_obj_create(_tile_options);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, FACTORY_LCD_H_RES - 24, 76);
        lv_obj_set_pos(card, 12, y);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_pad_hor(card, 14, LV_PART_MAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *t_lbl = lv_label_create(card);
        lv_label_set_text(t_lbl, title);
        lv_obj_set_style_text_font(t_lbl, &lv_font_montserrat_18, LV_PART_MAIN);
        lv_obj_set_style_text_color(t_lbl, lv_color_hex(COL_TEXT_PRIMARY), LV_PART_MAIN);
        lv_obj_align(t_lbl, LV_ALIGN_TOP_LEFT, 0, 14);

        lv_obj_t *s_lbl = lv_label_create(card);
        lv_label_set_text(s_lbl, subtitle);
        lv_obj_set_style_text_font(s_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(s_lbl, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
        lv_obj_align(s_lbl, LV_ALIGN_BOTTOM_LEFT, 0, -14);

        lv_obj_t *dec_btn = lv_button_create(card);
        lv_obj_set_size(dec_btn, 46, 46);
        lv_obj_set_ext_click_area(dec_btn, 6);
        lv_obj_align(dec_btn, LV_ALIGN_RIGHT_MID, -138, 0);
        lv_obj_set_style_radius(dec_btn, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dec_btn, lv_color_hex(0x232D3F), LV_PART_MAIN);
        lv_obj_set_style_bg_color(dec_btn, lv_color_hex(0x324059), LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(dec_btn, 0, LV_PART_MAIN);
        lv_obj_add_flag(dec_btn, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_set_user_data(dec_btn, reinterpret_cast<void *>(dec_arg));
        lv_obj_add_event_cb(dec_btn, cb, LV_EVENT_CLICKED, this);
        lv_obj_t *dec_lbl = lv_label_create(dec_btn);
        lv_label_set_text(dec_lbl, LV_SYMBOL_MINUS);
        lv_obj_set_style_text_font(dec_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_center(dec_lbl);

        lv_obj_t *val_lbl = lv_label_create(card);
        lv_obj_set_width(val_lbl, 86);
        lv_obj_set_style_text_align(val_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(val_lbl, &lv_font_montserrat_18, LV_PART_MAIN);
        lv_obj_set_style_text_color(val_lbl, lv_color_hex(value_color), LV_PART_MAIN);
        lv_obj_align(val_lbl, LV_ALIGN_RIGHT_MID, -49, 0);

        lv_obj_t *inc_btn = lv_button_create(card);
        lv_obj_set_size(inc_btn, 46, 46);
        lv_obj_set_ext_click_area(inc_btn, 6);
        lv_obj_align(inc_btn, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_radius(inc_btn, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(inc_btn, lv_color_hex(0x232D3F), LV_PART_MAIN);
        lv_obj_set_style_bg_color(inc_btn, lv_color_hex(0x324059), LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(inc_btn, 0, LV_PART_MAIN);
        lv_obj_add_flag(inc_btn, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_set_user_data(inc_btn, reinterpret_cast<void *>(inc_arg));
        lv_obj_add_event_cb(inc_btn, cb, LV_EVENT_CLICKED, this);
        lv_obj_t *inc_lbl = lv_label_create(inc_btn);
        lv_label_set_text(inc_lbl, LV_SYMBOL_PLUS);
        lv_obj_set_style_text_font(inc_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_center(inc_lbl);

        return val_lbl;
    };

    _opt_mic_analog_val = add_option_row(
        8, "Mic Analog Gain", "ES7210 PGA  (0 - 37.5 dB)",
        0xFF7B85, mic_analog_step_cb, -1, 1);
    _opt_mic_digital_val = add_option_row(
        92, "Mic Digital Boost", "ES7210 ADC  (0 - +24 dB)",
        COL_AMBER, mic_digital_step_cb, -3, 3);
    _opt_play_vol_val = add_option_row(
        176, "Speaker Volume", "ES8311 DAC  (0 - 100%)",
        COL_ACCENT, volume_step_cb, -5, 5);
    _opt_play_boost_val = add_option_row(
        260, "Playback Boost", "Soft limiter  (0 - +24 dB)",
        COL_ACCENT, play_boost_step_cb, -3, 3);

    lv_obj_t *opt_footer = lv_obj_create(_tile_options);
    lv_obj_remove_style_all(opt_footer);
    lv_obj_set_size(opt_footer, FACTORY_LCD_H_RES - 24, 44);
    lv_obj_set_pos(opt_footer, 12, 346);
    lv_obj_remove_flag(opt_footer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *saved_hint = lv_label_create(opt_footer);
    lv_label_set_text(saved_hint, "Saved automatically");
    lv_obj_set_style_text_font(saved_hint, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(saved_hint, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_align(saved_hint, LV_ALIGN_LEFT_MID, 4, 0);

    lv_obj_t *reset_btn = lv_button_create(opt_footer);
    lv_obj_set_size(reset_btn, 152, 38);
    lv_obj_align(reset_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_radius(reset_btn, 19, LV_PART_MAIN);
    lv_obj_set_style_bg_color(reset_btn, lv_color_hex(0x1D283A), LV_PART_MAIN);
    lv_obj_set_style_bg_color(reset_btn, lv_color_hex(0x2B3B55), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(reset_btn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(reset_btn, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(reset_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(reset_btn, reset_options_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *reset_lbl = lv_label_create(reset_btn);
    lv_label_set_text(reset_lbl, LV_SYMBOL_REFRESH "  Defaults");
    lv_obj_set_style_text_font(reset_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(reset_lbl, lv_color_hex(COL_TEXT_PRIMARY), LV_PART_MAIN);
    lv_obj_center(reset_lbl);

    /* ---------- Delete Confirmation Overlay ---------- */
    _confirm_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_confirm_overlay);
    lv_obj_set_size(_confirm_overlay, FACTORY_LCD_H_RES, FACTORY_LCD_V_RES);
    lv_obj_set_pos(_confirm_overlay, 0, 0);
    lv_obj_set_style_bg_color(_confirm_overlay, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_confirm_overlay, LV_OPA_80, LV_PART_MAIN);
    lv_obj_add_flag(_confirm_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_confirm_overlay, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *modal = lv_obj_create(_confirm_overlay);
    lv_obj_remove_style_all(modal);
    lv_obj_set_size(modal, 368, 210);
    lv_obj_center(modal);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x1B2231), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(modal, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(modal, 20, LV_PART_MAIN);
    lv_obj_set_style_border_width(modal, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(modal, lv_color_hex(0x3A4760), LV_PART_MAIN);
    lv_obj_set_style_pad_all(modal, 20, LV_PART_MAIN);

    lv_obj_t *modal_title = lv_label_create(modal);
    lv_label_set_text(modal_title, "Delete recording?");
    lv_obj_set_style_text_font(modal_title, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(modal_title, lv_color_white(), LV_PART_MAIN);
    lv_obj_align(modal_title, LV_ALIGN_TOP_MID, 0, 4);

    _confirm_name = lv_label_create(modal);
    lv_label_set_text(_confirm_name, "");
    lv_label_set_long_mode(_confirm_name, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(_confirm_name, 320);
    lv_obj_set_style_text_align(_confirm_name, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_confirm_name, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(_confirm_name, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_align(_confirm_name, LV_ALIGN_TOP_MID, 0, 52);

    lv_obj_t *cancel_btn = lv_button_create(modal);
    lv_obj_set_size(cancel_btn, 150, 54);
    lv_obj_align(cancel_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_radius(cancel_btn, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(cancel_btn, lv_color_hex(0x2B3548), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(cancel_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(cancel_btn, confirm_cancel_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *cancel_lbl = lv_label_create(cancel_btn);
    lv_label_set_text(cancel_lbl, "Cancel");
    lv_obj_set_style_text_font(cancel_lbl, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_center(cancel_lbl);

    lv_obj_t *del_btn = lv_button_create(modal);
    lv_obj_set_size(del_btn, 150, 54);
    lv_obj_align(del_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_radius(del_btn, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(del_btn, lv_color_hex(COL_REC_RED), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(del_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(del_btn, confirm_delete_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *del_lbl = lv_label_create(del_btn);
    lv_label_set_text(del_lbl, "Delete");
    lv_obj_set_style_text_font(del_lbl, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_center(del_lbl);

    updateTabs(0);
    updateStorageBadge();
    updateVolumeLabel();
    updateOptionsLabels();
}

void VoiceRecorder::updateTabs(int active_col)
{
    _active_tile = active_col;
    if (_tab_record && _tab_record_label) {
        const bool rec_active = (active_col == 0);
        lv_obj_set_style_bg_color(_tab_record,
                                  lv_color_hex(rec_active ? COL_REC_RED : COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_text_color(_tab_record_label,
                                    lv_color_hex(rec_active ? COL_TEXT_PRIMARY : COL_TEXT_MUTED),
                                    LV_PART_MAIN);
    }
    if (_tab_library && _tab_library_label) {
        const bool lib_active = (active_col == 1);
        lv_obj_set_style_bg_color(_tab_library,
                                  lv_color_hex(lib_active ? 0x1D334D : COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_text_color(_tab_library_label,
                                    lv_color_hex(lib_active ? COL_ACCENT : COL_TEXT_MUTED),
                                    LV_PART_MAIN);
    }
    if (_tab_options && _tab_options_label) {
        const bool opt_active = (active_col == 2);
        lv_obj_set_style_bg_color(_tab_options,
                                  lv_color_hex(opt_active ? 0x2A2315 : COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_text_color(_tab_options_label,
                                    lv_color_hex(opt_active ? COL_AMBER : COL_TEXT_MUTED),
                                    LV_PART_MAIN);
    }
}

void VoiceRecorder::updateStorageBadge(void)
{
    if (!_storage_badge) {
        return;
    }
    if (_preferred_storage == RECORDER_STORAGE_SD) {
        set_label_if_changed(_storage_badge, "SD");
        lv_obj_set_style_text_color(_storage_badge, lv_color_hex(COL_ACCENT), LV_PART_MAIN);
    } else if (_preferred_storage == RECORDER_STORAGE_SPIFFS) {
        set_label_if_changed(_storage_badge, "INT");
        lv_obj_set_style_text_color(_storage_badge, lv_color_hex(COL_AMBER), LV_PART_MAIN);
    } else {
        set_label_if_changed(_storage_badge, "NO FS");
        lv_obj_set_style_text_color(_storage_badge, lv_color_hex(COL_REC_RED), LV_PART_MAIN);
    }
}

void VoiceRecorder::updateVolumeLabel(void)
{
    const int vol = session_codec_volume_get();
    if (_vol_label) {
        char buf[20];
        std::snprintf(buf, sizeof(buf), LV_SYMBOL_VOLUME_MAX " %d%%", vol);
        set_label_if_changed(_vol_label, buf);
    }
    if (_opt_play_vol_val) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", vol);
        set_label_if_changed(_opt_play_vol_val, buf);
    }
}

void VoiceRecorder::updateOptionsLabels(void)
{
    recorder_audio_settings_t cfg = {};
    recorder_audio_get_settings(&cfg);

    char buf[48];
    if (_opt_mic_analog_val) {
        std::snprintf(buf, sizeof(buf), "%.1f dB", static_cast<double>(cfg.mic_analog_db));
        set_label_if_changed(_opt_mic_analog_val, buf);
    }
    if (_opt_mic_digital_val) {
        if (cfg.mic_digital_db > 0.05f) {
            std::snprintf(buf, sizeof(buf), "+%.0f dB", static_cast<double>(cfg.mic_digital_db));
        } else {
            std::snprintf(buf, sizeof(buf), "0 dB");
        }
        set_label_if_changed(_opt_mic_digital_val, buf);
    }
    if (_opt_play_boost_val) {
        if (cfg.playback_boost_db > 0.05f) {
            std::snprintf(buf, sizeof(buf), "+%.0f dB", static_cast<double>(cfg.playback_boost_db));
        } else {
            std::snprintf(buf, sizeof(buf), "0 dB");
        }
        set_label_if_changed(_opt_play_boost_val, buf);
    }
    if (_rec_gain_label) {
        if (cfg.mic_digital_db > 0.05f) {
            std::snprintf(buf, sizeof(buf), "Mic %.1f dB  |  +%.0f dB  " LV_SYMBOL_SETTINGS,
                          static_cast<double>(cfg.mic_analog_db),
                          static_cast<double>(cfg.mic_digital_db));
        } else {
            std::snprintf(buf, sizeof(buf), "Mic %.1f dB  |  0 dB  " LV_SYMBOL_SETTINGS,
                          static_cast<double>(cfg.mic_analog_db));
        }
        set_label_if_changed(_rec_gain_label, buf);
    }
    updateVolumeLabel();
}

void VoiceRecorder::rebuildList(void)
{
    if (!_list_container || !_empty_label) {
        return;
    }

    lv_obj_clean(_list_container);
    std::memset(_row_cards, 0, sizeof(_row_cards));
    std::memset(_row_play_btns, 0, sizeof(_row_play_btns));
    std::memset(_row_play_icons, 0, sizeof(_row_play_icons));

    char tab_text[32];
    if (_entry_count > 0) {
        std::snprintf(tab_text, sizeof(tab_text), "Recordings (%u)",
                      static_cast<unsigned>(_entry_count));
    } else {
        std::snprintf(tab_text, sizeof(tab_text), "Recordings");
    }
    set_label_if_changed(_tab_library_label, tab_text);

    if (_entry_count == 0) {
        lv_obj_remove_flag(_empty_label, LV_OBJ_FLAG_HIDDEN);
        _selected_path[0] = '\0';
        _selected_title[0] = '\0';
        _selected_duration_ms = 0;
        return;
    }
    lv_obj_add_flag(_empty_label, LV_OBJ_FLAG_HIDDEN);

    bool selected_still_present = false;
    for (size_t i = 0; i < _entry_count; ++i) {
        const auto &e = _entries[i];
        if (_selected_path[0] && std::strcmp(_selected_path, e.path) == 0) {
            selected_still_present = true;
            _selected_duration_ms = e.duration_ms;
        }

        lv_obj_t *card = lv_obj_create(_list_container);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, lv_pct(100), 68);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_pad_hor(card, 10, LV_PART_MAIN);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_set_user_data(card, reinterpret_cast<void *>(i));
        lv_obj_add_event_cb(card, row_play_cb, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *play_btn = lv_button_create(card);
        lv_obj_set_size(play_btn, 44, 44);
        lv_obj_align(play_btn, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(play_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(play_btn, lv_color_hex(0x22324A), LV_PART_MAIN);
        lv_obj_set_style_shadow_width(play_btn, 0, LV_PART_MAIN);
        lv_obj_add_flag(play_btn, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_set_user_data(play_btn, reinterpret_cast<void *>(i));
        lv_obj_add_event_cb(play_btn, row_play_cb, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *play_icon = lv_label_create(play_btn);
        lv_label_set_text(play_icon, LV_SYMBOL_PLAY);
        lv_obj_set_style_text_font(play_icon, &lv_font_montserrat_18, LV_PART_MAIN);
        lv_obj_set_style_text_color(play_icon, lv_color_hex(COL_ACCENT), LV_PART_MAIN);
        lv_obj_center(play_icon);

        char disp[RECORDER_NAME_MAX];
        format_display_name(e.name, disp, sizeof(disp));
        lv_obj_t *title = lv_label_create(card);
        lv_label_set_text(title, disp);
        lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(title, 314);
        lv_obj_set_style_text_font(title, &lv_font_montserrat_20, LV_PART_MAIN);
        lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT_PRIMARY), LV_PART_MAIN);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 56, 10);

        char dur_str[16];
        char sz_str[16];
        char sub[64];
        format_mm_ss(e.duration_ms, dur_str, sizeof(dur_str));
        format_size(e.size_bytes, sz_str, sizeof(sz_str));
        std::snprintf(sub, sizeof(sub), "%s  -  %s  -  %s",
                      dur_str, sz_str,
                      e.storage == RECORDER_STORAGE_SD ? "SD" : "INT");

        lv_obj_t *subtitle = lv_label_create(card);
        lv_label_set_text(subtitle, sub);
        lv_obj_set_style_text_font(subtitle, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(subtitle, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
        lv_obj_align(subtitle, LV_ALIGN_BOTTOM_LEFT, 56, -10);

        lv_obj_t *del_btn = lv_button_create(card);
        lv_obj_set_size(del_btn, 44, 44);
        lv_obj_align(del_btn, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_radius(del_btn, 12, LV_PART_MAIN);
        lv_obj_set_style_bg_color(del_btn, lv_color_hex(0x28171E), LV_PART_MAIN);
        lv_obj_set_style_bg_color(del_btn, lv_color_hex(0x4E1F2A), LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(del_btn, 0, LV_PART_MAIN);
        lv_obj_add_flag(del_btn, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_set_user_data(del_btn, reinterpret_cast<void *>(i));
        lv_obj_add_event_cb(del_btn, row_delete_cb, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *del_icon = lv_label_create(del_btn);
        lv_label_set_text(del_icon, LV_SYMBOL_TRASH);
        lv_obj_set_style_text_font(del_icon, &lv_font_montserrat_18, LV_PART_MAIN);
        lv_obj_set_style_text_color(del_icon, lv_color_hex(0xFF6B78), LV_PART_MAIN);
        lv_obj_center(del_icon);

        _row_cards[i] = card;
        _row_play_btns[i] = play_btn;
        _row_play_icons[i] = play_icon;
    }

    if (!selected_still_present) {
        selectEntry(0, false);
    } else {
        refreshRowHighlights();
    }
}

void VoiceRecorder::refreshRowHighlights(void)
{
    const recorder_state_t st = recorder_audio_get_state();
    char active[RECORDER_PATH_MAX] = {};
    recorder_audio_get_active_path(active, sizeof(active));

    for (size_t i = 0; i < _entry_count; ++i) {
        if (!_row_cards[i]) {
            continue;
        }
        const bool is_selected = (_selected_path[0] && std::strcmp(_entries[i].path, _selected_path) == 0);
        const bool is_playing = (st == RECORDER_STATE_PLAYING &&
                                 active[0] && std::strcmp(_entries[i].path, active) == 0);

        lv_obj_set_style_bg_color(_row_cards[i],
                                  lv_color_hex(is_selected ? COL_CARD_ACTIVE : COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_border_color(_row_cards[i],
                                      lv_color_hex(is_selected ? COL_ACCENT : COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_border_width(_row_cards[i], is_selected ? 2 : 1, LV_PART_MAIN);

        if (_row_play_btns[i] && _row_play_icons[i]) {
            lv_obj_set_style_bg_color(_row_play_btns[i],
                                      lv_color_hex(is_playing ? COL_ACCENT : 0x22324A), LV_PART_MAIN);
            lv_obj_set_style_text_color(_row_play_icons[i],
                                        lv_color_hex(is_playing ? 0x06101B : COL_ACCENT), LV_PART_MAIN);
            set_label_if_changed(_row_play_icons[i], is_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        }
    }
}

void VoiceRecorder::selectEntry(size_t index, bool start_playback)
{
    if (index >= _entry_count) {
        return;
    }
    const auto &e = _entries[index];
    std::snprintf(_selected_path, sizeof(_selected_path), "%s", e.path);
    format_display_name(e.name, _selected_title, sizeof(_selected_title));
    _selected_duration_ms = e.duration_ms;

    if (start_playback) {
        (void)recorder_audio_play(_selected_path);
    }
    refreshRowHighlights();
}

void VoiceRecorder::updateRecordVisuals(recorder_state_t state, uint32_t elapsed_ms, uint8_t level)
{
    const bool recording = (state == RECORDER_STATE_RECORDING);

    /* Status label */
    const bool notice_active = _notice_text[0] &&
                               (static_cast<int32_t>(_notice_until_tick - lv_tick_get()) > 0);
    if (recording) {
        set_label_if_changed(_status_label, LV_SYMBOL_AUDIO "  Recording...");
        lv_obj_set_style_text_color(_status_label, lv_color_hex(COL_REC_RED), LV_PART_MAIN);
    } else if (notice_active) {
        set_label_if_changed(_status_label, _notice_text);
        lv_obj_set_style_text_color(_status_label,
                                    lv_color_hex(_notice_is_error ? COL_AMBER : COL_ACCENT),
                                    LV_PART_MAIN);
    } else {
        set_label_if_changed(_status_label, "Tap to record");
        lv_obj_set_style_text_color(_status_label, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    }

    /* Timer text */
    char tbuf[20];
    if (recording) {
        const uint32_t mins = elapsed_ms / 60000U;
        const uint32_t secs = (elapsed_ms / 1000U) % 60U;
        const uint32_t tenths = (elapsed_ms / 100U) % 10U;
        std::snprintf(tbuf, sizeof(tbuf), "%02lu:%02lu.%lu",
                      static_cast<unsigned long>(mins),
                      static_cast<unsigned long>(secs),
                      static_cast<unsigned long>(tenths));
        lv_obj_set_style_text_color(_timer_label, lv_color_hex(0xFF5D6C), LV_PART_MAIN);
    } else {
        std::snprintf(tbuf, sizeof(tbuf), "00:00.0");
        lv_obj_set_style_text_color(_timer_label, lv_color_hex(COL_TEXT_PRIMARY), LV_PART_MAIN);
    }
    set_label_if_changed(_timer_label, tbuf);

    /* Morph Record / Stop button inner shape on state transitions */
    if (_record_btn_inner && (_shown_state == RECORDER_STATE_RECORDING) != recording) {
        if (recording) {
            lv_obj_set_size(_record_btn_inner, 40, 40);
            lv_obj_set_style_radius(_record_btn_inner, 10, LV_PART_MAIN);
            lv_obj_set_style_bg_color(_record_btn_inner, lv_color_white(), LV_PART_MAIN);
        } else {
            lv_obj_set_size(_record_btn_inner, 68, 68);
            lv_obj_set_style_radius(_record_btn_inner, LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_set_style_bg_color(_record_btn_inner, lv_color_hex(COL_REC_RED), LV_PART_MAIN);
        }
    }

    /* Scrolling waveform bars */
    if (recording) {
        std::memmove(_wave_history, _wave_history + 1, WAVE_BAR_COUNT - 1);
        _wave_history[WAVE_BAR_COUNT - 1] = level;
    } else {
        bool any_nonzero = false;
        for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
            if (_wave_history[i] > 0) {
                _wave_history[i] = _wave_history[i] > 12 ? static_cast<uint8_t>(_wave_history[i] - 12) : 0;
                any_nonzero = true;
            }
        }
        if (!any_nonzero && _shown_state != RECORDER_STATE_RECORDING) {
            return;
        }
    }

    for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
        if (!_wave_bars[i]) {
            continue;
        }
        const int32_t h = 6 + (static_cast<int32_t>(_wave_history[i]) * 82) / 100;
        if (lv_obj_get_height(_wave_bars[i]) != h) {
            lv_obj_set_height(_wave_bars[i], h);
        }
        const uint32_t color = recording
                                   ? (_wave_history[i] > 75 ? 0xFF8A65 : COL_REC_RED)
                                   : 0x2A364B;
        lv_obj_set_style_bg_color(_wave_bars[i], lv_color_hex(color), LV_PART_MAIN);
    }
}

void VoiceRecorder::updatePlayerVisuals(recorder_state_t state, uint32_t elapsed_ms, uint32_t duration_ms)
{
    const bool playing = (state == RECORDER_STATE_PLAYING);
    const bool paused = (state == RECORDER_STATE_PAUSED);
    const bool active_playback = playing || paused;

    if (_selected_title[0]) {
        set_label_if_changed(_player_title, _selected_title);
        lv_obj_set_style_text_color(_player_title, lv_color_hex(COL_TEXT_PRIMARY), LV_PART_MAIN);
    } else {
        set_label_if_changed(_player_title, "Tap a recording to play");
        lv_obj_set_style_text_color(_player_title, lv_color_hex(COL_TEXT_MUTED), LV_PART_MAIN);
    }

    const uint32_t shown_dur = active_playback && duration_ms > 0 ? duration_ms : _selected_duration_ms;
    const uint32_t shown_pos = active_playback ? std::min(elapsed_ms, shown_dur) : 0;

    char pos_str[16];
    char dur_str[16];
    char time_buf[36];
    format_mm_ss(shown_pos, pos_str, sizeof(pos_str));
    format_mm_ss(shown_dur, dur_str, sizeof(dur_str));
    std::snprintf(time_buf, sizeof(time_buf), "%s / %s", pos_str, dur_str);
    set_label_if_changed(_player_time, time_buf);

    if (_seek_slider && !_seeking) {
        const int32_t val = (shown_dur > 0)
                                ? static_cast<int32_t>((static_cast<uint64_t>(shown_pos) * 1000ULL) / shown_dur)
                                : 0;
        if (lv_slider_get_value(_seek_slider) != val) {
            lv_slider_set_value(_seek_slider, val, LV_ANIM_OFF);
        }
    }

    if (_play_pause_label) {
        set_label_if_changed(_play_pause_label,
                             playing ? (LV_SYMBOL_PAUSE "  Pause") : (LV_SYMBOL_PLAY "  Play"));
    }
}

void VoiceRecorder::showDeleteConfirm(const char *path, const char *display_name)
{
    if (!_confirm_overlay || !path) {
        return;
    }
    std::snprintf(_pending_delete_path, sizeof(_pending_delete_path), "%s", path);
    if (_confirm_name) {
        set_label_if_changed(_confirm_name, display_name ? display_name : path);
    }
    lv_obj_remove_flag(_confirm_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_confirm_overlay);
}

void VoiceRecorder::hideDeleteConfirm(void)
{
    _pending_delete_path[0] = '\0';
    if (_confirm_overlay) {
        lv_obj_add_flag(_confirm_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

void VoiceRecorder::timer_cb(lv_timer_t *timer)
{
    auto *app = static_cast<VoiceRecorder *>(lv_timer_get_user_data(timer));
    if (!app || !app->_root) {
        return;
    }

    /* Handle completed background directory scans. */
    const uint32_t gen = recorder_audio_get_scan_generation();
    if (gen != app->_last_scan_gen) {
        app->_last_scan_gen = gen;
        app->_entry_count = recorder_audio_copy_entries(
            app->_entries, RECORDER_MAX_ENTRIES, &app->_preferred_storage);
        app->updateStorageBadge();
        app->rebuildList();
    }

    /* Handle worker status notices. */
    char notice[RECORDER_NOTICE_MAX];
    bool is_err = false;
    if (recorder_audio_take_notice(notice, sizeof(notice), &is_err)) {
        std::snprintf(app->_notice_text, sizeof(app->_notice_text), "%s", notice);
        app->_notice_is_error = is_err;
        app->_notice_until_tick = lv_tick_get() + 3500;
    }

    const recorder_state_t state = recorder_audio_get_state();
    const uint32_t elapsed_ms = recorder_audio_get_elapsed_ms();
    const uint32_t duration_ms = recorder_audio_get_duration_ms();
    const uint8_t level = recorder_audio_take_level();

    app->updateRecordVisuals(state, elapsed_ms, level);
    app->updatePlayerVisuals(state, elapsed_ms, duration_ms);

    if (state != app->_shown_state) {
        app->_shown_state = state;
        app->refreshRowHighlights();
    }
}

void VoiceRecorder::tileview_event_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (!app || !app->_tileview) {
        return;
    }
    lv_obj_t *active = lv_tileview_get_tile_active(app->_tileview);
    int col = 0;
    if (active == app->_tile_library) {
        col = 1;
    } else if (active == app->_tile_options) {
        col = 2;
    }
    if (col != app->_active_tile) {
        app->updateTabs(col);
        if (col == 1) {
            (void)recorder_audio_request_scan();
            app->updateVolumeLabel();
        } else if (col == 2) {
            app->updateOptionsLabels();
        }
    }
}

void VoiceRecorder::tab_click_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !app->_tileview) {
        return;
    }
    int col = 0;
    if (target == app->_tab_library) {
        col = 1;
    } else if (target == app->_tab_options) {
        col = 2;
    }
    lv_tileview_set_tile_by_index(app->_tileview, col, 0, LV_ANIM_ON);
    app->updateTabs(col);
    if (col == 1) {
        (void)recorder_audio_request_scan();
        app->updateVolumeLabel();
    } else if (col == 2) {
        app->updateOptionsLabels();
    }
}

void VoiceRecorder::record_btn_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (!app) {
        return;
    }
    if (recorder_audio_get_state() == RECORDER_STATE_RECORDING) {
        char saved[RECORDER_PATH_MAX] = {};
        (void)recorder_audio_stop_record(saved, sizeof(saved));
        if (saved[0]) {
            std::snprintf(app->_selected_path, sizeof(app->_selected_path), "%s", saved);
            const char *base = std::strrchr(saved, '/');
            format_display_name(base ? base + 1 : saved,
                                app->_selected_title, sizeof(app->_selected_title));
        }
    } else {
        std::memset(app->_wave_history, 0, sizeof(app->_wave_history));
        (void)recorder_audio_start_record();
    }
}

void VoiceRecorder::row_play_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !target) {
        return;
    }
    const size_t idx = reinterpret_cast<size_t>(lv_obj_get_user_data(target));
    if (idx >= app->_entry_count) {
        return;
    }

    const recorder_state_t st = recorder_audio_get_state();
    char active[RECORDER_PATH_MAX] = {};
    recorder_audio_get_active_path(active, sizeof(active));
    const bool same_track = (active[0] && std::strcmp(active, app->_entries[idx].path) == 0);

    if (same_track && st == RECORDER_STATE_PLAYING) {
        (void)recorder_audio_pause_playback();
    } else if (same_track && st == RECORDER_STATE_PAUSED) {
        (void)recorder_audio_resume_playback();
    } else {
        app->selectEntry(idx, true);
    }
    app->refreshRowHighlights();
}

void VoiceRecorder::row_delete_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !target) {
        return;
    }
    const size_t idx = reinterpret_cast<size_t>(lv_obj_get_user_data(target));
    if (idx >= app->_entry_count) {
        return;
    }
    char disp[RECORDER_NAME_MAX];
    format_display_name(app->_entries[idx].name, disp, sizeof(disp));
    app->showDeleteConfirm(app->_entries[idx].path, disp);
}

void VoiceRecorder::play_pause_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (!app) {
        return;
    }
    const recorder_state_t st = recorder_audio_get_state();
    if (st == RECORDER_STATE_PLAYING) {
        (void)recorder_audio_pause_playback();
    } else if (st == RECORDER_STATE_PAUSED) {
        (void)recorder_audio_resume_playback();
    } else if (app->_selected_path[0]) {
        (void)recorder_audio_play(app->_selected_path);
    } else if (app->_entry_count > 0) {
        app->selectEntry(0, true);
    }
    app->refreshRowHighlights();
}

void VoiceRecorder::stop_btn_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (!app) {
        return;
    }
    (void)recorder_audio_stop_playback();
    app->refreshRowHighlights();
}

void VoiceRecorder::seek_slider_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !slider) {
        return;
    }
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        app->_seeking = true;
    } else if (code == LV_EVENT_VALUE_CHANGED && app->_seeking) {
        const uint32_t dur = recorder_audio_get_duration_ms() > 0
                                 ? recorder_audio_get_duration_ms()
                                 : app->_selected_duration_ms;
        if (dur > 0 && app->_player_time) {
            const uint32_t preview_ms = static_cast<uint32_t>(
                (static_cast<uint64_t>(lv_slider_get_value(slider)) * dur) / 1000ULL);
            char pos_str[16];
            char dur_str[16];
            char time_buf[36];
            format_mm_ss(preview_ms, pos_str, sizeof(pos_str));
            format_mm_ss(dur, dur_str, sizeof(dur_str));
            std::snprintf(time_buf, sizeof(time_buf), "%s / %s", pos_str, dur_str);
            set_label_if_changed(app->_player_time, time_buf);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        const recorder_state_t st = recorder_audio_get_state();
        if (st == RECORDER_STATE_PLAYING || st == RECORDER_STATE_PAUSED) {
            const uint32_t dur = recorder_audio_get_duration_ms();
            if (dur > 0) {
                const int32_t val = lv_slider_get_value(slider);
                const uint32_t target_ms = static_cast<uint32_t>(
                    (static_cast<uint64_t>(val) * dur) / 1000ULL);
                (void)recorder_audio_seek_ms(target_ms);
            }
        }
        app->_seeking = false;
    }
}

void VoiceRecorder::volume_step_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *btn = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !btn) {
        return;
    }
    const int delta = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
    const int vol = std::clamp(session_codec_volume_get() + delta, 0, 100);
    (void)recorder_audio_set_playback_volume(vol);
    app->updateVolumeLabel();
}

void VoiceRecorder::mic_analog_step_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *btn = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !btn) {
        return;
    }
    const int delta = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
    (void)recorder_audio_step_mic_analog_db(delta);
    app->updateOptionsLabels();
}

void VoiceRecorder::mic_digital_step_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *btn = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !btn) {
        return;
    }
    const int delta = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
    recorder_audio_settings_t cfg = {};
    recorder_audio_get_settings(&cfg);
    (void)recorder_audio_set_mic_digital_db(cfg.mic_digital_db + static_cast<float>(delta));
    app->updateOptionsLabels();
}

void VoiceRecorder::play_boost_step_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    lv_obj_t *btn = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!app || !btn) {
        return;
    }
    const int delta = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
    recorder_audio_settings_t cfg = {};
    recorder_audio_get_settings(&cfg);
    (void)recorder_audio_set_playback_boost_db(cfg.playback_boost_db + static_cast<float>(delta));
    app->updateOptionsLabels();
}

void VoiceRecorder::reset_options_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (!app) {
        return;
    }
    recorder_audio_reset_settings();
    app->updateOptionsLabels();
}

void VoiceRecorder::open_options_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (!app || !app->_tileview) {
        return;
    }
    lv_tileview_set_tile_by_index(app->_tileview, 2, 0, LV_ANIM_ON);
    app->updateTabs(2);
    app->updateOptionsLabels();
}

void VoiceRecorder::confirm_cancel_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (app) {
        app->hideDeleteConfirm();
    }
}

void VoiceRecorder::confirm_delete_cb(lv_event_t *e)
{
    auto *app = static_cast<VoiceRecorder *>(lv_event_get_user_data(e));
    if (!app) {
        return;
    }
    if (app->_pending_delete_path[0]) {
        if (std::strcmp(app->_pending_delete_path, app->_selected_path) == 0) {
            app->_selected_path[0] = '\0';
            app->_selected_title[0] = '\0';
            app->_selected_duration_ms = 0;
        }
        (void)recorder_audio_request_delete(app->_pending_delete_path);
    }
    app->hideDeleteConfirm();
}

} // namespace esp_brookesia::apps

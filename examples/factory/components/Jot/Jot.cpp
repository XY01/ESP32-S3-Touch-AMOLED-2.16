/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Jot.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "app_fonts.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "jot_ts_bridge.h"

LV_IMG_DECLARE(img_app_jot);

namespace esp_brookesia::apps {

namespace {

constexpr char TAG[] = "JotApp";

constexpr uint32_t COL_BG       = 0x080C12;
constexpr uint32_t COL_CARD     = 0x151C28;
constexpr uint32_t COL_CARD_ALT = 0x1D283A;
constexpr uint32_t COL_SURFACE  = 0x101622;
constexpr uint32_t COL_BORDER   = 0x263144;
constexpr uint32_t COL_BTN      = 0x232D3F;
constexpr uint32_t COL_TEXT     = 0xF7F9FA;
constexpr uint32_t COL_MUTED    = 0x8D9BB0;
constexpr uint32_t COL_DIM      = 0x6E7B8F;
constexpr uint32_t COL_CYAN     = 0x48BCFF;
constexpr uint32_t COL_GREEN    = 0x5CE07E;
constexpr uint32_t COL_AMBER    = 0xFFB74D;
constexpr uint32_t COL_RED      = 0xE53946;
constexpr uint32_t COL_ERR      = 0xF06A6A;
constexpr uint32_t COL_UNDO_BG  = 0x2B2028;
constexpr uint32_t COL_UNDO_FG  = 0xFF7B85;

const lv_font_t *text_font_20()
{
    const lv_font_t *f = app_font_text_20();
    return f != nullptr ? f : &lv_font_montserrat_20;
}

void format_elapsed(uint32_t ms, char *out, size_t out_size)
{
    const uint32_t total_sec = ms / 1000;
    const uint32_t mins = total_sec / 60;
    const uint32_t secs = total_sec % 60;
    const uint32_t tenths = (ms % 1000) / 100;
    snprintf(out, out_size, "%02lu:%02lu.%lu",
             static_cast<unsigned long>(mins),
             static_cast<unsigned long>(secs),
             static_cast<unsigned long>(tenths));
}

void format_history_time(const jot_history_entry_t &entry, char *out, size_t out_size)
{
    if (entry.created_unix_s > 1700000000LL) {
        const time_t t = static_cast<time_t>(entry.created_unix_s);
        struct tm tm_buf = {};
        if (localtime_r(&t, &tm_buf) != nullptr) {
            strftime(out, out_size, "%b %d %H:%M", &tm_buf);
            return;
        }
    }
    snprintf(out, out_size, "Note #%lu", static_cast<unsigned long>(entry.seq));
}

void format_note_status_pill(const jot_note_result_t &note, char *out, size_t out_size,
                             uint32_t *out_bg, uint32_t *out_fg)
{
    if (note.kept_as_note) {
        strlcpy(out, "Kept as Note", out_size);
        *out_bg = 0x16293B;
        *out_fg = COL_CYAN;
    } else if (note.still_classifying) {
        strlcpy(out, "Classifying", out_size);
        *out_bg = 0x342815;
        *out_fg = COL_AMBER;
    } else if (note.routing_failed) {
        strlcpy(out, "Routing failed", out_size);
        *out_bg = 0x342815;
        *out_fg = COL_AMBER;
    } else if (note.outcome_count == 0) {
        strlcpy(out, "Kept as Note", out_size);
        *out_bg = 0x16293B;
        *out_fg = COL_CYAN;
    } else {
        uint8_t active = 0;
        for (uint8_t i = 0; i < note.outcome_count; ++i) {
            if (!note.outcomes[i].undone) {
                ++active;
            }
        }
        if (active == 0) {
            strlcpy(out, "All undone", out_size);
            *out_bg = 0x262C36;
            *out_fg = COL_MUTED;
        } else {
            snprintf(out, out_size, "Routed (%u%s)",
                     static_cast<unsigned>(note.outcome_count),
                     note.extra_outcome_count ? "+" : "");
            *out_bg = 0x163125;
            *out_fg = COL_GREEN;
        }
    }
}

void format_outcome_summary(const jot_note_result_t &note, char *out, size_t out_size)
{
    if (note.kept_as_note || note.outcome_count == 0) {
        if (note.still_classifying) {
            strlcpy(out, "Tap to refresh routing status", out_size);
        } else if (note.routing_failed) {
            strlcpy(out, "Saved in Notes (routing failed)", out_size);
        } else {
            strlcpy(out, "Saved in Notes", out_size);
        }
        return;
    }

    const jot_outcome_t &first = note.outcomes[0];
    const char *kind = "ITEM";
    if (strcmp(first.target_type, "task") == 0) {
        kind = "TASK";
    } else if (strcmp(first.target_type, "list_entry") == 0) {
        kind = "LIST";
    } else if (strcmp(first.target_type, "event") == 0) {
        kind = "EVENT";
    }

    uint8_t undone_cnt = 0;
    for (uint8_t i = 0; i < note.outcome_count; ++i) {
        if (note.outcomes[i].undone) {
            ++undone_cnt;
        }
    }
    const unsigned extra = static_cast<unsigned>((note.outcome_count - 1) + note.extra_outcome_count);
    if (undone_cnt > 0 && note.outcome_count > 1) {
        snprintf(out, out_size, "%s: %s (+%u, %u undone)",
                 kind, first.title[0] ? first.title : "(untitled)",
                 extra, static_cast<unsigned>(undone_cnt));
    } else if (undone_cnt == note.outcome_count) {
        snprintf(out, out_size, "%s: %s (undone)",
                 kind, first.title[0] ? first.title : "(untitled)");
    } else if (extra > 0) {
        snprintf(out, out_size, "%s: %s (+%u more)",
                 kind, first.title[0] ? first.title : "(untitled)", extra);
    } else {
        snprintf(out, out_size, "%s: %s",
                 kind, first.title[0] ? first.title : "(untitled)");
    }
}

void configure_ascii_keyboard(lv_obj_t *keyboard)
{
    static constexpr const char *lower[] = {
        "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
        "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
        "a", "s", "d", "f", "g", "h", "j", "k", "l", "-", "\n",
        "ABC", "z", "x", "c", "v", "b", "n", "m", ".", LV_SYMBOL_BACKSPACE, "\n",
        LV_SYMBOL_CLOSE, "1#", LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, ""
    };
    static constexpr const char *upper[] = {
        "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
        "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
        "A", "S", "D", "F", "G", "H", "J", "K", "L", "_", "\n",
        "abc", "Z", "X", "C", "V", "B", "N", "M", ".", LV_SYMBOL_BACKSPACE, "\n",
        LV_SYMBOL_CLOSE, "1#", LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, ""
    };
    static constexpr const char *symbols[] = {
        "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "\n",
        "_", "-", "+", "=", "/", "\\", "|", "[", "]", ":", "\n",
        "{", "}", ";", "'", "\"", "`", "~", ",", ".", "?", "\n",
        "ABC", "<", ">", "@", "-", "_", ".", "/", ":", LV_SYMBOL_BACKSPACE, "\n",
        LV_SYMBOL_CLOSE, "abc", LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, ""
    };
    constexpr uint32_t tap = static_cast<uint32_t>(LV_BUTTONMATRIX_CTRL_NO_REPEAT) |
                             static_cast<uint32_t>(LV_BUTTONMATRIX_CTRL_CLICK_TRIG);
    constexpr uint32_t special = tap | static_cast<uint32_t>(LV_BUTTONMATRIX_CTRL_CHECKED);
    constexpr auto key = static_cast<lv_buttonmatrix_ctrl_t>(tap | 1);
    constexpr auto action = static_cast<lv_buttonmatrix_ctrl_t>(special | 1);
    constexpr auto space = static_cast<lv_buttonmatrix_ctrl_t>(tap | 3);
    constexpr auto submit = static_cast<lv_buttonmatrix_ctrl_t>(special | 2);
    static constexpr lv_buttonmatrix_ctrl_t controls[] = {
        key, key, key, key, key, key, key, key, key, key,
        key, key, key, key, key, key, key, key, key, key,
        key, key, key, key, key, key, key, key, key, key,
        action, key, key, key, key, key, key, key, key, LV_BUTTONMATRIX_CTRL_WIDTH_1,
        action, action, action, space, action, submit
    };
    static_assert(sizeof(lower) == sizeof(upper) && sizeof(lower) == sizeof(symbols));
    static_assert(sizeof(lower) / sizeof(*lower) == sizeof(controls) / sizeof(*controls) + 5);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_TEXT_LOWER, lower, controls);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_TEXT_UPPER, upper, controls);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_SPECIAL, symbols, controls);
}

lv_obj_t *make_btn(
    lv_obj_t *parent, int w, int h, uint32_t bg, uint32_t border,
    const char *text, uint32_t text_col, const lv_font_t *font,
    lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn, border ? 1 : 0, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn, lv_color_hex(border), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(btn, 6, LV_PART_MAIN);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(text_col), LV_PART_MAIN);
    lv_obj_center(lbl);
    return btn;
}

} // namespace

Jot *Jot::_instance = nullptr;

Jot *Jot::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new Jot(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

Jot::Jot(bool use_status_bar, bool use_navigation_bar)
    : App("Jot", &img_app_jot, true, use_status_bar, use_navigation_bar)
{
}

Jot::~Jot()
{
    if (_instance == this) {
        _instance = nullptr;
    }
    free(_snap);
    _snap = nullptr;
}

bool Jot::init(void)
{
    return true;
}

bool Jot::deinit(void)
{
    return true;
}

bool Jot::run(void)
{
    if (_snap == nullptr) {
        _snap = static_cast<jot_snapshot_t *>(
            heap_caps_calloc(1, sizeof(jot_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_snap == nullptr) {
            _snap = static_cast<jot_snapshot_t *>(calloc(1, sizeof(jot_snapshot_t)));
        }
    }
    if (_snap == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate Jot snapshot buffer");
        return false;
    }

    if (jot_backend_start() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Jot backend");
        return false;
    }

    _rendered_once = false;
    _last_notice_rev = 0;
    _notice_hide_tick = 0;
    _auto_health_checked = false;
    memset(_wave_history, 0, sizeof(_wave_history));
    createUi();

    if (_timer == nullptr) {
        _timer = lv_timer_create(timer_cb, UI_REFRESH_MS, this);
    }
    return true;
}

bool Jot::pause(void)
{
    jot_backend_pause();
    if (_timer != nullptr) {
        lv_timer_pause(_timer);
    }
    return true;
}

bool Jot::resume(void)
{
    if (_timer != nullptr) {
        lv_timer_resume(_timer);
    }
    _rendered_once = false;
    _bot_last_poll_tick = 0;
    return true;
}

bool Jot::back(void)
{
    if (_kb_overlay != nullptr) {
        hideKeyboard();
        return true;
    }
    if (_cfg_overlay != nullptr) {
        hideConfigSheet();
        return true;
    }
    if (_bot_overlay != nullptr) {
        if (_bot_snap != nullptr) {
            switch (_bot_snap->composer) {
            case JOT_BOT_UI_RECORDING:
                jot_backend_bot_record_cancel();
                return true;
            case JOT_BOT_UI_TRANSCRIBING:
            case JOT_BOT_UI_SENDING:
                jot_backend_bot_cancel_op();
                return true;
            case JOT_BOT_UI_REVIEW:
            case JOT_BOT_UI_ERROR_TRANSCRIBE:
            case JOT_BOT_UI_ERROR_SEND:
                jot_backend_bot_discard_draft();
                return true;
            case JOT_BOT_UI_IDLE:
            default:
                break;
            }
        }
        hideBotView();
        return true;
    }
    if (_recent_overlay != nullptr) {
        if (_recent_selected_seq != 0) {
            _recent_selected_seq = 0;
            _recent_dirty = true;
        } else {
            hideRecentView();
        }
        return true;
    }
    if (_snap != nullptr) {
        switch (_snap->state) {
        case JOT_STATE_RECORDING:
            jot_backend_record_cancel();
            return true;
        case JOT_STATE_TRANSCRIBING:
        case JOT_STATE_SENDING_ROUTING:
            jot_backend_cancel_op();
            return true;
        case JOT_STATE_ERROR_CAPTURE:
            jot_backend_back_to_review();
            return true;
        case JOT_STATE_ERROR_TRANSCRIBE:
        case JOT_STATE_REVIEW:
        case JOT_STATE_ROUTED:
            jot_backend_discard_to_idle();
            return true;
        case JOT_STATE_SETUP_NEEDED:
        case JOT_STATE_IDLE:
        default:
            break;
        }
    }
    notifyCoreClosed();
    return true;
}

bool Jot::close(void)
{
    if (_timer != nullptr) {
        lv_timer_delete(_timer);
        _timer = nullptr;
    }
    jot_backend_stop();
    destroyUi();
    return true;
}

void Jot::createUi(void)
{
    app_fonts_acquire();

    _root = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(_root);
    lv_obj_set_size(_root, 480, 480);
    lv_obj_set_style_bg_color(_root, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_root, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(_root, LV_OBJ_FLAG_SCROLLABLE);

    /* Top Header (0..56 px) */
    lv_obj_t *header = lv_obj_create(_root);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, 480, 56);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_color(header, lv_color_hex(0x0C1119), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(header, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_width(header, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(header, lv_color_hex(0x1D2635), LV_PART_MAIN);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    _back_btn = make_btn(
        header, 38, 40, COL_CARD, COL_BORDER, LV_SYMBOL_LEFT,
        COL_TEXT, &lv_font_montserrat_18, header_back_cb, this);
    lv_obj_set_pos(_back_btn, 8, 8);
    lv_obj_set_ext_click_area(_back_btn, 4);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "Jot");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 52, 0);

    _bot_btn = make_btn(
        header, 84, 36, 0x13283A, 0x265475, "BBot",
        COL_CYAN, &lv_font_montserrat_14, bot_btn_cb, this);
    lv_obj_set_pos(_bot_btn, 96, 10);
    lv_obj_set_ext_click_area(_bot_btn, 3);
    _bot_btn_label = lv_obj_get_child(_bot_btn, 0);

    _recent_btn = make_btn(
        header, 88, 36, COL_CARD, COL_BORDER, "Recent",
        COL_TEXT, &lv_font_montserrat_14, recent_btn_cb, this);
    lv_obj_set_pos(_recent_btn, 188, 10);
    _recent_btn_label = lv_obj_get_child(_recent_btn, 0);

    _ts_pill = lv_button_create(header);
    lv_obj_set_size(_ts_pill, 138, 36);
    lv_obj_set_pos(_ts_pill, 284, 10);
    lv_obj_set_style_radius(_ts_pill, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_ts_pill, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_ts_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(_ts_pill, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(_ts_pill, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_ts_pill, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(_ts_pill, 8, LV_PART_MAIN);
    lv_obj_set_flex_flow(_ts_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(_ts_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(_ts_pill, 6, LV_PART_MAIN);
    lv_obj_add_event_cb(_ts_pill, ts_pill_cb, LV_EVENT_CLICKED, this);

    _ts_dot = lv_obj_create(_ts_pill);
    lv_obj_remove_style_all(_ts_dot);
    lv_obj_set_size(_ts_dot, 8, 8);
    lv_obj_set_style_radius(_ts_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_ts_dot, lv_color_hex(COL_ERR), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_ts_dot, LV_OPA_COVER, LV_PART_MAIN);

    _ts_label = lv_label_create(_ts_pill);
    lv_label_set_text(_ts_label, "VPN Off");
    lv_label_set_long_mode(_ts_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_ts_label, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_ts_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);

    _gear_btn = make_btn(
        header, 40, 40, COL_CARD, COL_BORDER, LV_SYMBOL_SETTINGS,
        COL_TEXT, &lv_font_montserrat_20, gear_btn_cb, this);
    lv_obj_set_pos(_gear_btn, 432, 8);
    lv_obj_set_ext_click_area(_gear_btn, 4);

    /* Active content area (y = 56..458, reserving bottom 22px for home swipe gesture) */
    _content = lv_obj_create(_root);
    lv_obj_remove_style_all(_content);
    lv_obj_set_size(_content, 480, 402);
    lv_obj_set_pos(_content, 0, 56);
    lv_obj_clear_flag(_content, LV_OBJ_FLAG_SCROLLABLE);

    _view_container = lv_obj_create(_content);
    lv_obj_remove_style_all(_view_container);
    lv_obj_set_size(_view_container, 480, 402);
    lv_obj_set_pos(_view_container, 0, 0);
    lv_obj_clear_flag(_view_container, LV_OBJ_FLAG_SCROLLABLE);

    /* Floating transient toast banner */
    _notice_banner = lv_obj_create(_root);
    lv_obj_remove_style_all(_notice_banner);
    lv_obj_set_size(_notice_banner, 420, 36);
    lv_obj_set_pos(_notice_banner, 30, 62);
    lv_obj_set_style_radius(_notice_banner, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_notice_banner, lv_color_hex(0x1E2D3D), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_notice_banner, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_border_width(_notice_banner, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(_notice_banner, lv_color_hex(COL_CYAN), LV_PART_MAIN);
    lv_obj_add_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN);

    _notice_label = lv_label_create(_notice_banner);
    lv_label_set_text(_notice_label, "");
    lv_label_set_long_mode(_notice_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(_notice_label, 396);
    lv_obj_set_style_text_align(_notice_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_notice_label, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_notice_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_center(_notice_label);

    updateTopStatus();
    jot_backend_get_snapshot(_snap);
    rebuildView(*_snap);
}

void Jot::destroyUi(void)
{
    _kb_overlay = nullptr;
    _kb_title = nullptr;
    _kb_ta = nullptr;
    _kb = nullptr;
    _kb_mode = KbMode::None;

    _recent_overlay = nullptr;
    _recent_content = nullptr;
    free(_recent_entries);
    _recent_entries = nullptr;
    _recent_entry_count = 0;
    _recent_selected_seq = 0;
    _recent_dirty = false;
    _last_recent_btn_count = 255;

    _bot_overlay = nullptr;
    _bot_status_dot = nullptr;
    _bot_title_label = nullptr;
    _bot_state_pill = nullptr;
    _bot_state_pill_label = nullptr;
    _bot_line_label = nullptr;
    _bot_refresh_btn = nullptr;
    _bot_list = nullptr;
    _bot_composer = nullptr;
    _bot_timer_label = nullptr;
    _bot_stage_label = nullptr;
    _bot_progress_bar = nullptr;
    for (size_t i = 0; i < BOT_WAVE_BAR_COUNT; ++i) {
        _bot_wave_bars[i] = nullptr;
    }
    free(_bot_msgs);
    _bot_msgs = nullptr;
    free(_bot_snap);
    _bot_snap = nullptr;
    _bot_msg_count = 0;
    _bot_rendered_once = false;
    _last_bot_badge_key = -999;

    _cfg_overlay = nullptr;
    _cfg_ts_switch = nullptr;
    _cfg_ts_val = nullptr;
    _cfg_health_val = nullptr;
    _cfg_token_val = nullptr;
    _cfg_server_val = nullptr;
    _cfg_clear_btn = nullptr;
    _cfg_clear_label = nullptr;

    _timer_label = nullptr;
    _stage_label = nullptr;
    _progress_bar = nullptr;
    _stage_elapsed_label = nullptr;
    _idle_health_dot = nullptr;
    _idle_health_label = nullptr;
    for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
        _wave_bars[i] = nullptr;
    }

    if (_root != nullptr) {
        lv_obj_del(_root);
        _root = nullptr;
    }
    _back_btn = nullptr;
    _bot_btn = nullptr;
    _bot_btn_label = nullptr;
    _recent_btn = nullptr;
    _recent_btn_label = nullptr;
    _ts_pill = nullptr;
    _ts_dot = nullptr;
    _ts_label = nullptr;
    _gear_btn = nullptr;
    _content = nullptr;
    _view_container = nullptr;
    _notice_banner = nullptr;
    _notice_label = nullptr;

    app_fonts_release();
}

void Jot::updateTopStatus(void)
{
    if (_ts_dot == nullptr || _ts_label == nullptr) {
        return;
    }
    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);

    uint32_t dot_col = COL_ERR;
    const char *label = "VPN Off";
    if (!net.wifi_connected) {
        dot_col = COL_ERR;
        label = "No Wi-Fi";
    } else {
        switch (net.ts_state) {
        case JOT_TS_CONNECTED:
            dot_col = COL_GREEN;
            label = "Tailnet";
            break;
        case JOT_TS_CONNECTING:
        case JOT_TS_WAITING_WIFI:
            dot_col = COL_AMBER;
            label = "Connecting...";
            break;
        case JOT_TS_NEEDS_LOGIN:
            dot_col = COL_AMBER;
            label = "Login QR";
            break;
        case JOT_TS_ERROR:
            dot_col = COL_ERR;
            label = "VPN Error";
            break;
        case JOT_TS_OFF:
        default:
            dot_col = COL_ERR;
            label = "VPN Off";
            break;
        }
    }
    lv_obj_set_style_bg_color(_ts_dot, lv_color_hex(dot_col), LV_PART_MAIN);
    lv_label_set_text(_ts_label, label);
}

void Jot::updateNotice(const jot_snapshot_t &snap)
{
    if (_notice_banner == nullptr || _notice_label == nullptr) {
        return;
    }
    const uint32_t now = lv_tick_get();
    if (snap.notice_rev != _last_notice_rev && snap.notice_msg[0]) {
        _last_notice_rev = snap.notice_rev;
        _notice_hide_tick = now + 3200;
        lv_label_set_text(_notice_label, snap.notice_msg);
        lv_obj_set_style_border_color(
            _notice_banner,
            lv_color_hex(snap.notice_is_error ? COL_ERR : COL_CYAN),
            LV_PART_MAIN);
        lv_obj_clear_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(_notice_banner);
    }
    if (_notice_hide_tick != 0 && static_cast<int32_t>(now - _notice_hide_tick) >= 0) {
        _notice_hide_tick = 0;
        lv_obj_add_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN);
    }
}

void Jot::rebuildView(const jot_snapshot_t &snap)
{
    if (_view_container == nullptr) {
        return;
    }
    _timer_label = nullptr;
    _stage_label = nullptr;
    _progress_bar = nullptr;
    _stage_elapsed_label = nullptr;
    _idle_health_dot = nullptr;
    _idle_health_label = nullptr;
    for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
        _wave_bars[i] = nullptr;
    }

    lv_obj_clean(_view_container);

    switch (snap.state) {
    case JOT_STATE_SETUP_NEEDED:
        buildSetupView(_view_container);
        break;
    case JOT_STATE_IDLE:
        buildIdleView(_view_container);
        break;
    case JOT_STATE_RECORDING:
        buildRecordingView(_view_container);
        break;
    case JOT_STATE_TRANSCRIBING:
        buildProgressView(_view_container, true, snap);
        break;
    case JOT_STATE_ERROR_TRANSCRIBE:
        buildErrorView(_view_container, true, snap);
        break;
    case JOT_STATE_REVIEW:
        buildReviewView(_view_container, snap);
        break;
    case JOT_STATE_SENDING_ROUTING:
        buildProgressView(_view_container, false, snap);
        break;
    case JOT_STATE_ERROR_CAPTURE:
        buildErrorView(_view_container, false, snap);
        break;
    case JOT_STATE_ROUTED:
        buildRoutedView(_view_container, snap);
        break;
    }

    if (_gear_btn != nullptr) {
        if (snap.state == JOT_STATE_RECORDING) {
            lv_obj_add_state(_gear_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_state(_gear_btn, LV_STATE_DISABLED);
        }
    }
    if (_recent_btn != nullptr) {
        if (snap.state == JOT_STATE_RECORDING) {
            lv_obj_add_state(_recent_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_state(_recent_btn, LV_STATE_DISABLED);
        }
    }
    if (_bot_btn != nullptr) {
        if (snap.state == JOT_STATE_RECORDING) {
            lv_obj_add_state(_bot_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_state(_bot_btn, LV_STATE_DISABLED);
        }
    }

    _rendered_once = true;
    _rendered_rev = snap.state_rev;
    _rendered_state = snap.state;
}

void Jot::buildSetupView(lv_obj_t *parent)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 456, 332);
    lv_obj_set_pos(card, 12, 34);
    lv_obj_set_style_radius(card, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 20, LV_PART_MAIN);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, "Jot Token Required");
    lv_obj_set_style_text_font(t, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(t, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 2);

    lv_obj_t *desc = lv_label_create(card);
    lv_label_set_text(desc, "Place jot_token.txt on microSD\nor enter your brad token below.");
    lv_obj_set_width(desc, 412);
    lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(desc, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(desc, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_align(desc, LV_ALIGN_TOP_MID, 0, 44);

    lv_obj_t *sd_btn = make_btn(
        card, 416, 54, COL_CYAN, 0, LV_SYMBOL_SD_CARD "  Import from SD",
        0x06101B, &lv_font_montserrat_18, import_sd_cb, this);
    lv_obj_align(sd_btn, LV_ALIGN_TOP_MID, 0, 110);

    lv_obj_t *kb_btn = make_btn(
        card, 416, 54, COL_BTN, COL_BORDER, LV_SYMBOL_EDIT "  Enter Token on Screen",
        COL_TEXT, &lv_font_montserrat_18, open_token_kb_cb, this);
    lv_obj_align(kb_btn, LV_ALIGN_TOP_MID, 0, 178);

    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);
    if (net.ts_state != JOT_TS_CONNECTED) {
        lv_obj_t *ts_btn = make_btn(
            card, 416, 48, COL_CARD_ALT, 0x3A4D6B, "Enable Tailscale VPN",
            COL_CYAN, &lv_font_montserrat_16, enable_ts_cb, this);
        lv_obj_align(ts_btn, LV_ALIGN_TOP_MID, 0, 246);
    }
}

void Jot::buildIdleView(lv_obj_t *parent)
{
    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);

    lv_obj_t *prompt = lv_label_create(parent);
    if (net.wifi_connected && net.ts_state == JOT_TS_CONNECTING) {
        lv_label_set_text(prompt, "Tailscale waking up - ready to record");
        lv_obj_set_style_text_color(prompt, lv_color_hex(COL_AMBER), LV_PART_MAIN);
    } else {
        lv_label_set_text(prompt, "Tap to record a Jot");
        lv_obj_set_style_text_color(prompt, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    }
    lv_obj_set_style_text_font(prompt, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_align(prompt, LV_ALIGN_TOP_MID, 0, 18);

    _timer_label = lv_label_create(parent);
    lv_label_set_text(_timer_label, "00:00.0");
    lv_obj_set_style_text_font(_timer_label, &lv_font_montserrat_44, LV_PART_MAIN);
    lv_obj_set_style_text_color(_timer_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(_timer_label, LV_ALIGN_TOP_MID, 0, 52);

    /* Waveform box */
    lv_obj_t *wave_box = lv_obj_create(parent);
    lv_obj_remove_style_all(wave_box);
    lv_obj_set_size(wave_box, 432, 96);
    lv_obj_set_pos(wave_box, 24, 114);
    lv_obj_set_style_radius(wave_box, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(wave_box, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(wave_box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(wave_box, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(wave_box, lv_color_hex(0x1E2837), LV_PART_MAIN);
    lv_obj_set_flex_flow(wave_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wave_box, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(wave_box, 12, LV_PART_MAIN);
    lv_obj_clear_flag(wave_box, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
        lv_obj_t *bar = lv_obj_create(wave_box);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 7, 8);
        lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, lv_color_hex(0x2D3C52), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        _wave_bars[i] = bar;
    }

    /* Circular record button (112x112 ring, 70x70 red dot) */
    lv_obj_t *rec_btn = lv_button_create(parent);
    lv_obj_set_size(rec_btn, 112, 112);
    lv_obj_align(rec_btn, LV_ALIGN_TOP_MID, 0, 232);
    lv_obj_set_style_radius(rec_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(rec_btn, lv_color_hex(0x2B141A), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(rec_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(rec_btn, 4, LV_PART_MAIN);
    lv_obj_set_style_border_color(rec_btn, lv_color_hex(COL_RED), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(rec_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(rec_btn, record_btn_cb, LV_EVENT_CLICKED, this);

    lv_obj_t *dot = lv_obj_create(rec_btn);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 70, 70);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dot, lv_color_hex(COL_RED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(dot);

    lv_obj_t *hint = lv_label_create(parent);
    lv_label_set_text(hint, "16 kHz mono  -  max 01:30");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 350);

    lv_obj_t *health_pill = lv_button_create(parent);
    lv_obj_set_height(health_pill, 26);
    lv_obj_set_width(health_pill, LV_SIZE_CONTENT);
    lv_obj_align(health_pill, LV_ALIGN_TOP_MID, 0, 372);
    lv_obj_set_style_radius(health_pill, 13, LV_PART_MAIN);
    lv_obj_set_style_bg_color(health_pill, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(health_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(health_pill, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(health_pill, lv_color_hex(0x1E2837), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(health_pill, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(health_pill, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(health_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(health_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(health_pill, 6, LV_PART_MAIN);
    lv_obj_add_event_cb(health_pill, check_health_cb, LV_EVENT_CLICKED, this);

    _idle_health_dot = lv_obj_create(health_pill);
    lv_obj_remove_style_all(_idle_health_dot);
    lv_obj_set_size(_idle_health_dot, 7, 7);
    lv_obj_set_style_radius(_idle_health_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_idle_health_dot, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_idle_health_dot, LV_OPA_COVER, LV_PART_MAIN);

    _idle_health_label = lv_label_create(health_pill);
    lv_label_set_text(_idle_health_label, "Minty: tap to check");
    lv_obj_set_style_text_font(_idle_health_label, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_idle_health_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
}

void Jot::buildRecordingView(lv_obj_t *parent)
{
    memset(_wave_history, 0, sizeof(_wave_history));

    lv_obj_t *prompt = lv_label_create(parent);
    lv_label_set_text(prompt, "Listening...");
    lv_obj_set_style_text_font(prompt, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(prompt, lv_color_hex(COL_RED), LV_PART_MAIN);
    lv_obj_align(prompt, LV_ALIGN_TOP_MID, 0, 16);

    _timer_label = lv_label_create(parent);
    lv_label_set_text(_timer_label, "00:00.0");
    lv_obj_set_style_text_font(_timer_label, &lv_font_montserrat_44, LV_PART_MAIN);
    lv_obj_set_style_text_color(_timer_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(_timer_label, LV_ALIGN_TOP_MID, 0, 50);

    lv_obj_t *wave_box = lv_obj_create(parent);
    lv_obj_remove_style_all(wave_box);
    lv_obj_set_size(wave_box, 432, 96);
    lv_obj_set_pos(wave_box, 24, 114);
    lv_obj_set_style_radius(wave_box, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(wave_box, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(wave_box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(wave_box, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(wave_box, lv_color_hex(0x3D1F28), LV_PART_MAIN);
    lv_obj_set_flex_flow(wave_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wave_box, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(wave_box, 12, LV_PART_MAIN);
    lv_obj_clear_flag(wave_box, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
        lv_obj_t *bar = lv_obj_create(wave_box);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 7, 10);
        lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, lv_color_hex(COL_CYAN), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        _wave_bars[i] = bar;
    }

    lv_obj_t *cancel_btn = make_btn(
        parent, 104, 48, COL_BTN, COL_BORDER, "Cancel",
        COL_TEXT, &lv_font_montserrat_16, cancel_rec_cb, this);
    lv_obj_set_pos(cancel_btn, 24, 264);

    lv_obj_t *stop_btn = lv_button_create(parent);
    lv_obj_set_size(stop_btn, 112, 112);
    lv_obj_align(stop_btn, LV_ALIGN_TOP_MID, 0, 232);
    lv_obj_set_style_radius(stop_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(stop_btn, lv_color_hex(0x2B141A), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(stop_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(stop_btn, 4, LV_PART_MAIN);
    lv_obj_set_style_border_color(stop_btn, lv_color_hex(COL_RED), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(stop_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(stop_btn, stop_btn_cb, LV_EVENT_CLICKED, this);

    lv_obj_t *sq = lv_obj_create(stop_btn);
    lv_obj_remove_style_all(sq);
    lv_obj_set_size(sq, 46, 46);
    lv_obj_set_style_radius(sq, 10, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sq, lv_color_hex(COL_RED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(sq, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(sq);

    lv_obj_t *hint = lv_label_create(parent);
    lv_label_set_text(hint, "Tap stop to transcribe  -  max 01:30");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 358);
}

void Jot::buildProgressView(lv_obj_t *parent, bool is_transcribing, const jot_snapshot_t &snap)
{
    if (!is_transcribing && snap.transcript[0]) {
        lv_obj_t *preview = lv_label_create(parent);
        lv_label_set_text(preview, snap.transcript);
        lv_obj_set_width(preview, 432);
        lv_obj_set_height(preview, 54);
        lv_label_set_long_mode(preview, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_align(preview, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(preview, text_font_20(), LV_PART_MAIN);
        lv_obj_set_style_text_color(preview, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        lv_obj_align(preview, LV_ALIGN_TOP_MID, 0, 22);
    }

    lv_obj_t *spin = lv_spinner_create(parent);
    lv_obj_set_size(spin, 60, 60);
    lv_obj_align(spin, LV_ALIGN_TOP_MID, 0, is_transcribing ? 90 : 94);
    lv_obj_set_style_arc_width(spin, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x263144), LV_PART_MAIN);
    lv_obj_set_style_arc_color(spin, lv_color_hex(COL_CYAN), LV_PART_INDICATOR);

    _stage_label = lv_label_create(parent);
    lv_label_set_text(_stage_label, is_transcribing ? "Connecting to Tailnet..." : "Sending to Jot...");
    lv_obj_set_width(_stage_label, 432);
    lv_obj_set_style_text_align(_stage_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_stage_label, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(_stage_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(_stage_label, LV_ALIGN_TOP_MID, 0, 174);

    if (is_transcribing) {
        _progress_bar = lv_bar_create(parent);
        lv_obj_set_size(_progress_bar, 280, 8);
        lv_obj_align(_progress_bar, LV_ALIGN_TOP_MID, 0, 218);
        lv_bar_set_range(_progress_bar, 0, 100);
        lv_bar_set_value(_progress_bar, 0, LV_ANIM_OFF);
        lv_obj_set_style_radius(_progress_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_radius(_progress_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(_progress_bar, lv_color_hex(0x222D3D), LV_PART_MAIN);
        lv_obj_set_style_bg_color(_progress_bar, lv_color_hex(COL_CYAN), LV_PART_INDICATOR);
    }

    lv_obj_t *cancel = make_btn(
        parent, 168, 48, COL_BTN, COL_BORDER, "Cancel",
        COL_TEXT, &lv_font_montserrat_18, cancel_op_cb, this);
    lv_obj_align(cancel, LV_ALIGN_TOP_MID, 0, 290);

    _stage_elapsed_label = lv_label_create(parent);
    lv_label_set_text(_stage_elapsed_label, "");
    lv_obj_set_style_text_font(_stage_elapsed_label, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(
        _stage_elapsed_label, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_align(_stage_elapsed_label, LV_ALIGN_TOP_MID, 0, is_transcribing ? 240 : 212);
}

void Jot::buildErrorView(lv_obj_t *parent, bool is_transcribe, const jot_snapshot_t &snap)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 456, 304);
    lv_obj_set_pos(card, 12, 48);
    lv_obj_set_style_radius(card, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(0x4E2830), LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 20, LV_PART_MAIN);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(card);
    lv_label_set_text(hdr, is_transcribe ? "Transcription Failed" : "Could Not Send Jot");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(hdr, lv_color_hex(COL_ERR), LV_PART_MAIN);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 4);

    lv_obj_t *msg = lv_label_create(card);
    lv_label_set_text(msg, snap.error_msg[0] ? snap.error_msg : "Network error");
    lv_obj_set_width(msg, 408);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(msg, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(msg, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 56);

    lv_obj_t *retry_btn = make_btn(
        card, 412, 54, COL_CYAN, 0,
        is_transcribe ? LV_SYMBOL_REFRESH "  Retry Upload" : LV_SYMBOL_REFRESH "  Retry Send",
        0x06101B, &lv_font_montserrat_18,
        is_transcribe ? retry_transcribe_cb : send_capture_cb, this);
    lv_obj_align(retry_btn, LV_ALIGN_TOP_MID, 0, 146);

    if (snap.error_is_auth) {
        lv_obj_t *left = make_btn(
            card, 200, 50, COL_BTN, COL_BORDER, "Jot Settings",
            COL_TEXT, &lv_font_montserrat_16, gear_btn_cb, this);
        lv_obj_set_pos(left, 2, 214);
        lv_obj_t *right = make_btn(
            card, 200, 50, COL_BTN, COL_BORDER,
            is_transcribe ? "Re-record" : "Back to Text",
            COL_TEXT, &lv_font_montserrat_16,
            is_transcribe ? discard_idle_cb : back_review_cb, this);
        lv_obj_set_pos(right, 214, 214);
    } else if (snap.error_is_wifi) {
        lv_obj_t *left = make_btn(
            card, 200, 50, COL_BTN, COL_BORDER, "WLAN Settings",
            COL_CYAN, &lv_font_montserrat_16, open_wlan_cb, this);
        lv_obj_set_pos(left, 2, 214);
        lv_obj_t *right = make_btn(
            card, 200, 50, COL_BTN, COL_BORDER, "Re-record",
            COL_TEXT, &lv_font_montserrat_16, discard_idle_cb, this);
        lv_obj_set_pos(right, 214, 214);
    } else {
        lv_obj_t *alt = make_btn(
            card, 412, 50, COL_BTN, COL_BORDER,
            is_transcribe ? "Re-record" : "Back to Text",
            COL_TEXT, &lv_font_montserrat_18,
            is_transcribe ? discard_idle_cb : back_review_cb, this);
        lv_obj_align(alt, LV_ALIGN_TOP_MID, 0, 214);
    }
}

void Jot::buildReviewView(lv_obj_t *parent, const jot_snapshot_t &snap)
{
    lv_obj_t *cap = lv_label_create(parent);
    lv_label_set_text(cap, "Dictation");
    lv_obj_set_style_text_font(cap, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(cap, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(cap, 16, 14);

    lv_obj_t *edit_btn = make_btn(
        parent, 78, 32, COL_CARD_ALT, COL_BORDER, "Edit",
        COL_CYAN, &lv_font_montserrat_14, edit_transcript_cb, this);
    lv_obj_set_pos(edit_btn, 390, 8);

    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 456, 274);
    lv_obj_set_pos(card, 12, 48);
    lv_obj_set_style_radius(card, 16, LV_PART_MAIN);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);
    lv_obj_set_scroll_dir(card, LV_DIR_VER);

    lv_obj_t *txt = lv_label_create(card);
    lv_label_set_text(txt, snap.transcript);
    lv_obj_set_width(txt, 420);
    lv_label_set_long_mode(txt, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(txt, text_font_20(), LV_PART_MAIN);
    lv_obj_set_style_text_color(txt, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_line_space(txt, 4, LV_PART_MAIN);

    lv_obj_t *discard = make_btn(
        parent, 140, 56, COL_BTN, COL_BORDER, "Re-record",
        COL_TEXT, &lv_font_montserrat_18, discard_idle_cb, this);
    lv_obj_set_pos(discard, 12, 336);

    lv_obj_t *send = make_btn(
        parent, 304, 56, COL_CYAN, 0, LV_SYMBOL_OK "  Send",
        0x06101B, &lv_font_montserrat_22, send_capture_cb, this);
    lv_obj_set_pos(send, 164, 336);
}

void Jot::buildRoutedView(lv_obj_t *parent, const jot_snapshot_t &snap)
{
    const bool has_outcomes = (snap.note.outcome_count > 0 && !snap.note.kept_as_note);

    /* Summary header strip */
    lv_obj_t *pill = lv_obj_create(parent);
    lv_obj_remove_style_all(pill);
    lv_obj_set_height(pill, 32);
    lv_obj_set_width(pill, LV_SIZE_CONTENT);
    lv_obj_set_pos(pill, 12, 10);
    lv_obj_set_style_radius(pill, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(pill, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);

    char hdr_buf[64];
    uint32_t pill_bg = 0x163125;
    uint32_t pill_fg = COL_GREEN;
    if (snap.note.kept_as_note) {
        strlcpy(hdr_buf, "Kept as Note", sizeof(hdr_buf));
        pill_bg = 0x16293B;
        pill_fg = COL_CYAN;
    } else if (snap.note.still_classifying) {
        strlcpy(hdr_buf, "Captured - routing still running", sizeof(hdr_buf));
        pill_bg = 0x342815;
        pill_fg = COL_AMBER;
    } else if (snap.note.routing_failed) {
        strlcpy(hdr_buf, "Routing failed - saved as note", sizeof(hdr_buf));
        pill_bg = 0x342815;
        pill_fg = COL_AMBER;
    } else if (snap.note.outcome_count == 0) {
        strlcpy(hdr_buf, "Kept as Note", sizeof(hdr_buf));
        pill_bg = 0x16293B;
        pill_fg = COL_CYAN;
    } else {
        snprintf(hdr_buf, sizeof(hdr_buf), "Routed (%u%s)",
                 static_cast<unsigned>(snap.note.outcome_count),
                 snap.note.extra_outcome_count ? "+" : "");
    }
    lv_obj_set_style_bg_color(pill, lv_color_hex(pill_bg), LV_PART_MAIN);
    lv_obj_t *pill_lbl = lv_label_create(pill);
    lv_label_set_text(pill_lbl, hdr_buf);
    lv_obj_set_style_text_font(pill_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(pill_lbl, lv_color_hex(pill_fg), LV_PART_MAIN);
    lv_obj_center(pill_lbl);

    if (snap.note.still_classifying) {
        lv_obj_t *ref_btn = make_btn(
            parent, 92, 32, COL_CARD_ALT, COL_BORDER,
            snap.refresh_pending ? "..." : "Refresh",
            COL_CYAN, &lv_font_montserrat_14, refresh_note_cb, this);
        lv_obj_set_pos(ref_btn, 376, 10);
    }

    /* Scrollable outcomes list */
    lv_obj_t *list = lv_obj_create(parent);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 456, 276);
    lv_obj_set_pos(list, 12, 48);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 8, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    if (!has_outcomes) {
        lv_obj_t *card = lv_obj_create(list);
        lv_obj_remove_style_all(card);
        lv_obj_set_width(card, 456);
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, 8, LV_PART_MAIN);

        lv_obj_t *st = lv_label_create(card);
        lv_label_set_text(st, "Saved in Notes");
        lv_obj_set_style_text_font(st, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(st, lv_color_hex(COL_CYAN), LV_PART_MAIN);

        lv_obj_t *txt = lv_label_create(card);
        lv_label_set_text(txt, snap.transcript);
        lv_obj_set_width(txt, 420);
        lv_label_set_long_mode(txt, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(txt, text_font_20(), LV_PART_MAIN);
        lv_obj_set_style_text_color(txt, lv_color_hex(0xA8B1B8), LV_PART_MAIN);
    } else {
        for (uint8_t i = 0; i < snap.note.outcome_count; ++i) {
            const jot_outcome_t &oc = snap.note.outcomes[i];
            lv_obj_t *card = lv_obj_create(list);
            lv_obj_remove_style_all(card);
            lv_obj_set_size(card, 456, 86);
            lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
            lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
            lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
            lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

            const char *type_lbl = "ITEM";
            uint32_t type_col = COL_CYAN;
            char sub[96] = {};
            if (strcmp(oc.target_type, "task") == 0) {
                type_lbl = "TASK";
                type_col = COL_CYAN;
                if (oc.for_name[0]) {
                    snprintf(sub, sizeof(sub), " - For %s", oc.for_name);
                }
            } else if (strcmp(oc.target_type, "list_entry") == 0) {
                type_lbl = "LIST";
                type_col = COL_GREEN;
                if (oc.list_name[0]) {
                    snprintf(sub, sizeof(sub), " - %s", oc.list_name);
                }
            } else if (strcmp(oc.target_type, "event") == 0) {
                type_lbl = "EVENT";
                type_col = COL_AMBER;
                if (oc.for_name[0]) {
                    snprintf(sub, sizeof(sub), " - For %s", oc.for_name);
                }
            }

            char meta[128];
            snprintf(meta, sizeof(meta), "%s%s", type_lbl, sub);
            lv_obj_t *meta_lbl = lv_label_create(card);
            lv_label_set_text(meta_lbl, meta);
            lv_obj_set_width(meta_lbl, 330);
            lv_label_set_long_mode(meta_lbl, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_font(meta_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(
                meta_lbl, lv_color_hex(oc.undone ? COL_DIM : type_col), LV_PART_MAIN);
            lv_obj_set_pos(meta_lbl, 14, 10);

            lv_obj_t *title_lbl = lv_label_create(card);
            lv_label_set_text(title_lbl, oc.title[0] ? oc.title : "(untitled)");
            lv_obj_set_size(title_lbl, 330, 50);
            lv_label_set_long_mode(title_lbl, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_font(title_lbl, text_font_20(), LV_PART_MAIN);
            lv_obj_set_style_text_color(
                title_lbl, lv_color_hex(oc.undone ? COL_DIM : COL_TEXT), LV_PART_MAIN);
            lv_obj_set_pos(title_lbl, 14, 30);

            const char *btn_txt = oc.undone ? "Undone" : (oc.undo_pending ? "..." : "Undo");
            lv_obj_t *ubtn = make_btn(
                card, 92, 42,
                oc.undone ? 0x1A212D : COL_UNDO_BG,
                oc.undone ? 0x263144 : COL_UNDO_FG,
                btn_txt,
                oc.undone ? COL_DIM : COL_UNDO_FG,
                &lv_font_montserrat_16,
                undo_outcome_cb,
                reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            lv_obj_set_pos(ubtn, 352, 22);
            lv_obj_set_ext_click_area(ubtn, 6);
            if (oc.undone || oc.undo_pending) {
                lv_obj_add_state(ubtn, LV_STATE_DISABLED);
            }
        }

        if (snap.note.extra_outcome_count > 0) {
            lv_obj_t *more = lv_label_create(list);
            char mbuf[32];
            snprintf(mbuf, sizeof(mbuf), "+%u more",
                     static_cast<unsigned>(snap.note.extra_outcome_count));
            lv_label_set_text(more, mbuf);
            lv_obj_set_style_text_font(more, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(more, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        }
    }

    /* Bottom action row */
    if (has_outcomes) {
        lv_obj_t *keep = make_btn(
            parent, 196, 56, COL_CARD_ALT, 0x3A4D6B,
            snap.keep_note_pending ? "..." : "Keep as Note",
            COL_TEXT, &lv_font_montserrat_18, keep_note_cb, this);
        lv_obj_set_pos(keep, 12, 336);
        if (snap.keep_note_pending) {
            lv_obj_add_state(keep, LV_STATE_DISABLED);
        }

        lv_obj_t *next = make_btn(
            parent, 248, 56, COL_CYAN, 0, "New Jot",
            0x06101B, &lv_font_montserrat_20, discard_idle_cb, this);
        lv_obj_set_pos(next, 220, 336);
    } else {
        lv_obj_t *next = make_btn(
            parent, 456, 56, COL_CYAN, 0, "New Jot",
            0x06101B, &lv_font_montserrat_20, discard_idle_cb, this);
        lv_obj_set_pos(next, 12, 336);
    }
}

void Jot::updateLiveWidgets(const jot_snapshot_t &snap)
{
    const uint32_t now = lv_tick_get();

    if (_recent_btn_label != nullptr && snap.history_count != _last_recent_btn_count) {
        _last_recent_btn_count = snap.history_count;
        char rbuf[20];
        if (snap.history_count > 0) {
            snprintf(rbuf, sizeof(rbuf), "Recent %u", static_cast<unsigned>(snap.history_count));
            lv_obj_set_style_text_color(_recent_btn_label, lv_color_hex(COL_CYAN), LV_PART_MAIN);
        } else {
            strlcpy(rbuf, "Recent", sizeof(rbuf));
            lv_obj_set_style_text_color(_recent_btn_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        }
        lv_label_set_text(_recent_btn_label, rbuf);
    }

    if (_bot_btn_label != nullptr) {
        const int badge_key = snap.bot_state_valid
                                  ? (snap.bot_unread > 0 ? (1000 + snap.bot_unread)
                                                         : (snap.bot_needs > 0 ? -1 : 0))
                                  : -2;
        if (badge_key != _last_bot_badge_key) {
            _last_bot_badge_key = badge_key;
            char bbuf[20];
            if (snap.bot_state_valid && snap.bot_unread > 0) {
                snprintf(bbuf, sizeof(bbuf), "BBot %d", snap.bot_unread);
                lv_obj_set_style_text_color(_bot_btn_label, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            } else if (snap.bot_state_valid && snap.bot_needs > 0) {
                strlcpy(bbuf, "BBot !", sizeof(bbuf));
                lv_obj_set_style_text_color(_bot_btn_label, lv_color_hex(COL_AMBER), LV_PART_MAIN);
            } else {
                strlcpy(bbuf, "BBot", sizeof(bbuf));
                lv_obj_set_style_text_color(_bot_btn_label, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            }
            lv_label_set_text(_bot_btn_label, bbuf);
        }
    }

    if (snap.state == JOT_STATE_IDLE && _idle_health_dot != nullptr && _idle_health_label != nullptr) {
        uint32_t dot_col = COL_DIM;
        char htxt[96];
        switch (snap.health_state) {
        case JOT_HEALTH_CHECKING:
            dot_col = COL_AMBER;
            strlcpy(htxt, "Minty: checking...", sizeof(htxt));
            break;
        case JOT_HEALTH_OK:
            dot_col = COL_GREEN;
            snprintf(htxt, sizeof(htxt), "Minty: %s",
                     snap.health_summary[0] ? snap.health_summary : "Ready");
            break;
        case JOT_HEALTH_ERROR:
            dot_col = COL_ERR;
            snprintf(htxt, sizeof(htxt), "Minty: %s (tap retry)",
                     snap.health_summary[0] ? snap.health_summary : "Unreachable");
            break;
        case JOT_HEALTH_UNKNOWN:
        default:
            dot_col = COL_DIM;
            strlcpy(htxt, "Minty: tap to check", sizeof(htxt));
            break;
        }
        lv_obj_set_style_bg_color(_idle_health_dot, lv_color_hex(dot_col), LV_PART_MAIN);
        lv_label_set_text(_idle_health_label, htxt);
    }

    if (snap.state == JOT_STATE_RECORDING) {
        if (_timer_label != nullptr) {
            char buf[24];
            format_elapsed(snap.elapsed_ms, buf, sizeof(buf));
            lv_label_set_text(_timer_label, buf);
        }
        if (now - _last_wave_tick >= 50) {
            _last_wave_tick = now;
            memmove(_wave_history, _wave_history + 1, WAVE_BAR_COUNT - 1);
            _wave_history[WAVE_BAR_COUNT - 1] = snap.audio_level;
            for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
                if (_wave_bars[i] != nullptr) {
                    const int h = 8 + (static_cast<int>(_wave_history[i]) * 68) / 100;
                    lv_obj_set_height(_wave_bars[i], h);
                }
            }
        }
    } else if (snap.state == JOT_STATE_TRANSCRIBING || snap.state == JOT_STATE_SENDING_ROUTING) {
        if (_stage_label != nullptr) {
            char buf[64];
            switch (snap.progress_stage) {
            case JOT_PROGRESS_CONNECTING:
                strlcpy(buf, "Connecting to Tailnet...", sizeof(buf));
                break;
            case JOT_PROGRESS_UPLOADING:
                snprintf(buf, sizeof(buf), "Uploading (%u%%)...",
                         static_cast<unsigned>(snap.progress_pct));
                break;
            case JOT_PROGRESS_TRANSCRIBING:
                strlcpy(buf, "Transcribing...", sizeof(buf));
                break;
            case JOT_PROGRESS_SENDING:
                strlcpy(buf, "Sending to Jot...", sizeof(buf));
                break;
            case JOT_PROGRESS_ROUTING:
                strlcpy(buf, "Routing note...", sizeof(buf));
                break;
            }
            lv_label_set_text(_stage_label, buf);
        }
        if (_progress_bar != nullptr) {
            lv_bar_set_value(
                _progress_bar,
                snap.progress_stage == JOT_PROGRESS_TRANSCRIBING ? 100 : snap.progress_pct,
                LV_ANIM_OFF);
        }
    }
}

void Jot::showConfigSheet(void)
{
    if (_cfg_overlay != nullptr || _root == nullptr) {
        return;
    }
    _clear_armed = false;

    _cfg_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_cfg_overlay);
    lv_obj_set_size(_cfg_overlay, 480, 480);
    lv_obj_set_style_bg_color(_cfg_overlay, lv_color_hex(0x04070B), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_cfg_overlay, LV_OPA_90, LV_PART_MAIN);
    lv_obj_add_flag(_cfg_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_cfg_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(_cfg_overlay, cfg_backdrop_cb, LV_EVENT_CLICKED, this);

    lv_obj_t *sheet = lv_obj_create(_cfg_overlay);
    lv_obj_remove_style_all(sheet);
    lv_obj_set_size(sheet, 456, 412);
    lv_obj_set_pos(sheet, 12, 34);
    lv_obj_set_style_radius(sheet, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sheet, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(sheet, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(sheet, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(sheet, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(sheet);
    lv_label_set_text(t, "Jot Settings");
    lv_obj_set_style_text_font(t, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(t, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(t, 18, 16);

    lv_obj_t *close_btn = make_btn(
        sheet, 44, 44, COL_BTN, COL_BORDER, LV_SYMBOL_CLOSE,
        COL_TEXT, &lv_font_montserrat_16, cfg_close_cb, this);
    lv_obj_set_pos(close_btn, 396, 8);
    lv_obj_set_ext_click_area(close_btn, 4);

    /* Tailscale toggle row */
    lv_obj_t *ts_row = lv_obj_create(sheet);
    lv_obj_remove_style_all(ts_row);
    lv_obj_set_size(ts_row, 424, 52);
    lv_obj_set_pos(ts_row, 16, 58);
    lv_obj_set_style_radius(ts_row, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ts_row, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ts_row, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(ts_row, 14, LV_PART_MAIN);
    lv_obj_t *ts_name = lv_label_create(ts_row);
    lv_label_set_text(ts_name, "Tailscale VPN");
    lv_obj_set_style_text_font(ts_name, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(ts_name, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(ts_name, 0, 6);
    _cfg_ts_val = lv_label_create(ts_row);
    lv_label_set_text(_cfg_ts_val, "Off");
    lv_obj_set_style_text_font(_cfg_ts_val, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_cfg_ts_val, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(_cfg_ts_val, 0, 28);
    _cfg_ts_switch = lv_switch_create(ts_row);
    lv_obj_align(_cfg_ts_switch, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(_cfg_ts_switch, cfg_ts_switch_cb, LV_EVENT_VALUE_CHANGED, this);

    /* Health check row */
    lv_obj_t *hc_btn = lv_button_create(sheet);
    lv_obj_set_size(hc_btn, 424, 52);
    lv_obj_set_pos(hc_btn, 16, 116);
    lv_obj_set_style_radius(hc_btn, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(hc_btn, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_width(hc_btn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(hc_btn, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(hc_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(hc_btn, check_health_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *hc_n = lv_label_create(hc_btn);
    lv_label_set_text(hc_n, "Minty Health (tap to test)");
    lv_obj_set_style_text_font(hc_n, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(hc_n, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(hc_n, 4, 0);
    _cfg_health_val = lv_label_create(hc_btn);
    lv_label_set_text(_cfg_health_val, "Not checked");
    lv_obj_set_width(_cfg_health_val, 396);
    lv_label_set_long_mode(_cfg_health_val, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_cfg_health_val, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_cfg_health_val, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(_cfg_health_val, 4, 22);

    /* Token row */
    lv_obj_t *tok_btn = lv_button_create(sheet);
    lv_obj_set_size(tok_btn, 424, 52);
    lv_obj_set_pos(tok_btn, 16, 174);
    lv_obj_set_style_radius(tok_btn, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(tok_btn, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_width(tok_btn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(tok_btn, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(tok_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(tok_btn, open_token_kb_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *tok_n = lv_label_create(tok_btn);
    lv_label_set_text(tok_n, "API Token (tap to edit)");
    lv_obj_set_style_text_font(tok_n, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(tok_n, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(tok_n, 4, 0);
    _cfg_token_val = lv_label_create(tok_btn);
    lv_label_set_text(_cfg_token_val, "Not set");
    lv_obj_set_style_text_font(_cfg_token_val, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_cfg_token_val, lv_color_hex(COL_CYAN), LV_PART_MAIN);
    lv_obj_set_pos(_cfg_token_val, 4, 22);

    /* Server row */
    lv_obj_t *srv_btn = lv_button_create(sheet);
    lv_obj_set_size(srv_btn, 424, 52);
    lv_obj_set_pos(srv_btn, 16, 232);
    lv_obj_set_style_radius(srv_btn, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(srv_btn, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_width(srv_btn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(srv_btn, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(srv_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(srv_btn, open_host_kb_cb, LV_EVENT_CLICKED, this);
    lv_obj_t *srv_n = lv_label_create(srv_btn);
    lv_label_set_text(srv_n, "Server Host");
    lv_obj_set_style_text_font(srv_n, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(srv_n, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(srv_n, 4, 0);
    _cfg_server_val = lv_label_create(srv_btn);
    lv_label_set_text(_cfg_server_val, "");
    lv_obj_set_width(_cfg_server_val, 396);
    lv_label_set_long_mode(_cfg_server_val, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_cfg_server_val, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_cfg_server_val, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(_cfg_server_val, 4, 22);

    lv_obj_t *sd_btn = make_btn(
        sheet, 424, 48, COL_CYAN, 0, LV_SYMBOL_SD_CARD "  Import /sdcard/jot_token.txt",
        0x06101B, &lv_font_montserrat_16, import_sd_cb, this);
    lv_obj_set_pos(sd_btn, 16, 294);

    _cfg_clear_btn = make_btn(
        sheet, 424, 46, COL_UNDO_BG, COL_UNDO_FG, "Clear Stored Token",
        COL_UNDO_FG, &lv_font_montserrat_16, cfg_clear_token_cb, this);
    lv_obj_set_pos(_cfg_clear_btn, 16, 350);
    _cfg_clear_label = lv_obj_get_child(_cfg_clear_btn, 0);

    refreshConfigSheet();
}

void Jot::refreshConfigSheet(void)
{
    if (_cfg_overlay == nullptr || _snap == nullptr) {
        return;
    }
    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);

    if (_cfg_ts_val != nullptr) {
        char ts_txt[48];
        if (net.ts_state == JOT_TS_CONNECTED && net.ts_ip_str[0]) {
            snprintf(ts_txt, sizeof(ts_txt), "Connected %s", net.ts_ip_str);
        } else {
            snprintf(ts_txt, sizeof(ts_txt), "%s", net.ts_label);
        }
        lv_label_set_text(_cfg_ts_val, ts_txt);
    }
    if (_cfg_ts_switch != nullptr) {
        _suppress_switch_evt = true;
        if (net.ts_enabled) {
            lv_obj_add_state(_cfg_ts_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(_cfg_ts_switch, LV_STATE_CHECKED);
        }
        _suppress_switch_evt = false;
    }
    if (_cfg_health_val != nullptr) {
        uint32_t col = COL_MUTED;
        const char *txt = "Not checked yet";
        if (_snap->health_state == JOT_HEALTH_CHECKING) {
            col = COL_AMBER;
            txt = "Checking Tailnet + Minty...";
        } else if (_snap->health_state == JOT_HEALTH_OK) {
            col = COL_GREEN;
            txt = _snap->health_detail[0] ? _snap->health_detail : _snap->health_summary;
        } else if (_snap->health_state == JOT_HEALTH_ERROR) {
            col = COL_ERR;
            txt = _snap->health_detail[0] ? _snap->health_detail : _snap->health_summary;
        }
        lv_obj_set_style_text_color(_cfg_health_val, lv_color_hex(col), LV_PART_MAIN);
        lv_label_set_text(_cfg_health_val, txt);
    }
    if (_cfg_token_val != nullptr) {
        lv_label_set_text(_cfg_token_val, _snap->token_hint);
    }
    if (_cfg_server_val != nullptr) {
        char srv[128];
        snprintf(srv, sizeof(srv), "%s:%u (%s)",
                 _snap->host, static_cast<unsigned>(_snap->port), _snap->fallback_ip);
        lv_label_set_text(_cfg_server_val, srv);
    }
    if (_clear_armed && static_cast<int32_t>(lv_tick_get() - _clear_arm_tick) >= 0) {
        _clear_armed = false;
        if (_cfg_clear_label != nullptr) {
            lv_label_set_text(_cfg_clear_label, "Clear Stored Token");
        }
    }
}

void Jot::hideConfigSheet(void)
{
    if (_cfg_overlay != nullptr) {
        lv_obj_del(_cfg_overlay);
        _cfg_overlay = nullptr;
        _cfg_ts_switch = nullptr;
        _cfg_ts_val = nullptr;
        _cfg_health_val = nullptr;
        _cfg_token_val = nullptr;
        _cfg_server_val = nullptr;
        _cfg_clear_btn = nullptr;
        _cfg_clear_label = nullptr;
    }
}

void Jot::showRecentView(void)
{
    if (_root == nullptr) {
        return;
    }
    if (_recent_overlay != nullptr) {
        _recent_dirty = true;
        lv_obj_move_foreground(_recent_overlay);
        if (_notice_banner != nullptr && !lv_obj_has_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_move_foreground(_notice_banner);
        }
        return;
    }
    if (_recent_entries == nullptr) {
        _recent_entries = static_cast<jot_history_entry_t *>(
            heap_caps_calloc(JOT_HISTORY_MAX, sizeof(jot_history_entry_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_recent_entries == nullptr) {
            _recent_entries = static_cast<jot_history_entry_t *>(
                calloc(JOT_HISTORY_MAX, sizeof(jot_history_entry_t)));
        }
    }
    if (_recent_entries == nullptr) {
        return;
    }

    _recent_selected_seq = 0;
    _recent_dirty = false;

    _recent_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_recent_overlay);
    lv_obj_set_size(_recent_overlay, 480, 480);
    lv_obj_set_style_bg_color(_recent_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_recent_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_recent_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_recent_overlay, LV_OBJ_FLAG_SCROLLABLE);

    _recent_content = lv_obj_create(_recent_overlay);
    lv_obj_remove_style_all(_recent_content);
    lv_obj_set_size(_recent_content, 480, 458);
    lv_obj_set_pos(_recent_content, 0, 0);
    lv_obj_clear_flag(_recent_content, LV_OBJ_FLAG_SCROLLABLE);

    refreshRecentView();
    if (_notice_banner != nullptr && !lv_obj_has_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_move_foreground(_notice_banner);
    }
}

void Jot::hideRecentView(void)
{
    if (_recent_overlay != nullptr) {
        lv_obj_t *old = _recent_overlay;
        _recent_overlay = nullptr;
        _recent_content = nullptr;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(old);
    }
    free(_recent_entries);
    _recent_entries = nullptr;
    _recent_entry_count = 0;
    _recent_selected_seq = 0;
    _recent_dirty = false;
}

void Jot::refreshRecentView(void)
{
    if (_recent_overlay == nullptr || _recent_content == nullptr || _recent_entries == nullptr) {
        return;
    }
    _recent_dirty = false;
    _recent_entry_count = jot_backend_get_history(_recent_entries, JOT_HISTORY_MAX);
    if (_snap != nullptr) {
        _rendered_history_rev = _snap->history_rev;
    }

    lv_obj_clean(_recent_content);

    if (_recent_selected_seq != 0) {
        for (size_t i = 0; i < _recent_entry_count; ++i) {
            if (_recent_entries[i].seq == _recent_selected_seq) {
                buildRecentDetail(_recent_content, _recent_entries[i]);
                return;
            }
        }
        _recent_selected_seq = 0;
    }
    buildRecentList(_recent_content);
}

void Jot::buildRecentList(lv_obj_t *parent)
{
    lv_obj_t *hdr = lv_obj_create(parent);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, 480, 56);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x0C1119), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_width(hdr, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(hdr, lv_color_hex(0x1D2635), LV_PART_MAIN);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back_btn = make_btn(
        hdr, 92, 40, COL_BTN, COL_BORDER, LV_SYMBOL_LEFT " Back",
        COL_TEXT, &lv_font_montserrat_16, recent_back_cb, this);
    lv_obj_set_pos(back_btn, 12, 8);
    lv_obj_set_ext_click_area(back_btn, 4);

    char tbuf[40];
    if (_recent_entry_count > 0) {
        snprintf(tbuf, sizeof(tbuf), "Recent Notes (%u)", static_cast<unsigned>(_recent_entry_count));
    } else {
        strlcpy(tbuf, "Recent Notes", sizeof(tbuf));
    }
    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text(title, tbuf);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_CENTER, 30, 0);

    if (_recent_entry_count == 0) {
        lv_obj_t *empty = lv_obj_create(parent);
        lv_obj_remove_style_all(empty);
        lv_obj_set_size(empty, 456, 180);
        lv_obj_set_pos(empty, 12, 118);
        lv_obj_set_style_radius(empty, 18, LV_PART_MAIN);
        lv_obj_set_style_bg_color(empty, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(empty, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(empty, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(empty, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_clear_flag(empty, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *et = lv_label_create(empty);
        lv_label_set_text(et, "No recent notes yet");
        lv_obj_set_style_text_font(et, &lv_font_montserrat_20, LV_PART_MAIN);
        lv_obj_set_style_text_color(et, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_align(et, LV_ALIGN_TOP_MID, 0, 52);

        lv_obj_t *ed = lv_label_create(empty);
        lv_label_set_text(ed, "Notes recorded and routed from this\ndevice will appear here.");
        lv_obj_set_style_text_align(ed, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(ed, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(ed, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        lv_obj_align(ed, LV_ALIGN_TOP_MID, 0, 92);
        return;
    }

    lv_obj_t *list = lv_obj_create(parent);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 456, 386);
    lv_obj_set_pos(list, 12, 66);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 10, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    for (size_t i = 0; i < _recent_entry_count; ++i) {
        const jot_history_entry_t &entry = _recent_entries[i];

        lv_obj_t *card = lv_button_create(list);
        lv_obj_set_size(card, 456, 108);
        lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_shadow_width(card, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(card, 0, LV_PART_MAIN);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(
            card, recent_select_cb, LV_EVENT_CLICKED,
            reinterpret_cast<void *>(static_cast<uintptr_t>(entry.seq)));

        char st_buf[32];
        uint32_t pill_bg = 0;
        uint32_t pill_fg = 0;
        format_note_status_pill(entry.note, st_buf, sizeof(st_buf), &pill_bg, &pill_fg);

        lv_obj_t *pill = lv_obj_create(card);
        lv_obj_remove_style_all(pill);
        lv_obj_set_height(pill, 22);
        lv_obj_set_width(pill, LV_SIZE_CONTENT);
        lv_obj_set_pos(pill, 14, 10);
        lv_obj_set_style_radius(pill, 11, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(pill, 10, LV_PART_MAIN);
        lv_obj_set_style_bg_color(pill, lv_color_hex(pill_bg), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *pl = lv_label_create(pill);
        lv_label_set_text(pl, st_buf);
        lv_obj_set_style_text_font(pl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(pl, lv_color_hex(pill_fg), LV_PART_MAIN);
        lv_obj_center(pl);

        char tm_buf[32];
        format_history_time(entry, tm_buf, sizeof(tm_buf));
        lv_obj_t *tl = lv_label_create(card);
        lv_label_set_text(tl, tm_buf);
        lv_obj_set_style_text_font(tl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(tl, lv_color_hex(COL_DIM), LV_PART_MAIN);
        lv_obj_align(tl, LV_ALIGN_TOP_RIGHT, -32, 14);

        lv_obj_t *chev = lv_label_create(card);
        lv_label_set_text(chev, LV_SYMBOL_RIGHT);
        lv_obj_set_style_text_font(chev, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(chev, lv_color_hex(COL_DIM), LV_PART_MAIN);
        lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -14, 0);

        lv_obj_t *snip = lv_label_create(card);
        lv_label_set_text(snip, entry.snippet[0] ? entry.snippet : "(empty note)");
        lv_obj_set_size(snip, 404, 38);
        lv_label_set_long_mode(snip, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_font(snip, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(snip, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_set_pos(snip, 14, 38);

        char oc_buf[192];
        format_outcome_summary(entry.note, oc_buf, sizeof(oc_buf));
        lv_obj_t *oc_lbl = lv_label_create(card);
        lv_label_set_text(oc_lbl, oc_buf);
        lv_obj_set_width(oc_lbl, 404);
        lv_label_set_long_mode(oc_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_font(oc_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(oc_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        lv_obj_set_pos(oc_lbl, 14, 82);
    }
}

void Jot::buildRecentDetail(lv_obj_t *parent, const jot_history_entry_t &entry)
{
    const bool busy = (_snap != nullptr && _snap->history_busy_seq == entry.seq);
    const bool ref_pending = busy && _snap->history_refresh_pending;
    const bool keep_pending = busy && _snap->history_keep_pending;
    const bool has_outcomes = (entry.note.outcome_count > 0 && !entry.note.kept_as_note);
    const bool can_keep = (has_outcomes && entry.note.note_id[0] != '\0');

    lv_obj_t *hdr = lv_obj_create(parent);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, 480, 56);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x0C1119), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_width(hdr, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(hdr, lv_color_hex(0x1D2635), LV_PART_MAIN);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back_btn = make_btn(
        hdr, 102, 40, COL_BTN, COL_BORDER, LV_SYMBOL_LEFT " Recent",
        COL_TEXT, &lv_font_montserrat_16, recent_detail_back_cb, this);
    lv_obj_set_pos(back_btn, 12, 8);
    lv_obj_set_ext_click_area(back_btn, 4);

    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text(title, "Note");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);

    if (entry.note.note_id[0]) {
        lv_obj_t *ref_btn = make_btn(
            hdr, 42, 40, COL_CARD_ALT, COL_BORDER,
            ref_pending ? "..." : LV_SYMBOL_REFRESH,
            COL_CYAN, &lv_font_montserrat_16, recent_refresh_cb, this);
        lv_obj_set_pos(ref_btn, 426, 8);
        lv_obj_set_ext_click_area(ref_btn, 4);
        if (ref_pending) {
            lv_obj_add_state(ref_btn, LV_STATE_DISABLED);
        }
    }

    char st_buf[32];
    uint32_t pill_bg = 0;
    uint32_t pill_fg = 0;
    format_note_status_pill(entry.note, st_buf, sizeof(st_buf), &pill_bg, &pill_fg);

    lv_obj_t *pill = lv_obj_create(parent);
    lv_obj_remove_style_all(pill);
    lv_obj_set_height(pill, 28);
    lv_obj_set_width(pill, LV_SIZE_CONTENT);
    lv_obj_set_pos(pill, 12, 66);
    lv_obj_set_style_radius(pill, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(pill, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(pill, lv_color_hex(pill_bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_t *pl = lv_label_create(pill);
    lv_label_set_text(pl, st_buf);
    lv_obj_set_style_text_font(pl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(pl, lv_color_hex(pill_fg), LV_PART_MAIN);
    lv_obj_center(pl);

    char tm_buf[32];
    format_history_time(entry, tm_buf, sizeof(tm_buf));
    lv_obj_t *tl = lv_label_create(parent);
    lv_label_set_text(tl, tm_buf);
    lv_obj_set_style_text_font(tl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(tl, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_align(tl, LV_ALIGN_TOP_RIGHT, -16, 72);

    const int list_h = can_keep ? 284 : 348;
    lv_obj_t *list = lv_obj_create(parent);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 456, list_h);
    lv_obj_set_pos(list, 12, 102);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 8, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    /* Saved snippet card */
    lv_obj_t *snip_card = lv_obj_create(list);
    lv_obj_remove_style_all(snip_card);
    lv_obj_set_width(snip_card, 456);
    lv_obj_set_height(snip_card, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(snip_card, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(snip_card, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(snip_card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(snip_card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(snip_card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_pad_all(snip_card, 14, LV_PART_MAIN);
    lv_obj_t *snip_lbl = lv_label_create(snip_card);
    lv_label_set_text(snip_lbl, entry.snippet[0] ? entry.snippet : "(empty note)");
    lv_obj_set_width(snip_lbl, 424);
    lv_label_set_long_mode(snip_lbl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(snip_lbl, text_font_20(), LV_PART_MAIN);
    lv_obj_set_style_text_color(snip_lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);

    if (has_outcomes) {
        for (uint8_t i = 0; i < entry.note.outcome_count; ++i) {
            const jot_outcome_t &oc = entry.note.outcomes[i];
            lv_obj_t *card = lv_obj_create(list);
            lv_obj_remove_style_all(card);
            lv_obj_set_size(card, 456, 84);
            lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
            lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
            lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), LV_PART_MAIN);
            lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

            const char *type_lbl = "ITEM";
            uint32_t type_col = COL_CYAN;
            char sub[96] = {};
            if (strcmp(oc.target_type, "task") == 0) {
                type_lbl = "TASK";
                type_col = COL_CYAN;
                if (oc.for_name[0]) {
                    snprintf(sub, sizeof(sub), " - For %s", oc.for_name);
                }
            } else if (strcmp(oc.target_type, "list_entry") == 0) {
                type_lbl = "LIST";
                type_col = COL_GREEN;
                if (oc.list_name[0]) {
                    snprintf(sub, sizeof(sub), " - %s", oc.list_name);
                }
            } else if (strcmp(oc.target_type, "event") == 0) {
                type_lbl = "EVENT";
                type_col = COL_AMBER;
                if (oc.for_name[0]) {
                    snprintf(sub, sizeof(sub), " - For %s", oc.for_name);
                }
            }

            char meta[128];
            snprintf(meta, sizeof(meta), "%s%s", type_lbl, sub);
            lv_obj_t *meta_lbl = lv_label_create(card);
            lv_label_set_text(meta_lbl, meta);
            lv_obj_set_width(meta_lbl, 326);
            lv_label_set_long_mode(meta_lbl, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_font(meta_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(
                meta_lbl, lv_color_hex(oc.undone ? COL_DIM : type_col), LV_PART_MAIN);
            lv_obj_set_pos(meta_lbl, 14, 10);

            lv_obj_t *title_lbl = lv_label_create(card);
            lv_label_set_text(title_lbl, oc.title[0] ? oc.title : "(untitled)");
            lv_obj_set_size(title_lbl, 326, 48);
            lv_label_set_long_mode(title_lbl, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_font(title_lbl, text_font_20(), LV_PART_MAIN);
            lv_obj_set_style_text_color(
                title_lbl, lv_color_hex(oc.undone ? COL_DIM : COL_TEXT), LV_PART_MAIN);
            lv_obj_set_pos(title_lbl, 14, 30);

            const char *btn_txt = oc.undone ? "Undone" : (oc.undo_pending ? "..." : "Undo");
            lv_obj_t *ubtn = make_btn(
                card, 92, 42,
                oc.undone ? 0x1A212D : COL_UNDO_BG,
                oc.undone ? 0x263144 : COL_UNDO_FG,
                btn_txt,
                oc.undone ? COL_DIM : COL_UNDO_FG,
                &lv_font_montserrat_16,
                recent_undo_cb,
                reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            lv_obj_set_pos(ubtn, 352, 21);
            lv_obj_set_ext_click_area(ubtn, 6);
            if (oc.undone || oc.undo_pending || !entry.note.note_id[0]) {
                lv_obj_add_state(ubtn, LV_STATE_DISABLED);
            }
        }
        if (entry.note.extra_outcome_count > 0) {
            lv_obj_t *more = lv_label_create(list);
            char mbuf[32];
            snprintf(mbuf, sizeof(mbuf), "+%u more",
                     static_cast<unsigned>(entry.note.extra_outcome_count));
            lv_label_set_text(more, mbuf);
            lv_obj_set_style_text_font(more, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(more, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        }
    }

    if (can_keep) {
        lv_obj_t *keep = make_btn(
            parent, 456, 54, COL_CARD_ALT, 0x3A4D6B,
            keep_pending ? "..." : "Keep as Note",
            COL_TEXT, &lv_font_montserrat_18, recent_keep_cb, this);
        lv_obj_set_pos(keep, 12, 394);
        if (keep_pending) {
            lv_obj_add_state(keep, LV_STATE_DISABLED);
        }
    }
}

void Jot::showKeyboard(KbMode mode, const char *title, const char *initial, bool multiline)
{
    hideKeyboard();
    if (_root == nullptr) {
        return;
    }
    _kb_mode = mode;

    _kb_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_kb_overlay);
    lv_obj_set_size(_kb_overlay, 480, 480);
    lv_obj_set_style_bg_color(_kb_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_kb_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_kb_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_kb_overlay, LV_OBJ_FLAG_SCROLLABLE);

    /* Top header with clear Back/Cancel and Save buttons */
    lv_obj_t *back_btn = make_btn(
        _kb_overlay, 92, 40, COL_BTN, COL_BORDER, LV_SYMBOL_LEFT " Back",
        COL_TEXT, &lv_font_montserrat_16, kb_back_cb, this);
    lv_obj_set_pos(back_btn, 16, 12);

    _kb_title = lv_label_create(_kb_overlay);
    lv_label_set_text(_kb_title, title);
    lv_obj_set_width(_kb_title, 240);
    lv_label_set_long_mode(_kb_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(_kb_title, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_kb_title, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_kb_title, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(_kb_title, LV_ALIGN_TOP_MID, 0, 22);

    lv_obj_t *done_btn = make_btn(
        _kb_overlay, 92, 40, COL_CYAN, 0, "Save",
        0x06101B, &lv_font_montserrat_16, kb_done_cb, this);
    lv_obj_set_pos(done_btn, 372, 12);

    _kb_ta = lv_textarea_create(_kb_overlay);
    lv_obj_set_size(_kb_ta, 448, multiline ? 112 : 56);
    lv_obj_set_pos(_kb_ta, 16, 62);
    lv_textarea_set_one_line(_kb_ta, !multiline);
    lv_textarea_set_max_length(_kb_ta, multiline ? JOT_TEXT_MAX - 1 : JOT_TOKEN_MAX - 1);
    lv_textarea_set_text(_kb_ta, initial ? initial : "");
    lv_obj_set_style_bg_color(_kb_ta, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_border_color(_kb_ta, lv_color_hex(COL_CYAN), LV_PART_MAIN);
    lv_obj_set_style_text_color(_kb_ta, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(_kb_ta, multiline ? text_font_20() : &lv_font_montserrat_18, LV_PART_MAIN);

    lv_obj_add_state(_kb_ta, LV_STATE_FOCUSED);

    _kb = lv_keyboard_create(_kb_overlay);
    lv_obj_set_size(_kb, 464, 250);
    lv_obj_set_pos(_kb, 8, 186);
    configure_ascii_keyboard(_kb);
    lv_obj_set_style_pad_all(_kb, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_row(_kb, 3, LV_PART_MAIN);
    lv_obj_set_style_pad_column(_kb, 2, LV_PART_MAIN);
    lv_obj_set_style_border_width(_kb, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_kb, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_kb, lv_color_hex(COL_BTN), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(
        _kb, lv_color_hex(0x165378),
        static_cast<lv_style_selector_t>(LV_PART_ITEMS) | static_cast<lv_style_selector_t>(LV_STATE_CHECKED));
    lv_obj_set_style_bg_color(
        _kb, lv_color_hex(0x208BC2),
        static_cast<lv_style_selector_t>(LV_PART_ITEMS) | static_cast<lv_style_selector_t>(LV_STATE_PRESSED));
    lv_obj_set_style_text_color(_kb, lv_color_hex(COL_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_text_color(
        _kb, lv_color_white(),
        static_cast<lv_style_selector_t>(LV_PART_ITEMS) | static_cast<lv_style_selector_t>(LV_STATE_CHECKED));
    lv_obj_set_style_text_font(_kb, &lv_font_montserrat_18, LV_PART_ITEMS);
    lv_obj_set_style_border_width(_kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(_kb, 8, LV_PART_ITEMS);
    lv_keyboard_set_textarea(_kb, _kb_ta);
    lv_keyboard_set_mode(_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_add_event_cb(_kb, kb_event_cb, LV_EVENT_ALL, this);
}

void Jot::hideKeyboard(void)
{
    if (_kb_overlay != nullptr) {
        lv_obj_t *old = _kb_overlay;
        _kb_overlay = nullptr;
        _kb_title = nullptr;
        _kb_ta = nullptr;
        _kb = nullptr;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(old);
    }
    _kb_mode = KbMode::None;
}

void Jot::submitKeyboard(void)
{
    if (_kb_ta == nullptr) {
        hideKeyboard();
        return;
    }
    const char *txt = lv_textarea_get_text(_kb_ta);
    const KbMode mode = _kb_mode;
    if (mode == KbMode::Token) {
        (void)jot_backend_save_token(txt);
    } else if (mode == KbMode::Transcript) {
        jot_backend_update_transcript(txt);
    } else if (mode == KbMode::Host) {
        (void)jot_backend_save_server(txt, 0, nullptr);
    } else if (mode == KbMode::BotDraft) {
        const bool keep_spoken = (_bot_snap != nullptr && _bot_snap->draft_spoken &&
                                  _bot_snap->draft_text[0] != '\0');
        jot_backend_bot_update_draft(txt, keep_spoken);
    }
    hideKeyboard();
    refreshConfigSheet();
}

void Jot::timer_cb(lv_timer_t *timer)
{
    auto *self = static_cast<Jot *>(lv_timer_get_user_data(timer));
    if (self == nullptr || self->_snap == nullptr) {
        return;
    }
    jot_backend_get_snapshot(self->_snap);
    if (!self->_rendered_once ||
            self->_snap->state_rev != self->_rendered_rev ||
            self->_snap->state != self->_rendered_state) {
        self->rebuildView(*self->_snap);
    }
    self->updateLiveWidgets(*self->_snap);
    self->updateNotice(*self->_snap);
    if (self->_recent_overlay != nullptr &&
            (self->_recent_dirty || self->_snap->history_rev != self->_rendered_history_rev)) {
        self->refreshRecentView();
    }

    const uint32_t now = lv_tick_get();
    if (self->_bot_overlay != nullptr && self->_bot_snap != nullptr) {
        jot_backend_bot_get_snapshot(self->_bot_snap);
        if (!self->_bot_rendered_once || self->_bot_snap->state_rev != self->_bot_rendered_state_rev) {
            self->updateBotHeader(*self->_bot_snap);
            self->_bot_rendered_state_rev = self->_bot_snap->state_rev;
        }
        if (!self->_bot_rendered_once || self->_bot_snap->msgs_rev != self->_bot_rendered_msgs_rev) {
            self->rebuildBotMessages(*self->_bot_snap);
            self->_bot_rendered_msgs_rev = self->_bot_snap->msgs_rev;
        }
        if (!self->_bot_rendered_once || self->_bot_snap->composer_rev != self->_bot_rendered_composer_rev) {
            self->rebuildBotComposer(*self->_bot_snap);
            self->_bot_rendered_composer_rev = self->_bot_snap->composer_rev;
        }
        self->_bot_rendered_once = true;
        self->updateBotLiveWidgets(*self->_bot_snap);

        const uint32_t poll_ms = (self->_bot_snap->has_state && self->_bot_snap->state.open_turns > 0)
                                     ? 3000u
                                     : 20000u;
        const bool busy = (self->_bot_snap->composer == JOT_BOT_UI_RECORDING ||
                           self->_bot_snap->composer == JOT_BOT_UI_TRANSCRIBING ||
                           self->_bot_snap->composer == JOT_BOT_UI_SENDING ||
                           self->_bot_snap->loading_initial ||
                           self->_bot_snap->loading_older ||
                           self->_bot_snap->loading_recent);
        if (!busy && self->_snap->has_token &&
                (self->_bot_last_poll_tick == 0 || (now - self->_bot_last_poll_tick) >= poll_ms)) {
            self->_bot_last_poll_tick = now;
            jot_backend_bot_poll_state();
        }
    }

    if (now - self->_last_ts_poll_tick >= 500) {
        self->_last_ts_poll_tick = now;
        self->updateTopStatus();
        self->refreshConfigSheet();

        jot_net_status_t net = {};
        jot_ts_get_net_status(&net);
        if (net.wifi_connected && net.ts_state == JOT_TS_CONNECTED) {
            if (!self->_auto_health_checked && self->_snap->state == JOT_STATE_IDLE) {
                self->_auto_health_checked = true;
                jot_backend_request_health_check();
            }
        } else {
            self->_auto_health_checked = false;
        }
    }
}

void Jot::header_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->back();
    }
}

void Jot::recent_btn_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    if (self->_snap && self->_snap->state == JOT_STATE_RECORDING) {
        return;
    }
    self->showRecentView();
}

void Jot::ts_pill_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);
    if (!net.wifi_connected) {
        (void)jot_open_wlan_settings(self->getId());
    } else if (!net.ts_enabled) {
        (void)jot_ts_set_enabled(true);
    } else {
        self->showConfigSheet();
    }
}

void Jot::gear_btn_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    if (self->_snap && self->_snap->state == JOT_STATE_RECORDING) {
        return;
    }
    self->showConfigSheet();
}

void Jot::record_btn_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_record_start();
}

void Jot::stop_btn_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_record_stop();
}

void Jot::cancel_rec_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_record_cancel();
}

void Jot::cancel_op_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_cancel_op();
}

void Jot::retry_transcribe_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_retry_transcribe();
}

void Jot::discard_idle_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_discard_to_idle();
}

void Jot::send_capture_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_send_capture();
}

void Jot::back_review_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_back_to_review();
}

void Jot::edit_transcript_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self && self->_snap) {
        self->showKeyboard(KbMode::Transcript, "Edit Dictation", self->_snap->transcript, true);
    }
}

void Jot::refresh_note_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_refresh_note();
}

void Jot::keep_note_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_keep_note();
}

void Jot::undo_outcome_cb(lv_event_t *e)
{
    const auto idx = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    jot_backend_undo_outcome(idx);
}

void Jot::import_sd_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_import_sd();
}

void Jot::open_token_kb_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self) {
        self->showKeyboard(KbMode::Token, "Enter Jot API Token", "", false);
    }
}

void Jot::open_host_kb_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self && self->_snap) {
        self->showKeyboard(KbMode::Host, "Jot Server Hostname", self->_snap->host, false);
    }
}

void Jot::open_wlan_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self) {
        (void)jot_open_wlan_settings(self->getId());
    }
}

void Jot::enable_ts_cb(lv_event_t *e)
{
    (void)e;
    (void)jot_ts_set_enabled(true);
}

void Jot::cfg_ts_switch_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_suppress_switch_evt) {
        return;
    }
    const bool checked = lv_obj_has_state(self->_cfg_ts_switch, LV_STATE_CHECKED);
    (void)jot_ts_set_enabled(checked);
}

void Jot::cfg_close_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self) {
        self->hideConfigSheet();
    }
}

void Jot::cfg_backdrop_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self && lv_event_get_target(e) == self->_cfg_overlay) {
        self->hideConfigSheet();
    }
}

void Jot::cfg_clear_token_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    if (!self->_clear_armed) {
        self->_clear_armed = true;
        self->_clear_arm_tick = lv_tick_get() + 4000;
        if (self->_cfg_clear_label != nullptr) {
            lv_label_set_text(self->_cfg_clear_label, "Tap again to clear token");
        }
        return;
    }
    self->_clear_armed = false;
    (void)jot_backend_clear_token();
    self->hideConfigSheet();
}

void Jot::check_health_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_request_health_check();
}

void Jot::recent_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->hideRecentView();
    }
}

void Jot::recent_detail_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->_recent_selected_seq = 0;
        self->_recent_dirty = true;
    }
}

void Jot::recent_select_cb(lv_event_t *e)
{
    if (Jot::_instance != nullptr) {
        const auto seq = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
        if (seq != 0) {
            Jot::_instance->_recent_selected_seq = seq;
            Jot::_instance->_recent_dirty = true;
        }
    }
}

void Jot::recent_refresh_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr && self->_recent_selected_seq != 0) {
        jot_backend_refresh_history_note(self->_recent_selected_seq);
    }
}

void Jot::recent_keep_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr && self->_recent_selected_seq != 0) {
        jot_backend_keep_history_note(self->_recent_selected_seq);
    }
}

void Jot::recent_undo_cb(lv_event_t *e)
{
    if (Jot::_instance != nullptr && Jot::_instance->_recent_selected_seq != 0) {
        const auto idx = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
        jot_backend_undo_history_outcome(Jot::_instance->_recent_selected_seq, idx);
    }
}

void Jot::kb_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->hideKeyboard();
    }
}

void Jot::kb_done_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->submitKeyboard();
    }
}

void Jot::kb_event_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        self->submitKeyboard();
    } else if (code == LV_EVENT_CANCEL) {
        self->hideKeyboard();
    }
}

/* ==================== BBot Chat UI ==================== */

namespace {

void format_bot_time_short(const char *at, char *out, size_t out_size)
{
    out[0] = '\0';
    if (!at || !at[0]) {
        return;
    }
    /* Match ISO-8601 HH:MM (e.g. 2026-12-31T10:15:22Z) */
    const char *t = strchr(at, 'T');
    if (t && strlen(t) >= 6 && t[3] == ':') {
        snprintf(out, out_size, "%.5s", t + 1);
        return;
    }
    /* Match "YYYY-MM-DD HH:MM..." */
    const char *sp = strchr(at, ' ');
    if (sp && strlen(sp) >= 6 && sp[3] == ':') {
        snprintf(out, out_size, "%.5s", sp + 1);
        return;
    }
}

uint32_t bot_state_color(const char *state)
{
    if (!state || !state[0] || strcmp(state, "idle") == 0) {
        return COL_GREEN;
    }
    if (strcmp(state, "working") == 0 || strcmp(state, "asks") == 0 ||
            strcmp(state, "thinking") == 0 || strcmp(state, "running") == 0) {
        return COL_AMBER;
    }
    if (strcmp(state, "unreachable") == 0 || strcmp(state, "error") == 0) {
        return COL_ERR;
    }
    if (strcmp(state, "paused") == 0 || strcmp(state, "offline") == 0) {
        return COL_MUTED;
    }
    return COL_CYAN;
}

} // namespace

void Jot::showBotView(void)
{
    if (_root == nullptr) {
        return;
    }
    if (_snap != nullptr && !_snap->has_token) {
        showKeyboard(KbMode::Token, "Enter Jot API Token", "", false);
        return;
    }
    if (_bot_overlay != nullptr) {
        lv_obj_move_foreground(_bot_overlay);
        if (_notice_banner != nullptr && !lv_obj_has_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_move_foreground(_notice_banner);
        }
        return;
    }

    if (_bot_snap == nullptr) {
        _bot_snap = static_cast<jot_bot_snapshot_t *>(
            heap_caps_calloc(1, sizeof(jot_bot_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_bot_snap == nullptr) {
            _bot_snap = static_cast<jot_bot_snapshot_t *>(calloc(1, sizeof(jot_bot_snapshot_t)));
        }
    }
    if (_bot_msgs == nullptr) {
        _bot_msgs = static_cast<jot_bot_message_t *>(
            heap_caps_calloc(JOT_BOT_MAX_MSGS, sizeof(jot_bot_message_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_bot_msgs == nullptr) {
            _bot_msgs = static_cast<jot_bot_message_t *>(
                calloc(JOT_BOT_MAX_MSGS, sizeof(jot_bot_message_t)));
        }
    }
    if (_bot_snap == nullptr || _bot_msgs == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate Bot Chat buffers");
        return;
    }

    _bot_msg_count = 0;
    _bot_rendered_once = false;
    _bot_last_poll_tick = lv_tick_get();
    memset(_bot_wave_history, 0, sizeof(_bot_wave_history));

    _bot_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_bot_overlay);
    lv_obj_set_size(_bot_overlay, 480, 480);
    lv_obj_set_style_bg_color(_bot_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_bot_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_bot_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_bot_overlay, LV_OBJ_FLAG_SCROLLABLE);

    /* Top Header (0..56) */
    lv_obj_t *hdr = lv_obj_create(_bot_overlay);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, 480, 56);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x0C1119), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_width(hdr, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(hdr, lv_color_hex(0x1D2635), LV_PART_MAIN);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back_btn = make_btn(
        hdr, 84, 40, COL_BTN, COL_BORDER, LV_SYMBOL_LEFT " Back",
        COL_TEXT, &lv_font_montserrat_16, bot_back_cb, this);
    lv_obj_set_pos(back_btn, 10, 8);
    lv_obj_set_ext_click_area(back_btn, 4);

    _bot_status_dot = lv_obj_create(hdr);
    lv_obj_remove_style_all(_bot_status_dot);
    lv_obj_set_size(_bot_status_dot, 9, 9);
    lv_obj_set_pos(_bot_status_dot, 106, 15);
    lv_obj_set_style_radius(_bot_status_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_bot_status_dot, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_bot_status_dot, LV_OPA_COVER, LV_PART_MAIN);

    _bot_title_label = lv_label_create(hdr);
    lv_label_set_text(_bot_title_label, "BBot");
    lv_obj_set_style_text_font(_bot_title_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(_bot_title_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(_bot_title_label, 122, 8);

    _bot_state_pill = lv_obj_create(hdr);
    lv_obj_remove_style_all(_bot_state_pill);
    lv_obj_set_height(_bot_state_pill, 20);
    lv_obj_set_width(_bot_state_pill, LV_SIZE_CONTENT);
    lv_obj_set_pos(_bot_state_pill, 178, 9);
    lv_obj_set_style_radius(_bot_state_pill, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(_bot_state_pill, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_bot_state_pill, lv_color_hex(0x1D2635), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_bot_state_pill, LV_OPA_COVER, LV_PART_MAIN);
    _bot_state_pill_label = lv_label_create(_bot_state_pill);
    lv_label_set_text(_bot_state_pill_label, "connecting");
    lv_obj_set_style_text_font(_bot_state_pill_label, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_bot_state_pill_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_center(_bot_state_pill_label);

    _bot_line_label = lv_label_create(hdr);
    lv_label_set_text(_bot_line_label, "Connecting to BBot...");
    lv_obj_set_width(_bot_line_label, 314);
    lv_label_set_long_mode(_bot_line_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_bot_line_label, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_bot_line_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(_bot_line_label, 106, 33);

    _bot_refresh_btn = make_btn(
        hdr, 40, 40, COL_CARD_ALT, COL_BORDER, LV_SYMBOL_REFRESH,
        COL_CYAN, &lv_font_montserrat_16, bot_refresh_cb, this);
    lv_obj_set_pos(_bot_refresh_btn, 430, 8);
    lv_obj_set_ext_click_area(_bot_refresh_btn, 4);

    /* Scrollable chat list (56..374, height=318) */
    _bot_list = lv_obj_create(_bot_overlay);
    lv_obj_remove_style_all(_bot_list);
    lv_obj_set_size(_bot_list, 480, 318);
    lv_obj_set_pos(_bot_list, 0, 56);
    lv_obj_set_style_pad_all(_bot_list, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_row(_bot_list, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(_bot_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(_bot_list, LV_DIR_VER);

    /* Bottom voice-first composer container (adjusted dynamically for Review) */
    _bot_composer = lv_obj_create(_bot_overlay);
    lv_obj_remove_style_all(_bot_composer);
    lv_obj_set_size(_bot_composer, 480, 84);
    lv_obj_set_pos(_bot_composer, 0, 374);
    lv_obj_set_style_bg_color(_bot_composer, lv_color_hex(0x0C1119), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_bot_composer, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_side(_bot_composer, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
    lv_obj_set_style_border_width(_bot_composer, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(_bot_composer, lv_color_hex(0x1D2635), LV_PART_MAIN);
    lv_obj_clear_flag(_bot_composer, LV_OBJ_FLAG_SCROLLABLE);

    jot_backend_bot_open();
    jot_backend_bot_get_snapshot(_bot_snap);
    updateBotHeader(*_bot_snap);
    rebuildBotMessages(*_bot_snap);
    rebuildBotComposer(*_bot_snap);
    _bot_rendered_state_rev = _bot_snap->state_rev;
    _bot_rendered_msgs_rev = _bot_snap->msgs_rev;
    _bot_rendered_composer_rev = _bot_snap->composer_rev;
    _bot_rendered_once = true;

    if (_notice_banner != nullptr && !lv_obj_has_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_move_foreground(_notice_banner);
    }
}

void Jot::hideBotView(void)
{
    if (_bot_overlay != nullptr) {
        lv_obj_t *old = _bot_overlay;
        _bot_overlay = nullptr;
        _bot_status_dot = nullptr;
        _bot_title_label = nullptr;
        _bot_state_pill = nullptr;
        _bot_state_pill_label = nullptr;
        _bot_line_label = nullptr;
        _bot_refresh_btn = nullptr;
        _bot_list = nullptr;
        _bot_composer = nullptr;
        _bot_timer_label = nullptr;
        _bot_stage_label = nullptr;
        _bot_progress_bar = nullptr;
        for (size_t i = 0; i < BOT_WAVE_BAR_COUNT; ++i) {
            _bot_wave_bars[i] = nullptr;
        }
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(old);
    }
    free(_bot_msgs);
    _bot_msgs = nullptr;
    free(_bot_snap);
    _bot_snap = nullptr;
    _bot_msg_count = 0;
    _bot_rendered_once = false;
    jot_backend_bot_close();
}

void Jot::updateBotHeader(const jot_bot_snapshot_t &bsnap)
{
    if (_bot_overlay == nullptr) {
        return;
    }
    const char *name = (bsnap.has_state && bsnap.state.bot_display_name[0])
                           ? bsnap.state.bot_display_name
                           : "BBot";
    if (_bot_title_label != nullptr) {
        lv_label_set_text(_bot_title_label, name);
    }
    const char *st = (bsnap.has_state && bsnap.state.state[0]) ? bsnap.state.state : "";
    const uint32_t col = st[0] ? bot_state_color(st) : COL_DIM;
    if (_bot_status_dot != nullptr) {
        lv_obj_set_style_bg_color(_bot_status_dot, lv_color_hex(col), LV_PART_MAIN);
    }
    if (_bot_state_pill != nullptr && _bot_state_pill_label != nullptr && _bot_title_label != nullptr) {
        lv_obj_update_layout(_bot_title_label);
        const int pill_x = 122 + lv_obj_get_width(_bot_title_label) + 8;
        lv_obj_set_pos(_bot_state_pill, pill_x > 290 ? 290 : pill_x, 9);
        if (!bsnap.has_state) {
            lv_label_set_text(_bot_state_pill_label, "loading");
            lv_obj_set_style_text_color(_bot_state_pill_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        } else if (!bsnap.state.enabled) {
            lv_label_set_text(_bot_state_pill_label, "disabled");
            lv_obj_set_style_text_color(_bot_state_pill_label, lv_color_hex(COL_ERR), LV_PART_MAIN);
        } else {
            lv_label_set_text(_bot_state_pill_label, st[0] ? st : "idle");
            lv_obj_set_style_text_color(_bot_state_pill_label, lv_color_hex(col), LV_PART_MAIN);
        }
    }
    if (_bot_line_label != nullptr) {
        if (!bsnap.has_state) {
            lv_label_set_text(_bot_line_label, "Connecting to BBot...");
            lv_obj_set_style_text_color(_bot_line_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        } else if (!bsnap.state.enabled) {
            lv_label_set_text(_bot_line_label, "Bot chat disabled on server");
            lv_obj_set_style_text_color(_bot_line_label, lv_color_hex(COL_ERR), LV_PART_MAIN);
        } else if (bsnap.state.line[0]) {
            lv_label_set_text(_bot_line_label, bsnap.state.line);
            const bool active_line = (strcmp(st, "working") == 0 || strcmp(st, "asks") == 0);
            lv_obj_set_style_text_color(
                _bot_line_label, lv_color_hex(active_line ? COL_AMBER : COL_MUTED), LV_PART_MAIN);
        } else if (bsnap.state.open_turns > 0) {
            lv_label_set_text(_bot_line_label, "Working...");
            lv_obj_set_style_text_color(_bot_line_label, lv_color_hex(COL_AMBER), LV_PART_MAIN);
        } else {
            lv_label_set_text(_bot_line_label, "Ready");
            lv_obj_set_style_text_color(_bot_line_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        }
    }
}

void Jot::rebuildBotMessages(const jot_bot_snapshot_t &bsnap)
{
    if (_bot_list == nullptr || _bot_msgs == nullptr) {
        return;
    }

    char prev_first_id[JOT_ID_MAX] = {};
    if (bsnap.last_load_was_older && _bot_msg_count > 0) {
        strlcpy(prev_first_id, _bot_msgs[0].id, sizeof(prev_first_id));
    }

    _bot_msg_count = jot_backend_bot_get_messages(_bot_msgs, JOT_BOT_MAX_MSGS);
    lv_obj_clean(_bot_list);

    if (bsnap.has_more) {
        lv_obj_t *top_row = lv_obj_create(_bot_list);
        lv_obj_remove_style_all(top_row);
        lv_obj_set_size(top_row, 460, 40);
        lv_obj_clear_flag(top_row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *older_btn = make_btn(
            top_row, 180, 36, COL_CARD_ALT, COL_BORDER,
            bsnap.loading_older ? "Loading..." : "Load older",
            COL_CYAN, &lv_font_montserrat_14, bot_load_older_cb, this);
        lv_obj_center(older_btn);
        if (bsnap.loading_older || bsnap.loading_initial) {
            lv_obj_add_state(older_btn, LV_STATE_DISABLED);
        }
    }

    if (bsnap.chat_error_msg[0] && _bot_msg_count == 0) {
        lv_obj_t *card = lv_obj_create(_bot_list);
        lv_obj_remove_style_all(card);
        lv_obj_set_width(card, 456);
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(0x4E2830), LV_PART_MAIN);
        lv_obj_set_style_pad_all(card, 18, LV_PART_MAIN);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(card, 12, LV_PART_MAIN);

        lv_obj_t *msg = lv_label_create(card);
        lv_label_set_text(msg, bsnap.chat_error_msg);
        lv_obj_set_width(msg, 400);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(msg, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(msg, lv_color_hex(COL_ERR), LV_PART_MAIN);

        lv_obj_t *retry = make_btn(
            card, 160, 42, COL_CYAN, 0, "Retry",
            0x06101B, &lv_font_montserrat_16, bot_refresh_cb, this);
        (void)retry;
        return;
    }

    if (_bot_msg_count == 0) {
        lv_obj_t *empty = lv_obj_create(_bot_list);
        lv_obj_remove_style_all(empty);
        lv_obj_set_width(empty, 456);
        lv_obj_set_height(empty, 180);
        lv_obj_set_style_radius(empty, 16, LV_PART_MAIN);
        lv_obj_set_style_bg_color(empty, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(empty, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(empty, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(empty, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_clear_flag(empty, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(empty);
        if (bsnap.loading_initial || !bsnap.loaded_once) {
            lv_label_set_text(lbl, "Loading chat...");
        } else {
            lv_label_set_text(lbl, "No messages yet.\nTap Talk below to speak to BBot.");
        }
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        lv_obj_center(lbl);
        return;
    }

    lv_obj_t *anchor_obj = nullptr;
    const bool sending_busy = (bsnap.composer == JOT_BOT_UI_SENDING);

    for (size_t i = 0; i < _bot_msg_count; ++i) {
        const jot_bot_message_t &m = _bot_msgs[i];
        const bool is_question = (strcmp(m.kind, "question") == 0);
        const bool unanswered_q = (is_question && !m.answered);

        lv_obj_t *row = lv_obj_create(_bot_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, 460);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(
            row,
            m.mine ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
            LV_FLEX_ALIGN_START,
            LV_FLEX_ALIGN_START);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        if (prev_first_id[0] && strcmp(m.id, prev_first_id) == 0) {
            anchor_obj = row;
        }

        const uint32_t bg = m.mine ? 0x133852 : COL_CARD;
        const uint32_t border = m.mine ? 0x24628C : (unanswered_q ? COL_AMBER : COL_BORDER);
        const int max_w = m.mine ? 356 : 396;

        lv_obj_t *bubble = lv_obj_create(row);
        lv_obj_remove_style_all(bubble);
        lv_obj_set_width(bubble, max_w);
        lv_obj_set_height(bubble, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(bubble, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bubble, lv_color_hex(bg), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(bubble, unanswered_q ? 2 : 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(bubble, lv_color_hex(border), LV_PART_MAIN);
        lv_obj_set_style_pad_hor(bubble, 12, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(bubble, 10, LV_PART_MAIN);
        lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(bubble, 6, LV_PART_MAIN);
        lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);

        if (is_question) {
            lv_obj_t *qtag = lv_label_create(bubble);
            lv_label_set_text(qtag, m.answered ? "QUESTION (answered)" : "QUESTION");
            lv_obj_set_style_text_font(qtag, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_style_text_color(
                qtag, lv_color_hex(m.answered ? COL_MUTED : COL_AMBER), LV_PART_MAIN);
        }

        lv_obj_t *body = lv_label_create(bubble);
        lv_label_set_text(body, m.body[0] ? m.body : "(empty)");
        lv_obj_set_width(body, max_w - 26);
        lv_label_set_long_mode(body, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(body, text_font_20(), LV_PART_MAIN);
        lv_obj_set_style_text_color(body, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_line_space(body, 3, LV_PART_MAIN);

        if (unanswered_q && m.option_count > 0) {
            lv_obj_t *opts_box = lv_obj_create(bubble);
            lv_obj_remove_style_all(opts_box);
            lv_obj_set_width(opts_box, max_w - 24);
            lv_obj_set_height(opts_box, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(opts_box, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(opts_box, 6, LV_PART_MAIN);
            lv_obj_set_style_pad_top(opts_box, 4, LV_PART_MAIN);
            lv_obj_clear_flag(opts_box, LV_OBJ_FLAG_SCROLLABLE);

            for (uint8_t oi = 0; oi < m.option_count; ++oi) {
                const uintptr_t packed = (static_cast<uintptr_t>(i) << 8) | static_cast<uintptr_t>(oi);
                lv_obj_t *obtn = lv_button_create(opts_box);
                lv_obj_set_width(obtn, max_w - 26);
                lv_obj_set_height(obtn, LV_SIZE_CONTENT);
                lv_obj_set_style_min_height(obtn, 40, LV_PART_MAIN);
                lv_obj_set_style_radius(obtn, 10, LV_PART_MAIN);
                lv_obj_set_style_bg_color(obtn, lv_color_hex(0x16324A), LV_PART_MAIN);
                lv_obj_set_style_bg_opa(obtn, LV_OPA_COVER, LV_PART_MAIN);
                lv_obj_set_style_border_width(obtn, 1, LV_PART_MAIN);
                lv_obj_set_style_border_color(obtn, lv_color_hex(COL_CYAN), LV_PART_MAIN);
                lv_obj_set_style_shadow_width(obtn, 0, LV_PART_MAIN);
                lv_obj_set_style_pad_hor(obtn, 12, LV_PART_MAIN);
                lv_obj_set_style_pad_ver(obtn, 8, LV_PART_MAIN);
                lv_obj_add_event_cb(obtn, bot_option_cb, LV_EVENT_CLICKED,
                                    reinterpret_cast<void *>(packed));
                if (sending_busy) {
                    lv_obj_add_state(obtn, LV_STATE_DISABLED);
                }

                lv_obj_t *olbl = lv_label_create(obtn);
                lv_label_set_text(olbl, m.options[oi]);
                lv_obj_set_width(olbl, max_w - 52);
                lv_label_set_long_mode(olbl, LV_LABEL_LONG_MODE_WRAP);
                lv_obj_set_style_text_font(olbl, &lv_font_montserrat_16, LV_PART_MAIN);
                lv_obj_set_style_text_color(olbl, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            }
        }

        if (unanswered_q) {
            lv_obj_t *rbtn = make_btn(
                bubble, 132, 34, COL_CARD_ALT, COL_BORDER,
                LV_SYMBOL_AUDIO " Voice reply",
                COL_TEXT, &lv_font_montserrat_12, bot_reply_voice_cb,
                reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            (void)rbtn;
        }

        char tm[16];
        format_bot_time_short(m.at, tm, sizeof(tm));
        if (tm[0]) {
            lv_obj_t *tl = lv_label_create(bubble);
            lv_label_set_text(tl, tm);
            lv_obj_set_style_text_font(tl, &lv_font_montserrat_10, LV_PART_MAIN);
            lv_obj_set_style_text_color(tl, lv_color_hex(m.mine ? 0x8DC0DF : COL_DIM), LV_PART_MAIN);
        }
    }

    if (bsnap.has_state && bsnap.state.open_turns > 0) {
        lv_obj_t *typing_row = lv_obj_create(_bot_list);
        lv_obj_remove_style_all(typing_row);
        lv_obj_set_width(typing_row, 460);
        lv_obj_set_height(typing_row, 32);
        lv_obj_clear_flag(typing_row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *pill = lv_obj_create(typing_row);
        lv_obj_remove_style_all(pill);
        lv_obj_set_height(pill, 28);
        lv_obj_set_width(pill, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(pill, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(pill, lv_color_hex(0x2A2315), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(pill, 12, LV_PART_MAIN);
        lv_obj_t *tl = lv_label_create(pill);
        lv_label_set_text(tl, bsnap.state.line[0] ? bsnap.state.line : "BBot is thinking...");
        lv_obj_set_style_text_font(tl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(tl, lv_color_hex(COL_AMBER), LV_PART_MAIN);
        lv_obj_center(tl);
    }

    lv_obj_update_layout(_bot_list);
    if (bsnap.last_load_was_older && anchor_obj != nullptr) {
        lv_obj_scroll_to_view(anchor_obj, LV_ANIM_OFF);
    } else if (!bsnap.last_load_was_older) {
        lv_obj_scroll_to_y(_bot_list, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

void Jot::rebuildBotComposer(const jot_bot_snapshot_t &bsnap)
{
    if (_bot_composer == nullptr || _bot_list == nullptr) {
        return;
    }
    _bot_timer_label = nullptr;
    _bot_stage_label = nullptr;
    _bot_progress_bar = nullptr;
    for (size_t i = 0; i < BOT_WAVE_BAR_COUNT; ++i) {
        _bot_wave_bars[i] = nullptr;
    }
    lv_obj_clean(_bot_composer);

    const bool expanded = (bsnap.composer == JOT_BOT_UI_REVIEW ||
                           bsnap.composer == JOT_BOT_UI_ERROR_TRANSCRIBE ||
                           bsnap.composer == JOT_BOT_UI_ERROR_SEND);
    const int comp_h = expanded ? 228 : 84;
    const int comp_y = 458 - comp_h;
    lv_obj_set_size(_bot_composer, 480, comp_h);
    lv_obj_set_pos(_bot_composer, 0, comp_y);
    lv_obj_set_size(_bot_list, 480, comp_y - 56);

    switch (bsnap.composer) {
    case JOT_BOT_UI_IDLE: {
        lv_obj_t *talk_btn = make_btn(
            _bot_composer, 336, 56, 0x164E70, COL_CYAN,
            LV_SYMBOL_AUDIO "   Tap to speak",
            COL_TEXT, &lv_font_montserrat_20, bot_rec_start_cb, this);
        lv_obj_set_pos(talk_btn, 16, 14);
        lv_obj_set_style_radius(talk_btn, 28, LV_PART_MAIN);

        lv_obj_t *type_btn = make_btn(
            _bot_composer, 100, 56, COL_BTN, COL_BORDER,
            LV_SYMBOL_EDIT " Type",
            COL_MUTED, &lv_font_montserrat_16, bot_edit_draft_cb, this);
        lv_obj_set_pos(type_btn, 364, 14);
        lv_obj_set_style_radius(type_btn, 20, LV_PART_MAIN);
        break;
    }
    case JOT_BOT_UI_RECORDING: {
        memset(_bot_wave_history, 0, sizeof(_bot_wave_history));
        lv_obj_t *cancel_btn = make_btn(
            _bot_composer, 90, 52, COL_BTN, COL_BORDER, "Cancel",
            COL_TEXT, &lv_font_montserrat_16, bot_rec_cancel_cb, this);
        lv_obj_set_pos(cancel_btn, 12, 16);

        _bot_timer_label = lv_label_create(_bot_composer);
        lv_label_set_text(_bot_timer_label, "00:00.0");
        lv_obj_set_style_text_font(_bot_timer_label, &lv_font_montserrat_20, LV_PART_MAIN);
        lv_obj_set_style_text_color(_bot_timer_label, lv_color_hex(COL_RED), LV_PART_MAIN);
        lv_obj_set_pos(_bot_timer_label, 120, 12);

        lv_obj_t *wave = lv_obj_create(_bot_composer);
        lv_obj_remove_style_all(wave);
        lv_obj_set_size(wave, 206, 34);
        lv_obj_set_pos(wave, 114, 38);
        lv_obj_set_flex_flow(wave, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(wave, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_clear_flag(wave, LV_OBJ_FLAG_SCROLLABLE);
        for (size_t i = 0; i < BOT_WAVE_BAR_COUNT; ++i) {
            lv_obj_t *bar = lv_obj_create(wave);
            lv_obj_remove_style_all(bar);
            lv_obj_set_size(bar, 8, 6);
            lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
            lv_obj_set_style_bg_color(bar, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
            _bot_wave_bars[i] = bar;
        }

        lv_obj_t *stop_btn = make_btn(
            _bot_composer, 134, 52, COL_RED, 0, LV_SYMBOL_STOP " Done",
            COL_TEXT, &lv_font_montserrat_18, bot_rec_stop_cb, this);
        lv_obj_set_pos(stop_btn, 334, 16);
        break;
    }
    case JOT_BOT_UI_TRANSCRIBING:
    case JOT_BOT_UI_SENDING: {
        const bool is_tx = (bsnap.composer == JOT_BOT_UI_TRANSCRIBING);
        lv_obj_t *spin = lv_spinner_create(_bot_composer);
        lv_obj_set_size(spin, 40, 40);
        lv_obj_set_pos(spin, 18, 22);
        lv_obj_set_style_arc_width(spin, 4, LV_PART_MAIN);
        lv_obj_set_style_arc_width(spin, 4, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(spin, lv_color_hex(0x263144), LV_PART_MAIN);
        lv_obj_set_style_arc_color(spin, lv_color_hex(COL_CYAN), LV_PART_INDICATOR);

        _bot_stage_label = lv_label_create(_bot_composer);
        lv_label_set_text(_bot_stage_label, is_tx ? "Transcribing..." : "Sending to BBot...");
        lv_obj_set_width(_bot_stage_label, 286);
        lv_label_set_long_mode(_bot_stage_label, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_font(_bot_stage_label, &lv_font_montserrat_18, LV_PART_MAIN);
        lv_obj_set_style_text_color(_bot_stage_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_set_pos(_bot_stage_label, 70, is_tx ? 18 : 30);

        if (is_tx) {
            _bot_progress_bar = lv_bar_create(_bot_composer);
            lv_obj_set_size(_bot_progress_bar, 270, 6);
            lv_obj_set_pos(_bot_progress_bar, 70, 48);
            lv_bar_set_range(_bot_progress_bar, 0, 100);
            lv_bar_set_value(_bot_progress_bar, bsnap.progress_pct, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(_bot_progress_bar, lv_color_hex(0x222D3D), LV_PART_MAIN);
            lv_obj_set_style_bg_color(_bot_progress_bar, lv_color_hex(COL_CYAN), LV_PART_INDICATOR);
        }

        lv_obj_t *cancel = make_btn(
            _bot_composer, 96, 46, COL_BTN, COL_BORDER, "Cancel",
            COL_TEXT, &lv_font_montserrat_16, bot_cancel_op_cb, this);
        lv_obj_set_pos(cancel, 368, 19);
        break;
    }
    case JOT_BOT_UI_REVIEW: {
        lv_obj_t *hdr = lv_label_create(_bot_composer);
        lv_label_set_text(hdr, bsnap.reply_to_id[0] ? "Replying to question"
                                                     : (bsnap.draft_spoken ? "Voice message" : "Message"));
        lv_obj_set_style_text_font(hdr, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            hdr, lv_color_hex(bsnap.reply_to_id[0] ? COL_AMBER : COL_MUTED), LV_PART_MAIN);
        lv_obj_set_pos(hdr, 16, 12);

        if (bsnap.reply_to_id[0]) {
            lv_obj_t *clr = make_btn(
                _bot_composer, 32, 26, COL_CARD_ALT, COL_BORDER, LV_SYMBOL_CLOSE,
                COL_MUTED, &lv_font_montserrat_12, bot_clear_reply_cb, this);
            lv_obj_set_pos(clr, 196, 8);
        }

        lv_obj_t *edit_btn = make_btn(
            _bot_composer, 76, 30, COL_CARD_ALT, COL_BORDER, "Edit",
            COL_CYAN, &lv_font_montserrat_14, bot_edit_draft_cb, this);
        lv_obj_set_pos(edit_btn, 390, 6);

        lv_obj_t *box = lv_obj_create(_bot_composer);
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, 456, 114);
        lv_obj_set_pos(box, 12, 42);
        lv_obj_set_style_radius(box, 12, LV_PART_MAIN);
        lv_obj_set_style_bg_color(box, lv_color_hex(COL_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(box, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(box, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_pad_all(box, 12, LV_PART_MAIN);
        lv_obj_set_scroll_dir(box, LV_DIR_VER);

        lv_obj_t *txt = lv_label_create(box);
        lv_label_set_text(txt, bsnap.draft_text);
        lv_obj_set_width(txt, 428);
        lv_label_set_long_mode(txt, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(txt, text_font_20(), LV_PART_MAIN);
        lv_obj_set_style_text_color(txt, lv_color_hex(COL_TEXT), LV_PART_MAIN);

        lv_obj_t *cancel = make_btn(
            _bot_composer, 144, 52, COL_BTN, COL_BORDER, "Cancel",
            COL_TEXT, &lv_font_montserrat_18, bot_discard_draft_cb, this);
        lv_obj_set_pos(cancel, 12, 166);

        lv_obj_t *send = make_btn(
            _bot_composer, 300, 52, COL_CYAN, 0, LV_SYMBOL_OK "  Send",
            0x06101B, &lv_font_montserrat_20, bot_send_draft_cb, this);
        lv_obj_set_pos(send, 168, 166);
        break;
    }
    case JOT_BOT_UI_ERROR_TRANSCRIBE:
    case JOT_BOT_UI_ERROR_SEND: {
        const bool is_tx = (bsnap.composer == JOT_BOT_UI_ERROR_TRANSCRIBE);
        lv_obj_t *hdr = lv_label_create(_bot_composer);
        lv_label_set_text(hdr, is_tx ? "Transcription Failed" : "Could Not Send Message");
        lv_obj_set_style_text_font(hdr, &lv_font_montserrat_18, LV_PART_MAIN);
        lv_obj_set_style_text_color(hdr, lv_color_hex(COL_ERR), LV_PART_MAIN);
        lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 22);

        lv_obj_t *msg = lv_label_create(_bot_composer);
        lv_label_set_text(msg, bsnap.error_msg[0] ? bsnap.error_msg : "Network error");
        lv_obj_set_width(msg, 432);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(msg, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(msg, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 58);

        lv_obj_t *retry = make_btn(
            _bot_composer, 456, 50, COL_CYAN, 0,
            is_tx ? LV_SYMBOL_REFRESH "  Retry Upload" : LV_SYMBOL_REFRESH "  Retry Send",
            0x06101B, &lv_font_montserrat_18,
            is_tx ? bot_retry_trans_cb : bot_send_draft_cb, this);
        lv_obj_set_pos(retry, 12, 108);

        lv_obj_t *alt = make_btn(
            _bot_composer, 456, 48, COL_BTN, COL_BORDER,
            is_tx ? "Cancel" : "Back to Text",
            COL_TEXT, &lv_font_montserrat_16,
            is_tx ? bot_discard_draft_cb : bot_back_review_cb, this);
        lv_obj_set_pos(alt, 12, 168);
        break;
    }
    }

    if (_bot_refresh_btn != nullptr) {
        const bool disable = (bsnap.composer == JOT_BOT_UI_RECORDING ||
                              bsnap.composer == JOT_BOT_UI_TRANSCRIBING ||
                              bsnap.composer == JOT_BOT_UI_SENDING);
        if (disable) {
            lv_obj_add_state(_bot_refresh_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_state(_bot_refresh_btn, LV_STATE_DISABLED);
        }
    }
}

void Jot::updateBotLiveWidgets(const jot_bot_snapshot_t &bsnap)
{
    const uint32_t now = lv_tick_get();
    if (bsnap.composer == JOT_BOT_UI_RECORDING) {
        if (_bot_timer_label != nullptr) {
            char buf[24];
            format_elapsed(bsnap.elapsed_ms, buf, sizeof(buf));
            lv_label_set_text(_bot_timer_label, buf);
        }
        if (now - _bot_last_wave_tick >= 50) {
            _bot_last_wave_tick = now;
            memmove(_bot_wave_history, _bot_wave_history + 1, BOT_WAVE_BAR_COUNT - 1);
            _bot_wave_history[BOT_WAVE_BAR_COUNT - 1] = bsnap.audio_level;
            for (size_t i = 0; i < BOT_WAVE_BAR_COUNT; ++i) {
                if (_bot_wave_bars[i] != nullptr) {
                    const int h = 5 + (static_cast<int>(_bot_wave_history[i]) * 26) / 100;
                    lv_obj_set_height(_bot_wave_bars[i], h);
                }
            }
        }
    } else if (bsnap.composer == JOT_BOT_UI_TRANSCRIBING) {
        if (_bot_stage_label != nullptr) {
            char buf[64];
            switch (bsnap.progress_stage) {
            case JOT_PROGRESS_CONNECTING:
                strlcpy(buf, "Connecting to Tailnet...", sizeof(buf));
                break;
            case JOT_PROGRESS_UPLOADING:
                snprintf(buf, sizeof(buf), "Uploading (%u%%)...",
                         static_cast<unsigned>(bsnap.progress_pct));
                break;
            case JOT_PROGRESS_TRANSCRIBING:
            default:
                strlcpy(buf, "Transcribing...", sizeof(buf));
                break;
            }
            lv_label_set_text(_bot_stage_label, buf);
        }
        if (_bot_progress_bar != nullptr) {
            lv_bar_set_value(
                _bot_progress_bar,
                bsnap.progress_stage == JOT_PROGRESS_TRANSCRIBING ? 100 : bsnap.progress_pct,
                LV_ANIM_OFF);
        }
    }
}

void Jot::bot_btn_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    if (self->_snap && self->_snap->state == JOT_STATE_RECORDING) {
        return;
    }
    self->showBotView();
}

void Jot::bot_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->hideBotView();
    }
}

void Jot::bot_refresh_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->_bot_last_poll_tick = lv_tick_get();
    }
    jot_backend_bot_fetch_latest();
    jot_backend_bot_poll_state();
}

void Jot::bot_load_older_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_load_older();
}

void Jot::bot_option_cb(lv_event_t *e)
{
    auto *self = Jot::_instance;
    if (self == nullptr || self->_bot_msgs == nullptr) {
        return;
    }
    const uintptr_t packed = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    const size_t mi = static_cast<size_t>(packed >> 8);
    const size_t oi = static_cast<size_t>(packed & 0xFFu);
    if (mi >= self->_bot_msg_count || oi >= self->_bot_msgs[mi].option_count) {
        return;
    }
    self->_bot_last_poll_tick = lv_tick_get();
    jot_backend_bot_send_option(self->_bot_msgs[mi].id, self->_bot_msgs[mi].options[oi]);
}

void Jot::bot_reply_voice_cb(lv_event_t *e)
{
    auto *self = Jot::_instance;
    if (self == nullptr || self->_bot_msgs == nullptr) {
        return;
    }
    const size_t mi = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    if (mi >= self->_bot_msg_count) {
        return;
    }
    jot_backend_bot_set_reply_to(self->_bot_msgs[mi].id);
    jot_backend_bot_record_start();
}

void Jot::bot_clear_reply_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_set_reply_to("");
}

void Jot::bot_rec_start_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_record_start();
}

void Jot::bot_rec_stop_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_record_stop();
}

void Jot::bot_rec_cancel_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_record_cancel();
}

void Jot::bot_cancel_op_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_cancel_op();
}

void Jot::bot_retry_trans_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_retry_transcribe();
}

void Jot::bot_send_draft_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->_bot_last_poll_tick = lv_tick_get();
    }
    jot_backend_bot_send_draft();
}

void Jot::bot_discard_draft_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_discard_draft();
}

void Jot::bot_back_review_cb(lv_event_t *e)
{
    (void)e;
    jot_backend_bot_back_to_review();
}

void Jot::bot_edit_draft_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr && self->_bot_snap != nullptr) {
        self->showKeyboard(
            KbMode::BotDraft,
            self->_bot_snap->draft_text[0] ? "Edit Message" : "Message BBot",
            self->_bot_snap->draft_text,
            true);
    }
}

} // namespace esp_brookesia::apps

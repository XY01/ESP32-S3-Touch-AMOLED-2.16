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
#include "net_session.h"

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
    (void)jot_backend_resume();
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
        if (_bot_detail_overlay != nullptr) {
            hideBotMessageDetail();
            return true;
        }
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
    if (_lists_overlay != nullptr) {
        if (_lists_snap != nullptr && _lists_snap->in_detail) {
            disarmListEntry();
            jot_backend_lists_close_detail();
            jot_backend_lists_get_snapshot(_lists_snap);
            updateListsHeader(*_lists_snap);
            syncListsSummaries(*_lists_snap);
            _lists_rendered_in_detail = false;
            _lists_rendered_lists_rev = _lists_snap->lists_rev;
            _lists_rendered_entries_rev = _lists_snap->entries_rev;
            return true;
        }
        hideListsView();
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
        header, 40, 40, COL_CARD, COL_BORDER, LV_SYMBOL_LEFT,
        COL_TEXT, &lv_font_montserrat_18, header_back_cb, this);
    lv_obj_set_pos(_back_btn, 8, 8);
    lv_obj_set_ext_click_area(_back_btn, 2);

    _bot_btn = make_btn(
        header, 78, 36, 0x13283A, 0x265475, "BBot",
        COL_CYAN, &lv_font_montserrat_14, bot_btn_cb, this);
    lv_obj_set_pos(_bot_btn, 54, 10);
    lv_obj_set_style_pad_hor(_bot_btn, 4, LV_PART_MAIN);
    lv_obj_set_ext_click_area(_bot_btn, 2);
    _bot_btn_label = lv_obj_get_child(_bot_btn, 0);

    _lists_btn = make_btn(
        header, 78, 36, 0x122A22, 0x2E7D5B, LV_SYMBOL_LIST " Lists",
        COL_GREEN, &lv_font_montserrat_14, lists_btn_cb, this);
    lv_obj_set_pos(_lists_btn, 138, 10);
    lv_obj_set_style_pad_hor(_lists_btn, 4, LV_PART_MAIN);
    lv_obj_set_ext_click_area(_lists_btn, 2);
    _lists_btn_label = lv_obj_get_child(_lists_btn, 0);

    _recent_btn = make_btn(
        header, 84, 36, COL_CARD, COL_BORDER, "Recent",
        COL_TEXT, &lv_font_montserrat_14, recent_btn_cb, this);
    lv_obj_set_pos(_recent_btn, 222, 10);
    lv_obj_set_style_pad_hor(_recent_btn, 4, LV_PART_MAIN);
    lv_obj_set_ext_click_area(_recent_btn, 2);
    _recent_btn_label = lv_obj_get_child(_recent_btn, 0);

    _ts_pill = lv_button_create(header);
    lv_obj_set_size(_ts_pill, 114, 36);
    lv_obj_set_pos(_ts_pill, 312, 10);
    lv_obj_set_style_radius(_ts_pill, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_ts_pill, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_ts_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(_ts_pill, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(_ts_pill, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_ts_pill, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(_ts_pill, 6, LV_PART_MAIN);
    lv_obj_set_flex_flow(_ts_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(_ts_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(_ts_pill, 5, LV_PART_MAIN);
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
    lv_obj_set_ext_click_area(_gear_btn, 2);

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
    _bot_load_older_btn = nullptr;
    _bot_load_older_lbl = nullptr;
    _bot_load_newer_btn = nullptr;
    _bot_load_newer_lbl = nullptr;
    _bot_status_card = nullptr;
    _bot_status_lbl = nullptr;
    _bot_status_retry = nullptr;
    _bot_typing_pill = nullptr;
    _bot_typing_lbl = nullptr;
    _bot_detail_overlay = nullptr;
    _bot_composer = nullptr;
    _bot_timer_label = nullptr;
    _bot_stage_label = nullptr;
    _bot_progress_bar = nullptr;
    for (size_t i = 0; i < BOT_WAVE_BAR_COUNT; ++i) {
        _bot_wave_bars[i] = nullptr;
    }
    memset(_bot_items, 0, sizeof(_bot_items));
    _bot_item_count = 0;
    _bot_window_end = 0;
    _bot_follow_latest = true;
    _bot_pending_older_scroll = false;
    _bot_pending_newer_scroll = false;
    _bot_msgs_synced_once = false;
    _bot_last_hdr_hash = 0;
    _bot_last_snap_tick = 0;
    free(_bot_msgs);
    _bot_msgs = nullptr;
    free(_bot_snap);
    _bot_snap = nullptr;
    _bot_msg_count = 0;
    _bot_rendered_once = false;
    _last_bot_badge_key = -999;

    _lists_overlay = nullptr;
    _lists_title_label = nullptr;
    _lists_subtitle_label = nullptr;
    _lists_refresh_btn = nullptr;
    _lists_list_scroll = nullptr;
    _lists_status_card = nullptr;
    _lists_status_lbl = nullptr;
    _lists_status_retry = nullptr;
    _lists_detail_scroll = nullptr;
    _lists_detail_status_card = nullptr;
    _lists_detail_status_lbl = nullptr;
    _lists_detail_status_retry = nullptr;
    _lists_detail_err_card = nullptr;
    _lists_detail_err_lbl = nullptr;
    _lists_all_done_card = nullptr;
    _lists_done_toggle_btn = nullptr;
    _lists_done_toggle_lbl = nullptr;
    _lists_arm_hint = nullptr;
    _lists_arm_hint_lbl = nullptr;
    _lists_armed_id[0] = '\0';
    _lists_arm_expire_tick = 0;
    _lists_armed_done = false;
    free(_lists_snap);
    _lists_snap = nullptr;
    free(_lists_summaries);
    _lists_summaries = nullptr;
    _lists_summary_count = 0;
    free(_list_entries);
    _list_entries = nullptr;
    _list_entry_count = 0;
    free(_lists_rows);
    _lists_rows = nullptr;
    _lists_row_count = 0;
    free(_entry_rows);
    _entry_rows = nullptr;
    _entry_row_count = 0;
    _lists_show_done = false;
    _lists_rendered_once = false;
    _lists_rendered_in_detail = false;
    _lists_rendered_lists_rev = 0;
    _lists_rendered_entries_rev = 0;
    _lists_last_snap_tick = 0;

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
    _lists_btn = nullptr;
    _lists_btn_label = nullptr;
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
    net_session_snapshot_t ns = {};
    (void)net_session_get_snapshot(&ns);

    uint32_t dot_col = COL_ERR;
    const char *label = "VPN Off";
    if (!net.wifi_connected) {
        if (ns.state == NET_SESSION_STARTING_WIFI || ns.state == NET_SESSION_STARTING_TS) {
            dot_col = COL_AMBER;
            label = "Starting...";
        } else if (ns.state == NET_SESSION_NO_WIFI_CREDS) {
            dot_col = COL_ERR;
            label = "No Wi-Fi";
        } else {
            dot_col = COL_ERR;
            label = "No Wi-Fi";
        }
    } else {
        switch (net.ts_state) {
        case JOT_TS_CONNECTED:
            dot_col = COL_GREEN;
            label = "Tailnet";
            break;
        case JOT_TS_CONNECTING:
        case JOT_TS_WAITING_WIFI:
            dot_col = COL_AMBER;
            label = "Connecting";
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
    if (_lists_btn != nullptr) {
        if (snap.state == JOT_STATE_RECORDING) {
            lv_obj_add_state(_lists_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_state(_lists_btn, LV_STATE_DISABLED);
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

    /* Quick-access Lists and BBot buttons flanking the circular record button */
    lv_obj_t *lists_quick_btn = make_btn(
        parent, 120, 52, 0x122A22, 0x2E7D5B, LV_SYMBOL_LIST "  Lists",
        COL_GREEN, &lv_font_montserrat_16, lists_btn_cb, this);
    lv_obj_set_pos(lists_quick_btn, 28, 262);
    lv_obj_set_ext_click_area(lists_quick_btn, 4);

    lv_obj_t *bot_quick_btn = make_btn(
        parent, 120, 52, 0x13283A, 0x265475, "BBot",
        COL_CYAN, &lv_font_montserrat_16, bot_btn_cb, this);
    lv_obj_set_pos(bot_quick_btn, 332, 262);
    lv_obj_set_ext_click_area(bot_quick_btn, 4);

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
        const bool active_composer = (self->_bot_snap->composer == JOT_BOT_UI_RECORDING ||
                                      self->_bot_snap->composer == JOT_BOT_UI_TRANSCRIBING ||
                                      self->_bot_snap->composer == JOT_BOT_UI_SENDING);
        const uint32_t snap_interval_ms = active_composer ? 50u : 150u;
        if (!self->_bot_rendered_once || (now - self->_bot_last_snap_tick) >= snap_interval_ms) {
            self->_bot_last_snap_tick = now;
            jot_backend_bot_get_snapshot(self->_bot_snap);
            if (!self->_bot_rendered_once || self->_bot_snap->state_rev != self->_bot_rendered_state_rev) {
                self->updateBotHeader(*self->_bot_snap);
                self->_bot_rendered_state_rev = self->_bot_snap->state_rev;
                if (self->_bot_msgs_synced_once &&
                        self->_bot_snap->msgs_rev == self->_bot_rendered_msgs_rev) {
                    /* Keep typing pill in sync with open_turns / status line */
                    self->syncBotMessages(*self->_bot_snap);
                }
            }
            if (!self->_bot_rendered_once || self->_bot_snap->msgs_rev != self->_bot_rendered_msgs_rev) {
                self->syncBotMessages(*self->_bot_snap);
                self->_bot_rendered_msgs_rev = self->_bot_snap->msgs_rev;
            }
            if (!self->_bot_rendered_once || self->_bot_snap->composer_rev != self->_bot_rendered_composer_rev) {
                self->rebuildBotComposer(*self->_bot_snap);
                self->_bot_rendered_composer_rev = self->_bot_snap->composer_rev;
            }
            self->_bot_rendered_once = true;
        }
        if (active_composer) {
            self->updateBotLiveWidgets(*self->_bot_snap);
        }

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

    if (self->_lists_overlay != nullptr && self->_lists_snap != nullptr) {
        if (self->_lists_armed_id[0] != '\0' &&
                static_cast<int32_t>(now - self->_lists_arm_expire_tick) >= 0) {
            self->disarmListEntry();
        }
        const bool lists_busy = (self->_lists_snap->loading_lists ||
                                 self->_lists_snap->loading_detail ||
                                 self->_lists_snap->pending_patch_count > 0);
        const uint32_t snap_interval_ms = lists_busy ? 80u : 150u;
        if (!self->_lists_rendered_once || (now - self->_lists_last_snap_tick) >= snap_interval_ms) {
            self->_lists_last_snap_tick = now;
            jot_backend_lists_get_snapshot(self->_lists_snap);
            const bool mode_changed = (!self->_lists_rendered_once ||
                                       self->_lists_snap->in_detail != self->_lists_rendered_in_detail);
            const bool lists_changed = (mode_changed ||
                                        self->_lists_snap->lists_rev != self->_lists_rendered_lists_rev);
            const bool entries_changed = (mode_changed ||
                                          self->_lists_snap->entries_rev != self->_lists_rendered_entries_rev);
            if (mode_changed || lists_changed || entries_changed) {
                self->updateListsHeader(*self->_lists_snap);
                if (self->_lists_snap->in_detail) {
                    if (entries_changed) {
                        self->syncListEntries(*self->_lists_snap);
                    }
                } else {
                    if (lists_changed) {
                        self->syncListsSummaries(*self->_lists_snap);
                    }
                }
                self->_lists_rendered_once = true;
                self->_lists_rendered_in_detail = self->_lists_snap->in_detail;
                self->_lists_rendered_lists_rev = self->_lists_snap->lists_rev;
                self->_lists_rendered_entries_rev = self->_lists_snap->entries_rev;
            }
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
    (void)net_session_acquire(NET_CLIENT_JOT, NET_LEVEL_TAILSCALE);
}

void Jot::cfg_ts_switch_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_suppress_switch_evt) {
        return;
    }
    const bool checked = lv_obj_has_state(self->_cfg_ts_switch, LV_STATE_CHECKED);
    (void)net_session_acquire(NET_CLIENT_JOT, checked ? NET_LEVEL_TAILSCALE : NET_LEVEL_WIFI);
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

uint32_t fnv1a_bytes(uint32_t h, const void *data, size_t len)
{
    const auto *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

uint32_t fnv1a_cstr(uint32_t h, const char *s)
{
    if (!s) {
        return h;
    }
    while (*s) {
        h ^= static_cast<uint8_t>(*s++);
        h *= 16777619u;
    }
    h ^= 0xFFu;
    h *= 16777619u;
    return h;
}

uint32_t hash_bot_message(const jot_bot_message_t &m, bool sending_busy)
{
    uint32_t h = 2166136261u;
    h = fnv1a_cstr(h, m.id);
    h = fnv1a_cstr(h, m.at);
    h = fnv1a_cstr(h, m.kind);
    h = fnv1a_cstr(h, m.body);
    uint8_t flags = (m.mine ? 1u : 0u) | (m.answered ? 2u : 0u) | (sending_busy ? 4u : 0u);
    h = fnv1a_bytes(h, &flags, 1);
    h = fnv1a_bytes(h, &m.option_count, 1);
    for (uint8_t i = 0; i < m.option_count && i < JOT_BOT_MAX_OPTIONS; ++i) {
        h = fnv1a_cstr(h, m.options[i]);
    }
    return h;
}

/* UTF-8 safe preview truncation: cap at max_bytes and at most 6 lines. */
bool make_bot_preview(const char *src, size_t max_bytes, char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0) {
        return false;
    }
    dst[0] = '\0';
    if (!src || !src[0]) {
        return false;
    }

    const size_t src_len = strlen(src);
    size_t cut = src_len;
    bool truncated = false;

    /* Cap visible lines inside chat list so multi-paragraph replies stay compact */
    int nl_count = 0;
    for (size_t i = 0; i < src_len; ++i) {
        if (src[i] == '\n') {
            ++nl_count;
            if (nl_count >= 5) {
                cut = i;
                truncated = true;
                break;
            }
        }
    }

    if (cut > max_bytes) {
        cut = max_bytes;
        truncated = true;
        /* Avoid splitting a UTF-8 multibyte sequence */
        while (cut > 0 && (static_cast<unsigned char>(src[cut]) & 0xC0u) == 0x80u) {
            --cut;
        }
        /* Prefer breaking at a space/newline near the end */
        size_t back = cut;
        const size_t min_keep = (max_bytes * 3) / 4;
        while (back > min_keep && src[back - 1] != ' ' && src[back - 1] != '\n') {
            --back;
        }
        if (back > min_keep) {
            cut = back - 1;
        }
    }

    const size_t ellipsis_len = truncated ? 3 : 0; /* UTF-8 "…" */
    if (cut + ellipsis_len + 1 > dst_size) {
        cut = dst_size > ellipsis_len + 1 ? dst_size - ellipsis_len - 1 : 0;
        while (cut > 0 && (static_cast<unsigned char>(src[cut]) & 0xC0u) == 0x80u) {
            --cut;
        }
    }
    memcpy(dst, src, cut);
    if (truncated && cut + 3 < dst_size) {
        dst[cut++] = static_cast<char>(0xE2);
        dst[cut++] = static_cast<char>(0x80);
        dst[cut++] = static_cast<char>(0xA6);
    }
    dst[cut] = '\0';
    return truncated;
}

/* Shared flat opaque LVGL styles for fast BBot scroll rendering (zero shadows/gradients). */
bool s_bot_styles_ready = false;
lv_style_t s_bot_list_style;
lv_style_t s_bot_bubble_mine_style;
lv_style_t s_bot_bubble_bot_style;
lv_style_t s_bot_bubble_q_style;
lv_style_t s_bot_opt_btn_style;
lv_style_t s_bot_pill_btn_style;
lv_style_t s_bot_typing_style;

void ensure_bot_styles()
{
    if (s_bot_styles_ready) {
        return;
    }
    s_bot_styles_ready = true;

    lv_style_init(&s_bot_list_style);
    lv_style_set_bg_color(&s_bot_list_style, lv_color_hex(COL_BG));
    lv_style_set_bg_opa(&s_bot_list_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_bot_list_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_bot_list_style, 0);
    lv_style_set_shadow_width(&s_bot_list_style, 0);
    lv_style_set_outline_width(&s_bot_list_style, 0);
    lv_style_set_radius(&s_bot_list_style, 0);
    lv_style_set_pad_all(&s_bot_list_style, 0);
    lv_style_set_pad_bottom(&s_bot_list_style, 10);

    lv_style_init(&s_bot_bubble_mine_style);
    lv_style_set_bg_color(&s_bot_bubble_mine_style, lv_color_hex(0x143D5A));
    lv_style_set_bg_opa(&s_bot_bubble_mine_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_bot_bubble_mine_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_bot_bubble_mine_style, 0);
    lv_style_set_shadow_width(&s_bot_bubble_mine_style, 0);
    lv_style_set_outline_width(&s_bot_bubble_mine_style, 0);
    lv_style_set_radius(&s_bot_bubble_mine_style, 8);
    lv_style_set_pad_all(&s_bot_bubble_mine_style, 0);

    lv_style_init(&s_bot_bubble_bot_style);
    lv_style_set_bg_color(&s_bot_bubble_bot_style, lv_color_hex(COL_CARD));
    lv_style_set_bg_opa(&s_bot_bubble_bot_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_bot_bubble_bot_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_bot_bubble_bot_style, 0);
    lv_style_set_shadow_width(&s_bot_bubble_bot_style, 0);
    lv_style_set_outline_width(&s_bot_bubble_bot_style, 0);
    lv_style_set_radius(&s_bot_bubble_bot_style, 8);
    lv_style_set_pad_all(&s_bot_bubble_bot_style, 0);

    lv_style_init(&s_bot_bubble_q_style);
    lv_style_set_bg_color(&s_bot_bubble_q_style, lv_color_hex(COL_CARD));
    lv_style_set_bg_opa(&s_bot_bubble_q_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_bot_bubble_q_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_bot_bubble_q_style, 2);
    lv_style_set_border_color(&s_bot_bubble_q_style, lv_color_hex(COL_AMBER));
    lv_style_set_shadow_width(&s_bot_bubble_q_style, 0);
    lv_style_set_outline_width(&s_bot_bubble_q_style, 0);
    lv_style_set_radius(&s_bot_bubble_q_style, 8);
    lv_style_set_pad_all(&s_bot_bubble_q_style, 0);

    lv_style_init(&s_bot_opt_btn_style);
    lv_style_set_bg_color(&s_bot_opt_btn_style, lv_color_hex(0x16324A));
    lv_style_set_bg_opa(&s_bot_opt_btn_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_bot_opt_btn_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_bot_opt_btn_style, 1);
    lv_style_set_border_color(&s_bot_opt_btn_style, lv_color_hex(COL_CYAN));
    lv_style_set_shadow_width(&s_bot_opt_btn_style, 0);
    lv_style_set_outline_width(&s_bot_opt_btn_style, 0);
    lv_style_set_radius(&s_bot_opt_btn_style, 8);
    lv_style_set_pad_all(&s_bot_opt_btn_style, 0);

    lv_style_init(&s_bot_pill_btn_style);
    lv_style_set_bg_color(&s_bot_pill_btn_style, lv_color_hex(COL_CARD_ALT));
    lv_style_set_bg_opa(&s_bot_pill_btn_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_bot_pill_btn_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_bot_pill_btn_style, 1);
    lv_style_set_border_color(&s_bot_pill_btn_style, lv_color_hex(COL_BORDER));
    lv_style_set_shadow_width(&s_bot_pill_btn_style, 0);
    lv_style_set_outline_width(&s_bot_pill_btn_style, 0);
    lv_style_set_radius(&s_bot_pill_btn_style, 8);
    lv_style_set_pad_all(&s_bot_pill_btn_style, 0);

    lv_style_init(&s_bot_typing_style);
    lv_style_set_bg_color(&s_bot_typing_style, lv_color_hex(0x2A2315));
    lv_style_set_bg_opa(&s_bot_typing_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_bot_typing_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_bot_typing_style, 0);
    lv_style_set_shadow_width(&s_bot_typing_style, 0);
    lv_style_set_outline_width(&s_bot_typing_style, 0);
    lv_style_set_radius(&s_bot_typing_style, 10);
    lv_style_set_pad_all(&s_bot_typing_style, 0);
}

void clear_obj_scroll_focus_flags(lv_obj_t *obj)
{
    lv_obj_clear_flag(
        obj,
        static_cast<lv_obj_flag_t>(
            LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICK_FOCUSABLE | LV_OBJ_FLAG_SCROLL_ON_FOCUS));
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
    _bot_item_count = 0;
    _bot_window_end = 0;
    _bot_follow_latest = true;
    _bot_pending_older_scroll = false;
    _bot_pending_newer_scroll = false;
    _bot_msgs_synced_once = false;
    _bot_last_hdr_hash = 0;
    _bot_last_snap_tick = lv_tick_get();
    _bot_rendered_once = false;
    _bot_last_poll_tick = lv_tick_get();
    memset(_bot_items, 0, sizeof(_bot_items));
    memset(_bot_wave_history, 0, sizeof(_bot_wave_history));
    ensure_bot_styles();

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

    /* Scrollable chat list (56..374, height=318): opaque bg, NO flex layout for fast scroll */
    _bot_list = lv_obj_create(_bot_overlay);
    lv_obj_remove_style_all(_bot_list);
    lv_obj_add_style(_bot_list, &s_bot_list_style, LV_PART_MAIN);
    lv_obj_set_size(_bot_list, 480, 318);
    lv_obj_set_pos(_bot_list, 0, 56);
    lv_obj_set_scroll_dir(_bot_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_bot_list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_clear_flag(_bot_list, LV_OBJ_FLAG_SCROLL_CHAIN);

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
    syncBotMessages(*_bot_snap);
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
    hideBotMessageDetail();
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
        _bot_load_older_btn = nullptr;
        _bot_load_older_lbl = nullptr;
        _bot_load_newer_btn = nullptr;
        _bot_load_newer_lbl = nullptr;
        _bot_status_card = nullptr;
        _bot_status_lbl = nullptr;
        _bot_status_retry = nullptr;
        _bot_typing_pill = nullptr;
        _bot_typing_lbl = nullptr;
        _bot_composer = nullptr;
        _bot_timer_label = nullptr;
        _bot_stage_label = nullptr;
        _bot_progress_bar = nullptr;
        for (size_t i = 0; i < BOT_WAVE_BAR_COUNT; ++i) {
            _bot_wave_bars[i] = nullptr;
        }
        memset(_bot_items, 0, sizeof(_bot_items));
        _bot_item_count = 0;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(old);
    }
    free(_bot_msgs);
    _bot_msgs = nullptr;
    free(_bot_snap);
    _bot_snap = nullptr;
    _bot_msg_count = 0;
    _bot_window_end = 0;
    _bot_follow_latest = true;
    _bot_pending_older_scroll = false;
    _bot_pending_newer_scroll = false;
    _bot_msgs_synced_once = false;
    _bot_last_hdr_hash = 0;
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
    const char *st = (bsnap.has_state && bsnap.state.state[0]) ? bsnap.state.state : "";
    const char *pill_txt = "loading";
    uint32_t pill_col = COL_MUTED;
    if (!bsnap.has_state) {
        pill_txt = "loading";
        pill_col = COL_MUTED;
    } else if (!bsnap.state.enabled) {
        pill_txt = "disabled";
        pill_col = COL_ERR;
    } else {
        pill_txt = st[0] ? st : "idle";
        pill_col = st[0] ? bot_state_color(st) : COL_GREEN;
    }

    const char *line_txt = "Connecting to BBot...";
    uint32_t line_col = COL_MUTED;
    if (!bsnap.has_state) {
        line_txt = "Connecting to BBot...";
        line_col = COL_MUTED;
    } else if (!bsnap.state.enabled) {
        line_txt = "Bot chat disabled on server";
        line_col = COL_ERR;
    } else if (bsnap.state.line[0]) {
        line_txt = bsnap.state.line;
        const bool active_line = (strcmp(st, "working") == 0 || strcmp(st, "asks") == 0);
        line_col = active_line ? COL_AMBER : COL_MUTED;
    } else if (bsnap.state.open_turns > 0) {
        line_txt = "Working...";
        line_col = COL_AMBER;
    } else {
        line_txt = "Ready";
        line_col = COL_MUTED;
    }

    const uint32_t dot_col = st[0] ? bot_state_color(st) : COL_DIM;
    uint32_t hdr_hash = 2166136261u;
    hdr_hash = fnv1a_cstr(hdr_hash, name);
    hdr_hash = fnv1a_cstr(hdr_hash, pill_txt);
    hdr_hash = fnv1a_cstr(hdr_hash, line_txt);
    hdr_hash = fnv1a_bytes(hdr_hash, &dot_col, sizeof(dot_col));
    hdr_hash = fnv1a_bytes(hdr_hash, &pill_col, sizeof(pill_col));
    hdr_hash = fnv1a_bytes(hdr_hash, &line_col, sizeof(line_col));
    if (hdr_hash == _bot_last_hdr_hash) {
        return;
    }
    _bot_last_hdr_hash = hdr_hash;

    if (_bot_title_label != nullptr) {
        lv_label_set_text(_bot_title_label, name);
    }
    if (_bot_status_dot != nullptr) {
        lv_obj_set_style_bg_color(_bot_status_dot, lv_color_hex(dot_col), LV_PART_MAIN);
    }
    if (_bot_state_pill != nullptr && _bot_state_pill_label != nullptr && _bot_title_label != nullptr) {
        lv_obj_update_layout(_bot_title_label);
        const int pill_x = 122 + lv_obj_get_width(_bot_title_label) + 8;
        lv_obj_set_pos(_bot_state_pill, pill_x > 290 ? 290 : pill_x, 9);
        lv_label_set_text(_bot_state_pill_label, pill_txt);
        lv_obj_set_style_text_color(_bot_state_pill_label, lv_color_hex(pill_col), LV_PART_MAIN);
    }
    if (_bot_line_label != nullptr) {
        lv_label_set_text(_bot_line_label, line_txt);
        lv_obj_set_style_text_color(_bot_line_label, lv_color_hex(line_col), LV_PART_MAIN);
    }
}

void Jot::clearBotRenderedItems(void)
{
    for (size_t i = 0; i < _bot_item_count; ++i) {
        if (_bot_items[i].bubble != nullptr) {
            lv_obj_delete(_bot_items[i].bubble);
            _bot_items[i].bubble = nullptr;
        }
    }
    memset(_bot_items, 0, sizeof(_bot_items));
    _bot_item_count = 0;
}

Jot::BotRenderedItem Jot::createBotItem(const jot_bot_message_t &m, bool sending_busy)
{
    BotRenderedItem item = {};
    strlcpy(item.id, m.id, sizeof(item.id));
    item.hash = hash_bot_message(m, sending_busy);
    item.mine = m.mine;

    const bool is_question = (strcmp(m.kind, "question") == 0);
    const bool unanswered_q = (is_question && !m.answered);
    const lv_font_t *body_font = text_font_20();
    const lv_font_t *meta_font = &lv_font_montserrat_12;

    const int max_w = m.mine ? 356 : 396;
    const int pad_x = 12;
    const int pad_y = 8;
    const int max_text_w = max_w - (pad_x * 2);

    char preview[320];
    item.truncated = make_bot_preview(
        m.body[0] ? m.body : "(empty)", BOT_PREVIEW_MAX_BYTES, preview, sizeof(preview));

    lv_point_t body_sz = {};
    lv_text_get_size(&body_sz, preview, body_font, 0, 2, max_text_w, LV_TEXT_FLAG_NONE);

    char tm[16];
    format_bot_time_short(m.at, tm, sizeof(tm));
    char meta_txt[64] = {};
    if (tm[0] && item.truncated) {
        snprintf(meta_txt, sizeof(meta_txt), "%s  -  Tap for full", tm);
    } else if (item.truncated) {
        strlcpy(meta_txt, "Tap for full message", sizeof(meta_txt));
    } else if (tm[0]) {
        strlcpy(meta_txt, tm, sizeof(meta_txt));
    }

    int content_w = body_sz.x;
    if (is_question && content_w < 190) {
        content_w = 190;
    }
    if (meta_txt[0]) {
        lv_point_t meta_sz = {};
        lv_text_get_size(&meta_sz, meta_txt, meta_font, 0, 0, max_text_w, LV_TEXT_FLAG_NONE);
        if (meta_sz.x > content_w) {
            content_w = meta_sz.x;
        }
    }
    if (unanswered_q && m.option_count > 0) {
        content_w = max_text_w;
    }
    int bubble_w = content_w + (pad_x * 2) + 2;
    if (bubble_w < 78) {
        bubble_w = 78;
    }
    if (bubble_w > max_w) {
        bubble_w = max_w;
    }
    const int text_w = bubble_w - (pad_x * 2);

    /* Flat opaque bubble placed directly in _bot_list (NO row wrapper, NO flex!) */
    lv_obj_t *bubble = lv_obj_create(_bot_list);
    lv_obj_remove_style_all(bubble);
    lv_obj_add_style(
        bubble,
        m.mine ? &s_bot_bubble_mine_style : (unanswered_q ? &s_bot_bubble_q_style : &s_bot_bubble_bot_style),
        LV_PART_MAIN);
    clear_obj_scroll_focus_flags(bubble);
    if (item.truncated) {
        lv_obj_add_flag(bubble, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(bubble, bot_bubble_tap_cb, LV_EVENT_CLICKED, this);
    } else {
        lv_obj_clear_flag(bubble, LV_OBJ_FLAG_CLICKABLE);
    }
    item.bubble = bubble;

    int inner_y = pad_y;
    if (is_question) {
        lv_obj_t *qtag = lv_label_create(bubble);
        lv_label_set_text(qtag, m.answered ? "QUESTION (answered)" : "QUESTION");
        lv_obj_set_style_text_font(qtag, meta_font, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            qtag, lv_color_hex(m.answered ? COL_MUTED : COL_AMBER), LV_PART_MAIN);
        lv_obj_set_pos(qtag, pad_x, inner_y);
        clear_obj_scroll_focus_flags(qtag);
        item.qtag_lbl = qtag;
        inner_y += 16;
    }

    lv_obj_t *body = lv_label_create(bubble);
    lv_label_set_text(body, preview);
    lv_obj_set_width(body, text_w);
    lv_label_set_long_mode(body, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(body, body_font, LV_PART_MAIN);
    lv_obj_set_style_text_color(body, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_line_space(body, 2, LV_PART_MAIN);
    lv_obj_set_pos(body, pad_x, inner_y);
    clear_obj_scroll_focus_flags(body);
    item.body_lbl = body;
    inner_y += body_sz.y + 4;

    if (unanswered_q && m.option_count > 0) {
        inner_y += 2;
        for (uint8_t oi = 0; oi < m.option_count && oi < JOT_BOT_MAX_OPTIONS; ++oi) {
            lv_point_t osz = {};
            lv_text_get_size(&osz, m.options[oi], &lv_font_montserrat_16, 0, 0,
                             text_w - 22, LV_TEXT_FLAG_NONE);
            int bh = osz.y + 16;
            if (bh < 38) {
                bh = 38;
            }
            lv_obj_t *obtn = lv_obj_create(bubble);
            lv_obj_remove_style_all(obtn);
            lv_obj_add_style(obtn, &s_bot_opt_btn_style, LV_PART_MAIN);
            lv_obj_set_size(obtn, text_w, bh);
            lv_obj_set_pos(obtn, pad_x, inner_y);
            clear_obj_scroll_focus_flags(obtn);
            lv_obj_add_flag(obtn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(obtn, bot_option_cb, LV_EVENT_CLICKED,
                                reinterpret_cast<void *>(static_cast<uintptr_t>(oi)));
            if (sending_busy) {
                lv_obj_add_state(obtn, LV_STATE_DISABLED);
                lv_obj_set_style_bg_color(obtn, lv_color_hex(0x162230), LV_PART_MAIN);
                lv_obj_set_style_border_color(obtn, lv_color_hex(COL_DIM), LV_PART_MAIN);
            }

            lv_obj_t *olbl = lv_label_create(obtn);
            lv_label_set_text(olbl, m.options[oi]);
            lv_obj_set_width(olbl, text_w - 22);
            lv_label_set_long_mode(olbl, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_style_text_font(olbl, &lv_font_montserrat_16, LV_PART_MAIN);
            lv_obj_set_style_text_color(
                olbl, lv_color_hex(sending_busy ? COL_DIM : COL_CYAN), LV_PART_MAIN);
            lv_obj_set_pos(olbl, 11, (bh - osz.y) / 2);
            clear_obj_scroll_focus_flags(olbl);

            item.opt_btns[item.opt_count++] = obtn;
            inner_y += bh + 6;
        }
    }

    if (unanswered_q) {
        lv_obj_t *rbtn = lv_obj_create(bubble);
        lv_obj_remove_style_all(rbtn);
        lv_obj_add_style(rbtn, &s_bot_pill_btn_style, LV_PART_MAIN);
        lv_obj_set_size(rbtn, 132, 32);
        lv_obj_set_pos(rbtn, pad_x, inner_y);
        clear_obj_scroll_focus_flags(rbtn);
        lv_obj_add_flag(rbtn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(rbtn, bot_reply_voice_cb, LV_EVENT_CLICKED, this);

        lv_obj_t *rlbl = lv_label_create(rbtn);
        lv_label_set_text(rlbl, LV_SYMBOL_AUDIO " Voice reply");
        lv_obj_set_style_text_font(rlbl, meta_font, LV_PART_MAIN);
        lv_obj_set_style_text_color(rlbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_center(rlbl);
        clear_obj_scroll_focus_flags(rlbl);
        item.reply_btn = rbtn;
        inner_y += 32 + 5;
    }

    if (meta_txt[0]) {
        lv_obj_t *meta = lv_label_create(bubble);
        lv_label_set_text(meta, meta_txt);
        lv_obj_set_style_text_font(meta, meta_font, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            meta,
            lv_color_hex(item.truncated ? COL_CYAN : (m.mine ? 0x8DC0DF : COL_DIM)),
            LV_PART_MAIN);
        lv_obj_set_pos(meta, pad_x, inner_y);
        clear_obj_scroll_focus_flags(meta);
        item.meta_lbl = meta;
        inner_y += 14;
    }

    item.w = static_cast<int16_t>(bubble_w);
    item.h = static_cast<int16_t>(inner_y + pad_y);
    item.x = static_cast<int16_t>(m.mine ? (480 - 10 - bubble_w) : 10);
    item.y = -1;
    lv_obj_set_size(bubble, item.w, item.h);
    return item;
}

void Jot::syncBotMessages(const jot_bot_snapshot_t &bsnap)
{
    if (_bot_list == nullptr || _bot_msgs == nullptr) {
        return;
    }

    const size_t prev_count = _bot_msg_count;
    const int32_t prev_bottom_dist = _bot_msgs_synced_once ? lv_obj_get_scroll_bottom(_bot_list) : 0;
    char prev_oldest_id[JOT_ID_MAX] = {};
    if (_bot_msg_count > 0) {
        strlcpy(prev_oldest_id, _bot_msgs[0].id, sizeof(prev_oldest_id));
    }

    _bot_msg_count = jot_backend_bot_get_messages(_bot_msgs, JOT_BOT_MAX_MSGS);
    const bool older_arrived = (bsnap.last_load_was_older && _bot_msg_count > prev_count &&
                                prev_oldest_id[0] && strcmp(_bot_msgs[0].id, prev_oldest_id) != 0);

    if (_bot_msg_count == 0) {
        clearBotRenderedItems();
        if (_bot_load_older_btn != nullptr) {
            lv_obj_add_flag(_bot_load_older_btn, LV_OBJ_FLAG_HIDDEN);
        }
        if (_bot_load_newer_btn != nullptr) {
            lv_obj_add_flag(_bot_load_newer_btn, LV_OBJ_FLAG_HIDDEN);
        }
        if (_bot_typing_pill != nullptr) {
            lv_obj_add_flag(_bot_typing_pill, LV_OBJ_FLAG_HIDDEN);
        }
        if (_bot_status_card == nullptr) {
            _bot_status_card = lv_obj_create(_bot_list);
            lv_obj_remove_style_all(_bot_status_card);
            lv_obj_add_style(_bot_status_card, &s_bot_bubble_bot_style, LV_PART_MAIN);
            lv_obj_set_size(_bot_status_card, 456, 160);
            lv_obj_set_pos(_bot_status_card, 12, 16);
            clear_obj_scroll_focus_flags(_bot_status_card);

            _bot_status_lbl = lv_label_create(_bot_status_card);
            lv_obj_set_width(_bot_status_lbl, 412);
            lv_label_set_long_mode(_bot_status_lbl, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_style_text_align(_bot_status_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
            lv_obj_set_style_text_font(_bot_status_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
            lv_obj_align(_bot_status_lbl, LV_ALIGN_CENTER, 0, -14);

            _bot_status_retry = make_btn(
                _bot_status_card, 148, 40, COL_CYAN, 0, "Retry",
                0x06101B, &lv_font_montserrat_16, bot_refresh_cb, this);
            lv_obj_align(_bot_status_retry, LV_ALIGN_BOTTOM_MID, 0, -18);
        }
        lv_obj_clear_flag(_bot_status_card, LV_OBJ_FLAG_HIDDEN);
        if (bsnap.chat_error_msg[0]) {
            lv_label_set_text(_bot_status_lbl, bsnap.chat_error_msg);
            lv_obj_set_style_text_color(_bot_status_lbl, lv_color_hex(COL_ERR), LV_PART_MAIN);
            lv_obj_clear_flag(_bot_status_retry, LV_OBJ_FLAG_HIDDEN);
        } else if (bsnap.loading_initial || !bsnap.loaded_once) {
            lv_label_set_text(_bot_status_lbl, "Loading chat...");
            lv_obj_set_style_text_color(_bot_status_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_obj_add_flag(_bot_status_retry, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(_bot_status_lbl, "No messages yet.\nTap Talk below to speak to BBot.");
            lv_obj_set_style_text_color(_bot_status_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_obj_add_flag(_bot_status_retry, LV_OBJ_FLAG_HIDDEN);
        }
        _bot_msgs_synced_once = true;
        return;
    }

    if (_bot_status_card != nullptr) {
        lv_obj_add_flag(_bot_status_card, LV_OBJ_FLAG_HIDDEN);
    }

    /* Compute active sliding window (capped at BOT_WINDOW_SIZE = 12 live LVGL bubbles) */
    if (older_arrived && _bot_pending_older_scroll) {
        const size_t added = _bot_msg_count - prev_count;
        _bot_follow_latest = false;
        size_t end = added + 2; /* keep 2 previously visible messages as context */
        if (end < BOT_WINDOW_SIZE) {
            end = BOT_WINDOW_SIZE;
        }
        if (end > _bot_msg_count) {
            end = _bot_msg_count;
        }
        _bot_window_end = end;
    } else if (_bot_follow_latest || _bot_window_end == 0 || _bot_window_end >= _bot_msg_count) {
        _bot_follow_latest = true;
        _bot_window_end = _bot_msg_count;
    } else if (_bot_window_end < BOT_WINDOW_SIZE) {
        _bot_window_end = _bot_msg_count < BOT_WINDOW_SIZE ? _bot_msg_count : BOT_WINDOW_SIZE;
    }

    const size_t win_end = _bot_window_end;
    const size_t win_start = (win_end > BOT_WINDOW_SIZE) ? (win_end - BOT_WINDOW_SIZE) : 0;
    const bool sending_busy = (bsnap.composer == JOT_BOT_UI_SENDING);

    /* Diff existing rendered bubbles by message id: reuse unchanged, replace changed, add new */
    BotRenderedItem next_items[BOT_WINDOW_SIZE] = {};
    bool reused[BOT_WINDOW_SIZE] = {};
    size_t next_count = 0;
    bool any_changed = false;
    bool appended_mine = false;

    for (size_t mi = win_start; mi < win_end && next_count < BOT_WINDOW_SIZE; ++mi) {
        const jot_bot_message_t &m = _bot_msgs[mi];
        const uint32_t h = hash_bot_message(m, sending_busy);

        int match = -1;
        for (size_t j = 0; j < _bot_item_count; ++j) {
            if (!reused[j] && strcmp(_bot_items[j].id, m.id) == 0) {
                match = static_cast<int>(j);
                break;
            }
        }
        if (match >= 0) {
            reused[match] = true;
            if (_bot_items[match].hash == h) {
                next_items[next_count++] = _bot_items[match];
            } else {
                const int16_t prev_y = _bot_items[match].y;
                lv_obj_delete(_bot_items[match].bubble);
                BotRenderedItem replacement = createBotItem(m, sending_busy);
                replacement.y = -1;
                (void)prev_y;
                next_items[next_count++] = replacement;
                any_changed = true;
            }
        } else {
            next_items[next_count++] = createBotItem(m, sending_busy);
            any_changed = true;
            if (m.mine) {
                appended_mine = true;
            }
        }
    }

    /* Delete only messages that fell out of the active window */
    for (size_t j = 0; j < _bot_item_count; ++j) {
        if (!reused[j] && _bot_items[j].bubble != nullptr) {
            lv_obj_delete(_bot_items[j].bubble);
            any_changed = true;
        }
    }
    memcpy(_bot_items, next_items, sizeof(_bot_items));
    _bot_item_count = next_count;

    /* Manual vertical layout (zero flex containers!) */
    int y = 8;
    const bool show_older = (win_start > 0 || bsnap.has_more);
    if (show_older) {
        if (_bot_load_older_btn == nullptr) {
            _bot_load_older_btn = lv_obj_create(_bot_list);
            lv_obj_remove_style_all(_bot_load_older_btn);
            lv_obj_add_style(_bot_load_older_btn, &s_bot_pill_btn_style, LV_PART_MAIN);
            lv_obj_set_size(_bot_load_older_btn, 188, 36);
            clear_obj_scroll_focus_flags(_bot_load_older_btn);
            lv_obj_add_flag(_bot_load_older_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(_bot_load_older_btn, bot_load_older_cb, LV_EVENT_CLICKED, this);

            _bot_load_older_lbl = lv_label_create(_bot_load_older_btn);
            lv_obj_set_style_text_font(_bot_load_older_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(_bot_load_older_lbl, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            lv_obj_center(_bot_load_older_lbl);
            clear_obj_scroll_focus_flags(_bot_load_older_lbl);
        }
        char obuf[32];
        if (bsnap.loading_older) {
            strlcpy(obuf, "Loading...", sizeof(obuf));
            lv_obj_clear_flag(_bot_load_older_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_text_color(_bot_load_older_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        } else if (win_start > 0) {
            snprintf(obuf, sizeof(obuf), LV_SYMBOL_UP " Load older (%u)",
                     static_cast<unsigned>(win_start));
            lv_obj_add_flag(_bot_load_older_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_text_color(_bot_load_older_lbl, lv_color_hex(COL_CYAN), LV_PART_MAIN);
        } else {
            strlcpy(obuf, LV_SYMBOL_UP " Load older", sizeof(obuf));
            lv_obj_add_flag(_bot_load_older_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_text_color(_bot_load_older_lbl, lv_color_hex(COL_CYAN), LV_PART_MAIN);
        }
        lv_label_set_text(_bot_load_older_lbl, obuf);
        lv_obj_set_pos(_bot_load_older_btn, 146, y);
        lv_obj_clear_flag(_bot_load_older_btn, LV_OBJ_FLAG_HIDDEN);
        y += 44;
    } else if (_bot_load_older_btn != nullptr) {
        lv_obj_add_flag(_bot_load_older_btn, LV_OBJ_FLAG_HIDDEN);
    }

    for (size_t i = 0; i < _bot_item_count; ++i) {
        BotRenderedItem &item = _bot_items[i];
        if (item.y != y) {
            lv_obj_set_pos(item.bubble, item.x, y);
            item.y = static_cast<int16_t>(y);
        }
        y += item.h + 8;
    }

    const bool show_typing = (_bot_follow_latest && bsnap.has_state && bsnap.state.open_turns > 0);
    if (show_typing) {
        if (_bot_typing_pill == nullptr) {
            _bot_typing_pill = lv_obj_create(_bot_list);
            lv_obj_remove_style_all(_bot_typing_pill);
            lv_obj_add_style(_bot_typing_pill, &s_bot_typing_style, LV_PART_MAIN);
            lv_obj_set_height(_bot_typing_pill, 28);
            clear_obj_scroll_focus_flags(_bot_typing_pill);

            _bot_typing_lbl = lv_label_create(_bot_typing_pill);
            lv_obj_set_style_text_font(_bot_typing_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_style_text_color(_bot_typing_lbl, lv_color_hex(COL_AMBER), LV_PART_MAIN);
            lv_obj_set_pos(_bot_typing_lbl, 12, 7);
            clear_obj_scroll_focus_flags(_bot_typing_lbl);
        }
        const char *ttxt = bsnap.state.line[0] ? bsnap.state.line : "BBot is thinking...";
        lv_point_t tsz = {};
        lv_text_get_size(&tsz, ttxt, &lv_font_montserrat_12, 0, 0, 400, LV_TEXT_FLAG_NONE);
        lv_label_set_text(_bot_typing_lbl, ttxt);
        lv_obj_set_width(_bot_typing_pill, tsz.x + 24);
        lv_obj_set_pos(_bot_typing_pill, 10, y);
        lv_obj_clear_flag(_bot_typing_pill, LV_OBJ_FLAG_HIDDEN);
        y += 36;
    } else if (_bot_typing_pill != nullptr) {
        lv_obj_add_flag(_bot_typing_pill, LV_OBJ_FLAG_HIDDEN);
    }

    const bool show_newer = (!_bot_follow_latest && win_end < _bot_msg_count);
    if (show_newer) {
        if (_bot_load_newer_btn == nullptr) {
            _bot_load_newer_btn = lv_obj_create(_bot_list);
            lv_obj_remove_style_all(_bot_load_newer_btn);
            lv_obj_add_style(_bot_load_newer_btn, &s_bot_pill_btn_style, LV_PART_MAIN);
            lv_obj_set_size(_bot_load_newer_btn, 200, 36);
            clear_obj_scroll_focus_flags(_bot_load_newer_btn);
            lv_obj_add_flag(_bot_load_newer_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(_bot_load_newer_btn, bot_load_newer_cb, LV_EVENT_CLICKED, this);

            _bot_load_newer_lbl = lv_label_create(_bot_load_newer_btn);
            lv_obj_set_style_text_font(_bot_load_newer_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(_bot_load_newer_lbl, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            lv_obj_center(_bot_load_newer_lbl);
            clear_obj_scroll_focus_flags(_bot_load_newer_lbl);
        }
        char nbuf[40];
        snprintf(nbuf, sizeof(nbuf), LV_SYMBOL_DOWN " Newer (%u)",
                 static_cast<unsigned>(_bot_msg_count - win_end));
        lv_label_set_text(_bot_load_newer_lbl, nbuf);
        lv_obj_set_pos(_bot_load_newer_btn, 140, y);
        lv_obj_clear_flag(_bot_load_newer_btn, LV_OBJ_FLAG_HIDDEN);
        y += 44;
    } else if (_bot_load_newer_btn != nullptr) {
        lv_obj_add_flag(_bot_load_newer_btn, LV_OBJ_FLAG_HIDDEN);
    }

    const bool first_sync = !_bot_msgs_synced_once;
    _bot_msgs_synced_once = true;

    if (_bot_pending_older_scroll && !bsnap.loading_older) {
        _bot_pending_older_scroll = false;
        lv_obj_scroll_to_y(_bot_list, 0, LV_ANIM_OFF);
    } else if (_bot_pending_newer_scroll) {
        _bot_pending_newer_scroll = false;
        lv_obj_scroll_to_y(_bot_list, LV_COORD_MAX, LV_ANIM_OFF);
    } else if (first_sync || (_bot_follow_latest && any_changed && (appended_mine || prev_bottom_dist <= 90))) {
        lv_obj_scroll_to_y(_bot_list, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

void Jot::showBotMessageDetail(const jot_bot_message_t &m)
{
    hideBotMessageDetail();
    if (_bot_overlay == nullptr) {
        return;
    }

    _bot_detail_overlay = lv_obj_create(_bot_overlay);
    lv_obj_remove_style_all(_bot_detail_overlay);
    lv_obj_set_size(_bot_detail_overlay, 480, 480);
    lv_obj_set_style_bg_color(_bot_detail_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_bot_detail_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_bot_detail_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_bot_detail_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_obj_create(_bot_detail_overlay);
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
        hdr, 92, 40, COL_BTN, COL_BORDER, LV_SYMBOL_LEFT " Chat",
        COL_TEXT, &lv_font_montserrat_16, bot_detail_close_cb, this);
    lv_obj_set_pos(back_btn, 10, 8);
    lv_obj_set_ext_click_area(back_btn, 4);

    char tm[16];
    format_bot_time_short(m.at, tm, sizeof(tm));
    char htxt[64];
    if (tm[0]) {
        snprintf(htxt, sizeof(htxt), "%s  -  %s", m.mine ? "You" : "BBot", tm);
    } else {
        strlcpy(htxt, m.mine ? "You" : "BBot", sizeof(htxt));
    }
    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text(title, htxt);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_CENTER, 30, 0);

    lv_obj_t *scroll = lv_obj_create(_bot_detail_overlay);
    lv_obj_remove_style_all(scroll);
    lv_obj_add_style(scroll, &s_bot_list_style, LV_PART_MAIN);
    lv_obj_set_size(scroll, 480, 402);
    lv_obj_set_pos(scroll, 0, 56);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_ACTIVE);

    lv_obj_t *body = lv_label_create(scroll);
    lv_label_set_text(body, m.body[0] ? m.body : "(empty)");
    lv_obj_set_width(body, 448);
    lv_label_set_long_mode(body, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(body, text_font_20(), LV_PART_MAIN);
    lv_obj_set_style_text_color(body, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_line_space(body, 4, LV_PART_MAIN);
    lv_obj_set_pos(body, 16, 14);
}

void Jot::hideBotMessageDetail(void)
{
    if (_bot_detail_overlay != nullptr) {
        lv_obj_t *old = _bot_detail_overlay;
        _bot_detail_overlay = nullptr;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(old);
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
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_bot_snap == nullptr) {
        return;
    }
    const size_t win_end = self->_bot_follow_latest ? self->_bot_msg_count : self->_bot_window_end;
    const size_t win_start = (win_end > BOT_WINDOW_SIZE) ? (win_end - BOT_WINDOW_SIZE) : 0;
    if (win_start > 0) {
        self->_bot_follow_latest = false;
        size_t new_start = (win_start > BOT_WINDOW_STEP) ? (win_start - BOT_WINDOW_STEP) : 0;
        size_t new_end = new_start + BOT_WINDOW_SIZE;
        if (new_end > self->_bot_msg_count) {
            new_end = self->_bot_msg_count;
        }
        self->_bot_window_end = new_end;
        self->_bot_pending_older_scroll = true;
        self->syncBotMessages(*self->_bot_snap);
    } else if (self->_bot_snap->has_more && !self->_bot_snap->loading_older) {
        self->_bot_pending_older_scroll = true;
        jot_backend_bot_load_older();
    }
}

void Jot::bot_load_newer_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_bot_snap == nullptr) {
        return;
    }
    const size_t next_end = self->_bot_window_end + BOT_WINDOW_STEP;
    if (next_end >= self->_bot_msg_count) {
        self->_bot_follow_latest = true;
        self->_bot_window_end = self->_bot_msg_count;
    } else {
        self->_bot_window_end = next_end;
    }
    self->_bot_pending_newer_scroll = true;
    self->syncBotMessages(*self->_bot_snap);
}

void Jot::bot_bubble_tap_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_bot_msgs == nullptr) {
        return;
    }
    auto *target = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    for (size_t i = 0; i < self->_bot_item_count; ++i) {
        if (self->_bot_items[i].bubble == target) {
            const char *id = self->_bot_items[i].id;
            for (size_t mi = 0; mi < self->_bot_msg_count; ++mi) {
                if (strcmp(self->_bot_msgs[mi].id, id) == 0) {
                    self->showBotMessageDetail(self->_bot_msgs[mi]);
                    return;
                }
            }
            return;
        }
    }
}

void Jot::bot_detail_close_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->hideBotMessageDetail();
    }
}

void Jot::bot_option_cb(lv_event_t *e)
{
    auto *self = Jot::_instance;
    if (self == nullptr || self->_bot_msgs == nullptr) {
        return;
    }
    const size_t oi = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    auto *target = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    lv_obj_t *parent_bubble = lv_obj_get_parent(target);
    for (size_t i = 0; i < self->_bot_item_count; ++i) {
        if (self->_bot_items[i].bubble == parent_bubble) {
            const char *id = self->_bot_items[i].id;
            for (size_t mi = 0; mi < self->_bot_msg_count; ++mi) {
                if (strcmp(self->_bot_msgs[mi].id, id) == 0 && oi < self->_bot_msgs[mi].option_count) {
                    self->_bot_last_poll_tick = lv_tick_get();
                    jot_backend_bot_send_option(self->_bot_msgs[mi].id, self->_bot_msgs[mi].options[oi]);
                    return;
                }
            }
            return;
        }
    }
}

void Jot::bot_reply_voice_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_bot_msgs == nullptr) {
        return;
    }
    auto *target = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    lv_obj_t *parent_bubble = lv_obj_get_parent(target);
    for (size_t i = 0; i < self->_bot_item_count; ++i) {
        if (self->_bot_items[i].bubble == parent_bubble) {
            jot_backend_bot_set_reply_to(self->_bot_items[i].id);
            jot_backend_bot_record_start();
            return;
        }
    }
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

namespace {

bool s_lists_styles_ready = false;
lv_style_t s_lists_scroll_style;
lv_style_t s_lists_row_style;
lv_style_t s_lists_row_done_style;
lv_style_t s_lists_row_armed_style;
lv_style_t s_lists_badge_style;
lv_style_t s_lists_badge_family_style;
lv_style_t s_lists_count_open_style;
lv_style_t s_lists_count_done_style;
lv_style_t s_lists_chk_open_style;
lv_style_t s_lists_chk_done_style;
lv_style_t s_lists_chk_pending_style;
lv_style_t s_lists_chk_armed_style;
lv_style_t s_lists_arm_hint_style;
lv_style_t s_lists_done_hdr_style;

void ensure_lists_styles()
{
    if (s_lists_styles_ready) {
        return;
    }
    s_lists_styles_ready = true;

    lv_style_init(&s_lists_scroll_style);
    lv_style_set_bg_color(&s_lists_scroll_style, lv_color_hex(COL_BG));
    lv_style_set_bg_opa(&s_lists_scroll_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_scroll_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_scroll_style, 0);
    lv_style_set_shadow_width(&s_lists_scroll_style, 0);
    lv_style_set_outline_width(&s_lists_scroll_style, 0);
    lv_style_set_radius(&s_lists_scroll_style, 0);
    lv_style_set_pad_all(&s_lists_scroll_style, 0);
    lv_style_set_pad_bottom(&s_lists_scroll_style, 18);

    lv_style_init(&s_lists_row_style);
    lv_style_set_bg_color(&s_lists_row_style, lv_color_hex(COL_CARD));
    lv_style_set_bg_opa(&s_lists_row_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_row_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_row_style, 1);
    lv_style_set_border_color(&s_lists_row_style, lv_color_hex(COL_BORDER));
    lv_style_set_shadow_width(&s_lists_row_style, 0);
    lv_style_set_outline_width(&s_lists_row_style, 0);
    lv_style_set_radius(&s_lists_row_style, 10);
    lv_style_set_pad_all(&s_lists_row_style, 0);

    lv_style_init(&s_lists_row_done_style);
    lv_style_set_bg_color(&s_lists_row_done_style, lv_color_hex(0x0E131C));
    lv_style_set_bg_opa(&s_lists_row_done_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_row_done_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_row_done_style, 1);
    lv_style_set_border_color(&s_lists_row_done_style, lv_color_hex(0x1B2331));
    lv_style_set_shadow_width(&s_lists_row_done_style, 0);
    lv_style_set_outline_width(&s_lists_row_done_style, 0);
    lv_style_set_radius(&s_lists_row_done_style, 10);
    lv_style_set_pad_all(&s_lists_row_done_style, 0);

    lv_style_init(&s_lists_row_armed_style);
    lv_style_set_bg_color(&s_lists_row_armed_style, lv_color_hex(0x261C10));
    lv_style_set_border_width(&s_lists_row_armed_style, 2);
    lv_style_set_border_color(&s_lists_row_armed_style, lv_color_hex(COL_AMBER));

    lv_style_init(&s_lists_badge_style);
    lv_style_set_bg_color(&s_lists_badge_style, lv_color_hex(0x1E2837));
    lv_style_set_bg_opa(&s_lists_badge_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_badge_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_badge_style, 0);
    lv_style_set_shadow_width(&s_lists_badge_style, 0);
    lv_style_set_outline_width(&s_lists_badge_style, 0);
    lv_style_set_radius(&s_lists_badge_style, 8);
    lv_style_set_pad_all(&s_lists_badge_style, 0);

    lv_style_init(&s_lists_badge_family_style);
    lv_style_set_bg_color(&s_lists_badge_family_style, lv_color_hex(0x132E45));
    lv_style_set_bg_opa(&s_lists_badge_family_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_badge_family_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_badge_family_style, 1);
    lv_style_set_border_color(&s_lists_badge_family_style, lv_color_hex(0x285B80));
    lv_style_set_shadow_width(&s_lists_badge_family_style, 0);
    lv_style_set_outline_width(&s_lists_badge_family_style, 0);
    lv_style_set_radius(&s_lists_badge_family_style, 8);
    lv_style_set_pad_all(&s_lists_badge_family_style, 0);

    lv_style_init(&s_lists_count_open_style);
    lv_style_set_bg_color(&s_lists_count_open_style, lv_color_hex(0x13283A));
    lv_style_set_bg_opa(&s_lists_count_open_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_count_open_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_count_open_style, 1);
    lv_style_set_border_color(&s_lists_count_open_style, lv_color_hex(0x265475));
    lv_style_set_shadow_width(&s_lists_count_open_style, 0);
    lv_style_set_outline_width(&s_lists_count_open_style, 0);
    lv_style_set_radius(&s_lists_count_open_style, 14);
    lv_style_set_pad_all(&s_lists_count_open_style, 0);

    lv_style_init(&s_lists_count_done_style);
    lv_style_set_bg_color(&s_lists_count_done_style, lv_color_hex(0x16241D));
    lv_style_set_bg_opa(&s_lists_count_done_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_count_done_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_count_done_style, 1);
    lv_style_set_border_color(&s_lists_count_done_style, lv_color_hex(0x264D38));
    lv_style_set_shadow_width(&s_lists_count_done_style, 0);
    lv_style_set_outline_width(&s_lists_count_done_style, 0);
    lv_style_set_radius(&s_lists_count_done_style, 14);
    lv_style_set_pad_all(&s_lists_count_done_style, 0);

    lv_style_init(&s_lists_chk_open_style);
    lv_style_set_bg_color(&s_lists_chk_open_style, lv_color_hex(0x0D131D));
    lv_style_set_bg_opa(&s_lists_chk_open_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_chk_open_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_chk_open_style, 2);
    lv_style_set_border_color(&s_lists_chk_open_style, lv_color_hex(0x527196));
    lv_style_set_shadow_width(&s_lists_chk_open_style, 0);
    lv_style_set_outline_width(&s_lists_chk_open_style, 0);
    lv_style_set_radius(&s_lists_chk_open_style, 7);
    lv_style_set_pad_all(&s_lists_chk_open_style, 0);

    lv_style_init(&s_lists_chk_done_style);
    lv_style_set_bg_color(&s_lists_chk_done_style, lv_color_hex(0x2E8F56));
    lv_style_set_bg_opa(&s_lists_chk_done_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_chk_done_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_chk_done_style, 2);
    lv_style_set_border_color(&s_lists_chk_done_style, lv_color_hex(COL_GREEN));
    lv_style_set_shadow_width(&s_lists_chk_done_style, 0);
    lv_style_set_outline_width(&s_lists_chk_done_style, 0);
    lv_style_set_radius(&s_lists_chk_done_style, 7);
    lv_style_set_pad_all(&s_lists_chk_done_style, 0);

    lv_style_init(&s_lists_chk_pending_style);
    lv_style_set_border_color(&s_lists_chk_pending_style, lv_color_hex(COL_AMBER));

    lv_style_init(&s_lists_chk_armed_style);
    lv_style_set_border_color(&s_lists_chk_armed_style, lv_color_hex(COL_AMBER));

    lv_style_init(&s_lists_arm_hint_style);
    lv_style_set_bg_color(&s_lists_arm_hint_style, lv_color_hex(0x3D290D));
    lv_style_set_bg_opa(&s_lists_arm_hint_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_arm_hint_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_arm_hint_style, 1);
    lv_style_set_border_color(&s_lists_arm_hint_style, lv_color_hex(COL_AMBER));
    lv_style_set_shadow_width(&s_lists_arm_hint_style, 0);
    lv_style_set_outline_width(&s_lists_arm_hint_style, 0);
    lv_style_set_radius(&s_lists_arm_hint_style, 12);
    lv_style_set_pad_all(&s_lists_arm_hint_style, 0);

    lv_style_init(&s_lists_done_hdr_style);
    lv_style_set_bg_color(&s_lists_done_hdr_style, lv_color_hex(COL_CARD_ALT));
    lv_style_set_bg_opa(&s_lists_done_hdr_style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(&s_lists_done_hdr_style, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(&s_lists_done_hdr_style, 1);
    lv_style_set_border_color(&s_lists_done_hdr_style, lv_color_hex(COL_BORDER));
    lv_style_set_shadow_width(&s_lists_done_hdr_style, 0);
    lv_style_set_outline_width(&s_lists_done_hdr_style, 0);
    lv_style_set_radius(&s_lists_done_hdr_style, 8);
    lv_style_set_pad_all(&s_lists_done_hdr_style, 0);
}

uint32_t hash_list_summary(const jot_list_summary_t &s)
{
    uint32_t h = 2166136261u;
    h = fnv1a_cstr(h, s.id);
    h = fnv1a_cstr(h, s.name);
    uint8_t fam = s.family_default ? 1u : 0u;
    h = fnv1a_bytes(h, &fam, 1);
    h = fnv1a_bytes(h, &s.open_count, sizeof(s.open_count));
    h = fnv1a_bytes(h, &s.done_count, sizeof(s.done_count));
    return h;
}

uint32_t hash_list_entry(const jot_list_entry_t &e)
{
    uint32_t h = 2166136261u;
    h = fnv1a_cstr(h, e.id);
    h = fnv1a_cstr(h, e.text);
    h = fnv1a_cstr(h, e.detail);
    uint8_t flags = (e.done ? 1u : 0u) | (e.patch_pending ? 2u : 0u);
    h = fnv1a_bytes(h, &flags, 1);
    return h;
}

} // namespace

void Jot::showListsView(void)
{
    if (_root == nullptr) {
        return;
    }
    if (_snap != nullptr && !_snap->has_token) {
        showKeyboard(KbMode::Token, "Enter Jot API Token", "", false);
        return;
    }
    if (_lists_overlay != nullptr) {
        lv_obj_move_foreground(_lists_overlay);
        if (_notice_banner != nullptr && !lv_obj_has_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_move_foreground(_notice_banner);
        }
        return;
    }

    if (_lists_snap == nullptr) {
        _lists_snap = static_cast<jot_lists_snapshot_t *>(
            heap_caps_calloc(1, sizeof(jot_lists_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_lists_snap == nullptr) {
            _lists_snap = static_cast<jot_lists_snapshot_t *>(calloc(1, sizeof(jot_lists_snapshot_t)));
        }
    }
    if (_lists_summaries == nullptr) {
        _lists_summaries = static_cast<jot_list_summary_t *>(
            heap_caps_calloc(JOT_LIST_MAX_LISTS, sizeof(jot_list_summary_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_lists_summaries == nullptr) {
            _lists_summaries = static_cast<jot_list_summary_t *>(
                calloc(JOT_LIST_MAX_LISTS, sizeof(jot_list_summary_t)));
        }
    }
    if (_list_entries == nullptr) {
        _list_entries = static_cast<jot_list_entry_t *>(
            heap_caps_calloc(JOT_LIST_MAX_ENTRIES, sizeof(jot_list_entry_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_list_entries == nullptr) {
            _list_entries = static_cast<jot_list_entry_t *>(
                calloc(JOT_LIST_MAX_ENTRIES, sizeof(jot_list_entry_t)));
        }
    }
    if (_lists_rows == nullptr) {
        _lists_rows = static_cast<ListsRenderedRow *>(
            heap_caps_calloc(JOT_LIST_MAX_LISTS, sizeof(ListsRenderedRow),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_lists_rows == nullptr) {
            _lists_rows = static_cast<ListsRenderedRow *>(
                calloc(JOT_LIST_MAX_LISTS, sizeof(ListsRenderedRow)));
        }
    }
    if (_entry_rows == nullptr) {
        _entry_rows = static_cast<EntryRenderedRow *>(
            heap_caps_calloc(JOT_LIST_MAX_ENTRIES, sizeof(EntryRenderedRow),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_entry_rows == nullptr) {
            _entry_rows = static_cast<EntryRenderedRow *>(
                calloc(JOT_LIST_MAX_ENTRIES, sizeof(EntryRenderedRow)));
        }
    }
    if (_lists_snap == nullptr || _lists_summaries == nullptr || _list_entries == nullptr ||
            _lists_rows == nullptr || _entry_rows == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate Lists buffers");
        return;
    }

    _lists_summary_count = 0;
    _list_entry_count = 0;
    _lists_row_count = 0;
    _entry_row_count = 0;
    _lists_show_done = false;
    _lists_armed_id[0] = '\0';
    _lists_arm_expire_tick = 0;
    _lists_armed_done = false;
    _lists_rendered_once = false;
    _lists_rendered_in_detail = false;
    _lists_last_snap_tick = lv_tick_get();
    ensure_lists_styles();

    _lists_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_lists_overlay);
    lv_obj_set_size(_lists_overlay, 480, 480);
    lv_obj_set_style_bg_color(_lists_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_lists_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_lists_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_lists_overlay, LV_OBJ_FLAG_SCROLLABLE);

    /* Top Header (0..56) */
    lv_obj_t *hdr = lv_obj_create(_lists_overlay);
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
        COL_TEXT, &lv_font_montserrat_16, lists_back_cb, this);
    lv_obj_set_pos(back_btn, 10, 8);
    lv_obj_set_ext_click_area(back_btn, 4);

    _lists_title_label = lv_label_create(hdr);
    lv_label_set_text(_lists_title_label, "Lists");
    lv_obj_set_width(_lists_title_label, 316);
    lv_label_set_long_mode(_lists_title_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_lists_title_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(_lists_title_label, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(_lists_title_label, 106, 9);

    _lists_subtitle_label = lv_label_create(hdr);
    lv_label_set_text(_lists_subtitle_label, "Loading...");
    lv_obj_set_width(_lists_subtitle_label, 316);
    lv_label_set_long_mode(_lists_subtitle_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_lists_subtitle_label, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(_lists_subtitle_label, 106, 33);

    _lists_refresh_btn = make_btn(
        hdr, 40, 40, COL_CARD_ALT, COL_BORDER, LV_SYMBOL_REFRESH,
        COL_CYAN, &lv_font_montserrat_16, lists_refresh_cb, this);
    lv_obj_set_pos(_lists_refresh_btn, 430, 8);
    lv_obj_set_ext_click_area(_lists_refresh_btn, 4);

    /* Summary Scroll (56..456, height=400, clearing home swipe zone below y=458) */
    _lists_list_scroll = lv_obj_create(_lists_overlay);
    lv_obj_remove_style_all(_lists_list_scroll);
    lv_obj_add_style(_lists_list_scroll, &s_lists_scroll_style, LV_PART_MAIN);
    lv_obj_set_size(_lists_list_scroll, 480, 400);
    lv_obj_set_pos(_lists_list_scroll, 0, 56);
    lv_obj_set_scroll_dir(_lists_list_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_lists_list_scroll, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_clear_flag(_lists_list_scroll, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* Detail Scroll (56..456, height=400, hidden until a list is tapped) */
    _lists_detail_scroll = lv_obj_create(_lists_overlay);
    lv_obj_remove_style_all(_lists_detail_scroll);
    lv_obj_add_style(_lists_detail_scroll, &s_lists_scroll_style, LV_PART_MAIN);
    lv_obj_set_size(_lists_detail_scroll, 480, 400);
    lv_obj_set_pos(_lists_detail_scroll, 0, 56);
    lv_obj_set_scroll_dir(_lists_detail_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_lists_detail_scroll, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_clear_flag(_lists_detail_scroll, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(_lists_detail_scroll, lists_detail_scroll_cb, LV_EVENT_SCROLL_BEGIN, this);
    lv_obj_add_event_cb(_lists_detail_scroll, lists_detail_scroll_cb, LV_EVENT_SCROLL, this);
    lv_obj_add_flag(_lists_detail_scroll, LV_OBJ_FLAG_HIDDEN);

    /* Shared inline 2-tap confirm hint pill (repositioned over armed row, zero rebuild) */
    _lists_arm_hint = lv_obj_create(_lists_detail_scroll);
    lv_obj_remove_style_all(_lists_arm_hint);
    lv_obj_add_style(_lists_arm_hint, &s_lists_arm_hint_style, LV_PART_MAIN);
    lv_obj_set_size(_lists_arm_hint, 128, 26);
    clear_obj_scroll_focus_flags(_lists_arm_hint);
    lv_obj_clear_flag(_lists_arm_hint, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_lists_arm_hint, LV_OBJ_FLAG_HIDDEN);

    _lists_arm_hint_lbl = lv_label_create(_lists_arm_hint);
    lv_label_set_text(_lists_arm_hint_lbl, "Tap again: Done");
    lv_obj_set_style_text_font(_lists_arm_hint_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_lists_arm_hint_lbl, lv_color_hex(COL_AMBER), LV_PART_MAIN);
    lv_obj_center(_lists_arm_hint_lbl);
    clear_obj_scroll_focus_flags(_lists_arm_hint_lbl);
    lv_obj_clear_flag(_lists_arm_hint_lbl, LV_OBJ_FLAG_CLICKABLE);

    jot_backend_lists_open();
    jot_backend_lists_get_snapshot(_lists_snap);
    updateListsHeader(*_lists_snap);
    syncListsSummaries(*_lists_snap);
    _lists_rendered_lists_rev = _lists_snap->lists_rev;
    _lists_rendered_entries_rev = _lists_snap->entries_rev;
    _lists_rendered_in_detail = false;
    _lists_rendered_once = true;

    if (_notice_banner != nullptr && !lv_obj_has_flag(_notice_banner, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_move_foreground(_notice_banner);
    }
}

void Jot::hideListsView(void)
{
    if (_lists_overlay != nullptr) {
        lv_obj_t *old = _lists_overlay;
        _lists_overlay = nullptr;
        _lists_title_label = nullptr;
        _lists_subtitle_label = nullptr;
        _lists_refresh_btn = nullptr;
        _lists_list_scroll = nullptr;
        _lists_status_card = nullptr;
        _lists_status_lbl = nullptr;
        _lists_status_retry = nullptr;
        _lists_detail_scroll = nullptr;
        _lists_detail_status_card = nullptr;
        _lists_detail_status_lbl = nullptr;
        _lists_detail_status_retry = nullptr;
        _lists_detail_err_card = nullptr;
        _lists_detail_err_lbl = nullptr;
        _lists_all_done_card = nullptr;
        _lists_done_toggle_btn = nullptr;
        _lists_done_toggle_lbl = nullptr;
        _lists_arm_hint = nullptr;
        _lists_arm_hint_lbl = nullptr;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(old);
    }
    free(_lists_rows);
    _lists_rows = nullptr;
    _lists_row_count = 0;
    free(_entry_rows);
    _entry_rows = nullptr;
    _entry_row_count = 0;
    free(_lists_summaries);
    _lists_summaries = nullptr;
    _lists_summary_count = 0;
    free(_list_entries);
    _list_entries = nullptr;
    _list_entry_count = 0;
    free(_lists_snap);
    _lists_snap = nullptr;
    _lists_show_done = false;
    _lists_armed_id[0] = '\0';
    _lists_arm_expire_tick = 0;
    _lists_armed_done = false;
    _lists_rendered_once = false;
    _lists_rendered_in_detail = false;
    jot_backend_lists_close();
}

void Jot::updateListsHeader(const jot_lists_snapshot_t &lsnap)
{
    if (_lists_overlay == nullptr) {
        return;
    }
    if (lsnap.in_detail) {
        if (_lists_list_scroll != nullptr) {
            lv_obj_add_flag(_lists_list_scroll, LV_OBJ_FLAG_HIDDEN);
        }
        if (_lists_detail_scroll != nullptr) {
            lv_obj_clear_flag(_lists_detail_scroll, LV_OBJ_FLAG_HIDDEN);
        }
        if (_lists_title_label != nullptr) {
            lv_label_set_text(_lists_title_label,
                              lsnap.active_list.name[0] ? lsnap.active_list.name : "List");
        }
        if (_lists_subtitle_label != nullptr) {
            char sub[64];
            if (lsnap.pending_patch_count > 0) {
                snprintf(sub, sizeof(sub), "Syncing (%u)...",
                         static_cast<unsigned>(lsnap.pending_patch_count));
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_AMBER), LV_PART_MAIN);
            } else if (lsnap.loading_detail && !lsnap.detail_loaded_once) {
                strlcpy(sub, "Loading items...", sizeof(sub));
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            } else if (lsnap.loading_detail) {
                strlcpy(sub, "Refreshing...", sizeof(sub));
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            } else {
                const int open_c = lsnap.active_list.open_count;
                const int done_c = lsnap.active_list.done_count;
                if (open_c == 0 && done_c == 0) {
                    strlcpy(sub, "Empty list", sizeof(sub));
                } else if (open_c == 0) {
                    snprintf(sub, sizeof(sub), "All done (%d checked)", done_c);
                } else if (done_c > 0) {
                    snprintf(sub, sizeof(sub), "%d open, %d done", open_c, done_c);
                } else {
                    snprintf(sub, sizeof(sub), "%d open", open_c);
                }
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            }
            lv_label_set_text(_lists_subtitle_label, sub);
        }
    } else {
        if (_lists_detail_scroll != nullptr) {
            lv_obj_add_flag(_lists_detail_scroll, LV_OBJ_FLAG_HIDDEN);
        }
        if (_lists_list_scroll != nullptr) {
            lv_obj_clear_flag(_lists_list_scroll, LV_OBJ_FLAG_HIDDEN);
        }
        if (_lists_title_label != nullptr) {
            lv_label_set_text(_lists_title_label, "Lists");
        }
        if (_lists_subtitle_label != nullptr) {
            char sub[64];
            if (lsnap.pending_patch_count > 0) {
                snprintf(sub, sizeof(sub), "Syncing (%u)...",
                         static_cast<unsigned>(lsnap.pending_patch_count));
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_AMBER), LV_PART_MAIN);
            } else if (lsnap.loading_lists && !lsnap.lists_loaded_once) {
                strlcpy(sub, "Loading lists...", sizeof(sub));
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            } else if (lsnap.loading_lists) {
                strlcpy(sub, "Refreshing...", sizeof(sub));
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            } else if (lsnap.lists_error_msg[0] && lsnap.list_count == 0) {
                strlcpy(sub, "Unable to load lists", sizeof(sub));
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_ERR), LV_PART_MAIN);
            } else {
                int total_open = 0;
                if (_lists_summaries != nullptr) {
                    for (size_t i = 0; i < _lists_summary_count; ++i) {
                        total_open += _lists_summaries[i].open_count;
                    }
                }
                snprintf(sub, sizeof(sub), "%u list%s",
                         static_cast<unsigned>(lsnap.list_count),
                         lsnap.list_count == 1 ? "" : "s");
                if (total_open > 0) {
                    char tail[24];
                    snprintf(tail, sizeof(tail), ", %d open", total_open);
                    strlcat(sub, tail, sizeof(sub));
                }
                lv_obj_set_style_text_color(_lists_subtitle_label, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            }
            lv_label_set_text(_lists_subtitle_label, sub);
        }
    }
}

void Jot::clearListsSummaryRows(void)
{
    if (_lists_rows != nullptr) {
        for (size_t i = 0; i < _lists_row_count; ++i) {
            if (_lists_rows[i].row != nullptr) {
                lv_obj_delete(_lists_rows[i].row);
                _lists_rows[i].row = nullptr;
            }
        }
    }
    _lists_row_count = 0;
}

Jot::ListsRenderedRow Jot::createListsSummaryRow(const jot_list_summary_t &s)
{
    ListsRenderedRow item = {};
    strlcpy(item.id, s.id, sizeof(item.id));
    item.hash = hash_list_summary(s);
    item.y = -1;

    lv_obj_t *row = lv_obj_create(_lists_list_scroll);
    lv_obj_remove_style_all(row);
    lv_obj_add_style(row, &s_lists_row_style, LV_PART_MAIN);
    lv_obj_set_size(row, 456, 64);
    clear_obj_scroll_focus_flags(row);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, lists_select_cb, LV_EVENT_CLICKED, this);
    item.row = row;

    /* Icon badge (avoids missing emoji glyphs in Montserrat) */
    lv_obj_t *badge = lv_obj_create(row);
    lv_obj_remove_style_all(badge);
    lv_obj_add_style(badge,
                     s.family_default ? &s_lists_badge_family_style : &s_lists_badge_style,
                     LV_PART_MAIN);
    lv_obj_set_size(badge, 36, 36);
    lv_obj_set_pos(badge, 12, 14);
    clear_obj_scroll_focus_flags(badge);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *icon_lbl = lv_label_create(badge);
    lv_label_set_text(icon_lbl, s.family_default ? LV_SYMBOL_HOME : LV_SYMBOL_LIST);
    lv_obj_set_style_text_font(icon_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(icon_lbl,
                                lv_color_hex(s.family_default ? COL_CYAN : COL_MUTED),
                                LV_PART_MAIN);
    lv_obj_center(icon_lbl);
    clear_obj_scroll_focus_flags(icon_lbl);
    lv_obj_clear_flag(icon_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* List name */
    lv_obj_t *name_lbl = lv_label_create(row);
    lv_label_set_text(name_lbl, s.name[0] ? s.name : "(untitled)");
    lv_obj_set_width(name_lbl, 294);
    lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(name_lbl, text_font_20(), LV_PART_MAIN);
    lv_obj_set_style_text_color(name_lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(name_lbl, 58, 9);
    clear_obj_scroll_focus_flags(name_lbl);
    lv_obj_clear_flag(name_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* Subtitle: counts + optional Family tag */
    char meta[64];
    if (s.open_count == 0 && s.done_count == 0) {
        strlcpy(meta, "Empty", sizeof(meta));
    } else if (s.open_count == 0) {
        snprintf(meta, sizeof(meta), "All done, %d checked", s.done_count);
    } else if (s.done_count > 0) {
        snprintf(meta, sizeof(meta), "%d open, %d done", s.open_count, s.done_count);
    } else {
        snprintf(meta, sizeof(meta), "%d open", s.open_count);
    }
    if (s.family_default) {
        strlcat(meta, "  -  Family", sizeof(meta));
    }
    lv_obj_t *meta_lbl = lv_label_create(row);
    lv_label_set_text(meta_lbl, meta);
    lv_obj_set_width(meta_lbl, 294);
    lv_label_set_long_mode(meta_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(meta_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(meta_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(meta_lbl, 58, 37);
    clear_obj_scroll_focus_flags(meta_lbl);
    lv_obj_clear_flag(meta_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* Open count pill */
    lv_obj_t *pill = lv_obj_create(row);
    lv_obj_remove_style_all(pill);
    lv_obj_add_style(pill,
                     s.open_count > 0 ? &s_lists_count_open_style : &s_lists_count_done_style,
                     LV_PART_MAIN);
    lv_obj_set_size(pill, 52, 30);
    lv_obj_set_pos(pill, 364, 17);
    clear_obj_scroll_focus_flags(pill);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);

    char cbuf[16];
    snprintf(cbuf, sizeof(cbuf), "%d", s.open_count);
    lv_obj_t *cnt_lbl = lv_label_create(pill);
    lv_label_set_text(cnt_lbl, cbuf);
    lv_obj_set_style_text_font(cnt_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(cnt_lbl,
                                lv_color_hex(s.open_count > 0 ? COL_CYAN : COL_GREEN),
                                LV_PART_MAIN);
    lv_obj_center(cnt_lbl);
    clear_obj_scroll_focus_flags(cnt_lbl);
    lv_obj_clear_flag(cnt_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* Right chevron */
    lv_obj_t *chev = lv_label_create(row);
    lv_label_set_text(chev, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(chev, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(chev, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_set_pos(chev, 428, 24);
    clear_obj_scroll_focus_flags(chev);
    lv_obj_clear_flag(chev, LV_OBJ_FLAG_CLICKABLE);

    return item;
}

void Jot::syncListsSummaries(const jot_lists_snapshot_t &lsnap)
{
    if (_lists_list_scroll == nullptr || _lists_summaries == nullptr || _lists_rows == nullptr) {
        return;
    }

    _lists_summary_count = jot_backend_lists_get_summaries(_lists_summaries, JOT_LIST_MAX_LISTS);
    updateListsHeader(lsnap);

    if (_lists_summary_count == 0) {
        clearListsSummaryRows();
        if (_lists_status_card == nullptr) {
            _lists_status_card = lv_obj_create(_lists_list_scroll);
            lv_obj_remove_style_all(_lists_status_card);
            lv_obj_add_style(_lists_status_card, &s_lists_row_style, LV_PART_MAIN);
            lv_obj_set_size(_lists_status_card, 456, 148);
            lv_obj_set_pos(_lists_status_card, 12, 16);
            clear_obj_scroll_focus_flags(_lists_status_card);

            _lists_status_lbl = lv_label_create(_lists_status_card);
            lv_obj_set_width(_lists_status_lbl, 412);
            lv_label_set_long_mode(_lists_status_lbl, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_style_text_align(_lists_status_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
            lv_obj_set_style_text_font(_lists_status_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
            lv_obj_align(_lists_status_lbl, LV_ALIGN_CENTER, 0, -14);

            _lists_status_retry = make_btn(
                _lists_status_card, 148, 40, COL_CYAN, 0, "Retry",
                0x06101B, &lv_font_montserrat_16, lists_refresh_cb, this);
            lv_obj_align(_lists_status_retry, LV_ALIGN_BOTTOM_MID, 0, -18);
        }
        lv_obj_clear_flag(_lists_status_card, LV_OBJ_FLAG_HIDDEN);
        if (lsnap.lists_error_msg[0]) {
            lv_label_set_text(_lists_status_lbl, lsnap.lists_error_msg);
            lv_obj_set_style_text_color(_lists_status_lbl, lv_color_hex(COL_ERR), LV_PART_MAIN);
            lv_obj_clear_flag(_lists_status_retry, LV_OBJ_FLAG_HIDDEN);
        } else if (lsnap.loading_lists || !lsnap.lists_loaded_once) {
            lv_label_set_text(_lists_status_lbl, "Loading lists...");
            lv_obj_set_style_text_color(_lists_status_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_obj_add_flag(_lists_status_retry, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(_lists_status_lbl, "No lists found.");
            lv_obj_set_style_text_color(_lists_status_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_obj_add_flag(_lists_status_retry, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    if (_lists_status_card != nullptr) {
        lv_obj_add_flag(_lists_status_card, LV_OBJ_FLAG_HIDDEN);
    }

    /* ID-diff reconciliation */
    ListsRenderedRow *next_rows = static_cast<ListsRenderedRow *>(
        heap_caps_calloc(JOT_LIST_MAX_LISTS, sizeof(ListsRenderedRow),
                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    bool reused[JOT_LIST_MAX_LISTS] = {};
    if (next_rows == nullptr) {
        return;
    }
    size_t next_count = 0;

    for (size_t i = 0; i < _lists_summary_count && next_count < JOT_LIST_MAX_LISTS; ++i) {
        const jot_list_summary_t &s = _lists_summaries[i];
        const uint32_t h = hash_list_summary(s);
        int match = -1;
        for (size_t j = 0; j < _lists_row_count; ++j) {
            if (!reused[j] && strcmp(_lists_rows[j].id, s.id) == 0) {
                match = static_cast<int>(j);
                break;
            }
        }
        if (match >= 0) {
            reused[match] = true;
            if (_lists_rows[match].hash == h) {
                next_rows[next_count++] = _lists_rows[match];
            } else {
                lv_obj_delete(_lists_rows[match].row);
                next_rows[next_count++] = createListsSummaryRow(s);
            }
        } else {
            next_rows[next_count++] = createListsSummaryRow(s);
        }
    }

    for (size_t j = 0; j < _lists_row_count; ++j) {
        if (!reused[j] && _lists_rows[j].row != nullptr) {
            lv_obj_delete(_lists_rows[j].row);
        }
    }
    memcpy(_lists_rows, next_rows, next_count * sizeof(ListsRenderedRow));
    free(next_rows);
    _lists_row_count = next_count;

    /* Manual vertical layout (zero flex containers!) */
    int y = 10;
    for (size_t i = 0; i < _lists_row_count; ++i) {
        if (_lists_rows[i].y != y) {
            lv_obj_set_pos(_lists_rows[i].row, 12, y);
            _lists_rows[i].y = static_cast<int16_t>(y);
        }
        y += 64 + 8;
    }
}

void Jot::clearListEntryRows(void)
{
    if (_entry_rows != nullptr) {
        for (size_t i = 0; i < _entry_row_count; ++i) {
            if (_entry_rows[i].row != nullptr) {
                lv_obj_delete(_entry_rows[i].row);
                _entry_rows[i].row = nullptr;
            }
        }
    }
    _entry_row_count = 0;
}

Jot::EntryRenderedRow Jot::createListEntryRow(const jot_list_entry_t &e)
{
    EntryRenderedRow item = {};
    strlcpy(item.id, e.id, sizeof(item.id));
    item.hash = hash_list_entry(e);
    item.done = e.done;
    item.y = -1;

    const lv_font_t *text_font = text_font_20();
    const lv_font_t *detail_font = &lv_font_montserrat_12;
    const int row_w = 456;
    const int text_x = 56;
    const int text_w = row_w - text_x - 14;
    const int pad_y = 12;

    const char *label_txt = e.text[0] ? e.text : "(empty)";
    lv_point_t text_sz = {};
    lv_text_get_size(&text_sz, label_txt, text_font, 0, 2, text_w, LV_TEXT_FLAG_NONE);

    int detail_h = 0;
    if (e.detail[0]) {
        lv_point_t det_sz = {};
        lv_text_get_size(&det_sz, e.detail, detail_font, 0, 1, text_w, LV_TEXT_FLAG_NONE);
        detail_h = det_sz.y + 4;
    }

    int row_h = pad_y + text_sz.y + detail_h + pad_y;
    if (row_h < 56) {
        row_h = 56;
    }
    item.h = static_cast<int16_t>(row_h);

    lv_obj_t *row = lv_obj_create(_lists_detail_scroll);
    lv_obj_remove_style_all(row);
    lv_obj_add_style(row, e.done ? &s_lists_row_done_style : &s_lists_row_style, LV_PART_MAIN);
    lv_obj_set_size(row, row_w, row_h);
    clear_obj_scroll_focus_flags(row);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, lists_entry_tap_cb, LV_EVENT_SHORT_CLICKED, this);
    item.row = row;

    /* Large tactile visual checkbox (30x30 centered inside generous 56x>=56 row tap area) */
    lv_obj_t *chk = lv_obj_create(row);
    lv_obj_remove_style_all(chk);
    lv_obj_add_style(chk, e.done ? &s_lists_chk_done_style : &s_lists_chk_open_style, LV_PART_MAIN);
    if (e.patch_pending) {
        lv_obj_add_style(chk, &s_lists_chk_pending_style, LV_PART_MAIN);
    }
    lv_obj_set_size(chk, 30, 30);
    lv_obj_set_pos(chk, 13, (row_h - 30) / 2);
    clear_obj_scroll_focus_flags(chk);
    lv_obj_clear_flag(chk, LV_OBJ_FLAG_CLICKABLE);
    item.chk = chk;

    if (e.done) {
        lv_obj_t *ok = lv_label_create(chk);
        lv_label_set_text(ok, LV_SYMBOL_OK);
        lv_obj_set_style_text_font(ok, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(ok, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_center(ok);
        clear_obj_scroll_focus_flags(ok);
        lv_obj_clear_flag(ok, LV_OBJ_FLAG_CLICKABLE);
    }

    /* Vertically center single-line text neatly */
    const int content_h = text_sz.y + detail_h;
    const int text_y = (row_h - content_h) / 2;

    lv_obj_t *txt = lv_label_create(row);
    lv_label_set_text(txt, label_txt);
    lv_obj_set_width(txt, text_w);
    lv_label_set_long_mode(txt, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(txt, text_font, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(txt, 2, LV_PART_MAIN);
    lv_obj_set_style_text_color(txt, lv_color_hex(e.done ? COL_DIM : COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_decor(
        txt, e.done ? LV_TEXT_DECOR_STRIKETHROUGH : LV_TEXT_DECOR_NONE, LV_PART_MAIN);
    lv_obj_set_pos(txt, text_x, text_y);
    clear_obj_scroll_focus_flags(txt);
    lv_obj_clear_flag(txt, LV_OBJ_FLAG_CLICKABLE);

    if (e.detail[0]) {
        lv_obj_t *det = lv_label_create(row);
        lv_label_set_text(det, e.detail);
        lv_obj_set_width(det, text_w);
        lv_label_set_long_mode(det, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(det, detail_font, LV_PART_MAIN);
        lv_obj_set_style_text_line_space(det, 1, LV_PART_MAIN);
        lv_obj_set_style_text_color(det, lv_color_hex(e.done ? 0x4E5969 : COL_MUTED), LV_PART_MAIN);
        lv_obj_set_pos(det, text_x, text_y + text_sz.y + 4);
        clear_obj_scroll_focus_flags(det);
        lv_obj_clear_flag(det, LV_OBJ_FLAG_CLICKABLE);
    }

    return item;
}

void Jot::syncListEntries(const jot_lists_snapshot_t &lsnap)
{
    if (_lists_detail_scroll == nullptr || _list_entries == nullptr || _entry_rows == nullptr) {
        return;
    }

    _list_entry_count = jot_backend_lists_get_entries(_list_entries, JOT_LIST_MAX_ENTRIES);
    updateListsHeader(lsnap);

    if (_list_entry_count == 0) {
        disarmListEntry();
        clearListEntryRows();
        if (_lists_detail_err_card != nullptr) {
            lv_obj_add_flag(_lists_detail_err_card, LV_OBJ_FLAG_HIDDEN);
        }
        if (_lists_all_done_card != nullptr) {
            lv_obj_add_flag(_lists_all_done_card, LV_OBJ_FLAG_HIDDEN);
        }
        if (_lists_done_toggle_btn != nullptr) {
            lv_obj_add_flag(_lists_done_toggle_btn, LV_OBJ_FLAG_HIDDEN);
        }
        if (_lists_detail_status_card == nullptr) {
            _lists_detail_status_card = lv_obj_create(_lists_detail_scroll);
            lv_obj_remove_style_all(_lists_detail_status_card);
            lv_obj_add_style(_lists_detail_status_card, &s_lists_row_style, LV_PART_MAIN);
            lv_obj_set_size(_lists_detail_status_card, 456, 148);
            lv_obj_set_pos(_lists_detail_status_card, 12, 16);
            clear_obj_scroll_focus_flags(_lists_detail_status_card);

            _lists_detail_status_lbl = lv_label_create(_lists_detail_status_card);
            lv_obj_set_width(_lists_detail_status_lbl, 412);
            lv_label_set_long_mode(_lists_detail_status_lbl, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_style_text_align(_lists_detail_status_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
            lv_obj_set_style_text_font(_lists_detail_status_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
            lv_obj_align(_lists_detail_status_lbl, LV_ALIGN_CENTER, 0, -14);

            _lists_detail_status_retry = make_btn(
                _lists_detail_status_card, 148, 40, COL_CYAN, 0, "Retry",
                0x06101B, &lv_font_montserrat_16, lists_refresh_cb, this);
            lv_obj_align(_lists_detail_status_retry, LV_ALIGN_BOTTOM_MID, 0, -18);
        }
        lv_obj_clear_flag(_lists_detail_status_card, LV_OBJ_FLAG_HIDDEN);
        if (lsnap.detail_error_msg[0]) {
            lv_label_set_text(_lists_detail_status_lbl, lsnap.detail_error_msg);
            lv_obj_set_style_text_color(_lists_detail_status_lbl, lv_color_hex(COL_ERR), LV_PART_MAIN);
            lv_obj_clear_flag(_lists_detail_status_retry, LV_OBJ_FLAG_HIDDEN);
        } else if (lsnap.loading_detail || !lsnap.detail_loaded_once) {
            lv_label_set_text(_lists_detail_status_lbl, "Loading items...");
            lv_obj_set_style_text_color(_lists_detail_status_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_obj_add_flag(_lists_detail_status_retry, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(_lists_detail_status_lbl, "This list is empty.");
            lv_obj_set_style_text_color(_lists_detail_status_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_obj_add_flag(_lists_detail_status_retry, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    if (_lists_detail_status_card != nullptr) {
        lv_obj_add_flag(_lists_detail_status_card, LV_OBJ_FLAG_HIDDEN);
    }

    size_t open_count = 0;
    size_t done_count = 0;
    for (size_t i = 0; i < _list_entry_count; ++i) {
        if (_list_entries[i].done) {
            done_count++;
        } else {
            open_count++;
        }
    }

    /* ID-diff reconciliation: only render unchecked entries + checked entries when expanded */
    EntryRenderedRow *next_rows = static_cast<EntryRenderedRow *>(
        heap_caps_calloc(JOT_LIST_MAX_ENTRIES, sizeof(EntryRenderedRow),
                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    bool reused[JOT_LIST_MAX_ENTRIES] = {};
    if (next_rows == nullptr) {
        return;
    }
    size_t next_count = 0;

    auto reconcile_entry = [&](const jot_list_entry_t &e) {
        if (next_count >= JOT_LIST_MAX_ENTRIES) {
            return;
        }
        const uint32_t h = hash_list_entry(e);
        int match = -1;
        for (size_t j = 0; j < _entry_row_count; ++j) {
            if (!reused[j] && strcmp(_entry_rows[j].id, e.id) == 0) {
                match = static_cast<int>(j);
                break;
            }
        }
        if (match >= 0) {
            reused[match] = true;
            if (_entry_rows[match].hash == h) {
                next_rows[next_count++] = _entry_rows[match];
            } else {
                lv_obj_delete(_entry_rows[match].row);
                next_rows[next_count++] = createListEntryRow(e);
            }
        } else {
            next_rows[next_count++] = createListEntryRow(e);
        }
    };

    for (size_t i = 0; i < _list_entry_count; ++i) {
        if (!_list_entries[i].done) {
            reconcile_entry(_list_entries[i]);
        }
    }
    if (_lists_show_done) {
        for (size_t i = 0; i < _list_entry_count; ++i) {
            if (_list_entries[i].done) {
                reconcile_entry(_list_entries[i]);
            }
        }
    }

    for (size_t j = 0; j < _entry_row_count; ++j) {
        if (!reused[j] && _entry_rows[j].row != nullptr) {
            lv_obj_delete(_entry_rows[j].row);
        }
    }
    memcpy(_entry_rows, next_rows, next_count * sizeof(EntryRenderedRow));
    free(next_rows);
    _entry_row_count = next_count;

    /* Manual vertical layout (zero flex containers!) */
    int y = 10;

    if (lsnap.detail_error_msg[0]) {
        if (_lists_detail_err_card == nullptr) {
            _lists_detail_err_card = lv_obj_create(_lists_detail_scroll);
            lv_obj_remove_style_all(_lists_detail_err_card);
            lv_obj_set_size(_lists_detail_err_card, 456, 36);
            lv_obj_set_style_radius(_lists_detail_err_card, 8, LV_PART_MAIN);
            lv_obj_set_style_bg_color(_lists_detail_err_card, lv_color_hex(0x2B1A1D), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(_lists_detail_err_card, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(_lists_detail_err_card, 1, LV_PART_MAIN);
            lv_obj_set_style_border_color(_lists_detail_err_card, lv_color_hex(COL_ERR), LV_PART_MAIN);
            clear_obj_scroll_focus_flags(_lists_detail_err_card);

            _lists_detail_err_lbl = lv_label_create(_lists_detail_err_card);
            lv_obj_set_width(_lists_detail_err_lbl, 432);
            lv_label_set_long_mode(_lists_detail_err_lbl, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_font(_lists_detail_err_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_style_text_color(_lists_detail_err_lbl, lv_color_hex(COL_ERR), LV_PART_MAIN);
            lv_obj_center(_lists_detail_err_lbl);
            clear_obj_scroll_focus_flags(_lists_detail_err_lbl);
        }
        lv_label_set_text(_lists_detail_err_lbl, lsnap.detail_error_msg);
        lv_obj_set_pos(_lists_detail_err_card, 12, y);
        lv_obj_clear_flag(_lists_detail_err_card, LV_OBJ_FLAG_HIDDEN);
        y += 36 + 8;
    } else if (_lists_detail_err_card != nullptr) {
        lv_obj_add_flag(_lists_detail_err_card, LV_OBJ_FLAG_HIDDEN);
    }

    for (size_t i = 0; i < _entry_row_count; ++i) {
        if (_entry_rows[i].done) {
            continue;
        }
        if (_entry_rows[i].y != y) {
            lv_obj_set_pos(_entry_rows[i].row, 12, y);
            _entry_rows[i].y = static_cast<int16_t>(y);
        }
        y += _entry_rows[i].h + 6;
    }

    if (open_count == 0 && done_count > 0) {
        if (_lists_all_done_card == nullptr) {
            _lists_all_done_card = lv_obj_create(_lists_detail_scroll);
            lv_obj_remove_style_all(_lists_all_done_card);
            lv_obj_add_style(_lists_all_done_card, &s_lists_count_done_style, LV_PART_MAIN);
            lv_obj_set_size(_lists_all_done_card, 456, 52);
            clear_obj_scroll_focus_flags(_lists_all_done_card);

            lv_obj_t *ad_lbl = lv_label_create(_lists_all_done_card);
            lv_label_set_text(ad_lbl, LV_SYMBOL_OK "  All done!");
            lv_obj_set_style_text_font(ad_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
            lv_obj_set_style_text_color(ad_lbl, lv_color_hex(COL_GREEN), LV_PART_MAIN);
            lv_obj_center(ad_lbl);
            clear_obj_scroll_focus_flags(ad_lbl);
        }
        lv_obj_set_pos(_lists_all_done_card, 12, y);
        lv_obj_clear_flag(_lists_all_done_card, LV_OBJ_FLAG_HIDDEN);
        y += 52 + 10;
    } else if (_lists_all_done_card != nullptr) {
        lv_obj_add_flag(_lists_all_done_card, LV_OBJ_FLAG_HIDDEN);
    }

    if (done_count > 0) {
        if (_lists_done_toggle_btn == nullptr) {
            _lists_done_toggle_btn = lv_obj_create(_lists_detail_scroll);
            lv_obj_remove_style_all(_lists_done_toggle_btn);
            lv_obj_add_style(_lists_done_toggle_btn, &s_lists_done_hdr_style, LV_PART_MAIN);
            lv_obj_set_size(_lists_done_toggle_btn, 456, 44);
            clear_obj_scroll_focus_flags(_lists_done_toggle_btn);
            lv_obj_add_flag(_lists_done_toggle_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(_lists_done_toggle_btn, lists_done_toggle_cb, LV_EVENT_CLICKED, this);

            _lists_done_toggle_lbl = lv_label_create(_lists_done_toggle_btn);
            lv_obj_set_style_text_font(_lists_done_toggle_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(_lists_done_toggle_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_obj_align(_lists_done_toggle_lbl, LV_ALIGN_LEFT_MID, 14, 0);
            clear_obj_scroll_focus_flags(_lists_done_toggle_lbl);
            lv_obj_clear_flag(_lists_done_toggle_lbl, LV_OBJ_FLAG_CLICKABLE);
        }
        char dtxt[48];
        snprintf(dtxt, sizeof(dtxt), "%s   Done (%u)",
                 _lists_show_done ? LV_SYMBOL_DOWN : LV_SYMBOL_RIGHT,
                 static_cast<unsigned>(done_count));
        lv_label_set_text(_lists_done_toggle_lbl, dtxt);
        lv_obj_set_pos(_lists_done_toggle_btn, 12, y);
        lv_obj_clear_flag(_lists_done_toggle_btn, LV_OBJ_FLAG_HIDDEN);
        y += 44 + 8;

        if (_lists_show_done) {
            for (size_t i = 0; i < _entry_row_count; ++i) {
                if (!_entry_rows[i].done) {
                    continue;
                }
                if (_entry_rows[i].y != y) {
                    lv_obj_set_pos(_entry_rows[i].row, 12, y);
                    _entry_rows[i].y = static_cast<int16_t>(y);
                }
                y += _entry_rows[i].h + 6;
            }
        }
    } else if (_lists_done_toggle_btn != nullptr) {
        lv_obj_add_flag(_lists_done_toggle_btn, LV_OBJ_FLAG_HIDDEN);
    }

    /* Keep armed state consistent if rows moved, updated, or were removed during sync */
    if (_lists_armed_id[0] != '\0') {
        bool armed_valid = false;
        for (size_t i = 0; i < _entry_row_count; ++i) {
            if (strcmp(_entry_rows[i].id, _lists_armed_id) != 0) {
                continue;
            }
            bool pending = false;
            bool cur_done = _entry_rows[i].done;
            for (size_t ei = 0; ei < _list_entry_count; ++ei) {
                if (strcmp(_list_entries[ei].id, _lists_armed_id) == 0) {
                    pending = _list_entries[ei].patch_pending;
                    cur_done = _list_entries[ei].done;
                    break;
                }
            }
            if (!pending && cur_done == _lists_armed_done) {
                armed_valid = true;
                if (!_entry_rows[i].armed) {
                    lv_obj_add_style(_entry_rows[i].row, &s_lists_row_armed_style, LV_PART_MAIN);
                    if (_entry_rows[i].chk != nullptr) {
                        lv_obj_add_style(_entry_rows[i].chk, &s_lists_chk_armed_style, LV_PART_MAIN);
                    }
                    _entry_rows[i].armed = true;
                }
                positionListArmHint(_entry_rows[i]);
            }
            break;
        }
        if (!armed_valid) {
            disarmListEntry();
        }
    }
}

void Jot::positionListArmHint(const EntryRenderedRow &item)
{
    if (_lists_arm_hint == nullptr || item.row == nullptr || item.y < 0) {
        return;
    }
    const int hint_w = 128;
    const int hint_h = 26;
    const int hint_x = 12 + 456 - 10 - hint_w;
    const int hint_y = item.y + (item.h - hint_h) / 2;
    lv_obj_set_pos(_lists_arm_hint, hint_x, hint_y);
    lv_obj_move_foreground(_lists_arm_hint);
}

void Jot::armListEntry(size_t row_idx, bool done)
{
    if (_entry_rows == nullptr || row_idx >= _entry_row_count) {
        return;
    }
    EntryRenderedRow &item = _entry_rows[row_idx];
    if (item.row == nullptr || !item.id[0]) {
        return;
    }
    if (_lists_armed_id[0] != '\0' && strcmp(_lists_armed_id, item.id) != 0) {
        disarmListEntry();
    }
    strlcpy(_lists_armed_id, item.id, sizeof(_lists_armed_id));
    _lists_armed_done = done;
    _lists_arm_expire_tick = lv_tick_get() + LIST_ARM_TIMEOUT_MS;

    if (!item.armed) {
        lv_obj_add_style(item.row, &s_lists_row_armed_style, LV_PART_MAIN);
        if (item.chk != nullptr) {
            lv_obj_add_style(item.chk, &s_lists_chk_armed_style, LV_PART_MAIN);
        }
        item.armed = true;
    }
    if (_lists_arm_hint_lbl != nullptr) {
        lv_label_set_text(_lists_arm_hint_lbl, done ? "Tap again: Undo" : "Tap again: Done");
    }
    if (_lists_arm_hint != nullptr) {
        positionListArmHint(item);
        lv_obj_clear_flag(_lists_arm_hint, LV_OBJ_FLAG_HIDDEN);
    }
}

void Jot::disarmListEntry(void)
{
    if (_lists_armed_id[0] != '\0' && _entry_rows != nullptr) {
        for (size_t i = 0; i < _entry_row_count; ++i) {
            if (_entry_rows[i].armed) {
                if (_entry_rows[i].row != nullptr) {
                    lv_obj_remove_style(_entry_rows[i].row, &s_lists_row_armed_style, LV_PART_MAIN);
                }
                if (_entry_rows[i].chk != nullptr) {
                    lv_obj_remove_style(_entry_rows[i].chk, &s_lists_chk_armed_style, LV_PART_MAIN);
                }
                _entry_rows[i].armed = false;
            }
        }
    }
    _lists_armed_id[0] = '\0';
    _lists_arm_expire_tick = 0;
    _lists_armed_done = false;
    if (_lists_arm_hint != nullptr) {
        lv_obj_add_flag(_lists_arm_hint, LV_OBJ_FLAG_HIDDEN);
    }
}

void Jot::lists_btn_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    if (self->_snap != nullptr && self->_snap->state == JOT_STATE_RECORDING) {
        return;
    }
    self->showListsView();
}

void Jot::lists_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->back();
    }
}

void Jot::lists_refresh_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_lists_snap == nullptr) {
        return;
    }
    self->disarmListEntry();
    if (self->_lists_snap->in_detail) {
        jot_backend_lists_refresh_detail();
    } else {
        jot_backend_lists_refresh();
    }
}

void Jot::lists_select_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (self == nullptr || self->_lists_rows == nullptr || self->_lists_snap == nullptr) {
        return;
    }
    for (size_t i = 0; i < self->_lists_row_count; ++i) {
        if (self->_lists_rows[i].row == target && self->_lists_rows[i].id[0]) {
            self->disarmListEntry();
            self->_lists_show_done = false;
            if (self->_lists_detail_scroll != nullptr) {
                lv_obj_scroll_to_y(self->_lists_detail_scroll, 0, LV_ANIM_OFF);
            }
            jot_backend_lists_open_detail(self->_lists_rows[i].id);
            self->_lists_rendered_once = false;
            self->_lists_last_snap_tick = 0;
            return;
        }
    }
}

void Jot::lists_done_toggle_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self == nullptr || self->_lists_snap == nullptr) {
        return;
    }
    self->disarmListEntry();
    self->_lists_show_done = !self->_lists_show_done;
    self->_lists_rendered_once = false;
    self->_lists_last_snap_tick = 0;
}

void Jot::lists_detail_scroll_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    if (self != nullptr && self->_lists_armed_id[0] != '\0') {
        self->disarmListEntry();
    }
}

void Jot::lists_entry_tap_cb(lv_event_t *e)
{
    auto *self = static_cast<Jot *>(lv_event_get_user_data(e));
    lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (self == nullptr || self->_entry_rows == nullptr || self->_list_entries == nullptr ||
            self->_lists_snap == nullptr) {
        return;
    }
    /* Ignore if active input device is scrolling. */
    lv_indev_t *indev = lv_indev_active();
    if (indev != nullptr && lv_indev_get_scroll_obj(indev) != nullptr) {
        return;
    }
    for (size_t i = 0; i < self->_entry_row_count; ++i) {
        if (self->_entry_rows[i].row == target && self->_entry_rows[i].id[0]) {
            for (size_t ei = 0; ei < self->_list_entry_count; ++ei) {
                if (strcmp(self->_list_entries[ei].id, self->_entry_rows[i].id) == 0) {
                    const jot_list_entry_t &entry = self->_list_entries[ei];
                    if (entry.patch_pending) {
                        self->disarmListEntry();
                        return;
                    }
                    const uint32_t now = lv_tick_get();
                    const bool is_armed_same =
                        (self->_lists_armed_id[0] != '\0' &&
                         strcmp(self->_lists_armed_id, entry.id) == 0 &&
                         self->_lists_armed_done == entry.done &&
                         static_cast<int32_t>(now - self->_lists_arm_expire_tick) < 0);
                    if (!is_armed_same) {
                        self->armListEntry(i, entry.done);
                        return;
                    }
                    const bool next_done = !entry.done;
                    char entry_id[JOT_ID_MAX];
                    strlcpy(entry_id, entry.id, sizeof(entry_id));
                    self->disarmListEntry();
                    jot_backend_lists_set_entry_done(entry_id, next_done);
                    /* Defer LVGL row reconciliation to timer_cb (never delete clicked obj in-handler). */
                    self->_lists_last_snap_tick = 0;
                    self->_lists_rendered_once = false;
                    return;
                }
            }
            return;
        }
    }
}

} // namespace esp_brookesia::apps

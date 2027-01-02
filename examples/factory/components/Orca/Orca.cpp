/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Orca.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app_fonts.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "jot_ts_bridge.h"
#include "orca_notify.h"
#include "system_status.hpp"

LV_IMG_DECLARE(img_app_orca);

extern "C" bool orca_sys_get_power(bool *out_charging, int *out_battery_pct, bool *out_battery_valid)
{
    if (out_charging) {
        *out_charging = false;
    }
    if (out_battery_pct) {
        *out_battery_pct = -1;
    }
    if (out_battery_valid) {
        *out_battery_valid = false;
    }
    brookesia::system_status::Snapshot sys = {};
    if (!brookesia::system_status::get_snapshot(sys)) {
        return false;
    }
    if (out_charging) {
        /* Treat 100%-charged USB standby (vbus_present == true) as external power. */
        *out_charging = sys.vbus_present || sys.charging;
    }
    if (out_battery_pct) {
        *out_battery_pct = sys.battery_percent;
    }
    if (out_battery_valid) {
        *out_battery_valid = sys.battery_valid;
    }
    return true;
}

namespace esp_brookesia::apps {

namespace {

constexpr char TAG[] = "OrcaApp";

/* Shared palette matching Jot / commit 8043847 */
constexpr uint32_t COL_BG       = 0x080C12;
constexpr uint32_t COL_SURFACE  = 0x101622;
constexpr uint32_t COL_CARD     = 0x151C28;
constexpr uint32_t COL_CARD_ALT = 0x1D283A;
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
constexpr uint32_t COL_TEAL     = 0x26A69A;

constexpr int SAFE_BOTTOM_Y     = 458;
constexpr int HDR_H             = 56;
constexpr int CARD_X            = 12;
constexpr int CARD_W            = 456;
constexpr int CARD_GAP          = 8;

bool s_styles_ready = false;
lv_style_t s_list_style;
lv_style_t s_card_style;
lv_style_t s_card_amber_style;
lv_style_t s_card_cyan_style;
lv_style_t s_card_waiting_style;
lv_style_t s_waiting_hdr_style;
lv_style_t s_opt_style;
lv_style_t s_opt_sel_style;
lv_style_t s_btn_style;
lv_style_t s_pill_amber_style;
lv_style_t s_pill_teal_style;

void init_opaque_style(lv_style_t *st, uint32_t bg, int radius, int border_w, uint32_t border_col)
{
    lv_style_init(st);
    lv_style_set_bg_color(st, lv_color_hex(bg));
    lv_style_set_bg_opa(st, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(st, LV_GRAD_DIR_NONE);
    lv_style_set_border_width(st, border_w);
    if (border_w > 0) {
        lv_style_set_border_color(st, lv_color_hex(border_col));
    }
    lv_style_set_shadow_width(st, 0);
    lv_style_set_outline_width(st, 0);
    lv_style_set_radius(st, radius);
    lv_style_set_pad_all(st, 0);
}

void ensure_styles()
{
    if (s_styles_ready) {
        return;
    }
    s_styles_ready = true;
    init_opaque_style(&s_list_style, COL_BG, 0, 0, 0);
    init_opaque_style(&s_card_style, COL_CARD, 8, 0, 0);
    init_opaque_style(&s_card_amber_style, COL_CARD, 8, 2, COL_AMBER);
    init_opaque_style(&s_card_cyan_style, COL_CARD, 8, 2, COL_CYAN);
    init_opaque_style(&s_card_waiting_style, COL_CARD, 8, 1, 0x214845);
    init_opaque_style(&s_waiting_hdr_style, 0x101C20, 8, 1, 0x214845);
    init_opaque_style(&s_opt_style, 0x16324A, 8, 1, COL_BORDER);
    init_opaque_style(&s_opt_sel_style, 0x1A4E6E, 8, 2, COL_CYAN);
    init_opaque_style(&s_btn_style, COL_BTN, 8, 1, COL_BORDER);
    init_opaque_style(&s_pill_amber_style, 0x342815, 8, 0, 0);
    init_opaque_style(&s_pill_teal_style, 0x143330, 8, 0, 0);
}

struct InFlightVisual {
    const char *label;
    uint32_t color;
    lv_style_t *card_style;
};

InFlightVisual inflight_visual(const orca_in_flight_item_t &it)
{
    if (strcmp(it.state, "waiting") == 0) {
        return { "WAITING", COL_TEAL, &s_card_waiting_style };
    }
    if (it.is_worker || strcmp(it.state, "working") == 0) {
        return { "WORKING", COL_AMBER, &s_card_cyan_style };
    }
    return { "IN PROGRESS", COL_CYAN, &s_card_style };
}

void clear_scroll_focus(lv_obj_t *obj)
{
    lv_obj_clear_flag(
        obj,
        static_cast<lv_obj_flag_t>(
            LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICK_FOCUSABLE | LV_OBJ_FLAG_SCROLL_ON_FOCUS));
}

const lv_font_t *text_font_20()
{
    const lv_font_t *f = app_font_text_20();
    return f != nullptr ? f : &lv_font_montserrat_20;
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
    return h;
}

void truncate_utf8_preview(const char *src, char *dst, size_t dst_size, size_t max_bytes)
{
    if (!dst || dst_size == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    const size_t slen = strlen(src);
    size_t cap = dst_size - 1;
    if (max_bytes < cap) {
        cap = max_bytes;
    }
    if (slen <= cap) {
        memcpy(dst, src, slen);
        dst[slen] = '\0';
        return;
    }
    if (cap <= 3) {
        dst[0] = '\0';
        return;
    }
    size_t cut = cap - 3;
    while (cut > 0 && (static_cast<uint8_t>(src[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    memcpy(dst, src, cut);
    memcpy(dst + cut, "...", 3);
    dst[cut + 3] = '\0';
}

void format_age_short(uint32_t secs, char *out, size_t out_size)
{
    if (secs < 60) {
        snprintf(out, out_size, "%lus", static_cast<unsigned long>(secs));
    } else if (secs < 3600) {
        snprintf(out, out_size, "%lum", static_cast<unsigned long>(secs / 60));
    } else if (secs < 86400) {
        const uint32_t h = secs / 3600;
        const uint32_t m = (secs % 3600) / 60;
        if (m > 0) {
            snprintf(out, out_size, "%luh %lum",
                     static_cast<unsigned long>(h), static_cast<unsigned long>(m));
        } else {
            snprintf(out, out_size, "%luh", static_cast<unsigned long>(h));
        }
    } else {
        snprintf(out, out_size, "%lud", static_cast<unsigned long>(secs / 86400));
    }
}

void format_timer_ms(uint32_t ms, char *out, size_t out_size)
{
    const uint32_t total_sec = ms / 1000;
    snprintf(out, out_size, "%02lu:%02lu.%lu",
             static_cast<unsigned long>(total_sec / 60),
             static_cast<unsigned long>(total_sec % 60),
             static_cast<unsigned long>((ms % 1000) / 100));
}

lv_coord_t measure_text_h(const char *text, const lv_font_t *font, lv_coord_t width, lv_coord_t line_space)
{
    if (!text || !text[0]) {
        return 0;
    }
    lv_point_t sz = {};
    lv_text_get_size(&sz, text, font, 0, line_space, width, LV_TEXT_FLAG_NONE);
    return sz.y;
}

lv_obj_t *make_btn(
    lv_obj_t *parent, int w, int h, uint32_t bg, uint32_t border,
    const char *text, uint32_t fg, const lv_font_t *font,
    lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn, border ? 1 : 0, LV_PART_MAIN);
    if (border) {
        lv_obj_set_style_border_color(btn, lv_color_hex(border), LV_PART_MAIN);
    }
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(fg), LV_PART_MAIN);
    lv_obj_center(lbl);
    return btn;
}

uint32_t hash_ask(const orca_ask_item_t &a)
{
    uint32_t h = 2166136261u;
    h = fnv1a_cstr(h, a.uid);
    h = fnv1a_cstr(h, a.question_event_id);
    h = fnv1a_cstr(h, a.host);
    h = fnv1a_cstr(h, a.bot);
    h = fnv1a_cstr(h, a.title);
    h = fnv1a_cstr(h, a.gist);
    h = fnv1a_bytes(h, &a.number, sizeof(a.number));
    uint8_t flags = (a.has_pending_reply ? 1 : 0) | (a.decision_count << 1);
    h = fnv1a_bytes(h, &flags, 1);
    uint32_t age_min = a.age_s / 60;
    h = fnv1a_bytes(h, &age_min, sizeof(age_min));
    return h;
}

uint32_t hash_inflight(const orca_in_flight_item_t &it)
{
    uint32_t h = 2166136261u;
    h = fnv1a_cstr(h, it.id);
    h = fnv1a_cstr(h, it.host);
    h = fnv1a_cstr(h, it.bot);
    h = fnv1a_cstr(h, it.title);
    h = fnv1a_cstr(h, it.state);
    h = fnv1a_cstr(h, it.agent);
    h = fnv1a_cstr(h, it.workspace);
    uint8_t isw = it.is_worker ? 1 : 0;
    h = fnv1a_bytes(h, &isw, 1);
    uint32_t el_min = it.elapsed_s / 60;
    h = fnv1a_bytes(h, &el_min, sizeof(el_min));
    return h;
}

void *psram_calloc(size_t n, size_t sz)
{
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = calloc(n, sz);
    }
    return p;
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
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_TEXT_LOWER, lower, controls);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_TEXT_UPPER, upper, controls);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_SPECIAL, symbols, controls);
}

} // namespace

Orca *Orca::_instance = nullptr;

Orca *Orca::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new Orca(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

Orca::Orca(bool use_status_bar, bool use_navigation_bar)
    : App("Orca", &img_app_orca, true, use_status_bar, use_navigation_bar)
{
}

Orca::~Orca()
{
    if (_instance == this) {
        _instance = nullptr;
    }
    free(_snap);
    free(_asks);
    free(_inflight);
    free(_detail);
}

bool Orca::init(void)
{
    return true;
}

bool Orca::deinit(void)
{
    return true;
}

bool Orca::run(void)
{
    if (!_snap) {
        _snap = static_cast<orca_snapshot_t *>(psram_calloc(1, sizeof(orca_snapshot_t)));
    }
    if (!_asks) {
        _asks = static_cast<orca_ask_item_t *>(psram_calloc(ORCA_MAX_NEEDS_YOU, sizeof(orca_ask_item_t)));
    }
    if (!_inflight) {
        _inflight = static_cast<orca_in_flight_item_t *>(
            psram_calloc(ORCA_MAX_IN_FLIGHT, sizeof(orca_in_flight_item_t)));
    }
    if (!_detail) {
        _detail = static_cast<orca_ask_detail_t *>(psram_calloc(1, sizeof(orca_ask_detail_t)));
    }
    if (!_snap || !_asks || !_inflight || !_detail) {
        ESP_LOGE(TAG, "PSRAM alloc failed");
        return false;
    }

    if (orca_backend_open() != ESP_OK) {
        ESP_LOGE(TAG, "orca_backend_open failed");
        return false;
    }

    _active_tab = Tab::NeedsYou;
    _rendered_once = false;
    _last_lists_rev = 0;
    _last_detail_rev = 0;
    _last_composer_rev = 0;
    _last_health_rev = 0;
    _last_notice_rev = 0;
    _last_reply_sent_rev = 0;
    _notice_hide_tick = 0;
    _has_active_ask = false;
    _waiting_expanded = false;
    _inflight_total = 0;
    _active_if_count = 0;
    _waiting_if_count = 0;
    _wait_anchor_y = 8;
    memset(_selected_mask, 0, sizeof(_selected_mask));
    memset(_wave_hist, 0, sizeof(_wave_hist));

    createUi();
    _timer_period_ms = UI_REFRESH_IDLE_MS;
    if (_timer == nullptr) {
        _timer = lv_timer_create(timer_cb, _timer_period_ms, this);
    }
    tick();
    return true;
}

bool Orca::pause(void)
{
    orca_backend_pause();
    if (_timer != nullptr) {
        lv_timer_pause(_timer);
    }
    return true;
}

bool Orca::resume(void)
{
    (void)orca_backend_resume();
    if (_timer != nullptr) {
        lv_timer_resume(_timer);
    }
    _rendered_once = false;
    return true;
}

bool Orca::back(void)
{
    if (_kb_overlay != nullptr) {
        hideKeyboard();
        return true;
    }
    if (_cfg_overlay != nullptr) {
        hideConfigSheet();
        return true;
    }
    if (_if_modal != nullptr) {
        hideInFlightDetail();
        return true;
    }
    if (_detail_overlay != nullptr) {
        if (_snap != nullptr) {
            switch (_snap->composer) {
            case ORCA_COMPOSER_RECORDING:
                orca_backend_record_cancel();
                return true;
            case ORCA_COMPOSER_TRANSCRIBING:
            case ORCA_COMPOSER_SENDING:
                orca_backend_cancel_op();
                return true;
            case ORCA_COMPOSER_REVIEW:
            case ORCA_COMPOSER_ERROR_TRANSCRIBE:
            case ORCA_COMPOSER_ERROR_SEND:
                orca_backend_discard_draft();
                return true;
            default:
                break;
            }
        }
        hideAskDetail();
        return true;
    }
    return notifyCoreClosed();
}

bool Orca::close(void)
{
    if (_timer != nullptr) {
        lv_timer_delete(_timer);
        _timer = nullptr;
    }
    orca_backend_close();
    destroyUi();
    free(_snap);
    _snap = nullptr;
    free(_asks);
    _asks = nullptr;
    free(_inflight);
    _inflight = nullptr;
    free(_detail);
    _detail = nullptr;
    return true;
}

void Orca::createUi()
{
    ensure_styles();
    if (!_fonts_acquired) {
        app_fonts_acquire();
        _fonts_acquired = true;
    }

    _root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(_root);
    lv_obj_set_size(_root, 480, 480);
    lv_obj_set_pos(_root, 0, 0);
    lv_obj_set_style_bg_color(_root, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_root, LV_OPA_COVER, LV_PART_MAIN);
    clear_scroll_focus(_root);

    /* Top Header (y = 0..56) */
    _back_btn = make_btn(_root, 72, 40, COL_BTN, COL_BORDER,
                         LV_SYMBOL_LEFT " Back", COL_TEXT, &lv_font_montserrat_14,
                         back_cb, this);
    lv_obj_set_pos(_back_btn, 10, 8);

    _tab_ny_btn = lv_button_create(_root);
    lv_obj_remove_style_all(_tab_ny_btn);
    lv_obj_set_size(_tab_ny_btn, 134, 40);
    lv_obj_set_pos(_tab_ny_btn, 88, 8);
    lv_obj_set_style_radius(_tab_ny_btn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_tab_ny_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(_tab_ny_btn, 1, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_tab_ny_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_tab_ny_btn, tab_ny_cb, LV_EVENT_CLICKED, this);
    _tab_ny_lbl = lv_label_create(_tab_ny_btn);
    lv_label_set_text(_tab_ny_lbl, "Needs You");
    lv_obj_set_style_text_font(_tab_ny_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_center(_tab_ny_lbl);

    _tab_if_btn = lv_button_create(_root);
    lv_obj_remove_style_all(_tab_if_btn);
    lv_obj_set_size(_tab_if_btn, 130, 40);
    lv_obj_set_pos(_tab_if_btn, 226, 8);
    lv_obj_set_style_radius(_tab_if_btn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_tab_if_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(_tab_if_btn, 1, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_tab_if_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_tab_if_btn, tab_if_cb, LV_EVENT_CLICKED, this);
    _tab_if_lbl = lv_label_create(_tab_if_btn);
    lv_label_set_text(_tab_if_lbl, "In-Flight");
    lv_obj_set_style_text_font(_tab_if_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_center(_tab_if_lbl);

    _link_dot = lv_obj_create(_root);
    lv_obj_remove_style_all(_link_dot);
    lv_obj_set_size(_link_dot, 10, 10);
    lv_obj_set_pos(_link_dot, 364, 23);
    lv_obj_set_style_radius(_link_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_link_dot, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_link_dot, LV_OPA_COVER, LV_PART_MAIN);

    _refresh_btn = make_btn(_root, 40, 40, COL_BTN, COL_BORDER,
                            LV_SYMBOL_REFRESH, COL_CYAN, &lv_font_montserrat_16,
                            refresh_cb, this);
    lv_obj_set_pos(_refresh_btn, 382, 8);

    _gear_btn = make_btn(_root, 40, 40, COL_BTN, COL_BORDER,
                         LV_SYMBOL_SETTINGS, COL_TEXT, &lv_font_montserrat_16,
                         gear_cb, this);
    lv_obj_set_pos(_gear_btn, 430, 8);

    /* Offline warning strip (y = 56..80, hidden unless host offline) */
    _offline_bar = lv_obj_create(_root);
    lv_obj_remove_style_all(_offline_bar);
    lv_obj_set_size(_offline_bar, 456, 24);
    lv_obj_set_pos(_offline_bar, 12, 56);
    lv_obj_add_style(_offline_bar, &s_pill_amber_style, LV_PART_MAIN);
    lv_obj_add_flag(_offline_bar, LV_OBJ_FLAG_HIDDEN);
    _offline_lbl = lv_label_create(_offline_bar);
    lv_obj_set_style_text_font(_offline_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_offline_lbl, lv_color_hex(COL_AMBER), LV_PART_MAIN);
    lv_obj_center(_offline_lbl);

    /* Setup Needed View */
    _setup_view = lv_obj_create(_root);
    lv_obj_remove_style_all(_setup_view);
    lv_obj_set_size(_setup_view, 456, 360);
    lv_obj_set_pos(_setup_view, 12, 72);
    lv_obj_add_style(_setup_view, &s_card_style, LV_PART_MAIN);
    lv_obj_add_flag(_setup_view, LV_OBJ_FLAG_HIDDEN);
    clear_scroll_focus(_setup_view);

    lv_obj_t *st_title = lv_label_create(_setup_view);
    lv_label_set_text(st_title, "Orca Bridge Setup");
    lv_obj_set_style_text_font(st_title, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(st_title, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(st_title, 20, 20);

    lv_obj_t *st_desc = lv_label_create(_setup_view);
    lv_label_set_text(st_desc,
                      "Set ORCA_BRIDGE_TOKEN via USB serial\n"
                      "(orca_token <tok>), SD card\n"
                      "(/sdcard/orca_token.txt), or keyboard.\n\n"
                      "Target: bradsmint-desktop:8448");
    lv_obj_set_width(st_desc, 416);
    lv_obj_set_style_text_font(st_desc, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(st_desc, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(st_desc, 20, 62);

    lv_obj_t *tok_btn = make_btn(_setup_view, 416, 48, COL_CYAN, 0,
                                 "Enter Bridge Token", 0x06101B, &lv_font_montserrat_18,
                                 cfg_tok_cb, this);
    lv_obj_set_pos(tok_btn, 20, 210);

    lv_obj_t *sd_btn = make_btn(_setup_view, 202, 46, COL_BTN, COL_BORDER,
                                "Import SD", COL_TEXT, &lv_font_montserrat_16,
                                cfg_sd_cb, this);
    lv_obj_set_pos(sd_btn, 20, 272);

    lv_obj_t *hlth_btn = make_btn(_setup_view, 202, 46, COL_BTN, COL_BORDER,
                                  "Check Health", COL_CYAN, &lv_font_montserrat_16,
                                  cfg_health_cb, this);
    lv_obj_set_pos(hlth_btn, 234, 272);

    /* Needs You scroll list (ZERO FLEX) */
    _ny_list = lv_obj_create(_root);
    lv_obj_remove_style_all(_ny_list);
    lv_obj_set_size(_ny_list, 480, SAFE_BOTTOM_Y - HDR_H);
    lv_obj_set_pos(_ny_list, 0, HDR_H);
    lv_obj_add_style(_ny_list, &s_list_style, LV_PART_MAIN);
    lv_obj_set_scroll_dir(_ny_list, LV_DIR_VER);

    _ny_empty = lv_obj_create(_ny_list);
    lv_obj_remove_style_all(_ny_empty);
    lv_obj_set_size(_ny_empty, 420, 180);
    lv_obj_set_pos(_ny_empty, 30, 80);
    clear_scroll_focus(_ny_empty);
    lv_obj_t *ec = lv_label_create(_ny_empty);
    lv_label_set_text(ec, LV_SYMBOL_OK "  All caught up");
    lv_obj_set_style_text_font(ec, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(ec, lv_color_hex(COL_GREEN), LV_PART_MAIN);
    lv_obj_align(ec, LV_ALIGN_TOP_MID, 0, 20);
    lv_obj_t *es = lv_label_create(_ny_empty);
    lv_label_set_text(es, "No bots waiting on you right now.");
    lv_obj_set_style_text_font(es, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(es, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_align(es, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_t *ej = make_btn(_ny_empty, 220, 44, COL_CARD_ALT, COL_BORDER,
                            "View In-Flight", COL_CYAN, &lv_font_montserrat_16,
                            tab_if_cb, this);
    lv_obj_align(ej, LV_ALIGN_TOP_MID, 0, 108);

    /* Collapsible Waiting rollout toggle row (hidden when count == 0) */
    _wait_toggle_btn = lv_button_create(_ny_list);
    lv_obj_remove_style_all(_wait_toggle_btn);
    lv_obj_add_style(_wait_toggle_btn, &s_waiting_hdr_style, LV_PART_MAIN);
    lv_obj_set_size(_wait_toggle_btn, CARD_W, 40);
    lv_obj_set_pos(_wait_toggle_btn, CARD_X, 8);
    lv_obj_add_event_cb(_wait_toggle_btn, wait_toggle_cb, LV_EVENT_CLICKED, this);
    lv_obj_add_flag(_wait_toggle_btn, LV_OBJ_FLAG_HIDDEN);
    clear_scroll_focus(_wait_toggle_btn);

    _wait_toggle_lbl = lv_label_create(_wait_toggle_btn);
    lv_label_set_text(_wait_toggle_lbl, LV_SYMBOL_RIGHT "  Waiting (0)");
    lv_obj_set_style_text_font(_wait_toggle_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_wait_toggle_lbl, lv_color_hex(COL_TEAL), LV_PART_MAIN);
    lv_obj_align(_wait_toggle_lbl, LV_ALIGN_LEFT_MID, 14, 0);

    _wait_toggle_hint = lv_label_create(_wait_toggle_btn);
    lv_label_set_text(_wait_toggle_hint, "Show");
    lv_obj_set_style_text_font(_wait_toggle_hint, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_wait_toggle_hint, lv_color_hex(COL_DIM), LV_PART_MAIN);
    lv_obj_align(_wait_toggle_hint, LV_ALIGN_RIGHT_MID, -14, 0);

    _ny_bottom_pad = lv_obj_create(_ny_list);
    lv_obj_remove_style_all(_ny_bottom_pad);
    lv_obj_set_size(_ny_bottom_pad, 10, 12);
    lv_obj_set_pos(_ny_bottom_pad, 0, 8);
    lv_obj_add_flag(_ny_bottom_pad, LV_OBJ_FLAG_HIDDEN);
    clear_scroll_focus(_ny_bottom_pad);

    /* In-Flight scroll list (ZERO FLEX) */
    _if_list = lv_obj_create(_root);
    lv_obj_remove_style_all(_if_list);
    lv_obj_set_size(_if_list, 480, SAFE_BOTTOM_Y - HDR_H);
    lv_obj_set_pos(_if_list, 0, HDR_H);
    lv_obj_add_style(_if_list, &s_list_style, LV_PART_MAIN);
    lv_obj_set_scroll_dir(_if_list, LV_DIR_VER);
    lv_obj_add_flag(_if_list, LV_OBJ_FLAG_HIDDEN);

    _if_empty = lv_obj_create(_if_list);
    lv_obj_remove_style_all(_if_empty);
    lv_obj_set_size(_if_empty, 420, 120);
    lv_obj_set_pos(_if_empty, 30, 100);
    clear_scroll_focus(_if_empty);
    lv_obj_t *ie = lv_label_create(_if_empty);
    lv_label_set_text(ie, "No active workers or tasks.");
    lv_obj_set_style_text_font(ie, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(ie, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_center(ie);

    /* Floating toast notice */
    _notice_bar = lv_obj_create(_root);
    lv_obj_remove_style_all(_notice_bar);
    lv_obj_set_size(_notice_bar, 420, 36);
    lv_obj_set_pos(_notice_bar, 30, 62);
    lv_obj_set_style_radius(_notice_bar, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_notice_bar, lv_color_hex(0x16324A), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_notice_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(_notice_bar, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(_notice_bar, lv_color_hex(COL_CYAN), LV_PART_MAIN);
    lv_obj_add_flag(_notice_bar, LV_OBJ_FLAG_HIDDEN);
    _notice_lbl = lv_label_create(_notice_bar);
    lv_label_set_long_mode(_notice_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(_notice_lbl, 392);
    lv_obj_set_style_text_align(_notice_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_notice_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_notice_lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_center(_notice_lbl);
}

void Orca::destroyUi()
{
    if (_root != nullptr) {
        lv_obj_delete(_root);
        _root = nullptr;
    }
    _back_btn = nullptr;
    _tab_ny_btn = nullptr;
    _tab_ny_lbl = nullptr;
    _tab_if_btn = nullptr;
    _tab_if_lbl = nullptr;
    _link_dot = nullptr;
    _refresh_btn = nullptr;
    _gear_btn = nullptr;
    _notice_bar = nullptr;
    _notice_lbl = nullptr;
    _offline_bar = nullptr;
    _offline_lbl = nullptr;
    _setup_view = nullptr;
    _ny_list = nullptr;
    _ny_empty = nullptr;
    _wait_toggle_btn = nullptr;
    _wait_toggle_lbl = nullptr;
    _wait_toggle_hint = nullptr;
    _ny_bottom_pad = nullptr;
    _if_list = nullptr;
    _if_empty = nullptr;
    memset(_ny_cards, 0, sizeof(_ny_cards));
    _ny_rendered_count = 0;
    memset(_if_cards, 0, sizeof(_if_cards));
    _if_rendered_count = 0;
    memset(_wait_cards, 0, sizeof(_wait_cards));
    _wait_rendered_count = 0;
    _inflight_total = 0;
    _active_if_count = 0;
    _waiting_if_count = 0;
    _detail_overlay = nullptr;
    _detail_hdr_lbl = nullptr;
    _detail_full_btn = nullptr;
    _detail_body = nullptr;
    _detail_confirm_bar = nullptr;
    _detail_confirm_btn = nullptr;
    _detail_confirm_lbl = nullptr;
    _detail_composer = nullptr;
    memset(_wave_bars, 0, sizeof(_wave_bars));
    _rec_timer_lbl = nullptr;
    _stt_stage_lbl = nullptr;
    _stt_bar = nullptr;
    _if_modal = nullptr;
    _cfg_overlay = nullptr;
    _cfg_tok_lbl = nullptr;
    _cfg_srv_lbl = nullptr;
    _cfg_chime_sw = nullptr;
    _cfg_bg_sw = nullptr;
    _cfg_xrg_sw = nullptr;
    _cfg_autots_sw = nullptr;
    _cfg_health_lbl = nullptr;
    _kb_overlay = nullptr;
    _kb_ta = nullptr;
    _kb_obj = nullptr;
    _kb_mode = KbMode::None;

    if (_fonts_acquired) {
        app_fonts_release();
        _fonts_acquired = false;
    }
}

void Orca::updateTimerRate(orca_composer_state_t comp)
{
    if (!_timer) {
        return;
    }
    const bool fast = (comp == ORCA_COMPOSER_RECORDING ||
                       comp == ORCA_COMPOSER_TRANSCRIBING ||
                       comp == ORCA_COMPOSER_SENDING);
    const uint32_t want = fast ? UI_REFRESH_ACTIVE_MS : UI_REFRESH_IDLE_MS;
    if (want != _timer_period_ms) {
        _timer_period_ms = want;
        lv_timer_set_period(_timer, want);
    }
}

void Orca::updateHeader(const orca_snapshot_t &snap)
{
    char buf[32];
    if (snap.needs_you_actionable > 0) {
        snprintf(buf, sizeof(buf), "Needs You (%d)", snap.needs_you_actionable);
    } else {
        strlcpy(buf, "Needs You", sizeof(buf));
    }
    lv_label_set_text(_tab_ny_lbl, buf);

    if (snap.in_flight_count > 0) {
        snprintf(buf, sizeof(buf), "In-Flight (%d)", snap.in_flight_count);
    } else {
        strlcpy(buf, "In-Flight", sizeof(buf));
    }
    lv_label_set_text(_tab_if_lbl, buf);

    const bool ny_act = (_active_tab == Tab::NeedsYou);
    lv_obj_set_style_bg_color(_tab_ny_btn, lv_color_hex(ny_act ? 0x342815 : COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(_tab_ny_btn, lv_color_hex(ny_act ? COL_AMBER : COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_text_color(_tab_ny_lbl, lv_color_hex(ny_act ? COL_AMBER : COL_MUTED), LV_PART_MAIN);

    lv_obj_set_style_bg_color(_tab_if_btn, lv_color_hex(!ny_act ? 0x16324A : COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(_tab_if_btn, lv_color_hex(!ny_act ? COL_CYAN : COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_text_color(_tab_if_lbl, lv_color_hex(!ny_act ? COL_CYAN : COL_MUTED), LV_PART_MAIN);

    updateLinkDot(snap);

    /* Offline warning strip */
    const bool show_off = (snap.has_token && snap.offline_count > 0);
    if (show_off) {
        char obuf[96];
        snprintf(obuf, sizeof(obuf), "%s offline (%d/%d hosts)",
                 snap.offline_hosts[0], snap.hosts_online, snap.hosts_total);
        lv_label_set_text(_offline_lbl, obuf);
        lv_obj_clear_flag(_offline_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(_ny_list, 0, HDR_H + 26);
        lv_obj_set_size(_ny_list, 480, SAFE_BOTTOM_Y - HDR_H - 26);
        lv_obj_set_pos(_if_list, 0, HDR_H + 26);
        lv_obj_set_size(_if_list, 480, SAFE_BOTTOM_Y - HDR_H - 26);
    } else {
        lv_obj_add_flag(_offline_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(_ny_list, 0, HDR_H);
        lv_obj_set_size(_ny_list, 480, SAFE_BOTTOM_Y - HDR_H);
        lv_obj_set_pos(_if_list, 0, HDR_H);
        lv_obj_set_size(_if_list, 480, SAFE_BOTTOM_Y - HDR_H);
    }
}

void Orca::updateLinkDot(const orca_snapshot_t &snap)
{
    if (!_link_dot) {
        return;
    }
    jot_net_status_t net = {};
    jot_ts_get_net_status(&net);
    uint32_t col = COL_RED;
    if (snap.loading_feed && !net.wifi_connected) {
        col = COL_AMBER;
    } else if (!net.wifi_connected) {
        col = COL_RED;
    } else if (net.ts_state != JOT_TS_CONNECTED) {
        col = COL_AMBER;
    } else if (snap.online && snap.offline_count == 0) {
        col = COL_GREEN;
    } else if (snap.online || snap.loading_feed) {
        col = COL_AMBER;
    }
    lv_obj_set_style_bg_color(_link_dot, lv_color_hex(col), LV_PART_MAIN);
}

void Orca::switchTab(Tab tab)
{
    _active_tab = tab;
    if (_snap && _snap->has_token) {
        if (tab == Tab::NeedsYou) {
            lv_obj_clear_flag(_ny_list, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(_if_list, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(_ny_list, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(_if_list, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (_snap) {
        updateHeader(*_snap);
    }
}

void Orca::partitionInFlight()
{
    _inflight_total = orca_backend_get_in_flight(_inflight, ORCA_MAX_IN_FLIGHT);
    _active_if_count = 0;
    _waiting_if_count = 0;
    for (size_t i = 0; i < _inflight_total; ++i) {
        if (strcmp(_inflight[i].state, "waiting") == 0) {
            _waiting_if_idx[_waiting_if_count++] = static_cast<uint8_t>(i);
        } else {
            _active_if_idx[_active_if_count++] = static_cast<uint8_t>(i);
        }
    }
}

void Orca::reconcileStatusCard(
    lv_obj_t *parent, RenderedInFlightCard &rc, const orca_in_flight_item_t &it,
    size_t slot_idx, int16_t cur_y, bool is_waiting, lv_event_cb_t cb)
{
    const lv_font_t *f20 = text_font_20();
    const uint32_t h = hash_inflight(it);
    const bool same_slot = (rc.card != nullptr && strcmp(rc.id, it.id) == 0);
    const bool needs_update = (!same_slot || rc.hash != h);

    if (rc.card == nullptr) {
        const InFlightVisual vis = inflight_visual(it);
        rc.card = lv_button_create(parent);
        lv_obj_remove_style_all(rc.card);
        lv_obj_add_style(rc.card, vis.card_style, LV_PART_MAIN);
        lv_obj_add_event_cb(rc.card, cb, LV_EVENT_CLICKED,
                            reinterpret_cast<void *>(static_cast<uintptr_t>(slot_idx)));
        clear_scroll_focus(rc.card);

        if (is_waiting) {
            rc.badge_pill = lv_obj_create(rc.card);
            lv_obj_remove_style_all(rc.badge_pill);
            lv_obj_set_size(rc.badge_pill, 68, 18);
            lv_obj_set_pos(rc.badge_pill, 14, 9);
            lv_obj_add_style(rc.badge_pill, &s_pill_teal_style, LV_PART_MAIN);
            lv_obj_clear_flag(rc.badge_pill, LV_OBJ_FLAG_CLICKABLE);
            clear_scroll_focus(rc.badge_pill);

            lv_obj_t *pl = lv_label_create(rc.badge_pill);
            lv_label_set_text(pl, "WAITING");
            lv_obj_set_style_text_font(pl, &lv_font_montserrat_10, LV_PART_MAIN);
            lv_obj_set_style_text_color(pl, lv_color_hex(COL_TEAL), LV_PART_MAIN);
            lv_obj_center(pl);

            rc.meta_lbl = lv_label_create(rc.card);
            lv_obj_set_style_text_font(rc.meta_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_pos(rc.meta_lbl, 90, 10);
            lv_obj_set_width(rc.meta_lbl, 278);
            lv_label_set_long_mode(rc.meta_lbl, LV_LABEL_LONG_MODE_DOTS);
        } else {
            rc.badge_dot = lv_obj_create(rc.card);
            lv_obj_remove_style_all(rc.badge_dot);
            lv_obj_set_size(rc.badge_dot, 8, 8);
            lv_obj_set_pos(rc.badge_dot, 14, 13);
            lv_obj_set_style_radius(rc.badge_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(rc.badge_dot, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_clear_flag(rc.badge_dot, LV_OBJ_FLAG_CLICKABLE);

            rc.meta_lbl = lv_label_create(rc.card);
            lv_obj_set_style_text_font(rc.meta_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_pos(rc.meta_lbl, 28, 10);
            lv_obj_set_width(rc.meta_lbl, 340);
            lv_label_set_long_mode(rc.meta_lbl, LV_LABEL_LONG_MODE_DOTS);
        }

        rc.elapsed_lbl = lv_label_create(rc.card);
        lv_obj_set_style_text_font(rc.elapsed_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(rc.elapsed_lbl, lv_color_hex(COL_DIM), LV_PART_MAIN);
        lv_obj_set_pos(rc.elapsed_lbl, 376, 10);
        lv_obj_set_width(rc.elapsed_lbl, 66);
        lv_obj_set_style_text_align(rc.elapsed_lbl, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

        rc.title_lbl = lv_label_create(rc.card);
        lv_obj_set_style_text_font(rc.title_lbl, f20, LV_PART_MAIN);
        lv_obj_set_style_text_color(rc.title_lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_label_set_long_mode(rc.title_lbl, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_width(rc.title_lbl, CARD_W - 28);
        lv_obj_set_pos(rc.title_lbl, 14, is_waiting ? 32 : 30);

        rc.sub_lbl = lv_label_create(rc.card);
        lv_obj_set_style_text_font(rc.sub_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(rc.sub_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        lv_label_set_long_mode(rc.sub_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(rc.sub_lbl, CARD_W - 28);
    }

    if (needs_update) {
        strlcpy(rc.id, it.id, sizeof(rc.id));
        rc.hash = h;

        const InFlightVisual vis = inflight_visual(it);
        if (!is_waiting) {
            lv_obj_remove_style(rc.card, &s_card_style, LV_PART_MAIN);
            lv_obj_remove_style(rc.card, &s_card_cyan_style, LV_PART_MAIN);
            lv_obj_add_style(rc.card, vis.card_style, LV_PART_MAIN);
            lv_obj_set_style_bg_color(rc.badge_dot, lv_color_hex(vis.color), LV_PART_MAIN);

            char meta[96];
            snprintf(meta, sizeof(meta), "%s  -  %s  -  %s", vis.label, it.host, it.bot);
            lv_label_set_text(rc.meta_lbl, meta);
            lv_obj_set_style_text_color(rc.meta_lbl, lv_color_hex(vis.color), LV_PART_MAIN);
        } else {
            char meta[80];
            snprintf(meta, sizeof(meta), "%s  -  %s", it.host, it.bot);
            lv_label_set_text(rc.meta_lbl, meta);
            lv_obj_set_style_text_color(rc.meta_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        }

        char el[16];
        format_age_short(it.elapsed_s, el, sizeof(el));
        lv_label_set_text(rc.elapsed_lbl, el);

        char title_trunc[100];
        truncate_utf8_preview(it.title, title_trunc, sizeof(title_trunc), 88);
        lv_label_set_text(rc.title_lbl, title_trunc);
        const lv_coord_t th = measure_text_h(title_trunc, f20, CARD_W - 28, 2);
        const lv_coord_t title_h = (th > 54) ? 54 : (th < 24 ? 24 : th);
        lv_obj_set_height(rc.title_lbl, title_h);

        char sub[140];
        if (it.agent[0] && it.workspace[0]) {
            snprintf(sub, sizeof(sub), "%s  -  %s", it.agent, it.workspace);
        } else if (it.agent[0]) {
            strlcpy(sub, it.agent, sizeof(sub));
        } else if (it.workspace[0]) {
            strlcpy(sub, it.workspace, sizeof(sub));
        } else {
            strlcpy(sub, it.state[0] ? it.state : "active", sizeof(sub));
        }
        lv_label_set_text(rc.sub_lbl, sub);
        const lv_coord_t title_y = is_waiting ? 32 : 30;
        const lv_coord_t sy = title_y + title_h + 6;
        lv_obj_set_pos(rc.sub_lbl, 14, sy);
        rc.h = static_cast<int16_t>(sy + 26);
        lv_obj_set_size(rc.card, CARD_W, rc.h);
    }

    if (rc.y != cur_y || needs_update) {
        rc.y = cur_y;
        lv_obj_set_pos(rc.card, CARD_X, cur_y);
    }
}

void Orca::reconcileWaitingRollout(int16_t start_y)
{
    if (!_wait_toggle_btn || !_ny_bottom_pad) {
        return;
    }

    if (_waiting_if_count == 0) {
        _waiting_expanded = false;
        for (size_t i = 0; i < _wait_rendered_count; ++i) {
            if (_wait_cards[i].card) {
                lv_obj_delete(_wait_cards[i].card);
            }
        }
        memset(_wait_cards, 0, sizeof(_wait_cards));
        _wait_rendered_count = 0;
        lv_obj_add_flag(_wait_toggle_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_ny_bottom_pad, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "%s  Waiting (%u)",
             _waiting_expanded ? LV_SYMBOL_DOWN : LV_SYMBOL_RIGHT,
             static_cast<unsigned>(_waiting_if_count));
    lv_label_set_text(_wait_toggle_lbl, hdr);
    lv_label_set_text(_wait_toggle_hint, _waiting_expanded ? "Hide" : "Show");
    lv_obj_set_pos(_wait_toggle_btn, CARD_X, start_y);
    lv_obj_clear_flag(_wait_toggle_btn, LV_OBJ_FLAG_HIDDEN);

    if (!_waiting_expanded) {
        for (size_t i = 0; i < _wait_rendered_count; ++i) {
            if (_wait_cards[i].card) {
                lv_obj_delete(_wait_cards[i].card);
            }
        }
        memset(_wait_cards, 0, sizeof(_wait_cards));
        _wait_rendered_count = 0;

        lv_obj_set_pos(_ny_bottom_pad, 0, start_y + 40);
        lv_obj_set_height(_ny_bottom_pad, 16);
        lv_obj_clear_flag(_ny_bottom_pad, LV_OBJ_FLAG_HIDDEN);

        if (_ny_list && lv_obj_get_scroll_y(_ny_list) > start_y) {
            const int32_t target = (start_y > 80) ? (start_y - 80) : 0;
            lv_obj_scroll_to_y(_ny_list, target, LV_ANIM_OFF);
        }
        return;
    }

    for (size_t i = _waiting_if_count; i < _wait_rendered_count; ++i) {
        if (_wait_cards[i].card) {
            lv_obj_delete(_wait_cards[i].card);
            memset(&_wait_cards[i], 0, sizeof(RenderedInFlightCard));
        }
    }

    int16_t cur_y = static_cast<int16_t>(start_y + 40 + CARD_GAP);
    for (size_t i = 0; i < _waiting_if_count; ++i) {
        const size_t src = _waiting_if_idx[i];
        reconcileStatusCard(_ny_list, _wait_cards[i], _inflight[src], i, cur_y, true, wait_card_cb);
        cur_y = static_cast<int16_t>(cur_y + _wait_cards[i].h + CARD_GAP);
    }
    _wait_rendered_count = _waiting_if_count;

    lv_obj_set_pos(_ny_bottom_pad, 0, cur_y);
    lv_obj_set_height(_ny_bottom_pad, 12);
    lv_obj_clear_flag(_ny_bottom_pad, LV_OBJ_FLAG_HIDDEN);
}

void Orca::reconcileNeedsYou(const orca_snapshot_t &snap)
{
    const size_t n = orca_backend_get_needs_you(_asks, ORCA_MAX_NEEDS_YOU);

    if (n == 0) {
        for (size_t i = 0; i < _ny_rendered_count; ++i) {
            if (_ny_cards[i].card) {
                lv_obj_delete(_ny_cards[i].card);
            }
        }
        memset(_ny_cards, 0, sizeof(_ny_cards));
        _ny_rendered_count = 0;
        if (_waiting_if_count > 0) {
            lv_obj_set_size(_ny_empty, 420, 168);
            lv_obj_set_pos(_ny_empty, 30, 16);
            _wait_anchor_y = 196;
        } else {
            lv_obj_set_size(_ny_empty, 420, 180);
            lv_obj_set_pos(_ny_empty, 30, 80);
            _wait_anchor_y = 268;
        }
        lv_obj_clear_flag(_ny_empty, LV_OBJ_FLAG_HIDDEN);
        reconcileWaitingRollout(_wait_anchor_y);
        return;
    }
    lv_obj_add_flag(_ny_empty, LV_OBJ_FLAG_HIDDEN);

    /* Remove excess cards if list shrank */
    for (size_t i = n; i < _ny_rendered_count; ++i) {
        if (_ny_cards[i].card) {
            lv_obj_delete(_ny_cards[i].card);
            memset(&_ny_cards[i], 0, sizeof(RenderedAskCard));
        }
    }

    int16_t cur_y = 8;
    const lv_font_t *f20 = text_font_20();

    for (size_t i = 0; i < n; ++i) {
        const orca_ask_item_t &it = _asks[i];
        const uint32_t h = hash_ask(it);
        RenderedAskCard &rc = _ny_cards[i];
        const bool same_slot = (rc.card != nullptr && strcmp(rc.uid, it.uid) == 0);
        const bool needs_update = (!same_slot || rc.hash != h);

        if (rc.card == nullptr) {
            rc.card = lv_button_create(_ny_list);
            lv_obj_remove_style_all(rc.card);
            lv_obj_add_style(rc.card, it.has_pending_reply ? &s_card_style : &s_card_amber_style,
                             LV_PART_MAIN);
            lv_obj_add_event_cb(rc.card, ask_card_cb, LV_EVENT_CLICKED,
                                reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            clear_scroll_focus(rc.card);

            rc.meta_lbl = lv_label_create(rc.card);
            lv_obj_set_style_text_font(rc.meta_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_pos(rc.meta_lbl, 14, 10);
            lv_obj_set_width(rc.meta_lbl, 280);
            lv_label_set_long_mode(rc.meta_lbl, LV_LABEL_LONG_MODE_DOTS);

            rc.age_lbl = lv_label_create(rc.card);
            lv_obj_set_style_text_font(rc.age_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_style_text_color(rc.age_lbl, lv_color_hex(COL_DIM), LV_PART_MAIN);
            lv_obj_set_pos(rc.age_lbl, 392, 10);
            lv_obj_set_width(rc.age_lbl, 50);
            lv_obj_set_style_text_align(rc.age_lbl, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

            rc.chip_lbl = lv_label_create(rc.card);
            lv_obj_set_style_text_font(rc.chip_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_pos(rc.chip_lbl, 304, 10);
            lv_obj_set_width(rc.chip_lbl, 84);
            lv_obj_set_style_text_align(rc.chip_lbl, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

            rc.title_lbl = lv_label_create(rc.card);
            lv_obj_set_style_text_font(rc.title_lbl, f20, LV_PART_MAIN);
            lv_obj_set_style_text_color(rc.title_lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
            lv_label_set_long_mode(rc.title_lbl, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_width(rc.title_lbl, CARD_W - 28);
            lv_obj_set_pos(rc.title_lbl, 14, 30);

            rc.gist_lbl = lv_label_create(rc.card);
            lv_obj_set_style_text_font(rc.gist_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
            lv_obj_set_style_text_color(rc.gist_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            lv_label_set_long_mode(rc.gist_lbl, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_width(rc.gist_lbl, CARD_W - 28);
        }

        if (needs_update) {
            strlcpy(rc.uid, it.uid, sizeof(rc.uid));
            rc.hash = h;

            lv_obj_remove_style(rc.card, &s_card_style, LV_PART_MAIN);
            lv_obj_remove_style(rc.card, &s_card_amber_style, LV_PART_MAIN);
            lv_obj_add_style(rc.card, it.has_pending_reply ? &s_card_style : &s_card_amber_style,
                             LV_PART_MAIN);

            char meta[80];
            snprintf(meta, sizeof(meta), "%s  -  %s #%d", it.host, it.bot, it.number);
            lv_label_set_text(rc.meta_lbl, meta);
            lv_obj_set_style_text_color(
                rc.meta_lbl, lv_color_hex(it.has_pending_reply ? COL_TEAL : COL_AMBER),
                LV_PART_MAIN);

            char age[16];
            format_age_short(it.age_s, age, sizeof(age));
            lv_label_set_text(rc.age_lbl, age);

            if (it.has_pending_reply) {
                lv_label_set_text(rc.chip_lbl, "Pending");
                lv_obj_set_style_text_color(rc.chip_lbl, lv_color_hex(COL_TEAL), LV_PART_MAIN);
            } else if (it.decision_count > 1) {
                char cb[16];
                snprintf(cb, sizeof(cb), "%u Qs", static_cast<unsigned>(it.decision_count));
                lv_label_set_text(rc.chip_lbl, cb);
                lv_obj_set_style_text_color(rc.chip_lbl, lv_color_hex(COL_AMBER), LV_PART_MAIN);
            } else if (it.decision_count == 1) {
                lv_label_set_text(rc.chip_lbl, "Choices");
                lv_obj_set_style_text_color(rc.chip_lbl, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            } else {
                lv_label_set_text(rc.chip_lbl, "Voice");
                lv_obj_set_style_text_color(rc.chip_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
            }

            char title_trunc[100];
            truncate_utf8_preview(it.title, title_trunc, sizeof(title_trunc), 88);
            lv_label_set_text(rc.title_lbl, title_trunc);
            const lv_coord_t th = measure_text_h(title_trunc, f20, CARD_W - 28, 2);
            const lv_coord_t title_h = (th > 54) ? 54 : (th < 24 ? 24 : th);
            lv_obj_set_height(rc.title_lbl, title_h);

            char gist_trunc[PREVIEW_MAX_BYTES + 1];
            truncate_utf8_preview(it.gist, gist_trunc, sizeof(gist_trunc), 140);
            lv_label_set_text(rc.gist_lbl, gist_trunc);
            const lv_coord_t gy = 30 + title_h + 4;
            lv_obj_set_pos(rc.gist_lbl, 14, gy);
            const lv_coord_t gh = measure_text_h(gist_trunc, &lv_font_montserrat_14, CARD_W - 28, 2);
            const lv_coord_t gist_h = (gh > 40) ? 40 : gh;
            lv_obj_set_height(rc.gist_lbl, gist_h);

            rc.h = static_cast<int16_t>(gy + gist_h + 12);
            lv_obj_set_size(rc.card, CARD_W, rc.h);
        }

        if (rc.y != cur_y || needs_update) {
            rc.y = cur_y;
            lv_obj_set_pos(rc.card, CARD_X, cur_y);
        }
        cur_y = static_cast<int16_t>(cur_y + rc.h + CARD_GAP);
    }
    _ny_rendered_count = n;
    _wait_anchor_y = static_cast<int16_t>(cur_y + 4);
    reconcileWaitingRollout(_wait_anchor_y);
    (void)snap;
}

void Orca::reconcileInFlight(const orca_snapshot_t &snap)
{
    const size_t n = _active_if_count;

    if (n == 0) {
        for (size_t i = 0; i < _if_rendered_count; ++i) {
            if (_if_cards[i].card) {
                lv_obj_delete(_if_cards[i].card);
            }
        }
        memset(_if_cards, 0, sizeof(_if_cards));
        _if_rendered_count = 0;
        lv_obj_clear_flag(_if_empty, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_add_flag(_if_empty, LV_OBJ_FLAG_HIDDEN);

    for (size_t i = n; i < _if_rendered_count; ++i) {
        if (_if_cards[i].card) {
            lv_obj_delete(_if_cards[i].card);
            memset(&_if_cards[i], 0, sizeof(RenderedInFlightCard));
        }
    }

    int16_t cur_y = 8;
    for (size_t i = 0; i < n; ++i) {
        const size_t src = _active_if_idx[i];
        reconcileStatusCard(_if_list, _if_cards[i], _inflight[src], i, cur_y, false, if_card_cb);
        cur_y = static_cast<int16_t>(cur_y + _if_cards[i].h + CARD_GAP);
    }
    _if_rendered_count = n;
    (void)snap;
}

void Orca::showAskDetail(const orca_ask_item_t &ask)
{
    hideAskDetail();
    _active_ask = ask;
    _has_active_ask = true;
    memset(_selected_mask, 0, sizeof(_selected_mask));
    _opt_ref_count = 0;

    _detail_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_detail_overlay);
    lv_obj_set_size(_detail_overlay, 480, 480);
    lv_obj_set_pos(_detail_overlay, 0, 0);
    lv_obj_set_style_bg_color(_detail_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_detail_overlay, LV_OPA_COVER, LV_PART_MAIN);
    clear_scroll_focus(_detail_overlay);

    /* Detail Header (y = 0..56) */
    lv_obj_t *b = make_btn(_detail_overlay, 72, 40, COL_BTN, COL_BORDER,
                           LV_SYMBOL_LEFT " Back", COL_TEXT, &lv_font_montserrat_14,
                           detail_back_cb, this);
    lv_obj_set_pos(b, 10, 8);

    _detail_hdr_lbl = lv_label_create(_detail_overlay);
    char hdr[80];
    snprintf(hdr, sizeof(hdr), "%s #%d  -  %s", ask.bot, ask.number, ask.host);
    lv_label_set_text(_detail_hdr_lbl, hdr);
    lv_obj_set_width(_detail_hdr_lbl, 300);
    lv_label_set_long_mode(_detail_hdr_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_detail_hdr_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_detail_hdr_lbl, lv_color_hex(COL_AMBER), LV_PART_MAIN);
    lv_obj_set_pos(_detail_hdr_lbl, 92, 18);

    if (ask.has_more_text) {
        _detail_full_btn = make_btn(_detail_overlay, 70, 36, COL_CARD_ALT, COL_BORDER,
                                    "Full", COL_CYAN, &lv_font_montserrat_14,
                                    detail_full_cb, this);
        lv_obj_set_pos(_detail_full_btn, 400, 10);
    }

    _detail_body = lv_obj_create(_detail_overlay);
    lv_obj_remove_style_all(_detail_body);
    lv_obj_set_pos(_detail_body, 0, HDR_H);
    lv_obj_set_size(_detail_body, 480, 318);
    lv_obj_add_style(_detail_body, &s_list_style, LV_PART_MAIN);
    lv_obj_set_scroll_dir(_detail_body, LV_DIR_VER);

    /* Inline 2-tap confirm send bar (hidden until an option is selected) */
    _detail_confirm_bar = lv_obj_create(_detail_overlay);
    lv_obj_remove_style_all(_detail_confirm_bar);
    lv_obj_set_size(_detail_confirm_bar, 480, 60);
    lv_obj_set_pos(_detail_confirm_bar, 0, 314);
    lv_obj_set_style_bg_color(_detail_confirm_bar, lv_color_hex(0x0D2234), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_detail_confirm_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(_detail_confirm_bar, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(_detail_confirm_bar, lv_color_hex(COL_CYAN), LV_PART_MAIN);
    lv_obj_add_flag(_detail_confirm_bar, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *cc = make_btn(_detail_confirm_bar, 96, 44, COL_BTN, COL_BORDER,
                            "Clear", COL_TEXT, &lv_font_montserrat_14,
                            confirm_cancel_cb, this);
    lv_obj_set_pos(cc, 12, 8);

    _detail_confirm_btn = lv_button_create(_detail_confirm_bar);
    lv_obj_remove_style_all(_detail_confirm_btn);
    lv_obj_set_size(_detail_confirm_btn, 352, 44);
    lv_obj_set_pos(_detail_confirm_btn, 116, 8);
    lv_obj_set_style_radius(_detail_confirm_btn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_detail_confirm_btn, lv_color_hex(COL_CYAN), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_detail_confirm_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_event_cb(_detail_confirm_btn, confirm_send_cb, LV_EVENT_CLICKED, this);

    _detail_confirm_lbl = lv_label_create(_detail_confirm_btn);
    lv_label_set_text(_detail_confirm_lbl, "Confirm Send");
    lv_obj_set_width(_detail_confirm_lbl, 336);
    lv_label_set_long_mode(_detail_confirm_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(_detail_confirm_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(_detail_confirm_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_detail_confirm_lbl, lv_color_hex(0x06101B), LV_PART_MAIN);
    lv_obj_center(_detail_confirm_lbl);

    /* Bottom voice/text composer */
    _detail_composer = lv_obj_create(_detail_overlay);
    lv_obj_remove_style_all(_detail_composer);
    lv_obj_set_pos(_detail_composer, 0, 374);
    lv_obj_set_size(_detail_composer, 480, SAFE_BOTTOM_Y - 374);
    lv_obj_set_style_bg_color(_detail_composer, lv_color_hex(COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_detail_composer, LV_OPA_COVER, LV_PART_MAIN);
    clear_scroll_focus(_detail_composer);

    orca_backend_clear_detail();
    rebuildAskDetailBody();
    updateAskConfirmBar();
    if (_snap) {
        rebuildDetailComposer(*_snap);
    }
    if (_notice_bar) {
        lv_obj_move_foreground(_notice_bar);
    }
}

void Orca::rebuildAskDetailBody()
{
    if (!_detail_body || !_has_active_ask) {
        return;
    }
    lv_obj_clean(_detail_body);
    _opt_ref_count = 0;

    const lv_font_t *f20 = text_font_20();
    int cur_y = 8;

    /* Context card */
    const bool use_full = (_snap && _snap->detail_loaded &&
                           strcmp(_snap->detail_uid, _active_ask.uid) == 0 &&
                           _detail->full_text[0]);
    const char *body_txt = use_full ? _detail->full_text : _active_ask.gist;

    lv_obj_t *ctx = lv_obj_create(_detail_body);
    lv_obj_remove_style_all(ctx);
    lv_obj_add_style(ctx, &s_card_amber_style, LV_PART_MAIN);
    clear_scroll_focus(ctx);

    lv_obj_t *tl = lv_label_create(ctx);
    lv_label_set_text(tl, _active_ask.title);
    lv_obj_set_width(tl, CARD_W - 28);
    lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(tl, f20, LV_PART_MAIN);
    lv_obj_set_style_text_color(tl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(tl, 14, 12);
    const lv_coord_t th = measure_text_h(_active_ask.title, f20, CARD_W - 28, 2);

    int inner_y = 12 + th + 8;
    if (body_txt && body_txt[0]) {
        lv_obj_t *bl = lv_label_create(ctx);
        lv_label_set_text(bl, body_txt);
        lv_obj_set_width(bl, CARD_W - 28);
        lv_label_set_long_mode(bl, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(bl, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(bl, lv_color_hex(0xC0CAD8), LV_PART_MAIN);
        lv_obj_set_pos(bl, 14, inner_y);
        inner_y += measure_text_h(body_txt, &lv_font_montserrat_14, CARD_W - 28, 2) + 8;
    }
    if (_active_ask.has_pending_reply) {
        char pb[128];
        if (_active_ask.pending_preview[0]) {
            snprintf(pb, sizeof(pb), "Sent (awaiting bot): %s", _active_ask.pending_preview);
        } else {
            strlcpy(pb, "Reply sent - awaiting bot", sizeof(pb));
        }
        lv_obj_t *pl = lv_label_create(ctx);
        lv_label_set_text(pl, pb);
        lv_obj_set_width(pl, CARD_W - 28);
        lv_label_set_long_mode(pl, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(pl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(pl, lv_color_hex(COL_TEAL), LV_PART_MAIN);
        lv_obj_set_pos(pl, 14, inner_y);
        inner_y += measure_text_h(pb, &lv_font_montserrat_12, CARD_W - 28, 2) + 8;
    }
    lv_obj_set_size(ctx, CARD_W, inner_y + 6);
    lv_obj_set_pos(ctx, CARD_X, cur_y);
    cur_y += inner_y + 6 + 12;

    if (_active_ask.decision_count == 0) {
        lv_obj_t *hint = lv_label_create(_detail_body);
        lv_label_set_text(hint, "Freeform ask - tap Speak or Type below to reply.");
        lv_obj_set_width(hint, CARD_W);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(hint, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        lv_obj_set_pos(hint, CARD_X, cur_y + 6);
        return;
    }

    for (uint8_t d = 0; d < _active_ask.decision_count; ++d) {
        const orca_decision_t &dec = _active_ask.decisions[d];
        char qbuf[ORCA_QUESTION_MAX + 12];
        if (_active_ask.decision_count > 1) {
            snprintf(qbuf, sizeof(qbuf), "%u/%u  %s",
                     static_cast<unsigned>(d + 1),
                     static_cast<unsigned>(_active_ask.decision_count),
                     dec.question);
        } else {
            strlcpy(qbuf, dec.question, sizeof(qbuf));
        }

        lv_obj_t *ql = lv_label_create(_detail_body);
        lv_label_set_text(ql, qbuf);
        lv_obj_set_width(ql, CARD_W - 8);
        lv_label_set_long_mode(ql, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(ql, f20, LV_PART_MAIN);
        lv_obj_set_style_text_color(ql, lv_color_hex(COL_AMBER), LV_PART_MAIN);
        lv_obj_set_pos(ql, CARD_X + 4, cur_y);
        cur_y += measure_text_h(qbuf, f20, CARD_W - 8, 2) + 8;

        for (uint8_t r = 0; r < dec.reply_count; ++r) {
            const orca_reply_option_t &ro = dec.replies[r];
            const bool selected = ((_selected_mask[d] & (1U << r)) != 0);

            lv_obj_t *ob = lv_button_create(_detail_body);
            lv_obj_remove_style_all(ob);
            lv_obj_add_style(ob, selected ? &s_opt_sel_style : &s_opt_style, LV_PART_MAIN);
            lv_obj_set_size(ob, CARD_W, 48);
            lv_obj_set_pos(ob, CARD_X, cur_y);

            if (_opt_ref_count < ORCA_MAX_DECISIONS * ORCA_MAX_REPLIES) {
                DecisionOptRef &ref = _opt_refs[_opt_ref_count++];
                ref.dec_idx = d;
                ref.rep_idx = r;
                ref.btn = ob;
                ref.self = this;
                lv_obj_add_event_cb(ob, opt_btn_cb, LV_EVENT_CLICKED, &ref);
            }

            char lbuf[ORCA_REPLY_LABEL_MAX + 16];
            if (ro.recommended) {
                snprintf(lbuf, sizeof(lbuf), "%s  * Rec", ro.label);
            } else {
                strlcpy(lbuf, ro.label, sizeof(lbuf));
            }
            lv_obj_t *ol = lv_label_create(ob);
            lv_label_set_text(ol, lbuf);
            lv_obj_set_width(ol, CARD_W - 28);
            lv_label_set_long_mode(ol, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_font(ol, &lv_font_montserrat_16, LV_PART_MAIN);
            lv_obj_set_style_text_color(ol, lv_color_hex(
                selected ? COL_TEXT : (ro.recommended ? COL_GREEN : 0xD4E2F0)), LV_PART_MAIN);
            lv_obj_align(ol, LV_ALIGN_LEFT_MID, 14, 0);

            cur_y += 54;
        }
        cur_y += 8;
    }

    /* Extra bottom spacing so last option scrolls cleanly above confirm bar */
    lv_obj_t *pad = lv_obj_create(_detail_body);
    lv_obj_remove_style_all(pad);
    lv_obj_set_size(pad, 10, 68);
    lv_obj_set_pos(pad, 0, cur_y);
}

void Orca::updateAskConfirmBar()
{
    if (!_detail_confirm_bar || !_detail_body || !_has_active_ask) {
        return;
    }

    int answered_decs = 0;
    int total_choices = 0;
    const char *first_label = "";
    for (uint8_t d = 0; d < _active_ask.decision_count; ++d) {
        if (_selected_mask[d] != 0) {
            answered_decs++;
            for (uint8_t r = 0; r < _active_ask.decisions[d].reply_count; ++r) {
                if (_selected_mask[d] & (1U << r)) {
                    total_choices++;
                    if (!first_label[0]) {
                        first_label = _active_ask.decisions[d].replies[r].label;
                    }
                }
            }
        }
    }

    const bool composer_idle = (!_snap || _snap->composer == ORCA_COMPOSER_IDLE);
    const bool show = (total_choices > 0) && composer_idle;
    if (show) {
        char buf[96];
        if (_active_ask.decision_count > 1) {
            snprintf(buf, sizeof(buf), LV_SYMBOL_OK "  Confirm Send (%d/%u)",
                     answered_decs, static_cast<unsigned>(_active_ask.decision_count));
        } else if (total_choices == 1) {
            snprintf(buf, sizeof(buf), LV_SYMBOL_OK "  Send: %s", first_label);
        } else {
            snprintf(buf, sizeof(buf), LV_SYMBOL_OK "  Confirm Send (%d)", total_choices);
        }
        lv_label_set_text(_detail_confirm_lbl, buf);
        lv_obj_clear_flag(_detail_confirm_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(_detail_body, 480, 314 - HDR_H);
    } else {
        lv_obj_add_flag(_detail_confirm_bar, LV_OBJ_FLAG_HIDDEN);
        if (composer_idle) {
            lv_obj_set_size(_detail_body, 480, 374 - HDR_H);
        }
    }

    /* Update visual highlight on option buttons in-place */
    for (size_t i = 0; i < _opt_ref_count; ++i) {
        DecisionOptRef &ref = _opt_refs[i];
        if (!ref.btn) {
            continue;
        }
        const bool sel = ((_selected_mask[ref.dec_idx] & (1U << ref.rep_idx)) != 0);
        lv_obj_remove_style(ref.btn, &s_opt_style, LV_PART_MAIN);
        lv_obj_remove_style(ref.btn, &s_opt_sel_style, LV_PART_MAIN);
        lv_obj_add_style(ref.btn, sel ? &s_opt_sel_style : &s_opt_style, LV_PART_MAIN);
    }
}

void Orca::sendSelectedOptions()
{
    if (!_has_active_ask) {
        return;
    }
    orca_reply_req_t *req = static_cast<orca_reply_req_t *>(psram_calloc(1, sizeof(orca_reply_req_t)));
    if (!req) {
        return;
    }
    strlcpy(req->uid, _active_ask.uid, sizeof(req->uid));
    strlcpy(req->question_event_id, _active_ask.question_event_id, sizeof(req->question_event_id));
    strlcpy(req->mode, _active_ask.decision_count > 1 ? "multi_option" : "option", sizeof(req->mode));
    req->spoken = false;

    size_t text_pos = 0;
    for (uint8_t d = 0; d < _active_ask.decision_count && req->answer_count < ORCA_MAX_DECISIONS; ++d) {
        if (_selected_mask[d] == 0) {
            continue;
        }
        orca_reply_answer_t &ao = req->answers[req->answer_count++];
        strlcpy(ao.question, _active_ask.decisions[d].question, sizeof(ao.question));
        for (uint8_t r = 0; r < _active_ask.decisions[d].reply_count && ao.label_count < ORCA_MAX_REPLIES; ++r) {
            if (!(_selected_mask[d] & (1U << r))) {
                continue;
            }
            const char *lbl = _active_ask.decisions[d].replies[r].label;
            strlcpy(ao.labels[ao.label_count++], lbl, ORCA_REPLY_LABEL_MAX);
            if (text_pos + strlen(lbl) + 4 < sizeof(req->text)) {
                if (text_pos > 0) {
                    text_pos += static_cast<size_t>(snprintf(req->text + text_pos,
                                                             sizeof(req->text) - text_pos, "; "));
                }
                text_pos += static_cast<size_t>(snprintf(req->text + text_pos,
                                                         sizeof(req->text) - text_pos, "%s", lbl));
            }
        }
    }

    if (req->answer_count == 0) {
        free(req);
        return;
    }
    memset(_selected_mask, 0, sizeof(_selected_mask));
    updateAskConfirmBar();
    orca_backend_send_option_reply(req);
    free(req);
}

void Orca::rebuildDetailComposer(const orca_snapshot_t &snap)
{
    if (!_detail_composer || !_detail_body) {
        return;
    }
    lv_obj_clean(_detail_composer);
    memset(_wave_bars, 0, sizeof(_wave_bars));
    _rec_timer_lbl = nullptr;
    _stt_stage_lbl = nullptr;
    _stt_bar = nullptr;

    switch (snap.composer) {
    case ORCA_COMPOSER_IDLE: {
        lv_obj_set_pos(_detail_composer, 0, 374);
        lv_obj_set_size(_detail_composer, 480, SAFE_BOTTOM_Y - 374);
        lv_obj_t *spk = make_btn(_detail_composer, 344, 56, 0x2B141A, COL_RED,
                                 LV_SYMBOL_AUDIO "  Speak Reply", COL_TEXT,
                                 &lv_font_montserrat_18, speak_btn_cb, this);
        lv_obj_set_pos(spk, 12, 14);
        lv_obj_t *typ = make_btn(_detail_composer, 100, 56, COL_BTN, COL_BORDER,
                                 "Type", COL_CYAN, &lv_font_montserrat_16,
                                 type_btn_cb, this);
        lv_obj_set_pos(typ, 368, 14);
        updateAskConfirmBar();
        break;
    }
    case ORCA_COMPOSER_RECORDING: {
        lv_obj_add_flag(_detail_confirm_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(_detail_body, 480, 374 - HDR_H);
        lv_obj_set_pos(_detail_composer, 0, 374);
        lv_obj_set_size(_detail_composer, 480, SAFE_BOTTOM_Y - 374);
        memset(_wave_hist, 0, sizeof(_wave_hist));

        lv_obj_t *cbtn = make_btn(_detail_composer, 92, 48, COL_BTN, COL_BORDER,
                                  "Cancel", COL_TEXT, &lv_font_montserrat_16,
                                  rec_cancel_cb, this);
        lv_obj_set_pos(cbtn, 12, 18);

        for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
            lv_obj_t *bar = lv_obj_create(_detail_composer);
            lv_obj_remove_style_all(bar);
            lv_obj_set_size(bar, 8, 8);
            lv_obj_set_pos(bar, 126 + static_cast<int>(i) * 14, 24);
            lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
            lv_obj_set_style_bg_color(bar, lv_color_hex(COL_CYAN), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
            _wave_bars[i] = bar;
        }
        _rec_timer_lbl = lv_label_create(_detail_composer);
        lv_label_set_text(_rec_timer_lbl, "00:00.0");
        lv_obj_set_style_text_font(_rec_timer_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(_rec_timer_lbl, lv_color_hex(COL_RED), LV_PART_MAIN);
        lv_obj_set_pos(_rec_timer_lbl, 180, 56);

        lv_obj_t *sbtn = make_btn(_detail_composer, 108, 48, COL_RED, 0,
                                  LV_SYMBOL_STOP " Stop", COL_TEXT,
                                  &lv_font_montserrat_16, rec_stop_cb, this);
        lv_obj_set_pos(sbtn, 360, 18);
        break;
    }
    case ORCA_COMPOSER_TRANSCRIBING:
    case ORCA_COMPOSER_SENDING: {
        lv_obj_add_flag(_detail_confirm_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(_detail_body, 480, 374 - HDR_H);
        lv_obj_set_pos(_detail_composer, 0, 374);
        lv_obj_set_size(_detail_composer, 480, SAFE_BOTTOM_Y - 374);

        _stt_stage_lbl = lv_label_create(_detail_composer);
        lv_label_set_text(_stt_stage_lbl,
                          snap.composer == ORCA_COMPOSER_SENDING ? "Sending reply..." : "Connecting...");
        lv_obj_set_style_text_font(_stt_stage_lbl, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(_stt_stage_lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_set_pos(_stt_stage_lbl, 16, 16);

        _stt_bar = lv_bar_create(_detail_composer);
        lv_obj_set_size(_stt_bar, 320, 8);
        lv_obj_set_pos(_stt_bar, 16, 48);
        lv_bar_set_range(_stt_bar, 0, 100);
        lv_bar_set_value(_stt_bar, snap.progress_pct, LV_ANIM_OFF);
        lv_obj_set_style_radius(_stt_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_radius(_stt_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(_stt_bar, lv_color_hex(0x222D3D), LV_PART_MAIN);
        lv_obj_set_style_bg_color(_stt_bar, lv_color_hex(COL_CYAN), LV_PART_INDICATOR);

        lv_obj_t *cbtn = make_btn(_detail_composer, 108, 44, COL_BTN, COL_BORDER,
                                  "Cancel", COL_TEXT, &lv_font_montserrat_16,
                                  op_cancel_cb, this);
        lv_obj_set_pos(cbtn, 360, 20);
        break;
    }
    case ORCA_COMPOSER_REVIEW: {
        lv_obj_add_flag(_detail_confirm_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(_detail_body, 480, 210 - HDR_H);
        lv_obj_set_pos(_detail_composer, 0, 210);
        lv_obj_set_size(_detail_composer, 480, SAFE_BOTTOM_Y - 210);

        lv_obj_t *hdr = lv_label_create(_detail_composer);
        lv_label_set_text(hdr, snap.draft_spoken ? "Dictated Reply" : "Typed Reply");
        lv_obj_set_style_text_font(hdr, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(hdr, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        lv_obj_set_pos(hdr, 14, 12);

        lv_obj_t *ebtn = make_btn(_detail_composer, 76, 30, COL_CARD_ALT, COL_BORDER,
                                  "Edit", COL_CYAN, &lv_font_montserrat_14,
                                  review_edit_cb, this);
        lv_obj_set_pos(ebtn, 392, 6);

        lv_obj_t *pcard = lv_obj_create(_detail_composer);
        lv_obj_remove_style_all(pcard);
        lv_obj_set_size(pcard, 456, 134);
        lv_obj_set_pos(pcard, 12, 42);
        lv_obj_add_style(pcard, &s_card_style, LV_PART_MAIN);
        lv_obj_set_style_pad_all(pcard, 12, LV_PART_MAIN);
        lv_obj_set_scroll_dir(pcard, LV_DIR_VER);

        lv_obj_t *ptxt = lv_label_create(pcard);
        lv_label_set_text(ptxt, snap.draft_text);
        lv_obj_set_width(ptxt, 428);
        lv_label_set_long_mode(ptxt, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(ptxt, text_font_20(), LV_PART_MAIN);
        lv_obj_set_style_text_color(ptxt, lv_color_hex(COL_TEXT), LV_PART_MAIN);

        lv_obj_t *rbtn = make_btn(_detail_composer, 150, 56, COL_BTN, COL_BORDER,
                                  "Re-record", COL_TEXT, &lv_font_montserrat_16,
                                  review_rerecord_cb, this);
        lv_obj_set_pos(rbtn, 12, 184);

        lv_obj_t *sbtn = make_btn(_detail_composer, 294, 56, COL_CYAN, 0,
                                  LV_SYMBOL_OK "  Send Reply", 0x06101B,
                                  &lv_font_montserrat_18, review_send_cb, this);
        lv_obj_set_pos(sbtn, 174, 184);
        break;
    }
    case ORCA_COMPOSER_ERROR_TRANSCRIBE:
    case ORCA_COMPOSER_ERROR_SEND: {
        lv_obj_add_flag(_detail_confirm_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(_detail_body, 480, 326 - HDR_H);
        lv_obj_set_pos(_detail_composer, 0, 326);
        lv_obj_set_size(_detail_composer, 480, SAFE_BOTTOM_Y - 326);

        const bool is_stt = (snap.composer == ORCA_COMPOSER_ERROR_TRANSCRIBE);
        lv_obj_t *em = lv_label_create(_detail_composer);
        lv_label_set_text(em, snap.error_msg[0] ? snap.error_msg : "Request failed");
        lv_obj_set_width(em, 452);
        lv_label_set_long_mode(em, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_font(em, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(em, lv_color_hex(COL_ERR), LV_PART_MAIN);
        lv_obj_set_pos(em, 14, 12);

        lv_obj_t *rbtn = make_btn(_detail_composer, 222, 48, COL_CYAN, 0,
                                  LV_SYMBOL_REFRESH "  Retry", 0x06101B,
                                  &lv_font_montserrat_16,
                                  is_stt ? err_retry_stt_cb : err_retry_send_cb, this);
        lv_obj_set_pos(rbtn, 12, 70);

        lv_obj_t *bbtn = make_btn(_detail_composer, 222, 48, COL_BTN, COL_BORDER,
                                  is_stt ? "Discard" : "Back", COL_TEXT,
                                  &lv_font_montserrat_16, err_back_cb, this);
        lv_obj_set_pos(bbtn, 246, 70);
        break;
    }
    }
}

void Orca::hideAskDetail()
{
    if (_detail_overlay != nullptr) {
        lv_obj_delete(_detail_overlay);
        _detail_overlay = nullptr;
    }
    _detail_hdr_lbl = nullptr;
    _detail_full_btn = nullptr;
    _detail_body = nullptr;
    _detail_confirm_bar = nullptr;
    _detail_confirm_btn = nullptr;
    _detail_confirm_lbl = nullptr;
    _detail_composer = nullptr;
    memset(_wave_bars, 0, sizeof(_wave_bars));
    _rec_timer_lbl = nullptr;
    _stt_stage_lbl = nullptr;
    _stt_bar = nullptr;
    _opt_ref_count = 0;
    _has_active_ask = false;
    orca_backend_clear_detail();
}

void Orca::showInFlightDetail(const orca_in_flight_item_t &item)
{
    hideInFlightDetail();
    _if_modal = lv_obj_create(_root);
    lv_obj_remove_style_all(_if_modal);
    lv_obj_set_size(_if_modal, 480, 480);
    lv_obj_set_pos(_if_modal, 0, 0);
    lv_obj_set_style_bg_color(_if_modal, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_if_modal, LV_OPA_70, LV_PART_MAIN);
    clear_scroll_focus(_if_modal);

    const InFlightVisual vis = inflight_visual(item);
    lv_obj_t *card = lv_obj_create(_if_modal);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 444, 320);
    lv_obj_set_pos(card, 18, 70);
    lv_obj_add_style(card, vis.card_style == &s_card_waiting_style ? &s_card_waiting_style : &s_card_cyan_style,
                     LV_PART_MAIN);
    clear_scroll_focus(card);

    char hdr[96];
    snprintf(hdr, sizeof(hdr), "%s  -  %s (%s)", vis.label, item.bot, item.host);
    lv_obj_t *hl = lv_label_create(card);
    lv_label_set_text(hl, hdr);
    lv_obj_set_style_text_font(hl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(hl, lv_color_hex(vis.color), LV_PART_MAIN);
    lv_obj_set_pos(hl, 18, 16);

    lv_obj_t *tl = lv_label_create(card);
    lv_label_set_text(tl, item.title);
    lv_obj_set_width(tl, 408);
    lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(tl, text_font_20(), LV_PART_MAIN);
    lv_obj_set_style_text_color(tl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(tl, 18, 46);

    char el[24];
    format_age_short(item.elapsed_s, el, sizeof(el));
    char meta[288];
    snprintf(meta, sizeof(meta), "State: %s\nAgent: %s\nElapsed: %s\nItem: #%d\nWorkspace: %s",
             item.state[0] ? item.state : vis.label,
             item.agent[0] ? item.agent : "-",
             el,
             item.item_number,
             item.workspace[0] ? item.workspace : "-");
    lv_obj_t *ml = lv_label_create(card);
    lv_label_set_text(ml, meta);
    lv_obj_set_width(ml, 408);
    lv_label_set_long_mode(ml, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(ml, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(ml, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(ml, 18, 134);

    lv_obj_t *cb = make_btn(card, 408, 44, COL_BTN, COL_BORDER,
                            "Close", COL_TEXT, &lv_font_montserrat_16,
                            if_modal_close_cb, this);
    lv_obj_set_pos(cb, 18, 258);
}

void Orca::hideInFlightDetail()
{
    if (_if_modal != nullptr) {
        lv_obj_delete(_if_modal);
        _if_modal = nullptr;
    }
}

void Orca::showConfigSheet()
{
    hideConfigSheet();
    _cfg_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_cfg_overlay);
    lv_obj_set_size(_cfg_overlay, 480, 480);
    lv_obj_set_pos(_cfg_overlay, 0, 0);
    lv_obj_set_style_bg_color(_cfg_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_cfg_overlay, LV_OPA_COVER, LV_PART_MAIN);
    clear_scroll_focus(_cfg_overlay);

    lv_obj_t *cb = make_btn(_cfg_overlay, 72, 40, COL_BTN, COL_BORDER,
                            LV_SYMBOL_LEFT " Back", COL_TEXT, &lv_font_montserrat_14,
                            cfg_close_cb, this);
    lv_obj_set_pos(cb, 10, 8);
    lv_obj_t *ht = lv_label_create(_cfg_overlay);
    lv_label_set_text(ht, "Orca Settings");
    lv_obj_set_style_text_font(ht, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(ht, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(ht, 96, 16);

    lv_obj_t *list = lv_obj_create(_cfg_overlay);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 480, SAFE_BOTTOM_Y - HDR_H);
    lv_obj_set_pos(list, 0, HDR_H);
    lv_obj_add_style(list, &s_list_style, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    int y = 6;
    /* Token card */
    lv_obj_t *tcard = lv_obj_create(list);
    lv_obj_remove_style_all(tcard);
    lv_obj_set_size(tcard, CARD_W, 96);
    lv_obj_set_pos(tcard, CARD_X, y);
    lv_obj_add_style(tcard, &s_card_style, LV_PART_MAIN);
    _cfg_tok_lbl = lv_label_create(tcard);
    lv_obj_set_style_text_font(_cfg_tok_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(_cfg_tok_lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(_cfg_tok_lbl, 14, 10);
    lv_obj_t *bt1 = make_btn(tcard, 140, 40, COL_CYAN, 0, "Set Token", 0x06101B,
                             &lv_font_montserrat_14, cfg_tok_cb, this);
    lv_obj_set_pos(bt1, 14, 42);
    lv_obj_t *bt2 = make_btn(tcard, 140, 40, COL_BTN, COL_BORDER, "Import SD", COL_TEXT,
                             &lv_font_montserrat_14, cfg_sd_cb, this);
    lv_obj_set_pos(bt2, 162, 42);
    lv_obj_t *bt3 = make_btn(tcard, 132, 40, 0x2B2028, COL_ERR, "Clear", COL_ERR,
                             &lv_font_montserrat_14, cfg_tok_clear_cb, this);
    lv_obj_set_pos(bt3, 310, 42);
    y += 104;

    /* Server card */
    lv_obj_t *scard = lv_obj_create(list);
    lv_obj_remove_style_all(scard);
    lv_obj_set_size(scard, CARD_W, 92);
    lv_obj_set_pos(scard, CARD_X, y);
    lv_obj_add_style(scard, &s_card_style, LV_PART_MAIN);
    _cfg_srv_lbl = lv_label_create(scard);
    lv_obj_set_width(_cfg_srv_lbl, 428);
    lv_label_set_long_mode(_cfg_srv_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(_cfg_srv_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_cfg_srv_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(_cfg_srv_lbl, 14, 12);
    lv_obj_t *bh = make_btn(scard, 140, 38, COL_BTN, COL_BORDER, "Host", COL_TEXT,
                            &lv_font_montserrat_14, cfg_host_cb, this);
    lv_obj_set_pos(bh, 14, 42);
    lv_obj_t *bp = make_btn(scard, 140, 38, COL_BTN, COL_BORDER, "Port", COL_TEXT,
                            &lv_font_montserrat_14, cfg_port_cb, this);
    lv_obj_set_pos(bp, 162, 42);
    lv_obj_t *bi = make_btn(scard, 132, 38, COL_BTN, COL_BORDER, "IP", COL_TEXT,
                            &lv_font_montserrat_14, cfg_ip_cb, this);
    lv_obj_set_pos(bi, 310, 42);
    y += 100;

    /* Toggle switches */
    auto add_switch_row = [&](const char *label, lv_obj_t *&sw_out) {
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, CARD_W, 46);
        lv_obj_set_pos(row, CARD_X, y);
        lv_obj_add_style(row, &s_card_style, LV_PART_MAIN);
        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, label);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 14, 0);
        sw_out = lv_switch_create(row);
        lv_obj_set_size(sw_out, 52, 26);
        lv_obj_align(sw_out, LV_ALIGN_RIGHT_MID, -14, 0);
        lv_obj_add_event_cb(sw_out, cfg_flag_cb, LV_EVENT_VALUE_CHANGED, this);
        y += 52;
    };
    add_switch_row("Alert Chime (ES8311)", _cfg_chime_sw);
    add_switch_row("Background Poll (30s / 60s)", _cfg_bg_sw);
    add_switch_row("Exclude XRG PC work bots", _cfg_xrg_sw);
    add_switch_row("Auto-enable Tailscale", _cfg_autots_sw);

    /* Health & utility buttons */
    lv_obj_t *hcard = lv_obj_create(list);
    lv_obj_remove_style_all(hcard);
    lv_obj_set_size(hcard, CARD_W, 108);
    lv_obj_set_pos(hcard, CARD_X, y);
    lv_obj_add_style(hcard, &s_card_style, LV_PART_MAIN);
    _cfg_health_lbl = lv_label_create(hcard);
    lv_obj_set_width(_cfg_health_lbl, 428);
    lv_label_set_long_mode(_cfg_health_lbl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(_cfg_health_lbl, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_cfg_health_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
    lv_obj_set_pos(_cfg_health_lbl, 14, 10);
    lv_obj_t *htest = make_btn(hcard, 140, 38, COL_CARD_ALT, COL_CYAN, "Health Test", COL_CYAN,
                               &lv_font_montserrat_14, cfg_health_cb, this);
    lv_obj_set_pos(htest, 14, 56);
    lv_obj_t *ctest = make_btn(hcard, 140, 38, COL_BTN, COL_BORDER, "Test Chime", COL_TEXT,
                               &lv_font_montserrat_14, cfg_chime_test_cb, this);
    lv_obj_set_pos(ctest, 162, 56);
    lv_obj_t *wbtn = make_btn(hcard, 132, 38, COL_BTN, COL_BORDER, "WLAN", COL_TEXT,
                              &lv_font_montserrat_14, cfg_wlan_cb, this);
    lv_obj_set_pos(wbtn, 310, 56);

    updateConfigSheet();
}

void Orca::updateConfigSheet()
{
    if (!_cfg_overlay || !_snap) {
        return;
    }
    char buf[128];
    snprintf(buf, sizeof(buf), "Token: %s", _snap->token_hint[0] ? _snap->token_hint : "Not set");
    lv_label_set_text(_cfg_tok_lbl, buf);

    snprintf(buf, sizeof(buf), "%s:%u  (%s)", _snap->host, static_cast<unsigned>(_snap->port),
             _snap->fallback_ip);
    lv_label_set_text(_cfg_srv_lbl, buf);

    auto set_sw = [](lv_obj_t *sw, bool on) {
        if (!sw) {
            return;
        }
        if (on) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(sw, LV_STATE_CHECKED);
        }
    };
    set_sw(_cfg_chime_sw, _snap->chime_enabled);
    set_sw(_cfg_bg_sw, _snap->bg_poll_enabled);
    set_sw(_cfg_xrg_sw, _snap->exclude_xrg);
    set_sw(_cfg_autots_sw, _snap->auto_ts);

    if (_cfg_health_lbl) {
        if (_snap->health_summary[0]) {
            char hbuf[208];
            snprintf(hbuf, sizeof(hbuf), "%s  -  %s", _snap->health_summary, _snap->health_detail);
            lv_label_set_text(_cfg_health_lbl, hbuf);
            lv_obj_set_style_text_color(
                _cfg_health_lbl,
                lv_color_hex(_snap->health_state == ORCA_HEALTH_OK ? COL_GREEN :
                             _snap->health_state == ORCA_HEALTH_ERROR ? COL_ERR : COL_AMBER),
                LV_PART_MAIN);
        } else {
            lv_label_set_text(_cfg_health_lbl, "Bridge health: tap Health Test");
            lv_obj_set_style_text_color(_cfg_health_lbl, lv_color_hex(COL_MUTED), LV_PART_MAIN);
        }
    }
}

void Orca::hideConfigSheet()
{
    if (_cfg_overlay != nullptr) {
        lv_obj_delete(_cfg_overlay);
        _cfg_overlay = nullptr;
    }
    _cfg_tok_lbl = nullptr;
    _cfg_srv_lbl = nullptr;
    _cfg_chime_sw = nullptr;
    _cfg_bg_sw = nullptr;
    _cfg_xrg_sw = nullptr;
    _cfg_autots_sw = nullptr;
    _cfg_health_lbl = nullptr;
}

void Orca::showKeyboard(KbMode mode, const char *title, const char *initial, bool is_secret)
{
    hideKeyboard();
    _kb_mode = mode;

    _kb_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_kb_overlay);
    lv_obj_set_size(_kb_overlay, 480, 480);
    lv_obj_set_pos(_kb_overlay, 0, 0);
    lv_obj_set_style_bg_color(_kb_overlay, lv_color_hex(COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_kb_overlay, LV_OPA_COVER, LV_PART_MAIN);
    clear_scroll_focus(_kb_overlay);

    lv_obj_t *lbl = lv_label_create(_kb_overlay);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_pos(lbl, 14, 14);

    _kb_ta = lv_textarea_create(_kb_overlay);
    lv_obj_set_size(_kb_ta, 456, (mode == KbMode::DraftReply) ? 150 : 62);
    lv_obj_set_pos(_kb_ta, 12, 42);
    lv_textarea_set_one_line(_kb_ta, mode != KbMode::DraftReply);
    lv_textarea_set_password_mode(_kb_ta, is_secret);
    lv_textarea_set_max_length(_kb_ta, mode == KbMode::DraftReply ? ORCA_TEXT_MAX - 1 : 240);
    lv_textarea_set_text(_kb_ta, initial ? initial : "");
    lv_obj_set_style_bg_color(_kb_ta, lv_color_hex(COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_text_color(_kb_ta, lv_color_hex(COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(_kb_ta, text_font_20(), LV_PART_MAIN);
    lv_obj_set_style_border_color(_kb_ta, lv_color_hex(COL_CYAN), LV_PART_MAIN);

    _kb_obj = lv_keyboard_create(_kb_overlay);
    lv_obj_set_size(_kb_obj, 480, 240);
    lv_obj_set_pos(_kb_obj, 0, SAFE_BOTTOM_Y - 240);
    configure_ascii_keyboard(_kb_obj);
    lv_keyboard_set_textarea(_kb_obj, _kb_ta);
    lv_obj_add_event_cb(_kb_obj, kb_event_cb, LV_EVENT_ALL, this);
}

void Orca::hideKeyboard()
{
    if (_kb_overlay != nullptr) {
        lv_obj_delete(_kb_overlay);
        _kb_overlay = nullptr;
    }
    _kb_ta = nullptr;
    _kb_obj = nullptr;
    _kb_mode = KbMode::None;
}

void Orca::commitKeyboard()
{
    if (!_kb_ta) {
        hideKeyboard();
        return;
    }
    const char *txt = lv_textarea_get_text(_kb_ta);
    switch (_kb_mode) {
    case KbMode::Token:
        (void)orca_backend_save_token(txt);
        break;
    case KbMode::Host:
        (void)orca_backend_save_server(txt, 0, nullptr);
        break;
    case KbMode::Port: {
        const long p = strtol(txt, nullptr, 10);
        if (p > 0 && p <= 65535) {
            (void)orca_backend_save_server(nullptr, static_cast<uint16_t>(p), nullptr);
        }
        break;
    }
    case KbMode::Ip:
        (void)orca_backend_save_server(nullptr, 0, txt);
        break;
    case KbMode::DraftReply:
        if (_has_active_ask) {
            orca_backend_update_draft(_active_ask.uid, _active_ask.question_event_id, txt, false);
        }
        break;
    default:
        break;
    }
    hideKeyboard();
    updateConfigSheet();
}

void Orca::showNotice(const char *msg, bool is_error)
{
    if (!_notice_bar || !_notice_lbl || !msg || !msg[0]) {
        return;
    }
    lv_label_set_text(_notice_lbl, msg);
    lv_obj_set_style_bg_color(_notice_bar, lv_color_hex(is_error ? 0x361B20 : 0x16324A), LV_PART_MAIN);
    lv_obj_set_style_border_color(_notice_bar, lv_color_hex(is_error ? COL_ERR : COL_CYAN), LV_PART_MAIN);
    lv_obj_clear_flag(_notice_bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_notice_bar);
    _notice_hide_tick = lv_tick_get() + 3000;
}

void Orca::tick()
{
    if (!_snap || !_root) {
        return;
    }
    orca_backend_get_snapshot(_snap);
    updateTimerRate(_snap->composer);

    if (_notice_hide_tick != 0 &&
            static_cast<int32_t>(lv_tick_get() - _notice_hide_tick) >= 0) {
        _notice_hide_tick = 0;
        if (_notice_bar) {
            lv_obj_add_flag(_notice_bar, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (_snap->notice_rev != _last_notice_rev) {
        _last_notice_rev = _snap->notice_rev;
        if (_snap->notice_msg[0]) {
            showNotice(_snap->notice_msg, _snap->notice_is_error);
        }
    }

    if (!_rendered_once || _rendered_has_token != _snap->has_token) {
        _rendered_has_token = _snap->has_token;
        if (_snap->has_token) {
            lv_obj_add_flag(_setup_view, LV_OBJ_FLAG_HIDDEN);
            switchTab(_active_tab);
        } else {
            lv_obj_clear_flag(_setup_view, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(_ny_list, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(_if_list, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (!_rendered_once || _snap->lists_rev != _last_lists_rev) {
        _last_lists_rev = _snap->lists_rev;
        updateHeader(*_snap);
        if (_snap->has_token) {
            partitionInFlight();
            reconcileNeedsYou(*_snap);
            reconcileInFlight(*_snap);
        }
    } else {
        updateLinkDot(*_snap);
    }

    if (_snap->reply_sent_rev != _last_reply_sent_rev) {
        _last_reply_sent_rev = _snap->reply_sent_rev;
        if (_detail_overlay != nullptr) {
            hideAskDetail();
        }
    }

    if (_detail_overlay != nullptr) {
        if (_snap->detail_rev != _last_detail_rev) {
            _last_detail_rev = _snap->detail_rev;
            if (_snap->detail_loaded && orca_backend_get_detail(_detail)) {
                rebuildAskDetailBody();
                if (_detail_full_btn) {
                    lv_obj_add_flag(_detail_full_btn, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
        if (_snap->composer_rev != _last_composer_rev) {
            _last_composer_rev = _snap->composer_rev;
            rebuildDetailComposer(*_snap);
        }
        if (_snap->composer == ORCA_COMPOSER_RECORDING) {
            if (_rec_timer_lbl) {
                char tb[16];
                format_timer_ms(_snap->elapsed_ms, tb, sizeof(tb));
                lv_label_set_text(_rec_timer_lbl, tb);
            }
            memmove(_wave_hist, _wave_hist + 1, WAVE_BAR_COUNT - 1);
            _wave_hist[WAVE_BAR_COUNT - 1] = _snap->audio_level;
            for (size_t i = 0; i < WAVE_BAR_COUNT; ++i) {
                if (_wave_bars[i]) {
                    const int h = 6 + (_wave_hist[i] * 26) / 100;
                    lv_obj_set_height(_wave_bars[i], h);
                    lv_obj_set_y(_wave_bars[i], 38 - h / 2);
                }
            }
        } else if (_snap->composer == ORCA_COMPOSER_TRANSCRIBING) {
            if (_stt_stage_lbl) {
                const char *st = "Connecting to Jot...";
                if (_snap->progress_stage == ORCA_STT_STAGE_UPLOADING) {
                    st = "Uploading audio...";
                } else if (_snap->progress_stage == ORCA_STT_STAGE_TRANSCRIBING) {
                    st = "Transcribing...";
                }
                lv_label_set_text(_stt_stage_lbl, st);
            }
            if (_stt_bar) {
                lv_bar_set_value(_stt_bar, _snap->progress_pct, LV_ANIM_OFF);
            }
        }
    }

    if (_snap->health_rev != _last_health_rev) {
        _last_health_rev = _snap->health_rev;
        updateConfigSheet();
    }

    _rendered_once = true;
}

/* ===== Static Callbacks ===== */

void Orca::timer_cb(lv_timer_t *t)
{
    auto *self = static_cast<Orca *>(lv_timer_get_user_data(t));
    if (self) {
        self->tick();
    }
}

void Orca::back_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->back();
    }
}

void Orca::tab_ny_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->switchTab(Tab::NeedsYou);
    }
}

void Orca::tab_if_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->switchTab(Tab::InFlight);
    }
}

void Orca::refresh_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_refresh_now();
}

void Orca::gear_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->showConfigSheet();
    }
}

void Orca::ask_card_cb(lv_event_t *e)
{
    const size_t idx = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    if (_instance && _instance->_asks && _instance->_snap && idx < _instance->_snap->needs_you_len) {
        _instance->showAskDetail(_instance->_asks[idx]);
    }
}

void Orca::if_card_cb(lv_event_t *e)
{
    const size_t idx = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    if (_instance && _instance->_inflight && idx < _instance->_active_if_count) {
        const size_t src = _instance->_active_if_idx[idx];
        if (src < _instance->_inflight_total) {
            _instance->showInFlightDetail(_instance->_inflight[src]);
        }
    }
}

void Orca::wait_toggle_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }
    self->_waiting_expanded = !self->_waiting_expanded;
    self->reconcileWaitingRollout(self->_wait_anchor_y);
}

void Orca::wait_card_cb(lv_event_t *e)
{
    const size_t idx = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    if (_instance && _instance->_inflight && idx < _instance->_waiting_if_count) {
        const size_t src = _instance->_waiting_if_idx[idx];
        if (src < _instance->_inflight_total) {
            _instance->showInFlightDetail(_instance->_inflight[src]);
        }
    }
}

void Orca::opt_btn_cb(lv_event_t *e)
{
    auto *ref = static_cast<DecisionOptRef *>(lv_event_get_user_data(e));
    if (!ref || !ref->self || !ref->self->_has_active_ask) {
        return;
    }
    Orca *self = ref->self;
    const uint8_t d = ref->dec_idx;
    const uint8_t r = ref->rep_idx;
    if (d >= self->_active_ask.decision_count || r >= self->_active_ask.decisions[d].reply_count) {
        return;
    }
    const uint8_t bit = static_cast<uint8_t>(1U << r);
    /* Decision #4: 2-TAP SELECT ONLY — NEVER auto-send on first tap! */
    if (self->_active_ask.decisions[d].multi) {
        self->_selected_mask[d] ^= bit;
    } else {
        if (self->_selected_mask[d] == bit) {
            self->_selected_mask[d] = 0;
        } else {
            self->_selected_mask[d] = bit;
        }
    }
    self->updateAskConfirmBar();
}

void Orca::confirm_cancel_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        memset(self->_selected_mask, 0, sizeof(self->_selected_mask));
        self->updateAskConfirmBar();
    }
}

void Orca::confirm_send_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->sendSelectedOptions();
    }
}

void Orca::detail_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->back();
    }
}

void Orca::detail_full_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self && self->_has_active_ask) {
        orca_backend_load_detail(self->_active_ask.uid);
    }
}

void Orca::if_modal_close_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->hideInFlightDetail();
    }
}

void Orca::speak_btn_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self && self->_has_active_ask) {
        orca_backend_record_start(self->_active_ask.uid, self->_active_ask.question_event_id);
    }
}

void Orca::type_btn_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self && self->_has_active_ask) {
        self->showKeyboard(KbMode::DraftReply, "Type Reply",
                           self->_snap ? self->_snap->draft_text : "", false);
    }
}

void Orca::rec_stop_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_record_stop();
}

void Orca::rec_cancel_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_record_cancel();
}

void Orca::op_cancel_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_cancel_op();
}

void Orca::review_edit_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->showKeyboard(KbMode::DraftReply, "Edit Reply",
                           self->_snap ? self->_snap->draft_text : "", false);
    }
}

void Orca::review_rerecord_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self && self->_has_active_ask) {
        orca_backend_discard_draft();
        orca_backend_record_start(self->_active_ask.uid, self->_active_ask.question_event_id);
    }
}

void Orca::review_send_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_send_draft_reply();
}

void Orca::err_retry_stt_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_retry_transcribe();
}

void Orca::err_retry_send_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_send_draft_reply();
}

void Orca::err_back_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (!self || !self->_snap) {
        return;
    }
    if (self->_snap->composer == ORCA_COMPOSER_ERROR_TRANSCRIBE) {
        orca_backend_discard_draft();
    } else {
        orca_backend_back_to_review();
    }
}

void Orca::cfg_close_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->hideConfigSheet();
    }
}

void Orca::cfg_tok_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        self->showKeyboard(KbMode::Token, "ORCA_BRIDGE_TOKEN", "", true);
    }
}

void Orca::cfg_tok_clear_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    (void)orca_backend_clear_token();
    if (self) {
        self->updateConfigSheet();
    }
}

void Orca::cfg_sd_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_import_sd();
}

void Orca::cfg_host_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self && self->_snap) {
        self->showKeyboard(KbMode::Host, "Bridge Host", self->_snap->host, false);
    }
}

void Orca::cfg_port_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self && self->_snap) {
        char pbuf[12];
        snprintf(pbuf, sizeof(pbuf), "%u", static_cast<unsigned>(self->_snap->port));
        self->showKeyboard(KbMode::Port, "Bridge Port", pbuf, false);
    }
}

void Orca::cfg_ip_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self && self->_snap) {
        self->showKeyboard(KbMode::Ip, "Fallback Tailscale IP", self->_snap->fallback_ip, false);
    }
}

void Orca::cfg_flag_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }
    const bool chime = self->_cfg_chime_sw && lv_obj_has_state(self->_cfg_chime_sw, LV_STATE_CHECKED);
    const bool bg = self->_cfg_bg_sw && lv_obj_has_state(self->_cfg_bg_sw, LV_STATE_CHECKED);
    const bool xrg = self->_cfg_xrg_sw && lv_obj_has_state(self->_cfg_xrg_sw, LV_STATE_CHECKED);
    const bool ats = self->_cfg_autots_sw && lv_obj_has_state(self->_cfg_autots_sw, LV_STATE_CHECKED);
    (void)orca_backend_set_flags(ats, chime, bg, xrg);
}

void Orca::cfg_health_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_request_health_check();
}

void Orca::cfg_chime_test_cb(lv_event_t *e)
{
    (void)e;
    orca_backend_test_chime();
}

void Orca::cfg_wlan_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (self) {
        (void)jot_open_wlan_settings(self->getId());
    }
}

void Orca::kb_event_cb(lv_event_t *e)
{
    auto *self = static_cast<Orca *>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        self->commitKeyboard();
    } else if (code == LV_EVENT_CANCEL) {
        self->hideKeyboard();
    }
}

} // namespace esp_brookesia::apps

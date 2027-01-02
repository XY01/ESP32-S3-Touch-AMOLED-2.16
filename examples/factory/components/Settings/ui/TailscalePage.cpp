/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "TailscalePage.hpp"

#include <cstdio>
#include <cstring>

#include "../Settings.hpp"
#include "net_session.h"
#include "power_service.h"
#include "tailscale_service.hpp"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:TailscalePage"
#include "esp_lib_utils.h"

namespace esp_brookesia::apps {

namespace {

constexpr uint32_t COLOR_OK = 0x5CE07E;
constexpr uint32_t COLOR_WARN = 0xFFAC62;
constexpr uint32_t COLOR_ERR = 0xF06A6A;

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

lv_obj_t *getValueLabel(lv_obj_t *row)
{
    if (row == nullptr) {
        return nullptr;
    }
    const uint32_t child_count = lv_obj_get_child_count(row);
    return child_count > 0 ? lv_obj_get_child(row, static_cast<int32_t>(child_count - 1)) : nullptr;
}

lv_obj_t *addActionValueRow(
    lv_obj_t *list, const char *name, const char *value,
    lv_style_t &row_style, lv_style_t &pressed_style,
    lv_event_cb_t cb, void *user_data, lv_obj_t **out_value_label)
{
    lv_obj_t *row = lv_list_add_button(list, nullptr, nullptr);
    lv_obj_add_style(row, &row_style, LV_PART_MAIN);
    lv_obj_add_style(row, &pressed_style, LV_STATE_PRESSED);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *name_label = lv_label_create(row);
    lv_label_set_text(name_label, name);
    lv_label_set_long_mode(name_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(name_label, 1);
    lv_obj_set_style_text_font(name_label, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(name_label, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);

    lv_obj_t *val_label = lv_label_create(row);
    lv_label_set_text(val_label, value);
    lv_label_set_long_mode(val_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(val_label, lv_pct(52));
    lv_obj_set_style_text_align(val_label, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_obj_set_style_text_font(val_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(val_label, lv_color_hex(settings_ui::COLOR_SECONDARY_TEXT), LV_PART_MAIN);

    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    if (out_value_label != nullptr) {
        *out_value_label = val_label;
    }
    return row;
}

lv_obj_t *addSwitchRow(
    lv_obj_t *list, const char *title, lv_style_t &row_style,
    lv_event_cb_t switch_cb, void *user_data, lv_obj_t **out_switch)
{
    lv_obj_t *row = lv_list_add_button(list, nullptr, title);
    lv_obj_add_style(row, &row_style, LV_PART_MAIN);
    settings_ui::use_ellipsis_for_button_label(row);

    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 64, 36);
    lv_obj_set_ext_click_area(sw, 6);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x3B424F), LV_PART_MAIN);
    lv_obj_set_style_bg_color(
        sw, lv_color_hex(0x167EBD),
        static_cast<lv_style_selector_t>(LV_PART_INDICATOR) | static_cast<lv_style_selector_t>(LV_STATE_CHECKED));
    lv_obj_add_event_cb(sw, switch_cb, LV_EVENT_VALUE_CHANGED, user_data);

    // Allow tapping anywhere on the row to toggle the switch.
    lv_obj_add_event_cb(row, [](lv_event_t *e) {
        if (lv_event_get_target_obj(e) != lv_event_get_current_target_obj(e)) {
            return;
        }
        auto *target_sw = static_cast<lv_obj_t *>(lv_event_get_user_data(e));
        if (target_sw == nullptr || lv_obj_has_state(target_sw, LV_STATE_DISABLED)) {
            return;
        }
        if (lv_obj_has_state(target_sw, LV_STATE_CHECKED)) {
            lv_obj_remove_state(target_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_add_state(target_sw, LV_STATE_CHECKED);
        }
        lv_obj_send_event(target_sw, LV_EVENT_VALUE_CHANGED, nullptr);
    }, LV_EVENT_CLICKED, sw);

    if (out_switch != nullptr) {
        *out_switch = sw;
    }
    return row;
}

} // namespace

TailscalePage *TailscalePage::_instance = nullptr;

TailscalePage *TailscalePage::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new TailscalePage(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

TailscalePage::TailscalePage(bool use_status_bar, bool use_navigation_bar)
    : App("Tailscale", nullptr, true, use_status_bar, use_navigation_bar)
{
}

TailscalePage::~TailscalePage()
{
}

bool TailscalePage::run()
{
    ESP_UTILS_LOGD("TailscalePage Run");
    if (page_root != nullptr) {
        close();
    }
    createUi();
    refreshValues();
    refresh_timer = lv_timer_create(refreshTimerCallback, 500, this);
    return refresh_timer != nullptr;
}

bool TailscalePage::back()
{
    ESP_UTILS_LOGD("TailscalePage Back");
    if (reset_dialog.visible()) {
        lv_obj_add_flag(reset_dialog.root, LV_OBJ_FLAG_HIDDEN);
        return true;
    }
    if (clear_key_dialog.visible()) {
        lv_obj_add_flag(clear_key_dialog.root, LV_OBJ_FLAG_HIDDEN);
        return true;
    }
    if (qr_overlay != nullptr && !lv_obj_has_flag(qr_overlay, LV_OBJ_FLAG_HIDDEN)) {
        closeQrOverlay();
        return true;
    }
    if (edit_field != EditField::NONE) {
        closeEditor();
        return true;
    }
    Settings::requestInstance()->showRootPage();
    return true;
}

bool TailscalePage::close()
{
    ESP_UTILS_LOGD("TailscalePage Close");
    power_service_set_inhibit(POWER_INHIBIT_QR_LOGIN, false);
    if (refresh_timer != nullptr) {
        lv_timer_delete(refresh_timer);
        refresh_timer = nullptr;
    }
    if (page_root != nullptr) {
        lv_obj_delete(page_root);
        page_root = nullptr;
        list = nullptr;
        enable_switch = nullptr;
        autostart_switch = nullptr;
        status_value = nullptr;
        ip_value = nullptr;
        peers_value = nullptr;
        login_qr_row = nullptr;
        auth_key_value = nullptr;
        device_name_value = nullptr;
        sd_import_value = nullptr;
        editor_title = nullptr;
        editor_ta = nullptr;
        editor_kb = nullptr;
        qr_overlay = nullptr;
        qr_widget = nullptr;
        qr_url_label = nullptr;
        reset_dialog = {};
        clear_key_dialog = {};
        edit_field = EditField::NONE;
        current_qr_url[0] = '\0';
        settings_ui::reset_list_styles(style_list, style_row, style_section, style_pressed);
    }
    return true;
}

void TailscalePage::createUi()
{
    lv_obj_clean(lv_screen_active());

    page_root = settings_ui::create_page(lv_screen_active());
    settings_ui::create_header(page_root, "Tailscale", [](lv_event_t *e) {
        auto *self = static_cast<TailscalePage *>(lv_event_get_user_data(e));
        if (self != nullptr) {
            lv_async_call([](void *param) {
                static_cast<TailscalePage *>(param)->back();
            }, self);
        }
    }, this);

    settings_ui::init_list_styles(style_list, style_row, style_section, style_pressed);
    list = settings_ui::create_content_list(page_root);
    lv_obj_add_style(list, &style_list, LV_PART_MAIN);

    // --- Connection section ---
    settings_ui::add_section(list, "Connection (On-Demand)", style_section);
    addSwitchRow(list, "Tailscale VPN", style_row, [](lv_event_t *e) {
        auto *self = static_cast<TailscalePage *>(lv_event_get_user_data(e));
        if (self == nullptr || self->syncing_switches) {
            return;
        }
        lv_obj_t *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
        const bool checked = lv_obj_has_state(sw, LV_STATE_CHECKED);
        if (checked) {
            (void)net_session_acquire(NET_CLIENT_MANUAL_TS, NET_LEVEL_TAILSCALE);
        } else {
            (void)net_session_release(NET_CLIENT_MANUAL_TS, 0);
        }
        self->refreshValues();
    }, this, &enable_switch);

    status_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Status", "Off", style_row));
    ip_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Tailnet IP", "--", style_row));
    peers_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Peers", "--", style_row));

    login_qr_row = lv_list_add_button(list, LV_SYMBOL_WIFI, "Show Login QR Code");
    lv_obj_add_style(login_qr_row, &style_row, LV_PART_MAIN);
    lv_obj_add_style(login_qr_row, &style_pressed, LV_STATE_PRESSED);
    settings_ui::use_ellipsis_for_button_label(login_qr_row);
    lv_obj_set_style_text_color(login_qr_row, lv_color_hex(settings_ui::COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_add_event_cb(login_qr_row, [](lv_event_t *e) {
        auto *self = static_cast<TailscalePage *>(lv_event_get_user_data(e));
        if (self == nullptr) {
            return;
        }
        brookesia::tailscale_service::Snapshot snap = {};
        if (brookesia::tailscale_service::get_snapshot(snap) && snap.auth_url[0] != '\0') {
            self->openQrOverlay(snap.auth_url);
        }
    }, LV_EVENT_CLICKED, this);
    lv_obj_add_flag(login_qr_row, LV_OBJ_FLAG_HIDDEN);

    // --- Configuration section ---
    settings_ui::add_section(list, "Configuration (NVS)", style_section);
    addActionValueRow(list, "Auth Key", "Not set (QR)", style_row, style_pressed, [](lv_event_t *e) {
        static_cast<TailscalePage *>(lv_event_get_user_data(e))->openEditor(EditField::AUTH_KEY);
    }, this, &auth_key_value);

    addActionValueRow(list, "Device Name", "--", style_row, style_pressed, [](lv_event_t *e) {
        static_cast<TailscalePage *>(lv_event_get_user_data(e))->openEditor(EditField::DEVICE_NAME);
    }, this, &device_name_value);

    addSwitchRow(list, "Start on boot", style_row, [](lv_event_t *e) {
        auto *self = static_cast<TailscalePage *>(lv_event_get_user_data(e));
        if (self == nullptr || self->syncing_switches) {
            return;
        }
        lv_obj_t *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
        const bool checked = lv_obj_has_state(sw, LV_STATE_CHECKED);
        brookesia::tailscale_service::set_auto_start(checked);
        net_session_notify_autostart_changed(checked);
        self->refreshValues();
    }, this, &autostart_switch);

    addActionValueRow(list, "Import from SD", "tailscale.cfg", style_row, style_pressed, [](lv_event_t *e) {
        auto *self = static_cast<TailscalePage *>(lv_event_get_user_data(e));
        if (self == nullptr) {
            return;
        }
        char summary[64] = {};
        const esp_err_t err = brookesia::tailscale_service::import_config_from_sd(summary, sizeof(summary));
        if (self->sd_import_value != nullptr) {
            lv_label_set_text(self->sd_import_value, summary[0] ? summary : (err == ESP_OK ? "Imported" : "Failed"));
            lv_obj_set_style_text_color(
                self->sd_import_value,
                lv_color_hex(err == ESP_OK ? COLOR_OK : COLOR_WARN),
                LV_PART_MAIN);
        }
        self->refreshValues();
    }, this, &sd_import_value);

    // --- Maintenance section ---
    settings_ui::add_section(list, "Maintenance", style_section);
    addActionValueRow(list, "Clear Auth Key", "Use QR login", style_row, style_pressed, [](lv_event_t *e) {
        static_cast<TailscalePage *>(lv_event_get_user_data(e))->openClearKeyConfirmation();
    }, this, nullptr);

    addActionValueRow(list, "Reset Node Keys", "Re-register", style_row, style_pressed, [](lv_event_t *e) {
        static_cast<TailscalePage *>(lv_event_get_user_data(e))->openResetConfirmation();
    }, this, nullptr);

    // --- On-screen keyboard editor widgets (hidden until opened) ---
    lv_obj_update_layout(page_root);
    constexpr lv_coord_t title_top = settings_ui::PAGE_HEADER_HEIGHT + 6;
    constexpr lv_coord_t input_top = title_top + 32;
    constexpr lv_coord_t input_height = 52;
    constexpr lv_coord_t keyboard_top = input_top + input_height + 8;
    const lv_coord_t content_width = lv_obj_get_content_width(page_root) - 2 * settings_ui::PAGE_HORIZONTAL_MARGIN;
    const lv_coord_t keyboard_height =
        lv_obj_get_content_height(page_root) - keyboard_top - settings_ui::CONTENT_BOTTOM_MARGIN;

    editor_title = lv_label_create(page_root);
    lv_label_set_long_mode(editor_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(editor_title, content_width, 28);
    lv_obj_set_style_text_font(editor_title, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(editor_title, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);
    lv_obj_align(editor_title, LV_ALIGN_TOP_MID, 0, title_top);
    lv_obj_add_flag(editor_title, LV_OBJ_FLAG_HIDDEN);

    editor_ta = lv_textarea_create(page_root);
    lv_obj_add_flag(editor_ta, LV_OBJ_FLAG_HIDDEN);
    lv_textarea_set_one_line(editor_ta, true);
    lv_obj_set_size(editor_ta, content_width, input_height);
    lv_obj_align(editor_ta, LV_ALIGN_TOP_MID, 0, input_top);
    lv_textarea_set_max_length(editor_ta, 127);
    lv_obj_set_style_bg_color(editor_ta, lv_color_hex(settings_ui::COLOR_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(editor_ta, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(editor_ta, lv_color_hex(settings_ui::COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_border_width(editor_ta, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(editor_ta, 12, LV_PART_MAIN);
    lv_obj_set_style_radius(editor_ta, 10, LV_PART_MAIN);
    lv_obj_set_style_text_color(editor_ta, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_color(editor_ta, lv_color_hex(settings_ui::COLOR_SECONDARY_TEXT), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_text_font(editor_ta, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_font(editor_ta, &lv_font_montserrat_18, LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_bg_color(editor_ta, lv_color_white(), LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(editor_ta, LV_OPA_COVER, LV_PART_CURSOR);

    editor_kb = lv_keyboard_create(page_root);
    lv_obj_add_flag(editor_kb, LV_OBJ_FLAG_HIDDEN);
    configure_ascii_keyboard(editor_kb);
    lv_obj_set_size(editor_kb, lv_obj_get_content_width(page_root) - 16, keyboard_height);
    lv_obj_align(editor_kb, LV_ALIGN_TOP_MID, 0, keyboard_top);
    lv_obj_set_style_pad_all(editor_kb, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_row(editor_kb, 3, LV_PART_MAIN);
    lv_obj_set_style_pad_column(editor_kb, 2, LV_PART_MAIN);
    lv_obj_set_style_border_width(editor_kb, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(editor_kb, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_color(editor_kb, lv_color_hex(0x30333C), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(
        editor_kb, lv_color_hex(0x165378),
        static_cast<lv_style_selector_t>(LV_PART_ITEMS) | static_cast<lv_style_selector_t>(LV_STATE_CHECKED));
    lv_obj_set_style_bg_color(
        editor_kb, lv_color_hex(0x208BC2),
        static_cast<lv_style_selector_t>(LV_PART_ITEMS) | static_cast<lv_style_selector_t>(LV_STATE_PRESSED));
    lv_obj_set_style_text_color(editor_kb, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_text_color(
        editor_kb, lv_color_white(),
        static_cast<lv_style_selector_t>(LV_PART_ITEMS) | static_cast<lv_style_selector_t>(LV_STATE_CHECKED));
    lv_obj_set_style_text_font(editor_kb, &lv_font_montserrat_18, LV_PART_ITEMS);
    lv_obj_set_style_border_width(editor_kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(editor_kb, 8, LV_PART_ITEMS);
    lv_keyboard_set_textarea(editor_kb, editor_ta);
    lv_obj_add_event_cb(editor_kb, kbEventCb, LV_EVENT_READY, this);
    lv_obj_add_event_cb(editor_kb, kbEventCb, LV_EVENT_CANCEL, this);
}

void TailscalePage::refreshTimerCallback(lv_timer_t *timer)
{
    auto *page = static_cast<TailscalePage *>(lv_timer_get_user_data(timer));
    if (page != nullptr) {
        page->refreshValues();
    }
}

void TailscalePage::refreshValues()
{
    if (page_root == nullptr || status_value == nullptr) {
        return;
    }

    brookesia::tailscale_service::Snapshot snap = {};
    if (!brookesia::tailscale_service::get_snapshot(snap)) {
        lv_label_set_text(status_value, "Unavailable");
        return;
    }

    syncing_switches = true;
    if (enable_switch != nullptr) {
        if (snap.enabled) {
            lv_obj_add_state(enable_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(enable_switch, LV_STATE_CHECKED);
        }
        if (snap.state == brookesia::tailscale_service::State::STOPPING) {
            lv_obj_add_state(enable_switch, LV_STATE_DISABLED);
        } else {
            lv_obj_remove_state(enable_switch, LV_STATE_DISABLED);
        }
    }
    if (autostart_switch != nullptr) {
        if (snap.auto_start) {
            lv_obj_add_state(autostart_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(autostart_switch, LV_STATE_CHECKED);
        }
    }
    syncing_switches = false;

    const char *label = brookesia::tailscale_service::state_label(snap.state);
    lv_label_set_text(status_value, label);

    uint32_t status_color = settings_ui::COLOR_SECONDARY_TEXT;
    switch (snap.state) {
    case brookesia::tailscale_service::State::CONNECTED:
        status_color = COLOR_OK;
        break;
    case brookesia::tailscale_service::State::STARTING:
    case brookesia::tailscale_service::State::WAITING_WIFI:
    case brookesia::tailscale_service::State::CONNECTING:
    case brookesia::tailscale_service::State::REGISTERING:
    case brookesia::tailscale_service::State::RECONNECTING:
    case brookesia::tailscale_service::State::NEEDS_LOGIN:
    case brookesia::tailscale_service::State::STOPPING:
        status_color = COLOR_WARN;
        break;
    case brookesia::tailscale_service::State::AUTH_FAILED:
    case brookesia::tailscale_service::State::ERROR:
        status_color = COLOR_ERR;
        break;
    case brookesia::tailscale_service::State::OFF:
    default:
        status_color = settings_ui::COLOR_SECONDARY_TEXT;
        break;
    }
    lv_obj_set_style_text_color(status_value, lv_color_hex(status_color), LV_PART_MAIN);

    if (ip_value != nullptr) {
        if (snap.vpn_ip_str[0] != '\0') {
            lv_label_set_text(ip_value, snap.vpn_ip_str);
            lv_obj_set_style_text_color(ip_value, lv_color_hex(settings_ui::COLOR_ACCENT), LV_PART_MAIN);
        } else {
            lv_label_set_text(ip_value, "--");
            lv_obj_set_style_text_color(ip_value, lv_color_hex(settings_ui::COLOR_SECONDARY_TEXT), LV_PART_MAIN);
        }
    }

    if (peers_value != nullptr) {
        if (snap.state == brookesia::tailscale_service::State::CONNECTED) {
            lv_label_set_text_fmt(peers_value, "%d (%d direct)", snap.peer_count, snap.direct_peer_count);
        } else {
            lv_label_set_text(peers_value, "--");
        }
    }

    if (login_qr_row != nullptr) {
        if (snap.state == brookesia::tailscale_service::State::NEEDS_LOGIN && snap.auth_url[0] != '\0') {
            lv_obj_remove_flag(login_qr_row, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(login_qr_row, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // Auto-dismiss the QR overlay once the user finishes authorizing on their phone.
    if (qr_overlay != nullptr && !lv_obj_has_flag(qr_overlay, LV_OBJ_FLAG_HIDDEN)) {
        if (snap.state == brookesia::tailscale_service::State::CONNECTED || !snap.enabled) {
            closeQrOverlay();
        } else if (snap.state == brookesia::tailscale_service::State::NEEDS_LOGIN &&
                   snap.auth_url[0] != '\0' && strcmp(current_qr_url, snap.auth_url) != 0) {
            openQrOverlay(snap.auth_url);
        }
    }

    if (auth_key_value != nullptr) {
        lv_label_set_text(auth_key_value, snap.has_auth_key ? snap.auth_key_hint : "Not set (QR)");
    }
    if (device_name_value != nullptr) {
        lv_label_set_text(device_name_value, snap.device_name[0] ? snap.device_name : "--");
    }
}

void TailscalePage::openEditor(EditField field)
{
    edit_field = field;
    brookesia::tailscale_service::Config cfg = {};
    brookesia::tailscale_service::get_config(cfg);

    lv_obj_set_style_text_color(editor_title, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);
    if (field == EditField::AUTH_KEY) {
        lv_label_set_text(editor_title, "Tailscale Auth Key");
        lv_textarea_set_max_length(editor_ta, sizeof(cfg.auth_key) - 1);
        lv_textarea_set_placeholder_text(editor_ta, "tskey-auth-... (blank = QR)");
        lv_textarea_set_text(editor_ta, "");
    } else if (field == EditField::DEVICE_NAME) {
        lv_label_set_text(editor_title, "Tailnet Device Name");
        lv_textarea_set_max_length(editor_ta, sizeof(cfg.device_name) - 1);
        lv_textarea_set_placeholder_text(editor_ta, "Blank = default MAC name");
        lv_textarea_set_text(editor_ta, cfg.device_name);
    }

    lv_obj_add_flag(list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(editor_title, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(editor_ta, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_state(editor_ta, LV_STATE_FOCUSED);
    lv_obj_remove_flag(editor_kb, LV_OBJ_FLAG_HIDDEN);
    lv_keyboard_set_mode(editor_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
}

void TailscalePage::closeEditor()
{
    edit_field = EditField::NONE;
    if (editor_kb != nullptr) {
        lv_obj_add_flag(editor_kb, LV_OBJ_FLAG_HIDDEN);
    }
    if (editor_ta != nullptr) {
        lv_obj_add_flag(editor_ta, LV_OBJ_FLAG_HIDDEN);
        lv_textarea_set_text(editor_ta, "");
    }
    if (editor_title != nullptr) {
        lv_obj_add_flag(editor_title, LV_OBJ_FLAG_HIDDEN);
    }
    if (list != nullptr) {
        lv_obj_remove_flag(list, LV_OBJ_FLAG_HIDDEN);
    }
}

void TailscalePage::kbEventCb(lv_event_t *event)
{
    auto *self = static_cast<TailscalePage *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    if (lv_event_get_code(event) == LV_EVENT_CANCEL) {
        self->closeEditor();
        return;
    }

    const char *text = lv_textarea_get_text(self->editor_ta);
    esp_err_t err = ESP_OK;
    if (self->edit_field == EditField::AUTH_KEY) {
        err = brookesia::tailscale_service::set_auth_key(text);
    } else if (self->edit_field == EditField::DEVICE_NAME) {
        err = brookesia::tailscale_service::set_device_name(text);
        if (err == ESP_ERR_INVALID_ARG) {
            lv_label_set_text(self->editor_title, "Use letters, digits, or '-'");
            lv_obj_set_style_text_color(self->editor_title, lv_color_hex(COLOR_WARN), LV_PART_MAIN);
            return;
        }
    }
    if (err != ESP_OK) {
        lv_label_set_text(self->editor_title, "Save to NVS failed");
        lv_obj_set_style_text_color(self->editor_title, lv_color_hex(COLOR_ERR), LV_PART_MAIN);
        return;
    }
    self->closeEditor();
    self->refreshValues();
}

void TailscalePage::openQrOverlay(const char *url)
{
    if (url == nullptr || url[0] == '\0' || page_root == nullptr) {
        return;
    }
    if (qr_overlay == nullptr) {
        qr_overlay = settings_ui::create_page(page_root);
        lv_obj_add_flag(qr_overlay, LV_OBJ_FLAG_CLICKABLE);
        settings_ui::create_header(qr_overlay, "Tailscale Login", [](lv_event_t *e) {
            auto *self = static_cast<TailscalePage *>(lv_event_get_user_data(e));
            if (self != nullptr) {
                self->closeQrOverlay();
            }
        }, this);

        lv_obj_t *qr_frame = lv_obj_create(qr_overlay);
        lv_obj_remove_style_all(qr_frame);
        lv_obj_set_size(qr_frame, 232, 232);
        lv_obj_align(qr_frame, LV_ALIGN_TOP_MID, 0, settings_ui::CONTENT_TOP + 6);
        lv_obj_set_style_bg_color(qr_frame, lv_color_white(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(qr_frame, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(qr_frame, 14, LV_PART_MAIN);
        lv_obj_clear_flag(qr_frame, LV_OBJ_FLAG_SCROLLABLE);

#if LV_USE_QRCODE
        qr_widget = lv_qrcode_create(qr_frame);
        lv_qrcode_set_size(qr_widget, 208);
        lv_qrcode_set_dark_color(qr_widget, lv_color_black());
        lv_qrcode_set_light_color(qr_widget, lv_color_white());
        lv_qrcode_set_quiet_zone(qr_widget, true);
        lv_obj_center(qr_widget);
#else
        lv_obj_t *fallback = lv_label_create(qr_frame);
        lv_label_set_text(fallback, "Open URL below\non phone/PC");
        lv_obj_set_style_text_align(fallback, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_color(fallback, lv_color_black(), LV_PART_MAIN);
        lv_obj_center(fallback);
#endif

        qr_url_label = lv_label_create(qr_overlay);
        lv_obj_set_width(qr_url_label, lv_pct(90));
        lv_label_set_long_mode(qr_url_label, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_align(qr_url_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(qr_url_label, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(qr_url_label, lv_color_hex(settings_ui::COLOR_ACCENT), LV_PART_MAIN);
        lv_obj_align(qr_url_label, LV_ALIGN_TOP_MID, 0, settings_ui::CONTENT_TOP + 250);

        lv_obj_t *hint = lv_label_create(qr_overlay);
        lv_label_set_text(hint, "Scan with phone to authorize this device");
        lv_obj_set_style_text_font(hint, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(hint, lv_color_hex(settings_ui::COLOR_SECONDARY_TEXT), LV_PART_MAIN);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -settings_ui::CONTENT_BOTTOM_MARGIN);
    }

    strlcpy(current_qr_url, url, sizeof(current_qr_url));
#if LV_USE_QRCODE
    if (qr_widget != nullptr) {
        lv_qrcode_update(qr_widget, url, strlen(url));
    }
#endif
    if (qr_url_label != nullptr) {
        lv_label_set_text(qr_url_label, url);
    }
    power_service_set_inhibit(POWER_INHIBIT_QR_LOGIN, true);
    lv_obj_remove_flag(qr_overlay, LV_OBJ_FLAG_HIDDEN);
}

void TailscalePage::closeQrOverlay()
{
    power_service_set_inhibit(POWER_INHIBIT_QR_LOGIN, false);
    if (qr_overlay != nullptr) {
        lv_obj_add_flag(qr_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

void TailscalePage::openClearKeyConfirmation()
{
    if (clear_key_dialog.root == nullptr) {
        clear_key_dialog = settings_ui::create_confirmation(
            page_root,
            "Clear Auth Key?",
            "Removes the saved Tailscale auth key from NVS. Without an auth key, "
            "new registrations use interactive QR code login.",
            "Clear",
            [](lv_event_t *event) {
                auto *page = static_cast<TailscalePage *>(lv_event_get_user_data(event));
                lv_obj_add_flag(page->clear_key_dialog.root, LV_OBJ_FLAG_HIDDEN);
                if (lv_event_get_current_target_obj(event) == page->clear_key_dialog.confirm) {
                    brookesia::tailscale_service::set_auth_key("");
                    page->refreshValues();
                }
            },
            this);
    }
    lv_obj_remove_flag(clear_key_dialog.root, LV_OBJ_FLAG_HIDDEN);
}

void TailscalePage::openResetConfirmation()
{
    if (reset_dialog.root == nullptr) {
        reset_dialog = settings_ui::create_confirmation(
            page_root,
            "Reset Node Keys?",
            "Stops Tailscale and erases stored WireGuard/machine keys and cached "
            "peers from NVS. This device will register as a fresh node next time.",
            "Reset",
            [](lv_event_t *event) {
                auto *page = static_cast<TailscalePage *>(lv_event_get_user_data(event));
                lv_obj_add_flag(page->reset_dialog.root, LV_OBJ_FLAG_HIDDEN);
                if (lv_event_get_current_target_obj(event) == page->reset_dialog.confirm) {
                    brookesia::tailscale_service::reset_keys();
                    page->refreshValues();
                }
            },
            this);
    }
    lv_obj_remove_flag(reset_dialog.root, LV_OBJ_FLAG_HIDDEN);
}

} // namespace esp_brookesia::apps

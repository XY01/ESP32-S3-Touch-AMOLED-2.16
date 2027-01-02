/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "PowerPage.hpp"

#include "../Settings.hpp"
#include "SettingsUI.hpp"
#include "net_session.h"
#include "power_service.h"
#include "system_status.hpp"
#include "tailscale_service.hpp"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:PowerPage"
#include "esp_lib_utils.h"

LV_IMG_DECLARE(battery);

namespace esp_brookesia::apps {

namespace {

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
    lv_obj_set_width(val_label, lv_pct(46));
    lv_obj_set_style_text_align(val_label, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_obj_set_style_text_font(val_label, &lv_font_montserrat_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(val_label, lv_color_hex(settings_ui::COLOR_ACCENT), LV_PART_MAIN);

    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    if (out_value_label != nullptr) {
        *out_value_label = val_label;
    }
    return row;
}

const char *chargeStateText(const brookesia::system_status::Snapshot &snapshot)
{
    if (!snapshot.battery_present) {
        return "No battery";
    }

    switch (snapshot.battery_power_state) {
    case brookesia::system_status::BatteryPowerState::CHARGING:
        switch (snapshot.charger_status) {
        case 1:
            return "Pre-charging";
        case 2:
            return "Charging (CC)";
        case 3:
            return "Charging (CV)";
        default:
            return "Charging";
        }
    case brookesia::system_status::BatteryPowerState::DISCHARGING:
        return snapshot.vbus_present ? "USB Powered" : "Discharging";
    case brookesia::system_status::BatteryPowerState::STANDBY:
        if (snapshot.vbus_present) {
            return snapshot.charger_status == 4 ? "USB (Charged)" : "USB Powered";
        }
        return snapshot.charger_status == 4 ? "Charged" : "Standby";
    case brookesia::system_status::BatteryPowerState::UNKNOWN:
    default:
        if (snapshot.vbus_present) {
            return "USB Powered";
        }
        return snapshot.charger_status == 4 ? "Charged" : "Unknown";
    }
}

} // namespace

PowerPage *PowerPage::_instance = nullptr;

PowerPage *PowerPage::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new PowerPage(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

PowerPage::PowerPage(bool use_status_bar, bool use_navigation_bar)
    : App("Power", nullptr, true, use_status_bar, use_navigation_bar)
{
}

PowerPage::~PowerPage()
{
}

bool PowerPage::run()
{
    ESP_UTILS_LOGD("PowerPage Run");
    if (page_root != nullptr) {
        close();
    }
    lv_obj_clean(lv_screen_active());

    page_root = settings_ui::create_page(lv_screen_active());
    settings_ui::create_header(page_root, "Power & Network", [](lv_event_t *event) {
        (void)event;
        lv_async_call([](void *param) {
            (void)param;
            Settings::requestInstance()->showRootPage();
        }, nullptr);
    });

    settings_ui::init_list_styles(style_list, style_row, style_section, style_pressed);
    list = settings_ui::create_content_list(page_root);
    lv_obj_add_style(list, &style_list, LV_PART_MAIN);

    settings_ui::add_section(list, "Power Saving", style_section);
    addActionValueRow(list, "Screen Timeout",
                      power_service_format_timeout(power_service_get_timeout_sec()),
                      style_row, style_pressed,
                      [](lv_event_t *e) {
                          auto *page = static_cast<PowerPage *>(lv_event_get_user_data(e));
                          (void)power_service_cycle_timeout_sec();
                          if (page != nullptr) {
                              page->refreshValues();
                          }
                      },
                      this, &timeout_value);
    addActionValueRow(list, "Network Policy",
                      net_session_mode_label(net_session_get_mode()),
                      style_row, style_pressed,
                      [](lv_event_t *e) {
                          auto *page = static_cast<PowerPage *>(lv_event_get_user_data(e));
                          const net_mode_t cur = net_session_get_mode();
                          (void)net_session_set_mode(
                              cur == NET_MODE_ON_DEMAND ? NET_MODE_ALWAYS_ON : NET_MODE_ON_DEMAND);
                          if (page != nullptr) {
                              page->refreshValues();
                          }
                      },
                      this, &net_mode_value);
    addActionValueRow(list, "Orca Bg Sync",
                      power_service_bg_mode_label(power_service_get_bg_mode()),
                      style_row, style_pressed,
                      [](lv_event_t *e) {
                          auto *page = static_cast<PowerPage *>(lv_event_get_user_data(e));
                          (void)power_service_cycle_bg_mode();
                          if (page != nullptr) {
                              page->refreshValues();
                          }
                      },
                      this, &bg_sync_value);

    settings_ui::add_section(list, "Battery", style_section);
    percent_value = getValueLabel(
        settings_ui::add_info_row(list, &battery, "Level", "--", style_row)
    );
    charge_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "State", "Measuring...", style_row)
    );
    present_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Present", "Unknown", style_row)
    );

    settings_ui::add_section(list, "Network", style_section);
    wifi_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Wi-Fi", "Disconnected", style_row)
    );
    rssi_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Signal", "--", style_row)
    );
    tailscale_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Tailscale", "Off", style_row)
    );
    leases_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Active Leases", "Idle (Off)", style_row)
    );

    refreshValues();
    refresh_timer = lv_timer_create(refreshTimerCallback, 1000, this);
    return refresh_timer != nullptr;
}

bool PowerPage::back()
{
    ESP_UTILS_LOGD("PowerPage Back");
    Settings::requestInstance()->showRootPage();
    return true;
}

bool PowerPage::close()
{
    ESP_UTILS_LOGD("PowerPage Close");
    if (refresh_timer != nullptr) {
        lv_timer_delete(refresh_timer);
        refresh_timer = nullptr;
    }

    if (page_root != nullptr) {
        lv_obj_delete(page_root);
        page_root = nullptr;
        list = nullptr;
        timeout_value = nullptr;
        net_mode_value = nullptr;
        bg_sync_value = nullptr;
        percent_value = nullptr;
        charge_value = nullptr;
        present_value = nullptr;
        wifi_value = nullptr;
        rssi_value = nullptr;
        tailscale_value = nullptr;
        leases_value = nullptr;
        settings_ui::reset_list_styles(style_list, style_row, style_section, style_pressed);
    }
    return true;
}

void PowerPage::refreshTimerCallback(lv_timer_t *timer)
{
    auto *page = static_cast<PowerPage *>(lv_timer_get_user_data(timer));
    if (page != nullptr) {
        page->refreshValues();
    }
}

void PowerPage::refreshValues()
{
    if (timeout_value != nullptr) {
        lv_label_set_text(timeout_value, power_service_format_timeout(power_service_get_timeout_sec()));
    }
    if (net_mode_value != nullptr) {
        lv_label_set_text(net_mode_value, net_session_mode_label(net_session_get_mode()));
    }
    if (bg_sync_value != nullptr) {
        lv_label_set_text(bg_sync_value, power_service_bg_mode_label(power_service_get_bg_mode()));
    }

    if (percent_value == nullptr || charge_value == nullptr || present_value == nullptr ||
            wifi_value == nullptr || rssi_value == nullptr) {
        return;
    }

    brookesia::system_status::Snapshot snapshot = {};
    if (!brookesia::system_status::get_snapshot(snapshot)) {
        lv_label_set_text(percent_value, "--");
        lv_label_set_text(charge_value, "Unavailable");
        lv_label_set_text(present_value, "Unknown");
        lv_label_set_text(wifi_value, "Unavailable");
        lv_label_set_text(rssi_value, "--");
        return;
    }

    if (!snapshot.battery_valid) {
        lv_label_set_text(percent_value, "--");
        lv_label_set_text(charge_value, "Unknown");
        lv_label_set_text(present_value, "Unknown");
    } else if (!snapshot.battery_present) {
        lv_label_set_text(percent_value, "--");
        lv_label_set_text(charge_value, "No battery");
        lv_label_set_text(present_value, "No");
    } else {
        lv_label_set_text_fmt(percent_value, "%d%%", snapshot.battery_percent);
        lv_label_set_text(charge_value, chargeStateText(snapshot));
        lv_label_set_text(present_value, "Yes");
    }

    if (!snapshot.wifi_enabled) {
        lv_label_set_text(wifi_value, "Off");
        lv_label_set_text(rssi_value, "--");
    } else if (snapshot.wifi_connected) {
        lv_label_set_text(wifi_value, "Connected");
        if (snapshot.wifi_rssi > -127) {
            lv_label_set_text_fmt(rssi_value, "%d dBm", snapshot.wifi_rssi);
        } else {
            lv_label_set_text(rssi_value, "Acquiring...");
        }
    } else {
        lv_label_set_text(wifi_value, "Disconnected");
        lv_label_set_text(rssi_value, "--");
    }

    if (tailscale_value != nullptr) {
        brookesia::tailscale_service::Snapshot ts = {};
        if (!brookesia::tailscale_service::get_snapshot(ts)) {
            lv_label_set_text(tailscale_value, "Unavailable");
        } else if (ts.state == brookesia::tailscale_service::State::CONNECTED && ts.vpn_ip_str[0] != '\0') {
            lv_label_set_text(tailscale_value, ts.vpn_ip_str);
        } else {
            lv_label_set_text(tailscale_value, brookesia::tailscale_service::state_label(ts.state));
        }
    }

    if (leases_value != nullptr) {
        net_session_snapshot_t ns = {};
        if (!net_session_get_snapshot(&ns)) {
            lv_label_set_text(leases_value, "--");
        } else if (ns.active_lease_count > 0) {
            char names[48] = {};
            net_session_format_clients(ns.active_wifi_mask, names, sizeof(names));
            lv_label_set_text_fmt(leases_value, "%u (%s)",
                                  static_cast<unsigned>(ns.active_lease_count), names);
        } else if (ns.state == NET_SESSION_LINGERING) {
            lv_label_set_text_fmt(leases_value, "Linger (%lus)",
                                  static_cast<unsigned long>((ns.linger_remaining_ms + 999) / 1000));
        } else if (ns.mode == NET_MODE_ALWAYS_ON) {
            lv_label_set_text(leases_value, "Always On");
        } else {
            lv_label_set_text(leases_value, "Idle (Off)");
        }
    }
}

} // namespace esp_brookesia::apps

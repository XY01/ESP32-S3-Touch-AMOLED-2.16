/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_brookesia.hpp"
#include "lvgl.h"
#include "SettingsUI.hpp"

namespace esp_brookesia::apps {

class TailscalePage : public systems::phone::App {
public:
    static TailscalePage *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);

    TailscalePage(bool use_status_bar, bool use_navigation_bar);
    ~TailscalePage() override;

    bool run() override;
    bool back() override;
    bool close() override;

private:
    enum class EditField : uint8_t {
        NONE = 0,
        AUTH_KEY,
        DEVICE_NAME,
    };

    static TailscalePage *_instance;

    static void refreshTimerCallback(lv_timer_t *timer);
    static void kbEventCb(lv_event_t *event);

    void createUi();
    void refreshValues();
    void openEditor(EditField field);
    void closeEditor();
    void openQrOverlay(const char *url);
    void closeQrOverlay();
    void openResetConfirmation();
    void openClearKeyConfirmation();

    lv_obj_t *page_root = nullptr;
    lv_obj_t *list = nullptr;
    lv_obj_t *enable_switch = nullptr;
    lv_obj_t *autostart_switch = nullptr;
    lv_obj_t *status_value = nullptr;
    lv_obj_t *ip_value = nullptr;
    lv_obj_t *peers_value = nullptr;
    lv_obj_t *login_qr_row = nullptr;
    lv_obj_t *auth_key_value = nullptr;
    lv_obj_t *device_name_value = nullptr;
    lv_obj_t *sd_import_value = nullptr;

    lv_obj_t *editor_title = nullptr;
    lv_obj_t *editor_ta = nullptr;
    lv_obj_t *editor_kb = nullptr;
    EditField edit_field = EditField::NONE;

    lv_obj_t *qr_overlay = nullptr;
    lv_obj_t *qr_widget = nullptr;
    lv_obj_t *qr_url_label = nullptr;
    char current_qr_url[256] = {};

    settings_ui::Confirmation reset_dialog = {};
    settings_ui::Confirmation clear_key_dialog = {};

    lv_timer_t *refresh_timer = nullptr;
    bool syncing_switches = false;

    lv_style_t style_list = {};
    lv_style_t style_row = {};
    lv_style_t style_section = {};
    lv_style_t style_pressed = {};
};

} // namespace esp_brookesia::apps

/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "orca_backend.h"
#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

class Orca : public systems::phone::App {
public:
    static Orca *requestInstance(bool use_status_bar = false,
                                 bool use_navigation_bar = false);
    ~Orca() override;

protected:
    Orca(bool use_status_bar, bool use_navigation_bar);

    bool run(void) override;
    bool back(void) override;
    bool close(void) override;
    bool init(void) override;
    bool deinit(void) override;
    bool pause(void) override;
    bool resume(void) override;

private:
    static constexpr size_t WAVE_BAR_COUNT = 12;
    static constexpr uint32_t UI_REFRESH_IDLE_MS = 150;
    static constexpr uint32_t UI_REFRESH_ACTIVE_MS = 50;
    static constexpr size_t PREVIEW_MAX_BYTES = 180;

    enum class Tab : uint8_t {
        NeedsYou = 0,
        InFlight,
    };

    enum class KbMode : uint8_t {
        None = 0,
        Token,
        Host,
        Port,
        Ip,
        DraftReply,
    };

    struct RenderedAskCard {
        char uid[ORCA_UID_MAX];
        uint32_t hash;
        int16_t y;
        int16_t h;
        lv_obj_t *card;
        lv_obj_t *meta_lbl;
        lv_obj_t *age_lbl;
        lv_obj_t *chip_lbl;
        lv_obj_t *title_lbl;
        lv_obj_t *gist_lbl;
    };

    struct RenderedInFlightCard {
        char id[ORCA_UID_MAX];
        uint32_t hash;
        int16_t y;
        int16_t h;
        lv_obj_t *card;
        lv_obj_t *badge_dot;
        lv_obj_t *badge_pill;
        lv_obj_t *meta_lbl;
        lv_obj_t *elapsed_lbl;
        lv_obj_t *title_lbl;
        lv_obj_t *sub_lbl;
    };

    struct DecisionOptRef {
        uint8_t dec_idx;
        uint8_t rep_idx;
        lv_obj_t *btn;
        Orca *self;
    };

    static Orca *_instance;

    orca_snapshot_t *_snap = nullptr;
    orca_ask_item_t *_asks = nullptr;
    orca_in_flight_item_t *_inflight = nullptr;
    orca_ask_detail_t *_detail = nullptr;

    /* Root & top header */
    lv_obj_t *_root = nullptr;
    lv_obj_t *_back_btn = nullptr;
    lv_obj_t *_tab_ny_btn = nullptr;
    lv_obj_t *_tab_ny_lbl = nullptr;
    lv_obj_t *_tab_if_btn = nullptr;
    lv_obj_t *_tab_if_lbl = nullptr;
    lv_obj_t *_link_dot = nullptr;
    lv_obj_t *_refresh_btn = nullptr;
    lv_obj_t *_gear_btn = nullptr;

    /* Notice toast */
    lv_obj_t *_notice_bar = nullptr;
    lv_obj_t *_notice_lbl = nullptr;
    uint32_t _last_notice_rev = 0;
    uint32_t _notice_hide_tick = 0;

    /* Offline warning strip */
    lv_obj_t *_offline_bar = nullptr;
    lv_obj_t *_offline_lbl = nullptr;

    /* Main feeds (zero-flex absolute positioning) */
    lv_obj_t *_setup_view = nullptr;
    lv_obj_t *_ny_list = nullptr;
    lv_obj_t *_ny_empty = nullptr;
    lv_obj_t *_wait_toggle_btn = nullptr;
    lv_obj_t *_wait_toggle_lbl = nullptr;
    lv_obj_t *_wait_toggle_hint = nullptr;
    lv_obj_t *_ny_bottom_pad = nullptr;
    lv_obj_t *_if_list = nullptr;
    lv_obj_t *_if_empty = nullptr;

    RenderedAskCard _ny_cards[ORCA_MAX_NEEDS_YOU] = {};
    size_t _ny_rendered_count = 0;
    RenderedInFlightCard _if_cards[ORCA_MAX_IN_FLIGHT] = {};
    size_t _if_rendered_count = 0;
    RenderedInFlightCard _wait_cards[ORCA_MAX_IN_FLIGHT] = {};
    size_t _wait_rendered_count = 0;
    size_t _inflight_total = 0;
    uint8_t _active_if_idx[ORCA_MAX_IN_FLIGHT] = {};
    size_t _active_if_count = 0;
    uint8_t _waiting_if_idx[ORCA_MAX_IN_FLIGHT] = {};
    size_t _waiting_if_count = 0;
    bool _waiting_expanded = false;
    int16_t _wait_anchor_y = 8;

    /* Ask detail overlay */
    lv_obj_t *_detail_overlay = nullptr;
    lv_obj_t *_detail_hdr_lbl = nullptr;
    lv_obj_t *_detail_full_btn = nullptr;
    lv_obj_t *_detail_body = nullptr;
    lv_obj_t *_detail_confirm_bar = nullptr;
    lv_obj_t *_detail_confirm_btn = nullptr;
    lv_obj_t *_detail_confirm_lbl = nullptr;
    lv_obj_t *_detail_composer = nullptr;
    lv_obj_t *_wave_bars[WAVE_BAR_COUNT] = {};
    lv_obj_t *_rec_timer_lbl = nullptr;
    lv_obj_t *_stt_stage_lbl = nullptr;
    lv_obj_t *_stt_bar = nullptr;
    uint8_t _wave_hist[WAVE_BAR_COUNT] = {};

    /* 2-tap selection state for Ask Detail */
    bool _has_active_ask = false;
    orca_ask_item_t _active_ask = {};
    uint8_t _selected_mask[ORCA_MAX_DECISIONS] = {};
    DecisionOptRef _opt_refs[ORCA_MAX_DECISIONS * ORCA_MAX_REPLIES] = {};
    size_t _opt_ref_count = 0;

    /* In-flight modal */
    lv_obj_t *_if_modal = nullptr;

    /* Config sheet overlay */
    lv_obj_t *_cfg_overlay = nullptr;
    lv_obj_t *_cfg_tok_lbl = nullptr;
    lv_obj_t *_cfg_srv_lbl = nullptr;
    lv_obj_t *_cfg_chime_sw = nullptr;
    lv_obj_t *_cfg_bg_sw = nullptr;
    lv_obj_t *_cfg_xrg_sw = nullptr;
    lv_obj_t *_cfg_autots_sw = nullptr;
    lv_obj_t *_cfg_health_lbl = nullptr;

    /* Keyboard overlay */
    lv_obj_t *_kb_overlay = nullptr;
    lv_obj_t *_kb_ta = nullptr;
    lv_obj_t *_kb_obj = nullptr;
    KbMode _kb_mode = KbMode::None;

    /* UI state tracking */
    Tab _active_tab = Tab::NeedsYou;
    uint32_t _last_lists_rev = 0;
    uint32_t _last_detail_rev = 0;
    uint32_t _last_composer_rev = 0;
    uint32_t _last_health_rev = 0;
    uint32_t _last_reply_sent_rev = 0;
    bool _rendered_has_token = false;
    bool _rendered_once = false;
    uint32_t _timer_period_ms = UI_REFRESH_IDLE_MS;
    lv_timer_t *_timer = nullptr;
    bool _fonts_acquired = false;

    void createUi();
    void destroyUi();
    void updateTimerRate(orca_composer_state_t comp);
    void updateHeader(const orca_snapshot_t &snap);
    void updateLinkDot(const orca_snapshot_t &snap);
    void partitionInFlight();
    void reconcileStatusCard(
        lv_obj_t *parent, RenderedInFlightCard &rc, const orca_in_flight_item_t &it,
        size_t slot_idx, int16_t cur_y, bool is_waiting, lv_event_cb_t cb);
    void reconcileWaitingRollout(int16_t start_y);
    void reconcileNeedsYou(const orca_snapshot_t &snap);
    void reconcileInFlight(const orca_snapshot_t &snap);
    void switchTab(Tab tab);

    void showAskDetail(const orca_ask_item_t &ask);
    void rebuildAskDetailBody();
    void updateAskConfirmBar();
    void rebuildDetailComposer(const orca_snapshot_t &snap);
    void hideAskDetail();
    void sendSelectedOptions();
    void showInFlightDetail(const orca_in_flight_item_t &item);
    void hideInFlightDetail();

    void showConfigSheet();
    void updateConfigSheet();
    void hideConfigSheet();

    void showKeyboard(KbMode mode, const char *title, const char *initial, bool is_secret);
    void hideKeyboard();
    void commitKeyboard();

    void showNotice(const char *msg, bool is_error);
    void tick();

    static void timer_cb(lv_timer_t *t);
    static void back_cb(lv_event_t *e);
    static void tab_ny_cb(lv_event_t *e);
    static void tab_if_cb(lv_event_t *e);
    static void refresh_cb(lv_event_t *e);
    static void gear_cb(lv_event_t *e);
    static void ask_card_cb(lv_event_t *e);
    static void if_card_cb(lv_event_t *e);
    static void wait_toggle_cb(lv_event_t *e);
    static void wait_card_cb(lv_event_t *e);
    static void opt_btn_cb(lv_event_t *e);
    static void confirm_cancel_cb(lv_event_t *e);
    static void confirm_send_cb(lv_event_t *e);
    static void detail_back_cb(lv_event_t *e);
    static void detail_full_cb(lv_event_t *e);
    static void if_modal_close_cb(lv_event_t *e);
    static void speak_btn_cb(lv_event_t *e);
    static void type_btn_cb(lv_event_t *e);
    static void rec_stop_cb(lv_event_t *e);
    static void rec_cancel_cb(lv_event_t *e);
    static void op_cancel_cb(lv_event_t *e);
    static void review_edit_cb(lv_event_t *e);
    static void review_rerecord_cb(lv_event_t *e);
    static void review_send_cb(lv_event_t *e);
    static void err_retry_stt_cb(lv_event_t *e);
    static void err_retry_send_cb(lv_event_t *e);
    static void err_back_cb(lv_event_t *e);
    static void cfg_close_cb(lv_event_t *e);
    static void cfg_tok_cb(lv_event_t *e);
    static void cfg_tok_clear_cb(lv_event_t *e);
    static void cfg_sd_cb(lv_event_t *e);
    static void cfg_host_cb(lv_event_t *e);
    static void cfg_port_cb(lv_event_t *e);
    static void cfg_ip_cb(lv_event_t *e);
    static void cfg_flag_cb(lv_event_t *e);
    static void cfg_health_cb(lv_event_t *e);
    static void cfg_chime_test_cb(lv_event_t *e);
    static void cfg_wlan_cb(lv_event_t *e);
    static void kb_event_cb(lv_event_t *e);
};

} // namespace esp_brookesia::apps

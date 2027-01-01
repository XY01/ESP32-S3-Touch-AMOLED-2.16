/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "factory_io.h"
#include "jot_backend.h"
#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

class Jot : public systems::phone::App {
public:
    static Jot *requestInstance(bool use_status_bar = false,
                                bool use_navigation_bar = false);
    ~Jot() override;

protected:
    Jot(bool use_status_bar, bool use_navigation_bar);

    bool run(void) override;
    bool back(void) override;
    bool close(void) override;
    bool init(void) override;
    bool deinit(void) override;
    bool pause(void) override;
    bool resume(void) override;

private:
    static constexpr size_t WAVE_BAR_COUNT = 28;
    static constexpr size_t BOT_WAVE_BAR_COUNT = 12;
    static constexpr size_t BOT_WINDOW_SIZE = 12;
    static constexpr size_t BOT_WINDOW_STEP = 10;
    static constexpr size_t BOT_PREVIEW_MAX_BYTES = 220;
    static constexpr uint32_t UI_REFRESH_MS = 50;
    static constexpr uint32_t LIST_ARM_TIMEOUT_MS = 3500;

    struct BotRenderedItem {
        char id[JOT_ID_MAX];
        uint32_t hash;
        int16_t x;
        int16_t y;
        int16_t w;
        int16_t h;
        bool truncated;
        bool mine;
        lv_obj_t *bubble;
        lv_obj_t *qtag_lbl;
        lv_obj_t *body_lbl;
        lv_obj_t *meta_lbl;
        lv_obj_t *reply_btn;
        lv_obj_t *opt_btns[JOT_BOT_MAX_OPTIONS];
        uint8_t opt_count;
    };

    struct ListsRenderedRow {
        char id[JOT_ID_MAX];
        uint32_t hash;
        int16_t y;
        lv_obj_t *row;
    };

    struct EntryRenderedRow {
        char id[JOT_ID_MAX];
        uint32_t hash;
        int16_t y;
        int16_t h;
        bool done;
        bool armed;
        lv_obj_t *row;
        lv_obj_t *chk;
    };

    enum class KbMode : uint8_t {
        None = 0,
        Token,
        Transcript,
        Host,
        Port,
        Ip,
        BotDraft,
    };

    static Jot *_instance;

    lv_obj_t *_root = nullptr;
    lv_obj_t *_back_btn = nullptr;
    lv_obj_t *_bot_btn = nullptr;
    lv_obj_t *_bot_btn_label = nullptr;
    lv_obj_t *_lists_btn = nullptr;
    lv_obj_t *_lists_btn_label = nullptr;
    lv_obj_t *_recent_btn = nullptr;
    lv_obj_t *_recent_btn_label = nullptr;
    lv_obj_t *_ts_pill = nullptr;
    lv_obj_t *_ts_dot = nullptr;
    lv_obj_t *_ts_label = nullptr;
    lv_obj_t *_gear_btn = nullptr;

    lv_obj_t *_content = nullptr;
    lv_obj_t *_notice_banner = nullptr;
    lv_obj_t *_notice_label = nullptr;

    /* Dynamic views rebuilt on state_rev change */
    lv_obj_t *_view_container = nullptr;
    lv_obj_t *_timer_label = nullptr;
    lv_obj_t *_wave_bars[WAVE_BAR_COUNT] = {};
    lv_obj_t *_stage_label = nullptr;
    lv_obj_t *_progress_bar = nullptr;
    lv_obj_t *_stage_elapsed_label = nullptr;
    lv_obj_t *_idle_health_dot = nullptr;
    lv_obj_t *_idle_health_label = nullptr;

    /* Config sheet overlay */
    lv_obj_t *_cfg_overlay = nullptr;
    lv_obj_t *_cfg_ts_switch = nullptr;
    lv_obj_t *_cfg_ts_val = nullptr;
    lv_obj_t *_cfg_health_val = nullptr;
    lv_obj_t *_cfg_token_val = nullptr;
    lv_obj_t *_cfg_server_val = nullptr;
    lv_obj_t *_cfg_clear_btn = nullptr;
    lv_obj_t *_cfg_clear_label = nullptr;
    bool _clear_armed = false;
    uint32_t _clear_arm_tick = 0;

    /* Recent notes overlay */
    lv_obj_t *_recent_overlay = nullptr;
    lv_obj_t *_recent_content = nullptr;
    jot_history_entry_t *_recent_entries = nullptr;
    size_t _recent_entry_count = 0;
    uint32_t _recent_selected_seq = 0;
    uint32_t _rendered_history_rev = 0;
    uint8_t _last_recent_btn_count = 255;
    bool _recent_dirty = false;

    /* Bot Chat overlay */
    lv_obj_t *_bot_overlay = nullptr;
    lv_obj_t *_bot_status_dot = nullptr;
    lv_obj_t *_bot_title_label = nullptr;
    lv_obj_t *_bot_state_pill = nullptr;
    lv_obj_t *_bot_state_pill_label = nullptr;
    lv_obj_t *_bot_line_label = nullptr;
    lv_obj_t *_bot_refresh_btn = nullptr;
    lv_obj_t *_bot_list = nullptr;
    lv_obj_t *_bot_load_older_btn = nullptr;
    lv_obj_t *_bot_load_older_lbl = nullptr;
    lv_obj_t *_bot_load_newer_btn = nullptr;
    lv_obj_t *_bot_load_newer_lbl = nullptr;
    lv_obj_t *_bot_status_card = nullptr;
    lv_obj_t *_bot_status_lbl = nullptr;
    lv_obj_t *_bot_status_retry = nullptr;
    lv_obj_t *_bot_typing_pill = nullptr;
    lv_obj_t *_bot_typing_lbl = nullptr;
    lv_obj_t *_bot_detail_overlay = nullptr;
    lv_obj_t *_bot_composer = nullptr;
    lv_obj_t *_bot_timer_label = nullptr;
    lv_obj_t *_bot_stage_label = nullptr;
    lv_obj_t *_bot_progress_bar = nullptr;
    lv_obj_t *_bot_wave_bars[BOT_WAVE_BAR_COUNT] = {};
    uint8_t _bot_wave_history[BOT_WAVE_BAR_COUNT] = {};
    uint32_t _bot_last_wave_tick = 0;
    jot_bot_snapshot_t *_bot_snap = nullptr;
    jot_bot_message_t *_bot_msgs = nullptr;
    size_t _bot_msg_count = 0;
    BotRenderedItem _bot_items[BOT_WINDOW_SIZE] = {};
    size_t _bot_item_count = 0;
    size_t _bot_window_end = 0;
    bool _bot_follow_latest = true;
    bool _bot_pending_older_scroll = false;
    bool _bot_pending_newer_scroll = false;
    bool _bot_msgs_synced_once = false;
    uint32_t _bot_rendered_state_rev = 0;
    uint32_t _bot_rendered_msgs_rev = 0;
    uint32_t _bot_rendered_composer_rev = 0;
    uint32_t _bot_last_hdr_hash = 0;
    uint32_t _bot_last_snap_tick = 0;
    bool _bot_rendered_once = false;
    uint32_t _bot_last_poll_tick = 0;
    int _last_bot_badge_key = -999;

    /* Lists overlay */
    lv_obj_t *_lists_overlay = nullptr;
    lv_obj_t *_lists_title_label = nullptr;
    lv_obj_t *_lists_subtitle_label = nullptr;
    lv_obj_t *_lists_refresh_btn = nullptr;
    lv_obj_t *_lists_list_scroll = nullptr;
    lv_obj_t *_lists_status_card = nullptr;
    lv_obj_t *_lists_status_lbl = nullptr;
    lv_obj_t *_lists_status_retry = nullptr;
    lv_obj_t *_lists_detail_scroll = nullptr;
    lv_obj_t *_lists_detail_status_card = nullptr;
    lv_obj_t *_lists_detail_status_lbl = nullptr;
    lv_obj_t *_lists_detail_status_retry = nullptr;
    lv_obj_t *_lists_detail_err_card = nullptr;
    lv_obj_t *_lists_detail_err_lbl = nullptr;
    lv_obj_t *_lists_all_done_card = nullptr;
    lv_obj_t *_lists_done_toggle_btn = nullptr;
    lv_obj_t *_lists_done_toggle_lbl = nullptr;
    lv_obj_t *_lists_arm_hint = nullptr;
    lv_obj_t *_lists_arm_hint_lbl = nullptr;
    char _lists_armed_id[JOT_ID_MAX] = {};
    uint32_t _lists_arm_expire_tick = 0;
    bool _lists_armed_done = false;
    jot_lists_snapshot_t *_lists_snap = nullptr;
    jot_list_summary_t *_lists_summaries = nullptr;
    size_t _lists_summary_count = 0;
    jot_list_entry_t *_list_entries = nullptr;
    size_t _list_entry_count = 0;
    ListsRenderedRow *_lists_rows = nullptr;
    size_t _lists_row_count = 0;
    EntryRenderedRow *_entry_rows = nullptr;
    size_t _entry_row_count = 0;
    bool _lists_show_done = false;
    bool _lists_rendered_once = false;
    bool _lists_rendered_in_detail = false;
    uint32_t _lists_rendered_lists_rev = 0;
    uint32_t _lists_rendered_entries_rev = 0;
    uint32_t _lists_last_snap_tick = 0;

    /* Keyboard overlay */
    lv_obj_t *_kb_overlay = nullptr;
    lv_obj_t *_kb_title = nullptr;
    lv_obj_t *_kb_ta = nullptr;
    lv_obj_t *_kb = nullptr;
    KbMode _kb_mode = KbMode::None;

    lv_timer_t *_timer = nullptr;

    jot_snapshot_t *_snap = nullptr;
    uint32_t _rendered_rev = 0;
    jot_state_t _rendered_state = JOT_STATE_SETUP_NEEDED;
    bool _rendered_once = false;
    uint32_t _last_notice_rev = 0;
    uint32_t _notice_hide_tick = 0;
    uint8_t _wave_history[WAVE_BAR_COUNT] = {};
    uint32_t _last_wave_tick = 0;
    uint32_t _last_ts_poll_tick = 0;
    bool _suppress_switch_evt = false;
    bool _auto_health_checked = false;

    void createUi(void);
    void destroyUi(void);
    void updateTopStatus(void);
    void updateNotice(const jot_snapshot_t &snap);
    void rebuildView(const jot_snapshot_t &snap);
    void updateLiveWidgets(const jot_snapshot_t &snap);

    void buildSetupView(lv_obj_t *parent);
    void buildIdleView(lv_obj_t *parent);
    void buildRecordingView(lv_obj_t *parent);
    void buildProgressView(lv_obj_t *parent, bool is_transcribing, const jot_snapshot_t &snap);
    void buildErrorView(lv_obj_t *parent, bool is_transcribe, const jot_snapshot_t &snap);
    void buildReviewView(lv_obj_t *parent, const jot_snapshot_t &snap);
    void buildRoutedView(lv_obj_t *parent, const jot_snapshot_t &snap);

    void showConfigSheet(void);
    void hideConfigSheet(void);
    void refreshConfigSheet(void);

    void showRecentView(void);
    void hideRecentView(void);
    void refreshRecentView(void);
    void buildRecentList(lv_obj_t *parent);
    void buildRecentDetail(lv_obj_t *parent, const jot_history_entry_t &entry);

    void showBotView(void);
    void hideBotView(void);
    void updateBotHeader(const jot_bot_snapshot_t &bsnap);
    void syncBotMessages(const jot_bot_snapshot_t &bsnap);
    void clearBotRenderedItems(void);
    BotRenderedItem createBotItem(const jot_bot_message_t &m, bool sending_busy);
    void showBotMessageDetail(const jot_bot_message_t &m);
    void hideBotMessageDetail(void);
    void rebuildBotComposer(const jot_bot_snapshot_t &bsnap);
    void updateBotLiveWidgets(const jot_bot_snapshot_t &bsnap);

    void showListsView(void);
    void hideListsView(void);
    void updateListsHeader(const jot_lists_snapshot_t &lsnap);
    void syncListsSummaries(const jot_lists_snapshot_t &lsnap);
    void clearListsSummaryRows(void);
    ListsRenderedRow createListsSummaryRow(const jot_list_summary_t &s);
    void syncListEntries(const jot_lists_snapshot_t &lsnap);
    void clearListEntryRows(void);
    EntryRenderedRow createListEntryRow(const jot_list_entry_t &e);
    void armListEntry(size_t row_idx, bool done);
    void disarmListEntry(void);
    void positionListArmHint(const EntryRenderedRow &item);

    void showKeyboard(KbMode mode, const char *title, const char *initial, bool multiline);
    void hideKeyboard(void);
    void submitKeyboard(void);

    static void timer_cb(lv_timer_t *timer);
    static void header_back_cb(lv_event_t *e);
    static void bot_btn_cb(lv_event_t *e);
    static void bot_back_cb(lv_event_t *e);
    static void bot_refresh_cb(lv_event_t *e);
    static void bot_load_older_cb(lv_event_t *e);
    static void bot_load_newer_cb(lv_event_t *e);
    static void bot_bubble_tap_cb(lv_event_t *e);
    static void bot_detail_close_cb(lv_event_t *e);
    static void bot_option_cb(lv_event_t *e);
    static void bot_reply_voice_cb(lv_event_t *e);
    static void bot_clear_reply_cb(lv_event_t *e);
    static void bot_rec_start_cb(lv_event_t *e);
    static void bot_rec_stop_cb(lv_event_t *e);
    static void bot_rec_cancel_cb(lv_event_t *e);
    static void bot_cancel_op_cb(lv_event_t *e);
    static void bot_retry_trans_cb(lv_event_t *e);
    static void bot_send_draft_cb(lv_event_t *e);
    static void bot_discard_draft_cb(lv_event_t *e);
    static void bot_back_review_cb(lv_event_t *e);
    static void bot_edit_draft_cb(lv_event_t *e);
    static void lists_btn_cb(lv_event_t *e);
    static void lists_back_cb(lv_event_t *e);
    static void lists_refresh_cb(lv_event_t *e);
    static void lists_select_cb(lv_event_t *e);
    static void lists_done_toggle_cb(lv_event_t *e);
    static void lists_entry_tap_cb(lv_event_t *e);
    static void lists_detail_scroll_cb(lv_event_t *e);
    static void recent_btn_cb(lv_event_t *e);
    static void ts_pill_cb(lv_event_t *e);
    static void gear_btn_cb(lv_event_t *e);
    static void record_btn_cb(lv_event_t *e);
    static void stop_btn_cb(lv_event_t *e);
    static void cancel_rec_cb(lv_event_t *e);
    static void cancel_op_cb(lv_event_t *e);
    static void retry_transcribe_cb(lv_event_t *e);
    static void discard_idle_cb(lv_event_t *e);
    static void send_capture_cb(lv_event_t *e);
    static void back_review_cb(lv_event_t *e);
    static void edit_transcript_cb(lv_event_t *e);
    static void refresh_note_cb(lv_event_t *e);
    static void keep_note_cb(lv_event_t *e);
    static void undo_outcome_cb(lv_event_t *e);
    static void import_sd_cb(lv_event_t *e);
    static void open_token_kb_cb(lv_event_t *e);
    static void open_host_kb_cb(lv_event_t *e);
    static void open_wlan_cb(lv_event_t *e);
    static void enable_ts_cb(lv_event_t *e);
    static void cfg_ts_switch_cb(lv_event_t *e);
    static void cfg_close_cb(lv_event_t *e);
    static void cfg_backdrop_cb(lv_event_t *e);
    static void cfg_clear_token_cb(lv_event_t *e);
    static void check_health_cb(lv_event_t *e);
    static void recent_back_cb(lv_event_t *e);
    static void recent_detail_back_cb(lv_event_t *e);
    static void recent_select_cb(lv_event_t *e);
    static void recent_refresh_cb(lv_event_t *e);
    static void recent_keep_cb(lv_event_t *e);
    static void recent_undo_cb(lv_event_t *e);
    static void kb_back_cb(lv_event_t *e);
    static void kb_done_cb(lv_event_t *e);
    static void kb_event_cb(lv_event_t *e);
};

} // namespace esp_brookesia::apps

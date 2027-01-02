#include "power_service.h"
#include "power_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>

#include "audio_session.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "factory_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/rtc.h"
#include "system_status.hpp"

namespace {

constexpr char TAG[] = "power_service";

constexpr char NVS_NAMESPACE[] = "power";
constexpr char NVS_KEY_SCR_TO[] = "scr_to_s";
constexpr char NVS_KEY_BRIGHT[] = "bright";
constexpr char NVS_KEY_BG_SYNC[] = "bg_sync";

constexpr uint16_t DEFAULT_TIMEOUT_SEC = 60;
constexpr uint8_t DEFAULT_BRIGHTNESS_PCT = 80;
constexpr uint8_t MIN_BRIGHTNESS_PCT = 20;
constexpr uint8_t MAX_BRIGHTNESS_PCT = 100;
constexpr orca_bg_mode_t DEFAULT_BG_MODE = ORCA_BG_USB_ONLY;

constexpr uint32_t DIM_LEAD_MS = 5000;
constexpr uint32_t SWALLOW_RELEASE_GUARD_US = 120000;
constexpr uint32_t SWALLOW_IDLE_GAP_US = 250000;
constexpr uint32_t WAKE_DEBOUNCE_SLEEP_MS = 400;
constexpr uint32_t PWR_BTN_MIN_PRESS_MS = 35;
constexpr uint32_t PWR_BTN_MAX_SHORT_MS = 1200;
constexpr uint32_t PWR_BTN_GPIO_DEDUP_US = 1500000;

constexpr gpio_num_t PWR_BTN_GPIO = GPIO_NUM_16; // SYS_OUT via BSS138 inverter (1 = pressed)

constexpr uint16_t TIMEOUT_CYCLE[] = {15, 30, 60, 120, 300, 0};

constexpr uint32_t MGR_TASK_STACK_BYTES = 4096;
constexpr UBaseType_t MGR_TASK_PRIO = 5;

struct PowerState {
    std::atomic_bool early_loaded{false};
    std::atomic_bool started{false};
    std::atomic<uint16_t> timeout_sec{DEFAULT_TIMEOUT_SEC};
    std::atomic<uint8_t> brightness_pct{DEFAULT_BRIGHTNESS_PCT};
    std::atomic<uint8_t> bg_mode{DEFAULT_BG_MODE};
    std::atomic<uint32_t> inhibit_mask{0};
    std::atomic<uint8_t> screen_state{POWER_SCREEN_ACTIVE};
    std::atomic<uint8_t> last_wake_reason{POWER_WAKE_NONE};
    std::atomic<uint8_t> pending_wake_reason{POWER_WAKE_NONE};
    std::atomic_bool swallow_touch{false};
    std::atomic<int64_t> swallow_last_pressed_us{0};
    std::atomic<int64_t> last_activity_us{0};
    std::atomic<int64_t> last_wake_us{0};
    std::atomic<int64_t> pwr_press_start_us{0};
    std::atomic<int64_t> last_gpio16_event_us{0};
    std::atomic_bool pwr_ignore_release{false};
    std::atomic<int> pwr_last_level{0};

    std::atomic<TaskHandle_t> mgr_task{nullptr};
    std::atomic<uint32_t> pending_bits{0};
    SemaphoreHandle_t mgr_mutex = nullptr;

    lv_display_t *display = nullptr;
    lv_indev_t *touch_indev = nullptr;
    esp_pm_lock_handle_t pm_cpu_max_lock = nullptr;
    bool pm_lock_held = false;
};

PowerState s_pwr;

uint32_t current_cpu_mhz()
{
    rtc_cpu_freq_config_t cfg = {};
    rtc_clk_cpu_freq_get_config(&cfg);
    return cfg.freq_mhz;
}

bool is_audio_inhibited()
{
    const audio_owner_t owner = audio_session_get_owner();
    return owner == AUDIO_OWNER_JOT ||
           owner == AUDIO_OWNER_ORCA ||
           owner == AUDIO_OWNER_VOICE_RECORDER ||
           owner == AUDIO_OWNER_DIAGNOSTICS;
}

bool is_sleep_inhibited()
{
    return (s_pwr.inhibit_mask.load(std::memory_order_relaxed) != 0) || is_audio_inhibited();
}

void save_u16_nvs(const char *key, uint16_t val)
{
    nvs_handle_t nvs = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    if (nvs_set_u16(nvs, key, val) == ESP_OK) {
        (void)nvs_commit(nvs);
    }
    nvs_close(nvs);
}

void save_u8_nvs(const char *key, uint8_t val)
{
    nvs_handle_t nvs = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    if (nvs_set_u8(nvs, key, val) == ESP_OK) {
        (void)nvs_commit(nvs);
    }
    nvs_close(nvs);
}

void apply_brightness_locked(int brightness_pct)
{
    if (esp_lv_adapter_lock(150) == ESP_OK) {
        (void)factory_display_brightness_set(brightness_pct);
        esp_lv_adapter_unlock();
    }
}

void enter_dimmed()
{
    if (s_pwr.screen_state.load() != POWER_SCREEN_ACTIVE) {
        return;
    }
    const uint8_t saved = s_pwr.brightness_pct.load();
    int dim_pct = std::min<int>(saved / 3, 15);
    if (dim_pct < 3) {
        dim_pct = 3;
    }
    s_pwr.screen_state.store(POWER_SCREEN_DIMMED);
    apply_brightness_locked(dim_pct);
    ESP_LOGI(TAG, "Screen DIMMED (%d%%)", dim_pct);
}

void restore_from_dimmed()
{
    if (s_pwr.screen_state.load() != POWER_SCREEN_DIMMED) {
        return;
    }
    s_pwr.screen_state.store(POWER_SCREEN_ACTIVE);
    apply_brightness_locked(s_pwr.brightness_pct.load());
}

void enter_screen_off()
{
    const power_screen_state_t cur = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
    if (cur == POWER_SCREEN_OFF) {
        return;
    }

    ESP_LOGI(TAG, "Entering SCREEN_OFF (low-power doze)...");
    if (esp_lv_adapter_lock(200) == ESP_OK) {
        (void)factory_display_brightness_set(0);
        esp_lv_adapter_unlock();
    }

    const int64_t now_us = esp_timer_get_time();
    s_pwr.swallow_touch.store(true);
    s_pwr.swallow_last_pressed_us.store(now_us);
    s_pwr.screen_state.store(POWER_SCREEN_OFF);

    const esp_err_t pause_err = esp_lv_adapter_pause(500);
    if (pause_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_lv_adapter_pause failed (%s); aborting sleep", esp_err_to_name(pause_err));
        s_pwr.screen_state.store(POWER_SCREEN_ACTIVE);
        s_pwr.swallow_touch.store(false);
        apply_brightness_locked(s_pwr.brightness_pct.load());
        return;
    }

    (void)factory_display_sleep_enter();
    (void)brookesia::system_status::set_low_power_poll(true);
    brookesia::power_internal::net_session_on_screen_state_changed(true);

    if (s_pwr.pm_cpu_max_lock != nullptr && s_pwr.pm_lock_held) {
        if (esp_pm_lock_release(s_pwr.pm_cpu_max_lock) == ESP_OK) {
            s_pwr.pm_lock_held = false;
        }
    }

    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG, "SCREEN_OFF active (cpu=%lu MHz, free_int=%u B, free_psram=%u B)",
             static_cast<unsigned long>(current_cpu_mhz()),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

void exit_screen_off(power_wake_reason_t reason)
{
    const power_screen_state_t cur = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
    if (cur == POWER_SCREEN_ACTIVE) {
        return;
    }
    if (cur == POWER_SCREEN_DIMMED) {
        s_pwr.last_activity_us.store(esp_timer_get_time());
        s_pwr.last_wake_reason.store(reason);
        restore_from_dimmed();
        return;
    }

    const int64_t t0 = esp_timer_get_time();
    if (s_pwr.pm_cpu_max_lock != nullptr && !s_pwr.pm_lock_held) {
        if (esp_pm_lock_acquire(s_pwr.pm_cpu_max_lock) == ESP_OK) {
            s_pwr.pm_lock_held = true;
        }
    }

    (void)factory_display_sleep_exit(s_pwr.brightness_pct.load());
    brookesia::power_internal::net_session_on_screen_state_changed(false);
    (void)brookesia::system_status::set_low_power_poll(false);

    const int64_t now_us = esp_timer_get_time();
    if (reason == POWER_WAKE_TOUCH) {
        s_pwr.swallow_touch.store(true);
        s_pwr.swallow_last_pressed_us.store(now_us);
    } else {
        s_pwr.swallow_touch.store(false);
    }
    s_pwr.last_activity_us.store(now_us);
    s_pwr.last_wake_us.store(now_us);
    s_pwr.last_wake_reason.store(reason);
    s_pwr.screen_state.store(POWER_SCREEN_ACTIVE);

    (void)esp_lv_adapter_resume();
    if (s_pwr.display != nullptr && esp_lv_adapter_lock(200) == ESP_OK) {
        lv_obj_t *scr = lv_display_get_screen_active(s_pwr.display);
        if (scr != nullptr) {
            lv_obj_invalidate(scr);
        }
        esp_lv_adapter_unlock();
    }

    ESP_LOGI(TAG, "Woke to ACTIVE (reason=%s, elapsed=%lld ms, cpu=%lu MHz)",
             power_service_wake_reason_label(reason),
             static_cast<long long>((esp_timer_get_time() - t0) / 1000LL),
             static_cast<unsigned long>(current_cpu_mhz()));
}

void IRAM_ATTR touch_on_interrupt(esp_lcd_touch_handle_t tp, void *user_ctx)
{
    (void)tp;
    (void)user_ctx;
    const power_screen_state_t st =
        static_cast<power_screen_state_t>(s_pwr.screen_state.load(std::memory_order_relaxed));
    BaseType_t hpw = pdFALSE;
    if (st == POWER_SCREEN_OFF || st == POWER_SCREEN_DIMMED) {
        s_pwr.pending_wake_reason.store(POWER_WAKE_TOUCH, std::memory_order_relaxed);
        brookesia::power_internal::notify_mgr_from_isr(brookesia::power_internal::EVT_WAKE_TOUCH, &hpw);
    } else {
        s_pwr.last_activity_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    }
    if (hpw == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t custom_touch_read_cb(
    esp_lcd_touch_handle_t tp,
    esp_lcd_touch_point_data_t *points,
    uint8_t *count,
    uint8_t max_count,
    void *user_ctx)
{
    (void)user_ctx;
    esp_err_t err = esp_lcd_touch_read_data(tp);
    if (err != ESP_OK) {
        if (count != nullptr) {
            *count = 0;
        }
        return err;
    }
    err = esp_lcd_touch_get_data(tp, points, count, max_count);
    if (err != ESP_OK) {
        if (count != nullptr) {
            *count = 0;
        }
        return err;
    }

    const int64_t now_us = esp_timer_get_time();
    if (count != nullptr && *count > 0) {
        s_pwr.last_activity_us.store(now_us, std::memory_order_relaxed);
    }

    if (s_pwr.swallow_touch.load(std::memory_order_acquire)) {
        const int64_t last_pressed = s_pwr.swallow_last_pressed_us.load(std::memory_order_relaxed);
        /* In IRQ mode, a quick wake tap may already have lifted before resume().
         * If there was a quiet gap >= SWALLOW_IDLE_GAP_US, clear the swallow gate
         * so the next fresh tap goes straight through to LVGL. */
        if ((now_us - last_pressed) >= static_cast<int64_t>(SWALLOW_IDLE_GAP_US)) {
            s_pwr.swallow_touch.store(false, std::memory_order_release);
        } else if (count != nullptr && *count > 0) {
            s_pwr.swallow_last_pressed_us.store(now_us, std::memory_order_relaxed);
            *count = 0;
            return ESP_OK;
        } else if ((now_us - last_pressed) >= static_cast<int64_t>(SWALLOW_RELEASE_GUARD_US)) {
            s_pwr.swallow_touch.store(false, std::memory_order_release);
        }
    }
    return ESP_OK;
}

void IRAM_ATTR pwr_btn_isr(void *arg)
{
    (void)arg;
    BaseType_t hpw = pdFALSE;
    brookesia::power_internal::notify_mgr_from_isr(brookesia::power_internal::EVT_PWR_BTN_EDGE, &hpw);
    if (hpw == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

void on_pmu_pwr_key_cb()
{
    brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_PMU_PWR_KEY);
}

void handle_pwr_btn_edge()
{
    const int64_t now_us = esp_timer_get_time();
    const int level = gpio_get_level(PWR_BTN_GPIO);
    const int prev_level = s_pwr.pwr_last_level.exchange(level);
    if (level == prev_level) {
        return;
    }
    s_pwr.last_gpio16_event_us.store(now_us);

    if (level == 1) {
        /* Rising edge: PWR pressed (BSS138 inverted SYS_OUT goes HIGH). */
        s_pwr.pwr_press_start_us.store(now_us);
        const power_screen_state_t st = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
        if (st == POWER_SCREEN_OFF || st == POWER_SCREEN_DIMMED) {
            s_pwr.pwr_ignore_release.store(true);
            exit_screen_off(POWER_WAKE_PWR_BTN);
        } else {
            s_pwr.pwr_ignore_release.store(false);
        }
    } else {
        /* Falling edge: PWR released. */
        const bool ignore = s_pwr.pwr_ignore_release.exchange(false);
        const int64_t press_start = s_pwr.pwr_press_start_us.load();
        const int64_t held_ms = (now_us - press_start) / 1000LL;
        if (!ignore && held_ms >= PWR_BTN_MIN_PRESS_MS && held_ms <= PWR_BTN_MAX_SHORT_MS) {
            const power_screen_state_t st = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
            const int64_t awake_ms = (now_us - s_pwr.last_wake_us.load()) / 1000LL;
            if (st == POWER_SCREEN_ACTIVE && awake_ms > WAKE_DEBOUNCE_SLEEP_MS && !is_audio_inhibited()) {
                enter_screen_off();
            } else if (st == POWER_SCREEN_OFF || st == POWER_SCREEN_DIMMED) {
                exit_screen_off(POWER_WAKE_PWR_BTN);
            }
        }
    }
}

void handle_pmu_pwr_key()
{
    const int64_t now_us = esp_timer_get_time();
    if ((now_us - s_pwr.last_gpio16_event_us.load()) < static_cast<int64_t>(PWR_BTN_GPIO_DEDUP_US)) {
        return; /* Already handled cleanly by GPIO16 SYS_OUT edge ISR. */
    }
    const power_screen_state_t st = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
    if (st == POWER_SCREEN_OFF || st == POWER_SCREEN_DIMMED) {
        exit_screen_off(POWER_WAKE_PWR_BTN);
    } else if (!is_audio_inhibited()) {
        enter_screen_off();
    }
}

void pwr_mgr_task(void *arg)
{
    (void)arg;
    for (;;) {
        const uint32_t wait_net = brookesia::power_internal::net_session_mgr_suggested_wait_ms();
        const uint32_t wait_pwr = brookesia::power_internal::power_service_mgr_suggested_wait_ms();
        const uint32_t wait_ms = std::min(wait_net, wait_pwr);

        uint32_t notified = 0;
        xTaskNotifyWait(0, 0xFFFFFFFFu, &notified, pdMS_TO_TICKS(wait_ms));
        const uint32_t bits = notified | s_pwr.pending_bits.exchange(0, std::memory_order_acq_rel);

        brookesia::power_internal::power_service_mgr_step(bits);
        brookesia::power_internal::net_session_mgr_step(bits);
    }
}

} // namespace

namespace brookesia::power_internal {

void notify_mgr(uint32_t bits)
{
    s_pwr.pending_bits.fetch_or(bits, std::memory_order_acq_rel);
    if (TaskHandle_t task = s_pwr.mgr_task.load(std::memory_order_acquire)) {
        xTaskNotify(task, bits, eSetBits);
    }
}

void notify_mgr_from_isr(uint32_t bits, BaseType_t *hpw)
{
    s_pwr.pending_bits.fetch_or(bits, std::memory_order_acq_rel);
    if (TaskHandle_t task = s_pwr.mgr_task.load(std::memory_order_acquire)) {
        xTaskNotifyFromISR(task, bits, eSetBits, hpw);
    }
}

void power_service_mgr_step(uint32_t bits)
{
    if (!s_pwr.started.load()) {
        return;
    }

    if (bits & EVT_FORCE_WAKE) {
        const power_wake_reason_t reason =
            static_cast<power_wake_reason_t>(s_pwr.pending_wake_reason.load());
        exit_screen_off(reason != POWER_WAKE_NONE ? reason : POWER_WAKE_API);
    }
    if (bits & EVT_WAKE_TOUCH) {
        const power_screen_state_t st = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
        if (st == POWER_SCREEN_OFF || st == POWER_SCREEN_DIMMED) {
            exit_screen_off(POWER_WAKE_TOUCH);
        }
    }
    if (bits & EVT_PWR_BTN_EDGE) {
        handle_pwr_btn_edge();
    }
    if (bits & EVT_PMU_PWR_KEY) {
        handle_pmu_pwr_key();
    }
    if (bits & EVT_FORCE_SLEEP) {
        enter_screen_off();
        return;
    }
    if (bits & EVT_ACTIVITY) {
        if (s_pwr.screen_state.load() == POWER_SCREEN_DIMMED) {
            restore_from_dimmed();
        }
    }

    const power_screen_state_t st = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
    if (st == POWER_SCREEN_OFF) {
        return;
    }

    const uint16_t to_sec = s_pwr.timeout_sec.load();
    if (to_sec == 0) {
        if (st == POWER_SCREEN_DIMMED) {
            restore_from_dimmed();
        }
        return;
    }

    if (is_sleep_inhibited()) {
        s_pwr.last_activity_us.store(esp_timer_get_time());
        if (st == POWER_SCREEN_DIMMED) {
            restore_from_dimmed();
        }
        return;
    }

    const int64_t idle_ms = (esp_timer_get_time() - s_pwr.last_activity_us.load()) / 1000LL;
    const int64_t timeout_ms = static_cast<int64_t>(to_sec) * 1000LL;
    const int64_t dim_ms = timeout_ms > DIM_LEAD_MS ? (timeout_ms - DIM_LEAD_MS) : timeout_ms;

    if (idle_ms >= timeout_ms) {
        enter_screen_off();
    } else if (idle_ms >= dim_ms && st == POWER_SCREEN_ACTIVE) {
        enter_dimmed();
    } else if (idle_ms < dim_ms && st == POWER_SCREEN_DIMMED) {
        restore_from_dimmed();
    }
}

uint32_t power_service_mgr_suggested_wait_ms()
{
    if (!s_pwr.started.load()) {
        return 1000;
    }
    const power_screen_state_t st = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
    if (st == POWER_SCREEN_OFF || s_pwr.timeout_sec.load() == 0) {
        return 5000;
    }
    return 1000;
}

} // namespace brookesia::power_internal

extern "C" {

esp_err_t power_service_ensure_mgr_task(void)
{
    if (s_pwr.mgr_task.load(std::memory_order_acquire) != nullptr) {
        return ESP_OK;
    }
    if (s_pwr.mgr_mutex == nullptr) {
        s_pwr.mgr_mutex = xSemaphoreCreateMutex();
        if (s_pwr.mgr_mutex == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s_pwr.mgr_mutex, portMAX_DELAY);
    if (s_pwr.mgr_task.load() == nullptr) {
        TaskHandle_t task = nullptr;
        /* Must stay in internal SRAM because net_session invokes Wi-Fi/NVS APIs. */
        const BaseType_t ok = xTaskCreate(
            pwr_mgr_task, "pwr_mgr", MGR_TASK_STACK_BYTES, nullptr, MGR_TASK_PRIO, &task);
        if (ok != pdPASS) {
            xSemaphoreGive(s_pwr.mgr_mutex);
            ESP_LOGE(TAG, "Failed to create pwr_mgr task");
            return ESP_ERR_NO_MEM;
        }
        s_pwr.mgr_task.store(task, std::memory_order_release);
    }
    xSemaphoreGive(s_pwr.mgr_mutex);
    return ESP_OK;
}

esp_err_t power_service_init_early(void)
{
    if (s_pwr.early_loaded.load()) {
        return ESP_OK;
    }
    nvs_handle_t nvs = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        uint16_t to_s = DEFAULT_TIMEOUT_SEC;
        if (nvs_get_u16(nvs, NVS_KEY_SCR_TO, &to_s) == ESP_OK) {
            s_pwr.timeout_sec.store(to_s);
        }
        uint8_t bri = DEFAULT_BRIGHTNESS_PCT;
        if (nvs_get_u8(nvs, NVS_KEY_BRIGHT, &bri) == ESP_OK) {
            if (bri < MIN_BRIGHTNESS_PCT) {
                bri = MIN_BRIGHTNESS_PCT;
            } else if (bri > MAX_BRIGHTNESS_PCT) {
                bri = MAX_BRIGHTNESS_PCT;
            }
            s_pwr.brightness_pct.store(bri);
        }
        uint8_t bg = DEFAULT_BG_MODE;
        if (nvs_get_u8(nvs, NVS_KEY_BG_SYNC, &bg) == ESP_OK && bg <= ORCA_BG_BATTERY_5M) {
            s_pwr.bg_mode.store(bg);
        }
        nvs_close(nvs);
    }
    s_pwr.early_loaded.store(true);
    ESP_LOGI(TAG, "Loaded NVS power prefs: timeout=%us bright=%u%% bg_sync=%u",
             static_cast<unsigned>(s_pwr.timeout_sec.load()),
             static_cast<unsigned>(s_pwr.brightness_pct.load()),
             static_cast<unsigned>(s_pwr.bg_mode.load()));
    return ESP_OK;
}

esp_err_t power_service_start(lv_display_t *display, lv_indev_t *touch_indev)
{
    (void)power_service_init_early();
    if (s_pwr.started.load()) {
        return ESP_OK;
    }
    s_pwr.display = display;
    s_pwr.touch_indev = touch_indev;

    const esp_pm_config_t pm_cfg = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 40,
        .light_sleep_enable = false,
    };
    esp_err_t err = esp_pm_configure(&pm_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure failed: %s", esp_err_to_name(err));
    } else {
        err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "scr_active", &s_pwr.pm_cpu_max_lock);
        if (err == ESP_OK && s_pwr.pm_cpu_max_lock != nullptr) {
            if (esp_pm_lock_acquire(s_pwr.pm_cpu_max_lock) == ESP_OK) {
                s_pwr.pm_lock_held = true;
            }
        } else {
            ESP_LOGW(TAG, "esp_pm_lock_create failed: %s", esp_err_to_name(err));
        }
    }

    if (touch_indev != nullptr) {
        const esp_lv_adapter_touch_callbacks_t cbs = {
            .on_interrupt = touch_on_interrupt,
            .custom_touch_read = custom_touch_read_cb,
            .user_ctx = nullptr,
        };
        err = esp_lv_adapter_set_touch_callbacks(touch_indev, &cbs);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_lv_adapter_set_touch_callbacks failed: %s", esp_err_to_name(err));
        }
    }

    const gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << PWR_BTN_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    err = gpio_config(&btn_cfg);
    if (err == ESP_OK) {
        s_pwr.pwr_last_level.store(gpio_get_level(PWR_BTN_GPIO));
        const esp_err_t isr_srv = gpio_install_isr_service(0);
        if (isr_srv != ESP_OK && isr_srv != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(isr_srv));
        }
        err = gpio_isr_handler_add(PWR_BTN_GPIO, pwr_btn_isr, nullptr);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "GPIO16 ISR add failed: %s", esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "GPIO16 config failed: %s", esp_err_to_name(err));
    }

    brookesia::system_status::set_pwr_key_callback(on_pmu_pwr_key_cb);

    const int64_t now_us = esp_timer_get_time();
    s_pwr.last_activity_us.store(now_us);
    s_pwr.last_wake_us.store(now_us);
    s_pwr.screen_state.store(POWER_SCREEN_ACTIVE);

    err = power_service_ensure_mgr_task();
    if (err != ESP_OK) {
        return err;
    }
    s_pwr.started.store(true);
    ESP_LOGI(TAG, "Started (DFS 240<->40 MHz, timeout=%us, bright=%u%%, pwr_gpio16_idle=%d)",
             static_cast<unsigned>(s_pwr.timeout_sec.load()),
             static_cast<unsigned>(s_pwr.brightness_pct.load()),
             s_pwr.pwr_last_level.load());
    return ESP_OK;
}

uint16_t power_service_get_timeout_sec(void)
{
    return s_pwr.timeout_sec.load();
}

esp_err_t power_service_set_timeout_sec(uint16_t timeout_sec)
{
    s_pwr.timeout_sec.store(timeout_sec);
    save_u16_nvs(NVS_KEY_SCR_TO, timeout_sec);
    s_pwr.last_activity_us.store(esp_timer_get_time());
    if (s_pwr.started.load()) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_CONFIG_CHANGED);
    }
    ESP_LOGI(TAG, "Screen timeout set to %s", power_service_format_timeout(timeout_sec));
    return ESP_OK;
}

uint16_t power_service_cycle_timeout_sec(void)
{
    const uint16_t cur = s_pwr.timeout_sec.load();
    uint16_t next = TIMEOUT_CYCLE[0];
    for (size_t i = 0; i < sizeof(TIMEOUT_CYCLE) / sizeof(TIMEOUT_CYCLE[0]); ++i) {
        if (TIMEOUT_CYCLE[i] == cur) {
            next = TIMEOUT_CYCLE[(i + 1) % (sizeof(TIMEOUT_CYCLE) / sizeof(TIMEOUT_CYCLE[0]))];
            break;
        }
    }
    (void)power_service_set_timeout_sec(next);
    return next;
}

const char *power_service_format_timeout(uint16_t timeout_sec)
{
    switch (timeout_sec) {
    case 0:   return "Never";
    case 15:  return "15s";
    case 30:  return "30s";
    case 60:  return "1m";
    case 120: return "2m";
    case 300: return "5m";
    default:  return "1m";
    }
}

uint8_t power_service_get_brightness(void)
{
    return s_pwr.brightness_pct.load();
}

esp_err_t power_service_set_brightness(uint8_t brightness_pct, bool persist)
{
    if (brightness_pct < MIN_BRIGHTNESS_PCT) {
        brightness_pct = MIN_BRIGHTNESS_PCT;
    } else if (brightness_pct > MAX_BRIGHTNESS_PCT) {
        brightness_pct = MAX_BRIGHTNESS_PCT;
    }
    s_pwr.brightness_pct.store(brightness_pct);
    if (persist) {
        save_u8_nvs(NVS_KEY_BRIGHT, brightness_pct);
    }
    if (s_pwr.screen_state.load() == POWER_SCREEN_ACTIVE) {
        (void)factory_display_brightness_set(brightness_pct);
    }
    return ESP_OK;
}

orca_bg_mode_t power_service_get_bg_mode(void)
{
    return static_cast<orca_bg_mode_t>(s_pwr.bg_mode.load());
}

esp_err_t power_service_set_bg_mode(orca_bg_mode_t mode)
{
    if (mode > ORCA_BG_BATTERY_5M) {
        return ESP_ERR_INVALID_ARG;
    }
    s_pwr.bg_mode.store(mode);
    save_u8_nvs(NVS_KEY_BG_SYNC, static_cast<uint8_t>(mode));
    ESP_LOGI(TAG, "Background Orca sync mode set to %s", power_service_bg_mode_label(mode));
    return ESP_OK;
}

orca_bg_mode_t power_service_cycle_bg_mode(void)
{
    const uint8_t cur = s_pwr.bg_mode.load();
    orca_bg_mode_t next = ORCA_BG_USB_ONLY;
    if (cur == ORCA_BG_USB_ONLY) {
        next = ORCA_BG_BATTERY_5M;
    } else if (cur == ORCA_BG_BATTERY_5M) {
        next = ORCA_BG_OFF;
    } else {
        next = ORCA_BG_USB_ONLY;
    }
    (void)power_service_set_bg_mode(next);
    return next;
}

const char *power_service_bg_mode_label(orca_bg_mode_t mode)
{
    switch (mode) {
    case ORCA_BG_OFF:        return "Off";
    case ORCA_BG_USB_ONLY:   return "USB Only";
    case ORCA_BG_BATTERY_5M: return "USB + 5m Batt";
    default:                 return "USB Only";
    }
}

void power_service_set_inhibit(power_inhibit_flag_t flag, bool active)
{
    if (active) {
        s_pwr.inhibit_mask.fetch_or(static_cast<uint32_t>(flag));
    } else {
        s_pwr.inhibit_mask.fetch_and(~static_cast<uint32_t>(flag));
    }
}

void power_service_note_activity(void)
{
    s_pwr.last_activity_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    if (s_pwr.screen_state.load(std::memory_order_relaxed) == POWER_SCREEN_DIMMED) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_ACTIVITY);
    }
}

void power_service_wake(power_wake_reason_t reason)
{
    s_pwr.last_activity_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    if (s_pwr.screen_state.load(std::memory_order_relaxed) != POWER_SCREEN_ACTIVE) {
        s_pwr.pending_wake_reason.store(reason, std::memory_order_relaxed);
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_FORCE_WAKE);
    }
}

void power_service_sleep_now(void)
{
    if (s_pwr.started.load()) {
        brookesia::power_internal::notify_mgr(brookesia::power_internal::EVT_FORCE_SLEEP);
    }
}

bool power_service_is_screen_off(void)
{
    return s_pwr.screen_state.load(std::memory_order_relaxed) == POWER_SCREEN_OFF;
}

power_screen_state_t power_service_get_screen_state(void)
{
    return static_cast<power_screen_state_t>(s_pwr.screen_state.load(std::memory_order_relaxed));
}

const char *power_service_screen_state_label(power_screen_state_t state)
{
    switch (state) {
    case POWER_SCREEN_ACTIVE: return "ACTIVE";
    case POWER_SCREEN_DIMMED: return "DIMMED";
    case POWER_SCREEN_OFF:    return "OFF";
    default:                  return "UNKNOWN";
    }
}

const char *power_service_wake_reason_label(power_wake_reason_t reason)
{
    switch (reason) {
    case POWER_WAKE_NONE:         return "none";
    case POWER_WAKE_TOUCH:        return "touch";
    case POWER_WAKE_PWR_BTN:      return "pwr_btn";
    case POWER_WAKE_NOTIFICATION: return "notification";
    case POWER_WAKE_SERIAL:       return "serial";
    case POWER_WAKE_API:          return "api";
    default:                      return "unknown";
    }
}

bool power_service_get_snapshot(power_service_snapshot_t *out)
{
    if (out == nullptr) {
        return false;
    }
    out->started = s_pwr.started.load();
    out->screen_state = static_cast<power_screen_state_t>(s_pwr.screen_state.load());
    out->brightness_pct = s_pwr.brightness_pct.load();
    out->timeout_sec = s_pwr.timeout_sec.load();
    const int64_t idle_us = esp_timer_get_time() - s_pwr.last_activity_us.load();
    out->idle_ms = idle_us > 0 ? static_cast<uint32_t>(idle_us / 1000LL) : 0;
    out->inhibit_mask = s_pwr.inhibit_mask.load();
    if (is_audio_inhibited()) {
        out->inhibit_mask |= POWER_INHIBIT_APP_BUSY;
    }
    out->cpu_mhz = current_cpu_mhz();
    out->bg_mode = static_cast<orca_bg_mode_t>(s_pwr.bg_mode.load());
    out->last_wake_reason = static_cast<power_wake_reason_t>(s_pwr.last_wake_reason.load());
    return out->started;
}

bool power_service_get_battery_info(bool *out_vbus, bool *out_charging, int *out_pct, bool *out_valid)
{
    if (out_vbus) *out_vbus = false;
    if (out_charging) *out_charging = false;
    if (out_pct) *out_pct = -1;
    if (out_valid) *out_valid = false;
    brookesia::system_status::Snapshot sys = {};
    if (!brookesia::system_status::get_snapshot(sys)) {
        return false;
    }
    if (out_vbus) *out_vbus = sys.vbus_present;
    if (out_charging) *out_charging = sys.charging;
    if (out_pct) *out_pct = sys.battery_percent;
    if (out_valid) *out_valid = sys.battery_valid;
    return true;
}

} // extern "C"

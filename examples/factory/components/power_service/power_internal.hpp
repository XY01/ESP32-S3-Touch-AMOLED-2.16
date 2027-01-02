#pragma once

#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace brookesia::power_internal {

enum EventBits : uint32_t {
    EVT_NET_SYNC           = (1u << 0),
    EVT_NET_LINGER_EXPIRED = (1u << 1),
    EVT_ACTIVITY           = (1u << 2),
    EVT_WAKE_TOUCH         = (1u << 3),
    EVT_PWR_BTN_EDGE       = (1u << 4),
    EVT_PMU_PWR_KEY        = (1u << 5),
    EVT_FORCE_SLEEP        = (1u << 6),
    EVT_FORCE_WAKE         = (1u << 7),
    EVT_CONFIG_CHANGED     = (1u << 8),
};

void notify_mgr(uint32_t bits);
void notify_mgr_from_isr(uint32_t bits, BaseType_t *hpw);

// Implemented in net_session.cpp, invoked by shared pwr_mgr task.
void net_session_mgr_step(uint32_t bits);
uint32_t net_session_mgr_suggested_wait_ms();
void net_session_on_screen_state_changed(bool screen_off);

// Implemented in power_service.cpp, invoked by shared pwr_mgr task.
void power_service_mgr_step(uint32_t bits);
uint32_t power_service_mgr_suggested_wait_ms();

} // namespace brookesia::power_internal

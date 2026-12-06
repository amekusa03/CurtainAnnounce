#pragma once

#include "esp_err.h"
#include "thermal_logic.h"

#define MATTER_SLOT_CURTAIN_OPEN    1
#define MATTER_SLOT_CURTAIN_CLOSE   2
#define MATTER_SLOT_WINDOW_OPEN     3
#define MATTER_SLOT_WINDOW_CLOSE    4
#define MATTER_SLOT_TEST            5

/**
 * @brief Map a CurtainAnnounce thermal action to the ESP32-C3 Matter announce slot (1..4).
 *        Returns 0 if action is ANNOUNCE_NONE.
 */
int matter_notifier_action_to_slot(announce_action_t action);

/**
 * @brief Send POST /api/announce {"slot": N} to the ESP32-C3 Matter bridge.
 */
esp_err_t matter_notifier_send_slot(int slot);

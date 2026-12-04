#pragma once

#include <esp_system.h>

namespace BootScreenPolicy {

// Full power-off wakes can report POWERON, just like the physical reset key.
// Persist a one-shot marker before power-off to distinguish the two.
void markFullPowerOffSleep();
bool consumeFullPowerOffSleep();
bool showSplash(esp_reset_reason_t resetReason, bool resumedFromFullPowerOff);

}  // namespace BootScreenPolicy

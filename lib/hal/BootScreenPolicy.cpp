#include "BootScreenPolicy.h"

#include <Preferences.h>

namespace BootScreenPolicy {
namespace {
constexpr char NVS_NAMESPACE[] = "yomuka-boot";
constexpr char NVS_SLEEP_KEY[] = "sleep";
}  // namespace

void markFullPowerOffSleep() {
  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, false)) return;
  prefs.putBool(NVS_SLEEP_KEY, true);
  prefs.end();
}

bool consumeFullPowerOffSleep() {
  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, false)) return false;
  const bool wasSleeping = prefs.getBool(NVS_SLEEP_KEY, false);
  if (wasSleeping) prefs.putBool(NVS_SLEEP_KEY, false);
  prefs.end();
  return wasSleeping;
}

bool showSplash(esp_reset_reason_t resetReason, bool resumedFromFullPowerOff) {
  // SD and network firmware updates finish with ESP.restart().
  if (resetReason == ESP_RST_SW) return true;
  if (resetReason == ESP_RST_DEEPSLEEP || resumedFromFullPowerOff) return false;
  // A physical reset and a battery reinsert can both report POWERON.
  return resetReason == ESP_RST_POWERON || resetReason == ESP_RST_EXT || resetReason == ESP_RST_UNKNOWN;
}

}  // namespace BootScreenPolicy

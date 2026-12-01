#include "X4cWakeTrace.h"

#include <BoardConfig.h>
#include <HalRTC.h>

#include <cstring>
namespace X4cWakeTrace {
RTC_NOINIT_ATTR Record record;
void captureEarly() {
  constexpr uint32_t magic = 0x58435754;
  const auto reset = esp_reset_reason();
  const uint32_t boots = reset == ESP_RST_DEEPSLEEP && record.magic == magic ? record.boots + 1 : 1;
  if (boots == 1) {
    record.sleepRtcOk = false;
    record.sleepSystem = 0;
    record.sleepRtcEnabled = -1;
  }
  record.magic = magic;
  record.boots = boots;
  record.resetReason = static_cast<int>(reset);
  record.wakeCause = static_cast<int>(esp_sleep_get_wakeup_cause());
  record.ext1Status = esp_sleep_get_ext1_wakeup_status();
  const int pin = BoardConfig::ACTIVE.input.power;
  record.powerPinLevel = pin >= 0 ? gpio_get_level(static_cast<gpio_num_t>(pin)) : -1;
  record.shortPressSetting = -1;
  record.classifiedWake = -1;
  record.bootRtcOk = false;
  record.restoredSystem = 0;
  record.restoreSource = 0;
}
void captureSleep(bool rtcEnabled) {
  record.sleepRtcEnabled = rtcEnabled ? 1 : 0;
  record.sleepSystem = time(nullptr);
  record.sleepRtcOk = halRTC.readTime(record.sleepRtc);
}
void captureBootRtc() { record.bootRtcOk = halRTC.readTime(record.bootRtc); }
void captureRestoredTime(int source) {
  record.restoredSystem = time(nullptr);
  record.restoreSource = source;
}
}  // namespace X4cWakeTrace

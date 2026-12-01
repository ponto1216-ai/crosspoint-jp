#pragma once
#include <Arduino.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_system.h>

namespace X4cWakeTrace {
struct Record {
  uint32_t magic;
  uint32_t boots;
  int resetReason;
  int wakeCause;
  uint64_t ext1Status;
  int powerPinLevel;
  int shortPressSetting;
  int classifiedWake;
  bool sleepRtcOk;
  struct tm sleepRtc;
  time_t sleepSystem;
  bool bootRtcOk;
  struct tm bootRtc;
  time_t restoredSystem;
  int restoreSource;
  int sleepRtcEnabled;
};
extern Record record;
void captureEarly();
void captureSleep(bool rtcEnabled);
void captureBootRtc();
void captureRestoredTime(int source);
}  // namespace X4cWakeTrace

#pragma once

#include <Arduino.h>
#include <BoardConfig.h>
#include <Wire.h>

namespace Cw2017Diagnostics {
struct Snapshot {
  bool supported = false;
  bool percentageKnown = false;
  bool voltageKnown = false;
  int version = -1, mode = -1, profileUpdated = -1, rawSoc = -1;
  uint16_t percentage = 0, millivolts = 0;
  unsigned long capturedMs = 0, readMs = 0;
};

// Only select a register and read it: never write MODE, BATINFO, or reset the
// gauge. The shared sensor bus was initialized by halRTC.begin() in setup().
inline Snapshot read() {
  Snapshot result;
  const auto& gauge = BoardConfig::ACTIVE.batteryGauge;
  result.capturedMs = millis();
  if (!BoardConfig::isX4Classic() || gauge.gaugeType != BoardConfig::GaugeType::Cw2017 || gauge.gaugeAddr == 0 ||
      gauge.i2cBus != 0) {
    return result;
  }
  result.supported = true;
  auto readByte = [&](uint8_t reg) -> int {
    Wire.beginTransmission(gauge.gaugeAddr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return -1;
    if (Wire.requestFrom(gauge.gaugeAddr, static_cast<uint8_t>(1), static_cast<uint8_t>(true)) != 1) return -1;
    return Wire.read();
  };
  // Register definitions/readiness and voltage scale match pinned SDK 18e73e16.
  result.version = readByte(0x00);
  result.mode = readByte(0x08);
  const int alert = readByte(0x0B);
  result.profileUpdated = alert < 0 ? -1 : ((alert & 0x80) != 0);
  result.rawSoc = readByte(0x04);
  const int hi = readByte(0x02), lo = readByte(0x03);
  result.percentageKnown = result.version >= 0 && (result.version & 0xFD) == 0x0D && result.mode == 0 &&
                           result.profileUpdated == 1 && result.rawSoc >= 0 && result.rawSoc <= 100;
  if (result.percentageKnown) result.percentage = static_cast<uint16_t>(result.rawSoc);
  result.voltageKnown = hi >= 0 && lo >= 0;
  if (result.voltageKnown) {
    const uint16_t raw14 = static_cast<uint16_t>(((hi & 0x3F) << 8) | lo);
    result.millivolts = static_cast<uint16_t>((raw14 * 5 + 8) >> 4);
  }
  result.readMs = millis() - result.capturedMs;
  return result;
}

template <typename Report>
void write(Report& report, const Snapshot& value) {
  report.printf("battery_gauge_supported=%s\n", value.supported ? "true" : "false");
  const char* status = !value.supported                              ? "unsupported"
                       : value.percentageKnown && value.voltageKnown ? "ok"
                       : value.percentageKnown || value.voltageKnown ? "partial"
                                                                     : "failed";
  report.printf("battery_read_status=%s\n", status);
  report.printf("battery_percentage_known=%s\nbattery_voltage_known=%s\n", value.percentageKnown ? "true" : "false",
                value.voltageKnown ? "true" : "false");
  if (value.percentageKnown)
    report.printf("battery_percentage=%u\n", value.percentage);
  else
    report.printf("battery_percentage=unknown\n");
  if (value.voltageKnown)
    report.printf("battery_voltage_mV=%u\n", value.millivolts);
  else
    report.printf("battery_voltage_mV=unknown\n");
  report.printf("battery_gauge_captured_ms=%lu\nbattery_gauge_read_ms=%lu\n", value.capturedMs, value.readMs);
  // -1 means read failed; profileUpdated only observes the update flag, not
  // whether the installed 80-byte profile matches this battery.
  report.printf("cw2017_version=%d\ncw2017_mode=%d\ncw2017_profile_updated=%d\ncw2017_soc_raw=%d\n", value.version,
                value.mode, value.profileUpdated, value.rawSoc);
  report.printf("battery_charging=unknown\nbattery_external_power=unknown\n");
}
}  // namespace Cw2017Diagnostics

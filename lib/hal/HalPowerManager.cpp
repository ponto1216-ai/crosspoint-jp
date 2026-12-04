#include "HalPowerManager.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <PowerManager.h>
#include <WiFi.h>
#include <esp_sleep.h>

#include <cassert>

#include "BootScreenPolicy.h"
#include "HalGPIO.h"

#ifndef X3_BATTERY_DIAGNOSTICS
#define X3_BATTERY_DIAGNOSTICS (LOG_LEVEL >= 2)
#endif

#if FREEINK_MCU_C3
namespace {
// BQ27220 TRM SLUUBD4A, standard commands (read-only, little endian).
constexpr uint8_t BQ27220_REMAINING_CAPACITY_REG = 0x10;
constexpr uint8_t BQ27220_FULL_CHARGE_CAPACITY_REG = 0x12;
constexpr uint8_t BQ27220_BATTERY_STATUS_REG = 0x0A;
constexpr uint8_t BQ27220_OPERATION_STATUS_REG = 0x3A;
constexpr uint8_t BQ27220_DESIGN_CAPACITY_REG = 0x3C;

bool readBatteryWord(uint8_t reg, uint16_t& value) {
  Wire.beginTransmission(I2C_ADDR_BQ27220);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  Wire.requestFrom(I2C_ADDR_BQ27220, static_cast<uint8_t>(2));
  if (Wire.available() < 2) return false;
  const uint8_t lo = Wire.read();
  const uint8_t hi = Wire.read();
  value = (static_cast<uint16_t>(hi) << 8) | lo;
  return true;
}

bool writeWord(uint8_t reg, uint16_t value) {
  delayMicroseconds(66);
  Wire.beginTransmission(I2C_ADDR_BQ27220);
  Wire.write(reg);
  Wire.write(static_cast<uint8_t>(value));
  Wire.write(static_cast<uint8_t>(value >> 8));
  const bool ok = Wire.endTransmission(true) == 0;
  delayMicroseconds(66);
  return ok;
}
bool readWord(uint8_t reg, uint16_t& value) { return readBatteryWord(reg, value); }
#include "Bq27220Capacity.h"

void logBatterySample(unsigned long pollMs, int oldSoc, int soc, bool jump, uint16_t operationStatus, bool operationOk,
                      unsigned long operationMs, unsigned long oldSocMs,
                      const Bq27220Observation::Result& observation) {
  uint16_t voltage = 0, current = 0, remaining = 0, full = 0;
  // Sequential reads in the same poll, not an atomic gauge snapshot. Failure
  // of one diagnostic register must not discard the other measurements or SOC.
  const bool voltageOk = readBatteryWord(BQ27220_VOLT_REG, voltage);
  const bool currentOk = readBatteryWord(BQ27220_CUR_REG, current);
  const bool remainingOk = readBatteryWord(BQ27220_REMAINING_CAPACITY_REG, remaining);
  const bool fullOk = readBatteryWord(BQ27220_FULL_CHARGE_CAPACITY_REG, full);
  uint16_t design = 0, batteryStatus = 0;
  const bool designOk = readBatteryWord(BQ27220_DESIGN_CAPACITY_REG, design);
  const bool batteryOk = readBatteryWord(BQ27220_BATTERY_STATUS_REG, batteryStatus);
  const unsigned long readMs = millis() - pollMs;
  // Finish all reads before serial output; logging must not stretch the sample.
  const int oldEdv2 =
      Bq27220Observation::flag(observation.previousStatus, Bq27220Observation::EDV2, observation.previousStatus >= 0);
  const int edv2 = Bq27220Observation::flag(operationStatus, Bq27220Observation::EDV2, operationOk);
  LOG_INF("BAT",
          "X3 GAUGE_OBS poll_ms=%lu op_ms=%lu prev_ms=%lu prev_op=%d op=%d edv2=%d->%d missed=%u "
          "soc_ok=%u old_soc_ms=%lu reasons=0x%X",
          pollMs, operationMs, static_cast<unsigned long>(observation.previousMs), observation.previousStatus,
          operationOk ? static_cast<int>(operationStatus) : -1, oldEdv2, edv2, observation.missed, soc >= 0, oldSocMs,
          observation.reasons | (jump ? 0x10 : 0));
  // OperationStatus was already sampled next to SOC, including on SOC failure.
  char batteryText[8] = "unknown", operationText[8] = "unknown";
  if (batteryOk) snprintf(batteryText, sizeof(batteryText), "0x%04X", batteryStatus);
  if (operationOk) snprintf(operationText, sizeof(operationText), "0x%04X", operationStatus);
  const unsigned gaugeValid = designOk | (batteryOk << 1) | (operationOk << 2);
  LOG_INF("BAT", "X3 GAUGE_STATE poll_ms=%lu design_mAh=%d battery_status=%s operation_status=%s valid=0x%X", pollMs,
          designOk ? static_cast<int>(design) : -1, batteryText, operationText, gaugeValid);
  const unsigned valid = voltageOk | (currentOk << 1) | (remainingOk << 2) | (fullOk << 3);
  // Use a value outside signed 16-bit range for an unavailable current.
  const int signedCurrent = currentOk ? (current >= 0x8000 ? static_cast<int>(current) - 0x10000 : current) : -32769;
  LOG_INF("BAT",
          "X3 %s poll_ms=%lu old_soc=%d soc=%d voltage_mV=%d current_mA=%d remaining_mAh=%d full_mAh=%d "
          "valid=0x%X read_ms=%lu",
          jump ? "SOC_JUMP" : "SAMPLE", pollMs, oldSoc, soc, voltageOk ? static_cast<int>(voltage) : -1, signedCurrent,
          remainingOk ? static_cast<int>(remaining) : -1, fullOk ? static_cast<int>(full) : -1, valid, readMs);
}
}  // namespace
#endif

HalPowerManager powerManager;  // Singleton instance

HalPowerManager::GaugeDiagnostics HalPowerManager::readGaugeDiagnostics() const {
  GaugeDiagnostics result;
#if FREEINK_MCU_C3
  if (!_batteryUseI2C) return result;
  result.supported = true;
  result.capacityStep = static_cast<uint8_t>(bq27220Load.step);
  result.capacityPending = _gaugeCapacityPending;
  result.capacityChanged = bq27220Load.changed;
  result.capacityVerified = bq27220Load.verified;
  result.capacityHadError = bq27220Load.failed;
  result.capturedMs = millis();
  const uint8_t registers[] = {BQ27220_SOC_REG,
                               BQ27220_VOLT_REG,
                               BQ27220_CUR_REG,
                               BQ27220_REMAINING_CAPACITY_REG,
                               BQ27220_FULL_CHARGE_CAPACITY_REG,
                               BQ27220_DESIGN_CAPACITY_REG,
                               BQ27220_BATTERY_STATUS_REG,
                               BQ27220_OPERATION_STATUS_REG};
  uint16_t* fields[] = {&result.soc,  &result.voltage, &result.current,       &result.remaining,
                        &result.full, &result.design,  &result.batteryStatus, &result.operationStatus};
  for (unsigned i = 0; i < 8; ++i)
    if (readBatteryWord(registers[i], *fields[i])) result.valid |= 1u << i;
  result.readMs = millis() - result.capturedMs;
#endif
  return result;
}

bool HalPowerManager::serviceGaugeCapacity() {
#if FREEINK_MCU_C3
  if (!_batteryUseI2C) return false;
  const auto oldStep = bq27220Load.step;
  const bool oldFailed = bq27220Load.failed;
  const bool pending = bq27220LoadStep(I2C_ADDR_BQ27220, 650, millis());
  _gaugeCapacityPending = pending;
  if (oldStep != bq27220Load.step || oldFailed != bq27220Load.failed)
    LOG_INF("BAT", "X3 CAPACITY step=%u pending=%u changed=%u verified=%u had_error=%u",
            static_cast<unsigned>(bq27220Load.step), pending, bq27220Load.changed, bq27220Load.verified,
            bq27220Load.failed);
  return pending;
#else
  return false;
#endif
}

void HalPowerManager::begin() {
#if FREEINK_MCU_C3
  if (gpio.deviceIsX3()) {
    // I2C initialization must follow the C3 X3/X4 fingerprint probe.
    Wire.begin(X3_I2C_SDA, X3_I2C_SCL, X3_I2C_FREQ);
    Wire.setTimeOut(4);
    _batteryUseI2C = true;
  } else {
    pinMode(BAT_GPIO0, INPUT);
  }
#else
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
#endif
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::captureBootDiagnostics() {
  if (bootDiagnosticsCaptured) return;
  bootDiagnosticsCaptured = true;
  const auto info = freeink::PowerManager::takeAbortedSleepInfo();
  abortedSleepInfo = {info.aborted, info.wakeupCause, info.wakePinLevel};
  if (info.aborted) {
    LOG_INF("PWR", "Previous deep-sleep entry aborted cause=%d wake_pin=%d", info.wakeupCause, info.wakePinLevel);
  }
}

void HalPowerManager::setPowerSaving(bool enabled) {
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active, force disabling power saving
    enabled = false;
  }

  // Held across the check and the switch: a Lock taken in between would find full speed, do
  // nothing, and then run at LOW_POWER_FREQ until the next key press.
  xSemaphoreTake(modeMutex, portMAX_DELAY);
  const LockMode mode = currentLockMode;

  if (mode == None && enabled && !isLowPower) {
    LOG_DBG("PWR", "Going to low-power mode");
    if (!setCpuFrequencyMhz(LOW_POWER_FREQ)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", LOW_POWER_FREQ);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = true;

  } else if ((!enabled || mode != None) && isLowPower) {
    LOG_DBG("PWR", "Restoring normal CPU frequency");
    if (!setCpuFrequencyMhz(normalFreq)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", normalFreq);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = false;
  }

  // Otherwise, no change needed
  xSemaphoreGive(modeMutex);
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio, bool useFullPowerOff) const {
  // Ensure that the power button has been released to avoid immediately turning back on if you're holding it
  while (gpio.isPressed(HalGPIO::BTN_POWER)) {
    delay(50);
    gpio.update();
  }
  // X3のGPIO13はSDカードとDS3231 RTCの共有電源レール。RTC有効時にLOWへ
  // ホールドすると、復帰後に時刻を失う。そのため完全電源断を行う経路だけで
  // FreeInkのレール停止を実行する。
  if (useFullPowerOff) {
    BootScreenPolicy::markFullPowerOffSleep();
    freeink::PowerManager::powerDownRailsForSleep();
#if FREEINK_MCU_C3
    if (gpio.deviceIsX4()) {
      // The C3 X4's GPIO13 is a battery-hold latch, not a peripheral rail.
      // BoardConfig asserts it HIGH at boot, while powerDownRailsForSleep()
      // intentionally handles only display/SD/touch/mic enables. Release the
      // latch here for the RTC-off full-power-off path; otherwise the X4 stays
      // powered in ESP deep sleep and can lose substantial charge overnight.
      const int8_t latch = BoardConfig::ACTIVE.power.latch0;
      if (latch >= 0 && !BoardConfig::latchConflictsWithBus(latch)) {
        const auto latchGpio = static_cast<gpio_num_t>(latch);
        gpio_hold_dis(latchGpio);
        pinMode(latch, OUTPUT);
        digitalWrite(latch, LOW);
        gpio_hold_en(latchGpio);
        LOG_INF("PWR", "X4 battery latch released on GPIO%d", latch);
        delay(20);
      } else {
        LOG_ERR("PWR", "X4 battery latch unavailable; using deep sleep");
      }
    }
#endif
  }

#if FREEINK_DEVICE_X4CLASSIC
  if (!useFullPowerOff) {
    // Upstream CrossPoint #3215: GPIO isolation in deep sleep drops an
    // unheld power latch. Classic also uses GPIO1 as its master rail.
    for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
      if (pin < 0 || BoardConfig::latchConflictsWithBus(pin)) continue;
      const auto latch = static_cast<gpio_num_t>(pin);
      gpio_hold_dis(latch);
      pinMode(pin, OUTPUT);
      digitalWrite(pin, HIGH);
      gpio_hold_en(latch);
    }
  }
#endif
  // The SDK uses the active BoardConfig profile for both the power button and
  // its wakeup API.  In particular, GPIO13 is a C3 X4 battery latch but an
  // X4C display signal, so it must never be hard-coded in an S3 build.
  freeink::PowerManager::deepSleepUntilPowerButton();
}

uint16_t HalPowerManager::getBatteryPercentage() const {
#if FREEINK_MCU_C3
  // Keep the X3/X4 code byte-for-byte compatible in its value scale: the
  // smoothing cache stores tenths, while this method returns a whole percent.
  if (_batteryUseI2C) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

    uint16_t soc = 0;
    const bool socOk = readBatteryWord(BQ27220_SOC_REG, soc);
    uint16_t operationStatus = 0;
    const bool operationOk = readBatteryWord(BQ27220_OPERATION_STATUS_REG, operationStatus);
    const unsigned long operationMs = millis();
    const auto observation = _batteryObservation.observe(operationMs, operationStatus, operationOk, socOk);
    const int delta = static_cast<int>(soc) - static_cast<int>(_batteryLastRawSoc);
    const bool jump =
        socOk && _batterySocValid && (delta >= BATTERY_SOC_JUMP_THRESHOLD || delta <= -BATTERY_SOC_JUMP_THRESHOLD);
    // No timer/task or new polling source: one extra standard-word read per
    // existing (on-demand, >= 1.5 s) poll. This is not an atomic snapshot.
    if (jump || observation.reasons || X3_BATTERY_DIAGNOSTICS) {
      logBatterySample(now, _batterySocValid ? static_cast<int>(_batteryLastRawSoc) : -1,
                       socOk ? static_cast<int>(soc) : -1, jump, operationStatus, operationOk, operationMs,
                       _batteryLastRawSocMs, observation);
    }
    if (!socOk) {
      LOG_DBG("BAT", "X3 SOC_READ_FAILED poll_ms=%lu cached_percent=%d", now, _batteryCachedPercent);
      _batteryLastPollMs = now;
      return _batteryCachedPercent;
    }
    _batteryLastRawSoc = soc;
    _batteryLastRawSocMs = now;
    _batterySocValid = true;
    _batteryCachedPercent = soc > 100 ? 100 : soc;
    _batteryLastPollMs = now;
    return _batteryCachedPercent;
  }
  static const BatteryMonitor battery = BatteryMonitor(BAT_GPIO0);

  const unsigned long now = millis();
  // X4 has no confirmed charge-status signal.  Its ADC sees the charger
  // voltage, so sampling during every redraw makes the displayed percentage
  // drift as the UI is operated.  A periodic sample is sufficient for a
  // battery estimate and keeps interaction independent from that voltage.
  if (_batteryCachedPercent != 0 && (now - _batteryLastPollMs) < BATTERY_ADC_POLL_MS) {
    return _batteryCachedPercent / 10;
  }

  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = 10 * battery.readPercentage();
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + battery.readPercentage() * 10) / 10;
  }
  _batteryLastPollMs = now;
  return _batteryCachedPercent / 10;
#else
  static const BatteryMonitor battery;
  const unsigned long now = millis();
  if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
    return _batteryCachedPercent;
  }

  uint16_t percent = 0;
  if (!battery.readPercentageChecked(percent)) {
    _batteryLastPollMs = now;
    return _batteryCachedPercent;
  }

  // S3 cache is stored directly in whole percent; C3 keeps its historic
  // tenths-based cache above for compatibility with the existing X4 UI.
  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = percent;
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + percent) / 10;
  }
  _batteryLastPollMs = now;
  return _batteryCachedPercent;
#endif
}

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}

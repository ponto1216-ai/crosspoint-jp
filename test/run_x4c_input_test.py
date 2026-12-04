#!/usr/bin/env python3
"""Run production raw-input and wake classification against real SDK profiles."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "lib/hal/HalGPIO.cpp").read_text(encoding="utf-8")
raw = source[source.index("bool HalGPIO::rawInputActive()"):source.index("unsigned long HalGPIO::getHeldTime()")]
wake = source[source.index("HalGPIO::WakeupReason HalGPIO::getWakeupReason()") :]
sleep = source[source.index("void HalGPIO::startDeepSleep("):source.index("void HalGPIO::verifyPowerButtonWakeup(")]
cpp = r'''
#include <cassert>
#include <cstdint>
#include <algorithm>
#include <BoardConfig.h>
enum { ESP_SLEEP_WAKEUP_UNDEFINED, ESP_SLEEP_WAKEUP_GPIO, ESP_SLEEP_WAKEUP_EXT1, ESP_SLEEP_WAKEUP_TIMER };
enum { ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_DEEPSLEEP, ESP_RST_SW };
int cause=ESP_SLEEP_WAKEUP_UNDEFINED, reset=ESP_RST_POWERON;
uint64_t wakeMask=0;
int levels[64], reads=0;
int digitalRead(int pin) { assert(pin>=0 && pin<64); ++reads; return levels[pin]; }
int esp_sleep_get_wakeup_cause(){return cause;}
int esp_reset_reason(){return reset;}
uint64_t esp_sleep_get_ext1_wakeup_status(){return wakeMask;}
int sleepStep=0;
int sleepMarks=0;
namespace BootScreenPolicy {
void markFullPowerOffSleep(){++sleepMarks;}
}
struct StorageStub {void shutdown(){assert(sleepStep++==0);}} Storage;
namespace freeink {
struct PowerManager {
  static void powerDownRailsForSleep(){assert(sleepStep++==FREEINK_DEVICE_X4CLASSIC);}
  static void deepSleepUntilPowerButton(){++sleepStep;}
};
}
struct InputManager {
  struct ButtonAdcSample {int raw=-1;};
  bool power=false; int adc1=-1,adc2=-1,adcReads=0;
  bool isPowerButtonPhysicallyPressed(){return power;}
  void readButtonAdc(ButtonAdcSample& a,ButtonAdcSample& b){++adcReads;a.raw=adc1;b.raw=adc2;}
};
struct HalGPIO {
  InputManager inputMgr; bool usb=false;
  enum class WakeupReason {PowerButton,AfterFlash,AfterUSBPower,Other};
  bool rawInputActive(); WakeupReason getWakeupReason() const;
  void startDeepSleep(bool);
  bool isUsbConnected() const{return usb;}
};
''' + raw + wake + sleep + r'''
int main(){
  HalGPIO gpio;
  using W=HalGPIO::WakeupReason;
  std::fill(levels,levels+64,HIGH);
  assert(!gpio.rawInputActive());
  gpio.inputMgr.power=true; assert(gpio.rawInputActive()); gpio.inputMgr.power=false;
  gpio.startDeepSleep(false);assert(sleepStep==1+FREEINK_DEVICE_X4CLASSIC);assert(sleepMarks==0);
  sleepStep=0;gpio.startDeepSleep(true);assert(sleepStep==2+FREEINK_DEVICE_X4CLASSIC);assert(sleepMarks==1);
#if FREEINK_DEVICE_X4CLASSIC
  const auto& in=BoardConfig::ACTIVE.input;
  for(int pin : {in.back,in.confirm,in.left,in.right,in.up,in.down}) {
    levels[pin]=LOW; assert(gpio.rawInputActive()); levels[pin]=HIGH;
    assert(!gpio.rawInputActive());
  }
  levels[4]=LOW; assert(!gpio.rawInputActive()); // GPIO4 is not a key.
  assert(gpio.inputMgr.adcReads==0);
  for(bool usb : {false,true}) {
    gpio.usb=usb;
    cause=ESP_SLEEP_WAKEUP_EXT1; reset=ESP_RST_DEEPSLEEP; wakeMask=1ULL<<in.power;
    assert(gpio.getWakeupReason()==W::PowerButton);
    wakeMask=1ULL<<in.up; assert(gpio.getWakeupReason()==W::Other);
    wakeMask=0; assert(gpio.getWakeupReason()==W::Other);
    cause=ESP_SLEEP_WAKEUP_UNDEFINED; reset=ESP_RST_POWERON;
    assert(gpio.getWakeupReason()==W::Other); // cold USB boot must remain usable
    cause=ESP_SLEEP_WAKEUP_TIMER; reset=ESP_RST_DEEPSLEEP;
    assert(gpio.getWakeupReason()==W::Other);
    cause=ESP_SLEEP_WAKEUP_EXT1; reset=ESP_RST_SW; wakeMask=1ULL<<in.power;
    assert(gpio.getWakeupReason()==W::Other);
  }
#else
  assert(reads==0);
  gpio.inputMgr.adc1=4095;gpio.inputMgr.adc2=4095;assert(!gpio.rawInputActive());
  gpio.inputMgr.adc1=100;assert(gpio.rawInputActive());
  gpio.inputMgr.adc1=4095;gpio.inputMgr.adc2=100;assert(gpio.rawInputActive());
  assert(gpio.getWakeupReason()==W::PowerButton);
  gpio.usb=true;assert(gpio.getWakeupReason()==W::AfterUSBPower);
  reset=ESP_RST_UNKNOWN;assert(gpio.getWakeupReason()==W::AfterFlash);
  reset=ESP_RST_DEEPSLEEP;cause=ESP_SLEEP_WAKEUP_GPIO;
  assert(gpio.getWakeupReason()==W::PowerButton);
  gpio.usb=false;assert(gpio.getWakeupReason()==W::Other);
#endif
}
'''
with tempfile.TemporaryDirectory(prefix="yomuka-x4c-input-") as directory:
    out = Path(directory)
    (out / "test.cpp").write_text(cpp, encoding="utf-8")
    hardware = root / "freeink-sdk/libs/hardware"
    for classic in (0, 1):
        exe = out / f"input-{classic}"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        f"-DFREEINK_DEVICE_X4CLASSIC={classic}", f"-DFREEINK_DEVICE_X4={1-classic}",
                        "-I" + str(hardware / "BoardConfig/include"),
                        "-I" + str(hardware / "XteinkDetect/test/host/stubs"),
                        str(out / "test.cpp"), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print("PASS: Classic six keys, EXT1 wake, cold boot; unchanged C3 raw input/wake")

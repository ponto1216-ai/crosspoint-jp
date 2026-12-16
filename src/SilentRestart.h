#pragma once

// ESP.restart() with an RTC_NOINIT flag that survives the software reboot, so
// setup() skips the boot splash and routes straight to a destination. Used to
// clear heap fragmentation accumulated during a Wi-Fi session on ESP32.
// Returns without rebooting during deep sleep teardown or in the simulator.

void silentRestart();            // home screen
void silentRestartToSettings();  // settings screen

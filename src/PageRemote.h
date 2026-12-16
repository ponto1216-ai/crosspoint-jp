#pragma once
#include <BlePageTurner.h>

#include <atomic>

namespace PageRemote {
// Main loop only. One logical page command, valid for the current pass.
inline int turn = 0;
inline std::atomic<bool> painted{false};
inline bleturner::Config config;
bool save();

inline bool showReaderToggle() {
#if FREEINK_CAP_BLE_HID_HOST
  return config.peerAddr[0] != '\0';
#else
  return false;
#endif
}

// The menu transition already stopped the radio. Returning to a painted
// page lets the normal heap checks gate reconnection to the saved peer.
inline void toggleFromReader() {
#if FREEINK_CAP_BLE_HID_HOST
  if (!showReaderToggle()) return;
  config.enabled = !config.enabled;
  if (!save()) config.enabled = !config.enabled;
#endif
}
}  // namespace PageRemote

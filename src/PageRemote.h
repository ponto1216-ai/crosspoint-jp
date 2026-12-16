#pragma once
#include <BlePageTurner.h>

#include <atomic>

namespace PageRemote {
// Main loop only. One logical page command, valid for the current pass.
inline int turn = 0;
inline std::atomic<bool> painted{false};
inline bleturner::Config config;
void save();
}  // namespace PageRemote

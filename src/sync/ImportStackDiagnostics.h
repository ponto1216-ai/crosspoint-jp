#pragma once

#if FREEINK_DEVICE_X4CLASSIC && !defined(SIMULATOR)
#include <Logging.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

namespace yomuka::sync {
inline void logImportStack(const char* stage) {
#if FREEINK_DEVICE_X4CLASSIC && !defined(SIMULATOR)
  // ESP-IDF reports bytes, and the minimum is over the task's entire lifetime.
  const auto minimumFree = uxTaskGetStackHighWaterMark(nullptr);
  LOG_INF("SYNC", "stack stage=%s task=%s min_free_bytes=%u", stage, pcTaskGetName(nullptr),
          static_cast<unsigned>(minimumFree));
#else
  (void)stage;
#endif
}
}  // namespace yomuka::sync

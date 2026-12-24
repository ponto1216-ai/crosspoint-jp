#include "TlsHeapReclaim.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <FontManager.h>
#include <GfxRenderer.h>
#include <Logging.h>

#include <cstring>

#ifndef SIMULATOR
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
extern "C" {
#include <esp_mem.h>
}
#include <mbedtls/platform.h>
#endif

void reclaimHeapForTls(GfxRenderer& renderer, const char* tag) {
  const uint32_t heapBefore = ESP.getFreeHeap();
  const uint32_t blockBefore = ESP.getMaxAllocHeap();

  FontManager& fontManager = FontManager::getInstance();
  if (ExternalFont* uiFont = fontManager.getActiveUiFont()) uiFont->unload();
  if (ExternalFont* readerFont = fontManager.getActiveFont()) readerFont->unload();

  if (FontCacheManager* cacheManager = renderer.getFontCacheManager()) {
    // SD reader fonts can retain glyph, kern, vertical-substitution and
    // advance-table allocations after the reader has closed. Rebuild these
    // lazily after the transfer so HTTPS has the largest possible contiguous
    // heap block on X3.
    cacheManager->releaseSdFontCaches();
    cacheManager->releaseSdFontVerticalGlyphs();
  }

  LOG_DBG(tag, "Reclaimed for TLS: heap=%u->%u maxAlloc=%u->%u", heapBefore, ESP.getFreeHeap(), blockBefore,
          ESP.getMaxAllocHeap());
}

#ifndef SIMULATOR
namespace {
constexpr size_t TLS_FB_MIN_ALLOC_BYTES = 4096;
constexpr uint32_t TLS_FB_MIN_STORAGE_BYTES = 36000;

uint8_t* gSlot0 = nullptr;
uint8_t* gSlot1 = nullptr;
size_t gSlotSize = 0;
bool gSlot0Used = false;
bool gSlot1Used = false;
uint32_t gPoolHits = 0;
TaskHandle_t gOwnerTask = nullptr;

void* tlsFrameBufferCalloc(size_t n, size_t size) {
  if (n == 0 || size == 0 || size > SIZE_MAX / n) {
    return esp_mbedtls_mem_calloc(n, size);
  }
  const size_t total = n * size;
  if (xTaskGetCurrentTaskHandle() == gOwnerTask && total >= TLS_FB_MIN_ALLOC_BYTES && total <= gSlotSize) {
    if (gSlot0 && !gSlot0Used) {
      gSlot0Used = true;
      gPoolHits++;
      memset(gSlot0, 0, total);
      return gSlot0;
    }
    if (gSlot1 && !gSlot1Used) {
      gSlot1Used = true;
      gPoolHits++;
      memset(gSlot1, 0, total);
      return gSlot1;
    }
  }
  return esp_mbedtls_mem_calloc(n, size);
}

void tlsFrameBufferFree(void* ptr) {
  if (!ptr) return;
  if (ptr == gSlot0 && gSlot0Used) {
    gSlot0Used = false;
    return;
  }
  if (ptr == gSlot1 && gSlot1Used) {
    gSlot1Used = false;
    return;
  }
  esp_mbedtls_mem_free(ptr);
}
}  // namespace
#endif

TlsFrameBufferLoan::TlsFrameBufferLoan(GfxRenderer& renderer, const char* tag) : renderer_(renderer), tag_(tag) {
#ifndef SIMULATOR
  if (gOwnerTask != nullptr || !renderer_.hasFrameBuffer()) return;

  uint32_t bufSize = 0;
  uint8_t* storage = renderer_.lendFrameBufferForTls(&bufSize);
  if (storage == nullptr || bufSize < TLS_FB_MIN_STORAGE_BYTES) {
    if (storage != nullptr) renderer_.returnFrameBufferFromTls();
    return;
  }

  gSlotSize = (static_cast<size_t>(bufSize) / 2) & ~static_cast<size_t>(7);
  gSlot0 = storage;
  gSlot1 = storage + gSlotSize;
  gSlot0Used = false;
  gSlot1Used = false;
  gPoolHits = 0;
  gOwnerTask = xTaskGetCurrentTaskHandle();

  mbedtls_platform_set_calloc_free(tlsFrameBufferCalloc, tlsFrameBufferFree);
  active_ = true;
  LOG_INF(tag_, "Lent framebuffer to mbedTLS (slot=%uB heap=%u maxAlloc=%u)", static_cast<unsigned>(gSlotSize),
          ESP.getFreeHeap(), ESP.getMaxAllocHeap());
#endif
}

void TlsFrameBufferLoan::end() {
  if (!active_) return;
  active_ = false;
#ifndef SIMULATOR
  mbedtls_platform_set_calloc_free(esp_mbedtls_mem_calloc, esp_mbedtls_mem_free);
  if (gSlot0Used || gSlot1Used) {
    LOG_ERR(tag_, "Lent mbedTLS slot still active on return (s0=%d s1=%d)", gSlot0Used ? 1 : 0, gSlot1Used ? 1 : 0);
  }
  poolHits_ = gPoolHits;
  gSlot0 = nullptr;
  gSlot1 = nullptr;
  gSlotSize = 0;
  gSlot0Used = false;
  gSlot1Used = false;
  gOwnerTask = nullptr;
  renderer_.returnFrameBufferFromTls();
  LOG_INF(tag_, "Returned framebuffer from mbedTLS (hits=%u heap=%u maxAlloc=%u)", static_cast<unsigned>(poolHits_),
          ESP.getFreeHeap(), ESP.getMaxAllocHeap());
#endif
}

#pragma once

#include <Arduino.h>
#include <CrossPointSettings.h>
#include <GfxRenderer.h>
#include <HalTiltSensor.h>
#include <ImageRenderBudget.h>
#include <Logging.h>

#include <cstdlib>
#include <memory>
#include <new>

#include "MappedInputManager.h"

namespace ReaderUtils {

constexpr unsigned long GO_HOME_MS = 1000;

inline void applyOrientation(GfxRenderer& renderer, const uint8_t orientation) {
  switch (orientation) {
    case CrossPointSettings::ORIENTATION::PORTRAIT:
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeClockwise);
      break;
    case CrossPointSettings::ORIENTATION::INVERTED:
      renderer.setOrientation(GfxRenderer::Orientation::PortraitInverted);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CCW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeCounterClockwise);
      break;
    default:
      break;
  }
}

struct PageTurnResult {
  bool prev;
  bool next;
  bool fromTilt;
};

inline PageTurnResult detectPageTurn(const MappedInputManager& input, const bool reverseFrontButtons = false,
                                     const bool reverseSideButtons = false) {
  const bool usePress = !SETTINGS.longPressChapterSkip;
  const bool tiltNext = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedForward();
  const bool tiltPrev = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedBack();
  const bool sideBack = usePress ? input.wasPressed(MappedInputManager::Button::PageBack)
                                 : input.wasReleased(MappedInputManager::Button::PageBack);
  const bool sideForward = usePress ? input.wasPressed(MappedInputManager::Button::PageForward)
                                    : input.wasReleased(MappedInputManager::Button::PageForward);
  const bool frontBack = usePress ? input.wasPressed(MappedInputManager::Button::Left)
                                  : input.wasReleased(MappedInputManager::Button::Left);
  const bool frontForward = usePress ? input.wasPressed(MappedInputManager::Button::Right)
                                     : input.wasReleased(MappedInputManager::Button::Right);
  const bool powerTurn = SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN &&
                         input.wasReleased(MappedInputManager::Button::Power);
  const bool prev =
      tiltPrev || (reverseFrontButtons ? frontForward : frontBack) || (reverseSideButtons ? sideForward : sideBack);
  const bool next = tiltNext || powerTurn || (reverseFrontButtons ? frontBack : frontForward) ||
                    (reverseSideButtons ? sideBack : sideForward);
  return {prev, next, tiltPrev || tiltNext};
}

inline void displayWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh) {
  if (pagesUntilFullRefresh <= 1) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    renderer.displayBuffer();
    pagesUntilFullRefresh--;
  }
}

// Display the B/W base of a page whose grayscale pass follows.
// Matches upstream CrossPoint: periodic cleanup runs HALF_REFRESH followed by
// preconditionGrayscale() so X3 settles properly; regular pages call
// displayGrayscaleBase(FAST_REFRESH) so X3 runs its pre-conditioning waveform
// and X4 Classic snapshots its B/W base for absolute-plane grayscale folding.
inline void displayGrayscaleBaseWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh) {
  if (pagesUntilFullRefresh <= 1) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    renderer.preconditionGrayscale();
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
    pagesUntilFullRefresh--;
  }
}

constexpr int GRAYSCALE_STRIP_ROWS = 80;

struct FreeDeleter {
  void operator()(uint8_t* p) const { std::free(p); }
};
using StripScratchPtr = std::unique_ptr<uint8_t, FreeDeleter>;

// Allocate a tiled grayscale strip buffer with malloc() only when internal RAM
// retains enough headroom for concurrent tasks (NimBLE, history saves, SdFat).
// Uses malloc() rather than nothrow new[] because ESP32-C3 (-fno-exceptions)
// can terminate on failed nothrow operator new[].
inline StripScratchPtr allocateStripScratch(const size_t stripBytes,
                                            const size_t headroomBytes = imagerenderbudget::MIN_STORE_HEADROOM_BYTES) {
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t maxAlloc = ESP.getMaxAllocHeap();
  if (!imagerenderbudget::canAllocateStripBuffer(stripBytes, freeHeap, maxAlloc, headroomBytes)) {
    return StripScratchPtr(nullptr, FreeDeleter{});
  }
  return StripScratchPtr(static_cast<uint8_t*>(std::malloc(stripBytes)), FreeDeleter{});
}

// Grayscale anti-aliasing pass. Uses tiled strip rendering (~8 KB scratch,
// keeping the BW framebuffer intact) when the panel supports strip uploads
// (X3 / X4), and falls back to low-heap-guarded storeBwBuffer() otherwise
// (X4 Classic with PSRAM / simulator).
// Only the content callback is re-rendered — status bars and other overlays
// should be drawn before calling this.
// Kept as a template to avoid std::function overhead; instantiated once per reader type.
template <typename RenderFn>
bool renderAntiAliased(GfxRenderer& renderer, RenderFn&& renderFn, uint8_t* preallocatedStrip = nullptr) {
  if (renderer.supportsStripGrayscale()) {
    const int gh = renderer.getDisplayHeight();
    const size_t stripBytes = static_cast<size_t>(renderer.getDisplayWidthBytes()) * GRAYSCALE_STRIP_ROWS;
    StripScratchPtr ownedScratch(nullptr, FreeDeleter{});
    uint8_t* scratch = preallocatedStrip;
    if (!scratch) {
      ownedScratch = allocateStripScratch(stripBytes, imagerenderbudget::TEXT_AA_STRIP_HEADROOM_BYTES);
      scratch = ownedScratch.get();
    }
    if (!scratch) {
      LOG_INF("READER", "Skipping text anti-aliasing (low heap for %u B strip scratch: free=%u maxAlloc=%u)",
              static_cast<unsigned>(stripBytes), static_cast<unsigned>(ESP.getFreeHeap()),
              static_cast<unsigned>(ESP.getMaxAllocHeap()));
      return false;
    }

    renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
    for (int y = 0; y < gh; y += GRAYSCALE_STRIP_ROWS) {
      const int rows = (gh - y < GRAYSCALE_STRIP_ROWS) ? (gh - y) : GRAYSCALE_STRIP_ROWS;
      renderer.beginStripTarget(scratch, y, rows);
      renderer.clearScreen(0x00);
      renderFn();
      renderer.endStripTarget();
      renderer.writeGrayscalePlaneStrip(true, scratch, y, rows);
    }

    renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
    for (int y = 0; y < gh; y += GRAYSCALE_STRIP_ROWS) {
      const int rows = (gh - y < GRAYSCALE_STRIP_ROWS) ? (gh - y) : GRAYSCALE_STRIP_ROWS;
      renderer.beginStripTarget(scratch, y, rows);
      renderer.clearScreen(0x00);
      renderFn();
      renderer.endStripTarget();
      renderer.writeGrayscalePlaneStrip(false, scratch, y, rows);
    }

    renderer.setRenderMode(GfxRenderer::BW);
    renderer.displayGrayBuffer();
    renderer.cleanupGrayscaleWithFrameBuffer();
    return true;
  }

  const size_t freeHeap = ESP.getFreeHeap();
  const size_t maxAlloc = ESP.getMaxAllocHeap();
  if (!imagerenderbudget::canStoreBwBuffer(renderer.getBufferSize(), freeHeap, maxAlloc)) {
    LOG_INF("READER", "Skipping text anti-aliasing (low heap: free=%u maxAlloc=%u need=%u)",
            static_cast<unsigned>(freeHeap), static_cast<unsigned>(maxAlloc),
            static_cast<unsigned>(renderer.getBufferSize() + imagerenderbudget::MIN_STORE_HEADROOM_BYTES));
    return false;
  }

  if (!renderer.storeBwBuffer()) {
    LOG_ERR("READER", "Failed to store BW buffer for anti-aliasing");
    return false;
  }

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
  renderFn();
  renderer.copyGrayscaleLsbBuffers();

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
  renderFn();
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);

  renderer.restoreBwBuffer();
  return true;
}

}  // namespace ReaderUtils

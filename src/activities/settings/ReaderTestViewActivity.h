#pragma once

#include <cstdint>

#include "BookReaderSettings.h"
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

class ReaderTestViewActivity final : public Activity {
  enum class AdjustMode : uint8_t {
    None = 0,
    LineSpacing,
    CharSpacing,
    ExtraSpacing,
    FontSize,
    ScreenMargin,
    RubyEnabled,
    RubyOffset,
  };

  bool vertical = false;
  AdjustMode adjustMode = AdjustMode::None;
  uint16_t dirtyDirectionFields = 0;
  bool ignoreOpeningConfirmRelease = true;
  bool confirmLongPressHandled = false;
  uint8_t samplePage = 0;
  uint64_t bookFingerprint = 0;
  int8_t initialVertical = -1;
  ButtonNavigator buttonNavigator{300, 500};

  void advanceAdjustMode();
  void adjustLineSpacing(int delta);
  void adjustCharSpacing(int delta);
  void adjustExtraSpacing(int delta);
  void adjustFontSize(int delta);
  void adjustScreenMargin(int delta);
  void setRubyEnabled(bool enabled);
  void adjustRubyOffset(bool xAxis, int delta);
  void resetRubyOffset();
  void persistPendingChanges();

 public:
  explicit ReaderTestViewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, uint64_t bookFingerprint = 0,
                                  int8_t initialVertical = -1)
      : Activity("ReaderTestView", renderer, mappedInput),
        bookFingerprint(bookFingerprint),
        initialVertical(initialVertical) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool supportsUiLandscape() const override { return true; }
};

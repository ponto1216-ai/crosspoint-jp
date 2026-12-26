#pragma once

#include <SdCardFont.h>
#include <SdCardFontRegistry.h>

#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

class FontSelectionActivity final : public Activity {
 public:
  explicit FontSelectionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, SdCardFontRegistry* registry,
                                 bool isVertical = false);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool supportsUiLandscape() const override { return true; }

 private:
  void navigateBy(int delta);
  void handleSelection();
  const SdCardFontFileInfo* resolveSpecimenFile(const std::string& familyName) const;
  void drawSpecimen(int x, int y, int width, int height);

  struct FontEntry {
    std::string name;
    bool isBuiltin;
    uint8_t settingIndex;  // index used by valueSetter
  };

  static constexpr int kSpecimenPointSize = 14;
  static constexpr unsigned long kSpecimenDebounceMs = 260;

  SdCardFontRegistry* registry_;
  bool isVertical_;
  ButtonNavigator buttonNavigator_;
  std::vector<FontEntry> fonts_;
  int selectedIndex_ = 0;

  // Plan B: keep the most recently loaded Regular-only specimen font resident
  // while on this screen so repeated renders avoid reloading from SD.
  std::unique_ptr<SdCardFont> cachedSdFont_;
  std::string cachedSdPath_;
  uint8_t cachedSdPointSize_ = 0;
  bool cachedSdJapanese_ = false;

  // Plan C: update the list selection immediately and load the SD specimen
  // once navigation pauses.
  bool specimenPending_ = false;
  unsigned long specimenDeadlineMs_ = 0;
};

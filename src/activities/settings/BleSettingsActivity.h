#pragma once

#include <GfxRenderer.h>
#include <I18n.h>

#include <vector>

#include "../Activity.h"
#include "PageRemote.h"
#include "components/UITheme.h"
#include "util/ButtonNavigator.h"

class MappedInputManager;

/**
 * Activity for pairing a Bluetooth page turner
 */
class BleSettingsActivity final : public Activity {
 public:
  explicit BleSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("BleSettings", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool supportsUiLandscape() const override { return true; }

 private:
  enum class Command { Toggle, Scan, Pair, Forget, Next, Previous, Reset };
  struct Row {
    Command command;
    std::string label;
    std::string addr;
    std::string value;
  };
  void refresh();
  void learnButton();
  bleturner::Action learning = bleturner::Action::None;
  std::string learningAddr;
  uint32_t learnSince = 0;
  uint32_t pressedAt = 0;
  uint32_t code = 0;
  void activate(Row row);
  ButtonNavigator buttonNavigator;
  int selectedIndex = 0;
  std::vector<Row> rows;
  uint32_t lastStatus = UINT32_MAX;
  bool failed = false;
};

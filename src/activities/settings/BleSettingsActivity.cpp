#if FREEINK_CAP_BLE_HID_HOST
#include "BleSettingsActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "I18nKeys.h"
#include "MappedInputManager.h"
#include "PageRemote.h"
#include "components/UiLayout.h"
#include "fontIds.h"

void BleSettingsActivity::onEnter() {
  Activity::onEnter();

  if (PageRemote::config.enabled) failed = !bleturner::switchOn();
  refresh();
}

void BleSettingsActivity::refresh() {
  const auto st = bleturner::status();
  const bool enabled = PageRemote::config.enabled;
  std::string state = enabled ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
  if (failed) state = tr(STR_CONNECTION_FAILED);
  if (st.connecting) state = tr(STR_CONNECTING);
  if (st.connected && !failed) state = tr(STR_CONNECTED);
  std::vector<Row> next{{Command::Toggle, "Bluetooth", "", state}};
  if (enabled) {
    next.push_back({Command::Scan, st.scanning ? tr(STR_SCANNING) : tr(STR_BLE_SCAN), "", ""});
    if (st.connected) {
      const auto peer = bleturner::linked();
      const auto& cfg = PageRemote::config;
      const auto* table = bleturner::tableFor(cfg.remotes, cfg.remoteCount, peer.addr, peer.name);
      auto addMapping = [&](Command command, const char* label, bleturner::Action action) {
        char key[32]{};
        bleturner::Binding binding;
        if (table && bleturner::find(*table, action, binding)) bleturner::formatCode(key, sizeof(key), binding);
        next.push_back({command, label, peer.addr, learning == action ? "..." : key});
      };
      addMapping(Command::Next, tr(STR_NEXT), bleturner::Action::NextPage);
      addMapping(Command::Previous, tr(STR_PREVIOUS), bleturner::Action::PrevPage);
      next.push_back({Command::Reset, tr(STR_RESET), peer.addr, peer.name});
    }
    if (st.running) {
      for (uint8_t i = 0; i < bleturner::bondCount(); ++i) {
        const auto peer = bleturner::bond(i);
        next.push_back({Command::Forget, peer.name, peer.addr, tr(STR_FORGET_BUTTON)});
      }
      for (uint8_t i = 0; i < bleturner::foundCount(); ++i) {
        const auto peer = bleturner::found(i);
        next.push_back({Command::Pair, peer.name, peer.addr, tr(STR_CONNECT)});
      }
    }
  }
  {
    RenderLock lock(*this);
    rows.swap(next);
    selectedIndex = std::min(selectedIndex, static_cast<int>(rows.size()) - 1);
  }
  requestUpdate();
}

void BleSettingsActivity::activate(Row row) {
  auto& cfg = PageRemote::config;
  failed = false;
  switch (row.command) {
    case Command::Toggle:
      cfg.enabled = !cfg.enabled;
      failed = !(cfg.enabled ? bleturner::switchOn() : bleturner::switchOff());
      PageRemote::save();
      break;
    case Command::Scan:
      if (!bleturner::switchOn())
        failed = true;
      else
        bleturner::scan(bleturner::status().scanning ? 0 : 12000);
      break;
    case Command::Pair:
      bleturner::scan(0);
      selectedIndex = 0;
      failed = !bleturner::pair(row.addr.c_str(), row.label.c_str());
      break;
    case Command::Next:
    case Command::Previous: {
      bleturner::Event stale;
      while (bleturner::pollEvent(stale)) {
      }
      learning = row.command == Command::Next ? bleturner::Action::NextPage : bleturner::Action::PrevPage;
      learningAddr = row.addr;
      learnSince = millis();
      code = 0;
      break;
    }
    case Command::Reset:
      bleturner::forgetRemote(cfg.remotes, cfg.remoteCount, row.addr.c_str());
      PageRemote::save();
      break;
    case Command::Forget:
      bleturner::forget(row.addr.c_str());
      PageRemote::save();
      selectedIndex = 0;
      break;
  }
  refresh();
}

void BleSettingsActivity::learnButton() {
  if (!bleturner::status().connected || learningAddr != bleturner::linked().addr) {
    learning = bleturner::Action::None;
    refresh();
    return;
  }
  bleturner::Event event;
  bool released = false;
  bool hold = false;
  while (bleturner::pollEvent(event)) {
    if (event.pressed) {
      code = event.code;
      pressedAt = event.atMs;
      learnSince = millis();
    } else if (code && event.code == code) {
      if (event.wasRest) {
        code = 0;
      } else {
        released = true;
        hold = event.atMs - pressedAt >= bleturner::kHoldMs;
        break;
      }
    }
  }
  if (!released && millis() - learnSince < bleturner::kWaitMs) return;
  if (code) {
    auto& cfg = PageRemote::config;
    auto* table =
        bleturner::editableTable(cfg.remotes, cfg.remoteCount, learningAddr.c_str(), bleturner::linked().name);
    failed = !table || !bleturner::learn(*table, learning, code, hold);
    if (!failed) PageRemote::save();
  }
  learning = bleturner::Action::None;
  refresh();
}

void BleSettingsActivity::loop() {
  if (PageRemote::config.enabled && bleturner::service()) {
    selectedIndex = 0;
    PageRemote::save();
  }
  if (PageRemote::config.enabled && PageRemote::config.peerAddr[0] == '\0' && bleturner::status().running &&
      !bleturner::status().connecting && !bleturner::status().scanning && bleturner::bondCount() == 1) {
    const auto bonded = bleturner::bond(0);
    if (bonded.addr && bonded.addr[0] != '\0') {
      strncpy(PageRemote::config.peerAddr, bonded.addr, sizeof(PageRemote::config.peerAddr) - 1);
      PageRemote::config.peerAddr[sizeof(PageRemote::config.peerAddr) - 1] = '\0';
      strncpy(PageRemote::config.peerName, bonded.name ? bonded.name : "", sizeof(PageRemote::config.peerName) - 1);
      PageRemote::config.peerName[sizeof(PageRemote::config.peerName) - 1] = '\0';
      PageRemote::save();
    }
  }
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    if (learning != bleturner::Action::None) {
      learning = bleturner::Action::None;
      refresh();
      return;
    }
    finish();
    return;
  }
  if (learning != bleturner::Action::None) {
    learnButton();
    return;
  }
  char addr[18]{};
  const bool rejected = bleturner::takeConnectFailure(addr, sizeof(addr));
  if (rejected) failed = true;
  const auto st = bleturner::status();
  const uint32_t status = st.running | (st.connected << 1) | (st.connecting << 2) | (st.scanning << 3) |
                          (bleturner::bondCount() << 8) | (bleturner::foundCount() << 16);
  if (status != lastStatus || rejected) {
    lastStatus = status;
    refresh();
    return;  // Never act on a row that just changed under the cursor.
  }
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    activate(rows[selectedIndex]);
    return;
  }
  buttonNavigator.onNextRelease([this] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, rows.size());
    requestUpdate();
  });
  buttonNavigator.onPreviousRelease([this] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, rows.size());
    requestUpdate();
  });
}

void BleSettingsActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();
  const auto layout = UiLayout::from(renderer);
  const bool portraitInverted = renderer.getOrientation() == GfxRenderer::Orientation::PortraitInverted;
  const int topHintGutter = portraitInverted ? metrics.buttonHintsHeight + metrics.verticalSpacing : 0;

  const int headerY = layout.content.y + metrics.topPadding + topHintGutter;
  GUI.drawHeader(renderer, Rect{layout.content.x, headerY, layout.content.width, metrics.headerHeight},
                 learning == bleturner::Action::None ? tr(STR_BLE_TURNER) : tr(STR_PRESS_ANY_CONTINUE));

  const int contentTop = headerY + metrics.headerHeight + metrics.verticalSpacing;
  const int bottomHints = layout.landscape ? 0 : metrics.buttonHintsHeight + metrics.verticalSpacing;
  const int contentHeight = layout.content.y + layout.content.height - contentTop - bottomHints;
  GUI.drawList(
      renderer, Rect{layout.content.x, contentTop, layout.content.width, contentHeight}, rows.size(), selectedIndex,
      [this](int index) { return rows[index].label; }, nullptr, nullptr,
      [this](int index) { return rows[index].value; }, true);

  // Button hints
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
#endif

#include "ReaderTestViewActivity.h"

#include <EpdFontFamily.h>
#include <Epub/ParsedText.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <FontManager.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <I18n.h>
#include <ImageRenderBudget.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "SdCardFontGlobals.h"
#include "activities/reader/ReaderUtils.h"
#include "components/UITheme.h"
#include "components/UiLayout.h"
#include "fontIds.h"

namespace {

BlockStyle makeSampleBlockStyle(const DirectionSettings& settings) {
  BlockStyle style;
  style.textAlignDefined = true;
  style.alignment = (settings.paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                        ? CssTextAlign::Justify
                        : static_cast<CssTextAlign>(settings.paragraphAlignment);
  return style;
}

// This uses the reader's layout and ruby renderer, not a UI-font mock-up.
// Keep ruby, non-ruby, monoruby, group ruby, emphasis, and kinsoku samples on
// screen so every reading setting can be verified directly against real EPUBs.
ParsedText makeSampleLine(const DirectionSettings& settings, const size_t sampleIndex, std::string& regularGlyphs,
                          std::string& boldGlyphs) {
  ParsedText parsed(settings.hyphenationEnabled != 0, makeSampleBlockStyle(settings), settings.firstLineIndent != 0,
                    settings.tateChuYokoMaxDigits);
  const auto add = [&parsed, &regularGlyphs](const char* body) {
    parsed.addWord(body, EpdFontFamily::REGULAR);
    regularGlyphs += body;
  };
  const auto addBold = [&parsed, &boldGlyphs](const char* body) {
    parsed.addWord(body, EpdFontFamily::BOLD);
    boldGlyphs += body;
  };
  const auto addUtf8Chars = [&add](const char* text) {
    const char* cursor = text;
    while (*cursor) {
      const unsigned char c = static_cast<unsigned char>(*cursor);
      const size_t bytes = c < 0x80 ? 1 : (c < 0xE0 ? 2 : (c < 0xF0 ? 3 : 4));
      std::string ch(cursor, bytes);
      add(ch.c_str());
      cursor += bytes;
    }
  };
  const auto addRubyGroup = [&parsed, &addUtf8Chars, &regularGlyphs](const char* base, const char* ruby) {
    const size_t startIndex = parsed.size();
    addUtf8Chars(base);
    const size_t baseCount = parsed.size() - startIndex;
    if (baseCount > 0 && ruby != nullptr && *ruby != '\0') {
      parsed.setRubyForWordAt(startIndex, ruby, baseCount);
      regularGlyphs += ruby;
    }
  };

  if (sampleIndex >= 9 && sampleIndex <= 12) {
    static constexpr const char* kEnglish[] = {
        "The quick brown fox jumps over the lazy dog.",
        "Reading together makes small moments memorable.",
        "Words, punctuation, and spacing should be easy to read.",
        "A well-set page keeps the next line in view.",
    };
    const char* cursor = kEnglish[(sampleIndex - 9) % 4];
    while (*cursor) {
      const char* end = cursor;
      while (*end && *end != ' ') ++end;
      if (*end == ' ') ++end;
      std::string token(cursor, static_cast<size_t>(end - cursor));
      add(token.c_str());
      cursor = end;
    }
    return parsed;
  }

  switch (sampleIndex) {
    case 0:
      // Group ruby (longer and shorter than base) + monoruby centering check.
      addRubyGroup("第一列", "だいいちれつ");
      addUtf8Chars("の本文です。");
      addRubyGroup("量産型", "マス");
      addUtf8Chars("や");
      addRubyGroup("星", "ほし");
      addRubyGroup("空", "ぞら");
      addUtf8Chars("のルビ位置を確認します。");
      return parsed;
    case 1:
      // Keep two-digit runs as independent words so vertical layout exercises
      // the same tate-chu-yoko path as EPUB text instead of grouping with ASCII.
      addUtf8Chars("第二列（");
      add("ABC");
      add(" ");
      add("12");
      add(" ");
      add("123");
      add("ー");
      addUtf8Chars("）です。");
      return parsed;
    case 2: {
      addUtf8Chars("第三列は");
      const size_t emphasisStart = parsed.size();
      addUtf8Chars("圏点確認");
      parsed.setEmphasisFrom(emphasisStart, TextEmphasis::FilledSesame);
      addUtf8Chars("です。");
      return parsed;
    }
    case 3:
      addRubyGroup("第四列", "だいよんれつ");
      parsed.setEmphasisFrom(0, TextEmphasis::FilledSesame);
      addUtf8Chars("はルビ・圏点併用です。");
      return parsed;
    case 4:
      addUtf8Chars("第五列は太字確認です。");
      add(" ");
      addBold("太");
      addBold("字");
      add("・");
      addBold("Bold");
      return parsed;
    case 5:
      addUtf8Chars("第六列は通常本文です。");
      return parsed;
    case 6:
      // Long wrapped paragraph with a 4-char group ruby containing small kana.
      addRubyGroup("第七列", "だいななれつ");
      addUtf8Chars("の本文です。これは改行位置を確認するための長い文章です。");
      addRubyGroup("星暦式典", "バインディング");
      addUtf8Chars("のような熟語ルビと、表示設定による行送り・地揃えも確認します。");
      return parsed;
    case 7:
      addUtf8Chars("第八列はルビなし本文です。");
      return parsed;
    case 8:
      addUtf8Chars("第九列『春夏秋冬』です。");
      return parsed;
    case 13:
      addUtf8Chars("今日はきゃ、きゅ、きょを読みます。小さなっも続きます。");
      return parsed;
    case 14:
      // Two 4-char group rubies at different offsets to exercise mid-word ruby
      // splitting, small-kana avoidance, and kinsoku compression across sizes.
      addUtf8Chars("句読点が行末に来るとき、次の行との間隔や追い込みを確かめます。");
      addRubyGroup("天体観測", "プラネタリウム");
      addUtf8Chars("の記録を眺めながら、");
      addRubyGroup("連星式典", "バインディング");
      addUtf8Chars("の手順と、長い熟語ルビが折り返される様子を確認します。");
      return parsed;
    case 15:
      // Ellipses, dashes, tightened 。」 pair, and opening quote before ruby.
      addUtf8Chars("……と――が続く。「はい。」と答えた。次の行でも「");
      addRubyGroup("羅生門", "らしょうもん");
      addUtf8Chars("」の物語を読み進め、括弧や句読点が続く場面での禁則処理と行末揃えを確かめます。");
      return parsed;
    default:
      addUtf8Chars("通常本文です。");
      return parsed;
  }
}

int rubyOffset(const uint8_t stored) { return static_cast<int>(std::min<uint8_t>(stored, 80)) - 16; }

constexpr uint8_t kSamplePages[][5] = {
    {0, 3, 4, 6, 8},       // Ruby, centering, emphasis, bold, and a longer paragraph.
    {13, 14, 1, 5, 255},   // Small kana, group-ruby wrapping, TCY, and plain row.
    {15, 2, 8, 255, 255},  // Dashes, ellipses, quotes before ruby, and emphasis.
    {9, 10, 11, 12, 255},  // Horizontal English text.
};

int resolveRubyFont(const DirectionSettings& settings, const int bodyFontId) {
  if (!settings.rubyEnabled) return 0;
  constexpr uint8_t kRubyFontSize = 5;  // 8pt, matching EpubReaderActivity.
  if (settings.sdFontFamilyName[0] != '\0' && SETTINGS.sdFontIdResolver) {
    const int rubyFontId =
        SETTINGS.sdFontIdResolver(SETTINGS.sdFontResolverCtx, settings.sdFontFamilyName, kRubyFontSize);
    if (rubyFontId != 0) return rubyFontId;
  }
  return bodyFontId;
}

constexpr uint8_t kCharSpacingPresets[] = {0, 8, 15, 30, 50};
constexpr uint8_t kMarginPresets[] = {5, 8, 10, 20, 40};
constexpr uint8_t kExtraSpacingPresets[] = {0, 1, 2, 3, 4};
constexpr StrId kPresetLabels[] = {StrId::STR_MINIMUM, StrId::STR_TIGHT, StrId::STR_STANDARD, StrId::STR_WIDE,
                                   StrId::STR_MAXIMUM};

template <size_t N>
size_t closestPresetIndex(const uint8_t (&presets)[N], const uint8_t value) {
  size_t bestIdx = 0;
  int bestDiff = std::abs(static_cast<int>(presets[0]) - static_cast<int>(value));
  for (size_t i = 1; i < N; ++i) {
    const int diff = std::abs(static_cast<int>(presets[i]) - static_cast<int>(value));
    if (diff < bestDiff) {
      bestDiff = diff;
      bestIdx = i;
    }
  }
  return bestIdx;
}

template <size_t N>
const char* presetLabel(const uint8_t (&presets)[N], const uint8_t value) {
  return I18N.get(kPresetLabels[closestPresetIndex(presets, value)]);
}

std::string formatFontSizeShort(const DirectionSettings& settings) {
  auto& fontMgr = FontManager::getInstance();
  if (fontMgr.getSelectedIndex() >= 0) {
    const FontInfo* info = fontMgr.getFontInfo(fontMgr.getSelectedIndex());
    if (info && info->size > 0) return std::to_string(info->size) + "pt";
  }
  switch (settings.fontSize) {
    case CrossPointSettings::SMALL:
      return tr(STR_SMALL);
    case CrossPointSettings::LARGE:
      return tr(STR_LARGE);
    case CrossPointSettings::EXTRA_LARGE:
      return tr(STR_X_LARGE);
    case CrossPointSettings::MEDIUM:
    default:
      return tr(STR_MEDIUM);
  }
}

}  // namespace

void ReaderTestViewActivity::onEnter() {
  Activity::onEnter();
  vertical = initialVertical >= 0 ? initialVertical != 0 : SETTINGS.writingMode == CrossPointSettings::WM_VERTICAL;
  samplePage = 0;
  adjustMode = AdjustMode::None;
  dirtyDirectionFields = 0;
  confirmLongPressHandled = false;
  // SettingsActivity opens this screen with Confirm. Do not treat that
  // button release as a request to enter live adjustment.
  ignoreOpeningConfirmRelease = true;
  requestUpdate();
}

void ReaderTestViewActivity::advanceAdjustMode() {
  const auto& settings = SETTINGS.getDirectionSettings(vertical);
  const bool canEditFontSize = FontManager::getInstance().getSelectedIndex() < 0;
  AdjustMode next = adjustMode;
  for (int step = 0; step < 7; ++step) {
    switch (next) {
      case AdjustMode::None:
      case AdjustMode::RubyOffset:
        next = AdjustMode::LineSpacing;
        break;
      case AdjustMode::LineSpacing:
        next = AdjustMode::CharSpacing;
        break;
      case AdjustMode::CharSpacing:
        next = AdjustMode::ExtraSpacing;
        break;
      case AdjustMode::ExtraSpacing:
        next = AdjustMode::FontSize;
        break;
      case AdjustMode::FontSize:
        next = AdjustMode::ScreenMargin;
        break;
      case AdjustMode::ScreenMargin:
        next = AdjustMode::RubyEnabled;
        break;
      case AdjustMode::RubyEnabled:
        next = AdjustMode::RubyOffset;
        break;
    }
    if (next == AdjustMode::CharSpacing && !vertical) continue;
    if (next == AdjustMode::ExtraSpacing && vertical) continue;
    if (next == AdjustMode::FontSize && !canEditFontSize) continue;
    if (next == AdjustMode::RubyOffset && !settings.rubyEnabled) continue;
    break;
  }
  adjustMode = next;
  requestUpdate();
}

void ReaderTestViewActivity::loop() {
  if (ignoreOpeningConfirmRelease) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) ignoreOpeningConfirmRelease = false;
    return;
  }

  const uint8_t pageCount = vertical ? 3 : 4;
  if (adjustMode != AdjustMode::None) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      persistPendingChanges();
      adjustMode = AdjustMode::None;
      confirmLongPressHandled = false;
      requestUpdate();
      return;
    }

    if (adjustMode == AdjustMode::RubyOffset && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
        !confirmLongPressHandled && mappedInput.getHeldTime() >= 600) {
      confirmLongPressHandled = true;
      resetRubyOffset();
      return;
    }

    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      if (confirmLongPressHandled) {
        confirmLongPressHandled = false;
      } else {
        advanceAdjustMode();
      }
      return;
    }

    switch (adjustMode) {
      case AdjustMode::LineSpacing:
        buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [this] { adjustLineSpacing(-5); });
        buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [this] { adjustLineSpacing(5); });
        break;
      case AdjustMode::CharSpacing:
        if (mappedInput.wasPressed(MappedInputManager::Button::Left)) adjustCharSpacing(-1);
        if (mappedInput.wasPressed(MappedInputManager::Button::Right)) adjustCharSpacing(1);
        break;
      case AdjustMode::ExtraSpacing:
        if (mappedInput.wasPressed(MappedInputManager::Button::Left)) adjustExtraSpacing(-1);
        if (mappedInput.wasPressed(MappedInputManager::Button::Right)) adjustExtraSpacing(1);
        break;
      case AdjustMode::FontSize:
        if (mappedInput.wasPressed(MappedInputManager::Button::Left)) adjustFontSize(-1);
        if (mappedInput.wasPressed(MappedInputManager::Button::Right)) adjustFontSize(1);
        break;
      case AdjustMode::ScreenMargin:
        if (mappedInput.wasPressed(MappedInputManager::Button::Left)) adjustScreenMargin(-1);
        if (mappedInput.wasPressed(MappedInputManager::Button::Right)) adjustScreenMargin(1);
        break;
      case AdjustMode::RubyEnabled:
        if (mappedInput.wasPressed(MappedInputManager::Button::Left)) setRubyEnabled(false);
        if (mappedInput.wasPressed(MappedInputManager::Button::Right)) setRubyEnabled(true);
        break;
      case AdjustMode::RubyOffset:
        buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left},
                                             [this] { adjustRubyOffset(true, -1); });
        buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right},
                                             [this] { adjustRubyOffset(true, 1); });
        buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up}, [this] { adjustRubyOffset(false, -1); });
        buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down},
                                             [this] { adjustRubyOffset(false, 1); });
        return;
      case AdjustMode::None:
        break;
    }

    // In single-axis adjustment modes, Up/Down keep flipping sample pages so
    // the user can inspect wrapping and kinsoku live without leaving tuning.
    if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
      samplePage = (samplePage + pageCount - 1) % pageCount;
      requestUpdate();
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
      samplePage = (samplePage + 1) % pageCount;
      requestUpdate();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    persistPendingChanges();
    finish();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left) && vertical) {
    persistPendingChanges();
    vertical = false;
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right) && !vertical) {
    persistPendingChanges();
    vertical = true;
    if (samplePage == 3) samplePage = 0;
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    samplePage = (samplePage + pageCount - 1) % pageCount;
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    samplePage = (samplePage + 1) % pageCount;
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    adjustMode = AdjustMode::LineSpacing;
    confirmLongPressHandled = false;
    requestUpdate();
  }
}

void ReaderTestViewActivity::persistPendingChanges() {
  if (dirtyDirectionFields == 0) return;
  const uint16_t fieldsToSave = dirtyDirectionFields;
  dirtyDirectionFields = 0;

  if (bookFingerprint == 0) {
    SETTINGS.saveToFile();
    return;
  }

  BookReaderSettings::Override value;
  if (!BookReaderSettings::load(bookFingerprint, value)) {
    LOG_ERR("BOOKSET", "Could not load book settings for test view");
    return;
  }
  const auto current = BookReaderSettings::captureAll(SETTINGS);
  auto& target = vertical ? value.vertical : value.horizontal;
  const auto& source = vertical ? current.vertical : current.horizontal;
  if (fieldsToSave & BookReaderSettings::DirectionFontSize) target.values.fontSize = source.values.fontSize;
  if (fieldsToSave & BookReaderSettings::DirectionLineSpacing) target.values.lineSpacing = source.values.lineSpacing;
  if (fieldsToSave & BookReaderSettings::DirectionCharSpacing) target.values.charSpacing = source.values.charSpacing;
  if (fieldsToSave & BookReaderSettings::DirectionParagraphSpacing)
    target.values.extraParagraphSpacing = source.values.extraParagraphSpacing;
  if (fieldsToSave & BookReaderSettings::DirectionMargin) target.values.screenMargin = source.values.screenMargin;
  if (fieldsToSave & BookReaderSettings::DirectionRubyEnabled) target.values.rubyEnabled = source.values.rubyEnabled;
  if (fieldsToSave & BookReaderSettings::DirectionRubyOffsetX) target.values.rubyOffsetX = source.values.rubyOffsetX;
  if (fieldsToSave & BookReaderSettings::DirectionRubyOffsetY) target.values.rubyOffsetY = source.values.rubyOffsetY;
  target.fields |= fieldsToSave;
  if (!BookReaderSettings::save(bookFingerprint, value)) {
    LOG_ERR("BOOKSET", "Could not save settings from test view");
  }
}

void ReaderTestViewActivity::adjustLineSpacing(const int delta) {
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  const int next = std::clamp(static_cast<int>(settings.lineSpacing) + delta,
                              static_cast<int>(CrossPointSettings::LINE_SPACING_MIN),
                              static_cast<int>(CrossPointSettings::LINE_SPACING_MAX));
  if (next == settings.lineSpacing) return;
  settings.lineSpacing = static_cast<uint8_t>(next);
  dirtyDirectionFields |= BookReaderSettings::DirectionLineSpacing;
  requestUpdate();
}

void ReaderTestViewActivity::adjustCharSpacing(const int delta) {
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  const size_t bestIdx = closestPresetIndex(kCharSpacingPresets, settings.charSpacing);
  const int maxIdx = static_cast<int>(sizeof(kCharSpacingPresets) / sizeof(kCharSpacingPresets[0])) - 1;
  const int nextIdx = std::clamp(static_cast<int>(bestIdx) + delta, 0, maxIdx);
  const uint8_t nextVal = kCharSpacingPresets[nextIdx];
  if (nextVal == settings.charSpacing) return;
  settings.charSpacing = nextVal;
  dirtyDirectionFields |= BookReaderSettings::DirectionCharSpacing;
  requestUpdate();
}

void ReaderTestViewActivity::adjustExtraSpacing(const int delta) {
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  const size_t bestIdx = closestPresetIndex(kExtraSpacingPresets, settings.extraParagraphSpacing);
  const int maxIdx = static_cast<int>(sizeof(kExtraSpacingPresets) / sizeof(kExtraSpacingPresets[0])) - 1;
  const int nextIdx = std::clamp(static_cast<int>(bestIdx) + delta, 0, maxIdx);
  const uint8_t nextVal = kExtraSpacingPresets[nextIdx];
  if (nextVal == settings.extraParagraphSpacing) return;
  settings.extraParagraphSpacing = nextVal;
  dirtyDirectionFields |= BookReaderSettings::DirectionParagraphSpacing;
  requestUpdate();
}

void ReaderTestViewActivity::adjustFontSize(const int delta) {
  if (FontManager::getInstance().getSelectedIndex() >= 0) return;
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  const int maxSize = static_cast<int>(CrossPointSettings::FONT_SIZE_COUNT) - 1;
  const int next = std::clamp(static_cast<int>(settings.fontSize) + delta, 0, maxSize);
  if (next == settings.fontSize) return;
  settings.fontSize = static_cast<uint8_t>(next);
  dirtyDirectionFields |= BookReaderSettings::DirectionFontSize;
  requestUpdate();
}

void ReaderTestViewActivity::adjustScreenMargin(const int delta) {
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  const size_t bestIdx = closestPresetIndex(kMarginPresets, settings.screenMargin);
  const int maxIdx = static_cast<int>(sizeof(kMarginPresets) / sizeof(kMarginPresets[0])) - 1;
  const int nextIdx = std::clamp(static_cast<int>(bestIdx) + delta, 0, maxIdx);
  const uint8_t nextVal = kMarginPresets[nextIdx];
  if (nextVal == settings.screenMargin) return;
  settings.screenMargin = nextVal;
  dirtyDirectionFields |= BookReaderSettings::DirectionMargin;
  requestUpdate();
}

void ReaderTestViewActivity::setRubyEnabled(const bool enabled) {
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  const uint8_t next = enabled ? 1 : 0;
  if (next == settings.rubyEnabled) return;
  settings.rubyEnabled = next;
  dirtyDirectionFields |= BookReaderSettings::DirectionRubyEnabled;
  requestUpdate();
}

void ReaderTestViewActivity::adjustRubyOffset(const bool xAxis, const int delta) {
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  uint8_t& target = xAxis ? settings.rubyOffsetX : settings.rubyOffsetY;
  const int next = std::clamp(static_cast<int>(target) + delta, 0, 80);
  if (next == target) return;
  target = static_cast<uint8_t>(next);
  dirtyDirectionFields |=
      xAxis ? BookReaderSettings::DirectionRubyOffsetX : BookReaderSettings::DirectionRubyOffsetY;
  requestUpdate();
}

void ReaderTestViewActivity::resetRubyOffset() {
  auto& settings = SETTINGS.getDirectionSettings(vertical);
  if (settings.rubyOffsetX == 16 && settings.rubyOffsetY == 16) return;
  settings.rubyOffsetX = 16;
  settings.rubyOffsetY = 16;
  dirtyDirectionFields |= BookReaderSettings::DirectionRubyOffsetX | BookReaderSettings::DirectionRubyOffsetY;
  requestUpdate();
}

void ReaderTestViewActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto layout = UiLayout::from(renderer);
  int contentX = layout.content.x;
  int contentY = layout.content.y;
  int availableWidth = layout.content.width;
  int availableHeight = layout.content.height;
  // Reserve the ruby-adjust strips before the controls appear so horizontal
  // text keeps the same wrapping and position while adjustment is opened.
  if (layout.landscape) {
    if (gpio.usesSplitSideButtonHints()) {
      constexpr int sideHintGutter = 54;
      availableWidth -= sideHintGutter;
      if (!layout.frontHintsOnLeft) contentX += sideHintGutter;
    } else {
      // Match Settings: Lyra's battery strip can share the top edge with
      // side-key hints. Keep the gutter for Classic's title and bottom hints.
      const int sideHintGutter = metrics.sideButtonHintsWidth;
      const bool hintsAtTop = renderer.getOrientation() == GfxRenderer::Orientation::LandscapeCounterClockwise;
      const bool isLyraTheme = SETTINGS.uiTheme != CrossPointSettings::UI_THEME::CLASSIC;
      if (!hintsAtTop || !isLyraTheme) {
        availableHeight -= sideHintGutter;
        if (hintsAtTop) contentY += sideHintGutter;
      }
    }
  } else {
    // Portrait X3 places one side-button hint on each edge; X4 stacks both
    // on the right. Keep the preview and its annotations out of those strips.
    const int sideHintGutter = metrics.sideButtonHintsWidth;
    availableWidth -= sideHintGutter;
    if (gpio.usesSplitSideButtonHints()) {
      contentX += sideHintGutter;
      availableWidth -= sideHintGutter;
    }
  }
  const auto& direction = SETTINGS.getDirectionSettings(vertical);
  const std::string sizeLabel = formatFontSizeShort(direction);
  const char* charSpacingText = presetLabel(kCharSpacingPresets, direction.charSpacing);
  const char* marginText = presetLabel(kMarginPresets, direction.screenMargin);
  const char* extraSpacingText = presetLabel(kExtraSpacingPresets, direction.extraParagraphSpacing);
  char headerValue[48] = {};
  switch (adjustMode) {
    case AdjustMode::None:
      snprintf(headerValue, sizeof(headerValue), "%s %u/%u", vertical ? tr(STR_WM_VERTICAL) : tr(STR_WM_HORIZONTAL),
               samplePage + 1, vertical ? 3 : 4);
      break;
    case AdjustMode::LineSpacing:
      snprintf(headerValue, sizeof(headerValue), "%s %u%%", tr(STR_LINE_SPACING), direction.lineSpacing);
      break;
    case AdjustMode::CharSpacing:
      snprintf(headerValue, sizeof(headerValue), "%s %s", tr(STR_CHAR_SPACING), charSpacingText);
      break;
    case AdjustMode::ExtraSpacing:
      snprintf(headerValue, sizeof(headerValue), "%s %s", tr(STR_EXTRA_SPACING), extraSpacingText);
      break;
    case AdjustMode::FontSize:
      snprintf(headerValue, sizeof(headerValue), "%s %s", tr(STR_FONT_SIZE), sizeLabel.c_str());
      break;
    case AdjustMode::ScreenMargin:
      snprintf(headerValue, sizeof(headerValue), "%s %s", tr(STR_SCREEN_MARGIN), marginText);
      break;
    case AdjustMode::RubyEnabled:
      snprintf(headerValue, sizeof(headerValue), "%s %s", tr(STR_RUBY_ENABLED),
               direction.rubyEnabled ? tr(STR_STATE_ON) : tr(STR_STATE_OFF));
      break;
    case AdjustMode::RubyOffset:
      snprintf(headerValue, sizeof(headerValue), "%s X:%+d Y:%+d", tr(STR_RUBY_OFFSET),
               rubyOffset(direction.rubyOffsetX), rubyOffset(direction.rubyOffsetY));
      break;
  }
  GUI.drawHeader(renderer, Rect{contentX, contentY + metrics.topPadding, availableWidth, metrics.headerHeight},
                 tr(STR_READER_TEST_VIEW), headerValue);

  // Compact settings summary bar directly beneath the header so all current
  // values fit on one line even in narrow portrait mode without truncation.
  const int summaryY = contentY + metrics.topPadding + metrics.headerHeight + 2;
  const int summaryLineH = renderer.getLineHeight(SMALL_FONT_ID);
  const int summaryHeight = summaryLineH + 6;
  char summaryBuf[128] = {};
  const int rx = rubyOffset(direction.rubyOffsetX);
  const int ry = rubyOffset(direction.rubyOffsetY);
  const bool isJa = I18N.getLanguage() == Language::JAPANESE;
  const char* sizeTag = isJa ? "文字" : "Sz";
  const char* lineTag = isJa ? "行" : "L";
  const char* charTag = isJa ? "字" : "C";
  const char* paraTag = isJa ? "段" : "P";
  const char* marginTag = isJa ? "余" : "M";
  const char* rubyTag = isJa ? "ルビ" : "R";
  if (adjustMode == AdjustMode::RubyOffset && (rx != 0 || ry != 0)) {
    snprintf(summaryBuf, sizeof(summaryBuf), "%s:%s %s:%u%% %s:%+d,%+d [%s]", sizeTag, sizeLabel.c_str(), lineTag,
             direction.lineSpacing, rubyTag, rx, ry, isJa ? "次へ長押:0" : "Hold Next:0");
  } else if (vertical) {
    if (direction.rubyEnabled && (rx != 0 || ry != 0)) {
      snprintf(summaryBuf, sizeof(summaryBuf), "%s:%s %s:%u%% %s:%s %s:%s %s(%+d,%+d)", sizeTag, sizeLabel.c_str(),
               lineTag, direction.lineSpacing, charTag, charSpacingText, marginTag, marginText, rubyTag, rx, ry);
    } else {
      snprintf(summaryBuf, sizeof(summaryBuf), "%s:%s %s:%u%% %s:%s %s:%s %s:%s", sizeTag, sizeLabel.c_str(), lineTag,
               direction.lineSpacing, charTag, charSpacingText, marginTag, marginText, rubyTag,
               direction.rubyEnabled ? tr(STR_STATE_ON) : tr(STR_STATE_OFF));
    }
  } else {
    if (direction.rubyEnabled && (rx != 0 || ry != 0)) {
      snprintf(summaryBuf, sizeof(summaryBuf), "%s:%s %s:%u%% %s:%s %s:%s %s(%+d,%+d)", sizeTag, sizeLabel.c_str(),
               lineTag, direction.lineSpacing, paraTag, extraSpacingText, marginTag, marginText, rubyTag, rx, ry);
    } else {
      snprintf(summaryBuf, sizeof(summaryBuf), "%s:%s %s:%u%% %s:%s %s:%s %s:%s", sizeTag, sizeLabel.c_str(), lineTag,
               direction.lineSpacing, paraTag, extraSpacingText, marginTag, marginText, rubyTag,
               direction.rubyEnabled ? tr(STR_STATE_ON) : tr(STR_STATE_OFF));
    }
  }
  const int summaryX = contentX + metrics.contentSidePadding;
  const int summaryMaxW = std::max(0, availableWidth - metrics.contentSidePadding * 2);
  const std::string truncatedSummary = renderer.truncatedText(SMALL_FONT_ID, summaryBuf, summaryMaxW);
  renderer.drawText(SMALL_FONT_ID, summaryX, summaryY, truncatedSummary.c_str());
  renderer.drawLine(summaryX, summaryY + summaryLineH + 2, summaryX + summaryMaxW, summaryY + summaryLineH + 2, true);

  // Apply screenMargin relative to the 10px default so changing margin in
  // settings visibly updates the preview area without encroaching on UI chrome.
  const int baseTop = contentY + metrics.topPadding + metrics.headerHeight + summaryHeight + metrics.verticalSpacing;
  const int baseBottom =
      contentY + availableHeight -
      (layout.landscape ? metrics.verticalSpacing : metrics.buttonHintsHeight + metrics.verticalSpacing);
  const int baseLeft = contentX + metrics.contentSidePadding;
  const int baseWidth = availableWidth - metrics.contentSidePadding * 2;
  const int baseHeight = baseBottom - baseTop;
  const int marginDelta = std::clamp(static_cast<int>(direction.screenMargin), 0, 40) - 10;
  const int maxHorizontalInset = std::max(0, (baseWidth - 120) / 2);
  const int maxVerticalInset = std::max(0, (baseHeight - 120) / 2);
  const int horizontalDelta =
      std::clamp(marginDelta, -std::max(0, metrics.contentSidePadding - 4), maxHorizontalInset);
  const int verticalDelta = std::clamp(marginDelta, -std::max(0, metrics.verticalSpacing - 2), maxVerticalInset);
  const int top = baseTop + verticalDelta;
  const int bottom = baseBottom - verticalDelta;
  const int left = baseLeft + horizontalDelta;
  const int contentWidth = baseWidth - horizontalDelta * 2;
  const int contentHeight = bottom - top;
  // Loading a reader from the browser normally does this before resolving its
  // font ID. The test view can switch direction in place, so repeat it here.
  ensureSdFontLoaded(vertical);
  // Match normal EPUB rendering: optional three-digit TateChuYoko uses the
  // smaller companion font so all three digits fit one vertical body cell.
  configureSmallFont(vertical);
  const int fontId = SETTINGS.getReaderFontId(vertical);
  const int offsetX = rubyOffset(direction.rubyOffsetX) + (vertical ? 0 : 10);
  const int offsetY = rubyOffset(direction.rubyOffsetY);
  struct PlacedBlock {
    std::unique_ptr<TextBlock> block;
    int x;
    int y;
  };
  std::vector<PlacedBlock> placedBlocks;
  const int previousRubyFontId = TextBlock::rubyFontId;
  if (fontId != 0 && contentWidth > 0 && contentHeight > 0) {
    const int rubyFontId = resolveRubyFont(direction, fontId);
    if (vertical) {
      renderer.ensureSdCardVerticalGlyphsReady(fontId);
    }
    std::vector<ParsedText> pageSamples;
    std::string regularGlyphs;
    std::string boldGlyphs;
    pageSamples.reserve(5);
    for (const uint8_t sampleIndex : kSamplePages[samplePage]) {
      if (sampleIndex == 255) break;
      pageSamples.push_back(makeSampleLine(direction, sampleIndex, regularGlyphs, boldGlyphs));
    }
    if (auto* cache = renderer.getFontCacheManager()) {
      // The 8pt ruby ID and the body ID are virtual sizes of the same SD
      // font.  Calling prewarm twice would let the ruby pass replace the
      // body's compact glyph cache, forcing every body glyph back through
      // the slow on-demand SD path.  Prewarm the active page's body and ruby
      // glyphs together once so switching sample pages stays responsive.
      if (!regularGlyphs.empty()) cache->prewarmCache(fontId, regularGlyphs.c_str(), 0x01);
      if (!boldGlyphs.empty()) cache->prewarmCache(fontId, boldGlyphs.c_str(), 0x02);
    }
    TextBlock::rubyFontId = rubyFontId;
    if (vertical) {
      renderer.setVerticalCharSpacing(direction.charSpacing);
      // Mirror ChapterHtmlSlimParser::addLineToPage(): in vertical writing,
      // the reader's line-spacing setting scales the column width, then adds
      // uniform ruby clearance and inter-column gutter across all columns.
      const int columnWidth =
          std::max(1, static_cast<int>(renderer.getLineHeight(fontId) * SETTINGS.getReaderLineCompression(true)));
      const int columnSpacing = columnWidth / 4;
      const int uniformRubyOverflow =
          TextBlock::rubyFontId != 0 ? TextBlock::getVerticalRubyRightOverflow(renderer, fontId, columnWidth) : 0;
      const int uniformColumnSpacing = std::max(columnSpacing, uniformRubyOverflow);
      int nextColumnX = left + contentWidth - columnWidth - uniformRubyOverflow;
      bool firstColumn = true;
      for (auto& sample : pageSamples) {
        if (nextColumnX < left) break;
        std::vector<std::unique_ptr<TextBlock>> columns;
        sample.layoutVerticalColumns(renderer, fontId, static_cast<uint16_t>(contentHeight),
                                     [&columns](std::unique_ptr<TextBlock> column) {
                                       columns.push_back(std::move(column));
                                       return true;
                                     });
        for (auto& column : columns) {
          int extraAnnotationInset = 0;
          if (column->hasRuby() || column->hasEmphasis()) {
            const int actualOverflow = column->annotationRightOverflow(renderer, fontId, columnWidth);
            extraAnnotationInset = firstColumn ? std::max(0, actualOverflow - uniformRubyOverflow)
                                               : std::max(0, actualOverflow - uniformColumnSpacing);
          }
          const int columnX = nextColumnX - extraAnnotationInset;
          if (columnX < left) break;
          placedBlocks.push_back({std::move(column), columnX, top});
          firstColumn = false;
          nextColumnX = columnX - (columnWidth + uniformColumnSpacing);
        }
      }
    } else {
      const int bodyLineHeight = renderer.getLineHeight(fontId);
      // Keep the preview's baseline advance, uniform ruby leading, and paragraph
      // gap on the exact settings path used by ChapterHtmlSlimParser.  A sample
      // item represents one EPUB <p>, so omitting extraParagraphSpacing made
      // horizontal text look much tighter than the same text in the reader.
      const int lineAdvance = std::max(1, static_cast<int>(bodyLineHeight * SETTINGS.getReaderLineCompression(false)));
      const int uniformRubyTopInset =
          TextBlock::rubyFontId != 0 ? TextBlock::getHorizontalRubyTopInset(renderer, fontId) : 0;
      const int uniformStep = std::max(lineAdvance, bodyLineHeight + uniformRubyTopInset);
      const int paragraphGap = (lineAdvance * static_cast<int>(direction.extraParagraphSpacing)) / 6;
      const int lineFitHeight = TextBlock::rubyFontId != 0 ? std::max(lineAdvance, bodyLineHeight) : lineAdvance;
      int y = top;
      bool firstLine = true;
      for (auto& sample : pageSamples) {
        std::vector<std::unique_ptr<TextBlock>> lines;
        sample.layoutAndExtractLines(renderer, fontId, static_cast<uint16_t>(contentWidth),
                                     [&lines](std::unique_ptr<TextBlock> line) {
                                       lines.push_back(std::move(line));
                                       return true;
                                     });
        for (auto& line : lines) {
          const int actualRequiredBodyY =
              (line->hasRuby() || line->hasEmphasis()) ? line->annotationTopInset(renderer, fontId) : 0;
          int rubyTopInset = 0;
          if (firstLine) {
            rubyTopInset = std::max(uniformRubyTopInset, actualRequiredBodyY);
          } else if (actualRequiredBodyY > 0) {
            const int existingLeading = std::max(0, uniformStep - bodyLineHeight);
            rubyTopInset = std::max(0, actualRequiredBodyY - existingLeading);
          }
          if (y + rubyTopInset + lineFitHeight > bottom) break;
          placedBlocks.push_back({std::move(line), left, y + rubyTopInset});
          firstLine = false;
          y += rubyTopInset + uniformStep;
        }
        if (y + lineFitHeight > bottom) break;
        // Match ChapterHtmlSlimParser::makePages(), which applies the reader
        // setting after each paragraph rather than after every wrapped line.
        y += paragraphGap;
      }
    }
  }
  auto renderSampleBlocks = [&]() {
    for (const auto& item : placedBlocks) {
      item.block->render(renderer, fontId, item.x, item.y, contentWidth, contentHeight, left, top, offsetX, offsetY);
    }
  };
  renderSampleBlocks();

  MappedInputManager::Labels labels{};
  switch (adjustMode) {
    case AdjustMode::None:
      labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_EDIT), tr(STR_WM_HORIZONTAL), tr(STR_WM_VERTICAL));
      break;
    case AdjustMode::LineSpacing:
      labels = mappedInput.mapLabels(tr(STR_DONE), tr(STR_NEXT), "-5%", "+5%");
      break;
    case AdjustMode::CharSpacing:
    case AdjustMode::ExtraSpacing:
    case AdjustMode::FontSize:
    case AdjustMode::ScreenMargin:
      labels = mappedInput.mapLabels(tr(STR_DONE), tr(STR_NEXT), "-", "+");
      break;
    case AdjustMode::RubyEnabled:
      labels = mappedInput.mapLabels(tr(STR_DONE), tr(STR_NEXT), tr(STR_STATE_OFF), tr(STR_STATE_ON));
      break;
    case AdjustMode::RubyOffset:
      labels = mappedInput.mapLabels(tr(STR_DONE), tr(STR_NEXT), tr(STR_RUBY_X_MINUS), tr(STR_RUBY_X_PLUS));
      break;
  }
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  if (adjustMode == AdjustMode::RubyOffset) {
    GUI.drawSideButtonHints(renderer, tr(STR_RUBY_Y_MINUS), tr(STR_RUBY_Y_PLUS));
  } else {
    GUI.drawSideButtonHints(renderer, tr(STR_PREVIOUS), tr(STR_NEXT));
  }

  auto* fcm = renderer.getFontCacheManager();
  const bool wantsAa = !placedBlocks.empty() && SETTINGS.textAntiAliasing &&
                       !FontManager::getInstance().isExternalFontEnabled() && !(fcm && fcm->isSdPrewarmFailed());
  ReaderUtils::StripScratchPtr stripScratch(nullptr, ReaderUtils::FreeDeleter{});
  bool willRunAa = false;
  if (wantsAa) {
    if (renderer.supportsStripGrayscale()) {
      const size_t stripBytes =
          static_cast<size_t>(renderer.getDisplayWidthBytes()) * ReaderUtils::GRAYSCALE_STRIP_ROWS;
      stripScratch = ReaderUtils::allocateStripScratch(stripBytes, imagerenderbudget::TEXT_AA_STRIP_HEADROOM_BYTES);
      willRunAa = stripScratch != nullptr;
      if (!willRunAa) {
        LOG_INF("RTV", "Skipping preview text anti-aliasing (low heap for %u B strip scratch: free=%u maxAlloc=%u)",
                static_cast<unsigned>(stripBytes), static_cast<unsigned>(ESP.getFreeHeap()),
                static_cast<unsigned>(ESP.getMaxAllocHeap()));
      }
    } else {
      const size_t freeHeap = ESP.getFreeHeap();
      const size_t maxAlloc = ESP.getMaxAllocHeap();
      willRunAa = imagerenderbudget::canStoreBwBuffer(renderer.getBufferSize(), freeHeap, maxAlloc);
      if (!willRunAa) {
        LOG_INF("RTV", "Skipping preview text anti-aliasing (low heap: free=%u maxAlloc=%u need=%u)",
                static_cast<unsigned>(freeHeap), static_cast<unsigned>(maxAlloc),
                static_cast<unsigned>(renderer.getBufferSize() + imagerenderbudget::MIN_STORE_HEADROOM_BYTES));
      }
    }
  }

  if (willRunAa) {
    renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
    ReaderUtils::renderAntiAliased(renderer, renderSampleBlocks, stripScratch.get());
  } else {
    renderer.displayBuffer();
  }
  TextBlock::rubyFontId = previousRubyFontId;
}

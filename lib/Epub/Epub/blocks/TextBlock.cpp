#include "TextBlock.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Serialization.h>
#include <Utf8.h>
#include <VerticalTextUtils.h>

#include "ImageBlock.h"

// U+FFFC (OBJECT REPLACEMENT CHARACTER) — インライン画像のダミー文字（ParsedText の addImage と同一）。
static constexpr const char* INLINE_IMAGE_MARKER = "\xef\xbf\xbc";

#include <algorithm>
#include <climits>

#ifndef DEBUG_VERTICAL_FORMULA
#define DEBUG_VERTICAL_FORMULA 0
#endif

static std::vector<std::string> splitUtf8Chars(const std::string& text) {
  std::vector<std::string> chars;

  const char* p = text.c_str();

  while (*p) {
    const char* start = p;
    const unsigned char c = static_cast<unsigned char>(*p);

    if ((c & 0x80) == 0) {
      p += 1;
    } else if ((c & 0xE0) == 0xC0) {
      p += 2;
    } else if ((c & 0xF0) == 0xE0) {
      p += 3;
    } else {
      p += 4;
    }

    chars.emplace_back(start, p - start);
  }

  return chars;
}
int TextBlock::rubyFontId = 0;
int TextBlock::smallFontId = 0;

void TextBlock::collectCodepoints(std::vector<uint32_t>& out, size_t max) const {
  if (max == 0 || out.size() >= max) {
    return;
  }

  for (const auto& word : words) {
    const unsigned char* ptr = reinterpret_cast<const unsigned char*>(word.c_str());
    uint32_t cp;
    while ((cp = utf8NextCodepoint(&ptr))) {
      // Check if already exists (simple linear search, OK for small sets)
      bool exists = false;
      for (uint32_t existing : out) {
        if (existing == cp) {
          exists = true;
          break;
        }
      }
      if (!exists) {
        out.push_back(cp);
        if (out.size() >= max) {
          return;
        }
      }
    }
  }
}

bool TextBlock::hasRuby() const {
  for (const auto& rt : rubyTexts) {
    if (!rt.empty() && !isRubyContinuation(rt)) return true;
  }
  return false;
}

void TextBlock::appendRubyText(std::string& out) const {
  for (const auto& ruby : rubyTexts) {
    if (!ruby.empty() && !isRubyContinuation(ruby)) out += ruby;
  }
}

namespace {
// BIZUD and similar compact-metric Japanese fonts have lineHeight ≈ em advance,
// so ruby belongs directly outside the full body cell. Noto/Zen carry taller
// vertical line metrics and wider side bearings, so their ruby sits closer to
// the nominal cell box. Check font identity and compact SD metric ratios across
// all font sizes instead of hardcoding 14pt (29/17) only.
bool isBizudLikeRubyFont(const GfxRenderer& renderer, const int bodyFontId, const int bodyMetric,
                         const int rubyMetric) {
  if (renderer.isBizudFont(bodyFontId)) return true;
  if (renderer.isSdCardFont(bodyFontId) && TextBlock::rubyFontId != 0) {
    const int bodyAdvance = renderer.getTextAdvanceX(bodyFontId, "\xe4\xb8\x80", EpdFontFamily::REGULAR);
    const int bodyLineHeight = renderer.getLineHeight(bodyFontId);
    const int rubyAdvance = renderer.getTextAdvanceX(TextBlock::rubyFontId, "\xe3\x81\x82", EpdFontFamily::REGULAR);
    const int rubyLineHeight = renderer.getLineHeight(TextBlock::rubyFontId);
    if (bodyAdvance > 0 && bodyLineHeight > 0 && rubyAdvance > 0 && rubyLineHeight > 0 &&
        bodyLineHeight * 100 <= bodyAdvance * 115 && rubyLineHeight * 100 <= rubyAdvance * 120) {
      return true;
    }
  }
  return bodyMetric == 29 && rubyMetric == 17;
}
}  // namespace

int TextBlock::getVerticalRubyRightOverflow(const GfxRenderer& renderer, const int bodyFontId,
                                            const int layoutColumnWidth) {
  if (rubyFontId == 0) return 0;

  int bodyColumnWidth = renderer.getTextAdvanceX(bodyFontId, "\xe4\xb8\x80", EpdFontFamily::REGULAR);
  if (bodyColumnWidth <= 0) bodyColumnWidth = renderer.getLineHeight(bodyFontId);
  const int rubyColumnWidth = renderer.getLineHeight(rubyFontId);
  const bool isBizudLikeFont = isBizudLikeRubyFont(renderer, bodyFontId, bodyColumnWidth, rubyColumnWidth);
  const int gap = isBizudLikeFont ? 2 : 1;
  const int rubyBaseOffset = isBizudLikeFont ? bodyColumnWidth : bodyColumnWidth * 70 / 100;
  const int occupiedRight = rubyBaseOffset + gap + rubyColumnWidth;
  return std::max(0, occupiedRight - layoutColumnWidth);
}

int TextBlock::getHorizontalRubyTopInset(const GfxRenderer& renderer, const int bodyFontId) {
  if (rubyFontId == 0) return 0;

  const int bodyLineHeight = renderer.getLineHeight(bodyFontId);
  const int rubyLineHeight = renderer.getLineHeight(rubyFontId);
  const bool isBizudLikeFont = isBizudLikeRubyFont(renderer, bodyFontId, bodyLineHeight, rubyLineHeight);
  const int gap = isBizudLikeFont ? 2 : 1;
  const int rubyBaseOffset = isBizudLikeFont ? bodyLineHeight : bodyLineHeight * 70 / 100;
  constexpr int rubyViewportSafety = 2;
  const int naturalRubyY = bodyLineHeight - rubyBaseOffset - rubyLineHeight - gap;
  return std::max(0, rubyViewportSafety - naturalRubyY);
}

int TextBlock::maxFontLineHeight(const GfxRenderer& renderer, const int blockFontId) const {
  int height = renderer.getLineHeight(blockFontId);
  for (const int32_t id : wordFontIds) {
    if (id != 0) height = std::max(height, renderer.getLineHeight(id));
  }
  return height;
}

int TextBlock::maxFontAscender(const GfxRenderer& renderer, const int blockFontId) const {
  int ascender = renderer.getFontAscenderSize(blockFontId);
  for (const int32_t id : wordFontIds) {
    if (id != 0) ascender = std::max(ascender, renderer.getFontAscenderSize(id));
  }
  return ascender;
}

void TextBlock::render(GfxRenderer& renderer, const int fontId, const int x, const int y, const int viewportWidth,
                       const int viewportHeight, const int viewportLeft, const int viewportTop, const int rubyOffsetX,
                       const int rubyOffsetY) const {
  // Validate iterator bounds before rendering
  if (words.size() != wordXpos.size() || words.size() != wordStyles.size() ||
      (!wordFontIds.empty() && words.size() != wordFontIds.size())) {
    LOG_ERR("TXB", "Render skipped: size mismatch (words=%u, xpos=%u, styles=%u)\n", (uint32_t)words.size(),
            (uint32_t)wordXpos.size(), (uint32_t)wordStyles.size());
    return;
  }

  const int effectiveFontId = (blockStyle.fontId != 0) ? blockStyle.fontId : fontId;
  const int lineAscender = maxFontAscender(renderer, effectiveFontId);
  // The first render pass only records text for the SD-font prewarm.  It does
  // not draw decoration pixels, so querying decoration dimensions here would
  // fault every glyph from the SD card before the batched preload occurs.
  const auto* fontCache = renderer.getFontCacheManager();
  const bool isPrewarmScan = fontCache != nullptr && fontCache->isScanning();
  /*
  // ルビフォントのグリフをプリロード（SDカードフォントの場合）
  if (rubyFontId != 0 && hasRuby() && renderer.isSdCardFont(rubyFontId)) {
    std::string allRuby;
    for (const auto& rt : rubyTexts) {
      if (!rt.empty()) allRuby += rt;
    }
    if (!allRuby.empty()) {
      renderer.ensureSdCardFontReady(rubyFontId, allRuby.c_str());
    }
  }
*/

  renderEmphasis(renderer, effectiveFontId, x, y);

  // Compute column width once for Sideways/TateChuYoko centering
  int columnWidth = 0;
  if (isVertical) {
    // Use advance of CJK reference character "一" (U+4E00) as column width
    columnWidth = renderer.getTextAdvanceX(effectiveFontId, "\xe4\xb8\x80", EpdFontFamily::REGULAR);
    if (columnWidth <= 0) columnWidth = renderer.getLineHeight(effectiveFontId);
  }

  // ParsedText reserves this before each inline image. The body glyph may
  // occupy more pixels than its horizontal advance, so center alignment alone
  // can place an image inside the previous glyph's visual cell.
  const int inlineImageLeadingGap =
      isVertical ? std::max(3, renderer.getLineHeight(effectiveFontId) - columnWidth + 3) : 0;

  // The bitmap center of a CJK body glyph can differ from half the advance
  // width. Sideways ASCII and symbols must use this same visual center.
  int verticalBodyCenterOffset = 0;
  int verticalBodyMinX = 0;
  int verticalBodyMaxX = 0;
  if (isVertical) {
    renderer.getTextVisibleBoundsX(effectiveFontId, "\xe4\xb8\x80", &verticalBodyMinX, &verticalBodyMaxX,
                                   EpdFontFamily::REGULAR);  // U+4E00
    verticalBodyCenterOffset = (verticalBodyMinX + verticalBodyMaxX) / 2 - columnWidth / 2;
  }

  // Keep annotations in one vertical column from drawing over each other.
  // This adjusts only ruby glyphs; body-text positions remain unchanged.
  int nextVerticalRubyY = INT_MIN;
  int previousHorizontalRubyRight = INT_MIN;
  size_t previousHorizontalRubyEnd = 0;
  bool hasPreviousHorizontalRuby = false;
  size_t imgIdx = 0;  // words 内の画像マーカー出現順 = inlineImages の index

  for (size_t i = 0; i < words.size(); i++) {
    const EpdFontFamily::Style currentStyle = wordStyles[i];
    // Decoration bits are block-drawn strokes. SD font data accepts only the
    // four face indexes, so exclude underline and line-through from glyph
    // lookup and metric calls.
    const auto glyphStyle = static_cast<EpdFontFamily::Style>(currentStyle & EpdFontFamily::BOLD_ITALIC);
    const bool isScript = (currentStyle & EpdFontFamily::SCRIPT_MASK) != 0;
    const int bodyWordFontId = !wordFontIds.empty() && wordFontIds[i] != 0 ? wordFontIds[i] : effectiveFontId;
    const int wordFontId = (isScript && smallFontId != 0) ? smallFontId : bodyWordFontId;
    const int scriptOffset =
        (isScript && (currentStyle & EpdFontFamily::SUBSCRIPT) != 0 && wordFontId != effectiveFontId)
            ? std::max(0, renderer.getLineHeight(effectiveFontId) - renderer.getLineHeight(wordFontId))
            : 0;
#if DEBUG_RUBY_RENDER
    const char* rubyForLog = "";
    if (i < rubyTexts.size()) {
      rubyForLog = rubyTexts[i].c_str();
    }

    LOG_INF("TXB", "[WORD_RUBY_MAP] i=%u word=%s ruby=%s rubySize=%u wordsSize=%u vertical=%d",
            static_cast<unsigned>(i), words[i].c_str(), rubyForLog, static_cast<unsigned>(rubyTexts.size()),
            static_cast<unsigned>(words.size()), isVertical ? 1 : 0);
#endif
    // インライン画像（sparse）: words[i] が画像マーカー(U+FFFC)のとき、inlineImages の該当要素
    // （マーカー出現順）を ImageBlock として描画する。画像は回転しない（縦書きでも横向きのまま列内に収める）。
    if (words[i] == INLINE_IMAGE_MARKER) {
      const int imgW =
          (imgIdx < inlineImages.size() && inlineImages[imgIdx].width > 0) ? inlineImages[imgIdx].width : 1;
      const int imgH =
          (imgIdx < inlineImages.size() && inlineImages[imgIdx].height > 0) ? inlineImages[imgIdx].height : 1;
      int imgX = x + wordXpos[i];
      int imgY = y;
      if (isVertical && i < wordYpos.size()) {
        // Keep the leading clearance reserved by ParsedText before the image.
        imgY = y + wordYpos[i] + inlineImageLeadingGap;
        // 縦書き: 列セル内に中央配置（画像は回転しない）
        imgX += (columnWidth - imgW) / 2;
      } else {
        // 横書き: 行内で縦中央寄せ
        const int lineHeight = renderer.getLineHeight(effectiveFontId);
        imgY += (lineHeight - imgH) / 2;
      }
      if (imgIdx < inlineImages.size()) {
        ImageBlock ib(inlineImages[imgIdx].imagePath, static_cast<int16_t>(imgW), static_cast<int16_t>(imgH));
        ib.render(renderer, imgX, imgY);
      }
      imgIdx++;
      continue;
    }
    if (isVertical && i < wordYpos.size()) {
      // 縦書きモード: VerticalBehaviorに応じて描画方法を分岐
      const char* w = words[i].c_str();
      int inlineCenterOffset = 0;
      if (bodyWordFontId != effectiveFontId) {
        int variantMinX = 0;
        int variantMaxX = 0;
        renderer.getTextVisibleBoundsX(bodyWordFontId, "\xe4\xb8\x80", &variantMinX, &variantMaxX,
                                       EpdFontFamily::REGULAR);
        inlineCenterOffset = (verticalBodyMinX + verticalBodyMaxX - variantMinX - variantMaxX) / 2;
      }
      const int wx = x + wordXpos[i] + inlineCenterOffset;
      const int wy = y + wordYpos[i];

      // Classify: replicate the logic from ChapterHtmlSlimParser::flushPartWordBuffer
      const auto* p = reinterpret_cast<const unsigned char*>(w);
      uint32_t firstCp = utf8NextCodepoint(&p);
      const bool isSingleCodepoint = (firstCp != 0 && *p == '\0');

      if (isSingleCodepoint && utf8IsJapaneseVoicingMark(firstCp)) {
        // EPUBs sometimes place a voiced mark after a character that has no
        // precomposed form (for example, 阿゛). In vertical text it belongs in
        // the same cell as that preceding character, not on its own line.
        bool renderedAsOverlay = false;
        if (i > 0) {
          const size_t baseIndex = i - 1;
          const auto* basePtr = reinterpret_cast<const unsigned char*>(words[baseIndex].c_str());
          const uint32_t baseCp = utf8NextCodepoint(&basePtr);
          if (baseCp != 0 && *basePtr == '\0' && !utf8IsJapaneseVoicingMark(baseCp) &&
              (VerticalTextUtils::isUprightInVertical(baseCp) || VerticalTextUtils::isHalfwidthKatakana(baseCp)) &&
              baseIndex < wordYpos.size()) {
            const auto baseStyle = baseIndex < wordStyles.size() ? wordStyles[baseIndex] : glyphStyle;
            const auto baseFontStyle = static_cast<EpdFontFamily::Style>(baseStyle & EpdFontFamily::BOLD_ITALIC);
            const int baseAdvance = renderer.getTextAdvanceX(effectiveFontId, words[baseIndex].c_str(), baseFontStyle);
            const int measuredEm = renderer.getTextAdvanceX(effectiveFontId, "\xE4\xB8\x80", baseFontStyle);  // U+4E00
            const int emAdvance = measuredEm > 0 ? measuredEm : renderer.getLineHeight(effectiveFontId);

            // Halfwidth body glyphs are visibly centered in the CJK column
            // below. Carry the same font-specific adjustment into the mark
            // anchor so BIZUD and Noto side bearings do not separate ｼ and ﾞ.
            const bool hasHalfwidthBase = VerticalTextUtils::isHalfwidthKatakana(baseCp);
            int baseCenterOffset = 0;
            if (hasHalfwidthBase) {
              int baseMinX = 0;
              int baseMaxX = 0;
              int bodyMinX = 0;
              int bodyMaxX = 0;
              renderer.getTextVisibleBoundsX(effectiveFontId, words[baseIndex].c_str(), &baseMinX, &baseMaxX,
                                             baseFontStyle);
              renderer.getTextVisibleBoundsX(effectiveFontId, "\xE4\xB8\x80", &bodyMinX, &bodyMaxX,
                                             baseFontStyle);  // U+4E00
              baseCenterOffset = (bodyMinX + bodyMaxX - baseMinX - baseMaxX) / 2;
            }

            // U+3099/U+309A are combining glyphs whose dots sit farther
            // left in their cell. Spacing and halfwidth marks already have
            // their own right-side bearing, so keep those closer to the
            // base character.
            // Preserve the established fullwidth positioning for unusual
            // sequences such as あﾞ / 阿゛. Only a halfwidth base needs the
            // new advance- and side-bearing-aware anchor.
            const int anchorCell = hasHalfwidthBase ? emAdvance : renderer.getLineHeight(effectiveFontId);
            const int markOffset = (firstCp == 0x3099 || firstCp == 0x309A) ? (anchorCell * 3) / 4
                                   : hasHalfwidthBase                       ? (baseAdvance * 2) / 3
                                                                            : anchorCell / 3;
            int markX = x + wordXpos[baseIndex] + baseCenterOffset + markOffset;
            const bool isCombiningVoicingMark = firstCp == 0x3099 || firstCp == 0x309A;
            if (!hasHalfwidthBase && !isCombiningVoicingMark) {
              // U+309B/U+309C and U+FF9E/U+FF9F carry very different left
              // bearings in Noto and BIZUD. Align their visible center with
              // the base glyph's visible right edge instead of sharing a
              // font-independent origin. Combining marks keep the existing
              // placement, which both device screenshots already validate.
              int baseMinX = 0;
              int baseMaxX = 0;
              int markMinX = 0;
              int markMaxX = 0;
              renderer.getTextVisibleBoundsX(effectiveFontId, words[baseIndex].c_str(), &baseMinX, &baseMaxX,
                                             baseFontStyle);
              renderer.getTextVisibleBoundsX(effectiveFontId, w, &markMinX, &markMaxX, baseFontStyle);
              markX = x + wordXpos[baseIndex] + baseMaxX - (markMinX + markMaxX) / 2;
            }
            const int markY = y + wordYpos[baseIndex] - anchorCell / 8;
            renderer.drawText(effectiveFontId, markX, markY, w, true, glyphStyle);
            renderedAsOverlay = true;
          }
        }
        if (renderedAsOverlay) continue;

        // A voicing mark without an immediately preceding base character is
        // its own visible character. Center its narrow glyph inside the CJK
        // column instead of using the font's left side bearing as the origin.
        int markMinX = 0;
        int markMaxX = 0;
        int bodyMinX = 0;
        int bodyMaxX = 0;
        renderer.getTextVisibleBoundsX(bodyWordFontId, w, &markMinX, &markMaxX, glyphStyle);
        renderer.getTextVisibleBoundsX(bodyWordFontId, "\xE4\xB8\x80", &bodyMinX, &bodyMaxX, glyphStyle);  // U+4E00
        const int centerOffset = (bodyMinX + bodyMaxX - markMinX - markMaxX) / 2;
        renderer.drawTextVertical(wordFontId, wx + centerOffset, wy, w, true, glyphStyle);
        continue;
      }

      // 縦書きでは「＝」を90度回転する。半角長音符「ｰ」は
      // drawTextVertical() の句読点経路で回転・配置する。
      const bool forceSidewaysSymbol = isSingleCodepoint && firstCp == 0xFF1D;  // ＝ FULLWIDTH EQUALS SIGN

      const bool isSingleVerticalGlyph =
          isSingleCodepoint && !forceSidewaysSymbol && VerticalTextUtils::isVerticalGlyphCell(firstCp);

      if (isSingleVerticalGlyph) {
        int uprightX = wx;
        if (VerticalTextUtils::isHalfwidthKatakana(firstCp) || VerticalTextUtils::isEnclosedAlphanumeric(firstCp)) {
          // Narrow upright glyphs can carry uneven side bearings. Align their
          // visible ink with the body CJK glyph, just as TateChuYoko aligns
          // halfwidth digits below.
          int glyphMinX = 0;
          int glyphMaxX = 0;
          int bodyMinX = 0;
          int bodyMaxX = 0;
          renderer.getTextVisibleBoundsX(bodyWordFontId, w, &glyphMinX, &glyphMaxX, glyphStyle);
          renderer.getTextVisibleBoundsX(bodyWordFontId, "\xE4\xB8\x80", &bodyMinX, &bodyMaxX,
                                         glyphStyle);  // U+4E00
          uprightX += (bodyMinX + bodyMaxX - glyphMinX - glyphMaxX) / 2;
        }
        // wordYpos already contains the halfwidth glyph advance plus the
        // fullwidth inter-cell spacing. Adding another half-cell inset here
        // shifts the ink into the next item (and separates a following voiced
        // mark from its base kana).
        renderer.drawTextVertical(wordFontId, uprightX, wy + scriptOffset, w, true, glyphStyle);
      } else {
        const bool sidewaysAfterEllipsis =
            i > 0 && VerticalTextUtils::isSidewaysDigitAfterEllipsis(words[i - 1].c_str(), w);
        const auto tateChuYokoKind = sidewaysAfterEllipsis
                                         ? VerticalTextUtils::TateChuYokoKind::None
                                         : VerticalTextUtils::classifyTateChuYoko(w, tateChuYokoMaxDigits);
        // Formula tokens contain one of the Unicode super/subscript digits.
        // Detect them from stored text so no per-word behavior array is needed
        // in the serialized page block.
        const bool isFormula =
            words[i].find("\xC2\xB2") != std::string::npos || words[i].find("\xC2\xB3") != std::string::npos ||
            words[i].find("\xC2\xB9") != std::string::npos || words[i].find("\xE2\x81") != std::string::npos ||
            words[i].find("\xE2\x82") != std::string::npos;
        if (isFormula) {
          // Do not render Unicode ²/₂ directly: several compact SD fonts
          // intentionally omit those glyphs. Decode the stored marker and
          // draw its ASCII digit with the companion small font instead.
          const int formulaScriptFont = smallFontId != 0 ? smallFontId : wordFontId;
          auto nextFormulaPart = [](const char*& p, char& ascii, bool& script, bool& subscript) {
            script = false;
            subscript = false;
            const auto c = static_cast<unsigned char>(*p);
            if (c == 0xC2 && (static_cast<unsigned char>(p[1]) == 0xB2 || static_cast<unsigned char>(p[1]) == 0xB3 ||
                              static_cast<unsigned char>(p[1]) == 0xB9)) {
              ascii = static_cast<unsigned char>(p[1]) == 0xB2   ? '2'
                      : static_cast<unsigned char>(p[1]) == 0xB3 ? '3'
                                                                 : '1';
              script = true;
              p += 2;
              return true;
            }
            if (c == 0xE2 && static_cast<unsigned char>(p[1]) == 0x82 && static_cast<unsigned char>(p[2]) >= 0x80 &&
                static_cast<unsigned char>(p[2]) <= 0x89) {
              ascii = static_cast<char>('0' + static_cast<unsigned char>(p[2]) - 0x80);
              script = subscript = true;
              p += 3;
              return true;
            }
            ascii = *p++;
            return ascii != '\0';
          };
          int formulaWidth = 0;
          int formulaMinX = INT_MAX;
          int formulaMaxX = INT_MIN;
          for (const char* p = w; *p;) {
            char part;
            bool scriptPart, subPart;
            if (!nextFormulaPart(p, part, scriptPart, subPart)) break;
            char text[] = {part, '\0'};
            const int partFont = scriptPart ? formulaScriptFont : wordFontId;
            int partMinX = 0;
            int partMaxX = 0;
            renderer.getTextVisibleBoundsX(partFont, text, &partMinX, &partMaxX, glyphStyle);
#if DEBUG_VERTICAL_FORMULA
            LOG_INF("VFORM", "phase=%s token=%s part=%c font=%d pen=%d advance=%d bounds=%d,%d",
                    isPrewarmScan ? "scan" : "draw", w, part, partFont, formulaWidth,
                    renderer.getTextAdvanceX(partFont, text, glyphStyle), partMinX, partMaxX);
#endif
            formulaMinX = std::min(formulaMinX, formulaWidth + partMinX);
            formulaMaxX = std::max(formulaMaxX, formulaWidth + partMaxX);
            formulaWidth += renderer.getTextAdvanceX(partFont, text, glyphStyle);
          }
          // Mixed body/script fonts have different side bearings. Center the
          // formula's visible ink on the same CJK body center as this column;
          // centering only its advances shifts Noto formulas to the right.
          const int bodyCenter = columnWidth / 2 + verticalBodyCenterOffset;
          const int formulaCenter = formulaMinX <= formulaMaxX ? (formulaMinX + formulaMaxX) / 2 : formulaWidth / 2;
          int formulaX = wx + bodyCenter - formulaCenter;
#if DEBUG_VERTICAL_FORMULA
          LOG_INF("VFORM",
                  "phase=%s token=%s bodyFont=%d scriptFont=%d wx=%d wy=%d column=%d bodyBounds=%d,%d "
                  "formulaBounds=%d,%d advance=%d bodyCenter=%d formulaCenter=%d drawX=%d",
                  isPrewarmScan ? "scan" : "draw", w, wordFontId, formulaScriptFont, wx, wy, columnWidth,
                  verticalBodyMinX, verticalBodyMaxX, formulaMinX, formulaMaxX, formulaWidth, bodyCenter, formulaCenter,
                  formulaX);
#endif
          for (const char* p = w; *p;) {
            char part;
            bool scriptPart, subPart;
            if (!nextFormulaPart(p, part, scriptPart, subPart)) break;
            char text[] = {part, '\0'};
            const int partFont = scriptPart ? formulaScriptFont : wordFontId;
            const int partY =
                wy + (subPart ? std::max(0, renderer.getLineHeight(wordFontId) - renderer.getLineHeight(partFont)) : 0);
            renderer.drawText(partFont, formulaX, partY, text, true, glyphStyle);
            formulaX += renderer.getTextAdvanceX(partFont, text, glyphStyle);
          }
        } else if (tateChuYokoKind != VerticalTextUtils::TateChuYokoKind::None) {
          // Three full-size digits do not fit a normal Japanese body cell.
          // Use the 10pt companion font only for the optional three-digit mode;
          // one- and two-digit TateChuYoko retain their established body size.
          const int tateChuYokoFont =
              tateChuYokoKind == VerticalTextUtils::TateChuYokoKind::TripleDigit && smallFontId != 0 ? smallFontId
                                                                                                     : wordFontId;
          // Align the actual halfwidth-digits bounds with a fullwidth digit
          // in the same column. This is more reliable than the abstract cell
          // width: some fonts (notably Noto) have a cell center that differs
          // from the visible fullwidth-numeral center.
          int textMinX = 0;
          int textMaxX = 0;
          renderer.getTextVisibleBoundsX(tateChuYokoFont, w, &textMinX, &textMaxX, glyphStyle);
          int fullwidthDigitMinX = 0;
          int fullwidthDigitMaxX = 0;
          renderer.getTextVisibleBoundsX(bodyWordFontId, "\xEF\xBC\x90", &fullwidthDigitMinX, &fullwidthDigitMaxX,
                                         glyphStyle);  // U+FF10
          const int centerOffset = (fullwidthDigitMinX + fullwidthDigitMaxX - textMinX - textMaxX) / 2;
          // The smaller three-digit font otherwise starts at the body font's
          // top edge, making its visible ink sit high in the vertical cell.
          const int verticalCenterOffset =
              tateChuYokoFont == wordFontId
                  ? 0
                  : std::max(0, (renderer.getLineHeight(wordFontId) - renderer.getLineHeight(tateChuYokoFont)) / 2);
          renderer.drawText(tateChuYokoFont, wx + centerOffset, wy + scriptOffset + verticalCenterOffset, w, true,
                            glyphStyle);
        } else {
          // Sideways: draw rotated 90° CW, centered in the column.
          const int vertShift = renderer.getSidewaysTextVerticalOffset(wordFontId, w);
          renderer.drawTextSideways(wordFontId, wx + verticalBodyCenterOffset, wy + vertShift + scriptOffset, w, true,
                                    glyphStyle, columnWidth);
        }
      }

      const bool hasUnderline = (currentStyle & EpdFontFamily::UNDERLINE) != 0;
      const bool hasStrikethrough = (currentStyle & EpdFontFamily::STRIKETHROUGH) != 0;
      if (!isPrewarmScan && (hasUnderline || hasStrikethrough) && words[i] != "\xe2\x80\x83") {
        // A vertical underline follows the left edge of the character cell, away
        // from the right-side ruby area. Line-through crosses its center. Use the next item in the same
        // column when present so a wrapped sideways run stays continuous.
        int decorationHeight = 0;
        if (i + 1 < wordYpos.size() && wordXpos[i + 1] == wordXpos[i]) {
          decorationHeight = wordYpos[i + 1] - wordYpos[i];
        }
        if (decorationHeight <= 0) {
          decorationHeight = isSingleVerticalGlyph ? renderer.getTextAdvanceYVertical(bodyWordFontId, w, glyphStyle)
                                                   : renderer.getTextAdvanceX(bodyWordFontId, w, glyphStyle);
        }
        decorationHeight = std::max(1, decorationHeight);
        if (hasUnderline) {
          const int underlineX = wx + 1;
          renderer.drawLine(underlineX, wy, underlineX, wy + decorationHeight, true);
        }
        if (hasStrikethrough) {
          // In vertical writing, text decoration follows the inline (top to
          // bottom) direction. Draw one centered vertical stroke instead of
          // a separate horizontal stroke through every character cell.
          const int strikeX = wx + columnWidth / 2;
          renderer.drawLine(strikeX, wy, strikeX, wy + decorationHeight, true);
        }
      }

      if (i < rubyTexts.size() && !rubyTexts[i].empty() && !isRubyContinuation(rubyTexts[i])) {
#if DEBUG_RUBY_RENDER
        LOG_INF("TXB", "[RUBY_RENDER_CHECK] i=%u rubyFontId=%d word=%s ruby=%s singleVertical=%d x=%d y=%d",
                static_cast<unsigned>(i), rubyFontId, words[i].c_str(), rubyTexts[i].c_str(),
                isSingleVerticalGlyph ? 1 : 0, wx, wy);
#endif
      }

      // 縦書きルビ描画
      if (rubyFontId != 0 && i < rubyTexts.size() && !rubyTexts[i].empty() && !isRubyContinuation(rubyTexts[i])) {
#if DEBUG_RUBY_RENDER
        LOG_INF("TXB", "[RUBY_DRAW] i=%u rubyFontId=%d word=%s ruby=%s x=%d y=%d", static_cast<unsigned>(i), rubyFontId,
                words[i].c_str(), rubyTexts[i].c_str(), wx, wy);
#endif
        const int rubyColumnWidth = renderer.getLineHeight(rubyFontId);

        // BIZUD系は列幅・行高が詰まっており、全サイズで親文字セルの外側基準にする。
        // Noto/Zenなど上下余白・サイドベアリングの大きいフォントは本文側へ寄せる。
        const bool isBizudLikeFont = isBizudLikeRubyFont(renderer, effectiveFontId, columnWidth, rubyColumnWidth);

        const int gap = isBizudLikeFont ? 2 : 1;
        const int rubyBaseOffset = isBizudLikeFont ? columnWidth : columnWidth * 70 / 100;

        // BIZ UD already has balanced side bearings. Noto-like ruby glyphs
        // looked about 6 px too far from their emphasis mark on X3, so move
        // only that combined annotation inward while retaining mark clearance.
        const int emphasisRubyGap = isBizudLikeFont ? 4 : -2;
        const int rightBaseX =
            wx + (rubyBaseHasEmphasis(i)
                      ? std::max(rubyBaseOffset + gap,
                                 columnWidth + emphasisSize(renderer, effectiveFontId) + emphasisRubyGap)
                      : rubyBaseOffset + gap);
        // Vertical ruby always stays on the standard right side of its base
        // text. The first column may use the reader's right screen margin.
        // If the margin is too narrow, clamp at the physical screen edge; the
        // resulting overlap with the body text is preferable to flipping ruby
        // to the non-standard left side.
        const int minRubyX = 0;
        const int maxRubyX = std::max(minRubyX, renderer.getScreenWidth() - rubyColumnWidth);
        const int rubyX = std::clamp(rightBaseX + rubyOffsetX, minRubyX, maxRubyX);

        size_t rubyBaseEnd = i;
        while (rubyBaseEnd + 1 < rubyTexts.size() && rubyBaseEnd + 1 < wordYpos.size() &&
               isRubyContinuation(rubyTexts[rubyBaseEnd + 1])) {
          ++rubyBaseEnd;
        }
        const int lastBaseFontId =
            !wordFontIds.empty() && wordFontIds[rubyBaseEnd] != 0 ? wordFontIds[rubyBaseEnd] : effectiveFontId;
        const auto lastBaseStyle =
            static_cast<EpdFontFamily::Style>(wordStyles[rubyBaseEnd] & EpdFontFamily::BOLD_ITALIC);
        int lastBaseHeight = renderer.getLineHeight(lastBaseFontId);
        if (rubyBaseEnd < words.size()) {
          const auto* lp = reinterpret_cast<const unsigned char*>(words[rubyBaseEnd].c_str());
          const uint32_t lastFirstCp = utf8NextCodepoint(&lp);
          const bool lastSingleCell = lastFirstCp != 0 && *lp == '\0' && lastFirstCp != 0xFF1D &&
                                      VerticalTextUtils::isVerticalGlyphCell(lastFirstCp);
          const bool lastTcy =
              VerticalTextUtils::classifyTateChuYoko(words[rubyBaseEnd].c_str(), tateChuYokoMaxDigits) !=
              VerticalTextUtils::TateChuYokoKind::None;
          if (!lastSingleCell && !lastTcy) {
            const int measured = renderer.getTextAdvanceX(lastBaseFontId, words[rubyBaseEnd].c_str(), lastBaseStyle);
            if (measured > 0) lastBaseHeight = measured;
          }
        }
        const int baseHeight = (wordYpos[rubyBaseEnd] - wordYpos[i]) + lastBaseHeight;

        const bool rubyIsAsciiWord = VerticalTextUtils::isAsciiAlphabeticWord(rubyTexts[i].c_str());
        const int rubyNaturalHeight =
            rubyIsAsciiWord
                ? renderer.getTextAdvanceX(rubyFontId, rubyTexts[i].c_str(), EpdFontFamily::REGULAR)
                : renderer.getTextAdvanceYVertical(rubyFontId, rubyTexts[i].c_str(), EpdFontFamily::REGULAR);
        const int rubyTextHeight = std::max(rubyColumnWidth, rubyNaturalHeight);
        constexpr int rubyViewportSafety = 2;
        const int minRubyY = viewportHeight > 0 ? viewportTop + rubyViewportSafety : 0;
        const int maxRubyY =
            viewportHeight > 0 ? std::max(minRubyY, viewportTop + viewportHeight - rubyTextHeight - rubyViewportSafety)
                               : INT_MAX;
        // Center ruby vertically over its complete base-text span, matching horizontal ruby centering.
        const int centeredRubyY = wy + (baseHeight - rubyTextHeight) / 2;
        int rubyY = std::clamp(centeredRubyY + rubyOffsetY, minRubyY, maxRubyY);
        if (rubyY < nextVerticalRubyY) {
          rubyY = std::min(nextVerticalRubyY, maxRubyY);
        }
        nextVerticalRubyY = rubyY + rubyTextHeight + 1;

        if (rubyIsAsciiWord) {
          const int rubyShift = renderer.getFontAscenderSize(rubyFontId) / 3;
          renderer.drawTextSideways(rubyFontId, rubyX, rubyY + rubyShift, rubyTexts[i].c_str(), true,
                                    EpdFontFamily::REGULAR, rubyColumnWidth);
        } else {
          renderer.drawTextVertical(rubyFontId, rubyX, rubyY, rubyTexts[i].c_str(), true, EpdFontFamily::REGULAR);
        }
      }
    } else {
      const int wordX = wordXpos[i] + x;
      const int baselineOffset = lineAscender -
                                 renderer.getFontAscenderSize(bodyWordFontId);
      renderer.drawText(wordFontId, wordX, y + scriptOffset + baselineOffset, words[i].c_str(), true, glyphStyle);
      // 横書きルビ描画
      if (rubyFontId != 0 && i < rubyTexts.size() && !rubyTexts[i].empty() && !isRubyContinuation(rubyTexts[i])) {
        size_t rubyBaseEnd = i;
        while (rubyBaseEnd + 1 < rubyTexts.size() && isRubyContinuation(rubyTexts[rubyBaseEnd + 1])) {
          rubyBaseEnd++;
        }

        // Center over the complete <ruby> base, not only its first CJK token.
        const int lastBaseAdvance =
            renderer.getTextAdvanceX(!wordFontIds.empty() && wordFontIds[rubyBaseEnd] != 0
                                         ? wordFontIds[rubyBaseEnd]
                                         : effectiveFontId,
                                     words[rubyBaseEnd].c_str(), wordStyles[rubyBaseEnd]);
        const int baseWidth = wordXpos[rubyBaseEnd] - wordXpos[i] + lastBaseAdvance;
        const int rubyWidth = renderer.getTextAdvanceX(rubyFontId, rubyTexts[i].c_str(), EpdFontFamily::REGULAR);
        const int viewportRight = viewportLeft + viewportWidth;
        const int minRubyX = viewportWidth > 0 ? viewportLeft : 0;
        const int maxRubyX = viewportWidth > 0 ? std::max(minRubyX, viewportRight - rubyWidth) : INT_MAX;
        int rubyX = std::clamp(wordX + (baseWidth - rubyWidth) / 2 + rubyOffsetX, minRubyX, maxRubyX);
        int rubyInkMinX = 0;
        int rubyInkMaxX = 0;
        renderer.getTextVisibleBoundsX(rubyFontId, rubyTexts[i].c_str(), &rubyInkMinX, &rubyInkMaxX,
                                       EpdFontFamily::REGULAR);
        if (hasPreviousHorizontalRuby && previousHorizontalRubyEnd == i) {
          // Keep a small visible gap even when rounded font metrics leave two
          // adjacent annotations touching. Do not move their base characters.
          rubyX = std::min(maxRubyX, std::max(rubyX, previousHorizontalRubyRight - rubyInkMinX + 3));
        }
        previousHorizontalRubyRight = rubyX + rubyInkMaxX;
        previousHorizontalRubyEnd = rubyBaseEnd + 1;
        hasPreviousHorizontalRuby = true;
        const int bodyLineHeight = renderer.getLineHeight(effectiveFontId);
        const int rubyLineHeight = renderer.getLineHeight(rubyFontId);

        // Mirror the vertical ruby spacing correction onto the horizontal cross-axis.
        // BIZUD-like metrics keep the original separation across all sizes; other SD fonts move closer to the body.
        const bool isBizudLikeFont = isBizudLikeRubyFont(renderer, effectiveFontId, bodyLineHeight, rubyLineHeight);
        const int gap = isBizudLikeFont ? 2 : 1;
        const int rubyBaseOffset = isBizudLikeFont ? bodyLineHeight : bodyLineHeight * 70 / 100;
        constexpr int rubyViewportSafety = 2;
        const int minRubyY = viewportHeight > 0 ? viewportTop + rubyViewportSafety : 0;
        const int maxRubyY =
            viewportHeight > 0 ? std::max(minRubyY, viewportTop + viewportHeight - rubyLineHeight - rubyViewportSafety)
                               : INT_MAX;
        const int rubyY =
            std::clamp((rubyBaseHasEmphasis(i) ? y - emphasisSize(renderer, effectiveFontId) - 4 - rubyLineHeight
                                               : y + bodyLineHeight - rubyBaseOffset - rubyLineHeight - gap) +
                           rubyOffsetY,
                       minRubyY, maxRubyY);
        renderer.drawText(rubyFontId, rubyX, rubyY, rubyTexts[i].c_str(), true, EpdFontFamily::REGULAR);
      }

      const bool hasUnderline = (currentStyle & EpdFontFamily::UNDERLINE) != 0;
      const bool hasStrikethrough = (currentStyle & EpdFontFamily::STRIKETHROUGH) != 0;
      if (!isPrewarmScan && (hasUnderline || hasStrikethrough)) {
        const std::string& w = words[i];
        const int fullWordWidth = renderer.getTextWidth(bodyWordFontId, w.c_str(), glyphStyle);
        int startX = wordX;
        int decorationWidth = fullWordWidth;

        // Do not extend a text decoration through the paragraph's em-space indent.
        if (w.size() >= 3 && static_cast<uint8_t>(w[0]) == 0xE2 && static_cast<uint8_t>(w[1]) == 0x80 &&
            static_cast<uint8_t>(w[2]) == 0x83) {
          const char* visiblePtr = w.c_str() + 3;
          const int prefixWidth = renderer.getTextAdvanceX(bodyWordFontId, "\xe2\x80\x83", glyphStyle);
          const int visibleWidth = renderer.getTextWidth(bodyWordFontId, visiblePtr, glyphStyle);
          startX = wordX + prefixWidth;
          decorationWidth = visibleWidth;
        }

        if (hasUnderline) {
          const int underlineY = y + renderer.getFontAscenderSize(effectiveFontId) + 2;
          renderer.drawLine(startX, underlineY, startX + decorationWidth, underlineY, true);
        }
        if (hasStrikethrough) {
          // Same vertical placement as reader-mod: four fifths of the ascender.
          const int strikeY = y + renderer.getFontAscenderSize(effectiveFontId) * 4 / 5;
          renderer.drawLine(startX, strikeY, startX + decorationWidth, strikeY, true);
        }
      }
    }
  }

  // Draw a rule at the block boundary. In vertical writing the equivalent of
  // an HTML horizontal rule follows the column flow, so it is vertical.
  if (blockStyle.drawSeparatorBelow && viewportWidth > 0) {
    const int lineHeight = renderer.getLineHeight(effectiveFontId);
    if (isVertical) {
      // Only an explicit HTML <hr> becomes a vertical rule. h1/h2 separators
      // are horizontal-writing underlines; turning those into page-height
      // lines makes table-of-contents headings overlap adjacent body columns.
      if (blockStyle.isHtmlRule) {
        const int separatorX = x + lineHeight / 2;
        const int separatorTop = viewportTop + lineHeight / 4;
        const int separatorBottom = viewportTop + viewportHeight - lineHeight / 4;
        if (separatorBottom > separatorTop) {
          renderer.drawLine(separatorX, separatorTop, separatorX, separatorBottom, true);
        }
      }
    } else {
      const int separatorY = y + lineHeight + 2;
      const int separatorStart = x;
      const int separatorEnd = viewportLeft + viewportWidth - blockStyle.rightInset();
      if (separatorEnd > separatorStart) {
        renderer.drawLine(separatorStart, separatorY, separatorEnd, separatorY, true);
      }
    }
  }
}

bool TextBlock::serialize(FsFile& file) const {
  if (words.size() != wordXpos.size() || words.size() != wordStyles.size() ||
      (!wordFontIds.empty() && words.size() != wordFontIds.size())) {
    LOG_ERR("TXB", "Serialization failed: size mismatch (words=%u, xpos=%u, styles=%u)\n", words.size(),
            wordXpos.size(), wordStyles.size());
    return false;
  }

  // Word data
  serialization::writePod(file, static_cast<uint16_t>(words.size()));
  for (const auto& w : words) serialization::writeString(file, w);
  if (!serialization::writePodArray(file, wordXpos.data(), wordXpos.size()) ||
      !serialization::writePodArray(file, wordStyles.data(), wordStyles.size()))
    return false;
  const uint8_t hasWordFonts = wordFontIds.empty() ? 0 : 1;
  serialization::writePod(file, hasWordFonts);
  if (hasWordFonts && !serialization::writePodArray(file, wordFontIds.data(), wordFontIds.size())) return false;

  // Style (alignment + margins/padding/indent)
  serialization::writePod(file, blockStyle.alignment);
  serialization::writePod(file, blockStyle.textAlignDefined);
  serialization::writePod(file, blockStyle.marginTop);
  serialization::writePod(file, blockStyle.marginBottom);
  serialization::writePod(file, blockStyle.marginLeft);
  serialization::writePod(file, blockStyle.marginRight);
  serialization::writePod(file, blockStyle.paddingTop);
  serialization::writePod(file, blockStyle.paddingBottom);
  serialization::writePod(file, blockStyle.paddingLeft);
  serialization::writePod(file, blockStyle.paddingRight);
  serialization::writePod(file, blockStyle.textIndent);
  serialization::writePod(file, blockStyle.textIndentDefined);
  serialization::writePod(file, blockStyle.lineHeightMultiplier);
  serialization::writePod(file, blockStyle.fontId);
  serialization::writePod(file, blockStyle.drawSeparatorBelow);
  serialization::writePod(file, blockStyle.isHtmlRule);
  serialization::writePod(file, blockStyle.isListItem);
  serialization::writePod(file, blockStyle.isHeading);

  // Vertical layout data
  serialization::writePod(file, isVertical);
  serialization::writePod(file, tateChuYokoMaxDigits);
  if (isVertical) {
    if (!serialization::writePodArray(file, wordYpos.data(), wordYpos.size())) return false;
  }

  // Ruby text data
  for (size_t i = 0; i < words.size(); i++) {
    serialization::writeString(file, (i < rubyTexts.size()) ? rubyTexts[i] : std::string());
  }

  serialization::writePod(file, static_cast<uint8_t>(hasEmphasis()));
  if (hasEmphasis()) {
    for (size_t i = 0; i < words.size(); ++i) {
      serialization::writePod(file, static_cast<uint8_t>(i < emphasis.size() ? emphasis[i] : TextEmphasis::None));
    }
  }

  // Inline image data (sparse): 画像の数と内容を書き込む（words 内のマーカー出現順に一致）。
  serialization::writePod(file, static_cast<uint16_t>(inlineImages.size()));
  for (const auto& img : inlineImages) {
    serialization::writeString(file, img.imagePath);
    serialization::writePod(file, img.width);
    serialization::writePod(file, img.height);
  }

  return true;
}

std::unique_ptr<TextBlock> TextBlock::deserialize(FsFile& file) {
  uint16_t wc;
  std::vector<std::string> words;
  std::vector<int16_t> wordXpos;
  std::vector<EpdFontFamily::Style> wordStyles;
  BlockStyle blockStyle;

  // Word count
  serialization::readPod(file, wc);

  // Sanity check: prevent allocation of unreasonably large vectors (max 10000 words per block)
  if (wc > 10000) {
    LOG_ERR("TXB", "Deserialization failed: word count %u exceeds maximum", wc);
    return nullptr;
  }

  // Word data
  words.resize(wc);
  wordXpos.resize(wc);
  wordStyles.resize(wc);
  for (auto& w : words) serialization::readString(file, w);
  for (auto& x : wordXpos) serialization::readPod(file, x);
  for (auto& s : wordStyles) serialization::readPod(file, s);
  uint8_t hasWordFonts = 0;
  if (file.read(&hasWordFonts, 1) != 1 || hasWordFonts > 1) return nullptr;
  std::vector<int32_t> wordFontIds;
  if (hasWordFonts) {
    wordFontIds.resize(wc);
    for (auto& id : wordFontIds) {
      if (file.read(&id, sizeof(id)) != sizeof(id)) return nullptr;
    }
  }

  // Style (alignment + margins/padding/indent)
  serialization::readPod(file, blockStyle.alignment);
  serialization::readPod(file, blockStyle.textAlignDefined);
  serialization::readPod(file, blockStyle.marginTop);
  serialization::readPod(file, blockStyle.marginBottom);
  serialization::readPod(file, blockStyle.marginLeft);
  serialization::readPod(file, blockStyle.marginRight);
  serialization::readPod(file, blockStyle.paddingTop);
  serialization::readPod(file, blockStyle.paddingBottom);
  serialization::readPod(file, blockStyle.paddingLeft);
  serialization::readPod(file, blockStyle.paddingRight);
  serialization::readPod(file, blockStyle.textIndent);
  serialization::readPod(file, blockStyle.textIndentDefined);
  serialization::readPod(file, blockStyle.lineHeightMultiplier);
  serialization::readPod(file, blockStyle.fontId);
  serialization::readPod(file, blockStyle.drawSeparatorBelow);
  serialization::readPod(file, blockStyle.isHtmlRule);
  serialization::readPod(file, blockStyle.isListItem);
  serialization::readPod(file, blockStyle.isHeading);

  // Vertical layout data
  bool vertical = false;
  serialization::readPod(file, vertical);
  uint8_t tateChuYokoMaxDigits = 2;
  if (file.read(&tateChuYokoMaxDigits, 1) != 1 || tateChuYokoMaxDigits < 2 || tateChuYokoMaxDigits > 3) return nullptr;
  std::vector<int16_t> wordYpos;
  if (vertical) {
    wordYpos.resize(wc);
    for (auto& y : wordYpos) serialization::readPod(file, y);
  }

  // Ruby text data
  std::vector<std::string> rubyTexts(wc);
  for (auto& rt : rubyTexts) serialization::readString(file, rt);

  uint8_t hasEmphasis = 0;
  if (file.read(&hasEmphasis, 1) != 1 || hasEmphasis > 1) return nullptr;
  std::vector<TextEmphasis> emphasis;
  if (hasEmphasis) {
    emphasis.resize(wc);
    for (auto& value : emphasis) {
      uint8_t raw = 0;
      if (file.read(&raw, 1) != 1 || !textEmphasis::valid(raw)) return nullptr;
      value = static_cast<TextEmphasis>(raw);
    }
  }

  // Inline image data (sparse): 画像の数と内容を読み込む（words 内のマーカー出現順に一致）。
  uint16_t imgCount = 0;
  serialization::readPod(file, imgCount);
  if (imgCount > 10000) {
    LOG_ERR("TXB", "Deserialization failed: inline image count %u exceeds maximum", imgCount);
    return nullptr;
  }
  std::vector<TextBlock::InlineImage> inlineImages;
  inlineImages.reserve(imgCount);
  for (uint16_t i = 0; i < imgCount; i++) {
    TextBlock::InlineImage img;
    serialization::readString(file, img.imagePath);
    serialization::readPod(file, img.width);
    serialization::readPod(file, img.height);
    inlineImages.push_back(std::move(img));
  }

  return std::unique_ptr<TextBlock>(new TextBlock(std::move(words), std::move(wordXpos), std::move(wordStyles),
                                                  blockStyle, std::move(wordYpos), vertical, std::move(rubyTexts),
                                                  std::move(inlineImages), std::move(emphasis), tateChuYokoMaxDigits,
                                                  std::move(wordFontIds)));
}

#include "ParsedText.h"

#include <GfxRenderer.h>
#include <SingleCacheProfile.h>
#include <Utf8.h>
#include <VerticalTextUtils.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <vector>

#include "LayoutMemory.h"
#include "hyphenation/Hyphenator.h"

namespace {

// Soft hyphen byte pattern used throughout EPUBs (UTF-8 for U+00AD).
constexpr char SOFT_HYPHEN_UTF8[] = "\xC2\xAD";
constexpr size_t SOFT_HYPHEN_BYTES = 2;
// Prewarming SD-font metrics is an optimization. Bound its temporary string so
// an unusually large paragraph or ruby group cannot request one large heap
// allocation while the reader is already memory constrained.
constexpr size_t MAX_SD_FONT_PREWARM_TEXT_BYTES = 4 * 1024;

int scriptAwareFontId(const int fontId, const EpdFontFamily::Style style) {
  return ((style & EpdFontFamily::SCRIPT_MASK) != 0 && TextBlock::smallFontId != 0) ? TextBlock::smallFontId : fontId;
}

EpdFontFamily::Style glyphStyle(const EpdFontFamily::Style style) {
  return static_cast<EpdFontFamily::Style>(style & EpdFontFamily::FONT_SELECT_MASK);
}

// Returns the first rendered codepoint of a word (skipping leading soft hyphens).
uint32_t firstCodepoint(const std::string& word) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.c_str());
  while (true) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (cp == 0) return 0;
    if (cp != 0x00AD) return cp;  // skip soft hyphens
  }
}

// Returns the last codepoint of a word by scanning backward for the start of the last UTF-8 sequence.
uint32_t lastCodepoint(const std::string& word) {
  if (word.empty()) return 0;
  // UTF-8 continuation bytes start with 10xxxxxx; scan backward to find the leading byte.
  size_t i = word.size() - 1;
  while (i > 0 && (static_cast<uint8_t>(word[i]) & 0xC0) == 0x80) {
    --i;
  }
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.c_str() + i);
  return utf8NextCodepoint(&ptr);
}

bool containsSoftHyphen(const std::string& word) { return word.find(SOFT_HYPHEN_UTF8) != std::string::npos; }

// Removes every soft hyphen in-place so rendered glyphs match measured widths.
void stripSoftHyphensInPlace(std::string& word) {
  size_t pos = 0;
  while ((pos = word.find(SOFT_HYPHEN_UTF8, pos)) != std::string::npos) {
    word.erase(pos, SOFT_HYPHEN_BYTES);
  }
}

// Returns the advance width for a word while ignoring soft hyphen glyphs and optionally appending a visible hyphen.
// Uses advance width (sum of glyph advances + kerning) rather than bounding box width so that italic glyph overhangs
// don't inflate inter-word spacing.
uint16_t measureWordWidth(const GfxRenderer& renderer, const int fontId, const std::string& word,
                          const EpdFontFamily::Style style, const bool appendHyphen = false) {
  const int measuredFontId = scriptAwareFontId(fontId, style);
  const auto measuredStyle = glyphStyle(style);
  if (word.size() == 1 && word[0] == ' ' && !appendHyphen) {
    return renderer.getSpaceWidth(measuredFontId, measuredStyle);
  }
  const bool hasSoftHyphen = containsSoftHyphen(word);
  if (!hasSoftHyphen && !appendHyphen) {
    return renderer.getTextAdvanceX(measuredFontId, word.c_str(), measuredStyle);
  }

  std::string sanitized = word;
  if (hasSoftHyphen) {
    stripSoftHyphensInPlace(sanitized);
  }
  if (appendHyphen) {
    sanitized.push_back('-');
  }
  return renderer.getTextAdvanceX(measuredFontId, sanitized.c_str(), measuredStyle);
}

uint8_t usedStyleMask(const std::vector<EpdFontFamily::Style>& wordStyles) {
  uint8_t mask = 1u << EpdFontFamily::REGULAR;
  for (const auto style : wordStyles) {
    const uint8_t baseStyle = static_cast<uint8_t>(style) & static_cast<uint8_t>(EpdFontFamily::BOLD_ITALIC);
    mask |= static_cast<uint8_t>(1u << baseStyle);
  }
  return mask;
}

// Check if a word is a single CJK character (used for zero-spacing between adjacent CJK words)
bool isSingleCjkWord(const std::string& word) {
  if (word.empty()) return false;
  const auto* p = reinterpret_cast<const uint8_t*>(word.c_str());
  uint32_t cp;
  int len;
  if ((*p & 0x80) == 0) {
    cp = *p;
    len = 1;
  } else if ((*p & 0xE0) == 0xC0) {
    cp = *p & 0x1F;
    len = 2;
  } else if ((*p & 0xF0) == 0xE0) {
    cp = *p & 0x0F;
    len = 3;
  } else if ((*p & 0xF8) == 0xF0) {
    cp = *p & 0x07;
    len = 4;
  } else
    return false;
  for (int i = 1; i < len; i++) {
    if ((p[i] & 0xC0) != 0x80) return false;
    cp = (cp << 6) | (p[i] & 0x3F);
  }
  if (static_cast<int>(word.size()) != len) return false;
  return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF) ||
         (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF00 && cp <= 0xFFEF);
}

// Adjust a greedy horizontal line break so prohibited punctuation does not
// start or end a line. Moving the preceding character with a prohibited
// line-head character avoids extending text beyond the configured viewport.
// Continuation tokens include the remaining base characters of a ruby group,
// so every adjustment also keeps those groups on one line.
template <typename WordContainer>
size_t adjustHorizontalKinsokuBreak(const WordContainer& words, const std::vector<bool>& continuesVec,
                                    const size_t lineStart, size_t breakAt) {
  auto keepContinuationTogether = [&]() {
    while (breakAt > lineStart + 1 && breakAt < continuesVec.size() && continuesVec[breakAt]) {
      --breakAt;
    }
  };

  keepContinuationTogether();

  bool adjusted;
  do {
    adjusted = false;

    if (breakAt > lineStart + 1 && breakAt < words.size() &&
        VerticalTextUtils::isKinsokuHead(firstCodepoint(words[breakAt]))) {
      --breakAt;
      keepContinuationTogether();
      adjusted = true;
    }

    if (breakAt > lineStart + 1 && VerticalTextUtils::isKinsokuTail(lastCodepoint(words[breakAt - 1]))) {
      --breakAt;
      keepContinuationTogether();
      adjusted = true;
    }

    if (breakAt > lineStart + 1 && breakAt < words.size() &&
        VerticalTextUtils::isKinsokuInseparablePair(lastCodepoint(words[breakAt - 1]),
                                                    firstCodepoint(words[breakAt]))) {
      --breakAt;
      keepContinuationTogether();
      adjusted = true;
    }
  } while (adjusted);

  return breakAt;
}

// Choose a UTF-8 byte offset at which to split a group ruby string when its
// multi-character base straddles a line or column break. Splits proportionally
// to the base character count while avoiding ruby kinsoku violations (such as
// breaking before small kana, prolonged sound marks, middle dots, or voicing
// marks) and never splits ASCII alphabetic ruby words.
size_t chooseRubySplitByteOffset(const std::string& ruby, const size_t prefixBaseCount, const size_t totalBaseCount) {
  if (ruby.empty() || prefixBaseCount == 0 || prefixBaseCount >= totalBaseCount || totalBaseCount < 2) return 0;
  if (VerticalTextUtils::isAsciiAlphabeticWord(ruby.c_str())) return 0;

  constexpr size_t MAX_RUBY_CHARS = 64;
  size_t offsets[MAX_RUBY_CHARS + 1];
  uint32_t cps[MAX_RUBY_CHARS];
  size_t charCount = 0;

  const auto* base = reinterpret_cast<const unsigned char*>(ruby.c_str());
  const auto* p = base;
  while (*p) {
    if (charCount >= MAX_RUBY_CHARS) return 0;
    offsets[charCount] = static_cast<size_t>(p - base);
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    cps[charCount++] = cp;
  }
  offsets[charCount] = static_cast<size_t>(p - base);

  if (charCount < 2) return 0;

  auto isValidSplit = [&](const size_t idx) -> bool {
    if (idx == 0 || idx >= charCount) return false;
    const uint32_t prevCp = cps[idx - 1];
    const uint32_t nextCp = cps[idx];
    if (VerticalTextUtils::isKinsokuHead(nextCp) || utf8IsJapaneseVoicingMark(nextCp)) return false;
    if (VerticalTextUtils::isKinsokuTail(prevCp)) return false;
    if (VerticalTextUtils::isKinsokuInseparablePair(prevCp, nextCp)) return false;
    return true;
  };

  const size_t target =
      std::clamp<size_t>((charCount * prefixBaseCount + totalBaseCount / 2) / totalBaseCount, 1, charCount - 1);
  if (isValidSplit(target)) return offsets[target];

  for (size_t delta = 1; delta <= 2; ++delta) {
    if (target > delta && isValidSplit(target - delta)) return offsets[target - delta];
    if (target + delta < charCount && isValidSplit(target + delta)) return offsets[target + delta];
  }
  return 0;
}

}  // namespace

void ParsedText::addWord(std::string word, const EpdFontFamily::Style fontStyle, const bool underline,
                         const bool attachToPrevious, const bool spaceBefore, const int fontId) {
  if (layoutFailed_ || word.empty() || !hasHeapForToken()) return;

  // Compose decomposed Latin accents before measuring and caching the layout.
  // Rendering standalone marks is both visually incorrect and very expensive
  // for long sideways runs.
  word = utf8ComposeNfc(word);

  // words/rubyTexts use deque because a ruby base may legitimately exceed the
  // normal parser flush limit.  Reserve only the small parallel metadata
  // vectors; they do not need a large contiguous allocation as the text grows.
  if (wordStyles.capacity() == 0) {
    wordStyles.reserve(800);
    wordContinues.reserve(800);
    wordSpaceBefore.reserve(800);
    // sparse方式: inlineImages は画像のあるWordの情報だけを持ち（空要素を並列でpushしない）、
    // 画像は稀なので予約不要。全Word分の空要素を保持する旧並列方式よりメモリ消費が大幅に小さい。
  }

  words.push_back(std::move(word));
  if (!emphasis.empty()) emphasis.push_back(TextEmphasis::None);
  rubyTexts.push_back("");

  EpdFontFamily::Style combinedStyle = fontStyle;
  if (underline) {
    combinedStyle = static_cast<EpdFontFamily::Style>(combinedStyle | EpdFontFamily::UNDERLINE);
  }
  wordStyles.push_back(combinedStyle);
  if (fontId != 0 && wordFontIds.empty()) wordFontIds.resize(words.size() - 1, 0);
  if (!wordFontIds.empty()) wordFontIds.push_back(fontId);
  wordContinues.push_back(attachToPrevious);
  wordSpaceBefore.push_back(spaceBefore);

  // Keep this metadata parallel to words even in horizontal documents. Some
  // vertical EPUBs add an invisible break or a list marker through this
  // overload before adding explicitly classified text. Omitting an entry then
  // shifts later behaviors one word to the left, so "第" may inherit the
  // following number's TateChuYoko mode.
  if (wordVerticalBehaviors.capacity() == 0) {
    wordVerticalBehaviors.reserve(800);
  }
  wordVerticalBehaviors.push_back(VerticalTextUtils::VerticalBehavior::Upright);
}

void ParsedText::addWord(std::string word, const EpdFontFamily::Style fontStyle,
                         const VerticalTextUtils::VerticalBehavior vBehavior, const bool underline,
                         const bool attachToPrevious, const bool spaceBefore, const int fontId) {
  const size_t wordCount = words.size();
  addWord(std::move(word), fontStyle, underline, attachToPrevious, spaceBefore, fontId);

  // The parser flushes at element boundaries even when its temporary buffer is
  // empty. In that case addWord() intentionally does nothing, so there is no
  // behavior entry to update. Calling back() here would write before the
  // vector on a fresh block and corrupt the heap.
  if (words.size() == wordCount) return;
  wordVerticalBehaviors.back() = vBehavior;
}

bool ParsedText::appendVerticalFormulaDigit(const char digit, const bool superscript) {
  static constexpr const char* supers[] = {"\xE2\x81\xB0", "\xC2\xB9",     "\xC2\xB2",     "\xC2\xB3",
                                           "\xE2\x81\xB4", "\xE2\x81\xB5", "\xE2\x81\xB6", "\xE2\x81\xB7",
                                           "\xE2\x81\xB8", "\xE2\x81\xB9"};
  static constexpr const char* subs[] = {"\xE2\x82\x80", "\xE2\x82\x81", "\xE2\x82\x82", "\xE2\x82\x83",
                                         "\xE2\x82\x84", "\xE2\x82\x85", "\xE2\x82\x86", "\xE2\x82\x87",
                                         "\xE2\x82\x88", "\xE2\x82\x89"};
  if (layoutFailed_ || digit < '0' || digit > '9' || words.empty()) return false;
  auto& prior = words.back();
  const char* suffix = (superscript ? supers : subs)[digit - '0'];
  const size_t suffixLen = strlen(suffix);
  // Formula tokens are deliberately tiny and must use existing string capacity.
  if (prior.empty() || prior.size() + suffixLen > 12 || prior.capacity() < prior.size() + suffixLen) return false;
  prior.append(suffix, suffixLen);
  wordVerticalBehaviors.back() = VerticalTextUtils::VerticalBehavior::Formula;
  return true;
}

bool ParsedText::appendVerticalFormulaText(const char* text) {
  if (layoutFailed_ || !text || !*text || words.empty()) return false;
  for (const char* p = text; *p; ++p) {
    if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9'))) return false;
  }
  auto& prior = words.back();
  // Continue only the formula token that was created by
  // appendVerticalFormulaDigit(). A vertical punctuation cell may have been
  // emitted between </sup>/<sub> and this ASCII run; appending to that cell
  // would make its multibyte UTF-8 bytes part of the horizontal formula.
  const bool hasScriptMarker =
      prior.find("\xC2\xB2") != std::string::npos || prior.find("\xC2\xB3") != std::string::npos ||
      prior.find("\xC2\xB9") != std::string::npos || prior.find("\xE2\x81") != std::string::npos ||
      prior.find("\xE2\x82") != std::string::npos;
  if (!hasScriptMarker) return false;
  const size_t length = strlen(text);
  if (prior.empty() || prior.size() + length > 12 || prior.capacity() < prior.size() + length) return false;
  prior.append(text, length);
  wordVerticalBehaviors.back() = VerticalTextUtils::VerticalBehavior::Formula;
  return true;
}

// U+FFFC (OBJECT REPLACEMENT CHARACTER) — インライン画像のダミー文字。1コードポイントなので
// CJKの1文字分割に耐え、縦横どちらでも1セル幅を占める。フォントにグリフが無くても幅計算では
// 画像幅を返すため描画に影響しない。
static constexpr const char* INLINE_IMAGE_MARKER = "\xef\xbf\xbc";

bool ParsedText::admitLayout(size_t bytes, const char* stage) {
  if (layoutFailed_) return false;
  if (LayoutMemory::admit(bytes, stage)) return true;
  layoutFailed_ = true;
  return false;
}

bool ParsedText::hasHeapForToken() {
  constexpr uint32_t MIN_FREE_HEAP = 4 * 1024;
  constexpr uint32_t MIN_MAX_ALLOC = 2 * 1024;
  if (ESP.getFreeHeap() >= MIN_FREE_HEAP && ESP.getMaxAllocHeap() >= MIN_MAX_ALLOC) return true;
  LOG_ERR("PTX", "Token push stopped at %u tokens: free=%u largest=%u", static_cast<unsigned>(words.size()),
          ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  layoutFailed_ = true;
  return false;
}

int ParsedText::maxFontLineHeight(const GfxRenderer& renderer, int blockFontId) const {
  int height = renderer.getLineHeight(blockFontId);
  for (const int32_t id : wordFontIds) {
    if (id != 0) height = std::max(height, renderer.getLineHeight(id));
  }
  return height;
}

void ParsedText::prewarmInlineFonts(const GfxRenderer& renderer, int blockFontId) {
  if (wordFontIds.empty()) return;
  int32_t seen[4] = {};
  size_t seenCount = 0;
  for (size_t i = 0; i < wordFontIds.size(); ++i) {
    const int32_t id = wordFontIds[i];
    if (id == 0 || id == blockFontId || !renderer.isSdCardFont(id)) continue;
    bool alreadySeen = false;
    for (size_t j = 0; j < seenCount; ++j) alreadySeen |= seen[j] == id;
    if (alreadySeen || seenCount == 4) continue;
    seen[seenCount++] = id;
    size_t textBytes = 0;
    for (size_t j = i; j < wordFontIds.size(); ++j) {
      if (wordFontIds[j] == id) textBytes = std::min(MAX_SD_FONT_PREWARM_TEXT_BYTES, textBytes + words[j].size());
    }
    std::string text;
    if (!admitLayout(textBytes + 64, "inline font prewarm")) return;
    text.reserve(textBytes);
    uint8_t styleMask = 0;
    for (size_t j = i; j < wordFontIds.size(); ++j) {
      if (wordFontIds[j] != id || text.size() + words[j].size() > MAX_SD_FONT_PREWARM_TEXT_BYTES) continue;
      text += words[j];
      styleMask |= static_cast<uint8_t>(1u << (static_cast<uint8_t>(wordStyles[j]) &
                                               static_cast<uint8_t>(EpdFontFamily::BOLD_ITALIC)));
    }
    if (!text.empty()) renderer.ensureSdCardFontReady(id, text.c_str(), styleMask);
  }
}

void ParsedText::consumePrefix(size_t count) {
  if (!count) return;
  size_t images = 0;
  for (size_t i = 0; i < count; ++i) {
    if (words[i] == INLINE_IMAGE_MARKER && images < inlineImages.size()) ++images;
  }
  inlineImages.erase(inlineImages.begin(), inlineImages.begin() + images);
  words.erase(words.begin(), words.begin() + count);
  wordStyles.erase(wordStyles.begin(), wordStyles.begin() + count);
  if (!wordFontIds.empty()) wordFontIds.erase(wordFontIds.begin(), wordFontIds.begin() + count);
  wordContinues.erase(wordContinues.begin(), wordContinues.begin() + count);
  wordSpaceBefore.erase(wordSpaceBefore.begin(), wordSpaceBefore.begin() + count);
  wordVerticalBehaviors.erase(wordVerticalBehaviors.begin(), wordVerticalBehaviors.begin() + count);
  rubyTexts.erase(rubyTexts.begin(), rubyTexts.begin() + count);
  if (!emphasis.empty()) emphasis.erase(emphasis.begin(), emphasis.begin() + count);
}

std::unique_ptr<TextBlock> ParsedText::prepareBlock(size_t start, size_t end, bool vertical) {
  const size_t count = end - start;
  size_t imageStart = 0;
  for (size_t i = 0; i < start; ++i) {
    if (words[i] == INLINE_IMAGE_MARKER && imageStart < inlineImages.size()) ++imageStart;
  }
  size_t images = 0;
  size_t budget = LayoutMemory::add(
      sizeof(TextBlock) + 256, LayoutMemory::multiply(count, 2 * sizeof(std::string) + sizeof(EpdFontFamily::Style) +
                                                                 2 * sizeof(int16_t) + sizeof(TextEmphasis) + 64));
  for (size_t i = start; i < end; ++i) {
    budget = LayoutMemory::add(budget, words[i].size() + 1);
    budget = LayoutMemory::add(budget, rubyTexts[i].size() + 1);
    if (words[i] == INLINE_IMAGE_MARKER && imageStart + images < inlineImages.size()) {
      budget = LayoutMemory::add(
          budget, sizeof(TextBlock::InlineImage) + inlineImages[imageStart + images].imagePath.size() + 33);
      ++images;
    }
  }
  if (!admitLayout(budget, vertical ? "column payload" : "line payload")) return {};

  auto* raw = new (std::nothrow) TextBlock({}, {}, {}, blockStyle);
  if (!raw) {
    layoutFailed_ = true;
    LOG_ERR("PTX", "TextBlock allocation failed");
    return {};
  }
  // Own the output before copying payload. Keep the source intact until
  // the page accepts this block, including on callback rejection.
  std::unique_ptr<TextBlock> block(raw);
  block->isVertical = vertical;
  block->tateChuYokoMaxDigits = tateChuYokoMaxDigits;
  block->words.resize(count);
  block->rubyTexts.resize(count);
  block->wordStyles.assign(wordStyles.begin() + start, wordStyles.begin() + end);
  if (!wordFontIds.empty() &&
      std::any_of(wordFontIds.begin() + start, wordFontIds.begin() + end, [](int32_t id) { return id != 0; })) {
    block->wordFontIds.assign(wordFontIds.begin() + start, wordFontIds.begin() + end);
  }
  block->wordXpos.resize(count, 0);
  if (vertical) block->wordYpos.resize(count, 0);
  if (!emphasis.empty()) block->emphasis.assign(emphasis.begin() + start, emphasis.begin() + end);
  block->inlineImages.resize(images);
  for (size_t i = 0; i < count; ++i) {
    block->words[i] = words[start + i];
    block->rubyTexts[i] = rubyTexts[start + i];
  }
  for (size_t i = 0; i < images; ++i) {
    const auto& src = inlineImages[imageStart + i];
    block->inlineImages[i] = {src.imagePath, src.width, src.height};
  }
  return block;
}

void ParsedText::addImage(std::string imagePath, const int16_t width, const int16_t height) {
  if (layoutFailed_) return;
  addWord(INLINE_IMAGE_MARKER, EpdFontFamily::REGULAR);
  InlineImage img;
  img.imagePath = std::move(imagePath);
  img.width = width;
  img.height = height;
  inlineImages.push_back(std::move(img));  // words 内のマーカー出現順に追加
}

void ParsedText::setEmphasisFrom(size_t start, TextEmphasis value) {
  if (layoutFailed_ || start >= words.size() || value == TextEmphasis::None) return;
  emphasis.resize(words.size(), TextEmphasis::None);
  std::fill(emphasis.begin() + start, emphasis.end(), value);
}

void ParsedText::setRubyForWordAt(size_t index, const std::string& ruby, const size_t baseWordCount) {
  if (layoutFailed_ || index >= words.size()) {
    return;
  }

  if (rubyTexts.size() < words.size()) {
    rubyTexts.resize(words.size());
  }

  rubyTexts[index] = utf8ComposeNfc(ruby);

  // CJK base text is tokenized one character at a time. Mark the remaining tokens in this
  // ruby group so rendering can center the annotation over the complete base-text span.
  const size_t end = std::min(words.size(), index + std::max<size_t>(1, baseWordCount));
  for (size_t i = index + 1; i < end; i++) {
    rubyTexts[i].assign(1, TextBlock::RUBY_CONTINUATION_MARKER);
    wordContinues[i] = true;  // A ruby base must remain on one horizontal line.
  }
}

// Consumes data to minimize memory usage
void ParsedText::layoutAndExtractLines(const GfxRenderer& renderer, const int fontId, const uint16_t viewportWidth,
                                       const std::function<bool(std::unique_ptr<TextBlock>)>& processLine,
                                       const bool includeLastLine) {
  const GfxRenderer::MeasureOnlyScope measureOnly(renderer);
  if (layoutFailed_ || words.empty()) return;
  if (!admitLayout(LayoutMemory::multiply(words.size(), 16), "horizontal plan")) return;

  // Apply fixed transforms before any per-line layout work.
  applyParagraphIndent();
  if (layoutFailed_) return;

  // Ensure SD card font glyph metrics are loaded before measuring word widths.
  // For flash-based fonts isSdCardFont() returns false and this block is skipped
  // entirely — no heap allocation. For SD card fonts this reads glyph metadata
  // (advanceX only, no bitmaps) for all unique codepoints in this paragraph so
  // that calculateWordWidths() can measure text without on-demand SD I/O.
  if (renderer.isSdCardFont(fontId)) {
    size_t prewarmBytes = hyphenationEnabled ? 1 : 0;
    for (size_t i = 0; i < words.size() && prewarmBytes < MAX_SD_FONT_PREWARM_TEXT_BYTES; i++) {
      prewarmBytes = std::min(MAX_SD_FONT_PREWARM_TEXT_BYTES, prewarmBytes + (i > 0 ? 1 : 0) + words[i].size());
    }
    std::string allText;
    if (!admitLayout(prewarmBytes + 64, "prewarm text")) return;
    allText.reserve(prewarmBytes);
    for (size_t i = 0; i < words.size(); i++) {
      const size_t separatorBytes = i > 0 ? 1 : 0;
      if (allText.size() + separatorBytes + words[i].size() > MAX_SD_FONT_PREWARM_TEXT_BYTES) break;
      if (separatorBytes > 0) allText += ' ';
      allText += words[i];
    }
    if (hyphenationEnabled && allText.size() < MAX_SD_FONT_PREWARM_TEXT_BYTES) allText += '-';
    renderer.ensureSdCardFontReady(fontId, allText.c_str(), usedStyleMask(wordStyles));
  }
  prewarmInlineFonts(renderer, fontId);
  if (layoutFailed_) return;
  if (TextBlock::smallFontId != 0 && TextBlock::smallFontId != fontId &&
      renderer.isSdCardFont(TextBlock::smallFontId)) {
    std::string scriptText;
    for (size_t i = 0; i < words.size() && scriptText.size() < MAX_SD_FONT_PREWARM_TEXT_BYTES; ++i) {
      const auto behavior =
          (i < wordVerticalBehaviors.size()) ? wordVerticalBehaviors[i] : VerticalTextUtils::VerticalBehavior::Upright;
      const bool tripleDigitTateChuYoko = behavior == VerticalTextUtils::VerticalBehavior::TateChuYoko &&
                                          VerticalTextUtils::classifyTateChuYoko(words[i].c_str(), 3) ==
                                              VerticalTextUtils::TateChuYokoKind::TripleDigit;
      if ((wordStyles[i] & EpdFontFamily::SCRIPT_MASK) == 0 && !tripleDigitTateChuYoko) continue;
      if (scriptText.size() + words[i].size() > MAX_SD_FONT_PREWARM_TEXT_BYTES) break;
      scriptText += words[i];
    }
    if (!scriptText.empty()) renderer.ensureSdCardFontReady(TextBlock::smallFontId, scriptText.c_str(), 1u);
  }

  const int pageWidth = viewportWidth;
  const int spaceWidth = renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR);

  // CJK fallback: when firstLineIndent is ON but CSS doesn't define text-indent,
  // calculate a 1-character CJK indent width and inject it as textIndent for layout.
  // Skip when textIndent is explicitly negative (hanging indent for <li> bullets).
  // Also skip when the paragraph already begins with an ideographic space (U+3000):
  // the book uses it as its own indent, so injecting another would double the gap.
  const bool startsWithIdeographicSpace = !words.empty() && firstCodepoint(words.front()) == 0x3000;
  if (firstLineIndent && blockStyle.textIndent == 0 && !blockStyle.textIndentDefined &&
      (blockStyle.alignment == CssTextAlign::Justify || blockStyle.alignment == CssTextAlign::Left) &&
      !startsWithIdeographicSpace) {
    const int cjkCharWidth = renderer.getTextWidth(fontId, "\xe5\xad\x97", EpdFontFamily::REGULAR);
    blockStyle.textIndent = static_cast<int16_t>(cjkCharWidth > 0 ? cjkCharWidth : spaceWidth * 3);
  }

  if (!admitLayout(LayoutMemory::multiply(words.size(), 16), "horizontal metrics")) return;
  auto wordWidths = calculateWordWidths(renderer, fontId);
  if (layoutFailed_) return;

  // Adjacent ruby annotations are centered independently at render time. Use
  // their visible ink bounds so font side bearings do not create a wide gap
  // between the base characters merely to separate invisible advance space.
  if (TextBlock::rubyFontId != 0 && !rubyTexts.empty()) {
    size_t previousEnd = 0;
    int previousRightOverhang = 0;
    for (size_t start = 0; start < words.size(); ++start) {
      if (start >= rubyTexts.size() || rubyTexts[start].empty() ||
          TextBlock::isRubyContinuation(rubyTexts[start]))
        continue;
      size_t end = start + 1;
      while (end < words.size() && end < rubyTexts.size() && TextBlock::isRubyContinuation(rubyTexts[end])) ++end;
      int baseWidth = 0;
      for (size_t index = start; index < end; ++index) baseWidth += wordWidths[index];
      const int rubyWidth =
          renderer.getTextAdvanceX(TextBlock::rubyFontId, rubyTexts[start].c_str(), EpdFontFamily::REGULAR);
      int inkMinX = 0;
      int inkMaxX = 0;
      renderer.getTextVisibleBoundsX(TextBlock::rubyFontId, rubyTexts[start].c_str(), &inkMinX, &inkMaxX,
                                     EpdFontFamily::REGULAR);
      const int centeredX = (baseWidth - rubyWidth) / 2;
      const int leftOverhang = std::max(0, -(centeredX + inkMinX));
      if (start > 0 && previousEnd == start && previousRightOverhang + leftOverhang > 0) {
        const int clearance = previousRightOverhang + leftOverhang + 1;
        auto& previousWidth = wordWidths[start - 1];
        previousWidth += std::min(clearance, static_cast<int>(std::numeric_limits<uint16_t>::max() - previousWidth));
      }
      previousEnd = end;
      previousRightOverhang = std::max(0, centeredX + inkMaxX - baseWidth);
      start = end - 1;
    }
  }

  // Build indexed continues vector from the parallel list for O(1) access during layout
  std::vector<bool> continuesVec(wordContinues.begin(), wordContinues.end());

  // Build CJK word flags for zero-spacing between adjacent CJK characters
  std::vector<bool> wordIsCjkVec;
  wordIsCjkVec.reserve(words.size());
  for (const auto& w : words) {
    wordIsCjkVec.push_back(isSingleCjkWord(w));
  }

  std::vector<RubySplitPlan> rubySplits;
  std::vector<size_t> lineBreakIndices;
  if (hyphenationEnabled) {
    lineBreakIndices = computeHyphenatedLineBreaks(renderer, fontId, pageWidth, spaceWidth, wordWidths, continuesVec,
                                                   wordIsCjkVec, rubySplits);
  } else {
    lineBreakIndices = computeLineBreaks(renderer, fontId, pageWidth, spaceWidth, wordWidths, continuesVec,
                                         wordIsCjkVec, rubySplits);
  }
  if (layoutFailed_ || lineBreakIndices.empty()) return;
  const size_t lineCount = includeLastLine ? lineBreakIndices.size() : lineBreakIndices.size() - 1;

  size_t consumed = 0;
  for (size_t i = 0; i < lineCount; ++i) {
    extractLine(i, pageWidth, spaceWidth, wordWidths, continuesVec, wordIsCjkVec, lineBreakIndices, rubySplits,
                processLine, renderer, fontId);
    if (layoutFailed_) break;
    consumed = lineBreakIndices[i];
    for (const auto& split : rubySplits) {
      if (split.splitAt == consumed) {
        if (split.splitAt < rubyTexts.size()) rubyTexts[split.splitAt] = split.secondRuby;
        if (split.splitAt < wordContinues.size()) wordContinues[split.splitAt] = false;
      }
    }
  }

  // Only accepted lines are consumed, including when a later line fails.
  consumePrefix(consumed);
  if (consumed) firstLineConsumed = true;
}

void ParsedText::layoutVerticalColumns(const GfxRenderer& renderer, const int fontId, const uint16_t columnHeight,
                                       const std::function<bool(std::unique_ptr<TextBlock>)>& processColumn,
                                       const bool includeLastColumn) {
#if defined(SINGLE_CACHE_PROFILE)
  SingleCacheProfile::Timer verticalTimer(SingleCacheProfile::VerticalLayout);
#endif

  const GfxRenderer::MeasureOnlyScope measureOnly(renderer);
  if (layoutFailed_ || words.empty()) return;
  if (!admitLayout(LayoutMemory::multiply(words.size(), 16), "vertical plan")) return;
  const auto fontForWord = [&](size_t i) {
    return !wordFontIds.empty() && wordFontIds[i] != 0 ? wordFontIds[i] : fontId;
  };

  // A single digit immediately after a vertical ellipsis is rotated like
  // adjacent sideways text. Keep other isolated digits in TateChuYoko.
  for (size_t i = 1; i < words.size() && i < wordVerticalBehaviors.size(); ++i) {
    if (VerticalTextUtils::isSidewaysDigitAfterEllipsis(words[i - 1].c_str(), words[i].c_str()) &&
        wordVerticalBehaviors[i] == VerticalTextUtils::VerticalBehavior::TateChuYoko) {
      wordVerticalBehaviors[i] = VerticalTextUtils::VerticalBehavior::Sideways;
    }
  }

  // Ensure SD card font metrics are loaded
  if (renderer.isSdCardFont(fontId)) {
    size_t prewarmBytes = 3;  // U+4E00 reference below
    for (const auto& w : words) {
      if (prewarmBytes >= MAX_SD_FONT_PREWARM_TEXT_BYTES) break;
      prewarmBytes = std::min(MAX_SD_FONT_PREWARM_TEXT_BYTES, prewarmBytes + w.size() + 1);
    }
    std::string allText;
    if (!admitLayout(prewarmBytes + 64, "prewarm text")) return;
    allText.reserve(prewarmBytes);
    for (const auto& w : words) {
      // Leave room for the separator and the U+4E00 reference below.
      if (allText.size() + w.size() + 1 + 3 > MAX_SD_FONT_PREWARM_TEXT_BYTES) break;
      allText += w;
      allText += ' ';
    }
    // Keep a fullwidth em reference in the advance table even when this block
    // contains only halfwidth kana. This lets each font provide its own body
    // cell instead of deriving one from family-specific line-height metrics.
    allText += "\xE4\xB8\x80";  // U+4E00
    renderer.ensureSdCardFontReady(fontId, allText.c_str(), usedStyleMask(wordStyles));
  }
  prewarmInlineFonts(renderer, fontId);
  if (layoutFailed_) return;
  if (TextBlock::smallFontId != 0 && TextBlock::smallFontId != fontId &&
      renderer.isSdCardFont(TextBlock::smallFontId)) {
    std::string scriptText;
    for (size_t i = 0; i < words.size() && scriptText.size() < MAX_SD_FONT_PREWARM_TEXT_BYTES; ++i) {
      const auto behavior =
          (i < wordVerticalBehaviors.size()) ? wordVerticalBehaviors[i] : VerticalTextUtils::VerticalBehavior::Upright;
      const bool tripleDigitTateChuYoko = behavior == VerticalTextUtils::VerticalBehavior::TateChuYoko &&
                                          VerticalTextUtils::classifyTateChuYoko(words[i].c_str(), 3) ==
                                              VerticalTextUtils::TateChuYokoKind::TripleDigit;
      if ((wordStyles[i] & EpdFontFamily::SCRIPT_MASK) == 0 && !tripleDigitTateChuYoko) continue;
      if (scriptText.size() + words[i].size() > MAX_SD_FONT_PREWARM_TEXT_BYTES) break;
      scriptText += words[i];
    }
    if (!scriptText.empty()) renderer.ensureSdCardFontReady(TextBlock::smallFontId, scriptText.c_str(), 1u);
  }

  const int lineHeight = renderer.getLineHeight(fontId);

  // Compute CJK character advance once from the first upright CJK body word.
  // This is used as the reference cell height for TateChuYoko and spacing.
  // Prefer a fullwidth glyph whenever the paragraph contains one, so embedded
  // halfwidth kana follow the surrounding Japanese rhythm. Halfwidth-only
  // paragraphs use a separate fallback below.
  int cjkCharAdvance = 0;
  auto isCjkBodyCodepoint = [](const uint32_t cp) {
    return (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x3041 && cp <= 0x3096) || (cp >= 0x30A1 && cp <= 0x30FA);
  };
  for (size_t i = 0; i < words.size() && cjkCharAdvance == 0; i++) {
    auto vb =
        (i < wordVerticalBehaviors.size()) ? wordVerticalBehaviors[i] : VerticalTextUtils::VerticalBehavior::Upright;
    const auto* p = reinterpret_cast<const unsigned char*>(words[i].c_str());
    const uint32_t firstCp = utf8NextCodepoint(&p);
    if (vb == VerticalTextUtils::VerticalBehavior::Upright && isCjkBodyCodepoint(firstCp)) {
      cjkCharAdvance = renderer.getTextAdvanceX(scriptAwareFontId(fontForWord(i), wordStyles[i]), words[i].c_str(),
                                                glyphStyle(wordStyles[i]));
    }
  }
  if (cjkCharAdvance == 0) {
    // A halfwidth-only paragraph has no fullwidth body glyph from which to
    // derive its pitch. Measure a fullwidth em from the active font instead of
    // using a line-height ratio, which differs substantially between Noto and
    // BIZUD despite similar visible CJK body sizes.
    for (size_t i = 0; i < words.size() && cjkCharAdvance == 0; i++) {
      const auto* p = reinterpret_cast<const unsigned char*>(words[i].c_str());
      const uint32_t firstCp = utf8NextCodepoint(&p);
      if (VerticalTextUtils::isHalfwidthKatakana(firstCp)) {
        const int wordFontId = scriptAwareFontId(fontForWord(i), wordStyles[i]);
        const auto bodyStyle = glyphStyle(wordStyles[i]);
        const int kanaAdvance = renderer.getTextAdvanceX(wordFontId, words[i].c_str(), bodyStyle);
        const int fullwidthAdvance = renderer.getTextAdvanceX(wordFontId, "\xE4\xB8\x80", bodyStyle);  // U+4E00
        if (fullwidthAdvance > 0) {
          cjkCharAdvance = std::max(kanaAdvance, fullwidthAdvance);
        }
      }
    }
  }
  if (cjkCharAdvance == 0 && !words.empty() && !VerticalTextUtils::startsWithAsciiLatinLetter(words.front().c_str())) {
    // A paragraph made only of punctuation, digits, Greek, or fullwidth Latin
    // still indents by one Japanese body cell. Noto and Zen have a taller
    // line height than that cell, so line height over-indents these starts.
    // Keep established ASCII Latin-run indentation unchanged.
    cjkCharAdvance = renderer.getTextAdvanceX(fontId, "\xE4\xB8\x80", EpdFontFamily::REGULAR);  // U+4E00
  }
  if (cjkCharAdvance == 0) cjkCharAdvance = lineHeight;  // final fallback

  // Calculate word heights for vertical layout
  std::vector<uint16_t> wordHeights;
  if (!admitLayout(LayoutMemory::multiply(words.size(), 16), "vertical metrics")) return;
  wordHeights.reserve(words.size());
  auto utf8CodepointCount = [](const std::string& s) -> int {
    int count = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(s.c_str());
    while (utf8NextCodepoint(&p) != 0) {
      count++;
    }
    return count;
  };
  bool hasAnyRuby = false;
  for (const auto& rt : rubyTexts) {
    if (!rt.empty() && !TextBlock::isRubyContinuation(rt)) {
      hasAnyRuby = true;
      break;
    }
  }
  const int sp = renderer.getVerticalCharSpacing();
  const int cjkSpacing = cjkCharAdvance * sp / 100;

  // Sideways Latin text is kept as a run so ordinary words retain their
  // shaping. A run taller than one column, however, has no legal break point
  // and can never be displayed completely. Split only those oversized runs;
  // each fragment remains sideways and is laid out in the following column.
  bool hasAnyEmphasis = false;
  for (const auto value : emphasis) {
    if (value != TextEmphasis::None) {
      hasAnyEmphasis = true;
      break;
    }
  }
  // A full-column sideways fragment is drawn below its layout origin by the
  // ascender shift. Emphasis marks can add another half mark at the tail. If
  // these are omitted from the split limit, the first fragment in a column
  // cannot be moved elsewhere and its last glyph/mark is clipped.
  // Reserve one full body cell for the rotated final glyph. Its bitmap
  // bearings vary by font and can extend much farther than the ascender/3
  // origin shift alone (notably Noto Serif Latin with combining accents).
  const int sidewaysShiftGuard = std::max(0, renderer.getLineHeight(fontId));
  const int emphasisTailGuard = hasAnyEmphasis ? (std::clamp(renderer.getLineHeight(fontId) / 5, 4, 8) + 1) / 2 + 1 : 0;
  const int maxSidewaysRunAdvance =
      std::max(1, static_cast<int>(columnHeight) - cjkSpacing - sidewaysShiftGuard - emphasisTailGuard);
  bool needsSidewaysRunSplit = false;
  for (size_t i = 0; i < words.size(); ++i) {
    const bool sideways =
        i < wordVerticalBehaviors.size() && wordVerticalBehaviors[i] == VerticalTextUtils::VerticalBehavior::Sideways;
    const bool hasRuby = i < rubyTexts.size() && !rubyTexts[i].empty();
    if (sideways && !hasRuby &&
        renderer.getTextAdvanceX(scriptAwareFontId(fontForWord(i), wordStyles[i]), words[i].c_str(),
                                 glyphStyle(wordStyles[i])) > maxSidewaysRunAdvance) {
      needsSidewaysRunSplit = true;
      break;
    }
  }

  if (needsSidewaysRunSplit) {
    size_t splitBudget = LayoutMemory::multiply(words.size(), 128);
    for (const auto& word : words)
      splitBudget = LayoutMemory::add(splitBudget, LayoutMemory::multiply(word.size() + 1, 96));
    for (const auto& ruby : rubyTexts) splitBudget = LayoutMemory::add(splitBudget, ruby.size() + 32);
    if (!admitLayout(splitBudget, "sideways split")) return;
    std::deque<std::string> splitWords;
    std::vector<EpdFontFamily::Style> splitWordStyles;
    std::vector<int32_t> splitWordFontIds;
    std::vector<bool> splitWordContinues;
    std::vector<bool> splitWordSpaceBefore;
    std::deque<std::string> splitRubyTexts;
    std::vector<VerticalTextUtils::VerticalBehavior> splitVerticalBehaviors;
    std::vector<TextEmphasis> splitEmphasis;
    splitWordStyles.reserve(words.size());
    if (!wordFontIds.empty()) splitWordFontIds.reserve(words.size());
    splitWordContinues.reserve(words.size());
    splitWordSpaceBefore.reserve(words.size());
    splitVerticalBehaviors.reserve(words.size());
    if (!emphasis.empty()) splitEmphasis.reserve(emphasis.size());

    const auto appendSplitWord = [&](std::string fragment, const size_t sourceIndex, const bool continuation,
                                     const bool spaceBefore) {
      splitWords.push_back(std::move(fragment));
      splitWordStyles.push_back(wordStyles[sourceIndex]);
      if (!wordFontIds.empty()) splitWordFontIds.push_back(wordFontIds[sourceIndex]);
      splitWordContinues.push_back(continuation);
      splitWordSpaceBefore.push_back(spaceBefore);
      splitRubyTexts.push_back(rubyTexts[sourceIndex]);
      splitVerticalBehaviors.push_back(wordVerticalBehaviors[sourceIndex]);
      if (!emphasis.empty()) splitEmphasis.push_back(emphasis[sourceIndex]);
    };

    for (size_t i = 0; i < words.size(); ++i) {
      const bool sideways = wordVerticalBehaviors[i] == VerticalTextUtils::VerticalBehavior::Sideways;
      const bool hasRuby = !rubyTexts[i].empty();
      if (!sideways || hasRuby ||
          renderer.getTextAdvanceX(scriptAwareFontId(fontForWord(i), wordStyles[i]), words[i].c_str(),
                                   glyphStyle(wordStyles[i])) <= maxSidewaysRunAdvance) {
        appendSplitWord(words[i], i, wordContinues[i], wordSpaceBefore[i]);
        continue;
      }

      std::string fragment;
      const auto* cursor = reinterpret_cast<const unsigned char*>(words[i].c_str());
      bool firstFragment = true;
      while (*cursor) {
        const auto* start = cursor;
        utf8NextCodepoint(&cursor);
        std::string candidate = fragment;
        candidate.append(reinterpret_cast<const char*>(start), cursor - start);
        if (!fragment.empty() &&
            renderer.getTextAdvanceX(scriptAwareFontId(fontForWord(i), wordStyles[i]), candidate.c_str(),
                                     glyphStyle(wordStyles[i])) > maxSidewaysRunAdvance) {
          appendSplitWord(std::move(fragment), i, firstFragment ? wordContinues[i] : true,
                          firstFragment ? wordSpaceBefore[i] : false);
          firstFragment = false;
          fragment.assign(reinterpret_cast<const char*>(start), cursor - start);
        } else {
          fragment = std::move(candidate);
        }
      }
      if (!fragment.empty())
        appendSplitWord(std::move(fragment), i, firstFragment ? wordContinues[i] : true,
                        firstFragment ? wordSpaceBefore[i] : false);
    }

    words = std::move(splitWords);
    wordStyles = std::move(splitWordStyles);
    if (!wordFontIds.empty()) wordFontIds = std::move(splitWordFontIds);
    wordContinues = std::move(splitWordContinues);
    wordSpaceBefore = std::move(splitWordSpaceBefore);
    rubyTexts = std::move(splitRubyTexts);
    wordVerticalBehaviors = std::move(splitVerticalBehaviors);
    if (!emphasis.empty()) emphasis = std::move(splitEmphasis);
  }

  // A body glyph can extend beyond its advance box. Inline images need that
  // overflow as leading clearance, plus a minimum visible gutter on both
  // sides, instead of being centered in an otherwise normal text cell.
  const int cjkCellOverflow = std::max(0, renderer.getLineHeight(fontId) - cjkCharAdvance);
  const uint16_t inlineImageLeadingGap = static_cast<uint16_t>(cjkCellOverflow + 3);
  const uint16_t inlineImageTrailingGap = static_cast<uint16_t>(std::max(3, cjkSpacing));

  if (!admitLayout(LayoutMemory::multiply(words.size(), sizeof(uint16_t)), "split heights")) return;
  wordHeights.reserve(words.size());
  size_t imgIdx = 0;  // words 内の画像マーカー出現順 = inlineImages の index
  for (size_t i = 0; i < words.size(); i++) {
    auto vb =
        (i < wordVerticalBehaviors.size()) ? wordVerticalBehaviors[i] : VerticalTextUtils::VerticalBehavior::Upright;

    const auto* wordPtr = reinterpret_cast<const unsigned char*>(words[i].c_str());
    const uint32_t wordCp = utf8NextCodepoint(&wordPtr);
    const bool isStandaloneVoicingMark = wordCp != 0 && *wordPtr == '\0' && utf8IsJapaneseVoicingMark(wordCp);
    bool overlaysPreviousCharacter = false;
    if (isStandaloneVoicingMark && i > 0) {
      // Only the immediately preceding base character may receive a voiced
      // mark. Skipping preceding marks made a standalone ﾞ/ﾟ attach to an
      // unrelated earlier character and gave it a zero-height cell.
      const auto* basePtr = reinterpret_cast<const unsigned char*>(words[i - 1].c_str());
      const uint32_t baseCp = utf8NextCodepoint(&basePtr);
      overlaysPreviousCharacter =
          baseCp != 0 && *basePtr == '\0' && !utf8IsJapaneseVoicingMark(baseCp) &&
          (VerticalTextUtils::isUprightInVertical(baseCp) || VerticalTextUtils::isHalfwidthKatakana(baseCp));
    }

    const bool isUprightHalfwidthKana =
        vb == VerticalTextUtils::VerticalBehavior::Upright && VerticalTextUtils::isHalfwidthKatakana(wordCp);

    const bool isUprightEnclosedAlphanumeric =
        vb == VerticalTextUtils::VerticalBehavior::Upright && VerticalTextUtils::isEnclosedAlphanumeric(wordCp);

    const bool isJapaneseVerticalQuote =
        vb == VerticalTextUtils::VerticalBehavior::Upright && VerticalTextUtils::isJapaneseVerticalQuote(wordCp);

    const bool isVerticalEllipsis = vb == VerticalTextUtils::VerticalBehavior::Upright &&
                                    (wordCp == 0x2025 || wordCp == 0x2026) && words[i].size() == 3;

    const bool isInlineImage = words[i] == INLINE_IMAGE_MARKER && imgIdx < inlineImages.size();

    uint16_t baseHeight;
    if (isInlineImage) {
      // インライン画像: 縦方向の送り = 表示高さ。画像は列内に収め、回転はしない。
      baseHeight = inlineImages[imgIdx].height > 0 ? static_cast<uint16_t>(inlineImages[imgIdx].height) : 1;
      imgIdx++;
    } else if (overlaysPreviousCharacter) {
      // The renderer overlays this mark on the preceding character in vertical
      // text, so it must not consume a separate character cell.
      baseHeight = 0;
    } else if (isUprightHalfwidthKana) {
      // Halfwidth kana stay visually narrow across the column. They follow a
      // fullwidth body cell when one exists, or the natural halfwidth pitch in
      // a kana-only paragraph. The sideways prolonged mark uses its own short
      // advance so it does not leave a full-cell gap before the next kana.
      baseHeight = wordCp == 0xFF70 ? renderer.getTextAdvanceX(scriptAwareFontId(fontForWord(i), wordStyles[i]),
                                                               words[i].c_str(), glyphStyle(wordStyles[i]))
                                    : static_cast<uint16_t>(cjkCharAdvance);
    } else if (isUprightEnclosedAlphanumeric || isJapaneseVerticalQuote || isVerticalEllipsis) {
      // Circled digits are visually narrow in many fonts, but Japanese
      // vertical composition gives every one a normal character cell. Curly
      // quotation marks likewise need a full cell despite narrow Latin-font
      // advance metrics. Ellipses also occupy a full vertical cell even when
      // the font reports a narrow horizontal advance.
      baseHeight = static_cast<uint16_t>(cjkCharAdvance);
    } else
      switch (vb) {
        case VerticalTextUtils::VerticalBehavior::Sideways:
          baseHeight = renderer.getTextAdvanceX(scriptAwareFontId(fontForWord(i), wordStyles[i]), words[i].c_str(),
                                                glyphStyle(wordStyles[i]));
          break;

        case VerticalTextUtils::VerticalBehavior::TateChuYoko:
        case VerticalTextUtils::VerticalBehavior::Formula:
          baseHeight = static_cast<uint16_t>(cjkCharAdvance);
          break;

        default:
          // SD-font metrics can occasionally be unavailable for one glyph
          // while the glyph bitmap itself is still drawable.  A zero advance
          // would make this character share its cell with the following word
          // (for example, the digit in \"第1章\").  Keep upright CJK text on
          // the paragraph's measured fullwidth pitch in that case.
          const int measuredAdvance = renderer.getTextAdvanceX(scriptAwareFontId(fontForWord(i), wordStyles[i]),
                                                               words[i].c_str(), glyphStyle(wordStyles[i]));
          baseHeight = static_cast<uint16_t>(measuredAdvance > 0 ? measuredAdvance : cjkCharAdvance);
          break;
      }

    uint16_t finalHeight;
    if (overlaysPreviousCharacter) {
      finalHeight = 0;
    } else if (isInlineImage) {
      finalHeight = baseHeight + inlineImageLeadingGap + inlineImageTrailingGap;
    } else if (vb == VerticalTextUtils::VerticalBehavior::Upright) {
      finalHeight = baseHeight + baseHeight * sp / 100;
    } else {
      finalHeight = baseHeight + cjkSpacing;
    }

    wordHeights.push_back(finalHeight);
  }
  // The ellipsis has a full body-cell advance while the following rotated
  // digit has its natural width. Reduce only the ellipsis advance slightly.
  const int ellipsisDigitTightening = renderer.getEllipsisDigitTightening(fontId, cjkCharAdvance);
  for (size_t i = 1; i < words.size(); ++i) {
    if (!VerticalTextUtils::isSidewaysDigitAfterEllipsis(words[i - 1].c_str(), words[i].c_str()) ||
        wordStyles[i - 1] != wordStyles[i] || (i < wordSpaceBefore.size() && wordSpaceBefore[i]) ||
        (i - 1 < rubyTexts.size() && !rubyTexts[i - 1].empty()) || (i < rubyTexts.size() && !rubyTexts[i].empty()) ||
        (i - 1 < emphasis.size() && emphasis[i - 1] != TextEmphasis::None) ||
        (i < emphasis.size() && emphasis[i] != TextEmphasis::None) || wordHeights[i - 1] <= ellipsisDigitTightening)
      continue;
    wordHeights[i - 1] -= ellipsisDigitTightening;
  }
  // In a plain vertical punctuation pair, the full cells of 。 and a bracket
  // leave an overly wide visible gap. Shorten only the advance after 。; keep
  // both glyphs in separate cells and retain three eighths of an em.
  const int punctuationPairTightening = std::max(1, cjkCharAdvance * 5 / 8);
  for (size_t i = 1; i < words.size(); ++i) {
    const bool followedByTightBracket = words[i] == "」" || words[i] == "「" || words[i] == "』" || words[i] == "『" ||
                                        words[i] == "）" || words[i] == "（";
    if (words[i - 1] != "。" || !followedByTightBracket || wordStyles[i - 1] != wordStyles[i] ||
        wordHeights[i - 1] <= punctuationPairTightening || (i < wordSpaceBefore.size() && wordSpaceBefore[i]) ||
        (i - 1 < wordVerticalBehaviors.size() &&
         wordVerticalBehaviors[i - 1] != VerticalTextUtils::VerticalBehavior::Upright) ||
        (i < wordVerticalBehaviors.size() &&
         wordVerticalBehaviors[i] != VerticalTextUtils::VerticalBehavior::Upright) ||
        (i - 1 < rubyTexts.size() && !rubyTexts[i - 1].empty()) || (i < rubyTexts.size() && !rubyTexts[i].empty()) ||
        (i - 1 < emphasis.size() && emphasis[i - 1] != TextEmphasis::None) ||
        (i < emphasis.size() && emphasis[i] != TextEmphasis::None))
      continue;
    wordHeights[i - 1] -= punctuationPairTightening;
  }
  // Consecutive horizontal bars are parsed as one sideways run. Its rotated
  // ink reaches the next upright cell, so leave a small optical gap after it.
  const int dashPairGap = std::max(1, cjkCharAdvance / 4);
  for (size_t i = 1; i < words.size(); ++i) {
    if (words[i - 1] == "――" && i < wordVerticalBehaviors.size() &&
        wordVerticalBehaviors[i] == VerticalTextUtils::VerticalBehavior::Upright &&
        wordHeights[i - 1] <= UINT16_MAX - dashPairGap) {
      wordHeights[i - 1] += dashPairGap;
    }
  }
  // ルビを含めた「列に収まるか判定用」の高さ。
  // 本文のY送りには使わない。熟語ルビ（複数文字の親文字）では親文字スパン全体の
  // 高さと比較し、ルビが親文字を超える余剰分だけをグループ末尾文字へ載せることで、
  // 1文字目での過剰な早期改行を防ぐ。
  std::vector<uint16_t> rubyFitHeights;

  if (hasAnyRuby) {
    if (!admitLayout(LayoutMemory::multiply(words.size(), sizeof(uint16_t)), "ruby heights")) return;
    rubyFitHeights.assign(wordHeights.begin(), wordHeights.end());

    for (size_t i = 0; i < words.size(); i++) {
      if (TextBlock::rubyFontId != 0 && i < rubyTexts.size() && !rubyTexts[i].empty() &&
          !TextBlock::isRubyContinuation(rubyTexts[i])) {
        size_t groupEnd = i;
        int baseSpanHeight = wordHeights[i];
        while (groupEnd + 1 < words.size() && groupEnd + 1 < rubyTexts.size() &&
               TextBlock::isRubyContinuation(rubyTexts[groupEnd + 1])) {
          ++groupEnd;
          baseSpanHeight += wordHeights[groupEnd];
        }

        // Match the rendered annotation: Latin ruby is rotated as one phrase;
        // other ruby advances vertically using the active font's glyph widths.
        const int rubyFontId = TextBlock::rubyFontId;
        const char* ruby = rubyTexts[i].c_str();
        const int naturalHeight = VerticalTextUtils::isAsciiAlphabeticWord(ruby)
                                      ? renderer.getTextAdvanceX(rubyFontId, ruby, EpdFontFamily::REGULAR)
                                      : renderer.getTextAdvanceYVertical(rubyFontId, ruby, EpdFontFamily::REGULAR);
        const int rubyHeight = std::max(renderer.getLineHeight(rubyFontId), naturalHeight);
        const int overhang = std::max(0, rubyHeight - baseSpanHeight);
        if (overhang > 0) {
          rubyFitHeights[groupEnd] =
              static_cast<uint16_t>(std::min<int>(UINT16_MAX, static_cast<int>(rubyFitHeights[groupEnd]) + overhang));
        }
      }
    }
  }

  // Compute first-line indent for vertical mode (same conditions as horizontal).
  int verticalIndent = 0;
  // Skip the auto-indent when the paragraph already begins with an ideographic
  // space (U+3000): the book uses it as its own first-line indent, so adding
  // another cell would double the gap (2 cells). Match Kindle.
  const bool startsWithIdeographicSpace = !words.empty() && firstCodepoint(words.front()) == 0x3000;
  if (!firstLineConsumed && firstLineIndent && blockStyle.textIndent == 0 && !blockStyle.textIndentDefined &&
      (blockStyle.alignment == CssTextAlign::Justify || blockStyle.alignment == CssTextAlign::Left) &&
      !startsWithIdeographicSpace) {
    verticalIndent = cjkCharAdvance > 0 ? cjkCharAdvance : lineHeight;
    // Halfwidth kana at the beginning of a vertical paragraph use the same
    // measured fullwidth body cell as their run, keeping line heads consistent
    // across font families without a line-height-specific correction.
    for (size_t i = 0; i < words.size(); i++) {
      const auto* p = reinterpret_cast<const unsigned char*>(words[i].c_str());
      const uint32_t firstCp = utf8NextCodepoint(&p);
      if (firstCp == 0 || utf8IsJapaneseVoicingMark(firstCp)) continue;
      if (VerticalTextUtils::isHalfwidthKatakana(firstCp)) verticalIndent = cjkCharAdvance;
      break;
    }
  }

  // Helper: get the first codepoint of a word string
  auto firstCodepoint = [](const std::string& w) -> uint32_t {
    const auto* p = reinterpret_cast<const unsigned char*>(w.c_str());
    return utf8NextCodepoint(&p);
  };

  auto isAdjustableGapBefore = [&](size_t j) -> bool {
    if (wordHeights[j - 1] == 0) return false;
    if (j < rubyTexts.size() && TextBlock::isRubyContinuation(rubyTexts[j])) return false;
    return true;
  };

  auto countAdjustableGaps = [&](size_t start, size_t endExclusive) -> int {
    int gaps = 0;
    for (size_t j = start + 1; j < endExclusive; ++j) {
      if (isAdjustableGapBefore(j)) ++gaps;
    }
    return gaps;
  };

  auto isCompressibleKinsokuHead = [](uint32_t cp) -> bool {
    if (VerticalTextUtils::isSmallKana(cp)) return true;
    switch (cp) {
      case 0x3001:  // 、
      case 0x3002:  // 。
      case 0xFF0C:  // ，
      case 0xFF0E:  // ．
      case 0x300D:  // 」
      case 0x300F:  // 』
      case 0xFF09:  // ）
      case 0x3011:  // 】
      case 0x3015:  // 〕
      case 0x300B:  // 》
      case 0x3009:  // 〉
      case 0xFF3D:  // ］
      case 0xFF5D:  // ｝
      case 0xFF01:  // ！
      case 0xFF1F:  // ？
      case 0x30FC:  // ー
      case 0x30FB:  // ・
      case 0x3005:  // 々
      case 0x309D:  // ゝ
      case 0x309E:  // ゞ
      case 0x30FD:  // ヽ
      case 0x30FE:  // ヾ
        return true;
      default:
        return false;
    }
  };

  // If a vertical column of Japanese glyph cells is only a few pixels too long
  // for a trailing kinsoku-head mark (punctuation, closing brackets, small kana,
  // prolonged mark, etc.), recover those pixels by tightening adjustable cell
  // gaps by at most 1 px each. Keep ruby base groups intact and allow ruby/
  // emphasis on non-final tokens so real Japanese prose benefits from compression.
  auto kinsokuCellCompression = [&](size_t index, size_t columnStart, int y, uint16_t fitHeight) -> int {
    if (index <= columnStart || y > columnHeight || y + fitHeight <= columnHeight) return 0;
    const int deficit = y + fitHeight - columnHeight;
    const uint32_t cp = firstCodepoint(words[index]);
    if (!isCompressibleKinsokuHead(cp)) return 0;
    if (index < rubyTexts.size() && !rubyTexts[index].empty()) return 0;

    for (size_t j = columnStart; j <= index; ++j) {
      if (words[j] == INLINE_IMAGE_MARKER) return 0;
      const uint32_t columnCp = firstCodepoint(words[j]);
      if (!VerticalTextUtils::isVerticalGlyphCell(columnCp) ||
          (j < wordVerticalBehaviors.size() &&
           wordVerticalBehaviors[j] != VerticalTextUtils::VerticalBehavior::Upright) ||
          wordStyles[j] != wordStyles[index] || (j < wordSpaceBefore.size() && wordSpaceBefore[j]))
        return 0;
    }

    const int gaps = countAdjustableGaps(columnStart, index + 1);
    const int maxCompress = gaps >= 12 ? std::min(cjkCharAdvance, gaps * 2) : gaps;
    if (gaps <= 0 || deficit > maxCompress) return 0;
    return deficit;
  };

  // First pass: compute column boundaries without emitting.
  // columnEnds[i] is the exclusive end index of column i (= start of column i+1).
  if (!admitLayout(LayoutMemory::multiply(words.size(), sizeof(size_t)), "column breaks")) return;
  std::vector<size_t> columnEnds;
  columnEnds.reserve(words.size());
  std::vector<RubySplitPlan> rubySplits;
  {
    auto isActiveRubyContinuation = [&](const size_t idx) -> bool {
      if (idx >= rubyTexts.size() || !TextBlock::isRubyContinuation(rubyTexts[idx])) return false;
      for (const auto& split : rubySplits) {
        if (split.splitAt == idx) return false;
      }
      return true;
    };
    auto activeRubyAt = [&](const size_t idx) -> const std::string& {
      for (auto it = rubySplits.rbegin(); it != rubySplits.rend(); ++it) {
        if (it->splitAt == idx) return it->secondRuby;
      }
      return rubyTexts[idx];
    };
    auto measureVerticalRubyHeight = [&](const char* ruby) -> int {
      if (TextBlock::rubyFontId == 0 || ruby == nullptr || *ruby == '\0') return 0;
      const int rubyFontId = TextBlock::rubyFontId;
      const int naturalHeight = VerticalTextUtils::isAsciiAlphabeticWord(ruby)
                                    ? renderer.getTextAdvanceX(rubyFontId, ruby, EpdFontFamily::REGULAR)
                                    : renderer.getTextAdvanceYVertical(rubyFontId, ruby, EpdFontFamily::REGULAR);
      return std::max(renderer.getLineHeight(rubyFontId), naturalHeight);
    };

    size_t columnStart = 0;
    int currentY = verticalIndent;
    for (size_t i = 0; i < words.size(); i++) {
      const uint16_t fitHeight = hasAnyRuby ? rubyFitHeights[i] : wordHeights[i];
      const auto behavior =
          i < wordVerticalBehaviors.size() ? wordVerticalBehaviors[i] : VerticalTextUtils::VerticalBehavior::Upright;
      // Keep the original maximum shift in this fit guard, even for fonts
      // whose Latin ink now starts at the body cell's top. Cached column
      // boundaries remain valid and the guard stays conservative.
      int sidewaysTailGuard = 0;
      if (behavior == VerticalTextUtils::VerticalBehavior::Sideways) {
        const int wordFontId = scriptAwareFontId(fontForWord(i), wordStyles[i]);
        int visibleMinX = 0;
        int visibleMaxX = 0;
        renderer.getTextVisibleBoundsX(wordFontId, words[i].c_str(), &visibleMinX, &visibleMaxX,
                                       glyphStyle(wordStyles[i]));
        const int visibleOverhang = std::max(0, visibleMaxX + 1 - static_cast<int>(wordHeights[i] - cjkSpacing));
        sidewaysTailGuard = std::max(0, renderer.getFontAscenderSize(wordFontId) / 3) + visibleOverhang;
        if (i < emphasis.size() && emphasis[i] != TextEmphasis::None) {
          sidewaysTailGuard += (std::clamp(renderer.getLineHeight(wordFontId) / 5, 4, 8) + 1) / 2 + 1;
        }
      }
      if (kinsokuCellCompression(i, columnStart, currentY, fitHeight) > 0) {
        // The second pass distributes the deficit across this column. Force
        // the following word into the next column.
        currentY = columnHeight;
        continue;
      }
      if (currentY + fitHeight + sidewaysTailGuard > columnHeight && i > columnStart) {
        size_t breakAt = i;
        bool didSplitRuby = false;

        // Balanced group-ruby splitting: when a 3+ char ruby group (or a 2-char
        // group that would leave >= 2 cells empty) straddles a column break,
        // split both base and ruby proportionally at a valid kinsoku boundary.
        if (hasAnyRuby) {
          size_t targetContIdx = 0;
          size_t maxSplitAt = 0;
          if (isActiveRubyContinuation(i)) {
            targetContIdx = i;
            maxSplitAt = i;
          } else if (i > columnStart + 1 && isActiveRubyContinuation(i - 1) &&
                     VerticalTextUtils::isKinsokuHead(firstCodepoint(words[i]))) {
            targetContIdx = i - 1;
            maxSplitAt = i - 1;
          }

          if (targetContIdx > 0) {
            size_t rubyStart = targetContIdx;
            while (rubyStart > columnStart && isActiveRubyContinuation(rubyStart)) {
              --rubyStart;
            }
            size_t rubyEnd = targetContIdx;
            while (rubyEnd + 1 < words.size() && isActiveRubyContinuation(rubyEnd + 1)) {
              ++rubyEnd;
            }
            const size_t groupLen = rubyEnd - rubyStart + 1;
            maxSplitAt = std::min(maxSplitAt, rubyEnd);

            bool hasInlineImg = false;
            for (size_t j = rubyStart; j <= rubyEnd; ++j) {
              if (words[j] == INLINE_IMAGE_MARKER) {
                hasInlineImg = true;
                break;
              }
            }

            if (!hasInlineImg && !isActiveRubyContinuation(rubyStart) && rubyStart < rubyTexts.size() &&
                groupLen >= 2 && maxSplitAt > rubyStart) {
              const std::string& groupRuby = activeRubyAt(rubyStart);
              int groupStartY = currentY;
              for (size_t j = rubyStart; j < i; ++j) {
                groupStartY -= wordHeights[j];
              }
              const int remainingAtGroupStart = columnHeight - groupStartY;
              const bool allowRubySplit =
                  groupLen >= 3 ||
                  (groupLen == 2 && (rubyStart == columnStart || remainingAtGroupStart >= cjkCharAdvance * 2));

              if (allowRubySplit && !groupRuby.empty() && !TextBlock::isRubyContinuation(groupRuby)) {
                for (size_t splitAt = maxSplitAt; splitAt > rubyStart; --splitAt) {
                  if (wordHeights[splitAt] == 0) continue;
                  const uint32_t nextCp = firstCodepoint(words[splitAt]);
                  const uint32_t prevCp = lastCodepoint(words[splitAt - 1]);
                  if (VerticalTextUtils::isKinsokuHead(nextCp) || VerticalTextUtils::isKinsokuTail(prevCp) ||
                      VerticalTextUtils::isKinsokuInseparablePair(prevCp, nextCp) ||
                      utf8IsJapaneseVoicingMark(nextCp)) {
                    continue;
                  }

                  int firstBaseHeight = 0;
                  for (size_t j = rubyStart; j < splitAt; ++j) firstBaseHeight += wordHeights[j];
                  if (groupStartY + firstBaseHeight > columnHeight) continue;

                  const size_t splitByte = chooseRubySplitByteOffset(groupRuby, splitAt - rubyStart, groupLen);
                  if (splitByte == 0) continue;

                  std::string firstRuby = groupRuby.substr(0, splitByte);
                  const int firstRubyHeight = measureVerticalRubyHeight(firstRuby.c_str());
                  if (groupStartY + std::max(firstBaseHeight, firstRubyHeight) > columnHeight) continue;

                  if (!admitLayout(groupRuby.size() + 64, "ruby split")) return;
                  std::string secondRuby = groupRuby.substr(splitByte);

                  int secondBaseHeight = 0;
                  for (size_t j = splitAt; j <= rubyEnd; ++j) secondBaseHeight += wordHeights[j];
                  const int secondRubyHeight = measureVerticalRubyHeight(secondRuby.c_str());

                  const int firstOverhang = std::max(0, firstRubyHeight - firstBaseHeight);
                  rubyFitHeights[splitAt - 1] = static_cast<uint16_t>(
                      std::min<int>(UINT16_MAX, static_cast<int>(wordHeights[splitAt - 1]) + firstOverhang));
                  const int secondOverhang = std::max(0, secondRubyHeight - secondBaseHeight);
                  rubyFitHeights[rubyEnd] = static_cast<uint16_t>(
                      std::min<int>(UINT16_MAX, static_cast<int>(wordHeights[rubyEnd]) + secondOverhang));

                  rubySplits.push_back({rubyStart, splitAt, std::move(firstRuby), std::move(secondRuby)});
                  breakAt = splitAt;
                  didSplitRuby = true;
                  break;
                }
              }
            }
          }
        }

        if (!didSplitRuby) {
          auto keepRubyGroupTogether = [&]() {
            size_t rubyStart = breakAt;
            while (rubyStart > columnStart && isActiveRubyContinuation(rubyStart)) {
              --rubyStart;
            }
            if (rubyStart > columnStart) {
              breakAt = rubyStart;
            }
          };

          // Iteratively resolve head/tail/inseparable kinsoku and ruby spans until
          // the break boundary satisfies all rules simultaneously.
          keepRubyGroupTogether();
          bool adjusted;
          do {
            adjusted = false;
            if (breakAt > columnStart + 1 && breakAt < words.size() &&
                VerticalTextUtils::isKinsokuHead(firstCodepoint(words[breakAt]))) {
              --breakAt;
              keepRubyGroupTogether();
              adjusted = true;
            }
            if (breakAt > columnStart + 1 && VerticalTextUtils::isKinsokuTail(lastCodepoint(words[breakAt - 1]))) {
              --breakAt;
              keepRubyGroupTogether();
              adjusted = true;
            }
            if (breakAt > columnStart + 1 && breakAt < words.size() &&
                VerticalTextUtils::isKinsokuInseparablePair(lastCodepoint(words[breakAt - 1]),
                                                            firstCodepoint(words[breakAt]))) {
              --breakAt;
              keepRubyGroupTogether();
              adjusted = true;
            }
          } while (adjusted);
        }

        columnEnds.push_back(breakAt);
        columnStart = breakAt;
        currentY = 0;
        for (size_t j = columnStart; j <= i; j++) {
          currentY += wordHeights[j];
        }
        continue;
      }
      currentY += wordHeights[i];
    }
    if (columnStart < words.size()) {
      columnEnds.push_back(words.size());
    }
  }

  // Determine how many columns to emit. Mid-block flushes pass includeLastColumn=false
  // so the trailing partial column is preserved for the next layout call (avoids visually
  // short columns at flush boundaries). makePages calls use the default true to flush all.
  const size_t totalCols = columnEnds.size();
  const size_t emitCols = (includeLastColumn || totalCols <= 1) ? totalCols : totalCols - 1;

  // Second pass: emit columns up to emitCols.
  bool isFirstColumn = true;
  size_t emitStart = 0;
  for (size_t i = 0; i < emitCols; i++) {
    const size_t start = emitStart;
    const size_t end = columnEnds[i];
    auto column = prepareBlock(start, end, true);
    if (!column) break;
    for (const auto& split : rubySplits) {
      if (split.splitAt == end && split.rubyStart >= start && split.rubyStart < end) {
        column->rubyTexts[split.rubyStart - start] = split.firstRuby;
      }
    }
    int y = isFirstColumn ? verticalIndent : 0;
    int uncompressedEnd = y;
    bool hasInlineImage = false;
    for (size_t j = start; j < end; ++j) {
      uncompressedEnd += wordHeights[j];
      if (words[j] == INLINE_IMAGE_MARKER) hasInlineImage = true;
    }
    const size_t finalWord = end - 1;
    const uint16_t finalFitHeight = hasAnyRuby ? rubyFitHeights[finalWord] : wordHeights[finalWord];
    const int compression =
        kinsokuCellCompression(finalWord, start, uncompressedEnd - wordHeights[finalWord], finalFitHeight);
    const int adjustableGaps = countAdjustableGaps(start, end);

    // For justified non-final columns (e.g. after a kinsoku pullback leaves
    // 1-2 cells of slack at the bottom), distribute the remaining slack evenly
    // across adjustable gaps so column bottoms align cleanly.
    int expansion = 0;
    const bool isNonFinalColumn = end < words.size();
    const bool finalIsSideways = finalWord < wordVerticalBehaviors.size() &&
                                 wordVerticalBehaviors[finalWord] == VerticalTextUtils::VerticalBehavior::Sideways;
    if (compression == 0 && isNonFinalColumn && blockStyle.alignment == CssTextAlign::Justify && !hasInlineImage &&
        !finalIsSideways && adjustableGaps >= 3) {
      const int fitEnd = uncompressedEnd - wordHeights[finalWord] + finalFitHeight;
      const int slack = std::min(columnHeight - uncompressedEnd, columnHeight - fitEnd);
      const int maxExpandPerGap = std::max(1, cjkCharAdvance / 4);
      if (slack > 0 && slack <= adjustableGaps * maxExpandPerGap) {
        expansion = slack;
      }
    }

    int passedGaps = 0;
    for (size_t j = start; j < end; j++) {
      if (j > start && isAdjustableGapBefore(j)) {
        ++passedGaps;
      }
      int delta = 0;
      if (compression > 0 && adjustableGaps > 0) {
        delta = -static_cast<int>(passedGaps * compression / adjustableGaps);
      } else if (expansion > 0 && adjustableGaps > 0) {
        delta = static_cast<int>(passedGaps * expansion / adjustableGaps);
      }
      column->wordYpos[j - start] = static_cast<int16_t>(y + delta);
      y += wordHeights[j];
    }
    if (!processColumn(std::move(column))) {
      layoutFailed_ = true;
      break;
    }
    for (const auto& split : rubySplits) {
      if (split.splitAt == end) {
        if (split.splitAt < rubyTexts.size()) rubyTexts[split.splitAt] = split.secondRuby;
        if (split.splitAt < wordContinues.size()) wordContinues[split.splitAt] = false;
      }
    }
    isFirstColumn = false;
    emitStart = end;
  }

  consumePrefix(emitStart);
  if (emitStart) firstLineConsumed = true;
}

std::vector<uint16_t> ParsedText::calculateWordWidths(const GfxRenderer& renderer, const int fontId) {
  std::vector<uint16_t> wordWidths;
  wordWidths.reserve(words.size());

  size_t imgIdx = 0;  // words 内の画像マーカーの出現順 = inlineImages の index
  for (size_t i = 0; i < words.size(); ++i) {
    // インライン画像のWordはマーカー文字ではなく、CSSで決めた表示幅を返す。
    // 幅計算と行分割を画像幅に乗せるため、フォントのグリフ幅は使わない。
    if (words[i] == INLINE_IMAGE_MARKER) {
      wordWidths.push_back(imgIdx < inlineImages.size() && inlineImages[imgIdx].width > 0
                               ? static_cast<uint16_t>(inlineImages[imgIdx].width)
                               : 1);
      imgIdx++;
      continue;
    }
    if (containsSoftHyphen(words[i]) && !admitLayout(LayoutMemory::add(words[i].size(), 64), "soft hyphen metrics"))
      return {};
    const int measuredFontId = !wordFontIds.empty() && wordFontIds[i] != 0 ? wordFontIds[i] : fontId;
    wordWidths.push_back(measureWordWidth(renderer, measuredFontId, words[i], wordStyles[i]));
  }

  return wordWidths;
}

size_t ParsedText::trySplitHorizontalRubyGroup(const size_t lineStart, const size_t overflowIndex, const int lineWidth,
                                               const int effectivePageWidth, const int spaceWidth,
                                               const GfxRenderer& renderer, const std::vector<uint16_t>& wordWidths,
                                               std::vector<bool>& continuesVec,
                                               std::vector<RubySplitPlan>& rubySplits) {
  if (rubyTexts.empty() || overflowIndex <= lineStart || overflowIndex >= words.size()) return 0;

  auto isActiveRubyContinuation = [&](const size_t idx) -> bool {
    if (idx >= rubyTexts.size() || !TextBlock::isRubyContinuation(rubyTexts[idx])) return false;
    for (const auto& split : rubySplits) {
      if (split.splitAt == idx) return false;
    }
    return true;
  };
  auto activeRubyAt = [&](const size_t idx) -> const std::string& {
    for (auto it = rubySplits.rbegin(); it != rubySplits.rend(); ++it) {
      if (it->splitAt == idx) return it->secondRuby;
    }
    return rubyTexts[idx];
  };

  size_t targetContIdx = 0;
  size_t maxSplitAt = 0;
  if (isActiveRubyContinuation(overflowIndex)) {
    targetContIdx = overflowIndex;
    maxSplitAt = overflowIndex;
  } else if (overflowIndex > lineStart + 1 && isActiveRubyContinuation(overflowIndex - 1) &&
             VerticalTextUtils::isKinsokuHead(firstCodepoint(words[overflowIndex]))) {
    targetContIdx = overflowIndex - 1;
    maxSplitAt = overflowIndex - 1;
  }
  if (targetContIdx == 0) return 0;

  size_t rubyStart = targetContIdx;
  while (rubyStart > lineStart && isActiveRubyContinuation(rubyStart)) {
    --rubyStart;
  }
  size_t rubyEnd = targetContIdx;
  while (rubyEnd + 1 < words.size() && isActiveRubyContinuation(rubyEnd + 1)) {
    ++rubyEnd;
  }
  const size_t groupLen = rubyEnd - rubyStart + 1;
  maxSplitAt = std::min(maxSplitAt, rubyEnd);
  if (isActiveRubyContinuation(rubyStart) || rubyStart >= rubyTexts.size() || groupLen < 2 || maxSplitAt <= rubyStart) {
    return 0;
  }

  for (size_t j = rubyStart; j <= rubyEnd; ++j) {
    if (words[j] == INLINE_IMAGE_MARKER) return 0;
  }

  const std::string& groupRuby = activeRubyAt(rubyStart);
  if (groupRuby.empty() || TextBlock::isRubyContinuation(groupRuby)) return 0;

  int groupStartX = lineWidth;
  for (size_t j = rubyStart; j < overflowIndex; ++j) {
    groupStartX -= wordWidths[j];
  }
  groupStartX = std::max(0, groupStartX);

  const int baseCharWidth = wordWidths[rubyStart] > 0 ? static_cast<int>(wordWidths[rubyStart]) : spaceWidth * 2;
  const int remainingAtGroupStart = effectivePageWidth - groupStartX;
  const bool allowRubySplit =
      groupLen >= 3 || (groupLen == 2 && (rubyStart == lineStart || remainingAtGroupStart >= baseCharWidth * 2));
  if (!allowRubySplit) return 0;

  for (size_t splitAt = maxSplitAt; splitAt > rubyStart; --splitAt) {
    const uint32_t nextCp = firstCodepoint(words[splitAt]);
    const uint32_t prevCp = lastCodepoint(words[splitAt - 1]);
    if (VerticalTextUtils::isKinsokuHead(nextCp) || VerticalTextUtils::isKinsokuTail(prevCp) ||
        VerticalTextUtils::isKinsokuInseparablePair(prevCp, nextCp) || utf8IsJapaneseVoicingMark(nextCp)) {
      continue;
    }

    int firstBaseWidth = 0;
    for (size_t j = rubyStart; j < splitAt; ++j) firstBaseWidth += wordWidths[j];
    if (groupStartX + firstBaseWidth > effectivePageWidth) continue;

    const size_t splitByte = chooseRubySplitByteOffset(groupRuby, splitAt - rubyStart, groupLen);
    if (splitByte == 0) continue;

    std::string firstRuby = groupRuby.substr(0, splitByte);
    if (TextBlock::rubyFontId != 0) {
      const int firstRubyWidth =
          renderer.getTextAdvanceX(TextBlock::rubyFontId, firstRuby.c_str(), EpdFontFamily::REGULAR);
      const int rightOverhang = std::max(0, (firstRubyWidth - firstBaseWidth + 1) / 2);
      if (firstRubyWidth > effectivePageWidth || groupStartX + firstBaseWidth + rightOverhang > effectivePageWidth) {
        continue;
      }
    }

    if (!admitLayout(groupRuby.size() + 64, "ruby split")) return 0;
    std::string secondRuby = groupRuby.substr(splitByte);
    rubySplits.push_back({rubyStart, splitAt, std::move(firstRuby), std::move(secondRuby)});
    if (splitAt < continuesVec.size()) continuesVec[splitAt] = false;
    return splitAt;
  }

  return 0;
}

std::vector<size_t> ParsedText::computeLineBreaks(const GfxRenderer& renderer, const int fontId, const int pageWidth,
                                                  const int spaceWidth, std::vector<uint16_t>& wordWidths,
                                                  std::vector<bool>& continuesVec, std::vector<bool>& wordIsCjkVec,
                                                  std::vector<RubySplitPlan>& rubySplits) {
  if (words.empty()) {
    return {};
  }

  // Compute first-line indent:
  // - Hanging indent (negative textIndent + textIndentDefined): always applied (e.g. <li> bullet)
  // - Positive first-line indent: requires user toggle (firstLineIndent)
  const bool isHangingIndent = blockStyle.textIndentDefined && blockStyle.textIndent < 0;
  const bool isFirstLineIndent = firstLineIndent && blockStyle.textIndent > 0;
  const int effectiveIndent =
      (isHangingIndent || isFirstLineIndent) &&
              (blockStyle.alignment == CssTextAlign::Justify || blockStyle.alignment == CssTextAlign::Left)
          ? blockStyle.textIndent
          : 0;

  // Ensure any word that would overflow even as the first entry on a line is split using fallback hyphenation.
  for (size_t i = 0; i < wordWidths.size(); ++i) {
    const int effectiveWidth = i == 0 && !firstLineConsumed ? pageWidth - effectiveIndent : pageWidth;
    while (wordWidths[i] > effectiveWidth) {
      if (!hyphenateWordAtIndex(i, effectiveWidth, renderer, fontId, wordWidths, /*allowFallbackBreaks=*/true,
                                &continuesVec, &wordIsCjkVec)) {
        break;
      }
    }
  }

  // Greedy forward scan
  if (!admitLayout(LayoutMemory::multiply(words.size(), sizeof(size_t)), "line breaks")) return {};
  std::vector<size_t> lineBreakIndices;
  lineBreakIndices.reserve(words.size());
  size_t currentIndex = 0;
  bool isFirstLine = !firstLineConsumed;

  while (currentIndex < wordWidths.size()) {
    const size_t lineStart = currentIndex;
    const int effectivePageWidth = isFirstLine ? pageWidth - effectiveIndent : pageWidth;
    int lineWidth = 0;

    while (currentIndex < wordWidths.size()) {
      const bool isFirstWord = currentIndex == lineStart;
      const bool cjkAdj = !isFirstWord && currentIndex < wordIsCjkVec.size() && wordIsCjkVec[currentIndex] &&
                          wordIsCjkVec[currentIndex - 1] &&
                          !(currentIndex < wordSpaceBefore.size() && wordSpaceBefore[currentIndex]);
      const int gap = isFirstWord || continuesVec[currentIndex] || cjkAdj ? 0 : spaceWidth;
      const int candidateWidth = gap + wordWidths[currentIndex];

      if (lineWidth + candidateWidth <= effectivePageWidth) {
        lineWidth += candidateWidth;
        ++currentIndex;
        continue;
      }

      if (currentIndex == lineStart) {
        ++currentIndex;
      }
      break;
    }

    if (currentIndex < words.size() && currentIndex > lineStart && !rubyTexts.empty()) {
      const size_t splitAt = trySplitHorizontalRubyGroup(lineStart, currentIndex, lineWidth, effectivePageWidth,
                                                         spaceWidth, renderer, wordWidths, continuesVec, rubySplits);
      if (layoutFailed_) return {};
      if (splitAt > 0) currentIndex = splitAt;
    }

    currentIndex = adjustHorizontalKinsokuBreak(words, continuesVec, lineStart, currentIndex);

    if (layoutFailed_) return {};
    if (lineBreakIndices.size() == lineBreakIndices.capacity() &&
        !admitLayout(LayoutMemory::multiply(lineBreakIndices.size() + 1, 2 * sizeof(size_t)), "line break growth"))
      return {};
    lineBreakIndices.push_back(currentIndex);
    isFirstLine = false;
  }

  return lineBreakIndices;
}

void ParsedText::applyParagraphIndent() {
  if (words.empty() || firstLineConsumed || fallbackIndentApplied) {
    return;
  }

  if (firstLineIndent || blockStyle.textIndentDefined) {
    // Indent is applied as pixel offset during layout (firstLineIndent toggle or CSS text-indent).
  } else if (blockStyle.alignment == CssTextAlign::Justify || blockStyle.alignment == CssTextAlign::Left) {
    // No indent configured - use EmSpace fallback for visual indent
    if (!admitLayout(LayoutMemory::add(words.front().size(), 64), "paragraph indent")) return;
    words.front().insert(0, "\xe2\x80\x83");
    fallbackIndentApplied = true;
  }
}

// Builds break indices while opportunistically splitting the word that would overflow the current line.
std::vector<size_t> ParsedText::computeHyphenatedLineBreaks(const GfxRenderer& renderer, const int fontId,
                                                            const int pageWidth, const int spaceWidth,
                                                            std::vector<uint16_t>& wordWidths,
                                                            std::vector<bool>& continuesVec,
                                                            std::vector<bool>& wordIsCjkVec,
                                                            std::vector<RubySplitPlan>& rubySplits) {
  const bool isHangingIndent2 = blockStyle.textIndentDefined && blockStyle.textIndent < 0;
  const bool isFirstLineIndent2 = firstLineIndent && blockStyle.textIndent > 0;
  const int effectiveIndent =
      (isHangingIndent2 || isFirstLineIndent2) &&
              (blockStyle.alignment == CssTextAlign::Justify || blockStyle.alignment == CssTextAlign::Left)
          ? blockStyle.textIndent
          : 0;

  if (!admitLayout(LayoutMemory::multiply(words.size(), sizeof(size_t)), "line breaks")) return {};
  std::vector<size_t> lineBreakIndices;
  lineBreakIndices.reserve(words.size());
  size_t currentIndex = 0;
  bool isFirstLine = !firstLineConsumed;

  while (currentIndex < wordWidths.size()) {
    const size_t lineStart = currentIndex;
    const int effectivePageWidth = isFirstLine ? pageWidth - effectiveIndent : pageWidth;
    int lineWidth = 0;

    while (currentIndex < wordWidths.size()) {
      const bool isFirstWord = currentIndex == lineStart;
      const bool cjkAdj = !isFirstWord && currentIndex < wordIsCjkVec.size() && wordIsCjkVec[currentIndex] &&
                          wordIsCjkVec[currentIndex - 1] &&
                          !(currentIndex < wordSpaceBefore.size() && wordSpaceBefore[currentIndex]);
      const int spacing = isFirstWord || continuesVec[currentIndex] || cjkAdj ? 0 : spaceWidth;
      const int candidateWidth = spacing + wordWidths[currentIndex];

      if (lineWidth + candidateWidth <= effectivePageWidth) {
        lineWidth += candidateWidth;
        ++currentIndex;
        continue;
      }

      const int availableWidth = effectivePageWidth - lineWidth - spacing;
      const bool allowFallbackBreaks = isFirstWord;

      if (availableWidth > 0 && hyphenateWordAtIndex(currentIndex, availableWidth, renderer, fontId, wordWidths,
                                                     allowFallbackBreaks, &continuesVec, &wordIsCjkVec)) {
        lineWidth += spacing + wordWidths[currentIndex];
        ++currentIndex;
        break;
      }

      if (currentIndex == lineStart) {
        lineWidth += candidateWidth;
        ++currentIndex;
      }
      break;
    }

    if (currentIndex < words.size() && currentIndex > lineStart && !rubyTexts.empty()) {
      const size_t splitAt = trySplitHorizontalRubyGroup(lineStart, currentIndex, lineWidth, effectivePageWidth,
                                                         spaceWidth, renderer, wordWidths, continuesVec, rubySplits);
      if (layoutFailed_) return {};
      if (splitAt > 0) currentIndex = splitAt;
    }

    currentIndex = adjustHorizontalKinsokuBreak(words, continuesVec, lineStart, currentIndex);

    if (layoutFailed_) return {};
    if (lineBreakIndices.size() == lineBreakIndices.capacity() &&
        !admitLayout(LayoutMemory::multiply(lineBreakIndices.size() + 1, 2 * sizeof(size_t)), "line break growth"))
      return {};
    lineBreakIndices.push_back(currentIndex);
    isFirstLine = false;
  }

  return lineBreakIndices;
}

bool ParsedText::hyphenateWordAtIndex(const size_t wordIndex, const int availableWidth, const GfxRenderer& renderer,
                                      const int fontId, std::vector<uint16_t>& wordWidths,
                                      const bool allowFallbackBreaks, std::vector<bool>* continuesVec,
                                      std::vector<bool>* wordIsCjkVec) {
  if (availableWidth <= 0 || wordIndex >= words.size()) {
    return false;
  }

  const std::string& word = words[wordIndex];
  const auto style = wordStyles[wordIndex];
  const int wordFontId = !wordFontIds.empty() && wordFontIds[wordIndex] != 0 ? wordFontIds[wordIndex] : fontId;

  // Hyphenator builds codepoint, pattern and break arrays, plus prefix strings.
  // Include metadata growth and deque map/block overhead before changing words.
  const size_t splitBudget =
      LayoutMemory::add(LayoutMemory::multiply(word.size() + 1, 128), LayoutMemory::multiply(words.size() + 1, 32));
  if (!admitLayout(splitBudget, "hyphenation")) return false;
  auto breakInfos = Hyphenator::breakOffsets(word, allowFallbackBreaks);
  if (breakInfos.empty()) {
    return false;
  }

  size_t chosenOffset = 0;
  int chosenWidth = -1;
  bool chosenNeedsHyphen = true;

  for (const auto& info : breakInfos) {
    const size_t offset = info.byteOffset;
    if (offset == 0 || offset >= word.size()) {
      continue;
    }

    const bool needsHyphen = info.requiresInsertedHyphen;
    const int prefixWidth = measureWordWidth(renderer, wordFontId, word.substr(0, offset), style, needsHyphen);
    if (prefixWidth > availableWidth || prefixWidth <= chosenWidth) {
      continue;
    }

    chosenWidth = prefixWidth;
    chosenOffset = offset;
    chosenNeedsHyphen = needsHyphen;
  }

  if (chosenWidth < 0) {
    return false;
  }

  std::string remainder = word.substr(chosenOffset);
  words[wordIndex].resize(chosenOffset);
  if (chosenNeedsHyphen) {
    words[wordIndex].push_back('-');
  }

  words.insert(words.begin() + wordIndex + 1, remainder);
  wordVerticalBehaviors.insert(wordVerticalBehaviors.begin() + wordIndex + 1, wordVerticalBehaviors[wordIndex]);
  wordStyles.insert(wordStyles.begin() + wordIndex + 1, style);
  if (!wordFontIds.empty()) wordFontIds.insert(wordFontIds.begin() + wordIndex + 1, wordFontIds[wordIndex]);
  if (!emphasis.empty()) emphasis.insert(emphasis.begin() + wordIndex + 1, emphasis[wordIndex]);
  wordContinues.insert(wordContinues.begin() + wordIndex + 1, false);
  wordSpaceBefore.insert(wordSpaceBefore.begin() + wordIndex + 1, false);
  if (wordIndex + 1 <= rubyTexts.size()) {
    rubyTexts.insert(rubyTexts.begin() + wordIndex + 1, "");
  }

  if (continuesVec) {
    continuesVec->insert(continuesVec->begin() + wordIndex + 1, false);
  }

  if (wordIsCjkVec) {
    (*wordIsCjkVec)[wordIndex] = isSingleCjkWord(words[wordIndex]);
    wordIsCjkVec->insert(wordIsCjkVec->begin() + wordIndex + 1, isSingleCjkWord(remainder));
  }

  wordWidths[wordIndex] = static_cast<uint16_t>(chosenWidth);
  const uint16_t remainderWidth = measureWordWidth(renderer, wordFontId, remainder, style);
  wordWidths.insert(wordWidths.begin() + wordIndex + 1, remainderWidth);
  return true;
}

void ParsedText::extractLine(const size_t breakIndex, const int pageWidth, const int spaceWidth,
                             const std::vector<uint16_t>& wordWidths, const std::vector<bool>& continuesVec,
                             const std::vector<bool>& wordIsCjkVec, const std::vector<size_t>& lineBreakIndices,
                             const std::vector<RubySplitPlan>& rubySplits,
                             const std::function<bool(std::unique_ptr<TextBlock>)>& processLine,
                             const GfxRenderer& renderer, const int fontId) {
  const size_t lineBreak = lineBreakIndices[breakIndex];
  const size_t lastBreakAt = breakIndex > 0 ? lineBreakIndices[breakIndex - 1] : 0;
  const size_t lineWordCount = lineBreak - lastBreakAt;

  const bool isFirstLine = breakIndex == 0 && !firstLineConsumed;
  const bool isHangingIndent3 = blockStyle.textIndentDefined && blockStyle.textIndent < 0;
  const bool isFirstLineIndent3 = firstLineIndent && blockStyle.textIndent > 0;
  const int effectiveIndent =
      isFirstLine && (isHangingIndent3 || isFirstLineIndent3) &&
              (blockStyle.alignment == CssTextAlign::Justify || blockStyle.alignment == CssTextAlign::Left)
          ? blockStyle.textIndent
          : 0;

  int lineWordWidthSum = 0;
  size_t actualGapCount = 0;
  size_t nonCjkGapCount = 0;

  for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
    lineWordWidthSum += wordWidths[lastBreakAt + wordIdx];
    if (wordIdx > 0 && !continuesVec[lastBreakAt + wordIdx]) {
      actualGapCount++;
      const bool cjkAdj = wordIsCjkVec[lastBreakAt + wordIdx] && wordIsCjkVec[lastBreakAt + wordIdx - 1] &&
                          !(lastBreakAt + wordIdx < wordSpaceBefore.size() && wordSpaceBefore[lastBreakAt + wordIdx]);
      if (!cjkAdj) {
        nonCjkGapCount++;
      }
    }
  }

  const int effectivePageWidth = pageWidth - effectiveIndent;
  const int spareSpace = effectivePageWidth - lineWordWidthSum;

  const bool isLastLine = breakIndex == lineBreakIndices.size() - 1;
  const bool isJustified = blockStyle.alignment == CssTextAlign::Justify && !isLastLine && actualGapCount >= 1;

  int justifiedSpacing = 0;
  if (isJustified) {
    justifiedSpacing = spareSpace / static_cast<int>(actualGapCount);
  }

  auto xpos = static_cast<int16_t>(effectiveIndent);
  if (blockStyle.alignment == CssTextAlign::Right) {
    xpos = spareSpace - static_cast<int>(nonCjkGapCount) * spaceWidth;
  } else if (blockStyle.alignment == CssTextAlign::Center) {
    xpos = (spareSpace - static_cast<int>(nonCjkGapCount) * spaceWidth) / 2;
  }

  auto line = prepareBlock(lastBreakAt, lineBreak, false);
  if (!line) return;
  for (const auto& split : rubySplits) {
    if (split.splitAt == lineBreak && split.rubyStart >= lastBreakAt && split.rubyStart < lineBreak) {
      line->rubyTexts[split.rubyStart - lastBreakAt] = split.firstRuby;
    }
  }

  for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
    const uint16_t currentWordWidth = wordWidths[lastBreakAt + wordIdx];

    line->wordXpos[wordIdx] = xpos;

    const bool nextIsContinuation = wordIdx + 1 < lineWordCount && continuesVec[lastBreakAt + wordIdx + 1];
    int gap = 0;
    if (!nextIsContinuation && wordIdx + 1 < lineWordCount) {
      if (isJustified) {
        gap = justifiedSpacing;
      } else {
        const bool nextCjkAdj =
            wordIsCjkVec[lastBreakAt + wordIdx] && wordIsCjkVec[lastBreakAt + wordIdx + 1] &&
            !(lastBreakAt + wordIdx + 1 < wordSpaceBefore.size() && wordSpaceBefore[lastBreakAt + wordIdx + 1]);
        gap = nextCjkAdj ? 0 : spaceWidth;
      }
    }

    xpos += currentWordWidth + gap;
  }

  for (auto& word : line->words) stripSoftHyphensInPlace(word);
  if (!processLine(std::move(line))) layoutFailed_ = true;
}

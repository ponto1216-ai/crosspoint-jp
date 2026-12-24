#include "ChapterHtmlSlimParser.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Utf8.h>
#include <VerticalTextUtils.h>
#include <expat.h>

#include <algorithm>
#include <cstring>

#include "../../Epub.h"
#include "../CancellableImageOutput.h"
#include "../ChapterStageProbe.h"
#include "../LayoutMemory.h"
#include "../Page.h"
#include "../SinglePageCacheCompletion.h"
#include "../blocks/TableRowBlock.h"
#include "../blocks/TextBlock.h"
#include "../converters/ImageDecoderFactory.h"
#include "../converters/ImageToFramebufferDecoder.h"
#include "../htmlEntities.h"

const char* HEADER_TAGS[] = {"h1", "h2", "h3", "h4", "h5", "h6"};
constexpr int NUM_HEADER_TAGS = sizeof(HEADER_TAGS) / sizeof(HEADER_TAGS[0]);

// Minimum file size (in bytes) to show indexing popup - smaller chapters don't benefit from it
constexpr size_t MIN_SIZE_FOR_POPUP = 10 * 1024;  // 10KB
constexpr size_t PARSE_BUFFER_SIZE = 1024;
// Minimum free heap to continue parsing. Below this, stop gracefully
// to prevent abort() from failed allocations (no C++ exceptions on ESP32).
constexpr size_t MIN_FREE_HEAP_FOR_PARSING = 20 * 1024;  // 20KB
// Laying out a buffered block allocates line/column metadata and may preload
// SD-font metrics. Do not enter that path once either total or contiguous heap
// has fallen below the section-build reserve. A 36KB total reserve still leaves
// room for the bounded layout allocations; the SD-font prewarm string and cache-recovery path keep each split
// substantially smaller than a complete large-section build.
constexpr size_t MIN_FREE_HEAP_FOR_BLOCK_FLUSH = 36 * 1024;  // 36KB
// Block layout allocates several bounded objects rather than one 32KB buffer.
// SD-font metadata can split an otherwise healthy C3 heap into ~19KB blocks,
// so requiring the ZIP inflater's 32KB dictionary here rejects safe stored
// EPUB sections before layout is attempted.
constexpr size_t MIN_MAX_ALLOC_FOR_BLOCK_FLUSH = 16 * 1024;  // 16KB
constexpr size_t EARLY_BLOCK_FLUSH_FREE_HEAP = 80 * 1024;    // start splitting well before the reserve is reached
// ParsedText reserves 800 word slots. Check before each normal word so one
// 1KB Expat callback cannot grow a vector past that reservation before its
// end-of-callback flush runs.
constexpr size_t TEXT_BLOCK_SAFE_WORD_LIMIT = 650;
constexpr uint8_t MAX_CONSECUTIVE_EXPLICIT_BLANK_LINES = 1;

const char* BLOCK_TAGS[] = {"p", "li", "div", "br", "blockquote", "pre"};
constexpr int NUM_BLOCK_TAGS = sizeof(BLOCK_TAGS) / sizeof(BLOCK_TAGS[0]);

const char* BOLD_TAGS[] = {"b", "strong"};
constexpr int NUM_BOLD_TAGS = sizeof(BOLD_TAGS) / sizeof(BOLD_TAGS[0]);

const char* ITALIC_TAGS[] = {"i", "em"};
constexpr int NUM_ITALIC_TAGS = sizeof(ITALIC_TAGS) / sizeof(ITALIC_TAGS[0]);

const char* UNDERLINE_TAGS[] = {"u", "ins"};
constexpr int NUM_UNDERLINE_TAGS = sizeof(UNDERLINE_TAGS) / sizeof(UNDERLINE_TAGS[0]);

const char* STRIKETHROUGH_TAGS[] = {"s", "strike", "del"};
constexpr int NUM_STRIKETHROUGH_TAGS = sizeof(STRIKETHROUGH_TAGS) / sizeof(STRIKETHROUGH_TAGS[0]);

// EPUB fixed-layout covers commonly use SVG <image xlink:href="..."> rather
// than HTML <img src="...">.  Both ultimately refer to a raster item in the
// EPUB and can share the normal image extraction/rendering path.
const char* IMAGE_TAGS[] = {"img", "image"};
constexpr int NUM_IMAGE_TAGS = sizeof(IMAGE_TAGS) / sizeof(IMAGE_TAGS[0]);

CssStyle parseImageDimensionAttributes(const std::string& width, const std::string& height) {
  if (width.empty() && height.empty()) return CssStyle{};

  std::string declarations;
  if (!width.empty()) declarations += "width:" + width + ";";
  if (!height.empty()) declarations += "height:" + height + ";";
  return CssParser::parseInlineStyle(declarations);
}

constexpr float MIN_CSS_FONT_SCALE = 0.75f;
constexpr float MAX_CSS_FONT_SCALE = 1.50f;

float cssFontScale(const CssLength& size, const float currentEmSize) {
  switch (size.unit) {
    case CssUnit::Percent:
      return size.value / 100.0f;
    case CssUnit::Em:
    case CssUnit::Rem:
      return size.value;
    default:
      return size.toPixels(currentEmSize) / std::max(1.0f, currentEmSize);
  }
}

const char* SKIP_TAGS[] = {"head", "style", "script", "title", "rp"};
constexpr int NUM_SKIP_TAGS = sizeof(SKIP_TAGS) / sizeof(SKIP_TAGS[0]);

// Balanced mode takes paragraph geometry and semantic inline emphasis from the
// book. Reader-controlled typography, writing direction, visibility and image
// dimensions stay under CrossPoint control; headings are handled separately.
void retainBalancedParagraphStyle(CssStyle& style) {
  CssStyle balanced;
  balanced.emphasis = style.emphasis;
  balanced.emphasisDefined = style.emphasisDefined;
  balanced.pageBreakBefore = style.pageBreakBefore;
  balanced.pageBreakAfter = style.pageBreakAfter;
  balanced.pageBreakBeforeDefined = style.pageBreakBeforeDefined;
  balanced.pageBreakAfterDefined = style.pageBreakAfterDefined;
  if (style.hasFontStyle()) {
    balanced.fontStyle = style.fontStyle;
    balanced.defined.fontStyle = 1;
  }
  if (style.hasFontWeight()) {
    balanced.fontWeight = style.fontWeight;
    balanced.defined.fontWeight = 1;
  }
  if (style.hasTextDecoration()) {
    balanced.textDecoration = style.textDecoration;
    balanced.defined.textDecoration = 1;
  }
  if (style.hasTextAlign()) {
    balanced.textAlign = style.textAlign;
    balanced.defined.textAlign = 1;
  }
  if (style.hasTextIndent()) {
    balanced.textIndent = style.textIndent;
    balanced.defined.textIndent = 1;
  }
  if (style.hasMarginTop()) {
    balanced.marginTop = style.marginTop;
    balanced.defined.marginTop = 1;
  }
  if (style.hasMarginBottom()) {
    balanced.marginBottom = style.marginBottom;
    balanced.defined.marginBottom = 1;
  }
  if (style.hasMarginLeft()) {
    balanced.marginLeft = style.marginLeft;
    balanced.defined.marginLeft = 1;
  }
  if (style.hasMarginRight()) {
    balanced.marginRight = style.marginRight;
    balanced.defined.marginRight = 1;
  }
  if (style.hasPaddingTop()) {
    balanced.paddingTop = style.paddingTop;
    balanced.defined.paddingTop = 1;
  }
  if (style.hasPaddingBottom()) {
    balanced.paddingBottom = style.paddingBottom;
    balanced.defined.paddingBottom = 1;
  }
  if (style.hasPaddingLeft()) {
    balanced.paddingLeft = style.paddingLeft;
    balanced.defined.paddingLeft = 1;
  }
  if (style.hasPaddingRight()) {
    balanced.paddingRight = style.paddingRight;
    balanced.defined.paddingRight = 1;
  }
  style = balanced;
}

bool isWhitespace(const char c) { return c == ' ' || c == '\r' || c == '\n' || c == '\t'; }

bool hasClassToken(const std::string& classAttr, const char* token) {
  const size_t tokenLength = strlen(token);
  size_t pos = 0;
  while (pos < classAttr.size()) {
    while (pos < classAttr.size() && isWhitespace(classAttr[pos])) ++pos;
    const size_t start = pos;
    while (pos < classAttr.size() && !isWhitespace(classAttr[pos])) ++pos;
    if (pos - start == tokenLength && classAttr.compare(start, tokenLength, token) == 0) return true;
  }
  return false;
}

// Check if a Unicode codepoint is an invisible/zero-width character that should be skipped
bool isInvisibleCodepoint(const uint32_t cp) {
  if (cp == 0xFEFF) return true;                  // BOM / Zero Width No-Break Space
  if (cp == 0x200B) return true;                  // Zero Width Space
  if (cp == 0x200C) return true;                  // Zero Width Non-Joiner
  if (cp == 0x200D) return true;                  // Zero Width Joiner
  if (cp == 0x200E) return true;                  // Left-to-Right Mark
  if (cp == 0x200F) return true;                  // Right-to-Left Mark
  if (cp == 0x2060) return true;                  // Word Joiner
  if (cp == 0x00AD) return true;                  // Soft Hyphen
  if (cp == 0x034F) return true;                  // Combining Grapheme Joiner
  if (cp == 0x061C) return true;                  // Arabic Letter Mark
  if (cp >= 0x2066 && cp <= 0x2069) return true;  // Directional isolates
  if (cp >= 0x202A && cp <= 0x202E) return true;  // Directional formatting
  return false;
}

// Check if a Unicode codepoint is CJK (Chinese/Japanese/Korean)
// CJK characters should be treated as individual "words" for line breaking
bool isCjkCodepointForSplit(const uint32_t cp) {
  // CJK Unified Ideographs: U+4E00 - U+9FFF
  if (cp >= 0x4E00 && cp <= 0x9FFF) return true;
  // CJK Unified Ideographs Extension A: U+3400 - U+4DBF
  if (cp >= 0x3400 && cp <= 0x4DBF) return true;
  // CJK Unified Ideographs Extensions B-F: supplementary-plane ideographs
  // such as U+20B9F 𠮟 must remain individual vertical cells, rather than
  // joining an ASCII-style sideways run.
  if (cp >= 0x20000 && cp <= 0x2EBEF) return true;
  // CJK Punctuation: U+3000 - U+303F
  if (cp >= 0x3000 && cp <= 0x303F) return true;
  // Hiragana: U+3040 - U+309F
  if (cp >= 0x3040 && cp <= 0x309F) return true;
  // Katakana: U+30A0 - U+30FF
  if (cp >= 0x30A0 && cp <= 0x30FF) return true;
  // Katakana Phonetic Extensions: split Ainu small kana into individual
  // Japanese cells so horizontal kinsoku can keep them off line heads.
  if (cp >= 0x31F0 && cp <= 0x31FF) return true;
  // Circled digits and letters must stay individual upright cells in vertical
  // text, rather than joining the surrounding sideways text run.
  if (VerticalTextUtils::isEnclosedAlphanumeric(cp)) return true;
  // CJK Compatibility Ideographs: U+F900 - U+FAFF
  if (cp >= 0xF900 && cp <= 0xFAFF) return true;
  // Fullwidth forms: U+FF00 - U+FFEF
  if (cp >= 0xFF00 && cp <= 0xFFEF) return true;
  // Horizontal bars use dedicated vertical glyphs and must occupy one cell
  // each instead of being merged into a sideways text run.
  if (cp == 0x2014 || cp == 0x2015) return true;
  // Symbols that remain upright in Japanese vertical text. Splitting them
  // prevents a trailing symbol from being joined to an ASCII run (e.g. 1△).
  if (cp == 0x2605 || cp == 0x2606 ||  // ★ ☆
      cp == 0x25BD || cp == 0x25BC ||  // ▽ ▼
      cp == 0x25B3 || cp == 0x25B2 ||  // △ ▲
      cp == 0x2642 || cp == 0x2640 ||  // ♂ ♀
      cp == 0x266A)                    // ♪
    return true;
  return false;
}

// Get UTF-8 byte length for a lead byte
int getUtf8ByteLength(unsigned char leadByte) {
  if ((leadByte & 0x80) == 0) return 1;     // ASCII: 0xxxxxxx
  if ((leadByte & 0xE0) == 0xC0) return 2;  // 2-byte: 110xxxxx
  if ((leadByte & 0xF0) == 0xE0) return 3;  // 3-byte: 1110xxxx
  if ((leadByte & 0xF8) == 0xF0) return 4;  // 4-byte: 11110xxx
  return 1;                                 // Invalid, treat as single byte
}

// Decode UTF-8 codepoint from bytes
uint32_t decodeUtf8Codepoint(const char* s, int len) {
  if (len <= 0) return 0;
  unsigned char b0 = static_cast<unsigned char>(s[0]);

  if ((b0 & 0x80) == 0) {
    return b0;  // ASCII
  }
  if (len >= 2 && (b0 & 0xE0) == 0xC0) {
    unsigned char b1 = static_cast<unsigned char>(s[1]);
    return ((b0 & 0x1F) << 6) | (b1 & 0x3F);
  }
  if (len >= 3 && (b0 & 0xF0) == 0xE0) {
    unsigned char b1 = static_cast<unsigned char>(s[1]);
    unsigned char b2 = static_cast<unsigned char>(s[2]);
    return ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
  }
  if (len >= 4 && (b0 & 0xF8) == 0xF0) {
    unsigned char b1 = static_cast<unsigned char>(s[1]);
    unsigned char b2 = static_cast<unsigned char>(s[2]);
    unsigned char b3 = static_cast<unsigned char>(s[3]);
    return ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F);
  }
  return b0;  // Fallback
}

// given the start and end of a tag, check to see if it matches a known tag
bool matches(const char* tag_name, const char* possible_tags[], const int possible_tag_count) {
  for (int i = 0; i < possible_tag_count; i++) {
    if (strcmp(tag_name, possible_tags[i]) == 0) {
      return true;
    }
  }
  return false;
}

const char* getAttribute(const XML_Char** atts, const char* attrName) {
  if (!atts) return nullptr;
  for (int i = 0; atts[i]; i += 2) {
    if (strcmp(atts[i], attrName) == 0) return atts[i + 1];
  }
  return nullptr;
}

bool isInternalEpubLink(const char* href) {
  if (!href || href[0] == '\0') return false;
  if (strncmp(href, "http://", 7) == 0 || strncmp(href, "https://", 8) == 0) return false;
  if (strncmp(href, "mailto:", 7) == 0) return false;
  if (strncmp(href, "ftp://", 6) == 0) return false;
  if (strncmp(href, "tel:", 4) == 0) return false;
  if (strncmp(href, "javascript:", 11) == 0) return false;
  return true;
}

bool isHeaderOrBlock(const char* name) {
  return matches(name, HEADER_TAGS, NUM_HEADER_TAGS) || matches(name, BLOCK_TAGS, NUM_BLOCK_TAGS);
}

bool isTableStructuralTag(const char* name) {
  return strcmp(name, "table") == 0 || strcmp(name, "tr") == 0 || strcmp(name, "td") == 0 || strcmp(name, "th") == 0;
}

// Update effective bold/italic/underline based on block style and inline style stack
void ChapterHtmlSlimParser::updateEffectiveInlineStyle() {
  // Start with block-level styles
  effectiveBold = currentCssStyle.hasFontWeight() && currentCssStyle.fontWeight == CssFontWeight::Bold;
  effectiveItalic = currentCssStyle.hasFontStyle() && currentCssStyle.fontStyle == CssFontStyle::Italic;
  effectiveTextDecoration =
      currentCssStyle.hasTextDecoration() ? currentCssStyle.textDecoration : CssTextDecoration::None;
  effectiveInlineFontId = 0;

  // Apply inline style stack in order
  for (const auto& entry : inlineStyleStack) {
    if (entry.hasBold) {
      effectiveBold = entry.bold;
    }
    if (entry.hasItalic) {
      effectiveItalic = entry.italic;
    }
    if (entry.hasTextDecoration) {
      // CSS decorations are painted by every ancestor that specifies one.
      effectiveTextDecoration = effectiveTextDecoration | entry.textDecoration;
    }
    if (entry.hasFontId) effectiveInlineFontId = entry.fontId;
  }
}

void ChapterHtmlSlimParser::noteEmptyBlockContent() {
  for (auto& candidate : emptyBlockCandidates) candidate.hasContent = true;
  consecutiveExplicitBlankLines = 0;
}

void ChapterHtmlSlimParser::noteEmptyBlockBreak() {
  if (emptyBlockCandidates.empty()) return;
  for (size_t i = 0; i + 1 < emptyBlockCandidates.size(); ++i) {
    emptyBlockCandidates[i].hasContent = true;
  }
  emptyBlockCandidates.back().hasExplicitBreak = true;
}

bool ChapterHtmlSlimParser::addExplicitBlankLine() {
  if (!currentTextBlock ||
      (!epub->isPlainText() && consecutiveExplicitBlankLines >= MAX_CONSECUTIVE_EXPLICIT_BLANK_LINES)) return false;

  // ParsedText discards empty words. A zero-width space keeps one invisible
  // layout line in the cache while occupying no visible text width.
  currentTextBlock->addWord("\xE2\x80\x8B", EpdFontFamily::REGULAR);
  consecutiveExplicitBlankLines++;
  return true;
}

bool ChapterHtmlSlimParser::consumeEmptyBlockCandidate(const int candidateDepth) {
  if (emptyBlockCandidates.empty() || emptyBlockCandidates.back().depth != candidateDepth) return false;
  const auto candidate = emptyBlockCandidates.back();
  emptyBlockCandidates.pop_back();
  return !candidate.hasContent && !candidate.hasExplicitBreak;
}

// flush the contents of partWordBuffer to currentTextBlock
void ChapterHtmlSlimParser::flushPartWordBuffer() {
  // Determine font style from depth-based tracking and CSS effective style
  const bool isBold = boldUntilDepth < depth || effectiveBold;
  const bool isItalic = italicUntilDepth < depth || effectiveItalic;
  const bool isUnderline =
      underlineUntilDepth < depth || hasTextDecoration(effectiveTextDecoration, CssTextDecoration::Underline);
  const bool isStrikethrough = hasTextDecoration(effectiveTextDecoration, CssTextDecoration::LineThrough);
  const bool isSuperscript = superscriptUntilDepth < depth;
  const bool isSubscript = subscriptUntilDepth < depth;

  // Combine style flags using bitwise OR
  EpdFontFamily::Style fontStyle = EpdFontFamily::REGULAR;
  if (isBold) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::BOLD);
  }
  if (isItalic) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::ITALIC);
  }
  if (isUnderline) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::UNDERLINE);
  }
  if (isStrikethrough) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::STRIKETHROUGH);
  }
  // For malformed nested markup such as <sup><sub>, retain the outer script.
  if (isSuperscript) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::SUPERSCRIPT);
  } else if (isSubscript) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::SUBSCRIPT);
  }

  const bool hasBufferedWord = partWordBufferIndex > 0;
  // flush the buffer
  ensureTextBlockCapacityForWord();
  if (lowMemoryAbortRequested) return;
  const size_t emphasisStart = currentTextBlock->size();
  partWordBuffer[partWordBufferIndex] = '\0';
  // A single script digit following a short ASCII base becomes one horizontal
  // formula cell in vertical writing (x², H₂O). If the no-allocation append
  // is unavailable, use the normal script rendering path below.
  if (verticalMode && hasBufferedWord && (isSuperscript || isSubscript) && partWordBufferIndex == 1 &&
      currentTextBlock->appendVerticalFormulaDigit(partWordBuffer[0], isSuperscript)) {
    partWordBufferIndex = 0;
    nextWordContinues = false;
    pendingHorizontalSpace = false;
    verticalFormulaContinuation = true;
    return;
  }
  if (verticalMode && verticalFormulaContinuation && hasBufferedWord && !isSuperscript && !isSubscript &&
      currentTextBlock->appendVerticalFormulaText(partWordBuffer)) {
    partWordBufferIndex = 0;
    nextWordContinues = false;
    pendingHorizontalSpace = false;
    verticalFormulaContinuation = false;
    return;
  }
  verticalFormulaContinuation = false;
  if (verticalMode) {
    // Classify short numbers and paired !/? consistently with rendering.
    const auto tateChuYokoKind = VerticalTextUtils::classifyTateChuYoko(partWordBuffer, tateChuYokoMaxDigits);
    auto vb = VerticalTextUtils::VerticalBehavior::Sideways;  // default for Latin text
    if (tateChuYokoKind != VerticalTextUtils::TateChuYokoKind::None) {
      vb = VerticalTextUtils::VerticalBehavior::TateChuYoko;
    }
    currentTextBlock->addWord(partWordBuffer, fontStyle, vb, false, nextWordContinues, pendingHorizontalSpace,
                              effectiveInlineFontId);
  } else {
    currentTextBlock->addWord(partWordBuffer, fontStyle, false, nextWordContinues, pendingHorizontalSpace,
                              effectiveInlineFontId);
  }
  currentTextBlock->setEmphasisFrom(emphasisStart, activeEmphasis());
  if (hasBufferedWord) noteEmptyBlockContent();
  partWordBufferIndex = 0;
  nextWordContinues = false;
  pendingHorizontalSpace = false;
}

void ChapterHtmlSlimParser::appendPreSpaces(const uint8_t count) {
  for (uint8_t i = 0; i < count; ++i) {
    partWordBuffer[0] = ' ';
    partWordBuffer[1] = '\0';
    partWordBufferIndex = 1;
    // Each source space is an attached token. This retains leading and
    // repeated spaces without adding normal paragraph gaps.
    flushPartWordBuffer();
    nextWordContinues = true;
  }
}

void ChapterHtmlSlimParser::endPreLine() {
  if (partWordBufferIndex > 0) flushPartWordBuffer();
  if (!currentTextBlock) return;

  // A blank source line must still produce one layout line.
  if (currentTextBlock->isEmpty()) currentTextBlock->addWord("\xE2\x80\x8B", EpdFontFamily::REGULAR);
  const BlockStyle preBlockStyle = currentTextBlock->getBlockStyle();
  suppressParagraphSpacingOnce = true;
  startNewTextBlock(preBlockStyle);
  nextWordContinues = false;
  pendingHorizontalSpace = false;
  pendingVerticalWhitespace = false;
}

void ChapterHtmlSlimParser::flushPendingVerticalWhitespace() {
  if (!pendingVerticalWhitespace) return;
  pendingVerticalWhitespace = false;

  // A leading run has no preceding inline content, so CSS whitespace
  // collapsing leaves it invisible. The same is true for a trailing run,
  // because this helper is only called when another word follows.
  if (!verticalMode || !currentTextBlock || currentTextBlock->isEmpty()) return;

  partWordBuffer[0] = ' ';
  partWordBuffer[1] = '\0';
  partWordBufferIndex = 1;
  flushPartWordBuffer();
}

void ChapterHtmlSlimParser::flushTextBlockForMemory() {
  if (lowMemoryAbortRequested) return;
  if (!currentTextBlock || currentTextBlock->isEmpty()) return;
  if (!canFlushTextBlockForMemory()) return;

  LOG_DBG("EHP", "Text block approaching word capacity, splitting into multiple pages");
  if (verticalMode) {
    // Preserve the trailing partial column so the next input chunk continues it.
    currentTextBlock->layoutVerticalColumns(
        renderer, fontId, viewportHeight,
        [this](std::unique_ptr<TextBlock> textBlock) { return addLineToPage(std::move(textBlock)); }, false);
  } else {
    const int horizontalInset = currentTextBlock->getBlockStyle().totalHorizontalInset();
    const uint16_t effectiveWidth =
        (horizontalInset < viewportWidth) ? static_cast<uint16_t>(viewportWidth - horizontalInset) : viewportWidth;
    currentTextBlock->layoutAndExtractLines(
        renderer, fontId, effectiveWidth,
        [this](std::unique_ptr<TextBlock> textBlock) { return addLineToPage(std::move(textBlock)); }, false);
  }
  if (currentTextBlock->layoutFailed()) lowMemoryAbortRequested = true;
}

bool ChapterHtmlSlimParser::canFlushTextBlockForMemory() {
  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t maxAlloc = ESP.getMaxAllocHeap();
  if (freeHeap >= MIN_FREE_HEAP_FOR_BLOCK_FLUSH && maxAlloc >= MIN_MAX_ALLOC_FOR_BLOCK_FLUSH) return true;

  // A long section can fill the rebuildable SD-font advance tables before its
  // buffered text is ready to split. Reclaim those tables and retry the
  // admission check; layout below rebuilds only the metrics needed by the
  // current block. Persistent font metadata and vertical glyphs remain loaded.
  if (renderer.isSdCardFont(fontId)) {
    if (auto* fontCache = renderer.getFontCacheManager()) {
      fontCache->releaseSdFontCaches();
      freeHeap = ESP.getFreeHeap();
      maxAlloc = ESP.getMaxAllocHeap();
      if (freeHeap >= MIN_FREE_HEAP_FOR_BLOCK_FLUSH && maxAlloc >= MIN_MAX_ALLOC_FOR_BLOCK_FLUSH) {
        LOG_INF("EHP", "Recovered heap for text block flush (free=%u, maxAlloc=%u)", freeHeap, maxAlloc);
        return true;
      }
    }
  }

  LOG_ERR("EHP", "Insufficient heap for text block flush (free=%u, maxAlloc=%u), stopping chapter gracefully", freeHeap,
          maxAlloc);
  lowMemoryAbortRequested = true;
  return false;
}

void ChapterHtmlSlimParser::ensureTextBlockCapacityForWord() {
  // A ruby base must remain intact until its <rt> has been applied. The ruby
  // start tag flushes preceding prose before inRuby becomes true.
  if (!inRuby && currentTextBlock && currentTextBlock->size() >= TEXT_BLOCK_SAFE_WORD_LIMIT) {
    flushTextBlockForMemory();
  }
}

// start a new text block if needed
void ChapterHtmlSlimParser::startNewTextBlock(const BlockStyle& blockStyle) {
  if (lowMemoryAbortRequested) return;
  nextWordContinues = false;  // New block = new paragraph, no continuation
  pendingHorizontalSpace = false;
  pendingVerticalWhitespace = false;
  if (currentTextBlock) {
    // already have a text block running and it is empty - just reuse it
    if (currentTextBlock->isEmpty()) {
      // An explicit empty paragraph is laid out as an invisible word. Once it
      // has been consumed, its ParsedText is empty again but its first-line
      // state belongs to that paragraph, not to the following one.
      if (currentTextBlock->hasConsumedFirstLine()) {
        currentTextBlock.reset(new ParsedText(hyphenationEnabled, blockStyle, firstLineIndent, tateChuYokoMaxDigits));
        wordsExtractedInBlock = 0;
        if (!pendingAnchorId.empty()) {
          anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
          pendingAnchorId.clear();
        }
        return;
      }
      // Merge with existing block style to accumulate CSS styling from parent block elements.
      // This handles cases like <div style="margin-bottom:2em"><h1>text</h1></div> where the
      // div's margin should be preserved, even though it has no direct text content.
      currentTextBlock->setBlockStyle(currentTextBlock->getBlockStyle().getCombinedBlockStyle(blockStyle));

      if (!pendingAnchorId.empty()) {
        anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
        pendingAnchorId.clear();
      }
      return;
    }

    makePages();
    if (lowMemoryAbortRequested) return;
  }
  // Record deferred anchor after previous block is flushed
  if (!pendingAnchorId.empty()) {
    anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
    pendingAnchorId.clear();
  }
  currentTextBlock.reset(new ParsedText(hyphenationEnabled, blockStyle, firstLineIndent, tateChuYokoMaxDigits));
  wordsExtractedInBlock = 0;
}

void XMLCALL ChapterHtmlSlimParser::startElement(void* userData, const XML_Char* name, const XML_Char** atts) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (singlepagecache::isMediaElement(name)) self->encounteredMedia = true;
  if (self->lowMemoryAbortRequested) return;

  // Middle of skip
  if (self->skipUntilDepth < self->depth) {
    self->depth += 1;
    return;
  }

  // Metadata and executable/style content must never enter the book text.
  // Include style/script/title separately so malformed EPUBs with these tags
  // outside <head> are still handled safely.
  if (matches(name, SKIP_TAGS, NUM_SKIP_TAGS)) {
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  // Extract class, style, id, and hidden attributes.
  std::string classAttr;
  std::string styleAttr;
  std::string widthAttr;
  std::string heightAttr;
  bool hasHiddenAttr = false;
  if (atts != nullptr) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "class") == 0) {
        classAttr = atts[i + 1];
      } else if (strcmp(atts[i], "style") == 0) {
        styleAttr = atts[i + 1];
      } else if (strcmp(atts[i], "width") == 0) {
        widthAttr = atts[i + 1];
      } else if (strcmp(atts[i], "height") == 0) {
        heightAttr = atts[i + 1];
      } else if (strcmp(atts[i], "id") == 0) {
        // Defer recording until startNewTextBlock, after previous block is flushed to pages
        self->pendingAnchorId = atts[i + 1];
      } else if (strcmp(atts[i], "hidden") == 0) {
        hasHiddenAttr = true;
      }
    }
  }

  auto centeredBlockStyle = BlockStyle();
  centeredBlockStyle.textAlignDefined = true;
  centeredBlockStyle.alignment = CssTextAlign::Center;

  // Compute CSS style for this element early so display:none can short-circuit
  // before tag-specific branches emit any content or metadata.
  CssStyle cssStyle;
  if (self->cssParser) {
    cssStyle = self->cssParser->resolveStyle(name, classAttr);
  }
  // An EPUB can legitimately have no external stylesheet. Its inline style
  // attributes still apply whenever book styles are enabled; previously they
  // were accidentally skipped along with external rules when cssParser was
  // null, which dropped text-emphasis from otherwise plain vertical EPUBs.
  if (self->bookStyle != 0 && !styleAttr.empty()) {
    CssStyle inlineStyle = CssParser::parseInlineStyle(styleAttr);
    cssStyle.applyOver(inlineStyle);
  }
  // The HTML hidden attribute overrides author CSS and reader style settings.
  if (hasHiddenAttr) {
    cssStyle.display = CssDisplay::None;
    cssStyle.defined.display = 1;
  }
  if (self->bookStyle == 2 && !matches(name, HEADER_TAGS, NUM_HEADER_TAGS)) {
    retainBalancedParagraphStyle(cssStyle);
  }

  // Keep list state even for a hidden list.  Its matching end tag is still
  // delivered after the skipped subtree; without this, it could pop the
  // surrounding visible list's numbering context.
  if (strcmp(name, "ol") == 0 || strcmp(name, "ul") == 0) {
    const bool ordered = strcmp(name, "ol") == 0;
    uint16_t start = 1;
    if (ordered && atts != nullptr) {
      for (int i = 0; atts[i]; i += 2) {
        if (strcmp(atts[i], "start") == 0) {
          const long parsed = strtol(atts[i + 1], nullptr, 10);
          if (parsed > 0 && parsed <= 9999) start = static_cast<uint16_t>(parsed);
          break;
        }
      }
    }
    if (self->listDepth < MAX_LIST_NESTING) self->listStack[self->listDepth] = {ordered, start};
    ++self->listDepth;
  }

  // Skip elements with display:none before all fast paths (tables, links, etc.).
  if (cssStyle.hasDisplay() && cssStyle.display == CssDisplay::None) {
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  // Only block boundaries can force a page break. Inline spans do not split
  // their containing paragraph, and repeated breaks must not emit blank pages.
  if (self->epub->isPlainText() && strcmp(name, "div") == 0) {
    // TxtToHtml emits div only for an explicit form feed. Honor it even when
    // EPUB styles are disabled, and skip the empty marker's block spacing.
    self->forcePageBreak();
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }
  const bool pageBreakBlock = isHeaderOrBlock(name) && strcmp(name, "br") != 0;
  if (self->bookStyle != 0 && self->tableDepth == 0 && pageBreakBlock) {
    if (cssStyle.pageBreakBefore) self->forcePageBreak();
    if (self->lowMemoryAbortRequested) return;
    if (cssStyle.pageBreakAfter) self->pageBreakAfterDepths.push_back(self->depth);
  }

  if (strcmp(name, "svg") == 0) {
    // SVG attributes are presentation attributes: CSS and style="" override
    // them. Preserve their image-dimension subset for a nested raster <image>.
    CssStyle wrapperStyle = parseImageDimensionAttributes(widthAttr, heightAttr);
    if (self->bookStyle == 1) wrapperStyle.applyOver(cssStyle);
    self->svgImageWrappers.push_back({self->depth, std::move(wrapperStyle)});
  }

  // Emphasis inherits across block and inline elements, independently of ruby.
  if (cssStyle.emphasisDefined && self->tableDepth == 0 && strcmp(name, "table") != 0) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      if (!isHeaderOrBlock(name)) self->nextWordContinues = true;
    }
    self->emphasisStack.push_back({self->depth, cssStyle.emphasis});
  }

  // Special handling for tables: buffer cell data for grid rendering.
  if (strcmp(name, "table") == 0) {
    self->noteEmptyBlockContent();
    if (self->tableDepth > 0) {
      self->tableDepth += 1;
      self->depth += 1;
      return;
    }

    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
      if (self->lowMemoryAbortRequested) return;
    }
    self->tableDepth += 1;
    self->tableRowIndex = 0;
    self->tableColIndex = 0;
    self->tableBuffer.clear();
    self->depth += 1;
    return;
  }

  if (self->tableDepth == 1 && strcmp(name, "tr") == 0) {
    self->tableRowIndex += 1;
    self->tableColIndex = 0;
    self->tableBuffer.emplace_back();
    self->depth += 1;
    return;
  }

  if (self->tableDepth == 1 && (strcmp(name, "td") == 0 || strcmp(name, "th") == 0)) {
    self->tableColIndex += 1;
    self->tableCellTextBuffer.clear();
    self->tableCellIsHeader = (strcmp(name, "th") == 0);
    self->depth += 1;
    return;
  }

  if (matches(name, IMAGE_TAGS, NUM_IMAGE_TAGS)) {
    self->noteEmptyBlockContent();
    std::string src;
    std::string svgHref;
    std::string alt;
    if (atts != nullptr) {
      for (int i = 0; atts[i]; i += 2) {
        if (strcmp(atts[i], "src") == 0) {
          src = atts[i + 1];
        } else if (strcmp(atts[i], "href") == 0 || strcmp(atts[i], "xlink:href") == 0) {
          // SVG 1.1 uses xlink:href and SVG 2 uses href.  Prefer a real
          // HTML src attribute if a malformed document supplies both.
          svgHref = atts[i + 1];
        } else if (strcmp(atts[i], "alt") == 0) {
          alt = atts[i + 1];
        }
      }
      if (src.empty()) src = svgHref;

      // imageRendering: 0=display, 1=placeholder (alt text only), 2=suppress entirely
      if (self->imageRendering == 2) {
        self->skipUntilDepth = self->depth;
        self->depth += 1;
        return;
      }

      // Skip image if CSS display:none
      if (self->cssParser && self->bookStyle == 1) {
        CssStyle imgDisplayStyle = self->cssParser->resolveStyle("img", classAttr);
        if (!styleAttr.empty()) {
          imgDisplayStyle.applyOver(CssParser::parseInlineStyle(styleAttr));
        }
        if (imgDisplayStyle.hasDisplay() && imgDisplayStyle.display == CssDisplay::None) {
          self->skipUntilDepth = self->depth;
          self->depth += 1;
          return;
        }
      }

      if (!src.empty() && self->imageRendering != 1) {
        LOG_DBG("EHP", "Found image: src=%s", src.c_str());

        {
          // Resolve the image path relative to the HTML file
          std::string resolvedPath = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(self->contentBase + src));

          // If format is not directly supported (e.g. SVG), try same-name fallback
          // with supported extensions (.png, .jpg, .jpeg)
          if (!ImageDecoderFactory::isFormatSupported(resolvedPath)) {
            const size_t dotPos = resolvedPath.rfind('.');
            if (dotPos != std::string::npos) {
              const std::string baseName = resolvedPath.substr(0, dotPos);
              static const char* fallbackExts[] = {".png", ".jpg", ".jpeg"};
              for (const auto* ext : fallbackExts) {
                const std::string candidate = baseName + ext;
                size_t candidateSize = 0;
                if (self->epub->getItemSize(candidate, &candidateSize) && candidateSize > 0) {
                  LOG_DBG("EHP", "Using fallback image: %s -> %s", resolvedPath.c_str(), candidate.c_str());
                  resolvedPath = candidate;
                  break;
                }
              }
            }
          }

          if (ImageDecoderFactory::isFormatSupported(resolvedPath)) {
            // Create a unique filename for the cached image
            std::string ext;
            size_t extPos = resolvedPath.rfind('.');
            if (extPos != std::string::npos) {
              ext = resolvedPath.substr(extPos);
            }
            std::string cachedImagePath = self->imageBasePath + std::to_string(self->imageCounter++) + ext;

            // Extract image to cache file
            FsFile cachedImageFile;
            bool extractSuccess = false;
            CancellableImageOutput imageOutput(cachedImageFile, self->cancelFn);
            if (Storage.openFileForWrite("EHP", cachedImagePath, cachedImageFile)) {
              // Images are extracted lazily. A larger transfer buffer cuts SD
              // read/write calls for image-heavy EPUBs without retaining it.
              {
#ifdef IDLE_CHAPTER_STAGE_DIAGNOSTICS
                ChapterStageProbe stageProbe("image-extract");
                LOG_INF("NCP", "image source=%s", resolvedPath.c_str());
#endif
                extractSuccess = self->epub->readItemContentsToStream(resolvedPath, imageOutput, 8192);
                cachedImageFile.flush();
                cachedImageFile.close();
              }
            }

            // Never turn an input cancellation into a persistent image placeholder.
            // The file is closed above before removal, including a last-chunk cancel.
            if (imageOutput.isCancelled()) {
              Storage.remove(cachedImagePath.c_str());
              self->lowMemoryAbortRequested = true;
              LOG_INF("EHP", "Image extraction cancelled");
              return;
            }

            if (extractSuccess) {
              // Avoid stalling every image on normal SD cards. Slow cards may
              // still need a short sync window, so retry dimensions on demand.
              ImageDimensions dims = {0, 0};
              ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(cachedImagePath);
              bool gotDimensions = false;
              for (int attempt = 0; attempt < 3 && !gotDimensions; attempt++) {
                if (attempt > 0) {
                  delay(50);
                }
#ifdef IDLE_CHAPTER_STAGE_DIAGNOSTICS
                ChapterStageProbe stageProbe("image-dimensions");
#endif
                gotDimensions = decoder && decoder->getDimensions(cachedImagePath, dims);
              }
              if (gotDimensions) {
                LOG_DBG("EHP", "Image dimensions: %dx%d", dims.width, dims.height);

                int displayWidth = 0;
                int displayHeight = 0;
                const float emSize = static_cast<float>(self->renderer.getFontAscenderSize(self->fontId));
                // cssStyle was resolved using the actual element name. This
                // keeps `image { ... }` and `image.class { ... }` rules for
                // SVG wrappers distinct from ordinary `img` rules.
                CssStyle imgStyle = parseImageDimensionAttributes(widthAttr, heightAttr);
                if (self->bookStyle == 1) imgStyle.applyOver(cssStyle);
                const CssStyle* svgWrapperStyle = strcmp(name, "image") == 0 && !self->svgImageWrappers.empty()
                                                      ? &self->svgImageWrappers.back().style
                                                      : nullptr;
                const bool hasCssHeight = imgStyle.hasImageHeight();
                const bool hasCssWidth = imgStyle.hasImageWidth();
                const bool hasCssMaxHeight = imgStyle.hasImageMaxHeight();
                const bool hasCssMaxWidth = imgStyle.hasImageMaxWidth();
                const bool hasSvgHeight = svgWrapperStyle && svgWrapperStyle->hasImageHeight();
                const bool hasSvgWidth = svgWrapperStyle && svgWrapperStyle->hasImageWidth();
                const bool hasSvgMaxHeight = svgWrapperStyle && svgWrapperStyle->hasImageMaxHeight();
                const bool hasSvgMaxWidth = svgWrapperStyle && svgWrapperStyle->hasImageMaxWidth();
                const bool hasCssImageConstraint = hasCssHeight || hasCssWidth || hasCssMaxHeight || hasCssMaxWidth ||
                                                   hasSvgHeight || hasSvgWidth || hasSvgMaxHeight || hasSvgMaxWidth;

                // Compute effective container width for percentage-based image sizes.
                // If the image is inside a block with horizontal margins/padding (e.g.
                // <div style="margin: 1em 40%">), percentage widths like width:100%
                // should resolve against the container width, not the full viewport.
                int containerWidth = self->viewportWidth;
                if (self->currentTextBlock) {
                  const int inset = self->currentTextBlock->getBlockStyle().totalHorizontalInset();
                  if (inset > 0 && inset < self->viewportWidth) {
                    containerWidth = self->viewportWidth - inset;
                  }
                }

                // The decoder scales with one factor, so resolve every explicit
                // dimension to an upper bound and keep the original aspect ratio.
                // width/height retain the reader's established fit-within behavior;
                // max-width/max-height add further bounds and never enlarge a
                // naturally smaller image on their own.
                int maxWidth = containerWidth;
                int maxHeight = self->viewportHeight;
                auto applyWidthBound = [&](const CssLength& length) {
                  int bound = static_cast<int>(length.toPixels(emSize, static_cast<float>(containerWidth)) + 0.5f);
                  if (bound < 1) bound = 1;
                  if (bound < maxWidth) maxWidth = bound;
                };
                auto applyHeightBound = [&](const CssLength& length) {
                  int bound =
                      static_cast<int>(length.toPixels(emSize, static_cast<float>(self->viewportHeight)) + 0.5f);
                  if (bound < 1) bound = 1;
                  if (bound < maxHeight) maxHeight = bound;
                };
                const auto applyImageBounds = [&](const CssStyle& style) {
                  if (style.hasImageWidth()) applyWidthBound(style.imageWidth);
                  if (style.hasImageHeight()) applyHeightBound(style.imageHeight);
                  if (style.hasImageMaxWidth()) applyWidthBound(style.imageMaxWidth);
                  if (style.hasImageMaxHeight()) applyHeightBound(style.imageMaxHeight);
                };
                applyImageBounds(imgStyle);
                if (svgWrapperStyle) applyImageBounds(*svgWrapperStyle);

                const float scaleX = static_cast<float>(maxWidth) / dims.width;
                const float scaleY = static_cast<float>(maxHeight) / dims.height;
                float scale = (scaleX < scaleY) ? scaleX : scaleY;
                if (!hasCssHeight && !hasCssWidth && !hasSvgHeight && !hasSvgWidth && scale > 1.0f) scale = 1.0f;

                displayWidth = static_cast<int>(dims.width * scale + 0.5f);
                displayHeight = static_cast<int>(dims.height * scale + 0.5f);
                if (displayWidth < 1) displayWidth = 1;
                if (displayHeight < 1) displayHeight = 1;
                LOG_DBG("EHP", "Display size from CSS bounds: %dx%d (max %dx%d)", displayWidth, displayHeight, maxWidth,
                        maxHeight);

                // Flush any pending text block so it appears before the image
                if (self->partWordBufferIndex > 0) {
                  self->flushPartWordBuffer();
                }

                // インライン画像（文字の代替）判定: CSS指定の表示サイズが文字セル1つ分以内なら、
                // ブロック図版（専用ページ化）ではなく本文中の文字（Word）として扱う。
                // bookStyle 1(書籍優先)で有効。imgStyle が解決されるのは bookStyle==1 のときのみ。
                if (self->bookStyle == 1 && self->currentTextBlock && hasCssImageConstraint &&
                    !hasClassToken(classAttr, "fit")) {
                  // 縦書きの比較基準は「文字セル1つ分（フォントサイズ=emSize）」を使う。
                  // 実グリフ幅(一)基準はフォントファミリ依存（サンセリフはグリフが狭い）で、
                  // CSS 1em相当の画像が溢れてブロック図版化してしまうため、フォント非依存に揃える。
                  const bool fitsInline = self->verticalMode
                                              ? (displayWidth <= static_cast<int>(emSize))
                                              : (displayHeight <= self->renderer.getLineHeight(self->fontId));
                  if (fitsInline) {
                    self->currentTextBlock->addImage(cachedImagePath, displayWidth, displayHeight);
                    self->depth += 1;
                    return;
                  }
                }

                if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
                  const BlockStyle parentBlockStyle = self->currentTextBlock->getBlockStyle();
                  self->startNewTextBlock(parentBlockStyle);
                }

                // Japanese EPUB authoring profiles commonly use class="fit" for a
                // full-page illustration. Isolate it in horizontal mode as well so
                // following text cannot occupy the image region.
                const bool pageFitImage = hasClassToken(classAttr, "fit");

                const auto startEmptyImagePage = [&]() -> bool {
                  self->currentPage.reset(new (std::nothrow) Page());
                  if (!self->currentPage) {
                    LOG_ERR("EHP", "Failed to create image page");
                    self->lowMemoryAbortRequested = true;
                    return false;
                  }
                  self->currentPageNextY = 0;
                  const int columnWidth =
                      std::max(1, static_cast<int>(self->renderer.getLineHeight(self->fontId) * self->lineCompression));
                  self->currentPageNextX = self->viewportWidth - columnWidth;
                  return true;
                };

                int xPos = 0;
                int imageY = 0;
                if (self->verticalMode) {
                  // A vertical block image occupies a horizontal band between
                  // the columns before it (on the right) and after it (on the
                  // left). Its y position is always centered in the page.
                  if (!self->currentPage && !startEmptyImagePage()) return;
                  bool pageHasContent = !self->currentPage->elements.empty();
                  const int columnWidth =
                      std::max(1, static_cast<int>(self->renderer.getLineHeight(self->fontId) * self->lineCompression));
                  const int columnSpacing = columnWidth / 4;

                  if (pageFitImage && pageHasContent) {
                    self->completeCurrentPage();
                    if (!startEmptyImagePage()) return;
                    pageHasContent = false;
                  }

                  if (pageFitImage) {
                    xPos = (self->viewportWidth - displayWidth) / 2;
                  } else {
                    // currentPageNextX is the left edge of the next body
                    // column. Its right edge keeps exactly the ordinary gutter
                    // from the last column already on the page. Reserve the
                    // image band there; a fresh page starts at the physical
                    // right edge.
                    int imageRight = pageHasContent ? self->currentPageNextX + columnWidth : self->viewportWidth;
                    xPos = imageRight - displayWidth;
                    if (xPos < 0 && pageHasContent) {
                      self->completeCurrentPage();
                      if (!startEmptyImagePage()) return;
                      imageRight = self->viewportWidth;
                      xPos = imageRight - displayWidth;
                    }
                    // Image dimensions are already clamped to the viewport.
                    // Leave one column and its gutter for the following text.
                    // Keep the normal (or ruby-aware) column gutter plus a small
                    // visual gap before the body column (and its right-side ruby) starts.
                    const int imageColumnGutter =
                        TextBlock::rubyFontId != 0
                            ? std::max(columnSpacing,
                                       TextBlock::getVerticalRubyRightOverflow(self->renderer, self->fontId,
                                                                               columnWidth))
                            : columnSpacing;
                    self->currentPageNextX = xPos - imageColumnGutter - columnWidth - 2;
                  }
                  imageY = std::max(0, (self->viewportHeight - displayHeight) / 2);
                } else {
                  // Horizontal images retain the existing top-to-bottom flow.
                  if (self->currentPage && !self->currentPage->elements.empty() &&
                      (pageFitImage || self->currentPageNextY + displayHeight > self->viewportHeight)) {
                    self->completeCurrentPage();
                    if (!startEmptyImagePage()) return;
                  } else if (!self->currentPage && !startEmptyImagePage()) {
                    return;
                  }
                  xPos = (self->viewportWidth - displayWidth) / 2;
                  imageY =
                      pageFitImage ? std::max(0, (self->viewportHeight - displayHeight) / 2) : self->currentPageNextY;
                }

                // Create ImageBlock and add to page
                auto imageBlock = std::unique_ptr<ImageBlock>(
                    new (std::nothrow) ImageBlock(cachedImagePath, displayWidth, displayHeight));
                if (!imageBlock) {
                  LOG_ERR("EHP", "Failed to create ImageBlock");
                  self->lowMemoryAbortRequested = true;
                  return;
                }
                auto pageImage =
                    std::unique_ptr<PageImage>(new (std::nothrow) PageImage(std::move(imageBlock), xPos, imageY));
                if (!pageImage) {
                  LOG_ERR("EHP", "Failed to create PageImage");
                  self->lowMemoryAbortRequested = true;
                  return;
                }
                self->currentPage->elements.push_back(std::move(pageImage));

                if (pageFitImage) {
                  // Full-page illustrations remain isolated in both writing modes.
                  self->completeCurrentPage();
                  if (!startEmptyImagePage()) return;
                } else {
                  if (!self->verticalMode) self->currentPageNextY += displayHeight;
                }

                self->depth += 1;
                return;
              } else {
                LOG_ERR("EHP", "Failed to get image dimensions");
                Storage.remove(cachedImagePath.c_str());
              }
            } else {
              if (Storage.exists(cachedImagePath.c_str())) {
                if (Storage.remove(cachedImagePath.c_str())) {
                  LOG_DBG("EHP", "Removed failed image extraction: %s", cachedImagePath.c_str());
                } else {
                  LOG_ERR("EHP", "Failed to remove failed image extraction: %s", cachedImagePath.c_str());
                }
              }
              LOG_ERR("EHP", "Failed to extract image: %s", resolvedPath.c_str());
            }
          }  // isFormatSupported
        }
      }

      // Fallback to alt text or placeholder if image processing fails
      {
        std::string placeholder = alt.empty() ? "[Image]" : "[Image: " + alt + "]";
        self->startNewTextBlock(centeredBlockStyle);
        self->italicUntilDepth = std::min(self->italicUntilDepth, self->depth);
        self->depth += 1;
        self->characterData(userData, placeholder.c_str(), placeholder.length());
        // Skip any child content (skip until parent as we pre-advanced depth above)
        self->skipUntilDepth = self->depth - 1;
        return;
      }
    }
  }

  // Ruby tag handling
  if (strcmp(name, "ruby") == 0) {
    self->flushPartWordBuffer();
    // Ruby has a dedicated parsing path, so it does not reach the generic
    // inline-element branch below. Keep semantic CSS emphasis active while
    // the base text is emitted as individual words.
    if (cssStyle.hasFontWeight() || cssStyle.hasFontStyle() || cssStyle.hasTextDecoration()) {
      StyleStackEntry entry;
      entry.depth = self->depth;
      if (cssStyle.hasFontWeight()) {
        entry.hasBold = true;
        entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
      }
      if (cssStyle.hasFontStyle()) {
        entry.hasItalic = true;
        entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
      }
      if (cssStyle.hasTextDecoration()) {
        entry.hasTextDecoration = true;
        entry.textDecoration = cssStyle.textDecoration;
      }
      entry.rubyTagStyle = true;
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();
    }
    self->ensureTextBlockCapacityForWord();
    if (self->lowMemoryAbortRequested) return;
    self->inRuby = true;
    self->rubyStartWordIndex = self->currentTextBlock ? static_cast<int>(self->currentTextBlock->size()) : 0;
    self->rubySegmentStartWordIndex = self->rubyStartWordIndex;
    self->inRubyBaseTag = false;
    self->rubyBaseTagStartWordIndex = -1;
    self->rubyTextBuffer.clear();
    self->rubyBaseSpans.clear();
    self->rubyRtTexts.clear();
    self->collectingRubyText = false;
    self->depth += 1;
    return;
  }

  if (strcmp(name, "rb") == 0) {
    // <rb> is ruby base text. Treat it as normal text inside <ruby>.
    self->flushPartWordBuffer();
    if (self->inRuby && self->currentTextBlock) {
      const int currentWordCount = static_cast<int>(self->currentTextBlock->size());
      if (self->rubySegmentStartWordIndex >= 0 && currentWordCount > self->rubySegmentStartWordIndex) {
        self->rubyBaseSpans.push_back({self->rubySegmentStartWordIndex, currentWordCount});
        self->rubySegmentStartWordIndex = currentWordCount;
      }
      self->inRubyBaseTag = true;
      self->rubyBaseTagStartWordIndex = currentWordCount;
    }
    // Like <ruby>, <rb> bypasses generic inline style handling. This lets an
    // EPUB style either the complete ruby base or one part of a multi-rb base.
    if (cssStyle.hasFontWeight() || cssStyle.hasFontStyle() || cssStyle.hasTextDecoration()) {
      StyleStackEntry entry;
      entry.depth = self->depth;
      if (cssStyle.hasFontWeight()) {
        entry.hasBold = true;
        entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
      }
      if (cssStyle.hasFontStyle()) {
        entry.hasItalic = true;
        entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
      }
      if (cssStyle.hasTextDecoration()) {
        entry.hasTextDecoration = true;
        entry.textDecoration = cssStyle.textDecoration;
      }
      entry.rubyBaseTagStyle = true;
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();
    }
    self->depth += 1;
    return;
  }

  if (strcmp(name, "rt") == 0) {
    // <rt> is ruby annotation text.
    self->flushPartWordBuffer();
    if (self->inRuby && self->currentTextBlock) {
      const int currentWordCount = static_cast<int>(self->currentTextBlock->size());
      if (self->rubySegmentStartWordIndex >= 0 && currentWordCount > self->rubySegmentStartWordIndex) {
        self->rubyBaseSpans.push_back({self->rubySegmentStartWordIndex, currentWordCount});
        self->rubySegmentStartWordIndex = currentWordCount;
      }
    }
    self->rubyTextBuffer.clear();
    self->collectingRubyText = true;
    self->depth += 1;
    return;
  }

  if (strcmp(name, "rp") == 0) {
    // <rp> is fallback punctuation such as （ ）.
    // Ignore its contents.
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  // Skip blocks with role="doc-pagebreak" and epub:type="pagebreak"
  if (atts != nullptr) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "role") == 0 && strcmp(atts[i + 1], "doc-pagebreak") == 0 ||
          strcmp(atts[i], "epub:type") == 0 && strcmp(atts[i + 1], "pagebreak") == 0) {
        self->skipUntilDepth = self->depth;
        self->depth += 1;
        return;
      }
    }
  }

  // Detect internal <a href="..."> links (footnotes, cross-references)
  // Note: <aside epub:type="footnote"> elements are rendered as normal content
  // without special handling. Links pointing to them are collected as footnotes.
  if (strcmp(name, "a") == 0) {
    const char* href = getAttribute(atts, "href");

    bool isInternalLink = isInternalEpubLink(href);

    // Special case: javascript:void(0) links with data attributes
    // Example: <a href="javascript:void(0)"
    // data-xyz="{&quot;name&quot;:&quot;OPS/ch2.xhtml&quot;,&quot;frag&quot;:&quot;id46&quot;}">
    if (href && strncmp(href, "javascript:", 11) == 0) {
      isInternalLink = false;
      // TODO: Parse data-* attributes to extract actual href
    }

    if (isInternalLink) {
      // Flush buffer before style change
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
      self->insideFootnoteLink = true;
      self->footnoteLinkDepth = self->depth;
      strncpy(self->currentFootnoteLinkHref, href, sizeof(self->currentFootnoteLinkHref) - 1);
      self->currentFootnoteLinkHref[sizeof(self->currentFootnoteLinkHref) - 1] = '\0';
      self->currentFootnoteLinkText[0] = '\0';
      self->currentFootnoteLinkTextLen = 0;

      // Apply underline style to visually indicate the link
      self->underlineUntilDepth = std::min(self->underlineUntilDepth, self->depth);
      StyleStackEntry entry;
      entry.depth = self->depth;
      entry.hasTextDecoration = true;
      entry.textDecoration = CssTextDecoration::Underline;
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();

      // Skip CSS resolution — we already handled styling for this <a> tag
      self->depth += 1;
      return;
    }
  }

  const float emSize = static_cast<float>(self->renderer.getFontAscenderSize(self->fontId));
  // Balanced and Book Priority use an EPUB text-align when it is present.
  // CrossPoint Priority always keeps the reader's configured alignment.
  const bool preferCssAlignment = self->bookStyle != 0;
  const auto userAlignmentBlockStyle = BlockStyle::fromCssStyle(
      cssStyle, emSize, static_cast<CssTextAlign>(self->paragraphAlignment), preferCssAlignment, self->viewportWidth);

  auto bodyBlockStyle = userAlignmentBlockStyle;
  if (self->bookStyle == 1 && cssStyle.hasFontSize()) {
    const float targetEmSize =
        emSize * std::clamp(cssFontScale(cssStyle.fontSize, emSize), MIN_CSS_FONT_SCALE, MAX_CSS_FONT_SCALE);
    int closestFontId = self->fontId;
    float closestDistance =
        std::abs(static_cast<float>(self->renderer.getFontAscenderSize(closestFontId)) - targetEmSize);
    for (const int candidateFontId : self->cssBodyFontIds) {
      if (candidateFontId == 0) continue;
      const float candidateDistance =
          std::abs(static_cast<float>(self->renderer.getFontAscenderSize(candidateFontId)) - targetEmSize);
      if (candidateDistance < closestDistance) {
        closestFontId = candidateFontId;
        closestDistance = candidateDistance;
      }
    }
    bodyBlockStyle.fontId = closestFontId == self->fontId ? 0 : closestFontId;
  }

  if (strcmp(name, "hr") == 0) {
    self->noteEmptyBlockContent();
    // <hr> is a block-level rule. Flush surrounding text first, then use an
    // otherwise empty TextBlock so pagination and cached rendering follow the
    // normal text path in both writing directions.
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
      if (self->lowMemoryAbortRequested) return;
    }

    auto ruleBlockStyle = bodyBlockStyle;
    const int ruleSpacing = self->renderer.getLineHeight(self->fontId) / 3;
    if (!cssStyle.hasMarginTop()) ruleBlockStyle.marginTop = ruleSpacing;
    if (!cssStyle.hasMarginBottom()) ruleBlockStyle.marginBottom = ruleSpacing;
    ruleBlockStyle.textIndent = 0;
    ruleBlockStyle.textIndentDefined = true;
    ruleBlockStyle.drawSeparatorBelow = true;
    ruleBlockStyle.isHtmlRule = true;

    self->currentTextBlock.reset();
    self->startNewTextBlock(ruleBlockStyle);
    // ParsedText deliberately ignores an empty word. A zero-width space keeps
    // this as a real layout line while remaining invisible to the reader.
    self->currentTextBlock->addWord("\xE2\x80\x8B", EpdFontFamily::REGULAR);
    self->makePages();
    if (self->lowMemoryAbortRequested) return;
    self->currentTextBlock.reset();
    // XHTML permits text directly after a self-closing <hr/>. Start a fresh
    // body block now so the following character-data callback never writes
    // through a null currentTextBlock.
    self->startNewTextBlock(bodyBlockStyle);
  } else if (matches(name, HEADER_TAGS, NUM_HEADER_TAGS)) {
    self->currentCssStyle = cssStyle;
    auto headerBlockStyle = BlockStyle::fromCssStyle(
        cssStyle, emSize, static_cast<CssTextAlign>(self->paragraphAlignment), preferCssAlignment, self->viewportWidth);

    // Heading level (h1→1, h2→2, etc.)
    const int level = name[1] - '0';

    // Per-heading fontId override
    if (level >= 1 && level <= 6) {
      headerBlockStyle.fontId = self->headingFontIds[level - 1];
    }
    headerBlockStyle.isHeading = true;

    // Default margins when CSS does not specify them
    const int bodyLineHeight = self->renderer.getLineHeight(self->fontId);
    if (!cssStyle.hasMarginTop()) {
      headerBlockStyle.marginTop = static_cast<int16_t>(bodyLineHeight * 3 / 4);
    }
    if (!cssStyle.hasMarginBottom()) {
      headerBlockStyle.marginBottom = static_cast<int16_t>(bodyLineHeight / 4);
    }

    // Separator line below h1/h2
    if (level <= 2) {
      headerBlockStyle.drawSeparatorBelow = true;
    }

    self->startNewTextBlock(headerBlockStyle);
    self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    self->updateEffectiveInlineStyle();
  } else if (strcmp(name, "pre") == 0) {
    // <pre> is block-level, but its ASCII spaces, tabs and line endings are
    // literal. Long visual lines still wrap at the viewport boundary so they
    // remain readable on the device.
    self->currentCssStyle = cssStyle;
    self->startNewTextBlock(bodyBlockStyle);
    self->updateEffectiveInlineStyle();
    self->preUntilDepth = self->depth;
  } else if (matches(name, BLOCK_TAGS, NUM_BLOCK_TAGS)) {
    if (strcmp(name, "br") == 0) {
      if (self->partWordBufferIndex > 0) {
        // flush word preceding <br/> to currentTextBlock before calling startNewTextBlock
        self->flushPartWordBuffer();
      }
      const BlockStyle blockStyle = self->currentTextBlock->getBlockStyle();
      if (self->currentTextBlock->isEmpty()) {
        // Keep author-intended empty paragraphs and blank <br/> runs, but
        // collapse the second and later consecutive empty lines.
        self->noteEmptyBlockBreak();
        self->addExplicitBlankLine();
      }
      self->startNewTextBlock(blockStyle);
    } else {
      self->currentCssStyle = cssStyle;

      if (strcmp(name, "li") == 0) {
        // Force a fresh text block for <li> — the "merge with empty block" path
        // in startNewTextBlock can lose our hanging indent settings.
        if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
          self->currentTextBlock.reset();
        }
        auto liBlockStyle = bodyBlockStyle;
        liBlockStyle.isListItem = true;
        char marker[8] = "\xe2\x80\xa2";
        auto* listContext = (self->listDepth > 0 && self->listDepth <= MAX_LIST_NESTING)
                                ? &self->listStack[self->listDepth - 1]
                                : nullptr;
        if (listContext && listContext->ordered) {
          if (atts != nullptr) {
            for (int i = 0; atts[i]; i += 2) {
              if (strcmp(atts[i], "value") == 0) {
                const long parsed = strtol(atts[i + 1], nullptr, 10);
                if (parsed > 0 && parsed <= 9999) listContext->nextNumber = static_cast<uint16_t>(parsed);
                break;
              }
            }
          }
          snprintf(marker, sizeof(marker), "%u.", static_cast<unsigned>(listContext->nextNumber));
          if (listContext->nextNumber < 9999) ++listContext->nextNumber;
        }
        const int markerW = self->renderer.getTextAdvanceX(self->fontId, marker, EpdFontFamily::REGULAR);
        const int spaceW = self->renderer.getTextAdvanceX(self->fontId, " ", EpdFontFamily::REGULAR);
        // Ensure a visually meaningful indent (at least half line height)
        const int minIndent = self->renderer.getLineHeight(self->fontId) / 2;
        const auto hangIndent = static_cast<int16_t>(std::max(markerW + spaceW, minIndent));
        const int nestingIndent = self->listDepth > 1 ? static_cast<int>(self->listDepth - 1) * hangIndent : 0;
        liBlockStyle.paddingLeft = static_cast<int16_t>(liBlockStyle.paddingLeft + hangIndent + nestingIndent);
        liBlockStyle.textIndent = static_cast<int16_t>(-hangIndent);
        liBlockStyle.textIndentDefined = true;
        self->startNewTextBlock(liBlockStyle);
        self->updateEffectiveInlineStyle();
        self->currentTextBlock->addWord(marker, EpdFontFamily::REGULAR);
        self->noteEmptyBlockContent();
      } else {
        self->startNewTextBlock(bodyBlockStyle);
        self->updateEffectiveInlineStyle();
        if (strcmp(name, "p") == 0 || strcmp(name, "div") == 0) {
          self->emptyBlockCandidates.push_back({self->depth});
        }
      }
    }
  } else if (matches(name, UNDERLINE_TAGS, NUM_UNDERLINE_TAGS)) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->underlineUntilDepth = std::min(self->underlineUntilDepth, self->depth);
    // Push inline style entry for underline tag
    StyleStackEntry entry;
    entry.depth = self->depth;  // Track depth for matching pop
    entry.hasTextDecoration = true;
    entry.textDecoration = CssTextDecoration::Underline;
    if (cssStyle.hasFontWeight()) {
      entry.hasBold = true;
      entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
    }
    if (cssStyle.hasFontStyle()) {
      entry.hasItalic = true;
      entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
    }
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (matches(name, STRIKETHROUGH_TAGS, NUM_STRIKETHROUGH_TAGS)) {
    // Flush buffer before style change so preceding text gets current style.
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    StyleStackEntry entry;
    entry.depth = self->depth;
    entry.hasTextDecoration = true;
    entry.textDecoration = CssTextDecoration::LineThrough;
    if (cssStyle.hasFontWeight()) {
      entry.hasBold = true;
      entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
    }
    if (cssStyle.hasFontStyle()) {
      entry.hasItalic = true;
      entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
    }
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (strcmp(name, "sup") == 0 || strcmp(name, "sub") == 0) {
    // A script element is inline: finish the preceding fragment under its
    // current style, then keep the following fragment attached to it.
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    if (strcmp(name, "sup") == 0) {
      self->superscriptUntilDepth = std::min(self->superscriptUntilDepth, self->depth);
    } else {
      self->subscriptUntilDepth = std::min(self->subscriptUntilDepth, self->depth);
    }
  } else if (matches(name, BOLD_TAGS, NUM_BOLD_TAGS)) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    // Push inline style entry for bold tag
    StyleStackEntry entry;
    entry.depth = self->depth;  // Track depth for matching pop
    entry.hasBold = true;
    entry.bold = true;
    if (cssStyle.hasFontStyle()) {
      entry.hasItalic = true;
      entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
    }
    if (cssStyle.hasTextDecoration()) {
      entry.hasTextDecoration = true;
      entry.textDecoration = cssStyle.textDecoration;
    }
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (matches(name, ITALIC_TAGS, NUM_ITALIC_TAGS)) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->italicUntilDepth = std::min(self->italicUntilDepth, self->depth);
    // Push inline style entry for italic tag
    StyleStackEntry entry;
    entry.depth = self->depth;  // Track depth for matching pop
    entry.hasItalic = true;
    entry.italic = true;
    if (cssStyle.hasFontWeight()) {
      entry.hasBold = true;
      entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
    }
    if (cssStyle.hasTextDecoration()) {
      entry.hasTextDecoration = true;
      entry.textDecoration = cssStyle.textDecoration;
    }
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (strcmp(name, "span") == 0 || !isHeaderOrBlock(name)) {
    // Handle span and other inline elements for CSS styling
    if (cssStyle.hasFontWeight() || cssStyle.hasFontStyle() || cssStyle.hasTextDecoration() ||
        (self->bookStyle == 1 && cssStyle.hasFontSize())) {
      // Flush buffer before style change so preceding text gets current style
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
      StyleStackEntry entry;
      entry.depth = self->depth;  // Track depth for matching pop
      if (cssStyle.hasFontWeight()) {
        entry.hasBold = true;
        entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
      }
      if (cssStyle.hasFontStyle()) {
        entry.hasItalic = true;
        entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
      }
      if (cssStyle.hasTextDecoration()) {
        entry.hasTextDecoration = true;
        entry.textDecoration = cssStyle.textDecoration;
      }
      if (self->bookStyle == 1 && cssStyle.hasFontSize() && self->currentTextBlock) {
        const auto& blockStyle = self->currentTextBlock->getBlockStyle();
        const int blockFontId = blockStyle.fontId != 0 ? blockStyle.fontId : self->fontId;
        const int parentFontId = self->effectiveInlineFontId != 0 ? self->effectiveInlineFontId : blockFontId;
        const float parentEm = static_cast<float>(self->renderer.getFontAscenderSize(parentFontId));
        const float targetEm = parentEm * std::clamp(cssFontScale(cssStyle.fontSize, parentEm),
                                                     MIN_CSS_FONT_SCALE, MAX_CSS_FONT_SCALE);
        int closestFontId = blockFontId;
        float closestDistance =
            std::abs(static_cast<float>(self->renderer.getFontAscenderSize(blockFontId)) - targetEm);
        for (const int candidateFontId : self->cssBodyFontIds) {
          if (candidateFontId == 0) continue;
          const float distance =
              std::abs(static_cast<float>(self->renderer.getFontAscenderSize(candidateFontId)) - targetEm);
          if (distance < closestDistance) {
            closestFontId = candidateFontId;
            closestDistance = distance;
          }
        }
        entry.hasFontId = true;
        entry.fontId = closestFontId == blockFontId ? 0 : closestFontId;
      }
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();
    }
  }

  // Unprocessed tag, just increasing depth and continue forward
  self->depth += 1;
}

void XMLCALL ChapterHtmlSlimParser::characterData(void* userData, const XML_Char* s, const int len) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (self->lowMemoryAbortRequested) return;

  // Skip content of nested table
  if (self->tableDepth > 1) {
    return;
  }

  // Buffer text for table cell (top-level table)
  if (self->tableDepth == 1) {
    for (int i = 0; i < len; i++) {
      char c = s[i];
      if (c == '\n' || c == '\r' || c == '\t') c = ' ';
      if (c == ' ' && (self->tableCellTextBuffer.empty() || self->tableCellTextBuffer.back() == ' ')) {
        continue;
      }
      self->tableCellTextBuffer += c;
    }
    return;
  }

  // Middle of skip
  if (self->skipUntilDepth < self->depth) {
    return;
  }

  // Most block tags create this eagerly, but HTML allows bare text after a
  // self-closing element such as <hr/>. Keep malformed/minimal XHTML from
  // dereferencing a missing current block during recovery.
  if (!self->currentTextBlock) {
    LOG_ERR("EHP", "Missing text block before character data; starting a fallback body block");
    self->startNewTextBlock(BlockStyle{});
  }

  // Collect ruby text instead of normal word processing
  if (self->collectingRubyText) {
    self->rubyTextBuffer.append(s, len);
    return;
  }

  // Collect footnote link display text (for the number label)
  // Skip whitespace and brackets to normalize noterefs like "[1]" → "1"
  if (self->insideFootnoteLink) {
    for (int i = 0; i < len; i++) {
      unsigned char c = static_cast<unsigned char>(s[i]);
      if (isWhitespace(c) || c == '[' || c == ']') continue;
      if (self->currentFootnoteLinkTextLen < static_cast<int>(sizeof(self->currentFootnoteLinkText)) - 1) {
        self->currentFootnoteLinkText[self->currentFootnoteLinkTextLen++] = c;
        self->currentFootnoteLinkText[self->currentFootnoteLinkTextLen] = '\0';
      }
    }
  }

  int i = 0;
  while (i < len) {
    const bool inPre = self->preUntilDepth < self->depth;
    if (inPre && (s[i] == '\r' || s[i] == '\n')) {
      // CRLF is one source newline. Consume the LF when it belongs to this
      // callback; an across-callback LF is handled as an empty line safely.
      if (s[i] == '\r' && i + 1 < len && s[i + 1] == '\n') ++i;
      self->endPreLine();
      ++i;
      continue;
    }
    if (inPre && (s[i] == ' ' || s[i] == '\t')) {
      if (self->partWordBufferIndex > 0) self->flushPartWordBuffer();
      self->appendPreSpaces(s[i] == '\t' ? 4 : 1);
      ++i;
      continue;
    }
    // Check for whitespace (ASCII only)
    if (isWhitespace(s[i])) {
      // Flush any buffered content as a word
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      // CSS segment breaks are source formatting, not visible spaces between
      // Japanese characters.  A run made only of spaces/tabs, on the other
      // hand, is author-written whitespace and must remain visible in
      // horizontal CJK text.  Latin still receives its ordinary layout gap.
      bool sawSegmentBreak = false;
      do {
        sawSegmentBreak = sawSegmentBreak || s[i] == '\r' || s[i] == '\n';
        ++i;
      } while (i < len && isWhitespace(s[i]));
      if (self->verticalMode && !sawSegmentBreak && self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
        self->pendingVerticalWhitespace = true;
      }
      if (!self->verticalMode && !sawSegmentBreak && self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
        self->pendingHorizontalSpace = true;
      }
      self->nextWordContinues = false;
      self->verticalFormulaContinuation = false;
      continue;
    }

    // Detect U+00A0 (non-breaking space, UTF-8: 0xC2 0xA0) or
    //        U+202F (narrow no-break space, UTF-8: 0xE2 0x80 0xAF).
    //
    // Both are rendered as a visible space but must never allow a line break around them.
    // We split the no-break space into its own word token and link the surrounding words
    // with continuation flags so the layout engine treats them as an indivisible group.
    if (static_cast<uint8_t>(s[i]) == 0xC2 && i + 1 < len && static_cast<uint8_t>(s[i + 1]) == 0xA0) {
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      self->flushPendingVerticalWhitespace();
      self->pendingHorizontalSpace = false;

      self->partWordBuffer[0] = ' ';
      self->partWordBuffer[1] = '\0';
      self->partWordBufferIndex = 1;
      self->nextWordContinues = true;  // Attach space to previous word (no break).
      self->flushPartWordBuffer();

      self->nextWordContinues = true;  // Next real word attaches to this space (no break).

      i++;  // Skip the second byte (0xA0)
      continue;
    }

    // U+202F (narrow no-break space) -- identical logic to U+00A0 above.
    if (static_cast<uint8_t>(s[i]) == 0xE2 && i + 2 < len && static_cast<uint8_t>(s[i + 1]) == 0x80 &&
        static_cast<uint8_t>(s[i + 2]) == 0xAF) {
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      self->flushPendingVerticalWhitespace();
      self->pendingHorizontalSpace = false;

      self->partWordBuffer[0] = ' ';
      self->partWordBuffer[1] = '\0';
      self->partWordBufferIndex = 1;
      self->nextWordContinues = true;
      self->flushPartWordBuffer();

      self->nextWordContinues = true;

      i += 2;  // Skip the remaining two bytes (0x80 0xAF)
      continue;
    }

    // UAX #50 isolates the dashes as vertical cells. Preserve an alternating
    // numeric range as one word so both digits and dashes rotate together.
    const size_t numericDashBytes =
        self->verticalMode && (i == 0 || s[i - 1] < '0' || s[i - 1] > '9')
            ? VerticalTextUtils::numericDashRunBytes(s + i, std::min<size_t>(len - i, MAX_WORD_SIZE - 1))
            : 0;
    if (numericDashBytes > 0) {
      if (self->partWordBufferIndex > 0) self->flushPartWordBuffer();
      self->flushPendingVerticalWhitespace();
      std::memcpy(self->partWordBuffer, s + i, numericDashBytes);
      self->partWordBufferIndex = numericDashBytes;
      self->flushPartWordBuffer();
      i += numericDashBytes;
      continue;
    }

    // Determine UTF-8 character length
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    const int charLen = getUtf8ByteLength(b0);
    if (i + charLen > len) {
      // Incomplete UTF-8 sequence at end, just add the byte
      if (self->partWordBufferIndex < MAX_WORD_SIZE) {
        self->partWordBuffer[self->partWordBufferIndex++] = s[i];
      }
      i++;
      continue;
    }

    // Decode the codepoint to check if it's CJK or invisible
    const uint32_t cp = decodeUtf8Codepoint(&s[i], charLen);

    // Skip invisible/zero-width Unicode characters that fonts can't render
    if (isInvisibleCodepoint(cp)) {
      i += charLen;
      continue;
    }

    // In horizontal text retain the existing CJK word splitter. In vertical
    // text, UAX #50 is the source of truth: U/Tu characters are individual
    // upright cells, Tr characters remain individual cells for a vertical
    // glyph or rotation fallback, and Japanese curly quotes receive the same
    // cell treatment. Other R characters stay in sideways runs.
    const bool splitIntoVerticalCell = self->verticalMode && VerticalTextUtils::isVerticalGlyphCell(cp);
    if ((!self->verticalMode && isCjkCodepointForSplit(cp)) || splitIntoVerticalCell) {
      // CJK character: flush any buffered content first
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      // Formula continuation is valid for the immediately adjacent ASCII run,
      // so flush that run first (H<sub>2</sub>O). The punctuation/CJK cell then
      // ends the formula before the next ASCII word starts (x²、10³).
      self->verticalFormulaContinuation = false;
      self->flushPendingVerticalWhitespace();

      self->ensureTextBlockCapacityForWord();
      if (self->lowMemoryAbortRequested) return;

      // Add this CJK character as its own "word"
      char cjkWord[5] = {0};  // Max 4 bytes for UTF-8 + null terminator
      for (int j = 0; j < charLen && j < 4; j++) {
        cjkWord[j] = s[i + j];
      }
      // CJK is laid out as one character per word, but it remains inline
      // content. Preserve the active emphasis rather than resetting it to
      // Regular when splitting the input stream.
      const bool cjkBold = self->boldUntilDepth < self->depth || self->effectiveBold;
      const bool cjkItalic = self->italicUntilDepth < self->depth || self->effectiveItalic;
      const bool cjkUnderline = self->underlineUntilDepth < self->depth ||
                                hasTextDecoration(self->effectiveTextDecoration, CssTextDecoration::Underline);
      const bool cjkStrikethrough = hasTextDecoration(self->effectiveTextDecoration, CssTextDecoration::LineThrough);
      EpdFontFamily::Style cjkStyle = EpdFontFamily::REGULAR;
      if (cjkBold) cjkStyle = static_cast<EpdFontFamily::Style>(cjkStyle | EpdFontFamily::BOLD);
      if (cjkItalic) cjkStyle = static_cast<EpdFontFamily::Style>(cjkStyle | EpdFontFamily::ITALIC);
      if (cjkUnderline) cjkStyle = static_cast<EpdFontFamily::Style>(cjkStyle | EpdFontFamily::UNDERLINE);
      if (cjkStrikethrough) cjkStyle = static_cast<EpdFontFamily::Style>(cjkStyle | EpdFontFamily::STRIKETHROUGH);
      const size_t emphasisStart = self->currentTextBlock->size();
      if (self->verticalMode) {
        self->currentTextBlock->addWord(cjkWord, cjkStyle, VerticalTextUtils::VerticalBehavior::Upright, false, false,
                                        self->pendingHorizontalSpace, self->effectiveInlineFontId);
      } else {
        self->currentTextBlock->addWord(cjkWord, cjkStyle, false, false, self->pendingHorizontalSpace,
                                        self->effectiveInlineFontId);
      }
      self->pendingHorizontalSpace = false;
      self->currentTextBlock->setEmphasisFrom(emphasisStart, self->activeEmphasis());
      self->noteEmptyBlockContent();
      i += charLen;
      continue;
    }

    // Non-CJK character: buffer it
    self->flushPendingVerticalWhitespace();
    // If we're about to run out of space, flush the buffer first
    if (self->partWordBufferIndex + charLen >= MAX_WORD_SIZE) {
      self->flushPartWordBuffer();
    }

    // Add all bytes of this character to the buffer
    for (int j = 0; j < charLen; j++) {
      self->partWordBuffer[self->partWordBufferIndex++] = s[i + j];
    }
    i += charLen;
  }

  // Flush buffered words to free memory. The standard threshold is 750 words, but when free heap
  // is low we flush earlier to prevent abort() from vector reallocation failure (operator new
  // cannot return nullptr without std::nothrow, and C++ exceptions are disabled on ESP32).
  const size_t wordCount = self->currentTextBlock->size();
  const bool normalFlush = wordCount >= TEXT_BLOCK_SAFE_WORD_LIMIT;
  const bool earlyFlush = wordCount > 100 && ESP.getFreeHeap() < EARLY_BLOCK_FLUSH_FREE_HEAP;
  // A group ruby annotation is applied only when its closing </ruby> arrives.
  // Flushing its base words beforehand loses that span and can split or drop
  // the annotation, so defer the memory flush until the group is complete.
  if (!self->inRuby && (normalFlush || earlyFlush)) self->flushTextBlockForMemory();
}

void XMLCALL ChapterHtmlSlimParser::defaultHandlerExpand(void* userData, const XML_Char* s, const int len) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (self->lowMemoryAbortRequested) return;

  // Check if this looks like an entity reference (&...;)
  if (len >= 3 && s[0] == '&' && s[len - 1] == ';') {
    const char* utf8Value = lookupHtmlEntity(s, static_cast<size_t>(len));
    if (utf8Value != nullptr) {
      // Known entity: expand to its UTF-8 value
      characterData(userData, utf8Value, strlen(utf8Value));
      return;
    }
    // Unknown entity: preserve original &...; sequence
    characterData(userData, s, len);
    return;
  }
  // Not an entity we recognize - skip it
}

void XMLCALL ChapterHtmlSlimParser::endElement(void* userData, const XML_Char* name) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (self->lowMemoryAbortRequested) return;

  // Check if any style state will change after we decrement depth
  // If so, we MUST flush the partWordBuffer with the CURRENT style first
  // Note: depth hasn't been decremented yet, so we check against (depth - 1)
  const bool willPopStyleStack =
      !self->inlineStyleStack.empty() && self->inlineStyleStack.back().depth == self->depth - 1;
  const bool willClearBold = self->boldUntilDepth == self->depth - 1;
  const bool willClearItalic = self->italicUntilDepth == self->depth - 1;
  const bool willClearUnderline = self->underlineUntilDepth == self->depth - 1;
  const bool willClearSuperscript = self->superscriptUntilDepth == self->depth - 1;
  const bool willClearSubscript = self->subscriptUntilDepth == self->depth - 1;

  const bool willPopEmphasis = !self->emphasisStack.empty() && self->emphasisStack.back().depth == self->depth - 1;
  const bool styleWillChange = willPopEmphasis || willPopStyleStack || willClearBold || willClearItalic ||
                               willClearUnderline || willClearSuperscript || willClearSubscript;
  const bool headerOrBlockTag = isHeaderOrBlock(name);
  const bool tableStructuralTag = isTableStructuralTag(name);

  if (self->tableDepth > 1 && strcmp(name, "table") == 0) {
    self->tableDepth -= 1;
    LOG_DBG("EHP", "nested table detected, skipped");
    return;
  }

  if (self->tableDepth == 1 && (strcmp(name, "td") == 0 || strcmp(name, "th") == 0)) {
    if (!self->tableBuffer.empty()) {
      ChapterHtmlSlimParser::TableCellData cell;
      if (!self->tableCellTextBuffer.empty() && self->tableCellTextBuffer.back() == ' ') {
        self->tableCellTextBuffer.pop_back();
      }
      cell.text = std::move(self->tableCellTextBuffer);
      cell.isHeader = self->tableCellIsHeader;
      self->tableBuffer.back().cells.push_back(std::move(cell));
    }
    self->tableCellTextBuffer.clear();
  }

  if (self->tableDepth == 1 && strcmp(name, "tr") == 0) {
    // Row complete
  }

  if (self->tableDepth == 1 && strcmp(name, "table") == 0) {
    self->tableDepth -= 1;
    self->flushTableAsGrid();
    self->tableBuffer.clear();
    self->tableRowIndex = 0;
    self->tableColIndex = 0;

    // tableの後で改ページ — テーブルと後続テキストの重なりを防ぐ
    if (self->currentPage) {
      self->completeCurrentPage();
      self->currentPage.reset();
      self->currentPageNextY = 0;
      if (self->verticalMode) {
        const int lineHeight = self->renderer.getLineHeight(self->fontId) * self->lineCompression;
        self->currentPageNextX = self->viewportWidth - lineHeight;
      }
    }
  }

  // Flush buffer with current style BEFORE any style changes
  if (self->partWordBufferIndex > 0) {
    // Flush if style will change OR if we're closing a block/structural element
    const bool isInlineTag =
        !headerOrBlockTag && !tableStructuralTag && !matches(name, IMAGE_TAGS, NUM_IMAGE_TAGS) && self->depth != 1;
    const bool shouldFlush =
        styleWillChange || headerOrBlockTag || matches(name, BOLD_TAGS, NUM_BOLD_TAGS) ||
        matches(name, ITALIC_TAGS, NUM_ITALIC_TAGS) || matches(name, UNDERLINE_TAGS, NUM_UNDERLINE_TAGS) ||
        matches(name, STRIKETHROUGH_TAGS, NUM_STRIKETHROUGH_TAGS) || tableStructuralTag || strcmp(name, "sup") == 0 ||
        strcmp(name, "sub") == 0 || matches(name, IMAGE_TAGS, NUM_IMAGE_TAGS) || self->depth == 1;

    if (shouldFlush) {
      self->flushPartWordBuffer();
      // If closing an inline element, the next word fragment continues the same visual word
      if (isInlineTag) {
        self->nextWordContinues = true;
      }
    }
  }

  self->depth -= 1;
  if (self->preUntilDepth == self->depth) self->preUntilDepth = INT_MAX;
  if (willClearSuperscript) self->superscriptUntilDepth = INT_MAX;
  if (willClearSubscript) self->subscriptUntilDepth = INT_MAX;
  if (willPopEmphasis) self->emphasisStack.pop_back();

  if ((strcmp(name, "ol") == 0 || strcmp(name, "ul") == 0) && self->listDepth > 0) {
    --self->listDepth;
  }

  if (strcmp(name, "svg") == 0 && !self->svgImageWrappers.empty() &&
      self->svgImageWrappers.back().depth == self->depth) {
    self->svgImageWrappers.pop_back();
  }

  const bool closedEmptyParagraph =
      (strcmp(name, "p") == 0 || strcmp(name, "div") == 0) && self->consumeEmptyBlockCandidate(self->depth);
  if (closedEmptyParagraph && self->currentTextBlock && self->currentTextBlock->isEmpty()) {
    // The explicit blank line is real content for any containing <div>, but
    // it must not reset the consecutive-blank-line limit.
    for (auto& candidate : self->emptyBlockCandidates) candidate.hasContent = true;
    self->addExplicitBlankLine();
    if (!self->currentTextBlock->isEmpty()) self->makePages();
    if (self->lowMemoryAbortRequested) return;
  }

  // Ruby closing tags
  // The common close path above has already decremented depth once.  Ruby
  // elements must not decrement it a second time: doing so prevents an
  // enclosing inline element such as <b> from finding its style-stack entry.
  if (strcmp(name, "rt") == 0) {
    if (self->inRuby && self->collectingRubyText) {
      self->rubyRtTexts.push_back(std::move(self->rubyTextBuffer));
      self->rubyTextBuffer.clear();
    }
    self->collectingRubyText = false;
    return;
  }

  if (strcmp(name, "rb") == 0) {
    self->flushPartWordBuffer();
    if (self->inRuby && self->inRubyBaseTag && self->currentTextBlock) {
      const int currentWordCount = static_cast<int>(self->currentTextBlock->size());
      if (self->rubyBaseTagStartWordIndex >= 0 && currentWordCount > self->rubyBaseTagStartWordIndex) {
        self->rubyBaseSpans.push_back({self->rubyBaseTagStartWordIndex, currentWordCount});
      }
      self->rubySegmentStartWordIndex = currentWordCount;
      self->inRubyBaseTag = false;
      self->rubyBaseTagStartWordIndex = -1;
    }
    if (!self->inlineStyleStack.empty() && self->inlineStyleStack.back().rubyBaseTagStyle) {
      self->inlineStyleStack.pop_back();
      self->updateEffectiveInlineStyle();
    }
    return;
  }

  if (strcmp(name, "rp") == 0) {
    return;
  }

  if (strcmp(name, "ruby") == 0 && self->inRuby) {
    if (self->currentTextBlock) {
      self->flushPartWordBuffer();

      const int currentWordCount = static_cast<int>(self->currentTextBlock->size());
      if (!self->rubyRtTexts.empty()) {
        if (!self->rubyBaseSpans.empty() && self->rubyBaseSpans.size() == self->rubyRtTexts.size()) {
          // Monoruby / paired <rb><rt> segments: assign each <rt> to its own
          // base span so line/column breaks can occur naturally between pairs.
          for (size_t i = 0; i < self->rubyBaseSpans.size(); ++i) {
            const auto& span = self->rubyBaseSpans[i];
            const int baseCount = span.endWord - span.startWord;
            if (span.startWord >= 0 && baseCount > 0 && span.endWord <= currentWordCount &&
                !self->rubyRtTexts[i].empty()) {
              self->currentTextBlock->setRubyForWordAt(static_cast<size_t>(span.startWord), self->rubyRtTexts[i],
                                                       static_cast<size_t>(baseCount));
            }
          }
        } else if (self->rubyStartWordIndex >= 0) {
          // Group ruby fallback when <rb> and <rt> counts differ.
          int groupEnd = currentWordCount;
          if (!self->rubyBaseSpans.empty() && self->rubyBaseSpans.back().endWord > self->rubyStartWordIndex &&
              self->rubyBaseSpans.back().endWord <= currentWordCount) {
            groupEnd = self->rubyBaseSpans.back().endWord;
          }
          const int baseWordCount = groupEnd - self->rubyStartWordIndex;
          std::string combinedRuby;
          for (const auto& rt : self->rubyRtTexts) combinedRuby += rt;
          if (baseWordCount > 0 && !combinedRuby.empty()) {
            self->currentTextBlock->setRubyForWordAt(static_cast<size_t>(self->rubyStartWordIndex), combinedRuby,
                                                     static_cast<size_t>(baseWordCount));
          }
        }
      }
    }

    self->collectingRubyText = false;
    self->inRuby = false;
    self->inRubyBaseTag = false;
    self->rubyStartWordIndex = -1;
    self->rubySegmentStartWordIndex = -1;
    self->rubyBaseTagStartWordIndex = -1;
    self->rubyTextBuffer.clear();
    self->rubyBaseSpans.clear();
    self->rubyRtTexts.clear();

    if (!self->inlineStyleStack.empty() && self->inlineStyleStack.back().rubyTagStyle) {
      self->inlineStyleStack.pop_back();
      self->updateEffectiveInlineStyle();
    }
    return;
  }

  // Closing a footnote link — create entry from collected text and href
  if (self->insideFootnoteLink && self->depth == self->footnoteLinkDepth) {
    if (self->currentFootnoteLinkText[0] != '\0' && self->currentFootnoteLinkHref[0] != '\0') {
      FootnoteEntry entry;
      strncpy(entry.number, self->currentFootnoteLinkText, sizeof(entry.number) - 1);
      entry.number[sizeof(entry.number) - 1] = '\0';
      strncpy(entry.href, self->currentFootnoteLinkHref, sizeof(entry.href) - 1);
      entry.href[sizeof(entry.href) - 1] = '\0';
      int wordIndex =
          self->wordsExtractedInBlock + (self->currentTextBlock ? static_cast<int>(self->currentTextBlock->size()) : 0);
      self->pendingFootnotes.push_back({wordIndex, entry});
    }
    self->insideFootnoteLink = false;
  }

  // Leaving skip
  if (self->skipUntilDepth == self->depth) {
    self->skipUntilDepth = INT_MAX;
  }

  // Leaving bold tag
  if (self->boldUntilDepth == self->depth) {
    self->boldUntilDepth = INT_MAX;
  }

  // Leaving italic tag
  if (self->italicUntilDepth == self->depth) {
    self->italicUntilDepth = INT_MAX;
  }

  // Leaving underline tag
  if (self->underlineUntilDepth == self->depth) {
    self->underlineUntilDepth = INT_MAX;
  }

  // Pop from inline style stack if we pushed an entry at this depth
  // This handles all inline elements: b, i, u, span, etc.
  if (!self->inlineStyleStack.empty() && self->inlineStyleStack.back().depth == self->depth) {
    self->inlineStyleStack.pop_back();
    self->updateEffectiveInlineStyle();
  }

  // Clear block style when leaving header or block elements
  if (headerOrBlockTag) {
    self->currentCssStyle.reset();
    self->updateEffectiveInlineStyle();

    // Reset block style on empty text blocks to prevent stale styling from bleeding
    // into the next sibling element. This fixes issue #1026 where an empty <h1> (default
    // Center) followed by an image-only <p> causes Center to persist through the chain
    // of empty block reuse into subsequent text paragraphs.
    // Margins/padding are also reset to prevent a closed block's horizontal margins from
    // leaking to the next sibling (e.g. <div style="margin:1em 40%"><img/></div><p>text</p>
    // would otherwise cause the <p> to inherit the div's 40% side margins).
    // Parent-child margin accumulation is unaffected because it happens at child open time
    // via getCombinedBlockStyle(), before the parent closes.
    if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
      auto style = self->currentTextBlock->getBlockStyle();
      style.textAlignDefined = false;
      style.alignment = (self->paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                            ? CssTextAlign::Justify
                            : static_cast<CssTextAlign>(self->paragraphAlignment);
      style.marginLeft = 0;
      style.marginRight = 0;
      style.marginTop = 0;
      style.marginBottom = 0;
      style.paddingLeft = 0;
      style.paddingRight = 0;
      style.paddingTop = 0;
      style.paddingBottom = 0;
      self->currentTextBlock->setBlockStyle(style);
    }
  }

  if (!self->pageBreakAfterDepths.empty() && self->pageBreakAfterDepths.back() == self->depth) {
    self->pageBreakAfterDepths.pop_back();
    self->forcePageBreak();
  }

  if (strcmp(name, "html") == 0) {
    self->htmlEnded = true;
  }
}

ChapterHtmlSlimParser::~ChapterHtmlSlimParser() { closeIncrementalParser(); }

void ChapterHtmlSlimParser::closeIncrementalParser() {
  if (incrementalParser) XML_ParserFree(incrementalParser);
  incrementalParser = nullptr;
  // Cancellation or allocation failure can happen before the file is opened.
  // HalFile::close() requires an initialized handle; cleanup also runs again
  // from the destructor after parsing has already finished.
  if (incrementalFile) incrementalFile.close();
}

bool ChapterHtmlSlimParser::parseAndBuildPages() {
  StepResult result;
  do {
    result = stepParseAndBuildPages();
  } while (result == StepResult::Pending);
  return result == StepResult::Complete;
}

ChapterHtmlSlimParser::StepResult ChapterHtmlSlimParser::stepParseAndBuildPages() {
#ifdef IDLE_CHAPTER_STAGE_DIAGNOSTICS
  ChapterStageProbe stageProbe("parser-step");
#endif
  const auto fail = [this]() {
    closeIncrementalParser();
    incrementalFinished = true;
    return StepResult::Failed;
  };
  if (incrementalFinished) return StepResult::Failed;
  if (cancelFn && cancelFn()) return fail();
  if (!incrementalParser) {
    htmlEnded = false;
    auto paragraphAlignmentBlockStyle = BlockStyle();
    paragraphAlignmentBlockStyle.textAlignDefined = true;
    // Resolve None sentinel to Justify for initial block (no CSS context yet)
    const auto align = (this->paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                           ? CssTextAlign::Justify
                           : static_cast<CssTextAlign>(this->paragraphAlignment);
    paragraphAlignmentBlockStyle.alignment = align;
    startNewTextBlock(paragraphAlignmentBlockStyle);

    if (lowMemoryAbortRequested) return fail();
    incrementalParser = XML_ParserCreate(nullptr);
    if (!incrementalParser || !Storage.openFileForRead("EHP", filepath, incrementalFile)) return fail();
    XML_SetDefaultHandlerExpand(incrementalParser, defaultHandlerExpand);
    XML_SetUserData(incrementalParser, this);
    XML_SetElementHandler(incrementalParser, startElement, endElement);
    XML_SetCharacterDataHandler(incrementalParser, characterData);
    if (popupFn && incrementalFile.size() >= MIN_SIZE_FOR_POPUP) popupFn();
  }
  void* const buf = XML_GetBuffer(incrementalParser, PARSE_BUFFER_SIZE);
  if (!buf) return fail();
  const size_t len = incrementalFile.read(buf, PARSE_BUFFER_SIZE);
  if (len == 0 && incrementalFile.available() > 0) return fail();
  bool done = incrementalFile.available() == 0;
  if (XML_ParseBuffer(incrementalParser, static_cast<int>(len), done) == XML_STATUS_ERROR) {
    if (htmlEnded && !lowMemoryAbortRequested) {
      done = true;
    } else {
      LOG_ERR("EHP", "Parse error at line %lu: %s", XML_GetCurrentLineNumber(incrementalParser),
              XML_ErrorString(XML_GetErrorCode(incrementalParser)));
      return fail();
    }
  }
  if (lowMemoryAbortRequested || (cancelFn && cancelFn())) return fail();
  if (!done && ESP.getFreeHeap() < MIN_FREE_HEAP_FOR_PARSING) return fail();
  if (!done) return StepResult::Pending;
  closeIncrementalParser();
  incrementalFinished = true;
  // Process last page if there is still text
  if (currentTextBlock) {
    makePages();
    if (lowMemoryAbortRequested) return StepResult::Failed;
    if (!pendingAnchorId.empty()) {
      anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
      pendingAnchorId.clear();
    }
    if (currentPage && !currentPage->elements.empty()) {
      completeCurrentPage();
    }
    currentPage.reset();
    currentTextBlock.reset();
  }

  if (cancelFn && cancelFn()) return StepResult::Failed;
  return StepResult::Complete;
}

void ChapterHtmlSlimParser::completeCurrentPage() {
  if (lowMemoryAbortRequested) return;
  if (!currentPage) return;
  // A block image normally reserves room for body columns on either side in
  // vertical writing. When neither column was produced, center the lone image
  // after the page's content is known.
  if (verticalMode && currentPage->elements.size() == 1 && currentPage->elements.front()->getTag() == TAG_PageImage) {
    auto& image = static_cast<PageImage&>(*currentPage->elements.front());
    image.xPos =
        static_cast<int16_t>(std::max(0, (viewportWidth - static_cast<int>(image.getImageBlock().getWidth())) / 2));
  }
  completePageFn(std::move(currentPage));
  completedPageCount++;
}

void ChapterHtmlSlimParser::forcePageBreak() {
  if (partWordBufferIndex > 0) flushPartWordBuffer();
  if (currentTextBlock && !currentTextBlock->isEmpty()) makePages();
  if (lowMemoryAbortRequested) return;
  currentTextBlock.reset();
  if (currentPage && !currentPage->elements.empty()) completeCurrentPage();
  currentPage.reset();
  currentPageNextY = 0;
  currentPageNextX = 0;
  startNewTextBlock(BlockStyle{});
}

bool ChapterHtmlSlimParser::addLineToPage(std::unique_ptr<TextBlock> line) {
  if (cancelFn && cancelFn()) lowMemoryAbortRequested = true;
  if (lowMemoryAbortRequested) return false;
  if (!line) {
    lowMemoryAbortRequested = true;
    return false;
  }
  const size_t elements = currentPage ? currentPage->elements.size() : 0;
  const size_t budget = LayoutMemory::add(
      sizeof(Page) + sizeof(PageLine) + 256,
      LayoutMemory::add(LayoutMemory::multiply(elements + 1, 2 * sizeof(std::unique_ptr<PageElement>)),
                        LayoutMemory::multiply(Page::MAX_FOOTNOTES_PER_PAGE * 2, sizeof(FootnoteEntry))));
  if (!LayoutMemory::admit(budget, "page acceptance")) {
    lowMemoryAbortRequested = true;
    return false;
  }
  auto pageLine = std::unique_ptr<PageLine>(new (std::nothrow) PageLine(std::move(line), 0, 0));
  if (!pageLine) {
    lowMemoryAbortRequested = true;
    LOG_ERR("EHP", "PageLine allocation failed");
    return false;
  }
  const auto* text = pageLine->getBlock().get();
  const int effectiveFontId = (text->getBlockStyle().fontId != 0) ? text->getBlockStyle().fontId : fontId;
  const int lineHeight = text->maxFontLineHeight(renderer, effectiveFontId) * lineCompression *
                         text->getBlockStyle().lineHeightMultiplier;

  if (verticalMode) {
    // Vertical mode: columns placed right-to-left
    const int columnWidth = lineHeight;
    // Preserve the common quarter-width gutter for ordinary columns.
    const int columnSpacing = columnWidth / 4;
    // When ruby display is enabled, reserve uniform ruby clearance for the
    // first column and between all columns so annotated and plain columns keep
    // identical pitch and consistent right-edge alignment across pages.
    const int uniformRubyOverflow =
        TextBlock::rubyFontId != 0 ? TextBlock::getVerticalRubyRightOverflow(renderer, effectiveFontId, columnWidth)
                                   : 0;
    const int uniformColumnSpacing = std::max(columnSpacing, uniformRubyOverflow);

    if (!currentPage) {
      currentPage.reset(new (std::nothrow) Page());
      if (!currentPage) {
        lowMemoryAbortRequested = true;
        return false;
      }
      currentPageNextX = viewportWidth - columnWidth - uniformRubyOverflow;  // start from right edge
    } else if (currentPage->elements.empty()) {
      currentPageNextX = viewportWidth - columnWidth - uniformRubyOverflow;
    }

    const int actualOverflow = (text->hasRuby() || text->hasEmphasis())
                                   ? text->annotationRightOverflow(renderer, effectiveFontId, columnWidth)
                                   : 0;
    const auto extraAnnotationInset = [&]() {
      if (actualOverflow <= 0) return 0;
      if (!currentPage || currentPage->elements.empty()) {
        return std::max(0, actualOverflow - uniformRubyOverflow);
      }
      return std::max(0, actualOverflow - uniformColumnSpacing);
    };

    int columnX = currentPageNextX - extraAnnotationInset();
    if (columnX < 0) {
      // Page full — emit and start new page
      completeCurrentPage();
      currentPage.reset(new (std::nothrow) Page());
      if (!currentPage) {
        lowMemoryAbortRequested = true;
        return false;
      }
      currentPageNextX = viewportWidth - columnWidth - uniformRubyOverflow;
      columnX = currentPageNextX - extraAnnotationInset();
    }

    // Track cumulative words for footnote assignment
    wordsExtractedInBlock += text->wordCount();
    auto footnoteIt = pendingFootnotes.begin();
    while (footnoteIt != pendingFootnotes.end() && footnoteIt->first <= wordsExtractedInBlock) {
      currentPage->addFootnote(footnoteIt->second.number, footnoteIt->second.href);
      ++footnoteIt;
    }
    pendingFootnotes.erase(pendingFootnotes.begin(), footnoteIt);

    // Column x-position, y=0 (column starts at top)
    pageLine->xPos = static_cast<int16_t>(columnX);
    currentPage->elements.push_back(std::move(pageLine));
    currentPageNextX = columnX - (columnWidth + uniformColumnSpacing);
  } else {
    // Horizontal mode: lines placed top-to-bottom
    const int bodyLineHeight = renderer.getLineHeight(effectiveFontId);
    const int uniformRubyTopInset =
        TextBlock::rubyFontId != 0 ? TextBlock::getHorizontalRubyTopInset(renderer, effectiveFontId) : 0;
    const int uniformStep = std::max(lineHeight, bodyLineHeight + uniformRubyTopInset);
    const int actualRequiredBodyY =
        (text->hasRuby() || text->hasEmphasis()) ? text->annotationTopInset(renderer, effectiveFontId) : 0;

    if (!currentPage) {
      currentPage.reset(new (std::nothrow) Page());
      if (!currentPage) {
        lowMemoryAbortRequested = true;
        return false;
      }
      currentPageNextY = 0;
    }

    int rubyTopInset = 0;
    const bool followsNonText =
        !currentPage->elements.empty() && currentPage->elements.back()->getTag() != TAG_PageLine;
    if (currentPage->elements.empty()) {
      // Reserve uniform top clearance on the first line when ruby is enabled so
      // pages start at a consistent Y whether or not the first line has ruby.
      rubyTopInset = std::max(0, std::max(uniformRubyTopInset, actualRequiredBodyY) - currentPageNextY);
    } else if (followsNonText) {
      // Images and tables provide no text leading, so reserve full annotation clearance.
      const int required = std::max(uniformRubyTopInset, actualRequiredBodyY);
      rubyTopInset = required > 0 ? required + 2 : 0;
    } else if (actualRequiredBodyY > 0) {
      // Normal lines advance by uniformStep, which already includes at least
      // uniformRubyTopInset of leading; add extra inset only when combined
      // emphasis+ruby exceeds that uniform leading.
      const int existingLeading = std::max(0, uniformStep - bodyLineHeight);
      rubyTopInset = std::max(0, actualRequiredBodyY - existingLeading);
    }

    const int lineFitHeight = TextBlock::rubyFontId != 0 ? std::max(lineHeight, bodyLineHeight) : lineHeight;
    if (currentPageNextY + rubyTopInset + lineFitHeight > viewportHeight) {
      completeCurrentPage();
      currentPage.reset(new (std::nothrow) Page());
      if (!currentPage) {
        lowMemoryAbortRequested = true;
        return false;
      }
      currentPageNextY = 0;
      rubyTopInset = std::max(uniformRubyTopInset, actualRequiredBodyY);
    }

    // Track cumulative words for footnote assignment
    wordsExtractedInBlock += text->wordCount();
    auto footnoteIt = pendingFootnotes.begin();
    while (footnoteIt != pendingFootnotes.end() && footnoteIt->first <= wordsExtractedInBlock) {
      currentPage->addFootnote(footnoteIt->second.number, footnoteIt->second.href);
      ++footnoteIt;
    }
    pendingFootnotes.erase(pendingFootnotes.begin(), footnoteIt);

    const int16_t xOffset = text->getBlockStyle().leftInset();
    pageLine->xPos = xOffset;
    pageLine->yPos = static_cast<int16_t>(currentPageNextY + rubyTopInset);
    currentPage->elements.push_back(std::move(pageLine));
    currentPageNextY += rubyTopInset + uniformStep;
  }
  return !lowMemoryAbortRequested;
}

// Character-level text wrapping for table cells.
// Unlike wrappedText() which only breaks on spaces, this breaks at any character boundary,
// making it suitable for CJK text without spaces.
static std::vector<std::string> wrapCellText(GfxRenderer& renderer, const int fontId, const char* text,
                                             const int maxWidth, const EpdFontFamily::Style style) {
  std::vector<std::string> lines;
  if (!text || !*text || maxWidth <= 0) return lines;

  const char* p = text;
  std::string current;

  while (*p) {
    // Determine UTF-8 character length
    int charLen = 1;
    const auto c = static_cast<unsigned char>(*p);
    if (c >= 0xF0)
      charLen = 4;
    else if (c >= 0xE0)
      charLen = 3;
    else if (c >= 0xC0)
      charLen = 2;

    std::string test = current + std::string(p, charLen);
    if (renderer.getTextWidth(fontId, test.c_str(), style) > maxWidth) {
      if (current.empty()) {
        // Single char wider than maxWidth — just push it
        lines.push_back(std::string(p, charLen));
        p += charLen;
      } else {
        lines.push_back(current);
        current.clear();
        // Don't advance p — re-process this character on the next line
      }
      continue;
    }
    current = test;
    p += charLen;
  }

  if (!current.empty()) {
    lines.push_back(current);
  }

  return lines;
}

void ChapterHtmlSlimParser::flushTableAsGrid() {
#ifdef IDLE_CHAPTER_STAGE_DIAGNOSTICS
  ChapterStageProbe stageProbe("table");
#endif
  if (tableBuffer.empty()) return;

  int maxCols = 0;
  for (const auto& row : tableBuffer) {
    maxCols = std::max(maxCols, static_cast<int>(row.cells.size()));
  }
  if (maxCols == 0) return;

  const int tblFontId = (tableFontId != 0) ? tableFontId : fontId;
  // Use compact line height for tables: ascender + 1px instead of full advanceY.
  const int ascender = renderer.getFontAscenderSize(tblFontId);
  const int fullLineH = renderer.getLineHeight(tblFontId);
  const int lineH = ascender + 1;
  // Descender overshoot: glyphs extend below lineH by this amount
  const int descenderExtra = std::max(0, fullLineH - lineH);
  static constexpr int16_t CELL_PADDING = 2;
  if (lineH <= 0 || viewportHeight < lineH + descenderExtra + CELL_PADDING * 2) {
    lowMemoryAbortRequested = true;
    return;
  }

  // Limit columns to what can fit (min ~50px per column)
  static constexpr int MIN_COL_WIDTH = 50;
  const int maxFittableCols = std::max(1, static_cast<int>(viewportWidth) / MIN_COL_WIDTH);
  if (maxCols > maxFittableCols) maxCols = maxFittableCols;

  // Measure max content width per column across all rows
  std::vector<int> maxContentWidth(maxCols, 0);
  for (const auto& row : tableBuffer) {
    for (int col = 0; col < maxCols && col < static_cast<int>(row.cells.size()); col++) {
      if (!row.cells[col].text.empty()) {
        const auto style = row.cells[col].isHeader ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
        const int tw = renderer.getTextWidth(tblFontId, row.cells[col].text.c_str(), style);
        maxContentWidth[col] = std::max(maxContentWidth[col], tw);
      }
    }
  }

  // Column widths: content-based with minimum width, capped to viewport
  auto layout = std::make_shared<TableColumnLayout>();
  layout->colWidths.resize(maxCols);
  layout->fontId = tblFontId;
  layout->lineHeight = static_cast<int16_t>(lineH);
  layout->cellPadding = CELL_PADDING;

  static constexpr int MIN_COL_CONTENT_WIDTH = 30;
  int totalNeeded = 0;
  for (int col = 0; col < maxCols; col++) {
    int needed = std::max(MIN_COL_CONTENT_WIDTH, maxContentWidth[col]) + CELL_PADDING * 2;
    layout->colWidths[col] = static_cast<uint16_t>(needed);
    totalNeeded += needed;
  }

  if (totalNeeded > viewportWidth) {
    // Scale down proportionally to fit viewport
    for (int col = 0; col < maxCols; col++) {
      layout->colWidths[col] =
          static_cast<uint16_t>(static_cast<int>(layout->colWidths[col]) * viewportWidth / totalNeeded);
    }
  }

  // Start table on a new page if current page has content
  if (currentPage && currentPageNextY > 0) {
    completeCurrentPage();
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      lowMemoryAbortRequested = true;
      return;
    }
    currentPageNextY = 0;
  }

  // Process each row: wrap text, compute row height, add to pages
  const int numRows = static_cast<int>(tableBuffer.size());
  for (int rowIdx = 0; rowIdx < numRows; rowIdx++) {
    const auto& row = tableBuffer[rowIdx];
    size_t textBytes = 0;
    for (int col = 0; col < maxCols && col < static_cast<int>(row.cells.size()); col++) {
      textBytes += row.cells[col].text.size();
    }
    // Each UTF-8 byte can become a separate line with vector and string overhead.
    if (textBytes > (SIZE_MAX - 4096) / 48 ||
        !LayoutMemory::admit(textBytes * 48 + 4096, "table row wrapping")) {
      lowMemoryAbortRequested = true;
      return;
    }
    std::vector<std::vector<std::string>> cellLines(maxCols);
    std::vector<bool> headers(maxCols, false);
    int maxLinesInRow = 1;

    for (int col = 0; col < maxCols && col < static_cast<int>(row.cells.size()); col++) {
      headers[col] = row.cells[col].isHeader;
      const auto style = headers[col] ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
      const int maxTextW = layout->colWidths[col] - CELL_PADDING * 2;
      if (maxTextW > 0 && !row.cells[col].text.empty()) {
        cellLines[col] = wrapCellText(renderer, tblFontId, row.cells[col].text.c_str(), maxTextW, style);
      }
      maxLinesInRow = std::max(maxLinesInRow, static_cast<int>(cellLines[col].size()));
    }

    int offset = 0;
    while (offset < maxLinesInRow) {
      if (!currentPage) {
        currentPage.reset(new (std::nothrow) Page());
        if (!currentPage) {
          lowMemoryAbortRequested = true;
          return;
        }
        currentPageNextY = 0;
      }
      const int available = (viewportHeight - currentPageNextY - descenderExtra - CELL_PADDING * 2) / lineH;
      if (available <= 0) {
        if (currentPage->elements.empty()) {
          lowMemoryAbortRequested = true;
          return;
        }
        completeCurrentPage();
        currentPage.reset();
        currentPageNextY = 0;
        continue;
      }
      // The serialized row format accepts at most 50 lines per cell.
      const int count = std::min({maxLinesInRow - offset, available, 50});
      std::vector<std::vector<std::string>> segmentLines(maxCols);
      for (int col = 0; col < maxCols; col++) {
        const int end = std::min(offset + count, static_cast<int>(cellLines[col].size()));
        for (int line = offset; line < end; line++) {
          segmentLines[col].push_back(std::move(cellLines[col][line]));
        }
      }
      const int16_t rowHeight = static_cast<int16_t>(count * lineH + descenderExtra + CELL_PADDING * 2);
      auto block = std::unique_ptr<TableRowBlock>(new (std::nothrow) TableRowBlock(
          std::move(segmentLines), headers, layout, rowHeight,
          (rowIdx == 0 && offset == 0) || currentPage->elements.empty(),
          rowIdx == numRows - 1 && offset + count == maxLinesInRow));
      if (!block) {
        lowMemoryAbortRequested = true;
        return;
      }
      auto element =
          std::unique_ptr<PageTableRow>(new (std::nothrow) PageTableRow(std::move(block), 0, currentPageNextY));
      if (!element) {
        lowMemoryAbortRequested = true;
        return;
      }
      currentPage->elements.push_back(std::move(element));
      currentPageNextY += rowHeight;
      offset += count;
    }
  }
}

void ChapterHtmlSlimParser::makePages() {
#ifdef IDLE_CHAPTER_STAGE_DIAGNOSTICS
  ChapterStageProbe stageProbe("text-layout");
#endif
  if (lowMemoryAbortRequested) return;
  const bool suppressParagraphSpacing = suppressParagraphSpacingOnce;
  suppressParagraphSpacingOnce = false;
  if (!currentTextBlock) {
    LOG_ERR("EHP", "!! No text block to make pages for !!");
    return;
  }

  const BlockStyle& blockStyle = currentTextBlock->getBlockStyle();

  const int horizontalInset = blockStyle.totalHorizontalInset();
  const uint16_t effectiveWidth =
      (horizontalInset < viewportWidth) ? static_cast<uint16_t>(viewportWidth - horizontalInset) : viewportWidth;
  const int layoutFontId = (blockStyle.fontId != 0) ? blockStyle.fontId : fontId;
  const int lineHeight = currentTextBlock->maxFontLineHeight(renderer, layoutFontId) * lineCompression *
                         blockStyle.lineHeightMultiplier;

  const auto discardExplicitBlankLine = [&]() {
    if (verticalMode) {
      currentTextBlock->layoutVerticalColumns(renderer, layoutFontId, viewportHeight,
                                              [](const std::unique_ptr<TextBlock>&) { return true; });
    } else {
      currentTextBlock->layoutAndExtractLines(renderer, layoutFontId, effectiveWidth,
                                              [](const std::unique_ptr<TextBlock>&) { return true; });
    }
  };

  // Keep a blank line at the tail of a page, but never create a new page or
  // column headed only by that blank line. Its margins are discarded as well.
  if (currentTextBlock->isExplicitBlankLine()) {
    const bool pageHasContent = currentPage && !currentPage->elements.empty();
    const bool wouldStartNewPage =
        verticalMode ? !pageHasContent || currentPageNextX < 0
                     : !pageHasContent || currentPageNextY + std::max(0, static_cast<int>(blockStyle.marginTop)) +
                                                  std::max(0, static_cast<int>(blockStyle.paddingTop)) + lineHeight >
                                              viewportHeight;
    if (wouldStartNewPage) {
      discardExplicitBlankLine();
      if (currentTextBlock->layoutFailed()) lowMemoryAbortRequested = true;
      return;
    }
  }

  if (!currentPage) {
    if (!LayoutMemory::admit(sizeof(Page) + 64, "initial page")) {
      lowMemoryAbortRequested = true;
      return;
    }
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      lowMemoryAbortRequested = true;
      return;
    }
    currentPageNextY = 0;
    if (verticalMode) currentPageNextX = viewportWidth - lineHeight;
  }

  // Apply top spacing before the paragraph (stored in pixels)
  if (blockStyle.marginTop > 0) {
    currentPageNextY += blockStyle.marginTop;
  }
  if (blockStyle.paddingTop > 0) {
    currentPageNextY += blockStyle.paddingTop;
  }

  if (verticalMode) {
    currentTextBlock->layoutVerticalColumns(
        renderer, layoutFontId, viewportHeight,
        [this](std::unique_ptr<TextBlock> textBlock) { return addLineToPage(std::move(textBlock)); });
  } else {
    currentTextBlock->layoutAndExtractLines(
        renderer, layoutFontId, effectiveWidth,
        [this](std::unique_ptr<TextBlock> textBlock) { return addLineToPage(std::move(textBlock)); });
  }

  if (currentTextBlock->layoutFailed()) {
    lowMemoryAbortRequested = true;
    return;
  }

  // Fallback: transfer any remaining pending footnotes to current page.
  // Normally addLineToPage handles this via word-index tracking, but this catches
  // edge cases where a footnote's word index equals the exact block size.
  if (!pendingFootnotes.empty() && currentPage) {
    for (const auto& [idx, fn] : pendingFootnotes) {
      currentPage->addFootnote(fn.number, fn.href);
    }
    pendingFootnotes.clear();
  }

  // In vertical mode, h1/h2 advance through columns right-to-left. Apply their
  // existing after-block spacing to that axis so the following body column does
  // not sit immediately beside a chapter heading.
  const int blockBottomSpacing =
      std::max(0, static_cast<int>(blockStyle.marginBottom)) + std::max(0, static_cast<int>(blockStyle.paddingBottom));
  if (verticalMode && blockStyle.drawSeparatorBelow && blockBottomSpacing > 0) {
    currentPageNextX -= blockBottomSpacing;
  }

  // Apply bottom spacing after the paragraph (stored in pixels)
  if (blockStyle.marginBottom > 0) {
    currentPageNextY += blockStyle.marginBottom;
  }
  if (blockStyle.paddingBottom > 0) {
    currentPageNextY += blockStyle.paddingBottom;
  }

  // Extra paragraph spacing uses the reader's five-level preset.  List items
  // get half the normal gap to avoid excessive spacing in tables of contents.
  if (extraParagraphSpacing != 0 && !suppressParagraphSpacing && !blockStyle.isHeading) {
    const int gap = (lineHeight * extraParagraphSpacing) / 6;
    currentPageNextY += blockStyle.isListItem ? (gap / 2) : gap;
  }
}

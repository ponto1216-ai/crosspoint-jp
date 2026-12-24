#pragma once

#include <VerticalTextUtils.h>
#include <expat.h>

#include <climits>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../FootnoteEntry.h"
#include "../ParsedText.h"
#include "../blocks/ImageBlock.h"
#include "../blocks/TextBlock.h"
#include "../css/CssParser.h"
#include "../css/CssStyle.h"

class Page;
class GfxRenderer;
class Epub;

#define MAX_WORD_SIZE 200

class ChapterHtmlSlimParser {
  std::shared_ptr<Epub> epub;
  const std::string filepath;
  XML_Parser incrementalParser = nullptr;
  FsFile incrementalFile;
  bool incrementalFinished = false;
  GfxRenderer& renderer;
  std::function<void(std::unique_ptr<Page>)> completePageFn;
  std::function<void()> popupFn;  // Popup callback
  std::function<bool()> cancelFn;
  int depth = 0;
  int skipUntilDepth = INT_MAX;
  int boldUntilDepth = INT_MAX;
  int italicUntilDepth = INT_MAX;
  int underlineUntilDepth = INT_MAX;
  int superscriptUntilDepth = INT_MAX;
  int subscriptUntilDepth = INT_MAX;
  // <pre> is a block with literal ASCII whitespace. Store its opening depth
  // rather than buffering its full contents so parsing remains bounded.
  int preUntilDepth = INT_MAX;
  // buffer for building up words from characters, will auto break if longer than this
  // leave one char at end for null pointer
  char partWordBuffer[MAX_WORD_SIZE + 1] = {};
  int partWordBufferIndex = 0;
  bool nextWordContinues = false;  // true when next flushed word attaches to previous (inline element boundary)
  // Ordinary source whitespace before the next word.  This is distinct from
  // an inline-element continuation: CJK tokens have zero automatic spacing,
  // but an author-written ASCII space must remain visible.
  bool pendingHorizontalSpace = false;
  bool verticalFormulaContinuation = false;
  // A source newline inside <pre> ends a visual line, not a paragraph.
  bool suppressParagraphSpacingOnce = false;
  // Ordered-list state.  A fixed stack avoids allocating while parsing a
  // chapter; deeper lists still render safely as bullets until their parent
  // context becomes active again.
  static constexpr size_t MAX_LIST_NESTING = 4;
  struct ListContext {
    bool ordered = false;
    uint16_t nextNumber = 1;
  };
  ListContext listStack[MAX_LIST_NESTING];
  size_t listDepth = 0;
  // Ordinary HTML whitespace collapses to one visible separator in vertical text.
  // Keep it pending so leading and trailing whitespace remains collapsed away.
  bool pendingVerticalWhitespace = false;
  std::unique_ptr<ParsedText> currentTextBlock = nullptr;
  std::unique_ptr<Page> currentPage = nullptr;
  int16_t currentPageNextY = 0;
  int16_t currentPageNextX = 0;  // vertical mode: next column x position (decreases right-to-left)
  // Ruby text state
  struct RubyBaseSpan {
    int startWord = 0;
    int endWord = 0;
  };
  bool inRuby = false;
  int rubyStartWordIndex = -1;
  int rubySegmentStartWordIndex = -1;
  bool inRubyBaseTag = false;
  int rubyBaseTagStartWordIndex = -1;
  bool collectingRubyText = false;
  std::string rubyTextBuffer;
  std::vector<RubyBaseSpan> rubyBaseSpans;
  std::vector<std::string> rubyRtTexts;
  int fontId;
  int headingFontIds[6] = {0, 0, 0, 0, 0, 0};  // per heading level (h1-h6), 0 = use page fontId
  int cssBodyFontIds[4] = {0, 0, 0, 0};        // reader family at each supported body size
  float lineCompression;
  uint8_t extraParagraphSpacing;
  uint8_t paragraphAlignment;
  uint16_t viewportWidth;
  uint16_t viewportHeight;
  bool hyphenationEnabled;
  bool firstLineIndent;
  const CssParser* cssParser;
  uint8_t bookStyle;
  uint8_t imageRendering;
  std::string contentBase;
  std::string imageBasePath;
  int imageCounter = 0;
  bool encounteredMedia = false;
  bool verticalMode = false;
  uint8_t tateChuYokoMaxDigits = 2;

  // SVG wrappers frequently carry the sizing rule while their nested <image>
  // holds the raster reference. Keep that rule until the wrapper closes.
  struct SvgImageWrapper {
    int depth = 0;
    CssStyle style;
  };
  std::vector<SvgImageWrapper> svgImageWrappers;

  struct EmptyBlockCandidate {
    int depth = 0;
    bool hasContent = false;
    bool hasExplicitBreak = false;
  };
  std::vector<EmptyBlockCandidate> emptyBlockCandidates;
  uint8_t consecutiveExplicitBlankLines = 0;

  // Style tracking (replaces depth-based approach)
  struct StyleStackEntry {
    int depth = 0;
    bool hasBold = false, bold = false;
    bool hasItalic = false, italic = false;
    bool hasTextDecoration = false;
    CssTextDecoration textDecoration = CssTextDecoration::None;
    bool hasFontId = false;
    int fontId = 0;
    // Ruby tags use a dedicated end-element path with their own depth updates.
    // Mark their entries so <rb> cannot accidentally pop a parent <ruby> style.
    bool rubyTagStyle = false;
    bool rubyBaseTagStyle = false;
  };
  std::vector<StyleStackEntry> inlineStyleStack;
  struct EmphasisEntry {
    int depth;
    TextEmphasis value;
  };
  std::vector<EmphasisEntry> emphasisStack;
  TextEmphasis activeEmphasis() const {
    return emphasisStack.empty() ? TextEmphasis::None : emphasisStack.back().value;
  }
  CssStyle currentCssStyle;
  bool effectiveBold = false;
  bool effectiveItalic = false;
  CssTextDecoration effectiveTextDecoration = CssTextDecoration::None;
  int effectiveInlineFontId = 0;
  std::vector<int> pageBreakAfterDepths;
  int tableDepth = 0;
  int tableRowIndex = 0;
  int tableColIndex = 0;

  // Table grid buffering
  struct TableCellData {
    std::string text;
    bool isHeader = false;
  };
  struct TableRowData {
    std::vector<TableCellData> cells;
  };
  std::vector<TableRowData> tableBuffer;
  std::string tableCellTextBuffer;
  bool tableCellIsHeader = false;
  int tableFontId = 0;

  // Anchor-to-page mapping: tracks which page each HTML id attribute lands on
  int completedPageCount = 0;
  std::vector<std::pair<std::string, uint16_t>> anchorData;
  std::string pendingAnchorId;  // deferred until after previous text block is flushed

  // Footnote link tracking
  bool insideFootnoteLink = false;
  int footnoteLinkDepth = -1;
  char currentFootnoteLinkText[24] = {};
  int currentFootnoteLinkTextLen = 0;
  char currentFootnoteLinkHref[FOOTNOTE_HREF_LEN] = {};
  std::vector<std::pair<int, FootnoteEntry>> pendingFootnotes;  // <wordIndex, entry>
  int wordsExtractedInBlock = 0;
  // Once the document root has closed, malformed trailing bytes are outside
  // the rendered XHTML and can be ignored safely.
  bool htmlEnded = false;
  // XML callbacks cannot safely stop Expat while they are mutating parser
  // state. Set this when a memory-heavy flush would be unsafe, then let the
  // outer parse loop release Expat and the file normally.
  bool lowMemoryAbortRequested = false;

  void updateEffectiveInlineStyle();
  void startNewTextBlock(const BlockStyle& blockStyle);
  void flushPartWordBuffer();
  void appendPreSpaces(uint8_t count);
  void endPreLine();
  void flushPendingVerticalWhitespace();
  void flushTextBlockForMemory();
  bool canFlushTextBlockForMemory();
  void ensureTextBlockCapacityForWord();
  void noteEmptyBlockContent();
  void noteEmptyBlockBreak();
  bool addExplicitBlankLine();
  bool consumeEmptyBlockCandidate(int depth);
  void makePages();
  void completeCurrentPage();
  void forcePageBreak();
  void flushTableAsGrid();
  // XML callbacks
  static void XMLCALL startElement(void* userData, const XML_Char* name, const XML_Char** atts);
  static void XMLCALL characterData(void* userData, const XML_Char* s, int len);
  static void XMLCALL defaultHandlerExpand(void* userData, const XML_Char* s, int len);
  static void XMLCALL endElement(void* userData, const XML_Char* name);

 public:
  explicit ChapterHtmlSlimParser(std::shared_ptr<Epub> epub, const std::string& filepath, GfxRenderer& renderer,
                                 const int fontId, const float lineCompression, const uint8_t extraParagraphSpacing,
                                 const uint8_t paragraphAlignment, const uint16_t viewportWidth,
                                 const uint16_t viewportHeight, const bool hyphenationEnabled,
                                 const bool firstLineIndent,
                                 const std::function<void(std::unique_ptr<Page>)>& completePageFn,
                                 const uint8_t bookStyle, const std::string& contentBase,
                                 const std::string& imageBasePath, const uint8_t imageRendering = 0,
                                 const std::function<void()>& popupFn = nullptr, const CssParser* cssParser = nullptr,
                                 const int* headingFontIds = nullptr, int tableFontId = 0, bool verticalMode = false,
                                 const int* cssBodyFontIds = nullptr, const std::function<bool()>& cancelFn = nullptr,
                                 uint8_t tateChuYokoMaxDigits = 2)

      : epub(epub),
        filepath(filepath),
        renderer(renderer),
        fontId(fontId),
        lineCompression(lineCompression),
        extraParagraphSpacing(extraParagraphSpacing),
        paragraphAlignment(verticalMode ? static_cast<uint8_t>(CssTextAlign::Justify) : paragraphAlignment),
        viewportWidth(viewportWidth),
        viewportHeight(viewportHeight),
        hyphenationEnabled(hyphenationEnabled),
        firstLineIndent(firstLineIndent),
        completePageFn(completePageFn),
        popupFn(popupFn),
        cancelFn(cancelFn),
        cssParser(cssParser),
        bookStyle(bookStyle),
        imageRendering(imageRendering),
        contentBase(contentBase),
        imageBasePath(imageBasePath),
        verticalMode(verticalMode),
        tateChuYokoMaxDigits(tateChuYokoMaxDigits >= 3 ? 3 : 2) {
    if (headingFontIds) {
      for (int i = 0; i < 6; i++) this->headingFontIds[i] = headingFontIds[i];
    }
    if (cssBodyFontIds) {
      for (int i = 0; i < 4; i++) this->cssBodyFontIds[i] = cssBodyFontIds[i];
    }
    this->tableFontId = tableFontId;
  }

  bool hasEncounteredMedia() const { return encounteredMedia; }
  ~ChapterHtmlSlimParser();
  // One original input chunk per call; callbacks may exceed the soft time budget.
  enum class StepResult { Pending, Complete, Failed };
  StepResult stepParseAndBuildPages();
  void closeIncrementalParser();
  bool parseAndBuildPages();
  bool addLineToPage(std::unique_ptr<TextBlock> line);
  const std::vector<std::pair<std::string, uint16_t>>& getAnchors() const { return anchorData; }
};

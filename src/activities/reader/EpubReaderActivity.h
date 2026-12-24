#pragma once
#include <Epub.h>
#include <Epub/FootnoteEntry.h>
#include <Epub/Section.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

#include "BookmarkEntry.h"
#include "EpubReaderMenuActivity.h"
#include "ReaderResumeState.h"
#include "activities/Activity.h"
#if defined(IDLE_CHAPTER_CANCEL_WINDOW_MS)
#include "util/IdleChapterTestPause.h"
#endif

class EpubReaderActivity final : public Activity {
  ReaderResumeState resumeState;
  void rememberBookOnceRendered();
#if defined(IDLE_IMAGE_PREFETCH_TEST)
  std::atomic<uint32_t> idleRenderReady{0};
  std::atomic<uint32_t> idleRenderEpoch{0};
  uint32_t idleSeenEpoch = 0;
  uint32_t idleLastInput = 0;
  size_t idleElement = 0;
  bool idlePageDone = false;
  void prefetchIdleImage();
#endif
#if defined(IDLE_CHAPTER_BUILD)
  std::atomic<uint32_t> chapterRenderReady{0};
  uint32_t chapterLastInput = 0;
  uint16_t chapterViewportWidth = 0, chapterViewportHeight = 0;
  std::unique_ptr<Section> idleChapter;
  bool chapterCancelled = false;
#if defined(IDLE_CHAPTER_CANCEL_WINDOW_MS)
  IdleChapterTestPause chapterTestPause;
#endif
  void prefetchIdleChapter();
#endif
  std::shared_ptr<Epub> epub;
  std::unique_ptr<Section> section = nullptr;
  int currentSpineIndex = 0;
  int nextPageNumber = 0;
  // A failed speculative build must not be retried on every redraw of the
  // penultimate page.  The normal foreground load still gets its own attempt.
  int lastSilentIndexAttemptedSpineIndex = -1;
  std::optional<uint16_t> pendingPageJump;
  // Set when navigating to a footnote href with a fragment (e.g. #note1).
  // Cleared on the next render after the new section loads and resolves it to a page.
  std::string pendingAnchor;
  int pagesUntilFullRefresh = 0;
  int cachedSpineIndex = 0;
  int cachedChapterTotalPageCount = 0;
  unsigned long lastPageTurnTime = 0UL;
  unsigned long pageTurnDuration = 0UL;
  // Signals that the next render should reposition within the newly loaded section
  // based on a cross-book percentage jump.
  bool pendingPercentJump = false;
  // Normalized 0.0-1.0 progress within the target spine item, computed from book percentage.
  float pendingSpineProgress = 0.0f;
  bool pendingScreenshot = false;
  bool skipNextButtonCheck = false;  // Skip button processing for one frame after subactivity exit
  bool automaticPageTurnActive = false;
  bool verticalMode = false;  // resolved effective writing mode for current book
  enum class RubyAdjustAxis : uint8_t { X, Y };
  bool rubyAdjustActive = false;
  bool rubyAdjustIgnoreOpeningRelease = false;
  bool rubyAdjustChanged = false;
  bool currentPageBookmarked = false;
  bool restoreGlobalReaderSettingsOnExit = false;
  uint64_t activeBookFingerprint = 0;
  enum class BookmarkNotice : uint8_t { NONE, ADDED, REMOVED, LIMIT };
  BookmarkNotice bookmarkNotice = BookmarkNotice::NONE;
  std::vector<BookmarkEntry> cachedBookmarks;

  // Footnote support
  std::vector<FootnoteEntry> currentPageFootnotes;
  struct SavedPosition {
    int spineIndex;
    int pageNumber;
  };
  static constexpr int MAX_FOOTNOTE_DEPTH = 3;
  SavedPosition savedPositions[MAX_FOOTNOTE_DEPTH] = {};
  int footnoteDepth = 0;

  void renderContents(std::unique_ptr<Page> page, int orientedMarginTop, int orientedMarginRight,
                      int orientedMarginBottom, int orientedMarginLeft);
  void renderStatusBar() const;
  void renderRubyAdjustOverlay() const;
  void silentIndexNextChapterIfNeeded(uint16_t viewportWidth, uint16_t viewportHeight);
  bool saveProgress(int spineIndex, int currentPage, int pageCount, bool isFinished = false, int percent = -1);
  int calculateBookPercent(int currentPage, int pageCount) const;
  // Jump to a percentage of the book (0-100), mapping it to spine and page.
  void jumpToPercent(int percent);
  void jumpToBookProgress(float progress);
  void invalidateSectionPreservingPosition();
  // Reflow position is valid only until the user navigates explicitly.
  void clearDeferredReposition();
  void onReaderMenuBack(uint8_t orientation);
  void onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action);
  void applyOrientation(uint8_t orientation);
  void enterRubyAdjustMode();
  void exitRubyAdjustMode();
  void adjustRubyOffset(RubyAdjustAxis axis, int delta);
  bool saveBookDirectionFields(uint16_t fields);
  bool saveBookGlobalField(uint16_t field);
  bool saveGlobalTextAntiAliasing();
  void restoreActiveBookOverride();
  void toggleAutoPageTurn(uint8_t selectedPageTurnOption);
  void pageTurn(bool isForwardTurn);
  void pregenerateCache();
  // Footnote navigation
  void navigateToHref(const std::string& href, bool savePosition = false);
  void restoreSavedPosition();
  void loadCachedBookmarks();
  void toggleBookmark();
  void updateBookmarkFlag();

 public:
  explicit EpubReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Epub> epub,
                              const bool restoreGlobalReaderSettingsOnExit = false,
                              const uint64_t activeBookFingerprint = 0)
      : Activity("EpubReader", renderer, mappedInput),
        epub(std::move(epub)),
        restoreGlobalReaderSettingsOnExit(restoreGlobalReaderSettingsOnExit),
        activeBookFingerprint(activeBookFingerprint) {}
#if defined(IDLE_IMAGE_PREFETCH_TEST) || defined(IDLE_CHAPTER_BUILD)
  void requestUpdate(bool immediate = false) override {
#if defined(IDLE_IMAGE_PREFETCH_TEST)
    idleRenderReady.store(0);
#endif
#if defined(IDLE_CHAPTER_BUILD)
    chapterRenderReady.store(0);
#endif
    Activity::requestUpdate(immediate);
  }
#endif
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  bool acceptsRemotePages() const override { return true; }
  bool isReaderActivity() const override { return true; }
  bool supportsLandscape() const override { return true; }
};

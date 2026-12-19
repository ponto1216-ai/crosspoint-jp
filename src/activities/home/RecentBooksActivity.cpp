#include "RecentBooksActivity.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "MappedInputManager.h"
#include "ReadingHistoryStore.h"
#include "ReadingStatusHelper.h"
#include "RecentBooksStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/CacheStatusIcon.h"
#include "components/UITheme.h"
#include "components/UiLayout.h"
#include "fontIds.h"

namespace {
constexpr unsigned long GO_HOME_MS = 1000;
constexpr int CACHE_STATUS_ICON_RADIUS = 7;
constexpr int HISTORY_MENU_ITEM_COUNT = 2;
constexpr int HISTORY_DELETE_HOLD_MS = 700;
constexpr uint32_t MIN_VALID_UNIX_TIME = 1704067200;  // 2024-01-01
constexpr StrId WEEKDAY_IDS[] = {StrId::STR_SUN, StrId::STR_MON, StrId::STR_TUE, StrId::STR_WED,
                                 StrId::STR_THU, StrId::STR_FRI, StrId::STR_SAT};
constexpr const char* ENGLISH_MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
constexpr StrId HISTORY_MENU_TITLES[] = {StrId::STR_BOOK_HISTORY, StrId::STR_READING_METER};
constexpr StrId HISTORY_MENU_DESCRIPTIONS[] = {StrId::STR_BOOK_HISTORY_DESC, StrId::STR_READING_METER_DESC};
constexpr UIIcon HISTORY_MENU_ICONS[] = {UIIcon::Recent, UIIcon::Library};

bool usesCompactMeterLayout() { return gpio.deviceIsX3() || gpio.deviceIsX4Classic(); }

Epub::CacheGenerationStatus fromCachedBookStatus(const CachedBookStatus status) {
  switch (status) {
    case CachedBookStatus::Resumable:
      return Epub::CacheGenerationStatus::Resumable;
    case CachedBookStatus::Complete:
      return Epub::CacheGenerationStatus::Complete;
    default:
      return Epub::CacheGenerationStatus::NotGenerated;
  }
}

std::string formatDuration(const uint32_t seconds) {
  const uint32_t hours = seconds / 3600;
  const uint32_t minutes = (seconds % 3600) / 60;
  if (hours == 0) return std::to_string(minutes) + tr(STR_READING_METER_MINUTES);
  return std::to_string(hours) + tr(STR_READING_METER_HOURS) + std::to_string(minutes) + tr(STR_READING_METER_MINUTES);
}

std::string formatFinishedDate(const uint32_t finishedAt) {
  if (finishedAt < MIN_VALID_UNIX_TIME) return "";
  const time_t timestamp = static_cast<time_t>(finishedAt);
  struct tm localTime{};
  localtime_r(&timestamp, &localTime);
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d/%02d/%02d", localTime.tm_year + 1900, localTime.tm_mon + 1, localTime.tm_mday);
  return buf;
}

std::string formatStreakValue(const ReadingHistorySummary& summary) {
  std::string text = std::to_string(summary.currentStreakDays) + tr(STR_READING_METER_DAYS_UNIT);
  if (summary.longestStreakDays > 0) {
    text += " (" + std::string(tr(STR_READING_METER_BEST)) + " " + std::to_string(summary.longestStreakDays) +
            tr(STR_READING_METER_DAYS_UNIT) + ")";
  }
  return text;
}

std::string formatMonthLabel(const uint8_t month) {
  if (month < 1 || month > 12) return "";
  const char* unit = tr(STR_READING_METER_MONTH_UNIT);
  if (unit && unit[0] != '\0') return std::to_string(month) + unit;
  return ENGLISH_MONTHS[month - 1];
}

std::string formatCompactDuration(const uint32_t seconds) {
  if (seconds >= 3600) {
    const uint32_t hours = (seconds + 1800) / 3600;
    return std::to_string(hours) + tr(STR_READING_METER_HOURS);
  }
  const uint32_t minutes = std::max<uint32_t>(1, seconds / 60);
  return std::to_string(minutes) + tr(STR_READING_METER_MINUTES);
}

void drawHeatmapCell(GfxRenderer& renderer, const int x, const int y, const int size, const uint8_t level) {
  if (level == ReadingHistorySummary::HEATMAP_FUTURE || size <= 0) return;
  if (level >= 3) {
    renderer.fillRect(x, y, size, size, true);
    return;
  }
  renderer.drawRect(x, y, size, size, true);
  if (level == 0) return;
  for (int py = 1; py < size - 1; ++py) {
    for (int px = 1; px < size - 1; ++px) {
      const bool ink = level == 1 ? ((px % 2 == 0) && (py % 2 == 0)) : (((px + py) & 1) == 0);
      if (ink) renderer.drawPixel(x + px, y + py, true);
    }
  }
}
}  // namespace

void RecentBooksActivity::loadMeterData() {
  meterSummary = READING_HISTORY.getSummary();
  finishedBooks = READING_HISTORY.getFinishedBooks();
  meterSummaryLoaded = true;
}

bool RecentBooksActivity::hasMeterTrendsPage() const { return meterSummary.hasCalendarTime; }

int RecentBooksActivity::finishedBooksPerPage() const {
  const auto layout = UiLayout::from(renderer);
  const auto& metrics = UITheme::getInstance().getMetrics();
  const bool portraitInverted = renderer.getOrientation() == GfxRenderer::Orientation::PortraitInverted;
  const int topHintGutter = portraitInverted ? metrics.buttonHintsHeight + metrics.verticalSpacing : 0;
  const int headerY = layout.content.y + metrics.topPadding + topHintGutter;
  const int bottomHints = layout.landscape ? 0 : metrics.buttonHintsHeight + metrics.verticalSpacing;
  const int contentTop = headerY + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = layout.content.y + layout.content.height - bottomHints - contentTop;
  const int listTop = contentTop + 42;
  const int lineHeight = std::max(18, renderer.getLineHeight(UI_10_FONT_ID));
  const int rowHeight = lineHeight * 2 + 12;
  const int availableHeight = std::max(rowHeight, contentTop + contentHeight - listTop);
  return std::max(1, availableHeight / rowHeight);
}

void RecentBooksActivity::loadRecentBooks() {
  recentBooks.clear();
  bookStatuses.clear();
  bookCacheStatuses.clear();
  bookDetailsLoaded.clear();
  loadBookListStatusIndex("/.crosspoint", bookListStatusIndex);
  const auto& books = READING_HISTORY.getBooks();
  recentBooks.reserve(books.size());
  bookStatuses.reserve(books.size());
  bookCacheStatuses.reserve(books.size());
  bookDetailsLoaded.reserve(books.size());

  for (const auto& book : books) {
    if (book.seconds == 0) continue;
    recentBooks.push_back({book.path, book.title, book.author, "", book.bookId});
    bookStatuses.push_back(book.finished ? ReadingStatus::Finished : ReadingStatus::Reading);
    bookCacheStatuses.push_back(Epub::CacheGenerationStatus::NotGenerated);
    bookDetailsLoaded.push_back(false);
  }
}

void RecentBooksActivity::loadVisibleBookDetails(const int pageStart, const int pageItems) {
  const int pageEnd = std::min(static_cast<int>(recentBooks.size()), pageStart + pageItems);
  for (int index = pageStart; index < pageEnd; ++index) {
    if (bookDetailsLoaded[index]) continue;
    const auto& book = recentBooks[index];
    if (FsHelpers::hasEpubExtension(book.path)) {
      ReadingStatus indexedReadingStatus = ReadingStatus::Unread;
      CachedBookStatus indexedCacheStatus = CachedBookStatus::Unknown;
      static const std::vector<std::string> unusedCacheEntries;
      if (getBookListStatusFromIndex(book.path, unusedCacheEntries, bookListStatusIndex, indexedReadingStatus,
                                     indexedCacheStatus) &&
          indexedCacheStatus != CachedBookStatus::Unknown) {
        bookCacheStatuses[index] = fromCachedBookStatus(indexedCacheStatus);
      } else {
        bookCacheStatuses[index] = Epub(book.path, "/.crosspoint").getCacheGenerationStatus();
      }
    }
    bookDetailsLoaded[index] = true;
  }
}

void RecentBooksActivity::onEnter() {
  Activity::onEnter();

  selectorIndex = 0;
  menuIndex = 0;
  screen = Screen::Menu;
  meterPage = MeterPage::Overview;
  booksLoaded = false;
  meterSummaryLoaded = false;
  deleteMode = DeleteMode::None;
  ignoreDeleteOpeningRelease = false;
  requestUpdate();
}

void RecentBooksActivity::onExit() {
  Activity::onExit();
  recentBooks.clear();
  bookStatuses.clear();
  bookCacheStatuses.clear();
  bookDetailsLoaded.clear();
  bookListStatusIndex.clear();
  finishedBooks.clear();
  booksLoaded = false;
  meterSummaryLoaded = false;
}

void RecentBooksActivity::loop() {
  const int pageItems = UITheme::getInstance().getNumberOfItemsPerPage(renderer, true, false, true, true);

  if (screen == Screen::Books && deleteMode != DeleteMode::None) {
    if (ignoreDeleteOpeningRelease) {
      if (!mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
          !mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        ignoreDeleteOpeningRelease = false;
      }
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      bool deleted = false;
      const bool deletingAll = deleteMode == DeleteMode::All;
      if (deletingAll) {
        deleted = READING_HISTORY.clearAll();
      } else if (selectorIndex < recentBooks.size()) {
        const auto book = recentBooks[selectorIndex];
        deleted = READING_HISTORY.removeBook(book.path, book.bookId);
      }
      deleteMode = DeleteMode::None;
      if (deleted) {
        loadRecentBooks();
        meterSummaryLoaded = false;
        if (deletingAll) {
          selectorIndex = 0;
        } else if (selectorIndex >= recentBooks.size() && selectorIndex > 0) {
          --selectorIndex;
        }
      }
      requestUpdate();
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      deleteMode = DeleteMode::None;
      requestUpdate();
    }
    return;
  }

  if (screen == Screen::Books && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() >= HISTORY_DELETE_HOLD_MS && selectorIndex < recentBooks.size()) {
    deleteMode = DeleteMode::One;
    ignoreDeleteOpeningRelease = true;
    requestUpdate();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (screen == Screen::Menu) {
      screen = menuIndex == 0 ? Screen::Books : Screen::Meter;
      if (screen == Screen::Books && !booksLoaded) {
        loadRecentBooks();
        booksLoaded = true;
      } else if (screen == Screen::Meter && !meterSummaryLoaded) {
        loadMeterData();
      }
      meterPage = MeterPage::Overview;
      requestUpdate();
      return;
    }
    if (screen == Screen::Books && selectorIndex == recentBooks.size() && !recentBooks.empty()) {
      deleteMode = DeleteMode::All;
      requestUpdate();
      return;
    }
    if (screen == Screen::Books && !recentBooks.empty() && selectorIndex < recentBooks.size()) {
      LOG_DBG("RBA", "Selected recent book: %s", recentBooks[selectorIndex].path.c_str());
      onSelectBook(recentBooks[selectorIndex].path);
      return;
    }
    if (screen == Screen::Meter && meterPage == MeterPage::Overview && usesCompactMeterLayout() &&
        !meterSummary.hasCalendarTime) {
      // These devices can start without calendar time. Let the reader recover calendar-based
      // statistics directly from the screen that explains why they are absent.
      startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                             [this](const ActivityResult&) {
                               loadMeterData();
                               meterPage = MeterPage::Overview;
                               requestUpdate();
                             });
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (screen != Screen::Menu) {
      screen = Screen::Menu;
      requestUpdate();
      return;
    }
    onGoHome();
  }

  if (screen == Screen::Meter) {
    // Keep the Reading Meter to 3 pages when calendar time is available
    // (Overview -> Trends [12-week heatmap + 6-month bars] -> Finished) and
    // 2 pages when clock time is unavailable (Overview -> Finished).
    const bool hasTrends = hasMeterTrendsPage();
    buttonNavigator.onNextRelease([this, hasTrends] {
      if (meterPage == MeterPage::Overview) {
        meterPage = hasTrends ? MeterPage::Trends : MeterPage::Finished;
        requestUpdate();
      } else if (meterPage == MeterPage::Trends) {
        meterPage = MeterPage::Finished;
        requestUpdate();
      }
    });
    buttonNavigator.onPreviousRelease([this, hasTrends] {
      if (meterPage == MeterPage::Finished) {
        meterPage = hasTrends ? MeterPage::Trends : MeterPage::Overview;
        requestUpdate();
      } else if (meterPage == MeterPage::Trends) {
        meterPage = MeterPage::Overview;
        requestUpdate();
      }
    });
    return;
  }

  const int listSize = screen == Screen::Menu ? HISTORY_MENU_ITEM_COUNT : static_cast<int>(recentBooks.size()) + 1;
  size_t& selectedIndex = screen == Screen::Menu ? menuIndex : selectorIndex;

  buttonNavigator.onNextRelease([&selectedIndex, listSize, this] {
    selectedIndex = ButtonNavigator::nextIndex(static_cast<int>(selectedIndex), listSize);
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([&selectedIndex, listSize, this] {
    selectedIndex = ButtonNavigator::previousIndex(static_cast<int>(selectedIndex), listSize);
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([&selectedIndex, listSize, pageItems, this] {
    selectedIndex = ButtonNavigator::nextPageIndex(static_cast<int>(selectedIndex), listSize, pageItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([&selectedIndex, listSize, pageItems, this] {
    selectedIndex = ButtonNavigator::previousPageIndex(static_cast<int>(selectedIndex), listSize, pageItems);
    requestUpdate();
  });
}

void RecentBooksActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto layout = UiLayout::from(renderer);
  const auto& metrics = UITheme::getInstance().getMetrics();
  const bool portraitInverted = renderer.getOrientation() == GfxRenderer::Orientation::PortraitInverted;
  const int topHintGutter = portraitInverted ? metrics.buttonHintsHeight + metrics.verticalSpacing : 0;
  const int headerY = layout.content.y + metrics.topPadding + topHintGutter;
  const int bottomHints = layout.landscape ? 0 : metrics.buttonHintsHeight + metrics.verticalSpacing;
  const int centerOffset = layout.content.x + layout.content.width / 2 - renderer.getScreenWidth() / 2;
  const auto drawCentered = [&](const int fontId, const int y, const char* text,
                                const EpdFontFamily::Style style = EpdFontFamily::REGULAR) {
    renderer.drawCenteredTextOffset(fontId, y, text, true, centerOffset, style);
  };

  GUI.drawHeader(renderer, Rect{layout.content.x, headerY, layout.content.width, metrics.headerHeight},
                 tr(STR_READING_HISTORY));
  const int contentTop = headerY + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = layout.content.y + layout.content.height - bottomHints - contentTop;

  if (screen == Screen::Menu) {
    // Keep the same two-line row rhythm as the file-transfer chooser.  Lyra
    // also uses the icons here, while the Classic theme preserves its simple list style.
    GUI.drawList(
        renderer, Rect{layout.content.x, contentTop, layout.content.width, contentHeight}, HISTORY_MENU_ITEM_COUNT,
        menuIndex, [](int index) { return std::string(I18N.get(HISTORY_MENU_TITLES[index])); },
        [](int index) { return std::string(I18N.get(HISTORY_MENU_DESCRIPTIONS[index])); },
        [](int index) { return HISTORY_MENU_ICONS[index]; });
  } else if (screen == Screen::Meter && meterPage == MeterPage::Finished) {
    const size_t visibleCount = std::min(finishedBooks.size(), static_cast<size_t>(finishedBooksPerPage()));
    std::string heading = std::string(tr(STR_READING_METER_FINISHED)) + " (";
    if (visibleCount < finishedBooks.size()) {
      heading += std::to_string(visibleCount) + "/";
    }
    heading += std::to_string(finishedBooks.size()) + tr(STR_READING_METER_BOOKS_UNIT) + ")";
    drawCentered(UI_12_FONT_ID, contentTop + 4, heading.c_str());

    const int lineHeight = std::max(18, renderer.getLineHeight(UI_10_FONT_ID));
    if (finishedBooks.empty()) {
      drawCentered(UI_10_FONT_ID, contentTop + contentHeight / 2 - lineHeight / 2,
                   tr(STR_READING_METER_NO_FINISHED_BOOKS));
    } else {
      const int rowLeft = layout.content.x + metrics.contentSidePadding + 8;
      const int rowRight = layout.content.x + layout.content.width - metrics.contentSidePadding - 8;
      const int rowWidth = std::max(40, rowRight - rowLeft);
      const int listTop = contentTop + 42;
      const int rowHeight = lineHeight * 2 + 12;
      for (size_t index = 0; index < visibleCount; ++index) {
        const auto& book = finishedBooks[index];
        const int rowY = listTop + static_cast<int>(index) * rowHeight;
        renderer.drawLine(rowLeft, rowY, rowRight, rowY);

        const std::string title = renderer.truncatedText(UI_10_FONT_ID, book.title.c_str(), rowWidth);
        renderer.drawText(UI_10_FONT_ID, rowLeft, rowY + 4, title.c_str());

        const int metaY = rowY + 4 + lineHeight + 2;
        const std::string dateText = formatFinishedDate(book.finishedAt);
        const std::string durationText =
            book.seconds >= 60 ? formatDuration(book.seconds) : (dateText.empty() ? formatDuration(book.seconds) : "");
        if (!dateText.empty()) {
          renderer.drawText(UI_10_FONT_ID, rowLeft, metaY, dateText.c_str());
        }
        if (!durationText.empty()) {
          const int durationWidth = renderer.getTextWidth(UI_10_FONT_ID, durationText.c_str());
          renderer.drawText(UI_10_FONT_ID, rowRight - durationWidth, metaY, durationText.c_str());
        }
      }
      const int bottomLineY = listTop + static_cast<int>(visibleCount) * rowHeight;
      if (bottomLineY < contentTop + contentHeight) {
        renderer.drawLine(rowLeft, bottomLineY, rowRight, bottomLineY);
      }
    }
  } else if (screen == Screen::Meter && meterPage == MeterPage::Trends && meterSummary.hasCalendarTime) {
    const auto& summary = meterSummary;
    drawCentered(UI_12_FONT_ID, contentTop + 4, tr(STR_READING_METER_TRENDS));

    const int areaLeft = layout.content.x + metrics.contentSidePadding + 8;
    const int areaRight = layout.content.x + layout.content.width - metrics.contentSidePadding - 8;
    const int areaWidth = std::max(120, areaRight - areaLeft);
    const int bodyTop = contentTop + 40;
    const int bodyHeight = std::max(160, contentTop + contentHeight - bodyTop);

    const auto drawHeatmapBlock = [&](const int left, const int top, const int width, const int height) {
      renderer.drawText(UI_10_FONT_ID, left, top, tr(STR_READING_METER_ACTIVITY_12W), true, EpdFontFamily::BOLD);
      constexpr int legendSize = 10;
      constexpr int legendGap = 4;
      const int legendTotalW = 4 * legendSize + 3 * legendGap;
      const int legendX = left + width - legendTotalW;
      const int legendY = top + 5;
      for (uint8_t lvl = 0; lvl < 4; ++lvl) {
        drawHeatmapCell(renderer, legendX + lvl * (legendSize + legendGap), legendY, legendSize, lvl);
      }

      const int weekdayLabelW = 24;
      const int monthLabelY = top + 24;
      const int gridTop = top + 46;
      const int availGridW = std::max(120, width - weekdayLabelW);
      const int availGridH = std::max(70, top + height - gridTop);
      const int cellStep = std::clamp(std::min(availGridW / static_cast<int>(ReadingHistorySummary::HEATMAP_WEEKS),
                                               availGridH / 7),
                                      12, 24);
      const int cellGap = cellStep >= 18 ? 4 : 3;
      const int cellSize = std::max(8, cellStep - cellGap);
      const int totalGridW = static_cast<int>(ReadingHistorySummary::HEATMAP_WEEKS) * cellStep - cellGap;
      const int gridLeft = left + weekdayLabelW + std::max(0, (availGridW - totalGridW) / 2);

      // Show Mon / Wed / Fri labels along the left edge (Monday-first rows 0..6).
      static constexpr int kLabeledRows[3] = {0, 2, 4};
      static constexpr int kWeekdayIdx[3] = {1, 3, 5};
      for (int i = 0; i < 3; ++i) {
        const char* label = I18N.get(WEEKDAY_IDS[kWeekdayIdx[i]]);
        const int rowY = gridTop + kLabeledRows[i] * cellStep + std::max(0, (cellSize - 16) / 2);
        renderer.drawText(UI_10_FONT_ID, left, rowY, label);
      }

      int lastMonthLabelEndX = -1000;
      for (size_t week = 0; week < ReadingHistorySummary::HEATMAP_WEEKS; ++week) {
        const int colX = gridLeft + static_cast<int>(week) * cellStep;
        const uint8_t month = summary.heatmapWeekMonths[week];
        const bool monthChanged = week == 0 || month != summary.heatmapWeekMonths[week - 1];
        if (monthChanged && month >= 1 && month <= 12) {
          const std::string mLabel = formatMonthLabel(month);
          const int mWidth = renderer.getTextWidth(UI_10_FONT_ID, mLabel.c_str());
          if (colX >= lastMonthLabelEndX + 6 && colX + mWidth <= left + width) {
            renderer.drawText(UI_10_FONT_ID, colX, monthLabelY, mLabel.c_str());
            lastMonthLabelEndX = colX + mWidth;
          }
        }
        for (int dow = 0; dow < 7; ++dow) {
          const uint8_t level = summary.heatmapLevels[week * 7 + static_cast<size_t>(dow)];
          drawHeatmapCell(renderer, colX, gridTop + dow * cellStep, cellSize, level);
        }
      }
      return gridTop + 7 * cellStep - cellGap;
    };

    const auto drawMonthlyBlock = [&](const int left, const int top, const int width, const int height) {
      renderer.drawText(UI_10_FONT_ID, left, top, tr(STR_READING_METER_MONTHLY_6M), true, EpdFontFamily::BOLD);
      const int valLineH = std::max(18, renderer.getLineHeight(UI_10_FONT_ID));
      constexpr int valBarGap = 6;
      const int valueTop = top + 28;
      const int barTop = valueTop + valLineH + valBarGap;
      const int baselineY = top + height - 26;
      const int barAreaH = std::max(36, baselineY - barTop);

      uint32_t maxMonthSec = 0;
      for (const uint32_t s : summary.recentMonthSeconds) maxMonthSec = std::max(maxMonthSec, s);

      renderer.drawLine(left, baselineY, left + width, baselineY);
      const int colCount = static_cast<int>(ReadingHistorySummary::MONTHLY_BAR_COUNT);
      const int colWidth = std::max(24, width / colCount);
      const int barWidth = std::clamp(colWidth - 18, 10, 36);
      for (int i = 0; i < colCount; ++i) {
        const int centerX = left + i * colWidth + colWidth / 2;
        const uint32_t secs = summary.recentMonthSeconds[i];
        if (maxMonthSec > 0 && secs > 0) {
          const int barH =
              std::max(3, static_cast<int>((static_cast<uint64_t>(secs) * static_cast<uint64_t>(barAreaH)) /
                                           static_cast<uint64_t>(maxMonthSec)));
          const int barY = baselineY - barH;
          renderer.fillRect(centerX - barWidth / 2, barY, barWidth, barH, true);
          const std::string valText = formatCompactDuration(secs);
          const int valW = renderer.getTextWidth(UI_10_FONT_ID, valText.c_str());
          const int valX = std::clamp(centerX - valW / 2, left, std::max(left, left + width - valW));
          renderer.drawText(UI_10_FONT_ID, valX, std::max(valueTop, barY - valLineH - valBarGap), valText.c_str());
        }
        const std::string mLabel = formatMonthLabel(summary.recentMonthNumbers[i]);
        const int mW = renderer.getTextWidth(UI_10_FONT_ID, mLabel.c_str());
        renderer.drawText(UI_10_FONT_ID, centerX - mW / 2, baselineY + 6, mLabel.c_str());
      }
    };

    if (layout.landscape) {
      const int leftColW = (areaWidth * 54) / 100;
      const int gap = 20;
      const int rightColX = areaLeft + leftColW + gap;
      const int rightColW = std::max(120, areaRight - rightColX);
      drawHeatmapBlock(areaLeft, bodyTop, leftColW, bodyHeight);
      renderer.drawLine(areaLeft + leftColW + gap / 2, bodyTop, areaLeft + leftColW + gap / 2,
                        bodyTop + bodyHeight - 8);
      drawMonthlyBlock(rightColX, bodyTop, rightColW, bodyHeight);
    } else {
      const int upperMaxH = std::min(230, (bodyHeight * 48) / 100);
      const int heatmapBottom = drawHeatmapBlock(areaLeft, bodyTop, areaWidth, upperMaxH);
      const int dividerY = heatmapBottom + 14;
      renderer.drawLine(areaLeft, dividerY, areaRight, dividerY);
      const int lowerTop = dividerY + 12;
      const int lowerHeight = std::max(110, contentTop + contentHeight - lowerTop);
      drawMonthlyBlock(areaLeft, lowerTop, areaWidth, lowerHeight);
    }
  } else if (screen == Screen::Meter) {
    const auto& summary = meterSummary;
    const bool hasCalendarTime = summary.hasCalendarTime;
    drawCentered(UI_12_FONT_ID, contentTop + 4, tr(STR_READING_METER));
    const bool compactMeter = usesCompactMeterLayout() || layout.landscape;
    if (compactMeter) {
      const int rowLeft = layout.content.x + metrics.contentSidePadding + 8;
      const int rowRight = layout.content.x + layout.content.width - metrics.contentSidePadding - 8;
      const auto drawOverviewRowIn = [&](const int left, const int right, const int y, const char* label,
                                         const std::string& value) {
        renderer.drawLine(left, y - 8, right, y - 8);
        renderer.drawText(UI_10_FONT_ID, left, y, label);
        const int valueWidth = renderer.getTextWidth(UI_10_FONT_ID, value.c_str());
        renderer.drawText(UI_10_FONT_ID, right - valueWidth, y, value.c_str());
      };
      const auto drawTopBooksIn = [&](const int left, const int right, const int topY, const int maxBottomY,
                                      const int limit) {
        if (summary.topBookCount == 0 || topY + 52 > maxBottomY) return;
        renderer.drawText(UI_10_FONT_ID, left, topY, tr(STR_READING_METER_TOP_BOOKS), true, EpdFontFamily::BOLD);
        const int fitCount = std::max(0, (maxBottomY - (topY + 26)) / 30);
        const int maxBooks = std::min<int>({limit, static_cast<int>(summary.topBookCount), fitCount});
        for (int index = 0; index < maxBooks; ++index) {
          const auto& book = summary.topBooks[index];
          const std::string value = formatDuration(book.seconds);
          const int valueWidth = renderer.getTextWidth(UI_10_FONT_ID, value.c_str());
          const auto title =
              renderer.truncatedText(UI_10_FONT_ID, book.title.c_str(), std::max(40, right - left - valueWidth - 14));
          const int y = topY + 26 + index * 30;
          renderer.drawText(UI_10_FONT_ID, left, y, title.c_str());
          renderer.drawText(UI_10_FONT_ID, right - valueWidth, y, value.c_str());
        }
      };
      const auto drawWeeklyGraphIn = [&](const int left, const int right, const int topY, const int graphHeight) {
        const int graphWidth = std::max(84, right - left);
        const int barTop = topY + 24;
        const int baselineY = barTop + graphHeight;
        uint32_t maximum = 0;
        for (const auto seconds : summary.recentDaySeconds) maximum = std::max(maximum, seconds);
        renderer.drawText(UI_10_FONT_ID, left, topY, tr(STR_READING_METER_LAST_7_DAYS), true, EpdFontFamily::BOLD);
        renderer.drawLine(left, baselineY, left + graphWidth, baselineY);
        const int columnWidth = graphWidth / 7;
        const int barWidth = std::clamp(columnWidth - 14, 6, 26);
        for (int index = 0; index < 7; ++index) {
          const int centerX = left + index * columnWidth + columnWidth / 2;
          if (maximum > 0 && summary.recentDaySeconds[index] > 0) {
            const int barHeight =
                std::max(3, static_cast<int>((static_cast<uint64_t>(summary.recentDaySeconds[index]) *
                                              static_cast<uint64_t>(graphHeight)) /
                                             static_cast<uint64_t>(maximum)));
            renderer.fillRect(centerX - barWidth / 2, baselineY - barHeight, barWidth, barHeight, true);
          }
          const char* label = I18N.get(WEEKDAY_IDS[summary.recentDayWeekdays[index]]);
          const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, label);
          renderer.drawText(UI_10_FONT_ID, centerX - textWidth / 2, baselineY + 6, label);
        }
        return baselineY + 28;
      };

      const std::string primaryLabel = hasCalendarTime ? tr(STR_READING_METER_WEEK) : tr(STR_READING_METER_TOTAL);
      const uint32_t primarySeconds = hasCalendarTime ? summary.weekSeconds : summary.totalSeconds;
      const std::string books = std::to_string(summary.bookCount) + tr(STR_READING_METER_BOOKS_UNIT);
      const std::string finished = std::to_string(summary.finishedBookCount) + tr(STR_READING_METER_BOOKS_UNIT);

      if (layout.landscape) {
        const int totalW = std::max(200, rowRight - rowLeft);
        const int leftColRight = rowLeft + (totalW * 50) / 100;
        const int rightColLeft = leftColRight + 20;
        const int leftCenterOffset = rowLeft + (leftColRight - rowLeft) / 2 - renderer.getScreenWidth() / 2;
        renderer.drawCenteredTextOffset(UI_10_FONT_ID, contentTop + 40, primaryLabel.c_str(), true, leftCenterOffset);
        renderer.drawCenteredTextOffset(UI_12_FONT_ID, contentTop + 64, formatDuration(primarySeconds).c_str(), true,
                                        leftCenterOffset, EpdFontFamily::BOLD);
        int rowY = contentTop + 108;
        if (hasCalendarTime) {
          drawOverviewRowIn(rowLeft, leftColRight, rowY, tr(STR_READING_METER_TODAY),
                            formatDuration(summary.todaySeconds));
          rowY += 34;
          drawOverviewRowIn(rowLeft, leftColRight, rowY, tr(STR_READING_METER_MONTH),
                            formatDuration(summary.monthSeconds));
          rowY += 34;
          drawOverviewRowIn(rowLeft, leftColRight, rowY, tr(STR_READING_METER_STREAK), formatStreakValue(summary));
          rowY += 34;
        }
        drawOverviewRowIn(rowLeft, leftColRight, rowY, tr(STR_READING_METER_BOOKS), books);
        drawOverviewRowIn(rowLeft, leftColRight, rowY + 34, tr(STR_READING_METER_FINISHED), finished);
        renderer.drawLine(rowLeft, rowY + 62, leftColRight, rowY + 62);

        if (hasCalendarTime) {
          const int weeklyBottom = drawWeeklyGraphIn(rightColLeft, rowRight, contentTop + 40, 76);
          renderer.drawLine(rightColLeft, weeklyBottom + 6, rowRight, weeklyBottom + 6);
          drawTopBooksIn(rightColLeft, rowRight, weeklyBottom + 14, contentTop + contentHeight, 3);
        } else {
          const int rightCenterOffset = rightColLeft + (rowRight - rightColLeft) / 2 - renderer.getScreenWidth() / 2;
          renderer.drawCenteredTextOffset(UI_10_FONT_ID, contentTop + 120, tr(STR_READING_METER_TIME_UNAVAILABLE), true,
                                          rightCenterOffset);
          renderer.drawCenteredTextOffset(UI_10_FONT_ID, contentTop + 148, tr(STR_READING_METER_TIME_SYNC_HINT), true,
                                          rightCenterOffset);
        }
      } else {
        drawCentered(UI_10_FONT_ID, contentTop + 36, primaryLabel.c_str());
        drawCentered(UI_12_FONT_ID, contentTop + 58, formatDuration(primarySeconds).c_str(), EpdFontFamily::BOLD);
        int rowY = contentTop + 102;
        if (hasCalendarTime) {
          drawOverviewRowIn(rowLeft, rowRight, rowY, tr(STR_READING_METER_TODAY), formatDuration(summary.todaySeconds));
          rowY += 32;
          drawOverviewRowIn(rowLeft, rowRight, rowY, tr(STR_READING_METER_MONTH), formatDuration(summary.monthSeconds));
          rowY += 32;
          drawOverviewRowIn(rowLeft, rowRight, rowY, tr(STR_READING_METER_STREAK), formatStreakValue(summary));
          rowY += 32;
        }
        drawOverviewRowIn(rowLeft, rowRight, rowY, tr(STR_READING_METER_BOOKS), books);
        drawOverviewRowIn(rowLeft, rowRight, rowY + 32, tr(STR_READING_METER_FINISHED), finished);
        const int tableBottom = rowY + 58;
        renderer.drawLine(rowLeft, tableBottom, rowRight, tableBottom);
        if (hasCalendarTime) {
          const int weeklyBottom = drawWeeklyGraphIn(rowLeft, rowRight, tableBottom + 38, 72);
          renderer.drawLine(rowLeft, weeklyBottom + 8, rowRight, weeklyBottom + 8);
          drawTopBooksIn(rowLeft, rowRight, weeklyBottom + 16, contentTop + contentHeight, 3);
        } else {
          drawCentered(UI_10_FONT_ID, tableBottom + 32, tr(STR_READING_METER_TIME_UNAVAILABLE));
          drawCentered(UI_10_FONT_ID, tableBottom + 58, tr(STR_READING_METER_TIME_SYNC_HINT));
        }
      }
    } else {
      const auto drawBookSummary = [this, &summary, &layout, &metrics, &drawCentered, hasCalendarTime](const int topY) {
        const std::string bookCount = std::string(tr(STR_READING_METER_BOOKS)) + ": " +
                                      std::to_string(summary.bookCount) + tr(STR_READING_METER_BOOKS_UNIT);
        drawCentered(UI_10_FONT_ID, topY, bookCount.c_str());
        const std::string finishedCount = std::string(tr(STR_READING_METER_FINISHED)) + ": " +
                                          std::to_string(summary.finishedBookCount) + tr(STR_READING_METER_BOOKS_UNIT);
        drawCentered(UI_10_FONT_ID, topY + 22, finishedCount.c_str());
        int topBooksOffset = 64;
        if (hasCalendarTime) {
          const std::string streakText =
              std::string(tr(STR_READING_METER_STREAK)) + ": " + formatStreakValue(summary);
          drawCentered(UI_10_FONT_ID, topY + 44, streakText.c_str());
          topBooksOffset = 78;
        }
        const int left = layout.content.x + metrics.contentSidePadding;
        const int right = layout.content.x + layout.content.width - metrics.contentSidePadding;
        renderer.drawText(UI_10_FONT_ID, left, topY + topBooksOffset, tr(STR_READING_METER_TOP_BOOKS), true,
                          EpdFontFamily::BOLD);
        for (uint8_t index = 0; index < summary.topBookCount; ++index) {
          const auto& book = summary.topBooks[index];
          const std::string value = formatDuration(book.seconds);
          const int valueWidth = renderer.getTextWidth(UI_10_FONT_ID, value.c_str());
          const int titleWidth = layout.content.width - metrics.contentSidePadding * 2 - valueWidth - 18;
          const auto title = renderer.truncatedText(UI_10_FONT_ID, book.title.c_str(), titleWidth);
          const int y = topY + topBooksOffset + 35 + index * 38;
          renderer.drawText(UI_10_FONT_ID, left, y, title.c_str());
          renderer.drawText(UI_10_FONT_ID, right - valueWidth, y, value.c_str());
        }
      };
      if (hasCalendarTime) {
        const std::string today =
            std::string(tr(STR_READING_METER_TODAY)) + ": " + formatDuration(summary.todaySeconds);
        const std::string week = std::string(tr(STR_READING_METER_WEEK)) + ": " + formatDuration(summary.weekSeconds);
        const std::string month =
            std::string(tr(STR_READING_METER_MONTH)) + ": " + formatDuration(summary.monthSeconds);
        drawCentered(UI_10_FONT_ID, contentTop + 43, today.c_str());
        drawCentered(UI_10_FONT_ID, contentTop + 70, week.c_str());
        drawCentered(UI_10_FONT_ID, contentTop + 97, month.c_str());

        uint32_t maximum = 0;
        for (const auto seconds : summary.recentDaySeconds) maximum = std::max(maximum, seconds);
        if (maximum == 0) {
          // A large empty graph is less useful than the books that have been read
          // before this week. Keep the time summary, then bring those books closer.
          drawCentered(UI_10_FONT_ID, contentTop + 150, tr(STR_READING_METER_NO_RECENT_ACTIVITY));
          drawBookSummary(contentTop + 185);
        } else {
          const int graphLeft = layout.content.x + metrics.contentSidePadding + 18;
          const int graphWidth = layout.content.width - (metrics.contentSidePadding + 18) * 2;
          const int graphTop = contentTop + 145;
          const int graphHeight = std::max(80, std::min(170, contentHeight - 215));
          const int baselineY = graphTop + graphHeight;
          renderer.drawText(UI_10_FONT_ID, graphLeft, graphTop - 24, tr(STR_READING_METER_LAST_7_DAYS));
          renderer.drawLine(graphLeft, baselineY, graphLeft + graphWidth, baselineY);
          const int columnWidth = graphWidth / 7;
          const int barWidth = std::max(6, columnWidth - 16);
          for (int index = 0; index < 7; ++index) {
            const int centerX = graphLeft + index * columnWidth + columnWidth / 2;
            if (maximum > 0 && summary.recentDaySeconds[index] > 0) {
              const int barHeight =
                  std::max(3, static_cast<int>(summary.recentDaySeconds[index] * graphHeight / maximum));
              renderer.fillRect(centerX - barWidth / 2, baselineY - barHeight, barWidth, barHeight);
            }
            const char* label = I18N.get(WEEKDAY_IDS[summary.recentDayWeekdays[index]]);
            const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, label);
            renderer.drawText(UI_10_FONT_ID, centerX - textWidth / 2, baselineY + 12, label);
          }
          drawBookSummary(baselineY + 45);
        }
      } else {
        // X4 normally has no clock after a full power-off. Show persistent,
        // useful statistics instead of an empty daily graph.
        drawCentered(UI_10_FONT_ID, contentTop + 34, tr(STR_READING_METER_TOTAL));
        drawCentered(UI_12_FONT_ID, contentTop + 58, formatDuration(summary.totalSeconds).c_str(), EpdFontFamily::BOLD);
        drawBookSummary(contentTop + 96);
      }
      const std::string total = std::string(tr(STR_READING_METER_TOTAL)) + ": " + formatDuration(summary.totalSeconds);
      if (hasCalendarTime) drawCentered(UI_10_FONT_ID, contentTop + contentHeight - 25, total.c_str());
    }
  } else if (recentBooks.empty()) {
    renderer.drawText(UI_10_FONT_ID, layout.content.x + metrics.contentSidePadding, contentTop + 20,
                      tr(STR_NO_BOOK_HISTORY));
  } else {
    const int rowHeight = metrics.listWithSubtitleRowHeight;
    const int deleteHintHeight = renderer.getLineHeight(UI_10_FONT_ID) + metrics.verticalSpacing;
    const int listHeight = deleteMode == DeleteMode::None ? contentHeight - deleteHintHeight : contentHeight;
    const int pageItems = std::max(1, listHeight / rowHeight);
    const int pageStart = (selectorIndex / pageItems) * pageItems;
    loadVisibleBookDetails(pageStart, pageItems);

    if (deleteMode != DeleteMode::None) {
      const bool deleteAll = deleteMode == DeleteMode::All;
      drawCentered(UI_10_FONT_ID, contentTop + contentHeight / 2 - 25,
                   deleteAll ? tr(STR_CONFIRM_CLEAR_READING_HISTORY) : tr(STR_CONFIRM_DELETE_HISTORY_BOOK),
                   EpdFontFamily::BOLD);
      if (!deleteAll && selectorIndex < recentBooks.size()) {
        const auto title = renderer.truncatedText(UI_10_FONT_ID, recentBooks[selectorIndex].title.c_str(),
                                                  layout.content.width - metrics.contentSidePadding * 2);
        drawCentered(UI_10_FONT_ID, contentTop + contentHeight / 2 + 10, title.c_str());
      }
    } else {
      const int itemCount = static_cast<int>(recentBooks.size()) + 1;
      GUI.drawList(
          renderer, Rect{layout.content.x, contentTop, layout.content.width, listHeight}, itemCount, selectorIndex,
          [this](int index) {
            return index == static_cast<int>(recentBooks.size()) ? std::string(tr(STR_CLEAR_ALL_READING_HISTORY))
                                                                 : recentBooks[index].title;
          },
          [this](int index) {
            return index == static_cast<int>(recentBooks.size()) ? std::string() : recentBooks[index].author;
          },
          [this](int index) {
            return index == static_cast<int>(recentBooks.size())
                       ? UIIcon::Settings
                       : UITheme::getFileIcon(recentBooks[index].path, bookStatuses[index]);
          });
      drawCentered(UI_10_FONT_ID, contentTop + listHeight + metrics.verticalSpacing / 2,
                   tr(STR_HOLD_SELECT_TO_DELETE_HISTORY));
    }

    const int iconCenterX =
        layout.content.x + layout.content.width - metrics.contentSidePadding - CACHE_STATUS_ICON_RADIUS - 10;
    for (int index = pageStart; index < static_cast<int>(recentBooks.size()) && index < pageStart + pageItems;
         ++index) {
      if (deleteMode != DeleteMode::None) break;
      if (!FsHelpers::hasEpubExtension(recentBooks[index].path)) continue;
      const int iconCenterY = contentTop + (index - pageStart) * rowHeight + rowHeight / 2;
      const bool ink = UITheme::getInstance().getTheme().showsFileIcons() || index != selectorIndex;
      CacheStatusIcon::draw(renderer, bookCacheStatuses[index], CACHE_STATUS_ICON_RADIUS, iconCenterX, iconCenterY,
                            ink);
    }
  }

  // Help text
  const char* backLabel =
      deleteMode != DeleteMode::None ? tr(STR_CANCEL) : (screen == Screen::Menu ? tr(STR_HOME) : tr(STR_BACK));
  const bool meterTimeRecovery = screen == Screen::Meter && meterPage == MeterPage::Overview &&
                                 usesCompactMeterLayout() && !meterSummary.hasCalendarTime;
  const char* confirmLabel =
      deleteMode != DeleteMode::None
          ? tr(STR_DELETE)
          : (screen == Screen::Menu ? tr(STR_SELECT)
                                    : (meterTimeRecovery ? tr(STR_READING_METER_SYNC_TIME)
                                                         : (screen == Screen::Meter ? "" : tr(STR_OPEN))));
  const bool meterHasPrev =
      screen == Screen::Meter && (meterPage == MeterPage::Trends || meterPage == MeterPage::Finished);
  const bool meterHasNext =
      screen == Screen::Meter && (meterPage == MeterPage::Overview || meterPage == MeterPage::Trends);
  const char* previousLabel = screen == Screen::Meter ? (meterHasPrev ? tr(STR_PREVIOUS) : "") : tr(STR_DIR_UP);
  const char* nextLabel = screen == Screen::Meter ? (meterHasNext ? tr(STR_NEXT) : "") : tr(STR_DIR_DOWN);
  const auto labels = mappedInput.mapLabels(backLabel, confirmLabel, previousLabel, nextLabel);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

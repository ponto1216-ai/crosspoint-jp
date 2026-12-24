#include "FontCacheManager.h"

#include <FontDecompressor.h>
#include <Logging.h>
#include <SdCardFont.h>
#include <SdFontDiagnostics.h>

#include <cstring>

FontCacheManager::FontCacheManager(const std::map<int, EpdFontFamily>& fontMap,
                                   const std::map<int, SdCardFont*>& sdCardFonts)
    : fontMap_(fontMap), sdCardFonts_(sdCardFonts) {}

void FontCacheManager::setFontDecompressor(FontDecompressor* d) { fontDecompressor_ = d; }

// Deduplicate SdCardFont pointers: multiple fontIds may point to the same SdCardFont
// (virtual fontIds for scaled sizes). The exact-small quality build has a third
// unique pointer in addition to the body and heading bases.
// FNV-hashed fontIds may interleave in std::map iteration, so lastSeen is unreliable.
template <typename Fn>
static void forEachUniqueSdCardFont(const std::map<int, SdCardFont*>& sdCardFonts, Fn fn) {
#if defined(SD_FONT_EXACT_SMALL_BASE)
  SdCardFont* seen[3] = {nullptr, nullptr, nullptr};
#else
  SdCardFont* seen[2] = {nullptr, nullptr};
#endif
  constexpr int seenCapacity = sizeof(seen) / sizeof(seen[0]);
  int seenCount = 0;
  for (auto& [id, font] : sdCardFonts) {
    bool already = false;
    for (int i = 0; i < seenCount; i++) {
      if (seen[i] == font) {
        already = true;
        break;
      }
    }
    if (!already) {
      fn(font);
      if (seenCount < seenCapacity) seen[seenCount++] = font;
    }
  }
}

void FontCacheManager::clearCache() {
  if (fontDecompressor_) fontDecompressor_->clearCache();
  forEachUniqueSdCardFont(sdCardFonts_, [](SdCardFont* f) { f->clearCache(); });
}

void FontCacheManager::freeKernLigatureData() {
  forEachUniqueSdCardFont(sdCardFonts_, [](SdCardFont* f) { f->freeKernLigatureData(); });
}

void FontCacheManager::releaseSdFontCaches() {
  if (fontDecompressor_) fontDecompressor_->clearCache();
  forEachUniqueSdCardFont(sdCardFonts_, [](SdCardFont* f) { f->releaseResidentCaches(); });
}

void FontCacheManager::releaseSdFontVerticalGlyphs() {
  forEachUniqueSdCardFont(sdCardFonts_, [](SdCardFont* f) { f->releaseVerticalGlyphs(); });
}

void FontCacheManager::prewarmCache(int fontId, const char* utf8Text, uint8_t styleMask) {
  // SD card font prewarm path: prewarm all requested styles in one call
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    int missed = it->second->prewarm(utf8Text, styleMask);
    if (missed > 0) {
      LOG_DBG("FCM", "prewarmCache(SD): %d glyph(s) not found (styleMask=0x%02X)", missed, styleMask);
    }
    return;
  }

  // Standard compressed font prewarm path: loop over all requested styles
  if (!fontDecompressor_ || fontMap_.count(fontId) == 0) return;

  for (uint8_t i = 0; i < 4; i++) {
    if (!(styleMask & (1 << i))) continue;
    auto style = static_cast<EpdFontFamily::Style>(i);
    const EpdFontData* data = fontMap_.at(fontId).getData(style);
    if (!data || !data->groups) continue;
    int missed = fontDecompressor_->prewarmCache(data, utf8Text);
    if (missed > 0) {
      LOG_DBG("FCM", "prewarmCache: %d glyph(s) not cached for style %d", missed, i);
    }
  }
}

void FontCacheManager::logStats(const char* label) {
  if (fontDecompressor_) fontDecompressor_->logStats(label);
  forEachUniqueSdCardFont(sdCardFonts_, [label](SdCardFont* f) { f->logStats(label); });
}

void FontCacheManager::resetStats() {
  if (fontDecompressor_) fontDecompressor_->resetStats();
  forEachUniqueSdCardFont(sdCardFonts_, [](SdCardFont* f) { f->resetStats(); });
}

bool FontCacheManager::isScanning() const { return scanMode_ == ScanMode::Scanning; }

void FontCacheManager::recordText(const char* text, int fontId, EpdFontFamily::Style style) {
  const uint8_t baseStyle = static_cast<uint8_t>(style) & 0x03;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  uint32_t cpCount = 0;
  while (*p) {
    if ((*p & 0xC0) != 0x80) cpCount++;
    p++;
  }

  // Route text to the correct SdCardFont (per-font tracking for efficient prewarm)
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    SdCardFont* font = it->second;
    int idx = -1;
    for (int i = 0; i < scanPerFontCount_; i++) {
      if (scanPerFont_[i].font == font) {
        idx = i;
        break;
      }
    }
    if (idx < 0 && scanPerFontCount_ < MAX_SCAN_FONTS) {
      idx = scanPerFontCount_++;
      scanPerFont_[idx].font = font;
      scanPerFont_[idx].text.reserve(512);
    }
    if (idx >= 0) {
      scanPerFont_[idx].text += text;
      scanPerFont_[idx].styleCounts[baseStyle] += cpCount;
    }
  } else {
    // Compressed (non-SD) font path
    scanCompressedText_ += text;
    if (!hasScanCompressedFont_) {
      scanCompressedFontId_ = fontId;
      hasScanCompressedFont_ = true;
    }
    scanCompressedStyleCounts_[baseStyle] += cpCount;
  }
}

// --- PrewarmScope implementation ---

FontCacheManager::PrewarmScope::PrewarmScope(FontCacheManager& manager) : manager_(&manager) {
  manager_->scanMode_ = ScanMode::Scanning;
  manager_->resetStats();
#if defined(SD_FONT_ARENA_REUSE) && SD_FONT_ARENA_REUSE
  // Page scopes retain SD-font arenas and loaded glyph data while heap
  // headroom permits. Explicit clear/release callers keep their full-teardown
  // behavior for layout, Wi-Fi, sleep, and other heap-critical activities.
  if (manager_->fontDecompressor_) manager_->fontDecompressor_->clearCache();
  forEachUniqueSdCardFont(manager_->sdCardFonts_, [](SdCardFont* f) { f->resetPageCache(); });
#elif defined(SD_FONT_REUSE_DIAGNOSTICS) && SD_FONT_REUSE_DIAGNOSTICS
  // Keep the preceding page's SD cache until the next prewarm so the
  // diagnostic build can measure exact glyph/bitmap overlap. Compressed-font
  // cache behavior remains unchanged.
  if (manager_->fontDecompressor_) manager_->fontDecompressor_->clearCache();
#else
  manager_->clearCache();
#endif

  // Reset per-SdCardFont scan data
  for (int i = 0; i < MAX_SCAN_FONTS; i++) {
    manager_->scanPerFont_[i].font = nullptr;
    manager_->scanPerFont_[i].text.clear();
    memset(manager_->scanPerFont_[i].styleCounts, 0, sizeof(manager_->scanPerFont_[i].styleCounts));
  }
  manager_->scanPerFontCount_ = 0;

  // Reset compressed font scan data
  manager_->scanCompressedText_.clear();
  manager_->scanCompressedText_.reserve(2048);
  memset(manager_->scanCompressedStyleCounts_, 0, sizeof(manager_->scanCompressedStyleCounts_));
  manager_->hasScanCompressedFont_ = false;
  manager_->scanCompressedFontId_ = 0;
  manager_->sdPrewarmFailed_ = false;
}

void FontCacheManager::PrewarmScope::endScanAndPrewarm() {
  manager_->scanMode_ = ScanMode::None;

  // Prewarm each SD card font with only its own text (per-font tracking)
  for (int i = 0; i < manager_->scanPerFontCount_; i++) {
    auto& entry = manager_->scanPerFont_[i];
    if (entry.text.empty() || !entry.font) continue;

    uint8_t styleMask = 0;
    for (uint8_t s = 0; s < 4; s++) {
      if (entry.styleCounts[s] > 0) styleMask |= (1 << s);
    }
    if (styleMask == 0) styleMask = 1;

    // Keep a page-level trace of the requested SD font styles.  This makes
    // typography reports actionable: the renderer can distinguish an EPUB
    // whose Bold tokens were parsed correctly from a font/rendering issue.
    LOG_INF("FCM", "SD font prewarm styles=0x%02X regular=%lu bold=%lu italic=%lu boldItalic=%lu", styleMask,
            static_cast<unsigned long>(entry.styleCounts[EpdFontFamily::REGULAR]),
            static_cast<unsigned long>(entry.styleCounts[EpdFontFamily::BOLD]),
            static_cast<unsigned long>(entry.styleCounts[EpdFontFamily::ITALIC]),
            static_cast<unsigned long>(entry.styleCounts[EpdFontFamily::BOLD_ITALIC]));
    const uint32_t glyphCacheStartedAt = SD_FONT_DIAG_NOW_US();
    SD_FONT_DIAG_LOG("glyph_cache_before", styleMask);
    entry.font->prewarm(entry.text.c_str(), styleMask);
    if (entry.font->lastPrewarmFailed()) {
      manager_->sdPrewarmFailed_ = true;
    }
    SD_FONT_DIAG_LOG_AFTER("glyph_cache_after", styleMask, glyphCacheStartedAt);
    entry.text.clear();
    entry.text.shrink_to_fit();
  }

  // Prewarm compressed (non-SD) font
  if (!manager_->scanCompressedText_.empty() && manager_->hasScanCompressedFont_) {
    uint8_t styleMask = 0;
    for (uint8_t i = 0; i < 4; i++) {
      if (manager_->scanCompressedStyleCounts_[i] > 0) styleMask |= (1 << i);
    }
    if (styleMask == 0) styleMask = 1;
    manager_->prewarmCache(manager_->scanCompressedFontId_, manager_->scanCompressedText_.c_str(), styleMask);
    manager_->scanCompressedText_.clear();
    manager_->scanCompressedText_.shrink_to_fit();
  }
}

FontCacheManager::PrewarmScope::~PrewarmScope() {
  if (active_) {
    endScanAndPrewarm();  // no-op if already called (scanMode_ is already None)
#if defined(SD_FONT_ARENA_REUSE) && SD_FONT_ARENA_REUSE
    if (manager_->fontDecompressor_) manager_->fontDecompressor_->clearCache();
    forEachUniqueSdCardFont(manager_->sdCardFonts_, [](SdCardFont* f) { f->resetPageCache(); });
#elif defined(SD_FONT_REUSE_DIAGNOSTICS) && SD_FONT_REUSE_DIAGNOSTICS
    if (manager_->fontDecompressor_) manager_->fontDecompressor_->clearCache();
#else
    manager_->clearCache();
#endif
  }
}

FontCacheManager::PrewarmScope::PrewarmScope(PrewarmScope&& other) noexcept
    : manager_(other.manager_), active_(other.active_) {
  other.active_ = false;
}

FontCacheManager::PrewarmScope FontCacheManager::createPrewarmScope() { return PrewarmScope(*this); }

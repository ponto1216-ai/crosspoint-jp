#include <cstdio>
#include <cstdlib>

#include "UiFontFallback.h"
#include "cjk_ui_font_21.h"

namespace {
int failures = 0;

void expect(const bool cond, const char* msg) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++failures;
  }
}

void expectEq(const uint32_t actual, const uint32_t expected, const char* msg) {
  if (actual != expected) {
    std::fprintf(stderr, "FAIL: %s (got 0x%X, expected 0x%X)\n", msg, actual, expected);
    ++failures;
  }
}
}  // namespace

int main() {
  // 1. Table must be strictly ascending for binary search.
  for (size_t i = 1; i < UiFontFallback::kBmpFallbackTableSize; ++i) {
    expect(UiFontFallback::kBmpFallbackTable[i - 1].from < UiFontFallback::kBmpFallbackTable[i].from,
           "kBmpFallbackTable must be strictly sorted");
  }

  // 2. Every entry's source must be absent from cjk_ui_font_21.h, its target must exist,
  //    and lookupSubstitute(from) must return to.
  for (size_t i = 0; i < UiFontFallback::kBmpFallbackTableSize; ++i) {
    const auto& entry = UiFontFallback::kBmpFallbackTable[i];
    expect(!CjkUiFont21::hasCjkUiGlyph(entry.from), "fallback source unexpectedly already in built-in UI font");
    expect(CjkUiFont21::hasCjkUiGlyph(entry.to), "fallback target missing from built-in UI font");
    expect(CjkUiFont21::getCjkUiGlyphWidth(entry.to) > 0, "fallback target width must be > 0");
    expectEq(UiFontFallback::lookupSubstitute(entry.from), entry.to, "lookupSubstitute mismatch");
  }

  // 3. Supplementary entry (𠮷 -> 吉) and geta placeholder (〓).
  expectEq(UiFontFallback::lookupSubstitute(0x20BB7), 0x5409, "𠮷 -> 吉");
  expect(CjkUiFont21::hasCjkUiGlyph(0x5409), "吉 must exist in built-in UI font");
  expect(CjkUiFont21::hasCjkUiGlyph(UiFontFallback::kMissingGlyphPlaceholder), "〓 must exist in built-in UI font");
  expect(CjkUiFont21::getCjkUiGlyphWidth(UiFontFallback::kMissingGlyphPlaceholder) > 0, "〓 width must be > 0");

  // 4. Representative Aozora & common kyujitai / compatibility kanji mappings.
  expectEq(UiFontFallback::lookupSubstitute(0x6FF9), 0x58A8, "濹 -> 墨");
  expectEq(UiFontFallback::lookupSubstitute(0x9592), 0x9593, "閒 -> 間");
  expectEq(UiFontFallback::lookupSubstitute(0x63F7), 0x633F, "揷 -> 挿");
  expectEq(UiFontFallback::lookupSubstitute(0x96DE), 0x9D8F, "雞 -> 鶏");
  expectEq(UiFontFallback::lookupSubstitute(0x9C77), 0x9C10, "鱷 -> 鰐");
  expectEq(UiFontFallback::lookupSubstitute(0x9EBD), 0x9EBC, "麽 -> 麼");
  expectEq(UiFontFallback::lookupSubstitute(0x7CD3), 0x7A40, "糓 -> 穀");
  expectEq(UiFontFallback::lookupSubstitute(0x203C), 0xFF01, "‼ -> ！");
  expectEq(UiFontFallback::lookupSubstitute(0x30F7), 0x30F4, "ヷ -> ヴ");
  expectEq(UiFontFallback::lookupSubstitute(0x30F8), 0x30F4, "ヸ -> ヴ");
  expectEq(UiFontFallback::lookupSubstitute(0x9AD9), 0x9AD8, "髙 -> 高");
  expectEq(UiFontFallback::lookupSubstitute(0x5FB7), 0x5FB3, "德 -> 徳");
  expectEq(UiFontFallback::lookupSubstitute(0x9DD7), 0x9D0E, "鷗 -> 鴎");
  expectEq(UiFontFallback::lookupSubstitute(0xFA10), 0x585A, "塚 -> 塚");
  expectEq(UiFontFallback::lookupSubstitute(0xFA19), 0x795E, "神 -> 神");
  expectEq(UiFontFallback::lookupSubstitute(0xFA1B), 0x798F, "福 -> 福");

  // 5. Characters without a substitute must return 0 (handled by external font / EPD / 〓).
  expectEq(UiFontFallback::lookupSubstitute(0x5F34), 0, "弴 has no substitute");
  expectEq(UiFontFallback::lookupSubstitute(0x8788), 0, "螈 has no substitute");
  expectEq(UiFontFallback::lookupSubstitute(0x3042), 0, "あ already in UI font");
  expectEq(UiFontFallback::lookupSubstitute('A'), 0, "ASCII has no substitute");

  if (failures != 0) {
    std::fprintf(stderr, "Total failures: %d\n", failures);
    return 1;
  }
  std::printf("PASS: UiFontFallback (%zu BMP + 1 supplementary mappings, geta placeholder verified)\n",
              UiFontFallback::kBmpFallbackTableSize);
  return 0;
}

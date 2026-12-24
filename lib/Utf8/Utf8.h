#pragma once

#include <cstdint>
#include <string>
#define REPLACEMENT_GLYPH 0xFFFD

uint32_t utf8NextCodepoint(const unsigned char** string);
// Appends a Unicode codepoint to a std::string in UTF-8 encoding.
void utf8AppendCodepoint(uint32_t cp, std::string& out);
// Remove the last UTF-8 codepoint from a std::string and return the new size.
size_t utf8RemoveLastChar(std::string& str);
// Truncate string by removing N UTF-8 codepoints from the end.
void utf8TruncateChars(std::string& str, size_t numChars);

// Canonical composition for Latin and Vietnamese text. Device fonts do not
// position standalone combining marks, so compose them before layout.
std::string utf8ComposeNfc(const std::string& in);

// Truncate a raw char buffer to the last complete UTF-8 codepoint boundary.
// Returns the new length (<= len). If the buffer ends mid-sequence, the
// incomplete trailing bytes are excluded.
int utf8SafeTruncateBuffer(const char* buf, int len);

// Copy a UTF-8 string into a fixed-size char buffer without splitting
// multi-byte sequences or emitting invalid UTF-8 bytes. Always null-terminates
// when destSize > 0 and returns the number of bytes written (excluding NUL).
inline size_t utf8CopyTruncated(char* dest, size_t destSize, const char* src) {
  if (!dest || destSize == 0) return 0;
  if (!src) {
    dest[0] = '\0';
    return 0;
  }
  const size_t maxBytes = destSize - 1;
  size_t pos = 0;
  const auto* p = reinterpret_cast<const unsigned char*>(src);
  while (*p && pos < maxBytes) {
    const unsigned char c = *p;
    size_t seqLen = 1;
    if (c < 0x80) {
      seqLen = 1;
    } else if ((c & 0xE0) == 0xC0) {
      seqLen = 2;
    } else if ((c & 0xF0) == 0xE0) {
      seqLen = 3;
    } else if ((c & 0xF8) == 0xF0) {
      seqLen = 4;
    } else {
      ++p;
      continue;
    }
    bool valid = true;
    for (size_t i = 1; i < seqLen; ++i) {
      if ((p[i] & 0xC0) != 0x80) {
        valid = false;
        break;
      }
    }
    if (!valid) {
      ++p;
      continue;
    }
    if (pos + seqLen > maxBytes) break;
    for (size_t i = 0; i < seqLen; ++i) {
      dest[pos++] = static_cast<char>(p[i]);
    }
    p += seqLen;
  }
  dest[pos] = '\0';
  return pos;
}

// Returns true for CJK characters that allow line breaks on either side without hyphenation.
// Covers CJK Unified Ideographs, Hiragana, Katakana, Hangul Syllables, CJK punctuation,
// and fullwidth forms — the ranges where word boundaries are implicit per character.
inline bool utf8IsCjkBreakable(const uint32_t cp) {
  return (cp >= 0x3000 && cp <= 0x303F)        // CJK Symbols and Punctuation
         || (cp >= 0x3040 && cp <= 0x309F)     // Hiragana
         || (cp >= 0x30A0 && cp <= 0x30FF)     // Katakana
         || (cp >= 0x3400 && cp <= 0x4DBF)     // CJK Extension A
         || (cp >= 0x4E00 && cp <= 0x9FFF)     // CJK Unified Ideographs
         || (cp >= 0xAC00 && cp <= 0xD7AF)     // Hangul Syllables
         || (cp >= 0xF900 && cp <= 0xFAFF)     // CJK Compatibility Ideographs
         || (cp >= 0xFE30 && cp <= 0xFE4F)     // CJK Compatibility Forms
         || (cp >= 0xFF01 && cp <= 0xFF60)     // Fullwidth Latin / Punctuation
         || (cp >= 0xFF65 && cp <= 0xFFEF)     // Halfwidth Katakana / Hangul
         || (cp >= 0x20000 && cp <= 0x2A6DF)   // CJK Extension B
         || (cp >= 0x2A700 && cp <= 0x2B73F);  // CJK Extension C
}

// Returns true for Unicode combining diacritical marks that should not advance the cursor.
inline bool utf8IsCombiningMark(const uint32_t cp) {
  return (cp >= 0x0300 && cp <= 0x036F)      // Combining Diacritical Marks
         || (cp >= 0x1DC0 && cp <= 0x1DFF)   // Combining Diacritical Marks Supplement
         || (cp >= 0x20D0 && cp <= 0x20FF)   // Combining Diacritical Marks for Symbols
         || (cp >= 0xFE20 && cp <= 0xFE2F);  // Combining Half Marks
}

// Japanese voiced and semi-voiced sound marks. U+3099/U+309A are true
// combining marks, while the remaining forms are spacing characters that
// EPUBs sometimes use after arbitrary kana or ideographs. In vertical text,
// all six attach to the preceding character cell when one is available.
inline bool utf8IsJapaneseVoicingMark(const uint32_t cp) {
  return cp == 0x3099 || cp == 0x309A ||  // ゙ ゚ combining marks
         cp == 0x309B || cp == 0x309C ||  // ゛ ゜ spacing marks
         cp == 0xFF9E || cp == 0xFF9F;    // ﾞ ﾟ halfwidth marks
}

// 日本語仮名の濁点(U+3099)・半濁点(U+309A)をin-placeでNFC合成する。
// macOS等がNFD形式で書き込んだファイル名を正規化するために使用。
void utf8NfcNormalizeKana(std::string& str);

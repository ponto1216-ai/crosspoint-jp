#include <HalStorage.h>
#include <XtcParser.h>

#include <cassert>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

using namespace xtc;

namespace {

constexpr const char* kPath = "/book.xtc";
constexpr uint16_t kSide = 8;
constexpr uint8_t kFill = 0x55;

uint32_t payloadSize(uint32_t pageMagic) { return pageMagic == XTH_MAGIC ? kSide * ((kSide + 7) / 8) * 2 : 8; }

std::vector<uint8_t> buildBook(uint32_t containerMagic, uint32_t pageMagic) {
  XtcHeader header{};
  header.magic = containerMagic;
  header.versionMajor = 1;
  header.pageCount = 1;
  header.pageTableOffset = sizeof(XtcHeader);
  header.dataOffset = sizeof(XtcHeader) + sizeof(PageTableEntry);

  XtgPageHeader page{};
  page.magic = pageMagic;
  page.width = kSide;
  page.height = kSide;
  page.dataSize = payloadSize(pageMagic);

  PageTableEntry entry{header.dataOffset, static_cast<uint32_t>(sizeof(XtgPageHeader) + page.dataSize), kSide, kSide};

  std::vector<uint8_t> bytes(header.dataOffset + sizeof(XtgPageHeader) + page.dataSize, kFill);
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + header.pageTableOffset, &entry, sizeof(entry));
  std::memcpy(bytes.data() + header.dataOffset, &page, sizeof(page));
  return bytes;
}

PageTableEntry* firstEntry(std::vector<uint8_t>& bytes) {
  return reinterpret_cast<PageTableEntry*>(bytes.data() + sizeof(XtcHeader));
}

struct DepthCase {
  const char* name;
  uint32_t containerMagic;
  uint32_t pageMagic;
  uint8_t expectedDepth;
};

void checkDepthCase(const DepthCase& c) {
  Storage.setFile(kPath, buildBook(c.containerMagic, c.pageMagic));

  XtcParser parser;
  assert(parser.open(kPath) == XtcError::OK);
  assert(parser.getBitDepth() == c.expectedDepth);

  PageInfo info{};
  assert(parser.getPageInfo(0, info));
  assert(info.bitDepth == c.expectedDepth);

  const size_t expected = payloadSize(c.pageMagic);
  uint8_t buffer[64]{};
  assert(parser.loadPage(0, buffer, sizeof(buffer)) == expected);
  for (size_t i = 0; i < expected; i++) assert(buffer[i] == kFill);

  assert(parser.loadPage(0, buffer, expected - 1) == 0u);
  assert(parser.getLastError() == XtcError::MEMORY_ERROR);

  size_t streamed = 0;
  const XtcError status = parser.loadPageStreaming(
      0,
      [&](const uint8_t* data, size_t size, size_t offset) {
        assert(offset == streamed);
        for (size_t i = 0; i < size; i++) assert(data[i] == kFill);
        streamed += size;
      },
      3);
  assert(status == XtcError::OK);
  assert(streamed == expected);
}

}  // namespace

int main() {
  const DepthCase cases[] = {
      {"XtcWithXtgPages", XTC_MAGIC, XTG_MAGIC, 1},
      {"XtchWithXthPages", XTCH_MAGIC, XTH_MAGIC, 2},
      {"XtcWithXthPages", XTC_MAGIC, XTH_MAGIC, 2},
      {"XtchWithXtgPages", XTCH_MAGIC, XTG_MAGIC, 1},
  };
  for (const auto& c : cases) checkDepthCase(c);

  // Unknown first-page magic keeps container depth and rejects page load.
  for (const uint32_t container : {XTC_MAGIC, XTCH_MAGIC}) {
    Storage.setFile(kPath, buildBook(container, 0x12345678));
    XtcParser parser;
    assert(parser.open(kPath) == XtcError::OK);
    assert(parser.getBitDepth() == (container == XTCH_MAGIC ? 2 : 1));
    uint8_t buffer[64]{};
    assert(parser.loadPage(0, buffer, sizeof(buffer)) == 0u);
    assert(parser.getLastError() == XtcError::INVALID_MAGIC);
  }

  // First-page offset beyond file (including overflow near UINT64_MAX) keeps container depth.
  for (const uint64_t offset : {uint64_t{1} << 40, std::numeric_limits<uint64_t>::max() - 1}) {
    auto bytes = buildBook(XTC_MAGIC, XTH_MAGIC);
    firstEntry(bytes)->dataOffset = offset;
    Storage.setFile(kPath, std::move(bytes));
    XtcParser parser;
    assert(parser.open(kPath) == XtcError::OK);
    assert(parser.getBitDepth() == 1);
    uint8_t buffer[64]{};
    assert(parser.loadPage(0, buffer, sizeof(buffer)) == 0u);
  }

  // First page truncated inside magic keeps container depth.
  {
    auto bytes = buildBook(XTC_MAGIC, XTH_MAGIC);
    bytes.resize(sizeof(XtcHeader) + sizeof(PageTableEntry) + 2);
    Storage.setFile(kPath, std::move(bytes));
    XtcParser parser;
    assert(parser.open(kPath) == XtcError::OK);
    assert(parser.getBitDepth() == 1);
    uint8_t buffer[64]{};
    assert(parser.loadPage(0, buffer, sizeof(buffer)) == 0u);
  }

  std::cout << "PASS: XtcParser bit depth from pages, mismatch handling, and bounds checks\n";
  return 0;
}

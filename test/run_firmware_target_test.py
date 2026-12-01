#!/usr/bin/env python3
"""Exercise the production SD image validator for C3/S3 target rejection.

SHA primitives are stubbed: fixtures use the supported no-SHA ESP image format.
This suite checks chip, segment and XOR validation, not cryptographic integrity.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "src/network/FirmwareFlasher.cpp").read_text(encoding="utf-8")
validator = source[source.index("namespace firmware_flash {"):source.index("Result flashFromSdPath(")]
cpp = r'''
#include <algorithm>
#include <cassert>
#include <cstring>
#include <memory>
#include <vector>
#include "network/FirmwareFlasher.h"
#define LOG_ERR(...) ((void)0)
constexpr size_t SPI_FLASH_SEC_SIZE=4096;
struct mbedtls_sha256_context {};
void mbedtls_sha256_init(mbedtls_sha256_context*){}
void mbedtls_sha256_free(mbedtls_sha256_context*){}
void mbedtls_sha256_starts(mbedtls_sha256_context*,int){}
void mbedtls_sha256_update(mbedtls_sha256_context*,const uint8_t*,size_t){}
void mbedtls_sha256_finish(mbedtls_sha256_context*,uint8_t*){}
std::vector<uint8_t> image;
int closes=0;
struct HalFile {
  size_t pos=0;
  explicit operator bool() const{return true;}
  size_t fileSize() const{return image.size();}
  int read(uint8_t* dst,size_t size){
    size=std::min(size,image.size()-pos);
    std::memcpy(dst,image.data()+pos,size);pos+=size;return size;
  }
  void close(){++closes;}
};
struct {bool openFileForRead(const char*,const char*,HalFile&){return true;}} Storage;
''' + validator + r'''
} // namespace firmware_flash
void fixture(uint16_t chip){
  // One zero-filled segment; minimum supported 64 KiB image, aligned XOR byte.
  image.assign(65536,0);image[0]=0xe9;image[1]=1;
  image[12]=chip&255;image[13]=chip>>8;
  const uint32_t size=65536-32-16;
  std::memcpy(image.data()+28,&size,sizeof(size));
  image.back()=0xef;
}
int main(){
  using namespace firmware_flash;
  for(uint16_t chip : {uint16_t(5),uint16_t(9),uint16_t(0),uint16_t(0x109)}){
    fixture(chip);closes=0;
    assert(validateImageFile("test.bin",0x7e0000)==
           (chip==CONFIG_IDF_FIRMWARE_CHIP_ID?Result::OK:Result::WRONG_CHIP));
    assert(closes==1);
  }
  fixture(CONFIG_IDF_FIRMWARE_CHIP_ID);image.back()^=1;
  assert(validateImageFile("test.bin",0)==Result::BAD_CHECKSUM);
  fixture(CONFIG_IDF_FIRMWARE_CHIP_ID);image[0]=0;
  assert(validateImageFile("test.bin",0)==Result::BAD_MAGIC);
  fixture(CONFIG_IDF_FIRMWARE_CHIP_ID);image.resize(100);
  assert(validateImageFile("test.bin",0)==Result::TOO_SMALL);
  fixture(CONFIG_IDF_FIRMWARE_CHIP_ID);
  assert(validateImageFile("test.bin",100)==Result::TOO_LARGE);
}
'''
with tempfile.TemporaryDirectory(prefix="yomuka-firmware-target-") as directory:
    out = Path(directory)
    (out / "test.cpp").write_text(cpp, encoding="utf-8")
    for chip in (5, 9):
        exe = out / f"validate-{chip}"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        f"-DCONFIG_IDF_FIRMWARE_CHIP_ID={chip}", "-I" + str(root / "src"),
                        str(out / "test.cpp"), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print("PASS: C3/S3 compatible image, wrong MCU, high chip-id byte, checksum, size and magic")

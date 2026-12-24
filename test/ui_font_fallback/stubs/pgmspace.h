#pragma once

#include <cstdint>

#ifndef PROGMEM
#define PROGMEM
#endif

inline uint8_t pgm_read_byte(const void* addr) { return *static_cast<const uint8_t*>(addr); }
inline uint16_t pgm_read_word(const void* addr) { return *static_cast<const uint16_t*>(addr); }

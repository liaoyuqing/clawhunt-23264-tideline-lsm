// CRC32 (IEEE 802.3, reflected polynomial 0xEDB88320) used by WAL and SST framings.
#pragma once

#include <cstddef>
#include <cstdint>

namespace tideline {

inline uint32_t Crc32(const void* data, size_t length, uint32_t seed = 0) {
  static const uint32_t* table = [] {
    static uint32_t values[256];
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1u) != 0 ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      values[i] = c;
    }
    return values;
  }();
  uint32_t crc = ~seed;
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < length; ++i) {
    crc = table[(crc ^ bytes[i]) & 0xFFu] ^ (crc >> 8);
  }
  return ~crc;
}

}  // namespace tideline

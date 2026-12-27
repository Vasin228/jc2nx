#pragma once

#include <array>
#include <cstdint>

namespace timeshift::renderer {

// JC2 ClearF (sub_821D88F0) normalizes null rect using bound RT/DS or tiling bounds.
template <class Word, class Byte>
std::array<int32_t, 4> DefaultClearRectangle(uint32_t device, Word word, Byte byte) {
  uint32_t surface = 0;
  for (uint32_t i = 0; i < 4 && surface == 0; ++i) {
    surface = word(device + 12616 + i * 4);
  }
  if (surface == 0) {
    surface = word(device + 12632);
  }
  if (surface == 0) {
    return {0, 0, 0, 0};
  }
  const uint32_t size = word(surface + 36);
  int32_t width = ((size >> 18) & 0x3FFF) + 1;
  int32_t height = ((size >> 3) & 0x7FFF) + 1;
  const auto flags = byte(device + 10940);
  bool tiling = (flags & 0x10) != 0;
  if (!tiling && (flags & 0x20)) {
    tiling = true;
    for (uint32_t i = 0; i < 5; ++i) {
      const uint32_t bound = word(device + 12616 + 4 * i);
      if (bound && bound != word(device + 12904 + 4 * i)) {
        tiling = false;
        break;
      }
    }
  }
  if (tiling) {
    width = int32_t(word(device + 13356));
    height = int32_t(word(device + 13360));
  }
  return {0, 0, width, height};
}

}  // namespace timeshift::renderer

/**
 * @file    gpu/render/render_scale.h
 * @brief   Render resolution: host pixels per guest pixel (JC2 Switch override: 360p=1/2, 450p=5/8).
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace renut::gpu {

// Host pixels per guest pixel of a render target, and of what resolves from
// it, as one of a fixed set of ratios:
//   0: 1x   (720p)
//   1: 3/4  (540p)
//   2: 3/2  (1080p)
//   3: 2x   (1440p)
//   4: 1/2  (360p, handheld 30fps)
//   5: 4x   (shadow/AO)
//   6: 5/8  (450p, handheld balanced)
//   7: 4/3  (AO)
struct RenderScale {
  static constexpr uint32_t kCount = 8;
  static constexpr uint32_t kNumerators[kCount] = {1, 3, 3, 2, 1, 4, 5, 4};
  static constexpr uint32_t kDenominators[kCount] = {1, 4, 2, 1, 2, 1, 8, 3};

  uint32_t code = 0;

  float Factor() const { return float(kNumerators[code]) / float(kDenominators[code]); }
  bool operator==(const RenderScale &) const = default;

  int32_t Coord(int32_t guest) const {
    return int32_t(std::lround(double(guest) * kNumerators[code] / kDenominators[code]));
  }

  uint32_t Size(uint32_t guest) const {
    return std::max<uint32_t>(uint32_t(Coord(int32_t(guest))), 1u);
  }

  static bool FromRatio(uint32_t numerator, uint32_t denominator, RenderScale &out) {
    for (uint32_t c = 0; c < kCount; ++c) {
      if (uint64_t(numerator) * kDenominators[c] == uint64_t(kNumerators[c]) * denominator) {
        out.code = c;
        return true;
      }
    }
    return false;
  }

  RenderScale Times(uint32_t multiplier) const {
    RenderScale out = *this;
    FromRatio(kNumerators[code] * multiplier, kDenominators[code], out);
    return out;
  }
};

} // namespace renut::gpu

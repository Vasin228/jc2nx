#pragma once

#include <cstdint>
#include <optional>

namespace timeshift::renderer {

std::optional<uint32_t> ReadOwnedFenceCompletion(uint32_t device, uint32_t completion);

template <class LegacyRead>
uint32_t ReadCompletionOr(uint32_t device, uint32_t completion, LegacyRead legacy) {
  if (auto value = ReadOwnedFenceCompletion(device, completion)) return *value;
  return legacy();
}

}  // namespace timeshift::renderer

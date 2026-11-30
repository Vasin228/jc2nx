#pragma once

#include "device_bootstrap.h"
#include <cstddef>
#include <cstdint>
#include <span>

struct PPCContext;

namespace timeshift::d3d6274 {
struct GuestMapping {
  void* user = nullptr;
  std::span<std::byte> (*map)(void* user, uint32_t address, size_t bytes) = nullptr;
  bool (*bound)(void* user, uint32_t device) = nullptr;
  bool (*before_failed_release)(void* user, uint32_t device) = nullptr;
};
BootstrapResult BootstrapGuestDevice(PPCContext& context, uint8_t* base,
                                     const BootstrapMemory& memory, GuestMapping mapping);
}  // namespace timeshift::d3d6274

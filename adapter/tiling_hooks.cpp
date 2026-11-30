#include "sdk_tiling_host.h"
#include "device_registry.h"
#include "renut_engine/gpu/sa2_setter_marks.h"
#include <rex/ppc.h>
#include <cstdio>
#include <exception>

REX_EXTERN(__imp__sub_821C7500);  // BeginTiling
REX_EXTERN(__imp__sub_821C7B60);  // EndTiling
REX_EXTERN(__imp__sub_821C7390);  // SetPredication

namespace {
bool Owned(uint32_t device) {
  return timeshift::renderer::DeviceLifecycleHooksEnabled() &&
         timeshift::renderer::DeviceRegistryRuntime().Contains(device);
}
}  // namespace

REX_EXTERN(sub_821C7500) {
  try {
    if (Owned(ctx.r3.u32)) {
      timeshift::renderer::NativeBeginTiling(ctx, base, timeshift::renderer::DeviceRegistryRuntime());
      sa2::renut::MarkAll();
    } else {
      __imp__sub_821C7500(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[tiling] BeginTiling EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821C7B60) {
  try {
    if (Owned(ctx.r3.u32)) {
      timeshift::renderer::NativeEndTiling(ctx, base, timeshift::renderer::DeviceRegistryRuntime());
      sa2::renut::MarkAll();
    } else {
      __imp__sub_821C7B60(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[tiling] EndTiling EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821C7390) {
  try {
    if (Owned(ctx.r3.u32)) {
      timeshift::renderer::NativeSetPredication(ctx, base, timeshift::renderer::DeviceRegistryRuntime());
      sa2::renut::MarkAll();
    } else {
      __imp__sub_821C7390(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[tiling] SetPredication EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

#include "device_registry.h"
#include <rex/ppc.h>
#include <cstdio>
#include <exception>

REX_EXTERN(__imp__sub_821B9518);  // IsFencePending

REX_EXTERN(sub_821B9518) {
  try {
    if (timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      const auto pending = timeshift::renderer::DeviceRegistryRuntime().QueryGlobalFence(ctx.r3.u32);
      if (pending.has_value()) {
        ctx.r3.u64 = *pending;
        return;
      }
    }
    __imp__sub_821B9518(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[fence_query] sub_821B9518 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    __imp__sub_821B9518(ctx, base);
  }
}

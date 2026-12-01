#include "device_registry.h"
#include <rex/ppc.h>
#include <cstdio>
#include <exception>

REX_EXTERN(__imp__sub_821BA370);  // Direct3D_CreateDevice
REX_EXTERN(__imp__sub_821B9DC8);  // ReleaseDevice
REX_EXTERN(__imp__sub_821B8F38);  // AllocateInlineData
REX_EXTERN(__imp__sub_821B93E0);  // KickOff
REX_EXTERN(__imp__sub_821B9610);  // BeginRingBig
REX_EXTERN(__imp__sub_821B9758);  // SetRingBufferParameters

namespace {
bool Owned(uint32_t device) {
  return timeshift::renderer::DeviceLifecycleHooksEnabled() &&
         timeshift::renderer::DeviceRegistryRuntime().Contains(device);
}
}  // namespace

REX_EXTERN(sub_821BA370) {
  std::fprintf(stderr, "[device] sub_821BA370 (CreateDevice) enter: adapter=%u, type=%u, flags=0x%08X, out=0x%08X\n",
               ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, ctx.r8.u32);
  std::fflush(stderr);
  try {
    if (timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      auto& registry = timeshift::renderer::DeviceRegistryRuntime();
      registry.RetryPending(ctx, base);
      const uint32_t create_res = registry.Create(ctx, base);
      registry.RetryPending(ctx, base);
      ctx.r3.u64 = create_res;
      std::fprintf(stderr, "[device] sub_821BA370 exit: result=0x%08X\n", create_res);
      std::fflush(stderr);
    } else {
      __imp__sub_821BA370(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[device] sub_821BA370 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_821B9DC8) {
  try {
    if (Owned(ctx.r3.u32)) ctx.r3.u64 = timeshift::renderer::DeviceRegistryRuntime().Release(ctx, base, ctx.r3.u32);
    else __imp__sub_821B9DC8(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[device] sub_821B9DC8 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 1;
  }
}

REX_EXTERN(sub_821B8F38) {
  try {
    if (Owned(ctx.r3.u32)) ctx.r3.u64 = timeshift::renderer::DeviceRegistryRuntime().AllocateInline(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    else __imp__sub_821B8F38(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[device] sub_821B8F38 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0;
  }
}

REX_EXTERN(sub_821B93E0) {
  try {
    if (Owned(ctx.r3.u32)) ctx.r3.u64 = timeshift::renderer::DeviceRegistryRuntime().Kick(ctx.r3.u32);
    else __imp__sub_821B93E0(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[device] sub_821B93E0 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0;
  }
}

REX_EXTERN(sub_821B9610) {
  try {
    if (Owned(ctx.r3.u32)) ctx.r3.u64 = timeshift::renderer::DeviceRegistryRuntime().PacketSpace(ctx.r3.u32, ctx.r4.u32);
    else __imp__sub_821B9610(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[device] sub_821B9610 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0;
  }
}

REX_EXTERN(sub_821B9758) {
  try {
    if (Owned(ctx.r3.u32)) {
      std::fprintf(stderr,
                   "[device] sub_821B9758 (SetRingBufferParameters) preserved owned ring: dev=0x%08X, params=0x%08X\n",
                   ctx.r3.u32, ctx.r4.u32);
      std::fflush(stderr);
      ctx.r3.u64 = 0;  // S_OK
    } else {
      __imp__sub_821B9758(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[device] sub_821B9758 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

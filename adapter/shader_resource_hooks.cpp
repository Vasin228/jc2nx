#include "shader_resource_hooks.h"
#include "shader_runtime_bridge.h"
#include "device_bootstrap.h"
#include "device_registry.h"
#include "render_drop_telemetry.h"

#include <cstdio>
#include <exception>
#include <rex/ppc.h>

REX_EXTERN(__imp__sub_821C5368);  // XGRegisterVertexShader
REX_EXTERN(__imp__sub_821C4A40);  // XGRegisterPixelShader
REX_EXTERN(__imp__sub_821C4E68);  // XGSetVertexDeclaration
REX_EXTERN(__imp__sub_821C61E0);  // D3DResource_Destroy

namespace {
bool Owned(uint32_t device) {
  return timeshift::renderer::ResourceHooksEnabled() &&
         timeshift::renderer::DeviceLifecycleHooksEnabled() &&
         timeshift::renderer::DeviceRegistryRuntime().Contains(device);
}

uint32_t Word(uint8_t* base, uint32_t address) {
  if (!base) {
    timeshift::telemetry::g_drop_texture_null_base.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  size_t at = address;
#if REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && defined(__aarch64__))
  if (address >= 0xE0000000u) at += 0x1000;
#endif
  return uint32_t(base[at]) << 24 | uint32_t(base[at + 1]) << 16 |
         uint32_t(base[at + 2]) << 8 | base[at + 3];
}

uint32_t GlobalDevice(uint8_t* base) {
  if (!base) return 0;
  const uint32_t slot = Word(base, timeshift::d3d6274::kGlobalDeviceImport);
  if (!slot) return 0;
  return Word(base, slot);
}
}  // namespace

REX_EXTERN(sub_821C5368) {
  try {
    const uint32_t shader = ctx.r3.u32, physical = ctx.r4.u32;
    const bool active = timeshift::renderer::ResourceHooksEnabled() &&
                        timeshift::renderer::DeviceLifecycleHooksEnabled();
    __imp__sub_821C5368(ctx, base);
    if (active) timeshift::renderer::AfterVertexRegistration(shader, physical);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[shader_resource] sub_821C5368 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821C4A40) {
  try {
    const uint32_t shader = ctx.r3.u32, physical = ctx.r4.u32;
    const bool active = timeshift::renderer::ResourceHooksEnabled() &&
                        timeshift::renderer::DeviceLifecycleHooksEnabled();
    __imp__sub_821C4A40(ctx, base);
    if (active) timeshift::renderer::AfterPixelRegistration(shader, physical);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[shader_resource] sub_821C4A40 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821C4E68) {
  try {
    const uint32_t elements = ctx.r3.u32, decl = ctx.r4.u32;
    const bool active = timeshift::renderer::ResourceHooksEnabled() &&
                        timeshift::renderer::DeviceLifecycleHooksEnabled();
    __imp__sub_821C4E68(ctx, base);
    if (active && decl) timeshift::renderer::AfterDeclarationCreation(decl, elements);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[shader_resource] sub_821C4E68 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821C61E0) {
  try {
    const uint32_t resource = ctx.r3.u32;
    const uint32_t device = GlobalDevice(base);
    if (device && Owned(device)) {
      auto lease = timeshift::renderer::DeviceRegistryRuntime().Acquire(device, true);
      if (lease) timeshift::renderer::BeforeResourceDestroy(resource);
      __imp__sub_821C61E0(ctx, base);
    } else {
      __imp__sub_821C61E0(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[shader_resource] sub_821C61E0 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    __imp__sub_821C61E0(ctx, base);
  }
}

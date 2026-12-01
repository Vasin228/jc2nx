#include "shader_capture.h"
#include "shader_runtime_bridge.h"

#include <algorithm>
#include <atomic>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/guest/resources.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/render/shader_library.h"
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/render/textures.h"

namespace timeshift::renderer {
namespace {
std::atomic<bool> g_coordinated_backend_active{false};
std::atomic<uint32_t> g_vs_registered{0};
std::atomic<uint32_t> g_ps_registered{0};
std::atomic<uint32_t> g_decl_registered{0};

class SdkShaderMemory final : public d3d6274::ShaderMemory {
 public:
  std::span<const uint8_t> Virtual(uint32_t address, size_t size) override {
    auto* memory = REX_KERNEL_MEMORY();
    if (!address || uint64_t(address) + size > uint64_t{1} << 32) return {};
    uint64_t at = address, end = uint64_t(address) + size;
    while (at < end) {
      auto* heap = memory->LookupHeap(uint32_t(at));
      rex::memory::HeapAllocationInfo info{};
      if (!heap || !heap->page_size()) return {};
      const uint32_t aligned = heap->heap_base() +
                               uint32_t((at - heap->heap_base()) / heap->page_size()) * heap->page_size();
      if (!heap->QueryRegionInfo(aligned, &info) ||
          !(info.state & rex::memory::kMemoryAllocationCommit) ||
          !(info.protect & rex::memory::kMemoryProtectRead))
        return {};
      const uint64_t next = uint64_t(info.base_address) + info.region_size;
      if (next <= at) return {};
      at = std::min(next, end);
    }
    return {memory->TranslateVirtual<const uint8_t*>(address), size};
  }
  std::span<const uint8_t> Physical(uint32_t address, size_t size) override {
    if (!address || uint64_t(address) + size > 0x20000000ull) return {};
    auto checked = Virtual(0xA0000000u + address, size);
    return checked.empty() ? checked : std::span(renut::gpu::GuestPhysicalPtr<const uint8_t>(address), size);
  }
};

void Register(uint32_t shader, uint32_t physical, bool pixel) {
  SdkShaderMemory memory;
  auto copy = d3d6274::CaptureShader(memory, shader, physical, pixel);
  if (copy) {
    renut::gpu::RegisterCopiedGuestShader(shader, copy.container, pixel);
    const uint32_t n = pixel ? (g_ps_registered.fetch_add(1, std::memory_order_relaxed) + 1)
                             : (g_vs_registered.fetch_add(1, std::memory_order_relaxed) + 1);
    if (n <= 8 || (n % 100) == 0) {
      auto be32 = [](const uint8_t* p) -> uint32_t {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
      };
      uint32_t stored_phys = physical;
      if (!stored_phys) {
        auto ptr_span = memory.Virtual(shader + (pixel ? 24u : 32u), 4);
        if (ptr_span.size() == 4) stored_phys = be32(ptr_span.data());
      }
      const uint32_t vsz = copy.container.size() >= 8 ? be32(copy.container.data() + 4) : 0;
      const uint32_t phys_w0 = (vsz + 4 <= copy.container.size()) ? be32(copy.container.data() + vsz) : 0;
      const uint64_t hash = renut::gpu::HashShaderContainer(copy.container.data());
      const bool hit = renut::gpu::FindShaderEntry(hash) != nullptr;
      REXLOG_INFO("[shader] Registered {} #{} (va=0x{:08X}, phys=0x{:08X}, bytes={}, phys_w0=0x{:08X}, hit={})",
                  pixel ? "PS" : "VS", n, shader, stored_phys, copy.container.size(), phys_w0, hit);
    }
  } else {
    static std::atomic<unsigned> errors{0};
    if (errors.fetch_add(1) < 32)
      RGPU_ERROR("JC2 {} shader {:08X}: capture rejected ({})",
                 pixel ? "pixel" : "vertex", shader, unsigned(copy.error));
  }
}
}  // namespace

void SetCoordinatedBackendActive(bool active) {
  g_coordinated_backend_active.store(active, std::memory_order_release);
}

bool ResourceHooksEnabled() {
  return g_coordinated_backend_active.load(std::memory_order_acquire);
}

void AfterVertexRegistration(uint32_t shader, uint32_t physical) { Register(shader, physical, false); }
void AfterPixelRegistration(uint32_t shader, uint32_t physical) { Register(shader, physical, true); }

void AfterDeclarationCreation(uint32_t declaration, uint32_t elements) {
  SdkShaderMemory memory;
  auto copy = d3d6274::CaptureDeclaration(memory, elements);
  if (copy) {
    renut::gpu::RegisterCopiedGuestDeclaration(declaration, copy.elements);
    const uint32_t n = g_decl_registered.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 50) == 0) {
      REXLOG_INFO("[shader] Registered Decl #{} (va=0x{:08X}, bytes={})",
                  n, declaration, copy.elements.size());
    }
    return;
  }

  auto read_fallback = [&](uint32_t va, size_t size) -> const uint8_t* {
    if (!va || !size || uint64_t(va) + size > (uint64_t{1} << 32)) return nullptr;
    if (auto sp = memory.Virtual(va, size); sp.size() == size) return sp.data();
    auto* km = REX_KERNEL_MEMORY();
    if (km && va >= 0x40000000u && uint64_t(va) + size <= 0x80000000u) {
      return km->TranslateVirtual<const uint8_t*>(va);
    }
    return nullptr;
  };

  if (const uint8_t* hdr = read_fallback(declaration, 52)) {
    const uint32_t count = (uint32_t(hdr[24]) << 24) | (uint32_t(hdr[25]) << 16) |
                           (uint32_t(hdr[26]) << 8) | uint32_t(hdr[27]);
    if (count <= 64) {
      std::vector<uint8_t> fallback_elems;
      bool ok = true;
      if (count > 0) {
        const size_t bytes = size_t(count) * d3d6274::kVertexElementBytes;
        const uint8_t* el = read_fallback(declaration + 52u, bytes);
        if (el) {
          fallback_elems.assign(el, el + bytes);
        } else {
          ok = false;
        }
      }
      if (ok) {
        renut::gpu::RegisterCopiedGuestDeclaration(declaration, fallback_elems);
        g_decl_registered.fetch_add(1, std::memory_order_relaxed);
        REXLOG_INFO("[shader] Registered Decl fallback (va=0x{:08X}, elements_va=0x{:08X}, count={}, orig_err={})",
                    declaration, elements, count, unsigned(copy.error));
        return;
      }
    }
  }

  RGPU_ERROR("JC2 declaration {:08X}: capture rejected ({})", declaration, unsigned(copy.error));
}

void BeforeResourceDestroy(uint32_t resource) {
  using namespace renut::gpu;
  FlushDeferredVertices(Video::GuestDevice());
  ReleaseCommandBuffer(resource);
  render_thread::Queue([resource] {
    ReleaseHostSurfaceLocked(resource);
    ReleaseHostTextureLocked(resource);
    ReleaseGuestShaderLocked(resource);
    ReleaseGuestDeclarationLocked(resource);
  });
}

}  // namespace timeshift::renderer

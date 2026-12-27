#include "draw_hooks.h"
#include "draw_runtime_bridge.h"
#include "draw_abi.h"
#include "device_registry.h"
#include "perf_breakdown.h"
#include "render_drop_telemetry.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/sa2_setter_marks.h"
#include <rex/cvar.h>
#include <rex/ppc.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>

namespace timeshift::telemetry {
extern bool g_perf_telemetry_on;
}  // namespace timeshift::telemetry

REXCVAR_DEFINE_BOOL(renut_skip_orig_d3d, true, "Renut",
                    "Skip redundant guest D3D ring-buffer packet writes in Draw*");

REX_EXTERN(__imp__sub_82C76C38);  // DrawVertices
REX_EXTERN(__imp__sub_82C77028);  // DrawIndexedVertices
REX_EXTERN(__imp__sub_82C76B98);  // DrawIndexedVerticesUP
REX_EXTERN(__imp__sub_82C761E8);  // BeginVertices
REX_EXTERN(__imp__sub_82C76680);  // BeginIndexedVertices
REX_EXTERN(__imp__sub_821D88F0);  // ClearF
REX_EXTERN(__imp__sub_821CFDE8);  // Resolve

namespace {
using namespace timeshift::renderer::abi;

bool HooksActive() {
  return timeshift::renderer::DrawHooksEnabled() &&
         timeshift::renderer::DeviceLifecycleHooksEnabled();
}

struct UpResult {
  bool succeeded = false;
};
thread_local UpResult* current_up = nullptr;
struct UpScope {
  UpResult result;
  UpResult* previous = current_up;
  UpScope() { current_up = &result; }
  ~UpScope() { current_up = previous; }
};

uint32_t Word(uint8_t* base, uint32_t address) {
  size_t at = address;
#if REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && defined(__aarch64__))
  if (address >= 0xE0000000u) at += 0x1000;
#endif
  return uint32_t(base[at]) << 24 | uint32_t(base[at + 1]) << 16 |
         uint32_t(base[at + 2]) << 8 | base[at + 3];
}

void PutWord(uint8_t* base, uint32_t address, uint32_t value) {
  if (!address) {
    timeshift::telemetry::g_drop_draw_null_address.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  size_t at = address;
#if REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && defined(__aarch64__))
  if (address >= 0xE0000000u) at += 0x1000;
#endif
  base[at] = uint8_t(value >> 24);
  base[at + 1] = uint8_t(value >> 16);
  base[at + 2] = uint8_t(value >> 8);
  base[at + 3] = uint8_t(value);
}

struct WkDrawBatch {
  uint64_t ticks = 0;
  uint32_t cnt = 0;
};
thread_local WkDrawBatch t_wk_draw{};

struct DrawProfScope {
  bool is_gt;
  bool active;
  uint64_t t0;
  explicit DrawProfScope(bool gt, bool enable = true) noexcept
      : is_gt(gt),
        active(enable && timeshift::telemetry::g_perf_telemetry_on),
        t0(active ? timeshift::telemetry::NowTicks() : 0) {}
  ~DrawProfScope() {
    if (!active) return;
    const uint64_t dt = timeshift::telemetry::NowTicks() - t0;
    if (is_gt) {
      timeshift::telemetry::g_prof_gt_draw_ticks.fetch_add(dt, std::memory_order_relaxed);
      timeshift::telemetry::g_prof_gt_draw_cnt.fetch_add(1, std::memory_order_relaxed);
    } else {
      t_wk_draw.ticks += dt;
      if (++t_wk_draw.cnt >= 64u) {
        timeshift::telemetry::g_prof_wk_draw_ticks.fetch_add(t_wk_draw.ticks, std::memory_order_relaxed);
        timeshift::telemetry::g_prof_wk_draw_cnt.fetch_add(t_wk_draw.cnt, std::memory_order_relaxed);
        t_wk_draw.ticks = 0;
        t_wk_draw.cnt = 0;
      }
    }
  }
};
}  // namespace

namespace timeshift::renderer {
bool IsInsideUpScope() { return current_up != nullptr; }
}  // namespace timeshift::renderer

REX_EXTERN(sub_82C76C38) {  // DrawVertices
  try {
    const auto device = ctx.r3.u32;
    if (!HooksActive()) {
      __imp__sub_82C76C38(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    DrawProfScope draw_prof(is_gt);
    const uint32_t prim = ctx.r4.u32, start = ctx.r5.u32, count = ctx.r6.u32;
    const bool recording = renut::gpu::IsRecordingCommandBuffer(device);
    if (recording) {
      if (!timeshift::renderer::DeviceRegistryRuntime().Contains(device)) {
        __imp__sub_82C76C38(ctx, base);
        return;
      }
      renut::gpu::FlushRecordedVertices(device);
      timeshift::renderer::DrawPrimitive(device, prim, start, count);
      static const bool skip_orig = REXCVAR_GET(renut_skip_orig_d3d);
      if (!skip_orig) {
        __imp__sub_82C76C38(ctx, base);
      }
      return;
    }
    bool owned = false;
    auto lease = timeshift::renderer::DeviceRegistryRuntime().AcquireIfOwned(device, current_up != nullptr, owned);
    if (!owned) {
      __imp__sub_82C76C38(ctx, base);
      return;
    }
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }
    timeshift::renderer::FlushPendingDraw(device);
    timeshift::renderer::DrawPrimitive(device, prim, start, count);
    timeshift::renderer::ConsumeImmediatePending(device);
    static const bool skip_orig = REXCVAR_GET(renut_skip_orig_d3d);
    if (!skip_orig) {
      __imp__sub_82C76C38(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[draw] sub_82C76C38 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_82C77028) {  // DrawIndexedVertices
  try {
    const auto device = ctx.r3.u32;
    if (!HooksActive()) {
      __imp__sub_82C77028(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    DrawProfScope draw_prof(is_gt);
    const uint32_t prim = ctx.r4.u32, start_idx = ctx.r6.u32, count = ctx.r7.u32;
    const int32_t base_vtx = ctx.r5.s32;
    const bool recording = renut::gpu::IsRecordingCommandBuffer(device);
    if (recording) {
      if (!timeshift::renderer::DeviceRegistryRuntime().Contains(device)) {
        __imp__sub_82C77028(ctx, base);
        return;
      }
      renut::gpu::FlushRecordedVertices(device);
      timeshift::renderer::DrawIndexed(device, prim, base_vtx, start_idx, count);
      static const bool skip_orig = REXCVAR_GET(renut_skip_orig_d3d);
      if (!skip_orig) {
        __imp__sub_82C77028(ctx, base);
      }
      return;
    }
    bool owned = false;
    auto lease = timeshift::renderer::DeviceRegistryRuntime().AcquireIfOwned(device, current_up != nullptr, owned);
    if (!owned) {
      __imp__sub_82C77028(ctx, base);
      return;
    }
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }
    timeshift::renderer::FlushPendingDraw(device);
    timeshift::renderer::DrawIndexed(device, prim, base_vtx, start_idx, count);
    timeshift::renderer::ConsumeImmediatePending(device);
    static const bool skip_orig = REXCVAR_GET(renut_skip_orig_d3d);
    if (!skip_orig) {
      __imp__sub_82C77028(ctx, base);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[draw] sub_82C77028 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_82C76B98) {  // DrawIndexedVerticesUP
  try {
    const auto device = ctx.r3.u32;
    if (!HooksActive()) {
      __imp__sub_82C76B98(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    DrawProfScope draw_prof(is_gt);
    bool owned = false;
    auto lease = timeshift::renderer::DeviceRegistryRuntime().AcquireIfOwned(device, current_up != nullptr, owned);
    if (!owned) {
      __imp__sub_82C76B98(ctx, base);
      return;
    }
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }
    const auto primitive = ctx.r4.u32, minimum = ctx.r5.u32, vertices = ctx.r6.u32, count = ctx.r7.u32;
    const auto indices = ctx.r8.u32, format = ctx.r9.u32, data = ctx.r10.u32;
    const auto stride = Word(base, ctx.r1.u32 + inline_stack_argument);
    timeshift::renderer::FlushPendingDraw(device);
    static const bool skip_orig = REXCVAR_GET(renut_skip_orig_d3d);
    if (skip_orig) {
      if (count > 0 && vertices > 0 && data != 0 && indices != 0 && stride > 0) {
        timeshift::renderer::DrawIndexedUP(device, primitive, minimum, vertices, count, indices, format, data, stride);
        timeshift::renderer::ConsumeImmediatePending(device);
      }
      return;
    }
    UpScope scope;
    __imp__sub_82C76B98(ctx, base);
    if (scope.result.succeeded) {
      timeshift::renderer::DrawIndexedUP(device, primitive, minimum, vertices, count, indices, format, data, stride);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[draw] sub_82C76B98 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_82C761E8) {  // BeginVertices
  try {
    const bool is_nested = (current_up != nullptr);
    const auto device = ctx.r3.u32;
    if (!HooksActive()) {
      __imp__sub_82C761E8(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    DrawProfScope draw_prof(is_gt, !is_nested);
    bool owned = false;
    auto lease = timeshift::renderer::DeviceRegistryRuntime().AcquireIfOwned(device, is_nested, owned);
    if (!owned) {
      __imp__sub_82C761E8(ctx, base);
      return;
    }
    if (!lease) {
      ctx.r3.u64 = 0;
      if (current_up) current_up->succeeded = false;
      return;
    }
    const auto primitive = ctx.r4.u32, count = ctx.r5.u32, stride = ctx.r6.u32;
    if (!is_nested) timeshift::renderer::FlushPendingDraw(device);
    std::array<uint64_t, 5> saved_p{};
    bool has_saved_p = false;
    if (!is_nested) {
      if (const auto* d = renut::gpu::GuestPtr<const renut::gpu::d3d::Device>(device)) {
        for (size_t i = 0; i < 5; ++i) saved_p[i] = uint64_t(d->m_Pending[i]);
        has_saved_p = true;
      }
    }
    __imp__sub_82C761E8(ctx, base);
    if (current_up) current_up->succeeded = (ctx.r3.u32 != 0);
    if (!is_nested) {
      sa2::renut::MarkAll();
      if (ctx.r3.u32) {
        if (has_saved_p) {
          if (auto* d = renut::gpu::GuestPtr<renut::gpu::d3d::Device>(device)) {
            for (size_t i = 0; i < 5; ++i) d->m_Pending[i] = uint64_t(d->m_Pending[i]) | saved_p[i];
          }
        }
        timeshift::renderer::BeginVerticesCompleted(device, primitive, count, stride, ctx.r3.u32);
      }
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[draw] sub_82C761E8 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0;
  }
}

REX_EXTERN(sub_82C76680) {  // BeginIndexedVertices
  try {
    const bool is_nested = (current_up != nullptr);
    const auto device = ctx.r3.u32;
    if (!HooksActive()) {
      __imp__sub_82C76680(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    DrawProfScope draw_prof(is_gt, !is_nested);
    bool owned = false;
    auto lease = timeshift::renderer::DeviceRegistryRuntime().AcquireIfOwned(device, is_nested, owned);
    if (!owned) {
      __imp__sub_82C76680(ctx, base);
      return;
    }
    const auto out_indices = ctx.r10.u32;
    const auto out_vertices = Word(base, ctx.r1.u32 + inline_stack_argument);
    if (!lease) {
      PutWord(base, out_indices, 0);
      PutWord(base, out_vertices, 0);
      ctx.r3.u64 = 0x80004005u;
      if (current_up) current_up->succeeded = false;
      return;
    }
    const auto primitive = ctx.r4.u32, vertices = ctx.r6.u32, count = ctx.r7.u32;
    const int32_t vertex_base = ctx.r5.s32;
    const auto format = ctx.r8.u32, stride = ctx.r9.u32;
    if (!is_nested) timeshift::renderer::FlushPendingDraw(device);
    std::array<uint64_t, 5> saved_p{};
    bool has_saved_p = false;
    if (!is_nested) {
      if (const auto* d = renut::gpu::GuestPtr<const renut::gpu::d3d::Device>(device)) {
        for (size_t i = 0; i < 5; ++i) saved_p[i] = uint64_t(d->m_Pending[i]);
        has_saved_p = true;
      }
    }
    __imp__sub_82C76680(ctx, base);
    if (current_up) current_up->succeeded = (ctx.r3.u32 == 0);
    if (!is_nested) {
      sa2::renut::MarkAll();
      if (ctx.r3.u32 == 0) {
        if (has_saved_p) {
          if (auto* d = renut::gpu::GuestPtr<renut::gpu::d3d::Device>(device)) {
            for (size_t i = 0; i < 5; ++i) d->m_Pending[i] = uint64_t(d->m_Pending[i]) | saved_p[i];
          }
        }
        timeshift::renderer::BeginIndexedCompleted(
            device, primitive, vertex_base, vertices, count, format, stride,
            Word(base, out_vertices), Word(base, out_indices));
      }
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[draw] sub_82C76680 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_821D88F0) {  // ClearF
  try {
    const auto device = ctx.r3.u32;
    if (!HooksActive()) {
      __imp__sub_821D88F0(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    DrawProfScope draw_prof(is_gt);
    bool owned = false;
    auto lease = timeshift::renderer::DeviceRegistryRuntime().AcquireIfOwned(device, current_up != nullptr, owned);
    if (!owned) {
      __imp__sub_821D88F0(ctx, base);
      return;
    }
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }
    timeshift::renderer::FlushPendingDraw(device);
    timeshift::renderer::ClearFrame(device, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, float(ctx.f1.f64), ctx.r8.u32);
    __imp__sub_821D88F0(ctx, base);
    sa2::renut::MarkAll();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[draw] sub_821D88F0 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_821CFDE8) {  // Resolve
  try {
    const auto device = ctx.r3.u32;
    if (!HooksActive()) {
      __imp__sub_821CFDE8(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    DrawProfScope draw_prof(is_gt);
    bool owned = false;
    auto lease = timeshift::renderer::DeviceRegistryRuntime().AcquireIfOwned(device, current_up != nullptr, owned);
    if (!owned) {
      __imp__sub_821CFDE8(ctx, base);
      return;
    }
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }
    timeshift::renderer::FlushPendingDraw(device);
    timeshift::renderer::ResolveFrame(
        device, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
        ctx.r8.u32, ctx.r9.u32, ctx.r10.u32, float(ctx.f1.f64),
        Word(base, ctx.r1.u32 + resolve_stencil), Word(base, ctx.r1.u32 + resolve_parameters));
    __imp__sub_821CFDE8(ctx, base);
    sa2::renut::MarkAll();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[draw] sub_821CFDE8 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

namespace {

constexpr std::array<sa2::renut::ChunkBits, 16> MakeJc2StreamMarksTable() {
  std::array<sa2::renut::ChunkBits, 16> t{};
  for (uint32_t i = 0; i < 16u; ++i) {
    t[i] = sa2::renut::MarkBits(0x6F0u + (17u - i) * 8u, 8u) |
           sa2::renut::MarkBits(12636u + i * 4u, 4u) |
           sa2::renut::MarkBits(12704u + i, 1u);
  }
  return t;
}

constexpr std::array<sa2::renut::ChunkBits, 26> MakeJc2TexMarksTable() {
  std::array<sa2::renut::ChunkBits, 26> t{};
  for (uint32_t i = 0; i < 26u; ++i) {
    t[i] = sa2::renut::MarkBits(0x480u + i * 24u, 24u) |
           sa2::renut::MarkBits(12720u + i * 4u, 4u);
  }
  return t;
}

inline constexpr auto kJc2StreamMarks = MakeJc2StreamMarksTable();
inline constexpr auto kJc2TexMarks = MakeJc2TexMarksTable();

constexpr sa2::renut::ChunkBits kJc2BitsVertexDecl = sa2::renut::MarkBits(11992u, 4u);
constexpr sa2::renut::ChunkBits kJc2BitsIndices = sa2::renut::MarkBits(12612u, 4u);
constexpr sa2::renut::ChunkBits kJc2BitsViewport =
    sa2::renut::MarkBits(12824u, 28u) | sa2::renut::MarkBits(0x2880u, 256u);
constexpr sa2::renut::ChunkBits kJc2BitsScissor =
    sa2::renut::MarkBits(12852u, 16u) | sa2::renut::MarkBits(0x2880u, 256u) |
    sa2::renut::MarkBits(10684u, 4u);
constexpr sa2::renut::ChunkBits kJc2BitsPixelShader = sa2::renut::MarkBits(12868u, 4u);
constexpr sa2::renut::ChunkBits kJc2BitsVertexShader = sa2::renut::MarkBits(12872u, 4u);
constexpr sa2::renut::ChunkBits kJc2BitsRenderTargets =
    sa2::renut::MarkBits(12616u, 20u) | sa2::renut::MarkBits(0x2820u, 0x1B0u) |
    sa2::renut::MarkBits(15032u, 16u);

struct SetterProfBatch {
  uint32_t batch = 0;
  uint32_t tex_cnt = 0;
  uint64_t tex_ticks = 0;
  uint32_t vb_cnt = 0;
  uint32_t ib_cnt = 0;
  uint32_t vdecl_cnt = 0;
  uint32_t ps_cnt = 0;
  uint64_t ps_ticks = 0;
  uint32_t vs_cnt = 0;
  uint64_t vs_ticks = 0;
  uint32_t vp_cnt = 0;
  uint32_t sc_cnt = 0;
  uint32_t rt_cnt = 0;
};
thread_local SetterProfBatch t_set_prof{};

inline void FlushSetterProf(SetterProfBatch& b) noexcept {
  using namespace timeshift::telemetry;
  if (b.tex_cnt) g_prof_set_tex_cnt.fetch_add(b.tex_cnt, std::memory_order_relaxed);
  if (b.tex_ticks) g_prof_set_tex_ticks.fetch_add(b.tex_ticks, std::memory_order_relaxed);
  if (b.vb_cnt) g_prof_set_vb_cnt.fetch_add(b.vb_cnt, std::memory_order_relaxed);
  if (b.ib_cnt) g_prof_set_ib_cnt.fetch_add(b.ib_cnt, std::memory_order_relaxed);
  if (b.vdecl_cnt) g_prof_set_vdecl_cnt.fetch_add(b.vdecl_cnt, std::memory_order_relaxed);
  if (b.ps_cnt) g_prof_set_ps_cnt.fetch_add(b.ps_cnt, std::memory_order_relaxed);
  if (b.ps_ticks) g_prof_set_ps_ticks.fetch_add(b.ps_ticks, std::memory_order_relaxed);
  if (b.vs_cnt) g_prof_set_vs_cnt.fetch_add(b.vs_cnt, std::memory_order_relaxed);
  if (b.vs_ticks) g_prof_set_vs_ticks.fetch_add(b.vs_ticks, std::memory_order_relaxed);
  if (b.vp_cnt) g_prof_set_vp_cnt.fetch_add(b.vp_cnt, std::memory_order_relaxed);
  if (b.sc_cnt) g_prof_set_sc_cnt.fetch_add(b.sc_cnt, std::memory_order_relaxed);
  if (b.rt_cnt) g_prof_set_rt_cnt.fetch_add(b.rt_cnt, std::memory_order_relaxed);
  b = SetterProfBatch{};
}

inline void BumpSetterBatch() noexcept {
  if (++t_set_prof.batch >= 64u) {
    FlushSetterProf(t_set_prof);
  }
}

inline uint32_t LoadU32BE(const uint8_t* p) noexcept {
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return __builtin_bswap32(v);
}

inline void StoreU32BE(uint8_t* p, uint32_t v) noexcept {
  const uint32_t be = __builtin_bswap32(v);
  std::memcpy(p, &be, sizeof(be));
}

inline uint64_t LoadU64BE(const uint8_t* p) noexcept {
  uint64_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return __builtin_bswap64(v);
}

inline void StoreU64BE(uint8_t* p, uint64_t v) noexcept {
  const uint64_t be = __builtin_bswap64(v);
  std::memcpy(p, &be, sizeof(be));
}

template <sa2::renut::ChunkBits Bits, uint32_t SetterProfBatch::* CntField,
          uint64_t SetterProfBatch::* TicksField = nullptr>
inline void ForwardAndMarkFixed(PPCFunc* fn, PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  const bool prof = timeshift::telemetry::g_perf_telemetry_on;
  if constexpr (TicksField != nullptr) {
    if (prof) {
      const uint64_t t0 = timeshift::telemetry::NowTicks();
      fn(ctx, base);
      (t_set_prof.*TicksField) += timeshift::telemetry::NowTicks() - t0;
    } else {
      fn(ctx, base);
    }
  } else {
    fn(ctx, base);
  }
  sa2::renut::MarkFixed<Bits.w[0], Bits.w[1]>(device);
  if (prof) {
    ++(t_set_prof.*CntField);
    BumpSetterBatch();
  }
}

inline void ForwardAndMarkAll(PPCFunc* fn, PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  fn(ctx, base);
  if (device == sa2::renut::MarkedDevice() || device == sa2::renut::t_cb_marks.device) {
    sa2::renut::MarkAll();
  }
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_set_prof.rt_cnt;
    BumpSetterBatch();
  }
}

}  // namespace

#define JC2_MARK_FIXED_HOOK(addr, bits, cnt_field) \
  REX_EXTERN(__imp__##addr);                       \
  REX_EXTERN(addr) { ForwardAndMarkFixed<bits, &SetterProfBatch::cnt_field>(__imp__##addr, ctx, base); }

#define JC2_MARK_FIXED_TIMED_HOOK(addr, bits, cnt_field, ticks_field) \
  REX_EXTERN(__imp__##addr);                                          \
  REX_EXTERN(addr) {                                                  \
    ForwardAndMarkFixed<bits, &SetterProfBatch::cnt_field, &SetterProfBatch::ticks_field>(__imp__##addr, ctx, base); \
  }

#define JC2_MARK_ALL_HOOK(addr) \
  REX_EXTERN(__imp__##addr);    \
  REX_EXTERN(addr) { ForwardAndMarkAll(__imp__##addr, ctx, base); }

// SetVertexDeclaration (0x821C4E50): 5-insn leaf storing decl + m_Pending[2] bit 19.
REX_EXTERN(sub_821C4E50) {
  const uint32_t device = ctx.r3.u32;
  StoreU32BE(base + device + 11992u, ctx.r4.u32);
  StoreU64BE(base + device + 16u, LoadU64BE(base + device + 16u) | 0x80000ull);
  sa2::renut::MarkFixed<kJc2BitsVertexDecl.w[0], kJc2BitsVertexDecl.w[1]>(device);
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_set_prof.vdecl_cnt;
    BumpSetterBatch();
  }
}

// SetIndices (0x821BF328)
REX_EXTERN(__imp__sub_821BF328);
REX_EXTERN(sub_821BF328) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t fence = LoadU32BE(base + device + 10908u);
  if (fence != 0u) {
    const uint32_t old = LoadU32BE(base + device + 12612u);
    if (old != 0u && LoadU32BE(base + device + 13724u) == 0u &&
        device == renut::gpu::Video::GuestDevice()) {
      StoreU32BE(base + old + 8u, fence);
    }
    StoreU32BE(base + device + 12612u, ctx.r4.u32);
  } else {
    __imp__sub_821BF328(ctx, base);
  }
  sa2::renut::MarkFixed<kJc2BitsIndices.w[0], kJc2BitsIndices.w[1]>(device);
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_set_prof.ib_cnt;
    BumpSetterBatch();
  }
}

JC2_MARK_FIXED_TIMED_HOOK(sub_821C4A78, kJc2BitsPixelShader, ps_cnt, ps_ticks)   // SetPixelShader
JC2_MARK_FIXED_TIMED_HOOK(sub_821C4C80, kJc2BitsVertexShader, vs_cnt, vs_ticks)  // SetVertexShader
JC2_MARK_FIXED_HOOK(sub_821BF730, kJc2BitsViewport, vp_cnt)                      // SetViewport
JC2_MARK_FIXED_HOOK(sub_821BFA38, kJc2BitsScissor, sc_cnt)                       // SetScissorRect

JC2_MARK_ALL_HOOK(sub_821BA040)  // UnsetAll
JC2_MARK_FIXED_HOOK(sub_821C00F0, kJc2BitsRenderTargets, rt_cnt)  // SetRenderTargets
JC2_MARK_FIXED_HOOK(sub_821BFAC8, kJc2BitsRenderTargets, rt_cnt)  // SetRenderTarget
JC2_MARK_FIXED_HOOK(sub_821BFE18, kJc2BitsRenderTargets, rt_cnt)  // SetDepthStencilSurface
JC2_MARK_FIXED_HOOK(sub_821BDB10, kJc2BitsRenderTargets, rt_cnt)  // SetRenderTarget helper
JC2_MARK_FIXED_HOOK(sub_821BD570, kJc2BitsRenderTargets, rt_cnt)  // SetDepthStencil helper

// SetStreamSource(device, stream, vb, offset, stride, dirty_mask)
REX_EXTERN(__imp__sub_821BF208);
REX_EXTERN(sub_821BF208) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t stream = ctx.r4.u32;
  const uint32_t vb = ctx.r5.u32;
  const uint32_t offset = ctx.r6.u32;
  const uint32_t stride = ctx.r7.u32;
  const uint64_t dirty_mask = ctx.r8.u64;
  const uint32_t fence = LoadU32BE(base + device + 10908u);
  if (fence != 0u && stream < 16u) {
    if (vb != 0u) {
      const uint32_t addr = LoadU32BE(base + vb + 24u) + offset;
      const uint32_t size = LoadU32BE(base + vb + 28u) - offset;
      const uint32_t phys_bit = ((((addr >> 20) & 0xFFFu) + 512u) & 0x1000u);
      const uint32_t fetch0 = (addr & 0x1FFFFFFFu) + phys_bit;
      const uint32_t fetch_off = 0x6F0u + (17u - stream) * 8u;
      StoreU32BE(base + device + fetch_off, fetch0);
      StoreU32BE(base + device + fetch_off + 4u, size);
      StoreU64BE(base + device + 24u, LoadU64BE(base + device + 24u) | dirty_mask);
    }
    const uint32_t old = LoadU32BE(base + device + 12636u + stream * 4u);
    if (old != 0u && LoadU32BE(base + device + 13724u) == 0u &&
        device == renut::gpu::Video::GuestDevice()) {
      StoreU32BE(base + old + 8u, fence);
    }
    StoreU32BE(base + device + 12636u + stream * 4u, vb);
    const uint32_t stride_words = (stride >> 2) & 0x3FFFFFFFu;
    base[device + 12704u + stream] = static_cast<uint8_t>(stride_words & 0xFFu);
    if (stride_words != 0u && stride_words != base[device + 12008u + stream]) {
      StoreU64BE(base + device + 16u, LoadU64BE(base + device + 16u) | 0x80000ull);
    }
    sa2::renut::Mark(device, kJc2StreamMarks[stream]);
  } else {
    __imp__sub_821BF208(ctx, base);
    if (stream < kJc2StreamMarks.size()) {
      sa2::renut::Mark(device, kJc2StreamMarks[stream]);
    } else if (device == sa2::renut::MarkedDevice() || device == sa2::renut::t_cb_marks.device) {
      sa2::renut::MarkAll();
    }
  }
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_set_prof.vb_cnt;
    BumpSetterBatch();
  }
}

// SetTexture(device, sampler, tex, dirty_mask)
REX_EXTERN(__imp__sub_821C2838);
REX_EXTERN(sub_821C2838) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t sampler = ctx.r4.u32;
  const uint32_t tex = ctx.r5.u32;
  const bool prof = timeshift::telemetry::g_perf_telemetry_on;
  const uint64_t t0 = prof ? timeshift::telemetry::NowTicks() : 0;
  const uint32_t fence = LoadU32BE(base + device + 10908u);
  if (fence != 0u && sampler < kJc2TexMarks.size()) {
    const uint32_t slot_off = device + 12720u + sampler * 4u;
    const uint32_t old = LoadU32BE(base + slot_off);
    const uint32_t fetch_off = device + 1152u + sampler * 24u;
    if (tex != 0u) {
      const uint32_t w0 = LoadU32BE(base + tex + 28u);
      const uint32_t w1 = LoadU32BE(base + tex + 32u);
      const uint32_t w2 = LoadU32BE(base + tex + 36u);
      const uint32_t w3 = LoadU32BE(base + tex + 40u);
      const uint32_t w4 = LoadU32BE(base + tex + 44u);
      const uint32_t w5 = LoadU32BE(base + tex + 48u);

      const uint32_t d0 = LoadU32BE(base + fetch_off + 0u);
      const uint32_t d1 = LoadU32BE(base + fetch_off + 4u);
      const uint32_t d3 = LoadU32BE(base + fetch_off + 12u);
      const uint32_t d4 = LoadU32BE(base + fetch_off + 16u);
      const uint32_t d5 = LoadU32BE(base + fetch_off + 20u);

      const uint32_t phys1 = ((((w1 >> 20) & 0xFFFu) + 512u) & 0x1000u) + (w1 & 0x1FFFFFFFu);
      const uint32_t phys5 = ((((w5 >> 20) & 0xFFFu) + 512u) & 0x1000u) + (w5 & 0x1FFFFE00u);

      const uint32_t out0 = (d0 & 0x003FFC00u) | (w0 & ~0x003FFC00u);
      const uint32_t out1 = (d1 & 0x00000800u) | (phys1 & ~0x00000800u);
      const uint32_t out2 = w2;
      const uint32_t out3 = (d3 & 0x7FF80000u) | (w3 & ~0x7FF80000u);
      const uint32_t min_lod = std::max<uint32_t>((w4 >> 2) & 0xFu, base[device + sampler + 12126u]);
      const uint32_t max_lod = std::min<uint32_t>((w4 >> 6) & 0xFu, base[device + sampler + 12152u]);
      const uint32_t out4 = (d4 & ~0x000003FCu) | ((min_lod & 0xFu) << 2) | ((max_lod & 0xFu) << 6);
      const uint32_t out5 = (d5 & 0x000001FFu) | (phys5 & ~0x000001FFu);

      StoreU32BE(base + fetch_off + 0u, out0);
      StoreU32BE(base + fetch_off + 4u, out1);
      StoreU32BE(base + fetch_off + 8u, out2);
      StoreU32BE(base + fetch_off + 12u, out3);
      StoreU32BE(base + fetch_off + 16u, out4);
      StoreU32BE(base + fetch_off + 20u, out5);
      StoreU64BE(base + device + 24u, LoadU64BE(base + device + 24u) | ctx.r6.u64);
    } else {
      base[fetch_off + 3u] &= 0xFCu;
    }
    StoreU32BE(base + slot_off, tex);
    if (old != 0u && LoadU32BE(base + device + 13724u) == 0u &&
        device == renut::gpu::Video::GuestDevice()) {
      StoreU32BE(base + old + 8u, fence);
    }
    sa2::renut::Mark(device, kJc2TexMarks[sampler]);
  } else {
    __imp__sub_821C2838(ctx, base);
    if (sampler < kJc2TexMarks.size()) {
      sa2::renut::Mark(device, kJc2TexMarks[sampler]);
    } else if (device == sa2::renut::MarkedDevice() || device == sa2::renut::t_cb_marks.device) {
      sa2::renut::MarkAll();
    }
  }
  if (prof) {
    t_set_prof.tex_ticks += timeshift::telemetry::NowTicks() - t0;
    ++t_set_prof.tex_cnt;
    BumpSetterBatch();
  }
}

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
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>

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
    timeshift::telemetry::PerfScope draw_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_draw_ticks : timeshift::telemetry::g_prof_wk_draw_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_draw_cnt : &timeshift::telemetry::g_prof_wk_draw_cnt);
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
    const uint32_t prim = ctx.r4.u32, start = ctx.r5.u32, count = ctx.r6.u32;
    const bool recording = renut::gpu::IsRecordingCommandBuffer(device);
    if (recording) {
      renut::gpu::FlushRecordedVertices(device);
    } else {
      timeshift::renderer::FlushPendingDraw(device);
    }
    timeshift::renderer::DrawPrimitive(device, prim, start, count);
    if (!recording) {
      timeshift::renderer::ConsumeImmediatePending(device);
    }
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
    timeshift::telemetry::PerfScope draw_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_draw_ticks : timeshift::telemetry::g_prof_wk_draw_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_draw_cnt : &timeshift::telemetry::g_prof_wk_draw_cnt);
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
    const uint32_t prim = ctx.r4.u32, start_idx = ctx.r6.u32, count = ctx.r7.u32;
    const int32_t base_vtx = ctx.r5.s32;
    const bool recording = renut::gpu::IsRecordingCommandBuffer(device);
    if (recording) {
      renut::gpu::FlushRecordedVertices(device);
    } else {
      timeshift::renderer::FlushPendingDraw(device);
    }
    timeshift::renderer::DrawIndexed(device, prim, base_vtx, start_idx, count);
    if (!recording) {
      timeshift::renderer::ConsumeImmediatePending(device);
    }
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
    timeshift::telemetry::PerfScope draw_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_draw_ticks : timeshift::telemetry::g_prof_wk_draw_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_draw_cnt : &timeshift::telemetry::g_prof_wk_draw_cnt);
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
    timeshift::telemetry::PerfScope draw_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_draw_ticks : timeshift::telemetry::g_prof_wk_draw_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_draw_cnt : &timeshift::telemetry::g_prof_wk_draw_cnt,
        !is_nested);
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
    const bool recording = !is_nested && renut::gpu::IsRecordingCommandBuffer(device);
    uint64_t saved_p0 = 0, saved_p1 = 0;
    if (recording) {
      if (const auto* d = renut::gpu::GuestPtr<const renut::gpu::d3d::Device>(device)) {
        saved_p0 = uint64_t(d->m_Pending[0]);
        saved_p1 = uint64_t(d->m_Pending[1]);
      }
    }
    __imp__sub_82C761E8(ctx, base);
    if (current_up) current_up->succeeded = (ctx.r3.u32 != 0);
    if (!is_nested && ctx.r3.u32) {
      if (recording) {
        if (auto* d = renut::gpu::GuestPtr<renut::gpu::d3d::Device>(device)) {
          d->m_Pending[0] = uint64_t(d->m_Pending[0]) | saved_p0;
          d->m_Pending[1] = uint64_t(d->m_Pending[1]) | saved_p1;
        }
      }
      timeshift::renderer::BeginVerticesCompleted(device, primitive, count, stride, ctx.r3.u32);
    }
    if (!is_nested) sa2::renut::MarkAll();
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
    timeshift::telemetry::PerfScope draw_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_draw_ticks : timeshift::telemetry::g_prof_wk_draw_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_draw_cnt : &timeshift::telemetry::g_prof_wk_draw_cnt,
        !is_nested);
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
    const bool recording = !is_nested && renut::gpu::IsRecordingCommandBuffer(device);
    uint64_t saved_p0 = 0, saved_p1 = 0;
    if (recording) {
      if (const auto* d = renut::gpu::GuestPtr<const renut::gpu::d3d::Device>(device)) {
        saved_p0 = uint64_t(d->m_Pending[0]);
        saved_p1 = uint64_t(d->m_Pending[1]);
      }
    }
    __imp__sub_82C76680(ctx, base);
    if (current_up) current_up->succeeded = (ctx.r3.u32 == 0);
    if (!is_nested && ctx.r3.u32 == 0) {
      if (recording) {
        if (auto* d = renut::gpu::GuestPtr<renut::gpu::d3d::Device>(device)) {
          d->m_Pending[0] = uint64_t(d->m_Pending[0]) | saved_p0;
          d->m_Pending[1] = uint64_t(d->m_Pending[1]) | saved_p1;
        }
      }
      timeshift::renderer::BeginIndexedCompleted(
          device, primitive, vertex_base, vertices, count, format, stride,
          Word(base, out_vertices), Word(base, out_indices));
    }
    if (!is_nested) sa2::renut::MarkAll();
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
    timeshift::telemetry::PerfScope draw_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_draw_ticks : timeshift::telemetry::g_prof_wk_draw_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_draw_cnt : &timeshift::telemetry::g_prof_wk_draw_cnt);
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
    timeshift::telemetry::PerfScope draw_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_draw_ticks : timeshift::telemetry::g_prof_wk_draw_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_draw_cnt : &timeshift::telemetry::g_prof_wk_draw_cnt);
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

template <sa2::renut::ChunkBits Bits>
inline void ForwardAndMarkFixed(PPCFunc* fn, PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  fn(ctx, base);
  sa2::renut::MarkFixed<Bits.w[0], Bits.w[1]>(device);
}

inline void ForwardAndMarkAll(PPCFunc* fn, PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  fn(ctx, base);
  if (device == sa2::renut::MarkedDevice() || device == sa2::renut::t_cb_marks.device) {
    sa2::renut::MarkAll();
  }
}

}  // namespace

#define JC2_MARK_FIXED_HOOK(addr, bits) \
  REX_EXTERN(__imp__##addr);            \
  REX_EXTERN(addr) { ForwardAndMarkFixed<bits>(__imp__##addr, ctx, base); }

#define JC2_MARK_ALL_HOOK(addr) \
  REX_EXTERN(__imp__##addr);    \
  REX_EXTERN(addr) { ForwardAndMarkAll(__imp__##addr, ctx, base); }

// SetVertexDeclaration (0x821C4E50): 5-insn leaf storing decl + m_Pending[2] bit 19.
REX_EXTERN(sub_821C4E50) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t be_decl = __builtin_bswap32(ctx.r4.u32);
  std::memcpy(base + device + 11992u, &be_decl, sizeof(be_decl));
  uint64_t pending2_be = 0;
  std::memcpy(&pending2_be, base + device + 16u, sizeof(pending2_be));
  pending2_be |= __builtin_bswap64(0x80000ull);
  std::memcpy(base + device + 16u, &pending2_be, sizeof(pending2_be));
  sa2::renut::MarkFixed<kJc2BitsVertexDecl.w[0], kJc2BitsVertexDecl.w[1]>(device);
}

JC2_MARK_FIXED_HOOK(sub_821BF328, kJc2BitsIndices)      // SetIndices
JC2_MARK_FIXED_HOOK(sub_821C4A78, kJc2BitsPixelShader)  // SetPixelShader
JC2_MARK_FIXED_HOOK(sub_821C4C80, kJc2BitsVertexShader) // SetVertexShader
JC2_MARK_FIXED_HOOK(sub_821BF730, kJc2BitsViewport)     // SetViewport
JC2_MARK_FIXED_HOOK(sub_821BFA38, kJc2BitsScissor)      // SetScissorRect

JC2_MARK_ALL_HOOK(sub_821C00F0)  // SetRenderTargets
JC2_MARK_ALL_HOOK(sub_821BFE18)  // SetDepthStencilSurface
JC2_MARK_ALL_HOOK(sub_821BDB10)  // SetRenderTarget helper
JC2_MARK_ALL_HOOK(sub_821BD570)  // SetDepthStencil helper

// SetStreamSource(device, stream, vb, offset, stride)
REX_EXTERN(__imp__sub_821BF208);
REX_EXTERN(sub_821BF208) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t stream = ctx.r4.u32;
  __imp__sub_821BF208(ctx, base);
  if (stream < kJc2StreamMarks.size()) {
    sa2::renut::Mark(device, kJc2StreamMarks[stream]);
  } else if (device == sa2::renut::MarkedDevice() || device == sa2::renut::t_cb_marks.device) {
    sa2::renut::MarkAll();
  }
}

// SetTexture(device, sampler, tex)
REX_EXTERN(__imp__sub_821C2838);
REX_EXTERN(sub_821C2838) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t sampler = ctx.r4.u32;
  __imp__sub_821C2838(ctx, base);
  if (sampler < kJc2TexMarks.size()) {
    sa2::renut::Mark(device, kJc2TexMarks[sampler]);
  } else if (device == sa2::renut::MarkedDevice() || device == sa2::renut::t_cb_marks.device) {
    sa2::renut::MarkAll();
  }
}

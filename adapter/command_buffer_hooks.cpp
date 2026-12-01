#include "device_registry.h"
#include "draw_runtime_bridge.h"
#include "perf_breakdown.h"
#include "live_diag.h"
#include "timeshift_device_layout.h"

#include "renut_engine/gpu/guest/callbacks.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/sa2_setter_marks.h"

#include <rex/logging.h>
#include <rex/ppc.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <exception>

REX_EXTERN(__imp__sub_821BBA38);  // BeginCommandBuffer
REX_EXTERN(__imp__sub_821BC0C0);  // EndCommandBuffer
REX_EXTERN(__imp__sub_821BC498);  // RunCommandBuffer
REX_EXTERN(__imp__sub_821BA040);  // UnsetAll
REX_EXTERN(__imp__sub_821BBF90);  // QueryBufferSpace

namespace renut::gpu {
uint32_t RecordedOpCount(uint32_t device_va);
}  // namespace renut::gpu

namespace {

bool Owned(uint32_t device) {
  return timeshift::renderer::DeviceLifecycleHooksEnabled() &&
         timeshift::renderer::DeviceRegistryRuntime().Contains(device);
}

uint32_t Word(std::span<const uint8_t> p, uint32_t at) {
  return (uint32_t(p[at]) << 24) | (uint32_t(p[at + 1]) << 16) |
         (uint32_t(p[at + 2]) << 8) | uint32_t(p[at + 3]);
}

void Put(std::span<uint8_t> p, uint32_t at, uint32_t value) {
  p[at] = uint8_t(value >> 24);
  p[at + 1] = uint8_t(value >> 16);
  p[at + 2] = uint8_t(value >> 8);
  p[at + 3] = uint8_t(value);
}

constexpr uint32_t kCbSize = 160;
constexpr uint32_t kCbFlags = 108;
constexpr uint32_t kCbChainTail = 120;
constexpr uint32_t kCbRingCur = 136;
constexpr uint32_t kCbRingEnd = 140;
constexpr uint32_t kCbRingGpu = 144;

}  // namespace

REX_EXTERN(sub_821BBA38) {  // BeginCommandBuffer
  const uint32_t device = ctx.r3.u32;
  const uint32_t command_buffer = ctx.r4.u32;
  const uint32_t flags = ctx.r5.u32;
  try {
    if (!timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      __imp__sub_821BBA38(ctx, base);
      return;
    }
    const uint64_t cb_t0 = timeshift::telemetry::NowTicks();
    auto& registry = timeshift::renderer::DeviceRegistryRuntime();
    bool owned = false;
    auto lease = registry.AcquireIfOwned(device, false, owned);
    if (!owned) {
      __imp__sub_821BBA38(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    (is_gt ? timeshift::telemetry::g_prof_gt_cb_cnt : timeshift::telemetry::g_prof_wk_cb_cnt)
        .fetch_add(1, std::memory_order_relaxed);

    timeshift::renderer::FlushPendingDraw(device);
    jc2::diag::g_live_diag.cb_stage.store(1, std::memory_order_release);
    jc2::diag::g_live_diag.last_cb_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);
    const bool is_title = (lease && lease->title);
    if (lease) {
      if (is_title && !renut::gpu::IsRecordingCommandBuffer(device) &&
          lease->sources.HasOpenChunks()) {
        lease->sources.Submit();
      }
      lease = {};
    }

    const uint64_t gt0 = timeshift::telemetry::NowTicks();
    __imp__sub_821BBA38(ctx, base);
    (is_gt ? timeshift::telemetry::g_prof_gt_cb_guest_ticks : timeshift::telemetry::g_prof_wk_cb_guest_ticks)
        .fetch_add(timeshift::telemetry::NowTicks() - gt0, std::memory_order_relaxed);
    if (command_buffer) {
      renut::gpu::BeginRecording(device, command_buffer);
      if (is_title) {
        sa2::renut::MarkAll();
      }
    }
    const uint64_t cb_dt = timeshift::telemetry::NowTicks() - cb_t0;
    (is_gt ? timeshift::telemetry::g_prof_gt_cb_ticks : timeshift::telemetry::g_prof_wk_cb_ticks)
        .fetch_add(cb_dt, std::memory_order_relaxed);
    timeshift::telemetry::g_prof_cb_beg_ticks.fetch_add(cb_dt, std::memory_order_relaxed);

    static std::atomic<uint64_t> s_begin_count{0};
    const uint64_t n = s_begin_count.fetch_add(1, std::memory_order_relaxed) + 1;
    timeshift::telemetry::g_diag_beg_cb.store(n, std::memory_order_relaxed);
    jc2::diag::g_live_diag.beg_cb.store(n, std::memory_order_relaxed);
    jc2::diag::g_live_diag.cb_stage.store(2, std::memory_order_release);
    if (n <= 8 || (n % 500) == 0) {
      REXLOG_INFO("[cmdbuf] BeginCommandBuffer #{}: dev=0x{:08X}, cb=0x{:08X}, flags=0x{:X}, recording={}",
                  n, device, command_buffer, flags, command_buffer != 0);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[cmdbuf] sub_821BBA38 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_821BC0C0) {  // EndCommandBuffer
  const uint32_t device = ctx.r3.u32;
  try {
    if (!timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      __imp__sub_821BC0C0(ctx, base);
      return;
    }
    const uint64_t cb_t0 = timeshift::telemetry::NowTicks();
    auto& registry = timeshift::renderer::DeviceRegistryRuntime();
    bool owned = false;
    auto lease = registry.AcquireIfOwned(device, false, owned);
    if (!owned) {
      __imp__sub_821BC0C0(ctx, base);
      return;
    }
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    timeshift::telemetry::PerfScope cb_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_cb_ticks : timeshift::telemetry::g_prof_wk_cb_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_cb_cnt : &timeshift::telemetry::g_prof_wk_cb_cnt);
    timeshift::telemetry::PerfScope cb_end_prof(
        timeshift::telemetry::g_prof_cb_end_ticks);
    (void)cb_t0;
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }

    timeshift::renderer::FlushPendingDraw(device);
    jc2::diag::g_live_diag.cb_stage.store(3, std::memory_order_release);
    jc2::diag::g_live_diag.last_cb_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);

    auto* dev_ptr = rex::memory::GuestPtr<uint8_t*>(base, device);
    if (!dev_ptr) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }
    std::span<uint8_t> dev(dev_ptr, timeshift::d3d6274::layout::allocation_bytes);
    uint32_t command_buffer = Word(dev, timeshift::d3d6274::layout::command_buffer);
    uint8_t* cb_ptr = command_buffer ? rex::memory::GuestPtr<uint8_t*>(base, command_buffer) : nullptr;
    if (cb_ptr) {
      std::span<uint8_t> cb(cb_ptr, kCbSize);
      if (Word(cb, kCbFlags) & 0x8000u) {
        std::memset(dev.data(), 0, 40);
      }
    }

    PPCContext unset_ctx = ctx;
    unset_ctx.r3.u64 = device;
    {
      const uint64_t gt0 = timeshift::telemetry::NowTicks();
      __imp__sub_821BA040(unset_ctx, base);
      (is_gt ? timeshift::telemetry::g_prof_gt_cb_guest_ticks : timeshift::telemetry::g_prof_wk_cb_guest_ticks)
          .fetch_add(timeshift::telemetry::NowTicks() - gt0, std::memory_order_relaxed);
    }
    ctx.fpscr = unset_ctx.fpscr;

    bool oom = false;
    {
      Put(dev, timeshift::d3d6274::layout::command_buffer, 0);
      oom = (dev[timeshift::d3d6274::layout::swap_flags] & 0x20u) != 0;

      if (cb_ptr) {
        std::span<uint8_t> cb(cb_ptr, kCbSize);
        uint32_t cb_flags = Word(cb, kCbFlags);
        if (cb_flags & 0x1000u) {
          Put(cb, kCbChainTail, 0);
        }
        Put(cb, kCbRingCur, Word(dev, 48) + 4);
        Put(cb, kCbRingEnd, Word(dev, 52));
        Put(cb, kCbRingGpu, 0);
        Put(cb, kCbFlags, (cb_flags & ~0xFu) | (oom ? 7u : 1u));
      }
    }

    const bool is_title = lease->title;
    lease->sources.ReclaimRecordingScratch();
    lease->sources.RewindPackets();

    dev[timeshift::d3d6274::layout::swap_flags] |= 0x20u;

    sa2::renut::EndCbMarks(device);
    if (is_title) {
      sa2::renut::MarkAll();
    }
    ctx.r3.u64 = oom ? 0x8007000Eu : 0u;

    static std::atomic<uint64_t> s_end_count{0};
    const uint64_t n = s_end_count.fetch_add(1, std::memory_order_relaxed) + 1;
    timeshift::telemetry::g_diag_end_cb.store(n, std::memory_order_relaxed);
    jc2::diag::g_live_diag.end_cb.store(n, std::memory_order_relaxed);
    jc2::diag::g_live_diag.cb_stage.store(4, std::memory_order_release);
    if (n <= 8 || (n % 500) == 0) {
      REXLOG_INFO("[cmdbuf] EndCommandBuffer #{}: dev=0x{:08X}, cb=0x{:08X}, oom={}",
                  n, device, command_buffer, oom);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[cmdbuf] sub_821BC0C0 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

REX_EXTERN(sub_821BC498) {  // RunCommandBuffer
  const uint32_t device = ctx.r3.u32;
  const uint32_t command_buffer = ctx.r4.u32;
  const uint32_t predication_select = ctx.r5.u32;
  (void)predication_select;
  try {
    if (!timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      __imp__sub_821BC498(ctx, base);
      return;
    }
    auto& registry = timeshift::renderer::DeviceRegistryRuntime();
    bool owned = false;
    auto lease = registry.AcquireIfOwned(device, false, owned);
    if (!owned) {
      __imp__sub_821BC498(ctx, base);
      return;
    }
    if (!command_buffer || !lease) return;
    const bool is_gt = timeshift::telemetry::t_is_game_thread;
    timeshift::telemetry::PerfScope cb_prof(
        is_gt ? timeshift::telemetry::g_prof_gt_cb_ticks : timeshift::telemetry::g_prof_wk_cb_ticks,
        is_gt ? &timeshift::telemetry::g_prof_gt_cb_cnt : &timeshift::telemetry::g_prof_wk_cb_cnt);
    timeshift::telemetry::PerfScope cb_run_prof(
        timeshift::telemetry::g_prof_cb_run_ticks);

    timeshift::renderer::FlushPendingDraw(device);
    jc2::diag::g_live_diag.cb_stage.store(5, std::memory_order_release);
    jc2::diag::g_live_diag.last_cb_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);
    const bool recording = renut::gpu::IsRecordingCommandBuffer(device);
    if (recording) {
      renut::gpu::RecordRun(device, command_buffer);
    } else {
      renut::gpu::RunReadyCallbacks();
      renut::gpu::QueueRunCommandBuffer(device, command_buffer);
    }
    if (lease->title) {
      sa2::renut::MarkAll();
    }

    static std::atomic<uint64_t> s_run_count{0};
    const uint64_t n = s_run_count.fetch_add(1, std::memory_order_relaxed) + 1;
    timeshift::telemetry::g_diag_run_cb.store(n, std::memory_order_relaxed);
    jc2::diag::g_live_diag.run_cb.store(n, std::memory_order_relaxed);
    jc2::diag::g_live_diag.cb_stage.store(6, std::memory_order_release);
    if (n <= 8 || (n % 500) == 0) {
      REXLOG_INFO("[cmdbuf] RunCommandBuffer #{}: dev=0x{:08X}, cb=0x{:08X}, nested={}",
                  n, device, command_buffer, recording);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[cmdbuf] sub_821BC498 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821BBF90) {  // QueryBufferSpace
  const uint32_t device = ctx.r3.u32;
  const uint32_t used_ptr = ctx.r4.u32;
  const uint64_t cb_t0 = timeshift::telemetry::NowTicks();
  __imp__sub_821BBF90(ctx, base);
  const uint64_t gt_dt = timeshift::telemetry::NowTicks() - cb_t0;
  try {
    if (Owned(device) && used_ptr && renut::gpu::IsRecordingCommandBuffer(device)) {
      const uint32_t ops = renut::gpu::RecordedOpCount(device);
      if (ops > 0) {
        if (auto* used_host = rex::memory::GuestPtr<uint8_t*>(base, used_ptr)) {
          std::span<uint8_t> p(used_host, 4);
          const uint32_t orig_used = Word(p, 0);
          const uint32_t new_used = orig_used + ops * 64u;
          Put(p, 0, new_used);
          static std::atomic<uint64_t> s_qbs_adjusted{0};
          const uint64_t hit = s_qbs_adjusted.fetch_add(1, std::memory_order_relaxed) + 1;
          if (hit == 1 || hit == 5 || hit == 100 || hit == 1000 || (hit % 50000) == 0) {
            REXLOG_INFO("[cmdbuf] QueryBufferSpace adjusted #{}: dev=0x{:08X}, ops={}, used {} -> {}",
                        hit, device, ops, orig_used, new_used);
          }
        }
      }
      const uint64_t qbs_dt = timeshift::telemetry::NowTicks() - cb_t0;
      const bool is_gt = timeshift::telemetry::t_is_game_thread;
      (is_gt ? timeshift::telemetry::g_prof_gt_cb_guest_ticks : timeshift::telemetry::g_prof_wk_cb_guest_ticks)
          .fetch_add(gt_dt, std::memory_order_relaxed);
      (is_gt ? timeshift::telemetry::g_prof_gt_cb_ticks : timeshift::telemetry::g_prof_wk_cb_ticks)
          .fetch_add(qbs_dt, std::memory_order_relaxed);
      timeshift::telemetry::g_prof_cb_qbs_ticks.fetch_add(qbs_dt, std::memory_order_relaxed);
      (is_gt ? timeshift::telemetry::g_prof_gt_cb_cnt : timeshift::telemetry::g_prof_wk_cb_cnt)
          .fetch_add(1, std::memory_order_relaxed);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[cmdbuf] sub_821BBF90 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

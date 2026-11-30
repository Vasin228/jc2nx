#include "device_registry.h"
#include "draw_runtime_bridge.h"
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
    if (!Owned(device)) {
      __imp__sub_821BBA38(ctx, base);
      return;
    }

    timeshift::renderer::FlushPendingDraw(device);
    {
      auto& registry = timeshift::renderer::DeviceRegistryRuntime();
      auto lease = registry.Acquire(device, false);
      if (lease && lease->title && !renut::gpu::IsRecordingCommandBuffer(device)) {
        lease->sources.Submit();
      }
    }

    __imp__sub_821BBA38(ctx, base);
    if (command_buffer) {
      renut::gpu::BeginRecording(device, command_buffer);
      sa2::renut::MarkAll();
    }

    static std::atomic<uint64_t> s_begin_count{0};
    const uint64_t n = s_begin_count.fetch_add(1, std::memory_order_relaxed) + 1;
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
    if (!Owned(device)) {
      __imp__sub_821BC0C0(ctx, base);
      return;
    }

    auto& registry = timeshift::renderer::DeviceRegistryRuntime();
    auto lease = registry.Acquire(device, false);
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }

    timeshift::renderer::FlushPendingDraw(device);

    uint32_t command_buffer = 0;
    {
      auto dev = registry.Memory().Map(device, timeshift::d3d6274::layout::allocation_bytes);
      if (dev.size() < timeshift::d3d6274::layout::allocation_bytes) {
        ctx.r3.u64 = 0x80004005u;
        return;
      }
      command_buffer = Word(dev, timeshift::d3d6274::layout::command_buffer);
      if (command_buffer) {
        auto cb = registry.Memory().Map(command_buffer, kCbSize);
        if (cb.size() == kCbSize && (Word(cb, kCbFlags) & 0x8000u)) {
          std::memset(dev.data(), 0, 40);
        }
      }
    }

    PPCContext unset_ctx = ctx;
    unset_ctx.r3.u64 = device;
    __imp__sub_821BA040(unset_ctx, base);
    ctx.fpscr = unset_ctx.fpscr;

    bool oom = false;
    {
      auto dev = registry.Memory().Map(device, timeshift::d3d6274::layout::allocation_bytes);
      if (dev.size() < timeshift::d3d6274::layout::allocation_bytes) {
        ctx.r3.u64 = 0x80004005u;
        return;
      }
      Put(dev, timeshift::d3d6274::layout::command_buffer, 0);
      oom = (dev[timeshift::d3d6274::layout::swap_flags] & 0x20u) != 0;

      if (command_buffer) {
        auto cb = registry.Memory().Map(command_buffer, kCbSize);
        if (cb.size() == kCbSize) {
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
    }

    lease->sources.ReclaimRecordingScratch();
    lease->sources.RewindPackets();

    {
      auto dev = registry.Memory().Map(device, timeshift::d3d6274::layout::allocation_bytes);
      if (dev.size() >= timeshift::d3d6274::layout::allocation_bytes) {
        dev[timeshift::d3d6274::layout::swap_flags] |= 0x20u;
      }
    }

    sa2::renut::MarkAll();
    ctx.r3.u64 = oom ? 0x8007000Eu : 0u;

    static std::atomic<uint64_t> s_end_count{0};
    const uint64_t n = s_end_count.fetch_add(1, std::memory_order_relaxed) + 1;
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
    if (!Owned(device)) {
      __imp__sub_821BC498(ctx, base);
      return;
    }
    if (!command_buffer) return;

    auto& registry = timeshift::renderer::DeviceRegistryRuntime();
    auto lease = registry.Acquire(device, false);
    if (!lease) return;

    timeshift::renderer::FlushPendingDraw(device);
    const bool recording = renut::gpu::IsRecordingCommandBuffer(device);
    if (recording) {
      renut::gpu::RecordRun(device, command_buffer);
    } else {
      renut::gpu::RunReadyCallbacks();
      renut::gpu::QueueRunCommandBuffer(device, command_buffer);
    }
    sa2::renut::MarkAll();

    static std::atomic<uint64_t> s_run_count{0};
    const uint64_t n = s_run_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 500) == 0) {
      REXLOG_INFO("[cmdbuf] RunCommandBuffer #{}: dev=0x{:08X}, cb=0x{:08X}, nested={}",
                  n, device, command_buffer, recording);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[cmdbuf] sub_821BC498 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

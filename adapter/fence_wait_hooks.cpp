#include "device_registry.h"
#include "perf_breakdown.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include <rex/logging.h>
#include <rex/ppc.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>

REX_EXTERN(__imp__sub_821B9CA0);  // CBlocker_Check
REX_EXTERN(__imp__sub_821C3168);  // CBlocker_WatchdogDiag
REX_EXTERN(__imp__sub_821B8418);  // BlockOnFence

namespace {
std::atomic<uint32_t> g_render_stage{0};

struct ActiveBlockWait {
  uint32_t device = 0;
  uint32_t fence = 0;
  uint32_t type = 0;
  uint32_t no_kick = 0;
  uint32_t caller_lr = 0;
};
thread_local ActiveBlockWait* active_block_wait = nullptr;

struct ActiveBlockWaitScope {
  ActiveBlockWait wait;
  ActiveBlockWait* previous = active_block_wait;
  ActiveBlockWaitScope(uint32_t d, uint32_t f, uint32_t t, uint32_t nk, uint32_t lr)
      : wait{d, f, t, nk, lr} {
    active_block_wait = &wait;
  }
  ~ActiveBlockWaitScope() { active_block_wait = previous; }
};

struct NativePoll;
thread_local NativePoll* active_poll = nullptr;
struct NativePoll {
  uint32_t device;
  bool watchdog = false;
  NativePoll* previous;
  explicit NativePoll(uint32_t d) : device(d), previous(active_poll) { active_poll = this; }
  ~NativePoll() { active_poll = previous; }
};

uint32_t BeWord(std::span<const uint8_t> s) {
  return s.size() == 4 ? (uint32_t(s[0]) << 24 | uint32_t(s[1]) << 16 |
                          uint32_t(s[2]) << 8 | s[3])
                       : 0u;
}
}  // namespace

extern "C" void rex_watchdog_set_render_stage(uint32_t stage) {
  g_render_stage.store(stage, std::memory_order_relaxed);
}

REX_EXTERN(sub_821B8418) {  // BlockOnFence
  try {
    if (timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      auto& registry = timeshift::renderer::DeviceRegistryRuntime();
      if (registry.Contains(ctx.r3.u32)) {
        bool skip_wait = (ctx.r4.u32 == 0);
        {
          auto lease = registry.Acquire(ctx.r3.u32, true);
          if (!lease) throw std::logic_error("fence wait on an unavailable owned device");
          const auto tag = registry.Memory().Read(ctx.r3.u32 + 10908, 4);
          if (tag.size() != 4) throw std::logic_error("owned fence tag unavailable");
          const uint32_t current = BeWord(tag);
          const auto completed = registry.ReadOwnedCompletion(ctx.r3.u32, lease->sources.BootstrapMemory().fence);
          const uint32_t cb = BeWord(registry.Memory().Read(ctx.r3.u32 + 13724, 4));
          if (cb != 0 ||
              uint32_t(current - ctx.r4.u32) >= uint32_t(current - completed.value_or(0)) ||
              (ctx.r4.u32 == current && lease->sources.InSegment())) {
            skip_wait = true;
          } else if (ctx.r4.u32 == current && (ctx.r7.u32 & 0xFF) != 0) {
            lease->sources.Submit();
            static std::atomic<uint32_t> s_nokick_logs{0};
            if (s_nokick_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
              REXLOG_INFO("[fence_wait] no_kick override: dev=0x{:08X}, fence=0x{:08X}, type={}, lr=0x{:08X}, completed=0x{:08X}",
                          ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, uint32_t(ctx.lr), completed.value_or(0));
              std::fflush(stdout);
            }
          }
        }
        if (skip_wait) return;
        ActiveBlockWaitScope block_scope(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r7.u32 & 0xFF, uint32_t(ctx.lr));
        timeshift::telemetry::FenceWaitScope wait_scope;
        __imp__sub_821B8418(ctx, base);
        return;
      }
    }
    __imp__sub_821B8418(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[fence_wait] sub_821B8418 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821B9CA0) {  // CBlocker_Check
  try {
    if (timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      auto& registry = timeshift::renderer::DeviceRegistryRuntime();
      const auto bytes = registry.Memory().Read(ctx.r3.u32, 4);
      if (bytes.size() == 4) {
        const uint32_t device = BeWord(bytes);
        if (registry.Contains(device)) {
          registry.Memory().RunCallbacks();
          uint32_t previous = 0;
          std::optional<uint32_t> completed;
          uint32_t current = 0;
          uint32_t cb = 0;
          bool in_seg = false;
          bool need_wait = false;
          {
            auto lease = registry.Acquire(device, true);
            if (!lease) throw std::logic_error("wait poll on an unavailable owned device");
            const auto prior = registry.Memory().Read(ctx.r3.u32 + 8, 4);
            if (prior.size() != 4) throw std::logic_error("owned wait state unavailable");
            previous = BeWord(prior);
            completed = registry.ReadOwnedCompletion(device, lease->sources.BootstrapMemory().fence);
            current = BeWord(registry.Memory().Read(device + 10908, 4));
            cb = BeWord(registry.Memory().Read(device + 13724, 4));
            in_seg = lease->sources.InSegment();
            need_wait = (completed == previous);
          }
          timeshift::telemetry::FenceWaitScope wait_scope;
          static thread_local uint32_t s_wait_iter = 0;
          if (need_wait) {
            if (!registry.Memory().WaitProgress(std::chrono::milliseconds(1)))
              throw std::runtime_error("ReNut source wait cannot progress: render queue stopped");
            if (s_wait_iter == 2000) {
              static std::atomic<uint32_t> s_stall_logs{0};
              if (s_stall_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                const auto* bw = active_block_wait;
                REXLOG_WARN("[fence_wait] 2s stall: dev=0x{:08X}, target=0x{:08X}, type={}, no_kick={}, lr=0x{:08X}, prev=0x{:08X}, completed=0x{:08X}, current=0x{:08X}, in_seg={}, cb=0x{:08X}, frames_done={}, render_stage={}, cb_reached={}/{}",
                            device, bw ? bw->fence : 0u, bw ? bw->type : 0u, bw ? bw->no_kick : 0u,
                            bw ? bw->caller_lr : 0u, previous, completed.value_or(0), current,
                            in_seg, cb, renut::gpu::render_thread::FramesDone(),
                            g_render_stage.load(std::memory_order_relaxed),
                            renut::gpu::render_thread::CallbacksReached(),
                            registry.Memory().LastCallback());
                std::fflush(stdout);
              }
            }
            if (s_wait_iter < 64) {
              std::this_thread::yield();
            } else if (s_wait_iter < 84) {
              std::this_thread::sleep_for(std::chrono::microseconds(100));
            } else {
              std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            ++s_wait_iter;
          } else {
            s_wait_iter = 0;
          }
          NativePoll poll(device);
          __imp__sub_821B9CA0(ctx, base);
          if (poll.watchdog) {
            static std::atomic<uint32_t> s_wd_logs{0};
            if (s_wd_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
              REXLOG_WARN("[fence_wait] 5s watchdog: dev=0x{:08X}, prev=0x{:08X}, completed=0x{:08X}, current=0x{:08X}, frames_done={}",
                          device, previous, completed.value_or(0), current, renut::gpu::render_thread::FramesDone());
              std::fflush(stdout);
            }
            ctx.r3.u64 = 1;
          }
          return;
        }
      }
    }
    __imp__sub_821B9CA0(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[fence_wait] sub_821B9CA0 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

REX_EXTERN(sub_821C3168) {  // CBlocker_WatchdogDiag
  try {
    if (timeshift::renderer::DeviceLifecycleHooksEnabled() &&
        timeshift::renderer::DeviceRegistryRuntime().Contains(ctx.r3.u32)) {
      if (active_poll && active_poll->device == ctx.r3.u32) {
        active_poll->watchdog = true;
        return;
      }
      throw std::runtime_error("legacy GPU diagnostic requested outside a native wait poll");
    }
    __imp__sub_821C3168(ctx, base);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[fence_wait] sub_821C3168 EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
  }
}

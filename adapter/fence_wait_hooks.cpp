#include "device_registry.h"
#include "perf_breakdown.h"
#include <rex/ppc.h>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>

REX_EXTERN(__imp__sub_821B9CA0);  // CBlocker_Check
REX_EXTERN(__imp__sub_821C3168);  // CBlocker_WatchdogDiag
REX_EXTERN(__imp__sub_821B8418);  // BlockOnFence

namespace {
struct NativePoll;
thread_local NativePoll* active_poll = nullptr;
struct NativePoll {
  uint32_t device;
  bool watchdog = false;
  NativePoll* previous;
  explicit NativePoll(uint32_t d) : device(d), previous(active_poll) { active_poll = this; }
  ~NativePoll() { active_poll = previous; }
};
}  // namespace

REX_EXTERN(sub_821B8418) {  // BlockOnFence
  try {
    if (timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      auto& registry = timeshift::renderer::DeviceRegistryRuntime();
      if (registry.Contains(ctx.r3.u32)) {
        auto lease = registry.Acquire(ctx.r3.u32, true);
        if (!lease) throw std::logic_error("fence wait on an unavailable owned device");
        timeshift::telemetry::FenceWaitScope wait_scope;
        const auto tag = registry.Memory().Read(ctx.r3.u32 + 10908, 4);
        if (tag.size() != 4) throw std::logic_error("owned fence tag unavailable");
        const uint32_t current = uint32_t(tag[0]) << 24 | uint32_t(tag[1]) << 16 |
                                 uint32_t(tag[2]) << 8 | tag[3];
        if (ctx.r4.u32 == current && lease->sources.InSegment()) return;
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
        const uint32_t device = uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 |
                                uint32_t(bytes[2]) << 8 | bytes[3];
        if (registry.Contains(device)) {
          auto lease = registry.Acquire(device, true);
          if (!lease) throw std::logic_error("wait poll on an unavailable owned device");
          timeshift::telemetry::FenceWaitScope wait_scope;
          registry.Memory().RunCallbacks();
          const auto prior = registry.Memory().Read(ctx.r3.u32 + 8, 4);
          if (prior.size() != 4) throw std::logic_error("owned wait state unavailable");
          const uint32_t previous = uint32_t(prior[0]) << 24 | uint32_t(prior[1]) << 16 |
                                    uint32_t(prior[2]) << 8 | prior[3];
          const auto completed = registry.ReadOwnedCompletion(device, lease->sources.BootstrapMemory().fence);
          static thread_local uint32_t s_wait_iter = 0;
          if (completed == previous) {
            if (!registry.Memory().WaitProgress(std::chrono::milliseconds(1)))
              throw std::runtime_error("ReNut source wait cannot progress: render queue stopped");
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
          if (poll.watchdog) ctx.r3.u64 = 1;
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

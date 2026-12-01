#include "device_registry.h"
#include "perf_breakdown.h"
#include "live_diag.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include <rex/logging.h>
#include <rex/ppc.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <thread>

REX_EXTERN(__imp__sub_821B9CA0);  // CBlocker_Check
REX_EXTERN(__imp__sub_821C3168);  // CBlocker_WatchdogDiag
REX_EXTERN(__imp__sub_821B8418);  // BlockOnFence

namespace {
std::atomic<uint32_t> g_render_stage{0};
std::atomic<uint32_t> g_fw_phase{0};
std::atomic<uint32_t> g_fw_dev{0};
std::atomic<uint32_t> g_fw_target{0};
std::atomic<uint32_t> g_fw_completed{0};
std::atomic<uint32_t> g_fw_current{0};
std::atomic<uint32_t> g_fw_lr{0};
std::atomic<uint32_t> g_fw_iter{0};
std::atomic<uint32_t> g_fw_need_wait{0};
std::atomic<uint64_t> g_fw_enter_ms{0};

uint64_t NowMs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

struct ActiveBlockWait {
  uint32_t device = 0;
  uint32_t fence = 0;
  uint32_t type = 0;
  uint32_t no_kick = 0;
  uint32_t caller_lr = 0;
  uint64_t enter_ms = 0;
  uint64_t last_stall_log_ms = 0;
};
thread_local ActiveBlockWait* active_block_wait = nullptr;

struct ActiveBlockWaitScope {
  ActiveBlockWait wait;
  ActiveBlockWait* previous = active_block_wait;
  uint32_t prev_phase = g_fw_phase.load(std::memory_order_relaxed);
  ActiveBlockWaitScope(uint32_t d, uint32_t f, uint32_t t, uint32_t nk, uint32_t lr,
                       uint32_t completed, uint32_t current)
      : wait{d, f, t, nk, lr, NowMs(), 0} {
    active_block_wait = &wait;
    if (!previous) {
      g_fw_dev.store(d, std::memory_order_relaxed);
      g_fw_target.store(f, std::memory_order_relaxed);
      g_fw_completed.store(completed, std::memory_order_relaxed);
      g_fw_current.store(current, std::memory_order_relaxed);
      g_fw_lr.store(lr, std::memory_order_relaxed);
      g_fw_iter.store(0, std::memory_order_relaxed);
      g_fw_need_wait.store(0, std::memory_order_relaxed);
      g_fw_enter_ms.store(wait.enter_ms, std::memory_order_relaxed);
      g_fw_phase.store(1, std::memory_order_release);
    }
  }
  ~ActiveBlockWaitScope() {
    active_block_wait = previous;
    if (!previous) {
      g_fw_phase.store(0, std::memory_order_release);
      g_fw_enter_ms.store(0, std::memory_order_relaxed);
    } else {
      g_fw_phase.store(prev_phase, std::memory_order_release);
    }
  }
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

extern "C" void Jc2LogFenceWaitIfActive(void) {
  const uint32_t phase = g_fw_phase.load(std::memory_order_acquire);
  const uint64_t enter_ms = g_fw_enter_ms.load(std::memory_order_relaxed);
  if (phase == 0 || enter_ms == 0) return;
  const uint64_t now_ms = NowMs();
  if (now_ms <= enter_ms || (now_ms - enter_ms) < 3000) return;
  REXLOG_WARN(
      "[heartbeat-fw] active {}ms: phase={} dev=0x{:08X} target=0x{:08X} comp=0x{:08X} cur=0x{:08X} lr=0x{:08X} iter={} need_wait={} render_stage={}",
      now_ms - enter_ms, phase, g_fw_dev.load(std::memory_order_relaxed),
      g_fw_target.load(std::memory_order_relaxed),
      g_fw_completed.load(std::memory_order_relaxed),
      g_fw_current.load(std::memory_order_relaxed), g_fw_lr.load(std::memory_order_relaxed),
      g_fw_iter.load(std::memory_order_relaxed),
      g_fw_need_wait.load(std::memory_order_relaxed),
      g_render_stage.load(std::memory_order_relaxed));
  std::fflush(stdout);
}

REX_EXTERN(sub_821B8418) {  // BlockOnFence
  try {
    if (timeshift::renderer::DeviceLifecycleHooksEnabled()) {
      auto& registry = timeshift::renderer::DeviceRegistryRuntime();
      if (registry.Contains(ctx.r3.u32)) {
        timeshift::telemetry::PerfScope fw_prof(
            timeshift::telemetry::g_prof_gt_fw_ticks,
            &timeshift::telemetry::g_prof_gt_fw_cnt);
        bool skip_wait = (ctx.r4.u32 == 0);
        uint32_t init_completed = 0;
        uint32_t init_current = 0;
        {
          if (!active_block_wait) {
            g_fw_dev.store(ctx.r3.u32, std::memory_order_relaxed);
            g_fw_target.store(ctx.r4.u32, std::memory_order_relaxed);
            g_fw_lr.store(uint32_t(ctx.lr), std::memory_order_relaxed);
            g_fw_enter_ms.store(NowMs(), std::memory_order_relaxed);
            g_fw_phase.store(1, std::memory_order_release);
          }
          auto lease = registry.Acquire(ctx.r3.u32, true);
          if (!lease) throw std::logic_error("fence wait on an unavailable owned device");
          const auto tag = registry.Memory().Read(ctx.r3.u32 + 10908, 4);
          if (tag.size() != 4) throw std::logic_error("owned fence tag unavailable");
          const uint32_t current = BeWord(tag);
          const auto completed = registry.ReadOwnedCompletion(ctx.r3.u32, lease->sources.BootstrapMemory().fence);
          const uint32_t cb = BeWord(registry.Memory().Read(ctx.r3.u32 + 13724, 4));
          init_completed = completed.value_or(0);
          init_current = current;
          if (!lease->title) {
            const uint64_t skip_n =
                timeshift::telemetry::g_diag_fw_skip_title.fetch_add(1, std::memory_order_relaxed) + 1;
            if (skip_n <= 4) {
              REXLOG_INFO("[fence_wait] skip non-title #{}: dev=0x{:08X}, fence=0x{:08X}, type={}, lr=0x{:08X}, cb=0x{:08X}",
                          skip_n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, uint32_t(ctx.lr), cb);
              std::fflush(stdout);
            }
          }
          if (!lease->title || cb != 0 ||
              uint32_t(current - ctx.r4.u32) >= uint32_t(current - init_completed) ||
              (ctx.r4.u32 == current && lease->sources.InSegment())) {
            skip_wait = true;
          } else if (ctx.r4.u32 == current && (ctx.r7.u32 & 0xFF) != 0) {
            lease->sources.Submit();
            static std::atomic<uint32_t> s_nokick_logs{0};
            if (s_nokick_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
              REXLOG_INFO("[fence_wait] no_kick override: dev=0x{:08X}, fence=0x{:08X}, type={}, lr=0x{:08X}, completed=0x{:08X}",
                          ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, uint32_t(ctx.lr), init_completed);
              std::fflush(stdout);
            }
          }
        }
        if (skip_wait) {
          if (!active_block_wait) {
            g_fw_phase.store(0, std::memory_order_release);
            g_fw_enter_ms.store(0, std::memory_order_relaxed);
          }
          return;
        }
        ActiveBlockWaitScope block_scope(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r7.u32 & 0xFF,
                                         uint32_t(ctx.lr), init_completed, init_current);
        timeshift::telemetry::FenceWaitScope wait_scope;
        jc2::diag::g_live_diag.fw_stage.store(1, std::memory_order_release);
        jc2::diag::g_live_diag.fw_calls.fetch_add(1, std::memory_order_relaxed);
        jc2::diag::g_live_diag.fw_last_caller.store(uint32_t(ctx.lr), std::memory_order_relaxed);
        jc2::diag::g_live_diag.fw_last_dev.store(ctx.r3.u32, std::memory_order_relaxed);
        jc2::diag::g_live_diag.last_fw_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);
        const uint64_t fw_t0 = timeshift::telemetry::NowTicks();
        __imp__sub_821B8418(ctx, base);
        timeshift::telemetry::g_prof_fence_wait_ticks.fetch_add(
            timeshift::telemetry::NowTicks() - fw_t0, std::memory_order_relaxed);
        timeshift::telemetry::g_prof_fence_wait_cnt.fetch_add(1, std::memory_order_relaxed);
        jc2::diag::g_live_diag.fw_stage.store(2, std::memory_order_release);
        return;
      }
    }
    __imp__sub_821B8418(ctx, base);
  } catch (const std::exception& e) {
    if (!active_block_wait) {
      g_fw_phase.store(0, std::memory_order_release);
      g_fw_enter_ms.store(0, std::memory_order_relaxed);
    }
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
          timeshift::telemetry::PerfScope fw_prof(
              timeshift::telemetry::g_prof_gt_fw_ticks,
              &timeshift::telemetry::g_prof_gt_fw_cnt,
              active_block_wait == nullptr);
          g_fw_phase.store(2, std::memory_order_release);
          registry.Memory().RunCallbacks();
          uint32_t previous = 0;
          std::optional<uint32_t> completed;
          uint32_t current = 0;
          uint32_t cb = 0;
          bool in_seg = false;
          bool need_wait = false;
          {
            g_fw_phase.store(3, std::memory_order_release);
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
          g_fw_dev.store(device, std::memory_order_relaxed);
          g_fw_completed.store(completed.value_or(0), std::memory_order_relaxed);
          g_fw_current.store(current, std::memory_order_relaxed);
          g_fw_need_wait.store(need_wait ? 1u : 0u, std::memory_order_relaxed);
          const uint32_t iter = g_fw_iter.fetch_add(1, std::memory_order_relaxed) + 1;

          timeshift::telemetry::FenceWaitScope wait_scope;
          static thread_local uint32_t s_wait_iter = 0;
          static thread_local uint64_t s_poll_start_ms = 0;
          static thread_local uint64_t s_last_stall_log_ms = 0;
          const uint64_t now_ms = NowMs();
          if (s_poll_start_ms == 0) s_poll_start_ms = now_ms;
          const uint64_t base_ms = active_block_wait ? active_block_wait->enter_ms : s_poll_start_ms;
          const uint64_t elapsed_ms = now_ms > base_ms ? (now_ms - base_ms) : 0;
          if (elapsed_ms >= 3000) {
            uint64_t& last_log_ms =
                active_block_wait ? active_block_wait->last_stall_log_ms : s_last_stall_log_ms;
            if (last_log_ms == 0 || (now_ms - last_log_ms) >= 5000) {
              last_log_ms = now_ms;
              static std::atomic<uint32_t> s_stall_logs{0};
              if (s_stall_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                const auto* bw = active_block_wait;
                REXLOG_WARN(
                    "[fence_wait] stall ({}ms): dev=0x{:08X}, target=0x{:08X}, type={}, no_kick={}, lr=0x{:08X}, prev=0x{:08X}, completed=0x{:08X}, current=0x{:08X}, in_seg={}, cb=0x{:08X}, iter={}, need_wait={}, frames_done={}, render_stage={}, cb_reached={}/{}",
                    elapsed_ms, device, bw ? bw->fence : 0u, bw ? bw->type : 0u,
                    bw ? bw->no_kick : 0u, bw ? bw->caller_lr : 0u, previous,
                    completed.value_or(0), current, in_seg, cb, iter, need_wait,
                    renut::gpu::render_thread::FramesDone(),
                    g_render_stage.load(std::memory_order_relaxed),
                    renut::gpu::render_thread::CallbacksReached(),
                    registry.Memory().LastCallback());
                std::fflush(stdout);
              }
            }
          }

          if (need_wait) {
            g_fw_phase.store(4, std::memory_order_release);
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
            s_poll_start_ms = 0;
            s_last_stall_log_ms = 0;
          }
          g_fw_phase.store(5, std::memory_order_release);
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
        if (!active_block_wait) {
          g_fw_dev.store(device, std::memory_order_relaxed);
          g_fw_enter_ms.store(NowMs(), std::memory_order_relaxed);
        }
      }
    }
    const uint32_t prev_phase = g_fw_phase.load(std::memory_order_relaxed);
    g_fw_phase.store(6, std::memory_order_release);
    __imp__sub_821B9CA0(ctx, base);
    if (!active_block_wait) {
      g_fw_phase.store(0, std::memory_order_release);
      g_fw_enter_ms.store(0, std::memory_order_relaxed);
    } else {
      g_fw_phase.store(prev_phase, std::memory_order_release);
    }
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

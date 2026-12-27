#include "presentation_hooks.h"
#include "device_registry.h"
#include "draw_runtime_bridge.h"
#include "shader_runtime_bridge.h"

namespace timeshift::telemetry {
extern std::atomic<uint32_t> g_telemetry_frame_draws;
extern bool g_verbose_log_on;
}  // namespace timeshift::telemetry

namespace renut::gpu {
void RefreshJc2ShadowMode();
}  // namespace renut::gpu
#include "timeshift_device_layout.h"
#include "perf_breakdown.h"
#include "live_diag.h"
#include "guest_profiler.h"
#if defined(__SWITCH__)
#include <switch.h>
#endif

#include "renut_engine/gpu/backend/memory_report.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/pipeline.h"
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/render/textures.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <mutex>

REX_EXTERN(__imp__sub_821BAC58);  // Swap
REX_EXTERN(__imp__sub_821BA828);  // SynchronizeToPresentationInterval

REXCVAR_DEFINE_BOOL(jc2_guest_profiler, false, "JC2/Diag",
                    "Enable 268Hz guest hotspot sampler on Core 2");

namespace renut::gpu {
float Jc2OutputGamma();
}  // namespace renut::gpu

namespace timeshift::renderer {
std::atomic<uint64_t> g_swap_calls{0};
namespace {
using namespace timeshift::d3d6274::layout;

constexpr uint32_t kPresentRetiredCount = 16776;
constexpr uint32_t kMaxFramesInFlight = 2;

std::atomic<uint64_t> g_sync_calls{0};

struct SecBucket {
  uint16_t fps_x10 = 0;
  uint16_t avg_ms_x10 = 0;
  uint16_t max_ms_x10 = 0;
  uint16_t gpu_ms_x10 = 0;
};
constexpr uint32_t kSecRingCap = 16;
std::mutex g_sec_mtx;
SecBucket g_sec_ring[kSecRingCap]{};
uint32_t g_sec_head = 0;
uint32_t g_sec_count = 0;

void PushSecBucket(const SecBucket& b) {
  std::lock_guard<std::mutex> lock(g_sec_mtx);
  const uint32_t tail = (g_sec_head + g_sec_count) % kSecRingCap;
  g_sec_ring[tail] = b;
  if (g_sec_count < kSecRingCap) {
    ++g_sec_count;
  } else {
    g_sec_head = (g_sec_head + 1u) % kSecRingCap;
  }
}

uint32_t DrainSecBuckets(SecBucket* out, uint32_t max_out) {
  std::lock_guard<std::mutex> lock(g_sec_mtx);
  const uint32_t n = std::min(g_sec_count, max_out);
  for (uint32_t i = 0; i < n; ++i) {
    out[i] = g_sec_ring[(g_sec_head + i) % kSecRingCap];
  }
  g_sec_head = (g_sec_head + n) % kSecRingCap;
  g_sec_count -= n;
  return n;
}

bool Owned(uint32_t device) {
  return PresentationHooksEnabled() &&
         DeviceLifecycleHooksEnabled() &&
         DeviceRegistryRuntime().Contains(device);
}

uint32_t Word(std::span<const uint8_t> p, uint32_t at) {
  return uint32_t(p[at]) << 24 | uint32_t(p[at + 1]) << 16 | uint32_t(p[at + 2]) << 8 | p[at + 3];
}

void Put(std::span<uint8_t> p, uint32_t at, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) p[at + i] = uint8_t(v >> (24 - 8 * i));
}
}  // namespace

bool PresentationHooksEnabled() { return ResourceHooksEnabled(); }

void NativeSwap(PPCContext& ctx, uint8_t* base) {
  const uint32_t device_va = ctx.r3.u32;
  const uint32_t front_buffer_va = ctx.r4.u32;
  (void)ctx.r5.u32;
  const bool is_owned = Owned(device_va);

  static std::atomic<uint64_t> s_swap_entry_count{0};
  const uint64_t entry_num = ++s_swap_entry_count;
  if (!timeshift::telemetry::t_is_game_thread) {
    timeshift::telemetry::t_is_game_thread = true;
#if defined(__SWITCH__)
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 0, 0x7);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x25);
#endif
  }
#if defined(__SWITCH__)
  jc2::profiler::NoteGameThread(REXCVAR_GET(jc2_guest_profiler));
#endif
  jc2::diag::g_live_diag.swap_stage.store(1, std::memory_order_release);
  jc2::diag::g_live_diag.last_swap_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);
  renut::gpu::RefreshJc2ShadowMode();
  if (entry_num == 1 || (timeshift::telemetry::g_verbose_log_on && (entry_num % 60) == 0)) {
    REXLOG_INFO("[present] NativeSwap entry #{}: dev=0x{:08X}, fb=0x{:08X}, owned={}",
                entry_num, device_va, front_buffer_va, is_owned);
  }

  try {
    if (!is_owned) {
      __imp__sub_821BAC58(ctx, base);
      return;
    }

    auto& registry = DeviceRegistryRuntime();
    const uint64_t swap_pre_t0 = timeshift::telemetry::NowTicks();
    std::span<uint8_t> dev_span;
    uint32_t swap_count_val = 0;
    {
      auto lease = registry.Acquire(device_va, false);
      if (!lease) {
        REXLOG_ERROR("[present] Swap failed: device 0x{:08X} lease unavailable", device_va);
        ctx.r3.u64 = 0x80004005u;
        return;
      }

      dev_span = registry.Memory().Map(device_va, allocation_bytes);
      if (dev_span.size() < allocation_bytes) {
        REXLOG_ERROR("[present] Swap failed: device 0x{:08X} memory map failed", device_va);
        ctx.r3.u64 = 0x80004005u;
        return;
      }

      lease->FlushSources(device_va);
      FlushPendingDraw(device_va);
      registry.Memory().RunCallbacks();
      renut::gpu::SnapshotDeltasNewFrame();

      const uint32_t current_fence = Word(dev_span, fence_tag);
      Put(dev_span, present_fence_tag, current_fence);
      Put(dev_span, swap_fence_tag, current_fence);
      dev_span[swap_flags] &= ~0x10;

      swap_count_val = Word(dev_span, swap_count) + 1;
      Put(dev_span, swap_count, swap_count_val);

      {
        const float out_gamma = renut::gpu::Jc2OutputGamma();
        if (out_gamma > 0.0f) {
          static uint8_t s_raw_ramp[1536]{};
          static uint8_t s_adj_ramp[1536]{};
          static float s_last_gamma = -1.0f;
          const uint8_t* raw = dev_span.data() + gamma_ramp;
          if (s_last_gamma != out_gamma || std::memcmp(s_raw_ramp, raw, sizeof(s_raw_ramp)) != 0) {
            std::memcpy(s_raw_ramp, raw, sizeof(s_raw_ramp));
            s_last_gamma = out_gamma;
            for (uint32_t i = 0; i < 768u; ++i) {
              const uint32_t w = (uint32_t(raw[i * 2u]) << 8) | uint32_t(raw[i * 2u + 1u]);
              const uint32_t v10 = (w >> 6) & 0x3FFu;
              const float norm = float(v10) / 1023.0f;
              const uint32_t adj10 = std::min<uint32_t>(
                  1023u, static_cast<uint32_t>(std::pow(norm, out_gamma) * 1023.0f + 0.5f));
              const uint16_t out_w = static_cast<uint16_t>(adj10 << 6);
              s_adj_ramp[i * 2u] = static_cast<uint8_t>(out_w >> 8);
              s_adj_ramp[i * 2u + 1u] = static_cast<uint8_t>(out_w & 0xFFu);
            }
          }
          renut::gpu::Video::SetGammaRamp(s_adj_ramp);
        } else {
          renut::gpu::Video::SetGammaRamp(dev_span.data() + gamma_ramp);
        }
      }
      lease->sources.Submit();
    }
    timeshift::telemetry::g_prof_gt_swap_pre_ticks.fetch_add(
        timeshift::telemetry::NowTicks() - swap_pre_t0, std::memory_order_relaxed);

    if (static_cast<int32_t>(swap_count_val - Word(dev_span, kPresentRetiredCount)) >
        static_cast<int32_t>(kMaxFramesInFlight)) {
      jc2::diag::g_live_diag.swap_stage.store(2, std::memory_order_release);
      timeshift::telemetry::FenceWaitScope wait_scope;
      const uint64_t sw_t0 = timeshift::telemetry::NowTicks();
      while (static_cast<int32_t>(swap_count_val - Word(dev_span, kPresentRetiredCount)) >
             static_cast<int32_t>(kMaxFramesInFlight)) {
        if (!renut::gpu::render_thread::WaitForFenceProgress(std::chrono::milliseconds(2))) {
          break;
        }
        registry.Memory().RunCallbacks();
      }
      timeshift::telemetry::g_prof_swap_wait_ticks.fetch_add(
          timeshift::telemetry::NowTicks() - sw_t0, std::memory_order_relaxed);
    }

    jc2::diag::g_live_diag.swap_stage.store(3, std::memory_order_release);
    const uint64_t swap_q_t0 = timeshift::telemetry::NowTicks();
    const uint64_t swap_ordinal = swap_count_val;
    renut::gpu::render_thread::QueueFrame([device_va, front_buffer_va, swap_ordinal] {
      using namespace renut::gpu;
      jc2::diag::g_live_diag.render_thread_stage.store(1, std::memory_order_release);
      PresentImage image{};
      {
        std::lock_guard lock(State().mutex);
        if (front_buffer_va) {
          image = FrontBufferImageLocked(front_buffer_va);
          if (image.texture) {
            State().last_front_buffer = front_buffer_va;
          }
        }
        AdvanceTextureFrameLocked();
        AdvanceStreamCacheFrameLocked();
        LatchResolutionScaleLocked();
      }

      jc2::diag::g_live_diag.render_thread_stage.store(2, std::memory_order_release);
      Video::NotePresentingSwap(swap_ordinal);
      const uint64_t pres_t0 = timeshift::telemetry::NowTicks();
      Video::Present(image.texture ? &image : nullptr);
      timeshift::telemetry::g_prof_rt_present_ticks.fetch_add(
          timeshift::telemetry::NowTicks() - pres_t0, std::memory_order_relaxed);
      jc2::diag::g_live_diag.render_thread_stage.store(3, std::memory_order_release);
      if (swap_ordinal == 1 || swap_ordinal == 10 || swap_ordinal == 60) {
        REXLOG_INFO("[present] RenderThread frame #{}: fb=0x{:08X}, has_tex={}, draws={}",
                    swap_ordinal, front_buffer_va, image.texture != nullptr,
                    timeshift::telemetry::g_telemetry_frame_draws.load(std::memory_order_relaxed));
      }

      {
        const uint64_t sp_t0 = timeshift::telemetry::NowTicks();
        std::lock_guard lock(State().mutex);
        ::renut::gpu::SyncPipelineListLocked();
        timeshift::telemetry::g_prof_rt_syncpipe_ticks.fetch_add(
            timeshift::telemetry::NowTicks() - sp_t0, std::memory_order_relaxed);
      }
      jc2::diag::g_live_diag.render_thread_stage.store(4, std::memory_order_release);
      ::renut::gpu::MaybeReportMemory();

      if (auto* dev = GuestPtr<uint8_t>(device_va)) {
        auto& retired = *reinterpret_cast<be_u32*>(dev + kPresentRetiredCount);
        retired = uint32_t(swap_ordinal);
      }
      jc2::diag::g_live_diag.render_thread_stage.store(5, std::memory_order_release);
    });

    jc2::diag::g_live_diag.swap_stage.store(4, std::memory_order_release);
    registry.Memory().RunCallbacks();
    timeshift::telemetry::g_prof_gt_swap_q_ticks.fetch_add(
        timeshift::telemetry::NowTicks() - swap_q_t0, std::memory_order_relaxed);

    {
      const uint64_t now = timeshift::telemetry::NowTicks();
      static uint64_t s_last_tick = 0;
      static uint64_t s_win_start = 0;
      static uint32_t s_win_frames = 0;
      static double s_win_sum_ms = 0.0;
      static double s_win_max_ms = 0.0;
      static uint32_t s_sec_frames = 0;
      static double s_sec_sum_ms = 0.0;
      static double s_sec_max_ms = 0.0;
      static uint64_t s_sec_gpu_x10_sum = 0;
      if (s_last_tick == 0) {
        s_last_tick = now;
        s_win_start = now;
      } else {
        timeshift::telemetry::g_prof_gt_frames.fetch_add(1, std::memory_order_relaxed);
        timeshift::telemetry::g_prof_gt_frame_ticks.fetch_add(
            now - s_last_tick, std::memory_order_relaxed);
        const double dt_ms = std::clamp(timeshift::telemetry::TicksToMs(now - s_last_tick), 0.1, 2000.0);
        s_last_tick = now;
        ++s_win_frames;
        s_win_sum_ms += dt_ms;
        s_win_max_ms = std::max(s_win_max_ms, dt_ms);
        ++s_sec_frames;
        s_sec_sum_ms += dt_ms;
        s_sec_max_ms = std::max(s_sec_max_ms, dt_ms);
        s_sec_gpu_x10_sum += timeshift::telemetry::g_hud_gpu_ms_x10.load(std::memory_order_relaxed);
        if (s_sec_sum_ms >= 1000.0 && s_sec_frames > 0) {
          auto clamp_u16 = [](double v) -> uint16_t {
            if (v <= 0.0) return 0;
            const long long r = std::llround(v);
            return static_cast<uint16_t>(std::clamp<long long>(r, 0, 65535));
          };
          const double avg_ms = s_sec_sum_ms / double(s_sec_frames);
          const double fps = 1000.0 / avg_ms;
          const double avg_gpu_x10 = double(s_sec_gpu_x10_sum) / double(s_sec_frames);
          SecBucket b;
          b.fps_x10 = clamp_u16(fps * 10.0);
          b.avg_ms_x10 = clamp_u16(avg_ms * 10.0);
          b.max_ms_x10 = clamp_u16(s_sec_max_ms * 10.0);
          b.gpu_ms_x10 = clamp_u16(avg_gpu_x10);
          PushSecBucket(b);
          s_sec_frames = 0;
          s_sec_sum_ms = 0.0;
          s_sec_max_ms = 0.0;
          s_sec_gpu_x10_sum = 0;
        }
        const double win_ms = timeshift::telemetry::TicksToMs(now - s_win_start);
        if (win_ms >= 250.0 && s_win_frames > 0) {
          const double avg_ms = s_win_sum_ms / double(s_win_frames);
          const double fps = 1000.0 / avg_ms;
          const double min_fps = 1000.0 / std::max(s_win_max_ms, 0.1);
          timeshift::telemetry::g_hud_fps_x10.store(
              static_cast<uint32_t>(fps * 10.0 + 0.5), std::memory_order_relaxed);
          timeshift::telemetry::g_hud_min_fps_x10.store(
              static_cast<uint32_t>(min_fps * 10.0 + 0.5), std::memory_order_relaxed);
          timeshift::telemetry::g_hud_frame_ms_x10.store(
              static_cast<uint32_t>(avg_ms * 10.0 + 0.5), std::memory_order_relaxed);
          s_win_start = now;
          s_win_frames = 0;
          s_win_sum_ms = 0.0;
          s_win_max_ms = 0.0;
        }
      }
    }

    const uint64_t call_idx = g_swap_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    jc2::diag::g_live_diag.swap_calls.store(call_idx, std::memory_order_relaxed);
    jc2::diag::g_live_diag.draws.store(
        timeshift::telemetry::g_telemetry_frame_draws.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    if (call_idx == 1 || (timeshift::telemetry::g_verbose_log_on && (call_idx % 60) == 0)) {
      const uint32_t retired = Word(dev_span, kPresentRetiredCount);
      REXLOG_INFO("[present] Progress: frame #{}, swap_count={}, retired={}, in_flight={}",
                  call_idx, swap_count_val, retired, swap_count_val - retired);
    }

    jc2::diag::g_live_diag.swap_stage.store(5, std::memory_order_release);
    ctx.r3.u64 = 0;  // S_OK
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[present] NativeSwap EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

void NativeSynchronizeToPresentationInterval(PPCContext& ctx, uint8_t* base) {
  const uint32_t device_va = ctx.r3.u32;
  const uint32_t immediate_flag = ctx.r4.u32;

  try {
    if (!Owned(device_va)) {
      __imp__sub_821BA828(ctx, base);
      return;
    }
    auto& registry = DeviceRegistryRuntime();
    auto lease = registry.Acquire(device_va, false);
    if (!lease) {
      ctx.r3.u64 = 0x80004005u;
      return;
    }
    auto dev_span = registry.Memory().Map(device_va, allocation_bytes);
    if (dev_span.size() >= allocation_bytes) {
      dev_span[swap_flags] |= 0x10;
    }
    const uint64_t call_idx = g_sync_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (call_idx == 1) {
      REXLOG_INFO("[present] SynchronizeToPresentationInterval active (immediate={})", immediate_flag);
    }
    ctx.r3.u64 = 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[present] SynchronizeToPresentationInterval EXCEPTION: %s\n", e.what());
    std::fflush(stderr);
    ctx.r3.u64 = 0x80004005u;
  }
}

}  // namespace timeshift::renderer

REX_EXTERN(sub_821BAC58) { timeshift::renderer::NativeSwap(ctx, base); }
REX_EXTERN(sub_821BA828) { timeshift::renderer::NativeSynchronizeToPresentationInterval(ctx, base); }

extern "C" void Jc2LogPerf5b(double gt_div);

extern "C" void Jc2LogHeartbeatStats(uint64_t elapsed_s, uint64_t audout) {
  using namespace timeshift::telemetry;
  uint64_t mem_used = 0;
  uint64_t mem_total = 0;
#if defined(__SWITCH__)
  svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&mem_total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
#endif
  jc2::diag::g_live_diag.mem_used_bytes.store(mem_used, std::memory_order_relaxed);
  jc2::diag::g_live_diag.mem_total_bytes.store(mem_total, std::memory_order_relaxed);
  const uint64_t draws_now = g_telemetry_frame_draws.load(std::memory_order_relaxed);
  jc2::diag::g_live_diag.draws.store(draws_now, std::memory_order_relaxed);
  REXLOG_INFO(
      "[heartbeat] JC2 UI loop running, time={}s audout={} fps={:.1f} min_fps={:.1f} frame_ms={:.1f} gpu_ms={:.1f} swaps={} frames_done={} draws={} beg_cb={} end_cb={} run_cb={} fw_skip_title={} mem_mb={}/{}",
      elapsed_s, audout,
      g_hud_fps_x10.load(std::memory_order_relaxed) / 10.0,
      g_hud_min_fps_x10.load(std::memory_order_relaxed) / 10.0,
      g_hud_frame_ms_x10.load(std::memory_order_relaxed) / 10.0,
      g_hud_gpu_ms_x10.load(std::memory_order_relaxed) / 10.0,
      timeshift::renderer::g_swap_calls.load(std::memory_order_relaxed),
      renut::gpu::render_thread::FramesDone(),
      draws_now,
      g_diag_beg_cb.load(std::memory_order_relaxed),
      g_diag_end_cb.load(std::memory_order_relaxed),
      g_diag_run_cb.load(std::memory_order_relaxed),
      g_diag_fw_skip_title.load(std::memory_order_relaxed),
      mem_used / (1024ull * 1024ull),
      mem_total / (1024ull * 1024ull));
  {
    timeshift::renderer::SecBucket buckets[timeshift::renderer::kSecRingCap]{};
    const uint32_t nb = timeshift::renderer::DrainSecBuckets(buckets, timeshift::renderer::kSecRingCap);
    if (nb > 0) {
      char line[512];
      size_t pos = 0;
      for (uint32_t i = 0; i < nb && pos + 40 < sizeof(line); ++i) {
        const auto& b = buckets[i];
        const int n = std::snprintf(
            line + pos, sizeof(line) - pos,
            "%s%.1f(%.1f/%.1f,g=%.1f)",
            (i == 0) ? "" : " ",
            b.fps_x10 / 10.0, b.avg_ms_x10 / 10.0, b.max_ms_x10 / 10.0, b.gpu_ms_x10 / 10.0);
        if (n > 0) {
          pos += std::min<size_t>(static_cast<size_t>(n), sizeof(line) - pos - 1);
        }
      }
      REXLOG_INFO("[fps-1s] {}", line);
    }
  }
  {
    const uint64_t rt_f = g_prof_rt_frames.exchange(0, std::memory_order_relaxed);
    const double div = double(std::max<uint64_t>(rt_f, 1));
    const double rt_busy = double(g_prof_rt_busy_us.exchange(0, std::memory_order_relaxed)) * 1e-3 / div;
    const uint64_t ew_cnt = g_prof_export_wait_cnt.exchange(0, std::memory_order_relaxed);
    const double ew_ms = TicksToMs(g_prof_export_wait_ticks.exchange(0, std::memory_order_relaxed)) / div;
    const double erb_ms = TicksToMs(g_prof_export_rb_ticks.exchange(0, std::memory_order_relaxed)) / div;
    const double ep_ms = TicksToMs(g_prof_export_prep_ticks.exchange(0, std::memory_order_relaxed)) / div;
    const uint64_t tu_cnt = g_prof_tex_upload_cnt.exchange(0, std::memory_order_relaxed);
    const uint64_t tu_kb = g_prof_tex_upload_bytes.exchange(0, std::memory_order_relaxed) / 1024ull;
    const double tu_ms = TicksToMs(g_prof_tex_upload_ticks.exchange(0, std::memory_order_relaxed)) / div;
    const uint64_t vf_cnt = g_prof_vf_copy_cnt.exchange(0, std::memory_order_relaxed);
    const double vf_ms = TicksToMs(g_prof_vf_copy_ticks.exchange(0, std::memory_order_relaxed)) / div;
    const double sw_ms = TicksToMs(g_prof_swap_wait_ticks.exchange(0, std::memory_order_relaxed)) / div;
    const uint64_t fw_cnt = g_prof_fence_wait_cnt.exchange(0, std::memory_order_relaxed);
    const double fw_ms = TicksToMs(g_prof_fence_wait_ticks.exchange(0, std::memory_order_relaxed)) / div;
    REXLOG_INFO(
        "[perf] rt_f={} rt_busy={:.1f}ms exp_w={:.1f}ms({}) exp_rb={:.1f}ms exp_prep={:.1f}ms tex_up={:.1f}ms({},{}KB/f) vf={:.1f}ms({}) swap_w={:.1f}ms fw={:.1f}ms({})",
        rt_f, rt_busy, ew_ms, ew_cnt, erb_ms, ep_ms, tu_ms, tu_cnt,
        uint64_t(double(tu_kb) / div), vf_ms, vf_cnt, sw_ms, fw_ms, fw_cnt);
    const uint64_t gt_f = g_prof_gt_frames.exchange(0, std::memory_order_relaxed);
    const double gt_div = double(std::max<uint64_t>(gt_f, 1));
    const double gt_frame = TicksToMs(g_prof_gt_frame_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t gd_cnt = g_prof_gt_draw_cnt.exchange(0, std::memory_order_relaxed);
    const double gd_ms = TicksToMs(g_prof_gt_draw_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t wd_cnt = g_prof_wk_draw_cnt.exchange(0, std::memory_order_relaxed);
    const double wd_ms = TicksToMs(g_prof_wk_draw_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t gc_cnt = g_prof_gt_cb_cnt.exchange(0, std::memory_order_relaxed);
    const double gc_ms = TicksToMs(g_prof_gt_cb_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const double gcg_ms = TicksToMs(g_prof_gt_cb_guest_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t wc_cnt = g_prof_wk_cb_cnt.exchange(0, std::memory_order_relaxed);
    const double wc_ms = TicksToMs(g_prof_wk_cb_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const double wcg_ms = TicksToMs(g_prof_wk_cb_guest_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t gf_cnt = g_prof_gt_fw_cnt.exchange(0, std::memory_order_relaxed);
    const double gf_ms = TicksToMs(g_prof_gt_fw_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const double gsp_ms = TicksToMs(g_prof_gt_swap_pre_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const double gsq_ms = TicksToMs(g_prof_gt_swap_q_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    REXLOG_INFO(
        "[perf2] gt_f={} gt_frame={:.1f}ms draw_hk={:.1f}ms({})[wk={:.1f}ms({})] cb_hk={:.1f}ms({},g={:.1f}ms)[wk={:.1f}ms({},g={:.1f}ms)] fw_hk={:.1f}ms({}) swap_pre={:.1f}ms swap_q={:.1f}ms",
        gt_f, gt_frame, gd_ms, gd_cnt, wd_ms, wd_cnt, gc_ms, gc_cnt, gcg_ms, wc_ms, wc_cnt, wcg_ms,
        gf_ms, gf_cnt, gsp_ms, gsq_ms);
    const double cb_beg = TicksToMs(g_prof_cb_beg_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t cb_beg_cnt = g_prof_cb_beg_cnt.exchange(0, std::memory_order_relaxed);
    const double cb_beg_g = TicksToMs(g_prof_cb_beg_guest_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const double cb_end = TicksToMs(g_prof_cb_end_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t cb_end_cnt = g_prof_cb_end_cnt.exchange(0, std::memory_order_relaxed);
    const double cb_end_g = TicksToMs(g_prof_cb_end_guest_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t u_fast = g_prof_unset_fast_cnt.exchange(0, std::memory_order_relaxed);
    const uint64_t u_slow = g_prof_unset_slow_cnt.exchange(0, std::memory_order_relaxed);
    const double cb_run = TicksToMs(g_prof_cb_run_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t cb_run_cnt = g_prof_cb_run_cnt.exchange(0, std::memory_order_relaxed);
    const double cb_qbs = TicksToMs(g_prof_cb_qbs_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
    const uint64_t cb_qbs_cnt = g_prof_cb_qbs_cnt.exchange(0, std::memory_order_relaxed);
    REXLOG_INFO(
        "[perf3] cb_beg={:.1f}ms({},g={:.1f}ms) cb_end={:.1f}ms({},g={:.1f}ms,u={}/{}) cb_run={:.1f}ms({}) cb_qbs={:.1f}ms({})",
        cb_beg, cb_beg_cnt, cb_beg_g, cb_end, cb_end_cnt, cb_end_g, u_fast, u_slow,
        cb_run, cb_run_cnt, cb_qbs, cb_qbs_cnt);
    {
      const uint64_t cb_ops = g_prof_cb_newop_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t cb_firsts = g_prof_cb_first_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t cb_miss = g_prof_cb_cache_miss_cnt.exchange(0, std::memory_order_relaxed);
      const double cb_mtx = TicksToMs(g_prof_cb_mtx_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const double cb_chk = TicksToMs(g_prof_cb_chk_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const double cb_cpy = TicksToMs(g_prof_cb_cpy_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const double op_div = double(std::max<uint64_t>(cb_ops, 1));
      const double avg_plain = double(g_prof_cb_plain_chunks_sum.exchange(0, std::memory_order_relaxed)) / op_div;
      const double avg_const = double(g_prof_cb_const_groups_sum.exchange(0, std::memory_order_relaxed)) / op_div;
      const double arena_kb = double(g_prof_cb_arena_bytes_sum.exchange(0, std::memory_order_relaxed)) / (1024.0 * gt_div);
      if (cb_ops || cb_miss) {
        REXLOG_INFO(
            "[perf-cb] ops/f={:.0f} first/f={:.1f} miss={} mtx={:.2f}ms chk={:.2f}ms cpy={:.2f}ms plain={:.1f} const={:.1f} arena={:.0f}KB/f",
            double(cb_ops) / gt_div, double(cb_firsts) / gt_div, cb_miss, cb_mtx, cb_chk, cb_cpy,
            avg_plain, avg_const, arena_kb);
      }
    }
    {
      const uint64_t st_tex = g_prof_set_tex_cnt.exchange(0, std::memory_order_relaxed);
      const double st_tex_ms = TicksToMs(g_prof_set_tex_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const uint64_t st_vb = g_prof_set_vb_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t st_ib = g_prof_set_ib_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t st_ps = g_prof_set_ps_cnt.exchange(0, std::memory_order_relaxed);
      const double st_ps_ms = TicksToMs(g_prof_set_ps_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const uint64_t st_vs = g_prof_set_vs_cnt.exchange(0, std::memory_order_relaxed);
      const double st_vs_ms = TicksToMs(g_prof_set_vs_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const uint64_t st_vdecl = g_prof_set_vdecl_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t st_vp = g_prof_set_vp_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t st_sc = g_prof_set_sc_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t st_rt = g_prof_set_rt_cnt.exchange(0, std::memory_order_relaxed);
      if (st_tex || st_vb || st_ib || st_ps || st_vs) {
        REXLOG_INFO(
            "[perf-set] tex={}({:.2f}ms) vb={} ib={} ps={}({:.2f}ms) vs={}({:.2f}ms) vdecl={} vp={} sc={} rt={}",
            st_tex, st_tex_ms, st_vb, st_ib, st_ps, st_ps_ms, st_vs, st_vs_ms,
            st_vdecl, st_vp, st_sc, st_rt);
      }
    }
    {
      const uint64_t rt_rep = g_prof_rt_replays.exchange(0, std::memory_order_relaxed);
      const uint64_t rt_ops = g_prof_rt_ops.exchange(0, std::memory_order_relaxed);
      const double rt_app = TicksToMs(g_prof_rt_apply_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const double rt_drw = TicksToMs(g_prof_rt_draw_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const double rt_cr = TicksToMs(g_prof_rt_clr_res_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const double rt_prs = TicksToMs(g_prof_rt_present_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const double rt_sp = TicksToMs(g_prof_rt_syncpipe_ticks.exchange(0, std::memory_order_relaxed)) / div;
      if (rt_rep || rt_ops || rt_f) {
        REXLOG_INFO(
            "[perf-rt] replays/f={:.1f} ops/f={:.0f} apply={:.2f}ms draw={:.2f}ms clr_res={:.2f}ms present={:.2f}ms sync_pipe={:.2f}ms",
            double(rt_rep) / div, double(rt_ops) / div, rt_app, rt_drw, rt_cr, rt_prs, rt_sp);
      }
      const uint64_t dn = g_prof_draw_cnt.exchange(0, std::memory_order_relaxed);
      const double d_tgt = TicksToMs(g_prof_draw_tgt_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const uint64_t d_tgt_h = g_prof_draw_tgt_hits.exchange(0, std::memory_order_relaxed);
      const double d_tex = TicksToMs(g_prof_draw_tex_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const uint64_t d_tex_h = g_prof_draw_tex_hits.exchange(0, std::memory_order_relaxed);
      const double d_geo = TicksToMs(g_prof_draw_geo_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const double d_cst = TicksToMs(g_prof_draw_const_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const double d_pip = TicksToMs(g_prof_draw_pipe_ticks.exchange(0, std::memory_order_relaxed)) / div;
      const uint64_t d_pip_h = g_prof_draw_pipe_hits.exchange(0, std::memory_order_relaxed);
      const double d_cmd = TicksToMs(g_prof_draw_cmd_ticks.exchange(0, std::memory_order_relaxed)) / div;
      if (dn > 0) {
        const double d_div = double(dn);
        REXLOG_INFO(
            "[perf-draw] n/f={:.0f} tgt={:.2f}ms({:.0f}%) tex={:.2f}ms({:.0f}%) geo={:.2f}ms const={:.2f}ms pipe={:.2f}ms({:.0f}%) cmd={:.2f}ms",
            d_div / div, d_tgt, 100.0 * double(d_tgt_h) / d_div, d_tex,
            100.0 * double(d_tex_h) / d_div, d_geo, d_cst, d_pip,
            100.0 * double(d_pip_h) / d_div, d_cmd);
      }
    }
    const uint64_t hk_mc = g_prof_hk_memcpy.exchange(0, std::memory_order_relaxed);
    const uint64_t hk_mcb = g_prof_hk_memcpy_bytes.exchange(0, std::memory_order_relaxed);
    const uint64_t hk_ms = g_prof_hk_memset.exchange(0, std::memory_order_relaxed);
    const uint64_t hk_msb = g_prof_hk_memset_bytes.exchange(0, std::memory_order_relaxed);
    const uint64_t hk_vs = g_prof_hk_vscf.exchange(0, std::memory_order_relaxed);
    const uint64_t hk_ps = g_prof_hk_pscf.exchange(0, std::memory_order_relaxed);
    if (hk_mc || hk_ms || hk_vs || hk_ps) {
      REXLOG_INFO(
          "[perf4] memcpy={}({:.1f}MB) memset={}({:.1f}MB) vscf={} pscf={}",
          hk_mc, double(hk_mcb) / (1024.0 * 1024.0),
          hk_ms, double(hk_msb) / (1024.0 * 1024.0),
          hk_vs, hk_ps);
    }
    {
      const uint64_t rs_all = g_prof_relsem_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t rs_gt = g_prof_relsem_gt_cnt.exchange(0, std::memory_order_relaxed);
      const double rs_ms = TicksToMs(g_prof_relsem_gt_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const uint64_t wm_all = g_prof_wfmo_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t wm_gt = g_prof_wfmo_gt_cnt.exchange(0, std::memory_order_relaxed);
      const double wm_ms = TicksToMs(g_prof_wfmo_gt_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const uint64_t wm_nsum = g_prof_wfmo_n_sum.exchange(0, std::memory_order_relaxed);
      const uint64_t wm_wall = g_prof_wfmo_all_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t wm_inf = g_prof_wfmo_inf_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t wm_z = g_prof_wfmo_zero_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t wm_tmo = g_prof_wfmo_tmo_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t ws_all = g_prof_wfso_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t ws_gt = g_prof_wfso_gt_cnt.exchange(0, std::memory_order_relaxed);
      const double ws_ms = TicksToMs(g_prof_wfso_gt_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      const uint64_t ws_inf = g_prof_wfso_inf_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t ws_z = g_prof_wfso_zero_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t ws_tmo = g_prof_wfso_tmo_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t qpc_all = g_prof_qpc_cnt.exchange(0, std::memory_order_relaxed);
      const uint64_t qpc_gt = g_prof_qpc_gt_cnt.exchange(0, std::memory_order_relaxed);
      const double qpc_ms = TicksToMs(g_prof_qpc_gt_ticks.exchange(0, std::memory_order_relaxed)) / gt_div;
      REXLOG_INFO(
          "[perf5] relsem={}/gt={}:{:.1f}ms wfmo={}/gt={}:{:.1f}ms(n={},all={},inf={},z={},tmo={}) wfso={}/gt={}:{:.1f}ms(inf={},z={},tmo={}) qpc={}/gt={}:{:.1f}ms",
          rs_all, rs_gt, rs_ms, wm_all, wm_gt, wm_ms, wm_nsum, wm_wall, wm_inf, wm_z, wm_tmo,
          ws_all, ws_gt, ws_ms, ws_inf, ws_z, ws_tmo, qpc_all, qpc_gt, qpc_ms);
      GtWaitSite waits[kMaxGtWaitSites]{};
      const size_t nw = DrainGtWaits(waits, kMaxGtWaitSites);
      if (nw > 0) {
        std::sort(waits, waits + nw, [](const GtWaitSite& a, const GtWaitSite& b) {
          return a.ticks > b.ticks;
        });
        char wbuf[512];
        size_t pos = 0;
        const size_t show = std::min<size_t>(nw, 6u);
        for (size_t i = 0; i < show && pos + 48u < sizeof(wbuf); ++i) {
          const auto& w = waits[i];
          const char* kind = (w.kind == 0u) ? "WFMO" : "WFSO";
          const int wrote = std::snprintf(
              wbuf + pos, sizeof(wbuf) - pos, "%s%s@0x%08X:%.1fms(%.1f/f,max=%.1fms)",
              (i == 0) ? "" : " ", kind, w.lr, TicksToMs(w.ticks) / gt_div,
              double(w.count) / gt_div, TicksToMs(w.max_ticks));
          if (wrote > 0) {
            const size_t avail = sizeof(wbuf) - 1u - pos;
            pos += (size_t(wrote) < avail) ? size_t(wrote) : avail;
          }
        }
        if (pos > 0) {
          REXLOG_INFO("[perf-wait] {}", wbuf);
        }
      }
    }
#if defined(__SWITCH__)
    Jc2LogPerf5b(gt_div);
    jc2::profiler::FlushWindow();
#endif
  }
}

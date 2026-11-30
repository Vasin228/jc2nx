#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/banjo_renut_record.h"
#include "renut_engine/gpu/banjo_renut_checks.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/guest/widescreen.h"
#include "perf_breakdown.h"

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/frame_latency.h>
#include <rex/logging.h>
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#if defined(PLUME_DEKO3D) || defined(__SWITCH__) || defined(REX_PLATFORM_SWITCH)
#include <plume_deko3d.h>
#endif
#if defined(__SWITCH__)
#include <pthread.h>
#include <switch.h>
#endif

// Neutral CVAR definitions required by renut_engine core / overlay_drawer.
REXCVAR_DEFINE_BOOL(banjo_renut_diag_gpu_shaders, false, "JC2/Renderer",
                    "Diagnostic GPU shader pass logging");
REXCVAR_DEFINE_BOOL(renut_deko3d_zcull, true, "JC2/Renderer",
                    "Enable Deko3D hardware ZCULL");
REXCVAR_DEFINE_BOOL(renut_deko3d_depth_compression, true, "JC2/Renderer",
                    "Enable Deko3D hardware depth compression");
REXCVAR_DEFINE_BOOL(renut_deko3d_tiled_cache, true, "JC2/Renderer",
                    "Enable Deko3D tiled cache");
REXCVAR_DEFINE_BOOL(renut_skip_shadows, false, "JC2/Renderer",
                    "Skip depth-only shadow passes");
REXCVAR_DEFINE_INT32(renut_far_plane_m, 0, "JC2/Renderer",
                     "Far plane override (0 = default)");
REXCVAR_DEFINE_STRING(renut_force_level, "", "JC2/Renderer",
                      "Unused level override");
REXCVAR_DEFINE_BOOL(renut_audio_reverb, false, "JC2/Audio",
                    "Audio reverb toggle");

extern "C" const bool g_banjo_store_cards = false;

namespace jc2::telemetry {
extern std::atomic<uint32_t> g_telemetry_frame_draws;
}

namespace banjo::renut_gpu {

Latched g_latched = []() {
  Latched l;
  l.half_pixel_offset = true;
  l.depth24 = false;
  l.keep_gpu_written = true;
  l.depth_words_stencil = false;
  l.depth_words_view = true;
  l.point_minmax_radius = true;
  l.alpha_to_mask_test = false;
  l.draw_resolves = true;
  l.resolve_skip = true;
  l.exact_streams = false;
  l.depth_words_lazy = true;
  l.depth_handover = true;
  l.cpu_memos = true;
  l.pipeline_memo = true;
  l.push_constants = true;
  l.shared_dedupe = true;
  l.neon_swap = true;
  l.capture_pool = true;
  l.queue_notify_idle = true;
  l.push_point_only = true;
  l.depth_only = true;
  l.output_trim = false;
  l.alpha_spec = false;
  l.tess_spec = true;
  l.ring_cleaner = true;
  return l;
}();

std::atomic<bool> g_latched_ready{true};
std::atomic<int> g_ab_off{0};
bool g_pmull_hash = false;
std::atomic<bool> g_trace_frame{false};

void LatchTuning() {
  g_latched.diag_gpu_shaders = REXCVAR_GET(banjo_renut_diag_gpu_shaders);
  g_latched_ready.store(true, std::memory_order_release);
}

uint64_t PmullHash(const void* data, size_t size, uint64_t seed) {
  return XXH3_64bits_withSeed(data, size, seed);
}

std::filesystem::path NextToExecutable(const std::string& path) {
  const std::filesystem::path p(path);
  if (!p.is_relative()) return p;
#if defined(__SWITCH__) || defined(REX_PLATFORM_SWITCH)
  return std::filesystem::path("sdmc:/switch/jc2") / p;
#else
  return rex::filesystem::GetExecutableFolder() / p;
#endif
}

void StartLongLivedThread(void (*fn)(), size_t stack_bytes) {
#if defined(__SWITCH__) || defined(REX_PLATFORM_SWITCH)
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  if (stack_bytes > 0) {
    pthread_attr_setstacksize(&attr, stack_bytes);
  }
  pthread_t thread;
  const int error = pthread_create(
      &thread, &attr, [](void* arg) -> void* {
        reinterpret_cast<void (*)()>(arg)();
        return nullptr;
      },
      reinterpret_cast<void*>(fn));
  pthread_attr_destroy(&attr);
  if (error) {
    std::fprintf(stderr, "[renut] pthread_create failed (%d), falling back to std::thread\n", error);
    std::fflush(stderr);
    new std::thread(fn);
  }
#else
  (void)stack_bytes;
  new std::thread(fn);
#endif
}

void OnRenderThreadStart() {
#if defined(__SWITCH__)
  svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
  svcSetThreadPriority(CUR_THREAD_HANDLE, 0x23);
#endif
}

void OnPrebuildWorkerStart() {
#if defined(__SWITCH__)
  svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
  svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2E);
#endif
}

void OnBackgroundThreadStart(const char* what) {
  (void)what;
#if defined(__SWITCH__)
  svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
  svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2E);
#endif
}

uint32_t PrebuildWorkers(uint32_t renut_count) { return renut_count; }
bool UploadCached() { return true; }
void CountCards(uint64_t, bool) {}
void CountCardsMissed(uint64_t) {}
void CountTextureCards(uint64_t, int) {}
void CountSharedConstants(bool) {}
void CountExactCheck(uint64_t, bool, bool) {}
void CountKick() {}
void CountDrawKind(bool, bool, bool, bool) {}
uint64_t TextureReserveBytes() { return 512ull << 20; }
uint64_t StreamCacheMaxBytes(uint64_t) { return 64ull << 20; }
uint64_t StreamCacheIdleFrames(uint64_t) { return 600u; }
uint32_t UploadTrimResets(uint32_t, uint32_t) { return 120u; }
void CountReserveEviction(uint64_t) {}
void ControlNvkLocked() {}
bool RecordWorkerAbOn() { return false; }
void CountDepthWords(bool) {}
void CountDepthFloatSampled() {}

bool Deko3DDepthCompressionOn() {
  static const bool on = REXCVAR_GET(renut_deko3d_depth_compression);
  return on;
}
bool Deko3DZcullOn() {
  static const bool on = REXCVAR_GET(renut_deko3d_zcull);
  return on;
}
bool Deko3DBarrierMergeOn() { return true; }
bool Deko3DBarrierLeanOn() { return true; }
bool Deko3DTiledCacheOn() {
  static const bool on = REXCVAR_GET(renut_deko3d_tiled_cache);
  return on;
}

// Match deko3d_shaders_f0.bin (unmodified GLSL, uamFlags=0).
bool Deko3DVsOutputsOn() { return false; }
bool Deko3DUamPrmtOn() { return false; }
bool EarlyHoistOn() { return false; }
uint32_t TxqMode() { return 0; }
bool StallPresentOn() { return false; }
bool EarlyZOn() { return false; }
bool Gpr32On() { return false; }
bool LightBranchOn() { return false; }
bool SkinOnceOn() { return false; }
bool EagerKicksOn() { return false; }
void CountSkinOnce(uint32_t) {}
void CountExpAdjust(int) {}
void CountSkinMiss(uint32_t) {}
bool NullPsOn() { return false; }
bool DeviceSwizzleOn() { return true; }
bool LatencyTrimOn() { return false; }
uint32_t FurShellEvery() { return 1; }
uint32_t PortraitFurShellEvery() { return 1; }
void CountFurShell(bool) {}
unsigned Deko3DUamFlags() { return 0u; }
int Deko3DCompileCore() { return 2; }
int Deko3DCompilePriority() { return 0x2C; }
void CountKickSubmit(int) {}
void CountExactMemoHit(uint64_t) {}
void CountRingPublished(uint64_t) {}
void CountDeviceSwizzle(uint32_t) {}
void CountHeaderDescDiffer(uint32_t) {}
void CountDrawnResolve() {}
void CountSkippedResolve(bool) {}
void CountLazyWords(int) {}
void CountHandOver(int) {}
void CountPushedConstants(uint64_t, int) {}
void CountFetchAlignment(bool) {}
void NotePipelineBuilt() {}
void CountTessGrid(uint64_t, uint64_t) {}
void CountBoolSpec(BoolSpecEvent) {}
void ReportNvk() {}
void BeforePipelineBind(plume::RenderPipeline*) {}
int DiagBuildDelayMs() { return 0; }
void ResolveTraceFrameStart() {}

void BeforeDeviceCreated() {
#if defined(PLUME_DEKO3D)
  plume::Deko3DOptions opts{};
  opts.zcull = Deko3DZcullOn();
  opts.depthCompression = Deko3DDepthCompressionOn();
  opts.vsOutputs = Deko3DVsOutputsOn();
  opts.uamFlags = Deko3DUamFlags();
  opts.compileCore = Deko3DCompileCore();
  opts.compilePriority = Deko3DCompilePriority();
  opts.mergeBarriers = Deko3DBarrierMergeOn();
  opts.leanBarriers = Deko3DBarrierLeanOn();
  opts.tiledCache = Deko3DTiledCacheOn();
  plume::Deko3DSetOptions(opts);
#endif
}

void OnDeviceCreated(plume::RenderDevice*) {}
void BeforeDeviceDestroyed() {}
void StatsGameFrame() {}
void StatsRenderThreadFrame(double) {}
void StatsGpuFrame(double) {}
void CountDepthOnly() {}
void CountLateStale(uint64_t) {}

}  // namespace banjo::renut_gpu

namespace banjo::renut_gpu::record {
plume::RenderCommandList* Wrap(plume::RenderCommandList* real) { return real; }
void Drain() {}
bool SetBlendConstants(plume::RenderCommandList*, const float[4]) { return false; }
bool IsProxy(const plume::RenderCommandList*) { return false; }
void Shutdown() {}
void Report(int) {}
}  // namespace banjo::renut_gpu::record

namespace banjo::renut_gpu::checks {
void QueueKickFlush() {}
}  // namespace banjo::renut_gpu::checks

namespace renut::gpu {
uint32_t GuestScreenWidth() { return 1280; }
}  // namespace renut::gpu

namespace renut::frame_stats {
void OnGameFrame() {}
void OnGpuFrame(double ms) {
  if (ms >= 0.0 && ms < 10000.0) {
    timeshift::telemetry::g_hud_gpu_ms_x10.store(
        static_cast<uint32_t>(ms * 10.0 + 0.5), std::memory_order_relaxed);
  }
}
void OnRenderThreadFrame(double) {}
void OnGameThreadWait(double) {}
}  // namespace renut::frame_stats

namespace rex::latency {
void NoteGpuDone(unsigned long) {}
}  // namespace rex::latency

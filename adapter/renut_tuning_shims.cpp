#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/banjo_renut_record.h"
#include "renut_engine/gpu/banjo_renut_checks.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/guest/widescreen.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/textures.h"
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
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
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
REXCVAR_DEFINE_STRING(jc2_shadow_mode, "Full", "JC2/Renderer",
                      "Shadow map update mode: Full, Half, Off");
REXCVAR_DEFINE_BOOL(jc2_skip_reflections, true, "JC2/Renderer",
                    "Skip 320x256 water/world reflection pass and mipgen");
REXCVAR_DEFINE_BOOL(jc2_skip_postfx, false, "JC2/Renderer",
                    "Skip heavy 640x360 blur and 720p edge-AA post-FX passes");
REXCVAR_DEFINE_BOOL(jc2_fast_shadow_off, true, "JC2/Renderer",
                    "Bypass 4-tap PCF shadow texture reads when Shadows=Off");
REXCVAR_DEFINE_BOOL(jc2_low_perf_mode, false, "JC2/Renderer",
                    "Bundle non-post-FX FPS optimizations (Shadows Off, Fast Shadow Off, Skip Reflections, Auto Res, FSR/FXAA Off, Game AF)");
REXCVAR_DEFINE_INT32(renut_far_plane_m, 0, "JC2/Renderer",
                     "Far plane override (0 = default)");
REXCVAR_DEFINE_STRING(renut_force_level, "", "JC2/Renderer",
                      "Unused level override");
REXCVAR_DEFINE_BOOL(renut_audio_reverb, false, "JC2/Audio",
                    "Audio reverb toggle");
REXCVAR_DEFINE_BOOL(jc2_srgb_textures, false, "JC2/Renderer",
                    "Enable sRGB texture views for Gamma-signed textures");
REXCVAR_DEFINE_INT32(jc2_srgb_textures_mode, 0, "JC2/Renderer",
                     "sRGB texture mode (0=off, 1=all, 2=tiled_non_rt, 3=bc_non_rt)");
REXCVAR_DEFINE_BOOL(jc2_srgb_rt, true, "JC2/Renderer",
                    "Enable sRGB render targets for Fmt8_8_8_8_Gamma");
REXCVAR_DEFINE_BOOL(jc2_draw_resolves, false, "JC2/Renderer",
                    "Draw color resolves instead of copying on Deko3D");
REXCVAR_DEFINE_BOOL(jc2_alpha_spec, true, "JC2/Renderer",
                    "Enable alpha test specialization constants");
REXCVAR_DEFINE_INT32(jc2_output_gamma_pct, 100, "JC2/Renderer",
                     "Output gamma exponent in percent (100=1.0 passthrough, 72=0.72 brighter)");
REXCVAR_DEFINE_BOOL(jc2_resolve_skip, true, "JC2/Renderer",
                    "Skip unchanged resolves");
REXCVAR_DEFINE_BOOL(jc2_depth_handover, true, "JC2/Renderer",
                    "Enable direct depth handover");
REXCVAR_DEFINE_BOOL(jc2_depth_only, true, "JC2/Renderer",
                    "Enable depth-only pass optimization");
REXCVAR_DEFINE_BOOL(jc2_diag_draw_counts, false, "JC2/Renderer",
                    "Enable per-draw gamma_rt/gamma_tex/draw_kind diagnostic counting");
REXCVAR_DEFINE_BOOL(jc2_perf_telemetry, false, "JC2/Perf",
                    "Enable per-draw and per-op CPU perf timing");
REXCVAR_DEFINE_BOOL(jc2_verbose_log, false, "JC2/Diag",
                    "Enable periodic hot-path diagnostic logs");
REXCVAR_DEFINE_INT32(jc2_trace_frame_n, 0, "JC2/Diag",
                     "Enable 1-frame resolve/clear trace on frame N (0=off)");

extern "C" const bool g_banjo_store_cards = false;
extern "C" unsigned char g_rex_atomic_legacy_barrier = 0;

namespace timeshift::telemetry {
bool g_perf_telemetry_on = false;
bool g_verbose_log_on = false;
}

namespace jc2::telemetry {
extern std::atomic<uint32_t> g_telemetry_frame_draws;
}

namespace renut::gpu {
void RefreshJc2ShadowMode();
}  // namespace renut::gpu

namespace banjo::renut_gpu {

Latched g_latched = []() {
  Latched l;
  l.half_pixel_offset = true;
  l.depth24 = true;
  l.keep_gpu_written = true;
  l.depth_words_stencil = false;
  l.depth_words_view = true;
  l.point_minmax_radius = true;
  l.alpha_to_mask_test = true;
  l.draw_resolves = true;
  l.resolve_skip = true;
  l.exact_streams = true;
  l.depth_words_lazy = true;
  l.depth_handover = true;
  l.cpu_memos = true;
  l.pipeline_memo = true;
  l.push_constants = true;
  l.kick_submit = true;
  l.shared_dedupe = true;
  l.neon_swap = true;
  l.capture_pool = true;
  l.queue_notify_idle = true;
  l.push_point_only = true;
  l.depth_only = true;
  l.output_trim = false;
  l.alpha_spec = true;
  l.tess_spec = true;
  l.ring_cleaner = true;
  return l;
}();

std::atomic<bool> g_latched_ready{false};
std::atomic<int> g_ab_off{0};
bool g_pmull_hash = false;
std::atomic<bool> g_trace_frame{false};

void LatchTuning() {
  g_latched.diag_gpu_shaders = REXCVAR_GET(banjo_renut_diag_gpu_shaders);
  g_latched.draw_resolves = REXCVAR_GET(jc2_draw_resolves);
  g_latched.alpha_spec = REXCVAR_GET(jc2_alpha_spec);
  g_latched.resolve_skip = REXCVAR_GET(jc2_resolve_skip);
  g_latched.depth_handover = REXCVAR_GET(jc2_depth_handover);
  g_latched.depth_only = REXCVAR_GET(jc2_depth_only);
  timeshift::telemetry::g_perf_telemetry_on = REXCVAR_GET(jc2_perf_telemetry);
  timeshift::telemetry::g_verbose_log_on = REXCVAR_GET(jc2_verbose_log);
  ::renut::gpu::RefreshJc2ShadowMode();
  g_latched_ready.store(true, std::memory_order_release);
}

uint64_t PmullHash(const void* data, size_t size, uint64_t seed) {
#if defined(__ARM_FEATURE_CRC32)
  const auto* p = static_cast<const uint8_t*>(data);
  uint32_t c0 = static_cast<uint32_t>(seed);
  uint32_t c1 = static_cast<uint32_t>(seed >> 32) ^ static_cast<uint32_t>(size);
  while (size >= 16) {
    uint64_t a, b;
    std::memcpy(&a, p, 8);
    std::memcpy(&b, p + 8, 8);
    c0 = __crc32cd(c0, a);
    c1 = __crc32cd(c1, b);
    p += 16;
    size -= 16;
  }
  if (size >= 8) {
    uint64_t a;
    std::memcpy(&a, p, 8);
    c0 = __crc32cd(c0, a);
    p += 8;
    size -= 8;
  }
  if (size >= 4) {
    uint32_t a;
    std::memcpy(&a, p, 4);
    c1 = __crc32cw(c1, a);
    p += 4;
    size -= 4;
  }
  while (size--) {
    c0 = __crc32cb(c0, *p++);
  }
  uint64_t h = (static_cast<uint64_t>(c1) << 32) | c0;
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return h;
#else
  return XXH3_64bits_withSeed(data, size, seed);
#endif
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

// Match deko3d_shaders_f0.bin compiled with deko3d_glsl_opt.py passes and uamFlags=0.
bool Deko3DVsOutputsOn() { return true; }
bool Deko3DUamPrmtOn() { return false; }
bool EarlyHoistOn() { return true; }
uint32_t TxqMode() { return 1; }
bool StallPresentOn() { return false; }
bool EarlyZOn() { return true; }
bool Gpr32On() { return true; }
bool LightBranchOn() { return true; }
bool SkinOnceOn() { return false; }
bool EagerKicksOn() { return true; }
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
void ResolveTraceFrameStart() {
  static uint32_t s_frame = 0;
  const int32_t target = REXCVAR_GET(jc2_trace_frame_n);
  const uint32_t cur = ++s_frame;
  uint32_t rem = timeshift::telemetry::g_dump_frame_req.load(std::memory_order_acquire);
  if (rem > 0u) {
    timeshift::telemetry::g_dump_frame_req.store(rem - 1u, std::memory_order_release);
    timeshift::telemetry::g_dump_frame_active.store(true, std::memory_order_release);
    // Enable [trace] texture/resolve logging on the first of the 2 dumped frames.
    g_trace_frame.store(rem >= 2u, std::memory_order_relaxed);
    return;
  }
  timeshift::telemetry::g_dump_frame_active.store(false, std::memory_order_release);
  g_trace_frame.store(target > 0 && cur == static_cast<uint32_t>(target),
                      std::memory_order_relaxed);
}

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
void StatsRenderThreadFrame(double busy_ms) {
  timeshift::telemetry::g_prof_rt_frames.fetch_add(1, std::memory_order_relaxed);
  timeshift::telemetry::g_prof_rt_busy_us.fetch_add(
      static_cast<uint64_t>(std::max(0.0, busy_ms) * 1000.0), std::memory_order_relaxed);
}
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
bool Jc2DiagDrawCountsOn() {
  static const bool on = REXCVAR_GET(jc2_diag_draw_counts);
  return on;
}
uint32_t GuestScreenWidth() { return 1280; }
int Jc2SrgbTexturesMode() {
  static const int mode = []() {
    const int m = REXCVAR_GET(jc2_srgb_textures_mode);
    return m != 0 ? m : (REXCVAR_GET(jc2_srgb_textures) ? 1 : 0);
  }();
  return mode;
}
bool Jc2SrgbTexturesOn() { return Jc2SrgbTexturesMode() != 0; }
bool Jc2SrgbRtOn() {
  static const bool on = REXCVAR_GET(jc2_srgb_rt);
  return on;
}
float Jc2OutputGamma() {
  const int pct = REXCVAR_GET(jc2_output_gamma_pct);
  return (pct > 10 && pct <= 300 && pct != 100) ? float(pct) * 0.01f : 0.0f;
}
static std::atomic<int> g_jc2_shadow_mode{0};
static std::atomic<uint32_t> g_jc2_shadow_off_gen{1};
static std::atomic<uint32_t> g_jc2_shadow_off_primed_gen{0};
static std::atomic<bool> g_jc2_skip_reflections{true};
static std::atomic<bool> g_jc2_skip_postfx{false};
static std::atomic<bool> g_jc2_fast_shadow_off{true};

void ResetJc2ShadowOffPrimed() {
  g_jc2_shadow_off_gen.fetch_add(1u, std::memory_order_acq_rel);
}

uint32_t Jc2ShadowOffGen() {
  return g_jc2_shadow_off_gen.load(std::memory_order_acquire);
}

bool Jc2ShadowOffPrimed() {
  return g_jc2_shadow_off_primed_gen.load(std::memory_order_acquire) ==
         g_jc2_shadow_off_gen.load(std::memory_order_acquire);
}

void MarkJc2ShadowOffPrimed(uint32_t gen) {
  if (gen == g_jc2_shadow_off_gen.load(std::memory_order_acquire)) {
    g_jc2_shadow_off_primed_gen.store(gen, std::memory_order_release);
  }
}

void RefreshJc2ShadowMode() {
  int val = 0;
  if (REXCVAR_GET(renut_skip_shadows)) {
    val = 2;
  } else {
    const std::string mode = REXCVAR_GET(jc2_shadow_mode);
    if (mode == "Off") val = 2;
    else if (mode == "Half") val = 1;
  }
  const int prev = g_jc2_shadow_mode.exchange(val, std::memory_order_relaxed);
  if (prev != val || val != 2) {
    ResetJc2ShadowOffPrimed();
  }
  g_jc2_skip_reflections.store(REXCVAR_GET(jc2_skip_reflections), std::memory_order_relaxed);
  g_jc2_skip_postfx.store(false, std::memory_order_relaxed);
  g_jc2_fast_shadow_off.store(REXCVAR_GET(jc2_fast_shadow_off), std::memory_order_relaxed);
}

int Jc2ShadowMode() {
  return g_jc2_shadow_mode.load(std::memory_order_relaxed);
}

bool Jc2SkipReflectionsOn() {
  return g_jc2_skip_reflections.load(std::memory_order_relaxed);
}

bool Jc2SkipPostFxOn() {
  return g_jc2_skip_postfx.load(std::memory_order_relaxed);
}

bool Jc2FastShadowOffOn() {
  return g_jc2_fast_shadow_off.load(std::memory_order_relaxed);
}
}  // namespace renut::gpu

namespace renut::frame_stats {
void OnGameFrame() {}
void OnGpuFrame(double ms) {
  if (ms >= 0.0 && ms < 10000.0) {
    timeshift::telemetry::g_hud_gpu_ms_x10.store(
        static_cast<uint32_t>(ms * 10.0 + 0.5), std::memory_order_relaxed);
  }
}
void OnRenderThreadFrame(double busy_ms) { banjo::renut_gpu::StatsRenderThreadFrame(busy_ms); }
void OnGameThreadWait(double) {}
}  // namespace renut::frame_stats

namespace rex::latency {
void NoteGpuDone(unsigned long) {}
}  // namespace rex::latency

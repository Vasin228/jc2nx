// jc2_app.cpp - Just Cause 2 Switch Stage 1 Boot / Diagnostic Application
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/rex_app.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/gpu_plugin.h>
#include <rex/system/kernel_state.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>

#if defined(__SWITCH__)
#include <switch.h>
#endif

#include "jc2_init.h"
#include "../adapter/jc2_lsfg.h"
#include "../adapter/jc2_pgo.h"
#include "../adapter/live_diag.h"
#include "renut_engine/gpu/overlay/app_integration.h"
#include "renut_engine/gpu/backend/video.h"
#include "shader_runtime_bridge.h"

REXCVAR_DECLARE(std::string, log_level);

extern "C" {
void Jc2FlushRamLogToDisk(void);
void PathEngine_Register(rex::runtime::IModuleRegistrar* registrar);
uint32_t Jc2RegisterDefaultVtableSupplement(rex::runtime::FunctionDispatcher* fd);
uint32_t Jc2RegisterPathEngineVtableSupplement(rex::runtime::FunctionDispatcher* fd);

// Minimal Vulkan ICD stubs required when NVK is not linked (SA2_SWITCH_NO_NVK=1).
void* vk_icdGetInstanceProcAddr(void* instance, const char* name) {
  (void)instance;
  (void)name;
  return nullptr;
}

int32_t vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* version) {
  (void)version;
  return -9;  // VK_ERROR_INCOMPATIBLE_DRIVER
}

uint32_t rex_gpu_abi_version(void) {
  return rex::system::kGpuPluginAbiVersion;
}

rex::system::IGraphicsSystem* rex_gpu_create(uint32_t abi_version,
                                             const rex::system::GpuCreateInfo* info) {
  (void)abi_version;
  (void)info;
  return nullptr;
}
}

// Offline Switch stubs for XAM networking imports not in xam_net_switch.cpp.
REX_EXPORT_STUB_RETURN(__imp__NetDll_XNetCleanup, 0);
REX_EXPORT_STUB_RETURN(__imp__NetDll_XNetConnect, static_cast<uint32_t>(-1));
REX_EXPORT_STUB_RETURN(__imp__NetDll_XNetDnsLookup, static_cast<uint32_t>(-1));
REX_EXPORT_STUB_RETURN(__imp__NetDll_XNetDnsRelease, 0);
REX_EXPORT_STUB_RETURN(__imp__NetDll_XNetGetConnectStatus, 3u);
REX_EXPORT_STUB_RETURN(__imp__NetDll_XNetServerToInAddr, static_cast<uint32_t>(-1));
REX_EXPORT_STUB_RETURN(__imp__NetDll_XNetUnregisterInAddr, 0);
REX_EXPORT_STUB_RETURN(__imp__NetDll_ioctlsocket, static_cast<uint32_t>(-1));
REX_EXPORT_STUB_RETURN(__imp__NetDll_shutdown, 0);

// Satisfies generated/default/jc2_init.cpp without POSIX dlopen on Switch.
// PathEngine.dll is registered statically inside OnPostLoadXexImage().
void RegisterRecompiledModules(rex::system::KernelState* kernel_state) {
  (void)kernel_state;
}

namespace {

void InstallCrashHandlers() {
  static bool s_installed = false;
  if (s_installed) return;
  s_installed = true;

  std::set_terminate([]() {
    jc2::diag::g_live_diag.fatal_kind.store(1, std::memory_order_relaxed);
    jc2::diag::g_live_diag.fatal_tick.store(jc2::diag::ReadSysTick(), std::memory_order_release);
    std::fprintf(stderr, "\n[FATAL] std::terminate() called!\n");
    try {
      auto ex = std::current_exception();
      if (ex) {
        std::rethrow_exception(ex);
      } else {
        std::fprintf(stderr, "[FATAL] No active exception.\n");
      }
    } catch (const std::filesystem::filesystem_error& e) {
      std::fprintf(stderr, "[FATAL] filesystem_error: what='%s', p1='%s', p2='%s', code=%d\n",
                   e.what(), e.path1().string().c_str(), e.path2().string().c_str(),
                   e.code().value());
    } catch (const std::system_error& e) {
      std::fprintf(stderr, "[FATAL] system_error: what='%s', code=%d, cat='%s'\n",
                   e.what(), e.code().value(), e.code().category().name());
    } catch (const std::exception& e) {
      std::fprintf(stderr, "[FATAL] std::exception: type='%s', what='%s'\n",
                   typeid(e).name(), e.what());
    } catch (...) {
      std::fprintf(stderr, "[FATAL] Uncaught non-standard exception!\n");
    }
    rex::FlushLogging();
    Jc2FlushRamLogToDisk();
    std::fflush(stdout);
    std::fflush(stderr);
#if defined(__SWITCH__)
    svcSleepThread(500000000ULL);
    svcExitProcess();
#else
    std::abort();
#endif
  });

  auto sig_handler = [](int sig) {
    jc2::diag::g_live_diag.fatal_kind.store(2, std::memory_order_relaxed);
    jc2::diag::g_live_diag.fatal_sig.store(static_cast<uint32_t>(sig), std::memory_order_relaxed);
    jc2::diag::g_live_diag.fatal_tick.store(jc2::diag::ReadSysTick(), std::memory_order_release);
    std::fprintf(stderr, "\n[FATAL] Caught signal: %d!\n", sig);
    rex::FlushLogging();
    Jc2FlushRamLogToDisk();
    std::fflush(stdout);
    std::fflush(stderr);
#if defined(__SWITCH__)
    svcSleepThread(500000000ULL);
    svcExitProcess();
#else
    std::abort();
#endif
  };

  std::signal(SIGSEGV, sig_handler);
  std::signal(SIGABRT, sig_handler);
  std::signal(SIGFPE, sig_handler);
  std::signal(SIGILL, sig_handler);
  std::signal(SIGBUS, sig_handler);
  std::signal(SIGINT, sig_handler);
  std::signal(SIGTERM, sig_handler);
}

void ApplyBootLogLevels() {
  if (auto lvl = rex::ParseLogLevel(REXCVAR_GET(log_level))) {
    rex::SetAllLevels(*lvl);
  }
  rex::SetCategoryLevel(::rex::log::core(), spdlog::level::info);
  rex::SetCategoryLevel(::rex::log::krnl(), spdlog::level::info);
  rex::SetCategoryLevel(::rex::log::sys(), spdlog::level::info);
  rex::RegisterLogLevelCallback();
}

// Layout from generated/pathengine/jc2_pch.h
constexpr uint32_t kPathEngineImageBase = 0x88000000u;
constexpr uint32_t kPathEngineImageSize = 0x00100000u;
constexpr uint32_t kPathEngineCodeBase = 0x88010000u;
constexpr uint32_t kPathEngineCodeSize = 0x000DC59Cu;

}  // namespace

namespace jc2::app {

class Jc2SwitchApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    InstallCrashHandlers();
    std::fprintf(stderr, "[jc2] Jc2SwitchApp::Create - crash handlers active\n");
    std::fflush(stderr);
    return std::unique_ptr<Jc2SwitchApp>(new Jc2SwitchApp(ctx, "jc2", PPCImageConfig));
  }

 protected:
  void OnConfigurePaths(rex::PathConfig& paths) override {
    paths.game_data_root = "sdmc:/switch/jc2/game";
    paths.user_data_root = "sdmc:/switch/jc2/user";
    paths.update_data_root = "sdmc:/switch/jc2/update";
    paths.cache_root = "sdmc:/switch/jc2/cache";
    paths.metadata_root = "sdmc:/switch/jc2/metadata";
    paths.config_path = "sdmc:/switch/jc2/jc2.toml";
  }

  void OnPostInitLogging() override {
    ApplyBootLogLevels();
    for (const auto& entry : rex::GetAllCategories()) {
      if (entry.logger) {
        entry.logger->flush_on(spdlog::level::off);
      }
    }
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    ApplyBootLogLevels();
    renut::gpu::ConfigureRuntime(config);
    timeshift::renderer::SetCoordinatedBackendActive(true);
    jc2::pgo::Start();
    jc2::lsfg::Init("sdmc:/switch/jc2");
    REXLOG_INFO("[jc2] Build p058-lsfg (deko3d / ReNut)");
    Jc2FlushRamLogToDisk();
  }

  std::optional<rex::PathConfig> OnFinalizePaths(
      const rex::PathConfig& defaults,
      std::function<void(rex::PathConfig)> resume) override {
    if (!renut::gpu::StartRenderer(app_context(), [] { return nullptr; })) {
      REXLOG_ERROR("[jc2] ReNut/deko3d StartRenderer failed");
      Jc2FlushRamLogToDisk();
      app_context().QuitFromUIThread();
      return std::nullopt;
    }
    REXLOG_INFO("[jc2] ReNut/deko3d renderer initialized");
    ApplyBootLogLevels();
    Jc2FlushRamLogToDisk();
    return rex::ReXApp::OnFinalizePaths(defaults, std::move(resume));
  }

  void OnWindowPixelSizeChanged(uint32_t pixel_width, uint32_t pixel_height) override {
    rex::ReXApp::OnWindowPixelSizeChanged(pixel_width, pixel_height);
    renut::gpu::OnWindowResized();
  }

  void OnPostLoadXexImage() override {
    auto* rt = runtime();
    auto* fd = rt ? rt->function_dispatcher() : nullptr;
    if (!fd) {
      REXLOG_ERROR("[jc2] FunctionDispatcher unavailable; cannot register pathengine.dll");
      return;
    }
    if (!fd->InitializeFunctionTable(kPathEngineCodeBase, kPathEngineCodeSize,
                                     kPathEngineImageBase, kPathEngineImageSize, false)) {
      REXLOG_ERROR("[jc2] InitializeFunctionTable failed for pathengine.dll");
      return;
    }
    fd->RegisterModule("pathengine.dll", kPathEngineCodeBase, PathEngine_Register);
    REXLOG_INFO("[jc2] Statically registered pathengine.dll ({:08X}-{:08X})",
                kPathEngineCodeBase, kPathEngineCodeBase + kPathEngineCodeSize);
    const uint32_t def_supp = Jc2RegisterDefaultVtableSupplement(fd);
    const uint32_t pe_supp = Jc2RegisterPathEngineVtableSupplement(fd);
    REXLOG_INFO("[jc2] Registered vtable supplement: {} default + {} pathengine functions",
                def_supp, pe_supp);
    Jc2FlushRamLogToDisk();
  }

  std::unique_ptr<rex::ui::ImmediateDrawer> OnCreateImmediateDrawer() override {
    return nullptr;
  }

  void OnShutdown() override {
    jc2::lsfg::Shutdown();
    jc2::pgo::Stop();
    renut::gpu::ShutdownRenderer();
    REXLOG_INFO("[jc2] Jc2SwitchApp shutting down");
    rex::FlushLogging();
    Jc2FlushRamLogToDisk();
    rex::ReXApp::OnShutdown();
  }
};

}  // namespace jc2::app

REX_DEFINE_APP(jc2, jc2::app::Jc2SwitchApp::Create)

// jc2_main_switch.cpp - Horizon OS entry point and diagnostic bootstrap for Just Cause 2
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/windowed_app.h>
#include <rex/ui/windowed_app_context.h>

extern "C" {
// Weakly referenced by librexruntimerd.a; counter available for boot diagnostics.
std::atomic<uint64_t> g_jc2_audout_buffers{0};
void rex_watchdog_note_audout(uint64_t buffers) {
  g_jc2_audout_buffers.store(buffers, std::memory_order_relaxed);
}

// Title override application budget (~2.4-3.1 GB usable process RAM).
u32 __nx_applet_type = AppletType_Application;

size_t __nx_heap_size = 2432ull * 1024ull * 1024ull;

void __libnx_initheap(void) {
  void* addr = nullptr;
  size_t size = 0;
  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    u64 available = 0, used = 0;
    svcGetInfo(&available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (available > used + 0x200000) {
      size = (available - used - 0x200000) & ~size_t(0x1FFFFF);
    }
    if (size < __nx_heap_size) {
      size = __nx_heap_size;
    }
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc) && size != __nx_heap_size) {
      size = __nx_heap_size;
      rc = svcSetHeapSize(&addr, size);
    }
    if (R_FAILED(rc)) {
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
    }
  }
  __nx_heap_size = size;
  extern char* fake_heap_start;
  extern char* fake_heap_end;
  fake_heap_start = static_cast<char*>(addr);
  fake_heap_end = static_cast<char*>(addr) + size;
}
}

namespace rex::ui {

class Jc2SwitchAppContext : public WindowedAppContext {
 public:
  Jc2SwitchAppContext() = default;
  ~Jc2SwitchAppContext() override = default;

  bool Initialize() { return true; }

  int RunMainMessageLoop() {
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, (1u << 1) | (1u << 2));
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x22);

    using Clock = std::chrono::steady_clock;
    const auto start_tp = Clock::now();
    auto last_hb_tp = start_tp;
    auto last_dump_tp = start_tp;

    while (appletMainLoop() && !HasQuitFromUIThread()) {
      ExecutePendingFunctionsFromUIThread();
      svcSleepThread(10000000ULL);  // 10 ms tick

      const auto now = Clock::now();
      if ((now - last_hb_tp) >= std::chrono::seconds(10)) {
        last_hb_tp = now;
        const auto elapsed_s =
            std::chrono::duration_cast<std::chrono::seconds>(now - start_tp).count();
        REXLOG_INFO("[heartbeat] JC2 UI loop running, time={}s audout={}",
                    elapsed_s, g_jc2_audout_buffers.load(std::memory_order_relaxed));
        std::fflush(stdout);
      }

      if ((now - last_dump_tp) >= std::chrono::seconds(20)) {
        last_dump_tp = now;
        if (auto* ks = rex::system::kernel_state()) {
          ks->DumpThreads();
          std::fflush(stdout);
        }
      }
    }
    return EXIT_SUCCESS;
  }

 protected:
  void NotifyUILoopOfPendingFunctions() override {}
  void PlatformQuitFromUIThread() override {}
};

}  // namespace rex::ui

int main(int argc, char* argv[]) {
  setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
  setenv("MESA_GLSL_CACHE_DISABLE", "true", 1);
  setenv("MESA_SHADER_CACHE_DIR", "/tmp", 1);

  mkdir("sdmc:/switch", 0755);
  mkdir("sdmc:/switch/jc2", 0755);
  mkdir("sdmc:/switch/jc2/game", 0755);
  mkdir("sdmc:/switch/jc2/user", 0755);
  mkdir("sdmc:/switch/jc2/cache", 0755);

  FILE* log_fp = std::freopen("sdmc:/switch/jc2/jc2.log", "w", stdout);
  if (log_fp) {
    dup2(fileno(stdout), fileno(stderr));
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
  }

  std::printf("=== Just Cause 2 Switch Stage 2B GPU Bringup (p007-newgame-hud) ===\n");
  std::fflush(stdout);

  static char default_arg0[] = "jc2";
  static char* default_argv[] = {default_arg0, nullptr};
  if (argc <= 0 || !argv || !argv[0]) {
    argc = 1;
    argv = default_argv;
  }

  auto remaining = rex::cvar::Init(argc, argv);
  rex::cvar::ApplyEnvironment();
  rex::InitLoggingEarly();

  REXLOG_INFO("ReXGlue JC2 Switch bootstrap starting...");

  int result;
  {
    rex::ui::Jc2SwitchAppContext app_context;
    if (!app_context.Initialize()) {
      return EXIT_FAILURE;
    }

    std::unique_ptr<rex::ui::WindowedApp> app = rex::ui::GetWindowedAppCreator()(app_context);

    const auto& option_names = app->GetPositionalOptions();
    std::map<std::string, std::string> parsed;
    size_t count = std::min(remaining.size(), option_names.size());
    for (size_t i = 0; i < count; ++i) {
      parsed[option_names[i]] = remaining[i];
    }
    app->SetParsedArguments(std::move(parsed));

    result = app->OnInitialize() ? app_context.RunMainMessageLoop() : EXIT_FAILURE;
    app->InvokeOnDestroy();
  }

  rex::FlushLogging();
  std::fflush(stdout);
  std::fflush(stderr);
  return result;
}

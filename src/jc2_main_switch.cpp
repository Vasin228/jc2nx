// jc2_main_switch.cpp - Horizon OS entry point and diagnostic bootstrap for Just Cause 2
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

#include "../adapter/live_diag.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/windowed_app.h>
#include <rex/ui/windowed_app_context.h>
#include <spdlog/sinks/base_sink.h>

REXCVAR_DEFINE_BOOL(jc2_dump_threads, false, "JC2/Diag",
                    "Dump kernel threads every 20s");

namespace {

class Jc2RamLogSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  static constexpr size_t kReserveBytes = 131072;
  static constexpr size_t kMaxBytes = 524288;

  Jc2RamLogSink() { buf_.reserve(kReserveBytes); }

  void Drain(std::string& out, size_t& dropped) {
    std::lock_guard<std::mutex> lock(this->mutex_);
    out.swap(buf_);
    if (buf_.capacity() < kReserveBytes) {
      buf_.reserve(kReserveBytes);
    }
    dropped = dropped_bytes_;
    dropped_bytes_ = 0;
  }

 protected:
  void sink_it_(const spdlog::details::log_msg& msg) override {
    spdlog::memory_buf_t formatted;
    this->formatter_->format(msg, formatted);
    if (buf_.size() + formatted.size() <= kMaxBytes) {
      buf_.append(formatted.data(), formatted.size());
    } else {
      dropped_bytes_ += formatted.size();
    }
  }

  // Intentional no-op: only Jc2FlushRamLogToDisk() on the UI/exit path touches SD.
  void flush_() override {}

 private:
  std::string buf_;
  size_t dropped_bytes_ = 0;
};

std::shared_ptr<Jc2RamLogSink> g_ram_log_sink;
std::mutex g_ram_log_disk_mtx;

}  // namespace

extern "C" void Jc2FlushRamLogToDisk(void) {
  auto sink = g_ram_log_sink;
  if (!sink) {
    std::fflush(stdout);
    return;
  }
  std::string chunk;
  size_t dropped = 0;
  sink->Drain(chunk, dropped);
  if (chunk.empty() && dropped == 0) {
    return;
  }
  std::lock_guard<std::mutex> disk_lock(g_ram_log_disk_mtx);
  if (dropped > 0) {
    std::fprintf(stdout, "[log] dropped %zu bytes (RAM buffer cap)\n", dropped);
  }
  if (!chunk.empty()) {
    std::fwrite(chunk.data(), 1, chunk.size(), stdout);
  }
  std::fflush(stdout);
}

extern "C" {
// Weakly referenced by librexruntimerd.a; counter available for boot diagnostics.
std::atomic<uint64_t> g_jc2_audout_buffers{0};
void rex_watchdog_note_audout(uint64_t buffers) {
  g_jc2_audout_buffers.store(buffers, std::memory_order_relaxed);
  jc2::diag::g_live_diag.audout_buffers.store(buffers, std::memory_order_relaxed);
  jc2::diag::g_live_diag.last_aud_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);
}
void __libnx_exception_handler(ThreadExceptionDump* ctx) {
  if (jc2::diag::g_live_diag.exc_count.fetch_add(1, std::memory_order_acq_rel) == 0 && ctx) {
    jc2::diag::g_live_diag.exc_desc.store(ctx->error_desc, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_esr.store(ctx->esr, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_pc.store(ctx->pc.x, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_lr.store(ctx->lr.x, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_sp.store(ctx->sp.x, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_fp.store(ctx->fp.x, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_far.store(ctx->far.x, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_x0.store(ctx->cpu_gprs[0].x, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_x1.store(ctx->cpu_gprs[1].x, std::memory_order_relaxed);
    jc2::diag::g_live_diag.exc_tick.store(jc2::diag::ReadSysTick(), std::memory_order_release);
  }
  for (;;) {
    svcSleepThread(1000000000ULL);
  }
}
static void Jc2WatchdogThreadMain(void*) {
  uint64_t iter = 0;
  for (;;) {
    jc2::diag::g_live_diag.wd_iter.store(++iter, std::memory_order_relaxed);
    jc2::diag::g_live_diag.wd_tick.store(jc2::diag::ReadSysTick(), std::memory_order_release);
    svcSleepThread(100000000ULL);  // 100 ms
  }
}
void Jc2LogFenceWaitIfActive(void);
void Jc2LogHeartbeatStats(uint64_t elapsed_s, uint64_t audout);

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
    auto last_flush_tp = start_tp;
    auto last_dump_tp = start_tp;
    uint64_t loop_iter = 0;

    jc2::diag::g_live_diag.self_va.store(
        reinterpret_cast<uint64_t>(&jc2::diag::g_live_diag), std::memory_order_relaxed);
    static Thread s_wd_thread{};
    alignas(16) static uint8_t s_wd_stack[16384]{};
    if (R_SUCCEEDED(threadCreate(&s_wd_thread, Jc2WatchdogThreadMain, nullptr, s_wd_stack,
                                 sizeof(s_wd_stack), 0x18, 0))) {
      threadStart(&s_wd_thread);
    }

    REXLOG_INFO("[diag] LiveDiag VA=0x{:016X} size={}",
                reinterpret_cast<uintptr_t>(&jc2::diag::g_live_diag),
                sizeof(jc2::diag::g_live_diag));
    Jc2FlushRamLogToDisk();

    for (;;) {
      jc2::diag::g_live_diag.ui_loop_iter.store(++loop_iter, std::memory_order_relaxed);
      jc2::diag::g_live_diag.ui_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);
      jc2::diag::g_live_diag.audout_buffers.store(
          g_jc2_audout_buffers.load(std::memory_order_relaxed), std::memory_order_relaxed);

      jc2::diag::g_live_diag.ui_stage.store(1, std::memory_order_release);
      if (!appletMainLoop() || HasQuitFromUIThread()) {
        break;
      }

      jc2::diag::g_live_diag.ui_stage.store(2, std::memory_order_release);
      ExecutePendingFunctionsFromUIThread();

      jc2::diag::g_live_diag.ui_stage.store(3, std::memory_order_release);
      svcSleepThread(10000000ULL);  // 10 ms tick

      const auto now = Clock::now();
      if ((now - last_hb_tp) >= std::chrono::seconds(10)) {
        last_hb_tp = now;
        const auto elapsed_s =
            std::chrono::duration_cast<std::chrono::seconds>(now - start_tp).count();
        jc2::diag::g_live_diag.ui_hb_count.fetch_add(1, std::memory_order_relaxed);
        jc2::diag::g_live_diag.last_hb_tick.store(jc2::diag::ReadSysTick(), std::memory_order_relaxed);

        jc2::diag::g_live_diag.ui_stage.store(4, std::memory_order_release);
        Jc2LogHeartbeatStats(static_cast<uint64_t>(elapsed_s),
                             g_jc2_audout_buffers.load(std::memory_order_relaxed));

        jc2::diag::g_live_diag.ui_stage.store(5, std::memory_order_release);
        Jc2LogFenceWaitIfActive();

        jc2::diag::g_live_diag.ui_stage.store(6, std::memory_order_release);
        Jc2FlushRamLogToDisk();
        last_flush_tp = now;
      }

      if (REXCVAR_GET(jc2_dump_threads) && (now - last_dump_tp) >= std::chrono::seconds(20)) {
        last_dump_tp = now;
        jc2::diag::g_live_diag.ui_dump_count.fetch_add(1, std::memory_order_relaxed);
        if (auto* ks = rex::system::kernel_state()) {
          jc2::diag::g_live_diag.ui_stage.store(7, std::memory_order_release);
          ks->DumpThreads();
          jc2::diag::g_live_diag.ui_stage.store(8, std::memory_order_release);
          Jc2FlushRamLogToDisk();
          last_flush_tp = now;
        }
      } else if ((now - last_flush_tp) >= std::chrono::seconds(2)) {
        last_flush_tp = now;
        Jc2FlushRamLogToDisk();
      }
      jc2::diag::g_live_diag.ui_stage.store(9, std::memory_order_release);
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
    static char s_stdout_buf[65536];
    setvbuf(stdout, s_stdout_buf, _IOFBF, sizeof(s_stdout_buf));
    setvbuf(stderr, nullptr, _IONBF, 0);
  }

  std::printf("=== Just Cause 2 Switch (p044-zprepass-bias-fix) ===\n");
  std::fflush(stdout);

  static char default_arg0[] = "jc2";
  static char* default_argv[] = {default_arg0, nullptr};
  if (argc <= 0 || !argv || !argv[0]) {
    argc = 1;
    argv = default_argv;
  }

  auto remaining = rex::cvar::Init(argc, argv);
  rex::cvar::ApplyEnvironment();

  g_ram_log_sink = std::make_shared<Jc2RamLogSink>();
  g_ram_log_sink->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] [%n] [t%t] %v");
  rex::LogConfig log_cfg{};
  log_cfg.default_level = spdlog::level::info;
  log_cfg.log_to_console = false;
  log_cfg.log_file = nullptr;
  log_cfg.app_name.clear();
  log_cfg.flush_level = spdlog::level::off;
  log_cfg.extra_sinks.push_back(g_ram_log_sink);
  rex::InitLogging(log_cfg);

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
  Jc2FlushRamLogToDisk();
  std::fflush(stdout);
  std::fflush(stderr);
  return result;
}

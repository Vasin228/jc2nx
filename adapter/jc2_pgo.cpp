#include "jc2_pgo.h"

#if defined(JC2_PGO_GENERATE) && defined(__SWITCH__)

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

extern "C" {
#include <gcov.h>
}

#include <switch.h>

extern "C" const struct gcov_info* const __start_gcov_info[];
extern "C" const struct gcov_info* const __stop_gcov_info[];

namespace jc2::pgo {
namespace {

constexpr uint64_t kDumpPeriodNs = 60ull * 1000ull * 1000ull * 1000ull;  // 60s

std::mutex g_dump_mutex;
std::filesystem::path g_file;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_started{false};
Thread g_thread;
bool g_thread_active = false;
uint32_t g_dump_count = 0;

struct Stream {
  std::FILE* file = nullptr;
  bool ok = true;
  uint64_t bytes = 0;
  std::vector<std::unique_ptr<unsigned char[]>> allocations;
};

void Write(const void* data, unsigned length, void* arg) {
  auto* s = static_cast<Stream*>(arg);
  if (s->ok && length) {
    if (std::fwrite(data, 1, length, s->file) != length) {
      s->ok = false;
      return;
    }
    s->bytes += length;
  }
}

void Filename(const char* name, void* arg) {
  __gcov_filename_to_gcfn(name, Write, arg);
}

void* Allocate(unsigned length, void* arg) {
  auto* s = static_cast<Stream*>(arg);
  s->allocations.push_back(std::make_unique<unsigned char[]>(length ? length : 1));
  return s->allocations.back().get();
}

void DumpLoop(void*) {
  uint64_t elapsed_ns = 0;
  constexpr uint64_t kStepNs = 250ull * 1000ull * 1000ull;
  while (!g_stop.load(std::memory_order_acquire)) {
    svcSleepThread(kStepNs);
    elapsed_ns += kStepNs;
    if (elapsed_ns >= kDumpPeriodNs) {
      elapsed_ns = 0;
      DumpNow();
    }
  }
}

}  // namespace

void DumpNow() {
  std::lock_guard<std::mutex> lock(g_dump_mutex);
  if (g_file.empty()) return;
  std::filesystem::path tmp = g_file;
  tmp += ".tmp";
  Stream stream;
  stream.file = std::fopen(tmp.string().c_str(), "wb");
  if (!stream.file) return;
  static std::vector<char> buf(1 << 20);
  std::setvbuf(stream.file, buf.data(), _IOFBF, buf.size());
  const gcov_info* const* info = __start_gcov_info;
  const gcov_info* const* const end = __stop_gcov_info;
  __asm__("" : "+r"(info));
  uint32_t obj_count = 0;
  for (; info != end && stream.ok; ++info) {
    if (*info) {
      __gcov_info_to_gcda(*info, Filename, Write, Allocate, &stream);
      ++obj_count;
    }
  }
  const bool closed = std::fclose(stream.file) == 0;
  if (!stream.ok || !closed) return;
  std::error_code ec;
  std::filesystem::rename(tmp, g_file, ec);
  if (ec) {
    std::filesystem::remove(g_file, ec);
    std::filesystem::rename(tmp, g_file, ec);
  }
  ++g_dump_count;
  std::printf("[pgo] dump #%u: %llu bytes (%u objects) -> %s\n",
              g_dump_count, static_cast<unsigned long long>(stream.bytes),
              obj_count, g_file.string().c_str());
  std::fflush(stdout);
}

void Start() {
  bool expected = false;
  if (!g_started.compare_exchange_strong(expected, true)) return;
  const std::filesystem::path folder("sdmc:/switch/jc2/pgo");
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  for (int n = 1; n < 10000; ++n) {
    const std::filesystem::path cand = folder / ("jc2_pgo_" + std::to_string(n) + ".stream");
    std::filesystem::path tmp = cand;
    tmp += ".tmp";
    if (!std::filesystem::exists(cand, ec) && !std::filesystem::exists(tmp, ec)) {
      g_file = cand;
      break;
    }
  }
  if (g_file.empty()) return;
  g_stop.store(false, std::memory_order_release);
  if (R_SUCCEEDED(threadCreate(&g_thread, DumpLoop, nullptr, nullptr, 0x10000, 0x3B, -2))) {
    if (R_SUCCEEDED(threadStart(&g_thread))) {
      g_thread_active = true;
      std::printf("[pgo] started streaming to %s\n", g_file.string().c_str());
      std::fflush(stdout);
      return;
    }
    threadClose(&g_thread);
  }
}

void Stop() {
  g_stop.store(true, std::memory_order_release);
  if (g_thread_active) {
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    g_thread_active = false;
  }
  DumpNow();
}

}  // namespace jc2::pgo

#else

namespace jc2::pgo {
void Start() {}
void DumpNow() {}
void Stop() {}
}  // namespace jc2::pgo

#endif

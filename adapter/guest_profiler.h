#pragma once

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xthread.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#if defined(__SWITCH__)
#include <pthread.h>
#include <switch.h>

extern "C" {
struct RexWatchdogThreadSnap {
  uint32_t tid;
  uint32_t start;
  uint32_t lr;
  uint32_t ctr;
  uint32_t r1;
  uint32_t r3;
  uint8_t is_guest;
  uint8_t is_running;
  uint16_t pad;
};
int rex_kernel_snapshot_threads_trylock(RexWatchdogThreadSnap* out, int max_count);
}

namespace jc2::profiler {

inline constexpr uint32_t kDefaultCodeBegin = 0x821B0000u;
inline constexpr uint32_t kDefaultCodeEnd = 0x82E70000u;
inline constexpr uint32_t kPathCodeBegin = 0x88010000u;
inline constexpr uint32_t kPathCodeEnd = 0x88100000u;

inline bool IsGuestCodeAddr(uint32_t va) noexcept {
  return (va >= kDefaultCodeBegin && va < kDefaultCodeEnd) ||
         (va >= kPathCodeBegin && va < kPathCodeEnd);
}

inline std::atomic<uint32_t> g_tid_game{0};
inline std::atomic<bool> g_enabled_flag{true};

struct ProfSlot {
  uint32_t key;
  uint32_t count;
  uint32_t last_ctr;
};

template <size_t Capacity>
struct AddrHist {
  static_assert((Capacity & (Capacity - 1u)) == 0u);
  ProfSlot slots[Capacity]{};
  uint32_t overflow = 0u;

  void Clear() noexcept {
    std::memset(slots, 0, sizeof(slots));
    overflow = 0u;
  }

  void Add(uint32_t key, uint32_t code_ctr) noexcept {
    if (key == 0u) return;
    size_t idx = (size_t(key) * 2654435761u) & (Capacity - 1u);
    for (size_t step = 0; step < Capacity; ++step) {
      ProfSlot& s = slots[idx];
      if (s.key == key) {
        ++s.count;
        if (code_ctr != 0u) s.last_ctr = code_ctr;
        return;
      }
      if (s.key == 0u) {
        s.key = key;
        s.count = 1u;
        s.last_ctr = code_ctr;
        return;
      }
      idx = (idx + 1u) & (Capacity - 1u);
    }
    ++overflow;
  }

  template <size_t TopN>
  size_t ExtractTop(ProfSlot (&out)[TopN]) const noexcept {
    size_t n = 0u;
    for (size_t i = 0; i < Capacity; ++i) {
      const ProfSlot& s = slots[i];
      if (s.key == 0u || s.count == 0u) continue;
      if (n == TopN && s.count <= out[TopN - 1u].count) continue;
      size_t pos = (n < TopN) ? n++ : (TopN - 1u);
      while (pos > 0u && out[pos - 1u].count < s.count) {
        out[pos] = out[pos - 1u];
        --pos;
      }
      out[pos] = s;
    }
    return n;
  }
};

struct ThreadActivity {
  uint32_t tid;
  uint32_t start;
  uint32_t samples;
  uint32_t changes;
  uint32_t last_lr;
  uint32_t last_ctr;
};

struct WindowData {
  AddrHist<1024> game_lr;
  AddrHist<512> game_ctr;
  AddrHist<1024> other_lr;
  AddrHist<512> other_act_lr;
  ThreadActivity threads[24]{};
  uint32_t thread_count = 0u;
  uint64_t ticks = 0u;
  uint64_t gcr_busy = 0u;
  uint64_t game_n = 0u;
  uint64_t game_chg = 0u;
  uint32_t game_last_lr = 0u;
  uint64_t other_n = 0u;
  uint64_t other_act_n = 0u;

  void Clear() noexcept {
    game_lr.Clear();
    game_ctr.Clear();
    other_lr.Clear();
    other_act_lr.Clear();
    std::memset(threads, 0, sizeof(threads));
    thread_count = 0u;
    ticks = 0u;
    gcr_busy = 0u;
    game_n = 0u;
    game_chg = 0u;
    game_last_lr = 0u;
    other_n = 0u;
    other_act_n = 0u;
  }

  void RecordThread(uint32_t tid, uint32_t start, uint32_t lr, uint32_t ctr) noexcept {
    for (uint32_t i = 0; i < thread_count; ++i) {
      if (threads[i].tid == tid) {
        ++threads[i].samples;
        if (lr != 0u && lr != threads[i].last_lr) {
          ++threads[i].changes;
        }
        threads[i].last_lr = lr;
        if (ctr != 0u) threads[i].last_ctr = ctr;
        return;
      }
    }
    if (thread_count < 24u) {
      ThreadActivity& t = threads[thread_count++];
      t.tid = tid;
      t.start = start;
      t.samples = 1u;
      t.changes = 0u;
      t.last_lr = lr;
      t.last_ctr = ctr;
    }
  }
};

inline Mutex g_prof_mtx = 0;
inline WindowData g_live{};

inline void* SamplerThreadMain(void*) {
  svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
  svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2D);
  REXLOG_INFO("[prof] 268Hz guest hotspot sampler started on core={} prio=0x2D",
              svcGetCurrentProcessorNumber());
  for (;;) {
    svcSleepThread(3733000ULL);
    RexWatchdogThreadSnap snap[64]{};
    const int n = rex_kernel_snapshot_threads_trylock(snap, 64);
    if (n < 0) {
      mutexLock(&g_prof_mtx);
      ++g_live.ticks;
      ++g_live.gcr_busy;
      mutexUnlock(&g_prof_mtx);
      continue;
    }

    const uint32_t tid_game = g_tid_game.load(std::memory_order_relaxed);
    uint32_t game_lr = 0u;
    uint32_t game_ctr = 0u;

    mutexLock(&g_prof_mtx);
    ++g_live.ticks;
    for (int i = 0; i < n; ++i) {
      const RexWatchdogThreadSnap& s = snap[i];
      if (!s.is_guest || !s.is_running) continue;
      const uint32_t ctr = IsGuestCodeAddr(s.ctr) ? s.ctr : 0u;
      g_live.RecordThread(s.tid, s.start, s.lr, ctr);
      if ((tid_game != 0u && s.tid == tid_game) || (tid_game == 0u && s.start == 0x821B0280u)) {
        game_lr = s.lr;
        game_ctr = ctr;
      } else if (s.lr != 0u) {
        g_live.other_lr.Add(s.lr, ctr);
        ++g_live.other_n;
        if (s.lr != 0x821B7C08u && s.lr != 0x82C731FCu) {
          g_live.other_act_lr.Add(s.lr, ctr);
          ++g_live.other_act_n;
        }
      }
    }
    if (game_lr != 0u) {
      g_live.game_lr.Add(game_lr, game_ctr);
      if (g_live.game_last_lr != 0u && game_lr != g_live.game_last_lr) {
        ++g_live.game_chg;
      }
      g_live.game_last_lr = game_lr;
      ++g_live.game_n;
      if (game_ctr != 0u) g_live.game_ctr.Add(game_ctr, 0u);
    }
    mutexUnlock(&g_prof_mtx);
  }
  return nullptr;
}

inline void EnsureStarted(bool enabled) {
  g_enabled_flag.store(enabled, std::memory_order_relaxed);
  if (!enabled) return;
  static std::once_flag once;
  std::call_once(once, [] {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u * 1024u);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thr{};
    const int rc = pthread_create(&thr, &attr, SamplerThreadMain, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
      REXLOG_WARN("[prof] pthread_create failed (rc={})", rc);
    }
  });
}

inline void NoteGameThread(bool enabled) {
  if (g_tid_game.load(std::memory_order_relaxed) == 0u) {
    if (const uint32_t tid = rex::system::XThread::GetCurrentThreadId()) {
      g_tid_game.store(tid, std::memory_order_relaxed);
    }
  }
  EnsureStarted(enabled);
}

template <size_t N>
inline void LogTopSlots(const char* tag, const ProfSlot (&top)[N], size_t begin, size_t count,
                        uint64_t denom, bool with_ctr) {
  if (begin >= count || denom == 0u) return;
  char buf[512];
  size_t pos = 0u;
  const size_t end = std::min(begin + 8u, count);
  for (size_t i = begin; i < end && pos + 44u < sizeof(buf); ++i) {
    const double pct = (100.0 * double(top[i].count)) / double(denom);
    int wrote = 0;
    if (with_ctr && top[i].last_ctr != 0u) {
      wrote = std::snprintf(buf + pos, sizeof(buf) - pos, "%s0x%08X:%u(%.1f%%)[c=0x%08X]",
                            (i == begin) ? "" : " ", top[i].key, top[i].count, pct, top[i].last_ctr);
    } else {
      wrote = std::snprintf(buf + pos, sizeof(buf) - pos, "%s0x%08X:%u(%.1f%%)",
                            (i == begin) ? "" : " ", top[i].key, top[i].count, pct);
    }
    if (wrote > 0) {
      const size_t avail = sizeof(buf) - 1u - pos;
      pos += (size_t(wrote) < avail) ? size_t(wrote) : avail;
    }
  }
  if (pos > 0u) {
    REXLOG_INFO("{} {}", tag, buf);
  }
}

inline void FlushWindow() {
  if (!g_enabled_flag.load(std::memory_order_relaxed)) return;
  static WindowData s_snap{};
  mutexLock(&g_prof_mtx);
  s_snap = g_live;
  g_live.Clear();
  mutexUnlock(&g_prof_mtx);
  if (s_snap.ticks == 0u) return;

  REXLOG_INFO("[prof-meta] win: ticks={} gcr_busy={} game_tid={} game_n={} game_chg={} other_n={} ovf={}/{}/{}",
              s_snap.ticks, s_snap.gcr_busy, g_tid_game.load(std::memory_order_relaxed),
              s_snap.game_n, s_snap.game_chg, s_snap.other_n,
              s_snap.game_lr.overflow, s_snap.game_ctr.overflow, s_snap.other_lr.overflow);

  if (s_snap.thread_count > 0u) {
    std::sort(s_snap.threads, s_snap.threads + s_snap.thread_count,
              [](const ThreadActivity& a, const ThreadActivity& b) {
                if (a.changes != b.changes) return a.changes > b.changes;
                return a.samples > b.samples;
              });
    char tbuf[512];
    size_t pos = 0u;
    const uint32_t show = std::min<uint32_t>(s_snap.thread_count, 8u);
    for (uint32_t i = 0; i < show && pos + 64u < sizeof(tbuf); ++i) {
      const auto& t = s_snap.threads[i];
      const int wrote = std::snprintf(
          tbuf + pos, sizeof(tbuf) - pos, "%s%u(0x%08X):n=%u/c=%u/lr=0x%08X",
          (i == 0u) ? "" : " ", t.tid, t.start, t.samples, t.changes, t.last_lr);
      if (wrote > 0) {
        const size_t avail = sizeof(tbuf) - 1u - pos;
        pos += (size_t(wrote) < avail) ? size_t(wrote) : avail;
      }
    }
    if (pos > 0u) {
      REXLOG_INFO("[prof-thr] {}", tbuf);
    }
  }

  ProfSlot game_top[16]{};
  const size_t game_cnt = s_snap.game_lr.ExtractTop(game_top);
  LogTopSlots("[prof-game-1]", game_top, 0u, game_cnt, s_snap.game_n, true);
  LogTopSlots("[prof-game-2]", game_top, 8u, game_cnt, s_snap.game_n, true);

  ProfSlot ctr_top[8]{};
  const size_t ctr_cnt = s_snap.game_ctr.ExtractTop(ctr_top);
  LogTopSlots("[prof-game-ctr]", ctr_top, 0u, ctr_cnt, s_snap.game_n, false);

  ProfSlot other_top[16]{};
  const size_t other_cnt = s_snap.other_lr.ExtractTop(other_top);
  LogTopSlots("[prof-other-1]", other_top, 0u, other_cnt, s_snap.other_n, true);
  LogTopSlots("[prof-other-2]", other_top, 8u, other_cnt, s_snap.other_n, true);

  ProfSlot other_act_top[8]{};
  const size_t other_act_cnt = s_snap.other_act_lr.ExtractTop(other_act_top);
  LogTopSlots("[prof-other-act]", other_act_top, 0u, other_act_cnt, s_snap.other_act_n, true);
}

}  // namespace jc2::profiler
#endif

#pragma once

#include <rex/chrono/clock.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

#if defined(__SWITCH__)
#include <switch.h>

namespace jc2::fast_sync {

inline constexpr uint32_t kMaxSlots = 4096u;
inline constexpr uint32_t kHandleTag = 0xE8000000u;
inline constexpr uint32_t kHandleTagMask = 0xFC000003u;

inline constexpr uint32_t kStatusSuccess = 0x00000000u;
inline constexpr uint32_t kStatusTimeout = 258u;
inline constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
inline constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
inline constexpr uint32_t kStatusSemaphoreLimitExceeded = 0xC0000047u;

enum class SyncKind : uint8_t {
  kFree = 0,
  kSem = 1,
  kManualEvent = 2,
  kAutoEvent = 3,
};

struct alignas(64) FastSyncSlot {
  Mutex mtx = 0;
  CondVar cv = 0;
  uint32_t gen = 1;
  int32_t count = 0;
  int32_t max_count = 0;
  uint32_t waiters = 0;
  std::atomic<uint32_t> multi_refs{0};
  SyncKind kind = SyncKind::kFree;
};

inline FastSyncSlot g_slots[kMaxSlots]{};
inline Mutex g_alloc_mtx = 0;
inline uint16_t g_free_stack[kMaxSlots]{};
inline uint32_t g_free_top = 0;
inline uint16_t g_reclaim_stack[kMaxSlots]{};
inline uint32_t g_reclaim_top = 0;
inline uint32_t g_next_fresh = 0;

inline Mutex g_multi_mtx = 0;
inline CondVar g_multi_cv = 0;
inline uint64_t g_multi_seq = 0;

inline std::atomic<uint64_t> g_fast_hit{0};
inline std::atomic<uint64_t> g_fast_fallback{0};

inline bool IsFastHandle(uint32_t h) noexcept {
  return (h & kHandleTagMask) == kHandleTag;
}

inline uint32_t SlotIndex(uint32_t h) noexcept {
  return (h >> 2) & 0xFFFu;
}

inline uint32_t HandleGen(uint32_t h) noexcept {
  return (h >> 14) & 0xFFFu;
}

inline uint32_t MakeHandle(uint32_t idx, uint32_t gen) noexcept {
  return kHandleTag | ((gen & 0xFFFu) << 14) | ((idx & 0xFFFu) << 2);
}

inline void NotifyMultiWaiters(const FastSyncSlot& s) noexcept {
  if (s.multi_refs.load(std::memory_order_seq_cst) > 0u) {
    mutexLock(&g_multi_mtx);
    ++g_multi_seq;
    condvarWakeAll(&g_multi_cv);
    mutexUnlock(&g_multi_mtx);
  }
}

struct MultiRefGuard {
  const uint32_t* handles;
  uint32_t count;
  MultiRefGuard(const uint32_t* h, uint32_t n) noexcept : handles(h), count(n) {
    for (uint32_t i = 0u; i < count; ++i) {
      g_slots[SlotIndex(handles[i])].multi_refs.fetch_add(1u, std::memory_order_seq_cst);
    }
  }
  ~MultiRefGuard() {
    for (uint32_t i = 0u; i < count; ++i) {
      g_slots[SlotIndex(handles[i])].multi_refs.fetch_sub(1u, std::memory_order_relaxed);
    }
  }
};

inline uint32_t AllocSlot(SyncKind kind, int32_t count, int32_t max_count) noexcept {
  mutexLock(&g_alloc_mtx);
  if (g_free_top == 0u && g_reclaim_top > 0u) {
    uint32_t keep = 0u;
    for (uint32_t i = 0u; i < g_reclaim_top; ++i) {
      const uint16_t r_idx = g_reclaim_stack[i];
      FastSyncSlot& rs = g_slots[r_idx];
      mutexLock(&rs.mtx);
      const bool idle = (rs.waiters == 0u) && (rs.multi_refs.load(std::memory_order_seq_cst) == 0u);
      mutexUnlock(&rs.mtx);
      if (idle) {
        g_free_stack[g_free_top++] = r_idx;
      } else {
        g_reclaim_stack[keep++] = r_idx;
      }
    }
    g_reclaim_top = keep;
  }
  uint32_t idx = kMaxSlots;
  if (g_free_top > 0u) {
    idx = g_free_stack[--g_free_top];
  } else if (g_next_fresh < kMaxSlots) {
    idx = g_next_fresh++;
  }
  if (idx >= kMaxSlots) {
    mutexUnlock(&g_alloc_mtx);
    return 0u;
  }
  FastSyncSlot& s = g_slots[idx];
  mutexLock(&s.mtx);
  s.kind = kind;
  s.count = count;
  s.max_count = max_count;
  s.waiters = 0u;
  const uint32_t gen = s.gen;
  mutexUnlock(&s.mtx);
  mutexUnlock(&g_alloc_mtx);
  return MakeHandle(idx, gen);
}

inline bool CloseSlot(uint32_t h) noexcept {
  if (!IsFastHandle(h)) return false;
  const uint32_t idx = SlotIndex(h);
  const uint32_t gen = HandleGen(h);
  FastSyncSlot& s = g_slots[idx];
  mutexLock(&g_alloc_mtx);
  mutexLock(&s.mtx);
  if (s.kind == SyncKind::kFree || (s.gen & 0xFFFu) != gen) {
    mutexUnlock(&s.mtx);
    mutexUnlock(&g_alloc_mtx);
    return false;
  }
  s.kind = SyncKind::kFree;
  s.gen = (s.gen + 1u) & 0xFFFu;
  if (s.gen == 0u) s.gen = 1u;
  s.count = 0;
  if (s.waiters > 0u) {
    condvarWakeAll(&s.cv);
  }
  const bool busy = (s.waiters > 0u) || (s.multi_refs.load(std::memory_order_seq_cst) > 0u);
  mutexUnlock(&s.mtx);
  if (busy) {
    g_reclaim_stack[g_reclaim_top++] = static_cast<uint16_t>(idx);
  } else {
    g_free_stack[g_free_top++] = static_cast<uint16_t>(idx);
  }
  mutexUnlock(&g_alloc_mtx);
  NotifyMultiWaiters(s);
  return true;
}

inline bool TryAcquireLocked(FastSyncSlot& s) noexcept {
  switch (s.kind) {
    case SyncKind::kSem:
      if (s.count > 0) {
        --s.count;
        return true;
      }
      return false;
    case SyncKind::kAutoEvent:
      if (s.count > 0) {
        s.count = 0;
        return true;
      }
      return false;
    case SyncKind::kManualEvent:
      return s.count > 0;
    default:
      return false;
  }
}

inline bool IsSignaledLocked(const FastSyncSlot& s) noexcept {
  return s.kind != SyncKind::kFree && s.count > 0;
}

inline bool ReadTimeoutNs(uint8_t* base, uint32_t timeout_ptr, bool& has_timeout,
                          uint64_t& rel_ns) noexcept {
  if (timeout_ptr == 0u) {
    has_timeout = false;
    rel_ns = UINT64_MAX;
    return true;
  }
  has_timeout = true;
  uint64_t be_val = 0;
  std::memcpy(&be_val, base + timeout_ptr, sizeof(be_val));
  const int64_t raw = static_cast<int64_t>(__builtin_bswap64(be_val));
  if (raw == 0) {
    rel_ns = 0ull;
  } else if (raw < 0) {
    rel_ns = static_cast<uint64_t>(-raw) * 100ull;
  } else {
    const uint64_t now_ft = rex::chrono::Clock::QueryHostSystemTime();
    rel_ns = (static_cast<uint64_t>(raw) > now_ft)
                 ? (static_cast<uint64_t>(raw) - now_ft) * 100ull
                 : 0ull;
  }
  return true;
}

inline uint64_t NsToSysTicks(uint64_t ns) noexcept {
  return static_cast<uint64_t>((static_cast<unsigned __int128>(ns) * 12u + 624u) / 625u);
}

inline uint64_t SysTicksToNs(uint64_t ticks) noexcept {
  return static_cast<uint64_t>((static_cast<unsigned __int128>(ticks) * 625u) / 12u);
}

inline uint32_t CreateEventFast(uint8_t* base, uint32_t handle_ptr, uint32_t event_type,
                                uint32_t initial_state) noexcept {
  const SyncKind kind = (event_type == 0u) ? SyncKind::kManualEvent : SyncKind::kAutoEvent;
  const uint32_t h = AllocSlot(kind, initial_state ? 1 : 0, 1);
  if (h == 0u) return 0u;
  if (handle_ptr != 0u) {
    const uint32_t be_h = __builtin_bswap32(h);
    std::memcpy(base + handle_ptr, &be_h, sizeof(be_h));
  }
  return h;
}

inline uint32_t CreateSemaphoreFast(uint8_t* base, uint32_t handle_ptr, int32_t count,
                                    int32_t limit, uint32_t& out_status) noexcept {
  if (limit <= 0 || count < 0 || count > limit) {
    out_status = kStatusInvalidParameter;
    return 0u;
  }
  const uint32_t h = AllocSlot(SyncKind::kSem, count, limit);
  if (h == 0u) return 0u;
  if (handle_ptr != 0u) {
    const uint32_t be_h = __builtin_bswap32(h);
    std::memcpy(base + handle_ptr, &be_h, sizeof(be_h));
  }
  out_status = kStatusSuccess;
  return h;
}

inline uint32_t SetEventFast(uint8_t* base, uint32_t h, uint32_t prev_state_ptr) noexcept {
  const uint32_t idx = SlotIndex(h);
  const uint32_t gen = HandleGen(h);
  FastSyncSlot& s = g_slots[idx];
  mutexLock(&s.mtx);
  if ((s.kind != SyncKind::kManualEvent && s.kind != SyncKind::kAutoEvent) ||
      (s.gen & 0xFFFu) != gen) {
    mutexUnlock(&s.mtx);
    return kStatusInvalidHandle;
  }
  const int32_t prev = s.count;
  s.count = 1;
  if (s.waiters > 0u) {
    if (s.kind == SyncKind::kAutoEvent) {
      condvarWakeOne(&s.cv);
    } else {
      condvarWakeAll(&s.cv);
    }
  }
  mutexUnlock(&s.mtx);
  if (prev_state_ptr != 0u) {
    const uint32_t be_prev = __builtin_bswap32(static_cast<uint32_t>(prev));
    std::memcpy(base + prev_state_ptr, &be_prev, sizeof(be_prev));
  }
  NotifyMultiWaiters(s);
  return kStatusSuccess;
}

inline uint32_t ClearEventFast(uint32_t h) noexcept {
  const uint32_t idx = SlotIndex(h);
  const uint32_t gen = HandleGen(h);
  FastSyncSlot& s = g_slots[idx];
  mutexLock(&s.mtx);
  if ((s.kind != SyncKind::kManualEvent && s.kind != SyncKind::kAutoEvent) ||
      (s.gen & 0xFFFu) != gen) {
    mutexUnlock(&s.mtx);
    return kStatusInvalidHandle;
  }
  s.count = 0;
  mutexUnlock(&s.mtx);
  return kStatusSuccess;
}

inline uint32_t ReleaseSemaphoreFast(uint8_t* base, uint32_t h, int32_t rel_count,
                                     uint32_t prev_count_ptr) noexcept {
  const uint32_t idx = SlotIndex(h);
  const uint32_t gen = HandleGen(h);
  FastSyncSlot& s = g_slots[idx];
  mutexLock(&s.mtx);
  if (s.kind != SyncKind::kSem || (s.gen & 0xFFFu) != gen) {
    mutexUnlock(&s.mtx);
    return kStatusInvalidHandle;
  }
  if (rel_count < 1 ||
      static_cast<int64_t>(s.count) + static_cast<int64_t>(rel_count) >
          static_cast<int64_t>(s.max_count)) {
    mutexUnlock(&s.mtx);
    return kStatusSemaphoreLimitExceeded;
  }
  const int32_t prev = s.count;
  s.count += rel_count;
  if (s.waiters > 0u) {
    if (rel_count == 1 && s.waiters == 1u) {
      condvarWakeOne(&s.cv);
    } else {
      condvarWakeAll(&s.cv);
    }
  }
  mutexUnlock(&s.mtx);
  if (prev_count_ptr != 0u) {
    const uint32_t be_prev = __builtin_bswap32(static_cast<uint32_t>(prev));
    std::memcpy(base + prev_count_ptr, &be_prev, sizeof(be_prev));
  }
  NotifyMultiWaiters(s);
  return kStatusSuccess;
}

inline uint32_t WaitSingleTimeoutFast(uint32_t h, bool has_timeout, uint64_t rel_ns) noexcept {
  const uint32_t idx = SlotIndex(h);
  const uint32_t gen = HandleGen(h);

  FastSyncSlot& s = g_slots[idx];
  mutexLock(&s.mtx);
  if (s.kind == SyncKind::kFree || (s.gen & 0xFFFu) != gen) {
    mutexUnlock(&s.mtx);
    return kStatusInvalidHandle;
  }
  if (TryAcquireLocked(s)) {
    mutexUnlock(&s.mtx);
    return kStatusSuccess;
  }
  if (has_timeout && rel_ns == 0ull) {
    mutexUnlock(&s.mtx);
    return kStatusTimeout;
  }

  const uint64_t deadline = has_timeout ? (armGetSystemTick() + NsToSysTicks(rel_ns)) : UINT64_MAX;
  ++s.waiters;
  uint32_t status = kStatusSuccess;
  for (;;) {
    if (s.kind == SyncKind::kFree || (s.gen & 0xFFFu) != gen) {
      status = kStatusInvalidHandle;
      break;
    }
    if (TryAcquireLocked(s)) {
      status = kStatusSuccess;
      break;
    }
    if (has_timeout) {
      const uint64_t now = armGetSystemTick();
      if (now >= deadline) {
        status = kStatusTimeout;
        break;
      }
      const uint64_t rem_ns = std::max<uint64_t>(1ull, SysTicksToNs(deadline - now));
      condvarWaitTimeout(&s.cv, &s.mtx, rem_ns);
    } else {
      condvarWait(&s.cv, &s.mtx);
    }
  }
  --s.waiters;
  mutexUnlock(&s.mtx);
  return status;
}

inline void MsToTimeoutNs(uint32_t timeout_ms, bool& has_timeout, uint64_t& rel_ns) noexcept {
  if (timeout_ms == 0xFFFFFFFFu) {
    has_timeout = false;
    rel_ns = UINT64_MAX;
  } else {
    has_timeout = true;
    rel_ns = static_cast<uint64_t>(timeout_ms) * 1000000ull;
  }
}

inline uint32_t WaitSingleMsFast(uint32_t h, uint32_t timeout_ms) noexcept {
  bool has_timeout = false;
  uint64_t rel_ns = UINT64_MAX;
  MsToTimeoutNs(timeout_ms, has_timeout, rel_ns);
  return WaitSingleTimeoutFast(h, has_timeout, rel_ns);
}

inline uint32_t WaitSingleFast(uint8_t* base, uint32_t h, uint32_t timeout_ptr) noexcept {
  bool has_timeout = false;
  uint64_t rel_ns = UINT64_MAX;
  ReadTimeoutNs(base, timeout_ptr, has_timeout, rel_ns);
  return WaitSingleTimeoutFast(h, has_timeout, rel_ns);
}

inline uint32_t TryAcquireFastZero(uint32_t h) noexcept {
  const uint32_t idx = SlotIndex(h);
  const uint32_t gen = HandleGen(h);
  FastSyncSlot& s = g_slots[idx];
  mutexLock(&s.mtx);
  if (s.kind == SyncKind::kFree || (s.gen & 0xFFFu) != gen) {
    mutexUnlock(&s.mtx);
    return kStatusInvalidHandle;
  }
  const bool ok = TryAcquireLocked(s);
  mutexUnlock(&s.mtx);
  return ok ? kStatusSuccess : kStatusTimeout;
}

inline bool IsSignaledFast(uint32_t h) noexcept {
  const uint32_t idx = SlotIndex(h);
  const uint32_t gen = HandleGen(h);
  FastSyncSlot& s = g_slots[idx];
  mutexLock(&s.mtx);
  const bool ok = (s.kind != SyncKind::kFree && (s.gen & 0xFFFu) == gen && IsSignaledLocked(s));
  mutexUnlock(&s.mtx);
  return ok;
}

inline uint32_t WaitMultipleTimeoutFast(uint32_t count, const uint32_t* handles,
                                        uint32_t wait_type, bool has_timeout,
                                        uint64_t rel_ns) noexcept {
  if (wait_type != 0u) {
    // WaitAny: uncontended fast scan before registering multi-waiter.
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t h = handles[i];
      const uint32_t idx = SlotIndex(h);
      const uint32_t gen = HandleGen(h);
      FastSyncSlot& s = g_slots[idx];
      mutexLock(&s.mtx);
      if (s.kind == SyncKind::kFree || (s.gen & 0xFFFu) != gen) {
        mutexUnlock(&s.mtx);
        return kStatusInvalidParameter;
      }
      if (TryAcquireLocked(s)) {
        mutexUnlock(&s.mtx);
        return i;
      }
      mutexUnlock(&s.mtx);
    }
    if (has_timeout && rel_ns == 0ull) {
      return kStatusTimeout;
    }

    const uint64_t deadline = has_timeout ? (armGetSystemTick() + NsToSysTicks(rel_ns)) : UINT64_MAX;
    MultiRefGuard multi_guard(handles, count);
    uint32_t status = kStatusTimeout;
    for (;;) {
      mutexLock(&g_multi_mtx);
      const uint64_t seq0 = g_multi_seq;
      mutexUnlock(&g_multi_mtx);

      for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t h = handles[i];
        const uint32_t idx = SlotIndex(h);
        const uint32_t gen = HandleGen(h);
        FastSyncSlot& s = g_slots[idx];
        mutexLock(&s.mtx);
        if (s.kind == SyncKind::kFree || (s.gen & 0xFFFu) != gen) {
          mutexUnlock(&s.mtx);
          return kStatusInvalidParameter;
        }
        if (TryAcquireLocked(s)) {
          mutexUnlock(&s.mtx);
          return i;
        }
        mutexUnlock(&s.mtx);
      }

      if (has_timeout && armGetSystemTick() >= deadline) {
        status = kStatusTimeout;
        break;
      }

      mutexLock(&g_multi_mtx);
      if (g_multi_seq == seq0) {
        if (has_timeout) {
          const uint64_t now = armGetSystemTick();
          if (now < deadline) {
            const uint64_t rem_ns = std::max<uint64_t>(1ull, SysTicksToNs(deadline - now));
            condvarWaitTimeout(&g_multi_cv, &g_multi_mtx, rem_ns);
          }
        } else {
          condvarWait(&g_multi_cv, &g_multi_mtx);
        }
      }
      mutexUnlock(&g_multi_mtx);
    }
    return status;
  }

  // WaitAll: sort unique slot indices for deadlock-free lock acquisition.
  struct EntryRef {
    uint32_t idx;
    uint32_t gen;
  };
  EntryRef sorted[64]{};
  uint32_t uniq = 0u;
  for (uint32_t i = 0u; i < count; ++i) {
    const uint32_t idx = SlotIndex(handles[i]);
    const uint32_t gen = HandleGen(handles[i]);
    bool dup = false;
    for (uint32_t j = 0u; j < uniq; ++j) {
      if (sorted[j].idx == idx) {
        if (sorted[j].gen != gen) {
          return kStatusInvalidParameter;
        }
        dup = true;
        break;
      }
    }
    if (!dup) {
      sorted[uniq++] = {idx, gen};
    }
  }
  std::sort(sorted, sorted + uniq, [](const EntryRef& a, const EntryRef& b) { return a.idx < b.idx; });

  auto try_all = [&]() -> int {
    for (uint32_t i = 0u; i < uniq; ++i) {
      mutexLock(&g_slots[sorted[i].idx].mtx);
    }
    bool valid = true;
    bool ready = true;
    for (uint32_t i = 0u; i < uniq; ++i) {
      const FastSyncSlot& s = g_slots[sorted[i].idx];
      if (s.kind == SyncKind::kFree || (s.gen & 0xFFFu) != sorted[i].gen) {
        valid = false;
        break;
      }
      if (!IsSignaledLocked(s)) {
        ready = false;
      }
    }
    if (valid && ready) {
      for (uint32_t i = 0u; i < uniq; ++i) {
        TryAcquireLocked(g_slots[sorted[i].idx]);
      }
    }
    for (uint32_t i = uniq; i > 0u; --i) {
      mutexUnlock(&g_slots[sorted[i - 1u].idx].mtx);
    }
    if (!valid) return -1;
    return ready ? 1 : 0;
  };

  const int first_try = try_all();
  if (first_try < 0) return kStatusInvalidParameter;
  if (first_try > 0) return kStatusSuccess;
  if (has_timeout && rel_ns == 0ull) return kStatusTimeout;

  const uint64_t deadline = has_timeout ? (armGetSystemTick() + NsToSysTicks(rel_ns)) : UINT64_MAX;
  MultiRefGuard multi_guard(handles, count);
  uint32_t status = kStatusTimeout;
  for (;;) {
    mutexLock(&g_multi_mtx);
    const uint64_t seq0 = g_multi_seq;
    mutexUnlock(&g_multi_mtx);

    const int res = try_all();
    if (res < 0) {
      return kStatusInvalidParameter;
    }
    if (res > 0) {
      return kStatusSuccess;
    }
    if (has_timeout && armGetSystemTick() >= deadline) {
      status = kStatusTimeout;
      break;
    }

    mutexLock(&g_multi_mtx);
    if (g_multi_seq == seq0) {
      if (has_timeout) {
        const uint64_t now = armGetSystemTick();
        if (now < deadline) {
          const uint64_t rem_ns = std::max<uint64_t>(1ull, SysTicksToNs(deadline - now));
          condvarWaitTimeout(&g_multi_cv, &g_multi_mtx, rem_ns);
        }
      } else {
        condvarWait(&g_multi_cv, &g_multi_mtx);
      }
    }
    mutexUnlock(&g_multi_mtx);
  }
  return status;
}

inline uint32_t WaitMultipleAllFast(uint8_t* base, uint32_t count, const uint32_t* handles,
                                    uint32_t wait_type, uint32_t timeout_ptr) noexcept {
  bool has_timeout = false;
  uint64_t rel_ns = UINT64_MAX;
  ReadTimeoutNs(base, timeout_ptr, has_timeout, rel_ns);
  return WaitMultipleTimeoutFast(count, handles, wait_type, has_timeout, rel_ns);
}

inline uint32_t WaitMultipleMsFast(uint32_t count, const uint32_t* handles,
                                   uint32_t wait_all, uint32_t timeout_ms) noexcept {
  bool has_timeout = false;
  uint64_t rel_ns = UINT64_MAX;
  MsToTimeoutNs(timeout_ms, has_timeout, rel_ns);
  return WaitMultipleTimeoutFast(count, handles, (wait_all != 0u) ? 0u : 1u, has_timeout, rel_ns);
}

}  // namespace jc2::fast_sync

#endif

// fast_hooks.cpp - Native ARM64/NEON HLE overrides for hot Xbox 360 CRT, D3D9 & NT Sync
#include "perf_breakdown.h"
#include "fast_sync.h"
#include "jc2_lsfg.h"

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xobject.h>
#include <rex/system/xthread.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

namespace timeshift::telemetry {
extern bool g_perf_telemetry_on;
}  // namespace timeshift::telemetry

namespace renut::gpu {
void RefreshJc2ShadowMode();
int Jc2ShadowMode();
bool Jc2ShadowOffPrimed();
bool Jc2SkipReflectionsOn();
}  // namespace renut::gpu

namespace {
struct FastHookBatch {
  uint32_t batch = 0;
  uint32_t memcpy_cnt = 0;
  uint64_t memcpy_bytes = 0;
  uint32_t memset_cnt = 0;
  uint64_t memset_bytes = 0;
  uint32_t vscf_cnt = 0;
  uint32_t pscf_cnt = 0;
};
thread_local FastHookBatch t_fh_batch{};

inline void BumpFastHookBatch() noexcept {
  if (++t_fh_batch.batch >= 256u) {
    using namespace timeshift::telemetry;
    if (t_fh_batch.memcpy_cnt) {
      g_prof_hk_memcpy.fetch_add(t_fh_batch.memcpy_cnt, std::memory_order_relaxed);
      g_prof_hk_memcpy_bytes.fetch_add(t_fh_batch.memcpy_bytes, std::memory_order_relaxed);
    }
    if (t_fh_batch.memset_cnt) {
      g_prof_hk_memset.fetch_add(t_fh_batch.memset_cnt, std::memory_order_relaxed);
      g_prof_hk_memset_bytes.fetch_add(t_fh_batch.memset_bytes, std::memory_order_relaxed);
    }
    if (t_fh_batch.vscf_cnt) {
      g_prof_hk_vscf.fetch_add(t_fh_batch.vscf_cnt, std::memory_order_relaxed);
    }
    if (t_fh_batch.pscf_cnt) {
      g_prof_hk_pscf.fetch_add(t_fh_batch.pscf_cnt, std::memory_order_relaxed);
    }
    t_fh_batch = FastHookBatch{};
  }
}
}  // namespace

// Xbox 360 CRT memcpy (1,759 call sites in default.xex)
// r3 = dst, r4 = src, r5 = size -> returns r3 (dst)
REX_EXTERN(sub_82998650) {
  const uint32_t dst = ctx.r3.u32;
  const uint32_t src = ctx.r4.u32;
  const uint32_t size = ctx.r5.u32;
  if (size > 0u) {
    uint8_t* d = base + dst;
    const uint8_t* s = base + src;
#if defined(__aarch64__)
    if (size <= 64u) {
      if (size < 16u) {
        if (size >= 8u) {
          uint64_t lo, hi;
          std::memcpy(&lo, s, 8);
          std::memcpy(&hi, s + size - 8u, 8);
          std::memcpy(d, &lo, 8);
          std::memcpy(d + size - 8u, &hi, 8);
        } else if (size >= 4u) {
          uint32_t lo, hi;
          std::memcpy(&lo, s, 4);
          std::memcpy(&hi, s + size - 4u, 4);
          std::memcpy(d, &lo, 4);
          std::memcpy(d + size - 4u, &hi, 4);
        } else {
          const uint8_t b0 = s[0];
          const uint8_t bm = s[size >> 1];
          const uint8_t b1 = s[size - 1u];
          d[0] = b0;
          d[size >> 1] = bm;
          d[size - 1u] = b1;
        }
      } else {
        uint8x16_t v0 = vld1q_u8(s);
        uint8x16_t v1 = size > 32u ? vld1q_u8(s + 16) : v0;
        uint8x16_t v2 = size > 48u ? vld1q_u8(s + 32) : v0;
        uint8x16_t vlast = vld1q_u8(s + size - 16u);
        vst1q_u8(d, v0);
        if (size > 32u) vst1q_u8(d + 16, v1);
        if (size > 48u) vst1q_u8(d + 32, v2);
        vst1q_u8(d + size - 16u, vlast);
      }
    } else {
      const uintptr_t dist =
          (d >= s) ? static_cast<uintptr_t>(d - s) : static_cast<uintptr_t>(s - d);
      if (dist >= size) {
        std::memcpy(d, s, size);
      } else {
        std::memmove(d, s, size);
      }
    }
#else
    std::memmove(d, s, size);
#endif
  }
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_fh_batch.memcpy_cnt;
    t_fh_batch.memcpy_bytes += size;
    BumpFastHookBatch();
  }
}

// Xbox 360 CRT memset (914 call sites in default.xex)
// r3 = dst, r4 = val (byte), r5 = size -> returns r3 (dst)
REX_EXTERN(sub_82997CF0) {
  const uint32_t dst = ctx.r3.u32;
  const int val = static_cast<int>(ctx.r4.u32 & 0xFFu);
  const uint32_t size = ctx.r5.u32;
  if (size > 0u) {
    uint8_t* p = base + dst;
#if defined(__aarch64__)
    if (val == 0 && size >= 256u) {
      static const bool has_dc_zva64 = []() {
        uint64_t dczid = 0;
        asm volatile("mrs %0, dczid_el0" : "=r"(dczid));
        return (dczid & 0x10u) == 0u && (dczid & 0xFu) == 4u;
      }();
      if (has_dc_zva64) {
        uint32_t rem = size;
        const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        const uintptr_t aligned = (addr + 63u) & ~uintptr_t(63u);
        const uint32_t head = static_cast<uint32_t>(aligned - addr);
        if (head) {
          std::memset(p, 0, head);
          p += head;
          rem -= head;
        }
        while (rem >= 64u) {
          asm volatile("dc zva, %0" : : "r"(p) : "memory");
          p += 64u;
          rem -= 64u;
        }
        if (rem) {
          std::memset(p, 0, rem);
        }
      } else {
        std::memset(p, 0, size);
      }
    } else {
      std::memset(p, val, size);
    }
#else
    std::memset(p, val, size);
#endif
  }
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_fh_batch.memset_cnt;
    t_fh_batch.memset_bytes += size;
    BumpFastHookBatch();
  }
}

// D3DDevice_SetVertexShaderConstantF (XDK 2.0.9328)
// r3 = device, r4 = start_reg, r5 = src, r6 = vec4_count, r7 = dirty_mask (64-bit)
REX_EXTERN(sub_821C4780) {
  const uint32_t dev = ctx.r3.u32;
  const uint32_t start = ctx.r4.u32;
  const uint32_t src = ctx.r5.u32;
  const uint32_t count = ctx.r6.u32;
  const uint64_t dirty = ctx.r7.u64;
  if (count > 0) {
    const uint32_t dst = dev + ((start + 120u) << 4);
    std::memcpy(base + dst, base + src, static_cast<size_t>(count) << 4);
  }
  uint64_t pending_be = 0;
  std::memcpy(&pending_be, base + dev, sizeof(pending_be));
  pending_be |= __builtin_bswap64(dirty);
  std::memcpy(base + dev, &pending_be, sizeof(pending_be));
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_fh_batch.vscf_cnt;
    BumpFastHookBatch();
  }
}

// D3DDevice_SetPixelShaderConstantF (XDK 2.0.9328)
// r3 = device, r4 = start_reg, r5 = src, r6 = vec4_count, r7 = dirty_mask (64-bit)
REX_EXTERN(sub_821C4858) {
  const uint32_t dev = ctx.r3.u32;
  const uint32_t start = ctx.r4.u32;
  const uint32_t src = ctx.r5.u32;
  const uint32_t count = ctx.r6.u32;
  const uint64_t dirty = ctx.r7.u64;
  if (count > 0) {
    const uint32_t dst = dev + ((start + 376u) << 4);
    std::memcpy(base + dst, base + src, static_cast<size_t>(count) << 4);
  }
  uint64_t pending_be = 0;
  std::memcpy(&pending_be, base + dev + 8, sizeof(pending_be));
  pending_be |= __builtin_bswap64(dirty);
  std::memcpy(base + dev + 8, &pending_be, sizeof(pending_be));
  if (timeshift::telemetry::g_perf_telemetry_on) {
    ++t_fh_batch.pscf_cnt;
    BumpFastHookBatch();
  }
}

REX_EXTERN(__imp__sub_82C73140);  // ReleaseSemaphore
REX_EXTERN(__imp__sub_82C73178);  // WaitForMultipleObjectsEx
REX_EXTERN(__imp__sub_821B7BD0);  // WaitForSingleObjectEx
REX_EXTERN(__imp__sub_82C71BE0);  // QueryPerformanceCounter (mftb)
REX_EXTERN(__imp__XamInputGetState);

REXCVAR_DECLARE(bool, renut_fps_overlay);
REXCVAR_DECLARE(std::string, renut_fps_cap);
REXCVAR_DECLARE(std::string, renut_resolution);
REXCVAR_DECLARE(std::string, renut_fsr);
REXCVAR_DECLARE(bool, renut_fxaa);
REXCVAR_DECLARE(bool, renut_skip_shadows);
REXCVAR_DECLARE(std::string, jc2_shadow_mode);
REXCVAR_DECLARE(bool, jc2_skip_reflections);
REXCVAR_DECLARE(bool, jc2_skip_postfx);
REXCVAR_DECLARE(bool, jc2_fast_shadow_off);
REXCVAR_DECLARE(bool, jc2_low_perf_mode);
REXCVAR_DECLARE(int32_t, jc2_output_gamma_pct);
REXCVAR_DECLARE(std::string, renut_anisotropic_filtering);
REXCVAR_DECLARE(bool, renut_deko3d_zcull);
REXCVAR_DECLARE(bool, renut_deko3d_depth_compression);

// XInputSetState(user_index, X_INPUT_VIBRATION*)
REX_EXTERN(sub_82C73268) {
  const uint32_t user = ctx.r3.u32;
  const uint32_t vib = ctx.r4.u32;
  if (vib == 0u) {
    ctx.r3.u64 = 87u;  // ERROR_BAD_ARGUMENTS
    return;
  }
  ctx.r3.u64 = (user == 0u || (user & 0xFFu) == 0xFFu) ? 0u : 1167u;
}

// XInputGetState(user_index, X_INPUT_STATE*)
// Caches port 0 state for 2ms (38,400 ticks at 19.2MHz) to avoid InputSystem::RefreshDevices() churn.
REX_EXTERN(sub_82C73258) {
  const uint32_t user = ctx.r3.u32;
  const uint32_t out_ptr = ctx.r4.u32;
  if (user != 0u && (user & 0xFFu) != 0xFFu) {
    ctx.r3.u64 = 1167u;  // ERROR_DEVICE_NOT_CONNECTED
    return;
  }
  if (out_ptr == 0u) {
    ctx.r3.u64 = 0u;
    ctx.r4.u64 = 1u;
    ctx.r5.u64 = 0u;
    __imp__XamInputGetState(ctx, base);
    return;
  }
#if defined(__SWITCH__)
  static Mutex s_pad_mtx = 0;
  static uint8_t s_cached_state[16]{};
  static uint32_t s_cached_rc = 0u;
  static uint64_t s_cached_tick = 0ull;
  mutexLock(&s_pad_mtx);
  const uint64_t now = armGetSystemTick();
  if (s_cached_tick == 0ull || (now - s_cached_tick) >= 153600ull) {
    PPCContext call = ctx;
    call.r3.u64 = 0u;
    call.r4.u64 = 1u;
    call.r5.u64 = out_ptr;
    __imp__XamInputGetState(call, base);
    s_cached_rc = call.r3.u32;
    s_cached_tick = now;
    if (s_cached_rc == 0u) {
      uint8_t state[16]{};
      std::memcpy(state, base + out_ptr, sizeof(state));

      static uint16_t s_prev_buttons = 0;
      static uint64_t s_start_down_ms = 0;
      static bool s_start_hold_fired = false;
      static uint64_t s_start_tap_until_ms = 0;
      static uint16_t s_repeat_btn = 0;
      static uint64_t s_repeat_next_ms = 0;

      const uint64_t now_ms =
          static_cast<uint64_t>(timeshift::telemetry::TicksToMs(now));
      const uint16_t raw_buttons =
          __builtin_bswap16(*reinterpret_cast<const uint16_t*>(state + 4));
      uint16_t buttons = raw_buttons;

      constexpr uint16_t kBtnUp = 0x0001u;
      constexpr uint16_t kBtnDown = 0x0002u;
      constexpr uint16_t kBtnLeft = 0x0004u;
      constexpr uint16_t kBtnRight = 0x0008u;
      constexpr uint16_t kBtnStart = 0x0010u;
      constexpr uint16_t kBtnA = 0x1000u;
      constexpr uint16_t kBtnB = 0x2000u;

      const bool start_now = (buttons & kBtnStart) != 0;
      const bool start_prev = (s_prev_buttons & kBtnStart) != 0;

      if (start_now && !start_prev) {
        s_start_down_ms = now_ms;
        s_start_hold_fired = false;
      } else if (start_now && !s_start_hold_fired && (now_ms - s_start_down_ms) >= 450ull) {
        const bool next_open = !timeshift::telemetry::g_menu_open.load(std::memory_order_relaxed);
        timeshift::telemetry::g_menu_open.store(next_open, std::memory_order_relaxed);
        s_start_hold_fired = true;
        s_repeat_btn = 0;
      } else if (!start_now && start_prev && !s_start_hold_fired &&
                 !timeshift::telemetry::g_menu_open.load(std::memory_order_relaxed)) {
        s_start_tap_until_ms = now_ms + 80ull;
      }

      const bool menu_open = timeshift::telemetry::g_menu_open.load(std::memory_order_relaxed);
      if (menu_open) {
        auto step_dir = [&](uint16_t mask) -> bool {
          if ((buttons & mask) == 0) return false;
          if ((s_prev_buttons & mask) == 0) {
            s_repeat_btn = mask;
            s_repeat_next_ms = now_ms + 350ull;
            return true;
          }
          if (s_repeat_btn == mask && now_ms >= s_repeat_next_ms) {
            s_repeat_next_ms = now_ms + 120ull;
            return true;
          }
          return false;
        };

        int cur = timeshift::telemetry::g_menu_cursor.load(std::memory_order_relaxed);
        constexpr int kMenuRowCount = 11;
        if (cur >= kMenuRowCount) {
          cur = 0;
          timeshift::telemetry::g_menu_cursor.store(cur, std::memory_order_relaxed);
        }
        if (step_dir(kBtnUp)) {
          cur = (cur + kMenuRowCount - 1) % kMenuRowCount;
          timeshift::telemetry::g_menu_cursor.store(cur, std::memory_order_relaxed);
        } else if (step_dir(kBtnDown)) {
          cur = (cur + 1) % kMenuRowCount;
          timeshift::telemetry::g_menu_cursor.store(cur, std::memory_order_relaxed);
        }

        const int delta = step_dir(kBtnRight) ? 1 : (step_dir(kBtnLeft) ? -1 : 0);
        const bool press_a = (buttons & kBtnA) != 0 && (s_prev_buttons & kBtnA) == 0;
        const bool press_b = (buttons & kBtnB) != 0 && (s_prev_buttons & kBtnB) == 0;

        if (press_b) {
          timeshift::telemetry::g_menu_open.store(false, std::memory_order_relaxed);
        } else if (delta != 0 || press_a) {
          const int dir = (delta != 0) ? delta : 1;
          struct SavedPreset {
            bool valid = false;
            std::string res;
            bool fxaa = false;
            bool skip_shadows = false;
            std::string shadow_mode;
            bool skip_reflections = false;
            bool fast_shadow_off = true;
            std::string af;
          };
          static SavedPreset s_saved;
          switch (cur) {
            case 0: {
              const bool next_low = !REXCVAR_GET(jc2_low_perf_mode);
              if (next_low) {
                s_saved.valid = true;
                s_saved.res = REXCVAR_GET(renut_resolution);
                s_saved.fxaa = REXCVAR_GET(renut_fxaa);
                s_saved.skip_shadows = REXCVAR_GET(renut_skip_shadows);
                s_saved.shadow_mode = REXCVAR_GET(jc2_shadow_mode);
                s_saved.skip_reflections = REXCVAR_GET(jc2_skip_reflections);
                s_saved.fast_shadow_off = REXCVAR_GET(jc2_fast_shadow_off);
                s_saved.af = REXCVAR_GET(renut_anisotropic_filtering);
                // Default to 360p in Low Perf Mode; leave FSR user-controlled and post-FX always ON.
                REXCVAR_SET(renut_resolution, std::string("360p"));
                REXCVAR_SET(renut_fxaa, false);
                REXCVAR_SET(renut_skip_shadows, false);
                REXCVAR_SET(jc2_shadow_mode, std::string("Off"));
                REXCVAR_SET(jc2_skip_reflections, true);
                REXCVAR_SET(jc2_fast_shadow_off, true);
                REXCVAR_SET(renut_anisotropic_filtering, std::string("Game"));
              } else if (s_saved.valid) {
                REXCVAR_SET(renut_resolution, s_saved.res);
                REXCVAR_SET(renut_fxaa, s_saved.fxaa);
                REXCVAR_SET(renut_skip_shadows, s_saved.skip_shadows);
                REXCVAR_SET(jc2_shadow_mode, s_saved.shadow_mode);
                REXCVAR_SET(jc2_skip_reflections, s_saved.skip_reflections);
                REXCVAR_SET(jc2_fast_shadow_off, s_saved.fast_shadow_off);
                REXCVAR_SET(renut_anisotropic_filtering, s_saved.af);
              } else {
                REXCVAR_SET(renut_resolution, std::string("Auto"));
                REXCVAR_SET(renut_fxaa, false);
                REXCVAR_SET(renut_skip_shadows, false);
                REXCVAR_SET(jc2_shadow_mode, std::string("Full"));
                REXCVAR_SET(jc2_skip_reflections, false);
                REXCVAR_SET(jc2_fast_shadow_off, true);
                REXCVAR_SET(renut_anisotropic_filtering, std::string("4x"));
              }
              REXCVAR_SET(jc2_low_perf_mode, next_low);
              renut::gpu::RefreshJc2ShadowMode();
              break;
            }
            case 1:
              jc2::lsfg::Toggle();
              break;
            case 2: REXCVAR_SET(renut_fps_overlay, !REXCVAR_GET(renut_fps_overlay)); break;
            case 3: {
              static constexpr const char* kFpsCaps[] = {"30", "60", "Off"};
              const std::string cur_cap = REXCVAR_GET(renut_fps_cap);
              int idx = 0;
              for (int i = 0; i < 3; ++i) {
                if (cur_cap == kFpsCaps[i]) { idx = i; break; }
              }
              idx = (idx + dir + 3) % 3;
              REXCVAR_SET(renut_fps_cap, std::string(kFpsCaps[idx]));
              break;
            }
            case 4: {
              static constexpr const char* kResModes[] = {"Auto", "720p", "540p", "450p", "360p"};
              const std::string cur_res = REXCVAR_GET(renut_resolution);
              int idx = (cur_res == "480p") ? 2 : 0;
              for (int i = 0; i < 5; ++i) {
                if (cur_res == kResModes[i]) { idx = i; break; }
              }
              idx = (idx + dir + 5) % 5;
              REXCVAR_SET(renut_resolution, std::string(kResModes[idx]));
              break;
            }
            case 5: {
              static constexpr const char* kFsrModes[] = {"Off", "Low", "Med", "High", "EASU"};
              const std::string cur_fsr = REXCVAR_GET(renut_fsr);
              int idx = 2;
              for (int i = 0; i < 5; ++i) {
                if (cur_fsr == kFsrModes[i]) { idx = i; break; }
              }
              idx = (idx + dir + 5) % 5;
              REXCVAR_SET(renut_fsr, std::string(kFsrModes[idx]));
              break;
            }
            case 6: {
              static constexpr int32_t kGammas[] = {65, 72, 80, 90, 100};
              const int32_t cur_g = REXCVAR_GET(jc2_output_gamma_pct);
              int idx = 1;
              for (int i = 0; i < 5; ++i) {
                if (cur_g == kGammas[i]) { idx = i; break; }
              }
              idx = (idx + dir + 5) % 5;
              REXCVAR_SET(jc2_output_gamma_pct, kGammas[idx]);
              break;
            }
            case 7: REXCVAR_SET(renut_deko3d_zcull, !REXCVAR_GET(renut_deko3d_zcull)); break;
            case 8: REXCVAR_SET(renut_deko3d_depth_compression, !REXCVAR_GET(renut_deko3d_depth_compression)); break;
            case 9:
              rex::cvar::SaveConfig("sdmc:/switch/jc2/jc2.toml");
              timeshift::telemetry::g_menu_saved_until_ms.store(now_ms + 1500ull,
                                                               std::memory_order_relaxed);
              break;
            case 10:
              timeshift::telemetry::g_dump_frame_req.store(2u, std::memory_order_release);
              timeshift::telemetry::g_menu_dump_until_ms.store(now_ms + 1500ull,
                                                               std::memory_order_relaxed);
              break;
          }
        }
        std::memset(state + 4, 0, 12);
      } else {
        if (start_now && !s_start_hold_fired) {
          buttons &= static_cast<uint16_t>(~kBtnStart);
        } else if (now_ms < s_start_tap_until_ms) {
          buttons |= kBtnStart;
        }
        *reinterpret_cast<uint16_t*>(state + 4) = __builtin_bswap16(buttons);
      }

      s_prev_buttons = raw_buttons;
      std::memcpy(s_cached_state, state, sizeof(s_cached_state));
      std::memcpy(base + out_ptr, state, sizeof(state));
    }
    ctx.r3.u64 = s_cached_rc;
    mutexUnlock(&s_pad_mtx);
    return;
  }
  if (s_cached_rc == 0u) {
    std::memcpy(base + out_ptr, s_cached_state, sizeof(s_cached_state));
  }
  ctx.r3.u64 = s_cached_rc;
  mutexUnlock(&s_pad_mtx);
#else
  ctx.r3.u64 = 0u;
  ctx.r4.u64 = 1u;
  ctx.r5.u64 = out_ptr;
  __imp__XamInputGetState(ctx, base);
#endif
}

// Avalanche Engine guest spinlock acquire (r3 = uint32_t* lock_addr)
REX_EXTERN(sub_829AF250) {
  auto* p = reinterpret_cast<std::atomic<uint32_t>*>(base + ctx.r3.u32);
  const uint32_t one_be = __builtin_bswap32(1u);
  if (p->exchange(one_be, std::memory_order_acquire) == 0u) {
    return;
  }
  uint32_t spins = 0u;
  for (;;) {
    while (p->load(std::memory_order_relaxed) != 0u) {
      if (++spins < 32u) {
        __asm__ __volatile__("yield");
      } else {
#if defined(__SWITCH__)
        svcSleepThread(0);
#else
        std::this_thread::yield();
#endif
        spins = 0u;
      }
    }
    if (p->exchange(one_be, std::memory_order_acquire) == 0u) {
      return;
    }
  }
}

// Offline telemetry/leaderboard poll thread (sub_8233CFA0):
// When offline (sub_826E8BE8 -> 0), the guest state machine loops endlessly with zero sleep,
// burning 100% of one Switch Cortex-A57 core. Sleep 1s per iteration while active (base[0x82EEA600] != 0).
REX_EXTERN(sub_8233CFA0) {
  (void)ctx;
  while (base[0x82EEA600u] != 0u) {
#if defined(__SWITCH__)
    svcSleepThread(1000000000ULL);
#else
    std::this_thread::sleep_for(std::chrono::seconds(1));
#endif
  }
}

// Avalanche Engine RenderView::Render (sub_82897320):
// When Shadows = Off and clean 1.0 shadow export texture is primed, skip 1024x1024 depth-only
// shadow cascade passes on the guest CPU + worker pool before draw submission.
REX_EXTERN(__imp__sub_82897320);
REX_EXTERN(sub_82897320) {
  const uint32_t pass_obj = ctx.r3.u32;
  if (pass_obj >= 0x10000u && pass_obj < 0xDFFF0000u &&
      renut::gpu::Jc2ShadowMode() == 2 && renut::gpu::Jc2ShadowOffPrimed()) {
    auto read_be32 = [&](uint32_t addr) -> uint32_t {
      uint32_t v = 0u;
      std::memcpy(&v, base + addr, sizeof(v));
      return __builtin_bswap32(v);
    };
    const uint32_t pd = read_be32(pass_obj + 3300u);
    if (pd >= 0x10000u && pd < 0xDFFF0000u) {
      const uint32_t depth_wrap = read_be32(pd + 4u);
      const uint32_t rt0 = read_be32(pd + 8u);
      const uint32_t rt1 = read_be32(pd + 12u);
      const uint32_t rt2 = read_be32(pd + 16u);
      const uint32_t rt3 = read_be32(pd + 20u);
      if (depth_wrap >= 0x10000u && depth_wrap < 0xDFFF0000u && (rt0 | rt1 | rt2 | rt3) == 0u) {
        const uint32_t depth_surf = read_be32(depth_wrap + 4u);
        if (depth_surf >= 0x10000u && depth_surf < 0xDFFF0000u) {
          const uint32_t size_word = read_be32(depth_surf + 0x24u);
          const uint32_t fmt_word = read_be32(depth_surf + 0x28u);
          const uint32_t w = ((size_word >> 18) & 0x3FFFu) + 1u;
          const uint32_t h = ((size_word >> 3) & 0x7FFFu) + 1u;
          const uint32_t d3dfmt = fmt_word & 0x3Fu;
          if (w == 1024u && h == 1024u && (d3dfmt == 22u || d3dfmt == 23u)) {
            static uint32_t s_logged = 0;
            if (s_logged < 3u) {
              ++s_logged;
              REXLOG_INFO("[shadow-cpu-skip] skipping 1024x1024 shadow pass obj=0x{:08X} pd=0x{:08X} depth=0x{:08X}",
                          pass_obj, pd, depth_surf);
            }
            return;
          }
        }
      }
    }
    static uint32_t s_diag_miss = 0;
    if (s_diag_miss < 12u) {
      ++s_diag_miss;
      const uint32_t dw = pd >= 0x10000u && pd < 0xDFFF0000u ? read_be32(pd + 4u) : 0u;
      const uint32_t r0 = pd >= 0x10000u && pd < 0xDFFF0000u ? read_be32(pd + 8u) : 0u;
      REXLOG_INFO("[shadow-cpu-diag] obj=0x{:08X} pd=0x{:08X} dw=0x{:08X} r0=0x{:08X}",
                  pass_obj, pd, dw, r0);
    }
  }
  __imp__sub_82897320(ctx, base);
}

// Avalanche Engine Water/World Reflection View (sub_8284E748):
// Mirrors the game's built-in skip branch (loc_8284E808) when jc2_skip_reflections is enabled,
// skipping both the 320x256 reflection scene pass (60 draws) and its 9-mip downsample chain.
REX_EXTERN(__imp__sub_8284E748);
REX_EXTERN(sub_8284E748) {
  const uint32_t pass_obj = ctx.r3.u32;
  if (renut::gpu::Jc2SkipReflectionsOn() && pass_obj >= 0x10000u && pass_obj < 0xDFFF0000u) {
    uint32_t w = 0u;
    std::memcpy(&w, base + 0x8200116Cu, sizeof(w));
    std::memcpy(base + pass_obj + 6704u, &w, sizeof(w));
    static uint32_t s_logged = 0;
    if (s_logged < 3u) {
      ++s_logged;
      REXLOG_INFO("[refl-cpu-skip] skipped 320x256 reflection + 9-mip pass obj=0x{:08X}", pass_obj);
    }
    return;
  }
  __imp__sub_8284E748(ctx, base);
}

#if defined(__SWITCH__)
inline std::atomic<uint32_t> g_wk_prio_boosted{0};

inline void MaybeBoostWorkerPriority() {
  static thread_local bool t_checked = false;
  if (t_checked || timeshift::telemetry::t_is_game_thread) {
    return;
  }
  t_checked = true;
  if (!rex::system::XThread::IsInThread()) {
    return;
  }
  svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 0x7);
  s32 prio = 0;
  if (R_SUCCEEDED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE)) && prio == 0x3B) {
    if (R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, 0x26))) {
      g_wk_prio_boosted.fetch_add(1u, std::memory_order_relaxed);
    }
  }
}
#endif

// ReleaseSemaphore(handle, count, prev_count)
REX_EXTERN(sub_82C73140) {
  using namespace timeshift::telemetry;
  if (!g_perf_telemetry_on) {
#if defined(__SWITCH__)
    MaybeBoostWorkerPriority();
    if (jc2::fast_sync::IsFastHandle(ctx.r3.u32)) {
      const uint32_t status =
          jc2::fast_sync::ReleaseSemaphoreFast(base, ctx.r3.u32, ctx.r4.s32, ctx.r5.u32);
      if (status == jc2::fast_sync::kStatusSuccess) {
        ctx.r3.s64 = 1;
        return;
      }
    }
#endif
    __imp__sub_82C73140(ctx, base);
    return;
  }
  g_prof_relsem_cnt.fetch_add(1, std::memory_order_relaxed);
  if (t_is_game_thread) {
    const uint64_t t0 = NowTicks();
    __imp__sub_82C73140(ctx, base);
    g_prof_relsem_gt_ticks.fetch_add(NowTicks() - t0, std::memory_order_relaxed);
    g_prof_relsem_gt_cnt.fetch_add(1, std::memory_order_relaxed);
  } else {
    __imp__sub_82C73140(ctx, base);
  }
}

// WaitForMultipleObjectsEx(count, handles, wait_all, timeout_ms, alertable)
REX_EXTERN(sub_82C73178) {
  using namespace timeshift::telemetry;
  if (!g_perf_telemetry_on) {
#if defined(__SWITCH__)
    MaybeBoostWorkerPriority();
    const uint32_t count = ctx.r3.u32;
    const uint32_t handles_ptr = ctx.r4.u32;
    if (count > 0u && count <= 64u && handles_ptr != 0u) {
      uint32_t handles[64];
      bool all_fast = true;
      for (uint32_t i = 0u; i < count; ++i) {
        uint32_t be_h = 0u;
        std::memcpy(&be_h, base + handles_ptr + i * 4u, sizeof(be_h));
        const uint32_t h = __builtin_bswap32(be_h);
        handles[i] = h;
        if (!jc2::fast_sync::IsFastHandle(h)) {
          all_fast = false;
          break;
        }
      }
      if (all_fast) {
        const uint32_t status =
            jc2::fast_sync::WaitMultipleMsFast(count, handles, ctx.r5.u32, ctx.r6.u32);
        if (status < 0x80000000u) {
          ctx.r3.s64 = static_cast<int32_t>(status);
          return;
        }
      }
    }
#endif
    __imp__sub_82C73178(ctx, base);
    return;
  }
  const uint32_t count = ctx.r3.u32;
  const uint32_t wait_all = ctx.r5.u32;
  const uint32_t timeout_ms = ctx.r6.u32;
  g_prof_wfmo_cnt.fetch_add(1, std::memory_order_relaxed);
  g_prof_wfmo_n_sum.fetch_add(count, std::memory_order_relaxed);
  if (wait_all) g_prof_wfmo_all_cnt.fetch_add(1, std::memory_order_relaxed);
  if (timeout_ms == 0xFFFFFFFFu) g_prof_wfmo_inf_cnt.fetch_add(1, std::memory_order_relaxed);
  else if (timeout_ms == 0u) g_prof_wfmo_zero_cnt.fetch_add(1, std::memory_order_relaxed);
  if (t_is_game_thread) {
    const uint32_t caller_lr = static_cast<uint32_t>(ctx.lr);
    const uint64_t t0 = NowTicks();
    __imp__sub_82C73178(ctx, base);
    const uint64_t dt = NowTicks() - t0;
    g_prof_wfmo_gt_ticks.fetch_add(dt, std::memory_order_relaxed);
    g_prof_wfmo_gt_cnt.fetch_add(1, std::memory_order_relaxed);
    RecordGtWait(caller_lr, 0u, dt);
  } else {
    __imp__sub_82C73178(ctx, base);
  }
  if (ctx.r3.u32 == 258u) {
    g_prof_wfmo_tmo_cnt.fetch_add(1, std::memory_order_relaxed);
  }
}

// WaitForSingleObjectEx(handle, timeout_ms, alertable)
REX_EXTERN(sub_821B7BD0) {
  using namespace timeshift::telemetry;
  if (!g_perf_telemetry_on) {
#if defined(__SWITCH__)
    MaybeBoostWorkerPriority();
    if (jc2::fast_sync::IsFastHandle(ctx.r3.u32)) {
      const uint32_t status = jc2::fast_sync::WaitSingleMsFast(ctx.r3.u32, ctx.r4.u32);
      if (status < 0x80000000u) {
        ctx.r3.s64 = static_cast<int32_t>(status);
        return;
      }
    }
#endif
    __imp__sub_821B7BD0(ctx, base);
    return;
  }
  const uint32_t timeout_ms = ctx.r4.u32;
  g_prof_wfso_cnt.fetch_add(1, std::memory_order_relaxed);
  if (timeout_ms == 0xFFFFFFFFu) g_prof_wfso_inf_cnt.fetch_add(1, std::memory_order_relaxed);
  else if (timeout_ms == 0u) g_prof_wfso_zero_cnt.fetch_add(1, std::memory_order_relaxed);
  if (t_is_game_thread) {
    const uint32_t caller_lr = static_cast<uint32_t>(ctx.lr);
    const uint64_t t0 = NowTicks();
    __imp__sub_821B7BD0(ctx, base);
    const uint64_t dt = NowTicks() - t0;
    g_prof_wfso_gt_ticks.fetch_add(dt, std::memory_order_relaxed);
    g_prof_wfso_gt_cnt.fetch_add(1, std::memory_order_relaxed);
    RecordGtWait(caller_lr, 1u, dt);
  } else {
    __imp__sub_821B7BD0(ctx, base);
  }
  if (ctx.r3.u32 == 258u) {
    g_prof_wfso_tmo_cnt.fetch_add(1, std::memory_order_relaxed);
  }
}

// QueryPerformanceCounter(LARGE_INTEGER* out)
REX_EXTERN(sub_82C71BE0) {
  using namespace timeshift::telemetry;
  if (!g_perf_telemetry_on) {
#if defined(__SWITCH__)
    if (ctx.r3.u32 != 0u && REXCVAR_GET(clock_no_scaling)) {
      // armGetSystemTick() runs at armGetSystemTickFreq() (19.2 MHz on Switch),
      // NOT Clock::QueryHostTickFrequency() (1 GHz nanoseconds used by guest_tick_ratio()).
      static const uint64_t guest_freq = rex::chrono::Clock::guest_tick_frequency();
      static const uint64_t host_freq = armGetSystemTickFreq();
      const uint64_t guest_ticks = static_cast<uint64_t>(
          (static_cast<unsigned __int128>(armGetSystemTick()) * guest_freq) / host_freq);
      const uint64_t be_ticks = __builtin_bswap64(guest_ticks);
      std::memcpy(base + ctx.r3.u32, &be_ticks, sizeof(be_ticks));
      ctx.r3.s64 = 1;
      return;
    }
#endif
    __imp__sub_82C71BE0(ctx, base);
    return;
  }
  g_prof_qpc_cnt.fetch_add(1, std::memory_order_relaxed);
  if (t_is_game_thread) {
    const uint64_t t0 = NowTicks();
    __imp__sub_82C71BE0(ctx, base);
    g_prof_qpc_gt_ticks.fetch_add(NowTicks() - t0, std::memory_order_relaxed);
    g_prof_qpc_gt_cnt.fetch_add(1, std::memory_order_relaxed);
  } else {
    __imp__sub_82C71BE0(ctx, base);
  }
}

#if defined(__SWITCH__)
extern "C" {
void __real___imp__NtCreateEvent(PPCContext& ctx, uint8_t* base);
void __real___imp__NtSetEvent(PPCContext& ctx, uint8_t* base);
void __real___imp__NtClearEvent(PPCContext& ctx, uint8_t* base);
void __real___imp__NtCreateSemaphore(PPCContext& ctx, uint8_t* base);
void __real___imp__NtReleaseSemaphore(PPCContext& ctx, uint8_t* base);
void __real___imp__NtWaitForSingleObjectEx(PPCContext& ctx, uint8_t* base);
void __real___imp__NtWaitForMultipleObjectsEx(PPCContext& ctx, uint8_t* base);
void __real___imp__NtClose(PPCContext& ctx, uint8_t* base);
void __real___imp__XAudioSubmitRenderDriverFrame(PPCContext& ctx, uint8_t* base);
void __real___imp__XMAEnableContext(PPCContext& ctx, uint8_t* base);

void __wrap___imp__NtCreateEvent(PPCContext& ctx, uint8_t* base) {
  const uint32_t obj_attr = ctx.r4.u32;
  uint32_t name_ptr = 0u;
  if (obj_attr != 0u) {
    uint32_t be_name = 0u;
    std::memcpy(&be_name, base + obj_attr + 4u, sizeof(be_name));
    name_ptr = __builtin_bswap32(be_name);
  }
  if (name_ptr == 0u) {
    const uint32_t h = jc2::fast_sync::CreateEventFast(base, ctx.r3.u32, ctx.r5.u32, ctx.r6.u32);
    if (h != 0u) {
      ctx.r3.u64 = jc2::fast_sync::kStatusSuccess;
      return;
    }
  }
  __real___imp__NtCreateEvent(ctx, base);
}

void __wrap___imp__NtCreateSemaphore(PPCContext& ctx, uint8_t* base) {
  const uint32_t obj_attr = ctx.r4.u32;
  uint32_t name_ptr = 0u;
  if (obj_attr != 0u) {
    uint32_t be_name = 0u;
    std::memcpy(&be_name, base + obj_attr + 4u, sizeof(be_name));
    name_ptr = __builtin_bswap32(be_name);
  }
  if (name_ptr == 0u) {
    uint32_t status = 0u;
    const uint32_t h = jc2::fast_sync::CreateSemaphoreFast(
        base, ctx.r3.u32, ctx.r5.s32, ctx.r6.s32, status);
    if (h != 0u || status != 0u) {
      ctx.r3.u64 = status;
      return;
    }
  }
  __real___imp__NtCreateSemaphore(ctx, base);
}

void __wrap___imp__NtSetEvent(PPCContext& ctx, uint8_t* base) {
  const uint32_t h = ctx.r3.u32;
  if (jc2::fast_sync::IsFastHandle(h)) {
    ctx.r3.u64 = jc2::fast_sync::SetEventFast(base, h, ctx.r4.u32);
    return;
  }
  __real___imp__NtSetEvent(ctx, base);
}

void __wrap___imp__NtClearEvent(PPCContext& ctx, uint8_t* base) {
  const uint32_t h = ctx.r3.u32;
  if (jc2::fast_sync::IsFastHandle(h)) {
    ctx.r3.u64 = jc2::fast_sync::ClearEventFast(h);
    return;
  }
  __real___imp__NtClearEvent(ctx, base);
}

inline std::atomic<uint64_t> g_fast_rs_hit{0};
inline std::atomic<uint64_t> g_fast_rs_fb{0};
inline std::atomic<uint64_t> g_fast_ws_hit{0};
inline std::atomic<uint64_t> g_fast_ws_fb{0};
inline std::atomic<uint64_t> g_fast_wm_hit{0};
inline std::atomic<uint64_t> g_fast_wm_fb{0};
inline std::atomic<uint64_t> g_fast_rs_gt_mtx_ticks{0};
inline std::atomic<uint64_t> g_fast_rs_gt_wake_ticks{0};
inline std::atomic<uint64_t> g_fast_rs_gt_multi_ticks{0};
inline std::atomic<int32_t> g_gt_prio{-1};

void __wrap___imp__NtReleaseSemaphore(PPCContext& ctx, uint8_t* base) {
  MaybeBoostWorkerPriority();
  const uint32_t h = ctx.r3.u32;
  const bool prof = timeshift::telemetry::g_perf_telemetry_on;
  if (jc2::fast_sync::IsFastHandle(h)) {
    if (prof) {
      g_fast_rs_hit.fetch_add(1u, std::memory_order_relaxed);
      if (timeshift::telemetry::t_is_game_thread) {
        if (g_gt_prio.load(std::memory_order_relaxed) < 0) {
          s32 p = 0;
          if (R_SUCCEEDED(svcGetThreadPriority(&p, CUR_THREAD_HANDLE))) {
            g_gt_prio.store(p, std::memory_order_relaxed);
          }
        }
        const uint64_t t0 = timeshift::telemetry::NowTicks();
        const uint32_t idx = jc2::fast_sync::SlotIndex(h);
        const uint32_t gen = jc2::fast_sync::HandleGen(h);
        auto& s = jc2::fast_sync::g_slots[idx];
        mutexLock(&s.mtx);
        const uint64_t t1 = timeshift::telemetry::NowTicks();
        g_fast_rs_gt_mtx_ticks.fetch_add(t1 - t0, std::memory_order_relaxed);
        if (s.kind != jc2::fast_sync::SyncKind::kSem || (s.gen & 0xFFFu) != gen) {
          mutexUnlock(&s.mtx);
          ctx.r3.u64 = jc2::fast_sync::kStatusInvalidHandle;
          return;
        }
        const int32_t rel = ctx.r4.s32;
        if (rel < 1 ||
            static_cast<int64_t>(s.count) + static_cast<int64_t>(rel) >
                static_cast<int64_t>(s.max_count)) {
          mutexUnlock(&s.mtx);
          ctx.r3.u64 = jc2::fast_sync::kStatusSemaphoreLimitExceeded;
          return;
        }
        const int32_t prev = s.count;
        s.count += rel;
        if (s.waiters > 0u) {
          if (rel == 1 && s.waiters == 1u) {
            condvarWakeOne(&s.cv);
          } else {
            condvarWakeAll(&s.cv);
          }
        }
        mutexUnlock(&s.mtx);
        const uint64_t t2 = timeshift::telemetry::NowTicks();
        g_fast_rs_gt_wake_ticks.fetch_add(t2 - t1, std::memory_order_relaxed);
        if (ctx.r5.u32 != 0u) {
          const uint32_t be_prev = __builtin_bswap32(static_cast<uint32_t>(prev));
          std::memcpy(base + ctx.r5.u32, &be_prev, sizeof(be_prev));
        }
        jc2::fast_sync::NotifyMultiWaiters(s);
        g_fast_rs_gt_multi_ticks.fetch_add(timeshift::telemetry::NowTicks() - t2,
                                           std::memory_order_relaxed);
        ctx.r3.u64 = jc2::fast_sync::kStatusSuccess;
        return;
      }
    }
    ctx.r3.u64 = jc2::fast_sync::ReleaseSemaphoreFast(base, h, ctx.r4.s32, ctx.r5.u32);
    return;
  }
  if (prof) g_fast_rs_fb.fetch_add(1u, std::memory_order_relaxed);
  __real___imp__NtReleaseSemaphore(ctx, base);
}

void __wrap___imp__NtWaitForSingleObjectEx(PPCContext& ctx, uint8_t* base) {
  MaybeBoostWorkerPriority();
  const uint32_t h = ctx.r3.u32;
  if (jc2::fast_sync::IsFastHandle(h)) {
    if (timeshift::telemetry::g_perf_telemetry_on) {
      g_fast_ws_hit.fetch_add(1u, std::memory_order_relaxed);
    }
    ctx.r3.u64 = jc2::fast_sync::WaitSingleFast(base, h, ctx.r6.u32);
    return;
  }
  if (timeshift::telemetry::g_perf_telemetry_on) {
    g_fast_ws_fb.fetch_add(1u, std::memory_order_relaxed);
  }
  __real___imp__NtWaitForSingleObjectEx(ctx, base);
}

void __wrap___imp__NtWaitForMultipleObjectsEx(PPCContext& ctx, uint8_t* base) {
  MaybeBoostWorkerPriority();
  const uint32_t count = ctx.r3.u32;
  const uint32_t handles_ptr = ctx.r4.u32;
  const uint32_t wait_type = ctx.r5.u32;
  const uint32_t timeout_ptr = ctx.r8.u32;
  if (count == 0u || count > 64u || handles_ptr == 0u) {
    ctx.r3.u64 = jc2::fast_sync::kStatusInvalidParameter;
    return;
  }
  uint32_t handles[64]{};
  uint32_t fast_cnt = 0u;
  for (uint32_t i = 0u; i < count; ++i) {
    uint32_t be_h = 0u;
    std::memcpy(&be_h, base + handles_ptr + i * 4u, sizeof(be_h));
    handles[i] = __builtin_bswap32(be_h);
    if (jc2::fast_sync::IsFastHandle(handles[i])) {
      ++fast_cnt;
    }
  }
  if (fast_cnt == count) {
    if (timeshift::telemetry::g_perf_telemetry_on) {
      g_fast_wm_hit.fetch_add(1u, std::memory_order_relaxed);
    }
    ctx.r3.u64 = jc2::fast_sync::WaitMultipleAllFast(base, count, handles, wait_type, timeout_ptr);
    return;
  }
  if (timeshift::telemetry::g_perf_telemetry_on) {
    g_fast_wm_fb.fetch_add(1u, std::memory_order_relaxed);
  }
  if (fast_cnt == 0u) {
    __real___imp__NtWaitForMultipleObjectsEx(ctx, base);
    return;
  }
  // Mixed fast + kernel handles fallback: poll both fast and real objects with 250us slice.
  bool has_timeout = false;
  uint64_t rel_ns = UINT64_MAX;
  jc2::fast_sync::ReadTimeoutNs(base, timeout_ptr, has_timeout, rel_ns);
  const uint64_t deadline =
      has_timeout ? (armGetSystemTick() + jc2::fast_sync::NsToSysTicks(rel_ns)) : UINT64_MAX;
  auto* obj_table = rex::system::kernel_state()->object_table();
  for (;;) {
    if (wait_type != 0u) {
      for (uint32_t i = 0u; i < count; ++i) {
        if (jc2::fast_sync::IsFastHandle(handles[i])) {
          if (jc2::fast_sync::TryAcquireFastZero(handles[i]) == jc2::fast_sync::kStatusSuccess) {
            ctx.r3.u64 = i;
            return;
          }
        } else if (obj_table) {
          auto obj = obj_table->LookupObject<rex::system::XObject>(handles[i]);
          uint64_t zero = 0ull;
          if (obj && obj->Wait(3, 1, 0, &zero) == 0u) {
            ctx.r3.u64 = i;
            return;
          }
        }
      }
    } else {
      bool all_fast_ok = true;
      for (uint32_t i = 0u; i < count; ++i) {
        if (jc2::fast_sync::IsFastHandle(handles[i]) &&
            !jc2::fast_sync::IsSignaledFast(handles[i])) {
          all_fast_ok = false;
          break;
        }
      }
      if (all_fast_ok) {
        bool all_krnl_ok = true;
        for (uint32_t i = 0u; i < count; ++i) {
          if (!jc2::fast_sync::IsFastHandle(handles[i])) {
            auto obj = obj_table ? obj_table->LookupObject<rex::system::XObject>(handles[i]) : nullptr;
            uint64_t zero = 0ull;
            if (!obj || obj->Wait(3, 1, 0, &zero) != 0u) {
              all_krnl_ok = false;
              break;
            }
          }
        }
        if (all_krnl_ok) {
          bool acquired_all_fast = true;
          for (uint32_t i = 0u; i < count; ++i) {
            if (jc2::fast_sync::IsFastHandle(handles[i])) {
              if (jc2::fast_sync::TryAcquireFastZero(handles[i]) != jc2::fast_sync::kStatusSuccess) {
                acquired_all_fast = false;
                break;
              }
            }
          }
          if (acquired_all_fast) {
            ctx.r3.u64 = jc2::fast_sync::kStatusSuccess;
            return;
          }
        }
      }
    }
    if (has_timeout && (rel_ns == 0ull || armGetSystemTick() >= deadline)) {
      ctx.r3.u64 = jc2::fast_sync::kStatusTimeout;
      return;
    }
    svcSleepThread(250000ULL);
  }
}

void __wrap___imp__NtClose(PPCContext& ctx, uint8_t* base) {
  const uint32_t h = ctx.r3.u32;
  if (jc2::fast_sync::IsFastHandle(h)) {
    ctx.r3.u64 = jc2::fast_sync::CloseSlot(h) ? jc2::fast_sync::kStatusSuccess
                                              : jc2::fast_sync::kStatusInvalidHandle;
    return;
  }
  __real___imp__NtClose(ctx, base);
}

void __wrap___imp__XAudioSubmitRenderDriverFrame(PPCContext& ctx, uint8_t* base) {
  static std::atomic<uint64_t> s_xa_submits{0};
  const uint64_t n = s_xa_submits.fetch_add(1u, std::memory_order_relaxed) + 1u;
  if (n == 1u || n == 200u || n == 1000u || n == 3000u) {
    const uint32_t dev = ctx.r3.u32;
    const uint32_t ptr = ctx.r4.u32;
    uint32_t nonzero = 0u;
    float max_abs = 0.0f;
    if (ptr != 0u) {
      for (uint32_t i = 0u; i < 1536u; ++i) {
        uint32_t be_u = 0u;
        std::memcpy(&be_u, base + ptr + i * 4u, sizeof(be_u));
        const float f = std::bit_cast<float>(__builtin_bswap32(be_u));
        if (f != 0.0f) {
          ++nonzero;
          const float af = f < 0.0f ? -f : f;
          if (af > max_abs) max_abs = af;
        }
      }
    }
    REXLOG_INFO("[aud-diag] XAudioSubmit #{}: dev=0x{:08X} ptr=0x{:08X} nonzero={}/1536 max_abs={:.6f}",
                n, dev, ptr, nonzero, max_abs);
  }
  __real___imp__XAudioSubmitRenderDriverFrame(ctx, base);
}

void __wrap___imp__XMAEnableContext(PPCContext& ctx, uint8_t* base) {
  static std::atomic<uint64_t> s_xma_enables{0};
  const uint64_t n = s_xma_enables.fetch_add(1u, std::memory_order_relaxed) + 1u;
  if (n <= 5u || n == 500u) {
    const uint32_t ctx_va = ctx.r3.u32;
    uint32_t w[6]{};
    if (ctx_va != 0u) {
      for (uint32_t i = 0u; i < 6u; ++i) {
        uint32_t be_w = 0u;
        std::memcpy(&be_w, base + ctx_va + i * 4u, sizeof(be_w));
        w[i] = __builtin_bswap32(be_w);
      }
    }
    REXLOG_INFO("[aud-diag] XMAEnable #{}: ctx=0x{:08X} w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                n, ctx_va, w[0], w[1], w[2], w[3], w[4], w[5]);
  }
  __real___imp__XMAEnableContext(ctx, base);
}

void Jc2LogPerf5b(double gt_div) {
  using namespace timeshift::telemetry;
  const uint64_t rsh = g_fast_rs_hit.exchange(0u, std::memory_order_relaxed);
  const uint64_t rsf = g_fast_rs_fb.exchange(0u, std::memory_order_relaxed);
  const uint64_t wsh = g_fast_ws_hit.exchange(0u, std::memory_order_relaxed);
  const uint64_t wsf = g_fast_ws_fb.exchange(0u, std::memory_order_relaxed);
  const uint64_t wmh = g_fast_wm_hit.exchange(0u, std::memory_order_relaxed);
  const uint64_t wmf = g_fast_wm_fb.exchange(0u, std::memory_order_relaxed);
  const double mtx_ms = TicksToMs(g_fast_rs_gt_mtx_ticks.exchange(0u, std::memory_order_relaxed)) / gt_div;
  const double wake_ms = TicksToMs(g_fast_rs_gt_wake_ticks.exchange(0u, std::memory_order_relaxed)) / gt_div;
  const double multi_ms = TicksToMs(g_fast_rs_gt_multi_ticks.exchange(0u, std::memory_order_relaxed)) / gt_div;
  REXLOG_INFO(
      "[perf5b] rs={}/{} ws={}/{} wm={}/{} gt_prio={} wk_boost={} rs_gt(mtx={:.2f}ms wake={:.2f}ms multi={:.2f}ms)",
      rsh, rsf, wsh, wsf, wmh, wmf, g_gt_prio.load(std::memory_order_relaxed),
      g_wk_prio_boosted.load(std::memory_order_relaxed),
      mtx_ms, wake_ms, multi_ms);
}
}
#endif

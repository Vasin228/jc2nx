#pragma once

#include <atomic>
#include <cstdint>
#if defined(__SWITCH__)
#include <switch/arm/counter.h>
#endif

namespace jc2::diag {

inline uint64_t ReadSysTick() noexcept {
#if defined(__SWITCH__)
  return armGetSystemTick();
#else
  return 0;
#endif
}

struct alignas(64) LiveDiag {
  char magic[8] = {'J', 'C', '2', 'D', 'I', 'A', 'G', '2'};
  std::atomic<uint32_t> version{2};
  std::atomic<uint32_t> ui_stage{0};
  std::atomic<uint64_t> ui_loop_iter{0};
  std::atomic<uint64_t> ui_tick{0};
  std::atomic<uint64_t> ui_hb_count{0};
  std::atomic<uint64_t> ui_dump_count{0};
  std::atomic<uint64_t> mem_used_bytes{0};
  std::atomic<uint64_t> mem_total_bytes{0};
  std::atomic<uint64_t> audout_buffers{0};
  std::atomic<uint64_t> swap_calls{0};
  std::atomic<uint32_t> swap_stage{0};
  std::atomic<uint32_t> sync_stage{0};
  std::atomic<uint64_t> sync_calls{0};
  std::atomic<uint64_t> draws{0};
  std::atomic<uint64_t> beg_cb{0};
  std::atomic<uint64_t> end_cb{0};
  std::atomic<uint64_t> run_cb{0};
  std::atomic<uint32_t> cb_stage{0};
  std::atomic<uint32_t> fw_stage{0};
  std::atomic<uint64_t> fw_calls{0};
  std::atomic<uint32_t> fw_last_caller{0};
  std::atomic<uint32_t> fw_last_dev{0};
  std::atomic<uint64_t> last_cb_tick{0};
  std::atomic<uint64_t> last_swap_tick{0};
  std::atomic<uint64_t> last_fw_tick{0};
  std::atomic<uint64_t> last_hb_tick{0};
  std::atomic<uint32_t> render_thread_stage{0};
  std::atomic<uint32_t> fatal_kind{0};
  // v2 fields: Core-0 watchdog, audout timestamp, and in-process libnx exception/fatal capture.
  std::atomic<uint64_t> self_va{0};
  std::atomic<uint64_t> last_aud_tick{0};
  std::atomic<uint64_t> wd_iter{0};
  std::atomic<uint64_t> wd_tick{0};
  std::atomic<uint64_t> exc_count{0};
  std::atomic<uint32_t> exc_desc{0};
  std::atomic<uint32_t> exc_esr{0};
  std::atomic<uint64_t> exc_pc{0};
  std::atomic<uint64_t> exc_lr{0};
  std::atomic<uint64_t> exc_sp{0};
  std::atomic<uint64_t> exc_fp{0};
  std::atomic<uint64_t> exc_far{0};
  std::atomic<uint64_t> exc_x0{0};
  std::atomic<uint64_t> exc_x1{0};
  std::atomic<uint64_t> exc_tick{0};
  std::atomic<uint32_t> fatal_sig{0};
  std::atomic<uint32_t> reserved2{0};
  std::atomic<uint64_t> fatal_tick{0};
  char end_magic[8] = {'J', 'C', '2', 'E', 'N', 'D', '0', '2'};
};

inline LiveDiag g_live_diag{};

}  // namespace jc2::diag

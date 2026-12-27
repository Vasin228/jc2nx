#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace timeshift::telemetry {

inline uint64_t NowTicks() {
#if defined(__SWITCH__)
  uint64_t ticks = 0;
  __asm__ __volatile__("mrs %0, cntpct_el0" : "=r"(ticks));
  return ticks;
#else
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
#endif
}

inline double TicksToMs(uint64_t ticks) {
#if defined(__SWITCH__)
  return double((ticks * 625ull) / 12ull) * 1e-6;
#else
  return double(ticks) * 1e-6;
#endif
}

inline std::atomic<uint64_t> g_ticks_draw_adapter{0};
inline std::atomic<uint64_t> g_ticks_orig_d3d{0};
inline std::atomic<uint64_t> g_ticks_fence_wait{0};
inline std::atomic<uint64_t> g_count_fence_wait{0};
inline std::atomic<uint64_t> g_ticks_fence_query{0};
inline std::atomic<uint64_t> g_count_fence_query{0};
inline std::atomic<uint64_t> g_ticks_tiling{0};
inline std::atomic<uint64_t> g_count_tiling{0};
inline std::atomic<uint64_t> g_ticks_swap{0};
inline std::atomic<uint64_t> g_ticks_game_frame{0};
inline std::atomic<uint64_t> g_ren_ticks_dev{0};
inline std::atomic<uint64_t> g_ren_ticks_tex{0};
inline std::atomic<uint64_t> g_ren_ticks_geo{0};
inline std::atomic<uint64_t> g_ren_ticks_const{0};
inline std::atomic<uint64_t> g_ren_ticks_pipe{0};
inline std::atomic<uint64_t> g_ren_ticks_res{0};
inline std::atomic<uint64_t> g_ren_ticks_pres{0};
inline std::atomic<uint64_t> g_tex_memo_hits{0};
inline std::atomic<uint64_t> g_tex_bind_calls{0};
inline std::atomic<uint64_t> g_tex_create_cnt{0};
inline std::atomic<uint64_t> g_tex_upload_cnt{0};
inline std::atomic<uint64_t> g_tex_upload_bytes{0};
inline std::atomic<uint64_t> g_tex_ticks_sample{0};
inline std::atomic<uint64_t> g_tex_ticks_linear{0};
inline std::atomic<uint64_t> g_tex_ticks_upload{0};
inline std::atomic<uint64_t> g_tex_ticks_create{0};
inline std::atomic<uint64_t> g_tex_ticks_handover{0};
inline std::atomic<uint64_t> g_tex_ticks_sampler{0};
inline std::atomic<uint64_t> g_orig_ticks_didx{0};
inline std::atomic<uint64_t> g_orig_cnt_didx{0};
inline std::atomic<uint64_t> g_orig_ticks_up{0};
inline std::atomic<uint64_t> g_orig_cnt_up{0};
inline std::atomic<uint64_t> g_orig_ticks_clr{0};
inline std::atomic<uint64_t> g_orig_cnt_clr{0};
inline std::atomic<uint64_t> g_orig_ticks_res{0};
inline std::atomic<uint64_t> g_orig_cnt_res{0};
inline std::atomic<uint32_t> g_game_core_mask{0};
inline std::atomic<uint32_t> g_allowed_core_mask{0};
inline std::atomic<uint64_t> g_role_cpu_ticks[6]{};
inline std::atomic<uint64_t> g_handover_counts[6]{};
inline thread_local int t_thread_role = 5;

inline std::atomic<uint32_t> g_hud_fps_x10{0};
inline std::atomic<uint32_t> g_hud_min_fps_x10{0};
inline std::atomic<uint32_t> g_hud_frame_ms_x10{0};
inline std::atomic<uint32_t> g_hud_gpu_ms_x10{0};
inline std::atomic<uint32_t> g_hud_draws{0};
inline std::atomic<uint64_t> g_diag_beg_cb{0};
inline std::atomic<uint64_t> g_diag_end_cb{0};
inline std::atomic<uint64_t> g_diag_run_cb{0};
inline std::atomic<uint64_t> g_diag_fw_skip_title{0};
inline std::atomic<uint64_t> g_prof_rt_frames{0};
inline std::atomic<uint64_t> g_prof_rt_busy_us{0};
inline std::atomic<uint64_t> g_prof_export_wait_cnt{0};
inline std::atomic<uint64_t> g_prof_export_wait_ticks{0};
inline std::atomic<uint64_t> g_prof_export_rb_ticks{0};
inline std::atomic<uint64_t> g_prof_export_prep_ticks{0};
inline std::atomic<uint64_t> g_prof_tex_upload_cnt{0};
inline std::atomic<uint64_t> g_prof_tex_upload_bytes{0};
inline std::atomic<uint64_t> g_prof_tex_upload_ticks{0};
inline std::atomic<uint64_t> g_prof_vf_copy_cnt{0};
inline std::atomic<uint64_t> g_prof_vf_copy_ticks{0};
inline std::atomic<uint64_t> g_prof_swap_wait_ticks{0};
inline std::atomic<uint64_t> g_prof_fence_wait_cnt{0};
inline std::atomic<uint64_t> g_prof_fence_wait_ticks{0};
inline std::atomic<uint64_t> g_prof_gt_frames{0};
inline std::atomic<uint64_t> g_prof_gt_draw_cnt{0};
inline std::atomic<uint64_t> g_prof_gt_draw_ticks{0};
inline std::atomic<uint64_t> g_prof_wk_draw_cnt{0};
inline std::atomic<uint64_t> g_prof_wk_draw_ticks{0};
inline std::atomic<uint64_t> g_prof_gt_cb_cnt{0};
inline std::atomic<uint64_t> g_prof_gt_cb_ticks{0};
inline std::atomic<uint64_t> g_prof_gt_cb_guest_ticks{0};
inline std::atomic<uint64_t> g_prof_wk_cb_cnt{0};
inline std::atomic<uint64_t> g_prof_wk_cb_ticks{0};
inline std::atomic<uint64_t> g_prof_wk_cb_guest_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_beg_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_beg_cnt{0};
inline std::atomic<uint64_t> g_prof_cb_beg_guest_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_end_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_end_cnt{0};
inline std::atomic<uint64_t> g_prof_cb_end_guest_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_run_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_run_cnt{0};
inline std::atomic<uint64_t> g_prof_cb_qbs_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_qbs_cnt{0};
inline std::atomic<uint64_t> g_prof_unset_fast_cnt{0};
inline std::atomic<uint64_t> g_prof_unset_slow_cnt{0};
inline std::atomic<uint64_t> g_prof_cb_newop_cnt{0};
inline std::atomic<uint64_t> g_prof_cb_first_cnt{0};
inline std::atomic<uint64_t> g_prof_cb_cache_miss_cnt{0};
inline std::atomic<uint64_t> g_prof_cb_mtx_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_chk_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_cpy_ticks{0};
inline std::atomic<uint64_t> g_prof_cb_plain_chunks_sum{0};
inline std::atomic<uint64_t> g_prof_cb_const_groups_sum{0};
inline std::atomic<uint64_t> g_prof_cb_arena_bytes_sum{0};
inline std::atomic<uint64_t> g_prof_set_tex_cnt{0};
inline std::atomic<uint64_t> g_prof_set_tex_ticks{0};
inline std::atomic<uint64_t> g_prof_set_vb_cnt{0};
inline std::atomic<uint64_t> g_prof_set_ib_cnt{0};
inline std::atomic<uint64_t> g_prof_set_vdecl_cnt{0};
inline std::atomic<uint64_t> g_prof_set_ps_cnt{0};
inline std::atomic<uint64_t> g_prof_set_ps_ticks{0};
inline std::atomic<uint64_t> g_prof_set_vs_cnt{0};
inline std::atomic<uint64_t> g_prof_set_vs_ticks{0};
inline std::atomic<uint64_t> g_prof_set_vp_cnt{0};
inline std::atomic<uint64_t> g_prof_set_sc_cnt{0};
inline std::atomic<uint64_t> g_prof_set_rt_cnt{0};
inline std::atomic<uint64_t> g_prof_rt_replays{0};
inline std::atomic<uint64_t> g_prof_rt_ops{0};
inline std::atomic<uint64_t> g_prof_rt_apply_ticks{0};
inline std::atomic<uint64_t> g_prof_rt_draw_ticks{0};
inline std::atomic<uint64_t> g_prof_rt_clr_res_ticks{0};
inline std::atomic<uint64_t> g_prof_rt_present_ticks{0};
inline std::atomic<uint64_t> g_prof_rt_syncpipe_ticks{0};
inline std::atomic<uint64_t> g_prof_draw_cnt{0};
inline std::atomic<uint64_t> g_prof_draw_tgt_ticks{0};
inline std::atomic<uint64_t> g_prof_draw_tgt_hits{0};
inline std::atomic<uint64_t> g_prof_draw_tex_ticks{0};
inline std::atomic<uint64_t> g_prof_draw_tex_hits{0};
inline std::atomic<uint64_t> g_prof_draw_geo_ticks{0};
inline std::atomic<uint64_t> g_prof_draw_const_ticks{0};
inline std::atomic<uint64_t> g_prof_draw_pipe_ticks{0};
inline std::atomic<uint64_t> g_prof_draw_pipe_hits{0};
inline std::atomic<uint64_t> g_prof_draw_cmd_ticks{0};
inline std::atomic<uint64_t> g_prof_gt_fw_cnt{0};
inline std::atomic<uint64_t> g_prof_gt_fw_ticks{0};
inline std::atomic<uint64_t> g_prof_gt_swap_pre_ticks{0};
inline std::atomic<uint64_t> g_prof_gt_swap_q_ticks{0};
inline std::atomic<uint64_t> g_prof_gt_frame_ticks{0};
inline std::atomic<uint64_t> g_prof_hk_memcpy{0};
inline std::atomic<uint64_t> g_prof_hk_memcpy_bytes{0};
inline std::atomic<uint64_t> g_prof_hk_memset{0};
inline std::atomic<uint64_t> g_prof_hk_memset_bytes{0};
inline std::atomic<uint64_t> g_prof_hk_vscf{0};
inline std::atomic<uint64_t> g_prof_hk_pscf{0};
inline thread_local bool t_is_game_thread = false;
inline std::atomic<uint64_t> g_prof_relsem_cnt{0};
inline std::atomic<uint64_t> g_prof_relsem_gt_cnt{0};
inline std::atomic<uint64_t> g_prof_relsem_gt_ticks{0};
inline std::atomic<uint64_t> g_prof_wfmo_cnt{0};
inline std::atomic<uint64_t> g_prof_wfmo_gt_cnt{0};
inline std::atomic<uint64_t> g_prof_wfmo_gt_ticks{0};
inline std::atomic<uint64_t> g_prof_wfmo_n_sum{0};
inline std::atomic<uint64_t> g_prof_wfmo_all_cnt{0};
inline std::atomic<uint64_t> g_prof_wfmo_inf_cnt{0};
inline std::atomic<uint64_t> g_prof_wfmo_zero_cnt{0};
inline std::atomic<uint64_t> g_prof_wfmo_tmo_cnt{0};
inline std::atomic<uint64_t> g_prof_wfso_cnt{0};
inline std::atomic<uint64_t> g_prof_wfso_gt_cnt{0};
inline std::atomic<uint64_t> g_prof_wfso_gt_ticks{0};
inline std::atomic<uint64_t> g_prof_wfso_inf_cnt{0};
inline std::atomic<uint64_t> g_prof_wfso_zero_cnt{0};
inline std::atomic<uint64_t> g_prof_wfso_tmo_cnt{0};
inline std::atomic<uint64_t> g_prof_qpc_cnt{0};
inline std::atomic<uint64_t> g_prof_qpc_gt_cnt{0};
inline std::atomic<uint64_t> g_prof_qpc_gt_ticks{0};
inline std::atomic<bool> g_menu_open{false};
inline std::atomic<int> g_menu_cursor{0};
inline std::atomic<uint64_t> g_menu_saved_until_ms{0};
inline std::atomic<uint64_t> g_menu_dump_until_ms{0};
inline std::atomic<uint32_t> g_dump_frame_req{0};
inline std::atomic<bool> g_dump_frame_active{false};

inline thread_local int t_fence_wait_depth = 0;

struct CampaignLevelEntry {
  const char* pak;
  const char* label;
};

inline constexpr CampaignLevelEntry kCampaignLevels[] = {
    {"", "OFF"},
};
inline constexpr int kCampaignLevelCount = 1;

struct ScopedTick {
  explicit ScopedTick(std::atomic<uint64_t>&) noexcept {}
  void Stop() noexcept {}
};

struct FenceWaitScope {
  FenceWaitScope() { ++t_fence_wait_depth; }
  ~FenceWaitScope() { --t_fence_wait_depth; }
};

struct PerfScope {
  std::atomic<uint64_t>& ticks_out;
  std::atomic<uint64_t>* cnt_out;
  uint64_t t0;
  bool active;
  explicit PerfScope(std::atomic<uint64_t>& ticks, std::atomic<uint64_t>* cnt = nullptr,
                     bool enable = true) noexcept
      : ticks_out(ticks), cnt_out(cnt), t0(enable ? NowTicks() : 0), active(enable) {}
  ~PerfScope() {
    if (active) {
      ticks_out.fetch_add(NowTicks() - t0, std::memory_order_relaxed);
      if (cnt_out) cnt_out->fetch_add(1, std::memory_order_relaxed);
    }
  }
};

struct GtWaitSite {
  uint32_t lr = 0;
  uint8_t kind = 0;  // 0=WFMO, 1=WFSO
  uint32_t count = 0;
  uint64_t ticks = 0;
  uint64_t max_ticks = 0;
};

inline constexpr size_t kMaxGtWaitSites = 16;
inline std::mutex g_gt_wait_mtx;
inline GtWaitSite g_gt_wait_sites[kMaxGtWaitSites]{};

inline void RecordGtWait(uint32_t lr, uint8_t kind, uint64_t dt_ticks) noexcept {
  std::lock_guard<std::mutex> lock(g_gt_wait_mtx);
  size_t empty_idx = kMaxGtWaitSites;
  for (size_t i = 0; i < kMaxGtWaitSites; ++i) {
    GtWaitSite& s = g_gt_wait_sites[i];
    if (s.lr == lr && s.kind == kind) {
      ++s.count;
      s.ticks += dt_ticks;
      if (dt_ticks > s.max_ticks) s.max_ticks = dt_ticks;
      return;
    }
    if (s.lr == 0u && empty_idx == kMaxGtWaitSites) {
      empty_idx = i;
    }
  }
  if (empty_idx < kMaxGtWaitSites) {
    GtWaitSite& s = g_gt_wait_sites[empty_idx];
    s.lr = lr;
    s.kind = kind;
    s.count = 1u;
    s.ticks = dt_ticks;
    s.max_ticks = dt_ticks;
  }
}

inline size_t DrainGtWaits(GtWaitSite* out, size_t max_out) noexcept {
  std::lock_guard<std::mutex> lock(g_gt_wait_mtx);
  size_t n = 0;
  for (size_t i = 0; i < kMaxGtWaitSites; ++i) {
    if (g_gt_wait_sites[i].lr != 0u && g_gt_wait_sites[i].count > 0u) {
      if (n < max_out) {
        out[n++] = g_gt_wait_sites[i];
      }
      g_gt_wait_sites[i] = GtWaitSite{};
    }
  }
  return n;
}

}  // namespace timeshift::telemetry

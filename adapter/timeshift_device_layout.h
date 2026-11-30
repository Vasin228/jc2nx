#pragma once

#include <cstdint>

// Just Cause 2's D3D 2.0.9328 device. Evidence is recorded in
// adapter/jc2_d3d9328_profile.json and verified against generated/default by
// tools/scan_jc2_d3d.py.
namespace timeshift::d3d6274::layout {
inline constexpr uint32_t allocation_bytes = 24320;
inline constexpr uint32_t alignment = 128;
inline constexpr uint32_t vertex_declaration = 11992;
inline constexpr uint32_t index_buffer = 12612;
inline constexpr uint32_t render_targets = 12616;
inline constexpr uint32_t depth_stencil = 12632;
inline constexpr uint32_t stream_sources = 12636;
inline constexpr uint32_t stream_strides = 12704;
inline constexpr uint32_t textures = 12720;
inline constexpr uint32_t viewport = 12824;
inline constexpr uint32_t scissor_rect = 12852;
inline constexpr uint32_t pixel_shader = 12868;
inline constexpr uint32_t vertex_shader = 12872;
inline constexpr uint32_t predication = 12884;
inline constexpr uint32_t snapshot_bytes = predication + 4;
inline constexpr uint32_t command_buffer = 13724;
inline constexpr uint32_t inline_ring_end = 13652;
inline constexpr uint32_t swap_count = 16768;
inline constexpr uint32_t fence_tag = 10908;
inline constexpr uint32_t swap_fence_tag = 10928;
inline constexpr uint32_t present_fence_tag = 15148;
inline constexpr uint32_t swap_flags = 10941;
inline constexpr uint32_t gamma_ramp = 15212;
}

#pragma once

#include <atomic>
#include <cstdint>

namespace timeshift::telemetry {

inline std::atomic<uint64_t> g_drop_draw_null_address{0};
inline std::atomic<uint64_t> g_drop_clear_empty_rect{0};
inline std::atomic<uint64_t> g_drop_resolve_invalid{0};
inline std::atomic<uint64_t> g_drop_texture_null_base{0};

}  // namespace timeshift::telemetry

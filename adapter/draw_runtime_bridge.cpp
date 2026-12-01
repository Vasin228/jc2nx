#include "draw_runtime_bridge.h"
#include "render_drop_telemetry.h"
#include "shader_runtime_bridge.h"
#include "clear_rectangle.h"
#include <atomic>
#include <bit>
#include <limits>
#include <stdexcept>
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/guest/callbacks.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/guest/guest_memory.h"

namespace timeshift::telemetry {
std::atomic<uint32_t> g_telemetry_frame_draws{0};
}

namespace timeshift::renderer {
using namespace renut::gpu;

bool DrawHooksEnabled() { return ResourceHooksEnabled(); }

namespace {
uint32_t Bytes(uint64_t count, uint64_t stride) {
  const uint64_t size = count * stride;
  if (size > std::numeric_limits<uint32_t>::max()) throw std::overflow_error("JC2 draw byte extent");
  return uint32_t(size);
}
ClearRect Rect(uint32_t address) {
  const auto* p = GuestPtr<const be_u32>(address);
  return {int32_t(uint32_t(p[0])), int32_t(uint32_t(p[1])), int32_t(uint32_t(p[2])), int32_t(uint32_t(p[3]))};
}
void Color(uint32_t address, float color[4]) {
  if (const auto* p = GuestPtr<const be_u32>(address))
    for (unsigned i = 0; i < 4; ++i) color[i] = std::bit_cast<float>(uint32_t(p[i]));
}
}  // namespace

void FlushPendingDraw(uint32_t device) {
  FlushDeferredVertices(device);
  RunReadyCallbacks();
}

uint64_t ConsumeImmediatePending(uint32_t device) {
  auto* d = GuestPtr<d3d::Device>(device);
  if (!d) return 0;
  const uint64_t p2 = uint64_t(d->m_Pending[2]);
  for (auto& mask : d->m_Pending) mask = 0;
  return p2;
}

void DrawIndexed(uint32_t device, uint32_t primitive, int32_t base, uint32_t start, uint32_t count) {
  timeshift::telemetry::g_telemetry_frame_draws.fetch_add(1, std::memory_order_relaxed);
  DrawCall call{};
  call.primitive = primitive;
  call.indexed = true;
  call.base_vertex = base;
  call.start_index = start;
  call.count = count;
  if (const auto* dev = GuestPtr<const u8>(device)) {
    const u32 ib_va = u32(*reinterpret_cast<const be_u32*>(dev + d3d::kDeviceOffsetIndexBuffer));
    if (const auto* ib = GuestPtr<const d3d::IndexBuffer>(ib_va)) {
      const u32 common = u32(ib->resource.Common);
      if ((common & d3d::kCommonTypeMask) == u32(d3d::ResourceType::IndexBuffer)) {
        call.has_ib = true;
        call.ib_common = common;
        call.ib_address = u32(ib->Address);
        call.ib_size = u32(ib->Size);
      }
    }
  }
  if (IsRecordingCommandBuffer(device)) RecordDraw(device, call, 0, 0);
  else QueueDraw(device, call, 0, 0);
}

void DrawVerticesUP(uint32_t device, uint32_t primitive, uint32_t count, uint32_t data, uint32_t stride) {
  timeshift::telemetry::g_telemetry_frame_draws.fetch_add(1, std::memory_order_relaxed);
  DrawCall call{};
  call.primitive = primitive;
  call.count = count;
  call.up_vertices = GuestPtr<const u8>(data);
  call.up_stride = stride;
  call.up_vertex_count = count;
  const uint32_t vbytes = Bytes(count, stride);
  if (IsRecordingCommandBuffer(device)) RecordDraw(device, call, vbytes, 0);
  else QueueDraw(device, call, vbytes, 0);
}

void DrawIndexedUP(uint32_t device, uint32_t primitive, uint32_t minimum, uint32_t vertices, uint32_t count,
                   uint32_t indices, uint32_t format, uint32_t data, uint32_t stride) {
  timeshift::telemetry::g_telemetry_frame_draws.fetch_add(1, std::memory_order_relaxed);
  const uint64_t total = uint64_t(minimum) + vertices;
  if (total > std::numeric_limits<uint32_t>::max()) throw std::overflow_error("JC2 UP vertex range");
  DrawCall call{};
  call.primitive = primitive;
  call.indexed = true;
  call.count = count;
  call.up_vertices = GuestPtr<const u8>(data);
  call.up_stride = stride;
  call.up_vertex_count = uint32_t(total);
  call.up_indices = GuestPtr<const u8>(indices);
  call.up_indices_32 = (format & 4) != 0;
  const uint32_t vbytes = Bytes(total, stride);
  const uint32_t ibytes = Bytes(count, call.up_indices_32 ? 4 : 2);
  if (IsRecordingCommandBuffer(device)) RecordDraw(device, call, vbytes, ibytes);
  else QueueDraw(device, call, vbytes, ibytes);
}

void BeginVerticesCompleted(uint32_t device, uint32_t primitive, uint32_t count, uint32_t stride, uint32_t data) {
  timeshift::telemetry::g_telemetry_frame_draws.fetch_add(1, std::memory_order_relaxed);
  DrawCall call{};
  call.primitive = primitive;
  call.count = count;
  call.up_stride = stride;
  call.up_vertex_count = count;
  call.up_vertices = GuestPtr<const u8>(data);
  const uint32_t vbytes = Bytes(count, stride);
  if (IsRecordingCommandBuffer(device)) RecordDeferredDraw(device, call, call.up_vertices, vbytes);
  else QueueDeferredDraw(device, call, call.up_vertices, vbytes);
}

void BeginIndexedCompleted(uint32_t device, uint32_t primitive, int32_t base, uint32_t vertices, uint32_t count,
                           uint32_t format, uint32_t stride, uint32_t data, uint32_t indices) {
  timeshift::telemetry::g_telemetry_frame_draws.fetch_add(1, std::memory_order_relaxed);
  DrawCall call{};
  call.primitive = primitive;
  call.indexed = true;
  call.base_vertex = base;
  call.count = count;
  call.up_stride = stride;
  call.up_vertex_count = vertices;
  call.up_vertices = GuestPtr<const u8>(data);
  call.up_indices = GuestPtr<const u8>(indices);
  call.up_indices_32 = (format & 4) != 0;
  const uint32_t vbytes = Bytes(vertices, stride);
  const uint32_t ibytes = Bytes(count, call.up_indices_32 ? 4 : 2);
  if (IsRecordingCommandBuffer(device)) {
    RecordDeferredDraw(device, call, call.up_vertices, vbytes, call.up_indices, ibytes);
  } else {
    QueueDeferredDraw(device, call, call.up_vertices, vbytes, call.up_indices, ibytes);
  }
}

void ClearFrame(uint32_t device, uint32_t flags, uint32_t rectangle, uint32_t color, float depth, uint32_t stencil) {
  const bool recording = IsRecordingCommandBuffer(device);
  ClearRect rect{};
  const ClearRect* rect_ptr = nullptr;
  if (rectangle) {
    rect = Rect(rectangle);
    if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1) {
      timeshift::telemetry::g_drop_clear_empty_rect.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    rect_ptr = &rect;
  } else if (!recording) {
    const auto bounds = DefaultClearRectangle(
        device,
        [](uint32_t at) { return uint32_t(*GuestPtr<const be_u32>(at)); },
        [](uint32_t at) { return *GuestPtr<const u8>(at); });
    rect = {bounds[0], bounds[1], bounds[2], bounds[3]};
    if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1) {
      timeshift::telemetry::g_drop_clear_empty_rect.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    rect_ptr = &rect;
  }
  float value[4] = {};
  Color(color, value);
  if (recording) RecordClear(device, flags, rect_ptr, value, depth, stencil);
  else QueueClear(device, flags, rect_ptr, value, depth, stencil);
}

void ResolveFrame(uint32_t device, uint32_t flags, uint32_t rectangle, uint32_t destination, uint32_t point,
                  uint32_t level, uint32_t slice, uint32_t color, float depth, uint32_t stencil, uint32_t parameters) {
  if (!destination) {
    timeshift::telemetry::g_drop_resolve_invalid.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (parameters) {
    const auto* p = GuestPtr<const uint8_t>(parameters);
    if (!p) throw std::out_of_range("JC2 resolve parameters unavailable");
    DecodeResolveParameters(std::span<const uint8_t>(p, 12));
  }
  ClearRect rect{};
  if (rectangle) {
    rect = Rect(rectangle);
    if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1) {
      timeshift::telemetry::g_drop_resolve_invalid.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }
  int32_t x = 0, y = 0;
  if (const auto* p = GuestPtr<const be_u32>(point)) {
    x = int32_t(uint32_t(p[0]));
    y = int32_t(uint32_t(p[1]));
  }
  float value[4] = {};
  Color(color, value);
  if (IsRecordingCommandBuffer(device)) {
    RecordResolve(device, flags, rectangle ? &rect : nullptr, destination, x, y, level, slice,
                  color ? value : nullptr, depth, stencil);
  } else {
    QueueResolve(device, flags, rectangle ? &rect : nullptr, destination, x, y, level, slice,
                 color ? value : nullptr, depth, stencil);
  }
}

void DrawPrimitive(uint32_t device, uint32_t primitive, uint32_t start, uint32_t count) {
  timeshift::telemetry::g_telemetry_frame_draws.fetch_add(1, std::memory_order_relaxed);
  DrawCall call{};
  call.primitive = primitive;
  call.indexed = false;
  call.start_vertex = start;
  call.count = count;
  if (IsRecordingCommandBuffer(device)) RecordDraw(device, call, 0, 0);
  else QueueDraw(device, call, 0, 0);
}

}  // namespace timeshift::renderer

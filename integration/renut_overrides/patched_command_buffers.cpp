/**
 * @file    gpu/guest/command_buffers.cpp
 */
#include "renut_engine/gpu/guest/command_buffers.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/guest/callbacks.h"  // sa2-nx: HookFastPathsOn
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/sa2_line_compare.h"
#include "renut_engine/gpu/sa2_setter_marks.h"
#include "perf_breakdown.h"
#include <rex/cvar.h>

namespace timeshift::telemetry {
extern bool g_perf_telemetry_on;
extern bool g_verbose_log_on;
}

REXCVAR_DECLARE(bool, sa2_renut_setter_marks);
REXCVAR_DECLARE(bool, sa2_renut_setter_marks_check);

namespace renut::gpu {

void ForgetSnapshotDeltasForDevice(const d3d::Device *device);
void ResetTextureStateChainLocked();

namespace {

constexpr size_t kNone = SIZE_MAX;
// RunCommandBuffer inside a recorded buffer, and so on.
constexpr u32 kMaxRunDepth = 8;

constexpr u32 kVertexShaderF =
    u32(offsetof(d3d::Device, m_Constants) + offsetof(d3d::Constants, VertexShaderF));
constexpr u32 kPixelShaderF =
    u32(offsetof(d3d::Device, m_Constants) + offsetof(d3d::Constants, PixelShaderF));
// One m_Pending bit per 4 float constants, most significant bit first
// (SetPending_AluConstants 0x8222D0E8).
constexpr u32 kConstantGroupBytes = 4 * 16;

// What an op keeps of the device (see Op::state). The draw, clear and resolve
// paths read nothing before the fetch constants (dirty masks, ring pointers,
// the Set/Get*State call tables), and the float constants, two thirds of the
// snapshot, are kept as the groups written since the device's previous op.
constexpr u32 kFetchBegin = u32(offsetof(d3d::Device, m_Constants));
constexpr u32 kFetchBytes = kVertexShaderF - kFetchBegin;
constexpr u32 kFloatBytes = 2 * 256 * 16;
constexpr u32 kTailBegin = kVertexShaderF + kFloatBytes;
constexpr u32 kTailBytes = d3d::kDeviceSnapshotSize - kTailBegin;
static_assert(kPixelShaderF == kVertexShaderF + 256 * 16);
static_assert(kTailBegin == u32(offsetof(d3d::Device, m_Constants) + offsetof(d3d::Constants, VertexShaderB)));

// The rest, the fetch constants and the tail, in 64-byte chunks: an op keeps
// the chunks that differ from the device's previous op (Op::plain_dirty, bit
// i = chunk i), which for most draws are a few bindings and render states.
// Replaying them was a copy of the whole of both per draw on the render
// thread; comparing them is the recording threads' work.
constexpr u32 kChunkBytes = 64;
constexpr u32 kFetchChunks = kFetchBytes / kChunkBytes;
constexpr u32 kTailChunks = (kTailBytes + kChunkBytes - 1) / kChunkBytes;
constexpr u32 kPlainChunks = kFetchChunks + kTailChunks;
static_assert(kFetchBytes % kChunkBytes == 0 && kPlainChunks <= 64);
constexpr uint64_t kAllChunks = kPlainChunks == 64 ? ~uint64_t(0) : (uint64_t(1) << kPlainChunks) - 1;

// Chunk i's offset in the device, and its size (the tail's last is short).
constexpr u32 ChunkOffset(u32 i) {
  return i < kFetchChunks ? kFetchBegin + i * kChunkBytes
                          : kTailBegin + (i - kFetchChunks) * kChunkBytes;
}
constexpr u32 ChunkSize(u32 i) {
  return i < kFetchChunks ? kChunkBytes
                          : std::min(kChunkBytes, kTailBytes - (i - kFetchChunks) * kChunkBytes);
}

#if defined(TIMESHIFT_RECOMP)
constexpr u32 kPrivateUnreadBegin = 10880, kPrivateUnreadEnd = 11968;
#else
constexpr u32 kPrivateUnreadBegin = 11008, kPrivateUnreadEnd = 12224;
#endif
constexpr bool PlainChunkRead(u32 i) {
  const u32 at = ChunkOffset(i);
  return !(at >= kPrivateUnreadBegin && at + kChunkBytes <= kPrivateUnreadEnd);
}
constexpr uint64_t MakeReadPlainMask() {
  uint64_t m = 0;
  for (u32 i = 0; i < kPlainChunks; ++i)
    if (PlainChunkRead(i))
      m |= uint64_t(1) << i;
  return m;
}
constexpr uint64_t kReadPlainChunks = MakeReadPlainMask();

// Calls f(first, count) for each run of consecutive float constant groups in
// an m_Pending mask (bit 63 - group).
template <typename F>
void ForEachGroupRun(uint64_t mask, F f) {
  while (mask) {
    const u32 first = u32(std::countl_zero(mask));
    const u32 count = u32(std::countl_one(mask << first));
    f(first, count);
    mask = first + count >= 64 ? 0 : mask & (~uint64_t(0) >> (first + count));
  }
}

enum class OpKind { Draw, Clear, Resolve, Run };

struct Op {
  OpKind kind = OpKind::Draw;
  // The device in the arena (CopyState): the chunks in plain_dirty, then the
  // float constant groups in vs_dirty and ps_dirty. Replay rebuilds the whole
  // snapshot from the previous op's (ApplyState).
  size_t state = kNone;
  // Chunks that differ from the device's previous op; all for a buffer's first.
  uint64_t plain_dirty = kAllChunks;
  // Float constant groups the buffer had set by this op (m_Pending[0] / [1]
  // bits); the rest are inherited from the running device.
  uint64_t vs_set = 0, ps_set = 0;
  // Those written since the device's previous op (ReplayConstants::vs_dirty),
  // all for a buffer's first op. Only the pending-mask consumers (the draw
  // calls, RunCommandBuffer and EndCommandBuffer, all but the last hooked)
  // clear them, so the others hold what the previous op of the buffer had.
  uint64_t vs_dirty = ~uint64_t(0), ps_dirty = ~uint64_t(0);

  // Draw
  DrawCall call;
  size_t up_vertices = kNone, up_indices = kNone;  // arena offsets

  // Clear / Resolve
  u32 flags = 0;
  bool has_rect = false;
  ClearRect rect{};
  bool has_color = false;
  float color[4] = {};
  float depth = 0.0f;
  u32 stencil = 0;
  u32 dest_texture = 0;
  // The destination header when recorded; the game often builds it on the
  // recording thread's stack.
  bool has_dest_format = false;
  d3d::TextureFetchConstant dest_format{};
  i32 dest_x = 0, dest_y = 0;
  u32 dest_level = 0, dest_slice = 0;

  // Run
  u32 command_buffer = 0;
};

struct RawByteBuffer {
  u8 *ptr_ = nullptr;
  size_t size_ = 0;
  size_t cap_ = 0;

  RawByteBuffer() = default;
  ~RawByteBuffer() { std::free(ptr_); }
  RawByteBuffer(const RawByteBuffer &) = delete;
  RawByteBuffer &operator=(const RawByteBuffer &) = delete;
  RawByteBuffer(RawByteBuffer &&o) noexcept : ptr_(o.ptr_), size_(o.size_), cap_(o.cap_) {
    o.ptr_ = nullptr;
    o.size_ = o.cap_ = 0;
  }
  RawByteBuffer &operator=(RawByteBuffer &&o) noexcept {
    if (this != &o) {
      std::free(ptr_);
      ptr_ = o.ptr_;
      size_ = o.size_;
      cap_ = o.cap_;
      o.ptr_ = nullptr;
      o.size_ = o.cap_ = 0;
    }
    return *this;
  }

  u8 *data() noexcept { return ptr_; }
  const u8 *data() const noexcept { return ptr_; }
  u8 *end() noexcept { return ptr_ + size_; }
  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return cap_; }
  void clear() noexcept { size_ = 0; }

  void reserve(size_t needed) {
    if (needed <= cap_)
      return;
    size_t new_cap = cap_ ? cap_ * 2 : 4096;
    while (new_cap < needed)
      new_cap *= 2;
    u8 *p = static_cast<u8 *>(std::realloc(ptr_, new_cap));
    if (!p)
      std::abort();
    ptr_ = p;
    cap_ = new_cap;
  }

  // Uninitialized resize for scratch/arena writes that overwrite the range right after.
  void resize(size_t n) {
    if (n > cap_)
      reserve(n);
    size_ = n;
  }

  void insert(u8 *, const u8 *first, const u8 *last) {
    const size_t n = static_cast<size_t>(last - first);
    const size_t old = size_;
    resize(old + n);
    if (n)
      std::memcpy(ptr_ + old, first, n);
  }
};

struct HostCommandBuffer {
  std::vector<Op> ops;
  RawByteBuffer arena;
  bool has_nested_run = false;
};

// Vertex data of a recorded Begin*Vertices draw, still being written.
struct PendingVertices {
  u32 device = 0;
  u32 command_buffer = 0;
  size_t offset = 0;
  const u8 *source = nullptr;
  u32 size = 0;
};

// What NewOp keeps per recording device.
struct DeviceRecording {
  // Float constant groups the buffer has set (Op::vs_set / ps_set).
  uint64_t vs = 0, ps = 0;
  // The device as its last op saw it, in the device layout; only the chunks
  // (ChunkOffset) are kept.
  u8 shadow[d3d::kDeviceSnapshotSize];
};

// A RunCommandBuffer's buffer and every buffer it runs in turn, as they were
// when it was issued: the render thread replays it later, by when the game
// may be recording the next frame's into the same D3DCommandBuffers.
struct CapturedBuffer {
  u32 va = 0;
  std::shared_ptr<HostCommandBuffer> buffer;
};
using BufferSet = std::vector<CapturedBuffer>;

const HostCommandBuffer *FindCaptured(const BufferSet &buffers, u32 va) {
  for (const auto &entry : buffers) {
    if (entry.va == va)
      return entry.buffer.get();
  }
  return nullptr;
}

bool ContainsCaptured(const BufferSet &buffers, u32 va) {
  return FindCaptured(buffers, va) != nullptr;
}

// Guards the three below; never taken with State().mutex (the render thread
// replays captured buffers without it). A buffer a queued run still holds is
// replaced, not cleared, when the game records it again (BeginRecording).
std::mutex g_record_mutex;
std::unordered_map<u32, std::shared_ptr<HostCommandBuffer>> g_buffers;

// Buffers no recording or queued run holds any more, kept with their capacity:
// a buffer recorded again is a fresh one while a run holds the old, and
// growing a fresh arena to a frame's worth of snapshots cost the recording
// threads more than recording. Their own lock: the last reference may drop
// with g_record_mutex held (BeginRecording) or on the render thread.
// Bounded by count and by the capacity they keep: one frame's worth of
// recordings is what is worth keeping, and an arena one unusual frame grew
// past kMaxKeptArena goes rather than holding that memory for good.
constexpr size_t kMaxFreeBuffers = 256;
constexpr size_t kMaxFreeBytes = 64u << 20;
constexpr size_t kMaxKeptArena = 8u << 20;
std::mutex g_free_mutex;
std::vector<std::unique_ptr<HostCommandBuffer>> g_free_buffers;
size_t g_free_bytes = 0;  // arena and op capacity of g_free_buffers
std::atomic<size_t> g_live_buffers{0};

size_t CapacityBytes(const HostCommandBuffer &buffer) {
  return buffer.arena.capacity() + buffer.ops.capacity() * sizeof(buffer.ops[0]);
}

std::shared_ptr<HostCommandBuffer> NewBuffer() {
  std::unique_ptr<HostCommandBuffer> buffer;
  {
    std::lock_guard lock(g_free_mutex);
    if (!g_free_buffers.empty()) {
      buffer = std::move(g_free_buffers.back());
      g_free_buffers.pop_back();
      g_free_bytes -= CapacityBytes(*buffer);
    }
  }
  g_live_buffers.fetch_add(1, std::memory_order_relaxed);
  if (buffer) {
    buffer->ops.clear();
    buffer->arena.clear();
    buffer->has_nested_run = false;
  } else {
    buffer = std::make_unique<HostCommandBuffer>();
  }
  return std::shared_ptr<HostCommandBuffer>(buffer.release(), [](HostCommandBuffer *retired) {
    g_live_buffers.fetch_sub(1, std::memory_order_relaxed);
    const size_t bytes = CapacityBytes(*retired);
    {
      std::lock_guard lock(g_free_mutex);
      if (g_free_buffers.size() < kMaxFreeBuffers && retired->arena.capacity() <= kMaxKeptArena &&
          g_free_bytes + bytes <= kMaxFreeBytes) {
        g_free_buffers.emplace_back(retired);
        g_free_bytes += bytes;
        return;
      }
    }
    delete retired;
  });
}
std::unordered_map<u32, DeviceRecording> g_recording_devices;
std::vector<PendingVertices> g_pending_vertices;

// banjo-nx (2026-10-19, CPU proposal 3, banjo_renut_cpu_memos): NewOp's lookups remembered per recording thread, so an
// op takes g_record_mutex only when something changed. g_record_generation is bumped (under the mutex) whenever a
// buffer is made, replaced or released; a DeviceRecording never moves (map nodes, never erased). g_pending_count
// mirrors g_pending_vertices.size(): with anything pending, NewOp takes the lock to copy it in first.
std::atomic<uint64_t> g_record_generation{1};
std::atomic<size_t> g_pending_count{0};
struct RecordCache {
  u32 device_va = 0, command_buffer = 0;
  uint64_t generation = 0;
  HostCommandBuffer *buffer = nullptr;
  DeviceRecording *set = nullptr;
};
thread_local RecordCache t_record_cache;

struct CbProfBatch {
  uint32_t batch = 0;
  uint32_t ops = 0;
  uint32_t firsts = 0;
  uint32_t cache_misses = 0;
  uint64_t mtx_ticks = 0;
  uint64_t chk_ticks = 0;
  uint64_t cpy_ticks = 0;
  uint64_t plain_chunks = 0;
  uint64_t const_groups = 0;
  uint64_t arena_bytes = 0;
};
thread_local CbProfBatch t_cb_prof{};

void FlushCbProf(CbProfBatch &b) {
  using namespace timeshift::telemetry;
  if (b.ops) g_prof_cb_newop_cnt.fetch_add(b.ops, std::memory_order_relaxed);
  if (b.firsts) g_prof_cb_first_cnt.fetch_add(b.firsts, std::memory_order_relaxed);
  if (b.cache_misses) g_prof_cb_cache_miss_cnt.fetch_add(b.cache_misses, std::memory_order_relaxed);
  if (b.mtx_ticks) g_prof_cb_mtx_ticks.fetch_add(b.mtx_ticks, std::memory_order_relaxed);
  if (b.chk_ticks) g_prof_cb_chk_ticks.fetch_add(b.chk_ticks, std::memory_order_relaxed);
  if (b.cpy_ticks) g_prof_cb_cpy_ticks.fetch_add(b.cpy_ticks, std::memory_order_relaxed);
  if (b.plain_chunks) g_prof_cb_plain_chunks_sum.fetch_add(b.plain_chunks, std::memory_order_relaxed);
  if (b.const_groups) g_prof_cb_const_groups_sum.fetch_add(b.const_groups, std::memory_order_relaxed);
  if (b.arena_bytes) g_prof_cb_arena_bytes_sum.fetch_add(b.arena_bytes, std::memory_order_relaxed);
  b = CbProfBatch{};
}

void SyncPendingCount() { g_pending_count.store(g_pending_vertices.size(), std::memory_order_release); }

u32 RecordingBuffer(u32 device_va) {
  const auto *word = GuestPtr<const be_u32>(device_va + d3d::kDeviceOffsetCommandBuffer);
  return word ? u32(*word) : 0u;
}

size_t Reserve(HostCommandBuffer &buffer, size_t size) {
  const size_t offset = (buffer.arena.size() + 15) & ~size_t(15);
  buffer.arena.resize(offset + size);
  return offset;
}

// Appends rather than going through Reserve: resize would zero the bytes the
// copy then overwrites (a device snapshot per op).
size_t CopyIn(HostCommandBuffer &buffer, const u8 *data, size_t size) {
  buffer.arena.resize((buffer.arena.size() + 15) & ~size_t(15));
  const size_t offset = buffer.arena.size();
  buffer.arena.insert(buffer.arena.end(), data, data + size);
  return offset;
}

// Whether two whole chunks differ: NEON 64-byte compare on AArch64.
bool ChunkDiffers(const u8 *a, const u8 *b) {
  return sa2::renut::Line64Differs(a, b, true);
}

// The chunks of 'device' that differ from 'shadow', which takes them.
uint64_t ChangedChunks(const u8 *device, u8 *shadow, uint64_t mask = kReadPlainChunks) {
  uint64_t changed = 0;
  for (uint64_t rem = mask & kReadPlainChunks; rem; rem &= rem - 1) {
    const u32 i = u32(std::countr_zero(rem));
    const u32 at = ChunkOffset(i), size = ChunkSize(i);
    const bool differs = size == kChunkBytes ? ChunkDiffers(device + at, shadow + at)
                                             : std::memcmp(device + at, shadow + at, size) != 0;
    if (differs) {
      std::memcpy(shadow + at, device + at, size);
      changed |= uint64_t(1) << i;
    }
  }
  return changed;
}

static_assert(kFetchBegin == 18u * 64u && kFetchChunks == 12u &&
              kTailBegin == sa2::renut::kMarkTailBegin && kPlainChunks == 56u &&
              kTailBegin == kChainTailBegin);
std::atomic<bool> g_cb_marks_disabled{false};

// An op's state (Op::state) from the device.
size_t CopyState(HostCommandBuffer &buffer, const u8 *device, uint64_t plain_dirty,
                 uint64_t vs_dirty, uint64_t ps_dirty) {
  auto &arena = buffer.arena;
  const size_t offset = (arena.size() + 15) & ~size_t(15);
  size_t total_bytes = 0;
  for (uint64_t chunks = plain_dirty; chunks; chunks &= chunks - 1)
    total_bytes += ChunkSize(u32(std::countr_zero(chunks)));
  total_bytes += (size_t(std::popcount(vs_dirty)) + size_t(std::popcount(ps_dirty))) * kConstantGroupBytes;
  arena.resize(offset + total_bytes);
  u8 *dst = arena.data() + offset;
  for (uint64_t chunks = plain_dirty; chunks; chunks &= chunks - 1) {
    const u32 i = u32(std::countr_zero(chunks));
    const u32 size = ChunkSize(i);
    std::memcpy(dst, device + ChunkOffset(i), size);
    dst += size;
  }
  for (const auto [dirty, base] : {std::pair{vs_dirty, kVertexShaderF}, std::pair{ps_dirty, kPixelShaderF}}) {
    ForEachGroupRun(dirty, [&](u32 first, u32 count) {
      const u32 bytes = count * kConstantGroupBytes;
      std::memcpy(dst, device + base + first * kConstantGroupBytes, bytes);
      dst += bytes;
    });
  }
  return offset;
}

// Brings 'state', the previous op's device (or anything, before a buffer's
// first op), to the op's.
void ApplyState(u8 *state, const u8 *from, uint64_t plain_dirty, uint64_t vs_dirty,
                uint64_t ps_dirty) {
  for (uint64_t chunks = plain_dirty; chunks; chunks &= chunks - 1) {
    const u32 i = u32(std::countr_zero(chunks));
    const u32 size = ChunkSize(i);
    // Whole chunks as a fixed-size copy, which stays inline.
    if (size == kChunkBytes)
      std::memcpy(state + ChunkOffset(i), from, kChunkBytes);
    else
      std::memcpy(state + ChunkOffset(i), from, size);
    from += size;
  }
  for (const auto [dirty, base] : {std::pair{vs_dirty, kVertexShaderF}, std::pair{ps_dirty, kPixelShaderF}}) {
    ForEachGroupRun(dirty, [&](u32 first, u32 count) {
      const u32 bytes = count * kConstantGroupBytes;
      std::memcpy(state + base + first * kConstantGroupBytes, from, bytes);
      from += bytes;
    });
  }
}

void FlushDevicePending(u32 device_va);

// A new op on the device's buffer, with the device's state and the constant
// groups set so far, after the device's pending Begin*Vertices data. Consumes
// the device's dirty masks the way the original calls do when they write the
// state into the buffer. g_record_mutex is held for the lookups only: N&B
// records on several threads at once, and the snapshot copy, most of the
// work, goes into the device's own buffer, which only its recording thread
// touches until the buffer runs.
Op *NewOp(u32 device_va, OpKind kind, HostCommandBuffer **out_buffer) {
  const u32 command_buffer = RecordingBuffer(device_va);
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!command_buffer || !device)
    return nullptr;
  HostCommandBuffer *found = nullptr;
  DeviceRecording *found_set = nullptr;
  RecordCache &cache = t_record_cache;
  const bool memo = banjo::renut_gpu::CpuMemosOn();
  const bool perf_on = timeshift::telemetry::g_perf_telemetry_on;
  if (memo && cache.device_va == device_va && cache.command_buffer == command_buffer &&
      cache.generation == g_record_generation.load(std::memory_order_acquire) &&
      g_pending_count.load(std::memory_order_acquire) == 0) {
    found = cache.buffer;
    found_set = cache.set;
  } else {
    if (perf_on) ++t_cb_prof.cache_misses;
    const uint64_t mt0 = perf_on ? timeshift::telemetry::NowTicks() : 0;
    std::lock_guard lock(g_record_mutex);
    FlushDevicePending(device_va);
    auto &slot = g_buffers[command_buffer];
    if (!slot) {
      slot = NewBuffer();
    }
    found = slot.get();
    found_set = &g_recording_devices[device_va];
    if (memo)
      cache = {device_va, command_buffer, g_record_generation.load(std::memory_order_acquire), found, found_set};
    if (perf_on) t_cb_prof.mtx_ticks += timeshift::telemetry::NowTicks() - mt0;
  }
  HostCommandBuffer &buffer = *found;
  DeviceRecording &set = *found_set;
  const uint64_t vs_dirty = u64(device->m_Pending[0]);
  const uint64_t ps_dirty = u64(device->m_Pending[1]);
  const uint64_t p2 = u64(device->m_Pending[2]);
  const uint64_t p3 = u64(device->m_Pending[3]);
  const uint64_t p4 = u64(device->m_Pending[4]);
  set.vs |= vs_dirty;
  set.ps |= ps_dirty;
  for (auto &mask : device->m_Pending)
    mask = 0;
  ForgetSnapshotDeltasForDevice(device);  // only invalidate if this device is the main delta chain's

  Op &op = buffer.ops.emplace_back();
  op.kind = kind;
  op.vs_set = set.vs;
  op.ps_set = set.ps;
  // The first op of a buffer follows ops of other buffers: nothing known.
  const bool first = buffer.ops.size() == 1;
  const auto *bytes = reinterpret_cast<const u8 *>(device);
  const uint64_t chk_t0 = perf_on ? timeshift::telemetry::NowTicks() : 0;
  uint64_t changed = 0;
  if (first) {
    if (perf_on) ++t_cb_prof.firsts;
    std::memcpy(set.shadow + kFetchBegin, bytes + kFetchBegin, kFetchBytes);
    static_assert(kPrivateUnreadBegin >= kTailBegin && kPrivateUnreadEnd <= d3d::kDeviceSnapshotSize);
    std::memcpy(set.shadow + kTailBegin, bytes + kTailBegin, kPrivateUnreadBegin - kTailBegin);
    std::memcpy(set.shadow + kPrivateUnreadEnd, bytes + kPrivateUnreadEnd,
                d3d::kDeviceSnapshotSize - kPrivateUnreadEnd);
  } else {
    bool marks_active = false;
    sa2::renut::ChunkBits m = sa2::renut::TakeCbMarks(device_va, marks_active);
    static const bool use_marks = REXCVAR_GET(sa2_renut_setter_marks);
    static const bool check_marks = REXCVAR_GET(sa2_renut_setter_marks_check);
    if (marks_active && use_marks && !g_cb_marks_disabled.load(std::memory_order_relaxed)) {
      m = m | sa2::renut::TagChunks(p2, p3, p4) | sa2::renut::MarkBits(11992u, 4u) |
          sa2::renut::MarkBits(12096u, 64u);
      const uint64_t check_mask = ((m.w[0] >> 18) | (m.w[1] << 46)) & kReadPlainChunks;
      changed = ChangedChunks(bytes, set.shadow, check_mask);
      if (check_marks) {
        static thread_local uint32_t t_check_seq = 0;
        if ((++t_check_seq & 31u) == 0u) {
          const uint64_t missed = ChangedChunks(bytes, set.shadow, kReadPlainChunks & ~check_mask);
          if (missed != 0) {
            RGPU_ERROR("[cmdbuf_marks] MISS dev=0x{:08X} missed=0x{:016X} check=0x{:016X}",
                       device_va, missed, check_mask);
            g_cb_marks_disabled.store(true, std::memory_order_relaxed);
            changed |= missed;
          }
        }
      }
    } else {
      changed = ChangedChunks(bytes, set.shadow);
    }
  }
  const uint64_t chk_t1 = perf_on ? timeshift::telemetry::NowTicks() : 0;
  op.plain_dirty = first ? kReadPlainChunks : changed;
  op.vs_dirty = first ? set.vs : vs_dirty;
  op.ps_dirty = first ? set.ps : ps_dirty;
  const size_t arena_before = buffer.arena.size();
  op.state = CopyState(buffer, bytes, op.plain_dirty, op.vs_dirty, op.ps_dirty);
  if (perf_on) {
    const uint64_t cpy_t1 = timeshift::telemetry::NowTicks();
    t_cb_prof.chk_ticks += chk_t1 - chk_t0;
    t_cb_prof.cpy_ticks += cpy_t1 - chk_t1;
    ++t_cb_prof.ops;
    t_cb_prof.plain_chunks += static_cast<uint64_t>(std::popcount(op.plain_dirty));
    t_cb_prof.const_groups +=
        static_cast<uint64_t>(std::popcount(op.vs_dirty) + std::popcount(op.ps_dirty));
    t_cb_prof.arena_bytes += static_cast<uint64_t>(buffer.arena.size() - arena_before);
    if (++t_cb_prof.batch >= 64u) {
      FlushCbProf(t_cb_prof);
    }
  }
  *out_buffer = &buffer;
  return &op;
}

void CopyPending(const PendingVertices &p) {
  auto it = g_buffers.find(p.command_buffer);
  if (it == g_buffers.end() || !it->second || p.offset + p.size > it->second->arena.size())
    return;
  std::memcpy(it->second->arena.data() + p.offset, p.source, p.size);
}

// Copies pending vertex data selected by 'match' into its buffer. Requires
// g_record_mutex.
template <typename Match>
void FlushPending(Match match) {
  if (g_pending_vertices.empty())
    return;
  for (size_t i = 0; i < g_pending_vertices.size();) {
    if (match(g_pending_vertices[i])) {
      CopyPending(g_pending_vertices[i]);
      g_pending_vertices[i] = g_pending_vertices.back();
      g_pending_vertices.pop_back();
    } else {
      ++i;
    }
  }
  SyncPendingCount();
}

void FlushDevicePending(u32 device_va) {
  if (g_pending_vertices.empty())
    return;
  FlushPending([device_va](const PendingVertices &p) { return p.device == device_va; });
}

void MergeInherited(u8 *state, const u8 *running, uint64_t set, u32 offset) {
  if (set == ~uint64_t(0))
    return;
  for (u32 group = 0; group < 64; ++group) {
    if (!(set & (uint64_t(1) << (63 - group)))) {
      const u32 at = offset + group * kConstantGroupBytes;
      std::memcpy(state + at, running + at, kConstantGroupBytes);
    }
  }
}

// The tile predication mask of a device or snapshot; ~0 when none is set.
u32 Predication(const u8 *state) {
  const u32 mask = *reinterpret_cast<const be_u32 *>(state + d3d::kDeviceOffsetPredication);
  return mask ? mask : ~0u;
}

inline void MarkChainRange(uint64_t changed[2], u32 first, u32 last) {
  for (u32 c = ChainChunkOf(first); c <= ChainChunkOf(last); ++c) {
    changed[c / 64] |= uint64_t(1) << (c % 64);
  }
}

// The device each Replay depth rebuilds its ops' states in (ApplyState); only
// the render thread replays. The bytes before the fetch constants stay zero.
alignas(64) u8 g_replay_state[kMaxRunDepth][d3d::kDeviceSnapshotSize];

// On the render thread. 'predication': the mask the buffer runs under
// (SetPredication before RunCommandBuffer), which the draws' own masks narrow
// (see SetReplayPredicationLocked).
void Replay(const u8 *running, const BufferSet &buffers, u32 command_buffer_va, u32 depth,
            u32 predication) {
  if (depth >= kMaxRunDepth)
    return;
  const HostCommandBuffer *found = FindCaptured(buffers, command_buffer_va);
  if (!found)
    return;
  // Only this thread touches a captured buffer: the game records into a new
  // one (BeginRecording).
  const HostCommandBuffer &buffer = *found;
  static uint64_t replays = 0;
  const uint64_t replay = ++replays;
  uint64_t vs_dirty = ~uint64_t(0), ps_dirty = ~uint64_t(0);
  u8 *state = g_replay_state[depth];
  // banjo-nx (2026-10-19, CPU proposal 18): the draws' predication set once for the buffer, not around every draw:
  // only draws read it (ComputeViewport), and a nested run puts this one back when it ends.
  const u32 previous_predication = SetReplayPredicationLocked(predication);
  static_assert(d3d::kDeviceOffsetDepthStencil == d3d::kDeviceOffsetRenderTargets + 4 * sizeof(u32));
  static_assert(d3d::kDeviceOffsetDepthStencil + sizeof(u32) <= d3d::kDeviceSnapshotSize);
  constexpr u32 kTargetsOffset = d3d::kDeviceOffsetRenderTargets;
  constexpr u32 kTargetsBytes = 5 * sizeof(u32);
  constexpr u32 kWindowOffset = u32(offsetof(d3d::Device, m_WindowPacket));
  constexpr u32 kWindowBytes = sizeof(d3d::WindowPacket);
  constexpr u32 kVportOffset = u32(offsetof(d3d::Device, m_ValuesPacket) + offsetof(d3d::ValuesPacket, VportXScale));
  constexpr u32 kVportBytes = 6 * sizeof(u32);
  static uint64_t s_inherit_targets = 0;
  static uint64_t s_inherit_window = 0;
  static uint64_t s_inherit_vport = 0;
  auto any_nonzero_u32 = [](const u8 *p, size_t count) {
    u32 v = 0;
    for (size_t i = 0; i < count; ++i) {
      u32 w = 0;
      std::memcpy(&w, p + i * sizeof(u32), sizeof(u32));
      v |= w;
    }
    return v != 0;
  };
  const bool perf_on = timeshift::telemetry::g_perf_telemetry_on;
  uint64_t rt_apply_ticks = 0, rt_draw_ticks = 0, rt_clr_res_ticks = 0;
  static uint64_t s_replay_chain_seq = (1ull << 60);
  bool chain_valid = false;
  bool prev_restored_targets = false;
  bool prev_restored_window = false;
  bool prev_restored_vport = false;
  if (depth == 0) {
    ResetTextureStateChainLocked();
  }
  const bool run_has_targets = any_nonzero_u32(running + kTargetsOffset, 5);
  u32 run_win_br = 0;
  std::memcpy(&run_win_br, running + kWindowOffset + offsetof(d3d::WindowPacket, WindowScissorBR),
              sizeof(u32));
  u32 run_vpx = 0, run_vpy = 0;
  std::memcpy(&run_vpx, running + kVportOffset + 0 * sizeof(u32), sizeof(u32));
  std::memcpy(&run_vpy, running + kVportOffset + 2 * sizeof(u32), sizeof(u32));
  const bool run_has_vport = (run_vpx != 0 || run_vpy != 0);

  for (const Op &op : buffer.ops) {
    const uint64_t op_t0 = perf_on ? timeshift::telemetry::NowTicks() : 0;
    ApplyState(state, buffer.arena.data() + op.state, op.plain_dirty, op.vs_dirty, op.ps_dirty);
    vs_dirty |= op.vs_dirty;
    ps_dirty |= op.ps_dirty;

    // Inherit unset RT/DS, WindowPacket, and Viewport from the running device for worker command buffers.
    bool restored_targets = false;
    if (run_has_targets && !any_nonzero_u32(state + kTargetsOffset, 5)) {
      std::memcpy(state + kTargetsOffset, running + kTargetsOffset, kTargetsBytes);
      restored_targets = true;
      const uint64_t hit = ++s_inherit_targets;
      if (hit == 1 || hit == 5 || (timeshift::telemetry::g_verbose_log_on && (hit == 1000 || (hit % 50000) == 0))) {
        RGPU_INFO("[cmdbuf] inherited RT/DS from running device (hit={}, cb=0x{:08X}, depth={})",
                  hit, command_buffer_va, depth);
      }
    }

    bool restored_window = false;
    u8 saved_window[kWindowBytes];
    if (run_win_br != 0) {
      u32 state_win_br = 0;
      std::memcpy(&state_win_br, state + kWindowOffset + offsetof(d3d::WindowPacket, WindowScissorBR), sizeof(u32));
      if (state_win_br == 0) {
        std::memcpy(saved_window, state + kWindowOffset, kWindowBytes);
        std::memcpy(state + kWindowOffset, running + kWindowOffset, kWindowBytes);
        restored_window = true;
        const uint64_t hit = ++s_inherit_window;
        if (hit == 1 || hit == 5 || (timeshift::telemetry::g_verbose_log_on && (hit == 1000 || (hit % 50000) == 0))) {
          RGPU_INFO("[cmdbuf] inherited WindowPacket from running device (hit={}, cb=0x{:08X}, depth={})",
                    hit, command_buffer_va, depth);
        }
      }
    }

    bool restored_vport = false;
    u8 saved_vport[kVportBytes];
    if (run_has_vport) {
      u32 state_vpx = 0, state_vpy = 0;
      std::memcpy(&state_vpx, state + kVportOffset + 0 * sizeof(u32), sizeof(u32));
      std::memcpy(&state_vpy, state + kVportOffset + 2 * sizeof(u32), sizeof(u32));
      if (state_vpx == 0 && state_vpy == 0) {
        std::memcpy(saved_vport, state + kVportOffset, kVportBytes);
        std::memcpy(state + kVportOffset, running + kVportOffset, kVportBytes);
        restored_vport = true;
        const uint64_t hit = ++s_inherit_vport;
        if (hit == 1 || hit == 5 || (timeshift::telemetry::g_verbose_log_on && (hit == 1000 || (hit % 50000) == 0))) {
          RGPU_INFO("[cmdbuf] inherited Viewport from running device (hit={}, cb=0x{:08X}, depth={})",
                    hit, command_buffer_va, depth);
        }
      }
    }

    const uint64_t op_t1 = perf_on ? timeshift::telemetry::NowTicks() : 0;
    if (perf_on) rt_apply_ticks += op_t1 - op_t0;

    switch (op.kind) {
    case OpKind::Draw: {
      g_chain_hint.seq = ++s_replay_chain_seq;
      if (!chain_valid) {
        g_chain_hint.changed[0] = ~uint64_t(0);
        g_chain_hint.changed[1] = ~uint64_t(0);
      } else {
        g_chain_hint.changed[0] = op.plain_dirty << 18;
        g_chain_hint.changed[1] = op.plain_dirty >> 46;
        if (restored_targets != prev_restored_targets) {
          MarkChainRange(g_chain_hint.changed, kTargetsOffset, kTargetsOffset + kTargetsBytes - 1);
        }
        if (restored_window != prev_restored_window) {
          MarkChainRange(g_chain_hint.changed, kWindowOffset, kWindowOffset + kWindowBytes - 1);
        }
        if (restored_vport != prev_restored_vport) {
          MarkChainRange(g_chain_hint.changed, kVportOffset, kVportOffset + kVportBytes - 1);
        }
      }
      DrawCall call = op.call;
      if (op.up_vertices != kNone)
        call.up_vertices = buffer.arena.data() + op.up_vertices;
      if (op.up_indices != kNone)
        call.up_indices = buffer.arena.data() + op.up_indices;
      // The draw reads its inherited constants from the running device.
      const ReplayConstants constants{running, op.vs_set, op.ps_set, &vs_dirty, &ps_dirty, replay};
      DrawStateLocked(state, call, &constants);
      chain_valid = true;
      prev_restored_targets = restored_targets;
      prev_restored_window = restored_window;
      prev_restored_vport = restored_vport;
      if (perf_on) rt_draw_ticks += timeshift::telemetry::NowTicks() - op_t1;
      break;
    }
    case OpKind::Clear:
      g_chain_hint = {};
      chain_valid = false;
      ClearStateLocked(state, op.flags, op.has_rect ? &op.rect : nullptr, op.color, op.depth,
                       op.stencil);
      if (perf_on) rt_clr_res_ticks += timeshift::telemetry::NowTicks() - op_t1;
      break;
    case OpKind::Resolve:
      g_chain_hint = {};
      chain_valid = false;
      ResolveStateLocked(state, op.flags, op.has_rect ? &op.rect : nullptr, op.dest_texture,
                         op.has_dest_format ? &op.dest_format : nullptr, op.dest_x, op.dest_y,
                         op.dest_level, op.dest_slice, op.has_color ? op.color : nullptr,
                         op.depth, op.stencil);
      if (perf_on) rt_clr_res_ticks += timeshift::telemetry::NowTicks() - op_t1;
      break;
    case OpKind::Run:
      g_chain_hint = {};
      chain_valid = false;
      ResetTextureStateChainLocked();
      // The nested buffer runs on this op's state: complete its constants.
      // Idempotent: the inherited groups are rewritten on every run.
      MergeInherited(state, running, op.vs_set, kVertexShaderF);
      MergeInherited(state, running, op.ps_set, kPixelShaderF);
      Replay(state, buffers, op.command_buffer, depth + 1, predication & Predication(state));
      ResetTextureStateChainLocked();
      break;
    }

    const uint64_t op_t2 = perf_on ? timeshift::telemetry::NowTicks() : 0;
    if (restored_targets)
      std::memset(state + kTargetsOffset, 0, kTargetsBytes);
    if (restored_window)
      std::memcpy(state + kWindowOffset, saved_window, kWindowBytes);
    if (restored_vport)
      std::memcpy(state + kVportOffset, saved_vport, kVportBytes);
    if (perf_on) rt_apply_ticks += timeshift::telemetry::NowTicks() - op_t2;
  }
  g_chain_hint = {};
  if (depth == 0) {
    ResetTextureStateChainLocked();
  }
  {
    using namespace timeshift::telemetry;
    if (depth == 0) {
      g_prof_rt_replays.fetch_add(1, std::memory_order_relaxed);
    }
    g_prof_rt_ops.fetch_add(buffer.ops.size(), std::memory_order_relaxed);
    g_prof_rt_apply_ticks.fetch_add(rt_apply_ticks, std::memory_order_relaxed);
    g_prof_rt_draw_ticks.fetch_add(rt_draw_ticks, std::memory_order_relaxed);
    g_prof_rt_clr_res_ticks.fetch_add(rt_clr_res_ticks, std::memory_order_relaxed);
  }
  SetReplayPredicationLocked(previous_predication);
}

// The buffer and those it runs, nested up to kMaxRunDepth, with their pending
// Begin*Vertices data copied in. Requires g_record_mutex.
void CaptureBuffers(u32 command_buffer_va, u32 depth, BufferSet &buffers) {
  if (depth >= kMaxRunDepth || ContainsCaptured(buffers, command_buffer_va))
    return;
  if (!g_pending_vertices.empty()) {
    FlushPending([command_buffer_va](const PendingVertices &p) {
      return p.command_buffer == command_buffer_va;
    });
  }
  auto it = g_buffers.find(command_buffer_va);
  if (it == g_buffers.end() || !it->second)
    return;
  buffers.push_back({command_buffer_va, it->second});
  if (it->second->has_nested_run) {
    for (const Op &op : it->second->ops) {
      if (op.kind == OpKind::Run)
        CaptureBuffers(op.command_buffer, depth + 1, buffers);
    }
  }
}

} // namespace

bool IsRecordingCommandBuffer(u32 device_va) {
  return RecordingBuffer(device_va) != 0;
}

u32 RecordedOpCount(u32 device_va) {
  const u32 command_buffer = RecordingBuffer(device_va);
  if (!command_buffer)
    return 0;
  if (t_record_cache.device_va == device_va &&
      t_record_cache.command_buffer == command_buffer &&
      t_record_cache.generation == g_record_generation.load(std::memory_order_acquire) &&
      t_record_cache.buffer) {
    return u32(t_record_cache.buffer->ops.size());
  }
  std::lock_guard lock(g_record_mutex);
  auto it = g_buffers.find(command_buffer);
  return (it != g_buffers.end() && it->second) ? u32(it->second->ops.size()) : 0u;
}

void BeginRecording(u32 device_va, u32 command_buffer_va) {
  sa2::renut::BeginCbMarks(device_va);
  const uint64_t mt0 = timeshift::telemetry::NowTicks();
  std::lock_guard lock(g_record_mutex);
  FlushPending([command_buffer_va](const PendingVertices &p) {
    return p.command_buffer == command_buffer_va;
  });
  // A queued run may still hold the old recording.
  auto &slot = g_buffers[command_buffer_va];
  if (!slot || slot.use_count() > 1) {
    slot = NewBuffer();
  } else {
    slot->ops.clear();
    slot->arena.clear();
    slot->has_nested_run = false;
  }
  // BeginCommandBuffer marks the state the buffer does not inherit dirty.
  // (The shadow stays: a buffer's first op keeps every chunk anyway.)
  DeviceRecording &set = g_recording_devices[device_va];
  set.vs = 0;
  set.ps = 0;
  if (const auto *device = GuestPtr<const d3d::Device>(device_va)) {
    set.vs = u64(device->m_Pending[0]);
    set.ps = u64(device->m_Pending[1]);
  }
  t_record_cache = {device_va, command_buffer_va,
                    g_record_generation.load(std::memory_order_acquire), slot.get(), &set};
  t_cb_prof.mtx_ticks += timeshift::telemetry::NowTicks() - mt0;
}

void EndRecording(u32 device_va) {
  if (t_record_cache.device_va == device_va) {
    t_record_cache.command_buffer = 0;
    t_record_cache.buffer = nullptr;
  }
}

void RecordDraw(u32 device_va, const DrawCall &call, u32 up_vertex_bytes, u32 up_index_bytes) {
  HostCommandBuffer *buffer = nullptr;
  Op *op = NewOp(device_va, OpKind::Draw, &buffer);
  if (!op)
    return;
  op->call = call;
  op->call.up_vertices = nullptr;
  op->call.up_indices = nullptr;
  if (call.up_vertices)
    op->up_vertices = CopyIn(*buffer, call.up_vertices, up_vertex_bytes);
  if (call.up_indices)
    op->up_indices = CopyIn(*buffer, call.up_indices, up_index_bytes);
}

void RecordDeferredDraw(u32 device_va, const DrawCall &call, const u8 *scratch, u32 bytes,
                        const u8 *index_scratch, u32 index_bytes) {
  HostCommandBuffer *buffer = nullptr;
  Op *op = NewOp(device_va, OpKind::Draw, &buffer);
  if (!op)
    return;
  op->call = call;
  op->call.up_vertices = nullptr;
  op->call.up_indices = nullptr;
  const u32 command_buffer = RecordingBuffer(device_va);
  if (scratch && bytes)
    op->up_vertices = Reserve(*buffer, bytes);
  if (index_scratch && index_bytes)
    op->up_indices = Reserve(*buffer, index_bytes);
  std::lock_guard lock(g_record_mutex);
  if (scratch && bytes)
    g_pending_vertices.push_back({device_va, command_buffer, op->up_vertices, scratch, bytes});
  if (index_scratch && index_bytes)
    g_pending_vertices.push_back(
        {device_va, command_buffer, op->up_indices, index_scratch, index_bytes});
  SyncPendingCount();
}

void RecordClear(u32 device_va, u32 flags, const ClearRect *rect, const float color[4],
                 float depth, u32 stencil) {
  HostCommandBuffer *buffer = nullptr;
  Op *op = NewOp(device_va, OpKind::Clear, &buffer);
  if (!op)
    return;
  op->flags = flags;
  op->has_rect = rect != nullptr;
  if (rect)
    op->rect = *rect;
  std::memcpy(op->color, color, sizeof(op->color));
  op->depth = depth;
  op->stencil = stencil;
}

void RecordResolve(u32 device_va, u32 flags, const ClearRect *source_rect, u32 dest_texture_va,
                   i32 dest_x, i32 dest_y, u32 dest_level, u32 dest_slice,
                   const float clear_color[4], float clear_depth, u32 clear_stencil) {
  HostCommandBuffer *buffer = nullptr;
  Op *op = NewOp(device_va, OpKind::Resolve, &buffer);
  if (!op)
    return;
  op->flags = flags;
  op->has_rect = source_rect != nullptr;
  if (source_rect)
    op->rect = *source_rect;
  op->has_color = clear_color != nullptr;
  if (clear_color)
    std::memcpy(op->color, clear_color, sizeof(op->color));
  op->depth = clear_depth;
  op->stencil = clear_stencil;
  op->dest_texture = dest_texture_va;
  if (const auto *header = GuestPtr<const d3d::BaseTexture>(dest_texture_va)) {
    op->has_dest_format = true;
    op->dest_format = header->Format;
  }
  op->dest_x = dest_x;
  op->dest_y = dest_y;
  op->dest_level = dest_level;
  op->dest_slice = dest_slice;
}

void RecordRun(u32 device_va, u32 command_buffer_va) {
  HostCommandBuffer *buffer = nullptr;
  if (Op *op = NewOp(device_va, OpKind::Run, &buffer)) {
    op->command_buffer = command_buffer_va;
    buffer->has_nested_run = true;
  }
}

void FlushRecordedVertices(u32 device_va) {
  // sa2-nx (2026-10-20, sa2_renut_callbacks_fast): every hook calls this first; nothing pending (always so without
  // command buffers, SA2's case) needs no lock. g_pending_count is kept under g_record_mutex (SyncPendingCount).
  if (HookFastPathsOn() && g_pending_count.load(std::memory_order_acquire) == 0)
    return;
  std::lock_guard lock(g_record_mutex);
  FlushDevicePending(device_va);
}

struct RunCapture {
  std::vector<u8> running;  // the running device, whose constants the buffer inherits
  BufferSet buffers;
};
constexpr size_t kMaxFreeRuns = 64;
std::vector<std::unique_ptr<RunCapture>> g_free_runs;

std::shared_ptr<RunCapture> AcquireRunCapture() {
  std::unique_ptr<RunCapture> run;
  {
    std::lock_guard lock(g_free_mutex);
    if (!g_free_runs.empty()) {
      run = std::move(g_free_runs.back());
      g_free_runs.pop_back();
    }
  }
  if (!run) {
    run = std::make_unique<RunCapture>();
    run->running.resize(d3d::kDeviceSnapshotSize);
  } else {
    run->running.resize(d3d::kDeviceSnapshotSize);
    run->buffers.clear();
  }
  return std::shared_ptr<RunCapture>(run.release(), [](RunCapture *retired) {
    retired->buffers.clear();
    {
      std::lock_guard lock(g_free_mutex);
      if (g_free_runs.size() < kMaxFreeRuns) {
        g_free_runs.emplace_back(retired);
        return;
      }
    }
    delete retired;
  });
}

void QueueRunCommandBuffer(u32 device_va, u32 command_buffer_va) {
  FlushDeferredVertices(device_va);
  const u8 *device = GuestPtr<const u8>(device_va);
  if (!device)
    return;
  auto run = AcquireRunCapture();
  std::memcpy(run->running.data(), device, d3d::kDeviceSnapshotSize);
  {
    const uint64_t mt0 = timeshift::telemetry::NowTicks();
    std::lock_guard lock(g_record_mutex);
    CaptureBuffers(command_buffer_va, 0, run->buffers);
    t_cb_prof.mtx_ticks += timeshift::telemetry::NowTicks() - mt0;
  }
  render_thread::Queue([run, command_buffer_va] {
    const u8 *running = run->running.data();
    Replay(running, run->buffers, command_buffer_va, 0, Predication(running));
  });
}

void ReleaseCommandBuffer(u32 command_buffer_va) {
  std::lock_guard lock(g_record_mutex);
  if (g_buffers.erase(command_buffer_va)) {
    g_record_generation.fetch_add(1, std::memory_order_acq_rel);  // banjo-nx: NewOp's per-thread lookups
    for (size_t i = 0; i < g_pending_vertices.size();) {
      if (g_pending_vertices[i].command_buffer == command_buffer_va) {
        g_pending_vertices[i] = g_pending_vertices.back();
        g_pending_vertices.pop_back();
      } else {
        ++i;
      }
    }
    SyncPendingCount();
  }
}

CommandBufferMemory CommandBufferMemoryUsage() {
  CommandBufferMemory usage;
  {
    std::lock_guard lock(g_record_mutex);
    for (const auto &[va, buffer] : g_buffers) {
      if (buffer) {
        usage.recorded_bytes += CapacityBytes(*buffer);
        ++usage.recorded;
      }
    }
  }
  {
    std::lock_guard lock(g_free_mutex);
    usage.spare_bytes = g_free_bytes;
    usage.spare = g_free_buffers.size();
  }
  usage.live = g_live_buffers.load(std::memory_order_relaxed);
  return usage;
}

} // namespace renut::gpu

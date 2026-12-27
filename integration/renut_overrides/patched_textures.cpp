/**
 * @file    gpu/render/textures.cpp
 */
#include "renut_engine/gpu/render/textures.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <xxhash.h>

#include "renut_engine/gpu/banjo_renut_tuning.h"
#if defined(TIMESHIFT_RECOMP)
#include "perf_breakdown.h"
#endif

#include <plume_render_interface.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/gpu_profile.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/graphics_options.h"
#include "renut_engine/gpu/backend/video.h"
#include "jc2_memexport_tex.h"
#include "export_tex_untile_cs.deko3d.h"

#include <rex/cvar.h>

REXCVAR_DECLARE(bool, sa2_renut_direct_resolve_mips);  // sa2-nx (2026-10-28): render/draw.cpp

namespace renut::gpu {

int Jc2SrgbTexturesMode();
bool Jc2SrgbRtOn();
bool ColourMaterialiseLocked(HostTexture &d);
uint32_t ColourHandOverSlotSrgbLocked(HostTexture &d, const plume::RenderComponentMapping &mapping,
                                      BindEffects *fx, plume::RenderFormat want_fmt);
bool AnyPendingTextureExportBoundsLocked(u32 &min_base, u32 &max_end);
extern uint64_t g_static_texture_epoch;
void ResetJc2ShadowOffPrimed();

namespace {

// Fetch constant bits that describe the texture data (not sampling).
constexpr u32 kDescMask[6] = {
    0xFFC003FFu,  // type, signs, pitch, tiled (not clamp modes)
    0xFFFFF7FFu,  // format, endian, stacked, base address (not ClampPolicy bit 11)
    0xFFFFFFFFu,  // size
    0x0007FFFFu,  // number format, swizzle, exponent adjust (not filters)
    0x000003FCu,  // mip min/max level (bits 2..9, not vol filters 0..1) to track streaming mip updates
    0xFFFFFE00u,  // dimension, packed mips, mip address (not border color)
};

constexpr uint32_t kMaxTextureSize = 8192;

std::unordered_map<u32, std::unique_ptr<HostTexture>> g_textures;

// Recent g_textures entries by VA: BindTextureLocked looks up every texture
// of every draw. The map's nodes stay put until erased (ReleaseHostTextureLocked
// drops the entry here first).
struct TextureMemo {
  u32 va = 0;
  std::unique_ptr<HostTexture> *slot = nullptr;
};
constexpr u32 kTextureMemoBits = 10;
TextureMemo g_texture_memo[1u << kTextureMemoBits];

TextureMemo &TextureMemoFor(u32 texture_va) {
  return g_texture_memo[(texture_va * 0x9E3779B1u) >> (32 - kTextureMemoBits)];
}

// g_textures[texture_va], through the memo.
std::unique_ptr<HostTexture> &TextureSlot(u32 texture_va) {
  TextureMemo &memo = TextureMemoFor(texture_va);
  if (memo.slot && memo.va == texture_va)
    return *memo.slot;
  auto &slot = g_textures[texture_va];
  memo = {texture_va, &slot};
  return slot;
}
// Depth resolve destinations with guest words, by base address (4 KB pages).
std::unordered_map<u32, HostTexture *> g_depth_words;
// The last resolve destination into each base address (4 KB pages): D3D
// textures are views of memory, and a game may resolve through one header and
// sample the same memory through another.
std::unordered_map<u32, HostTexture *> g_resolve_targets;
uint64_t g_resolve_bloom[4] = {};

inline u32 ResolveBloomBit(u32 base_page) {
  return ((base_page * 0x9E3779B1u) >> 24) & 255u;
}
inline void MarkResolveBloom(u32 base_page) {
  const u32 bit = ResolveBloomBit(base_page);
  g_resolve_bloom[bit >> 6] |= uint64_t(1) << (bit & 63u);
}
void RebuildResolveBloom() {
  std::memset(g_resolve_bloom, 0, sizeof(g_resolve_bloom));
  for (const auto &[page, ptr] : g_resolve_targets) {
    if (ptr)
      MarkResolveBloom(page);
  }
}
std::unordered_map<uint64_t, uint32_t> g_samplers;  // sampler key -> slot
std::vector<std::unique_ptr<plume::RenderSampler>> g_sampler_objects;
uint64_t g_frame = 1;

// Resources D3D::UnlockResource was called on since the last bind that
// looked (NoteTextureUnlocked; any thread, hence the lock of its own).
std::mutex g_unlocked_mutex;
std::vector<u32> g_unlocked;

// The bindless table filling up (past kEvictPressureSlots of its slots), or
// video memory nearing the budget the OS gives the process (past
// kEvictMemoryShare of it): host textures not bound or resolved into for
// kEvictIdleFrames go, checked every kEvictCheckFrames, and are made again
// from guest memory if bound later. Resolve destinations hold what only the
// GPU has and wait kEvictIdleGpuFrames. The section pools' textures normally
// go with their memory (ReleaseHostTexturesInMemoryLocked); this catches
// whatever else piles up: at 4K, resolve destinations of levels played
// earlier (2.2 GB of them after a few levels, 2026-10-15), while past the
// budget the OS moves allocations out to system memory and the frame rate
// sinks until it frees them.
constexpr uint64_t kEvictCheckFrames = 120;
constexpr uint64_t kEvictIdleFrames = 600;
constexpr uint64_t kEvictIdleGpuFrames = 3600;
constexpr uint32_t kEvictPressureSlots = kTextureDescriptorCount * 3 / 4;
constexpr double kEvictMemoryShare = 0.85;

// Linear textures (see BindTextureLocked): how often a lock-driven texture
// is checked for writes that went around an unlock, and a dynamic one for
// having stopped changing; how long after an unlock the content is watched;
// and how many checks in a row must see a change to make a texture dynamic.
constexpr uint64_t kLinearVerifyFrames = 30;
constexpr uint64_t kUnlockWatchFrames = 8;
constexpr uint32_t kDynamicChanges = 2;

struct ExportTexUntilePush {
  uint32_t src_offset;
  uint32_t dst_offset;
  uint32_t words_per_row;
  uint32_t height;
  uint32_t pitch_blocks;
  uint32_t x_blocks;
  uint32_t y_blocks;
  uint32_t dst_row_pitch;
  uint32_t flags;
  uint32_t piece_count;
  uint32_t pad0;
  uint32_t pad1;
  uint32_t pieces[4][4];
};
static_assert(sizeof(ExportTexUntilePush) == 112);

struct ExportTexPipelineState {
  std::unique_ptr<plume::RenderPipelineLayout> layout;
  std::unique_ptr<plume::RenderShader> cs;
  std::unique_ptr<plume::RenderPipeline> pipeline;
  bool init_attempted = false;
  static constexpr uint32_t kSrcSlots = kFramesInFlight + 1;  // 0..1 memexport, 2 assembled
  std::unique_ptr<plume::RenderDescriptorSet> sets[kSrcSlots][kFramesInFlight];
  const plume::RenderBuffer *set_src[kSrcSlots][kFramesInFlight] = {};
  const plume::RenderBuffer *set_dst[kSrcSlots][kFramesInFlight] = {};
  std::unique_ptr<plume::RenderBuffer> staging[kFramesInFlight];
  uint64_t staging_capacity[kFramesInFlight] = {};
  uint64_t staging_used[kFramesInFlight] = {};
  std::unique_ptr<plume::RenderBuffer> assembled[kFramesInFlight];
  uint64_t assembled_capacity[kFramesInFlight] = {};
  uint64_t assembled_used[kFramesInFlight] = {};
};

ExportTexPipelineState &ExpTex() {
  static auto *state = new ExportTexPipelineState();
  return *state;
}

std::unordered_map<const HostTexture *, uint64_t> &ExportTextureSeqMap() {
  static auto *m = new std::unordered_map<const HostTexture *, uint64_t>();
  return *m;
}

bool EnsureExportTexPipelineLocked() {
  auto &exp = ExpTex();
  if (exp.pipeline)
    return true;
  if (exp.init_attempted)
    return false;
  exp.init_attempted = true;
  plume::RenderDevice *device = Video::Device();
  if (!device)
    return false;

  plume::RenderDescriptorSetBuilder buf_set;
  buf_set.begin();
  buf_set.addReadWriteByteAddressBuffer(0, 2);
  buf_set.end();

  plume::RenderPipelineLayoutBuilder layout;
  layout.begin(false, false);
  layout.addDescriptorSet(buf_set);
  layout.addPushConstant(0, 1, sizeof(ExportTexUntilePush), plume::RenderShaderStageFlag::COMPUTE);
  layout.end();
  exp.layout = layout.create(device);

  HostShaderBlob blob{};
  blob.deko3d = g_export_tex_untile_cs_deko3d;
  blob.deko3d_size = sizeof(g_export_tex_untile_cs_deko3d);
  exp.cs = CreateHostShader(device, blob, "export_tex_untile_cs");
  if (exp.layout && exp.cs) {
    exp.pipeline = device->createComputePipeline(plume::RenderComputePipelineDesc(
        exp.layout.get(), exp.cs.get(), 32, 2, 1));
  }
  if (!exp.pipeline) {
    RGPU_WARN("Export texture untile compute pipeline creation failed; falling back to CPU wait");
    return false;
  }
  exp.pipeline->setName("renut export tex untile");
  return true;
}

bool EnsureExportStorageBufferLocked(std::unique_ptr<plume::RenderBuffer> &buf,
                                     uint64_t &capacity, uint64_t needed_bytes,
                                     const char *name) {
  if (buf && capacity >= needed_bytes)
    return true;
  uint64_t grown = std::max<uint64_t>(capacity * 2, 4u << 20);
  while (grown < needed_bytes)
    grown *= 2;
  if (buf)
    Video::RetireLocked(std::move(buf));
  buf = Video::Device()->createBuffer(
      plume::RenderBufferDesc::DefaultBuffer(grown, StorageBufferFlags()));
  capacity = buf ? grown : 0;
  if (buf)
    buf->setName(name);
  return buf != nullptr;
}

uint32_t ComputeTextureMipLevels(const TextureFetch &fetch, uint32_t width, uint32_t height, uint32_t depth) {
  const u32 largest = std::max({width, height, fetch.Dimension() == TextureDimension::Tex3D ? depth : 1u});
  const u32 size_levels = 32 - u32(std::countl_zero(largest));
  const u32 border = fetch.Border() ? 1 : 0;
  const u32 pow2_w = 1u << (border + (32 - u32(std::countl_zero(std::max(1u, width - 2 * border - 1)))));
  const u32 pow2_h = 1u << (border + (32 - u32(std::countl_zero(std::max(1u, height - 2 * border - 1)))));
  const bool packed_base = fetch.PackedMips() && (pow2_w <= 16 || pow2_h <= 16);
  const u32 max_mip_level = fetch.MaxMipLevel();
  const bool has_level1 = GetTextureLevelLayout(fetch, 1).page != 0;
  const bool has_mips = has_level1 && ((fetch.MipPage() != 0) || packed_base || (fetch.PackedMips() && max_mip_level > 0));
  const u32 target_levels = max_mip_level > 0 ? std::min(max_mip_level + 1, size_levels) : size_levels;
  return (!has_mips || target_levels <= 1) ? 1 : target_levels;
}

bool UpdateTextureFromExportLocked(HostTexture &t, const TextureFetch &fetch,
                                   uint32_t base_addr, uint32_t base_size,
                                   const std::vector<TextureExportPiece> &pieces,
                                   bool fully_covered) {
  if (!EnsureExportTexPipelineLocked() || pieces.empty())
    return false;
  auto &s = State();
  plume::RenderCommandList *cmd = s.command_list;
  if (!cmd || !t.texture || t.mip_levels != 1 || t.stacked || t.depth != 1 ||
      t.dimension != TextureDimension::Tex2D || t.info.conversion != TexelConversion::Copy) {
    return false;
  }

  const uint32_t gbpb = t.info.guest_block_bytes;
  if (gbpb != t.info.host_block_bytes || (gbpb != 2 && gbpb != 4 && gbpb != 8 && gbpb != 16))
    return false;
  const uint32_t bs = t.info.block_size;
  const uint32_t blocks_w = (t.width + bs - 1) / bs;
  const uint32_t blocks_h = (t.height + bs - 1) / bs;
  const uint32_t row_bytes = blocks_w * gbpb;
  if ((row_bytes & 3u) != 0)
    return false;

  const TextureLevelLayout layout = GetTextureLevelLayout(fetch, 0);
  if (!layout.page)
    return false;
  if (gbpb == 2 && (layout.tail_x_blocks & 1u) != 0)
    return false;

  u32 bw = 1, bh = 1;
  FormatBlockSize(fetch.Format(), bw, bh);
  const uint32_t row_align = t.info.decoded_blocks ? 256u * bs : 256u;
  const uint32_t row_pitch = (row_bytes + row_align - 1) / row_align * row_align;
  const uint64_t dst_bytes = uint64_t(row_pitch) * blocks_h;
  if (!dst_bytes)
    return false;

  auto &exp = ExpTex();
  const uint32_t cur = s.frame;

  // Determine whether the full range lives contiguously inside one memexport buffer,
  // or across <= 4 pieces in the same memexport buffer (zero-copy direct read).
  bool single_contiguous = fully_covered && pieces[0].target_offset == 0;
  bool same_slot_direct = fully_covered && pieces.size() <= 4;
  for (size_t i = 1; i < pieces.size(); ++i) {
    if (pieces[i].slot != pieces[0].slot) {
      single_contiguous = false;
      same_slot_direct = false;
      break;
    }
    if (pieces[i].target_offset != pieces[i - 1].target_offset + pieces[i - 1].size ||
        pieces[i].src_offset != pieces[i - 1].src_offset + pieces[i - 1].size) {
      single_contiguous = false;
    }
  }

  plume::RenderBuffer *src_buf = nullptr;
  uint64_t src_base_offset = 0;
  uint32_t src_idx = 0;
  bool restores_export_barriers = false;
  plume::RenderBuffer *touched_exports[kFramesInFlight] = {};
  uint32_t touched_count = 0;

  if (single_contiguous || same_slot_direct) {
    src_buf = GetMemExportBufferLocked(pieces[0].slot);
    if (!src_buf)
      return false;
    src_base_offset = single_contiguous ? pieces[0].src_offset : 0ull;
    src_idx = pieces[0].slot;
  } else {
    uint64_t &aused = exp.assembled_used[cur];
    uint64_t aoff = (aused + 255ull) & ~255ull;
    if (!exp.assembled[cur] || aoff + base_size > exp.assembled_capacity[cur]) {
      if (!EnsureExportStorageBufferLocked(exp.assembled[cur], exp.assembled_capacity[cur],
                                           base_size, "renut export tex assembled")) {
        return false;
      }
      aused = 0;
      aoff = 0;
    }
    plume::RenderBuffer *abuf = exp.assembled[cur].get();

    bool slot_seen[kFramesInFlight] = {};
    plume::RenderBufferBarrier copy_barriers[kFramesInFlight + 1];
    uint32_t barrier_n = 0;
    copy_barriers[barrier_n++] = plume::RenderBufferBarrier(abuf, plume::RenderBufferAccess::WRITE);
    for (const TextureExportPiece &p : pieces) {
      if (p.slot < kFramesInFlight && !slot_seen[p.slot]) {
        slot_seen[p.slot] = true;
        if (plume::RenderBuffer *mb = GetMemExportBufferLocked(p.slot)) {
          touched_exports[touched_count++] = mb;
          copy_barriers[barrier_n++] = plume::RenderBufferBarrier(mb, plume::RenderBufferAccess::READ);
        }
      }
    }
    cmd->barriers(plume::RenderBarrierStage::COPY, copy_barriers, barrier_n);

    if (!fully_covered) {
      const uint8_t *guest = GuestPhysicalPtr<const uint8_t>(base_addr);
      if (!guest)
        return false;
      uint32_t cursor = 0;
      for (const TextureExportPiece &p : pieces) {
        if (p.target_offset > cursor) {
          const uint32_t gap = p.target_offset - cursor;
          UploadAllocation seed = Video::UploadsLocked().Allocate(gap, 256);
          if (!seed)
            return false;
          std::memcpy(seed.cpu, guest + cursor, gap);
          cmd->copyBufferRegion(plume::RenderBufferReference(abuf, aoff + cursor), seed.ref, gap);
        }
        cursor = p.target_offset + p.size;
      }
      if (cursor < base_size) {
        const uint32_t gap = base_size - cursor;
        UploadAllocation seed = Video::UploadsLocked().Allocate(gap, 256);
        if (!seed)
          return false;
        std::memcpy(seed.cpu, guest + cursor, gap);
        cmd->copyBufferRegion(plume::RenderBufferReference(abuf, aoff + cursor), seed.ref, gap);
      }
    }
    for (const TextureExportPiece &p : pieces) {
      plume::RenderBuffer *mb = GetMemExportBufferLocked(p.slot);
      if (!mb)
        return false;
      cmd->copyBufferRegion(plume::RenderBufferReference(abuf, aoff + p.target_offset),
                            plume::RenderBufferReference(mb, p.src_offset), p.size);
    }

    aused = aoff + base_size;
    src_buf = abuf;
    src_base_offset = aoff;
    src_idx = ExportTexPipelineState::kSrcSlots - 1;
    restores_export_barriers = true;
  }

  uint64_t &used = exp.staging_used[cur];
  uint64_t dst_offset = (used + 255ull) & ~255ull;
  if (!exp.staging[cur] || dst_offset + dst_bytes > exp.staging_capacity[cur]) {
    if (!EnsureExportStorageBufferLocked(exp.staging[cur], exp.staging_capacity[cur],
                                         dst_bytes, "renut export tex staging")) {
      return false;
    }
    used = 0;
    dst_offset = 0;
  }
  plume::RenderBuffer *dst_buf = exp.staging[cur].get();

  if (!exp.sets[src_idx][cur] ||
      exp.set_src[src_idx][cur] != src_buf ||
      exp.set_dst[src_idx][cur] != dst_buf) {
    Video::RetireLocked(std::move(exp.sets[src_idx][cur]));
    plume::RenderDescriptorSetBuilder buf_set;
    buf_set.begin();
    buf_set.addReadWriteByteAddressBuffer(0, 2);
    buf_set.end();
    exp.sets[src_idx][cur] = buf_set.create(s.device.get());
    if (!exp.sets[src_idx][cur])
      return false;
    exp.sets[src_idx][cur]->setBuffer(0, src_buf);
    exp.sets[src_idx][cur]->setBuffer(1, dst_buf);
    exp.set_src[src_idx][cur] = src_buf;
    exp.set_dst[src_idx][cur] = dst_buf;
  }

  const uint32_t bpb_log2 = uint32_t(std::countr_zero(gbpb));
  const uint32_t words_per_row = row_bytes >> 2;
  ExportTexUntilePush push{};
  push.src_offset = uint32_t(src_base_offset + layout.offset);
  push.dst_offset = uint32_t(dst_offset);
  push.words_per_row = words_per_row;
  push.height = blocks_h;
  push.pitch_blocks = layout.pitch_texels / bw;
  push.x_blocks = layout.tail_x_blocks;
  push.y_blocks = layout.tail_y_blocks;
  push.dst_row_pitch = row_pitch;
  push.flags = (bpb_log2 & 7u) | ((fetch.Endian() & 3u) << 3) | (fetch.Tiled() ? (1u << 5) : 0u);
  if (!single_contiguous && same_slot_direct) {
    push.piece_count = uint32_t(pieces.size());
    for (size_t i = 0; i < pieces.size(); ++i) {
      push.pieces[i][0] = pieces[i].target_offset;
      push.pieces[i][1] = pieces[i].target_offset + pieces[i].size;
      push.pieces[i][2] = pieces[i].src_offset;
      push.pieces[i][3] = 0u;
    }
  }

  static const uint32_t kProfileLabel = gpu_profile::Label("export texture untile");
  gpu_profile::Mark(s, kProfileLabel);

  plume::RenderBufferBarrier comp_barriers[kFramesInFlight + 2];
  uint32_t comp_n = 0;
  comp_barriers[comp_n++] = plume::RenderBufferBarrier(
      src_buf, restores_export_barriers ? plume::RenderBufferAccess::READ : plume::RenderBufferAccess::WRITE);
  comp_barriers[comp_n++] = plume::RenderBufferBarrier(dst_buf, plume::RenderBufferAccess::WRITE);
  if (restores_export_barriers) {
    for (uint32_t ti = 0; ti < touched_count; ++ti) {
      comp_barriers[comp_n++] = plume::RenderBufferBarrier(
          touched_exports[ti], plume::RenderBufferAccess::WRITE);
    }
  }
  cmd->barriers(plume::RenderBarrierStage::COMPUTE, comp_barriers, comp_n);
  cmd->setComputePipelineLayout(exp.layout.get());
  cmd->setPipeline(exp.pipeline.get());
  cmd->setComputeDescriptorSet(exp.sets[src_idx][cur].get(), 0);
  cmd->setComputePushConstants(0, &push, 0, sizeof(push));
  cmd->dispatch((words_per_row + 31u) / 32u, (blocks_h + 1u) / 2u, 1);

  const plume::RenderBufferBarrier copy_buf_barrier(dst_buf, plume::RenderBufferAccess::READ);
  const plume::RenderTextureBarrier copy_tex_barrier(t.texture.get(), plume::RenderTextureLayout::COPY_DEST);
  cmd->barriers(plume::RenderBarrierStage::COPY, &copy_buf_barrier, 1, &copy_tex_barrier, 1);
  t.layout = plume::RenderTextureLayout::COPY_DEST;

  const uint32_t copy_w = std::min(blocks_w * bs, std::max(1u, t.alloc_width));
  const uint32_t copy_h = std::min(blocks_h * bs, std::max(1u, t.alloc_height));
  const uint32_t row_texels = row_pitch / t.info.host_block_bytes * bs;
  const bool vulkan = UsesVulkanBindings();
  cmd->copyTextureRegion(
      plume::RenderTextureCopyLocation::Subresource(t.texture.get(), 0, 0),
      plume::RenderTextureCopyLocation::PlacedFootprint(
          dst_buf, t.info.host, vulkan ? copy_w : blocks_w * bs,
          vulkan ? copy_h : blocks_h * bs, 1, row_texels, dst_offset),
      0, 0, 0, nullptr);

  used = dst_offset + dst_bytes;
  InvalidateBoundAfterComputeLocked();
  return true;
}

uint32_t NullSlot(TextureDimension dimension) {
  switch (dimension) {
  case TextureDimension::Tex3D:
    return kNullTexture3DSlot;
  case TextureDimension::Cube:
    return kNullTextureCubeSlot;
  default:
    return kNullTextureSlot;
  }
}

// Host dimension the shaders sample it as: stacked 2D arrays go through the
// 3D table, like tfetch3D reads them.
TextureDimension HostDimension(const TextureFetch &fetch) {
  if (fetch.Dimension() == TextureDimension::Tex2D && fetch.Stacked())
    return TextureDimension::Tex3D;
  if (fetch.Dimension() == TextureDimension::Tex1D)
    return TextureDimension::Tex2D;
  return fetch.Dimension();
}

// Host layers of a stacked texture: a 2D array view takes two at least.
uint32_t StackedLayers(const HostTexture &t) {
  return std::max(t.depth, 2u);
}

u32 FormatComponentCount(GpuTextureFormat format) {
  using T = GpuTextureFormat;
  switch (format) {
  case T::Fmt8:
  case T::Fmt8_A:
  case T::Fmt8_B:
  case T::Fmt16:
  case T::Fmt16_Expand:
  case T::FmtDXT5A:
    return 1;
  case T::Fmt8_8:
  case T::Fmt16_16:
  case T::Fmt16_16_Expand:
  case T::FmtDXN:
  case T::FmtCTX1:
    return 2;
  case T::Fmt11_11_10:
  case T::Fmt11_11_10_As16_16_16_16:
  case T::Fmt10_11_11:
  case T::Fmt10_11_11_As16_16_16_16:
    return 3;
  default:
    return 4;
  }
}

bool AllSigned(const TextureFetch &fetch) {
  const u32 count = FormatComponentCount(fetch.Format());
  bool any_signed = false;
  bool any_unsigned = false;
  for (u32 c = 0; c < count; ++c) {
    if (fetch.Sign(c) == TextureSign::Signed) {
      any_signed = true;
    } else {
      any_unsigned = true;
    }
  }
  if (any_signed && any_unsigned) {
    static uint32_t mixed_sign_logs = 0;
    if (mixed_sign_logs < 16) {
      ++mixed_sign_logs;
      RGPU_INFO("[texture-sign] mixed component signs fmt={} signs=({},{},{},{})",
                u32(fetch.Format()), u32(fetch.Sign(0)), u32(fetch.Sign(1)),
                u32(fetch.Sign(2)), u32(fetch.Sign(3)));
    }
  }
  return any_signed && !any_unsigned;
}

bool FetchHasGammaSign(const TextureFetch &fetch) {
  if (!IsDeko3D() || AllSigned(fetch))
    return false;
  return fetch.Sign(0) == TextureSign::Gamma || fetch.Sign(1) == TextureSign::Gamma ||
         fetch.Sign(2) == TextureSign::Gamma;
}

bool WantsSrgb(const TextureFetch &fetch) {
  const int mode = Jc2SrgbTexturesMode();
  if (mode == 0 || !IsDeko3D() || AllSigned(fetch))
    return false;
  if (!(fetch.Sign(0) == TextureSign::Gamma || fetch.Sign(1) == TextureSign::Gamma ||
        fetch.Sign(2) == TextureSign::Gamma))
    return false;
  if (mode == 1)
    return true;
  if (mode == 2)
    return fetch.Tiled();
  if (mode == 3) {
    const GpuTextureFormat fmt = fetch.Format();
    return fmt == GpuTextureFormat::FmtDXT1 || fmt == GpuTextureFormat::FmtDXT1_As16_16_16_16 ||
           fmt == GpuTextureFormat::FmtDXT2_3 || fmt == GpuTextureFormat::FmtDXT2_3_As16_16_16_16 ||
           fmt == GpuTextureFormat::FmtDXT4_5 || fmt == GpuTextureFormat::FmtDXT4_5_As16_16_16_16;
  }
  return false;
}

plume::RenderFormat ApplySrgbFormat(plume::RenderFormat base, bool want_srgb) {
  using F = plume::RenderFormat;
  if (want_srgb) {
    switch (base) {
    case F::R8G8B8A8_UNORM: return F::R8G8B8A8_TYPELESS;
    case F::BC1_UNORM: return F::BC1_UNORM_SRGB;
    case F::BC2_UNORM: return F::BC2_UNORM_SRGB;
    case F::BC3_UNORM: return F::BC3_UNORM_SRGB;
    case F::BC7_UNORM: return F::BC7_UNORM_SRGB;
    default: return base;
    }
  }
  switch (base) {
  case F::R8G8B8A8_TYPELESS: return F::R8G8B8A8_UNORM;
  case F::BC1_UNORM_SRGB: return F::BC1_UNORM;
  case F::BC2_UNORM_SRGB: return F::BC2_UNORM;
  case F::BC3_UNORM_SRGB: return F::BC3_UNORM;
  case F::BC7_UNORM_SRGB: return F::BC7_UNORM;
  default: return base;
  }
}

plume::RenderSwizzle ViewSwizzle(uint32_t component) {
  switch (component) {
  case 0:
    return plume::RenderSwizzle::R;
  case 1:
    return plume::RenderSwizzle::G;
  case 2:
    return plume::RenderSwizzle::B;
  case 3:
    return plume::RenderSwizzle::A;
  case 4:
    return plume::RenderSwizzle::ZERO;
  default:
    return plume::RenderSwizzle::ONE;
  }
}

// Host formats with a single component.
bool SingleComponent(plume::RenderFormat format) {
  using F = plume::RenderFormat;
  switch (format) {
  case F::R8_UNORM:
  case F::R8_SNORM:
  case F::R16_UNORM:
  case F::R16_SNORM:
  case F::R16_FLOAT:
  case F::R32_FLOAT:
  case F::R32_UINT:
  case F::BC4_UNORM:
  case F::BC4_SNORM:
    return true;
  default:
    return false;
  }
}

// The view mapping of a fetch constant swizzle: which stored component each
// shader component reads (0-3 XYZW, 4 zero, 5 one), with X and Z exchanged
// for content stored so (swap_red_blue, see Create). A one-component format
// fetches its value in every component: the game's depth restore
// (ps_beb4ddc38d3b2df5) writes the W of a depth resolve fetched with the
// identity swizzle as its depth, where a host view has 1.
plume::RenderComponentMapping SwizzleMapping(u32 swizzle, bool swap_red_blue,
                                             plume::RenderFormat format) {
  const bool single = SingleComponent(format);
  auto component = [&](uint32_t c) {
    uint32_t source = (swizzle >> (c * 3)) & 7;
    if (single && source < 4)
      source = 0;
    else if (swap_red_blue && (source == 0 || source == 2))
      source ^= 2;
    return ViewSwizzle(source);
  };
  return plume::RenderComponentMapping(component(0), component(1), component(2), component(3));
}

// The bindless slot of 't' seen through 'swizzle' (and sRGB format flag): its own view's when that is
// what it was made with, else a view made for it (kept with 't').
uint32_t SlotForSwizzle(HostTexture &t, u32 swizzle, bool want_srgb = false) {
  const plume::RenderFormat want_fmt = ApplySrgbFormat(t.host_format, want_srgb);
  if ((swizzle == t.view_swizzle && want_fmt == t.view_desc.format) || !t.texture)
    return t.slot;
  const u32 key = (swizzle & 0xFFFu) | (want_srgb ? 0x1000u : 0u);
  for (const HostTexture::SwizzleView &v : t.swizzle_views) {
    if (v.swizzle == key)
      return v.slot;
  }
  plume::RenderTextureViewDesc desc = t.view_desc;
  desc.format = want_fmt;
  desc.componentMapping = SwizzleMapping(swizzle, t.view_swap_red_blue, t.host_format);
  HostTexture::SwizzleView v;
  v.swizzle = key;
  v.view = t.texture->createTextureView(desc);
  if (!v.view)
    return t.slot;
  v.slot = Video::AllocateTextureSlotLocked();
  if (v.slot == kInvalidDescriptor) {
    Video::RetireLocked(std::move(v.view));
    return t.slot;
  }
  Video::SetTextureSlotLocked(v.slot, t.texture.get(), v.view.get());
  t.swizzle_views.push_back(std::move(v));
  return t.swizzle_views.back().slot;
}

// Where a texture's guest data is depends only on the fetch constant bits in
// t.desc, so it is worked out once per texture.
void KnowGuestExtent(const TextureFetch &fetch, HostTexture &t) {
  if (!t.sample_known) {
    TextureGuestExtent(fetch, t.sample_pages, t.sample_sizes);
    t.sample_known = true;
  }
}

// The ends SampleHash reads of a region, and the spans between them.
constexpr uint32_t kSampleEndBytes = 64;
constexpr uint32_t kSampleProbes = 8;
constexpr uint32_t kSampleProbeBytes = 64;

// Cheap content fingerprint of a tiled texture: the first and last 256 bytes
// of the base level and of the mip chain, and spans spread through each. The
// game streams textures into memory another one used, with the same header
// (format, size, address): masks that are white at the edges (the hill's
// blend mask after the clearing's ring stencil) have the same ends, so the
// ends alone kept the old texture. Every bound texture is checked each frame
// and its guest memory is mostly out of the cache, so the cost is the lines
// read: eight spans, gathered and hashed at once. (32 spans hashed one at a
// time were a tenth of the render thread.)
uint64_t SampleHash(const TextureFetch &fetch, HostTexture &t) {
#if defined(TIMESHIFT_RECOMP) && TIMESHIFT_DETAILED_TELEMETRY
  timeshift::telemetry::ScopedTick tex_sample_tick(timeshift::telemetry::g_tex_ticks_sample);
#endif
  KnowGuestExtent(fetch, t);
  alignas(64) uint8_t gathered[2 * (2 * kSampleEndBytes + kSampleProbes * kSampleProbeBytes) + 160];
  uint32_t at = 0;

  // Include masked descriptor dwords so sampler filter/clamp/aniso state never forces re-uploads.
  u32 masked_desc[6];
  for (int i = 0; i < 6; ++i)
    masked_desc[i] = fetch.dword[i] & kDescMask[i];
  std::memcpy(gathered + at, masked_desc, sizeof(masked_desc));
  at += sizeof(masked_desc);

  const uint8_t *sample_ptrs[2] = {nullptr, nullptr};
  for (u32 i = 0; i < 2; ++i) {
    const uint32_t page = t.sample_pages[i], size = t.sample_sizes[i];
    if (!page || !size)
      continue;
    const auto *data = GuestPhysicalPtr<const uint8_t>(page << 12);
    sample_ptrs[i] = data;
    if (!data)
      continue;
    const uint32_t n = std::min<uint32_t>(size, kSampleEndBytes);
    for (uint32_t off = 0; off < n; off += 64) {
      __builtin_prefetch(data + off, 0, 0);
      __builtin_prefetch(data + size - n + off, 0, 0);
    }
    if (size > 2 * n + kSampleProbeBytes) {
      const uint32_t span = size - 2 * n - kSampleProbeBytes;
      for (uint32_t p = 1; p <= kSampleProbes; ++p) {
        const uint32_t offset = n + uint32_t(uint64_t(span) * p / (kSampleProbes + 1));
        __builtin_prefetch(data + offset, 0, 0);
      }
    }
  }

  for (u32 i = 0; i < 2; ++i) {
    const uint8_t *data = sample_ptrs[i];
    const uint32_t size = t.sample_sizes[i];
    if (!data || !size)
      continue;
    const uint32_t n = std::min<uint32_t>(size, kSampleEndBytes);
    std::memcpy(gathered + at, data, n);
    std::memcpy(gathered + at + n, data + size - n, n);
    at += 2 * n;
    if (size > 2 * n + kSampleProbeBytes) {
      const uint32_t span = size - 2 * n - kSampleProbeBytes;
      for (uint32_t p = 1; p <= kSampleProbes; ++p) {
        const uint32_t offset = n + uint32_t(uint64_t(span) * p / (kSampleProbes + 1));
        std::memcpy(gathered + at, data + offset, kSampleProbeBytes);
        at += kSampleProbeBytes;
      }
    }
  }
  return at ? banjo::renut_gpu::ContentHash64(gathered, at) : 0;  // banjo-nx: banjo_renut_pmull_hash
}

// Fingerprint of every guest byte of a texture, for the CPU-written linear
// ones, whose writes land anywhere: N&B's font cache (FontCache.cpp,
// sub_82B8F848) inflates each new glyph into its cell of a 1920x1920 texture
// between D3DLineTexture_LockRect and D3DArrayTexture_UnlockRect.
uint64_t ContentHash(const TextureFetch &fetch, HostTexture &t) {
  KnowGuestExtent(fetch, t);
  uint64_t hash = 0;
  for (u32 i = 0; i < 2; ++i) {
    const uint32_t page = t.sample_pages[i], size = t.sample_sizes[i];
    if (page && size)
      hash = banjo::renut_gpu::ContentHash64(GuestPhysicalPtr<const uint8_t>(page << 12), size, hash);  // banjo-nx
  }
  return hash;
}

// banjo-nx (2026-10-19, render-thread proposal 1, banjo_renut_store_cards): whether no page of the texture's guest
// extent (both ranges; their cards are read and cleared) was written since interval 'proven'.
bool ExtentClean(HostTexture &t, uint64_t proven) {
  bool clean = proven != UINT64_MAX;
  for (u32 i = 0; i < 2; ++i) {
    if (t.sample_pages[i] && t.sample_sizes[i])
      clean &= GuestRangeCardsClean(GuestPhysicalPtr<const u8>(t.sample_pages[i] << 12), t.sample_sizes[i], proven);
  }
  return clean;
}

// The content check's hash (SampleHash of a tiled texture, ContentHash of a linear one), or the last one taken when
// the cards prove the bytes unchanged since: then the bytes are those hashed, and so would the hash be.
uint64_t CheckedHash(const TextureFetch &fetch, HostTexture &t, bool sampled) {
  KnowGuestExtent(fetch, t);
#if defined(TIMESHIFT_RECOMP)
  constexpr bool cards = false;
#else
  const bool cards = banjo::renut_gpu::StoreCardsOn();
#endif
  if (cards && ExtentClean(t, t.hash_interval)) {
    t.hash_interval = CardsInterval();
    // The bytes the hash would have read: all of a linear texture; SampleHash's ends and spans of a tiled one.
    uint64_t bytes = 0;
    for (u32 i = 0; i < 2; ++i) {
      const uint32_t size = t.sample_pages[i] ? t.sample_sizes[i] : 0;
      if (!sampled) {
        bytes += size;
      } else if (size) {
        const uint32_t n = std::min<uint32_t>(size, kSampleEndBytes);
        bytes += 2 * n + (size > 2 * n + kSampleProbeBytes ? kSampleProbes * kSampleProbeBytes : 0);
      }
    }
    if (banjo::renut_gpu::StoreCardsVerifyOn()) {
      const uint64_t hash = sampled ? SampleHash(fetch, t) : ContentHash(fetch, t);
      if (hash != t.last_hash) {
        static uint32_t logged = 0;
        if (logged++ < 32)
          RGPU_WARN("[cards] texture {:08X} (physical {:08X}, {} bytes) changed under clean cards: a writer of guest "
                    "memory that marks none (banjo_renut_store_cards_verify)",
                    t.guest_va, t.sample_pages[0] << 12, bytes);
        banjo::renut_gpu::CountTextureCards(bytes, 3);
        t.last_hash = hash;
        return hash;
      }
    }
    banjo::renut_gpu::CountTextureCards(bytes, 0);
    return t.last_hash;
  }
  const uint64_t hash = sampled ? SampleHash(fetch, t) : ContentHash(fetch, t);
  t.last_hash = hash;
  t.hash_interval = cards ? CardsInterval() : UINT64_MAX;
  if (cards)
    banjo::renut_gpu::CountTextureCards(0, 1);
  return hash;
}

struct LevelSource {
  const uint8_t *base = nullptr;  // start of the level's storage (or its packed tail)
  uint32_t pitch_blocks = 0;      // blocks per row of the storage
  uint32_t height_blocks = 0;     // rows of blocks per depth slice (3D)
  uint32_t x_blocks = 0, y_blocks = 0, z_offset = 0;  // offset inside a packed tail
};

// Untiles/copies one subresource (level, slice) into 'dst' rows of host blocks.
// Tiled rows are copied a run of blocks at a time where the tiling keeps
// them together, as the game's UntileSurface does.
void ReadLevel(const TextureFormatInfo &info, const TextureFetch &fetch, const LevelSource &src,
               uint32_t blocks_w, uint32_t blocks_h, uint32_t depth, uint8_t *dst,
               uint32_t dst_row_pitch, uint32_t dst_slice_pitch) {
  const uint32_t gbpb = info.guest_block_bytes;
  const uint32_t hbpb = info.host_block_bytes;
  const uint32_t bpb_log2 = uint32_t(std::countr_zero(gbpb));
  const u32 endian = fetch.Endian();
  const bool is_3d = fetch.Dimension() == TextureDimension::Tex3D;
  const uint32_t run = is_3d ? 1 : TiledRunBlocks(bpb_log2);

  static thread_local std::vector<uint8_t> row;
  row.resize(size_t(blocks_w) * gbpb);
  for (uint32_t z = 0; z < depth; ++z) {
    for (uint32_t y = 0; y < blocks_h; ++y) {
      const uint32_t sy = y + src.y_blocks;
      const uint32_t sz = z + src.z_offset;
      if (fetch.Tiled()) {
        for (uint32_t x = 0; x < blocks_w;) {
          const uint32_t sx = x + src.x_blocks;
          const uint32_t offset =
              is_3d ? TiledOffset3D(sx, sy, sz, src.pitch_blocks, src.height_blocks, bpb_log2)
                    : TiledOffset2D(sx, sy, src.pitch_blocks, bpb_log2);
          const uint32_t count = std::min(run - sx % run, blocks_w - x);
          std::memcpy(row.data() + size_t(x) * gbpb, src.base + offset, size_t(count) * gbpb);
          x += count;
        }
      } else {
        const size_t offset = (size_t(sz) * src.height_blocks + sy) * src.pitch_blocks * gbpb +
                              size_t(src.x_blocks) * gbpb;
        std::memcpy(row.data(), src.base + offset, row.size());
      }
      SwapEndian(endian, row.data(), row.data(), row.size());
      uint8_t *out = dst + size_t(z) * dst_slice_pitch + size_t(y) * dst_row_pitch;
      if (info.conversion == TexelConversion::Copy)
        std::memcpy(out, row.data(), size_t(blocks_w) * hbpb);
      else if (info.decoded_blocks)
        DecodeBlockRow(info.conversion, row.data(), out, blocks_w, dst_row_pitch / info.block_size);
      else
        ConvertTexels(info.conversion, row.data(), out, blocks_w);
    }
  }
}

// Staging data read from guest memory at submission rather than at the draw,
// the way the GPU reads a texture when it executes (see BindTextureLocked).
struct PendingFill {
  TextureFormatInfo info;
  TextureFetch fetch;
  LevelSource src;
  uint32_t blocks_w, blocks_h, depth;
  uint8_t *dst;
  uint32_t row_pitch, slice_pitch;
};
std::vector<PendingFill> g_pending_fills;

// Records the copies of every level into 't'. The guest data is read now, or
// when the command list is submitted if 'defer_read'.
bool Upload(HostTexture &t, const TextureFetch &fetch, bool defer_read) {
  struct UploadProfScope {
    uint64_t t0;
    UploadProfScope() : t0(timeshift::telemetry::NowTicks()) {}
    ~UploadProfScope() {
      timeshift::telemetry::g_prof_tex_upload_ticks.fetch_add(
          timeshift::telemetry::NowTicks() - t0, std::memory_order_relaxed);
    }
  } upload_prof;
  timeshift::telemetry::g_prof_tex_upload_cnt.fetch_add(1, std::memory_order_relaxed);
  {
    const u32 bs = std::max<u32>(1, t.info.block_size);
    const uint64_t l0_bytes =
        uint64_t((t.width + bs - 1) / bs) * ((t.height + bs - 1) / bs) *
        t.info.host_block_bytes * std::max<u32>(1, t.depth);
    timeshift::telemetry::g_prof_tex_upload_bytes.fetch_add(l0_bytes, std::memory_order_relaxed);
  }
#if defined(TIMESHIFT_RECOMP) && TIMESHIFT_DETAILED_TELEMETRY
  timeshift::telemetry::ScopedTick tex_upload_tick(timeshift::telemetry::g_tex_ticks_upload);
  timeshift::telemetry::g_tex_upload_cnt.fetch_add(1, std::memory_order_relaxed);
#endif
  FlushResolveMipsLocked(t);  // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips): from the level 0 the resolves left
  ColourHandOverForgetLocked(t);  // sa2-nx (2026-10-28, sa2_renut_colour_handover): its content is the upload's now
  // banjo-nx (2026-10-19, render-thread proposal 1): the interval the guest bytes are read in: now, or at the next
  // kick's flush (FlushTextureFillsLocked, right after FlushVertexFillsLocked starts a new interval; a later one is
  // only more cautious).
  t.read_interval = CardsInterval() + (defer_read ? 1 : 0);
  // banjo-nx (2026-10-19, render-thread proposal 3): no g_texture_epoch bump: an upload changes content, not a binding.
  t.resolve_signature = 0;  // banjo-nx (banjo_renut_resolve_skip): not what a resolve left any more
  u32 block_width, block_height;
  FormatBlockSize(fetch.Format(), block_width, block_height);

  auto &s = State();
  plume::RenderCommandList *cmd = s.command_list;
  static const uint32_t kProfileLabel = gpu_profile::Label("texture uploads");
  gpu_profile::Mark(s, kProfileLabel);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderTextureBarrier(t.texture.get(), plume::RenderTextureLayout::COPY_DEST));
  t.layout = plume::RenderTextureLayout::COPY_DEST;

  const bool is_3d_data = fetch.Dimension() == TextureDimension::Tex3D;
  // Host array layers (cube faces, stacked layers); a stacked texture's extra
  // layer (StackedLayers) repeats its last one.
  const uint32_t slices = is_3d_data ? 1 : t.stacked ? StackedLayers(t) : t.depth;
  const uint32_t bs = t.info.block_size;
  for (uint32_t level = 0; level < t.mip_levels; ++level) {
    const uint32_t w = std::max(1u, t.width >> level);
    const uint32_t h = std::max(1u, t.height >> level);
    const uint32_t d = is_3d_data ? std::max(1u, t.depth >> level) : 1;
    const uint32_t blocks_w = (w + bs - 1) / bs;
    const uint32_t blocks_h = (h + bs - 1) / bs;

    // Where the level lives: base or mip memory, possibly inside the packed tail.
    const TextureLevelLayout layout = GetTextureLevelLayout(fetch, level);
    const uint32_t page = layout.page;
    if (!page)
      continue;
    LevelSource src;
    src.pitch_blocks = layout.pitch_texels / block_width;
    src.height_blocks = layout.height / block_height;
    src.x_blocks = layout.tail_x_blocks;
    src.y_blocks = layout.tail_y_blocks;
    src.z_offset = layout.tail_z;
    const uint32_t level_offset = layout.offset;

    const uint32_t row_bytes = blocks_w * t.info.host_block_bytes;
    // Footprint rows are 256-byte aligned: rows of blocks, or for decoded
    // blocks each of the block_size texel rows a row of blocks holds.
    const uint32_t row_align = t.info.decoded_blocks ? 256u * bs : 256u;
    const uint32_t row_pitch = (row_bytes + row_align - 1) / row_align * row_align;
    const uint32_t slice_pitch = row_pitch * blocks_h;
    for (uint32_t slice = 0; slice < slices; ++slice) {
      const uint32_t guest_slice = std::min(slice, t.depth - 1);
      src.base = GuestPhysicalPtr<const uint8_t>((page << 12) + level_offset +
                                                 guest_slice * layout.slice_bytes);
      UploadAllocation staging = s.uploads[s.frame].Allocate(uint64_t(slice_pitch) * d, 512);
      if (!staging)
        return false;
#if defined(TIMESHIFT_RECOMP) && TIMESHIFT_DETAILED_TELEMETRY
      timeshift::telemetry::g_tex_upload_bytes.fetch_add(uint64_t(slice_pitch) * d, std::memory_order_relaxed);
#endif
      auto *dst = static_cast<uint8_t *>(staging.cpu);
      if (defer_read)
        g_pending_fills.push_back({t.info, fetch, src, blocks_w, blocks_h, d, dst, row_pitch, slice_pitch});
      else
        ReadLevel(t.info, fetch, src, blocks_w, blocks_h, d, dst, row_pitch, slice_pitch);
      // Footprints are in texels, block-aligned for compressed formats. Decoded
      // blocks are plain texels, so a level smaller than a block (a small mip)
      // takes only its own part of the decoded block.
      const uint32_t copy_w = std::min(blocks_w * bs, std::max(1u, t.alloc_width >> level));
      const uint32_t copy_h = std::min(blocks_h * bs, std::max(1u, t.alloc_height >> level));
      const plume::RenderBox level_box(0, 0, int32_t(copy_w), int32_t(copy_h), 0, int32_t(d));
      // plume's Vulkan copy takes its extent from the footprint and ignores the
      // box, and Vulkan allows no extent past the level (a compressed one ends
      // at the level's edge instead of a block's): the footprint is the level's
      // part there. D3D12 wants block-aligned footprints, cut by the box.
      const bool vulkan = UsesVulkanBindings();  // banjo-nx: deko3d copies as Vulkan does (the level's extent)
      const uint32_t row_texels = row_pitch / t.info.host_block_bytes * bs;
      if (vulkan && d > 1 && copy_h != blocks_h * bs) {
        // The footprint's height is also its rows per depth slice there, which
        // the staging has blocks_h * bs of: one depth slice at a time.
        for (uint32_t z = 0; z < d; ++z) {
          cmd->copyTextureRegion(
              plume::RenderTextureCopyLocation::Subresource(t.texture.get(), level, slice),
              plume::RenderTextureCopyLocation::PlacedFootprint(
                  staging.ref.ref, t.info.host, copy_w, copy_h, 1, row_texels,
                  staging.ref.offset + uint64_t(z) * slice_pitch),
              0, 0, z, nullptr);
        }
      } else {
        cmd->copyTextureRegion(
            plume::RenderTextureCopyLocation::Subresource(t.texture.get(), level, slice),
            plume::RenderTextureCopyLocation::PlacedFootprint(
                staging.ref.ref, t.info.host, vulkan ? copy_w : blocks_w * bs,
                vulkan ? copy_h : blocks_h * bs, d, row_texels, staging.ref.offset),
            0, 0, 0, !vulkan && t.info.decoded_blocks ? &level_box : nullptr);
      }
    }
  }
  return true;
}

// The host levels a scaled resolve destination gets (HostTexture::extra_levels):
// down to a texel of at least the guest's.
uint32_t ExtraLevels(RenderScale scale) {
  const float factor = scale.Factor();
  return factor > 4.0f ? 3 : factor > 2.0f ? 2 : factor > 1.0f ? 1 : 0;
}

// swap_red_blue: the content was stored with X and Z exchanged (a guest
// resolve does that when the destination's X swizzle is not X). 'scale': see
// HostTexture::scale (content the GPU writes only). host_levels: a color
// resolve destination, which gets HostTexture::extra_levels when it is a
// scaled 2D one.
bool Create(HostTexture &t, const TextureFetch &fetch, bool render_target,
            plume::RenderFormat rt_format, bool swap_red_blue = false, RenderScale scale = {},
            bool host_levels = false, u32 min_mip_levels = 1) {
#if defined(TIMESHIFT_RECOMP) && TIMESHIFT_DETAILED_TELEMETRY
  timeshift::telemetry::ScopedTick tex_create_tick(timeshift::telemetry::g_tex_ticks_create);
  timeshift::telemetry::g_tex_create_cnt.fetch_add(1, std::memory_order_relaxed);
#endif
  ++g_texture_epoch;  // banjo-nx (CPU proposal 2)
  u32 width, height, depth;
  fetch.Size(width, height, depth);
  t.dimension = HostDimension(fetch);
  t.guest_format = fetch.Format();
  const bool is_signed = AllSigned(fetch);
  t.info = GetTextureFormatInfo(fetch.Format(), is_signed);
  t.width = width;
  t.height = height;
  t.depth = depth;
  t.scale = scale;
  // No more levels than the size has (GetMaxMipLevels, 0x826554B8).
  const u32 largest = std::max({width, height, fetch.Dimension() == TextureDimension::Tex3D ? depth : 1u});
  const u32 size_levels = 32 - u32(std::countl_zero(largest));
  const u32 border = fetch.Border() ? 1 : 0;
  const u32 pow2_w = 1u << (border + (32 - u32(std::countl_zero(std::max(1u, width - 2 * border - 1)))));
  const u32 pow2_h = 1u << (border + (32 - u32(std::countl_zero(std::max(1u, height - 2 * border - 1)))));
  const bool packed_base = fetch.PackedMips() && (pow2_w <= 16 || pow2_h <= 16);
  const u32 max_mip_level = fetch.MaxMipLevel();
  const bool has_level1 = GetTextureLevelLayout(fetch, 1).page != 0;
  const bool has_mips = has_level1 && ((fetch.MipPage() != 0) || packed_base || (fetch.PackedMips() && max_mip_level > 0));
  const u32 target_levels = max_mip_level > 0 ? std::min(max_mip_level + 1, size_levels) : size_levels;
  const u32 rt_requested_levels =
      (render_target && host_levels)
          ? std::min(std::max(max_mip_level > 0 ? max_mip_level + 1 : 1u, min_mip_levels), size_levels)
          : 1u;
  t.mip_levels = render_target
                     ? rt_requested_levels
                     : ((!has_mips || target_levels <= 1) ? 1 : target_levels);
  if (!render_target) {
    const int32_t exp_adj = int32_t(fetch.dword[3] << 13) >> 26;
    const bool has_bias_sign = (fetch.Sign(0) == TextureSign::Biased || fetch.Sign(1) == TextureSign::Biased ||
                                fetch.Sign(2) == TextureSign::Biased || fetch.Sign(3) == TextureSign::Biased);
    if (exp_adj != 0 || has_bias_sign) {
      static uint32_t exp_bias_logs = 0;
      if (exp_bias_logs < 16) {
        ++exp_bias_logs;
        RGPU_INFO("[texture-exp-bias] #{} {}x{} fmt={} exp_adj={} signs=({},{},{},{})",
                  exp_bias_logs, width, height, u32(fetch.Format()), exp_adj,
                  u32(fetch.Sign(0)), u32(fetch.Sign(1)), u32(fetch.Sign(2)), u32(fetch.Sign(3)));
      }
    }
    const bool is_contiguous_mips = (fetch.MipPage() == 0) && !packed_base && fetch.PackedMips() && max_mip_level > 0;
    const bool signed_subcomp = is_signed && FormatComponentCount(fetch.Format()) < 4;
    if (fetch.Dimension() == TextureDimension::Tex2D) {
      static uint32_t mip_diagnostics = 0;
      if (mip_diagnostics < 200) {
        RGPU_INFO("[texture-mip] sample={} {}x{} mip_page={:X} fmt={} signed={} min={} max={} levels={} packed_base={} contiguous={}",
                  mip_diagnostics + 1, width, height, fetch.MipPage(), u32(fetch.Format()), is_signed,
                  fetch.MinMipLevel(), max_mip_level, t.mip_levels, packed_base, is_contiguous_mips);
        ++mip_diagnostics;
      }
    }
    if (is_contiguous_mips || signed_subcomp) {
      static uint32_t anomaly_logs = 0;
      if (anomaly_logs < 16) {
        RGPU_INFO("[texture-anomaly] #{} {}x{}x{} dim={} fmt={} mip_page={:X} packed={} max={} levels={} signed={} contiguous={}",
                  anomaly_logs + 1, width, height, depth, u32(fetch.Dimension()), u32(fetch.Format()),
                  fetch.MipPage(), fetch.PackedMips(), max_mip_level, t.mip_levels, is_signed, is_contiguous_mips);
        ++anomaly_logs;
      }
    }
  }
  t.render_target = render_target;
  plume::RenderFormat format = render_target ? rt_format : t.info.host;
  if (format == plume::RenderFormat::UNKNOWN)
    return false;

  plume::RenderDevice *device = Video::Device();
  plume::RenderTextureDesc desc;
  plume::RenderTextureViewDesc view_desc;
  const uint32_t bs = render_target ? 1 : t.info.block_size;
  const uint32_t w = scale.Size((t.width + bs - 1) / bs * bs);
  const uint32_t h = scale.Size((t.height + bs - 1) / bs * bs);
  const uint32_t host_levels_max = 32 - uint32_t(std::countl_zero(std::max(w, h)));
  t.mip_levels = std::min(t.mip_levels, host_levels_max);
  t.extra_levels = 0;
  if (render_target && host_levels && t.mip_levels == 1 && t.dimension == TextureDimension::Tex2D &&
      State().texture_mip_ps) {
    // No more than the host size has.
    t.extra_levels = std::min(ExtraLevels(scale), host_levels_max - 1);
    t.mip_levels += t.extra_levels;
  }
  t.stacked = fetch.Dimension() == TextureDimension::Tex2D && fetch.Stacked();
  switch (t.dimension) {
  case TextureDimension::Tex3D:
    if (t.stacked) {
      // Viewed as a 2D array, which takes two layers at least (StackedLayers).
      desc = plume::RenderTextureDesc::Texture(plume::RenderTextureDimension::TEXTURE_2D, w, h, 1,
                                               t.mip_levels, StackedLayers(t), format);
      view_desc = plume::RenderTextureViewDesc::Texture2D(format);
    } else {
      desc = plume::RenderTextureDesc::Texture3D(w, h, t.depth, t.mip_levels, format);
      view_desc = plume::RenderTextureViewDesc::Texture3D(format);
    }
    break;
  case TextureDimension::Cube:
    desc = plume::RenderTextureDesc::Texture(plume::RenderTextureDimension::TEXTURE_2D, w, h, 1,
                                             t.mip_levels, 6, format,
                                             plume::RenderTextureFlag::CUBE);
    view_desc = plume::RenderTextureViewDesc::TextureCube(format);
    t.depth = 6;
    break;
  default:
    desc = plume::RenderTextureDesc::Texture2D(w, h, t.mip_levels, format);
    view_desc = plume::RenderTextureViewDesc::Texture2D(format);
    t.depth = 1;
    break;
  }
  if (render_target)
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  t.host_format = format;
  t.alloc_width = w;
  t.alloc_height = h;
  // Beyond what the backends create (plume returns an object without a
  // resource then); Xenos textures are at most 8192 wide/high, and the
  // backends' limit is 16384.
  const uint32_t max_size = scale.Factor() > 1.0f ? kMaxTextureSize * 2 : kMaxTextureSize;
  if (w > max_size || h > max_size || t.depth > kMaxTextureSize)
    return false;
  t.texture = device->createTexture(desc);
  if (!TextureCreated(t.texture.get())) {
    t.texture.reset();
    ReportDeviceLost(device);
    return false;
  }
  t.texture->setName("renut texture");

  const bool tex_srgb = !render_target && WantsSrgb(fetch);
  if (tex_srgb || (fetch.Sign(0) == TextureSign::Gamma || fetch.Sign(1) == TextureSign::Gamma ||
                   fetch.Sign(2) == TextureSign::Gamma)) {
    static uint32_t s_gamma_logs = 0;
    if (s_gamma_logs < 24) {
      ++s_gamma_logs;
      RGPU_INFO("[gamma_tex] #{} {}x{} fmt={} tiled={} rt={} srgb={} host={}",
                s_gamma_logs, width, height, u32(fetch.Format()), fetch.Tiled(), render_target,
                tex_srgb, int(format));
    }
  }
  view_desc.format = render_target ? format : ApplySrgbFormat(format, tex_srgb);
  view_desc.mipLevels = t.mip_levels;
  view_desc.componentMapping = SwizzleMapping(fetch.Swizzle(), swap_red_blue, format);
  t.view_desc = view_desc;
  t.view_swizzle = fetch.Swizzle();
  t.view_swap_red_blue = swap_red_blue;
  t.view = t.texture->createTextureView(view_desc);
  if (!t.view)
    return false;
  t.layout = plume::RenderTextureLayout::UNKNOWN;
  t.slot = Video::AllocateTextureSlotLocked();
  if (t.slot == kInvalidDescriptor)
    return false;
  Video::SetTextureSlotLocked(t.slot, t.texture.get(), t.view.get());
  return true;
}

void MaskedDesc(const TextureFetch &fetch, u32 out[6]) {
  for (int i = 0; i < 6; ++i)
    out[i] = fetch.dword[i] & kDescMask[i];
}

void Retire(HostTexture &t) {
  ++g_texture_epoch;  // banjo-nx (CPU proposal 2)
  ++g_static_texture_epoch;
  if (t.width == 1024u && t.height == 3072u)
    ResetJc2ShadowOffPrimed();
  ExportTextureSeqMap().erase(&t);
  DepthHandOverForgetLocked(t);  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  ColourHandOverForgetLocked(t);  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
  t.mips_pending = false;  // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips): nothing reads them now
  if (t.slot != UINT32_MAX && t.slot != kInvalidDescriptor)
    Video::FreeTextureSlotLocked(t.slot);
  t.slot = UINT32_MAX;
  for (HostTexture::SwizzleView &v : t.swizzle_views) {
    Video::FreeTextureSlotLocked(v.slot);
    Video::RetireLocked(std::move(v.view));
  }
  t.swizzle_views.clear();
  if (t.level0_slot != UINT32_MAX && t.level0_slot != kInvalidDescriptor)
    Video::FreeTextureSlotLocked(t.level0_slot);
  t.level0_slot = UINT32_MAX;
  Video::RetireLocked(std::move(t.level0_view));
  // sa2-nx (2026-10-28, sa2_renut_direct_resolve_mips): the levels' own views and framebuffers.
  for (uint32_t slot : t.level_sample_slots)
    if (slot != UINT32_MAX && slot != kInvalidDescriptor)
      Video::FreeTextureSlotLocked(slot);
  t.level_sample_slots.clear();
  for (auto &v : t.level_sample_views)
    Video::RetireLocked(std::move(v));
  t.level_sample_views.clear();
  for (auto &f : t.level_framebuffers)
    Video::RetireLocked(std::move(f));
  t.level_framebuffers.clear();
  for (auto &v : t.level_target_views)
    Video::RetireLocked(std::move(v));
  t.level_target_views.clear();
  Video::RetireLocked(std::move(t.copy_framebuffer));  // banjo-nx (2026-10-18)
  Video::RetireLocked(std::move(t.view));
  Video::RetireLocked(std::move(t.texture));
  if (t.words) {
    for (HostTexture::WordsView &v : t.words_views) {  // banjo-nx (banjo_gpu_depth_words_view)
      if (v.slot != UINT32_MAX && v.slot != kInvalidDescriptor)
        Video::FreeTextureSlotLocked(v.slot);
      Video::RetireLocked(std::move(v.view));
    }
    t.words_views.clear();
    Video::RetireLocked(std::move(t.depth_framebuffer));
    Retire(*t.words);
    t.words.reset();
    std::erase_if(g_depth_words, [&t](const auto &entry) { return entry.second == &t; });
  }
  if (t.render_target) {
    if (std::erase_if(g_resolve_targets, [&t](const auto &entry) { return entry.second == &t; }) > 0)
      RebuildResolveBloom();
  }
}

// Two descriptions of the same data: the same memory, format, endianness, size
// and dimension (fetch dwords 1, 2 and the dimension in 5). Fetch constants of
// the same memory may still differ in pitch, swizzle or mip fields.
bool SameData(const u32 a[6], const u32 b[6]) {
  constexpr u32 kDimensionMask = 0x600u;  // fetch dword 5 bits 9-10
  const u32 a1 = a[1] & ~0x800u, b1 = b[1] & ~0x800u;
  const u32 fmt_a = a1 & 0x3Fu, fmt_b = b1 & 0x3Fu;
  const bool same_word1 = (a1 == b1) ||
      ((a1 & ~0x3Fu) == (b1 & ~0x3Fu) &&
       FormatBitsPerPixel(GpuTextureFormat(fmt_a)) == FormatBitsPerPixel(GpuTextureFormat(fmt_b)));
  return same_word1 && a[2] == b[2] && (a[5] & kDimensionMask) == (b[5] & kDimensionMask);
}

// The resolve destination another header wrote this texture's memory through,
// when it holds the same data (SameData). Only the GPU has what the resolve
// wrote.
HostTexture *ResolvedAlias(u32 texture_va, const TextureFetch &fetch, const u32 desc[6]) {
  const u32 base_page = fetch.BasePage();
  const u32 bit = ResolveBloomBit(base_page);
  if (((g_resolve_bloom[bit >> 6] >> (bit & 63u)) & 1ull) == 0ull)
    return nullptr;
  auto it = g_resolve_targets.find(base_page);
  if (it == g_resolve_targets.end())
    return nullptr;
  HostTexture *resolved = it->second;
  if (resolved->guest_va == texture_va || !resolved->texture)
    return nullptr;
  return SameData(resolved->desc, desc) ? resolved : nullptr;
}

// The depth resolve whose words a texture described by 'fetch' reads: a
// 32-bit 8_8_8_8 texture over a depth resolve destination's memory, of its
// size.
HostTexture *DepthWordsSource(const TextureFetch &fetch) {
  if (fetch.Format() != GpuTextureFormat::Fmt8_8_8_8 || g_depth_words.empty())
    return nullptr;
  auto it = g_depth_words.find(fetch.BasePage());
  if (it == g_depth_words.end())
    return nullptr;
  HostTexture *source = it->second;
  u32 width, height, depth;
  fetch.Size(width, height, depth);
  if (!source->words || source->width != width || source->height != height)
    return nullptr;
  return source;
}

// banjo-nx (banjo_gpu_depth_words_view, package 28): the slot of a view of the depth resolve's words that 't' (a
// texture over its memory) samples instead of its own copy, or UINT32_MAX (then the copy). The copy is of the whole
// words texture into a texture of the same format, size and one level, made at the first bind after each resolve, and
// every draw binds its textures again: the draws after a resolve read its words either way. So only a texture of that
// format, size and one level, sampled through its own view's description with the fetch's swizzle.
uint32_t WordsViewSlot(HostTexture &t, HostTexture &source, u32 swizzle) {
  if (!banjo::renut_gpu::DepthWordsViewOn() || !source.words || !source.words->texture ||
      (t.host_format != kDepthResolveWordsFormat && &t != &source) ||
      t.dimension != TextureDimension::Tex2D || t.stacked ||
      t.mip_levels != 1 || t.alloc_width != source.words->alloc_width || t.alloc_height != source.words->alloc_height)
    return UINT32_MAX;
  for (const HostTexture::WordsView &v : source.words_views) {
    if (v.swizzle == swizzle)
      return v.slot;
  }
  plume::RenderTextureViewDesc desc = plume::RenderTextureViewDesc::Texture2D(kDepthResolveWordsFormat);
  desc.mipLevels = 1;
  const bool swap_rb = (&t == &source) ? false : t.view_swap_red_blue;
  desc.componentMapping = SwizzleMapping(swizzle, swap_rb, kDepthResolveWordsFormat);
  HostTexture::WordsView v;
  v.swizzle = swizzle;
  v.view = source.words->texture->createTextureView(desc);
  if (!v.view)
    return UINT32_MAX;
  v.slot = Video::AllocateTextureSlotLocked();
  if (v.slot == kInvalidDescriptor) {
    Video::RetireLocked(std::move(v.view));
    return UINT32_MAX;
  }
  Video::SetTextureSlotLocked(v.slot, source.words->texture.get(), v.view.get());
  ++g_texture_epoch;  // banjo-nx (CPU proposal 2): a new view
  source.words_views.push_back(std::move(v));
  return source.words_views.back().slot;
}

// Copies the depth resolve's words into 't' (of the source's scale) when it
// has resolved again.
void CopyDepthWords(HostTexture &t, HostTexture &source) {
  if (t.copied_resolve == source.resolves)
    return;
  FlushResolveMipsLocked(t);  // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips)
  ++g_texture_epoch;  // banjo-nx (CPU proposal 2)
  plume::RenderCommandList *cmd = State().command_list;
  TransitionTextureLocked(source.words.get(), plume::RenderTextureLayout::COPY_SOURCE);
  TransitionTextureLocked(&t, plume::RenderTextureLayout::COPY_DEST);
  const plume::RenderBox box(0, 0, int32_t(t.scale.Size(t.width)), int32_t(t.scale.Size(t.height)));
  t.resolve_signature = 0;  // banjo-nx (banjo_renut_resolve_skip)
  cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(t.texture.get(), 0, 0),
                         plume::RenderTextureCopyLocation::Subresource(source.words->texture.get()),
                         0, 0, 0, &box);
  t.copied_resolve = source.resolves;
  t.uploaded = true;
}

// GetResolveTextureLocked; 'fetch' receives the header's fetch constant.
HostTexture *ResolveTarget(u32 texture_va, plume::RenderFormat format, RenderScale scale,
                           const d3d::TextureFetchConstant *header_format, bool depth,
                           TextureFetch &fetch, u32 min_mip_levels = 1) {
  // banjo-nx (2026-10-19, render-thread proposal 3): no unconditional g_texture_epoch bump: Create and Retire bump it,
  // and so does a resolve target entry that changes (below).
  if (!texture_va)
    return nullptr;
  if (!header_format) {
    const auto *header = GuestPtr<const d3d::BaseTexture>(texture_va);
    if (!header)
      return nullptr;
    header_format = &header->Format;
  }
  fetch = TextureFetch::FromHeader(*header_format);
  if (!fetch.IsTexture())
    return nullptr;
  u32 desc[6];
  MaskedDesc(fetch, desc);

  auto &slot = TextureSlot(texture_va);
  std::unique_ptr<HostTexture> old_slot;
  if (slot && (!slot->render_target || std::memcmp(slot->desc, desc, sizeof(desc)) != 0 ||
               !slot->texture || slot->host_format != format || slot->scale != scale)) {
    Retire(*slot);
    slot.reset();
  } else if (slot && !depth && slot->mip_levels < min_mip_levels) {
    old_slot = std::move(slot);
    slot.reset();
  }
  if (!slot) {
    u32 target_min_mips = depth ? 1u : min_mip_levels;
    if (old_slot) {
      u32 w = 0, h = 0, d = 0;
      fetch.Size(w, h, d);
      const u32 largest = std::max({w, h, fetch.Dimension() == TextureDimension::Tex3D ? d : 1u});
      const u32 size_levels = 32 - u32(std::countl_zero(std::max(1u, largest)));
      target_min_mips = std::max(target_min_mips, size_levels);
    }
    slot = std::make_unique<HostTexture>();
    slot->guest_va = texture_va;
    std::memcpy(slot->desc, desc, sizeof(desc));
    // A depth destination has one component, which the swizzle places.
    if (!Create(*slot, fetch, true, format, !depth && (fetch.Swizzle() & 7) != 0, scale, !depth,
                target_min_mips)) {
      RGPU_ERROR("Resolve destination {:08X}: {}x{} target creation failed", texture_va,
                 slot->width, slot->height);
      Retire(*slot);
      slot.reset();
      if (old_slot) {
        slot = std::move(old_slot);
      }
      return nullptr;
    }
    // A new render target has no defined content, and D3D12 wants it
    // discarded (or cleared) before a resolve or copy writes part of it.
    if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
      TransitionTextureLocked(slot.get(), plume::RenderTextureLayout::COLOR_WRITE);
      cmd->discardTexture(slot->texture.get());
      if (old_slot && (old_slot->gpu_written || old_slot->uploaded) && old_slot->texture) {
        if (old_slot->colour_from || old_slot->colour_current)
          ColourMaterialiseLocked(*old_slot);
        const u32 copy_mips = std::min(old_slot->mip_levels, slot->mip_levels);
        TransitionTextureLocked(old_slot.get(), plume::RenderTextureLayout::COPY_SOURCE);
        TransitionTextureLocked(slot.get(), plume::RenderTextureLayout::COPY_DEST);
        for (u32 m = 0; m < copy_mips; ++m) {
          cmd->copyTextureRegion(
              plume::RenderTextureCopyLocation::Subresource(slot->texture.get(), m, 0),
              plume::RenderTextureCopyLocation::Subresource(old_slot->texture.get(), m, 0));
        }
      }
    }
    if (old_slot) {
      Retire(*old_slot);
    }
  }
  slot->gpu_written = true;
  slot->uploaded = true;
  slot->used_frame = g_frame;
  HostTexture *&entry = g_resolve_targets[fetch.BasePage()];
  if (entry != slot.get()) {
    entry = slot.get();
    MarkResolveBloom(fetch.BasePage());
    ++g_texture_epoch;  // banjo-nx (2026-10-19, render-thread proposal 3): ResolvedAlias's answer changes
    ++g_static_texture_epoch;
  }
  return slot.get();
}

} // namespace

namespace {

// Marks the host textures of the resources unlocked since the last call.
// Unlocks of anything else (vertex buffers, textures never bound) are dropped.
void ApplyUnlocksLocked() {
  std::vector<u32> unlocked;
  {
    std::lock_guard lock(g_unlocked_mutex);
    if (g_unlocked.empty())
      return;
    unlocked.swap(g_unlocked);
  }
  for (u32 va : unlocked) {
    auto it = g_textures.find(va);
    if (it != g_textures.end() && it->second) {
      it->second->unlocked = true;
      it->second->unlock_frame = g_frame;
      it->second->lock_driven = true;
    }
  }
}

// Linear textures are the CPU-written ones. The GPU reads them when it
// executes, after the CPU is done with the frame, so an upload reads memory
// as it is at submission; reading at the draw can catch writes still in
// progress. Only bytes that changed are worth uploading: converting the font
// cache every frame cost more than anything else in Present, and hashing its
// 7 MB every frame still cost more than half a millisecond. How a texture
// changes decides how it is checked, once per frame it is bound:
// - Lock-driven: the game writes it between a Lock and D3D::UnlockResource
//   (the font cache, sub_82B8F848). An unlock uploads; the content is watched
//   for kUnlockWatchFrames after one, and checked every kLinearVerifyFrames
//   for a write that went around the unlock (which ends lock-driven).
// - Dynamic: changed at kDynamicChanges checks in a row (the XMV logo movies,
//   whose decoder writes without a Lock and may still be writing at the
//   draw). Uploaded every frame; checked every kLinearVerifyFrames for having
//   stopped changing.
// - Otherwise the content is hashed at every check.
// A write after the check shows the next frame.
void RefreshLinearLocked(HostTexture &t, const TextureFetch &fetch) {
#if defined(TIMESHIFT_RECOMP)
  timeshift::telemetry::ScopedTick tex_linear_tick(timeshift::telemetry::g_tex_ticks_linear);
#endif
  ApplyUnlocksLocked();
#if defined(TIMESHIFT_RECOMP)
  KnowGuestExtent(fetch, t);
  const uint64_t extent_bytes = uint64_t(t.sample_sizes[0]) + t.sample_sizes[1];
  const bool sampled_linear = extent_bytes > 16384u;
#else
  constexpr bool sampled_linear = false;
#endif
  auto upload = [&](uint64_t hash) {
    t.content_hash = hash;
    t.uploaded = Upload(t, fetch, true);
  };
  const bool verify_due = g_frame - t.verified_frame >= kLinearVerifyFrames;
  // banjo-nx (2026-10-19, render-thread proposal 1): every hash through CheckedHash (the cards).
  if (!t.uploaded) {
    upload(CheckedHash(fetch, t, sampled_linear));
    t.verified_frame = g_frame;
  } else if (t.lock_driven) {
    const bool watched = g_frame - t.unlock_frame < kUnlockWatchFrames;
    if (t.unlocked) {
      upload(CheckedHash(fetch, t, sampled_linear));
    } else if (watched || verify_due) {
      const uint64_t hash = CheckedHash(fetch, t, sampled_linear);
      if (hash != t.content_hash) {
        upload(hash);
        t.lock_driven = watched;
      }
      if (verify_due)
        t.verified_frame = g_frame;
    }
  } else if (t.dynamic) {
    if (verify_due) {
      const uint64_t hash = CheckedHash(fetch, t, sampled_linear);
      t.dynamic = hash != t.content_hash;
      t.changes = 0;
      t.content_hash = hash;
      t.verified_frame = g_frame;
    }
    // banjo-nx (2026-10-19, render-thread proposal 1): not uploaded again while the cards prove no page written since
    // the last upload read it (the GPU's copy holds those bytes).
    KnowGuestExtent(fetch, t);
#if defined(TIMESHIFT_RECOMP)
    constexpr bool use_cards = false;
#else
    const bool use_cards = banjo::renut_gpu::StoreCardsOn() && !banjo::renut_gpu::StoreCardsVerifyOn();
#endif
    if (use_cards && ExtentClean(t, t.read_interval)) {
      banjo::renut_gpu::CountTextureCards(uint64_t(t.sample_sizes[0]) + t.sample_sizes[1], 2);
    } else {
      t.uploaded = Upload(t, fetch, true);
    }
  } else {
    const uint64_t hash = CheckedHash(fetch, t, sampled_linear);
    if (hash != t.content_hash) {
      upload(hash);
      t.dynamic = ++t.changes >= kDynamicChanges;
      t.verified_frame = g_frame;
    } else {
      t.changes = 0;
    }
  }
  t.unlocked = false;
}

// The backstop (kEvictPressureSlots, kEvictMemoryShare): with the bindless
// table filling up or video memory near its budget, the host textures idle
// for a while go.
void EvictIdleTexturesLocked() {
  const bool slots = Video::TextureSlotsInUseLocked() >= kEvictPressureSlots;
  GpuMemoryUsage memory;
  if (!slots) {
    memory = QueryGpuMemory(State().device.get());
    if (!memory.valid || !memory.local_budget ||
        double(memory.local_used) < double(memory.local_budget) * kEvictMemoryShare) {
      return;
    }
  }
  std::vector<u32> idle;
  const bool keep_gpu_written = banjo::renut_gpu::KeepGpuWritten();  // banjo-nx
  for (const auto &[va, t] : g_textures) {
    if (t && t->gpu_written && keep_gpu_written)
      continue;  // banjo-nx: only the GPU has its content (banjo_renut_keep_gpu_written)
    const uint64_t limit = t && t->gpu_written ? kEvictIdleGpuFrames : kEvictIdleFrames;
    if (!t || g_frame - t->used_frame >= limit)
      idle.push_back(va);
  }
  for (u32 va : idle)
    ReleaseHostTextureLocked(va);
  if (slots) {
    RGPU_WARN("Textures: bindless table nearly full; {} idle host textures released ({} of {} "
              "slots in use)",
              idle.size(), Video::TextureSlotsInUseLocked(), kTextureDescriptorCount);
  } else if (!idle.empty()) {
    RGPU_WARN("Textures: video memory near its budget ({} of {} MB); {} idle host textures "
              "released",
              memory.local_used >> 20, memory.local_budget >> 20, idle.size());
  }
}

// banjo-nx (2026-10-17): banjo_renut_memory_policy (banjo_renut_tuning.h). Every kColdCheckFrames frames, with less
// than banjo_renut_textures_reserve_mb left of the GPU memory budget (the driver's, VK_EXT_memory_budget: real
// footprints) or the bindless table three quarters full, the cold host textures go: not bound for kColdFrames frames
// (sa2-nx's kFramesNoUsageForDrop), so no command list still to run reads them (2 frames in flight; a slot given back
// is reused only once its frame has finished, DrainSlot) and a texture in use is never re-uploaded over and over. A
// released texture is made again from guest memory when bound, as it was made the first time. Never one the GPU wrote
// (banjo_renut_keep_gpu_written). If every texture is warm nothing goes: better a larger cache than thrash. Renut's
// backstop above stays (85 % of the budget, 600 frames), sized for a PC's video memory.
constexpr uint64_t kColdCheckFrames = 32;
constexpr uint64_t kColdFrames = 120;

void EvictColdTexturesLocked(uint64_t reserve) {
  const bool slots = Video::TextureSlotsInUseLocked() >= kEvictPressureSlots;
  uint64_t left = 0, used = 0, budget = 0;
  if (!slots) {
    const GpuMemoryUsage memory = QueryGpuMemory(State().device.get());
    if (!memory.valid)
      return;
    // The device-local heaps where there are any (a PC's video memory); otherwise the shared ones.
    const bool local = memory.local_budget != 0;
    budget = local ? memory.local_budget : memory.shared_budget;
    used = local ? memory.local_used : memory.shared_used;
    if (!budget)
      return;
    left = budget > used ? budget - used : 0;
    if (left >= reserve)
      return;
  }
  const bool keep_gpu_written = banjo::renut_gpu::KeepGpuWritten();
  std::vector<u32> cold;
  for (const auto &[va, t] : g_textures) {
    if (t && t->gpu_written && keep_gpu_written)
      continue;
    const uint64_t limit = t && t->gpu_written ? kEvictIdleGpuFrames : kColdFrames;
    if (!t || g_frame - t->used_frame >= limit)
      cold.push_back(va);
  }
  for (u32 va : cold)
    ReleaseHostTextureLocked(va);
  banjo::renut_gpu::CountReserveEviction(cold.size());
  static uint32_t logged = 0;
  if (!cold.empty() && logged++ < 32) {
    if (slots) {
      RGPU_WARN("Textures: bindless table three quarters full (banjo_renut_memory_policy); {} cold host textures "
                "released ({} of {} slots in use)",
                cold.size(), Video::TextureSlotsInUseLocked(), kTextureDescriptorCount);
    } else {
      RGPU_WARN("Textures: {} MB of the GPU memory budget left ({} of {} MB used), under the {} MB reserve "
                "(banjo_renut_memory_policy); {} cold host textures released",
                left >> 20, used >> 20, budget >> 20, reserve >> 20, cold.size());
    }
  }
}

} // namespace

uint64_t g_texture_frame = 1;  // banjo-nx (2026-10-19): g_frame, read inline by TextureFrameLocked

uint64_t g_texture_epoch = 1;  // banjo-nx (2026-10-19, CPU proposal 2)
uint64_t g_static_texture_epoch = 1;  // Static non-RT textures (bumped only on Retire / new resolve BasePage)
uint64_t g_depth_epoch = 1;    // banjo-nx (2026-10-19, render-thread proposal 3)

void AdvanceTextureFrameLocked() {
  ++g_frame;
  g_texture_frame = g_frame;
  ResetExportTexFrameLocked();
  ApplyUnlocksLocked();
  if (g_frame % kEvictCheckFrames == 0)
    EvictIdleTexturesLocked();
  // banjo-nx: banjo_renut_memory_policy.
  if (const uint64_t reserve = banjo::renut_gpu::TextureReserveBytes(); reserve && g_frame % kColdCheckFrames == 0)
    EvictColdTexturesLocked(reserve);
}

void ReleaseHostTexturesInMemoryLocked(u32 physical, u32 size) {
  if (!size)
    return;
  const u32 first_page = (physical & 0x1FFFFFFFu) >> 12;
  const u32 end_page = first_page + ((size + 0xFFFu) >> 12);
  auto inside = [&](u32 page) { return page >= first_page && page < end_page; };
  std::vector<u32> gone;
  for (const auto &[va, t] : g_textures) {
    if (!t)
      continue;
    const u32 base_page = t->desc[1] >> 12;
    const u32 mip_page = t->desc[5] >> 12;
    if (inside(base_page) || (mip_page && inside(mip_page)))
      gone.push_back(va);
  }
  for (u32 va : gone)
    ReleaseHostTextureLocked(va);
}

void NoteTextureUnlocked(u32 resource_va) {
  std::lock_guard lock(g_unlocked_mutex);
  g_unlocked.push_back(resource_va);
}

void FlushTextureFillsLocked() {
  for (const PendingFill &f : g_pending_fills) {
    ReadLevel(f.info, f.fetch, f.src, f.blocks_w, f.blocks_h, f.depth, f.dst, f.row_pitch,
              f.slice_pitch);
  }
  g_pending_fills.clear();
}

HostTexture *FindHostTextureLocked(u32 texture_va) {
  auto it = g_textures.find(texture_va);
  return it != g_textures.end() ? it->second.get() : nullptr;
}

void ReleaseHostTextureLocked(u32 texture_va) {
  auto it = g_textures.find(texture_va);
  if (it == g_textures.end())
    return;
  Retire(*it->second);
  if (TextureMemo &memo = TextureMemoFor(texture_va); memo.va == texture_va)
    memo = {};
  g_textures.erase(it);
}

// banjo-nx (2026-10-19, banjo_deko3d_barrier_lean): a layout only read in, both sides: deko3d has no image layouts,
// and two reads need no ordering.
bool ReadOnlyLayout(plume::RenderTextureLayout layout) {
  return layout == plume::RenderTextureLayout::SHADER_READ || layout == plume::RenderTextureLayout::DEPTH_READ ||
         layout == plume::RenderTextureLayout::COPY_SOURCE || layout == plume::RenderTextureLayout::RESOLVE_SOURCE;
}

void TransitionTextureLocked(HostTexture *texture, plume::RenderTextureLayout layout) {
  if (!texture || !texture->texture || texture->layout == layout)
    return;
  if (IsDeko3D() && banjo::renut_gpu::Deko3DBarrierLeanOn() && ReadOnlyLayout(texture->layout) &&
      ReadOnlyLayout(layout)) {
    texture->layout = layout;
    return;
  }
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  if (!cmd)
    return;
  const bool copy = layout == plume::RenderTextureLayout::COPY_DEST ||
                    layout == plume::RenderTextureLayout::COPY_SOURCE ||
                    layout == plume::RenderTextureLayout::RESOLVE_DEST;
  cmd->barriers(copy ? plume::RenderBarrierStage::COPY : plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(texture->texture.get(), layout));
  texture->layout = layout;
}

inline u32 SyntheticTextureVa(const TextureFetch &fetch) {
  const u32 page = fetch.BasePage() ? fetch.BasePage() : fetch.MipPage();
  const u32 mip_only_bit = (fetch.BasePage() == 0 && fetch.MipPage() != 0) ? 0x2u : 0x0u;
  return 0x80000001u | (page << 12) | ((u32(fetch.Format()) & 0x3Fu) << 2) | mip_only_bit;
}

TextureBinding BindTextureLocked(u32 texture_va, const TextureFetch &device_fetch, BindEffects *fx) {
  TextureBinding binding;
  binding.dimension = HostDimension(device_fetch);
  binding.slot = NullSlot(binding.dimension);
  const bool device_has_pages = device_fetch.IsTexture() &&
                                (device_fetch.BasePage() != 0 || device_fetch.MipPage() != 0);
  if (!texture_va && !device_has_pages)
    return binding;

  const u32 orig_va = texture_va;
  TextureFetch fetch;
  u32 effective_va = texture_va;
  if (texture_va) {
    const auto *header = GuestPtr<const d3d::BaseTexture>(texture_va);
    if (!header) {
      if (!device_has_pages)
        return binding;
      fetch = device_fetch;
      effective_va = SyntheticTextureVa(fetch);
    } else {
      fetch = TextureFetch::FromHeader(header->Format);
#if defined(TIMESHIFT_RECOMP)
      // Match either identical BasePage, or an in-place streaming update where BasePage was 0
      // at SetTexture time and MipPage matches.
      const bool same_pages =
          (fetch.BasePage() == device_fetch.BasePage() && fetch.BasePage() != 0) ||
          (fetch.MipPage() != 0 && fetch.MipPage() == device_fetch.MipPage() &&
           device_fetch.BasePage() == 0);
      const bool same_shape_and_swizzle =
          fetch.IsTexture() && same_pages &&
          ((fetch.dword[0] & 0xFFC003FFu) == (device_fetch.dword[0] & 0xFFC003FFu)) &&
          ((fetch.dword[1] & 0x7FFu) == (device_fetch.dword[1] & 0x7FFu)) &&
          (fetch.dword[2] == device_fetch.dword[2]) &&
          ((fetch.dword[3] & 0x0007FFFFu) == (device_fetch.dword[3] & 0x0007FFFFu)) &&
          ((fetch.dword[5] & 0x600u) == (device_fetch.dword[5] & 0x600u));
      if (!same_shape_and_swizzle) {
        // Stale m_Textures[r] pointer or overwritten stack header: use device_fetch AND
        // switch effective_va so we NEVER clobber or retire g_textures[texture_va]!
        if (!device_has_pages)
          return binding;
        fetch = device_fetch;
        effective_va = SyntheticTextureVa(fetch);
      } else if (std::memcmp(fetch.dword, device_fetch.dword, sizeof(fetch.dword)) != 0) {
        const HostTexture *existing = FindHostTextureLocked(texture_va);
        const bool is_gpu_target =
            (existing && existing->gpu_written) ||
            (device_fetch.BasePage() != 0 &&
             (g_resolve_targets.contains(device_fetch.BasePage()) ||
              g_depth_words.contains(device_fetch.BasePage()))) ||
            (fetch.BasePage() != 0 &&
             (g_resolve_targets.contains(fetch.BasePage()) ||
              g_depth_words.contains(fetch.BasePage())));
        if (is_gpu_target) {
          fetch = device_fetch;
        }
      }
#else
      if (!fetch.IsTexture() || fetch.BasePage() != device_fetch.BasePage())
        fetch = device_fetch;
#endif
    }
  } else {
    if (!device_has_pages)
      return binding;
    fetch = device_fetch;
    effective_va = SyntheticTextureVa(fetch);
  }
  texture_va = effective_va;
  if (!fetch.IsTexture() || (fetch.BasePage() == 0 && fetch.MipPage() == 0))
    return binding;

  u32 desc[6];
  MaskedDesc(fetch, desc);
#if !defined(TIMESHIFT_RECOMP)
  // banjo-nx (2026-10-18, the one-frame colour flashes): a header read while the game rewrites it (Ryujinx run 34: a
  // bloom level's header with dwords 3-5 still zero, read as a 1D texture of other data) dropped the resolve's texture
  // and made one from guest memory. The device's copy, taken at SetTexture, is what the GPU reads: it wins whenever the
  // two describe different data.
  if (device_fetch.IsTexture() && std::memcmp(fetch.dword, device_fetch.dword, sizeof(fetch.dword)) != 0) {
    u32 device_desc[6];
    MaskedDesc(device_fetch, device_desc);
    if (!SameData(desc, device_desc)) {
      static uint32_t logged = 0;
      if (logged++ < 16)
        RGPU_INFO("[flash] frame {}: texture {:08X} bound by the device's fetch constant: its header describes other "
                  "data (desc {:08X} {:08X} {:08X} vs the device's {:08X} {:08X} {:08X})",
                  g_frame, texture_va, desc[1], desc[2], desc[5], device_desc[1], device_desc[2], device_desc[5]);
      fetch = device_fetch;
      std::memcpy(desc, device_desc, sizeof(desc));
    } else {
      // banjo-nx (2026-10-20, the colour flash, banjo_renut_device_swizzle): the same data, other described fields.
      // SetTexture copies dwords 0, 3 and 5 of the header into the device's fetch constant as they are (signs, pitch,
      // tiling; swizzle, number format, exponent adjust; dimension, packed mips, mip address) and changes only dword
      // 4's mip levels (the sampler's MinMipLevel / MaxMipLevel; d3d_native_state.cpp SetTexture): a header that
      // differs in 0, 3 or 5 is stale. Games build headers as stack temporaries (RenderDoc capture of Ryujinx, frame
      // 5437: a bloom level's header rewritten with the swizzle 1,1,0,0 turned the whole frame yellow); the device's
      // copy is what the GPU reads. The periodic report counts them ("[flash] header vs device", by dword).
      u32 differ = 0;
      for (int i = 0; i < 6; ++i)
        differ |= desc[i] != device_desc[i] ? 1u << i : 0u;
      if (differ) {
        banjo::renut_gpu::CountHeaderDescDiffer(differ);
        if (fetch.Swizzle() != device_fetch.Swizzle())
          banjo::renut_gpu::CountDeviceSwizzle(uint32_t(g_frame));
        if (differ & 0x29u) {
          static uint32_t logged = 0;
          if (logged++ < 16)
            RGPU_INFO("[flash] frame {}: texture {:08X} sampled through the device's fetch constant{}: its header (same "
                      "data) is stale: dword0 {:08X}/{:08X} dword3 {:08X}/{:08X} dword5 {:08X}/{:08X} (header/device)",
                      g_frame, texture_va, banjo::renut_gpu::DeviceSwizzleOn() ? "" : " NOT (key off)", desc[0],
                      device_desc[0], desc[3], device_desc[3], desc[5], device_desc[5]);
          if (banjo::renut_gpu::DeviceSwizzleOn()) {
            fetch = device_fetch;
            std::memcpy(desc, device_desc, sizeof(desc));
          }
        }
      }
    }
  }
#endif
  const u32 swizzle = fetch.Swizzle();
  const bool want_srgb = WantsSrgb(fetch);
  const bool is_depth_words = (fetch.Format() == GpuTextureFormat::Fmt8_8_8_8) && (DepthWordsSource(fetch) != nullptr);
  if (!is_depth_words) {
    if (HostTexture *resolved = ResolvedAlias(texture_va, fetch, desc)) {
      resolved->used_frame = g_frame;
      if (resolved->words)
        banjo::renut_gpu::CountDepthFloatSampled();  // banjo-nx (2026-10-18): a depth resolve's float target sampled
#if defined(TIMESHIFT_RECOMP)
      {
        timeshift::telemetry::ScopedTick tex_ho_read(timeshift::telemetry::g_tex_ticks_handover);
        ColourHandOverBeforeReadLocked(*resolved);  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
        FlushResolveMipsLocked(*resolved);  // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips)
      }
#else
      ColourHandOverBeforeReadLocked(*resolved);  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
      FlushResolveMipsLocked(*resolved);  // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips)
#endif
      TransitionTextureLocked(resolved, plume::RenderTextureLayout::SHADER_READ);
      if (fx) {
        fx->transition[0] = resolved;
        fx->float_sampled = resolved->words != nullptr;
      }
      binding.dimension = resolved->dimension;
      const bool resolved_srgb =
          resolved->render_target ? (Jc2SrgbRtOn() && FetchHasGammaSign(fetch)) : want_srgb;
      binding.slot = SlotForSwizzle(*resolved, swizzle, resolved_srgb);
#if defined(TIMESHIFT_RECOMP)
      {
        timeshift::telemetry::ScopedTick tex_ho_slot(timeshift::telemetry::g_tex_ticks_handover);
#endif
        // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): its content where it is.
        if (resolved->handed_from || resolved->held_current) {
          const uint32_t handed = DepthHandOverSlotLocked(
              *resolved, SwizzleMapping(swizzle, resolved->view_swap_red_blue, resolved->host_format), fx);
          if (handed != UINT32_MAX)
            binding.slot = handed;
        }
        if (resolved->colour_from || resolved->colour_current) {  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
          const uint32_t handed = ColourHandOverSlotSrgbLocked(
              *resolved, SwizzleMapping(swizzle, resolved->view_swap_red_blue, resolved->host_format), fx,
              ApplySrgbFormat(resolved->host_format, resolved_srgb));
          if (handed != UINT32_MAX)
            binding.slot = handed;
        }
#if defined(TIMESHIFT_RECOMP)
      }
#endif
      binding.stacked = resolved->stacked;
      binding.scale = resolved->scale;
      binding.lod_scale = resolved->extra_levels ? resolved->scale : RenderScale{};
      binding.has_physical_mips = (resolved->mip_levels > 1);
      binding.gpu_written = true;
      return binding;
    }
  }
  auto &slot = TextureSlot(texture_va);
  // A resolve destination sampled through a fetch constant that differs from
  // its header only in fields that leave the data alone (the mip range, say)
  // keeps what the resolve wrote.
  if (slot && std::memcmp(slot->desc, desc, sizeof(desc)) != 0 &&
      !(slot->gpu_written && SameData(slot->desc, desc))) {
    // banjo-nx (2026-10-18, the one-frame colour flashes): a texture only the GPU has the content of, thrown away for a
    // fetch constant that reads the memory otherwise; the new one is filled from guest memory, which the resolve never
    // wrote (zero: green through the game's colour encoding on deko3d; stale on Vulkan).
    if (slot->gpu_written) {
      static uint32_t logged = 0;
      if (logged++ < 64)
        RGPU_WARN("[flash] frame {}: resolve destination {:08X} ({}x{} fmt {}) dropped for a fetch of other data "
                  "(desc {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} -> {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})",
                  g_frame, texture_va, slot->width, slot->height, u32(slot->guest_format), slot->desc[0],
                  slot->desc[1], slot->desc[2], slot->desc[3], slot->desc[4], slot->desc[5], desc[0], desc[1], desc[2],
                  desc[3], desc[4], desc[5]);
    }
    Retire(*slot);
    slot.reset();
  }
  // What a depth resolve wrote to the memory (only the GPU has it), which is
  // at the resolve's scale; guest data is at the guest size.
  HostTexture *depth_source = DepthWordsSource(fetch);
  if (depth_source) {
    EnsureDepthWordsLocked(*depth_source);  // banjo-nx (banjo_renut_depth_words_lazy)
    if (fx)
      fx->depth_source = true;  // banjo-nx (2026-10-19, render-thread proposal 3)
  }
  const RenderScale scale = depth_source ? depth_source->scale : RenderScale{};
  if (slot && !slot->gpu_written && slot->scale != scale) {
    Retire(*slot);
    slot.reset();
  }
  if (!slot) {
    // banjo-nx (2026-10-18, the colour flashes): memory a resolve wrote, sampled as other data than the resolve's
    // (ResolvedAlias said no) and not as its depth words: this texture is made from guest memory, which only has what
    // the CPU wrote there.
    if (!depth_source) {
      auto it = g_resolve_targets.find(fetch.BasePage());
      if (it != g_resolve_targets.end() && it->second && it->second->texture) {
        static uint32_t logged = 0;
        const HostTexture &r = *it->second;
        if (logged++ < 64)
          RGPU_WARN("[flash] frame {}: texture {:08X} (format {}) made from guest memory over resolve destination "
                    "{:08X} ({}x{} format {}; desc {:08X} {:08X} {:08X} vs {:08X} {:08X} {:08X})",
                    g_frame, texture_va, u32(fetch.Format()), r.guest_va, r.width, r.height, u32(r.guest_format),
                    r.desc[1], r.desc[2], r.desc[5], desc[1], desc[2], desc[5]);
      }
    }
    slot = std::make_unique<HostTexture>();
    slot->guest_va = texture_va;
    std::memcpy(slot->desc, desc, sizeof(desc));
    if (!Create(*slot, fetch, false, plume::RenderFormat::UNKNOWN, false, scale)) {
      static uint32_t logged = 0;
      if (logged++ < 16) {
        RGPU_WARN("Texture {:08X}: format {} {}x{}x{} not supported", texture_va,
                  u32(fetch.Format()), slot->width, slot->height, slot->depth);
      }
      Retire(*slot);
      return binding;  // keep the entry so it is not retried every draw
    }
  }
  HostTexture &t = *slot;
  if (banjo::renut_gpu::ResolveTraceOn() && t.gpu_written && t.trace_frame != g_frame) {
    t.trace_frame = g_frame;  // banjo-nx (package 28): banjo_renut_diag_resolve_trace
    RGPU_INFO("[trace] sample resolved {:08X} ({}x{} levels {} fmt {})", texture_va, t.width, t.height,
              t.mip_levels, u32(t.host_format));
  }
  // One that could not be made is not marked used: it goes once idle, and the
  // next bind tries again (the bindless table may have room by then).
  if (!t.texture)
    return binding;
  t.used_frame = g_frame;

  if (depth_source) {
    // banjo-nx (banjo_gpu_depth_words_view, package 28): the resolve's words themselves, not a copy.
    if (const uint32_t words_slot = WordsViewSlot(t, *depth_source, swizzle); words_slot != UINT32_MAX) {
      t.copied_resolve = 0;  // its own texture has not got them: copied in full if the view is not used later
      TransitionTextureLocked(depth_source->words.get(), plume::RenderTextureLayout::SHADER_READ);
      banjo::renut_gpu::CountDepthWords(true);
      if (fx) {
        fx->transition[0] = depth_source->words.get();
        fx->words_viewed = true;
      }
      if (banjo::renut_gpu::ResolveTraceOn() && t.trace_frame != g_frame) {
        t.trace_frame = g_frame;  // banjo-nx (2026-10-19): which resolves' words are read, by the view
        RGPU_INFO("[trace] sample depth words (view) {:08X} ({}x{}) from the resolve of {:08X}", texture_va, t.width,
                  t.height, depth_source->guest_va);
      }
      binding.dimension = t.dimension;
      binding.slot = words_slot;
      binding.stacked = false;
      binding.scale = t.scale;
      binding.lod_scale = RenderScale{};
      binding.has_physical_mips = false;
      return binding;
    }
    banjo::renut_gpu::CountDepthWords(false);
    if (banjo::renut_gpu::ResolveTraceOn() && t.trace_frame != g_frame) {
      t.trace_frame = g_frame;  // banjo-nx (2026-10-18): which header samples a depth resolve's words
      RGPU_INFO("[trace] sample depth words {:08X} ({}x{}) from the resolve of {:08X}", texture_va, t.width, t.height,
                depth_source->guest_va);
    }
    CopyDepthWords(t, *depth_source);
  } else if (!t.gpu_written) {
    bool handled_by_gpu_export = false;
    u32 exp_min = 0, exp_max = 0;
    const u32 fast_base_phys = fetch.BasePage() << 12;
    if (fast_base_phys && AnyPendingTextureExportBoundsLocked(exp_min, exp_max) &&
        fast_base_phys < exp_max && (uint64_t(fast_base_phys) + (16u << 20)) > exp_min &&
        CanGpuUpdateTextureFromExport(fetch)) {
      u32 pages[2], sizes[2];
      TextureGuestExtent(fetch, pages, sizes);
      static std::vector<TextureExportPiece> exp_pieces;
      bool exp_full = false;
      uint64_t exp_seq = 0;
      if (pages[0] && sizes[0] &&
          FindTextureExportRange(pages[0] << 12, sizes[0], exp_pieces, exp_full, exp_seq)) {
        uint64_t &done_seq = ExportTextureSeqMap()[&t];
        if (t.uploaded && done_seq == exp_seq) {
          t.checked_frame = g_frame;
          handled_by_gpu_export = true;
        } else if (UpdateTextureFromExportLocked(t, fetch, pages[0] << 12, sizes[0], exp_pieces,
                                                 exp_full)) {
          done_seq = exp_seq;
          t.content_hash = 0;
          t.uploaded = true;
          t.resolve_signature = 0;
          t.checked_frame = g_frame;
          handled_by_gpu_export = true;
        }
      }
    }
    if (!handled_by_gpu_export && t.checked_frame != g_frame) {
      t.checked_frame = g_frame;
      if (!fetch.Tiled()) {
        RefreshLinearLocked(t, fetch);
      } else {
        const uint64_t hash = CheckedHash(fetch, t, true);  // banjo-nx (2026-10-19, render-thread proposal 1)
        if (!t.uploaded || hash != t.content_hash) {
          t.content_hash = hash;
          t.uploaded = Upload(t, fetch, false);
        }
      }
    }
    // banjo-nx (2026-10-19, the colour flash): a texture neither a resolve nor an upload filled is sampled with what
    // its new image's memory held (deko3d does not clear it).
    if (!t.gpu_written && !t.uploaded) {
      static uint32_t logged = 0;
      if (logged++ < 32)
        RGPU_WARN("[flash] frame {}: texture {:08X} ({}x{} format {}{}) sampled with nothing written to it (the "
                  "upload from guest memory failed)",
                  g_frame, texture_va, t.width, t.height, u32(fetch.Format()), fetch.Tiled() ? ", tiled" : "");
    }
  }
#if defined(TIMESHIFT_RECOMP)
  {
    timeshift::telemetry::ScopedTick tex_ho_read(timeshift::telemetry::g_tex_ticks_handover);
    ColourHandOverBeforeReadLocked(t);  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
    FlushResolveMipsLocked(t);  // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips)
  }
#else
  ColourHandOverBeforeReadLocked(t);  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
  FlushResolveMipsLocked(t);  // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips)
#endif
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
  if (t.words)
    banjo::renut_gpu::CountDepthFloatSampled();  // banjo-nx (2026-10-18): a depth resolve's float target sampled
  if (fx) {
    fx->transition[0] = &t;
    fx->float_sampled = t.words != nullptr;
  }
  binding.dimension = t.dimension;
  const bool tex_want_srgb =
      t.render_target ? (Jc2SrgbRtOn() && FetchHasGammaSign(fetch)) : want_srgb;
  binding.slot = SlotForSwizzle(t, swizzle, tex_want_srgb);
#if defined(TIMESHIFT_RECOMP)
  {
    timeshift::telemetry::ScopedTick tex_ho_slot(timeshift::telemetry::g_tex_ticks_handover);
#endif
    // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): its content where it is.
    if (t.handed_from || t.held_current) {
      const uint32_t handed = DepthHandOverSlotLocked(
          t, SwizzleMapping(swizzle, t.view_swap_red_blue, t.host_format), fx);
      if (handed != UINT32_MAX)
        binding.slot = handed;
    }
    if (t.colour_from || t.colour_current) {  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
      const uint32_t handed = ColourHandOverSlotSrgbLocked(
          t, SwizzleMapping(swizzle, t.view_swap_red_blue, t.host_format), fx,
          ApplySrgbFormat(t.host_format, tex_want_srgb));
      if (handed != UINT32_MAX)
        binding.slot = handed;
    }
#if defined(TIMESHIFT_RECOMP)
  }
#endif
  binding.stacked = t.stacked;
  binding.scale = t.scale;
  binding.lod_scale = t.extra_levels ? t.scale : RenderScale{};
  binding.has_physical_mips = (t.mip_levels > 1);
  binding.gpu_written = t.gpu_written;
  return binding;
}

void TextureGuestExtent(const TextureFetch &fetch, uint32_t pages[2], uint32_t sizes[2]) {
  // Memo over the fetch constant: while memexport results are pending, every
  // draw asks for its textures' extents (DrawNeedsExportFlush), and the layout
  // math cost more than the rest of the check.
  struct Entry {
    uint32_t key[6];
    uint32_t pages[2];
    uint32_t sizes[2];
    bool valid;
  };
  static_assert(sizeof(fetch.dword) == sizeof(Entry::key));
  // banjo-nx (2026-10-19, render-thread proposal 4): a plain static table of 256 (12 KB): both callers run on the render
  // thread (the draw's export check, KnowGuestExtent), and the thread-local one (48 KB, more than the A57's L1) cost a
  // call to read the thread pointer at every access (-mtp=soft).
  static Entry memo[1024] = {};
  uint32_t key[6];
  std::memcpy(key, fetch.dword, sizeof(key));
  uint32_t hash = 0;
  for (uint32_t word : key)
    hash = (hash ^ word) * 0x9E3779B1u;
  Entry &entry = memo[hash >> 22];
  if (entry.valid && std::memcmp(entry.key, key, sizeof(key)) == 0) {
    std::memcpy(pages, entry.pages, sizeof(entry.pages));
    std::memcpy(sizes, entry.sizes, sizeof(entry.sizes));
    return;
  }

  uint32_t base_bytes, mip_bytes;
  GetTextureDataSizes(fetch, base_bytes, mip_bytes);
  pages[0] = fetch.BasePage();
  sizes[0] = base_bytes;
  pages[1] = mip_bytes ? fetch.MipPage() : 0;
  sizes[1] = mip_bytes;
  std::memcpy(entry.key, key, sizeof(key));
  std::memcpy(entry.pages, pages, sizeof(entry.pages));
  std::memcpy(entry.sizes, sizes, sizeof(entry.sizes));
  entry.valid = true;
}

bool CanGpuUpdateTextureFromExport(const TextureFetch &fetch) {
  if (!fetch.IsTexture() || fetch.Dimension() != TextureDimension::Tex2D || fetch.Stacked())
    return false;
  u32 width = 0, height = 0, depth = 1;
  fetch.Size(width, height, depth);
  if (!width || !height || depth != 1)
    return false;
  if (ComputeTextureMipLevels(fetch, width, height, depth) != 1)
    return false;
  const TextureFormatInfo info = GetTextureFormatInfo(fetch.Format(), AllSigned(fetch));
  if (info.host == plume::RenderFormat::UNKNOWN || info.conversion != TexelConversion::Copy ||
      info.guest_block_bytes != info.host_block_bytes) {
    return false;
  }
  const uint32_t gbpb = info.guest_block_bytes;
  if (gbpb != 2 && gbpb != 4 && gbpb != 8 && gbpb != 16)
    return false;
  const uint32_t bs = info.block_size;
  const uint32_t blocks_w = (width + bs - 1) / bs;
  if (((blocks_w * gbpb) & 3u) != 0)
    return false;
  const TextureLevelLayout layout = GetTextureLevelLayout(fetch, 0);
  if (!layout.page)
    return false;
  if (gbpb == 2 && (layout.tail_x_blocks & 1u) != 0)
    return false;
  u32 pages[2], sizes[2];
  TextureGuestExtent(fetch, pages, sizes);
  return pages[0] != 0 && sizes[0] != 0 && pages[1] == 0;
}

void ResetExportTexFrameLocked() {
  const uint32_t cur = State().frame;
  if (cur < kFramesInFlight) {
    auto &exp = ExpTex();
    exp.staging_used[cur] = 0;
    exp.assembled_used[cur] = 0;
  }
}

HostTexture *GetResolveTextureLocked(u32 texture_va, plume::RenderFormat format, RenderScale scale,
                                     const d3d::TextureFetchConstant *header_format) {
  TextureFetch fetch;
  return ResolveTarget(texture_va, format, scale, header_format, false, fetch);
}

HostTexture *GetResolveTextureLevelLocked(u32 texture_va, plume::RenderFormat format, RenderScale scale,
                                          const d3d::TextureFetchConstant *header_format,
                                          u32 min_mip_levels) {
  TextureFetch fetch;
  return ResolveTarget(texture_va, format, scale, header_format, false, fetch, min_mip_levels);
}

HostTexture *GetDepthResolveTextureLocked(u32 texture_va, RenderScale scale,
                                          const d3d::TextureFetchConstant *header_format) {
  TextureFetch fetch;
  HostTexture *t =
      ResolveTarget(texture_va, kDepthResolveFormat, scale, header_format, true, fetch);
  if (!t)
    return nullptr;
  if (!t->words) {
    auto words = std::make_unique<HostTexture>();
    words->width = t->width;
    words->height = t->height;
    words->scale = t->scale;
    words->alloc_width = t->alloc_width;
    words->alloc_height = t->alloc_height;
    words->host_format = kDepthResolveWordsFormat;
    plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(
        t->alloc_width, t->alloc_height, 1, kDepthResolveWordsFormat);
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
    plume::RenderDevice *device = Video::Device();
    words->texture = device->createTexture(desc);
    if (!TextureCreated(words->texture.get())) {
      ReportDeviceLost(device);
      return nullptr;
    }
    words->texture->setName("renut depth resolve words");
    const plume::RenderTexture *targets[] = {t->texture.get(), words->texture.get()};
    t->depth_framebuffer = device->createFramebuffer(plume::RenderFramebufferDesc(targets, 2));
    if (!t->depth_framebuffer) {
      Video::RetireLocked(std::move(words->texture));
      return nullptr;
    }
    if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
      TransitionTextureLocked(words.get(), plume::RenderTextureLayout::COLOR_WRITE);
      cmd->discardTexture(words->texture.get());
    }
    t->words = std::move(words);
  }
  HostTexture *&words_entry = g_depth_words[fetch.BasePage()];
  if (words_entry != t) {
    words_entry = t;
    ++g_texture_epoch;  // banjo-nx (2026-10-19, render-thread proposal 3): DepthWordsSource's answer changes
  }
  ++g_depth_epoch;  // banjo-nx (2026-10-19): the words of this destination may change with this resolve
  ++t->resolves;
  return t;
}

namespace {

// Single-level color targets the host levels are drawn into (plume's barriers
// cover a whole texture, so a level cannot be drawn while level 0 of the same
// texture is sampled) and multisampled resolves staged in: a bare target
// (texture, layout, size) and its framebuffer, by format and size. Kept for
// reuse.
struct ScratchTarget {
  HostTexture target;
  std::unique_ptr<plume::RenderFramebuffer> framebuffer;
  // Its bindless slot, for the next level down to read (ScratchSlot).
  std::unique_ptr<plume::RenderTextureView> view;
  uint32_t slot = UINT32_MAX;
};

uint32_t ScratchSlot(ScratchTarget &scratch) {
  if (scratch.slot != UINT32_MAX)
    return scratch.slot;
  scratch.view = scratch.target.texture->createTextureView(
      plume::RenderTextureViewDesc::Texture2D(scratch.target.host_format));
  if (!scratch.view)
    return kInvalidDescriptor;
  scratch.slot = Video::AllocateTextureSlotLocked();
  if (scratch.slot != kInvalidDescriptor)
    Video::SetTextureSlotLocked(scratch.slot, scratch.target.texture.get(), scratch.view.get());
  return scratch.slot;
}
std::unordered_map<uint64_t, std::unique_ptr<ScratchTarget>> g_scratch_targets;
// The level pipelines, by render target format.
std::unordered_map<uint32_t, std::unique_ptr<plume::RenderPipeline>> g_mip_pipelines;

ScratchTarget *GetScratchTarget(plume::RenderFormat format, uint32_t width, uint32_t height) {
  const uint64_t key = uint64_t(format) << 40 | uint64_t(width) << 20 | height;
  auto &entry = g_scratch_targets[key];
  if (entry)
    return entry.get();
  auto scratch = std::make_unique<ScratchTarget>();
  HostTexture &t = scratch->target;
  plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(width, height, 1, format);
  desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  plume::RenderDevice *device = Video::Device();
  t.texture = device->createTexture(desc);
  if (!TextureCreated(t.texture.get())) {
    t.texture.reset();
    ReportDeviceLost(device);
    return nullptr;
  }
  t.texture->setName("renut scratch target");
  t.host_format = format;
  t.width = t.alloc_width = width;
  t.height = t.alloc_height = height;
  const plume::RenderTexture *targets[] = {t.texture.get()};
  scratch->framebuffer = device->createFramebuffer(plume::RenderFramebufferDesc(targets, 1));
  if (!scratch->framebuffer) {
    Video::RetireLocked(std::move(t.texture));
    return nullptr;
  }
  // Like a resolve destination, defined before anything writes part of it.
  if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
    TransitionTextureLocked(&t, plume::RenderTextureLayout::COLOR_WRITE);
    cmd->discardTexture(t.texture.get());
  }
  entry = std::move(scratch);
  return entry.get();
}

plume::RenderPipeline *MipPipeline(plume::RenderFormat format) {
  auto &pipeline = g_mip_pipelines[uint32_t(format)];
  if (pipeline)
    return pipeline.get();
  auto &s = State();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.utility_layout.get();
  desc.vertexShader = s.present_vs.get();
  desc.pixelShader = s.texture_mip_ps.get();
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 1;
  desc.renderTargetFormat[0] = format;
  desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
  desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
  pipeline = s.device->createGraphicsPipeline(desc);
  if (!pipeline) {
    RGPU_ERROR("Texture mip pipeline creation failed (format {})", uint32_t(format));
    return nullptr;
  }
  pipeline->setName("renut texture mip");
  return pipeline.get();
}

// Level 0 of 't' without the fetch swizzle, in the texture table.
uint32_t Level0Slot(HostTexture &t) {
  if (t.level0_slot != UINT32_MAX)
    return t.level0_slot;
  plume::RenderTextureViewDesc desc = t.view_desc;
  desc.mipSlice = 0;
  desc.mipLevels = 1;
  desc.componentMapping = plume::RenderComponentMapping();
  t.level0_view = t.texture->createTextureView(desc);
  if (!t.level0_view)
    return kInvalidDescriptor;
  t.level0_slot = Video::AllocateTextureSlotLocked();
  if (t.level0_slot != kInvalidDescriptor)
    Video::SetTextureSlotLocked(t.level0_slot, t.texture.get(), t.level0_view.get());
  return t.level0_slot;
}

// sa2-nx (2026-10-28): sa2_renut_direct_resolve_mips, once.
bool DirectResolveMipsOn() {
  static const bool on = REXCVAR_GET(sa2_renut_direct_resolve_mips);
  return on;
}

// sa2-nx (2026-10-28, sa2_renut_direct_resolve_mips): UpdateResolveMipsLocked on deko3d with each level drawn into
// the texture's own level (a view of it as the target) from the level above (Level0Slot, or a view of that level),
// instead of into a scratch target copied into the level after on the copy engine, which plume_deko3d fences with a
// full barrier on each side (the 3D engine idle for the copy). The same shader, push constants, viewport and region as
// the scratch path: each level's region gets the same texels; nothing outside it is written. A fragment barrier
// (the texture's transition into the read layout) before each level reads the one drawn just before it. False (the
// scratch path runs) when a view or framebuffer cannot be made; nothing has been drawn then.
bool UpdateResolveMipsDirectLocked(HostTexture &t, const plume::RenderRect &rect, plume::RenderPipeline *pipeline,
                                   uint32_t source_slot) {
  auto &s = State();
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  const uint32_t count = std::min(t.extra_levels, kMaxExtraLevels);
  if (t.level_target_views.size() < count) {
    t.level_target_views.resize(count);
    t.level_framebuffers.resize(count);
    t.level_sample_views.resize(count);
    t.level_sample_slots.resize(count, UINT32_MAX);
  }
  // The views, framebuffers and sample slots first: nothing is drawn unless all of them are there.
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t level = i + 1;
    if (!t.level_framebuffers[i]) {
      plume::RenderTextureViewDesc desc = t.view_desc;
      desc.mipSlice = level;
      desc.mipLevels = 1;
      desc.componentMapping = plume::RenderComponentMapping();
      t.level_target_views[i] = t.texture->createTextureView(desc);
      if (!t.level_target_views[i])
        return false;
      const plume::RenderTexture *targets[] = {t.texture.get()};
      const plume::RenderTextureView *views[] = {t.level_target_views[i].get()};
      plume::RenderFramebufferDesc fb(targets, 1);
      fb.colorAttachmentViews = views;
      t.level_framebuffers[i] = s.device->createFramebuffer(fb);
      if (!t.level_framebuffers[i])
        return false;
    }
    if (level < count && t.level_sample_slots[i] == UINT32_MAX) {  // a deeper level is made from this one
      plume::RenderTextureViewDesc desc = t.view_desc;
      desc.mipSlice = level;
      desc.mipLevels = 1;
      desc.componentMapping = plume::RenderComponentMapping();
      t.level_sample_views[i] = t.texture->createTextureView(desc);
      if (!t.level_sample_views[i])
        return false;
      const uint32_t slot = Video::AllocateTextureSlotLocked();
      if (slot == kInvalidDescriptor)
        return false;
      Video::SetTextureSlotLocked(slot, t.texture.get(), t.level_sample_views[i].get());
      t.level_sample_slots[i] = slot;
    }
  }
  // As the scratch path: the rect widened to whole texels of the smallest level.
  const int32_t align = 1 << count;
  const plume::RenderRect aligned(rect.left & ~(align - 1), rect.top & ~(align - 1),
                                  (rect.right + align - 1) & ~(align - 1),
                                  (rect.bottom + align - 1) & ~(align - 1));
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);  // level 0 as written: read
  uint32_t source = source_slot;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t level = i + 1;
    const int32_t span = 1 << level;
    const uint32_t width = std::max(1u, t.alloc_width >> level);
    const uint32_t height = std::max(1u, t.alloc_height >> level);
    const plume::RenderRect region(std::min(aligned.left >> level, int32_t(width)),
                                   std::min(aligned.top >> level, int32_t(height)),
                                   std::min((aligned.right + span - 1) >> level, int32_t(width)),
                                   std::min((aligned.bottom + span - 1) >> level, int32_t(height)));
    if (region.right <= region.left || region.bottom <= region.top)
      break;
    if (i > 0) {
      // The level drawn just before is read: written, then into the read layout (the barrier).
      t.layout = plume::RenderTextureLayout::COLOR_WRITE;
      TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
    }
    cmd->setFramebuffer(t.level_framebuffers[i].get());
    cmd->setGraphicsPipelineLayout(s.utility_layout.get());
    cmd->setPipeline(pipeline);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
    cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
    // Pixel coordinates are texels of the level.
    cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(width), float(height)));
    cmd->setScissors(region);
    UtilityPush push{};
    push.scale[0] = push.scale[1] = 1.0f;
    push.texture_index = source;
    push.sampler_index = kPointClampSamplerSlot;
    push.param0 = 2.0f;
    cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
    cmd->drawInstanced(3, 1, 0, 0);
    if (level < count)
      source = t.level_sample_slots[i];
  }
  // The last level drawn: into the read layout for the draws that sample the texture.
  t.layout = plume::RenderTextureLayout::COLOR_WRITE;
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
  return true;
}

} // namespace

HostTexture *ResolveStagingLocked(const HostTexture *dest) {
  ScratchTarget *scratch = GetScratchTarget(dest->host_format, dest->alloc_width, dest->alloc_height);
  return scratch ? &scratch->target : nullptr;
}

void UpdateResolveMipsLocked(HostTexture *texture, const plume::RenderRect &rect) {
  auto &s = State();
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  if (!texture || !texture->texture || !texture->extra_levels || !cmd || !s.texture_mip_ps)
    return;
  HostTexture &t = *texture;
  plume::RenderPipeline *pipeline = MipPipeline(t.host_format);
  const uint32_t source_slot = Level0Slot(t);
  if (!pipeline || source_slot == kInvalidDescriptor)
    return;
  static const uint32_t kProfileLabel = gpu_profile::Label("resolve host mip levels");
  gpu_profile::Mark(s, kProfileLabel);
  if (IsDeko3D() && t.render_target && DirectResolveMipsOn() && UpdateResolveMipsDirectLocked(t, rect, pipeline, source_slot))
    return;

  // Each level is the 2x2 box of the one above: level 1 of level 0, the rest
  // of the previous level's scratch target. The rect is first widened to
  // whole texels of the smallest level, so each level's region is exactly
  // what the next one reads (the scratch targets are shared, and hold other
  // textures' texels outside what was drawn now).
  struct Level {
    ScratchTarget *scratch;
    plume::RenderRect region;
  };
  Level levels[kMaxExtraLevels] = {};
  const uint32_t count = std::min(t.extra_levels, uint32_t(std::size(levels)));
  const int32_t align = 1 << count;
  const plume::RenderRect aligned(rect.left & ~(align - 1), rect.top & ~(align - 1),
                                  (rect.right + align - 1) & ~(align - 1),
                                  (rect.bottom + align - 1) & ~(align - 1));
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
  uint32_t source = source_slot;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t level = i + 1;
    const int32_t span = 1 << level;
    const uint32_t width = std::max(1u, t.alloc_width >> level);
    const uint32_t height = std::max(1u, t.alloc_height >> level);
    Level &l = levels[i];
    l.region = plume::RenderRect(std::min(aligned.left >> level, int32_t(width)),
                                 std::min(aligned.top >> level, int32_t(height)),
                                 std::min((aligned.right + span - 1) >> level, int32_t(width)),
                                 std::min((aligned.bottom + span - 1) >> level, int32_t(height)));
    if (l.region.right <= l.region.left || l.region.bottom <= l.region.top)
      break;
    l.scratch = GetScratchTarget(t.host_format, width, height);
    if (!l.scratch || source == kInvalidDescriptor) {
      l.scratch = nullptr;
      break;
    }
    if (i > 0) {
      // The level above, drawn just now, is read.
      TransitionTextureLocked(&levels[i - 1].scratch->target, plume::RenderTextureLayout::SHADER_READ);
    }
    TransitionTextureLocked(&l.scratch->target, plume::RenderTextureLayout::COLOR_WRITE);
    cmd->setFramebuffer(l.scratch->framebuffer.get());
    cmd->setGraphicsPipelineLayout(s.utility_layout.get());
    cmd->setPipeline(pipeline);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
    cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
    // Pixel coordinates are texels of the level.
    cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(width), float(height)));
    cmd->setScissors(l.region);
    UtilityPush push{};
    push.scale[0] = push.scale[1] = 1.0f;
    push.texture_index = source;
    push.sampler_index = kPointClampSamplerSlot;
    push.param0 = 2.0f;
    cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
    cmd->drawInstanced(3, 1, 0, 0);
    source = ScratchSlot(*l.scratch);
  }

  TransitionTextureLocked(&t, plume::RenderTextureLayout::COPY_DEST);
  for (uint32_t i = 0; i < count; ++i) {
    const Level &l = levels[i];
    if (!l.scratch)
      continue;
    TransitionTextureLocked(&l.scratch->target, plume::RenderTextureLayout::COPY_SOURCE);
    const plume::RenderBox box(l.region.left, l.region.top, l.region.right, l.region.bottom);
    cmd->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(t.texture.get(), i + 1, 0),
        plume::RenderTextureCopyLocation::Subresource(l.scratch->target.texture.get()),
        uint32_t(l.region.left), uint32_t(l.region.top), 0, &box);
  }
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
}

namespace {

// The host texture's levels in bytes, from its host format.
uint64_t HostTextureBytes(const HostTexture &t) {
  if (!t.texture)
    return 0;
  const uint32_t block = std::max(plume::RenderFormatBlockWidth(t.host_format), 1u);
  const uint64_t block_bytes = plume::RenderFormatSize(t.host_format);
  const uint32_t layers = t.stacked ? StackedLayers(t) : t.depth;
  uint64_t bytes = 0;
  for (uint32_t level = 0; level < t.mip_levels; ++level) {
    const uint64_t w = std::max(1u, t.alloc_width >> level);
    const uint64_t h = std::max(1u, t.alloc_height >> level);
    const uint64_t d = t.dimension == TextureDimension::Tex3D && !t.stacked
                           ? std::max(1u, t.depth >> level)
                           : layers;
    bytes += (w + block - 1) / block * ((h + block - 1) / block) * block_bytes * d;
  }
  if (t.words)
    bytes += HostTextureBytes(*t.words);
  return bytes;
}

} // namespace

TextureMemory TextureMemoryLocked() {
  TextureMemory usage;
  for (const auto &[va, t] : g_textures) {
    if (!t || !t->texture)
      continue;
    const uint64_t bytes = HostTextureBytes(*t);
    ++usage.textures;
    usage.bytes += bytes;
    if (t->render_target) {
      ++usage.resolve_targets;
      usage.resolve_bytes += bytes;
    }
  }
  return usage;
}

namespace {
uint32_t SamplerSlotUncached(const TextureFetch &fetch, RenderScale lod_scale, bool has_physical_mips);
} // namespace

uint32_t SamplerSlotLocked(const TextureFetch &fetch, RenderScale lod_scale, bool has_physical_mips) {
  // Every draw asks for each of its textures: remember the answer by the
  // fetch constant words the sampler state comes from (clamps in 0, format in 1,
  // filters, anisotropy and LOD bias in 3, mip range in 4, border color in 5).
  struct Memo {
    bool valid = false;
    bool has_physical_mips = false;
    u32 words[5] = {};
    RenderScale lod_scale;
    uint32_t min_anisotropy = 1;
    uint32_t slot = 0;
  };
  static Memo memo[256];
  const uint32_t min_anisotropy = MinAnisotropy();
  const u32 words[5] = {
      fetch.dword[0],
      (fetch.dword[1] & 0x3Fu) | (fetch.BasePage() != 0 ? 0x80u : 0u),
      fetch.dword[3],
      fetch.dword[4],
      fetch.dword[5]
  };
  Memo &entry = memo[(words[0] * 0x9E3779B1u ^ words[1] * 0x85EBCA6Bu ^ words[2] * 0xC2B2AE35u ^
                      words[3] ^ words[4] * 0x27D4EB2Fu ^ lod_scale.code * 0x165667B1u ^
                      (has_physical_mips ? 0x517CC1B7u : 0u)) >> 24];
  if (entry.valid && entry.has_physical_mips == has_physical_mips &&
      entry.lod_scale == lod_scale && entry.min_anisotropy == min_anisotropy &&
      std::memcmp(entry.words, words, sizeof(words)) == 0)
    return entry.slot;
  const uint32_t slot = SamplerSlotUncached(fetch, lod_scale, has_physical_mips);
  entry.valid = true;
  entry.has_physical_mips = has_physical_mips;
  std::memcpy(entry.words, words, sizeof(words));
  entry.lod_scale = lod_scale;
  entry.min_anisotropy = min_anisotropy;
  entry.slot = slot;
  return slot;
}

namespace {

// The sampler slot for the fetch constant's sampler state, created the first
// time it is asked for.
uint32_t SamplerSlotUncached(const TextureFetch &fetch, RenderScale lod_scale, bool has_physical_mips) {
  auto address = [](TextureAddress mode) {
    switch (mode) {
    case TextureAddress::Wrap:
      return plume::RenderTextureAddressMode::WRAP;
    case TextureAddress::Mirror:
      return plume::RenderTextureAddressMode::MIRROR;
    case TextureAddress::Border:
    case TextureAddress::MirrorOnceBorder:
      return plume::RenderTextureAddressMode::BORDER;
    case TextureAddress::MirrorOnce:
    case TextureAddress::MirrorOnceBorderHalf:
      return plume::RenderTextureAddressMode::MIRROR_ONCE;
    default:
      return plume::RenderTextureAddressMode::CLAMP;
    }
  };
  auto filter = [](TextureFilter f) {
    return f == TextureFilter::Point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
  };

  plume::RenderSamplerDesc desc;
  desc.addressU = address(fetch.Address(0));
  desc.addressV = address(fetch.Address(1));
  desc.addressW = address(fetch.Address(2));
  desc.magFilter = filter(fetch.MagFilter());
  desc.minFilter = filter(fetch.MinFilter());
  const uint32_t max_mip_level = fetch.MaxMipLevel();
  const bool effective_has_mips = has_physical_mips;
  const uint32_t highest_mip = !effective_has_mips ? 0u : (max_mip_level > 0 ? max_mip_level : 15u);
  // When BasePage == 0 and MipPage != 0, level 0 is not resident in GPU memory (minimum valid level is >= 1).
  // Also honor fetch.MinMipLevel() when mips are present so unstreamed base mips are not sampled.
  const uint32_t requested_min_mip =
      !effective_has_mips ? 0u
      : (fetch.BasePage() == 0 && fetch.MipPage() != 0) ? std::max(1u, fetch.MinMipLevel())
      : (fetch.MipPage() != 0 || fetch.PackedMips())    ? fetch.MinMipLevel()
                                                        : 0u;
  const uint32_t min_mip_level = std::min(requested_min_mip, highest_mip);
  // On Xenos, MipFilter == BaseMap clamps LOD to MinMipLevel (not level 0 when MinMipLevel > 0).
  const uint32_t effective_max_mip =
      (!effective_has_mips || fetch.MipFilter() == TextureFilter::BaseMap) ? min_mip_level : highest_mip;

  if (effective_max_mip == 0 && min_mip_level == 0) {
    desc.mipmapMode = plume::RenderMipmapMode::UNKNOWN;
    desc.minLOD = 0.0f;
    desc.maxLOD = 0.0f;
    desc.anisotropyEnabled = false;
    desc.maxAnisotropy = 1;
  } else {
    desc.mipmapMode = (fetch.MipFilter() == TextureFilter::Point ||
                       fetch.MipFilter() == TextureFilter::BaseMap)
                          ? plume::RenderMipmapMode::NEAREST
                          : plume::RenderMipmapMode::LINEAR;
    // MaxAnisotropy stores 2..5 for ratios 2:1..16:1 (its table at 0x82003E38).
    const uint32_t aniso = fetch.Anisotropy();
    const bool point_sampled =
        (fetch.MinFilter() == TextureFilter::Point || fetch.MagFilter() == TextureFilter::Point);
    const uint32_t min_anisotropy = point_sampled ? 1u : MinAnisotropy();
    const uint32_t guest_aniso = (aniso > 1 && aniso <= 5) ? (1u << (aniso - 1)) : 1u;
    const uint32_t max_aniso = std::max(min_anisotropy, guest_aniso);
    desc.anisotropyEnabled = !point_sampled && (max_aniso > 1) && (effective_max_mip > min_mip_level);
    desc.maxAnisotropy = desc.anisotropyEnabled ? std::min<uint32_t>(max_aniso, 16u) : 1;
    if (desc.anisotropyEnabled) {
      desc.minFilter = plume::RenderFilter::LINEAR;
      desc.magFilter = plume::RenderFilter::LINEAR;
    }
    desc.minLOD = float(min_mip_level);
    desc.maxLOD = float(effective_max_mip);
  }

  // Explicit 10-bit signed extension for Xenos LodBias (dword[4] bits 12..21, S5.5 format)
  const int32_t raw_bias = (int32_t(fetch.dword[4] << 10) >> 22);
  const float lod_bias = float(raw_bias) / 32.0f;
  desc.mipLODBias = std::clamp(lod_bias, -16.0f, 15.0f);
  desc.comparisonEnabled = false;
  desc.comparisonFunc = plume::RenderComparisonFunction::NEVER;

  if (effective_max_mip > 0 && lod_scale.Factor() > 1.0f) {
    desc.minLOD = (fetch.BasePage() == 0 && fetch.MipPage() != 0) ? std::max(desc.minLOD, 1.0f) : 0.0f;
    if (desc.minFilter == plume::RenderFilter::LINEAR) {
      desc.maxLOD = std::min(float(effective_max_mip), std::log2(lod_scale.Factor()));
      desc.mipmapMode = plume::RenderMipmapMode::LINEAR;
    } else {
      desc.maxLOD = 0.0f;
    }
  }
  switch (fetch.BorderColor()) {
  case 1: desc.borderColor = plume::RenderBorderColor::OPAQUE_WHITE; break;
  case 0: desc.borderColor = plume::RenderBorderColor::TRANSPARENT_BLACK; break;
  default: desc.borderColor = plume::RenderBorderColor::OPAQUE_BLACK; break;
  }
  const int32_t bias_quantized = int32_t(std::lround(desc.mipLODBias * 32.0f));
  const uint32_t bias_bits = uint32_t(bias_quantized) & 0x3FFu;
  uint64_t key = uint64_t(desc.addressU) |
                 uint64_t(desc.addressV) << 4 |
                 uint64_t(desc.addressW) << 8 |
                 uint64_t(desc.magFilter) << 12 |
                 uint64_t(desc.minFilter) << 14 |
                 uint64_t(desc.mipmapMode) << 16 |
                 uint64_t(desc.maxAnisotropy) << 18 |
                 uint64_t(effective_max_mip & 0xF) << 24 |
                 uint64_t(uint32_t(fetch.MipFilter()) & 0x3) << 28 |
                 uint64_t(bias_bits & 0xFFu) << 30 |
                 uint64_t(uint32_t(desc.borderColor) & 0x3) << 38 |
                 uint64_t(lod_scale.code & 0xF) << 40 |
                 uint64_t(effective_has_mips ? 1ull : 0ull) << 44 |
                 uint64_t(desc.comparisonEnabled ? 1ull : 0ull) << 45 |
                 uint64_t(uint32_t(desc.comparisonFunc) & 0x7) << 46 |
                 uint64_t(min_mip_level & 0xF) << 49 |
                 uint64_t((bias_bits >> 8) & 0x3u) << 53;
  auto it = g_samplers.find(key);
  if (it != g_samplers.end())
    return it->second;

  auto &s = State();
  uint32_t slot = UINT32_MAX;
  for (uint32_t i = kFirstDynamicSamplerSlot; i < kSamplerDescriptorCount; ++i) {
    if (!s.sampler_slot_used[i]) {
      slot = i;
      break;
    }
  }
  if (slot == UINT32_MAX) {
    static bool logged = false;
    if (!logged) {
      RGPU_WARN("Sampler table full; falling back to linear clamp");
      logged = true;
    }
    return kLinearClampSamplerSlot;
  }
  auto sampler = s.device->createSampler(desc);
  if (!sampler)
    return kLinearClampSamplerSlot;
  s.sampler_slot_used[slot] = true;
  s.sampler_set->setSampler(slot, sampler.get());
  g_sampler_objects.push_back(std::move(sampler));
  g_samplers.emplace(key, slot);
  return slot;
}

} // namespace

HostTexture *FindResolveTargetByPageLocked(u32 base_page) {
  auto it = g_resolve_targets.find(base_page);
  return it != g_resolve_targets.end() ? it->second : nullptr;
}

} // namespace renut::gpu

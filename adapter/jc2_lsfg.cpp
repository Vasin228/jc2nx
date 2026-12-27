// jc2_lsfg.cpp - LSFG 2X (lsfg-deko3d) integration for Just Cause 2 Switch (Deko3D).
// Based on GPL-3.0-or-later lsfg-deko3d (PalindromicBreadLoaf / StevensND / Banh Mi).
#include "jc2_lsfg.h"

#if defined(__SWITCH__)

#include "../integration/lsfg/lsfg_order.h"

#include <deko3d.h>
#include <lsfg/backend/binding.hpp>
#include <lsfg/backend/cache_load.hpp>
#include <lsfg/backend/layout.hpp>
#include <lsfg/backend/schedule.hpp>
#include <lsfg/common/cache_format.hpp>
#include <lsfg/common/cache_store.hpp>
#include <lsfg/common/dksh.hpp>
#include <lsfg/common/error.hpp>
#include <lsfg/common/image_graph.hpp>
#include <lsfg/common/prepare.hpp>
#include <switch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace jc2::lsfg {
namespace {

namespace backend = ::lsfg::backend;
namespace graph = ::lsfg::graph;
namespace order = ::renut::gpu::lsfg_order;

constexpr uint32_t kDescSize = sizeof(DkImageDescriptor);
constexpr uint32_t kSlots = 2;
constexpr uint32_t kCmdMemBytes = 256u * 1024u;
constexpr uint32_t kPresCmdBytes = 64u * 1024u;
constexpr uint64_t kMemoryBudget = 96ull * 1024ull * 1024ull;
constexpr uint32_t kMaxScratch = 65536u;
constexpr size_t kCompileStack = 1u * 1024u * 1024u;  // uam runs on deko3d's 8 MB thread
constexpr size_t kPresentStack = 64u * 1024u;

static_assert(sizeof(DkImageDescriptor) == sizeof(DkSamplerDescriptor));
static_assert(backend::uniform_buffer_stride % DK_UNIFORM_BUF_ALIGNMENT == 0);

bool FileExists(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool ReadFileBytes(const std::string& path, std::vector<uint8_t>& out) {
  out.clear();
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  const long sz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (sz <= 0) {
    std::fclose(f);
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  const size_t got = std::fread(out.data(), 1, out.size(), f);
  std::fclose(f);
  return got == out.size();
}

DkImageFormat FormatOf(graph::Format format) {
  switch (format) {
    case graph::Format::rgba8: return DkImageFormat_RGBA8_Unorm;
    case graph::Format::r8: return DkImageFormat_R8_Unorm;
    case graph::Format::rgba16f: return DkImageFormat_RGBA16_Float;
  }
  return DkImageFormat_None;
}

void DescribeSampler(uint32_t index, DkSampler* sampler) {
  dkSamplerDefaults(sampler);
  sampler->minFilter = DkFilter_Linear;
  sampler->magFilter = DkFilter_Linear;
  sampler->mipFilter = DkMipFilter_Linear;
  const bool edge = (index == uint32_t(graph::Sampler::edge) ||
                     index == backend::introduced_sampler);
  for (DkWrapMode& mode : sampler->wrapMode)
    mode = edge ? DkWrapMode_ClampToEdge : DkWrapMode_ClampToBorder;
  if (index == uint32_t(graph::Sampler::border_white))
    for (auto& ch : sampler->borderColor) ch.value_f = 1.0f;
}

void RecordCopyOrBlit(DkCmdBuf cmd, const DkImageView* src_view, int src_fmt,
                      const DkImageView* dst_view, int dst_fmt, uint32_t w, uint32_t h) {
  const DkImageRect rect{0, 0, 0, w, h, 1};
  if (src_fmt == dst_fmt) {
    dkCmdBufCopyImage(cmd, src_view, &rect, dst_view, &rect, 0);
  } else {
    dkCmdBufBlitImage(cmd, src_view, &rect, dst_view, &rect, 0, 0);
  }
}

struct MemBlock {
  DkMemBlock block = nullptr;
  void* cpu_ptr = nullptr;
  DkGpuAddr gpu_addr = 0;

  MemBlock() = default;
  ~MemBlock() {
    if (block) dkMemBlockDestroy(block);
  }
  MemBlock(const MemBlock&) = delete;
  MemBlock& operator=(const MemBlock&) = delete;

  bool Init(DkDevice dev, uint32_t size, uint32_t flags) {
    const uint32_t aligned = (size + DK_MEMBLOCK_ALIGNMENT - 1u) & ~(DK_MEMBLOCK_ALIGNMENT - 1u);
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, dev, aligned);
    m.flags = flags;
    block = dkMemBlockCreate(&m);
    if (!block) return false;
    if (flags & (DkMemBlockFlags_CpuUncached | DkMemBlockFlags_CpuCached))
      cpu_ptr = dkMemBlockGetCpuAddr(block);
    gpu_addr = dkMemBlockGetGpuAddr(block);
    return true;
  }
};

struct OwnImage {
  MemBlock mem;
  DkImage image{};
  DkImageView view{};

  bool Init(DkDevice dev, uint32_t w, uint32_t h, uint32_t flags) {
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.type = DkImageType_2D;
    lm.flags = flags;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    lm.dimensions[2] = 1;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    if (!mem.Init(dev, static_cast<uint32_t>(dkImageLayoutGetSize(&layout)),
                  DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit))
      return false;
    dkImageInitialize(&image, &layout, mem.block, 0);
    dkImageViewDefaults(&view, &image);
    return true;
  }
};

class Generator {
 public:
  bool Init(DkDevice dev, const std::string& cache_dir, uint32_t width, uint32_t height) {
    w_ = width;
    h_ = height;
    config_.performance = true;
    config_.generated_frames = 1;
    config_.flow_numerator = 1;
    config_.flow_denominator = 2;

    if (const auto rc = ::lsfg::cache::read(cache_dir, cache_); !::lsfg::succeeded(rc)) {
      std::printf("[lsfg] cache read failed (%s): %s\n",
                  std::string(::lsfg::error_name(rc)).c_str(), cache_dir.c_str());
      std::fflush(stdout);
      return false;
    }
    if (const auto rc = graph::build(config_, cache_.graph); !::lsfg::succeeded(rc)) {
      std::printf("[lsfg] graph build failed\n");
      std::fflush(stdout);
      return false;
    }
    ::lsfg::cache::describe(cache_.header, cache_.graph);
    {
      std::vector<::lsfg::cache::PassEntry> passes;
      std::vector<::lsfg::cache::SlotEntry> slots;
      for (const auto& pass : cache_.passes) {
        auto e = pass.entry;
        e.slot_first = static_cast<uint32_t>(slots.size());
        passes.push_back(e);
        slots.insert(slots.end(), pass.slots.begin(), pass.slots.end());
      }
      if (const auto rc = ::lsfg::cache::validate(cache_.header, passes, slots, cache_.graph);
          !::lsfg::succeeded(rc)) {
        std::printf("[lsfg] cache validate failed\n");
        std::fflush(stdout);
        return false;
      }
    }
    if (const auto rc = backend::schedule(cache_.graph, schedule_);
        !::lsfg::succeeded(rc) || schedule_.cycle == 0 ||
        (schedule_.cycle % graph::history_image_count) != 0) {
      std::printf("[lsfg] schedule failed\n");
      std::fflush(stdout);
      return false;
    }

    // Load DKSH shaders
    {
      std::vector<uint32_t> offsets;
      backend::Arena arena;
      max_scratch_ = 0;
      for (const auto& pass : cache_.passes) {
        ::lsfg::dksh::FileHeader hdr{};
        std::memcpy(&hdr, pass.dksh.data(), sizeof(hdr));
        ::lsfg::dksh::ComputeProgram prog{};
        if (!::lsfg::succeeded(::lsfg::dksh::validate(pass.dksh, prog))) {
          std::printf("[lsfg] dksh validate failed\n");
          std::fflush(stdout);
          return false;
        }
        max_scratch_ = std::max(max_scratch_, prog.per_warp_scratch_bytes);
        offsets.push_back(arena.place(hdr.code_size, DK_SHADER_CODE_ALIGNMENT));
      }
      (void)arena.place(DK_SHADER_CODE_UNUSABLE_SIZE, 1);
      if (max_scratch_ > kMaxScratch || arena.overflowed() ||
          !code_.Init(dev, static_cast<uint32_t>(arena.block_size()),
                      DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code)) {
        std::printf("[lsfg] shader code alloc failed (scratch=%u)\n", max_scratch_);
        std::fflush(stdout);
        return false;
      }
      auto* bytes = static_cast<uint8_t*>(code_.cpu_ptr);
      shaders_.assign(cache_.passes.size(), DkShader{});
      for (size_t i = 0; i < cache_.passes.size(); ++i) {
        const auto& pass = cache_.passes[i];
        ::lsfg::dksh::FileHeader hdr{};
        std::memcpy(&hdr, pass.dksh.data(), sizeof(hdr));
        std::memcpy(bytes + offsets[i], pass.dksh.data() + hdr.control_size, hdr.code_size);
        DkShaderMaker maker;
        dkShaderMakerDefaults(&maker, code_.block, offsets[i]);
        maker.control = pass.dksh.data();
        dkShaderInitialize(&shaders_[i], &maker);
        if (!dkShaderIsValid(&shaders_[i])) {
          std::printf("[lsfg] dkShaderInitialize failed pass %zu\n", i);
          std::fflush(stdout);
          return false;
        }
      }
    }

    const backend::Request req{
        .config = config_,
        .precision = ::lsfg::cache::Precision::high,
        .output = {w_, h_},
        .memory_budget_bytes = kMemoryBudget,
    };
    backend::Rejection why{};
    if (!backend::accept(cache_, req, plan_, why)) {
      std::printf("[lsfg] accept failed at %ux%u: %.*s\n", w_, h_,
                  static_cast<int>(why.reason.size()), why.reason.data());
      std::fflush(stdout);
      return false;
    }
    if (!::lsfg::succeeded(backend::describe(cache_.graph, layout_))) return false;
    for (uint32_t d = 0; d < cache_.graph.dispatches.size(); ++d) {
      for (uint32_t p = 0; p < cache_.graph.dispatches[d].variant_count; ++p) {
        backend::DispatchBinding b;
        if (!::lsfg::succeeded(backend::bind(cache_, plan_, layout_, d, p, b))) return false;
      }
    }

    for (uint32_t i = 0; i < kSlots; ++i) {
      if (!history_[i].Init(dev, w_, h_,
                            DkImageFlags_UsageRender | DkImageFlags_UsageLoadStore | DkImageFlags_Usage2DEngine) ||
          !disp_gen_[i].Init(dev, w_, h_,
                             DkImageFlags_UsageLoadStore | DkImageFlags_Usage2DEngine)) {
        std::printf("[lsfg] history/output alloc failed\n");
        std::fflush(stdout);
        return false;
      }
    }

    const size_t count = plan_.images.size();
    std::vector<DkImageLayout> layouts(count);
    std::vector<uint32_t> offsets(count, 0);
    std::vector<bool> owned(count, false);
    images_.assign(count, DkImage{});
    chain_.assign(count, nullptr);
    backend::Arena arena;
    uint32_t gen_idx = 0;
    for (uint32_t i = 0; i < count; ++i) {
      const auto& im = plan_.images[i];
      if (im.role == graph::ImageRole::history) {
        if (i >= graph::history_image_count) return false;
        chain_[i] = &history_[i].image;
        continue;
      }
      if (im.role == graph::ImageRole::generated) {
        if (gen_idx != 0) return false;
        chain_[i] = &disp_gen_[0].image;
        ++gen_idx;
        continue;
      }
      DkImageLayoutMaker m;
      dkImageLayoutMakerDefaults(&m, dev);
      m.flags = DkImageFlags_UsageLoadStore | (im.extent.height <= 8 ? DkImageFlags_CustomTileSize : 0u);
      m.tileSize = DkTileSize_OneGob;
      m.format = FormatOf(im.format);
      m.dimensions[0] = im.extent.width;
      m.dimensions[1] = im.extent.height;
      dkImageLayoutInitialize(&layouts[i], &m);
      offsets[i] = arena.place(static_cast<uint32_t>(dkImageLayoutGetSize(&layouts[i])),
                               dkImageLayoutGetAlignment(&layouts[i]));
      owned[i] = true;
    }
    if (gen_idx != 1 || arena.overflowed() ||
        !image_mem_.Init(dev, static_cast<uint32_t>(arena.block_size()),
                         DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit)) {
      std::printf("[lsfg] pyramid pool alloc failed\n");
      std::fflush(stdout);
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (owned[i]) {
        dkImageInitialize(&images_[i], &layouts[i], image_mem_.block, offsets[i]);
        chain_[i] = &images_[i];
      }
    }

    image_descs_ = layout_.image_descriptors;
    if (!image_set_.Init(dev, (image_descs_ + kSlots) * kDescSize,
                         DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached) ||
        !sampler_set_.Init(dev, backend::sampler_descriptor_count * kDescSize,
                           DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached))
      return false;
    auto* table = static_cast<uint8_t*>(image_set_.cpu_ptr);
    std::memset(table, 0, size_t(image_descs_ + kSlots) * kDescSize);
    for (uint32_t i = 0; i < layout_.images.size(); ++i) {
      const auto& e = layout_.images[i];
      if (!chain_[i]) continue;
      DkImageView v;
      dkImageViewDefaults(&v, chain_[i]);
      if (e.sampled != backend::no_descriptor)
        dkImageDescriptorInitialize(
            reinterpret_cast<DkImageDescriptor*>(table + e.sampled * kDescSize), &v, false, false);
      if (e.storage != backend::no_descriptor)
        dkImageDescriptorInitialize(
            reinterpret_cast<DkImageDescriptor*>(table + e.storage * kDescSize), &v, true, false);
    }
    for (uint32_t k = 0; k < kSlots; ++k) {
      dkImageDescriptorInitialize(
          reinterpret_cast<DkImageDescriptor*>(table + (image_descs_ + k) * kDescSize),
          &disp_gen_[k].view, true, false);
    }
    auto* samps = static_cast<uint8_t*>(sampler_set_.cpu_ptr);
    for (uint32_t i = 0; i < backend::sampler_descriptor_count; ++i) {
      DkSampler s;
      DescribeSampler(i, &s);
      dkSamplerDescriptorInitialize(
          reinterpret_cast<DkSamplerDescriptor*>(samps + i * kDescSize), &s);
    }

    if (plan_.uniform_buffers) {
      if (!uniforms_.Init(dev, plan_.uniform_buffers * backend::uniform_buffer_stride,
                          DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached))
        return false;
      auto* u = static_cast<uint8_t*>(uniforms_.cpu_ptr);
      for (uint32_t i = 0; i < plan_.uniform_buffers; ++i) {
        const graph::ConstantBuffer cb = graph::constant_buffer(i, config_);
        std::memcpy(u + i * backend::uniform_buffer_stride, &cb, sizeof(cb));
      }
    }

    if (!cmd_mem_.Init(dev, kSlots * kCmdMemBytes,
                       DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached))
      return false;
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, dev);
    cmd_ = dkCmdBufCreate(&cm);
    if (!cmd_) return false;

    hazards_.assign(cache_.graph.images.size(), 0);
    hazard_images_.reserve(cache_.graph.images.size());
    waves_.assign(schedule_.cycle, {});
    for (uint32_t p = 0; p < schedule_.cycle; ++p) {
      std::vector<order::Step> plain;
      if (!order::Waves(cache_.graph, p, waves_[p]) ||
          !order::SameResult(cache_.graph, p, waves_[p]) ||
          !order::GraphOrder(cache_.graph, p, plain) ||
          order::Waits(waves_[p]) > order::Waits(plain)) {
        waves_.clear();
        break;
      }
    }

    std::printf("[lsfg] ready %ux%u perf flow 1/2 x2: %zu passes, %.1f MiB, scratch %u\n",
                w_, h_, cache_.passes.size(), double(arena.used()) / 1048576.0, max_scratch_);
    std::fflush(stdout);
    return true;
  }

  ~Generator() {
    if (cmd_) dkCmdBufDestroy(cmd_);
  }

  uint32_t width() const { return w_; }
  uint32_t height() const { return h_; }
  uint32_t input_index() const { return phase_ % graph::history_image_count; }
  const OwnImage& history(uint32_t k) const { return history_[k % kSlots]; }
  const OwnImage& generated(uint32_t k) const { return disp_gen_[k % kSlots]; }
  void reset() { frames_since_reset_ = 0; }
  bool ready() const { return frames_since_reset_ > schedule_.warmup_frames; }

  bool RecordAndSubmit(DkQueue queue, uint32_t slot, const DkImageView* src_view, int src_fmt,
                       DkFence* ready_fence) {
    dkCmdBufClear(cmd_);
    dkCmdBufAddMemory(cmd_, cmd_mem_.block, slot * kCmdMemBytes, kCmdMemBytes);
    dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    RecordCopyOrBlit(cmd_, src_view, src_fmt, &history_[slot].view, DkImageFormat_RGBA8_Unorm, w_, h_);
    dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);

    dkCmdBufBindImageDescriptorSet(cmd_, image_set_.gpu_addr, image_descs_ + kSlots);
    dkCmdBufBindSamplerDescriptorSet(cmd_, sampler_set_.gpu_addr, backend::sampler_descriptor_count);

    for (const uint32_t img : hazard_images_) hazards_[img] = 0;
    hazard_images_.clear();

    const int direct = static_cast<int>(slot);
    if (!waves_.empty() && phase_ < waves_.size() &&
        waves_[phase_].size() == cache_.graph.dispatches.size()) {
      for (const order::Step& step : waves_[phase_]) {
        if (step.wait)
          dkCmdBufBarrier(cmd_, DkBarrier_Primitives,
                          step.invalidate ? uint32_t(DkInvalidateFlags_Image) : 0u);
        backend::DispatchBinding binding;
        if (!::lsfg::succeeded(backend::bind(cache_, plan_, layout_, step.dispatch, phase_, binding)))
          return false;
        Emit(cmd_, binding, direct);
      }
    } else {
      for (uint32_t d = 0; d < cache_.graph.dispatches.size(); ++d) {
        RecordPlain(cmd_, d, direct);
      }
    }

    dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    const DkCmdList list = dkCmdBufFinishList(cmd_);
    dkQueueSubmitCommands(queue, list);
    dkQueueSignalFence(queue, ready_fence, true);
    dkQueueFlush(queue);

    phase_ = (phase_ + 1u) % schedule_.cycle;
    ++frames_since_reset_;
    return true;
  }

 private:
  void RecordPlain(DkCmdBuf cmd, uint32_t dispatch, int direct) {
    backend::DispatchBinding b;
    if (!::lsfg::succeeded(backend::bind(cache_, plan_, layout_, dispatch, phase_, b))) return;
    bool wait = false;
    uint32_t inv = 0;
    for (uint32_t i = 0; i < b.texture_count; ++i)
      if (hazards_[b.textures[i].image] & 2u) { wait = true; inv |= DkInvalidateFlags_Image; }
    for (uint32_t i = 0; i < b.storage_count; ++i)
      if (hazards_[b.storages[i].image] != 0) wait = true;
    if (wait) {
      dkCmdBufBarrier(cmd, DkBarrier_Primitives, inv);
      for (uint32_t img : hazard_images_) hazards_[img] = 0;
      hazard_images_.clear();
    }
    for (uint32_t i = 0; i < b.texture_count; ++i) {
      const uint32_t img = b.textures[i].image;
      if (!hazards_[img]) hazard_images_.push_back(img);
      hazards_[img] |= 1u;
    }
    for (uint32_t i = 0; i < b.storage_count; ++i) {
      const uint32_t img = b.storages[i].image;
      if (!hazards_[img]) hazard_images_.push_back(img);
      hazards_[img] |= 2u;
    }
    Emit(cmd, b, direct);
  }

  void Emit(DkCmdBuf cmd, const backend::DispatchBinding& b, int direct) {
    const DkShader* sh = &shaders_[b.pass];
    dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &sh, 1);
    std::array<DkResHandle, backend::max_texture_slots> texs{};
    uint32_t ntex = 0;
    for (uint32_t i = 0; i < b.texture_count; ++i) {
      const auto& t = b.textures[i];
      texs[t.slot] = dkMakeTextureHandle(t.descriptor, t.sampler);
      ntex = std::max(ntex, t.slot + 1u);
    }
    if (ntex) dkCmdBufBindTextures(cmd, DkStage_Compute, 0, texs.data(), ntex);
    std::array<DkResHandle, backend::max_storage_slots> imgs{};
    uint32_t nimg = 0;
    for (uint32_t i = 0; i < b.storage_count; ++i) {
      const auto& s = b.storages[i];
      const bool out = (direct >= 0 && s.image == graph::history_image_count);
      imgs[s.slot] = dkMakeImageHandle(out ? image_descs_ + uint32_t(direct) : s.descriptor);
      nimg = std::max(nimg, s.slot + 1u);
    }
    if (nimg) dkCmdBufBindImages(cmd, DkStage_Compute, 0, imgs.data(), nimg);
    if (b.uniform_slot != backend::no_slot) {
      dkCmdBufBindUniformBuffer(cmd, DkStage_Compute, b.uniform_slot,
                                uniforms_.gpu_addr + b.uniform_buffer * backend::uniform_buffer_stride,
                                backend::uniform_buffer_stride);
    }
    dkCmdBufDispatchCompute(cmd, b.groups_x, b.groups_y, 1);
  }

  uint32_t w_ = 0, h_ = 0;
  graph::Config config_{};
  ::lsfg::cache::Loaded cache_{};
  backend::Schedule schedule_{};
  backend::Plan plan_{};
  backend::DescriptorLayout layout_{};
  MemBlock code_, image_mem_, image_set_, sampler_set_, uniforms_, cmd_mem_;
  DkCmdBuf cmd_ = nullptr;
  std::vector<DkShader> shaders_;
  std::vector<DkImage> images_;
  std::vector<const DkImage*> chain_;
  std::array<OwnImage, kSlots> history_;
  std::array<OwnImage, kSlots> disp_gen_;
  std::vector<uint8_t> hazards_;
  std::vector<uint32_t> hazard_images_;
  std::vector<std::vector<order::Step>> waves_;
  uint32_t image_descs_ = 0;
  uint32_t phase_ = 0;
  uint32_t frames_since_reset_ = 0;
  uint32_t max_scratch_ = 0;
};

struct PresentJob {
  uint32_t slot = 0;
  bool emit_gen = false;
};

struct State {
  std::string game_root;
  std::string dll_path;
  std::string cache_dir;
  std::string write_cache_dir;

  DkDevice device = nullptr;
  DkSwapchain swapchain = nullptr;
  const DkImage* sc_images = nullptr;
  const DkImageView* sc_views = nullptr;
  int sc_count = 0;
  int sc_format = DkImageFormat_RGBA8_Unorm;
  int width = 0;
  int height = 0;

  std::atomic<bool> enabled{false};
  std::atomic<int> status{kNotInstalled};
  std::atomic<int> compile_done{0};
  std::atomic<int> compile_total{25};
  std::atomic<bool> frame_active{false};
  std::atomic<bool> compile_started{false};
  bool compile_thread_created = false;
  Thread compile_thread{};

  std::unique_ptr<Generator> gen;
  uint32_t active_slot = 0;
  bool drain_needed = false;

  DkQueue present_queue = nullptr;
  DkCmdBuf present_cmd = nullptr;
  MemBlock present_cmd_mem;
  DkFence ready[kSlots]{};
  DkFence done[kSlots]{};
  bool done_used[kSlots]{false, false};
  bool busy[kSlots]{false, false};
  uint32_t interval_now = 1;
  std::deque<PresentJob> jobs;
  Mutex mutex{};
  CondVar cv{};
  bool sync_init = false;
  bool worker_started = false;
  bool worker_stop = false;
  Thread worker_thread{};
};

State g;

void InitSync() {
  if (!g.sync_init) {
    mutexInit(&g.mutex);
    condvarInit(&g.cv);
    g.sync_init = true;
  }
}

void RefreshPaths() {
  const std::string local_cache = g.game_root + "/lsfg/Cache/Deko3D/Performance";
  const std::string local_dll = g.game_root + "/lsfg/Lossless.dll";
  g.write_cache_dir = local_cache;
  if (FileExists(local_cache + "/manifest.bin")) {
    g.cache_dir = local_cache;
    g.status.store(kReady, std::memory_order_release);
  } else if (FileExists(local_dll)) {
    g.dll_path = local_dll;
    g.status.store(kReadyDll, std::memory_order_release);
  } else {
    g.status.store(kNotInstalled, std::memory_order_release);
  }
}

void CompileWorker(void*) {
  std::printf("[lsfg] compile start: %s -> %s\n", g.dll_path.c_str(), g.write_cache_dir.c_str());
  std::fflush(stdout);
  std::vector<uint8_t> dll_bytes;
  if (!ReadFileBytes(g.dll_path, dll_bytes)) {
    std::printf("[lsfg] failed to read %s\n", g.dll_path.c_str());
    std::fflush(stdout);
    g.status.store(kError, std::memory_order_release);
    g.enabled.store(false, std::memory_order_release);
    return;
  }

  ::lsfg::prepare::Options opts{};
  opts.precision = ::lsfg::shaders::Precision::high;
  opts.graph.performance = true;
  opts.graph.hdr = false;
  opts.graph.generated_frames = 1;
  opts.graph.flow_numerator = 1;
  opts.graph.flow_denominator = 2;
  opts.translation.glsl_version = 450;
  opts.translation.unformatted_storage_image_format = ::lsfg::spirv::ImageFormat::rgba8;

  g.compile_done.store(0, std::memory_order_relaxed);
  g.compile_total.store(25, std::memory_order_relaxed);

  ::lsfg::prepare::Result res;
  const auto rc = ::lsfg::prepare::run(
      dll_bytes, opts, res,
      [](const ::lsfg::prepare::ModuleReport& rep) {
        const int d = g.compile_done.fetch_add(1, std::memory_order_relaxed) + 1;
        std::printf("[lsfg] compiled %d/25 %s (dksh=%zuB regs=%u scratch=%u)\n",
                    d, rep.name.c_str(), rep.dksh_bytes, rep.registers, rep.scratch_bytes);
        std::fflush(stdout);
      });
  if (!::lsfg::succeeded(rc)) {
    std::printf("[lsfg] prepare failed: %s\n", std::string(::lsfg::error_name(rc)).c_str());
    std::fflush(stdout);
    g.status.store(kError, std::memory_order_release);
    g.enabled.store(false, std::memory_order_release);
    return;
  }
  const auto wrc = ::lsfg::cache::write(g.write_cache_dir, res.contents);
  fsdevCommitDevice("sdmc");
  if (!::lsfg::succeeded(wrc)) {
    std::printf("[lsfg] cache write failed: %s\n", std::string(::lsfg::error_name(wrc)).c_str());
    std::fflush(stdout);
    g.status.store(kError, std::memory_order_release);
    g.enabled.store(false, std::memory_order_release);
    return;
  }
  g.cache_dir = g.write_cache_dir;
  std::printf("[lsfg] compile OK: %zu modules -> %s\n", res.modules.size(), g.cache_dir.c_str());
  std::fflush(stdout);
  g.status.store(kReady, std::memory_order_release);
}

void MaybeStartCompile() {
  if (g.status.load(std::memory_order_acquire) != kReadyDll) return;
  bool expected = false;
  if (!g.compile_started.compare_exchange_strong(expected, true)) return;
  g.status.store(kCompiling, std::memory_order_release);
  if (R_FAILED(threadCreate(&g.compile_thread, CompileWorker, nullptr, nullptr,
                            kCompileStack, 0x3B, -2))) {
    g.status.store(kError, std::memory_order_release);
    g.enabled.store(false, std::memory_order_release);
    return;
  }
  g.compile_thread_created = true;
  threadStart(&g.compile_thread);
}

void PresentWorker(void*) {
  for (;;) {
    PresentJob job{};
    mutexLock(&g.mutex);
    while (g.jobs.empty() && !g.worker_stop) {
      condvarWait(&g.cv, &g.mutex);
    }
    if (g.jobs.empty() && g.worker_stop) {
      mutexUnlock(&g.mutex);
      break;
    }
    job = g.jobs.front();
    mutexUnlock(&g.mutex);

    const uint32_t k = job.slot;
    const uint32_t w = static_cast<uint32_t>(g.width);
    const uint32_t h = static_cast<uint32_t>(g.height);
    dkQueueWaitFence(g.present_queue, &g.ready[k]);

    auto present_one = [&](const OwnImage& src, uint32_t sub) {
      const int target = dkQueueAcquireImage(g.present_queue, g.swapchain);
      if (target < 0 || !g.sc_views) return;
      dkCmdBufClear(g.present_cmd);
      dkCmdBufAddMemory(g.present_cmd, g.present_cmd_mem.block, (k * 2u + sub) * kPresCmdBytes, kPresCmdBytes);
      dkCmdBufBarrier(g.present_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
      RecordCopyOrBlit(g.present_cmd, &src.view, DkImageFormat_RGBA8_Unorm,
                       &g.sc_views[target], g.sc_format, w, h);
      dkCmdBufBarrier(g.present_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
      const DkCmdList list = dkCmdBufFinishList(g.present_cmd);
      dkQueueSubmitCommands(g.present_queue, list);
      if (g.interval_now != 1u) {
        dkSwapchainSetSwapInterval(g.swapchain, 1u);
        g.interval_now = 1u;
      }
      dkQueuePresentImage(g.present_queue, g.swapchain, target);
      dkQueueFlush(g.present_queue);
    };

    if (job.emit_gen && g.gen) {
      present_one(g.gen->generated(k), 0u);
    }
    if (g.gen) {
      present_one(g.gen->history(k), 1u);
    }

    dkQueueSignalFence(g.present_queue, &g.done[k], true);
    dkQueueFlush(g.present_queue);

    mutexLock(&g.mutex);
    if (!g.jobs.empty()) g.jobs.pop_front();
    g.busy[k] = false;
    g.done_used[k] = true;
    condvarWakeAll(&g.cv);
    mutexUnlock(&g.mutex);
  }
}

bool EnsurePresentWorker() {
  if (g.worker_started) return true;
  InitSync();
  DkQueueMaker qm;
  dkQueueMakerDefaults(&qm, g.device);
  qm.flags = DkQueueFlags_Graphics;
  qm.commandMemorySize = DK_QUEUE_MIN_CMDMEM_SIZE;
  qm.flushThreshold = DK_QUEUE_MIN_CMDMEM_SIZE / 8;
  g.present_queue = dkQueueCreate(&qm);
  if (!g.present_queue) return false;
  DkCmdBufMaker cm;
  dkCmdBufMakerDefaults(&cm, g.device);
  g.present_cmd = dkCmdBufCreate(&cm);
  if (!g.present_cmd ||
      !g.present_cmd_mem.Init(g.device, kSlots * 2u * kPresCmdBytes,
                              DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached))
    return false;
  g.worker_stop = false;
  if (R_FAILED(threadCreate(&g.worker_thread, PresentWorker, nullptr, nullptr,
                            kPresentStack, 0x2C, -2)))
    return false;
  g.worker_started = true;
  threadStart(&g.worker_thread);
  return true;
}

}  // namespace

void Init(const char* game_root) {
  InitSync();
  g.game_root = game_root ? game_root : "sdmc:/switch/jc2";
  RefreshPaths();
  std::printf("[lsfg] init status=%d dll=%s cache=%s\n",
              g.status.load(std::memory_order_acquire),
              g.dll_path.c_str(), g.cache_dir.c_str());
  std::fflush(stdout);
}

void Configure(void* dk_device, int width, int height, int sc_format,
               const void* sc_images, const void* sc_views, int sc_count) {
  if (g.gen && (int(g.gen->width()) != width || int(g.gen->height()) != height)) {
    Drain(g.swapchain, g.interval_now);
    g.gen.reset();
  }
  g.device = static_cast<DkDevice>(dk_device);
  g.width = width;
  g.height = height;
  g.sc_format = sc_format;
  g.sc_images = static_cast<const DkImage*>(sc_images);
  g.sc_views = static_cast<const DkImageView*>(sc_views);
  g.sc_count = sc_count;
}

bool IsEnabled() {
  return g.enabled.load(std::memory_order_acquire);
}

void SetEnabled(bool enabled) {
  if (enabled) {
    const int st = g.status.load(std::memory_order_acquire);
    if (st == kNotInstalled || st == kError) {
      g.enabled.store(false, std::memory_order_release);
      return;
    }
    g.enabled.store(true, std::memory_order_release);
    if (st == kReadyDll) MaybeStartCompile();
  } else {
    g.enabled.store(false, std::memory_order_release);
  }
}

void Toggle() {
  SetEnabled(!IsEnabled());
}

Status GetStatus(int* out_done, int* out_total) {
  if (out_done) *out_done = g.compile_done.load(std::memory_order_relaxed);
  if (out_total) *out_total = g.compile_total.load(std::memory_order_relaxed);
  return static_cast<Status>(g.status.load(std::memory_order_acquire));
}

void FormatLabel(char* buf, size_t cap) {
  if (!buf || cap == 0) return;
  const Status st = GetStatus();
  if (st == kNotInstalled) { std::snprintf(buf, cap, "NO DLL"); return; }
  if (st == kCompiling) {
    std::snprintf(buf, cap, "COMP %d/%d",
                  g.compile_done.load(std::memory_order_relaxed),
                  g.compile_total.load(std::memory_order_relaxed));
    return;
  }
  if (st == kError) { std::snprintf(buf, cap, "ERR"); return; }
  std::snprintf(buf, cap, IsEnabled() ? "ON" : "OFF");
}

void Drain(void* dk_swapchain, uint32_t base_swap_interval) {
  DkSwapchain sc = static_cast<DkSwapchain>(dk_swapchain);
  if (g.worker_started) {
    mutexLock(&g.mutex);
    while (!g.jobs.empty() || g.busy[0] || g.busy[1]) {
      condvarWait(&g.cv, &g.mutex);
    }
    mutexUnlock(&g.mutex);
    if (g.present_queue) dkQueueWaitIdle(g.present_queue);
  }
  if (sc && g.interval_now != base_swap_interval) {
    dkSwapchainSetSwapInterval(sc, base_swap_interval);
    g.interval_now = base_swap_interval;
  }
  if (g.gen) g.gen->reset();
  g.drain_needed = false;
  g.frame_active.store(false, std::memory_order_relaxed);
}

int AcquireSlot(void* dk_swapchain, uint32_t base_swap_interval) {
  g.swapchain = static_cast<DkSwapchain>(dk_swapchain);
  const bool en = g.enabled.load(std::memory_order_acquire);
  const int st = g.status.load(std::memory_order_acquire);
  if (!en || st != kReady || !g.device || !g.swapchain || g.width <= 0 || g.height <= 0) {
    if (g.drain_needed) Drain(dk_swapchain, base_swap_interval);
    g.frame_active.store(false, std::memory_order_relaxed);
    return -1;
  }
  if (!g.gen) {
    auto made = std::make_unique<Generator>();
    if (!made->Init(g.device, g.cache_dir, uint32_t(g.width), uint32_t(g.height))) {
      g.status.store(kError, std::memory_order_release);
      g.enabled.store(false, std::memory_order_release);
      g.frame_active.store(false, std::memory_order_relaxed);
      return -1;
    }
    if (!EnsurePresentWorker()) {
      g.status.store(kError, std::memory_order_release);
      g.enabled.store(false, std::memory_order_release);
      g.frame_active.store(false, std::memory_order_relaxed);
      return -1;
    }
    g.gen = std::move(made);
    g.interval_now = base_swap_interval;
  }

  const uint32_t k = g.gen->input_index();
  mutexLock(&g.mutex);
  while (g.busy[k]) condvarWait(&g.cv, &g.mutex);
  const bool wait_done = g.done_used[k];
  mutexUnlock(&g.mutex);
  if (wait_done) dkFenceWait(&g.done[k], 5000000000LL);

  g.active_slot = k;
  g.drain_needed = true;
  g.frame_active.store(true, std::memory_order_relaxed);
  return static_cast<int>(k);
}

bool IsFrameActive() {
  return g.frame_active.load(std::memory_order_relaxed);
}

bool SubmitAndPresent(void* dk_queue, const void* src_image, const void* src_view, int src_format) {
  (void)src_image;
  DkQueue queue = static_cast<DkQueue>(dk_queue);
  if (!g.gen || !g.frame_active.load(std::memory_order_relaxed)) return false;

  const uint32_t k = g.active_slot;
  const bool was_ready = g.gen->ready();
  if (!g.gen->RecordAndSubmit(queue, k, static_cast<const DkImageView*>(src_view),
                              src_format, &g.ready[k])) {
    g.frame_active.store(false, std::memory_order_relaxed);
    return false;
  }

  mutexLock(&g.mutex);
  g.busy[k] = true;
  g.jobs.push_back(PresentJob{.slot = k, .emit_gen = was_ready});
  condvarWakeAll(&g.cv);
  mutexUnlock(&g.mutex);
  g.frame_active.store(false, std::memory_order_relaxed);
  return true;
}

void Shutdown() {
  if (g.compile_thread_created) {
    threadWaitForExit(&g.compile_thread);
    threadClose(&g.compile_thread);
    g.compile_thread_created = false;
  }
  if (g.worker_started) {
    mutexLock(&g.mutex);
    g.worker_stop = true;
    condvarWakeAll(&g.cv);
    mutexUnlock(&g.mutex);
    threadWaitForExit(&g.worker_thread);
    threadClose(&g.worker_thread);
    g.worker_started = false;
  }
  if (g.present_queue) dkQueueWaitIdle(g.present_queue);
  g.gen.reset();
  if (g.present_cmd) { dkCmdBufDestroy(g.present_cmd); g.present_cmd = nullptr; }
  if (g.present_queue) { dkQueueDestroy(g.present_queue); g.present_queue = nullptr; }
  g.frame_active.store(false, std::memory_order_relaxed);
}

}  // namespace jc2::lsfg

#else

namespace jc2::lsfg {
void Init(const char*) {}
void Shutdown() {}
bool IsEnabled() { return false; }
void SetEnabled(bool) {}
void Toggle() {}
Status GetStatus(int* d, int* t) { if (d) *d = 0; if (t) *t = 0; return kNotInstalled; }
void FormatLabel(char* b, size_t c) { if (b && c) b[0] = '\0'; }
void Configure(void*, int, int, int, const void*, const void*, int) {}
int AcquireSlot(void*, uint32_t) { return -1; }
bool IsFrameActive() { return false; }
bool SubmitAndPresent(void*, const void*, const void*, int) { return false; }
void Drain(void*, uint32_t) {}
}  // namespace jc2::lsfg

#endif

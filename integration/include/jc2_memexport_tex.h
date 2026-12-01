#pragma once

#include <cstdint>
#include <vector>

namespace plume {
class RenderBuffer;
}

namespace renut::gpu {

struct TextureFetch;

struct TextureExportPiece {
  uint32_t slot = 0;
  uint32_t target_offset = 0;
  uint64_t src_offset = 0;
  uint32_t size = 0;
  uint64_t seq = 0;
};

// Defined in patched_draw.cpp:
bool FindTextureExportRange(uint32_t base, uint32_t size,
                            std::vector<TextureExportPiece> &pieces_out,
                            bool &fully_covered_out, uint64_t &max_seq_out);
plume::RenderBuffer *GetMemExportBufferLocked(uint32_t slot);
void InvalidateBoundAfterComputeLocked();

// Defined in patched_textures.cpp:
bool CanGpuUpdateTextureFromExport(const TextureFetch &fetch);
void ResetExportTexFrameLocked();

} // namespace renut::gpu

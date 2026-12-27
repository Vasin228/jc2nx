#pragma once

#include <cstddef>
#include <cstdint>

namespace jc2::lsfg {

enum Status : int {
  kNotInstalled = 0,
  kReadyDll = 1,
  kCompiling = 2,
  kReady = 3,
  kError = 4,
};

void Init(const char* game_root);
void Shutdown();

bool IsEnabled();
void SetEnabled(bool enabled);
void Toggle();

Status GetStatus(int* out_done = nullptr, int* out_total = nullptr);
void FormatLabel(char* buf, size_t cap);

// Called by Deko3DSwapChain on the render thread.
void Configure(void* dk_device, int width, int height, int sc_format,
               const void* sc_images, const void* sc_views, int sc_count);
// Returns >= 0 slot index when LSFG owns the swapchain this frame; returns -1 to use normal acquire.
int AcquireSlot(void* dk_swapchain, uint32_t base_swap_interval);
// True if AcquireSlot activated LSFG for the current frame.
bool IsFrameActive();
// Blits/copies rendered frame into history[k], dispatches LSFG compute on dk_queue, queues 2x present.
bool SubmitAndPresent(void* dk_queue, const void* src_image, const void* src_view, int src_format);
// Drains pending present jobs and restores base_swap_interval.
void Drain(void* dk_swapchain, uint32_t base_swap_interval);

}  // namespace jc2::lsfg

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace timeshift::d3d6274 {

// Static evidence: adapter/jc2_d3d9328_profile.json (Just Cause 2, XDK 2.0.9328).
inline constexpr uint32_t kCreateDevice = 0x821BA370;
inline constexpr uint32_t kInitializePresentation = 0x821C3538;
inline constexpr uint32_t kInitializeApiState = 0x821D5C10;
inline constexpr uint32_t kReleaseDevice = 0x821B9DC8;
inline constexpr uint32_t kInitializeCriticalSection = 0x82E6570C;
inline constexpr uint32_t kGlobalDeviceImport = 0x820006B4;
inline constexpr uint32_t kDeviceBytes = 24320;
inline constexpr uint32_t kNoHardwareType = 2;
inline constexpr uint32_t kOutOfMemory = 0x8007000E;
inline constexpr uint32_t kInvalidArgument = 0x80070057;

namespace offset {
inline constexpr uint32_t ring = 48;
inline constexpr uint32_t ring_limit = 52;
inline constexpr uint32_t ring_guarantee = 56;
inline constexpr uint32_t fence_completion = 10896;
inline constexpr uint32_t presentation_scratch = 10900;
inline constexpr uint32_t fence_tag = 10908;
inline constexpr uint32_t flags = 10940;
inline constexpr uint32_t flags1 = 10941;
inline constexpr uint32_t ring_flags_tail = 15128;
inline constexpr uint32_t critical_section0 = 15152;
inline constexpr uint32_t critical_section1 = 15180;
inline constexpr uint32_t hardware_sentinel0 = 21768;
inline constexpr uint32_t hardware_sentinel1 = 21772;
inline constexpr uint32_t performance_frequency = 21796;
inline constexpr uint32_t behavior_flags = 24192;
}  // namespace offset

class Host {
 public:
  virtual ~Host() = default;
  virtual std::span<std::byte> Map(uint32_t address, size_t bytes) = 0;
  virtual uint32_t InvokeOriginal(uint32_t address, std::span<const uint32_t> words) = 0;
  virtual uint64_t PerformanceFrequency() = 0;
  virtual bool DeviceBound(uint32_t) { return true; }
  virtual bool BeforeFailedRelease(uint32_t) { return true; }
};

struct CreateArguments {
  uint32_t adapter;
  uint32_t device_type;
  uint32_t reserved;
  uint32_t behavior_flags;
  uint32_t presentation_parameters;
  uint32_t out_device;
};

struct BootstrapMemory {
  uint32_t ring;
  uint32_t ring_bytes;
  uint32_t guarantee_margin;
  uint32_t fence;
  uint32_t fence_bytes;
};

struct BootstrapResult {
  uint32_t hresult;
  uint32_t device;
};

BootstrapResult BootstrapDevice(Host& host, const CreateArguments& args,
                                const BootstrapMemory& memory);

}  // namespace timeshift::d3d6274

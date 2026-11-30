#pragma once

#include "source_memory.h"

namespace timeshift::renderer {

bool ReleaseGuestDeviceBindings(PPCContext& context, uint8_t* base, SourceRuntime& memory, uint32_t device);
std::unique_ptr<DeviceCleanup> MakeSdkDeviceCleanup(uint32_t device);

}  // namespace timeshift::renderer

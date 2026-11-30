#include "device_cleanup.h"
#include "device_bootstrap.h"
#include "timeshift_device_layout.h"
#include <rex/ppc.h>
#include <array>
#include <initializer_list>
#include <stdexcept>
#include <unordered_map>

REX_EXTERN(__imp__sub_821BA040);  // UnbindAll
REX_EXTERN(__imp__sub_821BFAC8);  // SetRenderTarget
REX_EXTERN(__imp__sub_821BFE18);  // SetDepthStencilSurface
REX_EXTERN(__imp__sub_821C6748);  // D3DResource_Release

namespace timeshift::renderer {
namespace {
constexpr uint32_t kDeviceBytes = d3d6274::kDeviceBytes;

uint32_t Word(std::span<const uint8_t> bytes, uint32_t at = 0) {
  if (uint64_t(at) + 4 > bytes.size()) throw std::out_of_range("device cleanup word");
  return uint32_t(bytes[at]) << 24 | uint32_t(bytes[at + 1]) << 16 | uint32_t(bytes[at + 2]) << 8 | bytes[at + 3];
}
void Put(std::span<uint8_t> bytes, uint32_t at, uint32_t value) {
  if (uint64_t(at) + 4 > bytes.size()) throw std::out_of_range("device cleanup word");
  for (unsigned i = 0; i < 4; ++i) bytes[at + i] = uint8_t(value >> (24 - i * 8));
}
}  // namespace

bool ReleaseGuestDeviceBindings(PPCContext& parent, uint8_t* base, SourceRuntime& memory, uint32_t device) {
  auto bytes = memory.Map(device, kDeviceBytes);
  if (bytes.size() != kDeviceBytes) throw std::out_of_range("device cleanup storage");
  if (!(bytes[10940] & 0x80)) throw std::logic_error("native cleanup requires retained no-hardware destructor");
  // auto_front (15036), auto_back (15040), auto_depth (15032)
  const std::array<uint32_t, 3> fields{15036, 15040, 15032};
  std::array<uint32_t, 3> resources{};
  std::unordered_map<uint32_t, uint32_t> decrements;
  for (unsigned i = 0; i < fields.size(); ++i)
    if ((resources[i] = Word(bytes, fields[i]))) ++decrements[resources[i]];
  for (auto [resource, count] : decrements) {
    auto header = memory.Map(resource, 16);
    if (header.size() != 16 || Word(header, 4) < count)
      throw std::logic_error("automatic resource reference contract");
  }
  const auto import = memory.Read(d3d6274::kGlobalDeviceImport, 4);
  const auto global = memory.Read(Word(import), 4);
  if (Word(global) != device) {
    for (auto resource : resources)
      if (resource && Word(memory.Read(resource, 12), 8)) return false;
  }
  if (parent.r1.u32 < 4096 || memory.Map(parent.r1.u32 - 4096, 4096).size() != 4096)
    throw std::out_of_range("device cleanup guest stack");
  auto call = [&](PPCFunc* function, std::initializer_list<uint32_t> words) {
    auto context = parent;
    PPCRegister* arguments[] = {&context.r3, &context.r4, &context.r5};
    if (words.size() > 3) throw std::logic_error("device cleanup arguments");
    unsigned i = 0;
    for (auto word : words) arguments[i++]->u64 = word;
    function(context, base);
    parent.fpscr = context.fpscr;
  };
  call(__imp__sub_821BA040, {device});
  call(__imp__sub_821BFE18, {device, 0});
  for (uint32_t slot = 0; slot < 4; ++slot) call(__imp__sub_821BFAC8, {device, slot, 0});
  for (unsigned i = 0; i < fields.size(); ++i)
    if (resources[i]) {
      call(__imp__sub_821C6748, {resources[i]});
      Put(bytes, fields[i], 0);
    }
  return true;
}

}  // namespace timeshift::renderer

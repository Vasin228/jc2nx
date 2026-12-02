#include "device_registry.h"
#include "device_guest_calls.h"
#include "timeshift_device_layout.h"
#include <rex/ppc.h>
#include <limits>
#include <stdexcept>

REX_EXTERN(__imp__sub_821B9DC8);

namespace timeshift::renderer {
namespace {
constexpr uint32_t kDeviceBytes = d3d6274::kDeviceBytes;
constexpr uint32_t kCpuHelperOffset = 21780;

uint32_t Word(std::span<const uint8_t> p, uint32_t at = 0) {
  if (uint64_t(at) + 4 > p.size()) throw std::out_of_range("device registry guest word");
  return uint32_t(p[at]) << 24 | uint32_t(p[at + 1]) << 16 | uint32_t(p[at + 2]) << 8 | p[at + 3];
}
void Put(std::span<uint8_t> p, uint32_t at, uint32_t value) {
  if (uint64_t(at) + 4 > p.size()) throw std::out_of_range("device registry guest word");
  for (unsigned i = 0; i < 4; ++i) p[at + i] = uint8_t(value >> (24 - 8 * i));
}
uint32_t OriginalRelease(PPCContext& parent, uint8_t* base, uint32_t device) {
  auto call = parent;
  call.r3.u64 = device;
  __imp__sub_821B9DC8(call, base);
  parent.fpscr = call.fpscr;
  return call.r3.u32;
}
bool HasResources(std::span<const uint8_t> p, bool include_cpu_helper = true) {
  if (include_cpu_helper && Word(p, kCpuHelperOffset)) return true;
  for (auto at : {11992u, 12612u, 12632u, 12868u, 12872u, 15032u, 15036u, 15040u})
    if (Word(p, at)) return true;
  for (unsigned i = 0; i < 4; ++i)
    if (Word(p, 12616 + i * 4)) return true;
  for (unsigned i = 0; i < 16; ++i)
    if (Word(p, 12636 + i * 4)) return true;
  for (unsigned i = 0; i < 26; ++i)
    if (Word(p, 12720 + i * 4)) return true;
  return false;
}
}  // namespace

DeviceRegistry::Entry* DeviceRegistry::FindFast(uint32_t device, bool& exact) const noexcept {
  const uint32_t n = std::min<uint32_t>(fast_count_.load(std::memory_order_acquire), kFastSlots);
  for (uint32_t i = 0; i < n; ++i) {
    if (fast_addrs_[i].load(std::memory_order_acquire) == device) {
      if (Entry* e = fast_entries_[i].load(std::memory_order_acquire)) {
        exact = true;
        return e;
      }
    }
  }
  exact = !fast_overflow_.load(std::memory_order_acquire);
  return nullptr;
}

void DeviceRegistry::RebuildFastTableLocked() noexcept {
  fast_overflow_.store(true, std::memory_order_release);
  if (entries_.size() > kFastSlots) {
    fast_count_.store(0, std::memory_order_release);
    for (size_t i = 0; i < kFastSlots; ++i) {
      fast_addrs_[i].store(0, std::memory_order_release);
      fast_entries_[i].store(nullptr, std::memory_order_release);
    }
    return;
  }
  for (size_t i = 0; i < kFastSlots; ++i) {
    fast_addrs_[i].store(0, std::memory_order_release);
  }
  const size_t n = entries_.size();
  for (size_t i = 0; i < n; ++i) {
    fast_entries_[i].store(entries_[i].second.get(), std::memory_order_release);
    fast_addrs_[i].store(entries_[i].first, std::memory_order_release);
  }
  for (size_t i = n; i < kFastSlots; ++i) {
    fast_entries_[i].store(nullptr, std::memory_order_release);
  }
  fast_count_.store(uint32_t(n), std::memory_order_release);
  fast_overflow_.store(false, std::memory_order_release);
}

std::shared_ptr<DeviceRegistry::Entry> DeviceRegistry::Find(uint32_t device) {
  std::lock_guard lock(mutex_);
  for (const auto& [addr, e] : entries_)
    if (addr == device) return e;
  return nullptr;
}

bool DeviceRegistry::Contains(uint32_t device) {
  bool exact = false;
  if (FindFast(device, exact)) return true;
  if (exact) return false;
  return bool(Find(device));
}

DeviceRegistry::Lease DeviceRegistry::Acquire(uint32_t device, bool continuation) {
  bool owned = false;
  return AcquireIfOwned(device, continuation, owned);
}

DeviceRegistry::Lease DeviceRegistry::AcquireIfOwned(uint32_t device, bool continuation, bool& owned) {
  bool exact = false;
  if (Entry* fe = FindFast(device, exact)) {
    std::unique_lock<std::recursive_mutex> lk(fe->serial);
    if (fe->address == device &&
        (fe->phase == Phase::Active ||
         (continuation && fe->leases &&
          (fe->phase == Phase::Quarantined || (fe->phase == Phase::Closing && fe->retire_continuations))))) {
      ++fe->leases;
      owned = true;
      return Lease(fe, std::move(lk), true);
    }
  } else if (exact) {
    owned = false;
    return {};
  }
  auto p = Find(device);
  owned = bool(p);
  if (!p) return {};
  Lease lease(p);
  if (p->phase == Phase::Active || (p->phase == Phase::Creating && p->creator == std::this_thread::get_id()) ||
      (continuation && p->leases &&
       (p->phase == Phase::Quarantined || (p->phase == Phase::Closing && p->retire_continuations)))) {
    ++p->leases;
    lease.counted_ = true;
    return lease;
  }
  return {};
}

bool DeviceRegistry::Bind(const std::shared_ptr<Entry>& e, uint32_t device) {
  if (Contains(device)) throw std::logic_error("duplicate live device address");
  e->address = device;
  if (!e->sources.Attach(device)) return false;
  if (e->title) e->global = Word(runtime_.Read(d3d6274::kGlobalDeviceImport, 4));
  std::lock_guard lock(mutex_);
  for (const auto& [addr, _] : entries_)
    if (addr == device) throw std::logic_error("duplicate live device address");
  entries_.emplace_back(device, e);
  RebuildFastTableLocked();
  return true;
}

void DeviceRegistry::Erase(const std::shared_ptr<Entry>& e) {
  std::lock_guard lock(mutex_);
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (it->first == e->address) {
      if (it->second == e) entries_.erase(it);
      break;
    }
  }
  RebuildFastTableLocked();
  retired_pins_.push_back(e);
  e->phase = Phase::Retired;
}

bool DeviceRegistry::Retire(PPCContext& context, uint8_t* base, const std::shared_ptr<Entry>& e,
                            std::chrono::milliseconds budget) {
  {
    std::lock_guard lock(mutex_);
    for (size_t i = 0; i < kFastSlots; ++i) {
      if (fast_entries_[i].load(std::memory_order_relaxed) == e.get()) {
        fast_addrs_[i].store(0, std::memory_order_release);
      }
    }
  }
  auto device = runtime_.Map(e->address, kDeviceBytes);
  if (device.size() != kDeviceBytes) throw std::logic_error("retiring device disappeared");
  e->phase = Phase::Closing;
  auto defer = [&] {
    e->phase = Phase::Quarantined;
    return false;
  };
  if (e->leases || e->cleanup_faulted) return defer();
  auto continuation = [&](auto work) {
    struct Reset {
      Entry& e;
      ~Reset() { e.retire_continuations = false; }
    } reset{*e};
    e->retire_continuations = true;
    Lease lease(e);
    ++e->leases;
    lease.counted_ = true;
    return work();
  };
  try {
    if (HasResources(device)) {
      const bool cleaned = continuation([&] {
        if (!e->cleanup) {
          if (!e->cleanup_fence) {
            e->cleanup_fence = e->sources.Submit();
            e->cleanup_callback = runtime_.LastCallback();
          }
          if (!e->cleanup_fence || !e->sources.Wait(*e->cleanup_fence, budget)) return false;
          if (e->cleanup_callback != runtime_.LastCallback()) {
            e->cleanup_fence.reset();
            return false;
          }
          e->cleanup = runtime_.BeginDeviceCleanup(e->address);
        }
        return e->cleanup && e->cleanup->Poll(context, base, runtime_, budget);
      });
      if (!cleaned) return defer();
      device = runtime_.Map(e->address, kDeviceBytes);
      if (HasResources(device, false)) throw std::logic_error("device cleanup left live guest bindings");
    }
    if (!continuation([&] { return e->sources.Close(budget); })) return defer();
  } catch (...) {
    e->cleanup_faulted = true;
    e->phase = Phase::Quarantined;
    throw;
  }
  runtime_.DeviceRetired(e->address, e->title);
  if (e->title) {
    auto global = runtime_.Map(e->global, 4);
    if (Word(global) == e->address) Put(global, 0, 0);
  }
  Erase(e);
  return true;
}

uint32_t DeviceRegistry::Create(PPCContext& context, uint8_t* base) {
  auto output = runtime_.Map(context.r8.u32, 4);
  if (output.size() != 4) {
    context.r3.u64 = d3d6274::kInvalidArgument;
    return context.r3.u32;
  }
  Put(output, 0, 0);
  auto e = std::make_shared<Entry>(runtime_, config_);
  e->title = context.r4.u32 != 2;
  if (!e->sources.Ready()) {
    context.r3.u64 = d3d6274::kOutOfMemory;
    return context.r3.u32;
  }
  std::lock_guard serial(e->serial);
  struct Binding {
    DeviceRegistry* registry;
    std::shared_ptr<Entry> entry;
    PPCContext* context;
    uint8_t* base;
  };
  Binding binding{this, e, &context, base};
  const d3d6274::GuestMapping mapping{
      &binding,
      +[](void* user, uint32_t at, size_t bytes) -> std::span<std::byte> {
        auto& b = *static_cast<Binding*>(user);
        if (bytes > std::numeric_limits<uint32_t>::max()) return {};
        if (at == d3d6274::kGlobalDeviceImport && bytes == 4) {
          auto s = b.registry->runtime_.Read(at, 4);
          return {reinterpret_cast<std::byte*>(const_cast<uint8_t*>(s.data())), s.size()};
        }
        auto s = b.registry->runtime_.Map(at, uint32_t(bytes));
        return {reinterpret_cast<std::byte*>(s.data()), s.size()};
      },
      +[](void* user, uint32_t device) {
        auto& b = *static_cast<Binding*>(user);
        return b.registry->Bind(b.entry, device);
      },
      +[](void* user, uint32_t) {
        auto& b = *static_cast<Binding*>(user);
        return b.registry->Retire(*b.context, b.base, b.entry, std::chrono::milliseconds(1000));
      }};
  const auto result = d3d6274::BootstrapGuestDevice(context, base, e->sources.BootstrapMemory(), mapping);
  if (result.hresult == 0) {
    if (e->phase != Phase::Creating || e->address != result.device)
      throw std::logic_error("device bootstrap did not bind ownership");
    e->phase = Phase::Active;
    runtime_.DeviceActivated(e->address, e->title);
  }
  return result.hresult;
}

uint32_t DeviceRegistry::Release(PPCContext& context, uint8_t* base, uint32_t device,
                                   std::chrono::milliseconds budget) {
  auto e = Find(device);
  if (!e) return 1;
  std::lock_guard serial(e->serial);
  if (e->phase == Phase::Closing || e->phase == Phase::Retired) return 1;
  auto p = runtime_.Map(device, kDeviceBytes);
  const auto refs = Word(p, 60);
  if (!refs) throw std::logic_error("device reference count underflow");
  if ((e->phase == Phase::Active || e->phase == Phase::Creating) && refs > 1)
    return OriginalRelease(context, base, device);
  if (e->phase == Phase::Creating) return 1;
  if (refs != 1) throw std::logic_error("retiring device gained references");
  return Retire(context, base, e, budget) ? OriginalRelease(context, base, device) : 1;
}

void DeviceRegistry::RetryPending(PPCContext& context, uint8_t* base) {
  static thread_local bool running = false;
  if (running) return;
  struct Guard {
    bool& value;
    explicit Guard(bool& v) : value(v) { value = true; }
    ~Guard() { value = false; }
  } guard(running);
  std::vector<std::shared_ptr<Entry>> all;
  {
    std::lock_guard lock(mutex_);
    for (auto& [address, e] : entries_) all.push_back(e);
  }
  for (auto& e : all) {
    std::unique_lock serial(e->serial, std::try_to_lock);
    if (!serial.owns_lock()) continue;
    if (e->phase == Phase::Quarantined && Retire(context, base, e, std::chrono::milliseconds(0)))
      OriginalRelease(context, base, e->address);
  }
}

uint32_t DeviceRegistry::AllocateInline(uint32_t device, uint32_t words, uint32_t alignment) {
  auto lease = Acquire(device, true);
  return lease ? lease->sources.AllocateInline(words, alignment) : 0;
}

uint32_t DeviceRegistry::Kick(uint32_t device) {
  auto lease = Acquire(device, true);
  if (!lease) return 0;
  lease->sources.Submit();
  if (uint8_t* dh = lease->sources.DeviceHost()) {
    return Word(std::span<const uint8_t>(dh, kDeviceBytes), 48);
  }
  return Word(runtime_.Map(device, kDeviceBytes), 48);
}

uint32_t DeviceRegistry::PacketSpace(uint32_t device, uint32_t words) {
  auto lease = Acquire(device, true);
  if (!lease) return 0;
  auto map_dev = [&]() -> std::span<uint8_t> {
    if (uint8_t* dh = lease->sources.DeviceHost()) return {dh, kDeviceBytes};
    return runtime_.Map(device, kDeviceBytes);
  };
  auto p = map_dev();
  const uint64_t bytes = uint64_t(words) * 4;
  auto available = [&] {
    const uint64_t end = Word(p, 52), cursor = Word(p, 48);
    return end >= cursor + 4 ? end - cursor - 4 : 0;
  };
  if (bytes > available()) {
    lease->sources.Submit();
    p = map_dev();
  }
  if (bytes > available()) {
    p[10941] |= 0x20;
    return 0;
  }
  return Word(p, 48);
}

bool DeviceRegistry::Wait(uint32_t device, uint32_t fence, std::chrono::milliseconds budget) {
  auto lease = Acquire(device);
  return lease && lease->sources.Wait(fence, budget);
}

std::optional<bool> DeviceRegistry::QueryGlobalFence(uint32_t fence) {
  if (!fence) return false;
  const auto slot = runtime_.Read(d3d6274::kGlobalDeviceImport, 4);
  if (slot.size() != 4) return {};
  const auto global = runtime_.Read(Word(slot), 4);
  if (global.size() != 4) return {};
  const auto device = Word(global);
  if (!Contains(device)) return {};
  auto lease = Acquire(device, true);
  if (!lease) return true;
  runtime_.RunCallbacks();
  if (fence == Word(runtime_.Read(device, kDeviceBytes), 10908)) lease->sources.Submit();
  return lease->sources.Pending(fence);
}

std::optional<uint32_t> DeviceRegistry::ReadOwnedCompletion(uint32_t device, uint32_t completion) {
  if (!Contains(device)) return {};
  auto lease = Acquire(device, true);
  if (!lease) throw std::logic_error("completion read on an unavailable owned device");
  if (!completion || completion != lease->sources.BootstrapMemory().fence)
    throw std::logic_error("owned device completion address changed");
  return runtime_.Completed(completion);
}

}  // namespace timeshift::renderer

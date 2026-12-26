#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/guest.h"
#include "dmc5rt/log.h"
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
// Present accounting (M2) + Phase F batch 3 COM interface prep.
// Objects: guest allocation [vtable][refcount u32][kind u32][device]
// [feature_level u32][flags u32][fullscreen u32][exception_mode u32]
// [swapchain desc 72B at +48]. Vtable slots are pseudo host addresses
// 0x7FF100000000+slot*16 registered as guest fns, so generated code
// calling through the vtable lands in com_dispatch with the slot index.
namespace dmc5rt {
static std::atomic<uint64_t> g_presents{0};
static bool g_init = false;
bool dx11_init(void*) {
  g_init = true;
  DMC5RT_LOG("dmc5rt", "[dx11-vk-v3] COM prep + present accounting");
  return true;
}
void dx11_present() { if (g_init) g_presents++; }
void dx11_shutdown() { g_init = false; }
uint64_t dx11_present_count() { return g_presents.load(); }

namespace {
constexpr uint32_t kSOk = 0, kEFail = 0x80004005u, kENotImpl = 0x80004001u,
                   kEInvalidArg = 0x80070057u, kENoInterface = 0x80004002u,
                   kDxgiNotFound = 0x887A0002u, kDxgiUnsupported = 0x887A0004u;
enum Kind : uint32_t { kDead = 0, kFactory, kAdapter, kSwapChain, kDevice, kContext, kChild };
constexpr uint64_t kComBase = 0x7FF100000000ull;
constexpr int kSlots = 160;

uint64_t alloc_guest(GuestCtx& c, uint64_t size) {
  if (!size) return 0;
  if (c.identity_mem) {  // guest VA == host VA: host heap is guest heap
    void* p = std::calloc(1, (size_t)size + 256);  // zero slack: field/slot over-read stays in-object
    return (uint64_t)(uintptr_t)p;
  }
  if (!c.mem) return 0;
  if (!c.bump) c.bump = 0x100000;
  uint64_t at = (c.bump + 15) & ~15ull;
  if (size > c.mem_size || at > c.mem_size - size) return 0;
  std::memset(c.mem + at, 0, (size_t)size);
  c.bump = at + size;
  return at;
}
uint32_t field32(GuestCtx& c, uint64_t obj, uint64_t off) {
  uint32_t v = 0; guest_read(c, obj + off, v); return v;
}
void set_field32(GuestCtx& c, uint64_t obj, uint64_t off, uint32_t v) {
  guest_write(c, obj + off, v);
}
uint64_t make_object(GuestCtx& c, Kind kind) {
  uint64_t vt = alloc_guest(c, kSlots * 8);
  uint64_t obj = alloc_guest(c, 512);  // slack past desc@+48
  if (!vt || !obj) return 0;
  for (int i = 0; i < kSlots; i++)
    guest_write(c, vt + i * 8, kComBase + (uint64_t)i * 16);
  guest_write(c, obj, vt);
  set_field32(c, obj, 8, 1);          // refcount
  set_field32(c, obj, 12, kind);
  return obj;
}
uint32_t add_ref(GuestCtx& c, uint64_t obj) {
  uint32_t r = field32(c, obj, 8) + 1;
  set_field32(c, obj, 8, r);
  return r;
}
struct Guid { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
bool guid_eq(const Guid& a, const Guid& b) { return std::memcmp(&a, &b, 16) == 0; }
const Guid kIidUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidFactory{0x7b7166ec, 0x21c7, 0x44ae, {0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69}};
const Guid kIidFactory1{0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
const Guid kIidAdapter{0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};
const Guid kIidAdapter1{0x29038f61, 0x3839, 0x4626, {0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05}};
const Guid kIidSwapChain{0x310d36a0, 0xd2e7, 0x4c0a, {0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a}};
const Guid kIidDevice{0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
const Guid kIidContext{0xc0bfa96c, 0xe089, 0x44fb, {0x8e, 0xaf, 0x26, 0xf8, 0x79, 0x61, 0x90, 0xda}};
bool iid_allowed(Kind kind, const Guid& g) {
  if (guid_eq(g, kIidUnknown)) return true;
  switch (kind) {
    case kFactory: return guid_eq(g, kIidFactory) || guid_eq(g, kIidFactory1);
    case kAdapter: return guid_eq(g, kIidAdapter) || guid_eq(g, kIidAdapter1);
    case kSwapChain: return guid_eq(g, kIidSwapChain);
    case kDevice: return guid_eq(g, kIidDevice);
    case kContext: return guid_eq(g, kIidContext);
    case kChild: return true;
    default: return false;
  }
}
// Private data (IDXGIObject / ID3D11DeviceChild / ID3D11Device).
std::mutex g_pd_m;
std::map<std::string, std::vector<uint8_t>> g_private;
std::string pd_key(uint64_t obj, const Guid& g) {
  return std::to_string(obj) + ":" +
         std::string(reinterpret_cast<const char*>(&g), 16);
}
uint32_t private_data(GuestCtx& c, uint64_t obj, int slot) {
  // GetPrivateData(guid, pDataSize, pData) / SetPrivateData(guid, size, pData)
  Guid g{};
  if (!c.gpr[RDX] || !guest_read(c, c.gpr[RDX], g)) return kEInvalidArg;
  std::lock_guard<std::mutex> lk(g_pd_m);
  if (slot == 5 || slot == 4 || slot == 38) {  // get variants
    auto it = g_private.find(pd_key(obj, g));
    uint32_t want = 0;
    if (c.gpr[8]) guest_read(c, c.gpr[8], want);
    if (it == g_private.end()) {
      if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0);
      return kDxgiNotFound;
    }
    uint32_t n = (uint32_t)it->second.size();
    if (c.gpr[8]) guest_write(c, c.gpr[8], n);
    if (c.gpr[9] && want >= n && guest_range(c, c.gpr[9], n))
      std::memcpy(c.mem + c.gpr[9], it->second.data(), n);
    return (c.gpr[9] && want < n) ? kEFail : kSOk;
  }
  uint32_t size = (uint32_t)c.gpr[8];
  if (size && !guest_range(c, c.gpr[9], size)) return kEInvalidArg;
  auto& v = g_private[pd_key(obj, g)];
  v.assign(size ? c.mem + c.gpr[9] : nullptr, size ? c.mem + c.gpr[9] + size : nullptr);
  return kSOk;
}
void fill_adapter_desc(GuestCtx& c, uint64_t desc, bool desc1) {
  if (!guest_range(c, desc, desc1 ? 312 : 304)) return;
  std::memset(c.mem + desc, 0, desc1 ? 312 : 304);
  const char* name = "Adreno 825 (dmc5rt Vulkan)";
  for (size_t i = 0; name[i]; i++)
    guest_write(c, desc + i * 2, (uint16_t)name[i]);
  guest_write(c, desc + 256, (uint32_t)0x5143);
  guest_write(c, desc + 260, (uint32_t)0x8250);
  guest_write(c, desc + 288, (uint64_t)4ull << 30);
  guest_write(c, desc + 296, (uint64_t)0x8250);
  if (desc1) guest_write(c, desc + 304, (uint32_t)0);
}
uint64_t make_adapter(GuestCtx& c) { return make_object(c, kAdapter); }

void com_dispatch(GuestCtx& c, int slot) {
  uint64_t self = c.gpr[RCX];
  if (!guest_range(c, self, 160)) { c.gpr[RAX] = kEInvalidArg; return; }
  Kind kind = (Kind)field32(c, self, 12);
  if (kind == kDead) { c.gpr[RAX] = kEFail; return; }
  if (slot == 0) {  // QueryInterface(riid, ppv)
    Guid g{};
    if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
      c.gpr[RAX] = kEInvalidArg; return;
    }
    if (!iid_allowed(kind, g)) {
      guest_write(c, c.gpr[8], (uint64_t)0);
      c.gpr[RAX] = kENoInterface; return;
    }
    add_ref(c, self);
    guest_write(c, c.gpr[8], self);
    c.gpr[RAX] = kSOk; return;
  }
  if (slot == 1) { c.gpr[RAX] = add_ref(c, self); return; }
  if (slot == 2) {  // Release
    uint32_t r = field32(c, self, 8);
    r = r ? r - 1 : 0;
    set_field32(c, self, 8, r);
    if (!r) set_field32(c, self, 12, kDead);
    c.gpr[RAX] = r; return;
  }
  uint64_t device = 0; guest_read(c, self + 16, device);
  switch (kind) {
    case kFactory:
      if (slot == 7 || slot == 12) {  // EnumAdapters[1](index, ppAdapter)
        if (!c.gpr[8]) { c.gpr[RAX] = kEInvalidArg; return; }
        if (c.gpr[RDX] != 0) {
          guest_write(c, c.gpr[8], (uint64_t)0);
          c.gpr[RAX] = kDxgiNotFound; return;
        }
        uint64_t ad = make_adapter(c);
        guest_write(c, c.gpr[8], ad);
        c.gpr[RAX] = ad ? kSOk : kEFail; return;
      }
      if (slot == 8) { c.gpr[RAX] = kSOk; return; }  // MakeWindowAssociation
      if (slot == 9) {  // GetWindowAssociation(pHwnd)
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 10) {  // CreateSwapChain(device, desc, ppSwapChain)
        if (!c.gpr[8] || !c.gpr[9]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t sc = make_object(c, kSwapChain);
        if (!sc) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, sc + 16, c.gpr[RDX]);
        if (guest_range(c, c.gpr[8], 72))
          std::memcpy(c.mem + sc + 48, c.mem + c.gpr[8], 72);
        guest_write(c, c.gpr[9], sc);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 13) { c.gpr[RAX] = 1; return; }  // IsCurrent
      if (slot == 14) { c.gpr[RAX] = 0; return; }
      if (slot == 15 || slot == 24) {
        uint64_t pp = 0;
        guest_read(c, c.gpr[RSP] + 0x28 + (slot == 15 ? 16 : 0), pp);
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t sc = make_object(c, kSwapChain);
        if (!sc) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, sc + 16, c.gpr[RDX]);
        uint64_t desc = slot == 15 ? c.gpr[9] : c.gpr[8];
        if (desc && guest_range(c, desc, 36)) {
          std::memcpy(c.mem + sc + 48, c.mem + desc, 20);
          uint32_t cnt = 0; guest_read(c, desc + 24, cnt);
          guest_write(c, sc + 48 + 40, cnt);
        }
        guest_write(c, pp, sc);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 16 && slot <= 23) { c.gpr[RAX] = kSOk; return; }
      break;
    case kAdapter:
      if (slot == 7) { c.gpr[RAX] = kDxgiNotFound; return; }  // EnumOutputs
      if (slot == 8 || slot == 10) {
        if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
        fill_adapter_desc(c, c.gpr[RDX], slot == 10);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 9) { c.gpr[RAX] = kDxgiUnsupported; return; }
      break;
    case kSwapChain:
      if (slot == 7) {  // GetDevice(riid, ppDevice)
        Guid g{};
        if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g) ||
            !device) { c.gpr[RAX] = kEInvalidArg; return; }
        if (!guid_eq(g, kIidDevice) && !guid_eq(g, kIidUnknown)) {
          c.gpr[RAX] = kENoInterface; return;
        }
        add_ref(c, device);
        guest_write(c, c.gpr[8], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 8) {  // Present(syncInterval, flags)
        if (!g_init) dx11_init(nullptr);
        dx11_present();
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 10) { set_field32(c, self, 32, c.gpr[RDX] ? 1 : 0);
                         c.gpr[RAX] = kSOk; return; }
      if (slot == 11) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], field32(c, self, 32));
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 12) {  // GetDesc
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 72))
          std::memcpy(c.mem + c.gpr[RDX], c.mem + self + 48, 72);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 13) {  // ResizeBuffers(count,w,h,format,flags)
        if (c.gpr[8]) guest_write(c, self + 48, (uint32_t)c.gpr[8]);
        if (c.gpr[9]) guest_write(c, self + 52, (uint32_t)c.gpr[9]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 14) { c.gpr[RAX] = kSOk; return; }  // ResizeTarget
      if (slot == 15) { c.gpr[RAX] = kDxgiNotFound; return; }
      if (slot == 16) {  // GetFrameStatistics: zeroed, honest no data
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 32))
          std::memset(c.mem + c.gpr[RDX], 0, 32);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 17) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)dx11_present_count());
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 9) {  // GetBuffer(index, riid, ppSurface)
        if (!c.gpr[9]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t buf = make_object(c, kChild);
        if (!buf) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, buf + 16, device);
        guest_write(c, c.gpr[9], buf);
        c.gpr[RAX] = kSOk; return;
      }
      break;
    case kDevice: {
      // ID3D11Device inherits IUnknown only: Create* start at slot 3
      // (old mapping was +4, GetFeatureLevel etc. landed wrong).
      auto stack_arg_at = [&](int i) {
        uint64_t v = 0;
        guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)i * 8, v);
        return v;
      };
      if (slot >= 3 && slot <= 28) {  // Create*/OpenSharedResource
        uint64_t pp = 0;
        if (slot == 11) pp = stack_arg_at(0);              // InputLayout
        else if (slot == 14) pp = stack_arg_at(4);         // GSWithSO
        else if (slot >= 12 && slot <= 18) pp = c.gpr[9];  // shaders
        else pp = c.gpr[8];
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t obj = make_object(c, slot == 27 ? kContext : kChild);
        if (!obj) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, obj + 16, self);
        guest_write(c, pp, obj);
        std::fprintf(stderr, "checkpoint d3d11 Create slot=%d obj=0x%llx\n",
                     slot, (unsigned long long)obj);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 29) {  // CheckFormatSupport(format, pSupport)
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0x3FFFF);
        c.gpr[RAX] = c.gpr[8] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 30) {  // CheckMultisampleQualityLevels
        if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)1);
        c.gpr[RAX] = c.gpr[9] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 31) {  // CheckCounterInfo: zeroed
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 16))
          std::memset(c.mem + c.gpr[RDX], 0, 16);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 32) { c.gpr[RAX] = kSOk; return; }  // CheckCounter
      if (slot == 33) {  // CheckFeatureSupport(feature, pData, size)
        uint32_t size = (uint32_t)c.gpr[9];
        if (c.gpr[8] && size && guest_range(c, c.gpr[8], size))
          std::memset(c.mem + c.gpr[8], 0, size);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 34 && slot <= 36) {
        c.gpr[RAX] = private_data(c, self, slot == 34 ? 5 : 3); return;
      }
      if (slot == 37) { c.gpr[RAX] = field32(c, self, 24); return; }
      if (slot == 38) { c.gpr[RAX] = field32(c, self, 28); return; }
      if (slot == 39) { c.gpr[RAX] = kSOk; return; }
      if (slot == 40) {  // GetImmediateContext
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 41) { set_field32(c, self, 36, (uint32_t)c.gpr[RDX]);
                        c.gpr[RAX] = kSOk; return; }
      if (slot == 42) { c.gpr[RAX] = field32(c, self, 36); return; }
      break;
    }
    case kContext: {
      if (slot == 3) {  // GetDevice
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 4 && slot <= 6) {
        c.gpr[RAX] = private_data(c, self, slot); return;
      }
      if (slot == 14) {  // Map(resource,sub,type,flags,pMapped@stack0)
        uint64_t mapped = 0;
        guest_read(c, c.gpr[RSP] + 0x28, mapped);
        if (!mapped || !guest_range(c, mapped, 24)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        uint64_t backing = alloc_guest(c, 1 << 20);
        if (!backing) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, mapped, backing);
        guest_write(c, mapped + 8, (uint32_t)4096);
        guest_write(c, mapped + 12, (uint32_t)(1 << 20));
        c.gpr[RAX] = kSOk; return;
      }
      // Remaining context methods: void state/draw, accept no-op
      // until Vulkan backend records them; never E_NOTIMPL for void ABI.
      c.gpr[RAX] = kSOk; return;
    }
    case kChild: {
      if (slot == 3) {  // ID3D11DeviceChild::GetDevice
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 4 && slot <= 6) {
        c.gpr[RAX] = private_data(c, self, slot); return;
      }
      if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 64))
        std::memset(c.mem + c.gpr[RDX], 0, 64);
      c.gpr[RAX] = kSOk; return;
    }
    default: break;
  }
  if (slot >= 3 && slot <= 6 && kind != kDevice && kind != kContext) {
    // IDXGIObject private-data slots (3 set,4 set-interface,5 get,6 parent)
    if (slot == 6) { c.gpr[RAX] = kENoInterface; return; }
    if (slot == 4) { c.gpr[RAX] = kENotImpl; return; }
    c.gpr[RAX] = private_data(c, self, slot); return;
  }
  c.gpr[RAX] = kENotImpl;
}
template <int N> void com_thunk(GuestCtx& c) { com_dispatch(c, N); }
template <int... Is> void register_thunks(std::integer_sequence<int, Is...>) {
  (register_guest_fn(kComBase + (uint64_t)Is * 16, &com_thunk<Is>), ...);
}
void ensure_thunks() {
  static std::once_flag once;
  std::call_once(once, [] { register_thunks(std::make_integer_sequence<int, kSlots>{}); });
}
uint64_t stack_arg(GuestCtx& c, int idx) {  // arg5 at rsp+0x28
  uint64_t v = 0;
  guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)idx * 8, v);
  return v;
}
void s_create_dxgi_factory1(GuestCtx& c) {  // (riid, ppFactory)
  ensure_thunks();
  Guid g{};
  if (!c.gpr[RCX] || !c.gpr[RDX] || !guest_read(c, c.gpr[RCX], g)) {
    c.gpr[RAX] = kEInvalidArg; return;
  }
  if (!iid_allowed(kFactory, g)) { c.gpr[RAX] = kENoInterface; return; }
  uint64_t f = make_object(c, kFactory);
  if (!f) { c.gpr[RAX] = kEFail; return; }
  guest_write(c, c.gpr[RDX], f);
  if (!g_init) dx11_init(nullptr);
  c.gpr[RAX] = kSOk;
}
void s_d3d11_create_device(GuestCtx& c) {
  // (adapter, driverType, software, flags, pFeatureLevels, numLevels,
  //  sdkVersion, ppDevice, pFeatureLevel, ppImmediateContext)
  ensure_thunks();
  uint32_t driver = (uint32_t)c.gpr[RDX];
  uint32_t flags = (uint32_t)c.gpr[9];
  uint64_t levels = stack_arg(c, 0);
  uint32_t num_levels = (uint32_t)stack_arg(c, 1);
  uint32_t sdk = (uint32_t)stack_arg(c, 2);
  uint64_t pp_device = stack_arg(c, 3), p_level = stack_arg(c, 4),
           pp_ctx = stack_arg(c, 5);
  if (sdk != 7 || (driver != 0 && driver != 1 && driver != 5)) {
    c.gpr[RAX] = kEInvalidArg; return;  // UNKNOWN/HARDWARE/WARP only
  }
  uint32_t level = 0xb000;  // D3D_FEATURE_LEVEL_11_0
  if (levels && num_levels) {
    bool found = false;
    for (uint32_t i = 0; i < num_levels && i < 16; i++) {
      uint32_t lv = 0;
      if (guest_read(c, levels + i * 4, lv) && lv <= 0xb000 && lv >= 0x9100) {
        level = lv; found = true; break;
      }
    }
    if (!found) { c.gpr[RAX] = kDxgiUnsupported; return; }
  }
  uint64_t dev = make_object(c, kDevice);
  uint64_t ctx = make_object(c, kContext);
  if (!dev || !ctx) { c.gpr[RAX] = kEFail; return; }
  set_field32(c, dev, 24, level);
  set_field32(c, dev, 28, flags);
  guest_write(c, dev + 16, ctx);   // immediate context
  guest_write(c, ctx + 16, dev);   // owning device
  if (pp_device) guest_write(c, pp_device, dev);
  if (p_level) guest_write(c, p_level, level);
  if (pp_ctx) guest_write(c, pp_ctx, ctx);
  if (!g_init) dx11_init(nullptr);
  DMC5RT_LOG("dmc5rt", "[dx11-vk-v3] D3D11CreateDevice COM objects ready");
  c.gpr[RAX] = kSOk;
}
}  // namespace
void register_dx_shims() {
  register_shim("dxgi.dll", "CreateDXGIFactory1", s_create_dxgi_factory1);
  register_shim("d3d11.dll", "D3D11CreateDevice", s_d3d11_create_device);
}
}  // namespace dmc5rt

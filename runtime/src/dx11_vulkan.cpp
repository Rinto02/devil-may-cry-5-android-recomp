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
enum Kind : uint32_t { kDead = 0, kFactory, kAdapter, kSwapChain, kDevice, kContext, kChild, kDxgiDevice, kBlob };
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
  uint64_t back = 0; guest_read(c, obj, back);
  if (back != vt) {  // never hand the guest a null-vtable object
    std::fprintf(stderr,
        "checkpoint d3d11 make_object FAIL kind=%u obj=0x%llx vt=0x%llx back=0x%llx\n",
        kind, (unsigned long long)obj, (unsigned long long)vt,
        (unsigned long long)back);
    return 0;
  }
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
const Guid kIidDxgiObject{0xaec22fb8, 0x76f3, 0x4639, {0x9b, 0xe0, 0x28, 0xeb, 0x43, 0xa6, 0x7a, 0x2e}};
const Guid kIidDxgiDevice{0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
const Guid kIidFactory2{0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
const Guid kIidAdapter2{0x0aa1ae0a, 0xfa0e, 0x4b84, {0x86, 0x44, 0xe0, 0x5f, 0xb8, 0xd5, 0xac, 0xb5}};
const Guid kIidSwapChain1{0x790a45f7, 0x0d42, 0x4876, {0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa}};
const Guid kIidDevice1{0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}};
const Guid kIidBlob{0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};
bool iid_allowed(Kind kind, const Guid& g) {
  if (guid_eq(g, kIidUnknown)) return true;
  switch (kind) {
    case kFactory: return guid_eq(g, kIidFactory) || guid_eq(g, kIidFactory1) ||
                          guid_eq(g, kIidFactory2) || guid_eq(g, kIidDxgiObject);
    case kAdapter: return guid_eq(g, kIidAdapter) || guid_eq(g, kIidAdapter1) ||
                          guid_eq(g, kIidAdapter2) || guid_eq(g, kIidDxgiObject);
    case kSwapChain: return guid_eq(g, kIidSwapChain) || guid_eq(g, kIidSwapChain1) ||
                            guid_eq(g, kIidDxgiObject);
    case kDevice: return guid_eq(g, kIidDevice) || guid_eq(g, kIidDevice1);
    case kDxgiDevice: return guid_eq(g, kIidDxgiDevice) || guid_eq(g, kIidDxgiObject);
    case kBlob: return guid_eq(g, kIidBlob);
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
uint32_t private_data(GuestCtx& c, uint64_t obj, bool get) {
  // GetPrivateData(guid, pDataSize, pData) / SetPrivateData(guid, size, pData)
  Guid g{};
  if (!c.gpr[RDX] || !guest_read(c, c.gpr[RDX], g)) return kEInvalidArg;
  std::lock_guard<std::mutex> lk(g_pd_m);
  if (get) {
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
  if (!guest_range(c, self, 160)) {
    std::fprintf(stderr, "checkpoint d3d11 com_dispatch bad self=0x%llx slot=%d\n",
                 (unsigned long long)self, slot);
    c.gpr[RAX] = kEInvalidArg; return;
  }
  Kind kind = (Kind)field32(c, self, 12);
  if (kind == kDead) { c.gpr[RAX] = kEFail; return; }
  if (slot == 0) {  // QueryInterface(riid, ppv)
    Guid g{};
    if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
      c.gpr[RAX] = kEInvalidArg; return;
    }
    if (kind == kDevice && guid_eq(g, kIidDxgiDevice)) {
      // Separate interface object: IDXGIDevice slot 7 (GetAdapter)
      // collides with ID3D11Device slot 7 (CreateUAV) on one vtable.
      // Device dispatch 11350769 faulted null right after
      // D3D11CreateDevice -- this QI returning E_NOINTERFACE with a
      // null ppv the guest dereferenced is the likely cause.
      uint64_t wrap = make_object(c, kDxgiDevice);
      if (!wrap) { c.gpr[RAX] = kEFail; return; }
      guest_write(c, wrap + 16, self);
      add_ref(c, self);
      guest_write(c, c.gpr[8], wrap);
      std::fprintf(stderr, "checkpoint d3d11 QI IDXGIDevice wrap=0x%llx dev=0x%llx\n",
                   (unsigned long long)wrap, (unsigned long long)self);
      c.gpr[RAX] = kSOk; return;
    }
    if (!iid_allowed(kind, g)) {
      guest_write(c, c.gpr[8], (uint64_t)0);
      std::fprintf(stderr,
                   "checkpoint d3d11 QI E_NOINTERFACE kind=%u iid=%08x-%04x-%04x\n",
                   kind, g.d1, g.d2, g.d3);
      c.gpr[RAX] = kENoInterface; return;
    }
    add_ref(c, self);
    guest_write(c, c.gpr[8], self);
    std::fprintf(stderr,
        "checkpoint d3d11 QI OK kind=%u iid=%08x-%04x-%04x self=0x%llx\n",
        kind, g.d1, g.d2, g.d3, (unsigned long long)self);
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
        std::fprintf(stderr, "checkpoint dxgi CreateSwapChain sc=0x%llx dev=0x%llx\n",
                     (unsigned long long)sc, (unsigned long long)c.gpr[RDX]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 11) {  // CreateSoftwareAdapter: no software rasterizer
        std::fprintf(stderr, "checkpoint dxgi CreateSoftwareAdapter E_NOTIMPL\n");
        c.gpr[RAX] = kENotImpl; return;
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
        if (slot == 15) guest_write(c, sc + 40, c.gpr[8]);  // hwnd
        guest_write(c, pp, sc);
        std::fprintf(stderr, "checkpoint dxgi CreateSwapChainFor%s sc=0x%llx dev=0x%llx\n",
                     slot == 15 ? "Hwnd" : "Composition",
                     (unsigned long long)sc, (unsigned long long)c.gpr[RDX]);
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
      if (slot == 11) {  // GetDesc2 = Desc1 + Flags
        if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
        fill_adapter_desc(c, c.gpr[RDX], true);
        if (guest_range(c, c.gpr[RDX], 316))
          guest_write(c, c.gpr[RDX] + 312, (uint32_t)0);
        c.gpr[RAX] = kSOk; return;
      }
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
      if (slot == 8 || slot == 22) {  // Present / Present1
        if (!g_init) dx11_init(nullptr);
        dx11_present();
        if (dx11_present_count() <= 3 || dx11_present_count() % 60 == 0)
          std::fprintf(stderr, "checkpoint dxgi Present count=%llu\n",
                       (unsigned long long)dx11_present_count());
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 18) {  // GetDesc1 (DXGI_SWAP_CHAIN_DESC1, 36B)
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], 36)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::memset(c.mem + c.gpr[RDX], 0, 36);
        uint32_t w = 0, h = 0, fmt = 0, cnt = 0;
        guest_read(c, self + 48, w); guest_read(c, self + 52, h);
        guest_read(c, self + 48 + 16, fmt); guest_read(c, self + 48 + 40, cnt);
        guest_write(c, c.gpr[RDX], w); guest_write(c, c.gpr[RDX] + 4, h);
        guest_write(c, c.gpr[RDX] + 8, fmt);
        guest_write(c, c.gpr[RDX] + 16, (uint32_t)1);  // SampleDesc.Count
        guest_write(c, c.gpr[RDX] + 24, cnt ? cnt : 2);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 20) {  // GetHwnd
        if (c.gpr[RDX]) { uint64_t hw = 0; guest_read(c, self + 40, hw);
                          guest_write(c, c.gpr[RDX], hw); }
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 23) { c.gpr[RAX] = 0; return; }  // IsTemporaryMonoSupported
      if (slot >= 19 && slot <= 28) { c.gpr[RAX] = kSOk; return; }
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
        // pp out-pointer position per ID3D11Device vtable (this=rcx):
        // 3-10 desc/init/pp or resource/desc/pp -> pp=r9
        // 11 InputLayout pp=stack1, 12/13/15-18 shaders pp=stack0,
        // 14 GSWithSO pp=stack6, 19 ClassLinkage pp=rdx,
        // 20-27 desc/pp -> pp=r8, 28 OpenSharedResource pp=r9.
        // (Old mapping wrote pp=r8/r9 for shaders: linkage/desc
        // pointers got overwritten with the object, pp stayed null.)
        uint64_t pp = 0;
        if (slot == 11) pp = stack_arg_at(1);
        else if (slot == 14) pp = stack_arg_at(6);
        else if (slot >= 12 && slot <= 18) pp = stack_arg_at(0);
        else if (slot == 19) pp = c.gpr[RDX];
        else if (slot >= 20 && slot <= 27) pp = c.gpr[8];
        else pp = c.gpr[9];
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        bool shader = slot >= 12 && slot <= 18;
        if (shader && (!c.gpr[RDX] || !c.gpr[8])) {
          guest_write(c, pp, (uint64_t)0);
          std::fprintf(stderr, "checkpoint d3d11 CreateShader slot=%d E_INVALIDARG bytecode=0x%llx len=%llu\n",
                       slot, (unsigned long long)c.gpr[RDX],
                       (unsigned long long)c.gpr[8]);
          c.gpr[RAX] = kEInvalidArg; return;
        }
        uint64_t obj = make_object(c, slot == 27 ? kContext : kChild);
        if (!obj) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, obj + 16, self);
        set_field32(c, obj, 212, (uint32_t)slot);  // creation slot
        // Store desc (slots 3-10,20-26 desc at rdx; views resource
        // at rdx + desc at r8) so GetDesc/Map see real sizes.
        uint64_t desc = (slot >= 7 && slot <= 10) ? c.gpr[8] : c.gpr[RDX];
        if (slot >= 7 && slot <= 10) guest_write(c, obj + 192, c.gpr[RDX]);
        if (desc && guest_range(c, desc, 64) && slot != 19 && slot != 27 && slot != 28)
          std::memcpy(c.mem + obj + 128, c.mem + desc, 64);
        uint64_t backing_size = 0;
        uint32_t d0 = 0, d1 = 0, d2 = 0;
        guest_read(c, obj + 128, d0); guest_read(c, obj + 132, d1);
        guest_read(c, obj + 136, d2);
        if (slot == 3) backing_size = d0;                       // ByteWidth
        else if (slot == 4) backing_size = (uint64_t)d0 * 4;    // Width
        else if (slot == 5) backing_size = (uint64_t)d0 * d1 * 4;
        else if (slot == 6) backing_size = (uint64_t)d0 * d1 * d2 * 4;
        if (backing_size > (256ull << 20)) backing_size = 256ull << 20;
        guest_write(c, obj + 200, backing_size);
        if (slot == 5) set_field32(c, obj, 208, d0 * 4);  // row pitch
        guest_write(c, pp, obj);
        static std::atomic<uint64_t> create_logs{0};
        if (create_logs++ < 64 || slot >= 12)
          std::fprintf(stderr, "checkpoint d3d11 Create slot=%d obj=0x%llx size=%llu\n",
                       slot, (unsigned long long)obj,
                       (unsigned long long)backing_size);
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
      if (slot == 32) {  // CheckCounter: no counters implemented
        std::fprintf(stderr, "checkpoint d3d11 CheckCounter E_NOTIMPL\n");
        c.gpr[RAX] = kENotImpl; return;
      }
      if (slot == 33) {  // CheckFeatureSupport(feature, pData, size)
        uint32_t feature = (uint32_t)c.gpr[RDX];
        uint32_t size = (uint32_t)c.gpr[9];
        if (!c.gpr[8] || !size || !guest_range(c, c.gpr[8], size)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        uint32_t in_fmt = 0; guest_read(c, c.gpr[8], in_fmt);
        std::memset(c.mem + c.gpr[8], 0, size);
        if (feature == 2 || feature == 3) guest_write(c, c.gpr[8], in_fmt);
        auto put32 = [&](uint32_t off, uint32_t v) {
          if (off + 4 <= size) guest_write(c, c.gpr[8] + off, v);
        };
        switch (feature) {
          case 0: put32(0, 1); put32(4, 1); break;   // THREADING: both TRUE
          case 2: case 3: put32(4, 0x3FFFF); break;  // FORMAT_SUPPORT[2]
          case 7: case 9: case 11: case 13: put32(0, 1); break;  // D3D9 opts
          case 16: put32(0, 40); put32(4, 40); break;  // GPU VA bits
          case 1: case 4: case 5: case 6: case 8: case 10: case 12:
          case 14: case 15: case 17: case 18: case 19:
            break;  // zeroed = honestly not supported
          default:
            std::fprintf(stderr, "checkpoint d3d11 CheckFeatureSupport feature=%u E_INVALIDARG\n",
                         feature);
            c.gpr[RAX] = kEInvalidArg; return;
        }
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 34 && slot <= 36) {
        c.gpr[RAX] = private_data(c, self, slot == 34); return;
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
        c.gpr[RAX] = private_data(c, self, slot == 4); return;
      }
      if (slot == 14) {  // Map(resource,sub,type,flags,pMapped@stack0)
        uint64_t mapped = 0;
        guest_read(c, c.gpr[RSP] + 0x28, mapped);
        if (!mapped || !guest_range(c, mapped, 24)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        uint64_t res = c.gpr[RDX];
        uint64_t backing = 0, bsize = 0;
        uint32_t pitch = 0;
        if (res && guest_range(c, res, 216) &&
            (Kind)field32(c, res, 12) == kChild) {
          guest_read(c, res + 24, backing);
          guest_read(c, res + 200, bsize);
          pitch = field32(c, res, 208);
          if (!backing) {
            backing = alloc_guest(c, bsize ? bsize : (1 << 20));
            if (backing) guest_write(c, res + 24, backing);
          }
        } else {
          backing = alloc_guest(c, 1 << 20);
          bsize = 1 << 20;
        }
        if (!backing) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, mapped, backing);
        guest_write(c, mapped + 8, pitch ? pitch : (uint32_t)4096);
        guest_write(c, mapped + 12, (uint32_t)(bsize ? bsize : (1 << 20)));
        static std::atomic<uint64_t> map_logs{0};
        if (map_logs++ < 32)
          std::fprintf(stderr, "checkpoint d3d11 Map res=0x%llx size=%llu pitch=%u\n",
                       (unsigned long long)res, (unsigned long long)bsize,
                       pitch);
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
        c.gpr[RAX] = private_data(c, self, slot == 4); return;
      }
      if (slot == 7) {  // View::GetResource / Resource::GetType
        uint64_t parent = 0; guest_read(c, self + 192, parent);
        if (parent && c.gpr[RDX]) {
          add_ref(c, parent);
          guest_write(c, c.gpr[RDX], parent);
          c.gpr[RAX] = kSOk; return;
        }
        c.gpr[RAX] = kSOk; return;  // GetType void-ish probe
      }
      if (slot == 8 || slot == 10) {  // View/Resource GetDesc
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 64))
          std::memcpy(c.mem + c.gpr[RDX], c.mem + self + 128, 64);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 64))
        std::memset(c.mem + c.gpr[RDX], 0, 64);
      c.gpr[RAX] = kSOk; return;
    }
    case kDxgiDevice: {
      // IDXGIDevice: 3-6 DXGIObject, 7 GetAdapter, 8 CreateSurface,
      // 9 QueryResourceResidency, 10/11 GPU thread priority.
      if (slot == 7) {
        if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t ad = make_adapter(c);
        if (!ad) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, c.gpr[RDX], ad);
        std::fprintf(stderr, "checkpoint dxgi GetAdapter adapter=0x%llx\n",
                     (unsigned long long)ad);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 6) {  // GetParent -> factory
        Guid g{};
        if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        if (!iid_allowed(kFactory, g)) { c.gpr[RAX] = kENoInterface; return; }
        uint64_t f = make_object(c, kFactory);
        if (!f) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, c.gpr[8], f);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 10) { set_field32(c, self, 32, (uint32_t)c.gpr[RDX]);
                        c.gpr[RAX] = kSOk; return; }
      if (slot == 11) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], field32(c, self, 32));
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 8 || slot == 9) {
        std::fprintf(stderr, "checkpoint dxgi Device slot=%d E_NOTIMPL\n", slot);
        c.gpr[RAX] = kENotImpl; return;
      }
      break;  // 3-5 private data below
    }
    case kBlob: {
      if (slot == 3) {  // GetBufferPointer
        uint64_t ptr = 0; guest_read(c, self + 24, ptr);
        c.gpr[RAX] = ptr; return;
      }
      if (slot == 4) {  // GetBufferSize
        uint64_t sz = 0; guest_read(c, self + 200, sz);
        c.gpr[RAX] = sz; return;
      }
      c.gpr[RAX] = kENotImpl; return;
    }
    default: break;
  }
  if (slot >= 3 && slot <= 6 && kind != kDevice && kind != kContext) {
    // IDXGIObject private-data slots (3 set,4 set-interface,5 get,6 parent)
    if (slot == 6) { c.gpr[RAX] = kENoInterface; return; }
    if (slot == 4) { c.gpr[RAX] = kENotImpl; return; }
    c.gpr[RAX] = private_data(c, self, slot == 5); return;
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
  if (!iid_allowed(kFactory, g)) {
    guest_write(c, c.gpr[RDX], (uint64_t)0);
    std::fprintf(stderr, "checkpoint dxgi CreateDXGIFactory E_NOINTERFACE iid=%08x-%04x-%04x\n",
                 g.d1, g.d2, g.d3);
    c.gpr[RAX] = kENoInterface; return;
  }
  uint64_t f = make_object(c, kFactory);
  if (!f) { c.gpr[RAX] = kEFail; return; }
  guest_write(c, c.gpr[RDX], f);
  if (!g_init) dx11_init(nullptr);
  std::fprintf(stderr, "checkpoint dxgi CreateDXGIFactory factory=0x%llx\n",
               (unsigned long long)f);
  c.gpr[RAX] = kSOk;
}
void s_create_dxgi_factory2(GuestCtx& c) {  // (flags, riid, ppFactory)
  uint64_t flags = c.gpr[RCX];
  c.gpr[RCX] = c.gpr[RDX]; c.gpr[RDX] = c.gpr[8];
  s_create_dxgi_factory1(c);
  std::fprintf(stderr, "checkpoint dxgi CreateDXGIFactory2 flags=%llu result=0x%llx\n",
               (unsigned long long)flags, (unsigned long long)c.gpr[RAX]);
}
void s_dxgi_debug_interface(GuestCtx& c) {  // (flags, riid, ppDebug)
  if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0);
  std::fprintf(stderr, "checkpoint dxgi DXGIGetDebugInterface1 E_NOTIMPL\n");
  c.gpr[RAX] = kENotImpl;
}
// Shared D3D11CreateDevice / ...AndSwapChain core. Stack layout
// differs only after sdkVersion (arg7): plain ppDevice/pLevel/ppCtx
// at stack 3/4/5; AndSwapChain swapDesc/ppSwap/ppDevice/pLevel/ppCtx
// at stack 3/4/5/6/7.
void d3d11_create_common(GuestCtx& c, bool with_swap) {
  ensure_thunks();
  uint64_t adapter = c.gpr[RCX];
  uint32_t driver = (uint32_t)c.gpr[RDX];
  uint32_t flags = (uint32_t)c.gpr[9];
  uint64_t levels = stack_arg(c, 0);
  uint32_t num_levels = (uint32_t)stack_arg(c, 1);
  uint32_t sdk = (uint32_t)stack_arg(c, 2);
  uint64_t swap_desc = with_swap ? stack_arg(c, 3) : 0;
  uint64_t pp_swap = with_swap ? stack_arg(c, 4) : 0;
  uint64_t pp_device = stack_arg(c, with_swap ? 5 : 3);
  uint64_t p_level = stack_arg(c, with_swap ? 6 : 4);
  uint64_t pp_ctx = stack_arg(c, with_swap ? 7 : 5);
  uint32_t first_levels[4] = {0, 0, 0, 0};
  if (levels)
    for (int i = 0; i < 4 && i < (int)num_levels; i++)
      guest_read(c, levels + i * 4, first_levels[i]);
  std::fprintf(stderr,
      "checkpoint d3d11_create%s adapter=0x%llx driver=%u software=0x%llx "
      "flags=0x%x levels=0x%llx num=%u [%x %x %x %x] sdk=%u ppdev=0x%llx "
      "plevel=0x%llx ppctx=0x%llx ppswap=0x%llx\n",
      with_swap ? "_and_swapchain" : "", (unsigned long long)adapter, driver,
      (unsigned long long)c.gpr[8], flags, (unsigned long long)levels,
      num_levels, first_levels[0], first_levels[1], first_levels[2],
      first_levels[3], sdk, (unsigned long long)pp_device,
      (unsigned long long)p_level, (unsigned long long)pp_ctx,
      (unsigned long long)pp_swap);
  auto fail = [&](uint32_t hr, const char* why) {
    if (pp_device) guest_write(c, pp_device, (uint64_t)0);
    if (pp_ctx) guest_write(c, pp_ctx, (uint64_t)0);
    if (pp_swap) guest_write(c, pp_swap, (uint64_t)0);
    if (p_level) guest_write(c, p_level, (uint32_t)0);
    std::fprintf(stderr, "checkpoint d3d11_create FAIL hr=0x%x %s\n", hr, why);
    c.gpr[RAX] = hr;
  };
  if (sdk != 7) { fail(kEInvalidArg, "sdk!=7"); return; }
  if (adapter && driver != 0) { fail(kEInvalidArg, "adapter+driverType"); return; }
  if (driver == 2 || driver == 3) {  // REFERENCE/SOFTWARE: none here
    fail(kDxgiUnsupported, "reference/software driver"); return;
  }
  if (driver != 0 && driver != 1 && driver != 5) {
    fail(kEInvalidArg, "driverType"); return;
  }
  uint32_t level = 0xb000;  // D3D_FEATURE_LEVEL_11_0 default
  if (levels && num_levels) {
    bool found = false;
    for (uint32_t i = 0; i < num_levels && i < 16; i++) {
      uint32_t lv = 0;
      // Accept up to 11_1: COM prep objects answer the 11_1 surface
      // the same way; rejecting an 11_1-only request list left
      // ppDevice null for the guest to dereference.
      if (guest_read(c, levels + i * 4, lv) && lv <= 0xb100 && lv >= 0x9100) {
        level = lv; found = true; break;
      }
    }
    if (!found) { fail(kDxgiUnsupported, "no supported feature level"); return; }
  }
  uint64_t dev = make_object(c, kDevice);
  uint64_t ctx = make_object(c, kContext);
  if (!dev || !ctx) { fail(kEFail, "alloc"); return; }
  set_field32(c, dev, 24, level);
  set_field32(c, dev, 28, flags);
  guest_write(c, dev + 16, ctx);   // immediate context
  guest_write(c, ctx + 16, dev);   // owning device
  uint64_t sc = 0;
  if (with_swap) {
    sc = make_object(c, kSwapChain);
    if (!sc) { fail(kEFail, "swapchain alloc"); return; }
    guest_write(c, sc + 16, dev);
    if (swap_desc && guest_range(c, swap_desc, 72))
      std::memcpy(c.mem + sc + 48, c.mem + swap_desc, 72);
    if (pp_swap) guest_write(c, pp_swap, sc);
  }
  if (pp_device) guest_write(c, pp_device, dev);
  if (p_level) guest_write(c, p_level, level);
  if (pp_ctx) guest_write(c, pp_ctx, ctx);
  if (!g_init) dx11_init(nullptr);
  uint64_t dev_vt = 0, dev_slot0 = 0;
  guest_read(c, dev, dev_vt);
  if (dev_vt) guest_read(c, dev_vt, dev_slot0);
  std::fprintf(stderr,
      "checkpoint d3d11_create OK dev=0x%llx ctx=0x%llx swap=0x%llx level=0x%x dev_vt=0x%llx slot0=0x%llx\n",
      (unsigned long long)dev, (unsigned long long)ctx,
      (unsigned long long)sc, level, (unsigned long long)dev_vt,
      (unsigned long long)dev_slot0);
  c.gpr[RAX] = kSOk;
}
void s_d3d11_create_device(GuestCtx& c) { d3d11_create_common(c, false); }
void s_d3d11_create_device_swap(GuestCtx& c) { d3d11_create_common(c, true); }
void s_d3d_create_blob(GuestCtx& c) {  // (size, ppBlob)
  ensure_thunks();
  if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
  uint64_t blob = make_object(c, kBlob);
  uint64_t backing = alloc_guest(c, c.gpr[RCX] ? c.gpr[RCX] : 1);
  if (!blob || !backing) { c.gpr[RAX] = kEFail; return; }
  guest_write(c, blob + 24, backing);
  guest_write(c, blob + 200, c.gpr[RCX]);
  guest_write(c, c.gpr[RDX], blob);
  c.gpr[RAX] = kSOk;
}
void s_d3d_compile(GuestCtx& c) {
  // No HLSL compiler yet: honest E_NOTIMPL, outs zeroed, entry/target
  // logged so the shader category knows what the game asked for.
  uint64_t pp_code = stack_arg(c, 5), pp_err = stack_arg(c, 6);
  if (pp_code) guest_write(c, pp_code, (uint64_t)0);
  if (pp_err) guest_write(c, pp_err, (uint64_t)0);
  char entry[64] = "?", target[64] = "?";
  auto read_str = [&](uint64_t at, char* out) {
    if (!at || !guest_range(c, at, 1)) return;
    for (int i = 0; i < 63; i++) {
      char ch = 0; guest_read(c, at + i, ch); out[i] = ch;
      if (!ch) break;
    }
    out[63] = 0;
  };
  read_str(stack_arg(c, 1), entry);
  read_str(stack_arg(c, 2), target);
  std::fprintf(stderr, "checkpoint d3d11 D3DCompile E_NOTIMPL entry=%s target=%s len=%llu\n",
               entry, target, (unsigned long long)c.gpr[RDX]);
  c.gpr[RAX] = kENotImpl;
}
}  // namespace
void register_dx_shims() {
  register_shim("dxgi.dll", "CreateDXGIFactory", s_create_dxgi_factory1);
  register_shim("dxgi.dll", "CreateDXGIFactory1", s_create_dxgi_factory1);
  register_shim("dxgi.dll", "CreateDXGIFactory2", s_create_dxgi_factory2);
  register_shim("dxgi.dll", "DXGIGetDebugInterface1", s_dxgi_debug_interface);
  register_shim("d3d11.dll", "D3D11CreateDevice", s_d3d11_create_device);
  register_shim("d3d11.dll", "D3D11CreateDeviceAndSwapChain",
                s_d3d11_create_device_swap);
  register_shim("d3dcompiler_47.dll", "D3DCompile", s_d3d_compile);
  register_shim("d3dcompiler_47.dll", "D3DCreateBlob", s_d3d_create_blob);
}
}  // namespace dmc5rt

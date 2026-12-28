#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/guest.h"
#include "dmc5rt/log.h"
#include "dmc5rt/win32_shim.h"
#include <algorithm>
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
static std::atomic<uint64_t> g_swapchains{0},g_devices{0},g_fatals{0},g_quits{0},g_destroys{0},g_exits{0};
static std::atomic<uint64_t> g_getbuffer{0},g_rtv{0},g_dsv{0},g_shader{0},g_buffer{0},g_texture{0},g_view{0},g_state{0},g_create_fail{0},g_draw{0},g_clear{0};
static std::atomic<uint64_t> g_rtv_bb{0},g_compile_dxbc{0},g_compile_fail{0},g_shader_bytes{0};
static std::atomic<uint64_t> g_input_layout{0},g_om_rt{0},g_viewport{0},g_ia_layout{0},g_flush{0};
// Post-backbuffer-RTV sequence trace: device proof rtv_bb=1 shader=0
// presents=0, then Wwise Term -- what runs between RTV_BB and Term
// was invisible (context setup slots are silent S_OK no-ops, COM
// name log caps at 2 per kind+slot). Ring arms at first rtv_bb,
// records every COM call with result; first 64 print live, full
// ring dumps at fault via recomp_dump_post_rtv (harness dlsym).
struct PostRtv { uint64_t seq; uint32_t kind; int slot; uint64_t rdx,r8,r9,rax; char name[40]; };
static std::mutex g_post_hist_m;
static std::map<uint64_t,std::pair<std::string,uint64_t>> g_post_hist;
static PostRtv g_post_rtv[128]; static std::atomic<uint64_t> g_post_rtv_n{0};
static std::atomic<bool> g_post_rtv_armed{false};
void post_rtv_note(const char* name, uint32_t kind, int slot,
                   uint64_t rdx, uint64_t r8, uint64_t r9, uint64_t rax) {
  if (!g_post_rtv_armed.load()) return;
  uint64_t n = g_post_rtv_n++;
  PostRtv& e = g_post_rtv[n % 128];
  e.seq=n; e.kind=kind; e.slot=slot; e.rdx=rdx; e.r8=r8; e.r9=r9; e.rax=rax;
  std::snprintf(e.name,sizeof e.name,"%s",name?name:"?");
  { std::lock_guard<std::mutex> lk(g_post_hist_m);
    auto& h = g_post_hist[((uint64_t)kind<<32)|(uint32_t)slot];
    if (h.second==0) h.first=e.name; h.second++; }
  if (n < 64)
    std::fprintf(stderr,"checkpoint post_rtv seq=%llu kind=%u slot=%d name=%s rdx=0x%llx r8=0x%llx r9=0x%llx rax=0x%llx\n",
      (unsigned long long)n,kind,slot,e.name,(unsigned long long)rdx,
      (unsigned long long)r8,(unsigned long long)r9,(unsigned long long)rax);
}
// COM failure ring: shader=0 gate (device 2026-12-27 destroy_window
// post_rtv=132236 shader=0 presents=0) -- a failed COM call before
// shader creation is invisible in milestone counters. Record every
// negative-HRESULT COM result (name/kind/slot/args/hr), dump at
// destroy/fault so one run names the failing call, not 132k successes.
struct ComFail { uint64_t seq; uint32_t kind; int slot; uint64_t rdx,r8,r9,rax; char name[40]; };
static ComFail g_com_fail[64]; static std::atomic<uint64_t> g_com_fail_n{0};
void com_fail_note(const char* name, uint32_t kind, int slot,
                          uint64_t rdx, uint64_t r8, uint64_t r9, uint64_t rax) {
  if (!((uint32_t)rax & 0x80000000u)) return;  // HRESULT failure only
  uint64_t n = g_com_fail_n++;
  ComFail& e = g_com_fail[n % 64];
  e.seq=n; e.kind=kind; e.slot=slot; e.rdx=rdx; e.r8=r8; e.r9=r9; e.rax=rax;
  std::snprintf(e.name,sizeof e.name,"%s",name?name:"?");
}
extern "C" void recomp_dump_com_fails() {
  uint64_t n=g_com_fail_n.load();
  std::fprintf(stderr,"checkpoint com_fail_summary total=%llu\n",(unsigned long long)n);
  uint64_t from = n>64?n-64:0;
  for(uint64_t i=from;i<n;i++){ const ComFail& e=g_com_fail[i%64];
    std::fprintf(stderr,"checkpoint com_fail seq=%llu kind=%u slot=%d name=%s rdx=0x%llx r8=0x%llx r9=0x%llx hr=0x%llx\n",
      (unsigned long long)e.seq,e.kind,e.slot,e.name,(unsigned long long)e.rdx,
      (unsigned long long)e.r8,(unsigned long long)e.r9,(unsigned long long)e.rax); }
}
extern "C" void recomp_dump_post_rtv() {
  uint64_t n=g_post_rtv_n.load(); if(!n) return;
  uint64_t from = n>48?n-48:0;  // tail-readable: last 48, histogram has totals
  for(uint64_t i=from;i<n;i++){ const PostRtv& e=g_post_rtv[i%128];
    std::fprintf(stderr,"checkpoint post_rtv_dump seq=%llu kind=%u slot=%d name=%s rdx=0x%llx r8=0x%llx r9=0x%llx rax=0x%llx\n",
      (unsigned long long)e.seq,e.kind,e.slot,e.name,(unsigned long long)e.rdx,
      (unsigned long long)e.r8,(unsigned long long)e.r9,(unsigned long long)e.rax); }
}
extern "C" __attribute__((weak)) void recomp_dump_opens();
extern "C" __attribute__((weak)) void recomp_dump_shutdown();
extern "C" __attribute__((weak)) void recomp_dump_audio_attempts();
void gate_dump(const char* why) {
  // com_fails=0 + destroy + shader=0 (device 2026-12-27): guest
  // shutdown is NOT a negative-HRESULT COM call. One dump must now
  // name: what the 132k post-RTV COM calls actually were
  // (histogram), the last 48, failed/relevant file opens (shader
  // pak load), shutdown events and audio attempts.
  std::fprintf(stderr,"checkpoint gate_dump why=%s post_rtv=%llu com_fails=%llu\n",
    why?why:"?",(unsigned long long)g_post_rtv_n.load(),
    (unsigned long long)g_com_fail_n.load());
  wwise_gate("shutdown", (std::string("gate_dump ") + (why?why:"?")).c_str(),
             g_com_fail_n.load());
  { std::lock_guard<std::mutex> lk(g_post_hist_m);
    std::vector<std::pair<uint64_t,std::string>> v;
    for (auto& kv : g_post_hist) v.emplace_back(kv.second.second, kv.second.first);
    std::sort(v.begin(), v.end(), std::greater<>());
    for (size_t i=0;i<v.size() && i<16;i++)
      std::fprintf(stderr,"checkpoint post_rtv_hist name=%s count=%llu\n",
        v[i].second.c_str(),(unsigned long long)v[i].first); }
  recomp_dump_com_fails();
  recomp_dump_post_rtv();
  if (recomp_dump_opens) recomp_dump_opens();
  if (recomp_dump_shutdown) recomp_dump_shutdown();
  if (recomp_dump_audio_attempts) recomp_dump_audio_attempts();
  std::fflush(stderr);
}
void milestone_print(const char* why);
void milestone_note(const char* why){
  std::string w=why?why:"";
  if(w.rfind("swapchain",0)==0)g_swapchains++; else if(w.rfind("device",0)==0)g_devices++;
  else if(w.rfind("fatal",0)==0)g_fatals++; else if(w.rfind("quit",0)==0)g_quits++;
  else if(w.rfind("destroy",0)==0)g_destroys++; else if(w.rfind("exit",0)==0)g_exits++;
  else if(w=="getbuffer")g_getbuffer++; else if(w=="rtv")g_rtv++;
  else if(w=="dsv")g_dsv++; else if(w=="shader")g_shader++;
  else if(w=="buffer")g_buffer++; else if(w=="texture")g_texture++;
  else if(w=="view")g_view++; else if(w=="state")g_state++;
  else if(w=="create_fail")g_create_fail++; else if(w=="draw")g_draw++;
  else if(w=="clear")g_clear++; else if(w=="rtv_bb")g_rtv_bb++;
  else if(w=="compile_dxbc")g_compile_dxbc++; else if(w=="compile_fail")g_compile_fail++;
  else if(w=="input_layout")g_input_layout++; else if(w=="om_rt")g_om_rt++;
  else if(w=="viewport")g_viewport++; else if(w=="ia_layout")g_ia_layout++;
  else if(w=="flush")g_flush++;
  milestone_print(why);
}
void milestone_print(const char* why){
  std::fprintf(stderr,"checkpoint milestone_summary why=%s devices=%llu swapchains=%llu presents=%llu getbuffer=%llu rtv=%llu dsv=%llu shader=%llu buffer=%llu texture=%llu view=%llu state=%llu create_fail=%llu draw=%llu clear=%llu rtv_bb=%llu compile_dxbc=%llu compile_fail=%llu shader_bytes=%llu input_layout=%llu om_rt=%llu viewport=%llu ia_layout=%llu flush=%llu post_rtv=%llu fatals=%llu quits=%llu destroys=%llu exits=%llu\n",why,
   (unsigned long long)g_devices.load(),(unsigned long long)g_swapchains.load(),(unsigned long long)g_presents.load(),
   (unsigned long long)g_getbuffer.load(),(unsigned long long)g_rtv.load(),(unsigned long long)g_dsv.load(),
   (unsigned long long)g_shader.load(),(unsigned long long)g_buffer.load(),(unsigned long long)g_texture.load(),
   (unsigned long long)g_view.load(),(unsigned long long)g_state.load(),(unsigned long long)g_create_fail.load(),
   (unsigned long long)g_draw.load(),(unsigned long long)g_clear.load(),
   (unsigned long long)g_rtv_bb.load(),(unsigned long long)g_compile_dxbc.load(),(unsigned long long)g_compile_fail.load(),(unsigned long long)g_shader_bytes.load(),
   (unsigned long long)g_input_layout.load(),(unsigned long long)g_om_rt.load(),(unsigned long long)g_viewport.load(),(unsigned long long)g_ia_layout.load(),(unsigned long long)g_flush.load(),(unsigned long long)g_post_rtv_n.load(),
   (unsigned long long)g_fatals.load(),(unsigned long long)g_quits.load(),(unsigned long long)g_destroys.load(),(unsigned long long)g_exits.load());
}

namespace {
constexpr uint32_t kSOk = 0, kEFail = 0x80004005u, kENotImpl = 0x80004001u,
                   kEInvalidArg = 0x80070057u, kENoInterface = 0x80004002u,
                   kDxgiNotFound = 0x887A0002u, kDxgiUnsupported = 0x887A0004u;
enum Kind : uint32_t { kDead = 0, kFactory, kAdapter, kSwapChain, kDevice, kContext, kChild, kDxgiDevice, kBlob, kMultithread, kDebug, kOutput };
constexpr uint64_t kComBase = 0x7FF100000000ull;
constexpr int kSlots = 160;

uint64_t alloc_guest(GuestCtx& c, uint64_t size) {
  if (!size) return 0;
  if (c.identity_mem) {  // guest VA == host VA: host heap is guest heap
    void* p = std::calloc(1, (size_t)size + 256);  // zero slack: field/slot over-read stays in-object
    return guest_untag((uint64_t)(uintptr_t)p);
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
const Guid kIidAdapter2{0x0aa1ae0a, 0xfa0e, 0x4b84, {0x86, 0x44, 0xe0, 0x5f, 0xf8, 0xe5, 0xac, 0xb5}};
const Guid kIidSwapChain1{0x790a45f7, 0x0d42, 0x4876, {0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa}};
const Guid kIidDevice1{0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}};
const Guid kIidBlob{0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};
// Whole interface families (device QI IDXGIDevice1 77db970f-6276-48ba
// returned E_NOINTERFACE -> guest FatalAppExitW after d3d11_create OK).
// Vtables are slot-indexed thunks, so a newer interface is the same
// object with extra slots dispatched in com_dispatch by kind+slot.
const Guid kIidDxgiDevice1{0x77db970f, 0x6276, 0x48ba, {0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c}};
const Guid kIidDxgiDevice2{0x05008617, 0xfbfd, 0x4051, {0xa7, 0x90, 0x14, 0x48, 0x84, 0xb4, 0xf6, 0xa9}};
const Guid kIidDxgiDevice3{0x6007896c, 0x3244, 0x4afd, {0xbf, 0x18, 0xa6, 0xd3, 0xbe, 0xda, 0x50, 0x23}};
const Guid kIidDxgiDevice4{0x95b4f95f, 0xd8da, 0x4ca4, {0x9e, 0xe6, 0x3b, 0x76, 0xd5, 0x96, 0x8a, 0x10}};
const Guid kIidDevice2{0x9d06dffa, 0xd1e5, 0x4d07, {0x83, 0xa8, 0x1b, 0xb1, 0x23, 0xf2, 0xf8, 0x41}};
const Guid kIidDevice3{0xa05c8c37, 0xd2c6, 0x4732, {0xb3, 0xa0, 0x9c, 0xe0, 0xb0, 0xdc, 0x9a, 0xe6}};
const Guid kIidDevice4{0x8992ab71, 0x02e6, 0x4b8d, {0xba, 0x48, 0xb0, 0x56, 0xdc, 0xda, 0x42, 0xc4}};
const Guid kIidDevice5{0x8ffde202, 0xa0e7, 0x45df, {0x9e, 0x01, 0xe8, 0x37, 0x80, 0x1b, 0x5e, 0xa0}};
const Guid kIidContext1{0xbbb2c6fa, 0xb5fb, 0x4082, {0x8e, 0x6b, 0x38, 0x8b, 0x8c, 0xfa, 0x90, 0xe1}};
const Guid kIidContext2{0x420d5b32, 0xb90c, 0x4da4, {0xbe, 0xf0, 0x35, 0x9f, 0x6a, 0x24, 0xa8, 0x3a}};
const Guid kIidContext3{0xb4e3c01d, 0xe79e, 0x4637, {0x91, 0xb2, 0x51, 0x0e, 0x9f, 0x4c, 0x9b, 0x8f}};
const Guid kIidContext4{0x917600da, 0xf58c, 0x4c33, {0x98, 0xd8, 0x3e, 0x15, 0xb3, 0x90, 0xfa, 0x24}};
const Guid kIidSwapChain2{0xa8be2ac4, 0x199f, 0x4946, {0xb3, 0x31, 0x79, 0x59, 0x9f, 0xb9, 0x8d, 0xe7}};
const Guid kIidSwapChain3{0x94d99bdb, 0xf1f8, 0x4ab0, {0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1}};
const Guid kIidSwapChain4{0x3d585d5a, 0xbd4a, 0x489e, {0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb}};
const Guid kIidFactory3{0x25483823, 0xcd46, 0x4c7d, {0x86, 0xca, 0x47, 0xaa, 0x95, 0xb8, 0x37, 0xbd}};
const Guid kIidFactory4{0x1bc6ea02, 0xef36, 0x464f, {0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a}};
const Guid kIidFactory5{0x7632e1f5, 0xee65, 0x4dca, {0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d}};
const Guid kIidFactory6{0xc1b6694f, 0xff09, 0x44a9, {0xb0, 0x3c, 0x77, 0x90, 0x0a, 0x0a, 0x1d, 0x17}};
const Guid kIidFactory7{0xa4966eed, 0x76db, 0x44da, {0x84, 0xc1, 0xee, 0x9a, 0x7a, 0xfb, 0x20, 0xa8}};
const Guid kIidAdapter3{0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}};
const Guid kIidAdapter4{0x3c8d99d1, 0x4fbf, 0x4181, {0xa8, 0x2c, 0xaf, 0x66, 0xbf, 0x7b, 0xd2, 0x4e}};
const Guid kIidMultithread{0x9b7e4e00, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
const Guid kIidDxgiDebug{0x119e7452, 0xde9e, 0x40fe, {0x88, 0x06, 0x88, 0xf9, 0x0c, 0x12, 0xb4, 0x41}};
const Guid kIidDxgiDebug1{0xc5a05f0c, 0x16f2, 0x4adf, {0x9f, 0x4d, 0xa8, 0xc4, 0xd5, 0x8a, 0xc5, 0x50}};
const Guid kIidDxgiInfoQueue{0xd67441c7, 0x672a, 0x476f, {0x9e, 0x82, 0xcd, 0x55, 0xb4, 0x49, 0x49, 0xce}};
const Guid kIidD3d11Debug{0x79cf2233, 0x7536, 0x4948, {0x9d, 0x36, 0x1e, 0x46, 0x92, 0xdc, 0x57, 0x60}};
const Guid kIidD3d11InfoQueue{0x6543dbb6, 0x1b48, 0x42f5, {0xab, 0x82, 0x97, 0xb0, 0xbb, 0xef, 0xd0, 0x3e}};
const Guid kIidDxgiDeviceSubObject{0x3d3e0379, 0xf9de, 0x4d58, {0xbb, 0x6c, 0x18, 0xd6, 0x29, 0x92, 0xf1, 0xa6}};
const Guid kIidFactoryMedia{0x68685066, 0xfc4d, 0x4c6d, {0x92, 0x50, 0xd6, 0x36, 0x0b, 0xbd, 0x9c, 0x2c}};
const Guid kIidOutput{0xae02eedb, 0xc735, 0x4690, {0x8c, 0x52, 0x5a, 0x8d, 0xc2, 0x02, 0x13, 0xaa}};
const Guid kIidOutput1{0x00cddea8, 0x939b, 0x4b83, {0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc}};
const Guid kIidOutput2{0x7ed4a8b5, 0x9ac2, 0x4b2c, {0xb9, 0x0e, 0x9a, 0x2a, 0x31, 0x6b, 0x4e, 0x93}};
const Guid kIidOutput3{0xed64e9d5, 0x2e4c, 0x4b30, {0x9b, 0x56, 0x0f, 0x0f, 0x3c, 0x2d, 0x90, 0x8d}};
const Guid kIidOutput4{0xdc7dca35, 0x2196, 0x414d, {0x9f, 0x53, 0x61, 0x78, 0x84, 0x03, 0x2a, 0x60}};
const Guid kIidOutput5{0xa9f697a3, 0x9ba8, 0x4a03, {0xa2, 0x45, 0x6b, 0x4e, 0x01, 0x5e, 0x35, 0x3e}};
const Guid kIidOutput6{0x068346e8, 0xaaec, 0x4b84, {0xad, 0x7d, 0x13, 0x7f, 0x51, 0x6f, 0x77, 0xa1}};
const Guid kIidTexture2D{0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
const Guid kIidDxgiSurface{0xcafcb56c, 0x6ac3, 0x4889, {0xbf, 0x47, 0x9e, 0x23, 0xbb, 0xd2, 0x60, 0xec}};
bool iid_in(const Guid& g, std::initializer_list<Guid> list) {
  for (const Guid& x : list) if (guid_eq(g, x)) return true;
  return false;
}
bool is_dxgi_device_iid(const Guid& g) {
  return iid_in(g, {kIidDxgiDevice, kIidDxgiDevice1, kIidDxgiDevice2,
                    kIidDxgiDevice3, kIidDxgiDevice4});
}
bool is_d3d11_device_iid(const Guid& g) {
  return iid_in(g, {kIidDevice, kIidDevice1, kIidDevice2, kIidDevice3,
                    kIidDevice4, kIidDevice5});
}
bool is_factory_iid(const Guid& g) {
  return iid_in(g, {kIidFactory, kIidFactory1, kIidFactory2, kIidFactory3,
                    kIidFactory4, kIidFactory5, kIidFactory6, kIidFactory7,
                    kIidFactoryMedia});
}
bool is_adapter_iid(const Guid& g) {
  return iid_in(g, {kIidAdapter, kIidAdapter1, kIidAdapter2, kIidAdapter3,
                    kIidAdapter4});
}
bool is_output_iid(const Guid& g) {
  return iid_in(g, {kIidOutput, kIidOutput1, kIidOutput2, kIidOutput3,
                    kIidOutput4, kIidOutput5, kIidOutput6});
}
// Guarded COM out-pointer write: a bad pp/desc pointer (null-page
// offset, enum misrouted as pointer) logs and fails instead of
// faulting the host process inside the shim.
bool write_out(GuestCtx& c, uint64_t addr, uint64_t val, const char* what) {
  if (!guest_range(c, addr, 8)) {
    std::fprintf(stderr, "checkpoint d3d11 bad out-ptr %s addr=0x%llx\n",
                 what, (unsigned long long)addr);
    return false;
  }
  return guest_write(c, addr, val);
}
void log_iid(const char* what, Kind kind, const Guid& g) {
  std::fprintf(stderr,
      "checkpoint d3d11 QI %s kind=%u iid=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
      what, kind, g.d1, g.d2, g.d3, g.d4[0], g.d4[1], g.d4[2], g.d4[3],
      g.d4[4], g.d4[5], g.d4[6], g.d4[7]);
}
bool iid_allowed(Kind kind, const Guid& g) {
  if (guid_eq(g, kIidUnknown)) return true;
  switch (kind) {
    case kFactory:
      return iid_in(g, {kIidFactory, kIidFactory1, kIidFactory2, kIidFactory3,
                        kIidFactory4, kIidFactory5, kIidFactory6, kIidFactory7,
                        kIidFactoryMedia, kIidDxgiObject});
    case kAdapter:
      return iid_in(g, {kIidAdapter, kIidAdapter1, kIidAdapter2, kIidAdapter3,
                        kIidAdapter4, kIidDxgiObject});
    case kSwapChain:
      return iid_in(g, {kIidSwapChain, kIidSwapChain1, kIidSwapChain2,
                        kIidSwapChain3, kIidSwapChain4, kIidDxgiObject,
                        kIidDxgiDeviceSubObject});
    case kDevice: return is_d3d11_device_iid(g);
    case kDxgiDevice:
      return is_dxgi_device_iid(g) || guid_eq(g, kIidDxgiObject);
    case kMultithread: return guid_eq(g, kIidMultithread);
    case kDebug:
      return iid_in(g, {kIidDxgiDebug, kIidDxgiDebug1, kIidDxgiInfoQueue,
                        kIidD3d11Debug, kIidD3d11InfoQueue});
    case kBlob: return guid_eq(g, kIidBlob);
    case kContext:
      return iid_in(g, {kIidContext, kIidContext1, kIidContext2, kIidContext3,
                        kIidContext4});
    case kOutput:
      return iid_in(g, {kIidOutput, kIidOutput1, kIidOutput2, kIidOutput3,
                        kIidOutput4, kIidOutput5, kIidOutput6, kIidDxgiObject});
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
bool fill_adapter_desc(GuestCtx& c, uint64_t desc, bool desc1) {
  if (!guest_range(c, desc, desc1 ? 312 : 304)) {
    std::fprintf(stderr, "checkpoint dxgi GetDesc bad desc=0x%llx\n",
                 (unsigned long long)desc);
    return false;
  }
  std::memset(guest_ptr(c, desc), 0, desc1 ? 312 : 304);
  const char* name = "Adreno 825";
  for (size_t i = 0; name[i]; i++)
    guest_write(c, desc + i * 2, (uint16_t)name[i]);
  // DXGI_ADAPTER_DESC layout: Description[128] WCHAR @0, VendorId
  // @256, DeviceId @260, SubSysId @264, Revision @268,
  // DedicatedVideoMemory @272, DedicatedSystemMemory @280,
  // SharedSystemMemory @288, AdapterLuid @296, Flags @304 (Desc1).
  // Old code wrote memory at SharedSystemMemory and LUID=0x8250.
  guest_write(c, desc + 256, (uint32_t)0x5143);  // Qualcomm
  guest_write(c, desc + 260, (uint32_t)0x8250);  // Adreno 825
  guest_write(c, desc + 264, (uint32_t)0);
  guest_write(c, desc + 268, (uint32_t)1);
  guest_write(c, desc + 272, (uint64_t)4ull << 30);
  guest_write(c, desc + 280, (uint64_t)0);
  guest_write(c, desc + 288, (uint64_t)4ull << 30);
  guest_write(c, desc + 296, (uint64_t)0x82500001ull);  // LUID
  if (desc1) guest_write(c, desc + 304, (uint32_t)0);
  std::fprintf(stderr, "checkpoint dxgi GetDesc vendor=0x5143 device=0x8250 vram=4GiB luid=0x82500001\n");
  return true;
}
uint64_t make_adapter(GuestCtx& c) { return make_object(c, kAdapter); }

// IDXGIObject::GetParent(riid, ppParent) slot 6. Device proof:
// QI IDXGIDevice1 OK, SetMaximumFrameLatency=1, then guest
// FatalAppExitW "mDXGIDevicePtr->GetParent faild.(HRESULT:
// 80004002)" -- the requested IID was not in our factory list and
// the failure was silent (no IID log). Next run: GetParent
// returned a FACTORY object regardless of IID, but the guest had
// asked for the ADAPTER (DXGI topology: device -> adapter ->
// factory). It called adapter slot 8 GetDesc(&desc) on the
// factory (landed in MakeWindowAssociation, desc unfilled), then
// adapter slot 7 EnumOutputs on the factory (landed in
// EnumAdapters, got an adapter as "output"), then output slot 8
// GetDisplayModeList(format=0x1c, ...) on the adapter (landed in
// GetDesc, desc=0x1c) and the host faulted writing the desc.
// So: return an object whose kind matches the requested IID
// family; IUnknown/IDXGIObject get the topology parent
// (device/adapter/swapchain -> factory except device -> adapter,
// output -> adapter); unlisted IID is honest E_NOINTERFACE,
// logged with the full IID.
uint32_t get_parent(GuestCtx& c, Kind kind) {
  Guid g{};
  if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g))
    return kEInvalidArg;
  Kind parent = kDead;
  if (is_adapter_iid(g)) parent = kAdapter;
  else if (is_factory_iid(g)) parent = kFactory;
  else if (is_output_iid(g)) parent = kOutput;
  else if (guid_eq(g, kIidUnknown) || guid_eq(g, kIidDxgiObject)) {
    if (kind == kDxgiDevice || kind == kOutput) parent = kAdapter;
    else if (kind == kAdapter || kind == kSwapChain) parent = kFactory;
  }
  // Topology must progress upward (factory has no parent; a
  // parent-walking guest must terminate), while skip-level asks
  // (device -> factory) still get a kind matching their IID.
  bool allowed =
      (kind == kDxgiDevice && (parent == kAdapter || parent == kFactory)) ||
      (kind == kAdapter && parent == kFactory) ||
      (kind == kOutput && (parent == kAdapter || parent == kFactory)) ||
      (kind == kSwapChain && parent == kFactory);
  if (!allowed) parent = kDead;
  if (parent == kDead) {
    write_out(c, c.gpr[8], 0, "GetParent pp");
    log_iid("GetParent E_NOINTERFACE", kind, g);
    return kENoInterface;
  }
  uint64_t obj = make_object(c, parent);
  if (!obj) return kEFail;
  if (!write_out(c, c.gpr[8], obj, "GetParent pp")) return kEInvalidArg;
  log_iid(parent == kFactory ? "GetParent->factory" :
          parent == kAdapter ? "GetParent->adapter" : "GetParent->output",
          kind, g);
  std::fprintf(stderr, "checkpoint dxgi GetParent kind=%u parent=0x%llx\n",
               kind, (unsigned long long)obj);
  return kSOk;
}

// Context state store (draw batch 2026-12-28): device proof
// shader=33 clear=33 presents=3 draw=0 om_rt=0 viewport=0 --
// setters were silent S_OK and getters returned S_OK without
// writing outputs, so guest read uninitialized state. Store all
// bound state per context; getters write stored values + AddRef.
struct CtxState {
  uint64_t shader[6]{}; uint64_t srv[6][128]{}; uint64_t sampler[6][16]{};
  uint64_t cb[6][14]{}; uint64_t uav[64]{}; uint32_t uav_count[64]{};
  uint64_t rtv[8]{}; uint64_t dsv=0; uint64_t blend=0; float blend_factor[4]{1,1,1,1};
  uint32_t sample_mask=0xFFFFFFFFu; uint64_t depth_stencil=0; uint32_t stencil_ref=0;
  uint64_t so[4]{}; uint64_t rs_state=0; uint32_t num_viewports=0;
  float viewports[16][6]{}; uint32_t num_scissors=0; int32_t scissors[16][4]{};
  uint64_t ia_layout=0; uint64_t vb[32]{}; uint32_t vb_stride[32]{}; uint32_t vb_offset[32]{};
  uint64_t ib=0; uint32_t ib_format=0; uint32_t ib_offset=0; uint32_t topology=0;
  uint64_t predication=0; uint32_t predication_value=0;
};
static std::mutex g_ctx_m; static std::map<uint64_t,CtxState> g_ctx;
static CtxState& ctx_state(uint64_t self){ return g_ctx[self]; }
static uint64_t ctx_stack(GuestCtx& c,int i){ uint64_t v=0; guest_read(c,c.gpr[RSP]+0x28+(uint64_t)i*8,v); return v; }
static void ctx_addref(GuestCtx& c,uint64_t o){ if(o&&guest_range(c,o,16)&&field32(c,o,12)) add_ref(c,o); }
static void ctx_set_arr(GuestCtx& c,uint64_t* dst,uint32_t cap,uint32_t start,uint32_t num,uint64_t pp){
  for(uint32_t i=0;i<num&&start+i<cap;i++){ uint64_t v=0; if(pp) guest_read(c,pp+(uint64_t)i*8,v); dst[start+i]=v; } }
static void ctx_get_arr(GuestCtx& c,uint64_t* src,uint32_t cap,uint32_t start,uint32_t num,uint64_t pp){
  if(!pp) return; for(uint32_t i=0;i<num;i++){ uint64_t v=(start+i<cap)?src[start+i]:0;
    guest_write(c,pp+(uint64_t)i*8,v); ctx_addref(c,v); } }
static int ctx_stage(int slot){
  switch(slot){case 7:case 11:case 25:case 26:case 72:case 76:case 84:case 85:return 0; // VS
  case 8:case 9:case 10:case 16:case 73:case 74:case 75:case 77:return 1; // PS
  case 22:case 23:case 31:case 32:case 81:case 82:case 87:case 88:return 2; // GS
  case 59:case 60:case 61:case 62:case 97:case 98:case 99:case 100:return 3; // HS
  case 63:case 64:case 65:case 66:case 101:case 102:case 103:case 104:return 4; // DS
  default:return 5;} } // CS
bool handle_context_state(GuestCtx& c,uint64_t self,int slot){
  std::lock_guard<std::mutex> lk(g_ctx_m); CtxState& st=ctx_state(self);
  int stage=ctx_stage(slot);
  auto set_shader=[&](){ st.shader[stage]=c.gpr[RDX]; };
  auto get_shader=[&](){ if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.shader[stage]);ctx_addref(c,st.shader[stage]);}
    if(c.gpr[8]) guest_write(c,c.gpr[8],(uint64_t)0); if(c.gpr[9]) guest_write(c,c.gpr[9],(uint32_t)0); };
  switch(slot){
   case 7:case 16:case 22:case 62:case 66:case 71:
     ctx_set_arr(c,st.cb[stage],14,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 8:case 25:case 31:case 59:case 63:case 67:
     ctx_set_arr(c,st.srv[stage],128,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 10:case 26:case 32:case 61:case 65:case 70:
     ctx_set_arr(c,st.sampler[stage],16,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 9:case 11:case 23:case 60:case 64:case 69: set_shader(); return true;
   case 72:case 77:case 81:case 100:case 104:case 109:
     ctx_get_arr(c,st.cb[stage],14,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 73:case 84:case 87:case 97:case 101:case 105:
     ctx_get_arr(c,st.srv[stage],128,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 75:case 85:case 88:case 99:case 103:case 108:
     ctx_get_arr(c,st.sampler[stage],16,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 74:case 76:case 82:case 98:case 102:case 107: get_shader(); return true;
   case 68: { uint32_t start=(uint32_t)c.gpr[RDX],num=(uint32_t)c.gpr[8];
     ctx_set_arr(c,st.uav,64,start,num,c.gpr[9]); uint64_t pc=ctx_stack(c,0);
     for(uint32_t i=0;i<num&&start+i<64;i++){uint32_t v=0xFFFFFFFFu; if(pc)guest_read(c,pc+i*4,v); st.uav_count[start+i]=v;}
     return true; }
   case 106: ctx_get_arr(c,st.uav,64,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 17: st.ia_layout=c.gpr[RDX];
     if(!g_ia_layout.load()) milestone_note("ia_layout"); else g_ia_layout++; return true;
   case 78: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.ia_layout);ctx_addref(c,st.ia_layout);} return true;
   case 18: { uint32_t start=(uint32_t)c.gpr[RDX],num=(uint32_t)c.gpr[8];
     ctx_set_arr(c,st.vb,32,start,num,c.gpr[9]);
     uint64_t ps=ctx_stack(c,0),po=ctx_stack(c,1);
     for(uint32_t i=0;i<num&&start+i<32;i++){uint32_t v=0;if(ps)guest_read(c,ps+i*4,v);st.vb_stride[start+i]=v;
       v=0;if(po)guest_read(c,po+i*4,v);st.vb_offset[start+i]=v;} return true; }
   case 79: { uint32_t start=(uint32_t)c.gpr[RDX],num=(uint32_t)c.gpr[8];
     ctx_get_arr(c,st.vb,32,start,num,c.gpr[9]); uint64_t ps=ctx_stack(c,0),po=ctx_stack(c,1);
     for(uint32_t i=0;i<num&&start+i<32;i++){if(ps)guest_write(c,ps+i*4,st.vb_stride[start+i]);
       if(po)guest_write(c,po+i*4,st.vb_offset[start+i]);} return true; }
   case 19: st.ib=c.gpr[RDX]; st.ib_format=(uint32_t)c.gpr[8]; st.ib_offset=(uint32_t)c.gpr[9]; return true;
   case 80: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.ib);ctx_addref(c,st.ib);}
     if(c.gpr[8])guest_write(c,c.gpr[8],st.ib_format); if(c.gpr[9])guest_write(c,c.gpr[9],st.ib_offset); return true;
   case 24: st.topology=(uint32_t)c.gpr[RDX]; return true;
   case 83: if(c.gpr[RDX])guest_write(c,c.gpr[RDX],st.topology); return true;
   case 30: st.predication=c.gpr[RDX]; st.predication_value=c.gpr[8]?1:0; return true;
   case 86: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.predication);ctx_addref(c,st.predication);}
     if(c.gpr[8])guest_write(c,c.gpr[8],st.predication_value); return true;
   case 33: case 34: {
     uint32_t num=(uint32_t)c.gpr[RDX]; if(num>8)num=8;
     for(int i=0;i<8;i++)st.rtv[i]=0;
     ctx_set_arr(c,st.rtv,8,0,num,c.gpr[8]); st.dsv=c.gpr[9];
     if(slot==34){ uint32_t us=(uint32_t)ctx_stack(c,0),un=(uint32_t)ctx_stack(c,1);
       ctx_set_arr(c,st.uav,64,us,un,ctx_stack(c,2)); }
     if(!g_om_rt.load()) milestone_note("om_rt"); else g_om_rt++;
     std::fprintf(stderr,"checkpoint d3d11 OMSetRenderTargets num=%u rtv0=0x%llx dsv=0x%llx\n",
       num,(unsigned long long)st.rtv[0],(unsigned long long)st.dsv); return true; }
   case 89: case 90: {
     uint32_t num=(uint32_t)c.gpr[RDX]; ctx_get_arr(c,st.rtv,8,0,num,c.gpr[8]);
     if(c.gpr[9]){guest_write(c,c.gpr[9],st.dsv);ctx_addref(c,st.dsv);}
     if(slot==90){ uint32_t us=(uint32_t)ctx_stack(c,0),un=(uint32_t)ctx_stack(c,1);
       ctx_get_arr(c,st.uav,64,us,un,ctx_stack(c,2)); } return true; }
   case 35: st.blend=c.gpr[RDX];
     if(c.gpr[8]&&guest_range(c,c.gpr[8],16)) std::memcpy(st.blend_factor,guest_ptr(c,c.gpr[8]),16);
     st.sample_mask=(uint32_t)c.gpr[9]; return true;
   case 91: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.blend);ctx_addref(c,st.blend);}
     if(c.gpr[8]&&guest_range(c,c.gpr[8],16)) std::memcpy(guest_ptr(c,c.gpr[8]),st.blend_factor,16);
     if(c.gpr[9])guest_write(c,c.gpr[9],st.sample_mask); return true;
   case 36: st.depth_stencil=c.gpr[RDX]; st.stencil_ref=(uint32_t)c.gpr[8]; return true;
   case 92: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.depth_stencil);ctx_addref(c,st.depth_stencil);}
     if(c.gpr[8])guest_write(c,c.gpr[8],st.stencil_ref); return true;
   case 37: for(int i=0;i<4;i++)st.so[i]=0;
     ctx_set_arr(c,st.so,4,0,(uint32_t)c.gpr[RDX],c.gpr[8]); return true;
   case 93: ctx_get_arr(c,st.so,4,0,(uint32_t)c.gpr[RDX],c.gpr[8]); return true;
   case 43: st.rs_state=c.gpr[RDX]; return true;
   case 94: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.rs_state);ctx_addref(c,st.rs_state);} return true;
   case 44: { uint32_t num=(uint32_t)c.gpr[RDX]; if(num>16)num=16; st.num_viewports=num;
     if(c.gpr[8]&&guest_range(c,c.gpr[8],num*24)) std::memcpy(st.viewports,guest_ptr(c,c.gpr[8]),num*24);
     if(!g_viewport.load()) milestone_note("viewport"); else g_viewport++;
     std::fprintf(stderr,"checkpoint d3d11 RSSetViewports num=%u w=%.0f h=%.0f\n",num,
       num?(double)st.viewports[0][2]:0,num?(double)st.viewports[0][3]:0); return true; }
   case 45: { uint32_t num=(uint32_t)c.gpr[RDX]; if(num>16)num=16; st.num_scissors=num;
     if(c.gpr[8]&&guest_range(c,c.gpr[8],num*16)) std::memcpy(st.scissors,guest_ptr(c,c.gpr[8]),num*16);
     return true; }
   case 95: case 96: { bool vp=slot==95; uint32_t have=vp?st.num_viewports:st.num_scissors;
     uint32_t cap=0; if(c.gpr[RDX])guest_read(c,c.gpr[RDX],cap);
     uint32_t n=cap<have?cap:have;
     if(c.gpr[8]&&n){ if(vp)std::memcpy(guest_ptr(c,c.gpr[8]),st.viewports,n*24);
       else std::memcpy(guest_ptr(c,c.gpr[8]),st.scissors,n*16); }
     if(c.gpr[RDX])guest_write(c,c.gpr[RDX],have); return true; }
   case 110: st=CtxState{}; return true; // ClearState
   default: return false;
  }
}
void com_dispatch_inner(GuestCtx& c, int slot) {
  uint64_t self = c.gpr[RCX];
  if (!guest_range(c, self, 160)) {
    std::fprintf(stderr, "checkpoint d3d11 com_dispatch bad self=0x%llx slot=%d\n",
                 (unsigned long long)self, slot);
    c.gpr[RAX] = kEInvalidArg; return;
  }
  Kind kind = (Kind)field32(c, self, 12);
  {  // Name every COM call once per kind+slot: after-latency fatal
     // had no log between SetMaximumFrameLatency and FatalAppExitW.
    static std::map<uint32_t, int> seen;
    uint32_t key = (kind << 16) | (uint32_t)slot;
    if (++seen[key] <= 2)
      std::fprintf(stderr, "checkpoint com kind=%u slot=%d self=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx\n",
                   kind, slot, (unsigned long long)self,
                   (unsigned long long)c.gpr[RDX],
                   (unsigned long long)c.gpr[8],
                   (unsigned long long)c.gpr[9]);
  }
  if (kind == kDead) { c.gpr[RAX] = kEFail; return; }
  if (slot == 0) {  // QueryInterface(riid, ppv)
    Guid g{};
    if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
      c.gpr[RAX] = kEInvalidArg; return;
    }
    // Cross-interface QI needs a wrapper object (slot layouts collide
    // on one vtable: IDXGIDevice slot 7 GetAdapter vs ID3D11Device
    // slot 7 CreateUAV; ID3D11Multithread slot 3 Enter vs CreateBuffer).
    Kind wrap_kind = kDead;
    uint64_t wrap_owner = self;
    if (kind == kDevice && is_dxgi_device_iid(g)) wrap_kind = kDxgiDevice;
    else if ((kind == kDevice || kind == kContext || kind == kDxgiDevice) &&
             guid_eq(g, kIidMultithread)) {
      wrap_kind = kMultithread;
      if (kind == kContext) { guest_read(c, self + 16, wrap_owner); }
      if (kind == kDxgiDevice) { guest_read(c, self + 16, wrap_owner); }
    } else if (kind == kDevice &&
               iid_in(g, {kIidD3d11Debug, kIidD3d11InfoQueue}))
      wrap_kind = kDebug;
    else if (kind == kDxgiDevice && is_d3d11_device_iid(g)) {
      uint64_t dev = 0; guest_read(c, self + 16, dev);
      if (!dev) { c.gpr[RAX] = kEFail; return; }
      add_ref(c, dev);
      write_out(c, c.gpr[8], dev, "QI ppv");
      log_iid("OK->device", kind, g);
      c.gpr[RAX] = kSOk; return;
    }
    if (wrap_kind != kDead) {
      uint64_t wrap = make_object(c, wrap_kind);
      if (!wrap) { c.gpr[RAX] = kEFail; return; }
      guest_write(c, wrap + 16, wrap_owner);
      // IDXGIDevice1 default MaximumFrameLatency is 1.
      if (wrap_kind == kDxgiDevice) set_field32(c, wrap, 216, 1);
      add_ref(c, wrap_owner);
      write_out(c, c.gpr[8], wrap, "QI ppv");
      log_iid(wrap_kind == kDxgiDevice ? "IDXGIDevice-family" :
              wrap_kind == kMultithread ? "ID3D11Multithread" : "debug",
              kind, g);
      c.gpr[RAX] = kSOk; return;
    }
    if (!iid_allowed(kind, g)) {
      write_out(c, c.gpr[8], 0, "QI ppv");
      log_iid("E_NOINTERFACE", kind, g);
      c.gpr[RAX] = kENoInterface; return;
    }
    add_ref(c, self);
    write_out(c, c.gpr[8], self, "QI ppv");
    log_iid("OK", kind, g);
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
        if (!write_out(c, c.gpr[8], ad, "EnumAdapters pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi EnumAdapters[%llu] adapter=0x%llx\n",
                     (unsigned long long)c.gpr[RDX],
                     (unsigned long long)ad);
        c.gpr[RAX] = ad ? kSOk : kEFail; return;
      }
      if (slot == 8) {  // MakeWindowAssociation(hwnd, flags)
        std::fprintf(stderr, "checkpoint dxgi MakeWindowAssociation hwnd=0x%llx flags=0x%llx\n",
                     (unsigned long long)c.gpr[RDX],
                     (unsigned long long)c.gpr[8]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 9) {  // GetWindowAssociation(pHwnd)
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 10) {  // CreateSwapChain(device, desc, ppSwapChain)
        if (!c.gpr[8] || !c.gpr[9]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t sc = make_object(c, kSwapChain);
        if (!sc) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, sc + 16, c.gpr[RDX]);
        if (guest_range(c, c.gpr[8], 72)) {
          std::memcpy(guest_ptr(c, sc + 48), guest_ptr(c, c.gpr[8]), 72);
          uint64_t hw = 0; guest_read(c, c.gpr[8] + 48, hw);
          guest_write(c, sc + 40, hw);  // OutputWindow for GetHwnd
        }
        if (!write_out(c, c.gpr[9], sc, "CreateSwapChain pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi CreateSwapChain sc=0x%llx dev=0x%llx\n",
                     (unsigned long long)sc, (unsigned long long)c.gpr[RDX]);
        milestone_note("swapchain_create"); c.gpr[RAX] = kSOk; return;
      }
      if (slot == 11) {  // CreateSoftwareAdapter: no software rasterizer
        std::fprintf(stderr, "checkpoint dxgi CreateSoftwareAdapter E_NOTIMPL\n");
        c.gpr[RAX] = kENotImpl; return;
      }
      if (slot == 13) { c.gpr[RAX] = 1; return; }  // IsCurrent
      if (slot == 14) { c.gpr[RAX] = 0; return; }
      if (slot == 15 || slot == 24) {
        uint64_t pp = 0;
        guest_read(c, c.gpr[RSP] + 0x28 + (slot == 15 ? 8 : 0), pp);  // ForHwnd pp=arg6
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t sc = make_object(c, kSwapChain);
        if (!sc) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, sc + 16, c.gpr[RDX]);
        uint64_t desc = slot == 15 ? c.gpr[9] : c.gpr[8];
        if (desc && guest_range(c, desc, 36)) {
          // DESC1 (w,h,format@8,stereo,sample@16,usage,count@24) ->
          // normalize into classic desc storage GetDesc/GetDesc1 read.
          uint32_t w = 0, h = 0, fmt = 0, cnt = 0;
          guest_read(c, desc, w); guest_read(c, desc + 4, h);
          guest_read(c, desc + 8, fmt); guest_read(c, desc + 24, cnt);
          guest_write(c, sc + 48, w); guest_write(c, sc + 52, h);
          guest_write(c, sc + 48 + 16, fmt);
          guest_write(c, sc + 48 + 40, cnt);
        }
        if (slot == 15) guest_write(c, sc + 40, c.gpr[8]);  // hwnd
        if (!write_out(c, pp, sc, "CreateSwapChainForHwnd pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi CreateSwapChainFor%s sc=0x%llx dev=0x%llx\n",
                     slot == 15 ? "Hwnd" : "Composition",
                     (unsigned long long)sc, (unsigned long long)c.gpr[RDX]);
        milestone_note("swapchain_create_forhwnd"); c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 16 && slot <= 23) { c.gpr[RAX] = kSOk; return; }
      // Factory3 25 GetCreationFlags; Factory4 26 EnumAdapterByLuid /
      // 27 EnumWarpAdapter; Factory5 28 CheckFeatureSupport;
      // Factory6 29 EnumAdapterByGpuPreference; Factory7 30/31
      // Register/UnregisterAdaptersChangedEvent.
      if (slot == 25) { c.gpr[RAX] = 0; return; }
      if (slot == 26 || slot == 27 || slot == 29) {
        uint64_t pp = slot == 27 ? c.gpr[8] : c.gpr[9];
        if (slot == 29) { uint64_t v = 0;
          guest_read(c, c.gpr[RSP] + 0x28, v); pp = v; }
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        if ((slot == 26 || slot == 29) && c.gpr[RDX] != 0 && slot == 29) {
          guest_write(c, pp, (uint64_t)0); c.gpr[RAX] = kDxgiNotFound; return;
        }
        uint64_t ad = make_adapter(c);
        guest_write(c, pp, ad);
        c.gpr[RAX] = ad ? kSOk : kEFail; return;
      }
      if (slot == 28) {  // CheckFeatureSupport(feature,pData,size)
        if (c.gpr[8] && guest_range(c, c.gpr[8], (uint32_t)c.gpr[9])) {
          std::memset(c.mem + c.gpr[8], 0, (size_t)(uint32_t)c.gpr[9]);
          // DXGI_FEATURE_PRESENT_ALLOW_TEARING=0: Vulkan present on
          // Adreno supports immediate/tearing present.
          if (c.gpr[RDX] == 0 && (uint32_t)c.gpr[9] >= 4)
            guest_write(c, c.gpr[8], (uint32_t)1);
        }
        c.gpr[RAX] = c.gpr[8] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 30) {
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)1);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 31) { c.gpr[RAX] = kSOk; return; }
      break;
    case kAdapter:
      if (slot == 7) {  // EnumOutputs(index, ppOutput): one display
        if ((uint32_t)c.gpr[RDX] != 0 || !c.gpr[8]) {
          if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0);
          c.gpr[RAX] = kDxgiNotFound; return;
        }
        uint64_t out = make_object(c, kOutput);
        if (!write_out(c, c.gpr[8], out, "EnumOutputs pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi EnumOutputs[0] output=0x%llx\n",
                     (unsigned long long)out);
        c.gpr[RAX] = out ? kSOk : kEFail; return;
      }
      if (slot == 8 || slot == 10) {  // GetDesc / GetDesc1(pDesc)
        c.gpr[RAX] = fill_adapter_desc(c, c.gpr[RDX], slot == 10)
                         ? kSOk : kEInvalidArg;
        return;
      }
      if (slot == 9) {  // CheckInterfaceSupport(riid, pUMDVersion)
        Guid g{};
        if (!c.gpr[RDX] || !guest_read(c, c.gpr[RDX], g)) {
          c.gpr[RAX] = kEInvalidArg; return; }
        if (is_d3d11_device_iid(g) || is_dxgi_device_iid(g)) {
          if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0x00010000ull);
          c.gpr[RAX] = kSOk; return;
        }
        log_iid("CheckInterfaceSupport unsupported", kind, g);
        c.gpr[RAX] = kDxgiUnsupported; return;
      }
      if (slot == 11) {  // GetDesc2 = Desc1 + Flags
        if (!fill_adapter_desc(c, c.gpr[RDX], true)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        if (guest_range(c, c.gpr[RDX], 316))
          guest_write(c, c.gpr[RDX] + 312, (uint32_t)0);
        c.gpr[RAX] = kSOk; return;
      }
      // Adapter3: 12/13 content-protection event, 14
      // QueryVideoMemoryInfo, 15 SetVideoMemoryReservation, 16/17
      // budget-change event. Adapter4: 18 GetDesc3.
      if (slot == 12 || slot == 16) {
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)1);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 13 || slot == 15 || slot == 17) { c.gpr[RAX] = kSOk; return; }
      if (slot == 14) {  // DXGI_QUERY_VIDEO_MEMORY_INFO (32B)
        if (!c.gpr[8] || !guest_range(c, c.gpr[8], 32)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::memset(c.mem + c.gpr[8], 0, 32);
        guest_write(c, c.gpr[8], (uint64_t)4ull << 30);  // Budget
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 18) {  // GetDesc3 = Desc2 + Flags3
        if (!fill_adapter_desc(c, c.gpr[RDX], true)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        if (guest_range(c, c.gpr[RDX], 320)) {
          guest_write(c, c.gpr[RDX] + 312, (uint32_t)0);
          guest_write(c, c.gpr[RDX] + 316, (uint32_t)0);
        }
        c.gpr[RAX] = kSOk; return;
      }
      break;
    case kSwapChain:
      if (slot == 7) {  // GetDevice(riid, ppDevice)
        Guid g{};
        if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g) ||
            !device) { c.gpr[RAX] = kEInvalidArg; return; }
        if (!is_d3d11_device_iid(g) && !guid_eq(g, kIidUnknown)) {
          guest_write(c, c.gpr[8], (uint64_t)0);
          log_iid("SwapChain GetDevice E_NOINTERFACE", kind, g);
          c.gpr[RAX] = kENoInterface; return;
        }
        add_ref(c, device);
        guest_write(c, c.gpr[8], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 8 || slot == 22) {  // Present / Present1
        if (!g_init) dx11_init(nullptr);
        dx11_present();
        { uint64_t ev = 0; guest_read(c, self + 224, ev);
          if (ev) signal_event_handle(ev); } if(dx11_present_count()<=3||dx11_present_count()%10==0) milestone_print("present");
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
      // SwapChain2: 29 SetSourceSize 30 GetSourceSize 31
      // SetMaximumFrameLatency 32 GetMaximumFrameLatency 33
      // GetFrameLatencyWaitableObject 34/35 matrix. SwapChain3: 36
      // GetCurrentBackBufferIndex 37 CheckColorSpaceSupport 38
      // SetColorSpace1 39 ResizeBuffers1. SwapChain4: 40 SetHDRMetaData.
      if (slot == 29) {
        guest_write(c, self + 48, (uint32_t)c.gpr[RDX]);
        guest_write(c, self + 52, (uint32_t)c.gpr[8]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 30) {
        uint32_t w = 0, h = 0;
        guest_read(c, self + 48, w); guest_read(c, self + 52, h);
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], w);
        if (c.gpr[8]) guest_write(c, c.gpr[8], h);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 31) { set_field32(c, self, 216, (uint32_t)c.gpr[RDX]);
                        c.gpr[RAX] = kSOk; return; }
      if (slot == 32) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX],
                                     field32(c, self, 216) ? field32(c, self, 216) : 1);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 33) {  // GetFrameLatencyWaitableObject
        uint64_t ev = 0; guest_read(c, self + 224, ev);
        if (!ev) {
          ev = create_event_handle(false, true);
          guest_write(c, self + 224, ev);
          std::fprintf(stderr,
              "checkpoint dxgi frame_latency_waitable event=0x%llx\n",
              (unsigned long long)ev);
        }
        c.gpr[RAX] = ev; return;
      }
      if (slot == 34 || slot == 38 || slot == 40) { c.gpr[RAX] = kSOk; return; }
      if (slot == 35) {
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 24))
          std::memset(c.mem + c.gpr[RDX], 0, 24);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 36) { c.gpr[RAX] = 0; return; }  // back buffer index
      if (slot == 37) {  // CheckColorSpaceSupport: PRESENT for sRGB
        if (c.gpr[8]) guest_write(c, c.gpr[8],
            (uint32_t)(c.gpr[RDX] <= 3 ? 0x1 : 0));
        c.gpr[RAX] = c.gpr[8] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 39) {  // ResizeBuffers1(count,w,h,format,flags,...)
        if (c.gpr[8]) guest_write(c, self + 48, (uint32_t)c.gpr[8]);
        if (c.gpr[9]) guest_write(c, self + 52, (uint32_t)c.gpr[9]);
        c.gpr[RAX] = kSOk; return;
      }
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
      if (slot == 15) {  // GetContainingOutput: the one display
        if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t out = make_object(c, kOutput);
        if (!write_out(c, c.gpr[RDX], out, "GetContainingOutput pp")) {
          c.gpr[RAX] = kEInvalidArg; return; }
        std::fprintf(stderr, "checkpoint dxgi GetContainingOutput output=0x%llx\n",
                     (unsigned long long)out);
        c.gpr[RAX] = out ? kSOk : kEFail; return;
      }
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
        Guid g{};
        if (c.gpr[8] && guest_read(c, c.gpr[8], g))
          log_iid("GetBuffer", kind, g);
        uint64_t buf = make_object(c, kChild);
        if (!buf) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, buf + 16, device);
        // Real backbuffer Texture2D desc from swapchain desc:
        // zeroed desc (w/h/format=0) after GetBuffer is an init-abort
        // candidate before shader/present. Classic swap desc:
        // w@48 h@52 format@64 usage@84; Texture2D desc at obj+128.
        uint32_t bw=0,bh=0,bfmt=0,busage=0;
        guest_read(c,self+48,bw); guest_read(c,self+52,bh);
        guest_read(c,self+64,bfmt); guest_read(c,self+84,busage);
        if(!bw)bw=1920; if(!bh)bh=1080; if(!bfmt)bfmt=28;
        set_field32(c,buf,212,5); set_field32(c,buf,224,1); // backbuffer mark
        guest_write(c,buf+128,bw); guest_write(c,buf+132,bh);
        guest_write(c,buf+136,(uint32_t)1); guest_write(c,buf+140,(uint32_t)1);
        guest_write(c,buf+144,bfmt); guest_write(c,buf+148,(uint32_t)1);
        guest_write(c,buf+156,(uint32_t)0); // Usage DEFAULT
        guest_write(c,buf+160,(uint32_t)(0x20|0x8)); // RTV|SRV bind
        guest_write(c,buf+200,(uint64_t)bw*bh*4);
        set_field32(c,buf,208,bw*4);
        std::fprintf(stderr,"checkpoint dxgi GetBuffer desc %ux%u format=%u usage=0x%x\n",bw,bh,bfmt,busage);
        if (!write_out(c, c.gpr[9], buf, "GetBuffer pp")) {
          milestone_note("create_fail"); c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi GetBuffer index=%llu buf=0x%llx\n",
                     (unsigned long long)c.gpr[RDX], (unsigned long long)buf);
        milestone_note("getbuffer");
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
        else if (slot >= 20 && slot <= 27) pp = c.gpr[8];  // incl 27 DeferredContext(flags,pp)
        else pp = c.gpr[9];
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        bool shader = slot >= 12 && slot <= 18;
        if (shader && (!c.gpr[RDX] || !c.gpr[8])) {
          guest_write(c, pp, (uint64_t)0);
          std::fprintf(stderr, "checkpoint d3d11 CreateShader slot=%d E_INVALIDARG bytecode=0x%llx len=%llu\n",
                       slot, (unsigned long long)c.gpr[RDX],
                       (unsigned long long)c.gpr[8]);
          milestone_note("create_fail");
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
        if (slot >= 7 && slot <= 10) {
          // View creation: guest passes desc=null for default view
          // (device seq Tex2D->SRV r8=0 ->RTV r8=0). Zeroed stored
          // desc reads back Format=0/ViewDimension=UNKNOWN on
          // GetDesc -- init-abort candidate. Synthesize real desc
          // from resource creation slot + stored resource desc.
          uint64_t res = c.gpr[RDX];
          uint32_t rslot = (res && guest_range(c,res,228)) ? field32(c,res,212) : 0;
          auto rf = [&](uint32_t off){ return (res&&guest_range(c,res,228))?field32(c,res,128+off):0; };
          if (!desc) {
            uint32_t fmt=0,dim=0,array=1,mips=1,samples=1,misc=0;
            if (rslot==4){fmt=rf(12);mips=rf(4);array=rf(8);}
            else if (rslot==5){fmt=rf(16);mips=rf(8);array=rf(12);samples=rf(20);misc=rf(40);}
            else if (rslot==6){fmt=rf(16);mips=rf(12);}
            // typeless -> default typed view format
            switch(fmt){case 27:fmt=28;break;case 53:fmt=54;break;case 39:fmt=41;break;
              case 44:fmt=45;break;case 55:fmt=56;break;case 60:fmt=61;break;
              case 9:fmt=10;break;case 15:fmt=16;break;case 31:fmt=32;break;
              case 34:fmt=35;break;case 62:fmt=63;break;case 19:fmt=20;break;
              case 22:fmt=23;break;case 25:fmt=26;break;default:break;}
            bool cube=(misc&4)!=0;
            if (slot==7) dim = rslot==3?1:rslot==4?(array>1?3:2):rslot==6?8:
                cube?(array>6?10:9):samples>1?(array>1?7:6):(array>1?5:4);
            else if (slot==10) dim = rslot==4?(array>1?2:1):
                samples>1?(array>1?5:4):(array>1?3:2);  // DSV dims
            else dim = rslot==3?1:rslot==4?(array>1?3:2):rslot==6?8:
                samples>1?(array>1?7:6):(array>1?5:4);  // UAV/RTV dims
            std::memset(c.mem+obj+128,0,40);
            set_field32(c,obj,128,fmt); set_field32(c,obj,132,dim);
            uint32_t u = slot==10?140:136;  // DSV union after Flags
            if (slot==7) {  // SRV: MostDetailedMip=0, MipLevels=-1
              set_field32(c,obj,u,0); set_field32(c,obj,u+4,0xFFFFFFFFu);
              if (dim==3||dim==5||dim==7){set_field32(c,obj,u+8,0);set_field32(c,obj,u+12,array?array:1);}
              if (dim==10){set_field32(c,obj,u+8,0);set_field32(c,obj,u+12,array/6?array/6:1);}
              if (dim==1){uint32_t bw=rf(0),stride=rf(20);
                set_field32(c,obj,u,0);
                set_field32(c,obj,u+4,stride?bw/stride:bw/4);}
            } else {  // RTV/UAV/DSV: MipSlice=0 (+array slice/count)
              set_field32(c,obj,u,0);
              if (dim==3||dim==5||dim==7||(slot==10&&(dim==2||dim==3||dim==5))){
                set_field32(c,obj,u+4,0); set_field32(c,obj,u+8,array?array:1);}
              if (dim==1&&slot!=10){uint32_t bw=rf(0),stride=rf(20);
                set_field32(c,obj,u+4,stride?bw/stride:bw/4);}
            }
            std::fprintf(stderr,"checkpoint d3d11 view slot=%d desc=null synth format=%u dim=%u res_slot=%u mips=%u array=%u\n",
              slot,fmt,dim,rslot,mips,array);
          } else {
            std::fprintf(stderr,"checkpoint d3d11 view slot=%d desc format=%u dim=%u res_slot=%u\n",
              slot,field32(c,obj,128),field32(c,obj,132),rslot);
          }
        }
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
        if (shader) {  // store real DXBC bytecode, log magic/len
          uint32_t magic=0; guest_read(c,c.gpr[RDX],magic);
          uint64_t len=c.gpr[8];
          uint64_t store=alloc_guest(c,len?len:1);
          if(store&&guest_range(c,c.gpr[RDX],len))
            std::memcpy(guest_ptr(c,store),guest_ptr(c,c.gpr[RDX]),(size_t)len);
          guest_write(c,obj+24,store); guest_write(c,obj+200,len);
          g_shader_bytes+=len;
          std::fprintf(stderr,"checkpoint d3d11 shader slot=%d len=%llu dxbc=%d\n",
            slot,(unsigned long long)len,magic==0x43425844u?1:0);
        }
        if (slot==9||slot==59) { uint64_t res=c.gpr[RDX];
          if(res&&guest_range(c,res,228)&&field32(c,res,224)==1){
            std::fprintf(stderr,"checkpoint d3d11 RTV from backbuffer res=0x%llx desc=0x%llx\n",
              (unsigned long long)res,(unsigned long long)c.gpr[8]);
            if(!g_rtv_bb.load()){g_post_rtv_armed=true;milestone_note("rtv_bb");}else g_rtv_bb++;
          } }
        if (slot == 5) set_field32(c, obj, 208, d0 * 4);  // row pitch
        if (!write_out(c, pp, obj, "Create pp")) {
          std::fprintf(stderr, "checkpoint d3d11 Create slot=%d FAIL bad pp=0x%llx\n",
                       slot, (unsigned long long)pp);
          milestone_note("create_fail");
          c.gpr[RAX] = kEInvalidArg; return;
        }
        static const char* kCreateNames[] = {"","","","Buffer","Texture1D",
          "Texture2D","Texture3D","ShaderResourceView","UnorderedAccessView",
          "RenderTargetView","DepthStencilView","InputLayout","VertexShader",
          "GeometryShader","GeometryShaderWithStreamOutput","PixelShader",
          "HullShader","DomainShader","ComputeShader","ClassLinkage",
          "BlendState","DepthStencilState","RasterizerState","SamplerState",
          "Query","Predicate","Counter","DeferredContext","OpenSharedResource"};
        static std::atomic<uint64_t> create_logs{0};
        if (create_logs++ < 200)
          std::fprintf(stderr, "checkpoint d3d11 Create%s slot=%d obj=0x%llx size=%llu\n",
                       kCreateNames[slot], slot, (unsigned long long)obj,
                       (unsigned long long)backing_size);
        // Category milestone: first of each kind prints summary,
        // later ones only count (grep tail stays readable).
        auto cat = [&](std::atomic<uint64_t>& ctr, const char* name) {
          if (ctr.load() == 0) milestone_note(name); else ctr++;
        };
        if (slot == 3) cat(g_buffer, "buffer");
        else if (slot >= 4 && slot <= 6) cat(g_texture, "texture");
        else if (slot == 7 || slot == 8) cat(g_view, "view");
        else if (slot == 9) cat(g_rtv, "rtv");
        else if (slot == 10) cat(g_dsv, "dsv");
        else if (slot == 11) cat(g_input_layout, "input_layout");
        else if (slot >= 12 && slot <= 18) cat(g_shader, "shader");
        else if (slot >= 20 && slot <= 23) cat(g_state, "state");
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
        std::fprintf(stderr, "checkpoint d3d11 CheckFeatureSupport feature=%u size=%u in=%u\n",
                     feature, size, in_fmt);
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
          // FL11_0 on Adreno/Vulkan: zeroed OPTIONS structs read as
          // "capability absent" and are a silent init-abort candidate
          // (com_fails=0). Fill the fields Vulkan actually backs.
          case 5:  // D3D11_OPTIONS
            put32(0,1);   // OutputMergerLogicOp
            put32(4,1);   // UAVOnlyRenderingForcedSampleCount
            put32(8,1);   // DiscardAPIsSeenByDriver
            put32(12,1);  // FlagsForUpdateAndCopySeenByDriver
            put32(16,1);  // ClearView
            put32(20,1);  // CopyWithOverlap
            put32(24,1);  // ConstantBufferPartialUpdate
            put32(28,1);  // ConstantBufferOffsetting
            put32(32,1);  // MapNoOverwriteOnDynamicConstantBuffer
            put32(36,1);  // MapNoOverwriteOnDynamicBufferSRV
            put32(40,1);  // MultisampleRTVWithForcedSampleCountOne
            put32(44,1);  // SAD4ShaderInstructions
            put32(48,1);  // ExtendedDoublesShaderInstructions
            put32(52,1);  // ExtendedResourceSharing
            break;
          case 8:  // SHADER_MIN_PRECISION_SUPPORT: 16-bit both stages
            put32(0,1); put32(4,1); break;
          case 10:  // D3D11_OPTIONS1
            put32(0,0);   // TiledResourcesTier 0 (not claimed)
            put32(4,1);   // MinMaxFiltering
            put32(8,1);   // ClearViewAlsoSupportsDepthOnlyFormats
            put32(12,1);  // MapOnDefaultBuffers
            break;
          case 12: put32(0,1); break;  // MARKER: Profile
          case 14:  // D3D11_OPTIONS2
            put32(0,1);   // PSSpecifiedStencilRefSupported
            put32(4,1);   // TypedUAVLoadAdditionalFormats
            put32(8,0);   // ROVsSupported (not claimed)
            put32(12,0);  // ConservativeRasterizationTier
            put32(16,0);  // TiledResourcesTier
            put32(20,1);  // MapOnDefaultTextures
            put32(24,1);  // StandardSwizzle
            put32(28,1);  // UnifiedMemoryArchitecture
            break;
          case 15:  // D3D11_OPTIONS3
            put32(0,1);   // VPAndRTArrayIndexFromAnyShaderFeedingRasterizer
            break;
          case 17:  // D3D11_OPTIONS4: NV12 shared texture
            put32(0,1); break;
          case 18:  // SHADER_CACHE: MaximumCacheSizeMB
            put32(0,256); break;
          case 19:  // COMMAND_QUEUE_PRIORITY: both supported
            put32(0,1); put32(4,1); break;
          case 1: case 4: case 6:
            break;  // DOUBLES/D3D10_X/ARCH: zeroed = not supported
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
      // Device1: 43 GetImmediateContext1 44 CreateDeferredContext1
      // 45/46 CreateBlend/RasterizerState1 47 CreateDeviceContextState
      // 48 OpenSharedResource1 49 OpenSharedResourceByName.
      // Device2: 50 GetImmediateContext2 51 CreateDeferredContext2
      // 52 GetResourceTiling 53 CheckMultisampleQualityLevels1.
      // Device3: 54-60 Create*1/2 61 GetImmediateContext3 62
      // CreateDeferredContext3 63 WriteToSubresource 64
      // ReadFromSubresource. Device4: 65/66 device-removed event.
      // Device5: 67 OpenSharedFence 68 CreateFence.
      if (slot == 43 || slot == 50 || slot == 61) {
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 44 || slot == 51 || slot == 62) {
        uint64_t pp = c.gpr[8];  // CreateDeferredContext1/2/3(flags,pp)
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t ctx = make_object(c, kContext);
        if (!ctx) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, ctx + 16, self);
        guest_write(c, pp, ctx);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 52) {  // GetResourceTiling: zeroed tiling struct
        if (c.gpr[8] && guest_range(c, c.gpr[8], 32))
          std::memset(guest_ptr(c, c.gpr[8]), 0, 32);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 53) {  // CheckMultisampleQualityLevels1
        if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)1);
        c.gpr[RAX] = c.gpr[9] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 65) {  // RegisterDeviceRemovedEvent(handle, cookie*)
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)1);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 66) { c.gpr[RAX] = kSOk; return; }  // Unregister
      if ((slot >= 45 && slot <= 49) || (slot >= 54 && slot <= 60) ||
          slot == 67 || slot == 68) {
        // CreateBlend/RasterizerState1/2, CreateDeviceContextState,
        // OpenSharedResource1/ByName, CreateTexture2D1/3D1,
        // CreateSRV1/UAV1/RTV1, CreateQuery1, OpenSharedFence,
        // CreateFence: all create a child object; pp position varies.
        uint64_t pp = 0;
        if (slot == 47) pp = stack_arg_at(2);
        else if (slot == 49) pp = stack_arg_at(0);  // OpenSharedResourceByName(name,access,riid,pp)
        else if (slot == 68) pp = stack_arg_at(0);
        else if (slot == 45 || slot == 46 || slot == 56 || slot == 60)
          pp = c.gpr[8];            // desc, pp
        else pp = c.gpr[9];         // desc/resource, init/desc, pp
        if (!pp) { milestone_note("create_fail");
                   c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t obj = make_object(c, kChild);
        if (!obj) { milestone_note("create_fail");
                    c.gpr[RAX] = kEFail; return; }
        guest_write(c, obj + 16, self);
        set_field32(c, obj, 212, (uint32_t)slot);
        if (slot == 47) {  // pChosenFeatureLevel at stack1
          uint64_t chosen = stack_arg_at(1);
          if (chosen) guest_write(c, chosen, field32(c, self, 24));
        }
        if (!write_out(c, pp, obj, "Create1 pp")) {
          milestone_note("create_fail");
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint d3d11 Create1 slot=%d obj=0x%llx\n",
                     slot, (unsigned long long)obj);
        if (slot == 59) { if (!g_rtv.load()) milestone_note("rtv"); else g_rtv++; }
        else if (slot == 54 || slot == 55) {
          if (!g_texture.load()) milestone_note("texture"); else g_texture++;
        } else if (slot == 57 || slot == 58) {
          if (!g_view.load()) milestone_note("view"); else g_view++;
        } else if (slot == 45 || slot == 46 || slot == 56) {
          if (!g_state.load()) milestone_note("state"); else g_state++;
        }
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 63 || slot == 64) {  // void subresource copy: logged
        std::fprintf(stderr, "checkpoint d3d11 Device slot=%d subresource no-op\n",
                     slot);
        c.gpr[RAX] = kSOk; return;
      }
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
      if (slot == 29) {  // GetData(async,pData,size,flags): done, zeroed
        if (c.gpr[8] && c.gpr[9] && guest_range(c,c.gpr[8],c.gpr[9]))
          std::memset(guest_ptr(c,c.gpr[8]),0,(size_t)c.gpr[9]);
        c.gpr[RAX]=kSOk; return;
      }
      if (handle_context_state(c, self, slot)) { c.gpr[RAX]=kSOk; return; }
      if (slot == 111) {  // Flush (was 109=CSGetConstantBuffers)
        if (!g_flush.load()) milestone_note("flush"); else g_flush++;
        c.gpr[RAX]=kSOk; return;
      }
      if (slot == 112) { c.gpr[RAX]=0; return; }  // GetType immediate
      if (slot == 113) { c.gpr[RAX]=0; return; }  // GetContextFlags
      if (slot == 114) {  // FinishCommandList(restore, ppCommandList)
        if (!c.gpr[8]) { c.gpr[RAX]=kEInvalidArg; return; }
        uint64_t cl=make_object(c,kChild);
        if (!cl) { c.gpr[RAX]=kEFail; return; }
        guest_write(c,cl+16,device);
        if (!write_out(c,c.gpr[8],cl,"FinishCommandList pp")) {
          c.gpr[RAX]=kEInvalidArg; return; }
        c.gpr[RAX]=kSOk; return;
      }
      if (slot==12||slot==13||slot==20||slot==21||slot==38||slot==39||
          slot==40||slot==41||slot==42) {  // all Draw*/Dispatch variants
        uint64_t d=g_draw.load();
        if (!d) { milestone_note("draw");
          std::lock_guard<std::mutex> lk(g_ctx_m); CtxState& st=ctx_state(self);
          std::fprintf(stderr,"checkpoint d3d11 first_draw slot=%d rdx=0x%llx r8=0x%llx r9=0x%llx om_rtv0=0x%llx dsv=0x%llx viewports=%u ia_layout=0x%llx vs=0x%llx ps=0x%llx topology=%u\n",
            slot,(unsigned long long)c.gpr[RDX],(unsigned long long)c.gpr[8],
            (unsigned long long)c.gpr[9],(unsigned long long)st.rtv[0],
            (unsigned long long)st.dsv,st.num_viewports,
            (unsigned long long)st.ia_layout,(unsigned long long)st.shader[0],
            (unsigned long long)st.shader[1],st.topology);
        } else { g_draw++; if((d+1)%1000==0) milestone_print("draw"); }
      }
      if (slot>=50 && slot<=53) {  // Clear RTV/UAVUint/UAVFloat/DSV
        if (!g_clear.load()) milestone_note("clear"); else g_clear++;
      }
      // Remaining context methods: void state/draw, accept no-op
      // until Vulkan backend records them; never E_NOTIMPL for void ABI.
      c.gpr[RAX] = kSOk; return;
    }
    case kChild: {
      // Child slot meaning depends on creation slot (field 212):
      // resource 3-6: 7 GetType 8 SetEvictionPriority
      //   9 GetEvictionPriority 10 GetDesc
      // view 7-10: 7 GetResource 8 GetDesc
      // state/query 20-26: 7 GetDesc. Shader/layout/linkage: none.
      // (Old code: slot8 always GetDesc memcpy + slot7 GetType
      // never wrote dimension -- guest read uninitialized/UNKNOWN.)
      uint32_t cslot = field32(c, self, 212);
      if (slot == 3) {  // ID3D11DeviceChild::GetDevice
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 4 && slot <= 6) {
        c.gpr[RAX] = private_data(c, self, slot == 4); return;
      }
      auto copy_desc = [&](uint32_t size) {
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], size)) {
          c.gpr[RAX] = kEInvalidArg; return; }
        std::memcpy(guest_ptr(c,c.gpr[RDX]), guest_ptr(c,self+128), size);
        c.gpr[RAX] = kSOk;
      };
      if (cslot >= 3 && cslot <= 6) {  // ID3D11Resource
        if (slot == 7) {  // GetType(pResourceDimension)
          if (!c.gpr[RDX]) { c.gpr[RAX]=kEInvalidArg; return; }
          guest_write(c, c.gpr[RDX], cslot-2);  // BUFFER1 TEX1D2 2D3 3D4
          c.gpr[RAX]=kSOk; return;
        }
        if (slot == 8) { set_field32(c,self,216,(uint32_t)c.gpr[RDX]);
                         c.gpr[RAX]=kSOk; return; }  // SetEvictionPriority
        if (slot == 9) { c.gpr[RAX]=field32(c,self,216); return; }
        if (slot == 10) {  // GetDesc: Buffer24 Tex1D32 Tex2D44 Tex3D40
          copy_desc(cslot==3?24:cslot==4?32:cslot==5?44:40); return; }
      } else if (cslot >= 7 && cslot <= 10) {  // view
        if (slot == 7) {  // GetResource
          uint64_t parent = 0; guest_read(c, self + 192, parent);
          if (!c.gpr[RDX]) { c.gpr[RAX]=kEInvalidArg; return; }
          if (parent) add_ref(c, parent);
          guest_write(c, c.gpr[RDX], parent);
          c.gpr[RAX] = kSOk; return;
        }
        if (slot == 8) { copy_desc(40); return; }  // view GetDesc
      } else if ((cslot >= 20 && cslot <= 26) || cslot==45 || cslot==46 ||
                 cslot==56 || cslot==60) {
        if (slot == 7) { copy_desc(cslot==21||cslot==23?52:cslot==22||cslot==46||cslot==56?40:cslot>=24&&cslot!=45?8:64); return; }
      }
      if (cslot == 67 || cslot == 68) {  // ID3D11Fence (7-10 after DeviceChild)
        uint64_t completed = 0; guest_read(c, self + 232, completed);
        if (slot == 8) { c.gpr[RAX] = completed; return; }
        if (slot == 9) {  // SetEventOnCompletion(value, event)
          if (!c.gpr[8]) { c.gpr[RAX] = kEInvalidArg; return; }
          if (completed >= c.gpr[RDX]) signal_event_handle(c.gpr[8]);
          else {
            guest_write(c, self + 240, c.gpr[RDX]);
            guest_write(c, self + 248, c.gpr[8]);
          }
          std::fprintf(stderr,
              "checkpoint d3d11 fence SetEventOnCompletion value=%llu "
              "completed=%llu event=0x%llx\n",
              (unsigned long long)c.gpr[RDX],
              (unsigned long long)completed,
              (unsigned long long)c.gpr[8]);
          c.gpr[RAX] = kSOk; return;
        }
        if (slot == 10) {  // Signal(value)
          if (c.gpr[RDX] > completed) {
            completed = c.gpr[RDX];
            guest_write(c, self + 232, completed);
          }
          uint64_t pv = 0, pev = 0;
          guest_read(c, self + 240, pv); guest_read(c, self + 248, pev);
          if (pev && completed >= pv) {
            signal_event_handle(pev);
            guest_write(c, self + 248, (uint64_t)0);
          }
          c.gpr[RAX] = kSOk; return;
        }
        if (slot == 7) {  // CreateSharedHandle: no sharing, honest fail
          c.gpr[RAX] = kENotImpl; return;
        }
      }
      std::fprintf(stderr,"checkpoint d3d11 child create_slot=%u slot=%d E_NOTIMPL\n",
                   cslot, slot);
      c.gpr[RAX] = kENotImpl; return;
    }
    case kDxgiDevice: {
      // IDXGIDevice: 3-6 DXGIObject, 7 GetAdapter, 8 CreateSurface,
      // 9 QueryResourceResidency, 10/11 GPU thread priority.
      if (slot == 7) {
        if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t ad = make_adapter(c);
        if (!ad) { c.gpr[RAX] = kEFail; return; }
        if (!write_out(c, c.gpr[RDX], ad, "GetAdapter pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi GetAdapter adapter=0x%llx\n",
                     (unsigned long long)ad);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 6) { c.gpr[RAX] = get_parent(c, kind); return; }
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
      // Device1: 12 SetMaximumFrameLatency 13 GetMaximumFrameLatency
      // (real store; likely the call after QI IDXGIDevice1).
      // Device2: 14 OfferResources 15 ReclaimResources 16
      // EnqueueSetEvent. Device3: 17 Trim. Device4: 18
      // OfferResources1 19 ReclaimResources1.
      if (slot == 12) {
        set_field32(c, self, 216, (uint32_t)c.gpr[RDX]);
        std::fprintf(stderr, "checkpoint dxgi SetMaximumFrameLatency=%u\n",
                     (uint32_t)c.gpr[RDX]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 13) {
        uint32_t v = field32(c, self, 216);
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], v ? v : 1);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 15 || slot == 19) {  // ReclaimResources[1]: all reclaimed
        uint64_t p = slot == 15 ? c.gpr[9] : 0;
        if (slot == 19) guest_read(c, c.gpr[RSP] + 0x28, p);
        if (p && guest_range(c, p, 4))
          std::memset(c.mem + p, 0, 4 * (size_t)(uint32_t)c.gpr[8]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 16) {  // EnqueueSetEvent(event): work is synchronous
        bool ok = c.gpr[RDX] && signal_event_handle(c.gpr[RDX]);
        static std::atomic<int> logs{0};
        if (logs.fetch_add(1) < 16)
          std::fprintf(stderr,
              "checkpoint dxgi EnqueueSetEvent event=0x%llx signaled=%d\n",
              (unsigned long long)c.gpr[RDX], (int)ok);
        c.gpr[RAX] = ok ? kSOk : kEInvalidArg; return;
      }
      if (slot == 14 || slot == 17 || slot == 18) {
        c.gpr[RAX] = kSOk; return;  // Offer/Trim/Offer1 void-ish
      }
      break;  // 3-5 private data below
    }
    case kOutput: {
      // IDXGIOutput: 7 GetDesc 8 GetDisplayModeList 9
      // FindClosestMatchingMode 10 WaitForVBlank 11/12 ownership
      // 13-15 gamma 16/17 display surface 18 GetFrameStatistics.
      // Output1: 19/20 mode list1 21 surface data1 22 DuplicateOutput.
      if (slot == 6) { c.gpr[RAX] = get_parent(c, kind); return; }
      if (slot >= 3 && slot <= 5) {
        c.gpr[RAX] = slot == 4 ? kENotImpl : private_data(c, self, slot == 5);
        return;
      }
      if (slot == 7) {  // DXGI_OUTPUT_DESC (96B)
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], 96)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::memset(guest_ptr(c, c.gpr[RDX]), 0, 96);
        const char* name = "\\.\\DISPLAY1";
        for (size_t i = 0; name[i]; i++)
          guest_write(c, c.gpr[RDX] + i * 2, (uint16_t)name[i]);
        guest_write(c, c.gpr[RDX] + 72, (uint32_t)1920);  // right
        guest_write(c, c.gpr[RDX] + 76, (uint32_t)1080);  // bottom
        guest_write(c, c.gpr[RDX] + 80, (uint32_t)1);     // attached
        std::fprintf(stderr, "checkpoint dxgi Output GetDesc 1920x1080 attached=1\n");
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 8 || slot == 19) {  // GetDisplayModeList[1]
        // Full mode list, not one 1920x1080: an engine enumerating
        // modes to match its config resolution (window was
        // 1922x1114) and finding no match is a silent-shutdown
        // candidate with com_fails=0. Respect caller capacity:
        // *pNumModes in = capacity, out = total available.
        uint64_t pnum = slot == 8 ? c.gpr[9] : 0;
        uint64_t pdesc = 0;
        if (slot == 19) { guest_read(c, c.gpr[RSP] + 0x28, pnum);
                          guest_read(c, c.gpr[RSP] + 0x30, pdesc); }
        else guest_read(c, c.gpr[RSP] + 0x28, pdesc);
        if (!pnum) { c.gpr[RAX] = kEInvalidArg; return; }
        uint32_t fmt = (uint32_t)c.gpr[RDX];
        static const uint32_t kRes[][2] = {
          {640,480},{800,600},{1024,768},{1280,720},{1280,800},
          {1366,768},{1600,900},{1680,1050},{1920,1080},{1920,1200},
          {2560,1080},{2560,1440},{3440,1440},{3840,2160}};
        static const uint32_t kRef[] = {60, 120};
        const uint32_t total = (uint32_t)(sizeof kRes/sizeof kRes[0]) * 2;
        uint32_t want = 0; guest_read(c, pnum, want);
        guest_write(c, pnum, total);
        if (pdesc && want) {
          // Stride bug (device 2026-12-27 timeout 450s dispatch
          // frozen 11.35M after gate batch): DXGI_MODE_DESC is
          // 28 bytes, MODE_DESC1 is 32 (Stereo). Writing 28 modes
          // at 32-byte stride into a 28*want guest buffer overran
          // it by 4*fill bytes -- heap corruption, guest spin.
          const uint32_t stride = slot == 19 ? 32 : 28;
          uint32_t fill = want < total ? want : total;
          for (uint32_t i = 0; i < fill; i++) {
            uint64_t d = pdesc + (uint64_t)i * stride;
            if (!guest_range(c, d, stride)) break;
            std::memset(guest_ptr(c, d), 0, stride);
            guest_write(c, d, kRes[i/2][0]);
            guest_write(c, d + 4, kRes[i/2][1]);
            guest_write(c, d + 8, kRef[i%2]);  // refresh num
            guest_write(c, d + 12, (uint32_t)1);
            guest_write(c, d + 16, fmt ? fmt : (uint32_t)28);
            // ScanlineOrdering=0, Scaling=0 (unspecified)
          }
        }
        std::fprintf(stderr,
          "checkpoint dxgi GetDisplayModeList fmt=%u total=%u want=%u\n",
          fmt, total, want);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 9 || slot == 20) {  // closest mode = requested, logged
        uint64_t dst = slot == 9 ? c.gpr[8] : c.gpr[9];
        const uint32_t msz = slot == 20 ? 32 : 28;  // DESC1 vs DESC
        if (dst && c.gpr[RDX] && guest_range(c, dst, msz) &&
            guest_range(c, c.gpr[RDX], msz))
          std::memcpy(guest_ptr(c, dst), guest_ptr(c, c.gpr[RDX]), msz);
        c.gpr[RAX] = dst ? kSOk : kEInvalidArg; return;
      }
      if (slot == 10 || slot == 11 || slot == 12 || slot == 14) {
        c.gpr[RAX] = kSOk; return;  // vblank/ownership/gamma set
      }
      if (slot == 13 || slot == 15 || slot == 18) {
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 32))
          std::memset(guest_ptr(c, c.gpr[RDX]), 0, 32);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      std::fprintf(stderr, "checkpoint dxgi Output slot=%d E_NOTIMPL\n", slot);
      c.gpr[RAX] = kENotImpl; return;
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
    case kMultithread: {
      // 3 Enter 4 Leave 5 SetMultithreadProtected 6
      // GetMultithreadProtected; state stored on the device (+220)
      // so every wrapper QI sees the same value.
      if (slot == 3 || slot == 4) { c.gpr[RAX] = kSOk; return; }
      if (slot == 5) {
        uint32_t old = device ? field32(c, device, 220) : 0;
        if (device) set_field32(c, device, 220, c.gpr[RDX] ? 1 : 0);
        c.gpr[RAX] = old; return;
      }
      if (slot == 6) {
        c.gpr[RAX] = device ? field32(c, device, 220) : 0; return;
      }
      c.gpr[RAX] = kENotImpl; return;
    }
    case kDebug: {
      // IDXGIDebug 3 ReportLiveObjects; Debug1 4/5 leak tracking
      // on/off, 6 IsLeakTrackingEnabled. ID3D11Debug/InfoQueue share
      // this object; extra slots honest E_NOTIMPL logged.
      if (slot == 3 || slot == 4 || slot == 5) { c.gpr[RAX] = kSOk; return; }
      if (slot == 6) { c.gpr[RAX] = 0; return; }
      std::fprintf(stderr, "checkpoint dxgi Debug slot=%d E_NOTIMPL\n", slot);
      c.gpr[RAX] = kENotImpl; return;
    }
    default: break;
  }
  if (slot >= 3 && slot <= 6 && kind != kDevice && kind != kContext) {
    // IDXGIObject private-data slots (3 set,4 set-interface,5 get,6 parent)
    if (slot == 6) { c.gpr[RAX] = get_parent(c, kind); return; }
    if (slot == 4) { c.gpr[RAX] = kENotImpl; return; }
    c.gpr[RAX] = private_data(c, self, slot == 5); return;
  }
  c.gpr[RAX] = kENotImpl;
}
const char* com_slot_name(uint32_t kind, int slot) {
  // Verified vtable maps: Device Create* 3-28 (3 Buffer 4 Tex1D
  // 5 Tex2D 6 Tex3D 7 SRV 8 UAV 9 RTV 10 DSV 11 InputLayout
  // 12-18 shaders 19 ClassLinkage 20-23 states 24 Query
  // 25 Predicate 26 Counter 27 DeferredContext 28 OpenShared),
  // Context 3-112, SwapChain 7 GetDevice 8 Present 9 GetBuffer
  // 12 GetDesc 13 ResizeBuffers 18 GetDesc1 22 Present1.
  if (kind == kContext) {
    static const char* n[] = {"QI","AddRef","Release","GetDevice","GetPrivateData","SetPrivateData","SetPrivateDataInterface","VSSetConstantBuffers","PSSetShaderResources","PSSetShader","PSSetSamplers","VSSetShader","DrawIndexed","Draw","Map","Unmap","PSSetConstantBuffers","IASetInputLayout","IASetVertexBuffers","IASetIndexBuffer","DrawIndexedInstanced","DrawInstanced","GSSetConstantBuffers","GSSetShader","IASetPrimitiveTopology","VSSetShaderResources","VSSetSamplers","Begin","End","GetData","SetPredication","GSSetShaderResources","GSSetSamplers","OMSetRenderTargets","OMSetRenderTargetsAndUAV","OMSetBlendState","OMSetDepthStencilState","SOSetTargets","DrawAuto","DrawIndexedInstancedIndirect","DrawInstancedIndirect","Dispatch","DispatchIndirect","RSSetState","RSSetViewports","RSSetScissorRects","CopySubresourceRegion","CopyResource","UpdateSubresource","CopyStructureCount","ClearRenderTargetView","ClearUAVUint","ClearUAVFloat","ClearDepthStencilView","GenerateMips","SetResourceMinLOD","GetResourceMinLOD","ResolveSubresource","ExecuteCommandList","HSSetShaderResources","HSSetShader","HSSetSamplers","HSSetConstantBuffers","DSSetShaderResources","DSSetShader","DSSetSamplers","DSSetConstantBuffers","CSSetShaderResources","CSSetUAV","CSSetShader","CSSetSamplers","CSSetConstantBuffers","VSGetConstantBuffers","PSGetShaderResources","PSGetShader","PSGetSamplers","VSGetShader","PSGetConstantBuffers","IAGetInputLayout","IAGetVertexBuffers","IAGetIndexBuffer","GSGetConstantBuffers","GSGetShader","IAGetPrimitiveTopology","VSGetShaderResources","VSGetSamplers","GetPredication","GSGetShaderResources","GSGetSamplers","OMGetRenderTargets","OMGetRenderTargetsAndUAV","OMGetBlendState","OMGetDepthStencilState","SOGetTargets","RSGetState","RSGetViewports","RSGetScissorRects","HSGetShaderResources","HSGetShader","HSGetSamplers","HSGetConstantBuffers","DSGetShaderResources","DSGetShader","DSGetSamplers","DSGetConstantBuffers","CSGetShaderResources","CSGetUAV","CSGetShader","CSGetSamplers","CSGetConstantBuffers","ClearState","Flush","GetType","GetContextFlags","FinishCommandList"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "ContextExt";
  }
  if (kind == kDevice) {
    static const char* n[] = {"QI","AddRef","Release","CreateBuffer","CreateTexture1D","CreateTexture2D","CreateTexture3D","CreateShaderResourceView","CreateUnorderedAccessView","CreateRenderTargetView","CreateDepthStencilView","CreateInputLayout","CreateVertexShader","CreateGeometryShader","CreateGeometryShaderWithStreamOutput","CreatePixelShader","CreateHullShader","CreateDomainShader","CreateComputeShader","CreateClassLinkage","CreateBlendState","CreateDepthStencilState","CreateRasterizerState","CreateSamplerState","CreateQuery","CreatePredicate","CreateCounter","CreateDeferredContext","OpenSharedResource","CheckFormatSupport","CheckMultisampleQualityLevels","CheckCounterInfo","CheckCounter","CheckFeatureSupport","GetPrivateData","SetPrivateData","SetPrivateDataInterface","GetFeatureLevel","GetCreationFlags","GetDeviceRemovedReason","GetImmediateContext","SetExceptionMode","GetExceptionMode","GetImmediateContext1","CreateDeferredContext1","CreateBlendState1","CreateRasterizerState1","CreateDeviceContextState","OpenSharedResource1","OpenSharedResourceByName","GetImmediateContext2","CreateDeferredContext2","GetResourceTiling","CheckMultisampleQualityLevels1","CreateTexture2D1","CreateTexture3D1","CreateRasterizerState2","CreateShaderResourceView1","CreateUnorderedAccessView1","CreateRenderTargetView1","CreateQuery1","GetImmediateContext3","CreateDeferredContext3","WriteToSubresource","ReadFromSubresource","RegisterDeviceRemovedEvent","UnregisterDeviceRemovedEvent","OpenSharedFence","CreateFence"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "DeviceExt";
  }
  if (kind == kSwapChain) {
    static const char* n[] = {"QI","AddRef","Release","SetPrivateData","SetPrivateDataInterface","GetPrivateData","GetParent","GetDevice","Present","GetBuffer","SetFullscreenState","GetFullscreenState","GetDesc","ResizeBuffers","ResizeTarget","GetContainingOutput","GetFrameStatistics","GetLastPresentCount","GetDesc1","GetFullscreenDesc","GetHwnd","GetCoreWindow","Present1","IsTemporaryMonoSupported","GetRestrictToOutput","SetBackgroundColor","GetBackgroundColor","SetRotation","GetRotation","SetSourceSize","GetSourceSize","SetMaximumFrameLatency","GetMaximumFrameLatency","GetFrameLatencyWaitableObject","SetMatrixTransform","GetMatrixTransform","GetCurrentBackBufferIndex","CheckColorSpaceSupport","SetColorSpace1","ResizeBuffers1","SetHDRMetaData"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "SwapChainExt";
  }
  if (kind == kChild) {
    static const char* n[] = {"QI","AddRef","Release","GetDevice","GetPrivateData","SetPrivateData","SetPrivateDataInterface","Child7","Child8","Child9","Child10"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "ChildExt";
  }
  return "COM";
}
void com_dispatch(GuestCtx& c, int slot) {
  uint64_t self=c.gpr[RCX], rdx=c.gpr[RDX], r8=c.gpr[8], r9=c.gpr[9];
  uint32_t kind = guest_range(c,self,160) ? field32(c,self,12) : 0;
  com_dispatch_inner(c, slot);
  if (kind == kChild && guest_range(c,self,228)) {
    // Name by creation slot: Tex2D.GetDesc / SRV.GetDesc etc.
    static thread_local char buf[40];
    uint32_t cs = field32(c,self,212);
    const char* what = slot==7?(cs>=7&&cs<=10?"GetResource":cs>=3&&cs<=6?"GetType":"GetDesc")
      : slot==8?(cs>=7&&cs<=10?"GetDesc":"SetEvictionPriority")
      : slot==9?"GetEvictionPriority" : slot==10?"GetDesc" : com_slot_name(kind,slot);
    std::snprintf(buf,sizeof buf,"%s.%s",cs>=3&&cs<=68?com_slot_name(kDevice,(int)cs)+6:"Child",what);
    post_rtv_note(buf, kind, slot, rdx, r8, r9, c.gpr[RAX]);
    com_fail_note(buf, kind, slot, rdx, r8, r9, c.gpr[RAX]);
  } else {
    post_rtv_note(com_slot_name(kind,slot), kind, slot, rdx, r8, r9, c.gpr[RAX]);
    com_fail_note(com_slot_name(kind,slot), kind, slot, rdx, r8, r9, c.gpr[RAX]);
  }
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
    log_iid("E_NOINTERFACE factory", kFactory, g);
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
  ensure_thunks();
  Guid g{};
  if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
    c.gpr[RAX] = kEInvalidArg; return;
  }
  if (!iid_allowed(kDebug, g)) {
    guest_write(c, c.gpr[8], (uint64_t)0);
    log_iid("E_NOINTERFACE debug", kDebug, g);
    c.gpr[RAX] = kENoInterface; return;
  }
  uint64_t dbg = make_object(c, kDebug);
  if (!dbg) { c.gpr[RAX] = kEFail; return; }
  guest_write(c, c.gpr[8], dbg);
  std::fprintf(stderr, "checkpoint dxgi DXGIGetDebugInterface1 dbg=0x%llx\n",
               (unsigned long long)dbg);
  c.gpr[RAX] = kSOk;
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
  milestone_note(sc ? "swapchain_and_device" : "device_create");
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
uint64_t make_blob(GuestCtx& c, uint64_t src, uint64_t len) {
  uint64_t blob = make_object(c, kBlob);
  uint64_t backing = alloc_guest(c, len ? len : 1);
  if (!blob || !backing) return 0;
  if (src && len && guest_range(c, src, len))
    std::memcpy(guest_ptr(c, backing), guest_ptr(c, src), (size_t)len);
  guest_write(c, blob + 24, backing);
  guest_write(c, blob + 200, len);
  return blob;
}
void s_d3d_compile(GuestCtx& c) {
  // DXBC container input: accept + store verbatim in a blob (real,
  // no compilation claimed). HLSL source: no compiler yet, honest
  // E_NOTIMPL + error blob, entry/target logged.
  ensure_thunks();
  uint64_t pp_code = stack_arg(c, 5), pp_err = stack_arg(c, 6);
  if (pp_code) guest_write(c, pp_code, (uint64_t)0);
  if (pp_err) guest_write(c, pp_err, (uint64_t)0);
  uint32_t magic = 0;
  if (c.gpr[RCX] && c.gpr[RDX] >= 4) guest_read(c, c.gpr[RCX], magic);
  if (magic == 0x43425844u && pp_code) {  // 'DXBC'
    uint64_t blob = make_blob(c, c.gpr[RCX], c.gpr[RDX]);
    if (!blob) { c.gpr[RAX] = kEFail; return; }
    guest_write(c, pp_code, blob);
    std::fprintf(stderr, "checkpoint d3d11 D3DCompile DXBC stored len=%llu\n",
                 (unsigned long long)c.gpr[RDX]);
    milestone_note("compile_dxbc");
    c.gpr[RAX] = kSOk; return;
  }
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
  if (pp_err) {
    const char* msg = "HLSL compilation not implemented in recomp runtime";
    uint64_t eb = make_blob(c, 0, std::strlen(msg) + 1);
    if (eb) { uint64_t bp=0; guest_read(c, eb+24, bp);
      if (bp) std::memcpy(guest_ptr(c,bp), msg, std::strlen(msg)+1);
      guest_write(c, pp_err, eb); }
  }
  std::fprintf(stderr, "checkpoint d3d11 D3DCompile E_NOTIMPL entry=%s target=%s len=%llu\n",
               entry, target, (unsigned long long)c.gpr[RDX]);
  milestone_note("compile_fail");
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
  register_shim("d3dcompiler_47.dll", "D3DCompile2", s_d3d_compile);
  for (const char* dll : {"d3dcompiler_43.dll","d3dcompiler_46.dll"}) {
    register_shim(dll, "D3DCompile", s_d3d_compile);
    register_shim(dll, "D3DCreateBlob", s_d3d_create_blob);
  }
}
}  // namespace dmc5rt

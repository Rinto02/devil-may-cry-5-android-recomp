// Step 4 COM bridge host test: mock DXVK backend (host vtables,
// host wchar_t layout) behind the guest COM wrappers. Proves wrap
// identity, EnumAdapters/GetDesc WCHAR translation with canary,
// CreateDeviceAndSwapChain, GetBuffer wrap, Present accounting,
// context draw = honest E_NOTIMPL (next step), Release.
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/com_bridge.h"
#include <cstdio>
#include <cstring>
#include <cwchar>
using namespace dmc5rt;
static GuestCtx ctx;
static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
  std::printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

struct HostObj { void** vt; int refs; int id; };
static void* g_vts[8][64];
static HostObj g_factory, g_adapter, g_output, g_device, g_context,
    g_swap, g_tex;
static int g_present_calls = 0;
static uint64_t h_qi(void* self, void* riid, void** ppv) {
  (void)riid; *ppv = self; ((HostObj*)self)->refs++; return 0;
}
static uint64_t h_addref(void* self) { return ++((HostObj*)self)->refs; }
static uint64_t h_release(void* self) { return --((HostObj*)self)->refs; }
static uint64_t h_enum_adapters(void*, uint64_t idx, void** pp) {
  if (idx) { *pp = nullptr; return 0x887A0002u; }
  g_adapter.refs++; *pp = &g_adapter; return 0;
}
static uint64_t h_enum_outputs(void*, uint64_t idx, void** pp) {
  if (idx) { *pp = nullptr; return 0x887A0002u; }
  g_output.refs++; *pp = &g_output; return 0;
}
// Host-layout DXGI_ADAPTER_DESC1: wchar_t name (4B here).
static uint64_t h_adapter_desc(void*, uint8_t* d) {
  std::memset(d, 0, 600);
  const wchar_t* n = L"Adreno 825 (mock)";
  std::memcpy(d, n, (wcslen(n) + 1) * sizeof(wchar_t));
  size_t nb = 128 * sizeof(wchar_t);
  auto w32 = [&](size_t o, uint32_t v) { std::memcpy(d + o, &v, 4); };
  auto w64 = [&](size_t o, uint64_t v) { std::memcpy(d + o, &v, 8); };
  w32(nb, 0x5143); w32(nb + 4, 0x8250); w32(nb + 12, 7);
  size_t mem = (nb + 16 + 7) & ~size_t(7);
  w64(mem, 4ull << 30); w64(mem + 16, 2ull << 30);
  w64(mem + 24, 0x1234); w32(mem + 32, 0);  // luid, flags
  return 0;
}
static uint64_t h_output_desc(void*, uint8_t* d) {
  std::memset(d, 0, 256);
  const wchar_t* n = L"\\\\.\\DISPLAY1";
  std::memcpy(d, n, (wcslen(n) + 1) * sizeof(wchar_t));
  size_t nb = 32 * sizeof(wchar_t);
  auto w32 = [&](size_t o, uint32_t v) { std::memcpy(d + o, &v, 4); };
  w32(nb + 8, 1920); w32(nb + 12, 1080); w32(nb + 16, 1);
  return 0;
}
static uint64_t h_present(void*, uint64_t, uint64_t) {
  g_present_calls++; return 0;
}
static uint64_t h_getbuffer(void*, uint64_t, void*, void** pp) {
  g_tex.refs++; *pp = &g_tex; return 0;
}
static uint64_t mock_factory1(void*, void** pp) {
  g_factory.refs++; *pp = &g_factory; return 0;
}
static uint64_t mock_create_swap(void*, uint64_t, uint64_t, uint64_t,
                                 uint64_t, uint64_t, uint64_t,
                                 void* desc, void** pp_swap, void** pp_dev,
                                 uint32_t* level, void** pp_ctx) {
  // Desc OutputWindow must already be host-patched (0 = no window
  // in host test, guest hwnd was 0 too).
  uint64_t hwnd; std::memcpy(&hwnd, (uint8_t*)desc + 48, 8);
  if (hwnd != 0) return 0x80004005u;
  g_swap.refs++; g_device.refs++; g_context.refs++;
  *pp_swap = &g_swap; *pp_dev = &g_device; *pp_ctx = &g_context;
  *level = 0xb000; return 0;
}
static void init_obj(HostObj& o, int vti, int id) {
  o.vt = g_vts[vti]; o.refs = 1; o.id = id;
  for (int i = 0; i < 64; i++) g_vts[vti][i] = (void*)&h_qi;
  g_vts[vti][0] = (void*)&h_qi;
  g_vts[vti][1] = (void*)&h_addref;
  g_vts[vti][2] = (void*)&h_release;
}
enum : uint64_t { A=0x2000,B=0x3000,C=0x4000,D=0x5000,E=0x6000,F=0x7000,
                  G=0x9000 };
static void stack(int i, uint64_t v) {
  guest_write(ctx, ctx.gpr[RSP] + 0x28 + i * 8, v);
}
static uint64_t call(const char* dll, const char* name, uint64_t a=0,
                     uint64_t b=0, uint64_t c=0, uint64_t d=0) {
  ShimFn fn = find_shim(dll, name);
  if (!fn) { checks++; fails++; std::printf("FAIL missing %s\n", name);
             return 0; }
  ctx.gpr[RCX]=a; ctx.gpr[RDX]=b; ctx.gpr[8]=c; ctx.gpr[9]=d; fn(ctx);
  return ctx.gpr[RAX];
}
static uint64_t com_call(uint64_t obj, int slot, uint64_t a=0, uint64_t b=0,
                         uint64_t c=0, uint64_t d=0) {
  uint64_t vt=0; guest_read(ctx,obj,vt);
  uint64_t target=0; guest_read(ctx,vt+slot*8,target);
  GuestFn fn=find_guest_fn(target);
  if(!fn){ checks++; fails++; std::printf("FAIL com slot %d\n",slot);
           return 0; }
  ctx.gpr[RCX]=obj; ctx.gpr[RDX]=a; ctx.gpr[8]=b; ctx.gpr[9]=c;
  stack(0,d); fn(ctx); return ctx.gpr[RAX];
}
static void put_guid(uint64_t at, uint32_t d1, uint16_t d2, uint16_t d3,
                     const uint8_t d4[8]) {
  guest_write(ctx,at,d1); guest_write(ctx,at+4,d2); guest_write(ctx,at+6,d3);
  std::memcpy(ctx.mem+at+8,d4,8);
}
int main() {
  if (!guest_init(ctx, 8<<20)) return 1;
  ctx.image_base = 0x140000000ull; ctx.gpr[RSP] = 0x8000;
  register_win32_shims();
  init_obj(g_factory,0,1); init_obj(g_adapter,1,2); init_obj(g_output,2,3);
  init_obj(g_device,3,4); init_obj(g_context,4,5); init_obj(g_swap,5,6);
  init_obj(g_tex,6,7);
  g_vts[0][7] = (void*)&h_enum_adapters;
  g_vts[1][7] = (void*)&h_enum_outputs;
  g_vts[1][8] = g_vts[1][10] = g_vts[1][11] = g_vts[1][18] =
      (void*)&h_adapter_desc;
  g_vts[2][7] = (void*)&h_output_desc;
  g_vts[5][8] = (void*)&h_present;
  g_vts[5][9] = (void*)&h_getbuffer;
  DxvkBackendFns be{};
  be.create_dxgi_factory1 = (void*)&mock_factory1;
  be.create_device_and_swapchain = (void*)&mock_create_swap;
  com_bridge_set_backend_for_test(&be);
  CHECK(dxvk_bridge_enabled());

  const uint8_t f1d4[8]={0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87};
  put_guid(A,0x770aae78,0xf26f,0x4dba,f1d4);  // IID_IDXGIFactory1
  CHECK(call("dxgi.dll","CreateDXGIFactory1",A,E)==0);
  uint64_t factory=0; guest_read(ctx,E,factory); CHECK(factory!=0);
  CHECK(com_bridge_host_ptr(ctx,factory)==&g_factory);
  CHECK(com_call(factory,7,0,F)==0);          // EnumAdapters(0)
  uint64_t adapter=0; guest_read(ctx,F,adapter); CHECK(adapter!=0);
  CHECK(com_call(factory,7,0,F)==0);          // identity: same wrapper
  uint64_t adapter2=0; guest_read(ctx,F,adapter2); CHECK(adapter2==adapter);
  CHECK(com_call(factory,7,1,F)==0x887A0002u);
  // GetDesc1 WCHAR translation + canary past guest struct (312B).
  std::memset(ctx.mem+G,0xA5,1024);
  CHECK(com_call(adapter,10,G)==0);
  uint16_t ch=0; guest_read(ctx,G,ch); CHECK(ch=='A');
  guest_read(ctx,G+2*7,ch); CHECK(ch=='8');
  uint32_t vendor=0; guest_read(ctx,G+256,vendor); CHECK(vendor==0x5143);
  uint64_t vram=0; guest_read(ctx,G+272,vram); CHECK(vram==(4ull<<30));
  uint64_t luid=0; guest_read(ctx,G+296,luid); CHECK(luid==0x1234);
  CHECK(ctx.mem[G+312]==0xA5 && ctx.mem[G+400]==0xA5);  // no overwrite
  // EnumOutputs + output desc.
  CHECK(com_call(adapter,7,0,F)==0);
  uint64_t output=0; guest_read(ctx,F,output); CHECK(output!=0);
  std::memset(ctx.mem+G,0xA5,512);
  CHECK(com_call(output,7,G)==0);
  guest_read(ctx,G,ch); CHECK(ch=='\\');
  uint32_t right=0; guest_read(ctx,G+72,right); CHECK(right==1920);
  CHECK(ctx.mem[G+96]==0xA5);
  // CreateDeviceAndSwapChain (guest hwnd 0 in desc).
  std::memset(ctx.mem+A,0,72);
  guest_write(ctx,A,(uint32_t)1920); guest_write(ctx,A+4,(uint32_t)1080);
  guest_write(ctx,B,(uint32_t)0xb000);
  stack(0,B); stack(1,1); stack(2,7); stack(3,A);
  stack(4,C); stack(5,D); stack(6,E); stack(7,F);
  CHECK(call("d3d11.dll","D3D11CreateDeviceAndSwapChain",0,1,0,0)==0);
  uint64_t swap=0, device=0, context=0; uint32_t level=0;
  guest_read(ctx,C,swap); guest_read(ctx,D,device);
  guest_read(ctx,E,level); guest_read(ctx,F,context);
  CHECK(swap && device && context && level==0xb000);
  CHECK(com_bridge_host_ptr(ctx,device)==&g_device);
  // GetBuffer wraps backbuffer; Present forwards.
  const uint8_t t2d4[8]={0xb4,0x7b,0x5e,0x45,0x02,0x6a,0x86,0x2d};
  put_guid(A,0x6f15aaf2,0xd208,0x4e89,t2d4);  // IID_ID3D11Texture2D
  CHECK(com_call(swap,9,0,A,F)==0);
  uint64_t bb=0; guest_read(ctx,F,bb); CHECK(bb!=0);
  CHECK(com_bridge_host_ptr(ctx,bb)==&g_tex);
  CHECK(com_call(swap,8,1,0)==0 && g_present_calls==1);
  // Context draw/state: next step, honest E_NOTIMPL not fake success.
  CHECK(com_call(context,13,3,0)==0x80004001u);
  // QI on bridged device returns a wrapper (same host object).
  const uint8_t devd4[8]={0x88,0xfc,0x6c,0x57,0xc2,0x20,0x32,0x9d};
  // IID_ID3D11Device db6f6ddb-ac77-4e88-8253-819df9bbf140 approx not
  // needed: QI kind falls back child, host ptr still checked.
  put_guid(A,0xdb6f6ddb,0xac77,0x4e88,devd4);
  CHECK(com_call(device,0,A,F)==0);
  uint64_t qi=0; guest_read(ctx,F,qi); CHECK(qi!=0);
  CHECK(com_bridge_host_ptr(ctx,qi)==&g_device);
  // Release forwards to host.
  int before = g_swap.refs;
  com_call(swap,2); CHECK(g_swap.refs==before-1);
  // Wwise gate: XAudio2_9 LoadLibrary succeeds (Win10 reported).
  const char* xa = "XAudio2_9.dll";
  std::memcpy(ctx.mem+A, xa, std::strlen(xa)+1);
  CHECK(call("kernel32.dll","LoadLibraryA",A)!=0);
  com_bridge_set_backend_for_test(nullptr);
  std::printf("com_bridge checks=%d fails=%d\n", checks, fails);
  return fails ? 1 : 0;
}

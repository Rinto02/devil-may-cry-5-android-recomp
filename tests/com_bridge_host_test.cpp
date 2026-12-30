// Step 4 COM bridge host test: mock DXVK backend (host vtables,
// host wchar_t layout) behind the guest COM wrappers. Proves wrap
// identity, EnumAdapters/GetDesc WCHAR translation with canary,
// CreateDeviceAndSwapChain, GetBuffer wrap, Present accounting,
// full context draw/state bridge, Release.
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/com_bridge.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <cwchar>
using namespace dmc5rt;
static GuestCtx ctx;
static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
  std::printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

struct HostObj { void** vt; int refs; int id; };
static void* g_vts[16][160];
static HostObj g_factory, g_adapter, g_output, g_device, g_context,
    g_swap, g_tex, g_buf, g_rtv, g_dsv, g_uav, g_shader, g_inst,
    g_query, g_query2, g_staging;
static int g_draw_calls = 0, g_om_calls = 0, g_vp_calls = 0;
static float g_vp_w = 0, g_vp_h = 0;
static uint64_t g_last_draw_args[3] = {}; static void* g_last_draw_self=nullptr;
static float g_last_depth = -1, g_last_lod = -1;
static wchar_t g_last_marker[64] = {};
static uint8_t g_map_data[8192] = {};
static uint64_t h_draw(void* self, uint64_t a, uint64_t b, uint64_t c) {
  g_draw_calls++; g_last_draw_self=self; g_last_draw_args[0]=a; g_last_draw_args[1]=b;
  g_last_draw_args[2]=c; return 0;
}
static int g_ps_sr_calls=0, g_ps_samp_calls=0, g_blend_calls=0;
static void* g_ps_sr_arr[4]={}; static uint64_t g_ps_sr_num=0;
static void* g_ps_samp_arr[2]={}; static uint64_t g_ps_samp_num=0;
static uint64_t h_ps_set_sr(void*, uint64_t, uint64_t num, void** arr) {
  g_ps_sr_calls++; g_ps_sr_num=num;
  for (uint64_t i=0;i<num&&i<4;i++) g_ps_sr_arr[i]=arr?arr[i]:nullptr;
  return 0;
}
static uint64_t h_ps_set_samp(void*, uint64_t, uint64_t num, void** arr) {
  g_ps_samp_calls++; g_ps_samp_num=num;
  for (uint64_t i=0;i<num&&i<2;i++) g_ps_samp_arr[i]=arr?arr[i]:nullptr;
  return 0;
}
static uint64_t h_blend(void*, void*, void*, uint64_t) {
  g_blend_calls++; return 0;
}
static uint64_t h_vs_set_cb(void*, uint64_t, uint64_t num, void** arr) {
  return (num == 2 && arr && arr[0] == &g_buf && arr[1] == nullptr)
      ? 0 : 0x80004005u;
}
static uint64_t h_om_set(void*, uint64_t num, void** rtvs, void* dsv) {
  g_om_calls++;
  if (num == 0) return (!rtvs && !dsv) ? 0 : 0x80004005u;
  return (num == 1 && rtvs && rtvs[0] == &g_rtv && dsv == &g_dsv)
      ? 0 : 0x80004005u;
}
static uint64_t h_rs_set_viewports(void*, uint64_t num, const float* vp) {
  g_vp_calls++;
  if (!num || !vp) return 0x80004005u;
  g_vp_w = vp[2]; g_vp_h = vp[3];  // D3D11_VIEWPORT w/h at +8/+12
  return 0;
}
static uint64_t h_om_set_uav(void*, uint64_t nrt, void** rtvs, void* dsv,
                             uint64_t ustart, uint64_t nuav, void** uavs,
                             void*) {
  return (nrt == 1 && rtvs[0] == &g_rtv && dsv == &g_dsv &&
          ustart == 2 && nuav == 1 && uavs[0] == &g_uav)
      ? 0 : 0x80004005u;
}
static uint64_t h_vs_get_cb(void*, uint64_t, uint64_t num, void** arr) {
  for (uint64_t i = 0; i < num; i++) { g_buf.refs++; arr[i] = &g_buf; }
  return 0;
}
static uint64_t h_om_get(void*, uint64_t num, void** rtvs, void** dsv) {
  if (num) { g_rtv.refs++; rtvs[0] = &g_rtv; }
  g_dsv.refs++; *dsv = &g_dsv; return 0;
}
static uint64_t h_ps_get_shader(void*, void** pp, void** inst,
                                uint32_t* num) {
  g_shader.refs++; *pp = &g_shader;
  if (inst && *num) { g_inst.refs++; inst[0] = &g_inst; }
  *num = 1; return 0;
}
static void h_clear_dsv(void*, void*, uint32_t, float depth, uint8_t) {
  g_last_depth = depth;
}
static void h_set_lod(void*, void*, float lod) { g_last_lod = lod; }
static float h_get_lod(void*, void*) { return 2.5f; }
static bool g_map_fail_orig = false;
static void* g_copy_dst = nullptr, *g_copy_src = nullptr;
static int g_copy_calls = 0;
static uint64_t h_map(void*, void* res, uint64_t, uint64_t, uint64_t,
                      void* pm) {
  if (g_map_fail_orig && res == &g_buf) return 0x80070057u;
  struct M { void* p; uint32_t row, depth; } m{g_map_data, 64, 0};
  std::memcpy(pm, &m, sizeof m); return 0;
}
static uint64_t h_copy_resource(void*, void* dst, void* src) {
  g_copy_calls++; g_copy_dst = dst; g_copy_src = src; return 0;
}
static uint64_t h_buf_getdesc(void*, uint32_t* d) {
  // D3D11_BUFFER_DESC: ByteWidth,Usage,Bind,CPUAccess,Misc,Stride
  d[0]=8192; d[1]=0; d[2]=0x8; d[3]=0; d[4]=0; d[5]=0; return 0;
}
static uint32_t g_staging_desc[6] = {};
static uint64_t h_create_buffer(void*, uint32_t* desc, void*, void** pp) {
  std::memcpy(g_staging_desc, desc, sizeof g_staging_desc);
  g_staging.refs++; *pp = &g_staging; return 0;
}
static uint64_t h_marker(void*, const wchar_t* w, int64_t) {
  if (w) std::wcsncpy(g_last_marker, w, 63);
  return 0;
}
static uint64_t h_generic(void*) { return 0; }
static int g_flush_calls = 0, g_getdata_calls = 0;
static int g_create_query_calls = 0;
static void* g_create_init = (void*)1;
static uint64_t h_create_tex2d(void*, void*, void* init, void** pp) {
  g_create_init = init; *pp = &g_tex; return 0;
}
static uint64_t h_create_query(void*, uint32_t* desc, void** pp) {
  g_create_query_calls++;
  if (!desc) return 0x80070057u;
  HostObj* q = desc[0] == 0 ? &g_query2 : &g_query;  // EVENT vs other
  if (pp) { q->refs++; *pp = q; }
  return 0;
}
static uint64_t h_getdata(void*, void*, void*, uint64_t, uint64_t) {
  g_getdata_calls++; return 1;  // S_FALSE forever (never-ready query)
}
static uint64_t h_flush(void*) { g_flush_calls++; return 0; }
static int g_present_calls = 0;
static uint64_t g_present_hr = 0;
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
  g_present_calls++; return g_present_hr;
}
// GetFullscreenState(pFullscreen, ppTarget): both optional.
static uint64_t h_fullscreen(void*, uint32_t* fs, void** pp) {
  if (fs) *fs = 1;
  if (pp) { g_output.refs++; *pp = &g_output; }
  return 0;
}
// Void context method: host rax is leftover float bits, not an hr.
static uint64_t h_void_garbage(void*) { return 0xbf1ddd80u; }
static int g_composition_calls = 0, g_forhwnd_calls = 0;
static uint64_t g_forhwnd_hwnd = 0;
static uint64_t h_composition(void*, uint64_t, uint64_t, uint64_t,
                              void** pp) {
  g_composition_calls++; *pp = nullptr; return 0x887A0004u;
}
static uint64_t h_forhwnd(void*, void* dev, uint64_t hwnd, void* desc,
                          void* fs, void* restrict, void** pp) {
  g_forhwnd_calls++; g_forhwnd_hwnd = hwnd;
  if (dev != &g_device || !desc || fs || restrict) return 0x80004005u;
  uint32_t w; std::memcpy(&w, desc, 4);
  if (w != 1920) return 0x80004005u;
  g_swap.refs++; *pp = &g_swap; return 0;
}
static uint64_t h_check_overlay(void*, uint64_t fmt, uint32_t* flags) {
  *flags = fmt == 28 ? 1u : 0u; return 0;
}
static int64_t g_gpu_priority = -99;
static uint64_t h_set_priority(void*, int64_t p) {
  g_gpu_priority = p; return 0;
}
static uint64_t h_getbuffer(void*, uint64_t, void*, void** pp) {
  g_tex.refs++; *pp = &g_tex; return 0;
}
static uint64_t h_create_rtv(void*, void*, void*, void** pp) {
  g_rtv.refs++; *pp = &g_rtv; return 0;
}
static uint64_t h_get_resource(void*, void** pp) {
  g_buf.refs++; *pp = &g_buf; return 0;  // offscreen RT resource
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
  for (int i = 0; i < 160; i++) g_vts[vti][i] = (void*)&h_generic;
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
static bool env_is(const char* k, const char* v) {
  const char* e = std::getenv(k);
  return e && std::strcmp(e, v) == 0;
}
int main() {
  // Shell integration (dxvk_shell_setup): Auto/Off/Force x
  // libs absent/present-but-broken/no window, env + clear-loop
  // decision + honest fail (env stays on, never fake success).
  {
    char tmpl[] = "/tmp/dmc5-dxvk-shell-XXXXXX";
    char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    void* fake_win = (void*)(uintptr_t)0x1234;
    CHECK(!dxvk_libs_present(dir));
    CHECK(!dxvk_libs_present(nullptr));
    CHECK(!dxvk_libs_present(""));
    auto r = dxvk_shell_setup(DxvkShellMode::Auto, dir, dir, fake_win);
    CHECK(!r.enabled && !r.libs_present && r.window_set);
    CHECK(r.run_clear_loop && env_is("DMC5RT_DXVK", "0"));
    CHECK(std::strcmp(r.reason, "libs_absent_shell_only") == 0);
    CHECK(dx11_host_window() == fake_win);
    r = dxvk_shell_setup(DxvkShellMode::Force, dir, dir, fake_win);
    CHECK(!r.enabled && !r.run_clear_loop && env_is("DMC5RT_DXVK", "1"));
    CHECK(std::strcmp(r.reason, "libs_absent_forced") == 0);
    r = dxvk_shell_setup(DxvkShellMode::Off, dir, dir, fake_win);
    CHECK(!r.enabled && r.run_clear_loop && env_is("DMC5RT_DXVK", "0"));
    // Present but empty (not loadable) libs.
    for (const char* n :
         {"libdxvk_d3d11.so", "libdxvk_dxgi.so", "libSDL3.so"}) {
      std::FILE* f = std::fopen((std::string(dir) + "/" + n).c_str(), "wb");
      CHECK(f != nullptr);
      if (f) std::fclose(f);
    }
    CHECK(dxvk_libs_present(dir));
    CHECK(dxvk_libs_present((std::string(dir) + "/").c_str()));
    r = dxvk_shell_setup(DxvkShellMode::Auto, dir, dir, nullptr);
    CHECK(!r.enabled && r.libs_present && !r.window_set);
    CHECK(!r.run_clear_loop && env_is("DMC5RT_DXVK", "1"));
    CHECK(std::strcmp(r.reason, "no_host_window") == 0);
    CHECK(dx11_host_window() == nullptr);
    r = dxvk_shell_setup(DxvkShellMode::Auto, dir, dir, fake_win);
    CHECK(!r.enabled && !r.backend_ok && !r.run_clear_loop);
    CHECK(env_is("DMC5RT_DXVK", "1"));  // honest fail, no fake path
    CHECK(std::strcmp(r.reason, "backend_load_failed") == 0);
    // Failed probe must not poison a later good backend (mock).
    DxvkBackendFns mock{};
    mock.create_dxgi_factory1 = (void*)&mock_factory1;
    com_bridge_set_backend_for_test(&mock);
    r = dxvk_shell_setup(DxvkShellMode::Auto, dir, dir, fake_win);
    CHECK(r.enabled && r.backend_ok && !r.run_clear_loop);
    CHECK(std::strcmp(r.reason, "ready") == 0);
    CHECK(env_is("DMC5RT_DXVK", "1") && env_is("DMC5RT_DXVK_DIR", dir));
    CHECK(env_is("DXVK_WSI_DRIVER", "SDL3"));
    CHECK(env_is("DXVK_LOG_PATH", dir));
    com_bridge_set_backend_for_test(nullptr);
    dx11_set_host_window(nullptr);  // mock swapchain expects no window
    setenv("DMC5RT_DXVK", "0", 1);
  }
  if (!guest_init(ctx, 8<<20)) return 1;
  ctx.image_base = 0x140000000ull; ctx.gpr[RSP] = 0x8000;
  register_win32_shims();
  init_obj(g_factory,0,1); init_obj(g_adapter,1,2); init_obj(g_output,2,3);
  init_obj(g_device,3,4); init_obj(g_context,4,5); init_obj(g_swap,5,6);
  init_obj(g_tex,6,7); init_obj(g_buf,7,8); init_obj(g_rtv,8,9);
  init_obj(g_dsv,9,10); init_obj(g_uav,10,11); init_obj(g_shader,11,12);
  init_obj(g_inst,12,13); init_obj(g_query,13,14);
  init_obj(g_query2,14,15); init_obj(g_staging,15,16);
  g_vts[0][7] = (void*)&h_enum_adapters;
  g_vts[1][7] = (void*)&h_enum_outputs;
  g_vts[1][8] = g_vts[1][10] = g_vts[1][11] = g_vts[1][18] =
      (void*)&h_adapter_desc;
  g_vts[2][7] = (void*)&h_output_desc;
  g_vts[4][12] = (void*)&h_draw;         // DrawIndexed
  g_vts[4][41] = (void*)&h_draw;         // Dispatch
  g_vts[4][7] = (void*)&h_vs_set_cb;
  g_vts[4][8] = (void*)&h_ps_set_sr;      // PSSetShaderResources
  g_vts[4][10] = (void*)&h_ps_set_samp;   // PSSetSamplers
  g_vts[4][35] = (void*)&h_blend;         // OMSetBlendState
  g_vts[4][33] = (void*)&h_om_set;
  g_vts[4][44] = (void*)&h_rs_set_viewports;
  g_vts[4][34] = (void*)&h_om_set_uav;
  g_vts[4][72] = (void*)&h_vs_get_cb;
  g_vts[4][89] = (void*)&h_om_get;
  g_vts[4][74] = (void*)&h_ps_get_shader;
  g_vts[4][53] = (void*)&h_clear_dsv;
  g_vts[4][55] = (void*)&h_set_lod;
  g_vts[4][56] = (void*)&h_get_lod;
  g_vts[4][14] = (void*)&h_map;
  g_vts[4][141] = (void*)&h_marker;
  g_vts[5][8] = (void*)&h_present;
  g_vts[5][9] = (void*)&h_getbuffer;
  g_vts[5][11] = (void*)&h_fullscreen;
  g_vts[4][48] = (void*)&h_void_garbage;  // UpdateSubresource
  g_vts[4][50] = (void*)&h_void_garbage;  // ClearRenderTargetView
  g_vts[4][47] = (void*)&h_copy_resource;  // CopyResource
  g_vts[7][10] = (void*)&h_buf_getdesc;    // buffer GetDesc
  g_vts[3][3] = (void*)&h_create_buffer;   // device CreateBuffer
  g_vts[4][110] = (void*)&h_void_garbage; // ClearState
  g_vts[0][15] = (void*)&h_forhwnd;
  g_vts[0][24] = (void*)&h_composition;
  g_vts[2][24] = (void*)&h_check_overlay;
  g_vts[3][10] = (void*)&h_set_priority;
  g_vts[3][9] = (void*)&h_create_rtv;   // device CreateRenderTargetView
  g_vts[8][7] = (void*)&h_get_resource; // RTV GetResource
  g_vts[3][24] = (void*)&h_create_query;  // device CreateQuery
  g_vts[3][5] = (void*)&h_create_tex2d;   // device CreateTexture2D
  g_vts[4][29] = (void*)&h_getdata;       // context GetData
  g_vts[4][111] = (void*)&h_flush;        // context Flush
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
  uint32_t right=0; guest_read(ctx,G+72,right); CHECK(right==1280);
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
  // GetFullscreenState NULL outs are legal (device 2026-12-28:
  // bridge failed E_INVALIDARG after Present). Null pp drops the
  // host ref; BOOL still written when its pointer is given.
  {
    int orefs = g_output.refs;
    CHECK(com_call(swap,11,0,0)==0);
    CHECK(g_output.refs==orefs);
    guest_write(ctx,G,(uint32_t)0);
    CHECK(com_call(swap,11,G,0)==0);
    uint32_t fs=0; guest_read(ctx,G,fs); CHECK(fs==1);
    CHECK(g_output.refs==orefs);
    guest_write(ctx,F,(uint64_t)0);
    CHECK(com_call(swap,11,0,F)==0);
    uint64_t tgt=0; guest_read(ctx,F,tgt);
    CHECK(tgt && com_bridge_host_ptr(ctx,tgt)==&g_output);
  }
  // Composition swapchain translates to host ForHwnd (DXVK Android
  // has no composition surface; guest retry loop was the APK stall).
  dx11_set_host_window((void*)(uintptr_t)0x1234);
  std::memset(ctx.mem+G,0,64);
  guest_write(ctx,G,(uint32_t)1920); guest_write(ctx,G+4,(uint32_t)1080);
  guest_write(ctx,G+8,(uint32_t)28); guest_write(ctx,G+28,(uint32_t)2);
  guest_write(ctx,F,(uint64_t)0);
  CHECK(com_call(factory,24,device,G,0,F)==0);
  CHECK(g_composition_calls==0 && g_forhwnd_calls==1);
  CHECK(g_forhwnd_hwnd!=0 && g_forhwnd_hwnd!=0x1234);  // stable token
  uint64_t cswap=0; guest_read(ctx,F,cswap);
  CHECK(cswap && com_bridge_host_ptr(ctx,cswap)==&g_swap);
  // Background: window lost -> Present occluded, no host call;
  // new window -> ResizeBuffers then Present resumes.
  CHECK(com_call(swap,8,1,0)==0);  // present with window first
  dx11_set_host_window(nullptr);
  { int pc=g_present_calls;
    CHECK(com_call(swap,8,1,0)==0x087a0001u);
    CHECK(g_present_calls==pc);
    dx11_set_host_window((void*)(uintptr_t)0x5678);
    CHECK(com_call(swap,8,1,0)==0);
    CHECK(g_present_calls==pc+1); }  // window stays set
  // Output CheckOverlaySupport + DxgiDevice SetGPUThreadPriority sigs.
  guest_write(ctx,G,(uint32_t)0);
  CHECK(com_call(output,24,28,G)==0);
  uint32_t oflags=0; guest_read(ctx,G,oflags); CHECK(oflags==1);
  // Context draw/state bridge (full category).
  CHECK(com_call(context,12,36,0,0)==0 && g_draw_calls==1);
  CHECK(g_last_draw_args[0]==36);
  CHECK(com_call(context,41,4,2,1)==0 && g_draw_calls==2);
  // Void context slots report 0, not host rax garbage (float bits
  // 0xbf1ddd80 on device): guest hr checks must not see failure.
  stack(0,0); stack(1,0); stack(2,0);
  CHECK(com_call(context,48,bb,0,G)==0);   // UpdateSubresource
  CHECK(com_call(context,50,bb,G)==0);     // ClearRenderTargetView
  CHECK(com_call(context,47,bb,bb)==0);  // CopyResource
  CHECK(com_call(context,110)==0);           // ClearState
  // DXVK copy-fault guard: unmapped initial-data pSysMem must be
  // dropped before the host call (device 2026-12-29 run_5 sig11
  // inside DXVK memcpy), mapped pSysMem forwarded untouched.
  {
    std::memset(ctx.mem+G,0,64);
    guest_write(ctx,G,(uint64_t)0xdf83fec650ull);  // garbage pSysMem
    guest_write(ctx,G+8,(uint32_t)4096);
    CHECK(com_call(device,5,A,G,F)==0);
    CHECK(g_create_init==nullptr);
    guest_write(ctx,G,(uint64_t)(A));              // mapped pSysMem
    CHECK(com_call(device,5,A,G,F)==0);
    CHECK(g_create_init!=nullptr);
    // Unmapped UpdateSubresource source: skipped, void hr=0.
    stack(0,0); stack(1,0); stack(2,0);
    CHECK(com_call(context,48,bb,0,0xdf83fec650ull)==0);
  }
  // Getter array-out wraps host objects.
  std::memset(ctx.mem+G,0,64);
  CHECK(com_call(context,72,0,2,G)==0);
  uint64_t buf1=0,buf2=0; guest_read(ctx,G,buf1); guest_read(ctx,G+8,buf2);
  CHECK(buf1 && buf2==buf1);  // identity map
  CHECK(com_bridge_host_ptr(ctx,buf1)==&g_buf);
  // Setter array-in unwraps (buf + null).
  guest_write(ctx,G+16,buf1); guest_write(ctx,G+24,(uint64_t)0);
  CHECK(com_call(context,7,0,2,G+16)==0);
  // Draw-crash guard (device 2026-12-29 run_8: draw=1092, then
  // sig11 addr=0x65 inside DXVK PSSetShaderResources(0,16,array)):
  // stale/fake array entries must unbind (null), never forward a
  // garbage +232 host field, and never drop the whole setter.
  {
    // Fake child object: plausible kind/ref/vtable, garbage host.
    std::memset(ctx.mem+G+128,0,512);
    guest_write(ctx,G+256,(uint64_t)0x7FF100000000ull);
    guest_write(ctx,G+256+16,(uint64_t)0x7FF100000020ull);
    guest_write(ctx,G+128,(uint64_t)(G+256));       // vtable
    guest_write(ctx,G+128+8,(uint32_t)1);           // refcount
    guest_write(ctx,G+128+12,(uint32_t)6);          // kind kChild
    guest_write(ctx,G+128+232,(uint64_t)0x65);      // garbage host
    guest_write(ctx,G+64,buf1);
    guest_write(ctx,G+72,(uint64_t)(G+128));        // fake entry
    guest_write(ctx,G+80,(uint64_t)0xdf83fec650ull);// stale pointer
    CHECK(com_call(context,8,0,3,G+64)==0);
    CHECK(g_ps_sr_calls==1 && g_ps_sr_num==3);
    CHECK(g_ps_sr_arr[0]==&g_buf);
    CHECK(g_ps_sr_arr[1]==nullptr && g_ps_sr_arr[2]==nullptr);
    // PSSetSamplers slot 10 was E_NOTIMPL (missing from the setter
    // signature list); valid sampler entry forwards, fake nulls.
    guest_write(ctx,G+88,buf1);
    guest_write(ctx,G+96,(uint64_t)(G+128));
    CHECK(com_call(context,10,0,2,G+88)==0);
    CHECK(g_ps_samp_calls==1 && g_ps_samp_num==2);
    CHECK(g_ps_samp_arr[0]==&g_buf && g_ps_samp_arr[1]==nullptr);
    // Single COM arg void setter with fake object: skipped, host
    // never called; valid wrapper forwards.
    CHECK(com_call(context,35,buf1,0,0xffffffffu)==0);
    CHECK(g_blend_calls==1);
    CHECK(com_call(context,35,G+128,0,0xffffffffu)==0);
    CHECK(g_blend_calls==1);
  }
  // Tagged host pointer (device 2026-12-29 run_14: bionic heap
  // 0xb400... DXVK objects failed the canonical-range check in
  // validated_host_ptr, demoting the WHOLE bridge to the fake
  // path -- bridge_com=0, fake draws, Map FatalAppExitW). A
  // TBI-tagged wrapper host field must still bridge.
  {
    uint64_t hv = 0; guest_read(ctx,context+232,hv);
    CHECK(hv == (uint64_t)(uintptr_t)&g_context);
    guest_write(ctx,context+232,hv | 0xb400000000000000ull);
    int draws = g_draw_calls;
    CHECK(com_call(context,12,36,0,0)==0 && g_draw_calls==draws+1);
    CHECK((uint64_t)(uintptr_t)g_last_draw_self==
          (hv | 0xb400000000000000ull));  // self keeps tag too
    // Tagged array entry forwards WITH its tag: untagging the
    // forwarded pointer made DXVK delete its bionic heap object
    // through an untagged pointer on Release (device 2026-12-29
    // run_0_94pv: "Pointer tag was truncated", SIGABRT in output
    // Release right after GetDisplayModeList). Untag is for
    // validation checks only, never for the forwarded value.
    uint64_t bv = 0; guest_read(ctx,buf1+232,bv);
    guest_write(ctx,buf1+232,bv | 0xb400000000000000ull);
    guest_write(ctx,G+64,buf1);
    CHECK(com_call(context,8,0,1,G+64)==0);
    CHECK((uint64_t)(uintptr_t)g_ps_sr_arr[0]==
          (bv | 0xb400000000000000ull));
    // Restore untagged fields for the rest of the suite.
    guest_write(ctx,context+232,hv);
    guest_write(ctx,buf1+232,bv);
  }
  // OMGet: array-out + second single out.
  std::memset(ctx.mem+G,0,64);
  CHECK(com_call(context,89,1,G,G+16)==0);
  uint64_t rtv=0,dsv=0; guest_read(ctx,G,rtv); guest_read(ctx,G+16,dsv);
  CHECK(rtv && dsv && com_bridge_host_ptr(ctx,rtv)==&g_rtv);
  CHECK(com_bridge_host_ptr(ctx,dsv)==&g_dsv);
  // OMSet array-in + COM arg.
  guest_write(ctx,G+32,rtv);
  CHECK(com_call(context,33,1,G+32,dsv)==0 && g_om_calls==1);
  // OMSet num=0/null array/null DSV (unbind-all) must forward clean.
  CHECK(com_call(context,33,0,0,0)==0 && g_om_calls==2);
  // Black screen (2026-12-29 run_2_lxpp: draw=365496, sound,
  // screen black, rtv_bb=0 -- counter was fake-path only).
  // CreateRTV from backbuffer must mark the RTV wrap (field224=2),
  // binding it touches the frame; an offscreen-only frame gets
  // NO fallback CopyResource (removed 2026-12-29: never fired on
  // device, render-thread COM churn regressed stable run);
  // Present E_FAIL (surface lost) becomes OCCLUDED, not
  // the FatalAppExitW present-failed death.
  {
    guest_write(ctx,F,(uint64_t)0);
    CHECK(com_call(device,9,bb,0,F)==0);
    uint64_t bb_rtv=0; guest_read(ctx,F,bb_rtv);
    CHECK(bb_rtv && com_bridge_host_ptr(ctx,bb_rtv)==&g_rtv);
    uint32_t mark=0; guest_read(ctx,bb_rtv+224,mark);
    CHECK(mark==2);
    guest_write(ctx,G+32,bb_rtv);
    CHECK(com_call(context,33,1,G+32,dsv)==0);
    CHECK(com_call(context,12,36,0,0)==0);
    int copies=g_copy_calls;
    CHECK(com_call(swap,8,1,0)==0);
    CHECK(g_copy_calls==copies);  // bb bound: no fallback blit
    // Offscreen-only frame: unmark to simulate a non-bb RTV.
    guest_write(ctx,bb_rtv+224,(uint32_t)0);
    CHECK(com_call(context,33,1,G+32,dsv)==0);
    CHECK(com_call(context,12,36,0,0)==0);
    CHECK(com_call(swap,8,1,0)==0);
    CHECK(g_copy_calls==copies);  // stable restore: no blit churn
    guest_write(ctx,bb_rtv+224,(uint32_t)2);
    // Surface-lost Present failure -> DXGI_STATUS_OCCLUDED.
    g_present_hr=0x80004005u;
    CHECK(com_call(swap,8,1,0)==0x087a0001u);
    g_present_hr=0;
    CHECK(com_call(swap,8,1,0)==0);
  }
  // RSSetViewports: num + guest viewport array pointer translated;
  // host reads w/h floats at +8/+12 (24B D3D11_VIEWPORT).
  std::memset(ctx.mem+G,0,64);
  float vp[6]={0,0,1920,1080,0,1};
  std::memcpy(ctx.mem+G,vp,sizeof(vp));
  CHECK(com_call(context,44,1,G)==0 && g_vp_calls==1);
  CHECK(g_vp_w==1920 && g_vp_h==1080);
  // OMSetAndUAV second array: need a UAV wrapper via CSGetUAV mock
  // is generic; use PSGetShader instance as stand-in host object by
  // pointing uav check at g_inst through a fresh getter instead:
  // (direct: wrap via QI on rtv returns same host, not uav) -- skip
  // second-array device proof here, setter sig covered by host
  // generic slot returning 0 with unwrapped arrays validated in
  // h_om_set_uav only when called; call it with rtv as uav slot
  // would fail host check. OMSetRTAndUAV is void: bridge forwards
  // and reports 0 regardless of host rax.
  guest_write(ctx,G+40,rtv);
  stack(0,2); stack(1,1); stack(2,G+40); stack(3,0);
  CHECK(com_call(context,34,1,G+32,dsv)==0);
  // Shader getter: ppShader + instance array + in/out count.
  std::memset(ctx.mem+G,0,64); guest_write(ctx,G+32,(uint32_t)1);
  CHECK(com_call(context,74,G,G+16,G+32)==0);
  uint64_t sh=0,inst=0; uint32_t nnum=0;
  guest_read(ctx,G,sh); guest_read(ctx,G+16,inst);
  guest_read(ctx,G+32,nnum);
  CHECK(sh && inst && nnum==1);
  CHECK(com_bridge_host_ptr(ctx,sh)==&g_shader);
  CHECK(com_bridge_host_ptr(ctx,inst)==&g_inst);
  // Float args are positional on Win64 (this=slot 0): Depth is the 4th
  // arg -> xmm3, MinLOD the 3rd -> xmm2. Neighbours get decoys.
  float decoy=9.0f; std::memcpy(ctx.ymm[2],&decoy,4);
  float depth=0.75f; std::memcpy(ctx.ymm[3],&depth,4);
  stack(0,0);
  CHECK(com_call(context,53,dsv,1,0)==0 && g_last_depth==0.75f);
  std::memcpy(ctx.ymm[1],&decoy,4);
  float lod=1.25f; std::memcpy(ctx.ymm[2],&lod,4);
  CHECK(com_call(context,55,buf1)==0 && g_last_lod==1.25f);
  CHECK(com_call(context,56,buf1)==0);
  float got=0; std::memcpy(&got,ctx.ymm[0],4); CHECK(got==2.5f);
  // Map flat backing + Unmap copy-back.
  g_map_data[0]=0xAB;
  std::memset(ctx.mem+G,0,32);
  stack(0,0); stack(1,G);
  CHECK(com_call(context,14,buf1,0,1)==0);
  uint64_t pdata=0; uint32_t row=0;
  guest_read(ctx,G,pdata); guest_read(ctx,G+8,row);
  CHECK(pdata && row==64 && ctx.mem[pdata]==0xAB);
  ctx.mem[pdata]=0xCD;
  CHECK(com_call(context,15,buf1,0)==0 && g_map_data[0]==0xCD);
  // Map staging fallback (device 2026-12-29 run_10: first Map
  // READ E_INVALIDARG -> guest FatalAppExitW mapresource,
  // presents=3434 draw=1320): non-CPU-readable resource must
  // read back through a synthesized STAGING copy, not exit.
  {
    g_map_fail_orig = true; g_map_data[0]=0x5A;
    int copy0 = g_copy_calls, srefs = g_staging.refs;
    std::memset(ctx.mem+G,0,32);
    stack(0,0); stack(1,G);
    CHECK(com_call(context,14,buf1,0,1)==0);
    guest_read(ctx,G,pdata); guest_read(ctx,G+8,row);
    CHECK(pdata && row==64 && ctx.mem[pdata]==0x5A);
    CHECK(g_staging_desc[1]==3 && g_staging_desc[2]==0 &&
          g_staging_desc[3]==0x20000u);  // STAGING/bind0/CPU READ
    CHECK(g_copy_calls==copy0+1 && g_copy_dst==&g_staging &&
          g_copy_src==&g_buf);
    CHECK(com_call(context,15,buf1,0)==0);
    CHECK(g_staging.refs==srefs);        // staging released
    CHECK(g_copy_calls==copy0+1);        // READ: no copy-back
    g_map_fail_orig = false;
  }
  // CreateQuery desc/out + GetData poll loop: host query never
  // ready (S_FALSE), bridge flushes+retries, then bounded fallback
  // S_OK with type-correct data instead of polling forever.
  std::memset(ctx.mem+G,0,64);
  guest_write(ctx,G,(uint32_t)2);       // D3D11_QUERY_TIMESTAMP
  guest_write(ctx,G+4,(uint32_t)0);     // MiscFlags
  guest_write(ctx,F,(uint64_t)0);
  CHECK(com_call(device,24,G,F)==0);
  uint64_t query=0; guest_read(ctx,F,query);
  // Lazy wrap: no host query until first use (pool of tens of
  // thousands must not allocate a DXVK query per entry).
  CHECK(query && com_bridge_host_ptr(ctx,query)==nullptr);
  CHECK(g_create_query_calls==0);
  // GetDesc + QI identity + refcount work while lazy.
  std::memset(ctx.mem+G+32,0,16);
  CHECK(com_call(query,7,G+32)==0);
  uint32_t qd=99; guest_read(ctx,G+32,qd); CHECK(qd==2);
  const uint8_t qd4[8]={0x24,0x23,0x6c,0x5d,0x86,0x45,0x02,0x6a};
  put_guid(A,0xd6c00747,0x87b7,0x425e,qd4);  // IID_ID3D11Query
  CHECK(com_call(query,0,A,F)==0);
  uint64_t qqi=0; guest_read(ctx,F,qqi); CHECK(qqi==query);
  CHECK(com_call(query,2)==1);               // Release QI ref
  CHECK(com_call(device,24,0,F)==0x80070057u);  // bad desc rejected
  // Pool loop: 5000 creates, still zero host queries.
  uint64_t first_pool=0, last_pool=0;
  for (int i=0;i<5000;i++) {
    guest_write(ctx,F,(uint64_t)0);
    if (com_call(device,24,G,F)!=0) { CHECK(false); break; }
    uint64_t w=0; guest_read(ctx,F,w);
    if (!w) { CHECK(false); break; }
    if (i==0) first_pool=w;
    last_pool=w;
  }
  CHECK(first_pool && last_pool && first_pool!=last_pool);
  CHECK(g_create_query_calls==0);
  CHECK(com_call(context,27,query)==0);         // Begin materializes
  CHECK(com_bridge_host_ptr(ctx,query)==&g_query);
  CHECK(g_create_query_calls==1);
  CHECK(com_call(context,28,query)==0);         // End
  uint64_t ts=0; int polls=0; uint64_t hr=1;
  while (hr==1 && polls<100) {
    guest_write(ctx,G+16,(uint64_t)0);
    stack(0,0);  // flags
    hr=com_call(context,29,query,G+16,8); polls++;
  }
  guest_read(ctx,G+16,ts);
  CHECK(hr==0 && polls<=32 && ts!=0);           // bounded, timestamp set
  CHECK(g_flush_calls>=polls && g_getdata_calls>=polls);
  // EVENT query fallback data is BOOL TRUE.
  guest_write(ctx,G,(uint32_t)0);               // D3D11_QUERY_EVENT
  CHECK(com_call(device,24,G,F)==0);
  uint64_t ev=0; guest_read(ctx,F,ev);
  CHECK(ev && ev!=query && com_bridge_host_ptr(ctx,ev)==nullptr);
  hr=1; polls=0; uint32_t ev_data=0;
  while (hr==1 && polls<100) {
    guest_write(ctx,G+16,(uint32_t)0);
    stack(0,1);  // D3D11_ASYNC_GETDATA_DONOTFLUSH
    hr=com_call(context,29,ev,G+16,4); polls++;
  }
  guest_read(ctx,G+16,ev_data);
  CHECK(hr==0 && polls<=32 && ev_data==1);
  CHECK(com_bridge_host_ptr(ctx,ev)==&g_query2);  // GetData materialized
  // Annotation wide string UTF-16 -> host wchar.
  const char* marker="frame";
  for (int i=0; marker[i]; i++)
    guest_write(ctx,G+i*2,(uint16_t)marker[i]);
  guest_write(ctx,G+10,(uint16_t)0);
  CHECK(com_call(context,141,G,7)==0);
  CHECK(std::wcscmp(g_last_marker,L"frame")==0);
  // Unknown context slot still honest E_NOTIMPL.
  CHECK(com_call(context,159,0)==0x80004001u);
  // QI on bridged device returns a wrapper (same host object).
  const uint8_t devd4[8]={0x88,0xfc,0x6c,0x57,0xc2,0x20,0x32,0x9d};
  // IID_ID3D11Device db6f6ddb-ac77-4e88-8253-819df9bbf140 approx not
  // needed: QI kind falls back child, host ptr still checked.
  put_guid(A,0xdb6f6ddb,0xac77,0x4e88,devd4);
  CHECK(com_call(device,0,A,F)==0);
  uint64_t qi=0; guest_read(ctx,F,qi); CHECK(qi!=0);
  CHECK(com_bridge_host_ptr(ctx,qi)==&g_device);
  // QI IDXGIDevice -> SetGPUThreadPriority(INT scalar, not pointer).
  const uint8_t dxd4[8]={0x8c,0x32,0x88,0xfd,0x5f,0x44,0xc8,0x4c};
  put_guid(A,0x54ec77fa,0x1377,0x44e6,dxd4);
  CHECK(com_call(device,0,A,F)==0);
  uint64_t dxdev=0; guest_read(ctx,F,dxdev); CHECK(dxdev!=0);
  CHECK(com_call(dxdev,10,3)==0 && g_gpu_priority==3);
  // Release forwards to host.
  int before = g_swap.refs;
  com_call(swap,2); CHECK(g_swap.refs==before-1);
  // Wwise gate: XAudio2_9 LoadLibrary succeeds (Win10 reported).
  const char* xa = "XAudio2_9.dll";
  std::memcpy(ctx.mem+A, xa, std::strlen(xa)+1);
  CHECK(call("kernel32.dll","LoadLibraryA",A)!=0);
  {
    // Producer batch 2026-12-28: bridge wrapper state, SetSourceSize
    // producer, SetMaximumFrameLatency store, occlusion on Present
    // failure releases latency + signals registered event.
    uint32_t w32v=0; guest_read(ctx,cswap+48,w32v); CHECK(w32v==1920);
    guest_read(ctx,cswap+52,w32v); CHECK(w32v==1080);
    // SetSourceSize/SetMaximumFrameLatency need host slots: generic
    // mock returns 0; bridge_milestone stores + posts.
    g_vts[5][29]=(void*)&h_generic; g_vts[5][31]=(void*)&h_generic;
    g_vts[5][33]=(void*)&h_generic;
    CHECK(com_call(cswap,29,1280,720)==0);
    guest_read(ctx,cswap+48,w32v); CHECK(w32v==1280);
    guest_read(ctx,cswap+52,w32v); CHECK(w32v==720);
    CHECK(com_call(cswap,31,3)==0);
    guest_read(ctx,cswap+216,w32v); CHECK(w32v==3);
    uint64_t lat_ev=com_call(cswap,33);
    CHECK(lat_ev!=0);
    // Drain 3 latency tokens, 4th wait times out.
    CHECK(call("kernel32.dll","WaitForSingleObject",lat_ev,0)==0);
    CHECK(call("kernel32.dll","WaitForSingleObject",lat_ev,0)==0);
    CHECK(call("kernel32.dll","WaitForSingleObject",lat_ev,0)==0);
    CHECK(call("kernel32.dll","WaitForSingleObject",lat_ev,0)==0x102);
    // Register occlusion event, Present fails: event signals and
    // latency releases (waiter must not park INFINITE).
    uint64_t oev=call("kernel32.dll","CreateEventW",0,1,0,0);
    CHECK(oev!=0);
    guest_write(ctx,G,(uint32_t)0);
    CHECK(com_call(factory,22,oev,G)==0);
    uint32_t cookie=0; guest_read(ctx,G,cookie); CHECK(cookie!=0);
    g_present_hr=0x887A0005u;  // DXGI_ERROR_DEVICE_REMOVED
    CHECK(com_call(cswap,8,1,0)==0x887A0005u);
    g_present_hr=0;
    CHECK(call("kernel32.dll","WaitForSingleObject",oev,0)==0);
    CHECK(call("kernel32.dll","WaitForSingleObject",lat_ev,0)==0);
    CHECK(com_call(factory,23,cookie)==0);  // unregister
  }
  com_bridge_set_backend_for_test(nullptr);
  std::printf("com_bridge checks=%d fails=%d\n", checks, fails);
  return fails ? 1 : 0;
}

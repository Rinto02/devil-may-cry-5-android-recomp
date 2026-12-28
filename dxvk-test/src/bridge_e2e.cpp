// End-to-end host test: guest-style Win64 calls -> COM bridge -> real DXVK
// (headless surface). Catches what the mock backend test cannot: argument
// registers, nested struct pointers and Map against a real D3D11 runtime.
// Identity memory mode (guest VA == host VA), as on the phone.
#include <windows.h>
#include <d3d11.h>
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/com_bridge.h"
#include "shaders.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <unistd.h>

using namespace dmc5rt;
static GuestCtx ctx;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { fails++; std::printf("FAIL %d: %s\n", __LINE__, #c); } \
  else std::printf("ok   %s\n", #c); } while (0)

static uint64_t G(const void* p) { return (uint64_t)(uintptr_t)p; }
static uint64_t invoke(GuestFn fn, std::initializer_list<uint64_t> args) {
  static const int regs[4] = {RCX, RDX, 8, 9};
  int i = 0;
  for (uint64_t a : args) {
    if (i < 4) ctx.gpr[regs[i]] = a;
    else *reinterpret_cast<uint64_t*>(ctx.gpr[RSP] + 0x28 + (i - 4) * 8) = a;
    i++;
  }
  fn(ctx);
  return ctx.gpr[RAX];
}
static uint64_t com(uint64_t obj, int slot, std::initializer_list<uint64_t> rest = {}) {
  uint64_t vt = *reinterpret_cast<uint64_t*>(obj);
  GuestFn fn = find_guest_fn(reinterpret_cast<uint64_t*>(vt)[slot]);
  if (!fn) { fails++; std::printf("FAIL no thunk for slot %d\n", slot); return ~0ull; }
  static const int regs[3] = {RDX, 8, 9};
  ctx.gpr[RCX] = obj;
  int i = 0;
  for (uint64_t a : rest) {
    if (i < 3) ctx.gpr[regs[i]] = a;
    else *reinterpret_cast<uint64_t*>(ctx.gpr[RSP] + 0x28 + (i - 3) * 8) = a;
    i++;
  }
  fn(ctx);
  return ctx.gpr[RAX];
}
static void set_float(int xmm, float v) { std::memcpy(ctx.ymm[xmm], &v, 4); }

int main() {
  alignas(16) static uint8_t stack[0x10000];
  ctx.identity_mem = true;
  ctx.image_base = 0x140000000ull;
  ctx.gpr[RSP] = G(stack + 0x8000);
  register_win32_shims();
  dx11_set_host_window((void*)1);  // ignored by the headless WSI shim

  DXGI_SWAP_CHAIN_DESC sd = {};
  sd.BufferDesc.Width = 640; sd.BufferDesc.Height = 480;
  sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 2; sd.OutputWindow = (HWND)(uintptr_t)0x10000; sd.Windowed = TRUE;
  static uint32_t want = 0xb000, level = 0;
  static uint64_t swap, dev, dc;
  ShimFn create = find_shim("d3d11.dll", "D3D11CreateDeviceAndSwapChain");
  CHECK(create != nullptr);
  CHECK(invoke(create, {0, 1, 0, 0, G(&want), 1, 7, G(&sd), G(&swap), G(&dev),
                        G(&level), G(&dc)}) == 0);
  if (!swap || !dev || !dc) { std::printf("RESULT: FAIL (no device)\n"); return 1; }

  static uint64_t bb, rtv, vs, ps, layout, vb, depth, dsv, stage, dstage;
  static uint8_t iid[16];
  const GUID t2d = __uuidof(ID3D11Texture2D);
  std::memcpy(iid, &t2d, 16);
  CHECK(com(swap, 9, {0, G(iid), G(&bb)}) == 0 && bb);
  CHECK(com(dev, 9, {bb, 0, G(&rtv)}) == 0 && rtv);
  CHECK(com(dev, 12, {G(g_vs), sizeof g_vs, 0, G(&vs)}) == 0 && vs);
  CHECK(com(dev, 15, {G(g_ps), sizeof g_ps, 0, G(&ps)}) == 0 && ps);

  // Nested guest pointers: semantic name and initial data.
  static D3D11_INPUT_ELEMENT_DESC el = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT,
                                        0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
  CHECK(com(dev, 11, {G(&el), 1, G(g_vs), sizeof g_vs, G(&layout)}) == 0 && layout);
  static const float verts[12] = {0, .7f, 0, 1, .7f, -.7f, 0, 1, -.7f, -.7f, 0, 1};
  static D3D11_BUFFER_DESC bd = {sizeof verts, D3D11_USAGE_IMMUTABLE,
                                 D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
  static D3D11_SUBRESOURCE_DATA init = {verts, 0, 0};
  CHECK(com(dev, 3, {G(&bd), G(&init), G(&vb)}) == 0 && vb);

  static D3D11_TEXTURE2D_DESC td = {640, 480, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
      D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
  CHECK(com(dev, 5, {G(&td), 0, G(&stage)}) == 0 && stage);
  static D3D11_TEXTURE2D_DESC zd = {640, 480, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0},
      D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0};
  static D3D11_TEXTURE2D_DESC zs = {640, 480, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0},
      D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
  CHECK(com(dev, 5, {G(&zd), 0, G(&depth)}) == 0 && depth);
  CHECK(com(dev, 5, {G(&zs), 0, G(&dstage)}) == 0 && dstage);
  CHECK(com(dev, 10, {depth, 0, G(&dsv)}) == 0 && dsv);
  if (fails) { std::printf("RESULT: FAIL (setup)\n"); return 1; }

  static uint64_t rtvs[1], vbs[1]; rtvs[0] = rtv; vbs[0] = vb;
  static uint32_t stride = 16, offset = 0;
  static D3D11_VIEWPORT vp = {0, 0, 640, 480, 0, 1};
  static const float blue[4] = {0, 0, .4f, 1};
  com(dc, 33, {1, G(rtvs), 0});
  com(dc, 44, {1, G(&vp)});
  com(dc, 50, {rtv, G(blue)});
  set_float(3, 0.25f);                    // Depth is the 4th Win64 argument
  com(dc, 53, {dsv, D3D11_CLEAR_DEPTH, 0 /*xmm3*/, 0});
  com(dc, 24, {D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST});
  com(dc, 17, {layout});
  com(dc, 18, {0, 1, G(vbs), G(&stride), G(&offset)});
  com(dc, 11, {vs, 0, 0});
  com(dc, 9, {ps, 0, 0});
  com(dc, 13, {3, 0});
  com(dc, 47, {stage, bb});
  com(dc, 47, {dstage, depth});

  static D3D11_MAPPED_SUBRESOURCE m;
  CHECK(com(dc, 14, {stage, 0, D3D11_MAP_READ, 0, G(&m)}) == 0 && m.pData);
  if (m.pData) {
    auto px = [&](unsigned x, unsigned y) {
      return *(const uint32_t*)((const char*)m.pData + y * m.RowPitch + x * 4); };
    std::printf("     center=0x%08x corner=0x%08x\n", px(320, 240), px(2, 2));
    CHECK((px(320, 240) & 0xff) > 0xf0);
    CHECK(px(2, 2) == 0xff660000u);
    com(dc, 15, {stage, 0});
  }
  m = {};
  CHECK(com(dc, 14, {dstage, 0, D3D11_MAP_READ, 0, G(&m)}) == 0 && m.pData);
  if (m.pData) {
    float z = *(const float*)m.pData;
    std::printf("     depth=%f\n", z);
    CHECK(z == 0.25f);
    com(dc, 15, {dstage, 0});
  }
  CHECK(com(swap, 8, {1, 0}) == 0);
  std::printf("RESULT: %s\n", fails ? "FAIL" : "PASS");
  // No exit handlers: DXVK and lavapipe worker threads are still running
  // (lavapipe's background LLVM compile segfaulted under exit()).
  std::fflush(nullptr);
  _exit(fails ? 1 : 0);
}

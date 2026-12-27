/* libdmc5apptest.so: no game code. Proves on the phone that the APK can
 * load a Termux-built library and present through the COM bridge and
 * DXVK: ten seconds of changing clear colors, then PASS/FAIL. */
#include "app_common.h"
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include <cstring>
#include <initializer_list>

using namespace dmc5rt;
namespace {
GuestCtx ctx;
uint64_t G(const void *p) { return (uint64_t)(uintptr_t)p; }
/* Guest-style Win64 call: rcx, rdx, r8, r9, then [rsp+0x28...]. */
uint64_t invoke(GuestFn fn, std::initializer_list<uint64_t> args) {
    static const int regs[4] = {RCX, RDX, 8, 9};
    int i = 0;
    for (uint64_t a : args) {
        if (i < 4) ctx.gpr[regs[i]] = a;
        else *reinterpret_cast<uint64_t *>(ctx.gpr[RSP] + 0x28 + (i - 4) * 8) = a;
        i++;
    }
    fn(ctx);
    return ctx.gpr[RAX];
}
uint64_t com(uint64_t obj, int slot, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
    uint64_t vt = *reinterpret_cast<uint64_t *>(obj);
    GuestFn fn = find_guest_fn(reinterpret_cast<uint64_t *>(vt)[slot]);
    if (!fn) { fprintf(stderr, "checkpoint apptest no thunk slot=%d\n", slot); return ~0ull; }
    return invoke(fn, {obj, a, b, c});
}
}  // namespace

extern "C" __attribute__((visibility("default")))
int dmc5_app_run(const Dmc5AppParams *p) {
    int rc = app_prepare(p);
    if (rc) { fprintf(stderr, "checkpoint apptest RESULT: FAIL setup=%d\n", rc); return rc; }
    alignas(16) static uint8_t stack[0x10000];
    ctx.identity_mem = true;
    ctx.image_base = 0x140000000ull;
    ctx.gpr[RSP] = G(stack + 0x8000);
    register_win32_shims();

    /* DXGI_SWAP_CHAIN_DESC, 72 bytes. */
    static uint8_t desc[72];
    auto put32 = [&](int off, uint32_t v) { memcpy(desc + off, &v, 4); };
    put32(16, 28);        // BufferDesc.Format = R8G8B8A8_UNORM
    put32(28, 1);         // SampleDesc.Count
    put32(36, 0x20);      // BufferUsage = RENDER_TARGET_OUTPUT
    put32(40, 2);         // BufferCount
    uint64_t hwnd = 0x10000;  // any non-null guest HWND
    memcpy(desc + 48, &hwnd, 8);
    put32(56, 1);         // Windowed
    static uint32_t want = 0xb000, level = 0;
    static uint64_t swap, dev, dc, bb, rtv;
    ShimFn create = find_shim("d3d11.dll", "D3D11CreateDeviceAndSwapChain");
    uint32_t hr = create ? (uint32_t)invoke(create, {0, 1, 0, 0, G(&want), 1, 7,
        G(desc), G(&swap), G(&dev), G(&level), G(&dc)}) : ~0u;
    fprintf(stderr, "checkpoint apptest create hr=0x%08x level=0x%x\n", hr, level);
    if (hr || !swap || !dev || !dc) {
        fprintf(stderr, "checkpoint apptest RESULT: FAIL create\n"); return -10;
    }
    static const uint8_t iid_tex2d[16] = {0xf2, 0xaa, 0x15, 0x6f, 0x08, 0xd2, 0x89, 0x4e,
        0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c};
    uint32_t h1 = (uint32_t)com(swap, 9, 0, G(iid_tex2d), G(&bb));
    uint32_t h2 = bb ? (uint32_t)com(dev, 9, bb, 0, G(&rtv)) : ~0u;
    fprintf(stderr, "checkpoint apptest getbuffer=0x%08x rtv=0x%08x\n", h1, h2);
    if (h1 || h2 || !rtv) {
        fprintf(stderr, "checkpoint apptest RESULT: FAIL target\n"); return -11;
    }
    static float color[4] = {0, 0, 0, 1};
    for (int f = 0; f < 600; f++) {
        color[0] = color[1] = color[2] = 0;
        color[(f / 60) % 3] = 0.2f + 0.8f * (float)(f % 60) / 59.0f;
        com(dc, 50, rtv, G(color));
        hr = (uint32_t)com(swap, 8, 1, 0);
        if (hr) {
            fprintf(stderr, "checkpoint apptest RESULT: FAIL present=0x%08x frame=%d\n", hr, f);
            return -12;
        }
    }
    fprintf(stderr, "checkpoint apptest RESULT: PASS frames=600\n");
    return 0;
}

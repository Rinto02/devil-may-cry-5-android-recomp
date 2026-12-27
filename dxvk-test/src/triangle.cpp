// D3D11 triangle through DXVK. Draws, reads the back buffer back, presents.
#include <windows.h>
#include <d3d11.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include "shaders.h"

std::string run_triangle(void *window, unsigned w, unsigned h, int frames) {
    std::string log;
    auto say = [&](const char *fmt, ...) {
        char b[256]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
        log += b; log += '\n';
        // also to disk right away, so a crash still leaves the last step
        if (const char *path = getenv("DXVK_TEST_LOG"))
            if (FILE *f = fopen(path, "a")) { fprintf(f, "%s\n", b); fclose(f); }
    };
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferDesc.Width = w; sd.BufferDesc.Height = h;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2; sd.OutputWindow = (HWND)window; sd.Windowed = TRUE;
    IDXGISwapChain *sc = nullptr; ID3D11Device *dev = nullptr; ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0, got = {};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        &want, 1, D3D11_SDK_VERSION, &sd, &sc, &dev, &got, &ctx);
    say("CreateDeviceAndSwapChain hr=0x%08x level=0x%x", (unsigned)hr, (unsigned)got);
    if (FAILED(hr)) return log + "RESULT: FAIL\n";

    ID3D11Texture2D *bb = nullptr, *staging = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11VertexShader *vs = nullptr; ID3D11PixelShader *ps = nullptr;
    HRESULT h1 = sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb);
    HRESULT h2 = bb ? dev->CreateRenderTargetView(bb, nullptr, &rtv) : E_FAIL;
    HRESULT h3 = dev->CreateVertexShader(g_vs, sizeof g_vs, nullptr, &vs);
    HRESULT h4 = dev->CreatePixelShader(g_ps, sizeof g_ps, nullptr, &ps);
    say("GetBuffer=0x%08x RTV=0x%08x VS=0x%08x PS=0x%08x", (unsigned)h1, (unsigned)h2, (unsigned)h3, (unsigned)h4);
    D3D11_TEXTURE2D_DESC td = {};
    if (bb) bb->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
    HRESULT h5 = dev->CreateTexture2D(&td, nullptr, &staging);
    if (FAILED(h1) || FAILED(h2) || FAILED(h3) || FAILED(h4) || FAILED(h5)) return log + "RESULT: FAIL\n";

    const D3D11_INPUT_ELEMENT_DESC el = { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
                                          D3D11_INPUT_PER_VERTEX_DATA, 0 };
    const float verts[12] = { 0.0f, 0.7f, 0, 1,   0.7f, -0.7f, 0, 1,   -0.7f, -0.7f, 0, 1 };
    D3D11_BUFFER_DESC bd = { sizeof verts, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA init = { verts, 0, 0 };
    ID3D11InputLayout *layout = nullptr; ID3D11Buffer *vb = nullptr;
    HRESULT h6 = dev->CreateInputLayout(&el, 1, g_vs, sizeof g_vs, &layout);
    HRESULT h7 = dev->CreateBuffer(&bd, &init, &vb);
    say("InputLayout=0x%08x VertexBuffer=0x%08x", (unsigned)h6, (unsigned)h7);
    if (FAILED(h6) || FAILED(h7)) return log + "RESULT: FAIL\n";
    const UINT stride = 16, offset = 0;

    D3D11_VIEWPORT vp = { 0, 0, (float)td.Width, (float)td.Height, 0, 1 };
    bool pixels_ok = false;
    for (int f = 0; f < frames; f++) {
        const float blue[4] = { 0.0f, 0.0f, 0.4f, 1.0f };
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, blue);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(layout);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->Draw(3, 0);
        if (f == 0) {
            ctx->CopyResource(staging, bb);
            D3D11_MAPPED_SUBRESOURCE m = {};
            hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
            if (SUCCEEDED(hr)) {
                auto px = [&](unsigned x, unsigned y) {
                    return *(const unsigned *)((const char *)m.pData + y * m.RowPitch + x * 4); };
                unsigned mid = px(td.Width / 2, td.Height / 2), corner = px(2, 2);
                say("size=%ux%u center=0x%08x corner=0x%08x", td.Width, td.Height, mid, corner);
                pixels_ok = (mid & 0xff) > 0xf0 && (corner & 0xff) == 0;
                ctx->Unmap(staging, 0);
            } else say("Map hr=0x%08x", (unsigned)hr);
        }
        hr = sc->Present(1, 0);
        if (f == 0 || FAILED(hr)) say("Present hr=0x%08x", (unsigned)hr);
        if (FAILED(hr)) return log + "RESULT: FAIL\n";
        if (frames > 10) usleep(16000);
    }
    vb->Release(); layout->Release(); staging->Release(); rtv->Release(); bb->Release(); vs->Release(); ps->Release();
    ctx->Release(); sc->Release(); dev->Release();
    say("RESULT: %s", pixels_ok ? "PASS" : "FAIL (wrong pixels)");
    return log;
}

#pragma once
#include <cstdint>
namespace dmc5rt {
// DX11 -> Vulkan surface. Present accounting + Phase F batch 3 COM
// interface prep: IDXGIFactory1 / IDXGIAdapter1 / IDXGISwapChain /
// ID3D11Device / ID3D11DeviceContext objects live in guest memory with
// real vtables; method slots dispatch through register_guest_fn pseudo
// addresses. Resource creation (buffers/textures/shaders) returns
// E_NOTIMPL until the Vulkan backend lands -- never fake success.
bool dx11_init(void* native_window);
void dx11_present();
void dx11_shutdown();
uint64_t dx11_present_count();
uint64_t dx11_shader_count();
uint64_t dx11_draw_count();
const char* dx11_last_com_name();
void milestone_note(const char* why);  // swapchain/present/fatal/quit summary
void post_rtv_note(const char* name, uint32_t kind, int slot,
                   uint64_t rdx, uint64_t r8, uint64_t r9, uint64_t rax);
void com_fail_note(const char* name, uint32_t kind, int slot,
                   uint64_t rdx, uint64_t r8, uint64_t r9, uint64_t rax);
void gate_dump(const char* why);  // post_rtv ring + COM-fail ring at destroy/abort gate
void register_dx_shims();  // dxgi.dll CreateDXGIFactory1, d3d11.dll D3D11CreateDevice
}  // namespace dmc5rt

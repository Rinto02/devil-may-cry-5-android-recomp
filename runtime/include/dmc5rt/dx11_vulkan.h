#pragma once
namespace dmc5rt {
// DX11 -> Vulkan translation surface (subset pinned in milestone M1).
bool dx11_init(void* native_window);
void dx11_present();
void dx11_shutdown();
}  // namespace dmc5rt

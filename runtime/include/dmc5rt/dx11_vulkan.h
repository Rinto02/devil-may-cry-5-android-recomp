#pragma once
#include <cstdint>
namespace dmc5rt {
// DX11 -> Vulkan surface. M2: present accounting only; device/swapchain M4.
bool dx11_init(void* native_window);
void dx11_present();
void dx11_shutdown();
uint64_t dx11_present_count();
}  // namespace dmc5rt

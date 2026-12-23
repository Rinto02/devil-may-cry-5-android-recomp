#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/log.h"
// Skeleton: Vulkan device/swapchain + DX11 subset land at M4 (first frame).
namespace dmc5rt {
bool dx11_init(void*) {
  DMC5RT_LOG("dmc5rt", "[dx11-vk-v1] skeleton, no device yet");
  return false;
}
void dx11_present() {}
void dx11_shutdown() {}
}  // namespace dmc5rt

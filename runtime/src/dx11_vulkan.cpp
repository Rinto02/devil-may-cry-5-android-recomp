#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/log.h"
#include <atomic>
// M2: present accounting; Vulkan device/swapchain + DX11 subset at M4.
namespace dmc5rt {
static std::atomic<uint64_t> g_presents{0};
static bool g_init = false;
bool dx11_init(void*) {
  g_init = true;
  DMC5RT_LOG("dmc5rt", "[dx11-vk-v2] present accounting, device at M4");
  return true;
}
void dx11_present() { if (g_init) g_presents++; }
void dx11_shutdown() { g_init = false; }
uint64_t dx11_present_count() { return g_presents.load(); }
}  // namespace dmc5rt

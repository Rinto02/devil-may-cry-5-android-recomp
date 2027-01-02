// Phase C/E prep: Android JNI shell + Vulkan clear/present diagnostic,
// plus DXVK bridge integration (dxvk-test branch).
//
// Honest scope: with no DXVK libs bundled (build.yml shell APK) this
// creates a real Vulkan instance/surface/swapchain on the
// ANativeWindow and presents an animated clear color
// (dmc5rt::vulkan_clear), logging present accounting. With DXVK libs
// bundled in jniLibs (dxvk-test workflow shell APK) or forced via
// intent extra dmc5rt_dxvk=1, dxvk_shell_setup() sets the host
// window + DMC5RT_DXVK=1/DMC5RT_DXVK_DIR/DXVK_WSI_DRIVER env, probes
// the backend, and the clear loop does NOT take the surface (DXVK
// owns it once game code is integrated; that integration is still
// pending, so no game frame is claimed). Absent/broken libs or no
// window = [dxvk-shell-v1] FAIL status, env stays on so guest D3D11
// creation fails honestly instead of fake-COM success. If Vulkan is
// unavailable in clear mode the shell stays alive, logs
// [vk-clear-v1] FALLBACK with the exact reason, status shows it. Lifecycle/touch/gamepad events are logged and
// forwarded to the runtime input path where one exists (pad state is real;
// pointer/key forwarding targets hwnd 0 and honestly reports failure until
// a virtual window exists).
#include <android/log.h>
#include <dlfcn.h>
#include "dmc5rt/app_entry.h"
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>
#include <csignal>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <ctime>
#include <ucontext.h>
#include <unistd.h>

#include "dmc5rt/audio.h"
#include "dmc5rt/com_bridge.h"
#include "dmc5rt/input.h"
#include "dmc5rt/prepare.h"
#include "dmc5rt/raw_input.h"
#include "dmc5rt/save.h"
#include "dmc5rt/log.h"
#include "dmc5rt/vulkan_clear.h"
#include <adrenotools/driver.h>
#include <adrenotools/priv.h>

namespace {
using namespace dmc5rt;

constexpr const char* kTag = "dmc5recomp-shell";

void shell_log(const std::string& msg) {
  __android_log_print(ANDROID_LOG_INFO, kTag, "%s", msg.c_str());
}
std::string fmt(const char* pattern, ...) {
  char buf[512];
  va_list args;
  va_start(args, pattern);
  std::vsnprintf(buf, sizeof(buf), pattern, args);
  va_end(args);
  return buf;
}

// Status shared with the Java overlay (mutex-guarded, updated by render
// thread; read from the UI thread once a second).
std::mutex g_status_mutex;
std::string g_status = "native: waiting for surface";
void set_status(const std::string& s) {
  std::lock_guard<std::mutex> lock(g_status_mutex);
  g_status = s;
}

std::atomic<bool> g_running{false};
std::atomic<bool> g_paused{false};
std::atomic<bool> g_recreate{false};
std::atomic<uint32_t> g_desired_w{0};
std::atomic<uint32_t> g_desired_h{0};
std::thread g_thread;
ANativeWindow* g_window = nullptr;  // owned by render thread while running
// DXVK shell wiring, set by nativeInit (Java: nativeLibraryDir,
// filesDir, intent extra dmc5rt_dxvk -1=auto 0=off 1=force).
std::string g_lib_dir;
std::string g_files_dir;
int g_dxvk_mode = -1;
ANativeWindow* g_dxvk_window = nullptr;  // owned here in DXVK mode
std::string g_private_dir;          // app-private files dir (saves/prepare)
std::atomic<uint32_t> g_touch_buttons{0};
// A player-built library (tools/build_app_lib.sh) runs once per process.

std::atomic<bool> g_app_started{false};
// Background survival: game lib's dmc5_app_set_window, resolved at
// START; surface destroy/create forwards null/new window so the
// game holds occluded in recents and resumes on return.
using SetWindowFn = void (*)(void*);
SetWindowFn g_lib_set_window = nullptr;
using PresentCountFn = uint64_t (*)();
PresentCountFn g_lib_present_count = nullptr;  // HUD FPS, live
ANativeWindow* g_lib_window = nullptr;  // acquired ref held for lib
// ---- Custom GPU driver (Turnip) loader, 2026-12-30 black screen:
// stock Adreno 825 driver fails 17 DXVK pipeline compiles (-13,
// B10G11R11 HDR), bb_pixel nonzero=0 on DXVK 3.2.1 and Sarek
// 3.0.2 alike. libadrenotools (BSD-2, bylaws) loads a user-picked
// Turnip zip rootless; its vkGetInstanceProcAddr is handed to DXVK
// via DMC5RT_VK_GIPA env (same process, game-lib runtime copy
// reads it in load_backend and calls the DXVK setter export).
// Any failure = loud stock fallback, never silent.
void* g_gpu_driver_handle = nullptr;
std::string g_gpu_driver_summary = "System (stock)";
bool probe_gpu_driver(void* gipa_raw, std::string& device_name,
                      std::string& driver_info) {
  auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa_raw);
  if (!gipa) return false;
  auto create = reinterpret_cast<PFN_vkCreateInstance>(
      gipa(VK_NULL_HANDLE, "vkCreateInstance"));
  if (!create) return false;
  VkApplicationInfo app{};
  app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ici{};
  ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  ici.pApplicationInfo = &app;
  VkInstance inst = VK_NULL_HANDLE;
  if (create(&ici, nullptr, &inst) != VK_SUCCESS || !inst) return false;
  auto enum_devs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
      gipa(inst, "vkEnumeratePhysicalDevices"));
  auto props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      gipa(inst, "vkGetPhysicalDeviceProperties2"));
  auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(
      gipa(inst, "vkDestroyInstance"));
  bool ok = false;
  uint32_t count = 1;
  VkPhysicalDevice dev = VK_NULL_HANDLE;
  if (enum_devs && props2 &&
      enum_devs(inst, &count, &dev) == VK_SUCCESS && count > 0 && dev) {
    VkPhysicalDeviceDriverProperties drv{};
    drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 props{};
    props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props.pNext = &drv;
    props2(dev, &props);
    device_name = props.properties.deviceName;
    driver_info = std::string(drv.driverName) + " " + drv.driverInfo;
    ok = !device_name.empty();
  }
  if (destroy) destroy(inst, nullptr);
  return ok;
}
std::string set_gpu_driver(const std::string& mode, const std::string& dir,
                           const std::string& lib, const std::string& name) {
  if (g_app_started.load())
    return "FAIL driver change needs app restart (game already started)";
  unsetenv("DMC5RT_VK_GIPA");
  if (mode != "custom") {
    // Clear the custom-driver marker too: leaving it set after a
    // Custom->System switch made the runtime think a custom
    // driver was active, so plain SPIR-V stayed OFF on stock
    // and shader building stalled at 1048 (2026-12-30 run_4_rruu).
    unsetenv("DMC5RT_GPU_DRIVER");
    g_gpu_driver_summary = "System (stock)";
    shell_log("checkpoint gpu_driver mode=system fallback=stock");
    return "GPU driver: System (stock). START when ready.";
  }
  // libadrenotools concatenates dir + lib name with no separator: without
  // the trailing slash its stat() fails and every custom driver is refused.
  const std::string driver_dir = dir + "/";
  void* h = adrenotools_open_libvulkan(
      RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, g_files_dir.c_str(),
      g_lib_dir.c_str(), driver_dir.c_str(), lib.c_str(), nullptr, nullptr);
  void* gipa = h ? dlsym(h, "vkGetInstanceProcAddr") : nullptr;
  std::string device, driver;
  if (!gipa || !probe_gpu_driver(gipa, device, driver)) {
    shell_log(fmt("checkpoint gpu_driver mode=custom FAIL name=%s dir=%s "
                  "lib=%s handle=%p gipa=%p fallback=stock",
                  name.c_str(), dir.c_str(), lib.c_str(), h, gipa));
    g_gpu_driver_summary = "System fallback (custom load failed: " + name + ")";
    // shell_log only reaches logcat; this string is what crash.log keeps.
    return "GPU driver FAIL: " + name + " lib=" + lib +
           (h ? (gipa ? " loaded but Vulkan probe failed" : " has no vkGetInstanceProcAddr")
              : " did not load") + "; stock fallback.";
  }
  g_gpu_driver_handle = h;  // keep for process life
  char ptr[32];
  std::snprintf(ptr, sizeof(ptr), "%p", gipa);
  setenv("DMC5RT_VK_GIPA", ptr, 1);
  setenv("DMC5RT_GPU_DRIVER", name.c_str(), 1);
  g_gpu_driver_summary = name + " / " + device + " / " + driver;
  shell_log(fmt("checkpoint gpu_driver mode=custom ok=1 name=%s lib=%s "
                "device=%s driver=%s gipa=%s",
                name.c_str(), lib.c_str(), device.c_str(),
                driver.c_str(), ptr));
  return "GPU driver: " + g_gpu_driver_summary + ". START when ready.";
}
std::atomic<bool> g_surface_lost_after_start{false};

// ---- Crash logger (2026-12-29: app closed, exported log had no
// fault line). The game library installs its own handler only
// after START and writes app_fault to run.log; a crash in the
// shell/DXVK/Java side, before START, or after the log mirror
// went stale left NO record. This handler is installed at
// nativeInit, appends to crash.log (never truncated) with a raw
// write+fsync, then restores the previous handler and re-raises
// so ART/debuggerd still get the crash. The game lib saves this
// handler as its "old" one, so both lines land.
int g_crash_fd = -1;
const int kCrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE,
                             SIGABRT, SIGTRAP, SIGSYS};
struct sigaction g_crash_old[7];
void on_shell_fault(int sig, siginfo_t* si, void* uc) {
  struct sigaction old {};
  for (int i = 0; i < 7; i++)
    if (kCrashSignals[i] == sig) { old = g_crash_old[i];
      sigaction(sig, &old, nullptr); }
  unsigned long long pc = 0, lr = 0;
#if defined(__aarch64__)
  if (uc) { auto* m = &static_cast<ucontext_t*>(uc)->uc_mcontext;
            pc = m->pc; lr = m->regs[30]; }
#endif
  char line[320];
  int n = std::snprintf(line, sizeof line,
      "checkpoint app_crash sig=%d code=%d addr=%p tid=%ld "
      "pc=0x%llx lr=0x%llx app_started=%d\n",
      sig, si ? si->si_code : 0, si ? si->si_addr : nullptr,
      (long)syscall(SYS_gettid), pc, lr,
      g_app_started.load() ? 1 : 0);
  if (n > 0) {
    if (g_crash_fd >= 0) { ssize_t w = write(g_crash_fd, line, n);
                           (void)w; fsync(g_crash_fd); }
    ssize_t w = write(2, line, (size_t)n); (void)w;
  }
  // Synchronous faults re-fault on return into the restored
  // handler; abort/trap/sys would silently continue, so re-raise.
  if (sig == SIGABRT || sig == SIGTRAP || sig == SIGSYS)
    raise(sig);
}
void install_crash_logger(const std::string& files_dir) {
  static std::once_flag once;
  std::call_once(once, [&] {
    std::string path = files_dir + "/crash.log";
    g_crash_fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    struct sigaction sa = {};
    sa.sa_sigaction = on_shell_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < 7; i++)
      sigaction(kCrashSignals[i], &sa, &g_crash_old[i]);
    std::atexit([] {
      static const char m[] = "checkpoint app_close reason=atexit\n";
      if (g_crash_fd >= 0) { ssize_t w = write(g_crash_fd, m, sizeof(m) - 1);
                             (void)w; fsync(g_crash_fd); }
    });
    shell_log("[crash-log] installed fd=" +
              std::to_string(g_crash_fd) + " path=" + path);
  });
}

struct Renderer {
  VkInstance instance = VK_NULL_HANDLE;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkSemaphore image_available = VK_NULL_HANDLE;
  VkSemaphore render_finished = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  std::vector<VkImage> images;
  VkFormat format = VK_FORMAT_UNDEFINED;
  Extent2D extent{};
  bool swapchain_created_once = false;
  PresentAccounting accounting;
  uint64_t frame = 0;
  std::string device_name;
};

bool has_extension(const std::vector<VkExtensionProperties>& exts,
                   const char* name) {
  for (const auto& e : exts) {
    if (std::string(e.extensionName) == name) return true;
  }
  return false;
}

void destroy_swapchain(Renderer& r) {
  if (r.device != VK_NULL_HANDLE) vkDeviceWaitIdle(r.device);
  if (r.swapchain != VK_NULL_HANDLE) {
    vkDestroySwapchainKHR(r.device, r.swapchain, nullptr);
    r.swapchain = VK_NULL_HANDLE;
  }
  r.images.clear();
  r.extent = {};
}

void destroy_all(Renderer& r) {
  destroy_swapchain(r);
  if (r.device != VK_NULL_HANDLE) {
    if (r.fence) vkDestroyFence(r.device, r.fence, nullptr);
    if (r.image_available) vkDestroySemaphore(r.device, r.image_available, nullptr);
    if (r.render_finished) vkDestroySemaphore(r.device, r.render_finished, nullptr);
    if (r.pool) vkDestroyCommandPool(r.device, r.pool, nullptr);
    vkDestroyDevice(r.device, nullptr);
    r.device = VK_NULL_HANDLE;
  }
  if (r.instance != VK_NULL_HANDLE) {
    if (r.surface) vkDestroySurfaceKHR(r.instance, r.surface, nullptr);
    vkDestroyInstance(r.instance, nullptr);
    r.instance = VK_NULL_HANDLE;
    r.surface = VK_NULL_HANDLE;
  }
}

bool create_swapchain(Renderer& r, std::string& error) {
  VkSurfaceCapabilitiesKHR caps{};
  VkResult res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(r.physical, r.surface, &caps);
  if (res != VK_SUCCESS) {
    error = fmt("vkGetPhysicalDeviceSurfaceCapabilitiesKHR=%d", (int)res);
    return false;
  }
  Extent2D extent = choose_swapchain_extent(
      {caps.currentExtent.width, caps.currentExtent.height},
      {g_desired_w.load(), g_desired_h.load()},
      {caps.minImageExtent.width, caps.minImageExtent.height},
      {caps.maxImageExtent.width, caps.maxImageExtent.height});
  if (!extent_ready(extent)) {
    error = "surface extent not ready (0 size)";
    return false;
  }
  if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
    error = "swapchain images do not support TRANSFER_DST clear";
    return false;
  }

  uint32_t format_count = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(r.physical, r.surface, &format_count, nullptr);
  std::vector<VkSurfaceFormatKHR> formats(format_count);
  vkGetPhysicalDeviceSurfaceFormatsKHR(r.physical, r.surface, &format_count,
                                       formats.data());
  std::vector<int32_t> format_ids;
  VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  for (const auto& f : formats) format_ids.push_back((int32_t)f.format);
  int32_t chosen = choose_surface_format(format_ids.data(), format_ids.size());
  if (chosen < 0) {
    error = "no supported BGRA/RGBA8 surface format";
    return false;
  }
  for (const auto& f : formats) {
    if ((int32_t)f.format == chosen) color_space = f.colorSpace;
  }

  uint32_t mode_count = 0;
  vkGetPhysicalDeviceSurfacePresentModesKHR(r.physical, r.surface, &mode_count, nullptr);
  std::vector<VkPresentModeKHR> modes(mode_count);
  vkGetPhysicalDeviceSurfacePresentModesKHR(r.physical, r.surface, &mode_count,
                                            modes.data());
  std::vector<int32_t> mode_ids;
  for (auto m : modes) mode_ids.push_back((int32_t)m);
  VkPresentModeKHR present_mode =
      (VkPresentModeKHR)choose_present_mode(mode_ids.data(), mode_ids.size());

  VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  if (!(caps.supportedCompositeAlpha & alpha)) {
    alpha = (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha &
                                          ~(caps.supportedCompositeAlpha - 1));
  }

  destroy_swapchain(r);
  VkSwapchainCreateInfoKHR info{};
  info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  info.surface = r.surface;
  info.minImageCount = choose_image_count(caps.minImageCount, caps.maxImageCount);
  info.imageFormat = (VkFormat)chosen;
  info.imageColorSpace = color_space;
  info.imageExtent = {extent.width, extent.height};
  info.imageArrayLayers = 1;
  info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  info.preTransform = caps.currentTransform;
  info.compositeAlpha = alpha;
  info.presentMode = present_mode;
  info.clipped = VK_TRUE;
  info.oldSwapchain = VK_NULL_HANDLE;
  res = vkCreateSwapchainKHR(r.device, &info, nullptr, &r.swapchain);
  if (res != VK_SUCCESS) {
    error = fmt("vkCreateSwapchainKHR=%d", (int)res);
    return false;
  }
  uint32_t image_count = 0;
  vkGetSwapchainImagesKHR(r.device, r.swapchain, &image_count, nullptr);
  r.images.resize(image_count);
  vkGetSwapchainImagesKHR(r.device, r.swapchain, &image_count, r.images.data());
  r.format = (VkFormat)chosen;
  r.extent = extent;
  if (r.swapchain_created_once) r.accounting.record_recreation();
  r.swapchain_created_once = true;
  shell_log(fmt("[vk-clear-v1] swapchain extent=%ux%u format=%d presentMode=%d "
                "images=%u recreations=%llu",
                extent.width, extent.height, chosen, (int)present_mode,
                image_count,
                (unsigned long long)r.accounting.recreations));
  return true;
}

bool init_vulkan(Renderer& r, ANativeWindow* window, std::string& error) {
  uint32_t ext_count = 0;
  VkResult res = vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr);
  if (res != VK_SUCCESS) {
    error = fmt("vkEnumerateInstanceExtensionProperties=%d (no Vulkan loader/driver?)",
                (int)res);
    return false;
  }
  std::vector<VkExtensionProperties> exts(ext_count);
  vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, exts.data());
  if (!has_extension(exts, VK_KHR_SURFACE_EXTENSION_NAME) ||
      !has_extension(exts, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME)) {
    error = "VK_KHR_surface / VK_KHR_android_surface not available";
    return false;
  }
  const char* enabled_exts[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
  VkApplicationInfo app{};
  app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app.pApplicationName = "Devil May Cry 5 (recomp shell diagnostic)";
  app.applicationVersion = 1;
  app.pEngineName = "dmc5rt";
  app.apiVersion = VK_API_VERSION_1_0;
  VkInstanceCreateInfo instance_info{};
  instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  instance_info.pApplicationInfo = &app;
  instance_info.enabledExtensionCount = 2;
  instance_info.ppEnabledExtensionNames = enabled_exts;
  res = vkCreateInstance(&instance_info, nullptr, &r.instance);
  if (res != VK_SUCCESS) {
    error = fmt("vkCreateInstance=%d", (int)res);
    return false;
  }

  VkAndroidSurfaceCreateInfoKHR surface_info{};
  surface_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
  surface_info.window = window;
  res = vkCreateAndroidSurfaceKHR(r.instance, &surface_info, nullptr, &r.surface);
  if (res != VK_SUCCESS) {
    error = fmt("vkCreateAndroidSurfaceKHR=%d", (int)res);
    return false;
  }

  uint32_t device_count = 0;
  vkEnumeratePhysicalDevices(r.instance, &device_count, nullptr);
  if (device_count == 0) {
    error = "no Vulkan physical devices";
    return false;
  }
  std::vector<VkPhysicalDevice> devices(device_count);
  vkEnumeratePhysicalDevices(r.instance, &device_count, devices.data());
  for (VkPhysicalDevice dev : devices) {
    uint32_t dev_ext_count = 0;
    vkEnumerateDeviceExtensionProperties(dev, nullptr, &dev_ext_count, nullptr);
    std::vector<VkExtensionProperties> dev_exts(dev_ext_count);
    vkEnumerateDeviceExtensionProperties(dev, nullptr, &dev_ext_count, dev_exts.data());
    if (!has_extension(dev_exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(dev, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(dev, &family_count, families.data());
    for (uint32_t i = 0; i < family_count; ++i) {
      VkBool32 present = VK_FALSE;
      vkGetPhysicalDeviceSurfaceSupportKHR(dev, i, r.surface, &present);
      if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
        r.physical = dev;
        r.queue_family = i;
        break;
      }
    }
    if (r.physical != VK_NULL_HANDLE) break;
  }
  if (r.physical == VK_NULL_HANDLE) {
    error = "no physical device with graphics+present queue and VK_KHR_swapchain";
    return false;
  }
  VkPhysicalDeviceProperties props{};
  vkGetPhysicalDeviceProperties(r.physical, &props);
  r.device_name = props.deviceName;
  shell_log(fmt("[vk-clear-v1] device=%s api=%u.%u.%u driver=0x%x vendor=0x%x "
                "queueFamily=%u",
                props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
                VK_VERSION_MINOR(props.apiVersion),
                VK_VERSION_PATCH(props.apiVersion), props.driverVersion,
                props.vendorID, r.queue_family));

  float priority = 1.0f;
  VkDeviceQueueCreateInfo queue_info{};
  queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  queue_info.queueFamilyIndex = r.queue_family;
  queue_info.queueCount = 1;
  queue_info.pQueuePriorities = &priority;
  const char* device_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo device_info{};
  device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  device_info.queueCreateInfoCount = 1;
  device_info.pQueueCreateInfos = &queue_info;
  device_info.enabledExtensionCount = 1;
  device_info.ppEnabledExtensionNames = device_exts;
  res = vkCreateDevice(r.physical, &device_info, nullptr, &r.device);
  if (res != VK_SUCCESS) {
    error = fmt("vkCreateDevice=%d", (int)res);
    return false;
  }
  vkGetDeviceQueue(r.device, r.queue_family, 0, &r.queue);

  VkCommandPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = r.queue_family;
  if (vkCreateCommandPool(r.device, &pool_info, nullptr, &r.pool) != VK_SUCCESS) {
    error = "vkCreateCommandPool failed";
    return false;
  }
  VkCommandBufferAllocateInfo cmd_info{};
  cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cmd_info.commandPool = r.pool;
  cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cmd_info.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(r.device, &cmd_info, &r.cmd) != VK_SUCCESS) {
    error = "vkAllocateCommandBuffers failed";
    return false;
  }
  VkSemaphoreCreateInfo sem_info{};
  sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  VkFenceCreateInfo fence_info{};
  fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  if (vkCreateSemaphore(r.device, &sem_info, nullptr, &r.image_available) != VK_SUCCESS ||
      vkCreateSemaphore(r.device, &sem_info, nullptr, &r.render_finished) != VK_SUCCESS ||
      vkCreateFence(r.device, &fence_info, nullptr, &r.fence) != VK_SUCCESS) {
    error = "semaphore/fence creation failed";
    return false;
  }
  return true;
}

PresentResult draw_frame(Renderer& r) {
  vkWaitForFences(r.device, 1, &r.fence, VK_TRUE, UINT64_MAX);
  uint32_t image_index = 0;
  VkResult res = vkAcquireNextImageKHR(r.device, r.swapchain, 1000000000ull,
                                       r.image_available, VK_NULL_HANDLE,
                                       &image_index);
  if (res == VK_ERROR_OUT_OF_DATE_KHR) return PresentResult::OutOfDate;
  if (res == VK_ERROR_SURFACE_LOST_KHR) return PresentResult::SurfaceLost;
  if (res == VK_TIMEOUT || res == VK_NOT_READY) return PresentResult::NotReady;
  if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) return PresentResult::Error;
  const bool acquire_suboptimal = (res == VK_SUBOPTIMAL_KHR);

  vkResetFences(r.device, 1, &r.fence);
  vkResetCommandBuffer(r.cmd, 0);
  VkCommandBufferBeginInfo begin{};
  begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(r.cmd, &begin);

  VkImage image = r.images[image_index];
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcAccessMask = 0;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(r.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &barrier);

  ClearColor color = clear_color_for_frame(r.frame);
  VkClearColorValue clear{};
  clear.float32[0] = color.r;
  clear.float32[1] = color.g;
  clear.float32[2] = color.b;
  clear.float32[3] = color.a;
  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(r.cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       &clear, 1, &range);

  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = 0;
  vkCmdPipelineBarrier(r.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &barrier);
  vkEndCommandBuffer(r.cmd);

  VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.waitSemaphoreCount = 1;
  submit.pWaitSemaphores = &r.image_available;
  submit.pWaitDstStageMask = &wait_stage;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &r.cmd;
  submit.signalSemaphoreCount = 1;
  submit.pSignalSemaphores = &r.render_finished;
  res = vkQueueSubmit(r.queue, 1, &submit, r.fence);
  if (res != VK_SUCCESS) return PresentResult::Error;

  VkPresentInfoKHR present{};
  present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  present.waitSemaphoreCount = 1;
  present.pWaitSemaphores = &r.render_finished;
  present.swapchainCount = 1;
  present.pSwapchains = &r.swapchain;
  present.pImageIndices = &image_index;
  res = vkQueuePresentKHR(r.queue, &present);
  if (res == VK_ERROR_OUT_OF_DATE_KHR) return PresentResult::OutOfDate;
  if (res == VK_ERROR_SURFACE_LOST_KHR) return PresentResult::SurfaceLost;
  if (res == VK_SUBOPTIMAL_KHR || acquire_suboptimal) return PresentResult::Suboptimal;
  if (res != VK_SUCCESS) return PresentResult::Error;
  return PresentResult::Presented;
}

void render_thread_main(ANativeWindow* window) {
  Renderer r;
  std::string error;
  if (!init_vulkan(r, window, error)) {
    shell_log("[vk-clear-v1] FALLBACK no Vulkan clear loop: " + error);
    set_status("Vulkan unavailable: " + error);
    destroy_all(r);
    ANativeWindow_release(window);
    g_running = false;
    return;
  }
  set_status("Vulkan clear loop starting on " + r.device_name);
  while (g_running.load()) {
    if (g_paused.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    if (r.swapchain == VK_NULL_HANDLE || g_recreate.exchange(false)) {
      if (!create_swapchain(r, error)) {
        r.accounting.record(PresentResult::NotReady, r.frame,
                            clear_color_for_frame(r.frame), r.extent);
        set_status("swapchain not ready: " + error);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
    }
    PresentResult result = draw_frame(r);
    r.accounting.record(result, r.frame, clear_color_for_frame(r.frame),
                        r.extent);
    ++r.frame;
    if (present_result_needs_recreate(result)) g_recreate = true;
    if (result == PresentResult::SurfaceLost) {
      shell_log("[vk-clear-v1] surface lost; stopping clear loop");
      break;
    }
    if (r.accounting.presented > 0 && r.accounting.presented % 60 == 0 &&
        present_result_was_presented(result)) {
      shell_log(fmt("[vk-clear-v1] presents=%llu dropped=%llu skipped=%llu "
                    "recreations=%llu extent=%ux%u color=0x%08x",
                    (unsigned long long)r.accounting.presented,
                    (unsigned long long)r.accounting.dropped,
                    (unsigned long long)r.accounting.skipped,
                    (unsigned long long)r.accounting.recreations,
                    r.extent.width, r.extent.height,
                    r.accounting.last_color_rgba8));
      set_status(fmt("Vulkan clear: presents=%llu dropped=%llu recreations=%llu "
                     "%ux%u on %s",
                     (unsigned long long)r.accounting.presented,
                     (unsigned long long)r.accounting.dropped,
                     (unsigned long long)r.accounting.recreations,
                     r.extent.width, r.extent.height, r.device_name.c_str()));
    }
  }
  shell_log(fmt("[vk-clear-v1] loop stopped presents=%llu dropped=%llu "
                "recreations=%llu",
                (unsigned long long)r.accounting.presented,
                (unsigned long long)r.accounting.dropped,
                (unsigned long long)r.accounting.recreations));
  destroy_all(r);
  ANativeWindow_release(window);
}

void stop_render_thread() {
  g_running = false;
  if (g_thread.joinable()) g_thread.join();
  g_window = nullptr;
}
void release_dxvk_window() {
  if (g_dxvk_window) {
    dx11_set_host_window(nullptr);
    ANativeWindow_release(g_dxvk_window);
    g_dxvk_window = nullptr;
  }
}
// GPU busy % for HUD: exact source adapted from user's Rise/Shadow
// ports (Rinto02/rise-of-the-tomb-raider-android-aot
// android/native/android_main.c, same in Shadow), his own repos.
// kgsl sysfs load nodes are blocked for apps on Redmi Turbo 4 Pro /
// Adreno 825, so sample KGSL memstore instead (Winlator Ludashi /
// Bannerlator approach, proven in Rise on this device 73-95% load):
// map memstore read-only (KGSL_PROP_DEVICE_SHADOW); each context
// entry start!=end-of-pipe timestamps = work on GPU. 5ms sampler
// thread -> busy share. -1 unavailable, HUD shows --, never fake.
struct KgslShadowProp { unsigned long gpuaddr; size_t size; unsigned int flags; };
struct KgslGetProperty { unsigned int type; void* value; size_t sizebytes; };
std::atomic<uint64_t> g_gpu_busy_samples{0}, g_gpu_samples{0};
std::atomic<int> g_gpu_sampler_state{0};  // 0 untried 1 running -1 n/a
void gpu_sampler_thread() {
  int fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
  if (fd < 0) { g_gpu_sampler_state = -1; return; }
  KgslShadowProp shadow{};
  KgslGetProperty prop{2 /*KGSL_PROP_DEVICE_SHADOW*/, &shadow, sizeof(shadow)};
  if (ioctl(fd, _IOWR(0x09, 0x02, KgslGetProperty), &prop) != 0 || shadow.size == 0) {
    close(fd); g_gpu_sampler_state = -1; return;
  }
  void* map = mmap(nullptr, shadow.size, PROT_READ, MAP_SHARED, fd, (off_t)shadow.gpuaddr);
  if (map == MAP_FAILED) { close(fd); g_gpu_sampler_state = -1; return; }
  const size_t entry_words = 10;
  const size_t entries = shadow.size / (entry_words * sizeof(uint32_t));
  if (entries < 8) { g_gpu_sampler_state = -1; return; }
  const volatile uint32_t* mem = (const volatile uint32_t*)map;
  const size_t first_ring = entries - 6;
  int live[96]; int n_live = 0, until_scan = 0;
  for (;;) {
    if (g_paused.load()) {
      struct timespec bg{0, 250000000}; nanosleep(&bg, nullptr); continue;
    }
    if (until_scan-- <= 0) {
      n_live = 0;
      for (size_t id = 1; id < entries && n_live < 96; id++) {
        const volatile uint32_t* e = mem + id * entry_words;
        if (e[0] != 0 || id >= first_ring) live[n_live++] = (int)id;
      }
      until_scan = 40;
    }
    int busy = 0;
    for (int i = 0; i < n_live; i++) {
      const volatile uint32_t* e = mem + (size_t)live[i] * entry_words;
      if (e[0] != e[2]) { busy = 1; break; }
    }
    if (busy) g_gpu_busy_samples.fetch_add(1, std::memory_order_relaxed);
    g_gpu_samples.fetch_add(1, std::memory_order_relaxed);
    struct timespec ts{0, 5000000}; nanosleep(&ts, nullptr);
  }
}
int gpu_busy_percent() {
  int expected = 0;
  if (g_gpu_sampler_state.compare_exchange_strong(expected, 1)) {
    try { std::thread(gpu_sampler_thread).detach(); }
    catch (...) { g_gpu_sampler_state = -1; }
  }
  if (g_gpu_sampler_state.load() < 0) return -1;
  static uint64_t last_busy = 0, last_samples = 0;
  uint64_t busy = g_gpu_busy_samples.load(std::memory_order_relaxed);
  uint64_t samples = g_gpu_samples.load(std::memory_order_relaxed);
  uint64_t d = samples - last_samples;
  if (d < 50) return -1;
  int pct = (int)((busy - last_busy) * 100 / d);
  last_busy = busy; last_samples = samples;
  return pct;
}

}  // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeInit(JNIEnv* env, jobject,
                                                    jstring lib_dir,
                                                    jstring files_dir,
                                                    jint dxvk_mode) {
  auto read = [&](jstring v) {
    if (!v) return std::string();
    const char* t = env->GetStringUTFChars(v, nullptr);
    std::string out = t ? t : "";
    if (t) env->ReleaseStringUTFChars(v, t);
    return out;
  };
  g_lib_dir = read(lib_dir);
  g_files_dir = read(files_dir);
  g_dxvk_mode = (int)dxvk_mode;
  install_crash_logger(g_files_dir);
  shell_log(fmt("[dxvk-shell-v1] init mode=%d lib_dir=%s files_dir=%s "
                "libs_present=%d",
                g_dxvk_mode, g_lib_dir.c_str(), g_files_dir.c_str(),
                dxvk_libs_present(g_lib_dir.c_str()) ? 1 : 0));
}


JNIEXPORT jstring JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeSetGpuDriver(
    JNIEnv* env, jobject, jstring mode, jstring dir, jstring lib,
    jstring name) {
  auto read = [&](jstring v) {
    if (!v) return std::string();
    const char* t = env->GetStringUTFChars(v, nullptr);
    std::string out = t ? t : "";
    if (t) env->ReleaseStringUTFChars(v, t);
    return out;
  };
  std::string result = set_gpu_driver(read(mode), read(dir), read(lib),
                                      read(name));
  set_status(result);
  return env->NewStringUTF(result.c_str());
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeSurfaceCreated(JNIEnv* env,
                                                              jobject,
                                                              jobject surface) {
  stop_render_thread();
  release_dxvk_window();
  ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
  if (window && g_dxvk_mode != 0) {
    // Guest display/swapchain is 1920x1080; panel surface is
    // 2620x1215. Without this the Vulkan surface currentExtent
    // never matches the DXVK swapchain extent, every Present
    // returns VK_SUBOPTIMAL_KHR and DXVK recreates the swapchain
    // per frame (123x in the 2026-12-28 presents=120 log).
    // Pin buffers to guest size; compositor scales to panel.
    int32_t sw = ANativeWindow_getWidth(window);
    int32_t sh = ANativeWindow_getHeight(window);
    int32_t rc = ANativeWindow_setBuffersGeometry(
        window, 1280, 720, WINDOW_FORMAT_RGBA_8888);
    shell_log(fmt("[shell-v1] buffers geometry %dx%d -> 1280x720 rc=%d",
                  (int)sw, (int)sh, (int)rc));
  }
  DxvkShellMode mode = g_dxvk_mode == 0   ? DxvkShellMode::Off
                       : g_dxvk_mode == 1 ? DxvkShellMode::Force
                                          : DxvkShellMode::Auto;
  // Sets host window + DMC5RT_DXVK/DXVK_DIR/WSI env, probes backend.
  DxvkShellSetup setup = dxvk_shell_setup(
      mode, g_lib_dir.c_str(), g_files_dir.c_str(), window);
  shell_log(fmt("[dxvk-shell-v1] mode=%d enabled=%d libs=%d window=%d "
                "backend=%d clear_loop=%d reason=%s dir=%s",
                g_dxvk_mode, setup.enabled ? 1 : 0,
                setup.libs_present ? 1 : 0, setup.window_set ? 1 : 0,
                setup.backend_ok ? 1 : 0, setup.run_clear_loop ? 1 : 0,
                setup.reason, g_lib_dir.c_str()));
  if (!window) {
    shell_log("[shell-v1] ANativeWindow_fromSurface returned null; no clear loop");
    set_status(std::string("surface error: ANativeWindow null (dxvk ") +
               setup.reason + ")");
    return;
  }
  if (!setup.run_clear_loop) {
    // DXVK owns the surface; clear loop must not fight its
    // swapchain. Game code runs from the Termux-built library
    // (Load libs + START); until it presents a drawn frame the
    // screen is black and the status milestone line + LOG say
    // how far init got. No frame claim.
    g_dxvk_window = window;  // released on surfaceDestroyed
    if (g_app_started && g_lib_set_window) {
      // Return from recents/lock: hand the NEW window to the game
      // lib; its next Present recreates the swapchain surface.
      ANativeWindow_acquire(window);
      if (g_lib_window) ANativeWindow_release(g_lib_window);
      g_lib_window = window;
      g_lib_set_window(window);
      g_surface_lost_after_start = false;
      set_status("surface restored: game resuming (no restart)");
      shell_log("[shell-v1] bg surface restored, window handed to lib");
    } else if (setup.enabled) {
      set_status("DXVK bridge ready (libs+window+backend ok); "
                 "Load libs + START, no frame yet");
    } else {
      set_status(fmt("DXVK FAIL reason=%s libs=%d backend=%d dir=%s "
                     "(honest fail, no fake frame)",
                     setup.reason, setup.libs_present ? 1 : 0,
                     setup.backend_ok ? 1 : 0, g_lib_dir.c_str()));
    }
    return;
  }
  g_window = window;  // render thread releases it
  dx11_set_host_window(window);  // COM bridge swapchain host window
  g_running = true;
  g_recreate = true;
  shell_log(fmt("[shell-v1] surface created window=%dx%d, starting Vulkan clear thread",
                ANativeWindow_getWidth(window), ANativeWindow_getHeight(window)));
  g_thread = std::thread(render_thread_main, window);
}

// Loads libPath (and Termux's libc++ first, when imported beside it) and
// calls dmc5_app_run on its own thread. Returns a status line.
JNIEXPORT jstring JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeRunApp(
    JNIEnv* env, jobject, jstring lib_path, jstring cxx_path,
    jstring game_dir, jstring log_path) {
  auto read = [&](jstring v) {
    if (!v) return std::string();
    const char* t = env->GetStringUTFChars(v, nullptr);
    std::string out = t ? t : "";
    if (t) env->ReleaseStringUTFChars(v, t);
    return out;
  };
  auto reply = [&](const std::string& s) {
    shell_log("[app-lib-v1] " + s);
    return env->NewStringUTF(s.c_str());
  };
  std::string lib = read(lib_path), cxx = read(cxx_path),
              game = read(game_dir), log = read(log_path);
  if (!g_dxvk_window)
    return reply("FAIL no DXVK window (needs the DXVK APK, surface visible)");
  if (g_app_started) return reply("already started; close the app to run again");
  if (!cxx.empty() && !dlopen(cxx.c_str(), RTLD_NOW | RTLD_GLOBAL)) {
    const char* e = dlerror();
    return reply(std::string("FAIL libc++ load: ") + (e ? e : "?"));
  }
  void* h = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    const char* e = dlerror();
    return reply(std::string("FAIL load: ") + (e ? e : "?"));
  }
  g_lib_set_window = reinterpret_cast<SetWindowFn>(
      dlsym(h, "dmc5_app_set_window"));
  g_lib_present_count = reinterpret_cast<PresentCountFn>(
      dlsym(h, "dmc5_present_count"));
  shell_log(fmt("[shell-v1] lib set_window=%d (background survival)",
                g_lib_set_window ? 1 : 0));
  auto run = reinterpret_cast<Dmc5AppRunFn>(dlsym(h, DMC5_APP_RUN_SYMBOL));
  if (!run) return reply("FAIL library has no dmc5_app_run");
  if (g_app_started.exchange(true))
    return reply("already started; close the app to run again");
  ANativeWindow* window = g_dxvk_window;
  ANativeWindow_acquire(window);
  g_lib_window = window;  // released when a new surface replaces it
  // Initial hand-off too: game lib must know the real window
  // before its first CreateSwapChain, not only on surface recreate.
  if (g_lib_set_window) g_lib_set_window(window);
  std::string dxvk = g_lib_dir, files = g_files_dir;
  std::thread([=] {
    Dmc5AppParams p = {DMC5_APP_ABI, window, dxvk.c_str(), files.c_str(),
                       game.empty() ? nullptr : game.c_str(), log.c_str()};
    int rc = run(&p);
    std::fprintf(stderr, "checkpoint app_close reason=library_finished rc=%d\n", rc); std::fflush(stderr);
    set_status(fmt("library finished rc=%d (LOG top-right)", rc));
  }).detach();
  set_status("library running (LOG top-right)");
  return reply("started");
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeSurfaceChanged(JNIEnv*, jobject,
                                                              jint width,
                                                              jint height) {
  g_desired_w = width > 0 ? (uint32_t)width : 0;
  g_desired_h = height > 0 ? (uint32_t)height : 0;
  g_recreate = true;
  shell_log(fmt("[shell-v1] surface changed %dx%d (%s)",
                (int)width, (int)height,
                g_dxvk_window ? "DXVK mode: guest size unchanged, "
                                "no recreate queued"
                              : "swapchain recreate queued"));
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeSurfaceDestroyed(JNIEnv*, jobject) {
  shell_log("[shell-v1] surface destroyed; game holds occluded");
  if (g_app_started) g_surface_lost_after_start = true;
  if (g_lib_set_window) g_lib_set_window(nullptr);
  dx11_set_host_window(nullptr);
  stop_render_thread();
  release_dxvk_window();
  dx11_set_host_window(nullptr);
  set_status("surface destroyed");
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativePause(JNIEnv*, jobject) {
  g_paused = true;
  audio_pause();
  shell_log("[shell-v1] native pause (audio paused, buffered frames kept)");
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeResume(JNIEnv*, jobject) {
  g_paused = false;
  g_recreate = true;
  audio_resume();
  shell_log("[shell-v1] native resume (audio resumed/reopened if needed)");
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeLifecycle(JNIEnv* env, jobject,
                                                         jstring event) {
  const char* text = env->GetStringUTFChars(event, nullptr);
  shell_log(std::string("[shell-v1] lifecycle ") + (text ? text : "?"));
  if (text) env->ReleaseStringUTFChars(event, text);
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeOnTouch(JNIEnv*, jobject,
                                                       jint action, jfloat x,
                                                       jfloat y, jint pointer_id) {
  // MotionEvent actions: 0=DOWN 1=UP 2=MOVE 3=CANCEL 5=POINTER_DOWN 6=POINTER_UP
  static std::atomic<uint64_t> move_count{0};
  if (action == 2) {
    if (++move_count % 60 != 0) return;
  }
  uint32_t buttons = (action == 0 || action == 5 || action == 2) ? 1u : 0u;
  bool forwarded = input_post_pointer(0, (int32_t)x, (int32_t)y, buttons);
  shell_log(fmt("[input-v1] touch action=%d id=%d x=%.0f y=%.0f "
                "forwarded_to_runtime=%d (hwnd 0 stub until virtual window)",
                (int)action, (int)pointer_id, (double)x, (double)y,
                forwarded ? 1 : 0));
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeOnKey(JNIEnv*, jobject,
                                                     jint key_code, jboolean down,
                                                     jint repeat) {
  // Minimal Android->Win32 VK map for the shell; full map is Phase F work.
  uint32_t vk = 0;
  if (key_code >= 29 && key_code <= 54) vk = 0x41 + (uint32_t)(key_code - 29);  // A-Z
  else if (key_code == 19) vk = 0x26;   // DPAD_UP -> VK_UP
  else if (key_code == 20) vk = 0x28;   // DPAD_DOWN
  else if (key_code == 21) vk = 0x25;   // DPAD_LEFT
  else if (key_code == 22) vk = 0x27;   // DPAD_RIGHT
  else if (key_code == 66) vk = 0x0D;   // ENTER
  else if (key_code == 111) vk = 0x1B;  // ESCAPE
  bool forwarded = false;
  if (vk != 0) {
    forwarded = input_post_key(0, vk, down == JNI_TRUE,
                               (uint16_t)(repeat + 1));
  }
  shell_log(fmt("[input-v1] key android=%d vk=0x%x down=%d repeat=%d "
                "forwarded_to_runtime=%d (hwnd 0 stub until virtual window)",
                (int)key_code, vk, down == JNI_TRUE ? 1 : 0, (int)repeat,
                forwarded ? 1 : 0));
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeOnPadState(JNIEnv*, jobject,
                                                          jint buttons, jfloat lx,
                                                          jfloat ly, jfloat rx,
                                                          jfloat ry) {
  static std::atomic<int32_t> last_buttons{-1};
  PadState state;
  state.buttons = (uint32_t)buttons;
  state.lx = lx;
  state.ly = ly;
  state.rx = rx;
  state.ry = ry;
  input_set_pad_state(state);  // real runtime pad path
  if (last_buttons.exchange(buttons) != buttons) {
    shell_log(fmt("[input-v1] pad buttons=0x%x lx=%.2f ly=%.2f rx=%.2f ry=%.2f "
                  "(runtime pad_state updated)",
                  (unsigned)buttons, (double)lx, (double)ly, (double)rx,
                  (double)ry));
  }
}


JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeSetPrivateDir(JNIEnv* env,
                                                             jobject,
                                                             jstring dir) {
  const char* text = env->GetStringUTFChars(dir, nullptr);
  g_private_dir = text ? text : "";
  if (text) env->ReleaseStringUTFChars(dir, text);
  std::error_code ec;
  std::filesystem::create_directories(g_private_dir + "/saves", ec);
  std::filesystem::create_directories(g_private_dir + "/prepare", ec);
  setenv("DMC5RT_SAVE_DIR", (g_private_dir + "/saves").c_str(), 1);
  bool cache = std::filesystem::exists(
      g_private_dir + "/prepare/libdmc5gen.so", ec);
  audio_init();  // opens AAudio on Android; audible proof still pending
  shell_log(fmt("[prepare-v1] private_dir set saves=%s cache_lib=%d "
                "audio_device_open=%d (folder not selected yet)",
                (g_private_dir + "/saves").c_str(), cache ? 1 : 0,
                audio_device_open() ? 1 : 0));
}

JNIEXPORT jstring JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativePrepareEvaluate(
    JNIEnv* env, jobject, jobjectArray names, jlongArray sizes,
    jstring exe_sha) {
  PrepareInput in;
  jsize n = names ? env->GetArrayLength(names) : 0;
  jsize ns = sizes ? env->GetArrayLength(sizes) : 0;
  std::vector<jlong> sz(ns > 0 ? ns : 0);
  if (ns > 0) env->GetLongArrayRegion(sizes, 0, ns, sz.data());
  for (jsize i = 0; i < n; ++i) {
    auto name = (jstring)env->GetObjectArrayElement(names, i);
    const char* text = name ? env->GetStringUTFChars(name, nullptr) : nullptr;
    in.files.push_back({text ? text : "",
                        i < ns && sz[i] > 0 ? (uint64_t)sz[i] : 0});
    if (text) env->ReleaseStringUTFChars(name, text);
    if (name) env->DeleteLocalRef(name);
  }
  const char* sha = exe_sha ? env->GetStringUTFChars(exe_sha, nullptr) : nullptr;
  in.exe_sha256 = sha ? sha : "";
  if (sha) env->ReleaseStringUTFChars(exe_sha, sha);
  std::error_code ec;
  in.cached_lib_present = std::filesystem::exists(
      g_private_dir + "/prepare/libdmc5gen.so", ec);
  std::ifstream mf(g_private_dir + "/prepare/prepare.state");
  if (mf) {
    std::string text((std::istreambuf_iterator<char>(mf)),
                     std::istreambuf_iterator<char>());
    std::string sha2, ver;
    if (!prepare_manifest_parse(text, in.cached_cache_key, sha2, ver))
      in.cached_cache_key = "invalid-manifest";
  }
  PrepareVerdict v = prepare_evaluate(in);
  std::string out = fmt("[prepare-v1] state=%s cache_key=%s files=%zu",
                        prepare_state_name(v.state),
                        v.cache_key.empty() ? "-" : v.cache_key.c_str(),
                        in.files.size());
  for (const auto& m : v.missing) out += " missing=" + m;
  for (const auto& w : v.warnings) out += "\n[prepare-v1] warning: " + w;
  for (const auto& r : v.reasons) out += "\n[prepare-v1] " + r;
  shell_log(out);
  set_status(out);
  return env->NewStringUTF(out.c_str());
}

JNIEXPORT jstring JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeSaveExport(JNIEnv* env,
                                                          jobject,
                                                          jstring path) {
  const char* text = env->GetStringUTFChars(path, nullptr);
  std::string dst = text ? text : "";
  if (text) env->ReleaseStringUTFChars(path, text);
  std::vector<uint8_t> bundle;
  std::string out;
  if (!save_export_bundle(bundle)) {
    out = "[save-v1] export FAILED (no readable saves or bundle too large)";
  } else {
    std::ofstream f(dst, std::ios::binary);
    f.write((const char*)bundle.data(), (std::streamsize)bundle.size());
    out = f ? fmt("[save-v1] export ok files=%zu bytes=%zu",
                  save_list().size(), bundle.size())
            : "[save-v1] export FAILED writing bundle file";
  }
  shell_log(out);
  return env->NewStringUTF(out.c_str());
}

JNIEXPORT jstring JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeSaveImport(JNIEnv* env,
                                                          jobject,
                                                          jstring path) {
  const char* text = env->GetStringUTFChars(path, nullptr);
  std::string src = text ? text : "";
  if (text) env->ReleaseStringUTFChars(path, text);
  std::ifstream f(src, std::ios::binary);
  std::vector<uint8_t> bundle((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
  std::vector<std::string> imported;
  std::string out;
  if (!f && bundle.empty()) {
    out = "[save-v1] import FAILED (bundle file unreadable)";
  } else if (!save_import_bundle(bundle, &imported)) {
    out = "[save-v1] import REJECTED (corrupt/invalid bundle; "
          "existing saves unchanged)";
  } else {
    out = fmt("[save-v1] import ok files=%zu (overwritten saves backed "
              "up under saves/backup/)", imported.size());
    for (const auto& name : imported) out += " " + name;
  }
  shell_log(out);
  return env->NewStringUTF(out.c_str());
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeOnDevicePresent(
    JNIEnv*, jobject, jint type, jboolean present) {
  bool ok = raw_input_set_device_present((uint32_t)type, present == JNI_TRUE);
  if (type == (jint)RIM_TYPEHID && present != JNI_TRUE)
    input_set_pad_state(PadState{});  // gamepad gone: no stuck buttons
  shell_log(fmt("[input-v1] device type=%d present=%d raw_input_notify=%d",
                (int)type, present == JNI_TRUE ? 1 : 0, ok ? 1 : 0));
}

JNIEXPORT void JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeOnTouchButton(
    JNIEnv*, jobject, jint bit, jboolean down) {
  uint32_t cur = g_touch_buttons.load();
  uint32_t next = down == JNI_TRUE ? (cur | (uint32_t)bit)
                                   : (cur & ~(uint32_t)bit);
  g_touch_buttons = next;
  PadState touch;
  touch.buttons = next;
  input_set_touch_pad_state(touch);
  shell_log(fmt("[input-v1] touch button bit=0x%x down=%d touch=0x%x "
                "effective=0x%x", (unsigned)bit,
                down == JNI_TRUE ? 1 : 0, next, pad_state().buttons));
}

JNIEXPORT jlong JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativePresentCount(JNIEnv*, jobject) {
  // -1 = old lib without the export; HUD shows --, never a
  // log-parsed spike value.
  return g_lib_present_count ? (jlong)g_lib_present_count() : -1;
}

JNIEXPORT jint JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeGpuBusyPercent(JNIEnv*, jobject) {
  return gpu_busy_percent();  // Rise/Shadow KGSL memstore sampler
}

JNIEXPORT jstring JNICALL
Java_dev_rinto02_dmc5recomp_MainActivity_nativeStatus(JNIEnv* env, jobject) {
  std::lock_guard<std::mutex> lock(g_status_mutex);
  return env->NewStringUTF(g_status.c_str());
}

}  // extern "C"

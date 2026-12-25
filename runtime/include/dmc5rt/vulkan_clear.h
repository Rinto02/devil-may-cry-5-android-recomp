#pragma once
#include <cstddef>
#include <cstdint>

namespace dmc5rt {
// Phase C/E prep: platform-neutral clear-color + present accounting for the
// Android Vulkan clear/present shell. No Vulkan/Android headers here so the
// logic is host-testable (tests/vulkan_clear_host_test.cpp); the Android
// native layer (android/app/src/main/cpp/native_main.cpp) translates these
// decisions to real Vk* calls. This is a diagnostic clear loop, NOT a D3D11
// implementation and NOT a game frame.

struct ClearColor {
  float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
};

// Clamp each channel to [0,1]; NaN becomes 0 (alpha NaN becomes 1, opaque).
ClearColor sanitize_clear_color(ClearColor c);
// Sanitized color packed as 0xAARRGGBB, for logs/status lines.
uint32_t pack_clear_color_rgba8(ClearColor c);
// Deterministic animated clear color: one full r/g/b cycle every 360 frames,
// so a screenshot/log pair can prove presents are advancing. Alpha is 1.
ClearColor clear_color_for_frame(uint64_t frame);

struct Extent2D {
  uint32_t width = 0, height = 0;
};
// Mirrors VkSurfaceCapabilitiesKHR extent choice: if current_extent is the
// 0xFFFFFFFF sentinel, clamp desired into [min_extent, max_extent]; otherwise
// the surface dictates current_extent. A zero dimension means "not ready".
Extent2D choose_swapchain_extent(Extent2D current_extent, Extent2D desired,
                                 Extent2D min_extent, Extent2D max_extent);
bool extent_ready(Extent2D e);

// VkPresentModeKHR values (kept numeric so this header stays Vulkan-free).
constexpr int32_t kPresentModeImmediate = 0;
constexpr int32_t kPresentModeMailbox = 1;
constexpr int32_t kPresentModeFifo = 2;        // always supported by spec
constexpr int32_t kPresentModeFifoRelaxed = 3;
// Prefer MAILBOX (low latency, no tearing), else FIFO. Never IMMEDIATE.
int32_t choose_present_mode(const int32_t* available, size_t count);

// VkFormat values for the surface formats we accept, in preference order.
constexpr int32_t kFormatB8G8R8A8Srgb = 50;
constexpr int32_t kFormatR8G8B8A8Srgb = 43;
constexpr int32_t kFormatB8G8R8A8Unorm = 44;
constexpr int32_t kFormatR8G8B8A8Unorm = 37;
// Pick the most preferred format present in `available`; -1 if none match.
int32_t choose_surface_format(const int32_t* available, size_t count);
// Image count: min+1 for headroom, clamped to max (max 0 = no limit).
uint32_t choose_image_count(uint32_t min_count, uint32_t max_count);

enum class PresentResult {
  Presented,    // vkQueuePresentKHR == VK_SUCCESS
  Suboptimal,   // presented, but swapchain should be recreated
  OutOfDate,    // not presented; swapchain must be recreated
  SurfaceLost,  // not presented; surface gone, stop until recreated
  NotReady,     // no surface/extent yet; frame skipped, not an error
  Error,        // any other VkResult failure
};
bool present_result_needs_recreate(PresentResult r);
bool present_result_was_presented(PresentResult r);

struct PresentAccounting {
  uint64_t presented = 0;
  uint64_t dropped = 0;      // OutOfDate / SurfaceLost / Error frames
  uint64_t skipped = 0;      // NotReady frames
  uint64_t recreations = 0;  // swapchain (re)creations after the first
  uint64_t last_frame = 0;   // frame index of the last recorded attempt
  uint32_t last_color_rgba8 = 0;
  Extent2D last_extent{};
  PresentResult last_result = PresentResult::NotReady;

  void record(PresentResult result, uint64_t frame, ClearColor color,
              Extent2D extent);
  void record_recreation() { ++recreations; }
  void reset();
};
}  // namespace dmc5rt

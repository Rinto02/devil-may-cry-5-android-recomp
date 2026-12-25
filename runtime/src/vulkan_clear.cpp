#include "dmc5rt/vulkan_clear.h"

#include <cmath>

namespace dmc5rt {
namespace {
float clamp01(float v, float nan_value) {
  if (std::isnan(v)) return nan_value;
  if (v < 0.0f) return 0.0f;
  if (v > 1.0f) return 1.0f;
  return v;
}
uint32_t channel8(float v) {
  return static_cast<uint32_t>(std::lround(clamp01(v, 0.0f) * 255.0f));
}
uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}
// Triangle wave in [0,1] with period 360, phase-shifted per channel.
float wave(uint64_t frame, uint64_t phase) {
  const uint64_t t = (frame + phase) % 360;
  const float x = static_cast<float>(t) / 180.0f;  // 0..2
  return x <= 1.0f ? x : 2.0f - x;
}
bool contains(const int32_t* values, size_t count, int32_t wanted) {
  for (size_t i = 0; i < count; ++i) {
    if (values[i] == wanted) return true;
  }
  return false;
}
}  // namespace

ClearColor sanitize_clear_color(ClearColor c) {
  return {clamp01(c.r, 0.0f), clamp01(c.g, 0.0f), clamp01(c.b, 0.0f),
          clamp01(c.a, 1.0f)};
}

uint32_t pack_clear_color_rgba8(ClearColor c) {
  const ClearColor s = sanitize_clear_color(c);
  const uint32_t a = static_cast<uint32_t>(
      std::lround(clamp01(s.a, 1.0f) * 255.0f));
  return (a << 24) | (channel8(s.r) << 16) | (channel8(s.g) << 8) |
         channel8(s.b);
}

ClearColor clear_color_for_frame(uint64_t frame) {
  // Dim (max 0.55) so the diagnostic screen is not a full-bright strobe.
  return {0.08f + 0.47f * wave(frame, 0), 0.08f + 0.47f * wave(frame, 120),
          0.08f + 0.47f * wave(frame, 240), 1.0f};
}

Extent2D choose_swapchain_extent(Extent2D current_extent, Extent2D desired,
                                 Extent2D min_extent, Extent2D max_extent) {
  if (current_extent.width != 0xFFFFFFFFu) return current_extent;
  return {clamp_u32(desired.width, min_extent.width, max_extent.width),
          clamp_u32(desired.height, min_extent.height, max_extent.height)};
}

bool extent_ready(Extent2D e) { return e.width > 0 && e.height > 0; }

int32_t choose_present_mode(const int32_t* available, size_t count) {
  if (available && contains(available, count, kPresentModeMailbox)) {
    return kPresentModeMailbox;
  }
  return kPresentModeFifo;  // guaranteed by the Vulkan spec
}

int32_t choose_surface_format(const int32_t* available, size_t count) {
  if (!available) return -1;
  // A single VK_FORMAT_UNDEFINED (0) entry means "any format"; take first pref.
  if (count == 1 && available[0] == 0) return kFormatB8G8R8A8Srgb;
  const int32_t prefs[] = {kFormatB8G8R8A8Srgb, kFormatR8G8B8A8Srgb,
                           kFormatB8G8R8A8Unorm, kFormatR8G8B8A8Unorm};
  for (int32_t pref : prefs) {
    if (contains(available, count, pref)) return pref;
  }
  return -1;
}

uint32_t choose_image_count(uint32_t min_count, uint32_t max_count) {
  uint32_t wanted = min_count + 1;
  if (max_count > 0 && wanted > max_count) wanted = max_count;
  return wanted;
}

bool present_result_needs_recreate(PresentResult r) {
  return r == PresentResult::Suboptimal || r == PresentResult::OutOfDate;
}

bool present_result_was_presented(PresentResult r) {
  return r == PresentResult::Presented || r == PresentResult::Suboptimal;
}

void PresentAccounting::record(PresentResult result, uint64_t frame,
                               ClearColor color, Extent2D extent) {
  last_result = result;
  last_frame = frame;
  last_color_rgba8 = pack_clear_color_rgba8(color);
  last_extent = extent;
  if (present_result_was_presented(result)) {
    ++presented;
  } else if (result == PresentResult::NotReady) {
    ++skipped;
  } else {
    ++dropped;
  }
}

void PresentAccounting::reset() { *this = PresentAccounting{}; }
}  // namespace dmc5rt

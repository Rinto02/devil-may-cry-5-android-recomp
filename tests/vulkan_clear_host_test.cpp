#include "dmc5rt/vulkan_clear.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace dmc5rt;

static bool near(float a, float b) { return std::fabs(a - b) < 1e-6f; }

int main() {
  // Sanitize: clamp out-of-range, NaN -> 0 (alpha NaN -> opaque).
  const float nan = std::numeric_limits<float>::quiet_NaN();
  ClearColor s = sanitize_clear_color({-1.0f, 2.0f, nan, nan});
  assert(near(s.r, 0.0f) && near(s.g, 1.0f) && near(s.b, 0.0f));
  assert(near(s.a, 1.0f));
  assert(pack_clear_color_rgba8({1.0f, 0.0f, 0.0f, 1.0f}) == 0xFFFF0000u);
  assert(pack_clear_color_rgba8({0.0f, 0.0f, 0.0f, 0.0f}) == 0x00000000u);
  assert(pack_clear_color_rgba8({2.0f, -1.0f, nan, nan}) == 0xFFFF0000u);

  // Animated color: deterministic, in range, changes over time, period 360.
  ClearColor f0 = clear_color_for_frame(0);
  ClearColor f0_again = clear_color_for_frame(360);
  ClearColor f90 = clear_color_for_frame(90);
  assert(near(f0.r, f0_again.r) && near(f0.g, f0_again.g));
  assert(!near(f0.r, f90.r));
  for (uint64_t f = 0; f < 720; ++f) {
    ClearColor c = clear_color_for_frame(f);
    assert(c.r >= 0.0f && c.r <= 1.0f && c.g >= 0.0f && c.g <= 1.0f);
    assert(c.b >= 0.0f && c.b <= 1.0f && near(c.a, 1.0f));
  }

  // Extent: surface-dictated wins; sentinel clamps desired into [min,max].
  Extent2D e = choose_swapchain_extent({1920, 1080}, {800, 600}, {1, 1},
                                       {4096, 4096});
  assert(e.width == 1920 && e.height == 1080);
  e = choose_swapchain_extent({0xFFFFFFFFu, 0xFFFFFFFFu}, {8000, 10},
                              {320, 240}, {2560, 1440});
  assert(e.width == 2560 && e.height == 240);
  assert(extent_ready({1, 1}) && !extent_ready({0, 1080}));

  // Present mode: MAILBOX preferred, FIFO fallback, never IMMEDIATE.
  const int32_t modes_all[] = {kPresentModeImmediate, kPresentModeMailbox,
                               kPresentModeFifo};
  assert(choose_present_mode(modes_all, 3) == kPresentModeMailbox);
  const int32_t modes_fifo[] = {kPresentModeImmediate, kPresentModeFifo};
  assert(choose_present_mode(modes_fifo, 2) == kPresentModeFifo);
  assert(choose_present_mode(nullptr, 0) == kPresentModeFifo);

  // Surface format preference + UNDEFINED-any + no-match.
  const int32_t fmts[] = {kFormatR8G8B8A8Unorm, kFormatB8G8R8A8Srgb};
  assert(choose_surface_format(fmts, 2) == kFormatB8G8R8A8Srgb);
  const int32_t fmt_any[] = {0};
  assert(choose_surface_format(fmt_any, 1) == kFormatB8G8R8A8Srgb);
  const int32_t fmt_none[] = {999};
  assert(choose_surface_format(fmt_none, 1) == -1);
  assert(choose_surface_format(nullptr, 0) == -1);

  // Image count: min+1, clamped to max, max 0 = unlimited.
  assert(choose_image_count(2, 0) == 3);
  assert(choose_image_count(2, 2) == 2);
  assert(choose_image_count(1, 4) == 2);

  // Present accounting across every result kind.
  PresentAccounting acc;
  acc.record(PresentResult::Presented, 0, {1, 0, 0, 1}, {1920, 1080});
  acc.record(PresentResult::Suboptimal, 1, {0, 1, 0, 1}, {1920, 1080});
  acc.record(PresentResult::OutOfDate, 2, {0, 0, 1, 1}, {1080, 1920});
  acc.record(PresentResult::SurfaceLost, 3, {0, 0, 0, 1}, {0, 0});
  acc.record(PresentResult::NotReady, 4, {0, 0, 0, 1}, {0, 0});
  acc.record(PresentResult::Error, 5, {0, 0, 0, 1}, {1920, 1080});
  acc.record_recreation();
  assert(acc.presented == 2 && acc.dropped == 3 && acc.skipped == 1);
  assert(acc.recreations == 1 && acc.last_frame == 5);
  assert(acc.last_result == PresentResult::Error);
  assert(present_result_needs_recreate(PresentResult::OutOfDate));
  assert(present_result_needs_recreate(PresentResult::Suboptimal));
  assert(!present_result_needs_recreate(PresentResult::Presented));
  assert(present_result_was_presented(PresentResult::Suboptimal));
  assert(!present_result_was_presented(PresentResult::OutOfDate));
  acc.reset();
  assert(acc.presented == 0 && acc.dropped == 0 && acc.recreations == 0);

  std::puts("[vulkan-clear-host-test] clear color, extent/format/mode choice "
            "and present accounting OK");
  return 0;
}

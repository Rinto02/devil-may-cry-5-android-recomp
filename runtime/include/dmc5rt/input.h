#pragma once
#include <cstdint>
namespace dmc5rt {
// Touch layout: Y melee, X shoot, B jump, A evade, RB lock-on,
// RT Devil Trigger, LB Breaker, LT Exceed, d-pad styles.
struct PadState { uint32_t buttons = 0; float lx=0, ly=0, rx=0, ry=0; };
PadState pad_state();
}  // namespace dmc5rt

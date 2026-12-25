#pragma once
#include <cstdint>
namespace dmc5rt {
// Touch layout: Y melee, X shoot, B jump, A evade, RB lock-on,
// RT Devil Trigger, LB Breaker, LT Exceed, d-pad styles.
struct PadState { uint32_t buttons = 0; float lx=0, ly=0, rx=0, ry=0; };
PadState pad_state();
void input_set_pad_state(const PadState& state);
void input_clear();

// Called by an Android/JNI or gamepad frontend. Coordinates are client-space
// pixels; key messages use Win32 virtual-key values.
bool input_post_key(uint64_t hwnd, uint32_t virtual_key, bool down,
                    uint16_t repeat_count = 1);
bool input_post_pointer(uint64_t hwnd, int32_t x, int32_t y,
                        uint32_t buttons);
bool input_post_mouse_button(uint64_t hwnd, uint32_t button,
                             int32_t x, int32_t y, bool down);
}  // namespace dmc5rt

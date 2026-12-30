#pragma once
#include <cstdint>
namespace dmc5rt {
// Touch/gamepad layout (Phase G.5): Y melee, X shoot, B jump, A evade,
// RB lock-on, RT Devil Trigger, LB Breaker, LT Exceed, d-pad styles.
// Bit order is shared with the Android shell (MainActivity.padBitForKey).
enum PadButton : uint32_t {
  PAD_Y = 1u << 0, PAD_X = 1u << 1, PAD_B = 1u << 2, PAD_A = 1u << 3,
  PAD_RB = 1u << 4, PAD_RT = 1u << 5, PAD_LB = 1u << 6, PAD_LT = 1u << 7,
  PAD_DPAD_UP = 1u << 8, PAD_DPAD_DOWN = 1u << 9,
  PAD_DPAD_LEFT = 1u << 10, PAD_DPAD_RIGHT = 1u << 11,
  PAD_START = 1u << 12, PAD_SELECT = 1u << 13,
  PAD_L3 = 1u << 14, PAD_R3 = 1u << 15,
};
struct PadState { uint32_t buttons = 0; float lx=0, ly=0, rx=0, ry=0; };
// Effective state = remap(physical | touch); axes sanitized (clamp
// [-1,1], NaN->0, 0.12 dead zone), physical axes win over touch axes.
PadState pad_state();
// Effective pad as the guest must see it: the APK shell and the game
// lib each link input.cpp, so read the shell copy when present.
PadState app_pad_state();
void input_set_pad_state(const PadState& state);       // physical gamepad
void input_set_touch_pad_state(const PadState& state); // on-screen controls
void input_clear();  // physical + touch (focus loss / disconnect)
// XINPUT_GAMEPAD / XINPUT_STATE as the guest reads them.
struct XInputGamepad {
  uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry;
};
struct XInputState { uint32_t packet; XInputGamepad pad; };
XInputGamepad xinput_from_pad(const PadState& s);
// The game also takes a keyboard, so the pad is mirrored to menu keys:
// d-pad/left stick = arrows, A = Enter, B/Start = Esc.
constexpr uint32_t kPadKeyCount = 6;
constexpr uint16_t kPadKeyVk[kPadKeyCount] = {0x26, 0x28, 0x25, 0x27, 0x0D, 0x1B};
uint32_t pad_keys(const PadState& s);  // bit i = kPadKeyVk[i] held
void start_pad_key_bridge(uint64_t hwnd);
// Remap: map[i] = destination bit for source bit i (0 = unbound).
// Each destination must be 0 or a single PAD_* bit, no duplicates;
// invalid maps are rejected whole (previous map kept). Identity default.
bool input_set_remap(const uint32_t map[16]);
void input_reset_remap();
// Diagnostic touch layout hit-test in normalized [0,1]x[0,1] surface
// coords (landscape): LB/LT top-left, RB/RT top-right, d-pad bottom-
// left, Y/X/B/A diamond bottom-right. Returns a PAD_* bit or 0.
// This is wiring for the shell's labeled buttons, not final HUD art.
uint32_t touch_zone_button(float nx, float ny);

// Called by an Android/JNI or gamepad frontend. Coordinates are client-space
// pixels; key messages use Win32 virtual-key values.
bool input_post_key(uint64_t hwnd, uint32_t virtual_key, bool down,
                    uint16_t repeat_count = 1);
bool input_post_pointer(uint64_t hwnd, int32_t x, int32_t y,
                        uint32_t buttons);
bool input_post_mouse_button(uint64_t hwnd, uint32_t button,
                             int32_t x, int32_t y, bool down);
}  // namespace dmc5rt

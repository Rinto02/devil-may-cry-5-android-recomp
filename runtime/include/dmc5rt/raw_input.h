#pragma once
#include "dmc5rt/guest.h"
#include <cstdint>

namespace dmc5rt {
constexpr uint32_t RIM_TYPEMOUSE = 0;
constexpr uint32_t RIM_TYPEKEYBOARD = 1;
constexpr uint32_t RIM_TYPEHID = 2;
constexpr uint32_t RID_INPUT = 0x10000003;
constexpr uint32_t RID_HEADER = 0x10000005;
constexpr uint32_t RIDI_PREPARSEDDATA = 0x20000005;
constexpr uint32_t RIDI_DEVICENAME = 0x20000007;
constexpr uint32_t RIDI_DEVICEINFO = 0x2000000b;
constexpr uint32_t RIDEV_REMOVE = 0x00000001;
constexpr uint32_t RIDEV_DEVNOTIFY = 0x00002000;
constexpr uint32_t RIDEV_INPUTSINK = 0x00000100;
constexpr uint32_t RIDEV_EXINPUTSINK = 0x00001000;
constexpr uint32_t RIDEV_PAGEONLY = 0x00000020;
constexpr uint32_t RIDEV_NOLEGACY = 0x00000030;
constexpr uint32_t WM_INPUT = 0x00ff;
constexpr uint64_t GIDC_ARRIVAL = 1;
constexpr uint64_t GIDC_REMOVAL = 2;

void register_user32_raw_input_shims();
void reset_raw_input_for_test();
// Updates the virtual device inventory and notifies RIDEV_DEVNOTIFY targets.
bool raw_input_set_device_present(uint32_t type, bool present);
void raw_input_emit_keyboard(uint64_t hwnd, uint16_t virtual_key,
                             uint16_t make_code, bool down,
                             uint16_t repeat_count,
                             uint16_t extra_flags = 0);
void raw_input_emit_mouse(uint64_t hwnd, int32_t x, int32_t y,
                          uint16_t button_flags, uint16_t button_data,
                          uint32_t buttons);
}  // namespace dmc5rt

#pragma once
#include "dmc5rt/guest.h"
#include <cstdint>

namespace dmc5rt {
// Win32 message constants and the x64 MSG guest-memory layout.
constexpr uint32_t WM_CREATE = 0x0001;
constexpr uint32_t WM_DESTROY = 0x0002;
constexpr uint32_t WM_SIZE = 0x0005;
constexpr uint32_t WM_CLOSE = 0x0010;
constexpr uint32_t WM_QUIT = 0x0012;
constexpr uint32_t WM_NCCREATE = 0x0081;
constexpr uint32_t WM_NCDESTROY = 0x0082;
constexpr uint32_t PM_NOREMOVE = 0x0000;
constexpr uint32_t PM_REMOVE = 0x0001;

void register_user32_window_shims();
void reset_virtual_windows_for_test();
}  // namespace dmc5rt

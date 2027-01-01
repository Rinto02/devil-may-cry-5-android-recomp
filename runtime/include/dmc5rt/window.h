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
constexpr uint32_t WM_KEYDOWN = 0x0100;
constexpr uint32_t WM_KEYUP = 0x0101;
constexpr uint32_t WM_INPUT_DEVICE_CHANGE = 0x00fe;
constexpr uint32_t WM_MOUSEMOVE = 0x0200;
constexpr uint32_t WM_LBUTTONDOWN = 0x0201;
constexpr uint32_t WM_LBUTTONUP = 0x0202;
constexpr uint32_t WM_RBUTTONDOWN = 0x0204;
constexpr uint32_t WM_RBUTTONUP = 0x0205;
constexpr uint32_t WM_MBUTTONDOWN = 0x0207;
constexpr uint32_t WM_MBUTTONUP = 0x0208;
constexpr uint32_t PM_NOREMOVE = 0x0000;
constexpr uint32_t PM_REMOVE = 0x0001;

// Host/platform input adapters enqueue events through this boundary.
bool post_virtual_message(uint64_t hwnd, uint32_t message,
                          uint64_t wparam, uint64_t lparam);
// DXGI resize/fullscreen: post WM_SIZE+WM_DISPLAYCHANGE to the
// swapchain's own window and invalidate it (WM_PAINT follows).
bool post_resize_messages(uint64_t hwnd, uint32_t width, uint32_t height);
// Host surface lost/restored (minimize/recents): tell the guest
// WM_ACTIVATEAPP/ACTIVATE/SETFOCUS/PAINT or KILLFOCUS/deactivate.
bool window_host_visibility(bool visible);

void register_user32_window_shims();
// Guest-thread teardown: Win32 destroys the exiting thread's windows
// and message queue. Without this, timers/queues for a dead owner tid
// keep posting into teardown and dispatch to dead windows.
void window_thread_exit(uint32_t tid);
void reset_virtual_windows_for_test();
}  // namespace dmc5rt

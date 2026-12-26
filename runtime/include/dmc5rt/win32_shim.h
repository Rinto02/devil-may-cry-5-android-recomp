#pragma once
#include "dmc5rt/guest.h"
#include <cstdint>
namespace dmc5rt {
// Registers every Win32/CRT shim (kernel32 + api-ms-win-crt-* + user32
// window/raw-input). Args follow Win64: rcx, rdx, r8, r9, then stack args
// at [rsp+0x28], [rsp+0x30], ...; integer return in rax, double return in
// xmm0 (low 64 bits of ymm[0]). Guest wchar_t is 16-bit. Unbound imports
// stay nullptr: the caller logs and stops rather than faking success.
void register_win32_shims();
// Run this thread's _register_thread_local_exe_atexit_callback list
// (thread_local dtors) at guest-thread exit; defined in shim_batch3.
void run_thread_local_atexit(GuestCtx& c);
void register_msvcp_shims();
void register_batch3_shims();  // Phase F batch 3 (kernel32/crt/dxgi/d3d11)
void register_batch4_shims();  // Phase F batch 4 (sockets/winhttp/steam/ags/eh)
// CloseHandle fallback for batch-3 handles (files/find/thread objects).
bool batch3_close_handle(uint64_t handle);
// Thread-local Win32 last-error shared by the shims (GetLastError /
// SetLastError). Other runtime code may set it on shim-visible failures.
void set_last_error(uint32_t error);
uint32_t last_error();
// Signal a CreateEvent handle (overlapped-IO completion); false if unknown.
bool signal_event_handle(uint64_t handle);
uint32_t guest_current_tid();
}  // namespace dmc5rt

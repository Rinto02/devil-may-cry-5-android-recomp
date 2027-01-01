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
bool reset_event_handle(uint64_t handle);
// Mint a real event handle for host-side contracts that hand one to
// the guest (DXGI frame-latency waitable object). CloseHandle-able.
uint64_t create_event_handle(bool manual_reset, bool initial_signaled);
// DXGI frame-latency waitable is semaphore-like: initially holds
// maxLatency tokens, each Present releases one (capped at max).
uint64_t create_semaphore_handle(long initial, long maximum);
bool release_semaphore_handle(uint64_t handle);
bool sync_handle_live(uint64_t handle);
// PostThreadMessage validity + MsgWait alertable APC delivery.
bool guest_tid_known(uint32_t tid);
int run_pending_apcs_now(GuestCtx& c);
// Make an existing non-sync handle waitable (file handle: Win32
// signals it on overlapped completion when OVERLAPPED.hEvent is
// null). Not added to the CloseHandle live set -- the owning
// subsystem still closes it and unregisters here.
void register_waitable_handle(uint64_t handle, bool manual_reset,
                              bool initial_signaled);
void unregister_waitable_handle(uint64_t handle);
// MsgWaitForMultipleObjects core: atomically check (+consume when
// ready) a handle set. Returns ready index (0 for wait-all), -1 if
// not ready, -2 if any handle is invalid.
int poll_wait_handles(const uint64_t* handles, uint32_t count,
                      bool wait_all);
uint32_t guest_current_tid();
void guest_set_current_tid(uint32_t tid);  // thread body + host tests
}  // namespace dmc5rt

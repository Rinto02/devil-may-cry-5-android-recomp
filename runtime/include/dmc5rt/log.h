#pragma once
#include <cstddef>
#include <cstdint>
namespace dmc5rt {
void log_line(const char* tag, const char* msg);
// Pak-load stall diagnostics: counters + waiter registry + heartbeat
// thread (env DMC5RT_HEARTBEAT_SEC, default 10, 0=off) printing
// dispatch/file/thread/wait/message state so a timeout run names
// exactly where every thread is parked instead of a silent 124.
void diag_start_heartbeat();
void diag_file_read(uint64_t bytes);
void diag_file_write(uint64_t bytes);
void diag_thread_delta(int delta);
void diag_thread_begin(uint32_t guest_tid, uint64_t start);
void diag_thread_end();
size_t diag_waiter_count();
size_t diag_inflight_count();
int diag_thread_count();  // live guest threads (teardown wait)
void diag_msgq(uint64_t depth);
uint64_t diag_wait_begin(const char* what, uint64_t handle, uint32_t timeout_ms,
                         uint64_t ret_addr = 0);
// WaitMultiple: register every handle so heartbeat names the whole
// wait set (AK IOThread set was invisible, only handles[0] showed).
uint64_t diag_wait_begin_multi(const char* what, const uint64_t* handles,
                               size_t count, uint32_t timeout_ms,
                               uint64_t ret_addr = 0);
void diag_wait_end(uint64_t token, const char* result);
// CS waiter forensics (presents=7986 freeze): heartbeat named the
// blocked threads but never the CS owner, so the deadlock cycle
// was invisible. Attach owner identity to the waiter entry.
void diag_wait_set_owner(uint64_t token, uint32_t owner_tid,
                         uint64_t owner_ret);
// True when guest_tid is parked in an INFINITE shim wait (message
// loops excluded: holding a CS across GetMessageW can be legit)
// for at least min_age_ms. CS deadlock recovery gate.
bool diag_guest_waiting_infinite(uint32_t guest_tid, uint64_t min_age_ms);
// In-flight host-call registry: bridge_com logs only after the host
// call returns, so a thread stuck inside DXVK (shader compile /
// Vulkan fence) was invisible in heartbeat (2026-12-28 presents
// stall: 28 threads, 3 waiters, 2 spinners, 23 unaccounted).
uint64_t diag_inflight_begin(const char* what);
void diag_inflight_end(uint64_t token);
// Wait trace ring: every wait begin/end plus signal/set/release/wake/
// pulse/APC events with dispatch; still-blocked waiters and the ring
// dump at fault via recomp_dump_waits (harness dlsym), so a Term/
// shutdown task fault names which threads were parked on what.
void diag_wait_event(const char* what, uint64_t handle, const char* result);
// Deduped failure ring: every distinct failed open/module/proc/registry
// name prints once uncapped (file log cap hid bank/config failures).
void diag_fail(const char* kind, const char* name);
// Audio-attempt trace ring: device proof flag=1 (Wwise init ran,
// dispatch 11916968) yet xaudio2=0 endpoint=0 term_field68=0 and no
// loadlibrary/getproc fails -- the device-creation attempt (or its
// absence) was invisible because module/proc success lines sit
// outside the audio grep and CoCreate only ever showed WbemLocator.
// Every LoadLibrary/GetModuleHandle/GetProcAddress/CoCreateInstance/
// CoInitializeEx/registry-open/XAudio2Create/DirectSoundCreate is
// recorded with dispatch+result; audio-relevant or failed attempts
// print live as checkpoint audio_attempt, full ring dumps at fault
// via recomp_dump_audio_attempts (harness dlsym).
void audio_attempt(const char* what, const char* detail, uint64_t result);
// Open trace ring: device proof sync is not the gate (waiters parked
// normally, flag=1, zero audio OS attempts, Term faults). Next gate
// is bank/flow guest-side, but file log cap 96 hid every open after
// early boot. Every CreateFileW/fopen success+fail recorded with
// dispatch/path/result/size; bank/audio/config-relevant or failed
// opens print live as checkpoint open_trace, full ring dumps at
// fault via recomp_dump_opens (harness dlsym).
void open_trace(const char* op, const char* path, uint64_t result,
                uint64_t size);
// Shutdown trace ring: objdump 0x1427f8500/0x1427f8590 are AK Term
// destructors gated on flag bytes -- game shutting audio down,
// init never ran. Every exit-path event (ExitProcess/exit/_exit/
// abort/FatalAppExit/PostQuit/DestroyWindow/TerminateProcess/
// ExitThread/thread-exit/atexit-run) records seq+dispatch+tid and
// prints live as checkpoint shutdown; ring dumps at fault via
// recomp_dump_shutdown (harness dlsym). No shutdown event before
// Term = main flow stopped/parked, not exiting.
void shutdown_trace(const char* what, const char* detail, int64_t code);
// Unified Wwise-gate trace (device 2026-12-27: paint fixed, Term fault
// same, NO wwise_gate line -- the old log only fired inside a
// successful LoadLibrary of an xaudio2* leaf, so absence proved
// nothing about where init stopped). Every step that precedes the
// sink now emits one ordered line under the same grep:
//   checkpoint wwise_gate seq=N dispatch=N stage=S detail=D result=0xR
// stages: verify_version/get_version/load_library/get_module_handle/
// get_proc_address/co_initialize/co_create/xaudio2_create/wasapi/
// avrt/time_period/config/scheduler/shutdown/audio_summary.
// First 8 occurrences per stage+detail print; repeats are counted
// silently so a polling caller cannot flood the tail.
void wwise_gate(const char* stage, const char* detail, uint64_t result);
// Loaded-module registry with real GetModuleHandle semantics: only
// statically imported / system modules start loaded. Dynamic audio
// modules (xaudio2*, mmdevapi, dsound, avrt, x3daudio, xapofx) and
// delay-imports (d3d12, steam_api64) are NOT loaded until a
// LoadLibrary marks them. The old known-list GetModuleHandle handed
// back a base for xaudio2_9.dll before any load, so a
// probe-then-load (or probe-or-disable-audio) caller would skip
// LoadLibrary entirely -- exactly the absent wwise_gate signature.
bool gate_module_loaded(const char* leaf_lower);
void gate_module_mark_loaded(const char* leaf_lower);
}  // namespace dmc5rt
#define DMC5RT_LOG(tag, msg) ::dmc5rt::log_line(tag, msg)

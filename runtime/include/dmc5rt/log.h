#pragma once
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
int diag_thread_count();  // live guest threads (teardown wait)
void diag_msgq(uint64_t depth);
uint64_t diag_wait_begin(const char* what, uint64_t handle, uint32_t timeout_ms);
void diag_wait_end(uint64_t token, const char* result);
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
}  // namespace dmc5rt
#define DMC5RT_LOG(tag, msg) ::dmc5rt::log_line(tag, msg)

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
void diag_msgq(uint64_t depth);
uint64_t diag_wait_begin(const char* what, uint64_t handle, uint32_t timeout_ms);
void diag_wait_end(uint64_t token, const char* result);
// Deduped failure ring: every distinct failed open/module/proc/registry
// name prints once uncapped (file log cap hid bank/config failures).
void diag_fail(const char* kind, const char* name);
}  // namespace dmc5rt
#define DMC5RT_LOG(tag, msg) ::dmc5rt::log_line(tag, msg)

#include "dmc5rt/log.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#ifdef __ANDROID__
#include <android/log.h>
#endif
extern "C" __attribute__((weak)) unsigned long recomp_last_dispatch_no(void);
extern "C" __attribute__((weak)) uint64_t recomp_last_dispatch(void);
namespace dmc5rt {
void log_line(const char* tag, const char* msg) {
#ifdef __ANDROID__
  __android_log_print(ANDROID_LOG_INFO, tag, "%s", msg);
#else
  std::fprintf(stderr, "[%s] %s\n", tag, msg);
#endif
}
namespace {
std::atomic<uint64_t> g_read_ops{0}, g_read_bytes{0}, g_write_ops{0},
    g_write_bytes{0}, g_msgq{0};
std::atomic<int> g_threads{0};
struct Waiter { std::string what; uint64_t handle; uint32_t timeout_ms;
                std::chrono::steady_clock::time_point since; };
std::mutex g_wait_m;
std::unordered_map<uint64_t, Waiter> g_waiters;
std::atomic<uint64_t> g_wait_seq{0};
}  // namespace
void diag_file_read(uint64_t b) { g_read_ops++; g_read_bytes += b; }
void diag_file_write(uint64_t b) { g_write_ops++; g_write_bytes += b; }
void diag_thread_delta(int d) { g_threads += d; }
void diag_msgq(uint64_t n) { g_msgq = n; }
uint64_t diag_wait_begin(const char* what, uint64_t handle, uint32_t ms) {
  uint64_t tok = ++g_wait_seq;
  std::lock_guard<std::mutex> g(g_wait_m);
  g_waiters[tok] = {what, handle, ms, std::chrono::steady_clock::now()};
  return tok;
}
void diag_wait_end(uint64_t tok, const char* result) {
  Waiter w; bool found = false;
  { std::lock_guard<std::mutex> g(g_wait_m);
    auto it = g_waiters.find(tok);
    if (it != g_waiters.end()) { w = it->second; g_waiters.erase(it); found = true; } }
  if (!found) return;
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - w.since).count();
  // Only long waits are news; short polls would flood the log.
  if (ms >= 1000)
    std::fprintf(stderr,
        "checkpoint wait_end what=%s handle=0x%llx timeout=%u waited_ms=%lld result=%s\n",
        w.what.c_str(), (unsigned long long)w.handle, w.timeout_ms,
        (long long)ms, result);
}
void diag_start_heartbeat() {
  static std::once_flag once;
  std::call_once(once, [] {
    const char* e = std::getenv("DMC5RT_HEARTBEAT_SEC");
    int sec = e ? std::atoi(e) : 10;
    if (sec <= 0) return;
    std::thread([sec] {
      auto t0 = std::chrono::steady_clock::now();
      for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(sec));
        auto up = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr,
            "checkpoint heartbeat up=%llds dispatch=%lu last=0x%llx "
            "reads=%llu/%lluB writes=%llu/%lluB threads=%d msgq=%llu waiters=%zu\n",
            (long long)up,
            recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0ul,
            (unsigned long long)(recomp_last_dispatch ? recomp_last_dispatch() : 0),
            (unsigned long long)g_read_ops.load(),
            (unsigned long long)g_read_bytes.load(),
            (unsigned long long)g_write_ops.load(),
            (unsigned long long)g_write_bytes.load(),
            g_threads.load(), (unsigned long long)g_msgq.load(),
            [] { std::lock_guard<std::mutex> g(g_wait_m); return g_waiters.size(); }());
        std::lock_guard<std::mutex> g(g_wait_m);
        int shown = 0;
        for (auto& kv : g_waiters) {
          if (shown++ >= 8) break;
          auto age = std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::steady_clock::now() - kv.second.since).count();
          std::fprintf(stderr,
              "checkpoint heartbeat waiter what=%s handle=0x%llx timeout=%u age=%llds\n",
              kv.second.what.c_str(),
              (unsigned long long)kv.second.handle, kv.second.timeout_ms,
              (long long)age);
        }
        std::fflush(stderr);
      }
    }).detach();
  });
}
}  // namespace dmc5rt

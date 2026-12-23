#include "dmc5rt/win32_shim.h"
#include "dmc5rt/log.h"
#include <chrono>
#include <thread>
// M2 real shims for the census-pinned surface core. Args rcx,rdx,r8,r9
// (+ stack), return rax. Unbound imports stay nullptr: caller logs+stops.
namespace dmc5rt {
static uint64_t now_ns() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void s_tick(GuestCtx& c) { c.gpr[RAX] = now_ns() / 1000000; }
static void s_qpc(GuestCtx& c) {
  uint64_t v = now_ns() / 100;  // 10 MHz ticks
  c.gpr[RAX] = guest_write(c, c.gpr[RCX], v) ? 1 : 0;
}
static void s_qpf(GuestCtx& c) {
  uint64_t v = 10000000;
  c.gpr[RAX] = guest_write(c, c.gpr[RCX], v) ? 1 : 0;
}
static void s_tid(GuestCtx& c) {
  c.gpr[RAX] = (uint64_t)std::hash<std::thread::id>{}(
      std::this_thread::get_id()) & 0x7fffffff;
  if (!c.gpr[RAX]) c.gpr[RAX] = 1;
}
static void s_pid(GuestCtx& c) { c.gpr[RAX] = 601150; }
static void s_sleep(GuestCtx& c) {
  uint32_t ms = (uint32_t)c.gpr[RCX];
  if (ms && ms != 0xffffffffu)
    std::this_thread::sleep_for(std::chrono::milliseconds(ms > 100 ? 100 : ms));
  c.gpr[RAX] = 0;
}
static void s_valloc(GuestCtx& c) {  // (addr,size,type,protect) bump heap
  uint64_t size = (c.gpr[RDX] + 0xfff) & ~0xfffull;
  if (!size || c.bump + size > c.mem_size) { c.gpr[RAX] = 0; return; }
  if (!c.bump) c.bump = 0x100000;  // keep low guest addrs null-ish
  if (c.bump + size > c.mem_size) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = c.bump; c.bump += size;
}
static void s_vfree(GuestCtx& c) { c.gpr[RAX] = 1; }
void register_win32_shims() {
  register_shim("kernel32.dll", "GetTickCount64", s_tick);
  register_shim("kernel32.dll", "GetTickCount", s_tick);
  register_shim("kernel32.dll", "QueryPerformanceCounter", s_qpc);
  register_shim("kernel32.dll", "QueryPerformanceFrequency", s_qpf);
  register_shim("kernel32.dll", "GetCurrentThreadId", s_tid);
  register_shim("kernel32.dll", "GetCurrentProcessId", s_pid);
  register_shim("kernel32.dll", "Sleep", s_sleep);
  register_shim("kernel32.dll", "VirtualAlloc", s_valloc);
  register_shim("kernel32.dll", "VirtualFree", s_vfree);
  DMC5RT_LOG("dmc5rt", "[win32-shim-v2] core shims bound");
}
}  // namespace dmc5rt

// guest_page_access must see memory mapped (or re-protected) after an
// earlier negative probe: a remembered gap made shims drop reads and
// writes to fresh heap pages without any error.
#include "dmc5rt/guest.h"
#include <cstdio>
#include <sys/mman.h>
#include <unistd.h>

int main() {
  int fails = 0;
  auto check = [&](bool ok, const char* what) {
    if (!ok) { fails++; std::printf("FAIL %s\n", what); }
  };
  const size_t ps = (size_t)sysconf(_SC_PAGESIZE);
  void* p = mmap(nullptr, 4 * ps, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 2;
  munmap(p, 4 * ps);
  const uint64_t a = (uint64_t)(uintptr_t)p + ps;
  check(!dmc5rt::guest_page_mapped(a), "gap reads as unmapped");
  void* q = mmap(p, 4 * ps, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (q != p) return 2;
  check(dmc5rt::guest_page_mapped(a), "mapped after the gap probe");
  check(!dmc5rt::guest_page_writable(a), "read-only is not writable");
  mprotect(p, 4 * ps, PROT_READ | PROT_WRITE);
  check(dmc5rt::guest_page_writable(a), "writable after mprotect");
  std::printf("guest vma: %s\n", fails ? "FAIL" : "OK");
  return fails ? 1 : 0;
}

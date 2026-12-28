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
  // Alternating VMAs (stack/array/arena working set of the query
  // pool): recent-list hits must stay correct.
  void* r = mmap(nullptr, 4 * ps, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (r == MAP_FAILED) return 2;
  const uint64_t b = (uint64_t)(uintptr_t)r + ps;
  bool alt = true;
  for (int i = 0; i < 10000; i++)
    alt &= dmc5rt::guest_page_writable(a) &&
           dmc5rt::guest_page_writable(b) &&
           dmc5rt::guest_page_mapped(a) &&
           dmc5rt::guest_page_mapped(b);
  check(alt, "alternating VMA probes stay correct");
  // Note: a cached positive is trusted (documented in guest.h);
  // only a permission the entry never had forces a re-probe, which
  // the read-only -> writable case above already covers.
  std::printf("guest vma: %s\n", fails ? "FAIL" : "OK");
  return fails ? 1 : 0;
}

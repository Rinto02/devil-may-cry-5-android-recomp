#include "dmc5rt/guest.h"
#include <cstdint>
#include <cstdio>

int main() {
  int fails = 0;
  dmc5rt::GuestCtx identity;
  identity.identity_mem = true;

  uint64_t first = dmc5rt::guest_alloc(identity, 1024);
  if (!first) {
    std::printf("FAIL identity allocation\n");
    ++fails;
  } else {
    std::uint64_t word = 0x123456789abcdef0ull;
    dmc5rt::guest_write(identity, first, word);
    if (!dmc5rt::guest_free(identity, first)) {
      std::printf("FAIL identity free\n");
      ++fails;
    }
    uint64_t reused = dmc5rt::guest_alloc(identity, 512);
    if (reused != first) {
      std::printf("FAIL identity allocation reuse got=0x%llx want=0x%llx\n",
                  (unsigned long long)reused, (unsigned long long)first);
      ++fails;
    }
    std::uint64_t zero = 1;
    dmc5rt::guest_read(identity, reused, zero);
    if (zero != 0) {
      std::printf("FAIL reused block was not zeroed 0x%llx\n",
                  (unsigned long long)zero);
      ++fails;
    }
  }

  dmc5rt::GuestCtx flat;
  if (!dmc5rt::guest_init(flat, 2 * 1024 * 1024)) {
    std::printf("FAIL flat guest init\n");
    return 2;
  }
  uint64_t a = dmc5rt::guest_alloc(flat, 1024);
  uint64_t b = dmc5rt::guest_alloc(flat, 1024);
  if (!a || !b || b <= a) {
    std::printf("FAIL flat bump allocation\n");
    ++fails;
  }
  dmc5rt::guest_shutdown(flat);

  std::printf("guest heap: %s\n", fails ? "FAIL" : "OK");
  return fails ? 1 : 0;
}

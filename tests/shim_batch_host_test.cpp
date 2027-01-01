// Phase F shim batch host test: CRT string/convert/utility/time +
// KERNEL32 error/thread/handle/module/condvar semantics, incl. edge cases
// (secure-string truncation, 32-bit Windows long overflow, _TRUNCATE,
// recursive CriticalSection, lost condvar wakes, guest comparators).
// Build like host_test: g++ -std=c++17 -Iruntime/include
//   tests/shim_batch_host_test.cpp -Lbuild -ldmc5rt -o build/shim_batch_host_test
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/log.h"
#include <vector>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <future>
#include <string>
#include <thread>

using namespace dmc5rt;
extern "C" uint64_t recomp_lock_journal_mark();
extern "C" void recomp_lock_journal_commit(uint64_t);
extern "C" int recomp_lock_journal_rollback(uint64_t);
static GuestCtx ctx;
static int checks = 0, fails = 0;
#define CHECK(cond) do { checks++; if (!(cond)) { fails++; \
  std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static uint64_t call(const char* dll, const char* name, uint64_t a = 0,
                     uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
  ShimFn fn = find_shim(dll, name);
  if (!fn) { checks++; fails++; std::printf("FAIL missing shim %s!%s\n", dll, name); return 0; }
  ctx.gpr[RCX] = a; ctx.gpr[RDX] = b; ctx.gpr[8] = c; ctx.gpr[9] = d;
  fn(ctx);
  return ctx.gpr[RAX];
}
static const char* STR = "api-ms-win-crt-string-l1-1-0.dll";
static const char* CONV = "api-ms-win-crt-convert-l1-1-0.dll";
static const char* MATH = "api-ms-win-crt-math-l1-1-0.dll";
static const char* UTIL = "api-ms-win-crt-utility-l1-1-0.dll";
static const char* RUNTIME = "api-ms-win-crt-runtime-l1-1-0.dll";
static const char* TIME = "api-ms-win-crt-time-l1-1-0.dll";
static const char* K32 = "kernel32.dll";
// Scratch guest addresses (bump heap for _errno/_gmtime64 starts at 0x100000).
enum : uint64_t { A = 0x2000, B = 0x2400, C = 0x2800, D = 0x2C00,
                  E = 0x3000, F = 0x3400, G = 0x3800, H = 0x3C00 };
static void put8(uint64_t at, const char* s) {
  std::memcpy(ctx.mem + at, s, std::strlen(s) + 1);
}
static std::string get8(uint64_t at) { return std::string((const char*)ctx.mem + at); }
static void put16(uint64_t at, const char16_t* s) {
  size_t n = 0; while (s[n]) n++;
  std::memcpy(ctx.mem + at, s, (n + 1) * 2);
}
static std::u16string get16(uint64_t at) {
  std::u16string s; uint16_t v;
  for (uint64_t i = 0; guest_read(ctx, at + i * 2, v) && v; i++) s.push_back((char16_t)v);
  return s;
}
static int32_t guest_errno() {
  uint64_t at = call(RUNTIME, "_errno");
  int32_t v = -1; guest_read(ctx, at, v); return v;
}
static void set_guest_errno(int32_t e) {
  uint64_t at = call(RUNTIME, "_errno");
  guest_write(ctx, at, e);
}
static void set_xmm0(double d) {
  std::memset(ctx.ymm[0], 0, 32); std::memcpy(ctx.ymm[0], &d, 8);
}
static double xmm0() { double d; std::memcpy(&d, ctx.ymm[0], 8); return d; }
static void cmp_int(GuestCtx& c) {  // guest comparator for bsearch/qsort
  int32_t a = 0, b = 0;
  guest_read(c, c.gpr[RCX], a); guest_read(c, c.gpr[RDX], b);
  c.gpr[RAX] = (uint64_t)(int64_t)(a - b);
}

int main() {
  if (!guest_init(ctx, 4 << 20)) { std::puts("guest_init failed"); return 1; }
  ctx.image_base = 0x140000000ull;
  ctx.gpr[RSP] = 0x8000;
  register_win32_shims();

  // Every Phase F pair is registered under its exact import-matrix dll.
  const struct { const char* dll; const char* name; } batch[] = {
    {STR,"wcsncpy_s"},{STR,"strncpy_s"},{STR,"strncmp"},{STR,"towupper"},
    {STR,"wcscpy_s"},{STR,"wcsncat"},{STR,"wcsncmp"},{STR,"wcscat_s"},
    {STR,"towlower"},{STR,"_wcsnicmp"},{STR,"toupper"},{STR,"iswspace"},
    {STR,"wcsncpy"},{STR,"_wcsicmp"},{STR,"_wcsupr"},{STR,"_stricmp"},
    {STR,"_wcslwr"},{STR,"strcpy_s"},{STR,"strncpy"},{STR,"strcat_s"},
    {STR,"strnlen"},{STR,"wcsncat_s"},{STR,"_strnicmp"},{STR,"isalpha"},
    {STR,"isdigit"},{STR,"wcsnlen"},
    {CONV,"atof"},{CONV,"wcstoul"},{CONV,"wcstol"},{CONV,"strtoul"},
    {CONV,"atoi"},{CONV,"_wtof"},{CONV,"_strtoui64"},{CONV,"_itow_s"},
    {CONV,"_wcstoui64"},{CONV,"atol"},{CONV,"strtol"},{CONV,"_wcstoi64"},
    {MATH,"_fpclass"},{MATH,"_finite"},
    {UTIL,"ldiv"},{UTIL,"bsearch"},{UTIL,"qsort"},{UTIL,"rand"},
    {RUNTIME,"_errno"},{TIME,"_time64"},{TIME,"_gmtime64"},
    {K32,"CloseHandle"},{K32,"GetLastError"},{K32,"SetLastError"},
    {K32,"GetCurrentProcess"},{K32,"GetCurrentThread"},
    {K32,"TryEnterCriticalSection"},{K32,"SleepEx"},
    {K32,"GetModuleHandleW"},{K32,"GetModuleHandleA"},
    {K32,"FileTimeToSystemTime"},{K32,"FileTimeToLocalFileTime"},
    {K32,"LocalFileTimeToFileTime"},{K32,"InitializeConditionVariable"},
    {K32,"WakeConditionVariable"},{K32,"WakeAllConditionVariable"},
    {K32,"SleepConditionVariableCS"},
  };
  for (auto& p : batch) CHECK(find_shim(p.dll, p.name) != nullptr);
  std::printf("batch pairs registered: %zu\n", sizeof(batch) / sizeof(batch[0]));

  // rand: MSVC sequence from the default per-thread seed 1.
  CHECK(call(UTIL, "rand") == 41);
  CHECK(call(UTIL, "rand") == 18467);
  CHECK(call(UTIL, "rand") == 6334);

  // ---- Secure strings ----
  put8(B, "hello");
  CHECK(call(STR, "strcpy_s", A, 16, B) == 0 && get8(A) == "hello");
  CHECK(call(STR, "strcpy_s", A, 5, B) == 34 && get8(A).empty());  // ERANGE
  CHECK(guest_errno() == 34);
  put8(A, "x");
  CHECK(call(STR, "strcpy_s", A, 16, 0) == 22 && get8(A).empty());  // EINVAL
  CHECK(call(STR, "strcpy_s", 0, 16, B) == 22);
  CHECK(call(STR, "strcpy_s", A, 0, B) == 22);
  put8(A, "ab"); put8(B, "cd");
  CHECK(call(STR, "strcat_s", A, 8, B) == 0 && get8(A) == "abcd");
  put8(A, "abcdef");
  CHECK(call(STR, "strcat_s", A, 8, B) == 34 && get8(A).empty());
  put16(B, u"wide");
  CHECK(call(STR, "wcscpy_s", A, 16, B) == 0 && get16(A) == u"wide");
  CHECK(call(STR, "wcscpy_s", A, 4, B) == 34 && get16(A).empty());
  put16(A, u"ab"); put16(B, u"cd");
  CHECK(call(STR, "wcscat_s", A, 8, B) == 0 && get16(A) == u"abcd");
  put8(B, "abcdefgh");
  CHECK(call(STR, "strncpy_s", A, 8, B, 3) == 0 && get8(A) == "abc");
  CHECK(call(STR, "strncpy_s", A, 5, B, 10) == 34 && get8(A).empty());
  CHECK(call(STR, "strncpy_s", A, 5, B, ~0ull) == 80 && get8(A) == "abcd");  // _TRUNCATE
  put8(B, "abcd");
  CHECK(call(STR, "strncpy_s", A, 5, B, 10) == 0 && get8(A) == "abcd");
  put16(B, u"abcdefgh");
  CHECK(call(STR, "wcsncpy_s", A, 5, B, ~0ull) == 80 && get16(A) == u"abcd");
  CHECK(call(STR, "wcsncpy_s", A, 5, B, 4) == 0 && get16(A) == u"abcd");
  put16(A, u"ab"); put16(B, u"cdef");
  CHECK(call(STR, "wcsncat_s", A, 8, B, 2) == 0 && get16(A) == u"abcd");
  put16(A, u"ab");
  CHECK(call(STR, "wcsncat_s", A, 5, B, ~0ull) == 80 && get16(A) == u"abcd");
  put16(A, u"ab");
  CHECK(call(STR, "wcsncat_s", A, 5, B, 4) == 34 && get16(A).empty());

  // ---- Plain bounded strings / compare / case ----
  put8(A, "abc"); put8(B, "abd");
  CHECK(call(STR, "strncmp", A, B, 2) == 0);
  CHECK((int64_t)call(STR, "strncmp", A, B, 3) < 0);
  CHECK(call(STR, "strncmp", A, B, 0) == 0);
  put16(A, u"abc"); put16(B, u"abc");
  CHECK(call(STR, "wcsncmp", A, B, 9) == 0);
  put8(A, "AbC"); put8(B, "aBc");
  CHECK(call(STR, "_stricmp", A, B) == 0);
  CHECK(call(STR, "_strnicmp", A, B, 2) == 0);
  put16(A, u"AbC"); put16(B, u"aBd");
  CHECK(call(STR, "_wcsnicmp", A, B, 2) == 0);
  CHECK((int64_t)call(STR, "_wcsicmp", A, B) < 0);
  std::memset(ctx.mem + A, 'X', 8); put8(B, "ab");
  CHECK(call(STR, "strncpy", A, B, 5) == A);
  CHECK(ctx.mem[A] == 'a' && ctx.mem[A + 2] == 0 && ctx.mem[A + 4] == 0 &&
        ctx.mem[A + 5] == 'X');  // zero-padded to n, nothing beyond
  put16(B, u"ab");
  CHECK(call(STR, "wcsncpy", A, B, 4) == A && get16(A) == u"ab");
  uint16_t w = 0xFFFF; guest_read(ctx, A + 6, w); CHECK(w == 0);
  put16(A, u"ab"); put16(B, u"cdef");
  CHECK(call(STR, "wcsncat", A, B, 2) == A && get16(A) == u"abcd");
  put8(A, "hello");
  CHECK(call(STR, "strnlen", A, 3) == 3 && call(STR, "strnlen", A, 99) == 5);
  put16(A, u"hello");
  CHECK(call(STR, "wcsnlen", A, 3) == 3 && call(STR, "wcsnlen", A, 99) == 5);
  put16(A, u"aBc\xE9z");
  CHECK(call(STR, "_wcsupr", A) == A && get16(A) == u"ABC\xC9Z");
  CHECK(call(STR, "_wcslwr", A) == A && get16(A) == u"abc\xE9z");
  CHECK(call(STR, "_wcsupr", 0) == 0);
  CHECK(call(STR, "towupper", 'a') == 'A' && call(STR, "towupper", 0xE9) == 0xC9);
  CHECK(call(STR, "towlower", 'A') == 'a' && call(STR, "towlower", 0xC9) == 0xE9);
  CHECK((int64_t)call(STR, "towupper", (uint64_t)(int64_t)-1) == -1);  // EOF
  CHECK(call(STR, "toupper", 'q') == 'Q' && call(STR, "toupper", '7') == '7');
  CHECK((int64_t)call(STR, "toupper", (uint64_t)(int64_t)-1) == -1);
  CHECK(call(STR, "isalpha", 'Z') == 1 && call(STR, "isalpha", '9') == 0);
  CHECK(call(STR, "isdigit", '9') == 1 && call(STR, "isdigit", 'a') == 0);
  CHECK(call(STR, "iswspace", ' ') == 1 && call(STR, "iswspace", 0x3000) == 1);
  CHECK(call(STR, "iswspace", 'x') == 0);

  // ---- Conversions (Windows long is 32-bit) ----
  uint64_t end = 0;
  put8(A, "  -0x1Azz");
  CHECK((int64_t)call(CONV, "strtol", A, C, 0) == -26);
  guest_read(ctx, C, end); CHECK(end == A + 7);
  put8(A, "abc"); set_guest_errno(7);
  CHECK(call(CONV, "strtol", A, C, 10) == 0);
  guest_read(ctx, C, end); CHECK(end == A && guest_errno() == 7);  // untouched
  CHECK(call(CONV, "strtol", A, C, 1) == 0 && guest_errno() == 22);  // bad base
  put8(A, "-1"); set_guest_errno(0);
  CHECK(call(CONV, "strtoul", A, 0, 10) == 0xFFFFFFFFull && guest_errno() == 0);
  put8(A, "4294967296");
  CHECK(call(CONV, "strtoul", A, 0, 10) == 0xFFFFFFFFull && guest_errno() == 34);
  put16(A, u"777");
  CHECK(call(CONV, "wcstoul", A, C, 8) == 511);
  guest_read(ctx, C, end); CHECK(end == A + 6);  // wide endptr offset
  put16(A, u"-42");
  CHECK((int64_t)call(CONV, "wcstol", A, 0, 10) == -42);
  put8(A, "18446744073709551615");
  CHECK(call(CONV, "_strtoui64", A, 0, 10) == ~0ull);
  put8(A, "18446744073709551616");
  CHECK(call(CONV, "_strtoui64", A, 0, 10) == ~0ull && guest_errno() == 34);
  put16(A, u"-9223372036854775808");
  CHECK(call(CONV, "_wcstoi64", A, 0, 10) == (uint64_t)INT64_MIN);
  put16(A, u"0xff");
  CHECK(call(CONV, "_wcstoui64", A, 0, 0) == 255);
  put8(A, "  +42x"); CHECK(call(CONV, "atoi", A) == 42);
  put8(A, "-2147483648");
  CHECK(call(CONV, "atol", A) == (uint64_t)(int64_t)INT32_MIN);
  put8(A, "-1.5e2"); call(CONV, "atof", A); CHECK(xmm0() == -150.0);
  put16(A, u"2.5"); call(CONV, "_wtof", A); CHECK(xmm0() == 2.5);
  put8(A, "1e999"); call(CONV, "atof", A);
  CHECK(std::isinf(xmm0()) && guest_errno() == 34);
  CHECK(call(CONV, "_itow_s", (uint64_t)(int64_t)-42, A, 16, 10) == 0 &&
        get16(A) == u"-42");
  CHECK(call(CONV, "_itow_s", 255, A, 16, 16) == 0 && get16(A) == u"ff");
  CHECK(call(CONV, "_itow_s", (uint64_t)(int64_t)-255, A, 16, 16) == 0 &&
        get16(A) == u"ffffff01");  // non-decimal radix: unsigned
  CHECK(call(CONV, "_itow_s", 12345, A, 3, 10) == 34 && get16(A).empty());
  CHECK(call(CONV, "_itow_s", 1, A, 16, 1) == 22);

  // ---- Math / utility / errno ----
  set_xmm0(1.0);  CHECK(call(MATH, "_fpclass") == 0x0100);   // PN
  set_xmm0(-1.0); CHECK(call(MATH, "_fpclass") == 0x0008);   // NN
  set_xmm0(0.0);  CHECK(call(MATH, "_fpclass") == 0x0040);   // PZ
  set_xmm0(-0.0); CHECK(call(MATH, "_fpclass") == 0x0020);   // NZ
  uint64_t bits = 0x7FF0000000000000ull; std::memcpy(ctx.ymm[0], &bits, 8);
  CHECK(call(MATH, "_fpclass") == 0x0200 && call(MATH, "_finite") == 0);  // PINF
  bits = 0xFFF0000000000000ull; std::memcpy(ctx.ymm[0], &bits, 8);
  CHECK(call(MATH, "_fpclass") == 0x0004);                   // NINF
  bits = 0x7FF8000000000000ull; std::memcpy(ctx.ymm[0], &bits, 8);
  CHECK(call(MATH, "_fpclass") == 0x0002 && call(MATH, "_finite") == 0);  // QNAN
  bits = 0x7FF0000000000001ull; std::memcpy(ctx.ymm[0], &bits, 8);
  CHECK(call(MATH, "_fpclass") == 0x0001);                   // SNAN
  bits = 1; std::memcpy(ctx.ymm[0], &bits, 8);
  CHECK(call(MATH, "_fpclass") == 0x0080);                   // PD (denormal)
  set_xmm0(1.5); CHECK(call(MATH, "_finite") == 1);
  uint64_t ld = call(UTIL, "ldiv", (uint64_t)(int64_t)-7, 2);
  CHECK((int32_t)ld == -3 && (int32_t)(ld >> 32) == -1);
  ld = call(UTIL, "ldiv", 7, (uint64_t)(int64_t)-2);
  CHECK((int32_t)ld == -3 && (int32_t)(ld >> 32) == 1);
  uint64_t e1 = call(RUNTIME, "_errno"), e2 = call(RUNTIME, "_errno");
  CHECK(e1 != 0 && e1 == e2);  // stable errno identity
  guest_write(ctx, e1, (int32_t)123); CHECK(guest_errno() == 123);

  register_guest_fn(0xABC000, cmp_int);
  int32_t arr[5] = {5, 2, 9, 1, 2};
  std::memcpy(ctx.mem + G, arr, sizeof(arr));
  uint64_t cmp_va = ctx.image_base + 0xABC000;  // VA form resolves via image_base
  call(UTIL, "qsort", G, 5, 4, cmp_va);
  int32_t sorted[5]; std::memcpy(sorted, ctx.mem + G, sizeof(sorted));
  CHECK(sorted[0] == 1 && sorted[1] == 2 && sorted[2] == 2 &&
        sorted[3] == 5 && sorted[4] == 9);
  guest_write(ctx, H, (int32_t)9);
  ctx.gpr[RSP] = 0x8000;
  guest_write(ctx, ctx.gpr[RSP] + 0x28, cmp_va);  // 5th arg on stack
  CHECK(call(UTIL, "bsearch", H, G, 5, 4) == G + 16);
  guest_write(ctx, H, (int32_t)7);
  guest_write(ctx, ctx.gpr[RSP] + 0x28, cmp_va);
  CHECK(call(UTIL, "bsearch", H, G, 5, 4) == 0);
  std::memcpy(ctx.mem + G, arr, sizeof(arr));
  call(UTIL, "qsort", G, 5, 4, 0x1234);  // unregistered comparator: no reorder
  std::memcpy(sorted, ctx.mem + G, sizeof(sorted));
  CHECK(sorted[0] == 5 && sorted[4] == 2);

  // ---- Time ----
  int64_t now = (int64_t)call(TIME, "_time64", A);
  int64_t stored = 0; guest_read(ctx, A, stored);
  CHECK(stored == now && std::llabs(now - (int64_t)std::time(nullptr)) <= 2);
  guest_write(ctx, A, (int64_t)1577836800);  // 2020-01-01 00:00:00 UTC, Wed
  uint64_t tm_at = call(TIME, "_gmtime64", A);
  CHECK(tm_at != 0);
  int32_t f[9]; for (int i = 0; i < 9; i++) guest_read(ctx, tm_at + i * 4, f[i]);
  CHECK(f[0] == 0 && f[2] == 0 && f[3] == 1 && f[4] == 0 && f[5] == 120 &&
        f[6] == 3 && f[7] == 0);
  guest_write(ctx, A, (int64_t)-1);
  CHECK(call(TIME, "_gmtime64", A) == 0 && guest_errno() == 22);
  CHECK(call(TIME, "_gmtime64", 0) == 0);
  uint64_t ft = 132223104000000000ull + 1234567;  // 2020-01-01 + 123.4567ms
  guest_write(ctx, A, ft);
  CHECK(call(K32, "FileTimeToSystemTime", A, B) == 1);
  uint16_t st[8]; for (int i = 0; i < 8; i++) guest_read(ctx, B + i * 2, st[i]);
  CHECK(st[0] == 2020 && st[1] == 1 && st[2] == 3 && st[3] == 1 &&
        st[4] == 0 && st[7] == 123);
  CHECK(call(K32, "FileTimeToSystemTime", A, 0) == 0 &&
        call(K32, "GetLastError") == 87);
  guest_write(ctx, A, (uint64_t)133497408000000000ull);  // 2024-01-15 UTC
  CHECK(call(K32, "FileTimeToLocalFileTime", A, B) == 1);
  CHECK(call(K32, "LocalFileTimeToFileTime", B, C) == 1);
  uint64_t back = 0; guest_read(ctx, C, back);
  CHECK(back == 133497408000000000ull);  // round-trips in any host timezone
  call(K32, "GetSystemTimeAsFileTime", A);
  guest_read(ctx, A, back);
  CHECK(back > 133497408000000000ull);  // wall clock, not steady-clock offset
  CHECK(call(K32, "GetTickCount64") > 0);
  CHECK(call(K32, "GetTickCount") <= 0xFFFFFFFFull);

  // ---- KERNEL32 error / thread / handle / module ----
  call(K32, "SetLastError", 4242);
  CHECK(call(K32, "GetLastError") == 4242);
  CHECK(call(K32, "GetCurrentProcess") == ~0ull);
  CHECK(call(K32, "GetCurrentThread") == ~1ull);
  CHECK(call(K32, "GetCurrentThreadId") != 0);
  CHECK(call(K32, "SleepEx", 0, 0) == 0 && call(K32, "SleepEx", 1, 1) == 0);
  CHECK(call(K32, "GetModuleHandleW", 0) == ctx.image_base);
  put16(A, u"KERNEL32.DLL");
  uint64_t kmod = call(K32, "GetModuleHandleW", A);
  CHECK(kmod != 0 && call(K32, "GetModuleHandleW", A) == kmod);
  put16(A, u"C:\\Windows\\System32\\user32.dll");
  uint64_t umod = call(K32, "GetModuleHandleW", A);
  CHECK(umod != 0 && umod != kmod);
  put8(A, "api-ms-win-crt-string-l1-1-0.dll");
  CHECK(call(K32, "GetModuleHandleA", A) != 0);
  put16(A, u"ntdll.dll");  // RtlGetVersion lookup (dispatch 5341)
  CHECK(call(K32, "GetModuleHandleW", A) != 0);
  put16(A, u"setupapi.dll");
  CHECK(call(K32, "GetModuleHandleW", A) != 0);
  // Zero-count copies with null dst are no-ops (dispatch 5341 memmove)
  CHECK(call("vcruntime140.dll", "memmove", 0, A, 0) != 0);  // scratch, caller derefs return
  CHECK(call("vcruntime140.dll", "memcpy", 0, 0, 0) != 0);
  CHECK(call("vcruntime140.dll", "memset", 0, 0x41, 0) != 0);
  put16(A, u"no-such-module.dll");
  CHECK(call(K32, "GetModuleHandleW", A) == 0 &&
        call(K32, "GetLastError") == 126);
  uint64_t ev = call(K32, "CreateEventW", 0, 1, 0, 0);
  CHECK(ev != 0 && call(K32, "CloseHandle", ev) == 1);
  CHECK(call(K32, "CloseHandle", ev) == 0 && call(K32, "GetLastError") == 6);
  CHECK(call(K32, "WaitForSingleObject", ev, 0) == 0xFFFFFFFFull);
  CHECK(call(K32, "CloseHandle", ~0ull) == 0);  // pseudo-handle not closable
  uint64_t sem = call(K32, "CreateSemaphoreW", 0, 1, 2, 0);
  CHECK(sem != 0);
  CHECK(call(K32, "ReleaseSemaphore", sem, 1, A) == 1);
  int32_t prev = -1; guest_read(ctx, A, prev); CHECK(prev == 1);
  CHECK(call(K32, "ReleaseSemaphore", sem, 1, 0) == 0 &&
        call(K32, "GetLastError") == 298);  // ERROR_TOO_MANY_POSTS
  CHECK(call(K32, "CreateSemaphoreW", 0, 3, 2, 0) == 0 &&
        call(K32, "GetLastError") == 87);
  CHECK(call(K32, "CloseHandle", sem) == 1);

  // Recursive CriticalSection + TryEnter from another thread.
  const uint64_t CS = 0x6000, CV = 0x7000, CS2 = 0x7100;
  call(K32, "InitializeCriticalSection", CS);
  call(K32, "EnterCriticalSection", CS);
  call(K32, "EnterCriticalSection", CS);  // recursion: must not deadlock
  CHECK(call(K32, "TryEnterCriticalSection", CS) == 1);
  call(K32, "LeaveCriticalSection", CS);
  auto try_from_other = [&] {
    GuestCtx other = ctx;  // shares guest mem; shim state is global
    ShimFn fn = find_shim(K32, "TryEnterCriticalSection");
    other.gpr[RCX] = CS; fn(other);
    bool got = other.gpr[RAX] == 1;
    if (got) { other.gpr[RCX] = CS; find_shim(K32, "LeaveCriticalSection")(other); }
    return got;
  };
  CHECK(!std::async(std::launch::async, try_from_other).get());
  call(K32, "LeaveCriticalSection", CS);
  CHECK(!std::async(std::launch::async, try_from_other).get());  // still held once
  call(K32, "LeaveCriticalSection", CS);
  CHECK(std::async(std::launch::async, try_from_other).get());

  // ConditionVariable: wake one waiter, timeout keeps CS ownership.
  call(K32, "InitializeConditionVariable", CV);
  call(K32, "InitializeCriticalSection", CS2);
  std::atomic<bool> ready{false}, waiter_done{false};
  auto waiter = [&] {
    GuestCtx other = ctx;
    auto run = [&](const char* n, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
      other.gpr[RCX] = a; other.gpr[RDX] = b; other.gpr[8] = c;
      find_shim(K32, n)(other); return other.gpr[RAX];
    };
    run("EnterCriticalSection", CS2);
    while (!ready.load())
      if (run("SleepConditionVariableCS", CV, CS2, 5000) != 1) return false;
    run("LeaveCriticalSection", CS2);
    waiter_done = true;
    return true;
  };
  auto fut = std::async(std::launch::async, waiter);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  call(K32, "WakeConditionVariable", CV);  // may land before wait: predicate saves us
  call(K32, "EnterCriticalSection", CS2);
  ready = true;
  call(K32, "WakeConditionVariable", CV);
  call(K32, "LeaveCriticalSection", CS2);
  CHECK(fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready &&
        fut.get() && waiter_done.load());
  call(K32, "EnterCriticalSection", CS2);
  CHECK(call(K32, "SleepConditionVariableCS", CV, CS2, 20) == 0 &&
        call(K32, "GetLastError") == 1460);  // ERROR_TIMEOUT, CS reacquired
  CHECK(call(K32, "TryEnterCriticalSection", CS2) == 1);  // still owner
  call(K32, "LeaveCriticalSection", CS2);
  call(K32, "LeaveCriticalSection", CS2);
  CHECK(call(K32, "SleepConditionVariableCS", CV, CS2, 0) == 0 &&
        call(K32, "GetLastError") == 87);  // CS not owned by caller
  call(K32, "WakeAllConditionVariable", CV);  // no waiters: wake is lost, no crash
  // Live init/delete must not steal ownership (presents=4860
  // freeze: reset freed a held CS, owner Leave became non-owner).
  call(K32, "EnterCriticalSection", CS);
  call(K32, "InitializeCriticalSection", CS);  // live: keep owner
  CHECK(!std::async(std::launch::async, try_from_other).get());
  call(K32, "DeleteCriticalSection", CS);      // live: keep owner
  CHECK(!std::async(std::launch::async, try_from_other).get());
  call(K32, "LeaveCriticalSection", CS);
  CHECK(std::async(std::launch::async, try_from_other).get());
  call(K32, "DeleteCriticalSection", CS);
  call(K32, "DeleteCriticalSection", CS2);
  // Foreign Leave releases like Windows (presents=5685 freeze):
  // job-array CS Entered by one worker, Leave-d by another; the
  // non-owner no-op kept it owned forever and froze presents.
  call(K32, "InitializeCriticalSection", CS);
  call(K32, "EnterCriticalSection", CS);  // main owns
  std::async(std::launch::async, [&] {
    GuestCtx other = ctx; other.gpr[RCX] = CS;
    find_shim(K32, "LeaveCriticalSection")(other);  // foreign release
  }).get();
  CHECK(std::async(std::launch::async, try_from_other).get());

  // CS deadlock recovery (presents=7986 freeze): owner holds CS
  // then parks INFINITE on an event; waiter must force-release
  // after the threshold instead of parking forever. Owner's
  // later Leave is a non-owner no-op; event then frees owner.
  {
    setenv("DMC5_CS_DEADLOCK_MS", "300", 1);
    const uint64_t CS3 = 0x7200;
    call(K32, "InitializeCriticalSection", CS3);
    uint64_t dev = call(K32, "CreateEventW", 0, 1, 0, 0);
    std::atomic<bool> owner_in{false}, owner_done{false};
    auto owner = std::async(std::launch::async, [&] {
      guest_set_current_tid(0x2000);
      GuestCtx o = ctx;
      auto run = [&](const char* n, uint64_t a, uint64_t b = 0) {
        o.gpr[RCX] = a; o.gpr[RDX] = b;
        find_shim(K32, n)(o); return o.gpr[RAX];
      };
      run("EnterCriticalSection", CS3);
      owner_in = true;
      run("WaitForSingleObject", dev, 0xffffffffu);
      run("LeaveCriticalSection", CS3);  // stolen: must not crash
      owner_done = true;
    });
    while (!owner_in.load())
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto waiter_fut = std::async(std::launch::async, [&] {
      guest_set_current_tid(0x2004);
      GuestCtx w = ctx;
      w.gpr[RCX] = CS3;
      find_shim(K32, "EnterCriticalSection")(w);  // recovers ~1.3s
      w.gpr[RCX] = CS3;
      find_shim(K32, "LeaveCriticalSection")(w);
      return true;
    });
    CHECK(waiter_fut.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready && waiter_fut.get());
    call(K32, "SetEvent", dev);
    CHECK(owner.wait_for(std::chrono::seconds(5)) ==
              std::future_status::ready && owner_done.load());
    unsetenv("DMC5_CS_DEADLOCK_MS");
    call(K32, "CloseHandle", dev);
    call(K32, "DeleteCriticalSection", CS3);
  }

  // Lock journal rollback (presents=5280 freeze): a frame abandoned
  // by sig11 recovery must release locks it acquired, keep locks
  // the outer frame held, and commit must compress net-zero pairs.
  {
    const uint64_t JCS = 0x7400, JCS2 = 0x7500, JSRW = 0x7600;
    call(K32, "InitializeCriticalSection", JCS);
    call(K32, "InitializeCriticalSection", JCS2);
    call(K32, "InitializeSRWLock", JSRW);
    call(K32, "EnterCriticalSection", JCS2);  // outer frame lock
    uint64_t mark = recomp_lock_journal_mark();
    call(K32, "EnterCriticalSection", JCS);
    call(K32, "EnterCriticalSection", JCS);   // recursion x2
    call(K32, "EnterCriticalSection", JCS2);  // inner recursion on outer
    call(K32, "AcquireSRWLockExclusive", JSRW);
    uint64_t mtx = call(K32, "CreateMutexW", 0, 1, 0);  // owned at create
    CHECK(mtx != 0);
    CHECK(recomp_lock_journal_rollback(mark) == 5);
    // Inner locks free for another thread; outer JCS2 still held once.
    auto try_other = [&](const char* n, uint64_t a) {
      GuestCtx other = ctx; other.gpr[RCX] = a;
      find_shim(K32, n)(other); return other.gpr[RAX];
    };
    CHECK(std::async(std::launch::async, [&] {
      uint64_t r = try_other("TryEnterCriticalSection", JCS);
      if (r == 1) try_other("LeaveCriticalSection", JCS);
      return r; }).get() == 1);
    CHECK(std::async(std::launch::async, [&] {
      return try_other("TryEnterCriticalSection", JCS2); }).get() == 0);
    CHECK(std::async(std::launch::async, [&] {
      uint64_t r = try_other("TryAcquireSRWLockExclusive", JSRW);
      if (r == 1) try_other("ReleaseSRWLockExclusive", JSRW);
      return r; }).get() == 1);
    CHECK(call(K32, "WaitForSingleObject", mtx, 0) == 0x80);  // abandoned
    CHECK(call(K32, "ReleaseMutex", mtx) == 1);
    call(K32, "LeaveCriticalSection", JCS2);  // outer release still works
    // Commit: net-zero pair compresses away, rollback then no-op.
    uint64_t mark2 = recomp_lock_journal_mark();
    call(K32, "EnterCriticalSection", JCS);
    call(K32, "LeaveCriticalSection", JCS);
    recomp_lock_journal_commit(mark2);
    CHECK(recomp_lock_journal_mark() == mark2);
    CHECK(recomp_lock_journal_rollback(mark2) == 0);
    call(K32, "DeleteCriticalSection", JCS);
    call(K32, "DeleteCriticalSection", JCS2);
  }


  // ---- Sync category: SRW shared, mutex, named, pulse, APC ----
  const uint64_t SRW = 0x7200, CV3 = 0x7300;
  call(K32, "InitializeSRWLock", SRW);
  call(K32, "AcquireSRWLockShared", SRW);
  // Second shared reader (other thread) must not block; exclusive must.
  auto srw_other = [&](const char* n) {
    GuestCtx o = ctx; o.gpr[RCX] = SRW;
    find_shim(K32, n)(o); return o.gpr[RAX];
  };
  CHECK(std::async(std::launch::async, [&] {
          uint64_t r = srw_other("TryAcquireSRWLockShared");
          if (r) srw_other("ReleaseSRWLockShared");
          return r; }).get() == 1);
  CHECK(std::async(std::launch::async, [&] {
          return srw_other("TryAcquireSRWLockExclusive"); }).get() == 0);
  call(K32, "ReleaseSRWLockShared", SRW);
  CHECK(call(K32, "TryAcquireSRWLockExclusive", SRW) == 1);
  CHECK(std::async(std::launch::async, [&] {
          return srw_other("TryAcquireSRWLockShared"); }).get() == 0);
  call(K32, "ReleaseSRWLockExclusive", SRW);
  // SleepConditionVariableSRW timeout reacquires shared.
  call(K32, "InitializeConditionVariable", CV3);
  call(K32, "AcquireSRWLockShared", SRW);
  CHECK(call(K32, "SleepConditionVariableSRW", CV3, SRW, 20, 1) == 0 &&
        call(K32, "GetLastError") == 1460);
  call(K32, "ReleaseSRWLockShared", SRW);
  // Mutex: initial owner recursion, other thread times out, release.
  uint64_t mut = call(K32, "CreateMutexW", 0, 1, 0);
  CHECK(mut != 0 && call(K32, "WaitForSingleObject", mut, 0) == 0);
  CHECK(std::async(std::launch::async, [&] {
          GuestCtx o = ctx; o.gpr[RCX] = mut; o.gpr[RDX] = 30;
          find_shim(K32, "WaitForSingleObject")(o);
          return o.gpr[RAX]; }).get() == 0x102);
  CHECK(call(K32, "ReleaseMutex", mut) == 1);
  CHECK(call(K32, "ReleaseMutex", mut) == 1);
  CHECK(call(K32, "ReleaseMutex", mut) == 0);  // not owner anymore
  // Named event: second create returns same object + ALREADY_EXISTS,
  // OpenEvent finds it; SetEvent on a semaphore is invalid.
  put16(A, u"dmc5-test-event");
  uint64_t nev = call(K32, "CreateEventW", 0, 1, 0, A);
  uint64_t nev2 = call(K32, "CreateEventW", 0, 1, 0, A);
  CHECK(nev != 0 && nev2 == nev && call(K32, "GetLastError") == 183);
  uint64_t oev = call(K32, "OpenEventW", 0x1F0003, 0, A);
  CHECK(oev != 0 && call(K32, "SetEvent", oev) == 1);
  CHECK(call(K32, "WaitForSingleObject", nev, 0) == 0);
  CHECK(call(K32, "WaitForSingleObject", nev, 0) == 0);  // manual-reset
  uint64_t sem2 = call(K32, "CreateSemaphoreW", 0, 0, 1, 0);
  CHECK(call(K32, "SetEvent", sem2) == 0 &&
        call(K32, "GetLastError") == 6);
  // PulseEvent wakes a current waiter, leaves event nonsignaled.
  uint64_t pev = call(K32, "CreateEventW", 0, 0, 0, 0);
  auto pulse_waiter = std::async(std::launch::async, [&] {
    GuestCtx o = ctx; o.gpr[RCX] = pev; o.gpr[RDX] = 5000;
    find_shim(K32, "WaitForSingleObject")(o); return o.gpr[RAX];
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(call(K32, "PulseEvent", pev) == 1);
  CHECK(pulse_waiter.get() == 0);
  CHECK(call(K32, "WaitForSingleObject", pev, 0) == 0x102);
  // Pulse before the wait (lost-wakeup guard): one pending token
  // wakes the next wait once, then the event is nonsignaled again.
  CHECK(call(K32, "PulseEvent", pev) == 1);
  CHECK(call(K32, "WaitForSingleObject", pev, 0) == 0);
  CHECK(call(K32, "WaitForSingleObject", pev, 0) == 0x102);
  // Wake before SleepConditionVariableCS is LOST (Win32): sleep
  // releases CS + registers waiter atomically under cv lock, so a
  // pending token only manufactured spurious wakes (flake :395).
  const uint64_t CV4 = 0x7400, CS3 = 0x7500;
  call(K32, "InitializeConditionVariable", CV4);
  call(K32, "InitializeCriticalSection", CS3);
  call(K32, "WakeConditionVariable", CV4);
  call(K32, "EnterCriticalSection", CS3);
  CHECK(call(K32, "SleepConditionVariableCS", CV4, CS3, 20) == 0);
  call(K32, "LeaveCriticalSection", CS3);
  for (int i = 0; i < 5; i++) call(K32, "WakeConditionVariable", CV4);
  call(K32, "WakeAllConditionVariable", CV4);
  call(K32, "EnterCriticalSection", CS3);
  CHECK(call(K32, "SleepConditionVariableCS", CV4, CS3, 20) == 0);
  call(K32, "LeaveCriticalSection", CS3);
  // PulseEvent tokens accumulate the same way.
  for (int i = 0; i < 3; i++) CHECK(call(K32, "PulseEvent", pev) == 1);
  for (int i = 0; i < 3; i++)
    CHECK(call(K32, "WaitForSingleObject", pev, 0) == 0);
  CHECK(call(K32, "WaitForSingleObject", pev, 0) == 0x102);
  // APC: queued to current thread runs in alertable SleepEx.
  static std::atomic<uint64_t> apc_got{0};
  register_guest_fn(0x777000, [](GuestCtx& c) { apc_got = c.gpr[RCX]; });
  CHECK(call(K32, "QueueUserAPC", 0x777000, ~1ull, 4242) == 1);
  CHECK(call(K32, "SleepEx", 5000, 1) == 0xc0);  // WAIT_IO_COMPLETION
  CHECK(apc_got.load() == 4242);
  // Alertable wait with no APC still times out honestly.
  CHECK(call(K32, "WaitForSingleObjectEx", pev, 30, 1) == 0x102);

  // Waiter/inflight registries must never evict a live entry:
  // tok%128/tok%64 overwrote blocked waiters under SRW/bridge churn
  // and heartbeat under-reported the presents stall.
  {
    std::vector<uint64_t> wt, it;
    for (int i = 0; i < 300; i++)
      wt.push_back(diag_wait_begin("TestWait", 0x1000 + i, 0xffffffffu, 0x142000000ull + i));
    for (int i = 0; i < 200; i++)
      it.push_back(diag_inflight_begin("TestInflight"));
    CHECK(diag_waiter_count() >= 300);
    CHECK(diag_inflight_count() >= 200);
    for (uint64_t t : wt) diag_wait_end(t, "test");
    for (uint64_t t : it) diag_inflight_end(t);
    CHECK(diag_waiter_count() < 300);
    CHECK(diag_inflight_count() < 200);
  }

  guest_shutdown(ctx);
  std::printf("[shim-batch-host-test] %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}

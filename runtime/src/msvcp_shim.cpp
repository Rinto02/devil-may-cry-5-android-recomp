#include "dmc5rt/win32_shim.h"
#include "dmc5rt/log.h"
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
// MSVCP140 iostream surface (Phase F batch 2). MSVC object layout is not
// guessed: per-object state lives host-side keyed by guest `this`, so guest
// code calling the imported methods gets real streambuf/ios semantics
// (get/put areas, state bits, width/precision/flags, tie/rdbuf) without us
// inventing field offsets guest inline code might read. Char (D) and wchar
// (_W, 16-bit) instantiations share the state; element size differs.
// Unimplemented MSVCP imports stay unbound (caller logs + stops).
namespace dmc5rt {
namespace {
struct Buf {
  uint64_t eback = 0, gptr = 0, egptr = 0;
  uint64_t pbase = 0, pptr = 0, epptr = 0;
  std::recursive_mutex lock;
};
struct Ios {
  int32_t state = 0;        // goodbit=0 eofbit=1 failbit=2 badbit=4
  int32_t flags = 0x201;    // skipws | dec (MSVC default fmtflags)
  int64_t precision = 6;
  int64_t width = 0;
  uint64_t tie = 0, rdbuf = 0;
};
std::mutex g_m;
std::unordered_map<uint64_t, Buf*> g_bufs;
std::unordered_map<uint64_t, Ios> g_ios;
Buf& buf(uint64_t self) {
  std::lock_guard<std::mutex> g(g_m);
  auto it = g_bufs.find(self);
  if (it == g_bufs.end()) it = g_bufs.emplace(self, new Buf()).first;
  return *it->second;
}
Ios& ios(uint64_t self) {
  std::lock_guard<std::mutex> g(g_m);
  return g_ios[self];
}
uint64_t alloc_guest(GuestCtx& c, uint64_t size) {
  if ((!c.mem && !c.identity_mem) || !size) return 0;
  if (!c.bump) c.bump = 0x100000;
  uint64_t at = (c.bump + 15) & ~15ull;
  if (size > c.mem_size || at > c.mem_size - size) return 0;
  std::memset(guest_ptr(c, at), 0, (size_t)size);
  c.bump = at + size;
  return at;
}

// --- guest-visible object layout (MSVC x64) ---
// Hybrid lesson: guest derived ctor writes vbptr/vtable at +0 BEFORE the
// base ctor import runs; wiping it faults at [vbptr+4]. Preserve any
// nonzero +0/+8 the guest set; only install our tables when null, and
// always initialize the fields guest inline code reads (state/flags/
// _Mystrbuf/streambuf pointers), which host-side state alone left null
// -> SIGSEGV fault_addr=0 after basic_streambuf ctor on device.
extern "C" __attribute__((weak)) uint64_t recomp_synthetic_import(
    const char* dll, const char* name);
uint64_t synth(const char* name) {
  return recomp_synthetic_import
             ? recomp_synthetic_import("msvcp140.dll", name) : 0;
}
int32_t g_ostream_vbtable[2] = {0, 8};
int32_t g_istream_vbtable[2] = {0, 16};
uint64_t g_ios_vtbl[8] = {};
uint64_t g_buf_vtbl[16] = {};
uint64_t g_locale_obj[8] = {};
uint64_t g_locimp[16] = {};
uint64_t g_facetvec[64] = {};
uint64_t g_facet_obj[16] = {};
int32_t g_vb_pool[64][2] = {};
int g_vb_pool_next = 0;
uint64_t g_last_ios_ctor = 0;  // virtual-base basic_ios constructed first
bool g_tables_init = false;
void init_tables() {
  if (g_tables_init) return;
  g_tables_init = true;
  // ios vtable: [0]=scalar deleting dtor-ish, rest dtor; guest virtual
  // calls land in shim via synthetic dispatch VA, never a host pointer.
  uint64_t d = synth("??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UEAA@XZ");
  for (auto& v : g_ios_vtbl) v = d;
  uint64_t bd = synth("??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ");
  for (auto& v : g_buf_vtbl) v = bd;
  // streambuf virtuals (MSVC order): dtor, _Lock, _Unlock, overflow,
  // pbackfail, showmanyc, underflow, uflow, xsgetn, xsputn, seekoff,
  // seekpos, setbuf, sync, imbue
  g_buf_vtbl[1] = synth("?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ");
  g_buf_vtbl[2] = synth("?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ");
  g_buf_vtbl[3] = synth("?overflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGG@Z");
  g_buf_vtbl[4] = synth("?pbackfail@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGG@Z");
  g_buf_vtbl[5] = synth("?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JXZ");
  g_buf_vtbl[6] = synth("?underflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ");
  g_buf_vtbl[7] = synth("?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ");
  g_buf_vtbl[8] = synth("?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEA_W_J@Z");
  g_buf_vtbl[9] = synth("?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEB_W_J@Z");
  g_buf_vtbl[12] = synth("?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAPEAV12@PEA_W_J@Z");
  g_buf_vtbl[13] = synth("?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAHXZ");
  g_buf_vtbl[14] = synth("?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAXAEBVlocale@2@@Z");
  // locale::_Ptr must be non-null: guest use_facet/getloc inline code
  // dereferences _Ploc->_Facetvec[id]; a zeroed locale faults at 0.
  for (auto& f : g_facetvec) f = (uint64_t)(uintptr_t)g_facet_obj;
  g_facet_obj[0] = (uint64_t)(uintptr_t)g_ios_vtbl;
  g_locimp[0] = 0x7fffffff;  // refcount-ish
  g_locimp[1] = (uint64_t)(uintptr_t)g_facetvec;
  g_locimp[2] = 64;          // _Facetcount
  g_locale_obj[0] = (uint64_t)(uintptr_t)g_locimp;
}
void dump_obj(const char* kind, uint64_t self, int qwords) {
  if (!self) { std::fprintf(stderr, "checkpoint msvcp_dump %s this=0x0 (null, skipped)\n", kind); return; }
  std::fprintf(stderr, "checkpoint msvcp_dump %s this=0x%llx:", kind,
               (unsigned long long)self);
  for (int i = 0; i < qwords; i++) {
    uint64_t v = 0;
    std::memcpy(&v, (void*)(uintptr_t)(self + i * 8), 8);
    std::fprintf(stderr, " [%x]=0x%llx", i * 8, (unsigned long long)v);
  }
  std::fprintf(stderr, "\n");
}
uint64_t rd64g(GuestCtx& c, uint64_t a) { uint64_t v = 0; guest_read(c, a, v); return v; }
void wr64g(GuestCtx& c, uint64_t a, uint64_t v) { guest_write(c, a, v); }
void wr32g(GuestCtx& c, uint64_t a, uint32_t v) { guest_write(c, a, v); }
// basic_ios (sizeof 0x60): +0 vtbl, +0x10 _Mystate, +0x18 _Fmtfl,
// +0x20 _Prec, +0x28 _Wide, +0x40 _Ploc, +0x48 _Mystrbuf,
// +0x50 _Tiestr, +0x58 _Fillch. Preserve guest vtable at +0.
void ios_init_guest(GuestCtx& c, uint64_t self, uint64_t sb) {
  if (!self) return;
  init_tables();
  if (!rd64g(c, self)) wr64g(c, self, (uint64_t)(uintptr_t)g_ios_vtbl);
  wr32g(c, self + 0x10, sb ? 0 : 4);  // badbit when no streambuf
  wr32g(c, self + 0x14, 0);
  wr32g(c, self + 0x18, 0x201);       // skipws | dec
  wr64g(c, self + 0x20, 6);           // precision
  wr64g(c, self + 0x28, 0);           // width
  wr64g(c, self + 0x30, 0);
  wr64g(c, self + 0x38, 0);
  wr64g(c, self + 0x40, (uint64_t)(uintptr_t)g_locale_obj);
  wr64g(c, self + 0x48, sb);          // _Mystrbuf
  wr64g(c, self + 0x50, 0);           // _Tiestr
  guest_write(c, self + 0x58, (uint16_t)' ');
  Ios& i = ios(self); i = Ios(); i.rdbuf = sb;
  if (!sb) i.state = 4;
}
// basic_streambuf (sizeof 0x68): +0 vtbl, +8 _Gfirst, +0x10 _Pfirst,
// +0x18 _IGfirst, +0x20 _IPfirst, +0x28 _Gnext, +0x30 _Pnext,
// +0x38 _IGnext, +0x40 _IPnext, +0x48 _Gcount, +0x4c _Pcount,
// +0x50 _IGcount, +0x58 _IPcount, +0x60 _Plocale. Preserve +0.
void buf_init_guest(GuestCtx& c, uint64_t self) {
  if (!self) return;
  init_tables();
  if (!rd64g(c, self)) wr64g(c, self, (uint64_t)(uintptr_t)g_buf_vtbl);
  wr64g(c, self + 0x08, 0); wr64g(c, self + 0x10, 0);
  wr64g(c, self + 0x18, self + 0x08); wr64g(c, self + 0x20, self + 0x10);
  wr64g(c, self + 0x28, 0); wr64g(c, self + 0x30, 0);
  wr64g(c, self + 0x38, self + 0x28); wr64g(c, self + 0x40, self + 0x30);
  wr32g(c, self + 0x48, 0); wr32g(c, self + 0x4c, 0);
  wr64g(c, self + 0x50, self + 0x48); wr64g(c, self + 0x58, self + 0x4c);
  wr64g(c, self + 0x60, (uint64_t)(uintptr_t)g_locale_obj);
}
// Resolve virtual-base basic_ios via guest vbptr (preserve it). When
// vbptr is null we must install a fallback vbtable regardless of
// _MostDerived: guest inline code reads [vbptr+4] right after the
// base ctor returns (device dispatch #39: istream ctor most=0,
// vbptr=0, ios unresolved -> fault_addr=0x4 at guest_rip
// 0x1424a4d0f). Returning 0 there is a certain fault, not a deferral.
uint64_t stream_ios_guest(GuestCtx& c, uint64_t self, bool most_derived,
                          bool istream, uint64_t sb = 0) {
  if (!self) return 0;
  init_tables();
  uint64_t vbptr = rd64g(c, self);
  // Device fault (wostringstream-shaped object): basic_ios ctor ran at
  // self+0x88, ostream ctor sb=self+8, then guest faulted at 0. If the
  // guest vbptr is not installed yet at ostream-ctor time, installing
  // our {0,8} vbtable initializes ios OVER the embedded streambuf and
  // leaves the real basic_ios _Mystrbuf null. The just-constructed
  // virtual-base ios nearby (with embedded sb between) is the real one:
  // point a pooled vbtable at it so guest vbptr reads agree.
  // g_last_ios_ctor is cleared once a stream ctor consumes it, so a
  // stale ios from a previous object (device: wostringstream ios at
  // +0x1b8 from the next istream) is never reused here.
  if (!vbptr && g_last_ios_ctor > self && g_last_ios_ctor - self <= 0x200 &&
      g_last_ios_ctor != sb && (sb < self || sb < g_last_ios_ctor)) {
    int slot = g_vb_pool_next++ & 63;
    g_vb_pool[slot][0] = 0;
    g_vb_pool[slot][1] = (int32_t)(g_last_ios_ctor - self);
    wr64g(c, self, (uint64_t)(uintptr_t)g_vb_pool[slot]);
    std::fprintf(stderr,
        "checkpoint msvcp_vbptr_fallback this=0x%llx ios=0x%llx off=0x%llx sb=0x%llx most=%d\n",
        (unsigned long long)self, (unsigned long long)g_last_ios_ctor,
        (unsigned long long)(g_last_ios_ctor - self),
        (unsigned long long)sb, (int)most_derived);
    return g_last_ios_ctor;
  }
  if (!vbptr) {
    // No guest vbptr and no just-constructed ios nearby (device
    // wistringstream shape: stringbuf below istream this, ios at
    // this+16). Install the standard fallback vbtable -- istream
    // {0,16} (vbptr+_Chcount), ostream {0,8} -- so [vbptr+4] reads
    // the ios offset and s_stream_ctor initializes _Mystrbuf there.
    // basic_iostream reaches here twice (istream base, then ostream
    // base at +16); each gets a vbtable + ios with _Mystrbuf=sb.
    wr64g(c, self, (uint64_t)(uintptr_t)(istream ? g_istream_vbtable
                                                 : g_ostream_vbtable));
    uint64_t ios_at = self + (istream ? 16 : 8);
    if (!rd64g(c, ios_at)) wr64g(c, ios_at, (uint64_t)(uintptr_t)g_ios_vtbl);
    std::fprintf(stderr,
        "checkpoint msvcp_vbptr_install %s this=0x%llx ios=0x%llx off=%d sb=0x%llx most=%d%s\n",
        istream ? "istream" : "ostream", (unsigned long long)self,
        (unsigned long long)ios_at, istream ? 16 : 8,
        (unsigned long long)sb, (int)most_derived,
        ios_at == sb ? " OVERLAP_SB" : "");
    vbptr = rd64g(c, self);
  }
  if (!vbptr) return 0;
  int32_t off = 0;
  if (c.identity_mem || vbptr >= c.mem_size) std::memcpy(&off, (void*)(uintptr_t)(vbptr + 4), 4);
  else if (!guest_read(c, vbptr + 4, off)) return 0;
  if (off < 0 || off > 0x1000) return 0;
  return self + (uint64_t)off;
}
// --- streambuf core (elem = 1 or 2 bytes) ---
int64_t sgetc_impl(GuestCtx& c, uint64_t self, int elem) {
  Buf& b = buf(self);
  if (b.gptr && b.gptr < b.egptr) {
    if (elem == 1) { uint8_t v = 0; return guest_read(c, b.gptr, v) ? v : -1; }
    uint16_t v = 0; return guest_read(c, b.gptr, v) ? v : -1;
  }
  return -1;  // underflow() of base streambuf: EOF
}
int64_t sbumpc_impl(GuestCtx& c, uint64_t self, int elem) {
  int64_t v = sgetc_impl(c, self, elem);
  if (v >= 0) buf(self).gptr += elem;
  return v;
}
void s_buf_ctor(GuestCtx& c) { Buf& b = buf(c.gpr[RCX]); b.eback=b.gptr=b.egptr=b.pbase=b.pptr=b.epptr=0; buf_init_guest(c, c.gpr[RCX]); if (c.identity_mem) dump_obj("streambuf", c.gpr[RCX], 20); c.gpr[RAX] = c.gpr[RCX]; }
void s_buf_dtor(GuestCtx& c) {
  std::lock_guard<std::mutex> g(g_m);
  auto it = g_bufs.find(c.gpr[RCX]);
  if (it != g_bufs.end()) { delete it->second; g_bufs.erase(it); }
  c.gpr[RAX] = c.gpr[RCX];
}
void s_setg(GuestCtx& c) {
  Buf& b = buf(c.gpr[RCX]);
  b.eback = c.gpr[RDX]; b.gptr = c.gpr[8]; b.egptr = c.gpr[9];
  c.gpr[RAX] = 0;
}
void s_setp(GuestCtx& c) {  // (first,last)
  Buf& b = buf(c.gpr[RCX]);
  b.pbase = b.pptr = c.gpr[RDX]; b.epptr = c.gpr[8];
  c.gpr[RAX] = 0;
}
void s_setp3(GuestCtx& c) {  // (first,next,last) wchar overload
  Buf& b = buf(c.gpr[RCX]);
  b.pbase = c.gpr[RDX]; b.pptr = c.gpr[8]; b.epptr = c.gpr[9];
  c.gpr[RAX] = 0;
}
void s_eback(GuestCtx& c) { c.gpr[RAX] = buf(c.gpr[RCX]).eback; }
void s_gptr(GuestCtx& c) { c.gpr[RAX] = buf(c.gpr[RCX]).gptr; }
void s_egptr(GuestCtx& c) { c.gpr[RAX] = buf(c.gpr[RCX]).egptr; }
void s_pptr(GuestCtx& c) { c.gpr[RAX] = buf(c.gpr[RCX]).pptr; }
void s_epptr(GuestCtx& c) { c.gpr[RAX] = buf(c.gpr[RCX]).epptr; }
template <int E> void s_gbump_t(GuestCtx& c) {
  Buf& b = buf(c.gpr[RCX]);
  b.gptr += (uint64_t)(int64_t)(int32_t)c.gpr[RDX] * E;
  c.gpr[RAX] = 0;
}
template <int E> void s_pninc(GuestCtx& c) {  // _Pninc: return pptr++
  Buf& b = buf(c.gpr[RCX]);
  c.gpr[RAX] = b.pptr;
  if (b.pptr) b.pptr += E;
}
template <int E> void s_sgetc(GuestCtx& c) {
  c.gpr[RAX] = (uint64_t)sgetc_impl(c, c.gpr[RCX], E);
}
template <int E> void s_snextc(GuestCtx& c) {
  if (sbumpc_impl(c, c.gpr[RCX], E) < 0) { c.gpr[RAX] = (uint64_t)-1; return; }
  c.gpr[RAX] = (uint64_t)sgetc_impl(c, c.gpr[RCX], E);
}
template <int E> void s_sputc(GuestCtx& c) {
  Buf& b = buf(c.gpr[RCX]);
  if (b.pptr && b.pptr < b.epptr) {
    bool ok = E == 1 ? guest_write(c, b.pptr, (uint8_t)c.gpr[RDX])
                     : guest_write(c, b.pptr, (uint16_t)c.gpr[RDX]);
    if (ok) { b.pptr += E; c.gpr[RAX] = c.gpr[RDX]; return; }
  }
  c.gpr[RAX] = (uint64_t)-1;  // overflow() base: EOF
}
template <int E> void s_xsgetn(GuestCtx& c) {  // (dst,count) -> copied
  Buf& b = buf(c.gpr[RCX]);
  int64_t want = (int64_t)c.gpr[8];
  int64_t avail = b.gptr && b.egptr > b.gptr ? (int64_t)((b.egptr - b.gptr) / E) : 0;
  int64_t n = want < avail ? want : avail;
  if (n < 0) n = 0;
  if (n && guest_range(c, c.gpr[RDX], (size_t)n * E) &&
      guest_range(c, b.gptr, (size_t)n * E)) {
    std::memcpy(guest_ptr(c, c.gpr[RDX]), guest_ptr(c, b.gptr), (size_t)n * E);
    b.gptr += (uint64_t)n * E;
  } else n = 0;
  c.gpr[RAX] = (uint64_t)n;
}
template <int E> void s_xsputn(GuestCtx& c) {  // (src,count) -> copied
  Buf& b = buf(c.gpr[RCX]);
  int64_t want = (int64_t)c.gpr[8];
  int64_t avail = b.pptr && b.epptr > b.pptr ? (int64_t)((b.epptr - b.pptr) / E) : 0;
  int64_t n = want < avail ? want : avail;
  if (n < 0) n = 0;
  if (n && guest_range(c, c.gpr[RDX], (size_t)n * E) &&
      guest_range(c, b.pptr, (size_t)n * E)) {
    std::memcpy(guest_ptr(c, b.pptr), guest_ptr(c, c.gpr[RDX]), (size_t)n * E);
    b.pptr += (uint64_t)n * E;
  } else n = 0;
  c.gpr[RAX] = (uint64_t)n;
}
void s_eof(GuestCtx& c) { c.gpr[RAX] = (uint64_t)-1; }  // overflow/underflow/uflow/pbackfail base
void s_sync(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_showmanyc(GuestCtx& c) {
  Buf& b = buf(c.gpr[RCX]);
  c.gpr[RAX] = b.gptr && b.egptr > b.gptr ? b.egptr - b.gptr : 0;
}
void s_setbuf(GuestCtx& c) { c.gpr[RAX] = c.gpr[RCX]; }  // returns this
void s_imbue(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_buf_lock(GuestCtx& c) { buf(c.gpr[RCX]).lock.lock(); c.gpr[RAX] = 0; }
void s_buf_unlock(GuestCtx& c) { buf(c.gpr[RCX]).lock.unlock(); c.gpr[RAX] = 0; }
// --- ios_base / basic_ios ---
void s_ios_ctor(GuestCtx& c) { g_last_ios_ctor = c.gpr[RCX]; ios_init_guest(c, c.gpr[RCX], 0); if (c.identity_mem) dump_obj("basic_ios", c.gpr[RCX], 12); c.gpr[RAX] = c.gpr[RCX]; }
void s_ios_dtor(GuestCtx& c) {
  std::lock_guard<std::mutex> g(g_m); g_ios.erase(c.gpr[RCX]);
  c.gpr[RAX] = c.gpr[RCX];
}
template <bool ISTREAM>
void s_stream_ctor(GuestCtx& c) {  // (streambuf*, bool _MostDerived)
  uint64_t self = c.gpr[RCX], sb = c.gpr[RDX];
  uint64_t vb_before = rd64g(c, self);
  uint64_t ios_at = stream_ios_guest(c, self, c.gpr[8] != 0, ISTREAM, sb);
  std::fprintf(stderr,
      "checkpoint msvcp_stream_ctor %s this=0x%llx sb=0x%llx most=%llu vbptr_before=0x%llx vbptr_after=0x%llx ios=0x%llx last_ios=0x%llx\n",
      ISTREAM ? "istream" : "ostream", (unsigned long long)self,
      (unsigned long long)sb, (unsigned long long)c.gpr[8],
      (unsigned long long)vb_before, (unsigned long long)rd64g(c, self),
      (unsigned long long)ios_at, (unsigned long long)g_last_ios_ctor);
  if (ios_at) {
    ios_init_guest(c, ios_at, sb);
    wr64g(c, ios_at + 0x48, sb);  // _Mystrbuf explicit (dump was pre-ctor)
    std::fprintf(stderr,
        "checkpoint msvcp_mystrbuf ios=0x%llx sb=0x%llx readback=0x%llx\n",
        (unsigned long long)ios_at, (unsigned long long)sb,
        (unsigned long long)rd64g(c, ios_at + 0x48));
    if (c.identity_mem) dump_obj("basic_ios_after_stream_ctor", ios_at, 12);
  }
  if (ios_at && ios_at == g_last_ios_ctor) g_last_ios_ctor = 0;  // consumed
  Ios& i = ios(self); i = Ios(); i.rdbuf = sb;  // host alias by stream this
  if (ISTREAM) wr64g(c, self + 8, 0);           // _Chcount
  c.gpr[RAX] = self;
}
void s_fail(GuestCtx& c) { c.gpr[RAX] = (ios(c.gpr[RCX]).state & 6) ? 1 : 0; }
void s_good(GuestCtx& c) { c.gpr[RAX] = ios(c.gpr[RCX]).state == 0 ? 1 : 0; }
void s_bool(GuestCtx& c) { c.gpr[RAX] = (ios(c.gpr[RCX]).state & 6) ? 0 : 1; }
void s_precision(GuestCtx& c) {
  Ios& i = ios(c.gpr[RCX]);
  c.gpr[RAX] = (uint64_t)i.precision; i.precision = (int64_t)c.gpr[RDX];
}
void s_width_get(GuestCtx& c) { c.gpr[RAX] = (uint64_t)ios(c.gpr[RCX]).width; }
void s_width_set(GuestCtx& c) {
  Ios& i = ios(c.gpr[RCX]);
  c.gpr[RAX] = (uint64_t)i.width; i.width = (int64_t)c.gpr[RDX];
}
void s_flags(GuestCtx& c) { c.gpr[RAX] = (uint32_t)ios(c.gpr[RCX]).flags; }
void s_unsetf(GuestCtx& c) {
  Ios& i = ios(c.gpr[RCX]);
  c.gpr[RAX] = (uint32_t)i.flags; i.flags &= ~(int32_t)c.gpr[RDX];
}
void s_setstate(GuestCtx& c) {  // (bits, reraise)
  ios(c.gpr[RCX]).state |= (int32_t)c.gpr[RDX];
  c.gpr[RAX] = 0;
}
void s_rdbuf(GuestCtx& c) { c.gpr[RAX] = ios(c.gpr[RCX]).rdbuf; }
void s_tie(GuestCtx& c) { c.gpr[RAX] = ios(c.gpr[RCX]).tie; }
void s_getloc(GuestCtx& c) {  // locale by value: rcx=hidden ret, rdx=this
  uint64_t loc = alloc_guest(c, 16);
  guest_write(c, c.gpr[RCX], loc);
  c.gpr[RAX] = c.gpr[RCX];
}
void s_ipfx(GuestCtx& c) {  // _Ipfx(bool): true if stream good
  c.gpr[RAX] = ios(c.gpr[RCX]).state == 0 ? 1 : 0;
}
void s_osfx(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_flush(GuestCtx& c) { c.gpr[RAX] = c.gpr[RCX]; }
template <int E> void s_istream_get(GuestCtx& c) {
  Ios& i = ios(c.gpr[RCX]);
  int64_t v = i.rdbuf ? sbumpc_impl(c, i.rdbuf, E) : -1;
  if (v < 0) i.state |= 3;  // eofbit|failbit
  c.gpr[RAX] = (uint64_t)v;
}
template <int E> void s_extract_real(GuestCtx& c) {  // operator>>(float/double&)
  Ios& i = ios(c.gpr[RCX]);
  std::string text;
  if (i.rdbuf) {
    Buf& b = buf(i.rdbuf);
    while (b.gptr && b.gptr < b.egptr) {
      int64_t ch = sgetc_impl(c, i.rdbuf, E);
      if (ch < 0) break;
      if (text.empty() && std::isspace((int)ch)) { b.gptr += E; continue; }
      if (!(std::isdigit((int)ch) || ch == '.' || ch == '-' || ch == '+' ||
            ch == 'e' || ch == 'E')) break;
      text.push_back((char)ch); b.gptr += E;
    }
  }
  if (text.empty()) { i.state |= 2; }
  else {
    double v = std::strtod(text.c_str(), nullptr);
    // float overload is distinguished by registration thunk wrapper below.
    guest_write(c, c.gpr[RDX], v);
  }
  c.gpr[RAX] = c.gpr[RCX];
}
void s_extract_float(GuestCtx& c) {
  uint64_t save_rdx = c.gpr[RDX];
  uint64_t tmp = alloc_guest(c, 16);
  c.gpr[RDX] = tmp;
  s_extract_real<2>(c);
  double v = 0; guest_read(c, tmp, v);
  guest_write(c, save_rdx, (float)v);
  c.gpr[RAX] = c.gpr[RCX];
}
// --- _Lockit / locale / ctype / errors ---
std::recursive_mutex g_lockit_mutex;
std::unordered_map<uint64_t, int> g_lockit_held;
void s_lockit_ctor(GuestCtx& c) {
  g_lockit_mutex.lock();
  std::lock_guard<std::mutex> g(g_m); g_lockit_held[c.gpr[RCX]]++;
  c.gpr[RAX] = c.gpr[RCX];
}
void s_lockit_dtor(GuestCtx& c) {
  bool held = false;
  { std::lock_guard<std::mutex> g(g_m);
    auto it = g_lockit_held.find(c.gpr[RCX]);
    if (it != g_lockit_held.end() && it->second > 0) { it->second--; held = true; } }
  if (held) g_lockit_mutex.unlock();
  c.gpr[RAX] = c.gpr[RCX];
}
void s_locale_bid(GuestCtx& c) {  // locale::id::operator size_t-ish: stable nonzero
  c.gpr[RAX] = 1 + (c.gpr[RCX] >> 4) % 64;
}
void s_getgloballocale(GuestCtx& c) { c.gpr[RAX] = alloc_guest(c, 64); }
void s_getcat(GuestCtx& c) {  // _Getcat(facet**, locale*): category bits
  guest_write(c, c.gpr[RCX], (uint64_t)0);
  c.gpr[RAX] = 0x10;  // _M_ctype category bit (MSVC _CATMASK)
}
template <int E> void s_ctype_is(GuestCtx& c) {  // is(mask, ch)
  uint32_t mask = (uint32_t)c.gpr[RDX];
  int ch = (int)c.gpr[8];
  uint32_t got = 0;
  if (std::isspace(ch)) got |= 0x01;
  if (std::isprint(ch)) got |= 0x02;
  if (std::iscntrl(ch)) got |= 0x04;
  if (std::isupper(ch)) got |= 0x08;
  if (std::islower(ch)) got |= 0x10;
  if (std::isalpha(ch)) got |= 0x18;
  if (std::isdigit(ch)) got |= 0x20;
  if (std::ispunct(ch)) got |= 0x40;
  if (std::isxdigit(ch)) got |= 0x80;
  c.gpr[RAX] = (got & mask) ? 1 : 0;
}
void s_xthrow(GuestCtx& c) {
  DMC5RT_LOG("dmc5rt", "[msvcp] std exception throw shim reached; terminating guest");
  std::abort();
}
}  // namespace

void register_msvcp_shims() {
  // streambuf wchar + char
  register_shim("msvcp140.dll", "??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", s_buf_ctor);
  register_shim("msvcp140.dll", "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ", s_buf_ctor);
  register_shim("msvcp140.dll", "??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", s_buf_dtor);
  register_shim("msvcp140.dll", "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ", s_buf_dtor);
  register_shim("msvcp140.dll", "?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z", s_setg);
  register_shim("msvcp140.dll", "?setp@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z", s_setp3);
  register_shim("msvcp140.dll", "?setp@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W0@Z", s_setp);
  register_shim("msvcp140.dll", "?eback@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", s_eback);
  register_shim("msvcp140.dll", "?gptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", s_gptr);
  register_shim("msvcp140.dll", "?gptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", s_gptr);
  register_shim("msvcp140.dll", "?egptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", s_egptr);
  register_shim("msvcp140.dll", "?pptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", s_pptr);
  register_shim("msvcp140.dll", "?pptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", s_pptr);
  register_shim("msvcp140.dll", "?epptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", s_epptr);
  register_shim("msvcp140.dll", "?gbump@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXH@Z", s_gbump_t<2>);
  register_shim("msvcp140.dll", "?gbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXH@Z", s_gbump_t<1>);
  register_shim("msvcp140.dll", "?_Pninc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAPEA_WXZ", s_pninc<2>);
  register_shim("msvcp140.dll", "?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", s_pninc<1>);
  register_shim("msvcp140.dll", "?sgetc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", s_sgetc<2>);
  register_shim("msvcp140.dll", "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", s_sgetc<1>);
  register_shim("msvcp140.dll", "?snextc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", s_snextc<2>);
  register_shim("msvcp140.dll", "?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", s_snextc<1>);
  register_shim("msvcp140.dll", "?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAG_W@Z", s_sputc<2>);
  register_shim("msvcp140.dll", "?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA_JPEB_W_J@Z", s_xsputn<2>);
  register_shim("msvcp140.dll", "?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEA_W_J@Z", s_xsgetn<2>);
  register_shim("msvcp140.dll", "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z", s_xsgetn<1>);
  register_shim("msvcp140.dll", "?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEB_W_J@Z", s_xsputn<2>);
  register_shim("msvcp140.dll", "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z", s_xsputn<1>);
  register_shim("msvcp140.dll", "?overflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGG@Z", s_eof);
  register_shim("msvcp140.dll", "?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z", s_eof);
  register_shim("msvcp140.dll", "?pbackfail@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGG@Z", s_eof);
  register_shim("msvcp140.dll", "?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z", s_eof);
  register_shim("msvcp140.dll", "?underflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ", s_eof);
  register_shim("msvcp140.dll", "?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", s_eof);
  register_shim("msvcp140.dll", "?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ", s_eof);
  register_shim("msvcp140.dll", "?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", s_eof);
  register_shim("msvcp140.dll", "?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAHXZ", s_sync);
  register_shim("msvcp140.dll", "?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", s_sync);
  register_shim("msvcp140.dll", "?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JXZ", s_showmanyc);
  register_shim("msvcp140.dll", "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ", s_showmanyc);
  register_shim("msvcp140.dll", "?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAPEAV12@PEA_W_J@Z", s_setbuf);
  register_shim("msvcp140.dll", "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAPEAV12@PEAD_J@Z", s_setbuf);
  register_shim("msvcp140.dll", "?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAXAEBVlocale@2@@Z", s_imbue);
  register_shim("msvcp140.dll", "?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAXAEBVlocale@2@@Z", s_imbue);
  register_shim("msvcp140.dll", "?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", s_buf_lock);
  register_shim("msvcp140.dll", "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", s_buf_lock);
  register_shim("msvcp140.dll", "?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", s_buf_unlock);
  register_shim("msvcp140.dll", "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", s_buf_unlock);
  // ios_base / basic_ios / istream / ostream
  register_shim("msvcp140.dll", "??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", s_ios_ctor);
  register_shim("msvcp140.dll", "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ", s_ios_ctor);
  register_shim("msvcp140.dll", "??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", s_ios_dtor);
  register_shim("msvcp140.dll", "??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ", s_ios_dtor);
  register_shim("msvcp140.dll", "??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z", s_stream_ctor<true>);
  register_shim("msvcp140.dll", "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", s_stream_ctor<true>);
  register_shim("msvcp140.dll", "??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z", s_stream_ctor<false>);
  register_shim("msvcp140.dll", "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", s_stream_ctor<false>);
  register_shim("msvcp140.dll", "??1?$basic_ostream@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", s_ios_dtor);
  register_shim("msvcp140.dll", "??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAA@XZ", s_ios_dtor);
  register_shim("msvcp140.dll", "??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", s_ios_dtor);
  register_shim("msvcp140.dll", "??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAXXZ", s_ios_dtor);
  register_shim("msvcp140.dll", "?fail@ios_base@std@@QEBA_NXZ", s_fail);
  register_shim("msvcp140.dll", "?good@ios_base@std@@QEBA_NXZ", s_good);
  register_shim("msvcp140.dll", "??Bios_base@std@@QEBA_NXZ", s_bool);
  register_shim("msvcp140.dll", "?precision@ios_base@std@@QEAA_J_J@Z", s_precision);
  register_shim("msvcp140.dll", "?width@ios_base@std@@QEBA_JXZ", s_width_get);
  register_shim("msvcp140.dll", "?width@ios_base@std@@QEAA_J_J@Z", s_width_set);
  register_shim("msvcp140.dll", "?flags@ios_base@std@@QEBAHXZ", s_flags);
  register_shim("msvcp140.dll", "?unsetf@ios_base@std@@QEAAXH@Z", s_unsetf);
  register_shim("msvcp140.dll", "?setstate@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z", s_setstate);
  register_shim("msvcp140.dll", "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", s_setstate);
  register_shim("msvcp140.dll", "?rdbuf@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBAPEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@2@XZ", s_rdbuf);
  register_shim("msvcp140.dll", "?tie@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBAPEAV?$basic_ostream@_WU?$char_traits@_W@std@@@2@XZ", s_tie);
  register_shim("msvcp140.dll", "?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", s_getloc);
  register_shim("msvcp140.dll", "?_Ipfx@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA_N_N@Z", s_ipfx);
  register_shim("msvcp140.dll", "?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z", s_ipfx);
  register_shim("msvcp140.dll", "?_Osfx@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", s_osfx);
  register_shim("msvcp140.dll", "?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@XZ", s_flush);
  register_shim("msvcp140.dll", "?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", s_istream_get<2>);
  register_shim("msvcp140.dll", "?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ", s_istream_get<1>);
  register_shim("msvcp140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAN@Z", s_extract_real<2>);
  register_shim("msvcp140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAM@Z", s_extract_float);
  // _Lockit / locale / ctype / throws
  register_shim("msvcp140.dll", "??0_Lockit@std@@QEAA@H@Z", s_lockit_ctor);
  register_shim("msvcp140.dll", "??1_Lockit@std@@QEAA@XZ", s_lockit_dtor);
  register_shim("msvcp140.dll", "??Bid@locale@std@@QEAA_KXZ", s_locale_bid);
  register_shim("msvcp140.dll", "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", s_getgloballocale);
  register_shim("msvcp140.dll", "?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", s_getcat);
  register_shim("msvcp140.dll", "?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", s_getcat);
  register_shim("msvcp140.dll", "?is@?$ctype@_W@std@@QEBA_NF_W@Z", s_ctype_is<2>);
  register_shim("msvcp140.dll", "?is@?$ctype@D@std@@QEBA_NFD@Z", s_ctype_is<1>);
  register_shim("msvcp140.dll", "?_Xbad_function_call@std@@YAXXZ", s_xthrow);
  register_shim("msvcp140.dll", "?_Xlength_error@std@@YAXPEBD@Z", s_xthrow);
  register_shim("msvcp140.dll", "?_Xout_of_range@std@@YAXPEBD@Z", s_xthrow);
  DMC5RT_LOG("dmc5rt", "[msvcp] iostream batch registered");
}
// Data imports (vtables/vbtables/std streams): IAT slot must hold the
// real object VA, not a synthetic dispatch VA guest code dereferences.
extern "C" uint64_t recomp_data_import(const char* dll, const char* name) {
  if (!dll || !name) return 0;
  std::string d = dll;
  for (auto& ch : d) ch = (char)std::tolower((unsigned char)ch);
  if (d != "msvcp140.dll") return 0;
  init_tables();
  std::string n = name;
  static uint64_t streams[8][32] = {};
  static uint64_t ids[8] = {};
  auto stream_obj = [&](int idx, bool istream) -> uint64_t {
    uint64_t self = (uint64_t)(uintptr_t)streams[idx];
    if (!streams[idx][0]) {
      streams[idx][0] = (uint64_t)(uintptr_t)(istream ? g_istream_vbtable
                                                       : g_ostream_vbtable);
      uint64_t ios_at = self + (istream ? 16 : 8);
      std::memcpy((void*)(uintptr_t)ios_at, &g_ios_vtbl, 8);
      uint64_t sb = self + 0x100;
      GuestCtx c; c.identity_mem = true; c.mem_size = (size_t)(1ULL << 48);
      buf_init_guest(c, sb);
      ios_init_guest(c, ios_at, sb);
    }
    return self;
  };
  if (n.find("??_7?$basic_ios@") == 0) return (uint64_t)(uintptr_t)g_ios_vtbl;
  if (n.find("??_7?$basic_streambuf@") == 0) return (uint64_t)(uintptr_t)g_buf_vtbl;
  if (n.find("??_8?$basic_ostream@") == 0) return (uint64_t)(uintptr_t)g_ostream_vbtable;
  if (n.find("??_8?$basic_istream@") == 0) return (uint64_t)(uintptr_t)g_istream_vbtable;
  if (n.rfind("?cout@std@@", 0) == 0) return stream_obj(0, false);
  if (n.rfind("?cerr@std@@", 0) == 0) return stream_obj(1, false);
  if (n.rfind("?clog@std@@", 0) == 0) return stream_obj(2, false);
  if (n.rfind("?cin@std@@", 0) == 0) return stream_obj(3, true);
  if (n.rfind("?wcout@std@@", 0) == 0) return stream_obj(4, false);
  if (n.rfind("?wcerr@std@@", 0) == 0) return stream_obj(5, false);
  if (n.rfind("?wclog@std@@", 0) == 0) return stream_obj(6, false);
  if (n.rfind("?wcin@std@@", 0) == 0) return stream_obj(7, true);
  if (n.find("?id@") != std::string::npos) return (uint64_t)(uintptr_t)ids;
  return 0;
}
}  // namespace dmc5rt


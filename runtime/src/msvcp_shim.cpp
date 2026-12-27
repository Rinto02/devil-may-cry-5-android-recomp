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
  int elem = 2;  // char=1, wchar=2 (set by ctor/setg/setp)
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
  if (!size) return 0;
  if (c.identity_mem) {  // guest VA == host VA: host heap is guest heap
    void* p = std::calloc(1, (size_t)size + 256);  // zero slack: field/slot over-read stays in-object
    return guest_untag((uint64_t)(uintptr_t)p);
  }
  if (!c.mem) return 0;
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
// Mega-audit: EVERY shim vtable/object oversized with zero slack.
// A guest virtual slot or field read past a shim table must land in
// our zero/generic slack, never adjacent host globals (dispatch
// #268 garbage target) or the next static object (std streams:
// sb at +0x100 overlapped the next 0x100-byte stream row).
int32_t g_ostream_vbtable[16] = {0, 8};
int32_t g_istream_vbtable[16] = {0, 16};
uint64_t g_ios_vtbl[128] = {};
uint64_t g_buf_vtbl[128] = {};
uint64_t g_locale_obj[64] = {};
uint64_t g_locimp[64] = {};
uint64_t g_facetvec[128] = {};
uint64_t g_facet_obj[64] = {};
uint64_t g_facet_objs[128][64] = {};
uint64_t g_facet_vtbl[128] = {};
uint64_t g_locimp_vtbl[128] = {};
void s_facet_generic(GuestCtx& c);
void s_facet_incref(GuestCtx& c);
void s_facet_decref(GuestCtx& c);
template <int Slot> void s_facet_slot(GuestCtx& c);
int32_t g_vb_pool[8192][16] = {};  // never wrap-reuse a live vbtable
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
  // Facets: guest use_facet<T> reads _Facetvec[id] and calls a virtual
  // (num_put::put / num_get::get / ctype::do_is / numpunct::do_decimal_point)
  // through its vtable. No facet imports exist, so every facet slot
  // dispatches to s_facet_generic, which identifies the call by args.
  uint64_t fg = synth("?put@?$num_put@_WU?$char_traits@_W@std@@@std@@QEBA?AV?$ostreambuf_iterator@_WU?$char_traits@_W@std@@@2@V32@AEAV?$basic_ios@_WU?$char_traits@_W@std@@@2@_W_J@Z");
  for (auto& v : g_facet_vtbl) v = fg;
  // Facet/_Locimp base vtable (MSVC): [0] dtor, [1] _Incref,
  // [2] _Decref. Device regression dispatch #55 (guest 0x1400357b0
  // call [[_Ptr]+0x10], test rax, then call [[rax]]): that is the
  // locale temp dtor calling _Locimp::_Decref; our generic facet
  // handler fell through to '.' (0x2e), guest dereferenced 0x2e as
  // an object -> fault_addr=0x2e. _Refs is pinned huge, so _Decref
  // must return nullptr (nothing to delete), _Incref returns this.
  // Slots 3..15 get slot-aware entries: same slot means different
  // do_* per facet type (decimal_point vs do_is vs do_put), and the
  // return differs (char vs string-by-value vs iterator), so the
  // handler needs the slot, not just arg shape.
  g_facet_vtbl[0] = d;
  g_facet_vtbl[1] = synth("?_Incref@facet@locale@std@@UEAAXXZ");
  g_facet_vtbl[2] = synth("?_Decref@facet@locale@std@@UEAAPEAV123@XZ");
  g_facet_vtbl[3] = synth("?facet_slot3@std@@YAXXZ");
  g_facet_vtbl[4] = synth("?facet_slot4@std@@YAXXZ");
  g_facet_vtbl[5] = synth("?facet_slot5@std@@YAXXZ");
  g_facet_vtbl[6] = synth("?facet_slot6@std@@YAXXZ");
  g_facet_vtbl[7] = synth("?facet_slot7@std@@YAXXZ");
  g_facet_vtbl[8] = synth("?facet_slot8@std@@YAXXZ");
  g_facet_vtbl[9] = synth("?facet_slot9@std@@YAXXZ");
  g_facet_vtbl[10] = synth("?facet_slot10@std@@YAXXZ");
  g_facet_vtbl[11] = synth("?facet_slot11@std@@YAXXZ");
  g_facet_vtbl[12] = synth("?facet_slot12@std@@YAXXZ");
  g_facet_vtbl[13] = synth("?facet_slot13@std@@YAXXZ");
  g_facet_vtbl[14] = synth("?facet_slot14@std@@YAXXZ");
  g_facet_vtbl[15] = synth("?facet_slot15@std@@YAXXZ");
  for (auto& v : g_locimp_vtbl) v = fg;
  g_locimp_vtbl[0] = d;
  g_locimp_vtbl[1] = g_facet_vtbl[1];
  g_locimp_vtbl[2] = g_facet_vtbl[2];
  // Device dispatch #268: garbage target (x86 code bytes as a qword)
  // after _Lockit dtor in use_facet, rcx=guest wostringstream vtable
  // 0x14451faf8, rdx=adjustor thunk 0x1424a5d34. A facet virtual slot
  // past a 16-entry table reads adjacent host globals as a call
  // target. Size every shim vtable well past the widest MSVC facet
  // (num_put/num_get do_* overloads, ctype do_* family) and give
  // facet objects room for _Refs/_Plocale fields guest code touches,
  // so no slot/field read lands outside our tables.
  for (int i = 0; i < 128; i++) {
    g_facet_objs[i][0] = (uint64_t)(uintptr_t)g_facet_vtbl;
    g_facet_objs[i][1] = 0x7fffffff;  // _Refs: never decref to zero
    g_facet_objs[i][2] = (uint64_t)(uintptr_t)g_locale_obj;
    g_facetvec[i] = (uint64_t)(uintptr_t)g_facet_objs[i];
  }
  g_facet_obj[0] = (uint64_t)(uintptr_t)g_facet_vtbl;
  g_facet_obj[1] = 0x7fffffff;
  g_facet_obj[2] = (uint64_t)(uintptr_t)g_locale_obj;
  // Guest use_facet assembly (dispatch #53, rip 0x140042b38):
  // locale._Ptr at locale+8, then cmp id,[Locimp+0x18] (_Facetcount)
  // and _Facetvec at Locimp+0x10. Old layout (_Ptr+0, vec+8, count
  // +0x10) left [locale+8]=0 -> fault_addr=0x18. Fill every offset a
  // guest reader may use so locale/Locimp are interchangeable:
  // locale+0/+8 = Locimp; Locimp+8/+0x10 = facetvec, +0x18 = count.
  g_locimp[0] = (uint64_t)(uintptr_t)g_locimp_vtbl;  // _Locimp polymorphic: guest calls [[_Ptr]+0x10] (_Decref)
  g_locimp[4] = 0x7fffffff;  // _Refs slack
  g_locimp[5] = 0x7fffffff;  // _Catmask slack
  g_locimp[1] = (uint64_t)(uintptr_t)g_facetvec;
  g_locimp[2] = (uint64_t)(uintptr_t)g_facetvec;  // _Facetvec +0x10
  g_locimp[3] = 64;                               // _Facetcount +0x18
  g_locale_obj[0] = (uint64_t)(uintptr_t)g_locimp;
  g_locale_obj[1] = (uint64_t)(uintptr_t)g_locimp;  // _Ptr +8
  g_locale_obj[2] = (uint64_t)(uintptr_t)g_facetvec;
  g_locale_obj[3] = 64;
}
/* Shared log budget for stream-ctor forensics: first 64 lines, then
 * quiet (dispatch_regs already stops at 256; these did not). */
bool msvcp_log_budget() {
  static unsigned long n = 0;
  return n++ < 64;
}
void dump_obj(const char* kind, uint64_t self, int qwords) {
  /* Bounded: stream ctors repeat thousands of times past dispatch
   * 256 and the dumps drowned the device log (dispatch #5300 run).
   * First 32 dumps keep the layout forensics; then quiet. */
  static unsigned long dumps = 0;
  if (dumps++ >= 32) return;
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
// Reused stack objects (device dispatch #92): the second wistringstream
// istream this overlapped the first object's basic_ios, so [this] held
// stale state bits (small int), not a vbptr. The ctor trusted any
// nonzero +0 and dereferenced vbptr+4 -> fault_addr=0x7, before the
// vbptr_install log. Same for streambuf [0]=stale stack pointer.
// A guest-set vtable/vbptr points into the image (.rdata) or our host
// lib tables; stale stack/heap/small values are not ctor input.
// Validate before preserving; anything else gets full reinit.
bool plausible_table_ptr(GuestCtx& c, uint64_t v) {
  if (!v || (v & 7)) return false;
  if (v >= 0x140000000ULL && v < 0x150000000ULL) return true;  // image
  if (v >= 0x700000000000ULL && v < (1ULL << 48)) return true;  // host lib
  // Our own tables (host-test PIE addresses sit below the Android
  // lib range; device stack stale pointers must not pass by range).
  if (v == (uint64_t)(uintptr_t)g_ios_vtbl ||
      v == (uint64_t)(uintptr_t)g_buf_vtbl ||
      v == (uint64_t)(uintptr_t)g_istream_vbtable ||
      v == (uint64_t)(uintptr_t)g_ostream_vbtable) return true;
  for (auto& e : g_vb_pool) if (v == (uint64_t)(uintptr_t)e) return true;
  if (!c.identity_mem) return v < c.mem_size;  // host-test guest tables
  return false;
}
// Returns vbtable ios offset, or -1 when vbptr is stale/implausible.
int32_t valid_vbptr_off(GuestCtx& c, uint64_t vbptr) {
  if (!plausible_table_ptr(c, vbptr)) return -1;
  int32_t off = 0;
  if (c.identity_mem || vbptr >= c.mem_size)
    std::memcpy(&off, (void*)(uintptr_t)(vbptr + 4), 4);
  else if (!guest_read(c, vbptr + 4, off)) return -1;
  // Device dispatch #760: narrow istream [this] held a guest VTABLE
  // (0x14451fbd0), not a vbtable; [vtbl+4]=1 passed the old range
  // check, ios resolved to this+1, fault. A real vbtable ios offset
  // is a whole subobject displacement: >=8 and 8-aligned.
  if (off < 8 || off > 0x200 || (off & 7)) return -1;
  return off;
}
void zero_guest(GuestCtx& c, uint64_t self, uint64_t bytes) {
  for (uint64_t o = 0; o < bytes; o += 8) wr64g(c, self + o, 0);
}
// basic_ios (sizeof 0x60): +0 vtbl, +0x10 _Mystate, +0x18 _Fmtfl,
// +0x20 _Prec, +0x28 _Wide, +0x40 _Ploc, +0x48 _Mystrbuf,
// +0x50 _Tiestr, +0x58 _Fillch. Preserve guest vtable at +0.
void ios_init_guest(GuestCtx& c, uint64_t self, uint64_t sb) {
  if (!self) return;
  init_tables();
  uint64_t vtbl = rd64g(c, self);
  if (!plausible_table_ptr(c, vtbl)) vtbl = (uint64_t)(uintptr_t)g_ios_vtbl;
  zero_guest(c, self, 0x60);  // reused stack: no stale field survives
  wr64g(c, self, vtbl);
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
  wr64g(c, self + 0x58, (uint16_t)' ');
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
  uint64_t vtbl = rd64g(c, self);
  if (!plausible_table_ptr(c, vtbl)) vtbl = (uint64_t)(uintptr_t)g_buf_vtbl;
  zero_guest(c, self, 0x68);
  wr64g(c, self, vtbl);
  wr64g(c, self + 0x08, 0); wr64g(c, self + 0x10, 0);
  wr64g(c, self + 0x18, self + 0x08); wr64g(c, self + 0x20, self + 0x10);
  wr64g(c, self + 0x28, 0); wr64g(c, self + 0x30, 0);
  wr64g(c, self + 0x38, self + 0x28); wr64g(c, self + 0x40, self + 0x30);
  wr32g(c, self + 0x48, 0); wr32g(c, self + 0x4c, 0);
  wr64g(c, self + 0x50, self + 0x48); wr64g(c, self + 0x58, self + 0x4c);
  wr64g(c, self + 0x60, (uint64_t)(uintptr_t)g_locale_obj);
}
// Guest inline streambuf code (stringbuf _Init/str, sentry, operator<<)
// reads/writes _Gfirst/_Gnext/_Gcount/_Pfirst/_Pnext/_Pcount directly,
// bypassing imports. Guest memory is truth: adopt it before shim ops,
// write it back after mutations, or inline reads see stale nulls.
void buf_sync_to_guest(GuestCtx& c, uint64_t self) {
  if (!self) return;
  Buf& b = buf(self);
  wr64g(c, self + 0x08, b.eback); wr64g(c, self + 0x10, b.pbase);
  wr64g(c, self + 0x18, self + 0x08); wr64g(c, self + 0x20, self + 0x10);
  wr64g(c, self + 0x28, b.gptr); wr64g(c, self + 0x30, b.pptr);
  wr64g(c, self + 0x38, self + 0x28); wr64g(c, self + 0x40, self + 0x30);
  int64_t gc = b.egptr > b.gptr ? (int64_t)((b.egptr - b.gptr) / b.elem) : 0;
  int64_t pc = b.epptr > b.pptr ? (int64_t)((b.epptr - b.pptr) / b.elem) : 0;
  wr32g(c, self + 0x48, (uint32_t)gc); wr32g(c, self + 0x4c, (uint32_t)pc);
  wr64g(c, self + 0x50, self + 0x48); wr64g(c, self + 0x58, self + 0x4c);
  if (!rd64g(c, self + 0x60)) wr64g(c, self + 0x60, (uint64_t)(uintptr_t)g_locale_obj);
}
void buf_sync_from_guest(GuestCtx& c, uint64_t self) {
  if (!self) return;
  if (rd64g(c, self + 0x38) != self + 0x28 ||
      rd64g(c, self + 0x40) != self + 0x30) return;  // not initialized
  Buf& b = buf(self);
  b.eback = rd64g(c, self + 0x08); b.pbase = rd64g(c, self + 0x10);
  b.gptr = rd64g(c, self + 0x28); b.pptr = rd64g(c, self + 0x30);
  uint32_t gc = 0, pc = 0;
  guest_read(c, self + 0x48, gc); guest_read(c, self + 0x4c, pc);
  b.egptr = b.gptr ? b.gptr + (uint64_t)gc * b.elem : 0;
  b.epptr = b.pptr ? b.pptr + (uint64_t)pc * b.elem : 0;
}
// Grow put area (wostringstream with no setp yet / full): allocate a
// fresh guest buffer, copy pending output, setp it. Guest str() syncs
// from pbase..pptr, which buf_sync_to_guest keeps current.
bool buf_grow_put(GuestCtx& c, uint64_t self, uint64_t need_elems) {
  Buf& b = buf(self);
  uint64_t used = b.pptr > b.pbase ? (b.pptr - b.pbase) / b.elem : 0;
  uint64_t cap = used + need_elems + 64;
  uint64_t at = alloc_guest(c, cap * b.elem);
  if (!at) return false;
  if (used && guest_range(c, b.pbase, (size_t)used * b.elem))
    std::memcpy(guest_ptr(c, at), guest_ptr(c, b.pbase), (size_t)used * b.elem);
  b.pbase = at; b.pptr = at + used * b.elem; b.epptr = at + cap * b.elem;
  buf_sync_to_guest(c, self);
  return true;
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
  if (vbptr && valid_vbptr_off(c, vbptr) < 0) {
    // Stale reused-stack qword, not a guest vbptr: clear the stream
    // header (vbptr + _Chcount/_Tiestr slot) and fall through to the
    // fallback install below instead of dereferencing it.
    if (msvcp_log_budget()) std::fprintf(stderr,
        "checkpoint msvcp_stale_vbptr_clear %s this=0x%llx stale=0x%llx sb=0x%llx\n",
        istream ? "istream" : "ostream", (unsigned long long)self,
        (unsigned long long)vbptr, (unsigned long long)sb);
    wr64g(c, self, 0); wr64g(c, self + 8, 0);
    vbptr = 0;
  }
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
    int slot = g_vb_pool_next < 8192 ? g_vb_pool_next++ : 8191;
    g_vb_pool[slot][0] = 0;
    g_vb_pool[slot][1] = (int32_t)(g_last_ios_ctor - self);
    wr64g(c, self, (uint64_t)(uintptr_t)g_vb_pool[slot]);
    if (msvcp_log_budget()) std::fprintf(stderr,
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
    if (msvcp_log_budget()) std::fprintf(stderr,
        "checkpoint msvcp_vbptr_install %s this=0x%llx ios=0x%llx off=%d sb=0x%llx most=%d%s\n",
        istream ? "istream" : "ostream", (unsigned long long)self,
        (unsigned long long)ios_at, istream ? 16 : 8,
        (unsigned long long)sb, (int)most_derived,
        ios_at == sb ? " OVERLAP_SB" : "");
    vbptr = rd64g(c, self);
  }
  if (!vbptr) return 0;
  int32_t off = valid_vbptr_off(c, vbptr);
  if (off < 0) return 0;
  return self + (uint64_t)off;
}
// --- streambuf core (elem = 1 or 2 bytes) ---
int64_t sgetc_impl(GuestCtx& c, uint64_t self, int elem) {
  buf(self).elem = elem;
  buf_sync_from_guest(c, self);
  Buf& b = buf(self);
  if (b.gptr && b.gptr < b.egptr) {
    if (elem == 1) { uint8_t v = 0; return guest_read(c, b.gptr, v) ? v : -1; }
    uint16_t v = 0; return guest_read(c, b.gptr, v) ? v : -1;
  }
  return -1;  // underflow() of base streambuf: EOF
}
int64_t sbumpc_impl(GuestCtx& c, uint64_t self, int elem) {
  int64_t v = sgetc_impl(c, self, elem);
  if (v >= 0) { buf(self).gptr += elem; buf_sync_to_guest(c, self); }
  return v;
}
template <int E> void s_buf_ctor(GuestCtx& c) { Buf& b = buf(c.gpr[RCX]); b.eback=b.gptr=b.egptr=b.pbase=b.pptr=b.epptr=0; b.elem=E; buf_init_guest(c, c.gpr[RCX]); if (c.identity_mem) dump_obj("streambuf", c.gpr[RCX], 20); c.gpr[RAX] = c.gpr[RCX]; }
void s_buf_dtor(GuestCtx& c) {
  buf_sync_to_guest(c, c.gpr[RCX]);  // guest stringbuf dtor reads fields after
  std::lock_guard<std::mutex> g(g_m);
  auto it = g_bufs.find(c.gpr[RCX]);
  if (it != g_bufs.end()) { delete it->second; g_bufs.erase(it); }
  c.gpr[RAX] = c.gpr[RCX];
}
template <int E> void s_setg(GuestCtx& c) {
  Buf& b = buf(c.gpr[RCX]); b.elem = E;
  b.eback = c.gpr[RDX]; b.gptr = c.gpr[8]; b.egptr = c.gpr[9];
  buf_sync_to_guest(c, c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
template <int E> void s_setp(GuestCtx& c) {  // (first,last)
  Buf& b = buf(c.gpr[RCX]); b.elem = E;
  b.pbase = b.pptr = c.gpr[RDX]; b.epptr = c.gpr[8];
  buf_sync_to_guest(c, c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
template <int E> void s_setp3(GuestCtx& c) {  // (first,next,last)
  Buf& b = buf(c.gpr[RCX]); b.elem = E;
  b.pbase = c.gpr[RDX]; b.pptr = c.gpr[8]; b.epptr = c.gpr[9];
  buf_sync_to_guest(c, c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
void s_eback(GuestCtx& c) { buf_sync_from_guest(c, c.gpr[RCX]); c.gpr[RAX] = buf(c.gpr[RCX]).eback; }
void s_gptr(GuestCtx& c) { buf_sync_from_guest(c, c.gpr[RCX]); c.gpr[RAX] = buf(c.gpr[RCX]).gptr; }
void s_egptr(GuestCtx& c) { buf_sync_from_guest(c, c.gpr[RCX]); c.gpr[RAX] = buf(c.gpr[RCX]).egptr; }
void s_pptr(GuestCtx& c) { buf_sync_from_guest(c, c.gpr[RCX]); c.gpr[RAX] = buf(c.gpr[RCX]).pptr; }
void s_epptr(GuestCtx& c) { buf_sync_from_guest(c, c.gpr[RCX]); c.gpr[RAX] = buf(c.gpr[RCX]).epptr; }
template <int E> void s_gbump_t(GuestCtx& c) {
  buf(c.gpr[RCX]).elem = E; buf_sync_from_guest(c, c.gpr[RCX]);
  Buf& b = buf(c.gpr[RCX]);
  if (b.gptr) b.gptr += (uint64_t)(int64_t)(int32_t)c.gpr[RDX] * E;
  buf_sync_to_guest(c, c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
template <int E> void s_pninc(GuestCtx& c) {  // _Pninc: return pptr++
  buf(c.gpr[RCX]).elem = E; buf_sync_from_guest(c, c.gpr[RCX]);
  Buf& b = buf(c.gpr[RCX]);
  if (!b.pptr || b.pptr >= b.epptr) buf_grow_put(c, c.gpr[RCX], 1);
  c.gpr[RAX] = b.pptr;
  if (b.pptr) b.pptr += E;
  buf_sync_to_guest(c, c.gpr[RCX]);
}
template <int E> void s_sgetc(GuestCtx& c) {
  c.gpr[RAX] = (uint64_t)sgetc_impl(c, c.gpr[RCX], E);
}
template <int E> void s_snextc(GuestCtx& c) {
  if (sbumpc_impl(c, c.gpr[RCX], E) < 0) { c.gpr[RAX] = (uint64_t)-1; return; }
  c.gpr[RAX] = (uint64_t)sgetc_impl(c, c.gpr[RCX], E);
}
template <int E> void s_sputc(GuestCtx& c) {
  buf(c.gpr[RCX]).elem = E; buf_sync_from_guest(c, c.gpr[RCX]);
  Buf& b = buf(c.gpr[RCX]);
  if (!b.pptr || b.pptr >= b.epptr) buf_grow_put(c, c.gpr[RCX], 1);
  if (b.pptr && b.pptr < b.epptr) {
    bool ok = E == 1 ? guest_write(c, b.pptr, (uint8_t)c.gpr[RDX])
                     : guest_write(c, b.pptr, (uint16_t)c.gpr[RDX]);
    if (ok) { b.pptr += E; buf_sync_to_guest(c, c.gpr[RCX]); c.gpr[RAX] = c.gpr[RDX]; return; }
  }
  c.gpr[RAX] = (uint64_t)-1;  // overflow() base: EOF
}
template <int E> void s_xsgetn(GuestCtx& c) {  // (dst,count) -> copied
  buf(c.gpr[RCX]).elem = E; buf_sync_from_guest(c, c.gpr[RCX]);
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
  buf_sync_to_guest(c, c.gpr[RCX]);
  c.gpr[RAX] = (uint64_t)n;
}
template <int E> void s_xsputn(GuestCtx& c) {  // (src,count) -> copied
  buf(c.gpr[RCX]).elem = E; buf_sync_from_guest(c, c.gpr[RCX]);
  Buf& b = buf(c.gpr[RCX]);
  int64_t want = (int64_t)c.gpr[8];
  if (want > 0 && (!b.pptr || b.epptr - b.pptr < (uint64_t)want * E))
    buf_grow_put(c, c.gpr[RCX], (uint64_t)want);
  int64_t avail = b.pptr && b.epptr > b.pptr ? (int64_t)((b.epptr - b.pptr) / E) : 0;
  int64_t n = want < avail ? want : avail;
  if (n < 0) n = 0;
  if (n && guest_range(c, c.gpr[RDX], (size_t)n * E) &&
      guest_range(c, b.pptr, (size_t)n * E)) {
    std::memcpy(guest_ptr(c, b.pptr), guest_ptr(c, c.gpr[RDX]), (size_t)n * E);
    b.pptr += (uint64_t)n * E;
  } else n = 0;
  buf_sync_to_guest(c, c.gpr[RCX]);
  c.gpr[RAX] = (uint64_t)n;
}
void s_eof(GuestCtx& c) { c.gpr[RAX] = (uint64_t)-1; }  // overflow/underflow/uflow/pbackfail base
void s_sync(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_showmanyc(GuestCtx& c) {
  buf_sync_from_guest(c, c.gpr[RCX]);
  Buf& b = buf(c.gpr[RCX]);
  c.gpr[RAX] = b.gptr && b.egptr > b.gptr ? (b.egptr - b.gptr) / b.elem : 0;
}
void s_setbuf(GuestCtx& c) { c.gpr[RAX] = c.gpr[RCX]; }  // returns this
void s_imbue(GuestCtx& c) {  // (locale&): _Ptr at locale+8 (fallback +0)
  init_tables();
  uint64_t ptr = c.gpr[RDX] ? rd64g(c, c.gpr[RDX] + 8) : 0;
  if (!ptr && c.gpr[RDX]) ptr = rd64g(c, c.gpr[RDX]);
  // Store the locale object (dual-layout g_locale_obj fallback): guest
  // readers use either [obj+8]=Locimp or obj itself as Locimp.
  uint64_t loc = ptr ? c.gpr[RDX] : (uint64_t)(uintptr_t)g_locale_obj;
  wr64g(c, c.gpr[RCX] + 0x60, loc);
  c.gpr[RAX] = 0;
}
void s_buf_lock(GuestCtx& c) { buf(c.gpr[RCX]).lock.lock(); c.gpr[RAX] = 0; }
void s_buf_unlock(GuestCtx& c) { buf(c.gpr[RCX]).lock.unlock(); c.gpr[RAX] = 0; }
// --- ios_base / basic_ios ---
// Guest inline ios code reads _Mystate/_Fmtfl/_Prec/_Wide/_Mystrbuf/
// _Tiestr at ios_at offsets directly; host Ios must mirror guest fields
// both ways (assembly after istream ctor: unsetf(1), precision(6) on
// ios_at=stream+[vbptr+4], then operator bool / get / dtors).
uint64_t ios_at_of(GuestCtx& c, uint64_t self) {
  if (!self) return 0;
  uint64_t vbptr = rd64g(c, self);
  if (vbptr && vbptr != (uint64_t)(uintptr_t)g_ios_vtbl) {
    int32_t off = valid_vbptr_off(c, vbptr);
    if (off > 0 && off <= 0x100 && rd64g(c, self + off + 0x40))
      return self + (uint64_t)off;
  }
  return self;
}
bool ios_guest_init(GuestCtx& c, uint64_t ios_at) {
  return ios_at && (rd64g(c, ios_at + 0x40) || rd64g(c, ios_at + 0x48));
}
int32_t ios_state(GuestCtx& c, uint64_t self) {
  uint64_t at = ios_at_of(c, self);
  if (ios_guest_init(c, at)) {
    uint32_t st = 0; guest_read(c, at + 0x10, st);
    ios(at).state = (int32_t)st;
    return (int32_t)st;
  }
  return ios(self).state;
}
void ios_write_state(GuestCtx& c, uint64_t self, int32_t st) {
  uint64_t at = ios_at_of(c, self);
  ios(at).state = st; ios(self).state = st;
  if (at) wr32g(c, at + 0x10, (uint32_t)st);
}
uint64_t ios_rdbuf_of(GuestCtx& c, uint64_t self) {
  uint64_t at = ios_at_of(c, self);
  uint64_t sb = at ? rd64g(c, at + 0x48) : 0;
  if (!sb) sb = ios(at).rdbuf;
  if (!sb) sb = ios(self).rdbuf;
  return sb;
}
void s_ios_ctor(GuestCtx& c) { g_last_ios_ctor = c.gpr[RCX]; ios_init_guest(c, c.gpr[RCX], 0); if (c.identity_mem) dump_obj("basic_ios", c.gpr[RCX], 12); c.gpr[RAX] = c.gpr[RCX]; }
void s_ios_dtor(GuestCtx& c) {
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  std::lock_guard<std::mutex> g(g_m);
  g_ios.erase(c.gpr[RCX]); g_ios.erase(at);
  if (g_last_ios_ctor == c.gpr[RCX] || g_last_ios_ctor == at)
    g_last_ios_ctor = 0;
  c.gpr[RAX] = c.gpr[RCX];
}
template <bool ISTREAM>
void s_stream_ctor(GuestCtx& c) {  // (streambuf*, bool _MostDerived)
  uint64_t self = c.gpr[RCX], sb = c.gpr[RDX];
  uint64_t vb_before = rd64g(c, self);
  uint64_t ios_at = stream_ios_guest(c, self, c.gpr[8] != 0, ISTREAM, sb);
  if (msvcp_log_budget()) std::fprintf(stderr,
      "checkpoint msvcp_stream_ctor %s this=0x%llx sb=0x%llx most=%llu vbptr_before=0x%llx vbptr_after=0x%llx ios=0x%llx last_ios=0x%llx\n",
      ISTREAM ? "istream" : "ostream", (unsigned long long)self,
      (unsigned long long)sb, (unsigned long long)c.gpr[8],
      (unsigned long long)vb_before, (unsigned long long)rd64g(c, self),
      (unsigned long long)ios_at, (unsigned long long)g_last_ios_ctor);
  if (ios_at) {
    ios_init_guest(c, ios_at, sb);
    wr64g(c, ios_at + 0x48, sb);  // _Mystrbuf explicit (dump was pre-ctor)
    if (msvcp_log_budget()) std::fprintf(stderr,
        "checkpoint msvcp_mystrbuf ios=0x%llx sb=0x%llx readback=0x%llx\n",
        (unsigned long long)ios_at, (unsigned long long)sb,
        (unsigned long long)rd64g(c, ios_at + 0x48));
    if (c.identity_mem) dump_obj("basic_ios_after_stream_ctor", ios_at, 12);
  }
  if (ios_at && ios_at == g_last_ios_ctor) g_last_ios_ctor = 0;  // consumed
  Ios& i = ios(self); i = Ios(); i.rdbuf = sb;  // host alias by stream this
  if (ios_at) { Ios& j = ios(ios_at); j = Ios(); j.rdbuf = sb; }
  if (ISTREAM) wr64g(c, self + 8, 0);           // _Chcount
  c.gpr[RAX] = self;
}
void s_fail(GuestCtx& c) { c.gpr[RAX] = (ios_state(c, c.gpr[RCX]) & 6) ? 1 : 0; }
void s_good(GuestCtx& c) { c.gpr[RAX] = ios_state(c, c.gpr[RCX]) == 0 ? 1 : 0; }
void s_bool(GuestCtx& c) { c.gpr[RAX] = (ios_state(c, c.gpr[RCX]) & 6) ? 0 : 1; }
void s_precision(GuestCtx& c) {
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  int64_t old = ios(at).precision;
  if (ios_guest_init(c, at)) guest_read(c, at + 0x20, old);
  c.gpr[RAX] = (uint64_t)old;
  ios(at).precision = ios(c.gpr[RCX]).precision = (int64_t)c.gpr[RDX];
  if (at) wr64g(c, at + 0x20, c.gpr[RDX]);
}
void s_width_get(GuestCtx& c) {
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  int64_t w = ios(at).width;
  if (ios_guest_init(c, at)) guest_read(c, at + 0x28, w);
  c.gpr[RAX] = (uint64_t)w;
}
void s_width_set(GuestCtx& c) {
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  int64_t old = ios(at).width;
  if (ios_guest_init(c, at)) guest_read(c, at + 0x28, old);
  c.gpr[RAX] = (uint64_t)old;
  ios(at).width = ios(c.gpr[RCX]).width = (int64_t)c.gpr[RDX];
  if (at) wr64g(c, at + 0x28, c.gpr[RDX]);
}
int32_t ios_flags(GuestCtx& c, uint64_t self) {
  uint64_t at = ios_at_of(c, self);
  if (ios_guest_init(c, at)) {
    uint32_t f = 0; guest_read(c, at + 0x18, f);
    ios(at).flags = (int32_t)f; return (int32_t)f;
  }
  return ios(self).flags;
}
void s_flags(GuestCtx& c) { c.gpr[RAX] = (uint32_t)ios_flags(c, c.gpr[RCX]); }
void s_unsetf(GuestCtx& c) {
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  int32_t old = ios_flags(c, c.gpr[RCX]);
  c.gpr[RAX] = (uint32_t)old;
  int32_t nw = old & ~(int32_t)c.gpr[RDX];
  ios(at).flags = ios(c.gpr[RCX]).flags = nw;
  if (at) wr32g(c, at + 0x18, (uint32_t)nw);
}
void s_setstate(GuestCtx& c) {  // (bits, reraise)
  ios_write_state(c, c.gpr[RCX],
                  ios_state(c, c.gpr[RCX]) | (int32_t)c.gpr[RDX]);
  c.gpr[RAX] = 0;
}
void s_rdbuf(GuestCtx& c) { c.gpr[RAX] = ios_rdbuf_of(c, c.gpr[RCX]); }
void s_tie(GuestCtx& c) {
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  uint64_t t = at ? rd64g(c, at + 0x50) : 0;
  c.gpr[RAX] = t ? t : ios(at).tie;
}
void s_getloc(GuestCtx& c) {  // locale by value, MSVC member ABI: rcx=this, rdx=hidden retptr
  init_tables();
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  uint64_t ploc = at ? rd64g(c, at + 0x40) : 0;
  // Resolve Locimp from locale object (_Ptr at +8, fallback +0);
  // ios _Ploc may itself be the dual-layout g_locale_obj.
  uint64_t locimp = ploc ? rd64g(c, ploc + 8) : 0;
  if (!locimp && ploc) locimp = rd64g(c, ploc);
  if (!locimp) locimp = (uint64_t)(uintptr_t)g_locimp;
  // use_facet reads [locale+8] as Locimp (dispatch #53 fault 0x18
  // when only +0 was written); write both offsets.
  uint64_t ret = c.gpr[RDX];
  for (int i = 0; i < 8; i++) guest_write(c, ret + i * 8, (uint64_t)0);
  guest_write(c, ret, locimp);
  guest_write(c, ret + 8, locimp);  // guest reads [ret+8] as _Ptr
  guest_write(c, ret + 16, (uint64_t)(uintptr_t)g_facetvec);
  guest_write(c, ret + 24, (uint64_t)64);
  c.gpr[RAX] = ret;
}
void s_ipfx(GuestCtx& c) {  // sentry _Ipfx(bool): flush tie, true if good
  uint64_t at = ios_at_of(c, c.gpr[RCX]);
  uint64_t tie = at ? rd64g(c, at + 0x50) : 0;
  if (tie) { uint64_t sb = ios_rdbuf_of(c, tie); if (sb) buf_sync_to_guest(c, sb); }
  c.gpr[RAX] = ios_state(c, c.gpr[RCX]) == 0 ? 1 : 0;
}
void s_osfx(GuestCtx& c) {
  uint64_t sb = ios_rdbuf_of(c, c.gpr[RCX]);
  if (sb) buf_sync_to_guest(c, sb);
  c.gpr[RAX] = 0;
}
void s_flush(GuestCtx& c) {
  uint64_t sb = ios_rdbuf_of(c, c.gpr[RCX]);
  if (sb) buf_sync_to_guest(c, sb);
  c.gpr[RAX] = c.gpr[RCX];
}
template <int E> void s_istream_get(GuestCtx& c) {
  uint64_t sb = ios_rdbuf_of(c, c.gpr[RCX]);
  int64_t v = sb ? sbumpc_impl(c, sb, E) : -1;
  if (v < 0) ios_write_state(c, c.gpr[RCX], ios_state(c, c.gpr[RCX]) | 3);
  else wr64g(c, c.gpr[RCX] + 8, rd64g(c, c.gpr[RCX] + 8) + 1);  // _Chcount
  c.gpr[RAX] = (uint64_t)v;
}
template <int E> void s_extract_real(GuestCtx& c) {  // operator>>(float/double&)
  uint64_t sb = ios_rdbuf_of(c, c.gpr[RCX]);
  std::string text;
  if (sb) {
    buf(sb).elem = E; buf_sync_from_guest(c, sb);
    Buf& b = buf(sb);
    while (b.gptr && b.gptr < b.egptr) {
      int64_t ch = -1;
      if (E == 1) { uint8_t v=0; if (guest_read(c, b.gptr, v)) ch = v; }
      else { uint16_t v=0; if (guest_read(c, b.gptr, v)) ch = v; }
      if (ch < 0) break;
      if (text.empty() && ch < 128 && std::isspace((int)ch)) { b.gptr += E; continue; }
      if (!(std::isdigit((int)ch) || ch == '.' || ch == '-' || ch == '+' ||
            ch == 'e' || ch == 'E')) break;
      text.push_back((char)ch); b.gptr += E;
    }
  }
  if (sb) buf_sync_to_guest(c, sb);
  if (text.empty()) { ios_write_state(c, c.gpr[RCX], ios_state(c, c.gpr[RCX]) | 2); }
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
  // Reused stack _Lockit: a stale held count for this address would
  // leave the recursive mutex locked after one dtor -> next ctor
  // deadlocks. Same this cannot nest, so reset to exactly one hold.
  bool already = false;
  { std::lock_guard<std::mutex> g(g_m);
    already = g_lockit_held[c.gpr[RCX]] > 0;
    g_lockit_held[c.gpr[RCX]] = 1; }
  if (!already) g_lockit_mutex.lock();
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
void s_locale_bid(GuestCtx& c) {  // locale::id::operator size_t
  // Stable id per id-object address (ctype<char>/<wchar> data symbols
  // are distinct objects); guest use_facet indexes _Facetvec[id] and
  // compares id < _Facetcount (64), so ids stay in [1,63], never 0
  // from a stale/garbage first qword at a host-side id object.
  static std::mutex m;
  static std::unordered_map<uint64_t, uint64_t> ids;
  static uint64_t next = 1;
  init_tables();
  std::lock_guard<std::mutex> g(m);
  auto it = ids.find(c.gpr[RCX]);
  uint64_t id;
  if (it != ids.end()) id = it->second;
  else {
    uint64_t stored = rd64g(c, c.gpr[RCX]);
    id = (stored >= 1 && stored < 64) ? stored : next;
    if (id >= next) next = id + 1;
    if (next > 63) next = 63;
    ids[c.gpr[RCX]] = id;
    wr64g(c, c.gpr[RCX], id);
  }
  c.gpr[RAX] = id;
}
void s_getgloballocale(GuestCtx& c) {
  init_tables();
  c.gpr[RAX] = (uint64_t)(uintptr_t)g_locimp;  // vec+0x10 count+0x18
}
template <int E> void s_getcat(GuestCtx& c) {  // ctype::_Getcat(facet**, locale*)
  init_tables();
  // Prefer the facet already in the passed locale's _Facetvec (locale
  // _Ptr at +8); fall back to the shared generic facet object.
  uint64_t facet = (uint64_t)(uintptr_t)g_facet_obj;
  uint64_t locimp = c.gpr[RDX] ? rd64g(c, c.gpr[RDX] + 8) : 0;
  if (!locimp && c.gpr[RDX]) locimp = rd64g(c, c.gpr[RDX]);
  if (locimp) {
    uint64_t vec = rd64g(c, locimp + 0x10);
    uint64_t count = rd64g(c, locimp + 0x18);
    if (vec && count > 1) {
      uint64_t f = rd64g(c, vec + 8);  // slot 1: a live generic facet
      if (f) facet = f;
    }
  }
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX], facet);
  c.gpr[RAX] = 0x10;  // _M_ctype category bit (MSVC _CATMASK)
}
// Generic facet virtual: num_put::put / num_get::get / ctype::do_* /
// numpunct::do_decimal_point share one vtable (no facet imports; guest
// reaches here only via _Facetvec[id]->vtable[slot] synthetic dispatch).
// Identify by args: num_put rdx=iter(sb) r8=ios r9=fill stack=value;
// num_get rdx=iter(sb) r8=iter-end(sb) r9=ios stack=state& stack2=value&.
bool sb_shaped(GuestCtx& c, uint64_t sb) {
  if (!sb) return false;
  { std::lock_guard<std::mutex> g(g_m); if (g_bufs.count(sb)) return true; }
  return rd64g(c, sb + 0x38) == sb + 0x28 && rd64g(c, sb + 0x40) == sb + 0x30;
}
bool ios_shaped(GuestCtx& c, uint64_t at) {
  return at && (rd64g(c, at + 0x40) || rd64g(c, at + 0x48));
}
void facet_write_text(GuestCtx& c, uint64_t sb, const std::string& text,
                      uint64_t ios_at, uint64_t fill) {
  Buf& b = buf(sb);
  int elem = b.elem;
  int64_t width = 0;
  if (ios_at) guest_read(c, ios_at + 0x28, width);
  std::string out = text;
  if (width > (int64_t)out.size()) {
    int32_t flags = ios_at ? ios_flags(c, ios_at) : 0;
    char fc = fill && fill < 128 ? (char)fill : ' ';
    std::string pad((size_t)(width - (int64_t)out.size()), fc);
    out = (flags & 0x40) ? out + pad : pad + out;  // left adjust 0x40
    if (ios_at) wr64g(c, ios_at + 0x28, 0);
  }
  buf_sync_from_guest(c, sb);
  if (!b.pptr || b.epptr - b.pptr < out.size() * (size_t)elem)
    buf_grow_put(c, sb, out.size());
  for (char ch : out) {
    if (!b.pptr || b.pptr >= b.epptr) break;
    if (elem == 1) guest_write(c, b.pptr, (uint8_t)ch);
    else guest_write(c, b.pptr, (uint16_t)ch);
    b.pptr += elem;
  }
  buf_sync_to_guest(c, sb);
}
void s_facet_incref(GuestCtx& c) { c.gpr[RAX] = c.gpr[RCX]; }
void s_facet_decref(GuestCtx& c) { c.gpr[RAX] = 0; }  // _Refs pinned: never delete
void s_facet_generic_slot(GuestCtx& c, int slot) {
  uint64_t rdx = c.gpr[RDX], r8 = c.gpr[8], r9 = c.gpr[9];
  uint64_t stack1 = rd64g(c, c.gpr[RSP] + 0x28);
  uint64_t stack2 = rd64g(c, c.gpr[RSP] + 0x30);
  uint64_t stack3 = rd64g(c, c.gpr[RSP] + 0x38);
  // MSVC x64 member UDT-return ABI (same as getloc, device-proven
  // rcx=ios rdx=retptr): rcx=facet this, rdx=hidden retptr,
  // r8=iterator(streambuf), r9=ios (put) / iterator-end (get), stack
  // fill+value (put) / ios+state&+value& (get).
  if (sb_shaped(c, r8) && ios_shaped(c, r9)) {  // num_put::put
    int32_t flags = ios_flags(c, r9);
    char tmp[64];
    if (flags & 0x1000)
      std::snprintf(tmp, sizeof tmp, "%f", [&]{ double d; std::memcpy(&d,&stack2,8); return d; }());
    else if (flags & 0x0800) std::snprintf(tmp, sizeof tmp, "%llx", (unsigned long long)stack2);
    else if (flags & 0x0400) std::snprintf(tmp, sizeof tmp, "%llo", (unsigned long long)stack2);
    else std::snprintf(tmp, sizeof tmp, "%lld", (long long)stack2);
    facet_write_text(c, r8, tmp, r9, stack1);
    if (rdx) { wr64g(c, rdx, r8); wr64g(c, rdx + 8, 0); }
    c.gpr[RAX] = rdx;
    return;
  }
  if (sb_shaped(c, r8) && ios_shaped(c, stack1)) {  // num_get::get
    Buf& b = buf(r8);
    buf_sync_from_guest(c, r8);
    std::string text;
    while (b.gptr && b.gptr < b.egptr) {
      int64_t ch = -1;
      if (b.elem == 1) { uint8_t v=0; if (guest_read(c, b.gptr, v)) ch = v; }
      else { uint16_t v=0; if (guest_read(c, b.gptr, v)) ch = v; }
      if (ch < 0) break;
      if (text.empty() && ch < 128 && std::isspace((int)ch)) { b.gptr += b.elem; continue; }
      if (!(std::isdigit((int)ch) || ch == '.' || ch == '-' || ch == '+' ||
            ch == 'e' || ch == 'E')) break;
      text.push_back((char)ch); b.gptr += b.elem;
    }
    buf_sync_to_guest(c, r8);
    if (text.empty()) { if (stack2) guest_write(c, stack2, (uint32_t)2); }
    else if (stack3) guest_write(c, stack3, (int64_t)std::strtoll(text.c_str(), nullptr, 10));
    if (rdx) { wr64g(c, rdx, r8); wr64g(c, rdx + 8, 0); }
    c.gpr[RAX] = rdx;
    return;
  }
  if (sb_shaped(c, rdx) && ios_shaped(c, r8)) {  // num_put::put (legacy shape)
    int32_t flags = ios_flags(c, r8);
    char tmp[64];
    if (flags & 0x1000)  // floatfield fixed-ish: value bits are double
      std::snprintf(tmp, sizeof tmp, "%f", [&]{ double d; std::memcpy(&d,&stack1,8); return d; }());
    else if (flags & 0x0800) std::snprintf(tmp, sizeof tmp, "%llx", (unsigned long long)stack1);
    else if (flags & 0x0400) std::snprintf(tmp, sizeof tmp, "%llo", (unsigned long long)stack1);
    else std::snprintf(tmp, sizeof tmp, "%lld", (long long)stack1);
    facet_write_text(c, rdx, tmp, r8, r9);
    c.gpr[RAX] = rdx;  // return iterator
    return;
  }
  if (sb_shaped(c, rdx) && ios_shaped(c, r9)) {  // num_get::get
    Buf& b = buf(rdx);
    buf_sync_from_guest(c, rdx);
    std::string text;
    while (b.gptr && b.gptr < b.egptr) {
      int64_t ch = -1;
      if (b.elem == 1) { uint8_t v=0; if (guest_read(c, b.gptr, v)) ch = v; }
      else { uint16_t v=0; if (guest_read(c, b.gptr, v)) ch = v; }
      if (ch < 0) break;
      if (text.empty() && ch < 128 && std::isspace((int)ch)) { b.gptr += b.elem; continue; }
      if (!(std::isdigit((int)ch) || ch == '.' || ch == '-' || ch == '+' ||
            ch == 'e' || ch == 'E')) break;
      text.push_back((char)ch); b.gptr += b.elem;
    }
    buf_sync_to_guest(c, rdx);
    if (text.empty()) { if (stack1) guest_write(c, stack1, (uint32_t)2); }
    else if (stack2) guest_write(c, stack2, (int64_t)std::strtoll(text.c_str(), nullptr, 10));
    c.gpr[RAX] = rdx;
    return;
  }
  // ctype range forms sharing slots with numpunct string returns:
  // slot4 do_is(first,last,vec), slot5/6 do_scan_is/not(first,last).
  // Pointer-pair shape (r8>rdx, bounded) wins over grouping/truename.
  auto ptr_pair = [&] {
    return rdx > 0x10000 && r8 > rdx && r8 - rdx <= 0x100000 &&
           !(rdx >= 0x140000000ULL && rdx < 0x150000000ULL);
  };
  if (slot == 4 && ptr_pair() && r9 > 0x10000) {
    for (uint64_t at = rdx, i = 0; at < r8; at += 2, i++) {
      uint16_t ch = 0; guest_read(c, at, ch);
      uint32_t got = 0;
      if (ch < 128) {
        if (std::isspace(ch)) got |= 0x01;
        if (std::isprint(ch)) got |= 0x02;
        if (std::iscntrl(ch)) got |= 0x04;
        if (std::isupper(ch)) got |= 0x08;
        if (std::islower(ch)) got |= 0x10;
        if (std::isalpha(ch)) got |= 0x18;
        if (std::isdigit(ch)) got |= 0x20;
        if (std::ispunct(ch)) got |= 0x40;
        if (std::isxdigit(ch)) got |= 0x80;
      }
      guest_write(c, r9 + i, (uint8_t)got);
    }
    c.gpr[RAX] = r9 + (r8 - rdx) / 2;
    return;
  }
  if ((slot == 5 || slot == 6) && ptr_pair()) {
    c.gpr[RAX] = r8;  // scan found nothing before last (safe end)
    return;
  }
  if ((slot == 0 || slot == 3) && rdx <= 0x1ff && r8 < 0x10000) {  // ctype::do_is(mask, ch)
    uint32_t mask = (uint32_t)rdx; int ch = (int)r8; uint32_t got = 0;
    if (ch < 128) {
      if (std::isspace(ch)) got |= 0x01;
      if (std::isprint(ch)) got |= 0x02;
      if (std::iscntrl(ch)) got |= 0x04;
      if (std::isupper(ch)) got |= 0x08;
      if (std::islower(ch)) got |= 0x10;
      if (std::isalpha(ch)) got |= 0x18;
      if (std::isdigit(ch)) got |= 0x20;
      if (std::ispunct(ch)) got |= 0x40;
      if (std::isxdigit(ch)) got |= 0x80;
    }
    c.gpr[RAX] = (got & mask) ? 1 : 0;
    return;
  }
  // Return audit by slot (same slot, different facet types):
  //  3: numpunct do_decimal_point -> char '.' (rdx is stale, ignore)
  //  4: numpunct do_thousands_sep -> char ','
  //  5: numpunct do_grouping -> std::string by value (rdx=retptr)
  //  6/7: do_truename/do_falsename -> wstring by value (rdx=retptr),
  //       or ctype do_toupper/do_tolower(ch) when rdx is a small char
  //  8..15: ctype do_to* range / do_widen / do_narrow, money/time
  //       do_* -- char/ptr returns; never a small-int object pointer.
  // String-by-value: write valid empty SSO (ptr=0,size=0,cap=15)
  // and return the retptr in rax (guest dereferences rax as the
  // string object; returning '.' here is the dispatch #55 fault).
  auto write_empty_string = [&]() {
    if (rdx && !(rdx & 7) &&
        !(rdx >= 0x140000000ULL && rdx < 0x150000000ULL)) {
      for (int i = 0; i < 4; i++) wr64g(c, rdx + i * 8, 0);
      wr64g(c, rdx + 24, 15);
      c.gpr[RAX] = rdx;
      return true;
    }
    return false;
  };
  if (slot == 3) { c.gpr[RAX] = '.'; return; }
  if (slot == 4) { c.gpr[RAX] = ','; return; }
  if (slot == 5) { if (!write_empty_string()) c.gpr[RAX] = rdx; return; }
  if (slot == 6 || slot == 7) {
    if (rdx < 0x10000) {  // ctype do_toupper/do_tolower(ch)
      int ch = (int)rdx;
      c.gpr[RAX] = (uint64_t)(slot == 6 ? std::toupper(ch) : std::tolower(ch));
    } else if (!write_empty_string()) c.gpr[RAX] = rdx;
    return;
  }
  if (slot >= 8) {
    // do_widen/do_narrow(ch) small rdx; range forms return last ptr.
    c.gpr[RAX] = rdx < 0x10000 ? rdx : (r8 ? r8 : rdx);
    return;
  }
  // Slot unknown (direct num_put import / legacy): grouping shape
  // only when rdx looks like a retptr and no sb/ios args present.
  if (write_empty_string()) return;
  c.gpr[RAX] = '.';
}
void s_facet_generic(GuestCtx& c) { s_facet_generic_slot(c, 0); }
template <int Slot> void s_facet_slot(GuestCtx& c) {
  s_facet_generic_slot(c, Slot);
}
template <int E> void s_ctype_is(GuestCtx& c) {  // is(mask, ch)
  uint32_t mask = (uint32_t)c.gpr[RDX];
  int ch = (int)c.gpr[8];
  uint32_t got = 0;
  if (ch >= 128) { c.gpr[RAX] = 0; return; }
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
  std::fprintf(stderr,
      "checkpoint abort_summary source=msvcp_xthrow guest std "
      "exception throw shim reached\n");
  std::fflush(stderr);
  throw GuestExit{3};
}
}  // namespace

void register_msvcp_shims() {
  // streambuf wchar + char
  register_shim("msvcp140.dll", "??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", s_buf_ctor<2>);
  register_shim("msvcp140.dll", "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ", s_buf_ctor<1>);
  register_shim("msvcp140.dll", "??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", s_buf_dtor);
  register_shim("msvcp140.dll", "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ", s_buf_dtor);
  register_shim("msvcp140.dll", "?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z", s_setg<2>);
  register_shim("msvcp140.dll", "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z", s_setg<1>);
  register_shim("msvcp140.dll", "?setp@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z", s_setp3<2>);
  register_shim("msvcp140.dll", "?setp@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W0@Z", s_setp<2>);
  register_shim("msvcp140.dll", "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z", s_setp3<1>);
  register_shim("msvcp140.dll", "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD0@Z", s_setp<1>);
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
  register_shim("msvcp140.dll", "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z", s_sputc<1>);
  register_shim("msvcp140.dll", "?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA_JPEB_W_J@Z", s_xsputn<2>);
  register_shim("msvcp140.dll", "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z", s_xsputn<1>);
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
  register_shim("msvcp140.dll", "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ", s_osfx);
  register_shim("msvcp140.dll", "?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@XZ", s_flush);
  register_shim("msvcp140.dll", "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ", s_flush);
  register_shim("msvcp140.dll", "?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", s_istream_get<2>);
  register_shim("msvcp140.dll", "?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ", s_istream_get<1>);
  register_shim("msvcp140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAN@Z", s_extract_real<2>);
  register_shim("msvcp140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAM@Z", s_extract_float);
  // _Lockit / locale / ctype / throws
  register_shim("msvcp140.dll", "??0_Lockit@std@@QEAA@H@Z", s_lockit_ctor);
  register_shim("msvcp140.dll", "??1_Lockit@std@@QEAA@XZ", s_lockit_dtor);
  register_shim("msvcp140.dll", "??Bid@locale@std@@QEAA_KXZ", s_locale_bid);
  register_shim("msvcp140.dll", "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", s_getgloballocale);
  register_shim("msvcp140.dll", "?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", s_getcat<2>);
  register_shim("msvcp140.dll", "?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", s_getcat<1>);
  register_shim("msvcp140.dll", "?is@?$ctype@_W@std@@QEBA_NF_W@Z", s_ctype_is<2>);
  register_shim("msvcp140.dll", "?is@?$ctype@D@std@@QEBA_NFD@Z", s_ctype_is<1>);
  register_shim("msvcp140.dll", "?put@?$num_put@_WU?$char_traits@_W@std@@@std@@QEBA?AV?$ostreambuf_iterator@_WU?$char_traits@_W@std@@@2@V32@AEAV?$basic_ios@_WU?$char_traits@_W@std@@@2@_W_J@Z", s_facet_generic);
  register_shim("msvcp140.dll", "?_Incref@facet@locale@std@@UEAAXXZ", s_facet_incref);
  register_shim("msvcp140.dll", "?_Decref@facet@locale@std@@UEAAPEAV123@XZ", s_facet_decref);
  register_shim("msvcp140.dll", "?facet_slot3@std@@YAXXZ", s_facet_slot<3>);
  register_shim("msvcp140.dll", "?facet_slot4@std@@YAXXZ", s_facet_slot<4>);
  register_shim("msvcp140.dll", "?facet_slot5@std@@YAXXZ", s_facet_slot<5>);
  register_shim("msvcp140.dll", "?facet_slot6@std@@YAXXZ", s_facet_slot<6>);
  register_shim("msvcp140.dll", "?facet_slot7@std@@YAXXZ", s_facet_slot<7>);
  register_shim("msvcp140.dll", "?facet_slot8@std@@YAXXZ", s_facet_slot<8>);
  register_shim("msvcp140.dll", "?facet_slot9@std@@YAXXZ", s_facet_slot<9>);
  register_shim("msvcp140.dll", "?facet_slot10@std@@YAXXZ", s_facet_slot<10>);
  register_shim("msvcp140.dll", "?facet_slot11@std@@YAXXZ", s_facet_slot<11>);
  register_shim("msvcp140.dll", "?facet_slot12@std@@YAXXZ", s_facet_slot<12>);
  register_shim("msvcp140.dll", "?facet_slot13@std@@YAXXZ", s_facet_slot<13>);
  register_shim("msvcp140.dll", "?facet_slot14@std@@YAXXZ", s_facet_slot<14>);
  register_shim("msvcp140.dll", "?facet_slot15@std@@YAXXZ", s_facet_slot<15>);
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
  static uint64_t streams[8][64] = {};  // sb at +0x100 inside row
  static uint64_t ids[64][8] = {};  // stride: guest field writes stay in-row
  static std::unordered_map<std::string, int> id_slots;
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
  if (n.find("?id@") != std::string::npos) {
    auto it = id_slots.find(n);
    int slot = it != id_slots.end() ? it->second
                                    : (int)id_slots.emplace(n, (int)id_slots.size() % 64).first->second;
    return (uint64_t)(uintptr_t)ids[slot];
  }
  return 0;
}
}  // namespace dmc5rt


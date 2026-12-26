#include "dmc5rt/guest.h"
#include "dmc5rt/log.h"
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <unordered_map>
#include <string>
namespace dmc5rt {
bool guest_init(GuestCtx& ctx, size_t bytes) {
  ctx.mem = static_cast<uint8_t*>(std::calloc(1, bytes));
  ctx.mem_size = ctx.mem ? bytes : 0;
  DMC5RT_LOG("dmc5rt", ctx.mem ? "[guest-v1] memory ready"
                                : "[guest-v1] memory FAILED");
  return ctx.mem != nullptr;
}
void guest_shutdown(GuestCtx& ctx) {
  // Quarantine: never free guest-visible VA (mmap-backed calloc
  // munmaps on free; teardown UAF fault rip=0x1424cf394). Pages
  // are reclaimed at process exit.
  ctx.mem = nullptr; ctx.mem_size = 0;
}
static std::unordered_map<std::string, ShimFn>& shims() {
  static std::unordered_map<std::string, ShimFn> m; return m;
}
static std::string lower(std::string s) {
  for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
  return s;
}
// Ordinal imports arrive as "ordinal:N" (census/image-map) or "#N"
// (older image-map builds); DLL names arrive in PE case (WS2_32.dll)
// while registrations are lowercase. Normalize both sides or every
// ordinal import is unbound (device dispatch 5481: WS2_32.dll!#115).
static std::string norm_name(const std::string& n) {
  if (!n.empty() && n[0] == '#') return "ordinal:" + n.substr(1);
  return n;
}
void register_shim(const char* dll, const char* name, ShimFn fn) {
  shims()[lower(dll) + "!" + norm_name(name)] = fn;
}
ShimFn find_shim_by_name(const char* name) {
  std::string suffix = std::string("!") + norm_name(name);
  for (auto& kv : shims())
    if (kv.first.size() > suffix.size() &&
        kv.first.compare(kv.first.size() - suffix.size(), suffix.size(), suffix) == 0)
      return kv.second;
  return nullptr;
}
size_t shim_count() { return shims().size(); }
ShimFn find_shim(const char* dll, const char* name) {
  auto it = shims().find(lower(dll) + "!" + norm_name(name));
  return it == shims().end() ? nullptr : it->second;
}
static std::unordered_map<uint64_t, GuestFn>& guest_fns() {
  static std::unordered_map<uint64_t, GuestFn> m; return m;
}
void register_guest_fn(uint64_t rva, GuestFn fn) { guest_fns()[rva] = fn; }
GuestFn find_guest_fn(uint64_t rva) {
  auto it = guest_fns().find(rva);
  return it == guest_fns().end() ? nullptr : it->second;
}
size_t guest_fn_count() { return guest_fns().size(); }
}  // namespace dmc5rt

#include "dmc5rt/guest.h"
#include "dmc5rt/log.h"
#include <cstdlib>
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
  std::free(ctx.mem); ctx.mem = nullptr; ctx.mem_size = 0;
}
static std::unordered_map<std::string, ShimFn>& shims() {
  static std::unordered_map<std::string, ShimFn> m; return m;
}
void register_shim(const char* dll, const char* name, ShimFn fn) {
  shims()[std::string(dll) + "!" + name] = fn;
}
size_t shim_count() { return shims().size(); }
ShimFn find_shim(const char* dll, const char* name) {
  auto it = shims().find(std::string(dll) + "!" + name);
  return it == shims().end() ? nullptr : it->second;
}
}  // namespace dmc5rt

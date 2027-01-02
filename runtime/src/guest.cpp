#include "dmc5rt/guest.h"
#include "dmc5rt/log.h"
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <string>
#include <limits>
#include <map>
#include <vector>
namespace dmc5rt {
namespace {
struct HostBlock {
  void* ptr = nullptr;
  size_t size = 0;
  bool live = false;
};
std::mutex& host_blocks_mutex() {
  static std::mutex m;
  return m;
}
std::unordered_map<uint64_t, HostBlock>& host_blocks() {
  static std::unordered_map<uint64_t, HostBlock> m;
  return m;
}
// Freed blocks by size. The old linear scan over every block, under
// the global lock, was 7.6% of gameplay CPU samples (2027-01-02).
std::multimap<size_t, uint64_t>& free_blocks() {
  static std::multimap<size_t, uint64_t> m;
  return m;
}
uint64_t guest_alloc_identity(GuestCtx& ctx, size_t bytes) {
  if (!bytes || bytes > (1ull << 31)) return 0;
  if (bytes > SIZE_MAX - 256) return 0;
  size_t requested = (bytes + 15) & ~size_t(15);
  if (requested < bytes) return 0;
  std::lock_guard<std::mutex> lk(host_blocks_mutex());
  auto fit = free_blocks().lower_bound(requested);  // best fit
  if (fit != free_blocks().end()) {
    uint64_t key = fit->second;
    free_blocks().erase(fit);
    HostBlock& block = host_blocks()[key];
    block.live = true;
    std::memset(block.ptr, 0, block.size);
    return key;
  }
  void* p = std::calloc(1, requested + 256);
  if (!p) return 0;
  uint64_t key = guest_untag((uint64_t)(uintptr_t)p);
  host_blocks().emplace(key, HostBlock{p, requested + 256, true});
  return key;
}
}  // namespace

bool guest_init(GuestCtx& ctx, size_t bytes) {
  ctx.mem = static_cast<uint8_t*>(std::calloc(1, bytes));
  ctx.mem_size = ctx.mem ? bytes : 0;
  DMC5RT_LOG("dmc5rt", ctx.mem ? "[guest-v1] memory ready"
                                : "[guest-v1] memory FAILED");
  return ctx.mem != nullptr;
}
void guest_shutdown(GuestCtx& ctx) {
  ctx.mem = nullptr; ctx.mem_size = 0;
}
uint64_t guest_alloc(GuestCtx& ctx, size_t bytes) {
  if (!bytes) return 0;
  if (ctx.identity_mem) return guest_alloc_identity(ctx, bytes);
  if (!ctx.mem) return 0;
  if (!ctx.bump) ctx.bump = 0x100000;
  if (ctx.bump > UINT64_MAX - 15) return 0;
  uint64_t at = (ctx.bump + 15) & ~15ull;
  if (bytes > ctx.mem_size || at > ctx.mem_size - bytes) return 0;
  std::memset(ctx.mem + at, 0, bytes);
  ctx.bump = at + bytes;
  return at;
}
bool guest_free(GuestCtx& ctx, uint64_t guest_ptr) {
  if (!ctx.identity_mem || !guest_ptr) return false;
  std::lock_guard<std::mutex> lk(host_blocks_mutex());
  auto it = host_blocks().find(guest_untag(guest_ptr));
  if (it == host_blocks().end()) return false;
  if (it->second.live) {  // a double free must not list it twice
    it->second.live = false;
    free_blocks().emplace(it->second.size, it->first);
  }
  return true;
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

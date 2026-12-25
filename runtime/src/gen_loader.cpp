#include "dmc5rt/gen_loader.h"
#include "dmc5rt/log.h"
#include <mutex>
#include <unordered_map>
#include <cstdio>
namespace dmc5rt {
namespace {
std::mutex g_mu;
std::unordered_map<uint64_t, GenFn> g_fns;
uint64_t g_unresolved = 0;
}  // namespace
bool gen_register(uint64_t rva, GenFn fn) {
  if (!fn) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  return g_fns.emplace(rva, fn).second;
}
GenFn gen_lookup(uint64_t rva) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_fns.find(rva);
  return it == g_fns.end() ? nullptr : it->second;
}
size_t gen_count() { std::lock_guard<std::mutex> lk(g_mu); return g_fns.size(); }
void gen_clear() { std::lock_guard<std::mutex> lk(g_mu); g_fns.clear(); g_unresolved = 0; }
uint64_t gen_unresolved_count() { std::lock_guard<std::mutex> lk(g_mu); return g_unresolved; }
bool gen_dispatch(GuestCtx& ctx, uint64_t target) {
  uint64_t rva = target;
  if (ctx.image_base && target >= ctx.image_base) rva = target - ctx.image_base;
  GenFn fn = gen_lookup(rva);
  if (!fn) {
    { std::lock_guard<std::mutex> lk(g_mu); ++g_unresolved; }
    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "[gen-loader-v1] unresolved target rva=0x%llx checkpoint rip=0x%llx",
                  (unsigned long long)rva, (unsigned long long)ctx.rip);
    DMC5RT_LOG("dmc5rt", buf);
    return false;
  }
  ctx.rip = rva;
  fn(ctx);
  return true;
}
}  // namespace dmc5rt

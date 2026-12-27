#include "dmc5rt/prepare.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
namespace dmc5rt {
namespace {
std::string lower(std::string s) {
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}
bool is_sha256_hex(const std::string& s) {
  if (s.size() != 64) return false;
  for (char c : s)
    if (!std::isxdigit((unsigned char)c)) return false;
  return true;
}
// Minimal SHA-256 (FIPS 180-4), streaming, for exe identity only.
struct Sha256 {
  uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                   0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  uint64_t total = 0;
  uint8_t buf[64]; size_t buflen = 0;
  static uint32_t rr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void block(const uint8_t* p) {
    static const uint32_t K[64] = {
      0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
      0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
      0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
      0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
      0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
      0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
      0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
      0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t)p[i*4] << 24 | (uint32_t)p[i*4+1] << 16 |
             (uint32_t)p[i*4+2] << 8 | p[i*4+3];
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rr(w[i-15],7) ^ rr(w[i-15],18) ^ (w[i-15] >> 3);
      uint32_t s1 = rr(w[i-2],17) ^ rr(w[i-2],19) ^ (w[i-2] >> 10);
      w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rr(e,6) ^ rr(e,11) ^ rr(e,25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t t1 = hh + S1 + ch + K[i] + w[i];
      uint32_t S0 = rr(a,2) ^ rr(a,13) ^ rr(a,22);
      uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + mj;
      hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
  }
  void update(const uint8_t* p, size_t n) {
    total += n;
    while (n) {
      size_t take = std::min(n, 64 - buflen);
      std::memcpy(buf + buflen, p, take); buflen += take; p += take; n -= take;
      if (buflen == 64) { block(buf); buflen = 0; }
    }
  }
  std::string finish() {
    uint64_t bits = total * 8;
    uint8_t pad = 0x80; update(&pad, 1); total -= 1;
    uint8_t zero = 0;
    while (buflen != 56) { update(&zero, 1); total -= 1; }
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = (uint8_t)(bits >> (56 - 8*i));
    // Feed length without touching total accounting further.
    for (int i = 0; i < 8; ++i) {
      buf[buflen++] = len[i];
      if (buflen == 64) { block(buf); buflen = 0; }
    }
    char out[65];
    for (int i = 0; i < 8; ++i) std::snprintf(out + i*8, 9, "%08x", h[i]);
    return std::string(out, 64);
  }
};
}  // namespace

const char* prepare_state_name(PrepareState s) {
  switch (s) {
    case PrepareState::NeedFolder: return "need_folder";
    case PrepareState::IncompleteFolder: return "incomplete_folder";
    case PrepareState::NeedHash: return "need_hash";
    case PrepareState::WrongBuild: return "wrong_build";
    case PrepareState::NeedPrepare: return "need_prepare";
    case PrepareState::StalePrepare: return "stale_prepare";
    case PrepareState::ReadyToLoad: return "ready_to_load";
  }
  return "unknown";
}
std::string prepare_cache_key(const std::string& exe_sha256,
                              const std::string& runtime_version,
                              const std::string& abi) {
  uint64_t h = 1469598103934665603ull;
  auto feed = [&](const std::string& s) {
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    h ^= 0xff; h *= 1099511628211ull;
  };
  feed(lower(exe_sha256)); feed(runtime_version); feed(abi);
  char out[17]; std::snprintf(out, sizeof out, "%016llx",
                              (unsigned long long)h);
  return out;
}
PrepareVerdict prepare_evaluate(const PrepareInput& in) {
  PrepareVerdict v;
  const PrepareFile* exe = nullptr;
  bool pak = false, config = false, steam = false;
  for (const auto& f : in.files) {
    std::string n = lower(f.name);
    if (n == "devilmaycry5.exe") exe = &f;
    else if (n == "re_chunk_000.pak") pak = f.size > 0;
    else if (n == "dmc5config.ini") config = true;
    else if (n == "steam_api64.dll") steam = true;
  }
  if (!exe) {
    v.state = PrepareState::NeedFolder;
    v.missing.push_back("DevilMayCry5.exe");
    v.reasons.push_back("select your own Devil May Cry 5 folder "
                        "(DevilMayCry5.exe not found)");
    return v;
  }
  if (!pak) v.missing.push_back("re_chunk_000.pak");
  if (!config) v.warnings.push_back("dmc5config.ini absent (defaults used)");
  if (!steam) v.warnings.push_back(
      "steam_api64.dll absent in folder (local/offline shim still used; "
      "real DLL entry is never executed)");
  if (exe->size != kPinnedExeSize) {
    v.state = PrepareState::WrongBuild;
    v.reasons.push_back("exe size " + std::to_string(exe->size) +
                        " != pinned " + std::to_string(kPinnedExeSize) +
                        ": wrong build, stop and rerun census");
    return v;
  }
  if (!v.missing.empty()) {
    v.state = PrepareState::IncompleteFolder;
    v.reasons.push_back("required game data missing from folder");
    return v;
  }
  if (in.exe_sha256.empty()) {
    v.state = PrepareState::NeedHash;
    v.reasons.push_back("folder listing ok; hash DevilMayCry5.exe next");
    return v;
  }
  if (!is_sha256_hex(in.exe_sha256) ||
      lower(in.exe_sha256) != kPinnedExeSha256) {
    v.state = PrepareState::WrongBuild;
    v.reasons.push_back("exe SHA-256 != pinned build: stop and rerun census");
    return v;
  }
  v.cache_key = prepare_cache_key(in.exe_sha256, in.runtime_version, in.abi);
  if (!in.cached_lib_present) {
    v.state = PrepareState::NeedPrepare;
    v.reasons.push_back(
        "folder validated; libdmc5gen.so not prepared yet "
        "(in-APK lift/compile stage still pending, Termux pipeline is "
        "the proven path)");
    return v;
  }
  if (in.cached_cache_key != v.cache_key) {
    v.state = PrepareState::StalePrepare;
    v.reasons.push_back("cached libdmc5gen.so is stale (cache key " +
                        in.cached_cache_key + " != " + v.cache_key +
                        "); re-Prepare required");
    return v;
  }
  v.state = PrepareState::ReadyToLoad;
  v.reasons.push_back("folder validated and cached libdmc5gen.so matches; "
                      "ready to load (not a boot/title claim)");
  return v;
}
std::string prepare_sha256_file(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return "";
  Sha256 s; uint8_t buf[65536]; size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.update(buf, n);
  bool ok = std::ferror(f) == 0;
  std::fclose(f);
  return ok ? s.finish() : "";
}
PrepareVerdict prepare_evaluate_dir(const std::string& dir, bool hash_exe,
                                    bool cached_lib_present,
                                    const std::string& cached_cache_key) {
  PrepareInput in;
  in.cached_lib_present = cached_lib_present;
  in.cached_cache_key = cached_cache_key;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    if (!e.is_regular_file(ec)) continue;
    in.files.push_back({e.path().filename().string(),
                        (uint64_t)e.file_size(ec)});
  }
  if (hash_exe) {
    for (const auto& f : in.files)
      if (lower(f.name) == "devilmaycry5.exe")
        in.exe_sha256 = prepare_sha256_file(dir + "/" + f.name);
  }
  return prepare_evaluate(in);
}
std::string prepare_manifest_serialize(const std::string& cache_key,
                                       const std::string& exe_sha256,
                                       const std::string& runtime_version) {
  return "schema=dmc5-recomp-prepare/1\ncache_key=" + cache_key +
         "\nexe_sha256=" + lower(exe_sha256) +
         "\nruntime_version=" + runtime_version + "\nabi=arm64-v8a\n";
}
bool prepare_manifest_parse(const std::string& text, std::string& cache_key,
                            std::string& exe_sha256,
                            std::string& runtime_version) {
  cache_key.clear(); exe_sha256.clear(); runtime_version.clear();
  bool schema = false, abi = false;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    std::string line = text.substr(pos, nl == std::string::npos
                                            ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (line.empty()) continue;
    size_t eq = line.find('=');
    if (eq == std::string::npos) return false;
    std::string k = line.substr(0, eq), val = line.substr(eq + 1);
    auto set_once = [&](std::string& dst) {
      if (!dst.empty() || val.empty()) return false;
      dst = val; return true;
    };
    if (k == "schema") { if (schema || val != "dmc5-recomp-prepare/1") return false; schema = true; }
    else if (k == "cache_key") { if (!set_once(cache_key)) return false; }
    else if (k == "exe_sha256") { if (!set_once(exe_sha256)) return false; }
    else if (k == "runtime_version") { if (!set_once(runtime_version)) return false; }
    else if (k == "abi") { if (abi || val != "arm64-v8a") return false; abi = true; }
    else return false;
  }
  return schema && abi && cache_key.size() == 16 &&
         is_sha256_hex(exe_sha256) && !runtime_version.empty();
}
}  // namespace dmc5rt

#include "dmc5rt/save.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#if defined(__unix__) || defined(__ANDROID__)
#include <fcntl.h>
#include <unistd.h>
#endif
namespace dmc5rt {
std::string save_dir() {
  const char* e = std::getenv("DMC5RT_SAVE_DIR");
  return e && *e ? e : "saves";
}
static bool bare(const std::string& n) {
  return !n.empty() && n.size() <= 255 &&
         n.find('/') == std::string::npos &&
         n.find('\\') == std::string::npos && n != "." && n != ".." &&
         n.find('\0') == std::string::npos;
}
// Bundle entries may be one level deep (steam_remote/data000.bin):
// the actual game save lives there, top-level-only listing exported
// stats only and silently lost the save (audit 2027-01-01).
static bool bundle_name_ok(const std::string& n) {
  if (bare(n)) return true;
  size_t slash = n.find('/');
  return slash != std::string::npos &&
         n.find('/', slash + 1) == std::string::npos &&
         bare(n.substr(0, slash)) && bare(n.substr(slash + 1)) &&
         n.substr(0, slash) != "backup";
}
static bool write_atomic(const std::string& dir, const std::string& name,
                         const std::vector<uint8_t>& data) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return false;
  std::string tmp = dir + "/" + name + ".tmp";
  std::string dst = dir + "/" + name;
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = data.empty() ||
            std::fwrite(data.data(), 1, data.size(), f) == data.size();
  // Crash-safe (Phase G.7): flush file data before the rename so a
  // power loss cannot leave a renamed-but-empty save.
  if (ok && std::fflush(f) != 0) ok = false;
#if defined(__unix__) || defined(__ANDROID__)
  if (ok && ::fsync(::fileno(f)) != 0) ok = false;
#endif
  ok = (std::fclose(f) == 0) && ok;
  if (!ok) { std::remove(tmp.c_str()); return false; }
  std::filesystem::rename(tmp, dst, ec);
  if (ec) { std::remove(tmp.c_str()); return false; }
#if defined(__unix__) || defined(__ANDROID__)
  int dfd = ::open(dir.c_str(), O_RDONLY);
  if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }  // best effort
#endif
  return true;
}
bool save_write(const std::string& name, const std::vector<uint8_t>& data) {
  if (!bundle_name_ok(name)) return false;
  size_t slash = name.find('/');
  if (slash == std::string::npos)
    return write_atomic(save_dir(), name, data);
  return write_atomic(save_dir() + "/" + name.substr(0, slash),
                      name.substr(slash + 1), data);
}
bool save_read(const std::string& name, std::vector<uint8_t>& out) {
  if (!bundle_name_ok(name)) return false;
  FILE* f = std::fopen((save_dir() + "/" + name).c_str(), "rb");
  if (!f) return false;
  out.clear();
  uint8_t buf[8192]; size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
    out.insert(out.end(), buf, buf + n);
  bool ok = std::ferror(f) == 0;
  std::fclose(f);
  return ok;
}
std::vector<std::string> save_list() {
  std::vector<std::string> names;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(save_dir(), ec)) {
    std::string n = e.path().filename().string();
    if (e.is_directory(ec)) {
      if (n == "backup" || !bare(n)) continue;
      std::error_code ec2;
      for (const auto& f :
           std::filesystem::directory_iterator(e.path(), ec2)) {
        if (!f.is_regular_file(ec2)) continue;
        std::string fn = f.path().filename().string();
        if (fn.size() > 4 && fn.substr(fn.size() - 4) == ".tmp") continue;
        if (bare(fn)) names.push_back(n + "/" + fn);
      }
      continue;
    }
    if (!e.is_regular_file(ec)) continue;
    if (n.size() > 4 && n.substr(n.size() - 4) == ".tmp") continue;
    if (bare(n)) names.push_back(n);
  }
  std::sort(names.begin(), names.end());
  return names;
}
namespace {
// Bundle format v1 (little-endian): magic "DMC5SAVE1\0", u32 count,
// per entry: u16 name_len, name, u64 size, u32 crc32, data.
constexpr char kMagic[10] = {'D','M','C','5','S','A','V','E','1','\0'};
constexpr uint64_t kMaxBundleBytes = 256ull << 20;
constexpr uint32_t kMaxEntries = 4096;
uint32_t crc32(const uint8_t* p, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    c ^= p[i];
    for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
  }
  return c ^ 0xFFFFFFFFu;
}
void put_u16(std::vector<uint8_t>& o, uint16_t v) {
  o.push_back(v & 0xff); o.push_back(v >> 8);
}
void put_u32(std::vector<uint8_t>& o, uint32_t v) {
  for (int i = 0; i < 4; ++i) o.push_back((v >> (8 * i)) & 0xff);
}
void put_u64(std::vector<uint8_t>& o, uint64_t v) {
  for (int i = 0; i < 8; ++i) o.push_back((v >> (8 * i)) & 0xff);
}
struct Reader {
  const uint8_t* p; size_t n, at = 0;
  bool take(size_t k, const uint8_t*& out) {
    if (k > n - at) return false;
    out = p + at; at += k; return true;
  }
  bool u16(uint16_t& v) { const uint8_t* b; if (!take(2, b)) return false;
    v = b[0] | (b[1] << 8); return true; }
  bool u32(uint32_t& v) { const uint8_t* b; if (!take(4, b)) return false;
    v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t)b[i] << (8 * i); return true; }
  bool u64(uint64_t& v) { const uint8_t* b; if (!take(8, b)) return false;
    v = 0; for (int i = 0; i < 8; ++i) v |= (uint64_t)b[i] << (8 * i); return true; }
};
}  // namespace
bool save_export_bundle(std::vector<uint8_t>& out) {
  out.clear();
  auto names = save_list();
  out.insert(out.end(), kMagic, kMagic + 10);
  put_u32(out, (uint32_t)names.size());
  for (const auto& name : names) {
    std::vector<uint8_t> data;
    if (!save_read(name, data)) { out.clear(); return false; }
    put_u16(out, (uint16_t)name.size());
    out.insert(out.end(), name.begin(), name.end());
    put_u64(out, data.size());
    put_u32(out, crc32(data.data(), data.size()));
    out.insert(out.end(), data.begin(), data.end());
    if (out.size() > kMaxBundleBytes) { out.clear(); return false; }
  }
  return true;
}
bool save_import_bundle(const std::vector<uint8_t>& bundle,
                        std::vector<std::string>* imported_names) {
  if (bundle.size() > kMaxBundleBytes) return false;
  Reader r{bundle.data(), bundle.size()};
  const uint8_t* magic;
  if (!r.take(10, magic) || std::memcmp(magic, kMagic, 10) != 0) return false;
  uint32_t count;
  if (!r.u32(count) || count > kMaxEntries) return false;
  struct Entry { std::string name; std::vector<uint8_t> data; };
  std::vector<Entry> entries;
  for (uint32_t i = 0; i < count; ++i) {
    uint16_t nl; uint64_t size; uint32_t crc;
    const uint8_t* nb; const uint8_t* db;
    if (!r.u16(nl) || !r.take(nl, nb)) return false;
    std::string name((const char*)nb, nl);
    if (!bundle_name_ok(name)) return false;
    for (const auto& e : entries) if (e.name == name) return false;
    if (!r.u64(size) || size > kMaxBundleBytes || !r.u32(crc) ||
        !r.take((size_t)size, db)) return false;
    if (crc32(db, (size_t)size) != crc) return false;
    entries.push_back({name, std::vector<uint8_t>(db, db + size)});
  }
  if (r.at != r.n) return false;  // trailing garbage: reject whole bundle
  // Validated: back up overwritten saves, then atomic-write each.
  for (const auto& e : entries) {
    std::vector<uint8_t> old;
    if (save_read(e.name, old)) {
      size_t slash = e.name.find('/');
      bool bok = slash == std::string::npos
          ? write_atomic(save_dir() + "/backup", e.name, old)
          : write_atomic(save_dir() + "/backup/" + e.name.substr(0, slash),
                         e.name.substr(slash + 1), old);
      if (!bok) return false;
    }
  }
  for (const auto& e : entries)
    if (!save_write(e.name, e.data)) return false;
  if (imported_names) {
    imported_names->clear();
    for (const auto& e : entries) imported_names->push_back(e.name);
  }
  return true;
}
}  // namespace dmc5rt

#include "dmc5rt/save.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
namespace dmc5rt {
std::string save_dir() {
  const char* e = std::getenv("DMC5RT_SAVE_DIR");
  return e && *e ? e : "saves";
}
static bool bare(const std::string& n) {
  return !n.empty() && n.find('/') == std::string::npos &&
         n.find('\\') == std::string::npos && n != "." && n != "..";
}
bool save_write(const std::string& name, const std::vector<uint8_t>& data) {
  if (!bare(name)) return false;
  std::error_code ec;
  std::filesystem::create_directories(save_dir(), ec);
  if (ec) return false;
  std::string tmp = save_dir() + "/" + name + ".tmp";
  std::string dst = save_dir() + "/" + name;
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), f) == data.size();
  ok = ok && std::fclose(f) == 0;
  if (!ok) { std::remove(tmp.c_str()); return false; }
  std::filesystem::rename(tmp, dst, ec);
  if (ec) { std::remove(tmp.c_str()); return false; }
  return true;
}
bool save_read(const std::string& name, std::vector<uint8_t>& out) {
  if (!bare(name)) return false;
  FILE* f = std::fopen((save_dir() + "/" + name).c_str(), "rb");
  if (!f) return false;
  out.clear();
  uint8_t buf[8192]; size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.insert(out.end(), buf, buf + n);
  bool ok = std::ferror(f) == 0;
  std::fclose(f);
  return ok;
}
}  // namespace dmc5rt

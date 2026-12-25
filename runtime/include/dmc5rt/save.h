#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace dmc5rt {
// Saves stay in private storage; export only on explicit user action.
// Dir: $DMC5RT_SAVE_DIR else "saves" (Android shell sets app-private path).
std::string save_dir();
// Atomic write (tmp+rename) / read under save_dir; name must be a bare
// filename (no path separators) — traversal rejected.
bool save_write(const std::string& name, const std::vector<uint8_t>& data);
bool save_read(const std::string& name, std::vector<uint8_t>& out);
}  // namespace dmc5rt

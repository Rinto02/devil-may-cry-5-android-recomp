#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace dmc5rt {
// Saves stay in private storage; export only on explicit user action.
// Dir: $DMC5RT_SAVE_DIR else "saves" (Android shell sets app-private path
// via nativeSetPrivateDir before any guest code runs).
std::string save_dir();
// Atomic write (tmp+fsync+rename+dir fsync) / read under save_dir; name
// must be a bare filename (no path separators) — traversal rejected.
bool save_write(const std::string& name, const std::vector<uint8_t>& data);
bool save_read(const std::string& name, std::vector<uint8_t>& out);
// Bare filenames currently in save_dir (excludes .tmp and backup/),
// sorted. Empty when the dir does not exist yet.
std::vector<std::string> save_list();
// Explicit user export/import bundle (Phase G.3): one self-describing
// container of every save file, each entry CRC32-checked. Import
// validates the WHOLE bundle (magic, names, duplicates, sizes, CRCs)
// before writing anything, backs up each overwritten save under
// save_dir/backup/, then writes atomically. A corrupt bundle changes
// nothing. Bundle bytes are the player's own saves: never uploaded,
// only written where the user picks (Android SAF).
bool save_export_bundle(std::vector<uint8_t>& out);
bool save_import_bundle(const std::vector<uint8_t>& bundle,
                        std::vector<std::string>* imported_names);
}  // namespace dmc5rt

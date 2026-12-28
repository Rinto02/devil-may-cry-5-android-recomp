#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace dmc5rt {
// APK Prepare pipeline scaffolding (Phase D.3 / Phase H entry): validate
// the player's OWN game folder, decide whether a cached libdmc5gen.so is
// usable, and name exactly what is missing/stale. This module never
// lifts, compiles, or loads game code by itself: the in-APK
// lifter/compiler stage is still ⬜ (no toolchain is bundled), so a
// validated folder with no cache honestly reports NeedPrepare, and a
// matching cache reports ReadyToLoad -- neither is a boot claim.
//
// Pinned build identity (PLAN.md): any other exe size/SHA is a hard
// stop (rerun census), never a best-effort Prepare.
constexpr uint64_t kPinnedExeSize = 136837096ull;
constexpr const char* kPinnedExeSha256 =
    "1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5";
constexpr const char* kPrepareRuntimeVersion = "dmc5rt-prepare/1";

struct PrepareFile {
  std::string name;  // basename as listed in the player's folder
  uint64_t size = 0;
};
struct PrepareInput {
  std::vector<PrepareFile> files;   // folder listing (basenames)
  std::string exe_sha256;           // "" = not hashed yet
  bool cached_lib_present = false;  // app-private prepare/libdmc5gen.so
  std::string cached_cache_key;     // from app-private prepare.state
  std::string runtime_version = kPrepareRuntimeVersion;
  std::string abi = "arm64-v8a";
};
enum class PrepareState {
  NeedFolder,       // exe not in listing
  IncompleteFolder, // exe present, required data missing
  NeedHash,         // listing ok, exe SHA not computed yet
  WrongBuild,       // exe size/SHA != pinned build: stop, rerun census
  NeedPrepare,      // folder valid, no cached libdmc5gen.so yet
  StalePrepare,     // cached lib exists but cache key mismatch
  ReadyToLoad,      // folder valid + cache key matches (not a boot claim)
};
struct PrepareVerdict {
  PrepareState state = PrepareState::NeedFolder;
  std::string cache_key;              // valid once folder+hash validate
  std::vector<std::string> missing;   // required files absent
  std::vector<std::string> warnings;  // optional files absent
  std::vector<std::string> reasons;   // human/log lines, exact cause
};
const char* prepare_state_name(PrepareState s);
// Deterministic cache key over exe SHA + runtime version + ABI. FNV-1a
// 64: an invalidation key, not a security hash (exe identity itself is
// the SHA-256 above).
std::string prepare_cache_key(const std::string& exe_sha256,
                              const std::string& runtime_version,
                              const std::string& abi);
PrepareVerdict prepare_evaluate(const PrepareInput& in);
// SHA-256 (hex, lowercase) of a file, streamed; "" on open/read error.
// Used on the player's own exe only; bytes never leave the device.
std::string prepare_sha256_file(const std::string& path);
// Scan a real directory (host/Termux path; Android SAF listing feeds
// prepare_evaluate directly) and evaluate it. hash_exe=false skips the
// 136 MB hash and reports NeedHash when the listing is otherwise ok.
PrepareVerdict prepare_evaluate_dir(const std::string& dir, bool hash_exe,
                                    bool cached_lib_present,
                                    const std::string& cached_cache_key);
// App-private prepare.state manifest (key=value lines). Written only
// when a libdmc5gen.so is actually produced; strict parse rejects
// unknown/duplicate keys and malformed values.
std::string prepare_manifest_serialize(const std::string& cache_key,
                                       const std::string& exe_sha256,
                                       const std::string& runtime_version);
bool prepare_manifest_parse(const std::string& text, std::string& cache_key,
                            std::string& exe_sha256,
                            std::string& runtime_version);
}  // namespace dmc5rt

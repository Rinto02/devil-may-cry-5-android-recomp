#include "dmc5rt/prepare.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
using namespace dmc5rt;
static PrepareInput good() {
  PrepareInput in;
  in.files = {{"DevilMayCry5.exe", kPinnedExeSize},
              {"re_chunk_000.pak", 33451416458ull},
              {"dmc5config.ini", 100}, {"steam_api64.dll", 1000}};
  in.exe_sha256 = kPinnedExeSha256;
  return in;
}
int main() {
  int checks = 0;
  auto ck = [&](bool c) { ++checks; assert(c); };
  // SHA-256 known vectors via temp files (empty + "abc").
  std::filesystem::create_directories("/tmp/dmc5rt-prepare-test");
  { std::ofstream("/tmp/dmc5rt-prepare-test/empty", std::ios::binary); }
  { std::ofstream f("/tmp/dmc5rt-prepare-test/abc", std::ios::binary); f << "abc"; }
  ck(prepare_sha256_file("/tmp/dmc5rt-prepare-test/empty") ==
     "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  ck(prepare_sha256_file("/tmp/dmc5rt-prepare-test/abc") ==
     "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  ck(prepare_sha256_file("/tmp/dmc5rt-prepare-test/missing").empty());
  // State machine: every state reachable, no fake Ready.
  PrepareInput in;
  ck(prepare_evaluate(in).state == PrepareState::NeedFolder);
  in = good(); in.files.erase(in.files.begin() + 1);
  auto v = prepare_evaluate(in);
  ck(v.state == PrepareState::IncompleteFolder && v.missing.size() == 1);
  in = good(); in.exe_sha256.clear();
  ck(prepare_evaluate(in).state == PrepareState::NeedHash);
  in = good(); in.files[0].size -= 1;
  ck(prepare_evaluate(in).state == PrepareState::WrongBuild);
  in = good(); in.exe_sha256 = std::string(64, '0');
  ck(prepare_evaluate(in).state == PrepareState::WrongBuild);
  in = good(); v = prepare_evaluate(in);
  ck(v.state == PrepareState::NeedPrepare && v.cache_key.size() == 16);
  ck(v.warnings.empty());
  in.cached_lib_present = true; in.cached_cache_key = "0000000000000000";
  ck(prepare_evaluate(in).state == PrepareState::StalePrepare);
  in.cached_cache_key = v.cache_key;
  ck(prepare_evaluate(in).state == PrepareState::ReadyToLoad);
  // Runtime bump invalidates cache; case-insensitive names/hash.
  in.runtime_version = "dmc5rt-prepare/2";
  ck(prepare_evaluate(in).state == PrepareState::StalePrepare);
  in = good(); in.files[0].name = "DEVILMAYCRY5.EXE";
  for (char& c : in.exe_sha256) c = (char)std::toupper((unsigned char)c);
  ck(prepare_evaluate(in).state == PrepareState::NeedPrepare);
  // Optional-file warnings, not blockers.
  in = good(); in.files.resize(2); v = prepare_evaluate(in);
  ck(v.state == PrepareState::NeedPrepare && v.warnings.size() == 2);
  // Dir scan: synthetic folder, wrong size stops before hash trust.
  auto dir = std::filesystem::path("/tmp/dmc5rt-prepare-test/game");
  std::filesystem::create_directories(dir);
  { std::ofstream(dir / "DevilMayCry5.exe", std::ios::binary) << "x"; }
  { std::ofstream(dir / "re_chunk_000.pak", std::ios::binary) << "y"; }
  ck(prepare_evaluate_dir(dir.string(), true, false, "").state ==
     PrepareState::WrongBuild);
  ck(prepare_evaluate_dir("/tmp/dmc5rt-prepare-test/nope", false, false, "")
         .state == PrepareState::NeedFolder);
  // Manifest round-trip + strict rejects.
  std::string m = prepare_manifest_serialize(v.cache_key, kPinnedExeSha256,
                                             kPrepareRuntimeVersion);
  std::string k, sha, ver;
  ck(prepare_manifest_parse(m, k, sha, ver) && k == v.cache_key &&
     sha == kPinnedExeSha256 && ver == kPrepareRuntimeVersion);
  ck(!prepare_manifest_parse(m + "evil=1\n", k, sha, ver));
  ck(!prepare_manifest_parse(m + "cache_key=" + k + "\n", k, sha, ver));
  ck(!prepare_manifest_parse("schema=other\n", k, sha, ver));
  std::printf("[prepare-host-test] %d checks OK\n", checks);
  return 0;
}

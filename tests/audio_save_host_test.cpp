#include "dmc5rt/audio.h"
#include "dmc5rt/save.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
using namespace dmc5rt;
int main() {
  int checks = 0; auto ck = [&](bool c) { ++checks; assert(c); };
  ck(audio_init());
  ck(!audio_device_open());  // host: honest no-device
  int16_t in[8] = {1,-1,2,-2,3,-3,4,-4};
  audio_submit(in, 4);
  ck(audio_buffered_frames() == 4);
  // Pause retains buffered frames; drain returns 0 until resume.
  audio_pause(); ck(audio_paused());
  int16_t out[8] = {};
  ck(audio_drain(out, 4) == 0 && audio_buffered_frames() == 4);
  audio_resume(); ck(!audio_paused());
  ck(audio_drain(out, 4) == 4);
  for (int i = 0; i < 8; ++i) ck(out[i] == in[i]);
  ck(audio_drain(out, 4) == 0);
  ck(audio_underrun_frames() == 0);  // host drain is not device underrun
  audio_shutdown();
  audio_submit(in, 4); ck(audio_buffered_frames() == 0);  // after shutdown

  std::filesystem::remove_all("/tmp/dmc5rt-save-test");
  setenv("DMC5RT_SAVE_DIR", "/tmp/dmc5rt-save-test", 1);
  std::vector<uint8_t> data = {9,8,7,6,5};
  ck(save_write("slot1.dat", data));
  ck(save_write("config.ini", {1,2,3}));
  ck(save_write("steam_remote/data000.bin", {7,7,7,7}));
  std::vector<uint8_t> back;
  ck(save_read("slot1.dat", back) && back == data);
  ck(!save_write("../evil.dat", data));
  ck(!save_read("missing.dat", back));
  ck(save_list() == std::vector<std::string>(
      {"config.ini", "slot1.dat", "steam_remote/data000.bin"}));
  // Export -> wipe -> import round-trip.
  std::vector<uint8_t> bundle;
  ck(save_export_bundle(bundle) && bundle.size() > 14);
  ck(save_write("slot1.dat", {0}));  // diverge, import must restore+backup
  std::vector<std::string> imported;
  ck(save_import_bundle(bundle, &imported));
  ck(imported == std::vector<std::string>(
      {"config.ini", "slot1.dat", "steam_remote/data000.bin"}));
  ck(save_read("steam_remote/data000.bin", back) &&
     back == std::vector<uint8_t>({7,7,7,7}));
  ck(save_read("slot1.dat", back) && back == data);
  // Backup of the overwritten save exists under backup/.
  std::vector<uint8_t> bak;
  {
    FILE* f = std::fopen("/tmp/dmc5rt-save-test/backup/slot1.dat", "rb");
    ck(f != nullptr);
    int c = std::fgetc(f); ck(c == 0); std::fclose(f);
  }
  // Corrupt bundle changes nothing (validate-whole-bundle first).
  auto bad = bundle; bad[bad.size() - 1] ^= 0xFF;
  ck(!save_import_bundle(bad, nullptr));
  ck(save_read("slot1.dat", back) && back == data);
  auto trunc = bundle; trunc.pop_back();
  ck(!save_import_bundle(trunc, nullptr));
  auto trailing = bundle; trailing.push_back(0);
  ck(!save_import_bundle(trailing, nullptr));
  ck(!save_import_bundle({}, nullptr));
  ck(!save_import_bundle({'D','M','C','5'}, nullptr));
  // Traversal entry inside a hand-built bundle is rejected.
  std::vector<uint8_t> evil = {'D','M','C','5','S','A','V','E','1',0,
      1,0,0,0, 7,0, '.','.','/','x','.','d','a', 0,0,0,0,0,0,0,0, 0,0,0,0};
  ck(!save_import_bundle(evil, nullptr));
  ck(!std::filesystem::exists("/tmp/dmc5rt-save-test/../x.da"));
  std::printf("[audio-save-host-test] %d checks OK\n", checks);
  return 0;
}

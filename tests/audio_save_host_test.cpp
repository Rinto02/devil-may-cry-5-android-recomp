#include "dmc5rt/audio.h"
#include "dmc5rt/save.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
using namespace dmc5rt;
int main() {
  assert(audio_init());
  int16_t in[8] = {1,-1,2,-2,3,-3,4,-4};
  audio_submit(in, 4);
  assert(audio_buffered_frames() == 4);
  int16_t out[8] = {};
  assert(audio_drain(out, 4) == 4);
  for (int i = 0; i < 8; ++i) assert(out[i] == in[i]);
  assert(audio_drain(out, 4) == 0);
  audio_shutdown();
  setenv("DMC5RT_SAVE_DIR", "/tmp/dmc5rt-save-test", 1);
  std::vector<uint8_t> data = {9,8,7,6,5};
  assert(save_write("slot1.dat", data));
  std::vector<uint8_t> back;
  assert(save_read("slot1.dat", back) && back == data);
  assert(!save_write("../evil.dat", data));
  assert(!save_read("missing.dat", back));
  std::printf("[audio-save-host-test] ring + atomic save OK\n");
  return 0;
}

#include "dmc5rt/audio.h"
#include "dmc5rt/log.h"
namespace dmc5rt {
bool audio_init() {
  DMC5RT_LOG("dmc5rt", "[audio-v1] skeleton, AAudio not opened yet");
  return false;
}
void audio_submit(const int16_t*, int) {}
void audio_shutdown() {}
}  // namespace dmc5rt

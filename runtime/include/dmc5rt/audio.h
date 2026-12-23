#pragma once
#include <cstdint>
namespace dmc5rt {
// XAudio2 -> AAudio bridge (48 kHz stereo s16 ring).
bool audio_init();
void audio_submit(const int16_t* interleaved, int frames);
void audio_shutdown();
}  // namespace dmc5rt

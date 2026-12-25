#pragma once
#include <cstdint>
#include <cstddef>
namespace dmc5rt {
// XAudio2 -> AAudio bridge prep: 48 kHz stereo s16 ring buffer.
// Host build has no AAudio device: init returns false honestly, ring
// still accepts/counts frames for tests; Android opens AAudio (Phase G).
bool audio_init();
void audio_submit(const int16_t* interleaved, int frames);
void audio_shutdown();
size_t audio_buffered_frames();
uint64_t audio_dropped_frames();
// Drain up to max_frames into out (interleaved stereo); returns frames.
int audio_drain(int16_t* out, int max_frames);
}  // namespace dmc5rt

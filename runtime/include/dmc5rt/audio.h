#pragma once
#include <cstdint>
#include <cstddef>
namespace dmc5rt {
// XAudio2/WASAPI -> AAudio bridge: 48 kHz stereo s16 ring buffer.
// Android opens a real AAudio output stream (low-latency, PCM16,
// stereo, 48 kHz) whose data callback drains this ring; underruns
// output silence and are counted, never hidden. Host build has no
// audio device: audio_device_open() is honestly false there while the
// ring still accepts/counts/drains frames for tests. Audible output
// on device is ⬜ until the Wwise gate reaches device creation and a
// device run hears it -- opening the stream alone proves nothing.
constexpr int kAudioSampleRate = 48000;
constexpr int kAudioChannels = 2;
bool audio_init();          // ring + (Android) AAudio stream open/start
void audio_submit(const int16_t* interleaved, int frames);
void audio_shutdown();
void audio_pause();         // suspend output, keep buffered frames
void audio_resume();
bool audio_paused();
bool audio_device_open();   // AAudio stream actually open (Android only)
size_t audio_buffered_frames();
uint64_t audio_dropped_frames();   // ring full on submit
uint64_t audio_underrun_frames();  // device callback had no data
// Drain up to max_frames into out (interleaved stereo); returns frames.
// Returns 0 while paused (buffered frames are retained).
int audio_drain(int16_t* out, int max_frames);
}  // namespace dmc5rt

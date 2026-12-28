#include "dmc5rt/audio.h"
#include "dmc5rt/log.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#if defined(__ANDROID__)
#include <aaudio/AAudio.h>
#endif
namespace dmc5rt {
namespace {
constexpr size_t kCapFrames = 48000;  // 1 s at 48 kHz
std::mutex g_mu;
std::vector<int16_t> g_ring(kCapFrames * 2);
size_t g_head = 0, g_count = 0;
uint64_t g_dropped = 0, g_underrun = 0;
bool g_init = false, g_paused = false;
#if defined(__ANDROID__)
AAudioStream* g_stream = nullptr;
bool g_device_open = false;
// AAudio data callback (real-time thread): drain ring, silence-fill
// and count any shortfall as underrun. No allocation, no logging here.
aaudio_data_callback_result_t data_cb(AAudioStream*, void*, void* audio_data,
                                      int32_t num_frames) {
  auto* out = static_cast<int16_t*>(audio_data);
  int got = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_paused) {
      while (got < num_frames && g_count > 0) {
        out[got * 2] = g_ring[g_head * 2];
        out[got * 2 + 1] = g_ring[g_head * 2 + 1];
        g_head = (g_head + 1) % kCapFrames; --g_count; ++got;
      }
      if (got < num_frames) g_underrun += (uint64_t)(num_frames - got);
    }
  }
  if (got < num_frames)
    std::memset(out + got * 2, 0, (size_t)(num_frames - got) * 2 * sizeof(int16_t));
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
void error_cb(AAudioStream*, void*, aaudio_result_t error) {
  // Device change/disconnect: mark closed; next audio_init/resume
  // reopens. Logged from AAudio's error thread (not the RT callback).
  g_device_open = false;
  DMC5RT_LOG("dmc5rt", "[audio-v1] AAudio error callback (device change?); "
                       "stream marked closed, reopen on resume");
  (void)error;
}
bool open_stream_locked() {
  if (g_stream) return g_device_open;
  AAudioStreamBuilder* b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return false;
  AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setSampleRate(b, kAudioSampleRate);
  AAudioStreamBuilder_setChannelCount(b, kAudioChannels);
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
  AAudioStreamBuilder_setDataCallback(b, data_cb, nullptr);
  AAudioStreamBuilder_setErrorCallback(b, error_cb, nullptr);
  aaudio_result_t r = AAudioStreamBuilder_openStream(b, &g_stream);
  AAudioStreamBuilder_delete(b);
  if (r != AAUDIO_OK || !g_stream) {
    g_stream = nullptr;
    DMC5RT_LOG("dmc5rt", "[audio-v1] AAudio open FAILED (honest no-device)");
    return false;
  }
  // ~4 bursts of headroom against callback jitter; exact burst is
  // device-reported, so this adapts instead of hard-coding frames.
  int32_t burst = AAudioStream_getFramesPerBurst(g_stream);
  if (burst > 0) AAudioStream_setBufferSizeInFrames(g_stream, burst * 4);
  g_device_open = true;
  char msg[192];
  std::snprintf(msg, sizeof msg,
      "[audio-v1] AAudio open rate=%d ch=%d burst=%d buffer=%d "
      "(audible output still needs Wwise gate + device proof)",
      AAudioStream_getSampleRate(g_stream),
      AAudioStream_getChannelCount(g_stream), burst,
      AAudioStream_getBufferSizeInFrames(g_stream));
  DMC5RT_LOG("dmc5rt", msg);
  return true;
}
#endif
}  // namespace
bool audio_init() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_init) { g_head = g_count = 0; g_dropped = g_underrun = 0; }
  g_init = true; g_paused = false;
#if defined(__ANDROID__)
  if (!open_stream_locked()) return true;  // ring works; device honest-fail
  if (AAudioStream_requestStart(g_stream) != AAUDIO_OK) {
    DMC5RT_LOG("dmc5rt", "[audio-v1] AAudio requestStart FAILED");
    g_device_open = false;
  }
#else
  DMC5RT_LOG("dmc5rt", "[audio-v1] host ring ready, no AAudio device on host");
#endif
  return true;
}
void audio_submit(const int16_t* in, int frames) {
  if (!in || frames <= 0) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_init) return;
  for (int i = 0; i < frames; ++i) {
    if (g_count == kCapFrames) { ++g_dropped; continue; }
    size_t pos = (g_head + g_count) % kCapFrames;
    g_ring[pos * 2] = in[i * 2]; g_ring[pos * 2 + 1] = in[i * 2 + 1];
    ++g_count;
  }
}
int audio_drain(int16_t* out, int max_frames) {
  if (!out || max_frames <= 0) return 0;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_paused) return 0;
  int n = 0;
  while (n < max_frames && g_count > 0) {
    out[n * 2] = g_ring[g_head * 2]; out[n * 2 + 1] = g_ring[g_head * 2 + 1];
    g_head = (g_head + 1) % kCapFrames; --g_count; ++n;
  }
  return n;
}
void audio_pause() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_paused = true;
#if defined(__ANDROID__)
  if (g_stream && g_device_open) AAudioStream_requestPause(g_stream);
#endif
}
void audio_resume() {
#if defined(__ANDROID__)
  AAudioStream* dead = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_paused = false;
    if (g_init && g_stream && !g_device_open) {
      dead = g_stream; g_stream = nullptr;  // close outside the lock:
    }                                       // close waits for the data
  }                                         // callback, which needs g_mu
  if (dead) AAudioStream_close(dead);
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_init && !g_stream) open_stream_locked();
  if (g_stream && g_device_open) AAudioStream_requestStart(g_stream);
#else
  std::lock_guard<std::mutex> lk(g_mu);
  g_paused = false;
#endif
}
bool audio_paused() { std::lock_guard<std::mutex> lk(g_mu); return g_paused; }
bool audio_device_open() {
#if defined(__ANDROID__)
  std::lock_guard<std::mutex> lk(g_mu); return g_device_open;
#else
  return false;
#endif
}
size_t audio_buffered_frames() { std::lock_guard<std::mutex> lk(g_mu); return g_count; }
uint64_t audio_dropped_frames() { std::lock_guard<std::mutex> lk(g_mu); return g_dropped; }
uint64_t audio_underrun_frames() { std::lock_guard<std::mutex> lk(g_mu); return g_underrun; }
void audio_shutdown() {
#if defined(__ANDROID__)
  AAudioStream* stream = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    stream = g_stream; g_stream = nullptr; g_device_open = false;
    g_init = false; g_paused = false; g_count = 0;
  }
  if (stream) {  // outside g_mu: close waits for the data callback
    AAudioStream_requestStop(stream);
    AAudioStream_close(stream);
  }
#else
  std::lock_guard<std::mutex> lk(g_mu);
  g_init = false; g_paused = false; g_count = 0;
#endif
}
}  // namespace dmc5rt

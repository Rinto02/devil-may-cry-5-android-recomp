#include "dmc5rt/audio.h"
#include "dmc5rt/log.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>
#if defined(__ANDROID__)
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#endif
namespace dmc5rt {
namespace {
constexpr size_t kCapFrames = 48000;  // 1 s at 48 kHz
std::mutex g_mu;
std::vector<int16_t> g_ring(kCapFrames * 2);
size_t g_head = 0, g_count = 0;
uint64_t g_dropped = 0, g_underrun = 0;
bool g_init = false, g_paused = false;
bool g_refill = false;  // ran dry: wait for a cushion before resuming
#if defined(__ANDROID__)
AAudioStream* g_stream = nullptr;
bool g_device_open = false;
// AAudio is API 26+; Termux clang defaults to a lower API level, so
// direct calls fail to compile there ('unavailable: introduced in
// Android 26') and neither Termux script links -laaudio. Resolve
// libaaudio.so at runtime instead: compiles at any API level, no
// DT_NEEDED, honest no-device below API 26 / if the lib is absent.
struct AAudioApi {
  aaudio_result_t (*createStreamBuilder)(AAudioStreamBuilder**);
  void (*builder_setDirection)(AAudioStreamBuilder*, aaudio_direction_t);
  void (*builder_setSampleRate)(AAudioStreamBuilder*, int32_t);
  void (*builder_setChannelCount)(AAudioStreamBuilder*, int32_t);
  void (*builder_setFormat)(AAudioStreamBuilder*, aaudio_format_t);
  void (*builder_setPerformanceMode)(AAudioStreamBuilder*,
                                     aaudio_performance_mode_t);
  void (*builder_setSharingMode)(AAudioStreamBuilder*, aaudio_sharing_mode_t);
  void (*builder_setDataCallback)(
      AAudioStreamBuilder*,
      aaudio_data_callback_result_t (*)(AAudioStream*, void*, void*, int32_t),
      void*);
  void (*builder_setErrorCallback)(
      AAudioStreamBuilder*, void (*)(AAudioStream*, void*, aaudio_result_t),
      void*);
  aaudio_result_t (*builder_openStream)(AAudioStreamBuilder*, AAudioStream**);
  aaudio_result_t (*builder_delete)(AAudioStreamBuilder*);
  int32_t (*stream_getFramesPerBurst)(AAudioStream*);
  aaudio_result_t (*stream_setBufferSizeInFrames)(AAudioStream*, int32_t);
  int32_t (*stream_getSampleRate)(AAudioStream*);
  int32_t (*stream_getChannelCount)(AAudioStream*);
  int32_t (*stream_getBufferSizeInFrames)(AAudioStream*);
  aaudio_result_t (*stream_requestStart)(AAudioStream*);
  aaudio_result_t (*stream_requestPause)(AAudioStream*);
  aaudio_result_t (*stream_requestStop)(AAudioStream*);
  aaudio_result_t (*stream_close)(AAudioStream*);
};
const AAudioApi* aaudio_api() {
  static const AAudioApi* api = []() -> const AAudioApi* {
    void* lib = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return nullptr;
    static AAudioApi a;
    bool ok = true;
    auto sym = [&](const char* name, auto& slot) {
      slot = reinterpret_cast<std::decay_t<decltype(slot)>>(
          dlsym(lib, name));
      if (!slot) ok = false;
    };
    sym("AAudio_createStreamBuilder", a.createStreamBuilder);
    sym("AAudioStreamBuilder_setDirection", a.builder_setDirection);
    sym("AAudioStreamBuilder_setSampleRate", a.builder_setSampleRate);
    sym("AAudioStreamBuilder_setChannelCount", a.builder_setChannelCount);
    sym("AAudioStreamBuilder_setFormat", a.builder_setFormat);
    sym("AAudioStreamBuilder_setPerformanceMode",
        a.builder_setPerformanceMode);
    sym("AAudioStreamBuilder_setSharingMode", a.builder_setSharingMode);
    sym("AAudioStreamBuilder_setDataCallback", a.builder_setDataCallback);
    sym("AAudioStreamBuilder_setErrorCallback", a.builder_setErrorCallback);
    sym("AAudioStreamBuilder_openStream", a.builder_openStream);
    sym("AAudioStreamBuilder_delete", a.builder_delete);
    sym("AAudioStream_getFramesPerBurst", a.stream_getFramesPerBurst);
    sym("AAudioStream_setBufferSizeInFrames",
        a.stream_setBufferSizeInFrames);
    sym("AAudioStream_getSampleRate", a.stream_getSampleRate);
    sym("AAudioStream_getChannelCount", a.stream_getChannelCount);
    sym("AAudioStream_getBufferSizeInFrames",
        a.stream_getBufferSizeInFrames);
    sym("AAudioStream_requestStart", a.stream_requestStart);
    sym("AAudioStream_requestPause", a.stream_requestPause);
    sym("AAudioStream_requestStop", a.stream_requestStop);
    sym("AAudioStream_close", a.stream_close);
    return ok ? &a : nullptr;
  }();
  return api;
}
// AAudio data callback (real-time thread): drain ring, silence-fill
// and count any shortfall as underrun. No allocation, no logging here.
aaudio_data_callback_result_t data_cb(AAudioStream*, void*, void* audio_data,
                                      int32_t num_frames) {
  auto* out = static_cast<int16_t*>(audio_data);
  int got = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    // One clean pause is far less audible than many tiny ones.
    if (g_refill && g_count >= 1920) g_refill = false;  // 40ms
    if (!g_paused && !g_refill) {
      while (got < num_frames && g_count > 0) {
        out[got * 2] = g_ring[g_head * 2];
        out[got * 2 + 1] = g_ring[g_head * 2 + 1];
        g_head = (g_head + 1) % kCapFrames; --g_count; ++got;
      }
      if (got < num_frames) g_refill = true;
    }
    if (!g_paused && got < num_frames) {
      g_underrun += (uint64_t)(num_frames - got);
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
  const AAudioApi* aa = aaudio_api();
  if (!aa) {
    DMC5RT_LOG("dmc5rt", "[audio-v1] libaaudio.so unavailable "
                         "(API<26?); ring only, honest no-device");
    return false;
  }
  AAudioStreamBuilder* b = nullptr;
  if (aa->createStreamBuilder(&b) != AAUDIO_OK || !b) return false;
  aa->builder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
  aa->builder_setSampleRate(b, kAudioSampleRate);
  aa->builder_setChannelCount(b, kAudioChannels);
  aa->builder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  aa->builder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
  aa->builder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
  aa->builder_setDataCallback(b, data_cb, nullptr);
  aa->builder_setErrorCallback(b, error_cb, nullptr);
  aaudio_result_t r = aa->builder_openStream(b, &g_stream);
  aa->builder_delete(b);
  if (r != AAUDIO_OK || !g_stream) {
    g_stream = nullptr;
    DMC5RT_LOG("dmc5rt", "[audio-v1] AAudio open FAILED (honest no-device)");
    return false;
  }
  // ~4 bursts of headroom against callback jitter; exact burst is
  // device-reported, so this adapts instead of hard-coding frames.
  int32_t burst = aa->stream_getFramesPerBurst(g_stream);
  if (burst > 0) aa->stream_setBufferSizeInFrames(g_stream, burst * 4);
  g_device_open = true;
  char msg[192];
  std::snprintf(msg, sizeof msg,
      "[audio-v1] AAudio open rate=%d ch=%d burst=%d buffer=%d "
      "(audible output still needs Wwise gate + device proof)",
      aa->stream_getSampleRate(g_stream),
      aa->stream_getChannelCount(g_stream), burst,
      aa->stream_getBufferSizeInFrames(g_stream));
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
  if (!aaudio_api() || aaudio_api()->stream_requestStart(g_stream) != AAUDIO_OK) {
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
  if (g_stream && g_device_open && aaudio_api())
    aaudio_api()->stream_requestPause(g_stream);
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
  if (dead && aaudio_api()) aaudio_api()->stream_close(dead);
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_init && !g_stream) open_stream_locked();
  if (g_stream && g_device_open && aaudio_api())
    aaudio_api()->stream_requestStart(g_stream);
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
  if (stream && aaudio_api()) {  // outside g_mu: close waits for
    aaudio_api()->stream_requestStop(stream);  // the data callback,
    aaudio_api()->stream_close(stream);        // which needs g_mu
  }
#else
  std::lock_guard<std::mutex> lk(g_mu);
  g_init = false; g_paused = false; g_count = 0;
#endif
}
}  // namespace dmc5rt

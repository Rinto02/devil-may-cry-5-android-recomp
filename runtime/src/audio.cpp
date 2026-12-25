#include "dmc5rt/audio.h"
#include "dmc5rt/log.h"
#include <mutex>
#include <vector>
namespace dmc5rt {
namespace {
constexpr size_t kCapFrames = 48000;  // 1 s at 48 kHz
std::mutex g_mu;
std::vector<int16_t> g_ring(kCapFrames * 2);
size_t g_head = 0, g_count = 0;
uint64_t g_dropped = 0;
bool g_init = false;
}  // namespace
bool audio_init() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_head = g_count = 0; g_dropped = 0; g_init = true;
#if defined(__ANDROID__)
  DMC5RT_LOG("dmc5rt", "[audio-v1] ring ready, AAudio open pending Phase G device proof");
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
  int n = 0;
  while (n < max_frames && g_count > 0) {
    out[n * 2] = g_ring[g_head * 2]; out[n * 2 + 1] = g_ring[g_head * 2 + 1];
    g_head = (g_head + 1) % kCapFrames; --g_count; ++n;
  }
  return n;
}
size_t audio_buffered_frames() { std::lock_guard<std::mutex> lk(g_mu); return g_count; }
uint64_t audio_dropped_frames() { std::lock_guard<std::mutex> lk(g_mu); return g_dropped; }
void audio_shutdown() { std::lock_guard<std::mutex> lk(g_mu); g_init = false; g_count = 0; }
}  // namespace dmc5rt

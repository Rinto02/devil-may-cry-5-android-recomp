#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/com_bridge.h"
#if defined(__unix__) || defined(__ANDROID__)
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <dlfcn.h>
#include <map>
#include "dmc5rt/guest.h"
#include "dmc5rt/log.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/window.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_set>
#include <string>
#include <utility>
#include <vector>
// Present accounting (M2) + Phase F batch 3 COM interface prep.
// Objects: guest allocation [vtable][refcount u32][kind u32][device]
// [feature_level u32][flags u32][fullscreen u32][exception_mode u32]
// [swapchain desc 72B at +48]. Vtable slots are pseudo host addresses
// 0x7FF100000000+slot*16 registered as guest fns, so generated code
// calling through the vtable lands in com_dispatch with the slot index.
namespace dmc5rt {
static std::atomic<uint64_t> g_presents{0};
// Frame-cost profiler (60fps target, 2026-12-30 menu 8-43 pps):
// measured, not guessed. com_dispatch wall time (bridge+DXVK host
// call), Present subset, call counts; draw_probe prints per-frame
// deltas every 60 presents so next log names bridge vs guest/GPU.
static std::atomic<uint64_t> g_fc_bridge_ns{0},g_fc_present_ns{0},g_fc_host_ns{0},
    g_fc_com_calls{0},g_fc_ctx_calls{0};
// Freeze/FPS slot timing (2027-01-01 Nero closeup freeze, FPS14.5
// GPU76 draw319, log 56ac069 frame69.6ms bridge8.2 present0.1
// com10045/frame draw1205/frame): bridge total cannot name which
// slot eats the frame. Sampled per-context-slot ns (1/64, x64)
// printed top5 in frame_cost; hitch logger names >120ms present
// intervals. Logger first, no behaviour change.
static std::atomic<uint64_t> g_slot_ns[160];
// Call-kind counters (Idea batch 2027-01-02, 13,587 calls/frame
// flood): rate-limited print in draw_probe (every 60 presents),
// TLS-batched publish in com_dispatch, real bridge work only --
// dedupe-skipped setters counted separately, never as forwarded.
enum CallKind { CK_DRAW, CK_DISPATCH, CK_BIND, CK_SETTER, CK_ACTION,
                CK_PRESENT, CK_OTHER, CK_N };
static std::atomic<uint64_t> g_ck[CK_N];
static std::atomic<uint64_t> g_ck_dedupe_skipped{0};
static bool g_init = false;
bool dx11_init(void*) {
  g_init = true;
  DMC5RT_LOG("dmc5rt", "[dx11-vk-v3] COM prep + present accounting");
  return true;
}
void dx11_present() { if (g_init) g_presents++; }
void dx11_shutdown() { g_init = false; }
uint64_t dx11_present_count() { return g_presents.load(); }
// HUD FPS source (2027-01-02 audit): shell used to parse presents
// from the log, but milestone lines print only every 60 presents,
// so a 1s HUD tick showed 0 for seconds then a 60-spike -- user
// rightly called the meter fake. Export the live counter; shell
// dlsyms it from the loaded game lib and deltas it directly.
extern "C" uint64_t dmc5_present_count() { return g_presents.load(); }
static std::atomic<uint64_t> g_swapchains{0},g_devices{0},g_fatals{0},g_quits{0},g_destroys{0},g_exits{0};
static std::atomic<uint64_t> g_getbuffer{0},g_rtv{0},g_dsv{0},g_shader{0},g_buffer{0},g_texture{0},g_view{0},g_state{0},g_create_fail{0},g_draw{0},g_dispatch{0},g_clear{0};
static std::atomic<uint64_t> g_rtv_bb{0},g_compile_dxbc{0},g_compile_fail{0},g_shader_bytes{0};
static std::atomic<uint64_t> g_input_layout{0},g_om_rt{0},g_viewport{0},g_ia_layout{0},g_flush{0};
// Backbuffer identity (2026-12-29 run_2_lxpp: presents=13324
// shader=3650 draw=365496 sound audible, screen black, rtv_bb=0
// post_rtv=0 whole run). rtv_bb only ever counted in the FAKE
// CreateRenderTargetView path, so the bridge log could not prove
// whether the final frame ever binds/copies to the swapchain
// backbuffer or draws only offscreen. Track identity in the
// bridge: GetBuffer wrap field224=1, RTV created from it gets
// field224=2, OM bind / Copy / Resolve / Clear touching either
// counts + first_* log. Device 47cc1c5/54fbc4b proved bb_bind
// every frame (bb_bind=374 at presents=3120, bb_clear=presents,
// bb_copy=0, bb_blit=0): guest DOES write the backbuffer, so
// black is downstream -- composite output black or presenter/
// surface. The last-RT GetResource/Release tracking + blit
// fallback added here never fired (bb_blit=0) but put extra COM
// calls + a mutex on the render thread, and both runs after it
// crashed at presents~3120 in 0x1424c79c0 (stable 8a5e9f8 ran
// presents=13324 draw=365496 sound, black only). Removed
// 2026-12-29 to restore stable timing; decisive black logger is
// now a rare backbuffer pixel readback (bb_pixel) after the
// loading transition, no per-bind host calls.
static std::atomic<uint64_t> g_bb_bind{0},g_bb_copy{0},g_bb_clear{0},
    g_bb_blit{0},g_frames_no_bb{0},g_present_occluded{0};
static std::atomic<bool> g_bb_touched_frame{false};
static std::atomic<void*> g_bb_host{nullptr};
static std::atomic<uint64_t> g_bb_ctx_guest{0};
static std::atomic<uint64_t> g_bb_pixel_samples{0};
static std::atomic<uint64_t> g_last_present_draw{0};
// Post-backbuffer-RTV sequence trace: device proof rtv_bb=1 shader=0
// presents=0, then Wwise Term -- what runs between RTV_BB and Term
// was invisible (context setup slots are silent S_OK no-ops, COM
// name log caps at 2 per kind+slot). Ring arms at first rtv_bb,
// records every COM call with result; first 64 print live, full
// ring dumps at fault via recomp_dump_post_rtv (harness dlsym).
struct PostRtv { uint64_t seq; uint32_t kind; int slot; uint64_t rdx,r8,r9,rax; char name[40]; };
static std::mutex g_post_hist_m;
static std::map<uint64_t,std::pair<std::string,uint64_t>> g_post_hist;
static PostRtv g_post_rtv[128]; static std::atomic<uint64_t> g_post_rtv_n{0};
static std::atomic<bool> g_post_rtv_armed{false};
void post_rtv_note(const char* name, uint32_t kind, int slot,
                   uint64_t rdx, uint64_t r8, uint64_t r9, uint64_t rax) {
  if (!g_post_rtv_armed.load()) return;
  // Gate trace only: armed forever it took a mutex + map + snprintf
  // on EVERY COM call for the whole session (frame-cost audit
  // 2026-12-30). Once drawing is proven past loading, disarm.
  if (g_draw.load() && dx11_present_count() > 1200) {
    g_post_rtv_armed.store(false);
    std::fprintf(stderr,
        "checkpoint post_rtv disarmed presents=%llu draw=%llu\n",
        (unsigned long long)dx11_present_count(),
        (unsigned long long)g_draw.load());
    return;
  }
  uint64_t n = g_post_rtv_n++;
  PostRtv& e = g_post_rtv[n % 128];
  e.seq=n; e.kind=kind; e.slot=slot; e.rdx=rdx; e.r8=r8; e.r9=r9; e.rax=rax;
  std::snprintf(e.name,sizeof e.name,"%s",name?name:"?");
  { std::lock_guard<std::mutex> lk(g_post_hist_m);
    auto& h = g_post_hist[((uint64_t)kind<<32)|(uint32_t)slot];
    if (h.second==0) h.first=e.name; h.second++; }
  if (n < 64)
    std::fprintf(stderr,"checkpoint post_rtv seq=%llu kind=%u slot=%d name=%s rdx=0x%llx r8=0x%llx r9=0x%llx rax=0x%llx\n",
      (unsigned long long)n,kind,slot,e.name,(unsigned long long)rdx,
      (unsigned long long)r8,(unsigned long long)r9,(unsigned long long)rax);
}
// COM failure ring: shader=0 gate (device 2026-12-27 destroy_window
// post_rtv=132236 shader=0 presents=0) -- a failed COM call before
// shader creation is invisible in milestone counters. Record every
// negative-HRESULT COM result (name/kind/slot/args/hr), dump at
// destroy/fault so one run names the failing call, not 132k successes.
struct ComFail { uint64_t seq; uint32_t kind; int slot; uint64_t rdx,r8,r9,rax; char name[40]; };
static ComFail g_com_fail[64]; static std::atomic<uint64_t> g_com_fail_n{0};
void com_fail_note(const char* name, uint32_t kind, int slot,
                          uint64_t rdx, uint64_t r8, uint64_t r9, uint64_t rax) {
  if (!((uint32_t)rax & 0x80000000u)) return;  // HRESULT failure only
  uint64_t n = g_com_fail_n++;
  ComFail& e = g_com_fail[n % 64];
  e.seq=n; e.kind=kind; e.slot=slot; e.rdx=rdx; e.r8=r8; e.r9=r9; e.rax=rax;
  std::snprintf(e.name,sizeof e.name,"%s",name?name:"?");
}
extern "C" void recomp_dump_com_fails() {
  uint64_t n=g_com_fail_n.load();
  std::fprintf(stderr,"checkpoint com_fail_summary total=%llu\n",(unsigned long long)n);
  uint64_t from = n>64?n-64:0;
  for(uint64_t i=from;i<n;i++){ const ComFail& e=g_com_fail[i%64];
    std::fprintf(stderr,"checkpoint com_fail seq=%llu kind=%u slot=%d name=%s rdx=0x%llx r8=0x%llx r9=0x%llx hr=0x%llx\n",
      (unsigned long long)e.seq,e.kind,e.slot,e.name,(unsigned long long)e.rdx,
      (unsigned long long)e.r8,(unsigned long long)e.r9,(unsigned long long)e.rax); }
}
extern "C" void recomp_dump_post_rtv() {
  uint64_t n=g_post_rtv_n.load(); if(!n) return;
  uint64_t from = n>48?n-48:0;  // tail-readable: last 48, histogram has totals
  for(uint64_t i=from;i<n;i++){ const PostRtv& e=g_post_rtv[i%128];
    std::fprintf(stderr,"checkpoint post_rtv_dump seq=%llu kind=%u slot=%d name=%s rdx=0x%llx r8=0x%llx r9=0x%llx rax=0x%llx\n",
      (unsigned long long)e.seq,e.kind,e.slot,e.name,(unsigned long long)e.rdx,
      (unsigned long long)e.r8,(unsigned long long)e.r9,(unsigned long long)e.rax); }
}
extern "C" __attribute__((weak)) void recomp_dump_opens();
extern "C" __attribute__((weak)) void recomp_dump_shutdown();
extern "C" __attribute__((weak)) void recomp_dump_audio_attempts();
void gate_dump(const char* why) {
  // com_fails=0 + destroy + shader=0 (device 2026-12-27): guest
  // shutdown is NOT a negative-HRESULT COM call. One dump must now
  // name: what the 132k post-RTV COM calls actually were
  // (histogram), the last 48, failed/relevant file opens (shader
  // pak load), shutdown events and audio attempts.
  std::fprintf(stderr,"checkpoint gate_dump why=%s post_rtv=%llu com_fails=%llu\n",
    why?why:"?",(unsigned long long)g_post_rtv_n.load(),
    (unsigned long long)g_com_fail_n.load());
  wwise_gate("shutdown", (std::string("gate_dump ") + (why?why:"?")).c_str(),
             g_com_fail_n.load());
  { std::lock_guard<std::mutex> lk(g_post_hist_m);
    std::vector<std::pair<uint64_t,std::string>> v;
    for (auto& kv : g_post_hist) v.emplace_back(kv.second.second, kv.second.first);
    std::sort(v.begin(), v.end(), std::greater<>());
    for (size_t i=0;i<v.size() && i<16;i++)
      std::fprintf(stderr,"checkpoint post_rtv_hist name=%s count=%llu\n",
        v[i].second.c_str(),(unsigned long long)v[i].first); }
  recomp_dump_com_fails();
  recomp_dump_post_rtv();
  if (recomp_dump_opens) recomp_dump_opens();
  if (recomp_dump_shutdown) recomp_dump_shutdown();
  if (recomp_dump_audio_attempts) recomp_dump_audio_attempts();
  std::fflush(stderr);
}
void milestone_print(const char* why);
void milestone_note(const char* why){
  std::string w=why?why:"";
  if(w.rfind("swapchain",0)==0)g_swapchains++; else if(w.rfind("device",0)==0)g_devices++;
  else if(w.rfind("fatal",0)==0)g_fatals++; else if(w.rfind("quit",0)==0)g_quits++;
  else if(w.rfind("destroy",0)==0)g_destroys++; else if(w.rfind("exit",0)==0)g_exits++;
  else if(w=="getbuffer")g_getbuffer++; else if(w=="rtv")g_rtv++;
  else if(w=="dsv")g_dsv++; else if(w=="shader")g_shader++;
  else if(w=="buffer")g_buffer++; else if(w=="texture")g_texture++;
  else if(w=="view")g_view++; else if(w=="state")g_state++;
  else if(w=="create_fail")g_create_fail++; else if(w=="draw")g_draw++; else if(w=="dispatch")g_dispatch++;
  else if(w=="clear")g_clear++; else if(w=="rtv_bb")g_rtv_bb++;
  else if(w=="compile_dxbc")g_compile_dxbc++; else if(w=="compile_fail")g_compile_fail++;
  else if(w=="input_layout")g_input_layout++; else if(w=="om_rt")g_om_rt++;
  else if(w=="viewport")g_viewport++; else if(w=="ia_layout")g_ia_layout++;
  else if(w=="flush")g_flush++;
  milestone_print(why);
}
void milestone_print(const char* why){
  std::fprintf(stderr,"checkpoint milestone_summary why=%s devices=%llu swapchains=%llu presents=%llu getbuffer=%llu rtv=%llu dsv=%llu shader=%llu buffer=%llu texture=%llu view=%llu state=%llu create_fail=%llu draw=%llu dispatch=%llu clear=%llu rtv_bb=%llu compile_dxbc=%llu compile_fail=%llu shader_bytes=%llu input_layout=%llu om_rt=%llu viewport=%llu ia_layout=%llu flush=%llu post_rtv=%llu fatals=%llu quits=%llu destroys=%llu exits=%llu\n",why,
   (unsigned long long)g_devices.load(),(unsigned long long)g_swapchains.load(),(unsigned long long)g_presents.load(),
   (unsigned long long)g_getbuffer.load(),(unsigned long long)g_rtv.load(),(unsigned long long)g_dsv.load(),
   (unsigned long long)g_shader.load(),(unsigned long long)g_buffer.load(),(unsigned long long)g_texture.load(),
   (unsigned long long)g_view.load(),(unsigned long long)g_state.load(),(unsigned long long)g_create_fail.load(),
   (unsigned long long)g_draw.load(),(unsigned long long)g_dispatch.load(),(unsigned long long)g_clear.load(),
   (unsigned long long)g_rtv_bb.load(),(unsigned long long)g_compile_dxbc.load(),(unsigned long long)g_compile_fail.load(),(unsigned long long)g_shader_bytes.load(),
   (unsigned long long)g_input_layout.load(),(unsigned long long)g_om_rt.load(),(unsigned long long)g_viewport.load(),(unsigned long long)g_ia_layout.load(),(unsigned long long)g_flush.load(),(unsigned long long)g_post_rtv_n.load(),
   (unsigned long long)g_fatals.load(),(unsigned long long)g_quits.load(),(unsigned long long)g_destroys.load(),(unsigned long long)g_exits.load());
}

namespace {
constexpr uint32_t kSOk = 0, kEFail = 0x80004005u, kENotImpl = 0x80004001u,
                   kEInvalidArg = 0x80070057u, kENoInterface = 0x80004002u,
                   kDxgiNotFound = 0x887A0002u, kDxgiUnsupported = 0x887A0004u;
enum Kind : uint32_t { kDead = 0, kFactory, kAdapter, kSwapChain, kDevice, kContext, kChild, kDxgiDevice, kBlob, kMultithread, kDebug, kOutput };
// Draw-path fault logger (2026-12-29, run.log_0_177r: presents=540
// shader=2096 draw=0 at up=20s, reads still advancing). Before this
// the log could not distinguish "still loading, guest has not bound
// anything yet" from "binding/draw broken": bridge_com prints only
// the first call per slot and milestone counters have no delta or
// missing-prerequisite list. Track every context slot + which draw
// prerequisites have EVER been set with a non-null value, and print
// a draw_probe line every 60 presents naming the phase and exactly
// what is still missing. Logger first; no behaviour change.
static std::atomic<uint64_t> g_ctx_slot[160];
static std::atomic<uint64_t> g_vs_set{0},g_ps_set{0},g_ia_vb{0},g_ia_ib{0},g_ia_topo{0};
static std::atomic<uint64_t> g_sync_override{0};
static std::atomic<int> g_last_ctx_slot{-1};
const char* com_slot_name(uint32_t kind, int slot);
void draw_probe_print() {
  static uint64_t last_shader=0,last_texture=0,last_buffer=0,last_view=0,last_layout=0;
  uint64_t sh=g_shader.load(),tx=g_texture.load(),bf=g_buffer.load(),
           vw=g_view.load(),il=g_input_layout.load();
  uint64_t dsh=sh-last_shader,dtx=tx-last_texture,dbf=bf-last_buffer,
           dvw=vw-last_view,dil=il-last_layout;
  last_shader=sh;last_texture=tx;last_buffer=bf;last_view=vw;last_layout=il;
  bool loading = (dsh+dtx+dbf+dvw+dil)>0;
  // One zero-delta interval is not a stall: device 2026-12-29
  // presents=480 read loading_stalled_no_bind, presents=540 then
  // loaded 10 textures and crashed sig11 -- the single-interval
  // label sent the hunt after a stall that never existed. Require
  // 3 consecutive zero intervals (~3s at 60fps present) before
  // calling it stalled; until then it is loading_no_bind_yet.
  static int zero_intervals = 0;
  zero_intervals = loading ? 0 : zero_intervals + 1;
  // Shader count plateau != shader build stuck (2026-12-30:
  // shader=3650 from presents~3900 while draw/presents kept
  // rising at the save/network dialog). Name it once so the
  // next log proves prewarm done and the gate is transition.
  static bool shader_done_logged = false;
  if (!shader_done_logged && g_draw.load() && dsh == 0 &&
      zero_intervals >= 3) {
    shader_done_logged = true;
    std::fprintf(stderr,
        "checkpoint shader_prewarm_done shader=%llu presents=%llu "
        "draw=%llu gate=transition_not_shader\n",
        (unsigned long long)sh,
        (unsigned long long)dx11_present_count(),
        (unsigned long long)g_draw.load());
  }
  const char* phase = g_draw.load() ? "drawing"
    : (g_om_rt.load()||g_viewport.load()) ? "binding_started"
    : loading ? "loading_progressing"
    : zero_intervals >= 3 ? "loading_stalled_no_bind"
                          : "loading_no_bind_yet";
  std::string missing;
  auto miss=[&](bool ok,const char* n){ if(!ok){ if(!missing.empty())missing+=","; missing+=n; } };
  miss(g_om_rt.load(),"om_rt"); miss(g_viewport.load(),"viewport");
  miss(g_ia_layout.load(),"ia_layout"); miss(g_vs_set.load(),"vs");
  miss(g_ps_set.load(),"ps"); miss(g_ia_vb.load(),"ia_vb");
  miss(g_ia_topo.load(),"ia_topology");
  // Top context calls cumulative: names what the guest IS doing
  // (clear/copy/compute) while draw prerequisites are missing.
  std::vector<std::pair<uint64_t,int>> top;
  for(int i=3;i<160;i++){ uint64_t n=g_ctx_slot[i].load(); if(n) top.emplace_back(n,i); }
  std::sort(top.begin(),top.end(),std::greater<>());
  std::string tops;
  for(size_t i=0;i<top.size()&&i<5;i++){
    if(i)tops+=",";
    tops+=com_slot_name(5,top[i].second); tops+=":";
    tops+=std::to_string(top[i].first);
  }
  int last=g_last_ctx_slot.load();
  // Rate logger (2026-12-29 run_3: presents=1440 shader=2474 draw=0,
  // still loading_progressing, no crash -- prev run crashed sig11 at
  // presents~540, this run passed it). Guest Present sync=1 + DXVK
  // reported refresh 60Hz enabled a 60 FPS limiter, so loading
  // batches tied to the frame tick ran at 60/s on a 120Hz panel.
  // interval_ms/shader_per_sec prove whether lifting sync during
  // loading actually speeds loading or just spins clear faster.
  static auto first_t = std::chrono::steady_clock::now();
  static auto last_t = first_t;
  auto now_t = std::chrono::steady_clock::now();
  // Elapsed since first probe: run_1 exported at presents=2280
  // (~13s of presents, heartbeat up=20s) before the prev FATAL
  // point presents=2580 -- without elapsed in the probe line the
  // wait was guesswork. presents_per_sec proves frame-tied rate.
  uint64_t elapsed_ms = (uint64_t)std::chrono::duration_cast<
      std::chrono::milliseconds>(now_t - first_t).count();
  uint64_t interval_ms = (uint64_t)std::chrono::duration_cast<
      std::chrono::milliseconds>(now_t - last_t).count();
  last_t = now_t;
  uint64_t shader_per_sec = interval_ms ? dsh * 1000 / interval_ms : 0;
  std::fprintf(stderr,
    "checkpoint draw_probe presents=%llu phase=%s zero_intervals=%d draw=%llu dispatch=%llu "
    "elapsed_ms=%llu interval_ms=%llu presents_per_sec=%llu shader_per_sec=%llu sync_override=%llu "
    "d_shader=%llu d_texture=%llu d_buffer=%llu d_view=%llu d_layout=%llu "
    "om_rt=%llu viewport=%llu ia_layout=%llu vs=%llu ps=%llu ia_vb=%llu "
    "ia_ib=%llu ia_topo=%llu missing=%s last_ctx=%s top_ctx=%s "
    "bb_rtv=%llu bb_bind=%llu bb_copy=%llu bb_clear=%llu bb_blit=%llu frames_no_bb=%llu present_occluded=%llu\n",
    (unsigned long long)dx11_present_count(),phase,zero_intervals,
    (unsigned long long)g_draw.load(),(unsigned long long)g_dispatch.load(),
    (unsigned long long)elapsed_ms,(unsigned long long)interval_ms,
    (unsigned long long)(interval_ms ? 60000 / interval_ms : 0),
    (unsigned long long)shader_per_sec,
    (unsigned long long)g_sync_override.load(),
    (unsigned long long)dsh,(unsigned long long)dtx,(unsigned long long)dbf,
    (unsigned long long)dvw,(unsigned long long)dil,
    (unsigned long long)g_om_rt.load(),(unsigned long long)g_viewport.load(),
    (unsigned long long)g_ia_layout.load(),(unsigned long long)g_vs_set.load(),
    (unsigned long long)g_ps_set.load(),(unsigned long long)g_ia_vb.load(),
    (unsigned long long)g_ia_ib.load(),(unsigned long long)g_ia_topo.load(),
    missing.empty()?"none":missing.c_str(),
    last>=0?com_slot_name(5,last):"none",tops.c_str(),
    (unsigned long long)g_rtv_bb.load(),
    (unsigned long long)g_bb_bind.load(),
    (unsigned long long)g_bb_copy.load(),
    (unsigned long long)g_bb_clear.load(),
    (unsigned long long)g_bb_blit.load(),
    (unsigned long long)g_frames_no_bb.load(),
    (unsigned long long)g_present_occluded.load());
  { // frame_cost: bridge_ms/frame vs frame_ms separates our COM
    // bridge+DXVK host-call cost from guest recomp/GPU wait.
    static uint64_t last_bridge=0,last_present=0,last_com=0,last_ctx=0,
                    last_draw=0,last_disp=0,last_host=0;
    uint64_t b=g_fc_bridge_ns.load(),pr=g_fc_present_ns.load(),
             ho=g_fc_host_ns.load(),
             cm=g_fc_com_calls.load(),cx=g_fc_ctx_calls.load(),
             dr=g_draw.load(),di=g_dispatch.load();
    double frames=60.0;
    std::fprintf(stderr,
      "checkpoint frame_cost presents=%llu fps=%.1f frame_ms=%.2f "
      "bridge_ms_per_frame=%.2f host_ms_per_frame=%.2f overhead_ms_per_frame=%.2f present_ms_per_frame=%.2f "
      "com_calls_per_frame=%.1f ctx_calls_per_frame=%.1f "
      "draw_per_frame=%.1f dispatch_per_frame=%.1f target_fps=60\n",
      (unsigned long long)dx11_present_count(),
      interval_ms?60000.0/(double)interval_ms:0,
      interval_ms?(double)interval_ms/60.0:0,
      (double)(b-last_bridge)/1e6/frames,
      (double)(ho-last_host)/1e6/frames,
      ((double)(b-last_bridge)-(double)(ho-last_host))/1e6/frames,
      (double)(pr-last_present)/1e6/frames,
      (double)(cm-last_com)/frames,(double)(cx-last_ctx)/frames,
      (double)(dr-last_draw)/frames,(double)(di-last_disp)/frames);
    uint64_t last_com_before=last_com;
    last_bridge=b;last_present=pr;last_com=cm;last_ctx=cx;last_host=ho;
    last_draw=dr;last_disp=di;
    static uint64_t last_slot_ns[160] = {};
    std::vector<std::pair<uint64_t,int>> st;
    for(int i=3;i<160;i++){uint64_t cur=g_slot_ns[i].load();
      uint64_t d=cur-last_slot_ns[i]; last_slot_ns[i]=cur;
      if(d) st.emplace_back(d,i);}
    std::sort(st.begin(),st.end(),std::greater<>());
    std::string tops;
    for(size_t i=0;i<st.size()&&i<5;i++){ if(i)tops+=",";
      tops+=com_slot_name(5,st[i].second); tops+=":";
      char buf[32]; std::snprintf(buf,sizeof buf,"%.2fms",
        (double)st[i].first/1e6/frames); tops+=buf; }
    std::fprintf(stderr,
      "checkpoint frame_slots presents=%llu top=%s\n",
      (unsigned long long)dx11_present_count(),
      tops.empty()?"none":tops.c_str());
    static uint64_t last_ck[CK_N] = {}, last_skip = 0;
    uint64_t ck[CK_N], skip = g_ck_dedupe_skipped.load();
    for (int i = 0; i < CK_N; i++) ck[i] = g_ck[i].load();
    auto pf = [&](int i){ return (double)(ck[i]-last_ck[i])/frames; };
    std::fprintf(stderr,
      "checkpoint frame_kinds presents=%llu frame_ms=%.2f "
      "draw=%.1f dispatch=%.1f bind=%.1f setter=%.1f action=%.1f "
      "present=%.1f other=%.1f dedupe_skipped=%.1f real_per_frame=%.1f\n",
      (unsigned long long)dx11_present_count(),
      interval_ms?(double)interval_ms/60.0:0,
      pf(CK_DRAW), pf(CK_DISPATCH), pf(CK_BIND), pf(CK_SETTER),
      pf(CK_ACTION), pf(CK_PRESENT), pf(CK_OTHER),
      (double)(skip-last_skip)/frames,
      (double)((cm-last_com_before)-(skip-last_skip))/frames);
    for (int i = 0; i < CK_N; i++) last_ck[i] = ck[i];
    last_skip = skip;
  }
}
constexpr uint64_t kComBase = 0x7FF100000000ull;
constexpr int kSlots = 160;

uint64_t alloc_guest(GuestCtx& c, uint64_t size) {
  if (!size) return 0;
  return guest_alloc(c, (size_t)size);
}
uint32_t field32(GuestCtx& c, uint64_t obj, uint64_t off) {
  uint32_t v = 0; guest_read(c, obj + off, v); return v;
}
void set_field32(GuestCtx& c, uint64_t obj, uint64_t off, uint32_t v) {
  guest_write(c, obj + off, v);
}
uint64_t make_object(GuestCtx& c, Kind kind) {
  uint64_t vt = alloc_guest(c, kSlots * 8);
  uint64_t obj = alloc_guest(c, 512);  // slack past desc@+48
  if (!vt || !obj) return 0;
  for (int i = 0; i < kSlots; i++)
    guest_write(c, vt + i * 8, kComBase + (uint64_t)i * 16);
  guest_write(c, obj, vt);
  set_field32(c, obj, 8, 1);          // refcount
  set_field32(c, obj, 12, kind);
  uint64_t back = 0; guest_read(c, obj, back);
  if (back != vt) {  // never hand the guest a null-vtable object
    std::fprintf(stderr,
        "checkpoint d3d11 make_object FAIL kind=%u obj=0x%llx vt=0x%llx back=0x%llx\n",
        kind, (unsigned long long)obj, (unsigned long long)vt,
        (unsigned long long)back);
    return 0;
  }
  return obj;
}
uint32_t add_ref(GuestCtx& c, uint64_t obj) {
  uint32_t r = field32(c, obj, 8) + 1;
  set_field32(c, obj, 8, r);
  return r;
}
struct Guid { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
bool guid_eq(const Guid& a, const Guid& b) { return std::memcmp(&a, &b, 16) == 0; }
const Guid kIidUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidFactory{0x7b7166ec, 0x21c7, 0x44ae, {0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69}};
const Guid kIidFactory1{0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
const Guid kIidAdapter{0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};
const Guid kIidAdapter1{0x29038f61, 0x3839, 0x4626, {0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05}};
const Guid kIidSwapChain{0x310d36a0, 0xd2e7, 0x4c0a, {0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a}};
const Guid kIidDevice{0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
const Guid kIidContext{0xc0bfa96c, 0xe089, 0x44fb, {0x8e, 0xaf, 0x26, 0xf8, 0x79, 0x61, 0x90, 0xda}};
const Guid kIidDxgiObject{0xaec22fb8, 0x76f3, 0x4639, {0x9b, 0xe0, 0x28, 0xeb, 0x43, 0xa6, 0x7a, 0x2e}};
const Guid kIidDxgiDevice{0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
const Guid kIidFactory2{0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
const Guid kIidAdapter2{0x0aa1ae0a, 0xfa0e, 0x4b84, {0x86, 0x44, 0xe0, 0x5f, 0xf8, 0xe5, 0xac, 0xb5}};
const Guid kIidSwapChain1{0x790a45f7, 0x0d42, 0x4876, {0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa}};
const Guid kIidDevice1{0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}};
const Guid kIidBlob{0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};
// Whole interface families (device QI IDXGIDevice1 77db970f-6276-48ba
// returned E_NOINTERFACE -> guest FatalAppExitW after d3d11_create OK).
// Vtables are slot-indexed thunks, so a newer interface is the same
// object with extra slots dispatched in com_dispatch by kind+slot.
const Guid kIidDxgiDevice1{0x77db970f, 0x6276, 0x48ba, {0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c}};
const Guid kIidDxgiDevice2{0x05008617, 0xfbfd, 0x4051, {0xa7, 0x90, 0x14, 0x48, 0x84, 0xb4, 0xf6, 0xa9}};
const Guid kIidDxgiDevice3{0x6007896c, 0x3244, 0x4afd, {0xbf, 0x18, 0xa6, 0xd3, 0xbe, 0xda, 0x50, 0x23}};
const Guid kIidDxgiDevice4{0x95b4f95f, 0xd8da, 0x4ca4, {0x9e, 0xe6, 0x3b, 0x76, 0xd5, 0x96, 0x8a, 0x10}};
const Guid kIidDevice2{0x9d06dffa, 0xd1e5, 0x4d07, {0x83, 0xa8, 0x1b, 0xb1, 0x23, 0xf2, 0xf8, 0x41}};
const Guid kIidDevice3{0xa05c8c37, 0xd2c6, 0x4732, {0xb3, 0xa0, 0x9c, 0xe0, 0xb0, 0xdc, 0x9a, 0xe6}};
const Guid kIidDevice4{0x8992ab71, 0x02e6, 0x4b8d, {0xba, 0x48, 0xb0, 0x56, 0xdc, 0xda, 0x42, 0xc4}};
const Guid kIidDevice5{0x8ffde202, 0xa0e7, 0x45df, {0x9e, 0x01, 0xe8, 0x37, 0x80, 0x1b, 0x5e, 0xa0}};
const Guid kIidContext1{0xbbb2c6fa, 0xb5fb, 0x4082, {0x8e, 0x6b, 0x38, 0x8b, 0x8c, 0xfa, 0x90, 0xe1}};
const Guid kIidContext2{0x420d5b32, 0xb90c, 0x4da4, {0xbe, 0xf0, 0x35, 0x9f, 0x6a, 0x24, 0xa8, 0x3a}};
const Guid kIidContext3{0xb4e3c01d, 0xe79e, 0x4637, {0x91, 0xb2, 0x51, 0x0e, 0x9f, 0x4c, 0x9b, 0x8f}};
const Guid kIidContext4{0x917600da, 0xf58c, 0x4c33, {0x98, 0xd8, 0x3e, 0x15, 0xb3, 0x90, 0xfa, 0x24}};
const Guid kIidSwapChain2{0xa8be2ac4, 0x199f, 0x4946, {0xb3, 0x31, 0x79, 0x59, 0x9f, 0xb9, 0x8d, 0xe7}};
const Guid kIidSwapChain3{0x94d99bdb, 0xf1f8, 0x4ab0, {0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1}};
const Guid kIidSwapChain4{0x3d585d5a, 0xbd4a, 0x489e, {0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb}};
const Guid kIidFactory3{0x25483823, 0xcd46, 0x4c7d, {0x86, 0xca, 0x47, 0xaa, 0x95, 0xb8, 0x37, 0xbd}};
const Guid kIidFactory4{0x1bc6ea02, 0xef36, 0x464f, {0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a}};
const Guid kIidFactory5{0x7632e1f5, 0xee65, 0x4dca, {0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d}};
const Guid kIidFactory6{0xc1b6694f, 0xff09, 0x44a9, {0xb0, 0x3c, 0x77, 0x90, 0x0a, 0x0a, 0x1d, 0x17}};
const Guid kIidFactory7{0xa4966eed, 0x76db, 0x44da, {0x84, 0xc1, 0xee, 0x9a, 0x7a, 0xfb, 0x20, 0xa8}};
const Guid kIidAdapter3{0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}};
const Guid kIidAdapter4{0x3c8d99d1, 0x4fbf, 0x4181, {0xa8, 0x2c, 0xaf, 0x66, 0xbf, 0x7b, 0xd2, 0x4e}};
const Guid kIidMultithread{0x9b7e4e00, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
const Guid kIidDxgiDebug{0x119e7452, 0xde9e, 0x40fe, {0x88, 0x06, 0x88, 0xf9, 0x0c, 0x12, 0xb4, 0x41}};
const Guid kIidDxgiDebug1{0xc5a05f0c, 0x16f2, 0x4adf, {0x9f, 0x4d, 0xa8, 0xc4, 0xd5, 0x8a, 0xc5, 0x50}};
const Guid kIidDxgiInfoQueue{0xd67441c7, 0x672a, 0x476f, {0x9e, 0x82, 0xcd, 0x55, 0xb4, 0x49, 0x49, 0xce}};
const Guid kIidD3d11Debug{0x79cf2233, 0x7536, 0x4948, {0x9d, 0x36, 0x1e, 0x46, 0x92, 0xdc, 0x57, 0x60}};
const Guid kIidD3d11InfoQueue{0x6543dbb6, 0x1b48, 0x42f5, {0xab, 0x82, 0x97, 0xb0, 0xbb, 0xef, 0xd0, 0x3e}};
const Guid kIidDxgiDeviceSubObject{0x3d3e0379, 0xf9de, 0x4d58, {0xbb, 0x6c, 0x18, 0xd6, 0x29, 0x92, 0xf1, 0xa6}};
const Guid kIidFactoryMedia{0x68685066, 0xfc4d, 0x4c6d, {0x92, 0x50, 0xd6, 0x36, 0x0b, 0xbd, 0x9c, 0x2c}};
const Guid kIidOutput{0xae02eedb, 0xc735, 0x4690, {0x8c, 0x52, 0x5a, 0x8d, 0xc2, 0x02, 0x13, 0xaa}};
const Guid kIidOutput1{0x00cddea8, 0x939b, 0x4b83, {0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc}};
const Guid kIidOutput2{0x7ed4a8b5, 0x9ac2, 0x4b2c, {0xb9, 0x0e, 0x9a, 0x2a, 0x31, 0x6b, 0x4e, 0x93}};
const Guid kIidOutput3{0xed64e9d5, 0x2e4c, 0x4b30, {0x9b, 0x56, 0x0f, 0x0f, 0x3c, 0x2d, 0x90, 0x8d}};
const Guid kIidOutput4{0xdc7dca35, 0x2196, 0x414d, {0x9f, 0x53, 0x61, 0x78, 0x84, 0x03, 0x2a, 0x60}};
const Guid kIidOutput5{0xa9f697a3, 0x9ba8, 0x4a03, {0xa2, 0x45, 0x6b, 0x4e, 0x01, 0x5e, 0x35, 0x3e}};
const Guid kIidOutput6{0x068346e8, 0xaaec, 0x4b84, {0xad, 0x7d, 0x13, 0x7f, 0x51, 0x6f, 0x77, 0xa1}};
const Guid kIidTexture2D{0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
const Guid kIidDxgiSurface{0xcafcb56c, 0x6ac3, 0x4889, {0xbf, 0x47, 0x9e, 0x23, 0xbb, 0xd2, 0x60, 0xec}};
bool iid_in(const Guid& g, std::initializer_list<Guid> list) {
  for (const Guid& x : list) if (guid_eq(g, x)) return true;
  return false;
}
bool is_dxgi_device_iid(const Guid& g) {
  return iid_in(g, {kIidDxgiDevice, kIidDxgiDevice1, kIidDxgiDevice2,
                    kIidDxgiDevice3, kIidDxgiDevice4});
}
bool is_d3d11_device_iid(const Guid& g) {
  return iid_in(g, {kIidDevice, kIidDevice1, kIidDevice2, kIidDevice3,
                    kIidDevice4, kIidDevice5});
}
bool is_factory_iid(const Guid& g) {
  return iid_in(g, {kIidFactory, kIidFactory1, kIidFactory2, kIidFactory3,
                    kIidFactory4, kIidFactory5, kIidFactory6, kIidFactory7,
                    kIidFactoryMedia});
}
bool is_adapter_iid(const Guid& g) {
  return iid_in(g, {kIidAdapter, kIidAdapter1, kIidAdapter2, kIidAdapter3,
                    kIidAdapter4});
}
bool is_output_iid(const Guid& g) {
  return iid_in(g, {kIidOutput, kIidOutput1, kIidOutput2, kIidOutput3,
                    kIidOutput4, kIidOutput5, kIidOutput6});
}
// Guarded COM out-pointer write: a bad pp/desc pointer (null-page
// offset, enum misrouted as pointer) logs and fails instead of
// faulting the host process inside the shim.
bool write_out(GuestCtx& c, uint64_t addr, uint64_t val, const char* what) {
  if (!guest_range(c, addr, 8)) {
    std::fprintf(stderr, "checkpoint d3d11 bad out-ptr %s addr=0x%llx\n",
                 what, (unsigned long long)addr);
    return false;
  }
  return guest_write(c, addr, val);
}
void log_iid(const char* what, Kind kind, const Guid& g) {
  std::fprintf(stderr,
      "checkpoint d3d11 QI %s kind=%u iid=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
      what, kind, g.d1, g.d2, g.d3, g.d4[0], g.d4[1], g.d4[2], g.d4[3],
      g.d4[4], g.d4[5], g.d4[6], g.d4[7]);
}
bool iid_allowed(Kind kind, const Guid& g) {
  if (guid_eq(g, kIidUnknown)) return true;
  switch (kind) {
    case kFactory:
      return iid_in(g, {kIidFactory, kIidFactory1, kIidFactory2, kIidFactory3,
                        kIidFactory4, kIidFactory5, kIidFactory6, kIidFactory7,
                        kIidFactoryMedia, kIidDxgiObject});
    case kAdapter:
      return iid_in(g, {kIidAdapter, kIidAdapter1, kIidAdapter2, kIidAdapter3,
                        kIidAdapter4, kIidDxgiObject});
    case kSwapChain:
      return iid_in(g, {kIidSwapChain, kIidSwapChain1, kIidSwapChain2,
                        kIidSwapChain3, kIidSwapChain4, kIidDxgiObject,
                        kIidDxgiDeviceSubObject});
    case kDevice: return is_d3d11_device_iid(g);
    case kDxgiDevice:
      return is_dxgi_device_iid(g) || guid_eq(g, kIidDxgiObject);
    case kMultithread: return guid_eq(g, kIidMultithread);
    case kDebug:
      return iid_in(g, {kIidDxgiDebug, kIidDxgiDebug1, kIidDxgiInfoQueue,
                        kIidD3d11Debug, kIidD3d11InfoQueue});
    case kBlob: return guid_eq(g, kIidBlob);
    case kContext:
      return iid_in(g, {kIidContext, kIidContext1, kIidContext2, kIidContext3,
                        kIidContext4});
    case kOutput:
      return iid_in(g, {kIidOutput, kIidOutput1, kIidOutput2, kIidOutput3,
                        kIidOutput4, kIidOutput5, kIidOutput6, kIidDxgiObject});
    case kChild: return true;
    default: return false;
  }
}
// Private data (IDXGIObject / ID3D11DeviceChild / ID3D11Device).
std::mutex g_pd_m;
std::map<std::string, std::vector<uint8_t>> g_private;
std::string pd_key(uint64_t obj, const Guid& g) {
  return std::to_string(obj) + ":" +
         std::string(reinterpret_cast<const char*>(&g), 16);
}
uint32_t private_data(GuestCtx& c, uint64_t obj, bool get) {
  // GetPrivateData(guid, pDataSize, pData) / SetPrivateData(guid, size, pData)
  Guid g{};
  if (!c.gpr[RDX] || !guest_read(c, c.gpr[RDX], g)) return kEInvalidArg;
  std::lock_guard<std::mutex> lk(g_pd_m);
  if (get) {
    auto it = g_private.find(pd_key(obj, g));
    uint32_t want = 0;
    if (c.gpr[8]) guest_read(c, c.gpr[8], want);
    if (it == g_private.end()) {
      if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0);
      return kDxgiNotFound;
    }
    uint32_t n = (uint32_t)it->second.size();
    if (c.gpr[8]) guest_write(c, c.gpr[8], n);
    if (c.gpr[9] && want >= n && guest_range(c, c.gpr[9], n))
      std::memcpy(c.mem + c.gpr[9], it->second.data(), n);
    return (c.gpr[9] && want < n) ? kEFail : kSOk;
  }
  uint32_t size = (uint32_t)c.gpr[8];
  if (size && !guest_range(c, c.gpr[9], size)) return kEInvalidArg;
  auto& v = g_private[pd_key(obj, g)];
  v.assign(size ? c.mem + c.gpr[9] : nullptr, size ? c.mem + c.gpr[9] + size : nullptr);
  return kSOk;
}
bool fill_adapter_desc(GuestCtx& c, uint64_t desc, bool desc1) {
  if (!guest_range(c, desc, desc1 ? 312 : 304)) {
    std::fprintf(stderr, "checkpoint dxgi GetDesc bad desc=0x%llx\n",
                 (unsigned long long)desc);
    return false;
  }
  std::memset(guest_ptr(c, desc), 0, desc1 ? 312 : 304);
  const char* name = "Adreno 825";
  for (size_t i = 0; name[i]; i++)
    guest_write(c, desc + i * 2, (uint16_t)name[i]);
  // DXGI_ADAPTER_DESC layout: Description[128] WCHAR @0, VendorId
  // @256, DeviceId @260, SubSysId @264, Revision @268,
  // DedicatedVideoMemory @272, DedicatedSystemMemory @280,
  // SharedSystemMemory @288, AdapterLuid @296, Flags @304 (Desc1).
  // Old code wrote memory at SharedSystemMemory and LUID=0x8250.
  guest_write(c, desc + 256, (uint32_t)0x5143);  // Qualcomm
  guest_write(c, desc + 260, (uint32_t)0x8250);  // Adreno 825
  guest_write(c, desc + 264, (uint32_t)0);
  guest_write(c, desc + 268, (uint32_t)1);
  guest_write(c, desc + 272, (uint64_t)4ull << 30);
  guest_write(c, desc + 280, (uint64_t)0);
  guest_write(c, desc + 288, (uint64_t)4ull << 30);
  guest_write(c, desc + 296, (uint64_t)0x82500001ull);  // LUID
  if (desc1) guest_write(c, desc + 304, (uint32_t)0);
  std::fprintf(stderr, "checkpoint dxgi GetDesc vendor=0x5143 device=0x8250 vram=4GiB luid=0x82500001\n");
  return true;
}
uint64_t make_adapter(GuestCtx& c) { return make_object(c, kAdapter); }

// IDXGIObject::GetParent(riid, ppParent) slot 6. Device proof:
// QI IDXGIDevice1 OK, SetMaximumFrameLatency=1, then guest
// FatalAppExitW "mDXGIDevicePtr->GetParent faild.(HRESULT:
// 80004002)" -- the requested IID was not in our factory list and
// the failure was silent (no IID log). Next run: GetParent
// returned a FACTORY object regardless of IID, but the guest had
// asked for the ADAPTER (DXGI topology: device -> adapter ->
// factory). It called adapter slot 8 GetDesc(&desc) on the
// factory (landed in MakeWindowAssociation, desc unfilled), then
// adapter slot 7 EnumOutputs on the factory (landed in
// EnumAdapters, got an adapter as "output"), then output slot 8
// GetDisplayModeList(format=0x1c, ...) on the adapter (landed in
// GetDesc, desc=0x1c) and the host faulted writing the desc.
// So: return an object whose kind matches the requested IID
// family; IUnknown/IDXGIObject get the topology parent
// (device/adapter/swapchain -> factory except device -> adapter,
// output -> adapter); unlisted IID is honest E_NOINTERFACE,
// logged with the full IID.
uint32_t get_parent(GuestCtx& c, Kind kind) {
  Guid g{};
  if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g))
    return kEInvalidArg;
  Kind parent = kDead;
  if (is_adapter_iid(g)) parent = kAdapter;
  else if (is_factory_iid(g)) parent = kFactory;
  else if (is_output_iid(g)) parent = kOutput;
  else if (guid_eq(g, kIidUnknown) || guid_eq(g, kIidDxgiObject)) {
    if (kind == kDxgiDevice || kind == kOutput) parent = kAdapter;
    else if (kind == kAdapter || kind == kSwapChain) parent = kFactory;
  }
  // Topology must progress upward (factory has no parent; a
  // parent-walking guest must terminate), while skip-level asks
  // (device -> factory) still get a kind matching their IID.
  bool allowed =
      (kind == kDxgiDevice && (parent == kAdapter || parent == kFactory)) ||
      (kind == kAdapter && parent == kFactory) ||
      (kind == kOutput && (parent == kAdapter || parent == kFactory)) ||
      (kind == kSwapChain && parent == kFactory);
  if (!allowed) parent = kDead;
  if (parent == kDead) {
    write_out(c, c.gpr[8], 0, "GetParent pp");
    log_iid("GetParent E_NOINTERFACE", kind, g);
    return kENoInterface;
  }
  uint64_t obj = make_object(c, parent);
  if (!obj) return kEFail;
  if (!write_out(c, c.gpr[8], obj, "GetParent pp")) return kEInvalidArg;
  log_iid(parent == kFactory ? "GetParent->factory" :
          parent == kAdapter ? "GetParent->adapter" : "GetParent->output",
          kind, g);
  std::fprintf(stderr, "checkpoint dxgi GetParent kind=%u parent=0x%llx\n",
               kind, (unsigned long long)obj);
  return kSOk;
}

// Context state store (draw batch 2026-12-28): device proof
// shader=33 clear=33 presents=3 draw=0 om_rt=0 viewport=0 --
// setters were silent S_OK and getters returned S_OK without
// writing outputs, so guest read uninitialized state. Store all
// bound state per context; getters write stored values + AddRef.
struct CtxState {
  uint64_t shader[6]{}; uint64_t srv[6][128]{}; uint64_t sampler[6][16]{};
  uint64_t cb[6][14]{}; uint64_t uav[64]{}; uint32_t uav_count[64]{};
  uint64_t rtv[8]{}; uint64_t dsv=0; uint64_t blend=0; float blend_factor[4]{1,1,1,1};
  uint32_t sample_mask=0xFFFFFFFFu; uint64_t depth_stencil=0; uint32_t stencil_ref=0;
  uint64_t so[4]{}; uint64_t rs_state=0; uint32_t num_viewports=0;
  float viewports[16][6]{}; uint32_t num_scissors=0; int32_t scissors[16][4]{};
  uint64_t ia_layout=0; uint64_t vb[32]{}; uint32_t vb_stride[32]{}; uint32_t vb_offset[32]{};
  uint64_t ib=0; uint32_t ib_format=0; uint32_t ib_offset=0; uint32_t topology=0;
  uint64_t predication=0; uint32_t predication_value=0;
};
static std::mutex g_ctx_m; static std::map<uint64_t,CtxState> g_ctx;
static CtxState& ctx_state(uint64_t self){ return g_ctx[self]; }
static uint64_t ctx_stack(GuestCtx& c,int i){ uint64_t v=0; guest_read(c,c.gpr[RSP]+0x28+(uint64_t)i*8,v); return v; }
static void ctx_addref(GuestCtx& c,uint64_t o){ if(o&&guest_range(c,o,16)&&field32(c,o,12)) add_ref(c,o); }
static void ctx_set_arr(GuestCtx& c,uint64_t* dst,uint32_t cap,uint32_t start,uint32_t num,uint64_t pp){
  for(uint32_t i=0;i<num&&start+i<cap;i++){ uint64_t v=0; if(pp) guest_read(c,pp+(uint64_t)i*8,v); dst[start+i]=v; } }
static void ctx_get_arr(GuestCtx& c,uint64_t* src,uint32_t cap,uint32_t start,uint32_t num,uint64_t pp){
  if(!pp) return; for(uint32_t i=0;i<num;i++){ uint64_t v=(start+i<cap)?src[start+i]:0;
    guest_write(c,pp+(uint64_t)i*8,v); ctx_addref(c,v); } }
static int ctx_stage(int slot){
  switch(slot){case 7:case 11:case 25:case 26:case 72:case 76:case 84:case 85:return 0; // VS
  case 8:case 9:case 10:case 16:case 73:case 74:case 75:case 77:return 1; // PS
  case 22:case 23:case 31:case 32:case 81:case 82:case 87:case 88:return 2; // GS
  case 59:case 60:case 61:case 62:case 97:case 98:case 99:case 100:return 3; // HS
  case 63:case 64:case 65:case 66:case 101:case 102:case 103:case 104:return 4; // DS
  default:return 5;} } // CS
bool handle_context_state(GuestCtx& c,uint64_t self,int slot){
  std::lock_guard<std::mutex> lk(g_ctx_m); CtxState& st=ctx_state(self);
  int stage=ctx_stage(slot);
  auto set_shader=[&](){ st.shader[stage]=c.gpr[RDX]; };
  auto get_shader=[&](){ if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.shader[stage]);ctx_addref(c,st.shader[stage]);}
    if(c.gpr[8]) guest_write(c,c.gpr[8],(uint64_t)0); if(c.gpr[9]) guest_write(c,c.gpr[9],(uint32_t)0); };
  switch(slot){
   case 7:case 16:case 22:case 62:case 66:case 71:
     ctx_set_arr(c,st.cb[stage],14,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 8:case 25:case 31:case 59:case 63:case 67:
     ctx_set_arr(c,st.srv[stage],128,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 10:case 26:case 32:case 61:case 65:case 70:
     ctx_set_arr(c,st.sampler[stage],16,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 9:case 11:case 23:case 60:case 64:case 69: set_shader(); return true;
   case 72:case 77:case 81:case 100:case 104:case 109:
     ctx_get_arr(c,st.cb[stage],14,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 73:case 84:case 87:case 97:case 101:case 105:
     ctx_get_arr(c,st.srv[stage],128,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 75:case 85:case 88:case 99:case 103:case 108:
     ctx_get_arr(c,st.sampler[stage],16,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 74:case 76:case 82:case 98:case 102:case 107: get_shader(); return true;
   case 68: { uint32_t start=(uint32_t)c.gpr[RDX],num=(uint32_t)c.gpr[8];
     ctx_set_arr(c,st.uav,64,start,num,c.gpr[9]); uint64_t pc=ctx_stack(c,0);
     for(uint32_t i=0;i<num&&start+i<64;i++){uint32_t v=0xFFFFFFFFu; if(pc)guest_read(c,pc+i*4,v); st.uav_count[start+i]=v;}
     return true; }
   case 106: ctx_get_arr(c,st.uav,64,(uint32_t)c.gpr[RDX],(uint32_t)c.gpr[8],c.gpr[9]); return true;
   case 17: st.ia_layout=c.gpr[RDX];
     if(!g_ia_layout.load()) milestone_note("ia_layout"); else g_ia_layout++; return true;
   case 78: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.ia_layout);ctx_addref(c,st.ia_layout);} return true;
   case 18: { uint32_t start=(uint32_t)c.gpr[RDX],num=(uint32_t)c.gpr[8];
     ctx_set_arr(c,st.vb,32,start,num,c.gpr[9]);
     uint64_t ps=ctx_stack(c,0),po=ctx_stack(c,1);
     for(uint32_t i=0;i<num&&start+i<32;i++){uint32_t v=0;if(ps)guest_read(c,ps+i*4,v);st.vb_stride[start+i]=v;
       v=0;if(po)guest_read(c,po+i*4,v);st.vb_offset[start+i]=v;} return true; }
   case 79: { uint32_t start=(uint32_t)c.gpr[RDX],num=(uint32_t)c.gpr[8];
     ctx_get_arr(c,st.vb,32,start,num,c.gpr[9]); uint64_t ps=ctx_stack(c,0),po=ctx_stack(c,1);
     for(uint32_t i=0;i<num&&start+i<32;i++){if(ps)guest_write(c,ps+i*4,st.vb_stride[start+i]);
       if(po)guest_write(c,po+i*4,st.vb_offset[start+i]);} return true; }
   case 19: st.ib=c.gpr[RDX]; st.ib_format=(uint32_t)c.gpr[8]; st.ib_offset=(uint32_t)c.gpr[9]; return true;
   case 80: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.ib);ctx_addref(c,st.ib);}
     if(c.gpr[8])guest_write(c,c.gpr[8],st.ib_format); if(c.gpr[9])guest_write(c,c.gpr[9],st.ib_offset); return true;
   case 24: st.topology=(uint32_t)c.gpr[RDX]; return true;
   case 83: if(c.gpr[RDX])guest_write(c,c.gpr[RDX],st.topology); return true;
   case 30: st.predication=c.gpr[RDX]; st.predication_value=c.gpr[8]?1:0; return true;
   case 86: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.predication);ctx_addref(c,st.predication);}
     if(c.gpr[8])guest_write(c,c.gpr[8],st.predication_value); return true;
   case 33: case 34: {
     uint32_t num=(uint32_t)c.gpr[RDX]; if(num>8)num=8;
     for(int i=0;i<8;i++)st.rtv[i]=0;
     ctx_set_arr(c,st.rtv,8,0,num,c.gpr[8]); st.dsv=c.gpr[9];
     if(slot==34){ uint32_t us=(uint32_t)ctx_stack(c,0),un=(uint32_t)ctx_stack(c,1);
       ctx_set_arr(c,st.uav,64,us,un,ctx_stack(c,2)); }
     if(!g_om_rt.load()) milestone_note("om_rt"); else g_om_rt++;
     std::fprintf(stderr,"checkpoint d3d11 OMSetRenderTargets num=%u rtv0=0x%llx dsv=0x%llx\n",
       num,(unsigned long long)st.rtv[0],(unsigned long long)st.dsv); return true; }
   case 89: case 90: {
     uint32_t num=(uint32_t)c.gpr[RDX]; ctx_get_arr(c,st.rtv,8,0,num,c.gpr[8]);
     if(c.gpr[9]){guest_write(c,c.gpr[9],st.dsv);ctx_addref(c,st.dsv);}
     if(slot==90){ uint32_t us=(uint32_t)ctx_stack(c,0),un=(uint32_t)ctx_stack(c,1);
       ctx_get_arr(c,st.uav,64,us,un,ctx_stack(c,2)); } return true; }
   case 35: st.blend=c.gpr[RDX];
     if(c.gpr[8]&&guest_range(c,c.gpr[8],16)) std::memcpy(st.blend_factor,guest_ptr(c,c.gpr[8]),16);
     st.sample_mask=(uint32_t)c.gpr[9]; return true;
   case 91: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.blend);ctx_addref(c,st.blend);}
     if(c.gpr[8]&&guest_range(c,c.gpr[8],16)) std::memcpy(guest_ptr(c,c.gpr[8]),st.blend_factor,16);
     if(c.gpr[9])guest_write(c,c.gpr[9],st.sample_mask); return true;
   case 36: st.depth_stencil=c.gpr[RDX]; st.stencil_ref=(uint32_t)c.gpr[8]; return true;
   case 92: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.depth_stencil);ctx_addref(c,st.depth_stencil);}
     if(c.gpr[8])guest_write(c,c.gpr[8],st.stencil_ref); return true;
   case 37: for(int i=0;i<4;i++)st.so[i]=0;
     ctx_set_arr(c,st.so,4,0,(uint32_t)c.gpr[RDX],c.gpr[8]); return true;
   case 93: ctx_get_arr(c,st.so,4,0,(uint32_t)c.gpr[RDX],c.gpr[8]); return true;
   case 43: st.rs_state=c.gpr[RDX]; return true;
   case 94: if(c.gpr[RDX]){guest_write(c,c.gpr[RDX],st.rs_state);ctx_addref(c,st.rs_state);} return true;
   case 44: { uint32_t num=(uint32_t)c.gpr[RDX]; if(num>16)num=16; st.num_viewports=num;
     if(c.gpr[8]&&guest_range(c,c.gpr[8],num*24)) std::memcpy(st.viewports,guest_ptr(c,c.gpr[8]),num*24);
     if(!g_viewport.load()) milestone_note("viewport"); else g_viewport++;
     std::fprintf(stderr,"checkpoint d3d11 RSSetViewports num=%u w=%.0f h=%.0f\n",num,
       num?(double)st.viewports[0][2]:0,num?(double)st.viewports[0][3]:0); return true; }
   case 45: { uint32_t num=(uint32_t)c.gpr[RDX]; if(num>16)num=16; st.num_scissors=num;
     if(c.gpr[8]&&guest_range(c,c.gpr[8],num*16)) std::memcpy(st.scissors,guest_ptr(c,c.gpr[8]),num*16);
     return true; }
   case 95: case 96: { bool vp=slot==95; uint32_t have=vp?st.num_viewports:st.num_scissors;
     uint32_t cap=0; if(c.gpr[RDX])guest_read(c,c.gpr[RDX],cap);
     uint32_t n=cap<have?cap:have;
     if(c.gpr[8]&&n){ if(vp)std::memcpy(guest_ptr(c,c.gpr[8]),st.viewports,n*24);
       else std::memcpy(guest_ptr(c,c.gpr[8]),st.scissors,n*16); }
     if(c.gpr[RDX])guest_write(c,c.gpr[RDX],have); return true; }
   case 110: st=CtxState{}; return true; // ClearState
   default: return false;
  }
}
// ---- Step 4 COM bridge to real host COM (DXVK) -------------------
// Guest wrapper layout reuses the fake-COM object; +232 holds the
// host COM pointer (0 = fake object, old path). Bridged kinds:
// factory/adapter/output/swapchain/device/dxgi-device/child/blob/
// multithread/debug + full context draw/state (slots 3-147:
// ID3D11DeviceContext + Context1/2/3/4). Hand overrides where the
// generic signature engine cannot express the ABI: float-scalar
// args/return (xmm vs AAPCS v-regs), Map pData, shader getters
// (ppShader + class-instance array + in/out count), annotation
// wide strings (UTF-16 guest vs 4B host wchar_t). Method list and
// status per slot: docs/COM-BRIDGE-METHODS.md.
constexpr uint64_t kHostPtrOff = 232;
const char* com_slot_name(uint32_t kind, int slot);
void ensure_thunks();
std::atomic<void*> g_host_window{nullptr};
// Background survival: DXVK presenter keeps its SDL_Window* forever;
// hand it this stable token, real ANativeWindow swaps in the SDL
// shim (dmc5_sdl_set_window). g_window_changed forces a
// ResizeBuffers on next Present so presenter recreates its Vulkan
// surface on the new window after recents/lock return.
static char g_window_token_storage;
void* window_token() { return &g_window_token_storage; }
std::atomic<bool> g_window_changed{false};
std::atomic<uint64_t> g_bg_occluded{0};
std::atomic<bool> g_had_window{false};  // presented with a window
std::atomic<bool> g_bg_seen{false};  // window lost after presenting
// Resume black (run_8_ih4a): ResizeBuffers alone recreated the
// swapchain on the dead VkSurface (caps SURFACE_LOST, frame went
// nowhere, bb_pixel full, screen black). DXVK patch exports an
// invalidate setter; call it on both libs before ResizeBuffers
// so presenter destroys surface+swapchain and createSurface()
// runs on the NEW ANativeWindow via the SDL shim.
using InvalidateSurfaceFn = void (*)();
std::atomic<InvalidateSurfaceFn> g_invalidate_dxgi{nullptr};
std::atomic<InvalidateSurfaceFn> g_invalidate_d3d{nullptr};
// Forward the real ANativeWindow to the SDL shim. MUST run again
// after libSDL3.so dlopen in load_backend: dx11_set_host_window is
// first called from dxvk_shell_setup BEFORE the shim is loaded, so
// dlsym found nothing and the shim's g_current_window stayed null;
// the presenter then got the token address as ANativeWindow and
// CreateSwapChain hung (presents=0 shader=396, 2026-12-30 log).
bool forward_window_to_sdl(void* native_window) {
  using SetWinFn = void (*)(void*);
  auto set_win = reinterpret_cast<SetWinFn>(
      dlsym(RTLD_DEFAULT, "dmc5_sdl_set_window"));
  if (set_win) set_win(native_window);
  std::fprintf(stderr, "checkpoint bg_forward_window window=%p shim=%d\n",
               native_window, set_win ? 1 : 0);
  return set_win != nullptr;
}
std::atomic<uint64_t> g_last_guest_hwnd{0x70000000ull};
void* host_ptr_of(GuestCtx& c, uint64_t obj) {
  uint64_t v = 0;
  if (obj && guest_range(c, obj, 240)) guest_read(c, obj + kHostPtrOff, v);
  return (void*)(uintptr_t)v;
}
struct WrapKey {
  void* host; uint32_t kind; uintptr_t mem;
  bool operator<(const WrapKey& o) const {
    if (host != o.host) return host < o.host;
    if (kind != o.kind) return kind < o.kind;
    return mem < o.mem;
  }
};
std::shared_mutex g_wrap_m;
std::map<WrapKey, uint64_t> g_wrappers;
// Every guest wrapper that ever held a host pointer (wrap_host /
// materialized lazy query). host_ptr_of alone trusts field +232 of
// ANY guest object: a fake child, a released wrapper, or a stale
// guest pointer into reused heap forwards whatever qword sits at
// +232 straight into DXVK, which dereferences it (device
// 2026-12-29 run_8: draw=1092 then app_fault sig=11 addr=0x65 in
// libdxvk_d3d11.so during PSSetShaderResources(0,16,array), the
// same array whose first call succeeded). Membership in this set
// plus kind/refcount/vtable/host-vtable checks is the validity
// proof; anything else is nulled/skipped with a guard log, never
// forwarded. Honest bypass: why the entry went stale is still
// guest/lifter-side unknown, the log names the exact entry.
std::unordered_set<uint64_t> g_wrapper_objs;
uint64_t wrap_host(GuestCtx& c, Kind kind, void* host,
                   uint32_t creation_slot = 0, uint64_t owner = 0) {
  if (!host) return 0;
  ensure_thunks();
  WrapKey key{host, (uint32_t)kind, (uintptr_t)c.mem};
  {
    std::unique_lock<std::shared_mutex> lk(g_wrap_m);
    auto it = g_wrappers.find(key);
    if (it != g_wrappers.end()) {
      uint64_t obj = it->second;
      // COM identity: same host object + interface = same guest
      // wrapper. The host reference just returned becomes this
      // guest reference; only the guest count moves.
      if (guest_range(c, obj, 240) &&
          (Kind)field32(c, obj, 12) == kind &&
          host_ptr_of(c, obj) == host) {
        g_wrapper_objs.insert(obj);
        add_ref(c, obj);
        return obj;
      }
      g_wrappers.erase(it);
    }
  }
  uint64_t obj = make_object(c, kind);
  if (!obj) return 0;
  guest_write(c, obj + kHostPtrOff, (uint64_t)(uintptr_t)host);
  if (creation_slot) set_field32(c, obj, 212, creation_slot);
  if (owner) guest_write(c, obj + 16, owner);
  {
    std::unique_lock<std::shared_mutex> lk(g_wrap_m);
    g_wrappers[key] = obj;
    g_wrapper_objs.insert(obj);
  }
  return obj;
}
// Validated unwrap for anything forwarded to the host COM object.
// Returns nullptr for null, fake (host ptr 0), dead/released,
// unregistered, or garbage-field guest objects.
void* validated_host_ptr(GuestCtx& c, uint64_t obj) {
  if (!obj || !guest_range(c, obj, 240)) return nullptr;
  // Fast path (2026-12-31: 10k ctx calls/frame, every array
  // element took shared_lock + unordered_set + 2 page probes).
  // Thread-local direct-mapped cache of fully-validated
  // obj->host; hit still re-checks kind/refs and the host
  // field, so a released/reused wrapper (refs=0, kind
  // dead, or different host) misses and revalidates fully.
  // Freeze batch 2027-01-01 (Nero presents5760 fps16.7
  // frame59.9 bridge10.0 com13417/frame draw2302/frame):
  // cache check ran AFTER guest_span_ok = VMA recent-list
  // scan per element. Wrappers are never freed (Release only
  // marks kDead), so a cached obj page stays mapped: check
  // cache first, direct field reads, no span probe on hit.
  struct VCache { uint64_t obj = 0; void* host = nullptr; };
  // 1024 entries + address hash mix (gameplay 2027-01-01:
  // com19573/frame, thousands of live wrappers thrashing a
  // 256-entry direct map into full validation + shared_lock).
  static thread_local VCache vcache[4096];
  VCache& vc = vcache[((obj >> 4) ^ (obj >> 14)) & 4095];
  if (vc.obj == obj && vc.host) {
    const uint8_t* cop = guest_ptr(c, obj);
    uint32_t ckind, crefs; void* chost = nullptr;
    std::memcpy(&crefs, cop + 8, 4);
    std::memcpy(&ckind, cop + 12, 4);
    std::memcpy(&chost, cop + kHostPtrOff, 8);
    if (ckind != kDead && ckind <= kOutput && crefs &&
        crefs <= 1000000u && chost == vc.host)
      return vc.host;
    vc.obj = 0; vc.host = nullptr;  // stale: full revalidate
  }
  // Garbage hot path (2026-12-31 fps13.1 frame76 bridge17.7,
  // com11861/frame): field32 x2 + host_ptr_of = 3 guest_read =
  // 6 page probes per array element before the cache check.
  // One span probe, then direct field reads (identity VA==host).
  if (c.identity_mem && !guest_span_ok(c, obj, 240, false))
    return nullptr;
  const uint8_t* op = guest_ptr(c, obj);
  uint32_t kind, refs;
  std::memcpy(&refs, op + 8, 4);
  std::memcpy(&kind, op + 12, 4);
  if (kind == kDead || kind > kOutput || !refs || refs > 1000000u)
    return nullptr;
  void* host_field = nullptr;
  std::memcpy(&host_field, op + kHostPtrOff, 8);
  uint64_t vt = 0, slot0 = 0, slot2 = 0;
  if (!guest_read(c, obj, vt) || !vt || !guest_range(c, vt, 24) ||
      !guest_read(c, vt, slot0) || !guest_read(c, vt + 16, slot2) ||
      slot0 != kComBase || slot2 != kComBase + 32)
    return nullptr;
  {
    std::shared_lock<std::shared_mutex> lk(g_wrap_m);
    if (!g_wrapper_objs.count(obj)) return nullptr;
  }
  void* host = host_field;
  // Bionic heap pointers are TBI-tagged (0xb400...): DXVK host
  // objects carry the tag, so a canonical-range check on the raw
  // value rejects EVERY real wrapper and silently demotes the
  // whole bridge to the fake path (device 2026-12-29 run_14:
  // bridge_com=0 since ac56e0c, draws counted fake, first Map
  // died in the fake handler). Untag ONLY for the checks below:
  // the pointer forwarded to DXVK must keep its tag. Returning
  // the untagged form made DXVK delete its own bionic heap
  // object through an untagged pointer on Release -- device
  // 2026-12-29 run_0_94pv: GetDisplayModeList ok, then output
  // Release, "Pointer tag ... was truncated", SIGABRT before
  // swapchain creation.
  uint64_t hv = guest_untag((uint64_t)(uintptr_t)host);
  auto demoted = [&](const char* why) {
    static std::mutex dm; static std::unordered_set<uint64_t> seen;
    { std::lock_guard<std::mutex> lk(dm);
      if (!seen.insert(obj).second) return nullptr; }
    std::fprintf(stderr,
        "checkpoint bridge_demoted obj=0x%llx kind=%u why=%s "
        "host=0x%llx\n",
        (unsigned long long)obj, kind, why,
        (unsigned long long)(uintptr_t)host);
    return nullptr;
  };
  if (!host || hv < 0x10000 || hv >= 0x800000000000ull)
    return demoted("host_canonical");
  if (c.identity_mem) {
    // Host object + its vtable must be mapped before DXVK derefs.
    if (!guest_page_mapped(hv)) return demoted("host_unmapped");
    uint64_t hvt = 0;
    if (!guest_read(c, hv, hvt)) return demoted("hvt_read");
    hvt = guest_untag(hvt);
    if (hvt < 0x10000 || hvt >= 0x800000000000ull ||
        !guest_page_mapped(hvt))
      return demoted("hvt_canonical");
  }
  vc.obj = obj; vc.host = host;
  return host;  // tagged original, see above
}
std::atomic<uint64_t> g_array_guard{0};
void log_array_guard(GuestCtx& c, Kind kind, int slot, int idx,
                     uint64_t gobj, const char* action) {
  uint64_t n = g_array_guard.fetch_add(1) + 1;
  if (n > 16 && n % 1000 != 0) return;
  uint32_t gkind = 0, refs = 0; uint64_t host = 0;
  if (gobj && guest_range(c, gobj, 240)) {
    gkind = field32(c, gobj, 12); refs = field32(c, gobj, 8);
    host = (uint64_t)(uintptr_t)host_ptr_of(c, gobj);
  }
  std::fprintf(stderr,
      "checkpoint sig11_guard_array count=%llu kind=%u slot=%d "
      "name=%s idx=%d guest=0x%llx gkind=%u ref=%u host=0x%llx "
      "action=%s\n",
      (unsigned long long)n, kind, slot, com_slot_name(kind, slot),
      idx, (unsigned long long)gobj, gkind, refs,
      (unsigned long long)host, action);
}
// Vtable read through the untagged form (host x86 test cannot
// dereference a TBI tag; ARM can, but the read is ours either
// way). The object pointer passed to the method stays tagged.
void** host_vtable(void* host) {
  return *reinterpret_cast<void***>(
      (void*)(uintptr_t)guest_untag((uint64_t)(uintptr_t)host));
}
using HostFn = uint64_t (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t call_host(void* host, int slot, const uint64_t* a) {
  // Sampled DXVK-host timer (2027-01-02 FPS audit): bridge_ms
  // includes DXVK execution, so overhead garbage could not be
  // separated from host draw/update cost. 1/64 sampled, x64.
  static thread_local uint64_t seq = 0;
  bool sample = (seq++ & 63) == 0;
  auto t0 = sample ? std::chrono::steady_clock::now()
                   : std::chrono::steady_clock::time_point{};
  void** vt = host_vtable(host);
  auto fn = reinterpret_cast<HostFn>(vt[slot]);
  uint64_t r = fn(host, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                  a[8], a[9], a[10], 0, 0);
  if (sample)
    g_fc_host_ns.fetch_add((uint64_t)std::chrono::duration_cast<
        std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count() * 64,
        std::memory_order_relaxed);
  return r;
}
uint64_t call_host_free(void* fnptr, const uint64_t* a) {
  auto fn = reinterpret_cast<HostFn>(fnptr);
  return fn((void*)(uintptr_t)a[0], a[1], a[2], a[3], a[4], a[5], a[6],
            a[7], a[8], a[9], a[10], a[11], 0, 0);
}
// Lazy query/predicate/counter wraps (device 2026-12-28 APK): the
// guest fills a timestamp-query pool with tens of thousands of
// CreateQuery calls before swapchain creation. Each eager DXVK
// query creation cost ~0.55ms on device (count 49000+ at ~1800/s,
// swapchains=0, draw=0), so the pool looked like an infinite stall;
// the fake/Termux path creates cheap guest objects and progresses.
// A query object is only observable through Begin/End/GetData/
// SetPredication/GetDesc/QI/refcount, so create the guest wrap now
// (shared vtable, identity = the wrap itself) and materialize the
// host DXVK query on first real use. Unused pool entries never
// allocate a Vulkan query pool. Fields: +212 creation slot,
// +216 type, +220 misc, +224 GetData polls, +228 lazy flag,
// +204 CreateQuery1 context type, desc copy at +128 (GetDesc).
// Arena for lazy wraps (device 2026-12-28: lazy pool still only
// ~1000/s, 10000 in 10s): a calloc per wrap lands in a fresh scudo
// VMA chunk, so every guest_write field probe missed the VMA cache
// and re-parsed /proc/self/maps (~1ms). Bump-allocate wraps from
// big zeroed chunks instead: one VMA, sequential pages, no calloc,
// no per-field probe (the arena is ours and writable). Wraps are
// never freed (Release only marks kDead), so no free list needed.
// Stride 256: wrap fields end at +240 (host ptr +232).
uint64_t alloc_lazy_wrap(GuestCtx& c) {
  if (!c.identity_mem) return alloc_guest(c, 256);
  static std::mutex m;
  static uint8_t* chunk = nullptr;
  static size_t used = 0, cap = 0;
  std::lock_guard<std::mutex> lk(m);
  if (used + 256 > cap) {
    cap = 4u << 20;  // 16384 wraps per chunk
    chunk = (uint8_t*)std::calloc(1, cap);
    if (!chunk) { cap = 0; return 0; }
    used = 0;
  }
  uint8_t* p = chunk + used;
  used += 256;
  return guest_untag((uint64_t)(uintptr_t)p);
}
uint64_t make_lazy_query_wrap(GuestCtx& c, uint64_t owner, int slot,
                              uint32_t qtype, uint32_t qmisc,
                              uint32_t qctx) {
  ensure_thunks();
  uint64_t vt = 0;
  guest_read(c, owner + 240, vt);  // shared query vtable cache
  if (!vt) {
    vt = alloc_guest(c, kSlots * 8);
    if (!vt) return 0;
    for (int i = 0; i < kSlots; i++)
      guest_write(c, vt + i * 8, kComBase + (uint64_t)i * 16);
    guest_write(c, owner + 240, vt);
  }
  uint64_t obj = alloc_lazy_wrap(c);
  if (!obj) return 0;
  // Direct field writes: obj is fresh zeroed arena/bump memory we
  // own; per-field guest_write probes were the pool bottleneck.
  uint8_t* p = guest_ptr(c, obj);
  auto w64 = [&](uint64_t off, uint64_t v) { std::memcpy(p + off, &v, 8); };
  auto w32 = [&](uint64_t off, uint32_t v) { std::memcpy(p + off, &v, 4); };
  w64(0, vt);
  w32(8, 1);                           // refcount
  w32(12, kChild);
  w64(16, owner);                      // device (GetDevice)
  w32(204, qctx);
  w32(212, (uint32_t)slot);
  w32(216, qtype);
  w32(220, qmisc);
  w32(228, 1);                         // lazy: no host object yet
  w32(128, qtype);                     // desc copy for GetDesc
  w32(132, qmisc);
  w32(136, qctx);
  return obj;
}
void* materialize_query(GuestCtx& c, uint64_t async_g) {
  if (!async_g || !guest_range(c, async_g, 240)) return nullptr;
  if (void* h = host_ptr_of(c, async_g)) return h;
  if (field32(c, async_g, 228) != 1) return nullptr;
  uint64_t owner = 0;
  guest_read(c, async_g + 16, owner);
  void* dev_h = owner ? host_ptr_of(c, owner) : nullptr;
  if (!dev_h) return nullptr;
  int slot = (int)field32(c, async_g, 212);
  uint32_t desc[3] = {field32(c, async_g, 216),
                      field32(c, async_g, 220),
                      field32(c, async_g, 204)};
  void* out = nullptr;
  uint64_t ha[11] = {(uint64_t)(uintptr_t)desc,
                     (uint64_t)(uintptr_t)&out};
  uint32_t hr = (uint32_t)call_host(dev_h, slot, ha);
  if ((int32_t)hr < 0 || !out) {
    std::fprintf(stderr,
        "checkpoint bridge_query materialize FAIL slot=%d type=%u "
        "hr=0x%x async=0x%llx\n", slot, desc[0], hr,
        (unsigned long long)async_g);
    if (out) { uint64_t h2[11] = {}; call_host(out, 2, h2); }
    return nullptr;
  }
  // Balance host refs with guest refs taken while lazy (bridge
  // Release forwards one host Release per guest Release).
  uint32_t guest_refs = field32(c, async_g, 8);
  for (uint32_t i = 1; i < guest_refs; i++) {
    uint64_t h2[11] = {}; call_host(out, 1, h2);
  }
  guest_write(c, async_g + kHostPtrOff, (uint64_t)(uintptr_t)out);
  set_field32(c, async_g, 228, 0);
  {
    std::unique_lock<std::shared_mutex> lk(g_wrap_m);
    g_wrappers[WrapKey{out, (uint32_t)kChild, (uintptr_t)c.mem}] =
        async_g;
    g_wrapper_objs.insert(async_g);
  }
  static std::atomic<uint64_t> mat_n{0};
  uint64_t n = mat_n++;
  if (n < 8 || (n + 1) % 1000 == 0)
    std::fprintf(stderr,
        "checkpoint bridge_query materialize count=%llu slot=%d "
        "type=%u async=0x%llx\n", (unsigned long long)(n + 1), slot,
        desc[0], (unsigned long long)async_g);
  return out;
}
Kind kind_from_iid(const Guid& g, uint32_t* cslot) {
  if (cslot) *cslot = 0;
  if (is_factory_iid(g)) return kFactory;
  if (is_adapter_iid(g)) return kAdapter;
  if (is_output_iid(g)) return kOutput;
  if (iid_in(g, {kIidSwapChain, kIidSwapChain1, kIidSwapChain2,
                 kIidSwapChain3, kIidSwapChain4})) return kSwapChain;
  if (is_d3d11_device_iid(g)) return kDevice;
  if (is_dxgi_device_iid(g)) return kDxgiDevice;
  if (guid_eq(g, kIidMultithread)) return kMultithread;
  if (guid_eq(g, kIidBlob)) return kBlob;
  if (iid_in(g, {kIidDxgiDebug, kIidDxgiDebug1, kIidDxgiInfoQueue,
                 kIidD3d11Debug, kIidD3d11InfoQueue})) return kDebug;
  if (iid_in(g, {kIidContext, kIidContext1, kIidContext2, kIidContext3,
                 kIidContext4})) return kContext;
  static const struct { Guid g; uint32_t cs; } kChildIidTable[] = {
    {{0xdc8e63f3,0xd12b,0x4952,{0xb4,0x7b,0x5e,0x45,0x02,0x6a,0x86,0x2d}}, 3},   // Buffer
    {{0x806f5a1d,0xdb53,0x448c,{0x86,0x5c,0x43,0x9a,0xf2,0x62,0x56,0x4c}}, 4},   // Texture1D
    {{0x6f15aaf2,0xd208,0x4e89,{0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}}, 5},   // Texture2D
    {{0x037e866c,0xf56d,0x4357,{0xa8,0xaf,0x9d,0xab,0xbe,0x6e,0x25,0x0e}}, 6},   // Texture3D
    {{0xb0e06fe0,0x8192,0x4e1a,{0xb1,0xca,0x36,0xd7,0x41,0x47,0x10,0xb2}}, 7},   // SRV
    {{0x28acf509,0x7f5c,0x48f6,{0x86,0x11,0xf3,0x16,0x01,0x0a,0x63,0x80}}, 8},   // UAV
    {{0xdfdba072,0x0b8d,0x4865,{0x87,0x5b,0xd7,0xb4,0x51,0x6c,0xc1,0x64}}, 9},   // RTV
    {{0x9fdacc5a,0x1876,0x48c3,{0xaf,0xad,0x25,0xb9,0x4f,0x84,0xa9,0xb6}}, 10},  // DSV
    {{0xe47bba1d,0x3d84,0x458e,{0xb8,0x36,0x46,0x68,0x04,0x96,0x92,0x85}}, 11},  // InputLayout
    {{0x3b301d64,0xd678,0x4289,{0x88,0x97,0x22,0xf8,0x92,0x8b,0x72,0xf3}}, 12},  // VertexShader
    {{0x38325b96,0xeffb,0x4022,{0xba,0x02,0x2e,0x79,0x5b,0x70,0x27,0x7c}}, 13},  // GeometryShader
    {{0xea82e40d,0x51dc,0x4f33,{0x93,0xd4,0xdb,0x4c,0x91,0x8c,0x38,0x81}}, 15},  // PixelShader
    {{0x8e5c6061,0x628a,0x4c8e,{0x82,0x64,0xbb,0xe4,0x5c,0xb2,0xd5,0xdd}}, 16},  // HullShader
    {{0xf582c508,0x0f36,0x490c,{0x99,0x77,0x31,0x98,0x63,0x72,0x63,0x3a}}, 17},  // DomainShader
    {{0x4f5b196e,0xc2bd,0x495e,{0xbd,0x01,0x1f,0xde,0xd3,0x8e,0x49,0x0b}}, 18},  // ComputeShader
    {{0xa7c7c4ce,0x8b9a,0x47f2,{0x8d,0x3b,0x0c,0xfb,0x0d,0xb9,0x0d,0x3b}}, 19},  // ClassLinkage
    {{0x75b68faa,0x974d,0x47e4,{0xa0,0x1c,0x0f,0x29,0x9d,0x88,0xfc,0xe1}}, 20},  // BlendState
    {{0x03823efb,0x8d8f,0x4e1c,{0x9a,0xa2,0xf6,0x4b,0xb2,0xcb,0xfd,0xf1}}, 21},  // DepthStencilState
    {{0x9bb4ab81,0xab1a,0x4d8f,{0xb5,0x06,0xfc,0x04,0x20,0x0b,0x6e,0xe7}}, 22},  // RasterizerState
    {{0xda6fea51,0x564c,0x4487,{0x98,0x10,0xf0,0xd0,0xf9,0xb4,0xe3,0xa5}}, 23},  // SamplerState
    {{0xd6c00747,0x87b7,0x425e,{0xb8,0x4d,0x44,0xd1,0x08,0x56,0x0a,0xfd}}, 24},  // Query
    {{0x9eb576dd,0x9f77,0x4d86,{0x81,0xaa,0x8b,0xab,0x6f,0x63,0x3f,0xd3}}, 25},  // Predicate
    {{0x6e8c49fb,0xa371,0x4770,{0xa4,0x40,0x29,0x08,0x60,0x22,0xb3,0x08}}, 26},  // Counter
    {{0xef6db6a1,0x1640,0x4775,{0x88,0xeb,0x96,0x35,0xd6,0x23,0xcb,0x8c}}, 112}, // CommandList
    {{0xcafcb56c,0x6ac3,0x4889,{0xbf,0x47,0x9e,0x23,0xbb,0xd2,0x60,0xec}}, 5},   // DXGISurface ~ Tex2D
    {{0x034fc5a4,0x6a76,0x4d4a,{0xa3,0x3a,0x0d,0x1e,0x55,0x5d,0x7a,0x04}}, 5},   // DXGIResource
  };
  for (auto& e : kChildIidTable) if (guid_eq(g, e.g)) {
    if (cslot) *cslot = e.cs;
    return kChild;
  }
  return kChild;  // unknown interface: generic child wrapper, logged at QI
}
// Signature chars (arg0 = rdx, arg1 = r8, arg2 = r9, arg3+ = stack):
// s scalar/handle, p guest pointer, r riid pointer, c guest COM
// (unwrap), o COM out (wrap as out_kind), i COM out (kind from riid
// arg), h HWND in, H HWND out, a COM array in (count = array_count
// arg), d DXGI_SWAP_CHAIN_DESC copy with HWND patched.
struct MethodSig {
  const char* args = nullptr;
  Kind out_kind = kChild;
  uint32_t out_cslot = 0;
  int array_count = -1;
  bool ret64 = false;
  // Second COM array / second COM out (OMSet/GetRenderTargetsAndUAV,
  // OMGetRenderTargets): 'b' array-in, 'B' array-out, 'q' single out.
  Kind out2_kind = kChild;
  uint32_t out2_cslot = 0;
  int array2_count = -1;
  // Void method: host rax is leftover garbage (device 2026-12-28:
  // ClearRTV/UpdateSubresource/CopyResource/ClearState logged hr=
  // float bits 0xbf1ddd80). Guest wrappers that test eax as an hr
  // take a bogus error path, so void slots report 0.
  bool is_void = false;
};
// D3D11 void methods by kind+slot (everything else returns hr or a
// value: GetData/Map/FinishCommandList/GetType/GetContextFlags/
// IsAnnotationEnabled/marker ints/Signal/Wait keep their return).
bool void_method(Kind kind, int slot) {
  if (kind == kContext) {
    if (slot == 3) return true;  // GetDevice
    if (slot >= 7 && slot <= 111)
      return slot != 14 && slot != 29 && slot != 56;
    if (slot >= 115 && slot <= 133) return true;
    if (slot == 135 || slot == 136 || slot == 137 || slot == 139 ||
        slot == 144 || slot == 145)
      return true;
    return false;
  }
  if (kind == kDevice)
    return slot == 40 || slot == 43 || slot == 50 || slot == 61;
  if (kind == kChild) return slot == 3;  // GetDevice
  return false;
}
bool sig_for(Kind kind, int slot, uint32_t cslot, MethodSig& s) {
  auto set = [&](const char* a, Kind ok = kChild, uint32_t cs = 0,
                 int ac = -1, bool r64 = false) {
    s.args = a; s.out_kind = ok; s.out_cslot = cs; s.array_count = ac;
    s.ret64 = r64; return true;
  };
  auto set2 = [&](const char* a, Kind ok, uint32_t cs, int ac,
                  Kind ok2, uint32_t cs2, int ac2) {
    set(a, ok, cs, ac);
    s.out2_kind = ok2; s.out2_cslot = cs2; s.array2_count = ac2;
    return true;
  };
  // IDXGIObject private-data/parent slots shared by DXGI kinds.
  if (kind == kFactory || kind == kAdapter || kind == kSwapChain ||
      kind == kOutput || kind == kDxgiDevice) {
    if (slot == 3) return set("rsp");
    if (slot == 4) return set("rc");
    if (slot == 5) return set("rpp");
    if (slot == 6) return set("ri");
  }
  switch (kind) {
    case kFactory:
      switch (slot) {
        case 7: case 12: return set("so", kAdapter);
        case 8: return set("hs");
        case 9: return set("H");
        case 10: return set("cdo", kSwapChain);
        case 11: return set("so", kAdapter);
        case 13: case 14: case 25: return set("");
        case 15: return set("chppco", kSwapChain);
        case 16: return set("cppco", kSwapChain);
        case 17: return set("sp");
        case 18: case 21: return set("hsp");
        case 19: case 22: case 30: return set("sp");
        case 20: case 23: case 31: return set("s");
        case 24: return set("cpco", kSwapChain);
        case 26: return set("sri");
        case 27: return set("ri");
        case 28: return set("sps");
        case 29: return set("ssri");
      }
      return false;
    case kAdapter:
      switch (slot) {
        case 7: return set("so", kOutput);
        case 8: case 10: case 11: case 18: return set("p");
        case 9: return set("rp");
        case 12: case 16: return set("sp");
        case 13: case 17: return set("s");
        case 14: return set("sp");  // QueryVideoMemoryInfo(seg,pInfo)
        case 15: return set("sss");
      }
      return false;
    case kOutput:
      switch (slot) {
        case 7: case 10: case 12: case 13: case 15: case 17:
          return set(slot == 10 || slot == 12 ? "" : "p");
        case 8: return set("sspp");   // GetDisplayModeList
        case 18: return set("p");     // GetFrameStatistics(pStats)
        case 9: return set("ppc");    // FindClosestMatchingMode
        case 19: return set("sspp");  // GetDisplayModeList1
        case 20: return set("ppc");   // FindClosestMatchingMode1
        case 11: return set("cs");
        case 14: return set("p");
        case 16: return set("c");     // SetDisplaySurface
        case 21: return set("co", kChild, 5);  // DuplicateOutput
        case 23: return set("");      // SupportsOverlays -> BOOL
        case 24: return set("sp");    // CheckOverlaySupport(fmt,pFlags)
        case 25: return set("ssp");   // CheckOverlayColorSpaceSupport
        case 26: return set("csspo", kChild, 5);  // DuplicateOutput1
        case 27: return set("p");  // Output6 GetDesc1 (WCHAR override)
        case 28: return set("p");  // CheckHardwareCompositionSupport
      }
      return false;
    case kSwapChain:
      switch (slot) {
        case 7: return set("ri");
        case 8: case 22: return set(slot == 8 ? "ss" : "ssp");
        case 9: return set("sri");
        case 10: return set("sc");
        case 11: return set("po", kOutput);
        case 12: case 18: case 19: case 26: case 28: case 35:
          return set("p");
        case 13: return set("sssss");
        case 39: return set("ssssspa", kChild, 0, 0);
        case 14: return set("p");
        case 15: case 24: return set("o", kOutput);
        case 16: case 17: case 30: case 32: return set("p");
        case 20: return set("H");
        case 21: return set("ri");
        case 23: case 33: case 36: return set("", kChild, 0, -1,
                                             slot == 33);
        case 25: case 27: case 29: case 31: case 34: case 38: case 40:
          return set(slot == 29 ? "ss" : slot == 25 || slot == 34 ||
                     slot == 40 ? "p" : "s");
        case 37: return set("sp");
      }
      return false;
    case kDxgiDevice:
      switch (slot) {
        case 7: return set("o", kAdapter);
        case 8: return set("psspo", kChild, 5);
        case 9: return set("asp", kChild, 0, 1);
        case 10: return set("s");  // SetGPUThreadPriority(INT)
        case 11: return set("p");  // GetGPUThreadPriority(pPriority)
        case 12: return set("s");  // SetMaximumFrameLatency
        case 13: return set("p");
        case 14: return set("sas", kChild, 0, 0);
        case 15: return set("sap", kChild, 0, 0);
        case 16: return set("s");
        case 17: return set("");
        case 18: return set("sass", kChild, 0, 0);
        case 19: return set("sap", kChild, 0, 0);
      }
      return false;
    case kDevice:
      if (slot >= 3 && slot <= 6) return set("ppo", kChild, slot);
      if (slot >= 7 && slot <= 10) return set("cpo", kChild, slot);
      if (slot == 11) return set("pspso", kChild, 11);
      if (slot >= 12 && slot <= 18 && slot != 14)
        return set("psco", kChild, slot);
      if (slot == 14) return set("pspspssco", kChild, 14);
      if (slot == 19) return set("o", kChild, 19);
      if (slot >= 20 && slot <= 26) return set("po", kChild, slot);
      if (slot == 27 || slot == 44 || slot == 51 || slot == 62)
        return set("so", kContext);
      if (slot == 28 || slot == 48 || slot == 67) return set("sri");
      if (slot == 29) return set("sp");
      if (slot == 30) return set("ssp");
      if (slot == 31) return set("p");
      if (slot == 32) return set("ppppppppp");
      if (slot == 33) return set("sps");
      if (slot == 34) return set("rpp");
      if (slot == 35) return set("rsp");
      if (slot == 36) return set("rc");
      if (slot == 37 || slot == 38 || slot == 39 || slot == 42)
        return set("");
      if (slot == 40 || slot == 43 || slot == 50 || slot == 61)
        return set("o", kContext);
      if (slot == 41) return set("s");
      if (slot == 45 || slot == 46 || slot == 56 || slot == 60)
        return set("po", kChild, slot);
      if (slot == 47) return set("spss rpo", kChild, 47);
      if (slot == 49) return set("psri");
      if (slot == 52) return set("cppppsp");
      if (slot == 53) return set("sssp");
      if (slot == 54 || slot == 55) return set("ppo", kChild, slot - 49);
      if (slot >= 57 && slot <= 59) return set("cpo", kChild, slot - 50);
      if (slot == 63) return set("csppss");
      if (slot == 64) return set("psscsp");
      if (slot == 65) return set("sp");
      if (slot == 66) return set("s");
      if (slot == 68) return set("ssri");
      return false;
    case kContext: {
      // ID3D11DeviceContext 3-114 + Context1 115-133 + Context2
      // 134-143 + Context3 144-145 + Context4 146-147. Chars:
      // a/A COM array in/out (count=array_count arg), b/B second
      // array, q second COM out. Float/Map/shader-getter/wide
      // slots are hand overrides in bridge_context_override and
      // never reach here (53/55/56/74/76/82/98/102/107/141/142,
      // Map 14).
      if (slot == 3) return set("o", kDevice);
      if (slot == 4) return set("rpp");
      if (slot == 5) return set("rsp");
      if (slot == 6) return set("rc");
      // Setters with COM arrays: (Start,Num,array)
      if (slot==7||slot==8||slot==10||slot==16||slot==22||slot==25||
          slot==26||
          slot==31||slot==32||slot==59||slot==61||slot==62||slot==63||
          slot==65||slot==66||slot==67||slot==70||slot==71)
        return set("ssa", kChild, 0, 1);
      // Shader setters: (shader, classInstances, num)
      if (slot==9||slot==11||slot==23||slot==60||slot==64||slot==69)
        return set("cas", kChild, 0, 2);
      if (slot == 12) return set("sss");            // DrawIndexed
      if (slot == 13) return set("ss");             // Draw
      if (slot == 15) return set("cs");             // Unmap
      if (slot == 17) return set("c");              // IASetInputLayout
      if (slot == 18) return set("ssapp", kChild, 0, 1);  // IA VBs
      if (slot == 19) return set("css");            // IASetIndexBuffer
      if (slot == 20) return set("sssss");
      if (slot == 21) return set("ssss");
      if (slot == 24) return set("s");              // topology
      if (slot == 27 || slot == 28) return set("c");  // Begin/End
      if (slot == 29) return set("cpss");           // GetData
      if (slot == 30) return set("cs");             // SetPredication
      if (slot == 33) return set2("sac", kChild, 0, 0, kChild, 10, -1);
      if (slot == 34)  // OMSetRTAndUAV: RT array + UAV array
        return set2("sacssbp", kChild, 0, 0, kChild, 0, 4);
      if (slot == 35) return set("cps");            // OMSetBlendState
      if (slot == 36) return set("cs");
      if (slot == 37) return set("sap", kChild, 0, 0);  // SOSetTargets
      if (slot == 38) return set("");               // DrawAuto
      if (slot == 39 || slot == 40 || slot == 42) return set("cs");
      if (slot == 41) return set("sss");            // Dispatch
      if (slot == 43) return set("c");              // RSSetState
      if (slot == 44 || slot == 45) return set("sp");
      if (slot == 46) return set("csssscsp");       // CopySubresourceRegion
      if (slot == 47) return set("cc");             // CopyResource
      if (slot == 48) return set("csppss");         // UpdateSubresource
      if (slot == 49) return set("csc");            // CopyStructureCount
      if (slot >= 50 && slot <= 52) return set("cp");  // Clear RTV/UAV
      if (slot == 54) return set("c");              // GenerateMips
      if (slot == 57) return set("cscss");          // Resolve
      if (slot == 58) return set("cs");             // ExecuteCommandList
      if (slot == 68) return set("ssap", kChild, 0, 1);  // CSSetUAV
      // Getters (Start,Num,array-out); cslot = creation slot kind.
      auto get_arr = [&](uint32_t cs) { return set("ssA", kChild, cs, 1); };
      if (slot==72||slot==77||slot==81||slot==100||slot==104||slot==109)
        return get_arr(3);                          // constant buffers
      if (slot==73||slot==84||slot==87||slot==97||slot==101||slot==105)
        return get_arr(7);                          // SRVs
      if (slot==75||slot==85||slot==88||slot==99||slot==103||slot==108)
        return get_arr(23);                         // samplers
      if (slot == 106) return get_arr(8);           // CSGetUAV
      if (slot == 78) return set("o", kChild, 11);  // IAGetInputLayout
      if (slot == 79) return set("ssApp", kChild, 3, 1);
      if (slot == 80) return set("opp", kChild, 3); // IAGetIndexBuffer
      if (slot == 83) return set("p");              // topology out
      if (slot == 86) return set("op", kChild, 25); // GetPredication
      if (slot == 89)  // OMGetRenderTargets: RTV array + DSV out
        return set2("sAq", kChild, 9, 0, kChild, 10, -1);
      if (slot == 90)  // OMGetRTAndUAV
        return set2("sAqssB", kChild, 9, 0, kChild, 8, 4);
      if (slot == 91) return set("opp", kChild, 20);
      if (slot == 92) return set("op", kChild, 21);
      if (slot == 93) return set("sA", kChild, 3, 0);  // SOGetTargets
      if (slot == 94) return set("o", kChild, 22);  // RSGetState
      if (slot == 95 || slot == 96) return set("pp");
      if (slot == 110 || slot == 111) return set("");  // ClearState/Flush
      if (slot == 112 || slot == 113) return set("");
      if (slot == 114) return set("so", kChild, 112);  // FinishCmdList
      // Context1
      if (slot == 115) return set("csssscsps");
      if (slot == 116) return set("csppsss");
      if (slot == 117 || slot == 118) return set("c");
      if (slot >= 119 && slot <= 124)
        return set("ssapp", kChild, 0, 1);          // SetCB1
      if (slot >= 125 && slot <= 130)
        return set("ssApp", kChild, 3, 1);          // GetCB1
      if (slot == 131) return set("co", kChild, 47);
      if (slot == 132) return set("cpps");          // ClearView
      if (slot == 133) return set("cps");           // DiscardView1
      // Context2 (tiled resources + annotation; 141/142 override)
      if (slot == 134) return set("csspcsppps");    // UpdateTileMappings
      if (slot == 135) return set("cpcpps");
      if (slot == 136) return set("cppps");
      if (slot == 137) return set("cppcss");
      if (slot == 138) return set("cs");
      if (slot == 139) return set("cc");
      if (slot == 140) return set("");              // IsAnnotationEnabled
      if (slot == 143) return set("");              // EndEvent
      // Context3/4
      if (slot == 144) return set("s");
      if (slot == 145) return set("p");
      if (slot == 146 || slot == 147) return set("cs");  // Signal/Wait
      return false;
    }
    case kChild:
      if (slot == 3) return set("o", kDevice);
      if (slot == 4) return set("rpp");
      if (slot == 5) return set("rsp");
      if (slot == 6) return set("rc");
      if (cslot >= 3 && cslot <= 6) {  // resource
        if (slot == 7 || slot == 10) return set("p");
        if (slot == 8) return set("s");
        if (slot == 9) return set("");
      }
      if (cslot >= 7 && cslot <= 10) {  // view (+1 GetDesc1 slot 9)
        if (slot == 7) return set("o", kChild, 5);
        if (slot == 8 || slot == 9) return set("p");
      }
      if (cslot >= 3 && cslot <= 6 && slot == 11)
        return set("p");  // Texture1D/2D/3D1 GetDesc1
      if (cslot >= 24 && cslot <= 26 && slot == 7)
        return set("p");  // Query/Predicate/Counter GetDesc
      if (cslot == 100) {  // ClassInstance
        if (slot == 7) return set("o", kChild, 19);  // GetClassLinkage
        if (slot == 8) return set("p");              // GetDesc
        if (slot == 9) return set("pp");             // GetInstanceName
      }
      if ((cslot >= 20 && cslot <= 26) || cslot == 45 || cslot == 46 ||
          cslot == 56 || cslot == 60) {
        if (slot == 7) return set("p");  // state GetDesc
        if (slot == 8 || slot == 9) return set("p");  // GetDesc1/2
      }
      if (cslot == 19) {  // ClassLinkage
        if (slot == 7) return set("pso", kChild, 100);
        if (slot == 8) return set("psssso", kChild, 100);
      }
      return false;
    case kBlob:
      if (slot == 3 || slot == 4) return set("", kChild, 0, -1, true);
      return false;
    case kMultithread:
      if (slot == 3 || slot == 4 || slot == 6) return set("");
      if (slot == 5) return set("s");
      return false;
    case kDebug:
      if (slot == 3) return set("ss");
      if (slot == 4 || slot == 5) return set("s");
      if (slot == 6) return set("");
      return false;
    default:
      return false;
  }
}
uint64_t guest_arg(GuestCtx& c, int i) {
  if (i == 0) return c.gpr[RDX];
  if (i == 1) return c.gpr[8];
  if (i == 2) return c.gpr[9];
  uint64_t v = 0;
  // Freeze batch 2027-01-01: guest_read = VMA probe per stack
  // arg, 13k ctx calls/frame. Guest RSP stack is mapped by
  // construction in identity mode; direct read.
  if (c.identity_mem)
    std::memcpy(&v, guest_ptr(c, c.gpr[RSP] + 0x28 +
                                   (uint64_t)(i - 3) * 8), 8);
  else
    guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)(i - 3) * 8, v);
  return v;
}
// Fullscreen/resize transitions are window-message producers on
// Windows: DXGI mode change delivers WM_SIZE + WM_DISPLAYCHANGE to
// the window thread. Device 2026-12-28 waiter26: guest called
// SetFullscreenState(1) + ResizeTarget after Present, then every
// thread parked -- main in GetMessage (msgq=0), workers on condvar,
// IO on events. Our transition posted nothing, so a frame loop
// gated on the resize message never submitted the next frame.
// Occlusion/stereo status registrations (factory slots 18/19/21/22):
// stored, never forwarded to host (guest hwnd/msg/event are not host
// values). Signaled on Present OCCLUDED/failure -- was: event never
// signaled, window form forwarded to DXVK/SDL which cannot post into
// the guest queue, so an occlusion waiter parked INFINITE.
struct StatusReg { uint64_t hwnd = 0; uint32_t msg = 0; uint64_t event = 0; };
std::mutex g_status_m;
std::map<uint32_t, StatusReg> g_status_regs;  // cookie -> reg
uint32_t g_next_status_cookie = 1;
void signal_status_regs(const char* why) {
  std::vector<StatusReg> regs;
  { std::lock_guard<std::mutex> lk(g_status_m);
    for (auto& kv : g_status_regs) regs.push_back(kv.second); }
  for (auto& r : regs) {
    if (r.event) signal_event_handle(r.event);
    if (r.hwnd && r.msg) post_virtual_message(r.hwnd, r.msg, 1, 0);
  }
  if (!regs.empty())
    std::fprintf(stderr,
        "checkpoint dxgi status_signal why=%s regs=%zu\n", why, regs.size());
}
// Bridge swapchain wrapper state: fake path stored hwnd+desc at
// +40/+48, bridge path left them zero, so window-message producer
// fell back to global last hwnd + 1920x1080 guesses (coincidentally
// right in run_3, wrong for any other window/size).
void store_swapchain_state(GuestCtx& c, uint64_t wrap, uint64_t hwnd,
                           uint32_t w, uint32_t h, uint32_t fmt,
                           uint32_t cnt) {
  if (hwnd) guest_write(c, wrap + 40, hwnd);
  if (w) guest_write(c, wrap + 48, w);
  if (h) guest_write(c, wrap + 52, h);
  if (fmt) guest_write(c, wrap + 64, fmt);   // desc format @+48+16
  if (cnt) guest_write(c, wrap + 88, cnt);   // desc count @+48+40
}
void post_swapchain_window_message(GuestCtx* c, uint64_t self,
                                   const char* why,
                                   uint32_t arg_w = 0, uint32_t arg_h = 0) {
  uint32_t w = arg_w, h = arg_h;
  uint64_t hwnd = 0;
  if (c && self) {
    if (!w) guest_read(*c, self + 48, w);
    if (!h) guest_read(*c, self + 52, h);
    guest_read(*c, self + 40, hwnd);  // swapchain's own window
  }
  if (!w) w = 1280;
  if (!h) h = 720;
  if (!hwnd) hwnd = g_last_guest_hwnd.load();
  // WM_SIZE + WM_DISPLAYCHANGE + paint invalidation to the
  // swapchain's own hwnd (was: global last hwnd, stale desc size,
  // no WM_PAINT -- main dispatched SIZE then parked, paint_dirty=0).
  bool posted = post_resize_messages(hwnd, w, h);
  std::fprintf(stderr,
      "checkpoint dxgi window_message why=%s hwnd=0x%llx size=%ux%u "
      "posted=%d\n",
      why, (unsigned long long)hwnd, w, h, posted ? 1 : 0);
}
void bridge_milestone(Kind kind, int slot, uint32_t hr,
                      GuestCtx* c = nullptr, uint64_t self = 0) {
  if (kind == kSwapChain && (slot == 8 || slot == 22) &&
      ((int32_t)hr < 0 || hr == 0x087a0001u /*DXGI_STATUS_OCCLUDED*/)) {
    // Present failure/occlusion is still a producer completion:
    // release frame-latency waitable + signal occlusion regs, do
    // not count a present that never reached the screen. Was:
    // early-return, latency waiter parked INFINITE after
    // surface-lost/device-removed.
    if (c && self) { uint64_t ev = 0; guest_read(*c, self + 224, ev);
      if (ev && !release_semaphore_handle(ev)) signal_event_handle(ev); }
    if (hr == 0x087a0001u) g_present_occluded++;
    g_bb_touched_frame.store(false);
    g_last_present_draw.store(g_draw.load());
    signal_status_regs(hr == 0x087a0001u ? "present_occluded"
                                         : "present_failed");
    std::fprintf(stderr,
        "checkpoint dxvk_bridge Present hr=0x%x occluded=%d "
        "latency_released=1 count_unchanged=%llu\n",
        hr, hr == 0x087a0001u ? 1 : 0,
        (unsigned long long)dx11_present_count());
    return;
  }
  if ((int32_t)hr < 0) return;
  if (kind == kSwapChain && slot == 29) {  // SetSourceSize (bridge)
    if (c && self) {
      store_swapchain_state(*c, self, 0, (uint32_t)c->gpr[RDX],
                            (uint32_t)c->gpr[8], 0, 0);
      post_swapchain_window_message(c, self, "SetSourceSize",
                                    (uint32_t)c->gpr[RDX],
                                    (uint32_t)c->gpr[8]);
    }
    return;
  }
  if (kind == kSwapChain && slot == 31) {  // SetMaximumFrameLatency
    if (c && self) set_field32(*c, self, 216, (uint32_t)c->gpr[RDX]);
    return;
  }
  if (kind == kSwapChain && (slot == 8 || slot == 22)) {
    if (!g_init) dx11_init(nullptr);
    if (g_draw.load() > g_last_present_draw.load() &&
        !g_bb_touched_frame.load())
      g_frames_no_bb++;
    g_bb_touched_frame.store(false);
    g_last_present_draw.store(g_draw.load());
    dx11_present();
    // Frame-latency waitable (slot 33 override below): Present
    // re-signals it like the fake path. Bridge Present never did,
    // so a guest waiting on it after Present #1 parked INFINITE
    // (device 2026-12-28 presents=1 stall candidate).
    if (c && self) { uint64_t ev = 0; guest_read(*c, self + 224, ev);
      if (ev && !release_semaphore_handle(ev)) signal_event_handle(ev); }
    if (dx11_present_count() <= 3) milestone_note("present");
    // Periodic summary: milestone lines used to stop at present=3,
    // so the status line / exported log showed stale draw/shader
    // counters while presents ran to 120 (2026-12-28 log; screen
    // draw=1, log milestone draw=0). Every 60 presents keeps the
    // tail truthful without spam.
    else if (dx11_present_count() % 60 == 0) {
      milestone_print("present_periodic");
      draw_probe_print();
    }
    if (dx11_present_count() <= 3 || dx11_present_count() % 60 == 0) {
      std::fprintf(stderr, "checkpoint dxvk_bridge Present count=%llu\n",
                   (unsigned long long)dx11_present_count());
      // Crash 2027-01-01: log tail stopped exactly at Present
      // 5220, buffered lines after it lost with the process.
      // Flush every periodic summary so the exported tail is
      // the real tail (60 presents ~3.4s at Nero-scene FPS).
      std::fflush(stderr);
    }
  } else if (kind == kSwapChain &&
             (slot == 10 || slot == 13 || slot == 14 || slot == 39)) {
    // SetFullscreenState / ResizeBuffers / ResizeTarget /
    // ResizeBuffers1 (bridge). Slot 39 was missing: a guest
    // resizing via IDXGISwapChain3::ResizeBuffers1 got no WM_SIZE
    // producer message (fake path already posted it).
    uint32_t aw = 0, ah = 0;
    if (c && (slot == 13 || slot == 39)) {
      aw = (uint32_t)c->gpr[8]; ah = (uint32_t)c->gpr[9];
    } else if (c && slot == 14 && c->gpr[RDX]) {
      guest_read(*c, c->gpr[RDX], aw); guest_read(*c, c->gpr[RDX] + 4, ah);
    }
    if (c && self) {  // wrapper state tracks guest size/fullscreen
      if (aw || ah) store_swapchain_state(*c, self, 0, aw, ah, 0, 0);
      if (slot == 10) set_field32(*c, self, 32, c->gpr[RDX] ? 1 : 0);
    }
    post_swapchain_window_message(c, self,
        slot == 10 ? "SetFullscreenState" :
        slot == 13 ? "ResizeBuffers" :
        slot == 39 ? "ResizeBuffers1" : "ResizeTarget", aw, ah);
  } else if (kind == kSwapChain && slot == 9) {
    milestone_note("getbuffer");
  } else if (kind == kFactory &&
             (slot == 10 || slot == 15 || slot == 16 || slot == 24)) {
    milestone_note("swapchain_create");
  } else if (kind == kContext) {
    // Freeze batch 2027-01-02 (Vergil transition presents9900
    // com17122/frame frame111ms): every context call took shared
    // atomic RMWs (ctx_slot + last_ctx store + prerequisite +
    // cat load/inc) bouncing cache lines across deferred-context
    // threads. TLS-batch like frame_kinds; first milestone still
    // immediate via the load==0 path.
    static thread_local uint64_t pend_slot[160] = {};
    static thread_local uint64_t pend_pre[5] = {};
    static thread_local uint64_t pend_cat[8] = {};
    static thread_local unsigned pend_n = 0;
    auto publish = [&]() {
      for (int i = 0; i < 160; i++) if (pend_slot[i]) {
        g_ctx_slot[i].fetch_add(pend_slot[i], std::memory_order_relaxed);
        pend_slot[i] = 0; }
      std::atomic<uint64_t>* pre[5] = {&g_vs_set,&g_ps_set,&g_ia_vb,&g_ia_ib,&g_ia_topo};
      for (int i = 0; i < 5; i++) if (pend_pre[i]) {
        pre[i]->fetch_add(pend_pre[i], std::memory_order_relaxed); pend_pre[i] = 0; }
      std::atomic<uint64_t>* cats[8] = {&g_draw,&g_dispatch,&g_clear,&g_om_rt,
                                        &g_viewport,&g_ia_layout,&g_flush,&g_clear};
      for (int i = 0; i < 7; i++) if (pend_cat[i]) {
        cats[i]->fetch_add(pend_cat[i], std::memory_order_relaxed); pend_cat[i] = 0; }
      pend_n = 0;
    };
    if (slot>=0 && slot<160) {
      pend_slot[slot]++;
      static thread_local int last_slot_tls = -1;
      if (slot != last_slot_tls) {
        last_slot_tls = slot;
        g_last_ctx_slot.store(slot, std::memory_order_relaxed);
      }
    }
    if (c) {  // non-null prerequisite sets only; null unbind != ready
      if (slot==11 && c->gpr[RDX]) pend_pre[0]++;
      else if (slot==9 && c->gpr[RDX]) pend_pre[1]++;
      else if (slot==18) pend_pre[2]++;
      else if (slot==19 && c->gpr[RDX]) pend_pre[3]++;
      else if (slot==24 && c->gpr[RDX]) pend_pre[4]++;
    }
    auto cat = [&](std::atomic<uint64_t>& ctr, const char* name) {
      int idx = &ctr==&g_draw?0:&ctr==&g_dispatch?1:&ctr==&g_clear?2:
                &ctr==&g_om_rt?3:&ctr==&g_viewport?4:&ctr==&g_ia_layout?5:6;
      if (ctr.load(std::memory_order_relaxed) == 0 && pend_cat[idx] == 0)
        milestone_note(name);
      else pend_cat[idx]++;
    };
    if (++pend_n >= 256) publish();
    if (c && (slot==33||slot==34)) {
      // Backbuffer bind identity only: no host COM calls here
      // (render-thread churn regressed stable run, see above).
      uint64_t num = c->gpr[RDX]; if (num > 8) num = 8;
      // Array + wrappers already validated in bridge_dispatch
      // before call_host: direct reads, no page probe per RTV.
      for (uint64_t i = 0; i < num; i++) {
        uint64_t rtv = 0;
        if (c->gpr[8] && c->identity_mem)
          std::memcpy(&rtv, guest_ptr(*c, c->gpr[8] + i * 8), 8);
        else if (c->gpr[8]) guest_read(*c, c->gpr[8] + i * 8, rtv);
        if (!rtv || !guest_range(*c, rtv, 240)) continue;
        uint32_t mark = 0;
        if (c->identity_mem)
          std::memcpy(&mark, guest_ptr(*c, rtv) + 224, 4);
        else mark = field32(*c, rtv, 224);
        if (mark == 2) {
          if (g_bb_bind.fetch_add(1) == 0)
            std::fprintf(stderr,
              "checkpoint d3d11 first_bb_bind slot=%d rtv=0x%llx presents=%llu\n",
              slot, (unsigned long long)rtv,
              (unsigned long long)dx11_present_count());
          g_bb_touched_frame.store(true);
          g_bb_ctx_guest.store(self);
        }
      }
    }
    if (c && (slot==46||slot==47||slot==57)) {
      // CopySubresourceRegion/CopyResource/ResolveSubresource dst=rdx.
      uint64_t dst = c->gpr[RDX];
      if (dst && guest_range(*c, dst, 240) &&
          field32(*c, dst, 224) == 1) {
        if (g_bb_copy.fetch_add(1) == 0)
          std::fprintf(stderr,
            "checkpoint d3d11 first_bb_copy slot=%d dst=0x%llx src=0x%llx presents=%llu\n",
            slot, (unsigned long long)dst,
            (unsigned long long)c->gpr[8],
            (unsigned long long)dx11_present_count());
        g_bb_touched_frame.store(true);
      }
    }
    if (c && slot==50) {  // ClearRenderTargetView(rtv,color)
      uint64_t rtv = c->gpr[RDX];
      if (rtv && guest_range(*c, rtv, 240) &&
          field32(*c, rtv, 224) == 2) {
        uint64_t n = g_bb_clear.fetch_add(1) + 1;
        g_bb_touched_frame.store(true);
        // Clear colour (capped): bb_clear=presents every run; if
        // the guest clears bb non-black after composite, order is
        // the bug; black clear + bb_pixel black = composite/HDR.
        if ((n <= 4 || n % 1200 == 0) && c->gpr[8] &&
            guest_range(*c, c->gpr[8], 16)) {
          float col[4] = {};
          for (int i = 0; i < 4; i++)
            guest_read(*c, c->gpr[8] + i * 4, col[i]);
          std::fprintf(stderr,
              "checkpoint d3d11 bb_clear_color count=%llu "
              "rgba=%.3f,%.3f,%.3f,%.3f presents=%llu\n",
              (unsigned long long)n, (double)col[0], (double)col[1],
              (double)col[2], (double)col[3],
              (unsigned long long)dx11_present_count());
        }
      }
    }
    if (slot==41||slot==42) {
      // Dispatch/DispatchIndirect are compute, not graphics draw:
      // draw=1 in run_0_44ef was one Dispatch, graphics draw was 0
      // (om_rt=0 viewport=0). Count them separately, honestly.
      cat(g_dispatch, "dispatch");
    }
    else if (slot==12||slot==13||slot==20||slot==21||slot==38||slot==39||
        slot==40) {
      if (g_draw.load()==0)
        std::fprintf(stderr,"checkpoint d3d11 first_draw slot=%d presents=%llu\n",
          slot,(unsigned long long)dx11_present_count());
      cat(g_draw, "draw");
    }
    else if (slot>=50 && slot<=53) cat(g_clear, "clear");
    else if (slot==33||slot==34) {
      // First-binding values (audit 2026-12-28): device logs showed
      // om_rt=0 with no bridge_com slot33/34 line at all, i.e. the
      // guest had not reached binding yet -- not a binding failure.
      // Log num/rtv0/dsv once so the first real bind is visible.
      if (c && g_om_rt.load()==0) {
        uint64_t rtv0=0; if (c->gpr[8]) guest_read(*c, c->gpr[8], rtv0);
        std::fprintf(stderr,"checkpoint d3d11 first_om_bind slot=%d num=%llu rtv0=0x%llx dsv=0x%llx\n",
          slot,(unsigned long long)c->gpr[RDX],
          (unsigned long long)rtv0,(unsigned long long)c->gpr[9]);
      }
      cat(g_om_rt, "om_rt");
    }
    else if (slot==44) {
      if (c && g_viewport.load()==0) {
        float w=0,h=0;
        if (c->gpr[8]) { guest_read(*c,c->gpr[8]+8,w); guest_read(*c,c->gpr[8]+12,h); }
        std::fprintf(stderr,"checkpoint d3d11 first_viewport num=%llu w=%.0f h=%.0f\n",
          (unsigned long long)c->gpr[RDX],(double)w,(double)h);
      }
      cat(g_viewport, "viewport");
    }
    else if (slot==17) cat(g_ia_layout, "ia_layout");
    else if (slot==111) cat(g_flush, "flush");
    if (slot==12 && g_draw.load() <= 3)
      std::fprintf(stderr, "checkpoint dxvk_bridge context slot=%d draw=%llu\n",
                   slot, (unsigned long long)g_draw.load());
  } else if (kind == kDevice && slot >= 3 && slot <= 28) {
    auto cat = [&](std::atomic<uint64_t>& ctr, const char* name) {
      if (ctr.load() == 0) milestone_note(name); else ctr++;
    };
    if (slot == 3) cat(g_buffer, "buffer");
    else if (slot >= 4 && slot <= 6) cat(g_texture, "texture");
    else if (slot == 7 || slot == 8) cat(g_view, "view");
    else if (slot == 9) cat(g_rtv, "rtv");
    else if (slot == 10) cat(g_dsv, "dsv");
    else if (slot == 11) cat(g_input_layout, "input_layout");
    else if (slot >= 12 && slot <= 18) cat(g_shader, "shader");
    else if (slot >= 20 && slot <= 23) cat(g_state, "state");
  }
}

// WCHAR desc override (Spider-Man repo idea, clean-room): dxvk-native
// structs use host wchar_t (4B on Android/Linux), guest Win64 WCHAR
// is UTF-16 (2B). Passing the guest desc pointer straight to DXVK
// for Adapter/Output GetDesc would write a 4-byte-wchar description
// over the guest buffer (corruption past the struct). Call host into
// a host-sized buffer, translate name to UTF-16, copy fields at
// guest offsets. Covers DXGI_ADAPTER_DESC/1/2/3 + OUTPUT_DESC/1.
void host_wide_to_guest(GuestCtx& c, uint64_t dst, const uint8_t* src,
                        int max_chars) {
  int out = 0;
  for (int i = 0; i < max_chars && out < max_chars - 1; i++) {
    uint32_t cp = 0;
    std::memcpy(&cp, src + i * sizeof(wchar_t), sizeof(wchar_t));
    if (!cp) break;
    if (cp >= 0x10000 && out + 2 < max_chars) {
      cp -= 0x10000;
      guest_write(c, dst + out * 2, (uint16_t)(0xD800 + (cp >> 10)));
      guest_write(c, dst + (out + 1) * 2,
                  (uint16_t)(0xDC00 + (cp & 0x3FF)));
      out += 2;
    } else {
      guest_write(c, dst + out * 2, (uint16_t)cp);
      out++;
    }
  }
  guest_write(c, dst + out * 2, (uint16_t)0);
}
bool bridge_wchar_desc(GuestCtx& c, Kind kind, int slot, void* host,
                       bool* handled) {
  *handled = false;
  bool adapter = kind == kAdapter &&
                 (slot == 8 || slot == 10 || slot == 11 || slot == 18);
  bool output = kind == kOutput && (slot == 7 || slot == 27);
  if (!adapter && !output) return true;
  *handled = true;
  uint64_t desc = c.gpr[RDX];
  uint32_t guest_size = adapter ? (slot == 8 ? 304 : slot == 11 ? 316 : 312)
                                : (slot == 7 ? 96 : 148);
  if (!desc || !guest_range(c, desc, guest_size)) {
    c.gpr[RAX] = kEInvalidArg; return true;
  }
  std::vector<uint8_t> hb(768, 0);
  uint64_t ha[11] = {(uint64_t)(uintptr_t)hb.data()};
  uint32_t hr = (uint32_t)call_host(host, slot, ha);
  if ((int32_t)hr < 0) { c.gpr[RAX] = hr; return true; }
  std::memset(guest_ptr(c, desc), 0, guest_size);
  auto rd32 = [&](size_t off) { uint32_t v; std::memcpy(&v, hb.data()+off,4); return v; };
  auto rd64 = [&](size_t off) { uint64_t v; std::memcpy(&v, hb.data()+off,8); return v; };
  if (adapter) {
    size_t name_b = 128 * sizeof(wchar_t);
    host_wide_to_guest(c, desc, hb.data(), 128);
    guest_write(c, desc + 256, rd32(name_b));      // VendorId
    guest_write(c, desc + 260, rd32(name_b + 4));  // DeviceId
    guest_write(c, desc + 264, rd32(name_b + 8));  // SubSysId
    guest_write(c, desc + 268, rd32(name_b + 12)); // Revision
    size_t mem = (name_b + 16 + 7) & ~size_t(7);
    guest_write(c, desc + 272, rd64(mem));         // DedicatedVideo
    guest_write(c, desc + 280, rd64(mem + 8));     // DedicatedSystem
    guest_write(c, desc + 288, rd64(mem + 16));    // SharedSystem
    guest_write(c, desc + 296, rd64(mem + 24));    // AdapterLuid
    if (slot != 8) guest_write(c, desc + 304, rd32(mem + 32));  // Flags
    if (slot == 11) {  // Desc2 granularity enums
      guest_write(c, desc + 308, rd32(mem + 36));
      guest_write(c, desc + 312, rd32(mem + 40));
    }
  } else {
    size_t name_b = 32 * sizeof(wchar_t);
    host_wide_to_guest(c, desc, hb.data(), 32);
    for (int i = 0; i < 4; i++)  // DesktopCoordinates RECT
      guest_write(c, desc + 64 + i * 4, rd32(name_b + i * 4));
    // Virtual display is 1280x720 everywhere (user 2026-12-28);
    // host DXVK reports the panel, guest must see one display.
    guest_write(c, desc + 64, (uint32_t)0);
    guest_write(c, desc + 68, (uint32_t)0);
    guest_write(c, desc + 72, (uint32_t)1280);
    guest_write(c, desc + 76, (uint32_t)720);
    guest_write(c, desc + 80, rd32(name_b + 16));  // AttachedToDesktop
    guest_write(c, desc + 84, rd32(name_b + 20));  // Rotation
    size_t mon = (name_b + 24 + 7) & ~size_t(7);
    guest_write(c, desc + 88, rd64(mon));          // Monitor (host ptr,
                                                   // guest only compares)
    if (slot == 27) {  // Desc1 tail: bits/colorspace/primaries/lum.
      size_t tail_h = mon + 8, tail_g = 96;
      for (int i = 0; i < 13; i++)
        guest_write(c, desc + tail_g + i * 4, rd32(tail_h + i * 4));
    }
  }
  static std::atomic<int> logs{0};
  if (logs.fetch_add(1) < 8)
    std::fprintf(stderr,
        "checkpoint dxvk_bridge wchar_desc kind=%u slot=%d guest_size=%u\n",
        kind, slot, guest_size);
  c.gpr[RAX] = kSOk;
  return true;
}
// Context hand overrides: ABI shapes the signature engine cannot
// express. Returns true when handled.
struct MapBacking { uint64_t guest = 0; void* host_data = nullptr;
                    size_t bytes = 0; void* staging = nullptr;
                    void* orig = nullptr; uint32_t map_type = 0; };
std::mutex g_map_m;
std::map<std::pair<void*,uint32_t>, MapBacking> g_maps;
bool bridge_context_override(GuestCtx& c, int slot, uint64_t self,
                             void* host, bool* handled) {
  *handled = false;
  void** vt = host_vtable(host);
  auto guest_com = [&](uint64_t g) -> void* {
    void* h = g ? validated_host_ptr(c, g) : nullptr;
    if (g && !h) log_array_guard(c, kContext, slot, -1, g, "skip");
    return h;
  };
  if (slot == 53) {  // ClearDepthStencilView(view,flags,float,stencil)
    *handled = true;
    void* view = guest_com(c.gpr[RDX]);
    if (c.gpr[RDX] && !view) { c.gpr[RAX] = kEInvalidArg; return true; }
    float depth; std::memcpy(&depth, c.ymm[3], 4);  // Win64: 4th arg -> xmm3
    using Fn = void (*)(void*, void*, uint32_t, float, uint8_t);
    reinterpret_cast<Fn>(vt[slot])(host, view, (uint32_t)c.gpr[8],
                                   depth, (uint8_t)guest_arg(c, 3));
    bridge_milestone(kContext, slot, 0);
    c.gpr[RAX] = 0; return true;
  }
  if (slot == 55) {  // SetResourceMinLOD(resource,float xmm2)
    *handled = true;
    void* res = guest_com(c.gpr[RDX]);
    if (c.gpr[RDX] && !res) { c.gpr[RAX] = kEInvalidArg; return true; }
    float lod; std::memcpy(&lod, c.ymm[2], 4);  // Win64: 3rd arg -> xmm2
    using Fn = void (*)(void*, void*, float);
    reinterpret_cast<Fn>(vt[slot])(host, res, lod);
    c.gpr[RAX] = 0; return true;
  }
  if (slot == 56) {  // GetResourceMinLOD(resource) -> float xmm0
    *handled = true;
    void* res = guest_com(c.gpr[RDX]);
    if (c.gpr[RDX] && !res) { c.gpr[RAX] = kEInvalidArg; return true; }
    using Fn = float (*)(void*, void*);
    float lod = reinterpret_cast<Fn>(vt[slot])(host, res);
    std::memset(c.ymm[0], 0, 16); std::memcpy(c.ymm[0], &lod, 4);
    c.gpr[RAX] = 0; return true;
  }
  if (slot == 14) {  // Map(resource,sub,type,flags,pMapped)
    *handled = true;
    void* res = guest_com(c.gpr[RDX]);
    uint64_t pm = guest_arg(c, 4);
    if ((c.gpr[RDX] && !res) || !pm || !guest_range(c, pm, 16)) {
      c.gpr[RAX] = kEInvalidArg; return true;
    }
    struct Mapped { void* pData; uint32_t row, depth; } hm{};
    uint64_t ha[11] = {(uint64_t)(uintptr_t)res, c.gpr[8], c.gpr[9],
                       guest_arg(c, 3), (uint64_t)(uintptr_t)&hm};
    uint32_t hr = (uint32_t)call_host(host, slot, ha);
    void* staging = nullptr;
    if ((int32_t)hr < 0) {
      // Device 2026-12-29 run_10: first Map ever, MapType=READ,
      // DXVK E_INVALIDARG, guest FatalAppExitW mapresource --
      // presents=3434 draw=1320, sig11_guard=0, so the resource
      // itself is not CPU-readable (DEFAULT usage / no CPUAccess).
      // Synthesize the staging readback the guest skipped: same
      // desc, Usage=STAGING, BindFlags=0, CPUAccess for the map
      // type, CopyResource, Map staging. Unmap releases staging
      // (and copies back for write types). Logger names the
      // original desc usage/cpu/bind so the root stays proven.
      uint32_t cslot = field32(c, c.gpr[RDX], 212);
      uint32_t mtype = (uint32_t)c.gpr[9];
      static std::atomic<uint64_t> map_fb{0};
      uint64_t n = map_fb.fetch_add(1) + 1;
      bool log_fb = n <= 16 || n % 1000 == 0;
      if (hr != 0x80070057u || cslot < 3 || cslot > 6 ||
          mtype < 1 || mtype > 5) {
        if (log_fb)
          std::fprintf(stderr,
              "checkpoint map_fail count=%llu res=0x%llx cslot=%u "
              "sub=%llu type=%u flags=0x%llx hr=0x%x fallback=none\n",
              (unsigned long long)n, (unsigned long long)c.gpr[RDX],
              cslot, (unsigned long long)c.gpr[8], mtype,
              (unsigned long long)guest_arg(c, 3), hr);
        c.gpr[RAX] = hr; return true;
      }
      // Desc field offsets per resource type (creation slot).
      struct Off { int usage, bind, cpu, misc; };
      static const Off offs[4] = {{4,8,12,16},      // Buffer
                                  {16,20,24,28},    // Texture1D
                                  {28,32,36,40},    // Texture2D
                                  {20,24,28,32}};   // Texture3D
      Off o = offs[cslot - 3];
      uint8_t desc[64] = {};
      uint64_t gd[11] = {(uint64_t)(uintptr_t)desc};
      call_host(res, 10, gd);  // GetDesc
      auto rd = [&](int at) { uint32_t v; std::memcpy(&v, desc+at, 4);
                              return v; };
      auto wr = [&](int at, uint32_t v) { std::memcpy(desc+at, &v, 4); };
      uint32_t usage0 = rd(o.usage), bind0 = rd(o.bind),
               cpu0 = rd(o.cpu);
      wr(o.usage, 3);  // D3D11_USAGE_STAGING
      wr(o.bind, 0);
      wr(o.cpu, mtype == 1 ? 0x20000u :
                mtype == 3 ? 0x30000u : 0x10000u);
      wr(o.misc, cslot == 3 ? (rd(o.misc) & 0x40u) : 0);
      if (cslot == 5) { wr(20, 1); wr(24, 0); }  // SampleDesc 1/0
      uint64_t owner = 0; guest_read(c, self + 16, owner);
      void* dev = owner ? validated_host_ptr(c, owner) : nullptr;
      bool dev_ref = false;
      if (!dev) {  // context GetDevice (host ref, released below)
        void* d = nullptr;
        uint64_t ga2[11] = {(uint64_t)(uintptr_t)&d};
        call_host(host, 3, ga2);
        dev = d; dev_ref = d != nullptr;
      }
      uint32_t chr = 0x80004005u, mhr = 0;
      if (dev) {
        uint64_t ca[11] = {(uint64_t)(uintptr_t)desc, 0,
                           (uint64_t)(uintptr_t)&staging};
        chr = (uint32_t)call_host(dev, (int)cslot, ca);
        if ((int32_t)chr >= 0 && staging) {
          if (mtype != 4) {  // not WRITE_DISCARD: preserve contents
            uint64_t cp[11] = {(uint64_t)(uintptr_t)staging,
                               (uint64_t)(uintptr_t)res};
            call_host(host, 47, cp);  // CopyResource
          }
          uint64_t ma[11] = {(uint64_t)(uintptr_t)staging, c.gpr[8],
                             c.gpr[9], 0, (uint64_t)(uintptr_t)&hm};
          mhr = (uint32_t)call_host(host, slot, ma);
          if ((int32_t)mhr < 0) {
            uint64_t ra[11] = {}; call_host(staging, 2, ra);
            staging = nullptr;
          }
        } else staging = nullptr;
      }
      if (dev_ref) { uint64_t ra[11] = {}; call_host(dev, 2, ra); }
      if (log_fb)
        std::fprintf(stderr,
            "checkpoint map_fallback count=%llu res=0x%llx cslot=%u "
            "sub=%llu type=%u usage=%u bind=0x%x cpu=0x%x hr=0x%x "
            "create_hr=0x%x map_hr=0x%x staging=%d\n",
            (unsigned long long)n, (unsigned long long)c.gpr[RDX],
            cslot, (unsigned long long)c.gpr[8], mtype, usage0,
            bind0, cpu0, hr, chr, mhr, staging ? 1 : 0);
      if (!staging) { c.gpr[RAX] = hr; return true; }
      hr = mhr;
    }
    uint64_t gp = 0;
    if (c.identity_mem) {
      gp = guest_untag((uint64_t)(uintptr_t)hm.pData);
      if (staging) {
        std::lock_guard<std::mutex> lk(g_map_m);
        g_maps[{res, (uint32_t)c.gpr[8]}] =
            {0, hm.pData, 0, staging, res, (uint32_t)c.gpr[9]};
      }
    } else if (hm.pData) {
      // Flat guest memory (host test): copy into guest backing,
      // copy back on Unmap. Size from pitches (depth pitch when
      // present, else 256 rows) capped 64MB.
      size_t bytes = hm.depth ? hm.depth
                              : (size_t)hm.row * 256;
      if (!bytes) bytes = 4096;
      if (bytes > (64ull << 20)) bytes = 64ull << 20;
      gp = alloc_guest(c, bytes);
      if (!gp) { c.gpr[RAX] = kEFail; return true; }
      std::memcpy(guest_ptr(c, gp), hm.pData, bytes);
      std::lock_guard<std::mutex> lk(g_map_m);
      g_maps[{res, (uint32_t)c.gpr[8]}] =
          {gp, hm.pData, bytes, staging, res, (uint32_t)c.gpr[9]};
    }
    guest_write(c, pm, gp);
    guest_write(c, pm + 8, hm.row);
    guest_write(c, pm + 12, hm.depth);
    c.gpr[RAX] = hr; return true;
  }
  if (slot == 15) {  // Unmap(resource,sub)
    void* res = guest_com(c.gpr[RDX]);
    MapBacking mb; bool have = false;
    {
      std::lock_guard<std::mutex> lk(g_map_m);
      auto it = g_maps.find({res, (uint32_t)c.gpr[8]});
      if (it != g_maps.end()) {
        mb = it->second; have = true; g_maps.erase(it);
      }
    }
    if (have && !c.identity_mem && mb.guest && mb.host_data)
      std::memcpy(mb.host_data, guest_ptr(c, mb.guest), mb.bytes);
    if (have && mb.staging) {
      // Staging fallback: Unmap staging, copy back for write
      // types, release. Guest Unmap of the original is done.
      *handled = true;
      uint64_t ua[11] = {(uint64_t)(uintptr_t)mb.staging, c.gpr[8]};
      call_host(host, slot, ua);
      if (mb.map_type >= 2 && mb.orig) {
        uint64_t cp[11] = {(uint64_t)(uintptr_t)mb.orig,
                           (uint64_t)(uintptr_t)mb.staging};
        call_host(host, 47, cp);  // CopyResource back
      }
      uint64_t ra[11] = {}; call_host(mb.staging, 2, ra);
      c.gpr[RAX] = 0; return true;
    }
    // fall through to generic dispatch for the host Unmap call
    return true;
  }
  if (slot == 30) {  // SetPredication(predicate, value): lazy-aware
    *handled = true;
    uint64_t pred_g = c.gpr[RDX];
    void* pred_h = pred_g ? materialize_query(c, pred_g) : nullptr;
    if (pred_g && !pred_h) { c.gpr[RAX] = kEInvalidArg; return true; }
    uint64_t ha[11] = {(uint64_t)(uintptr_t)pred_h, c.gpr[8]};
    call_host(host, slot, ha);
    c.gpr[RAX] = 0; return true;
  }
  if (slot == 27 || slot == 28 || slot == 29) {
    // Begin/End/GetData(async[,pData,size,flags]). Device 2026-12-28
    // APK: after CreateQuery (device slot24) dispatch crept ~1800/s
    // with heartbeat last=slot24 and swapchains=0 -- a query poll
    // loop is invisible because bridge_com logs only the first call
    // per slot. Log counts here, flush+retry on S_FALSE, and after a
    // bounded number of S_FALSE polls synthesize completion data by
    // query type (fake/Termux path returns S_OK zeroed and the game
    // progresses; a query begun on a deferred context that is never
    // executed, or with no work submitted yet, otherwise polls
    // S_FALSE forever in DXVK). Real host data wins whenever DXVK
    // returns it within the bound.
    *handled = true;
    uint64_t async_g = c.gpr[RDX];
    void* async_h = materialize_query(c, async_g);
    if (!async_g || !async_h) { c.gpr[RAX] = kEInvalidArg; return true; }
    uint32_t qtype = field32(c, async_g, 216);
    static std::atomic<uint64_t> begin_n{0}, end_n{0}, getdata_n{0};
    if (slot == 27 || slot == 28) {
      uint64_t n = (slot == 27 ? begin_n : end_n)++;
      set_field32(c, async_g, 224, 0);  // reset GetData poll count
      uint64_t ha[11] = {(uint64_t)(uintptr_t)async_h};
      call_host(host, slot, ha);
      if (n < 4 || (n + 1) % 1000 == 0)
        std::fprintf(stderr,
            "checkpoint bridge_query %s count=%llu type=%u async=0x%llx\n",
            slot == 27 ? "Begin" : "End", (unsigned long long)(n + 1),
            qtype, (unsigned long long)async_g);
      c.gpr[RAX] = 0; return true;
    }
    uint64_t pdata = c.gpr[8], size = c.gpr[9], flags = guest_arg(c, 3);
    if (size && (!pdata || !guest_range(c, pdata, (size_t)size))) {
      c.gpr[RAX] = kEInvalidArg; return true;
    }
    uint64_t n = getdata_n++;
    uint64_t ha[11] = {(uint64_t)(uintptr_t)async_h,
                       size ? (uint64_t)(uintptr_t)guest_ptr(c, pdata) : 0,
                       size, flags};
    uint32_t hr = (uint32_t)call_host(host, slot, ha);
    if (hr == 1) {  // S_FALSE: not ready -- flush and retry once
      uint64_t hf[11] = {};
      call_host(host, 111, hf);  // Flush
      hr = (uint32_t)call_host(host, slot, ha);
    }
    if (n < 4 || (n + 1) % 1000 == 0)
      std::fprintf(stderr,
          "checkpoint bridge_query GetData count=%llu type=%u size=%llu "
          "flags=0x%llx hr=0x%x\n",
          (unsigned long long)(n + 1), qtype,
          (unsigned long long)size, (unsigned long long)flags, hr);
    if (hr != 1) { c.gpr[RAX] = hr; return true; }
    uint32_t polls = field32(c, async_g, 224) + 1;
    set_field32(c, async_g, 224, polls);
    if (polls < 32) { c.gpr[RAX] = 1; return true; }  // S_FALSE, bounded
    // Bounded fallback: completion data by D3D11_QUERY type.
    if (size && pdata) {
      std::memset(guest_ptr(c, pdata), 0, (size_t)size);
      auto put32 = [&](uint64_t off, uint32_t v) {
        if (size >= off + 4) guest_write(c, pdata + off, v);
      };
      auto put64 = [&](uint64_t off, uint64_t v) {
        if (size >= off + 8) guest_write(c, pdata + off, v);
      };
      uint64_t now_ns = (uint64_t)std::chrono::duration_cast<
          std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      switch (qtype) {
        case 0: put32(0, 1); break;              // EVENT: TRUE
        case 2: put64(0, now_ns); break;         // TIMESTAMP (1GHz)
        case 3: put64(0, 1000000000ull);         // TIMESTAMP_DISJOINT
                put32(8, 0); break;              //   Frequency, !Disjoint
        case 5: case 7: case 12: case 13:
        case 14: case 15: put32(0, 1); break;    // predicates: TRUE
        default: break;  // occlusion/SO/pipeline stats: zeroed
      }
    }
    if (polls == 32)
      std::fprintf(stderr,
          "checkpoint bridge_query GetData fallback S_OK type=%u "
          "polls=%u async=0x%llx (host S_FALSE after flush)\n",
          qtype, polls, (unsigned long long)async_g);
    c.gpr[RAX] = 0; return true;
  }
  // Shader getters: (ppShader, ppClassInstances, pNumInstances)
  static const struct { int slot; uint32_t cs; } kShaderGet[] = {
    {74,15},{76,12},{82,13},{98,16},{102,17},{107,18}};
  for (auto& e : kShaderGet) if (slot == e.slot) {
    *handled = true;
    uint64_t pp_shader = c.gpr[RDX], pp_inst = c.gpr[8],
             p_num = c.gpr[9];
    uint32_t num = 0;
    if (p_num && guest_range(c, p_num, 4)) guest_read(c, p_num, num);
    if (num > 4096) { c.gpr[RAX] = kEInvalidArg; return true; }
    void* shader = nullptr;
    std::vector<void*> inst(pp_inst ? num : 0, nullptr);
    uint32_t host_num = num;
    uint64_t ha[11] = {(uint64_t)(uintptr_t)&shader,
                       pp_inst ? (uint64_t)(uintptr_t)inst.data() : 0,
                       (uint64_t)(uintptr_t)&host_num};
    call_host(host, slot, ha);
    if (pp_shader) {
      uint64_t w = shader ? wrap_host(c, kChild, shader, e.cs, self) : 0;
      if (shader && !w) { c.gpr[RAX] = kEFail; return true; }
      write_out(c, pp_shader, w, "shader getter pp");
    } else if (shader) {
      uint64_t ha2[11] = {}; call_host(shader, 2, ha2);
    }
    if (pp_inst) {
      for (uint32_t i = 0; i < num && i < host_num; i++) {
        uint64_t w = inst[i] ? wrap_host(c, kChild, inst[i], 100, self) : 0;
        guest_write(c, pp_inst + i * 8, w);
      }
    } else {
      for (void* o : inst) if (o) { uint64_t h2[11]={}; call_host(o,2,h2); }
    }
    if (p_num && guest_range(c, p_num, 4))
      guest_write(c, p_num, host_num);
    c.gpr[RAX] = 0; return true;
  }
  if (slot == 141 || slot == 142) {  // Set/BeginEventInt(LPCWSTR,INT)
    *handled = true;
    std::wstring ws;
    uint64_t g = c.gpr[RDX];
    if (g) {
      if (!guest_range(c, g, 2)) { c.gpr[RAX] = kEInvalidArg; return true; }
      for (int i = 0; i < 4096; i++) {
        uint16_t ch = 0; guest_read(c, g + i * 2, ch);
        if (!ch) break;
        if (ch >= 0xD800 && ch <= 0xDBFF) {
          uint16_t lo = 0; guest_read(c, g + (i + 1) * 2, lo);
          if (lo >= 0xDC00 && lo <= 0xDFFF) {
            ws += (wchar_t)(0x10000 + ((ch - 0xD800) << 10) +
                            (lo - 0xDC00));
            i++; continue;
          }
        }
        ws += (wchar_t)ch;
      }
    }
    uint64_t ha[11] = {(uint64_t)(uintptr_t)(g ? ws.c_str() : nullptr),
                       c.gpr[8]};
    c.gpr[RAX] = (uint32_t)call_host(host, slot, ha);
    return true;
  }
  return true;
}
const char* com_slot_name(uint32_t kind, int slot);

// Black-screen decisive logger (2026-12-29): bb_bind proved the
// guest writes the backbuffer every frame yet screen is black.
// Sample actual backbuffer pixels via a staging copy, rarely and
// only after the loading transition: bb_pixel non-black =>
// presenter/surface loses the frame; bb_pixel black => composite
// shader output is black. No per-frame/per-bind host calls
// (stable-timing restore). Trigger fix (run_1_pgqt): the old
// presents>4800 && %1200 gate first fired at 6000, but the run
// ended at 5280 with zero bb_pixel lines -- the logger never ran.
// First draw is ~2826, so sample at 3300/3900/4500/5100 (count is
// pre-Present, so check the count about to be presented).
void bb_pixel_sample(GuestCtx& c) {
  uint64_t presents = dx11_present_count() + 1;
  if (presents < 3300 || presents % 600 != 0) return;
  if (g_bb_pixel_samples.load() >= 4) return;
  void* bb = g_bb_host.load();
  uint64_t ctx_guest = g_bb_ctx_guest.load();
  if (!bb || !ctx_guest) return;
  void* ctx = validated_host_ptr(c, ctx_guest);
  if (!ctx) return;
  g_bb_pixel_samples++;
  // ID3D11Texture2D::GetDesc slot 10; desc 44B host layout.
  uint32_t desc[11] = {};
  { uint64_t a[11] = {(uint64_t)(uintptr_t)desc}; call_host(bb, 10, a); }
  uint32_t w = desc[0], h = desc[1], fmt = desc[4];
  if (!w || !h || w > 8192 || h > 8192) {
    std::fprintf(stderr,
        "checkpoint d3d11 bb_pixel presents=%llu bad_desc w=%u h=%u fmt=%u\n",
        (unsigned long long)presents, w, h, fmt);
    return;
  }
  void* device = nullptr;
  { uint64_t a[11] = {(uint64_t)(uintptr_t)&device};
    call_host(bb, 3, a); }  // ID3D11DeviceChild::GetDevice
  if (!device) return;
  uint32_t sdesc[11] = {w, h, 1, 1, fmt, 1, 0, 3 /*STAGING*/, 0,
                        0x20000 /*CPU_ACCESS_READ*/, 0};
  void* staging = nullptr;
  uint64_t create_hr;
  { uint64_t a[11] = {(uint64_t)(uintptr_t)sdesc, 0,
                      (uint64_t)(uintptr_t)&staging};
    create_hr = call_host(device, 5, a); }  // CreateTexture2D
  uint64_t map_hr = 0xffffffffull;
  uint32_t center = 0, corner = 0, row_pitch = 0;
  uint64_t nonzero = 0;
  uint32_t max_rgb = 0;
  if (staging) {
    { uint64_t a[11] = {(uint64_t)(uintptr_t)staging,
                        (uint64_t)(uintptr_t)bb};
      call_host(ctx, 47, a); }  // CopyResource(staging, bb)
    struct { void* p; uint32_t row; uint32_t depth; } mapped{};
    { uint64_t a[11] = {(uint64_t)(uintptr_t)staging, 0, 1 /*READ*/, 0,
                        (uint64_t)(uintptr_t)&mapped};
      map_hr = call_host(ctx, 14, a); }  // Map
    if ((uint32_t)map_hr == 0 && mapped.p) {
      row_pitch = mapped.row;
      const uint8_t* base = (const uint8_t*)mapped.p;
      if (row_pitch >= w * 4) {
        std::memcpy(&corner, base, 4);
        std::memcpy(&center,
                    base + (size_t)(h / 2) * row_pitch + (w / 2) * 4, 4);
        // Whole-frame scan: center/corner can both be legitimately
        // black on a title screen; nonzero/max cannot.
        for (uint32_t y = 0; y < h; y++) {
          const uint8_t* row = base + (size_t)y * row_pitch;
          for (uint32_t x = 0; x < w; x++) {
            uint32_t rgb = row[x * 4] | (row[x * 4 + 1] << 8) |
                           (row[x * 4 + 2] << 16);
            if (rgb) {
              nonzero++;
              uint32_t m = row[x * 4];
              if (row[x * 4 + 1] > m) m = row[x * 4 + 1];
              if (row[x * 4 + 2] > m) m = row[x * 4 + 2];
              if (m > max_rgb) max_rgb = m;
            }
          }
        }
      }
      uint64_t a[11] = {(uint64_t)(uintptr_t)staging, 0};
      call_host(ctx, 15, a);  // Unmap
    }
    uint64_t a[11] = {}; call_host(staging, 2, a);  // Release
  }
  { uint64_t a[11] = {}; call_host(device, 2, a); }  // Release
  std::fprintf(stderr,
      "checkpoint d3d11 bb_pixel presents=%llu w=%u h=%u fmt=%u "
      "create_hr=0x%llx map_hr=0x%llx row=%u center=0x%08x corner=0x%08x "
      "nonzero=%llu/%llu max_rgb=%u\n",
      (unsigned long long)presents, w, h, fmt,
      (unsigned long long)(uint32_t)create_hr,
      (unsigned long long)(uint32_t)map_hr, row_pitch, center, corner,
      (unsigned long long)nonzero, (unsigned long long)w * h, max_rgb);
  std::fflush(stderr);
}

// Array span probe cache (CPU batch 2027-01-02): guest_span_ok
// scans the 16-entry recent-VMA list, and a setter array paid it
// twice (dedupe hash + translation), bind arrays once, thousands
// of times/frame, mostly for the same guest stack page. Cache the
// last validated page per thread; a span inside it skips the scan.
// Cross-page spans always take the full probe.
bool span_ok_cached(GuestCtx& c, uint64_t a, uint64_t n) {
  if (!c.identity_mem) return guest_span_ok(c, a, n, false);
  static thread_local uint64_t page = 0;
  uint64_t pg = a & ~0xfffull;
  if (pg && pg == page && a + n - 1 < pg + 0x1000ull) return true;
  if (!guest_span_ok(c, a, n, false)) return false;
  if (a + n - 1 < pg + 0x1000ull) page = pg;
  return true;
}
bool bridge_dispatch(GuestCtx& c, Kind kind, int slot, uint64_t self,
                     void* host) {
  if (slot == 0) {  // QueryInterface(riid, ppv)
    Guid g{};
    if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
      c.gpr[RAX] = kEInvalidArg; return true;
    }
    void* out = nullptr;
    uint64_t ha[11] = {(uint64_t)(uintptr_t)guest_ptr(c, c.gpr[RDX]),
                       (uint64_t)(uintptr_t)&out};
    uint32_t hr = (uint32_t)call_host(host, 0, ha);
    if ((int32_t)hr >= 0 && out) {
      uint32_t cs = 0;
      Kind wk = kind_from_iid(g, &cs);
      uint64_t wrap = wrap_host(c, wk, out, cs, self);
      if (!wrap) { c.gpr[RAX] = kEFail; return true; }
      write_out(c, c.gpr[8], wrap, "bridge QI ppv");
      log_iid("bridge QI OK", kind, g);
    } else {
      write_out(c, c.gpr[8], 0, "bridge QI ppv");
      log_iid("bridge QI fail", kind, g);
    }
    c.gpr[RAX] = hr; return true;
  }
  if (slot == 1) {  // AddRef
    uint64_t ha[11] = {};
    uint32_t r = (uint32_t)call_host(host, 1, ha);
    add_ref(c, self);
    c.gpr[RAX] = r; return true;
  }
  if (slot == 2) {  // Release
    uint64_t ha[11] = {};
    uint32_t r = (uint32_t)call_host(host, 2, ha);
    uint32_t gr = field32(c, self, 8);
    gr = gr ? gr - 1 : 0;
    set_field32(c, self, 8, gr);
    if (!gr) {
      guest_write(c, self + kHostPtrOff, (uint64_t)0);
      set_field32(c, self, 12, kDead);
      guest_free(c, self);
      std::unique_lock<std::shared_mutex> lk(g_wrap_m);
      g_wrapper_objs.erase(self);
      for (auto it = g_wrappers.begin(); it != g_wrappers.end();) {
        if (it->second == self) it = g_wrappers.erase(it);
        else ++it;
      }
    }
    c.gpr[RAX] = r; return true;
  }
  if (kind == kFactory && (slot == 24 || slot == 16)) {
    // CreateSwapChainForComposition(device, desc1, restrict, pp) /
    // CreateSwapChainForCoreWindow(device, window, desc1, restrict,
    // pp): DXVK-on-Android has no composition/CoreWindow surface --
    // the host call fails (or waits on a surface that never comes)
    // and the guest retries it in a loop (device 2026-12-28 APK:
    // device_create + adapter GetDesc, then dispatch creeping with
    // last=COM slot 24, swapchains=0, workers parked INFINITE).
    // The fake path accepted composition and the guest progressed
    // to shader/Present, so translate to the host ForHwnd call with
    // the shell's ANativeWindow: same DESC1, same device/restrict.
    uint64_t dev_g = guest_arg(c, 0);
    uint64_t desc_g = guest_arg(c, slot == 24 ? 1 : 2);
    uint64_t restrict_g = guest_arg(c, slot == 24 ? 2 : 3);
    uint64_t pp = guest_arg(c, slot == 24 ? 3 : 4);
    void* dev_h = dev_g ? host_ptr_of(c, dev_g) : nullptr;
    void* restrict_h = restrict_g ? host_ptr_of(c, restrict_g) : nullptr;
    void* hw = g_host_window.load();
    uint32_t dw = 0, dh = 0, dfmt = 0, dcnt = 0;
    if (desc_g && guest_range(c, desc_g, 48)) {
      guest_read(c, desc_g, dw); guest_read(c, desc_g + 4, dh);
      guest_read(c, desc_g + 8, dfmt); guest_read(c, desc_g + 28, dcnt);
    }
    if (!pp || !dev_h || !desc_g || !guest_range(c, desc_g, 48) ||
        (restrict_g && !restrict_h)) {
      std::fprintf(stderr,
          "checkpoint dxvk_bridge CreateSwapChainFor%s E_INVALIDARG "
          "dev=0x%llx desc=0x%llx pp=0x%llx\n",
          slot == 24 ? "Composition" : "CoreWindow",
          (unsigned long long)dev_g, (unsigned long long)desc_g,
          (unsigned long long)pp);
      if (pp) write_out(c, pp, 0, "composition pp");
      c.gpr[RAX] = kEInvalidArg; return true;
    }
    if (!hw) {
      std::fprintf(stderr,
          "checkpoint dxvk_bridge CreateSwapChainFor%s "
          "DXGI_ERROR_UNSUPPORTED no host window %ux%u fmt=%u cnt=%u\n",
          slot == 24 ? "Composition" : "CoreWindow", dw, dh, dfmt, dcnt);
      write_out(c, pp, 0, "composition pp");
      c.gpr[RAX] = kDxgiUnsupported; return true;
    }
    void* out = nullptr;
    uint64_t ha[11] = {(uint64_t)(uintptr_t)dev_h,
                       (uint64_t)(uintptr_t)window_token(),
                       (uint64_t)(uintptr_t)guest_ptr(c, desc_g),
                       0,  // no fullscreen desc: windowed surface
                       (uint64_t)(uintptr_t)restrict_h,
                       (uint64_t)(uintptr_t)&out};
    uint32_t hr = (uint32_t)call_host(host, 15, ha);
    std::fprintf(stderr,
        "checkpoint dxvk_bridge CreateSwapChainFor%s->ForHwnd "
        "hr=0x%x %ux%u fmt=%u cnt=%u swap=%p\n",
        slot == 24 ? "Composition" : "CoreWindow", hr, dw, dh, dfmt,
        dcnt, out);
    if ((int32_t)hr >= 0 && out) {
      uint64_t wrap = wrap_host(c, kSwapChain, out, 0, 0);
      if (!wrap) { c.gpr[RAX] = kEFail; return true; }
      store_swapchain_state(c, wrap, g_last_guest_hwnd.load(),
                            dw, dh, dfmt, dcnt);
      if (!write_out(c, pp, wrap, "composition pp")) {
        c.gpr[RAX] = kEInvalidArg; return true;
      }
      milestone_note("swapchain_create");
    } else {
      write_out(c, pp, 0, "composition pp");
      if (out) { uint64_t ha2[11] = {}; call_host(out, 2, ha2); }
    }
    c.gpr[RAX] = hr; return true;
  }
  { bool handled = false;
    bridge_wchar_desc(c, kind, slot, host, &handled);
    if (handled) return true; }
  if (kind == kContext) { bool handled = false;
    bridge_context_override(c, slot, self, host, &handled);
    if (handled) return true; }
  if (kind == kDxgiDevice && slot == 16) {
    // EnqueueSetEvent: generic bridge forwarded the GUEST event
    // handle (0x100xx) to host DXVK as a host HANDLE -- host
    // signaled nothing the guest can wait on, frame-sync waiter
    // parked INFINITE after Present. Work is synchronous here:
    // signal the guest event like the fake path.
    bool ok = c.gpr[RDX] && signal_event_handle(c.gpr[RDX]);
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1) < 16)
      std::fprintf(stderr,
          "checkpoint dxvk_bridge EnqueueSetEvent event=0x%llx "
          "signaled=%d tid=%u\n",
          (unsigned long long)c.gpr[RDX], (int)ok, guest_current_tid());
    c.gpr[RAX] = ok ? kSOk : kEInvalidArg; return true;
  }
  if ((kind == kDevice && slot == 65) ||
      (kind == kFactory && (slot == 19 || slot == 22 || slot == 30)) ||
      (kind == kAdapter && (slot == 12 || slot == 16))) {
    // Register*StatusEvent(event, cookie*): store guest event,
    // signal on Present occlusion/failure (signal_status_regs).
    uint32_t cookie;
    { std::lock_guard<std::mutex> lk(g_status_m);
      cookie = g_next_status_cookie++;
      g_status_regs[cookie] = StatusReg{0, 0, c.gpr[RDX]}; }
    if (c.gpr[8]) guest_write(c, c.gpr[8], cookie);
    std::fprintf(stderr,
        "checkpoint dxvk_bridge RegisterStatusEvent kind=%u slot=%d "
        "event=0x%llx cookie=%u stored=1\n",
        kind, slot, (unsigned long long)c.gpr[RDX], cookie);
    c.gpr[RAX] = kSOk; return true;
  }
  if (kind == kFactory && (slot == 18 || slot == 21)) {
    // RegisterStereo/OcclusionStatusWindow(hwnd,msg,cookie*): guest
    // hwnd+msg stored; generic translation forwarded ANativeWindow
    // + guest msg id to DXVK, which can never post into guest queue.
    uint32_t cookie;
    { std::lock_guard<std::mutex> lk(g_status_m);
      cookie = g_next_status_cookie++;
      g_status_regs[cookie] = StatusReg{c.gpr[RDX],
                                        (uint32_t)c.gpr[8], 0}; }
    if (c.gpr[9]) guest_write(c, c.gpr[9], cookie);
    std::fprintf(stderr,
        "checkpoint dxvk_bridge RegisterStatusWindow slot=%d "
        "hwnd=0x%llx msg=0x%llx cookie=%u stored=1\n",
        slot, (unsigned long long)c.gpr[RDX],
        (unsigned long long)c.gpr[8], cookie);
    c.gpr[RAX] = kSOk; return true;
  }
  if (kind == kFactory && (slot == 20 || slot == 23 || slot == 31)) {
    std::lock_guard<std::mutex> lk(g_status_m);
    g_status_regs.erase((uint32_t)c.gpr[RDX]);
    c.gpr[RAX] = kSOk; return true;
  }
  if (kind == kSwapChain && slot == 33) {
    // GetFrameLatencyWaitableObject: host DXVK returns a host
    // HANDLE value the guest would WaitForSingleObject on -- not a
    // guest sync handle, wait fails/parks. Hand out our own
    // auto-reset event (initially signaled), re-signaled by
    // bridge Present above. Same contract as the fake path.
    uint64_t ev = 0; guest_read(c, self + 224, ev);
    if (!ev || !sync_handle_live(ev)) {
      // Semaphore-like: initially maxLatency tokens (pipeline fill
      // waits before first Present must not deadlock), Present
      // releases one. Guest CloseHandle + re-get recreates.
      long lat = (long)field32(c, self, 216);
      if (lat < 1) lat = 1;
      ev = create_semaphore_handle(lat, lat);
      guest_write(c, self + 224, ev);
      std::fprintf(stderr,
          "checkpoint dxvk_bridge frame_latency_waitable event=0x%llx "
          "latency=%ld\n",
          (unsigned long long)ev, lat);
    }
    c.gpr[RAX] = ev; return true;
  }
  if (kind == kDevice &&
      (slot == 24 || slot == 25 || slot == 26 || slot == 60) &&
      c.gpr[8]) {
    // CreateQuery/Predicate/Counter/CreateQuery1 with an out
    // pointer: lazy guest wrap, host query materializes on first
    // Begin/End/GetData/SetPredication (see make_lazy_query_wrap).
    // Null pp (validate-only) still goes to the host below.
    uint64_t desc_g = c.gpr[RDX], pp = c.gpr[8];
    uint32_t qtype = 0, qmisc = 0, qctx = 0;
    if (!desc_g || !guest_range(c, desc_g, 8) ||
        !guest_read(c, desc_g, qtype) ||
        !guest_read(c, desc_g + 4, qmisc)) {
      std::fprintf(stderr,
          "checkpoint bridge_query Create slot=%d bad desc=0x%llx pp=0x%llx\n",
          slot, (unsigned long long)desc_g, (unsigned long long)pp);
      write_out(c, pp, 0, "bridge_query pp");
      c.gpr[RAX] = kEInvalidArg; return true;
    }
    if (slot == 60) guest_read(c, desc_g + 8, qctx);
    // Out-of-range query enum: let the host produce the real hr.
    if (slot != 26 && qtype > 15) goto generic_bridge;
    {
      uint64_t wrap = make_lazy_query_wrap(c, self, slot, qtype,
                                           qmisc, qctx);
      if (!wrap || !write_out(c, pp, wrap, "bridge_query pp")) {
        c.gpr[RAX] = kEFail; return true;
      }
      static std::atomic<uint64_t> lazy_n{0};
      uint64_t n = lazy_n++;
      if (n < 8 || (n + 1) % 10000 == 0) {
        // Rate proof: pool was ~1000/s lazy (2026-12-28 device);
        // elapsed since first create names the new rate in one log.
        static std::atomic<int64_t> t0_ms{0};
        int64_t now_ms = std::chrono::duration_cast<
            std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t start = t0_ms.load();
        if (!start) { t0_ms.compare_exchange_strong(start, now_ms);
                      start = t0_ms.load(); }
        std::fprintf(stderr,
            "checkpoint bridge_query Create count=%llu slot=%d type=%u "
            "misc=0x%x desc=0x%llx pp=0x%llx out=0x%llx hr=0x0 lazy=1 "
            "elapsed_ms=%lld\n",
            (unsigned long long)(n + 1), slot, qtype, qmisc,
            (unsigned long long)desc_g, (unsigned long long)pp,
            (unsigned long long)wrap,
            (long long)(now_ms - start));
      }
      c.gpr[RAX] = kSOk; return true;
    }
  }
 generic_bridge:
  {  // Virtual display is 1280x720 only (user 2026-12-28). Device
     // run_0_ul51: swapchain created 1280x720, then guest config
     // FullScreenDisplayMode=7 drove ResizeTarget(1920x1080) +
     // SetFullscreenState, buffer stayed 1920 and every Present
     // recreated (203x SUBOPTIMAL). Clamp every size-bearing
     // swapchain/factory call at the bridge so host DXVK never
     // sees a size above the virtual display.
    auto clamp_desc = [&](uint64_t desc) {
      if (!desc || !guest_range(c, desc, 8)) return;
      uint32_t w = 0, h = 0;
      guest_read(c, desc, w); guest_read(c, desc + 4, h);
      if (w > 1280 || h > 720) {
        std::fprintf(stderr,
            "checkpoint dxgi clamp_size kind=%u slot=%d %ux%u->1280x720\n",
            kind, slot, w, h);
        guest_write(c, desc, (uint32_t)1280);
        guest_write(c, desc + 4, (uint32_t)720);
      }
    };
    if (kind == kSwapChain && slot == 14) clamp_desc(c.gpr[RDX]);
    if (kind == kSwapChain && (slot == 13 || slot == 39)) {
      // ResizeBuffers[1](count,w,h,...): w=r8 h=r9 (0=keep, but
      // keep means current 1280; force explicit virtual size).
      if ((uint32_t)c.gpr[8] > 1280) c.gpr[8] = 1280;
      if ((uint32_t)c.gpr[9] > 720) c.gpr[9] = 720;
    }
    if (kind == kSwapChain && slot == 29) {  // SetSourceSize(w,h)
      if ((uint32_t)c.gpr[RDX] > 1280) c.gpr[RDX] = 1280;
      if ((uint32_t)c.gpr[8] > 720) c.gpr[8] = 720;
    }
    if (kind == kFactory && slot == 10) clamp_desc(c.gpr[8]);
    if (kind == kFactory && slot == 15) clamp_desc(c.gpr[9]);
  }
  MethodSig sig;
  uint32_t cslot = 0;  // self validated mapped: direct, no page probe
  std::memcpy(&cslot, guest_ptr(c, self) + 212, 4);
  if (!sig_for(kind, slot, cslot, sig)) {
    static std::map<uint32_t, int> seen;
    uint32_t key = ((uint32_t)kind << 16) | (uint32_t)slot;
    if (++seen[key] <= 2)
      std::fprintf(stderr,
          "checkpoint dxvk_bridge E_NOTIMPL kind=%u slot=%d name=%s "
          "(next step)\n", kind, slot, com_slot_name(kind, slot));
    c.gpr[RAX] = kENotImpl; return true;
  }
  // Strip spaces from the one spaced signature (CreateDeviceContextState).
  char args_buf[16]; int args_len = 0;
  for (const char* p = sig.args; *p && args_len < 15; p++)
    if (*p != ' ') args_buf[args_len++] = *p;
  args_buf[args_len] = 0;
  const char* args = args_buf;
  uint64_t ga[11] = {}, ha[11] = {};
  int argc = args_len;
  for (int i = 0; i < argc && i < 11; i++) ga[i] = guest_arg(c, i);
  // OMSetRenderTargets[AndUAV] guard (2027-01-01 run_1_jm3s,
  // lib b711f18, Turnip, presents5400 bb max_rgb=249, START tap):
  // first-ever slot34 call, array guard nulled 16 garbage entries
  // (idx0..17, struct-pattern qwords), then SIGTRAP inside
  // libdxvk_d3d11.so offset 0x1ca804 -- DXVK assert, not sig11.
  // D3D11 legal: NumRTVs<=8, UAVStartSlot+NumUAVs<=64, plus the
  // KEEP sentinels 0xffffffff (keep RTV/DSV resp. UAVs, arrays
  // ignored). Illegal counts must never reach DXVK. KEEP is
  // translated as count 0 here and restored before call_host
  // below, so DXVK sees the real sentinel, not an unbind.
  // Honest label: guard/recovery -- why the guest array held
  // struct-pattern qwords (sig11_recover return_0 x32 earlier
  // that run may have corrupted guest state) is unproven; the
  // om_guard log names the exact raw args next run.
  bool om_keep_rtv = false, om_keep_uav = false;
  if (kind == kContext && (slot == 33 || slot == 34)) {
    uint32_t nrtv = (uint32_t)ga[0];
    uint32_t ustart = slot == 34 ? (uint32_t)ga[3] : 0;
    uint32_t unum = slot == 34 ? (uint32_t)ga[4] : 0;
    om_keep_rtv = nrtv == 0xffffffffu;
    om_keep_uav = slot == 34 && unum == 0xffffffffu;
    static std::atomic<uint64_t> om_guard_n{0};
    bool illegal = (!om_keep_rtv && nrtv > 8) ||
        (slot == 34 && !om_keep_uav &&
         (ustart > 64 || unum > 64 || ustart + unum > 64));
    // Load-first: unconditional fetch_add was a shared-line RMW on
    // every OM bind (thousands/frame) for a log counter.
    uint64_t gn = om_guard_n.load(std::memory_order_relaxed);
    bool om_log = illegal || gn < 4 || om_keep_rtv || om_keep_uav;
    if (om_log)
      gn = om_guard_n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (om_log)
      std::fprintf(stderr,
          "checkpoint om_guard count=%llu slot=%d nrtv=%u "
          "pp_rtv=0x%llx dsv=0x%llx ustart=%u unum=%u "
          "pp_uav=0x%llx counts=0x%llx keep_rtv=%d keep_uav=%d "
          "illegal=%d action=%s\n",
          (unsigned long long)gn, slot, nrtv,
          (unsigned long long)ga[1], (unsigned long long)ga[2],
          ustart, unum, (unsigned long long)ga[5],
          (unsigned long long)ga[6], om_keep_rtv ? 1 : 0,
          om_keep_uav ? 1 : 0, illegal ? 1 : 0,
          illegal ? "skip" : "forward");
    if (illegal) { c.gpr[RAX] = 0; return true; }  // void method
    if (om_keep_rtv) ga[0] = 0;
    if (om_keep_uav) ga[4] = 0;
  }
  // Same DXVK-assert trap class for the other start/num setters:
  // start+num beyond the D3D11 slot limit is illegal and must
  // not reach DXVK (void methods: skip + log, never silent).
  if (kind == kContext) {
    uint32_t lim = 0;
    if (slot==8||slot==25||slot==31||slot==59||slot==63||slot==67)
      lim = 128;                                   // SRV
    else if (slot==7||slot==16||slot==22||slot==62||slot==66||
             slot==71)
      lim = 14;                                    // CB
    else if (slot==10||slot==26||slot==32||slot==61||slot==65||
             slot==70)
      lim = 16;                                    // sampler
    else if (slot == 18) lim = 32;                 // IA VB
    else if (slot == 68) lim = 64;                 // CS UAV
    if (lim) {
      uint32_t start = (uint32_t)ga[0], num = (uint32_t)ga[1];
      if (start > lim || num > lim || start + num > lim) {
        static std::atomic<uint64_t> set_guard_n{0};
        uint64_t gn = set_guard_n.fetch_add(1) + 1;
        if (gn <= 16 || gn % 1000 == 0)
          std::fprintf(stderr,
              "checkpoint setter_guard count=%llu slot=%d name=%s "
              "start=%u num=%u limit=%u action=skip\n",
              (unsigned long long)gn, slot,
              com_slot_name(kind, slot), start, num, lim);
        c.gpr[RAX] = 0; return true;
      }
    }
    if (slot == 37 && (uint32_t)ga[0] > 4) {       // SOSetTargets
      std::fprintf(stderr,
          "checkpoint setter_guard slot=37 name=SOSetTargets "
          "num=%u limit=4 action=skip\n", (uint32_t)ga[0]);
      c.gpr[RAX] = 0; return true;
    }
  }
  // Early setter dedupe (freeze batch 2027-01-01, Nero
  // presents5760 fps16.7 frame59.9 bridge10.0 com13417/frame
  // draw2302/frame, setter_dedupe skipped ~1666/frame):
  // dedupe check ran AFTER arg translation, so every skipped
  // setter still paid validated_host_ptr per array element.
  // Hash GUEST args before translation; wrappers are never
  // freed, so guest identity == host identity. WHITELIST
  // only, pure state setters (CB/shader/sampler/blend/depth/
  // raster/topology): resource binds NEVER dedupe (hazard
  // auto-unbind, Nero black 2026-12-31), action calls
  // (Draw/Dispatch/Map/End/Resolve/Execute) NEVER dedupe
  // (video black cf1ad79). ClearState/Execute bump generation.
  {
    // Per-context dedupe storage (CPU batch 2027-01-02): the old
    // global per-slot hash/self/gen arrays were written by every
    // deferred-context thread on shared cache lines, raced
    // (non-atomic ++/writes), and thrashed: contexts alternating
    // on one slot evicted each other, so dedupe missed. Hashes now
    // live in the context wrapper itself (+256, 22 whitelist slots
    // x 8B, wrapper alloc is 512B): per-context correct on any
    // thread, no shared line, no race on distinct contexts.
    // Whitelist/blacklist unchanged: binds/actions never dedupe.
    static thread_local uint64_t dedupe_skipped = 0, dedupe_seen = 0;
    auto dedupe_idx = [](int sl) -> int {
      switch (sl) {
        case 7: return 0; case 9: return 1; case 10: return 2;
        case 11: return 3; case 16: return 4; case 22: return 5;
        case 23: return 6; case 24: return 7; case 26: return 8;
        case 32: return 9; case 35: return 10; case 36: return 11;
        case 43: return 12; case 60: return 13; case 61: return 14;
        case 62: return 15; case 64: return 16; case 65: return 17;
        case 66: return 18; case 69: return 19; case 70: return 20;
        case 71: return 21; default: return -1;
      }
    };
    int didx = kind == kContext ? dedupe_idx(slot) : -1;
    uint64_t* dedupe_hashes = kind == kContext
        ? reinterpret_cast<uint64_t*>(guest_ptr(c, self) + 256)
        : nullptr;
    if (kind == kContext && (slot == 110 || slot == 58 || slot == 131 ||
                             slot == 114)) { // ClearState/Execute/SwapState/FinishCommandList: state changes outside setters, stale dedupe skip risk (56 was override-handled, never reached here)
      std::memset(dedupe_hashes, 0, 22 * 8);
    } else if (didx >= 0) {
      uint64_t h = 1469598103934665603ull ^ self;
      auto mix = [&](uint64_t v) {
        h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
      };
      bool ok = true;
      for (int i = 0; i < argc && ok; i++) {
        if (args[i] == 'a' || args[i] == 'b') {
          int ac = args[i] == 'a' ? sig.array_count : sig.array2_count;
          uint32_t count = ac >= 0 ? (uint32_t)ga[ac] : 0;
          if (count > 128) { ok = false; break; }
          mix(count);
          const uint8_t* arrp = nullptr;
          if (ga[i] && count &&
              (!c.identity_mem ||
               span_ok_cached(c, ga[i], count * 8ull)))
            arrp = guest_ptr(c, ga[i]);
          else if (ga[i] && count) { ok = false; break; }
          for (uint32_t j = 0; j < count; j++) {
            uint64_t gobj = 0;
            if (arrp) std::memcpy(&gobj, arrp + j * 8, 8);
            else if (ga[i]) guest_read(c, ga[i] + j * 8, gobj);
            mix(gobj);
          }
        } else if (args[i] != 'p' && args[i] != 'r') {
          mix(ga[i]);
        } else {
          ok = false;  // pointer-data arg: never dedupe
        }
      }
      if (ok && h) {
        dedupe_seen++;
        if (dedupe_hashes[didx] == h) {
          uint64_t n = ++dedupe_skipped;
          // TLS-batch the shared counter: 14.8k skipped/frame in
          // gameplay (2027-01-02 log) = 14.8k atomic RMWs on one
          // cache line across deferred-context threads.
          static thread_local uint64_t pend_skip = 0;
          if (++pend_skip >= 256) {
            g_ck_dedupe_skipped.fetch_add(pend_skip,
                                          std::memory_order_relaxed);
            pend_skip = 0;
          }
          if (n == 1 || n % 100000 == 0)
            std::fprintf(stderr,
                "checkpoint setter_dedupe skipped=%llu seen=%llu "
                "slot=%d name=%s early=1\n",
                (unsigned long long)n,
                (unsigned long long)dedupe_seen, slot,
                com_slot_name(kind, slot));
          c.gpr[RAX] = 0; return true;  // state already set
        }
        dedupe_hashes[didx] = h;
      }
    }
  }
  // CreateQuery/Predicate/Counter/CreateQuery1: desc is
  // {Query/Counter enum, MiscFlags} (8B), out is ppQuery (may be
  // null = validate only). Read+validate desc before the host call
  // (a bad desc pointer must fail here, not inside DXVK), remember
  // type/misc for the wrap (GetData fallback + logs read them).
  bool is_query_create = kind == kDevice &&
      (slot == 24 || slot == 25 || slot == 26 || slot == 60);
  uint32_t qtype = 0, qmisc = 0;
  if (is_query_create) {
    if (!ga[0] || !guest_range(c, ga[0], 8) ||
        !guest_read(c, ga[0], qtype) ||
        !guest_read(c, ga[0] + 4, qmisc)) {
      std::fprintf(stderr,
          "checkpoint bridge_query Create slot=%d bad desc=0x%llx pp=0x%llx\n",
          slot, (unsigned long long)ga[0], (unsigned long long)ga[1]);
      c.gpr[RAX] = kEInvalidArg; return true;
    }
  }
  void* out_host = nullptr;
  void* out2_host = nullptr;
  uint64_t out_hwnd = 0;
  int out_idx = -1, out2_idx = -1;
  // Stack arrays: vector assign allocated per setter call.
  // No {} zeroing: ArrTemp::assign zeroes [0,count) before use;
  // 4KB stack memset per generic COM call was pure garbage
  // (2027-01-02 audit, ~15-25k calls/frame gameplay).
  void* array_temp_buf[128]; void* array2_temp_buf[128];
  void* out_array_temp_buf[128]; void* out2_array_temp_buf[128];
  struct ArrTemp { void** p; uint32_t n=0;
    void assign(uint32_t c, void*) { n=c; for(uint32_t i=0;i<c;i++)p[i]=nullptr; }
    void*& operator[](uint32_t i){ return p[i]; }
    void* data(){ return p; } size_t size() const { return n; } };
  ArrTemp array_temp{array_temp_buf}, array2_temp{array2_temp_buf},
          out_array_temp{out_array_temp_buf},
          out2_array_temp{out2_array_temp_buf};
  int out_array_idx = -1, out2_array_idx = -1;
  std::vector<uint8_t> desc_copy;
  auto fail = [&](uint32_t hr, const char* why) {
    std::fprintf(stderr,
        "checkpoint dxvk_bridge FAIL kind=%u slot=%d name=%s hr=0x%x %s\n",
        kind, slot, com_slot_name(kind, slot), hr, why);
    c.gpr[RAX] = hr;
    return true;
  };
  {  // DXVK copy-fault guard (2026-12-29 run_5, stamp 1e2f6fa):
     // presents=2760 shader=2596 draw=0, then app_fault sig=11
     // addr=0xdf83fec650, pc=bionic libc, lr=libdxvk_d3d11.so --
     // DXVK memcpy from an unmapped guest source pointer during a
     // resource create (faulting synthetic slot 5 = CreateTexture2D,
     // initial-data pSysMem on the guest stack). The bridge only
     // validated the desc/init struct pointers, never pSysMem
     // itself, so garbage reached DXVK and killed the process.
     // Validate the source pointer here: unmapped initial data is
     // dropped (resource created empty, guest can UpdateSubresource
     // later) and unmapped UpdateSubresource source is skipped --
     // both logged with count, never silent. Honest bypass: why
     // pSysMem is garbage is still guest/lifter-side unknown.
    auto src_mapped = [&](uint64_t a) {
      if (!a) return false;
      if (!c.identity_mem) return guest_range(c, a, 1);
      // UpdateSubresource ~1412/frame gameplay: source pages
      // rotate among a few buffers; cache last mapped page.
      static thread_local uint64_t pages[4] = {};
      static thread_local unsigned page_rr = 0;
      uint64_t page = a & ~0xfffull;
      for (uint64_t p : pages) if (p == page) return true;
      if (!guest_page_mapped(a)) return false;
      pages[page_rr++ & 3] = page;
      return true;
    };
    static std::atomic<uint64_t> dxvk_guard{0};
    if (kind == kDevice && slot >= 3 && slot <= 6 && ga[1]) {
      uint64_t psys = 0; uint32_t row = 0, slice = 0;
      guest_read(c, ga[1], psys);
      guest_read(c, ga[1] + 8, row);
      guest_read(c, ga[1] + 12, slice);
      if (psys && !src_mapped(psys)) {
        uint64_t n = dxvk_guard.fetch_add(1) + 1;
        if (n <= 16 || n % 1000 == 0)
          std::fprintf(stderr,
              "checkpoint sig11_guard_dxvk count=%llu slot=%d "
              "name=%s psys=0x%llx row=%u slice=%u desc=0x%llx "
              "init_dropped=1\n",
              (unsigned long long)n, slot, com_slot_name(kind, slot),
              (unsigned long long)psys, row, slice,
              (unsigned long long)ga[0]);
        ga[1] = 0;  // create empty instead of memcpy from garbage
      }
    }
    if (kind == kContext && (slot == 48 || slot == 116) && ga[2] &&
        !src_mapped(ga[2])) {
      uint64_t n = dxvk_guard.fetch_add(1) + 1;
      if (n <= 16 || n % 1000 == 0)
        std::fprintf(stderr,
            "checkpoint sig11_guard_dxvk count=%llu slot=%d "
            "name=%s src=0x%llx skipped=1\n",
            (unsigned long long)n, slot, com_slot_name(kind, slot),
            (unsigned long long)ga[2]);
      c.gpr[RAX] = 0; return true;  // void method
    }
  }
  for (int i = 0; i < argc; i++) {
    switch (args[i]) {
      case 's': ha[i] = ga[i]; break;
      case 'p': case 'r':
        if (ga[i] && !guest_range(c, ga[i], 1))
          return fail(kEInvalidArg, "bad guest pointer arg");
        ha[i] = ga[i] ? (uint64_t)(uintptr_t)guest_ptr(c, ga[i]) : 0;
        break;
      case 'c': {
        if (!ga[i]) { ha[i] = 0; break; }
        void* h = validated_host_ptr(c, ga[i]);
        if (!h) {
          log_array_guard(c, kind, slot, i, ga[i],
                          void_method(kind, slot) ? "skip" : "fail");
          if (void_method(kind, slot)) { c.gpr[RAX] = 0; return true; }
          return fail(kEInvalidArg, "fake COM arg to bridged call");
        }
        ha[i] = (uint64_t)(uintptr_t)h;
        break;
      }
      case 'o': case 'i':
        out_idx = i;
        ha[i] = (uint64_t)(uintptr_t)&out_host;
        break;
      case 'h': {
        if (ga[i]) g_last_guest_hwnd.store(ga[i]);
        void* hw = g_host_window.load();
        if (ga[i] && !hw &&
            (kind == kFactory && (slot == 15 || slot == 18 || slot == 21)))
          return fail(kDxgiUnsupported,
                      "no host window set (APK shell must set it)");
        ha[i] = ga[i] ? (uint64_t)(uintptr_t)window_token() : 0;
        break;
      }
      case 'H': ha[i] = (uint64_t)(uintptr_t)&out_hwnd; break;
      case 'a': case 'b': {
        int ac = args[i] == 'a' ? sig.array_count : sig.array2_count;
        uint32_t count = ac >= 0 ? (uint32_t)ga[ac] : 0;
        if (count > 128) return fail(kEInvalidArg, "COM array too large");
        auto& temp = args[i] == 'a' ? array_temp : array2_temp;
        temp.assign(count, nullptr);
        // One span probe for the whole array, raw element reads:
        // guest_read per element was 2 page probes each.
        const uint8_t* arrp = nullptr;
        if (ga[i] && count &&
            (!c.identity_mem || span_ok_cached(c, ga[i], count * 8ull)))
          arrp = guest_ptr(c, ga[i]);
        for (uint32_t j = 0; j < count; j++) {
          uint64_t gobj = 0;
          if (arrp) std::memcpy(&gobj, arrp + j * 8, 8);
          else if (ga[i]) guest_read(c, ga[i] + j * 8, gobj);
          if (gobj) {
            // Null is legal for every D3D11 setter array (SRV/
            // sampler/CB/UAV/RTV/VB/SO): a stale/fake entry unbinds
            // that slot instead of crashing DXVK or dropping the
            // whole setter call.
            void* h = validated_host_ptr(c, gobj);
            if (!h)
              log_array_guard(c, kind, slot, (int)j, gobj, "null");
            temp[j] = h;
          }
        }
        // Null pp array with count>0 (2027-01-01 freeze presents4620,
        // lib 2f66a83, -Os 926MB): VSSetConstantBuffers(0,2,null)
        // forwarded ha=0, DXVK dereferenced null (fault=0), sig11
        // recovery returned 0 and guest retried forever = freeze,
        // then crash/force-stop. D3D11 unbind is null ENTRIES, so
        // forward the zero-filled temp array, never a null pp.
        if (!ga[i] && count)
          log_array_guard(c, kind, slot, -1, 0, "null_pp_unbind");
        ha[i] = count ? (uint64_t)(uintptr_t)temp.data() : 0;
        break;
      }
      case 'A': case 'B': {
        int ac = args[i] == 'A' ? sig.array_count : sig.array2_count;
        uint32_t count = ac >= 0 ? (uint32_t)ga[ac] : 0;
        if (count > 128) return fail(kEInvalidArg, "COM array too large");
        auto& temp = args[i] == 'A' ? out_array_temp : out2_array_temp;
        temp.assign(count, nullptr);
        if (args[i] == 'A') out_array_idx = i; else out2_array_idx = i;
        ha[i] = (uint64_t)(uintptr_t)temp.data();
        break;
      }
      case 'q':
        out2_idx = i;
        ha[i] = (uint64_t)(uintptr_t)&out2_host;
        break;
      case 'd': {  // DXGI_SWAP_CHAIN_DESC (72B), OutputWindow @+48
        if (!ga[i] || !guest_range(c, ga[i], 72))
          return fail(kEInvalidArg, "bad swapchain desc");
        desc_copy.assign(guest_ptr(c, ga[i]), guest_ptr(c, ga[i]) + 72);
        uint64_t ghwnd = 0;
        std::memcpy(&ghwnd, desc_copy.data() + 48, 8);
        if (ghwnd) g_last_guest_hwnd.store(ghwnd);
        void* hw = g_host_window.load();
        if (ghwnd && !hw)
          return fail(kDxgiUnsupported,
                      "no host window set (APK shell must set it)");
        uint64_t hv = ghwnd ? (uint64_t)(uintptr_t)window_token() : 0;
        std::memcpy(desc_copy.data() + 48, &hv, 8);
        ha[i] = (uint64_t)(uintptr_t)desc_copy.data();
        break;
      }
      default: return fail(kEFail, "bad signature");
    }
  }
  // System-driver format remap (2026-12-30 prev log: plain SPIR-V
  // on, still 17 pipeline -13, bb_pixel=0; failed attachments
  // B10G11R11 / R16G16B16A16_SNORM / R32_FLOAT / A8). Stock
  // Adreno compiler rejects those attachment combos; Turnip
  // compiles them. On System only, create the HDR targets as
  // RGBA16F (same HDR range, alpha=1 like R11G11B10, SNORM range
  // preserved) and remap explicit view formats to match. Guest
  // desc untouched (copy), Turnip path untouched. A8/R32 kept:
  // alpha/single-channel semantics would change.
  // View creates take (pResource, pDesc, ppView): desc is ga[1],
  // NOT ga[0] (2026-12-30 System crash: texture remapped 26->10
  // but RTV desc still 26 -> createRenderTargetView 0x80070057 ->
  // FatalAppExitW every System launch). Texture creates take
  // (pDesc, ...) at ga[0]. *1 variants: Tex2D1=55, SRV1=59,
  // UAV1=60, RTV1=61, same desc layouts.
  const bool sysfmt_view = (slot >= 7 && slot <= 10) ||
      (slot >= 59 && slot <= 61);
  const bool sysfmt_tex = (slot >= 4 && slot <= 6) || slot == 55;
  const int sysfmt_arg = sysfmt_view ? 1 : 0;
  const uint32_t sysfmt_size = sysfmt_view ? 32 : 64;
  if (kind == kDevice && !std::getenv("DMC5RT_VK_GIPA") &&
      (sysfmt_tex || sysfmt_view) && argc > sysfmt_arg &&
      ga[sysfmt_arg] && guest_range(c, ga[sysfmt_arg], sysfmt_size)) {
    uint32_t foff = sysfmt_view ? 0 : (slot == 4 ? 12 : 16);
    uint32_t fmt = 0; guest_read(c, ga[sysfmt_arg] + foff, fmt);
    uint32_t remap = (fmt == 26 || fmt == 13) ? 10 : 0;
    if (remap) {
      desc_copy.assign(guest_ptr(c, ga[sysfmt_arg]),
                       guest_ptr(c, ga[sysfmt_arg]) + sysfmt_size);
      std::memcpy(desc_copy.data() + foff, &remap, 4);
      ha[sysfmt_arg] = (uint64_t)(uintptr_t)desc_copy.data();
      static std::atomic<uint64_t> remap_n{0};
      uint64_t n = remap_n.fetch_add(1) + 1;
      if (n <= 16 || n % 1000 == 0)
        std::fprintf(stderr,
            "checkpoint sysfmt_remap count=%llu slot=%d fmt=%u->%u "
            "driver=system\n",
            (unsigned long long)n, slot, fmt, remap);
    }
  }
  // Loading-phase Present sync override (2026-12-29 run_3):
  // presents=1440 shader=2474 draw=0 phase=loading_progressing,
  // missing=om_rt,viewport,ia_layout,vs,ps,ia_vb,ia_topology --
  // guest still in shader/texture prewarm, nothing bound, screen
  // is clear-only. Guest Present sync=1 made DXVK enable its
  // 60 FPS limiter (reported refresh 60Hz, panel is 120Hz), so
  // per-frame loading batches tick at 60/s. While nothing is
  // bound and no graphics draw has happened, forward sync=0 so
  // loading is not frame-rate capped; the moment binding/draw
  // starts, guest sync is forwarded untouched again. draw_probe
  // interval_ms/shader_per_sec prove the effect on device; if
  // shader_per_sec does not rise, loading is time-tied, not
  // frame-tied, and this override should be reverted.
  if (kind == kSwapChain && (slot == 8 || slot == 22) && argc > 0 &&
      ga[0] > 0 && g_draw.load() == 0 && g_om_rt.load() == 0 &&
      g_viewport.load() == 0) {
    ha[0] = 0;
    if (g_sync_override.fetch_add(1) == 0)
      std::fprintf(stderr,
          "checkpoint present_sync_override guest_sync=%llu -> 0 "
          "(loading, draw=0 om_rt=0 viewport=0)\n",
          (unsigned long long)ga[0]);
  }
  sig.is_void = void_method(kind, slot);
  if (kind == kSwapChain && (slot == 8 || slot == 22)) {
    static auto last_present_t = std::chrono::steady_clock::now();
    static uint64_t last_hitch_draw = 0, hitch_n = 0;
    auto now_p = std::chrono::steady_clock::now();
    uint64_t gap_ms = (uint64_t)std::chrono::duration_cast<
        std::chrono::milliseconds>(now_p - last_present_t).count();
    last_present_t = now_p;
    if (gap_ms > 120) { // logo stage draw=0 hitch-o dhora porbe
      hitch_n++;
      if (hitch_n <= 20 || hitch_n % 20 == 0)
        std::fprintf(stderr,
          "checkpoint freeze_hitch count=%llu presents=%llu shader=%llu "
          "gap_ms=%llu draw_delta=%llu last_ctx=%s\n",
          (unsigned long long)hitch_n,
          (unsigned long long)dx11_present_count(),
          (unsigned long long)g_shader.load(),
          (unsigned long long)gap_ms,
          (unsigned long long)(g_draw.load() - last_hitch_draw),
          g_last_ctx_slot.load() >= 0
              ? com_slot_name(5, g_last_ctx_slot.load()) : "none");
    }
    last_hitch_draw = g_draw.load();
    bb_pixel_sample(c);
  }
  bool is_present = kind == kSwapChain && (slot == 8 || slot == 22);
  if (is_present && g_host_window.load()) g_had_window.store(true);
  if (is_present && g_had_window.load() && !g_host_window.load()) {
    // Background (recents/lock): no surface. DXGI occluded contract,
    // throttle, keep process/game alive; resume on new surface.
    uint64_t n = ++g_bg_occluded;
    if (n <= 4 || n % 600 == 0)
      std::fprintf(stderr, "checkpoint bg_present_occluded count=%llu\n",
                   (unsigned long long)n);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    c.gpr[RAX] = 0x087a0001u;  // DXGI_STATUS_OCCLUDED
    return true;
  }
  if (is_present && g_window_changed.exchange(false)) {
    auto inv_dxgi = g_invalidate_dxgi.load();
    auto inv_d3d = g_invalidate_d3d.load();
    if (inv_dxgi) inv_dxgi();
    if (inv_d3d) inv_d3d();
    std::fprintf(stderr,
        "checkpoint bg_invalidate_surface dxgi=%d d3d11=%d%s\n",
        inv_dxgi ? 1 : 0, inv_d3d ? 1 : 0,
        (inv_dxgi && inv_d3d) ? "" : " FAIL setter missing, old DXVK");
    // Invalidate ONLY, no ResizeBuffers (2026-12-30 run_1_yhxq):
    // resume recreated surface+swapchain (creates=2, hr=0) and
    // presents/draw continued, but screen stayed black and
    // bb_rtv/getbuffer never rose again -- ResizeBuffers behind
    // the guest's back invalidates its backbuffer RTV, so the
    // composite writes the stale buffer while the new swapchain
    // presents cleared black. Presenter updateSwapChain on the
    // next acquire destroys surface+swapchain and recreates both
    // on the new window internally, keeping the D3D backbuffer
    // object the guest renders into.
    std::fprintf(stderr,
        "checkpoint bg_resume_invalidate_only window=%p\n",
        g_host_window.load());
    g_bb_pixel_samples.store(0);  // prove bb content post-resume
    g_bg_seen.store(false);
  }
  // Setter dedupe moved before arg translation (early=1 log,
  // freeze batch 2027-01-01); whitelist/resource-bind rules there.
  // Inflight registry took 2 mutex + 64-scan per bridge call;
  // only Present (GPU wait) needs stuck-call naming.
  uint64_t inflight = is_present
      ? diag_inflight_begin(com_slot_name(kind, slot)) : 0;
  if (om_keep_rtv) { ha[0] = 0xffffffffull; ha[1] = 0; ha[2] = 0; }
  if (om_keep_uav) { ha[4] = 0xffffffffull; ha[5] = 0; ha[6] = 0; }
  uint64_t ret = call_host(host, slot, ha);
  if (kind == kSwapChain && (slot == 8 || slot == 22) &&
      (uint32_t)ret == kEFail) {
    // Only E_FAIL (DXVK presenter surface-lost). DEVICE_REMOVED/
    // HUNG/RESET pass through: guest must see real device loss.
    // Surface lost (hide/recents, run_2_lxpp tail): DXVK Present
    // E_FAIL -> guest FatalAppExitW present failed, game dies in
    // background instead of holding. DXGI contract for a hidden
    // window is DXGI_STATUS_OCCLUDED; report that, throttle the
    // occluded loop, guest resumes presenting when surface returns
    // (process restart on surface recreate is shell-side).
    uint64_t n = g_present_occluded.load() + 1;
    if (n <= 4 || n % 600 == 0)
      std::fprintf(stderr,
        "checkpoint dxvk_bridge present_occluded_swallow count=%llu hr=0x%x -> 0x087a0001\n",
        (unsigned long long)n, (uint32_t)ret);
    ret = 0x087a0001u;
    // Foreground E_FAIL (resume race): one-shot invalidate was
    // already consumed, every later Present failed forever = black.
    // Re-arm invalidate so next Present recreates surface/swapchain.
    if (g_host_window.load()) g_window_changed.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  if (inflight) diag_inflight_end(inflight);
  uint32_t hr = sig.is_void ? 0 : (uint32_t)ret;
  {  // Bridge calls were silent: a host hr failure (EnumOutputs /
     // CreateSwapChain / ...) left no live trace and the guest
     // retry loop looked like a waiter stall (2026-12-28 APK).
     // Name the first call per kind+slot and the first failures.
    // Atomic counters, no mutex+map per bridge call (frame cost).
    static std::atomic<int> seen[16][160]{}, seen_fail[16][160]{};
    bool fail_hr = !sig.ret64 && (int32_t)hr < 0;
    // Load-first (CPU batch 2027-01-02): fetch_add on every
    // forwarded call (42k/frame gameplay) bounced per-slot cache
    // lines across deferred threads for a first-call log. Exact
    // count only while logging; steady state is a relaxed load.
    int n_seen = 1;
    if (kind < 16 && slot >= 0 && slot < 160) {
      int cur = seen[kind][slot].load(std::memory_order_relaxed);
      n_seen = (cur < 2 || fail_hr)
          ? seen[kind][slot].fetch_add(1, std::memory_order_relaxed) + 1
          : cur;
    }
    int n_fail = (fail_hr && kind < 16 && slot >= 0 && slot < 160)
        ? seen_fail[kind][slot].fetch_add(1, std::memory_order_relaxed) + 1 : 0;
    // First call + first failures + every 10000th repeat: a repeated
    // COM poll (GetData/Map/Present) was invisible after call 1.
    if (n_seen <= 1 || n_seen % 100000 == 0 ||
        (fail_hr && n_fail <= 2))
      std::fprintf(stderr,
          "checkpoint bridge_com kind=%u slot=%d name=%s hr=0x%x "
          "count=%d tid=%u rdx=0x%llx r8=0x%llx r9=0x%llx\n",
          kind, slot, com_slot_name(kind, slot), hr, n_seen,
          guest_current_tid(),
          (unsigned long long)c.gpr[RDX],
          (unsigned long long)c.gpr[8],
          (unsigned long long)c.gpr[9]);
  }
  {  // Pool-size inputs: the query-pool count is computed guest-side
     // from values returned before the loop; log them so a still-
     // huge pool names its input instead of guessing.
    static std::atomic<int> pool_logs{0};
    if (pool_logs.load() < 16 &&
        ((kind == kDevice && slot == 33) ||
         (kind == kOutput && (slot == 8 || slot == 19)))) {
      pool_logs++;
      if (kind == kDevice) {  // CheckFeatureSupport(feature,pData,size)
        uint32_t v[4] = {};
        for (int i = 0; i < 4; i++)
          if (ga[1] && guest_range(c, ga[1] + i * 4, 4))
            guest_read(c, ga[1] + i * 4, v[i]);
        std::fprintf(stderr,
            "checkpoint bridge_pool_input CheckFeatureSupport "
            "feature=%llu size=%llu out=[%u %u %u %u] hr=0x%x\n",
            (unsigned long long)ga[0], (unsigned long long)ga[2],
            v[0], v[1], v[2], v[3], hr);
      } else {  // GetDisplayModeList(format,flags,pNumModes,pDesc)
        uint32_t num = 0;
        if (ga[2]) guest_read(c, ga[2], num);
        std::fprintf(stderr,
            "checkpoint bridge_pool_input GetDisplayModeList "
            "format=%llu flags=%llu num_modes=%u pdesc=0x%llx hr=0x%x\n",
            (unsigned long long)ga[0], (unsigned long long)ga[1],
            num, (unsigned long long)ga[3], hr);
      }
    }
  }
  if (kind == kOutput && (slot == 8 || slot == 19) &&
      (int32_t)hr >= 0 && ga[3]) {
    // GetDisplayModeList[1]: host DXVK enumerates panel modes;
    // guest picks config index 7 = 1920x1080. Virtual display
    // has one size: rewrite every returned mode (28B stride,
    // MODE_DESC1 same w/h head) to 1280x720.
    uint32_t num = 0;
    if (ga[2]) guest_read(c, ga[2], num);
    if (num > 512) num = 512;
    for (uint32_t i = 0; i < num; i++) {
      uint64_t m = ga[3] + (uint64_t)i * 28;
      if (!guest_range(c, m, 8)) break;
      guest_write(c, m, (uint32_t)1280);
      guest_write(c, m + 4, (uint32_t)720);
    }
    if (num)
      std::fprintf(stderr,
          "checkpoint dxgi clamp_modes num=%u size=1280x720\n", num);
  }
  if (kind == kOutput && (slot == 9 || slot == 20) &&
      (int32_t)hr >= 0 && ga[1] && guest_range(c, ga[1], 8)) {
    guest_write(c, ga[1], (uint32_t)1280);      // FindClosestMatchingMode
    guest_write(c, ga[1] + 4, (uint32_t)720);
  }
  // Blob buffer pointer must be guest-readable.
  if (kind == kBlob && slot == 3 && ret && !c.identity_mem) {
    uint64_t ha2[11] = {};
    uint64_t size = call_host(host, 4, ha2);
    uint64_t backing = 0;
    guest_read(c, self + 24, backing);
    if (!backing) {
      backing = alloc_guest(c, size ? size : 1);
      if (backing && size)
        std::memcpy(guest_ptr(c, backing), (void*)(uintptr_t)ret,
                    (size_t)size);
      guest_write(c, self + 24, backing);
    }
    c.gpr[RAX] = backing;
    return true;
  }
  if (out_idx >= 0) {
    uint64_t pp = ga[out_idx];
    if (!pp) {
      // Null COM out is legal where the API marks it optional
      // (device 2026-12-28: GetFullscreenState(NULL,NULL) after
      // Present failed E_INVALIDARG here). Drop the host ref the
      // call returned; the hr stands.
      if (out_host) { uint64_t ha2[11] = {}; call_host(out_host, 2, ha2); }
    } else if ((int32_t)hr >= 0 && out_host) {
      Kind wk = sig.out_kind;
      uint32_t cs = sig.out_cslot;
      if (args[out_idx] == 'i') {
        // Kind from the riid argument ('r' in the signature).
        for (int i = 0; i < argc; i++) if (args[i] == 'r') {
          Guid g{};
          if (ga[i] && guest_read(c, ga[i], g)) wk = kind_from_iid(g, &cs);
          break;
        }
      }
      uint64_t owner = (wk == kChild || wk == kContext) ? self : 0;
      if (kind == kSwapChain && slot == 9) cs = 5;  // backbuffer Tex2D
      uint64_t wrap = wrap_host(c, wk, out_host, cs, owner);
      if (!wrap) return fail(kEFail, "wrap alloc");
      if (wk == kSwapChain && kind == kFactory) {
        // Creation desc -> wrapper hwnd/size (see store_... above).
        if (slot == 10 && ga[1] && guest_range(c, ga[1], 72)) {
          uint32_t w=0,h=0,fmt=0,cnt=0; uint64_t gh=0;
          guest_read(c, ga[1], w); guest_read(c, ga[1]+4, h);
          guest_read(c, ga[1]+16, fmt); guest_read(c, ga[1]+40, cnt);
          guest_read(c, ga[1]+48, gh);
          store_swapchain_state(c, wrap, gh, w, h, fmt, cnt);
        } else if (slot == 15 && ga[2] && guest_range(c, ga[2], 36)) {
          uint32_t w=0,h=0,fmt=0,cnt=0;
          guest_read(c, ga[2], w); guest_read(c, ga[2]+4, h);
          guest_read(c, ga[2]+8, fmt); guest_read(c, ga[2]+28, cnt);
          store_swapchain_state(c, wrap, ga[1], w, h, fmt, cnt);
        }
      }
      if (kind == kSwapChain && slot == 9) {
        set_field32(c, wrap, 224, 1);  // backbuffer mark (RTV check)
        g_bb_host.store(out_host);
        static std::atomic<uint64_t> bb_n{0};
        uint64_t n = bb_n.fetch_add(1) + 1;
        if (n <= 4)
          std::fprintf(stderr,
            "checkpoint d3d11 getbuffer_bb count=%llu wrap=0x%llx host=%p\n",
            (unsigned long long)n, (unsigned long long)wrap, out_host);
      }
      if (kind == kDevice && slot == 9 && ga[0] &&
          guest_range(c, ga[0], 240) &&
          field32(c, ga[0], 224) == 1) {
        // RTV created from the backbuffer: mark it so OM bind /
        // Clear identity counts in the bridge (was fake-path only,
        // rtv_bb=0 whole drawing run, black screen unproven).
        set_field32(c, wrap, 224, 2);
        if (g_rtv_bb.fetch_add(1) == 0)
          std::fprintf(stderr,
            "checkpoint d3d11 first_bb_rtv res=0x%llx rtv=0x%llx\n",
            (unsigned long long)ga[0], (unsigned long long)wrap);
      }
      if (wk == kContext) guest_write(c, wrap + 16, self);
      if (!write_out(c, pp, wrap, "bridge COM out"))
        return fail(kEInvalidArg, "bad COM out pointer");
      if (is_query_create) {
        set_field32(c, wrap, 216, qtype);
        set_field32(c, wrap, 220, qmisc);
        set_field32(c, wrap, 224, 0);
        static std::atomic<uint64_t> query_n{0};
        uint64_t n = query_n++;
        if (n < 8 || (n + 1) % 100 == 0)
          std::fprintf(stderr,
              "checkpoint bridge_query Create count=%llu slot=%d type=%u "
              "misc=0x%x desc=0x%llx pp=0x%llx out=0x%llx hr=0x%x\n",
              (unsigned long long)(n + 1), slot, qtype, qmisc,
              (unsigned long long)ga[0], (unsigned long long)pp,
              (unsigned long long)wrap, hr);
      }
    } else if (pp) {
      write_out(c, pp, 0, "bridge COM out");
      if (is_query_create)
        std::fprintf(stderr,
            "checkpoint bridge_query Create slot=%d type=%u misc=0x%x "
            "pp=0x%llx out=0 hr=0x%x\n",
            slot, qtype, qmisc, (unsigned long long)pp, hr);
    } else if (out_host) {  // guest passed null pp: drop host ref
      uint64_t ha2[11] = {}; call_host(out_host, 2, ha2);
    }
  }
  auto wrap_array_out = [&](int idx, auto& temp,
                            Kind wk, uint32_t cs) {
    if (idx < 0) return true;
    uint64_t garr = ga[idx];
    for (size_t j = 0; j < temp.size(); j++) {
      void* h = temp[j];
      if (!garr) {
        if (h) { uint64_t ha2[11] = {}; call_host(h, 2, ha2); }
        continue;
      }
      uint64_t w = 0;
      if (h && (int32_t)hr >= 0) {
        w = wrap_host(c, wk, h, cs, self);
        if (!w) return false;
      } else if (h) {
        uint64_t ha2[11] = {}; call_host(h, 2, ha2);
      }
      guest_write(c, garr + j * 8, w);
    }
    return true;
  };
  if (!wrap_array_out(out_array_idx, out_array_temp, sig.out_kind,
                      sig.out_cslot) ||
      !wrap_array_out(out2_array_idx, out2_array_temp, sig.out2_kind,
                      sig.out2_cslot))
    return fail(kEFail, "wrap array alloc");
  if (out2_idx >= 0) {
    uint64_t pp = ga[out2_idx];
    if ((int32_t)hr >= 0 && out2_host && pp) {
      uint64_t w = wrap_host(c, sig.out2_kind, out2_host,
                             sig.out2_cslot, self);
      if (!w) return fail(kEFail, "wrap alloc 2");
      write_out(c, pp, w, "bridge COM out2");
    } else {
      if (pp) write_out(c, pp, 0, "bridge COM out2");
      if (out2_host && !pp) {
        uint64_t ha2[11] = {}; call_host(out2_host, 2, ha2);
      }
    }
  }
  for (int i = 0; i < argc; i++) if (args[i] == 'H' && ga[i]) {
    uint64_t gv = out_hwnd ? g_last_guest_hwnd.load() : 0;
    guest_write(c, ga[i], gv);
  }
  bridge_milestone(kind, slot, hr, &c, self);
  c.gpr[RAX] = sig.ret64 ? ret : hr;
  return true;
}
// Backend loading (dlopen DXVK) + test injection.
struct Backend {
  bool tried = false, ok = false;
  void* create_device = nullptr;
  void* create_device_and_swapchain = nullptr;
  void* create_dxgi_factory1 = nullptr;
  void* create_dxgi_factory2 = nullptr;
  void* dxgi_get_debug_interface1 = nullptr;
};
Backend g_backend;
DxvkBackendFns g_test_backend;
bool g_test_backend_set = false;
bool bridge_enabled() {
  if (g_test_backend_set) return true;
  const char* e = std::getenv("DMC5RT_DXVK");
  return e && e[0] == '1';
}
const Backend* load_backend() {
  if (g_test_backend_set) {
    static Backend b;
    b.tried = b.ok = true;
    b.create_device = g_test_backend.create_device;
    b.create_device_and_swapchain =
        g_test_backend.create_device_and_swapchain;
    b.create_dxgi_factory1 = g_test_backend.create_dxgi_factory1;
    b.create_dxgi_factory2 = g_test_backend.create_dxgi_factory2;
    b.dxgi_get_debug_interface1 =
        g_test_backend.dxgi_get_debug_interface1;
    return &b;
  }
  if (g_backend.tried) return g_backend.ok ? &g_backend : nullptr;
  g_backend.tried = true;
#if defined(__unix__) || defined(__ANDROID__)
  // Black screen on stock Qualcomm driver (run_1_pgqt, lib
  // 84af368): presents=5280 draw=53234 bb_bind every frame, sound
  // audible, screen black; 17 DxvkGraphicsPipeline compile fails
  // (-13 VK_ERROR_UNKNOWN, 12x B10G11R11 HDR target) -- dropped
  // draws leave the HDR buffer black for the composite. Known
  // working DMC5-on-Android setups use Turnip + older DXVK; we
  // have stock Adreno 825 (driver 0.800.75) + DXVK 3.2.1, no
  // custom-driver loading in the shell. Lib-only lever: DXVK
  // config before dlopen (config is read at device creation).
  // tilerMode=False: Auto enables preferRenderPassOps on
  // Qualcomm proprietary; explicit load/store instead of tiler
  // render-pass ops. lowerSinCos=True: different shader codegen
  // for sin/cos, bypasses a class of Adreno compiler failures.
  // enableImplicitResolves=False: explicit resolve path.
  // Run_0_wxz0 (lib ff67b3f) proved that batch insufficient:
  // config applied, bb_pixel nonzero=0/921600 at presents
  // 3600/4200/4800, still 17 pipeline compile fails (-13).
  // Research batch (RE Engine HDR R11G11B10 -> composite;
  // DXVK 3.x does not support Android/mobile drivers; RE3
  // Android black screen on stock Adreno fixed by older/Sarek
  // DXVK): numCompilerThreads=1 serializes pipeline compile
  // (log: 8 compiler threads hammering the stock Adreno shader
  // compiler), enableUnifiedImageLayouts=False drops the
  // DXVK 3.x unified-layout path stock drivers mishandle.
  // enableGraphicsPipelineLibrary=False / dxgi.enableHDR=False
  // / d3d11.relaxedBarriers=False are explicit-off guards only:
  // log already shows GPL unsupported, SRGB swapchain, and
  // relaxedBarriers defaults False -- no-ops kept so a future
  // driver/DXVK change cannot silently enable them.
  // Stock Adreno test switch, read by our DXVK patch (needs the
  // APK built from the same commit).
  // Failed-shader audit 2026-12-30: all 19 stock-driver failed
  // shaders (16 fs + 3 vs) carry SPV_KHR_float_controls2.
  // Auto-enable plain SPIR-V on System driver (no custom driver
  // env set by shell); Turnip baseline unchanged. Flag file
  // still forces it on any driver for A/B.
  // Key on the custom-driver GIPA, not the driver-name marker:
  // the marker can survive a Custom->System switch in-process
  // (run_4_rruu: stock, plain off, shader stalled at 1048).
  if (!std::getenv("DMC5RT_VK_GIPA") ||
      access("/sdcard/Download/dmc5-app/plain_shaders", F_OK) == 0) {
    setenv("DMC5RT_SPIRV_PLAIN", "1", 1);
    std::fprintf(stderr, "checkpoint dxvk_plain_shaders on driver=%s\n",
                 std::getenv("DMC5RT_VK_GIPA") ? "custom" : "system");
  }
  // Stock-driver diagnosis: with this flag file DXVK writes every
  // shader's SPIR-V, so the ones named in "Failed to compile
  // pipeline" can be inspected. Game-derived: never commit them.
  if (access("/sdcard/Download/dmc5-app/dump_shaders", F_OK) == 0) {
    const char* dir = "/sdcard/Download/dmc5-app/shaders";
    mkdir(dir, 0775);
    setenv("DXVK_SHADER_DUMP_PATH", dir, 1);
    std::fprintf(stderr, "checkpoint dxvk_shader_dump dir=%s\n", dir);
  }
  // DXVK HUD off by default (user request 2027-01-02: full HUD
  // covered the options screen, presents=5700 screenshot). The
  // shell's slim presents/shader/draw line stays for proof.
  // Opt-in only: a user-set DXVK_HUD env always wins, or the
  // flag file Download/dmc5-app/dxvk_hud enables full HUD.
  // (DXVK_HUD is the env name; dxvk.hud in config is wrong.)
  const bool hud_opt_in =
      std::getenv("DXVK_HUD") != nullptr ||
      access("/sdcard/Download/dmc5-app/dxvk_hud", F_OK) == 0;
  if (hud_opt_in && !std::getenv("DXVK_HUD")) {
    setenv("DXVK_HUD", "full", 1);
  }
  if (!hud_opt_in) {
    unsetenv("DXVK_HUD");
  }
  std::fprintf(stderr, "checkpoint dxvk_hud env=%s\n",
               hud_opt_in ? std::getenv("DXVK_HUD") : "off");
  // System-driver black-screen, dump audit 2026-12-30
  // (run_4_jodw, lib d645002): plain SPIR-V on + sysfmt remap
  // on, still 17 pipeline -13 fails, bb_pixel=0; prev run same
  // lib/driver had 0 fails and a (dark) picture. Dumped failed
  // shaders carry no float-control modes; capabilities
  // 5345/5347 are VulkanMemoryModel /
  // PhysicalStorageBufferAddresses (stripping = invalid SPIR-V).
  // Run-to-run variance points at state-cache poison / stock
  // compiler race under parallel compile. System only:
  // state cache off + serialize compiler (1 thread). Turnip
  // baseline (4 threads, cache on) untouched.
  const bool system_driver = !std::getenv("DMC5RT_VK_GIPA");
  if (system_driver && !std::getenv("DXVK_STATE_CACHE")) {
    setenv("DXVK_STATE_CACHE", "0", 1);
  }
  std::fprintf(stderr,
      "checkpoint dxvk_system_guard driver=%s state_cache=%s "
      "compiler_threads=%s\n",
      system_driver ? "system" : "custom",
      system_driver ? "off" : "default",
      system_driver ? "1" : "4");
  // A user-set DXVK_CONFIG always wins.
  if (!std::getenv("DXVK_CONFIG")) {
    std::string cfg = hud_opt_in ? "DXVK_HUD=full;" : "";
    cfg +=
        "dxvk.tilerMode=False;dxvk.lowerSinCos=True;"
        "dxvk.enableImplicitResolves=False;";
    if (system_driver) {
      cfg += "dxvk.numCompilerThreads=1;dxvk.enableStateCache=False;";
    } else {
      // Owner order 2027-01-02: all CPU cores on shader compile.
      // 4 capped an 8-core phone; use online cores (cap 8, heat).
      long cores = sysconf(_SC_NPROCESSORS_ONLN);
      if (cores < 1) cores = 4;
      if (cores > 8) cores = 8;
      cfg += "dxvk.numCompilerThreads=" + std::to_string(cores) + ";";
    }
    cfg +=
        "dxvk.enableUnifiedImageLayouts=False;"
        "dxvk.enableGraphicsPipelineLibrary=False;"
        "dxgi.enableHDR=False;d3d11.relaxedBarriers=True;"
        "d3d11.constantBufferRangeCheck=False";
    setenv("DXVK_CONFIG", cfg.c_str(), 1);
    std::fprintf(stderr,
        "checkpoint dxvk_config env=%s\n", std::getenv("DXVK_CONFIG"));
  }
  const char* dir = std::getenv("DMC5RT_DXVK_DIR");
  auto path = [&](const char* name) {
    if (!dir || !*dir) return std::string(name);
    std::string d(dir);
    while (d.size() > 1 && d.back() == '/') d.pop_back();
    return d + "/" + name;
  };
  // Preload the SDL3 WSI shim GLOBAL first: DXVK dlopens
  // "libSDL3.so" by bare name at WSI init, which only resolves if
  // the shim is already loaded (APK native lib dir / Termux dir is
  // not guaranteed on the bare-name search path). Same for dxgi
  // before d3d11 (inter-lib DT_NEEDED). A dir was given => the
  // shim must come from there; no dir => bare-name best effort.
  void* sdl = dlopen(path("libSDL3.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (!sdl) {
    const char* err = dlerror();
    std::fprintf(stderr,
        "checkpoint dxvk_bridge load %s libSDL3.so dir=%s err=%s\n",
        (dir && *dir) ? "FAIL" : "WARN", dir ? dir : "(unset)",
        err ? err : "?");
    if (dir && *dir) return nullptr;
  }
  // Shim just loaded: hand it the current real window now, before
  // any swapchain creation (see forward_window_to_sdl).
  if (sdl) forward_window_to_sdl(g_host_window.load());
  void* dxgi = dlopen(path("libdxvk_dxgi.so").c_str(),
                      RTLD_NOW | RTLD_GLOBAL);
  if (!dxgi) {
    const char* err = dlerror();
    std::fprintf(stderr,
        "checkpoint dxvk_bridge load FAIL libdxvk_dxgi.so dir=%s err=%s\n",
        dir ? dir : "(unset)", err ? err : "?");
    return nullptr;
  }
  void* d3d = dlopen(path("libdxvk_d3d11.so").c_str(),
                     RTLD_NOW | RTLD_GLOBAL);
  if (!d3d) {
    const char* err = dlerror();
    std::fprintf(stderr,
        "checkpoint dxvk_bridge load FAIL libdxvk_d3d11.so dir=%s err=%s\n",
        dir ? dir : "(unset)", err ? err : "?");
    return nullptr;
  }
  // Custom GPU driver (Turnip via libadrenotools in the shell):
  // DMC5RT_VK_GIPA holds the proven vkGetInstanceProcAddr pointer
  // (same process). Hand it to BOTH DXVK libs before any device
  // creation; absent env = stock driver, unchanged. Setter
  // missing with env set = loud fail in log, stock would silently
  // black-screen again.
  if (const char* gipa_env = std::getenv("DMC5RT_VK_GIPA");
      gipa_env && *gipa_env) {
    void* gipa = reinterpret_cast<void*>(
        std::strtoull(gipa_env, nullptr, 0));
    using Setter = void (*)(void*);
    auto set_dxgi = reinterpret_cast<Setter>(
        dlsym(dxgi, "dmc5rt_dxvk_set_instance_proc_addr"));
    auto set_d3d = reinterpret_cast<Setter>(
        dlsym(d3d, "dmc5rt_dxvk_set_instance_proc_addr"));
    if (set_dxgi) set_dxgi(gipa);
    if (set_d3d) set_d3d(gipa);
    const char* drv = std::getenv("DMC5RT_GPU_DRIVER");
    std::fprintf(stderr,
        "checkpoint gpu_driver_dxvk name=%s gipa=%p setter_dxgi=%d "
        "setter_d3d11=%d%s\n",
        drv ? drv : "custom", gipa, set_dxgi ? 1 : 0, set_d3d ? 1 : 0,
        (set_dxgi && set_d3d) ? "" : " FAIL setter missing, stock path");
  } else {
    std::fprintf(stderr, "checkpoint gpu_driver_dxvk name=stock gipa=none\n");
  }
  g_invalidate_dxgi.store(reinterpret_cast<InvalidateSurfaceFn>(
      dlsym(dxgi, "dmc5rt_dxvk_invalidate_surface")));
  g_invalidate_d3d.store(reinterpret_cast<InvalidateSurfaceFn>(
      dlsym(d3d, "dmc5rt_dxvk_invalidate_surface")));
  std::fprintf(stderr,
      "checkpoint bg_invalidate_setters dxgi=%d d3d11=%d\n",
      g_invalidate_dxgi.load() ? 1 : 0,
      g_invalidate_d3d.load() ? 1 : 0);
  g_backend.create_device = dlsym(d3d, "D3D11CreateDevice");
  g_backend.create_device_and_swapchain =
      dlsym(d3d, "D3D11CreateDeviceAndSwapChain");
  g_backend.create_dxgi_factory1 = dlsym(dxgi, "CreateDXGIFactory1");
  g_backend.create_dxgi_factory2 = dlsym(dxgi, "CreateDXGIFactory2");
  g_backend.dxgi_get_debug_interface1 =
      dlsym(dxgi, "DXGIGetDebugInterface1");
  g_backend.ok = g_backend.create_device &&
                 g_backend.create_device_and_swapchain &&
                 g_backend.create_dxgi_factory1;
  std::fprintf(stderr,
      "checkpoint dxvk_bridge load ok=%d create=%p swap=%p factory=%p\n",
      g_backend.ok ? 1 : 0, g_backend.create_device,
      g_backend.create_device_and_swapchain,
      g_backend.create_dxgi_factory1);
  return g_backend.ok ? &g_backend : nullptr;
#else
  return nullptr;
#endif
}

// A failed probe must not poison a later corrected dir (shell
// surface recreate / env fix): forget failure, keep success.
void reset_failed_backend() {
  if (!g_backend.ok) g_backend = Backend{};
}
void com_dispatch_inner(GuestCtx& c, int slot, uint32_t kind_in = 0xffffffffu) {
  uint64_t self = c.gpr[RCX];
  if (!guest_range(c, self, 160)) {
    std::fprintf(stderr, "checkpoint d3d11 com_dispatch bad self=0x%llx slot=%d\n",
                 (unsigned long long)self, slot);
    c.gpr[RAX] = kEInvalidArg; return;
  }
  Kind kind = kind_in != 0xffffffffu ? (Kind)kind_in
                                     : (Kind)field32(c, self, 12);
  if (void* host = validated_host_ptr(c, self)) {
    bridge_dispatch(c, kind, slot, self, host);
    return;
  }
  {  // Name every COM call once per kind+slot: after-latency fatal
     // had no log between SetMaximumFrameLatency and FatalAppExitW.
    static std::map<uint32_t, int> seen;
    uint32_t key = (kind << 16) | (uint32_t)slot;
    if (++seen[key] <= 2)
      std::fprintf(stderr, "checkpoint com kind=%u slot=%d self=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx\n",
                   kind, slot, (unsigned long long)self,
                   (unsigned long long)c.gpr[RDX],
                   (unsigned long long)c.gpr[8],
                   (unsigned long long)c.gpr[9]);
  }
  if (kind == kDead) { c.gpr[RAX] = kEFail; return; }
  if (slot == 0) {  // QueryInterface(riid, ppv)
    Guid g{};
    if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
      c.gpr[RAX] = kEInvalidArg; return;
    }
    // Cross-interface QI needs a wrapper object (slot layouts collide
    // on one vtable: IDXGIDevice slot 7 GetAdapter vs ID3D11Device
    // slot 7 CreateUAV; ID3D11Multithread slot 3 Enter vs CreateBuffer).
    Kind wrap_kind = kDead;
    uint64_t wrap_owner = self;
    if (kind == kDevice && is_dxgi_device_iid(g)) wrap_kind = kDxgiDevice;
    else if ((kind == kDevice || kind == kContext || kind == kDxgiDevice) &&
             guid_eq(g, kIidMultithread)) {
      wrap_kind = kMultithread;
      if (kind == kContext) { guest_read(c, self + 16, wrap_owner); }
      if (kind == kDxgiDevice) { guest_read(c, self + 16, wrap_owner); }
    } else if (kind == kDevice &&
               iid_in(g, {kIidD3d11Debug, kIidD3d11InfoQueue}))
      wrap_kind = kDebug;
    else if (kind == kDxgiDevice && is_d3d11_device_iid(g)) {
      uint64_t dev = 0; guest_read(c, self + 16, dev);
      if (!dev) { c.gpr[RAX] = kEFail; return; }
      add_ref(c, dev);
      write_out(c, c.gpr[8], dev, "QI ppv");
      log_iid("OK->device", kind, g);
      c.gpr[RAX] = kSOk; return;
    }
    if (wrap_kind != kDead) {
      uint64_t wrap = make_object(c, wrap_kind);
      if (!wrap) { c.gpr[RAX] = kEFail; return; }
      guest_write(c, wrap + 16, wrap_owner);
      // IDXGIDevice1 default MaximumFrameLatency is 1.
      if (wrap_kind == kDxgiDevice) set_field32(c, wrap, 216, 1);
      add_ref(c, wrap_owner);
      write_out(c, c.gpr[8], wrap, "QI ppv");
      log_iid(wrap_kind == kDxgiDevice ? "IDXGIDevice-family" :
              wrap_kind == kMultithread ? "ID3D11Multithread" : "debug",
              kind, g);
      c.gpr[RAX] = kSOk; return;
    }
    if (!iid_allowed(kind, g)) {
      write_out(c, c.gpr[8], 0, "QI ppv");
      log_iid("E_NOINTERFACE", kind, g);
      c.gpr[RAX] = kENoInterface; return;
    }
    add_ref(c, self);
    write_out(c, c.gpr[8], self, "QI ppv");
    log_iid("OK", kind, g);
    c.gpr[RAX] = kSOk; return;
  }
  if (slot == 1) { c.gpr[RAX] = add_ref(c, self); return; }
  if (slot == 2) {  // Release
    uint32_t r = field32(c, self, 8);
    r = r ? r - 1 : 0;
    set_field32(c, self, 8, r);
    if (!r) {
      set_field32(c, self, 12, kDead);
      guest_free(c, self);
    }
    c.gpr[RAX] = r; return;
  }
  uint64_t device = 0; guest_read(c, self + 16, device);
  switch (kind) {
    case kFactory:
      if (slot == 7 || slot == 12) {  // EnumAdapters[1](index, ppAdapter)
        if (!c.gpr[8]) { c.gpr[RAX] = kEInvalidArg; return; }
        if (c.gpr[RDX] != 0) {
          guest_write(c, c.gpr[8], (uint64_t)0);
          c.gpr[RAX] = kDxgiNotFound; return;
        }
        uint64_t ad = make_adapter(c);
        if (!write_out(c, c.gpr[8], ad, "EnumAdapters pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi EnumAdapters[%llu] adapter=0x%llx\n",
                     (unsigned long long)c.gpr[RDX],
                     (unsigned long long)ad);
        c.gpr[RAX] = ad ? kSOk : kEFail; return;
      }
      if (slot == 8) {  // MakeWindowAssociation(hwnd, flags)
        std::fprintf(stderr, "checkpoint dxgi MakeWindowAssociation hwnd=0x%llx flags=0x%llx\n",
                     (unsigned long long)c.gpr[RDX],
                     (unsigned long long)c.gpr[8]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 9) {  // GetWindowAssociation(pHwnd)
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 10) {  // CreateSwapChain(device, desc, ppSwapChain)
        if (!c.gpr[8] || !c.gpr[9]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t sc = make_object(c, kSwapChain);
        if (!sc) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, sc + 16, c.gpr[RDX]);
        if (guest_range(c, c.gpr[8], 72)) {
          std::memcpy(guest_ptr(c, sc + 48), guest_ptr(c, c.gpr[8]), 72);
          uint64_t hw = 0; guest_read(c, c.gpr[8] + 48, hw);
          guest_write(c, sc + 40, hw);  // OutputWindow for GetHwnd
        }
        if (!write_out(c, c.gpr[9], sc, "CreateSwapChain pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi CreateSwapChain sc=0x%llx dev=0x%llx\n",
                     (unsigned long long)sc, (unsigned long long)c.gpr[RDX]);
        milestone_note("swapchain_create"); c.gpr[RAX] = kSOk; return;
      }
      if (slot == 11) {  // CreateSoftwareAdapter: no software rasterizer
        std::fprintf(stderr, "checkpoint dxgi CreateSoftwareAdapter E_NOTIMPL\n");
        c.gpr[RAX] = kENotImpl; return;
      }
      if (slot == 13) { c.gpr[RAX] = 1; return; }  // IsCurrent
      if (slot == 14) { c.gpr[RAX] = 0; return; }
      if (slot == 15 || slot == 24) {
        uint64_t pp = 0;
        guest_read(c, c.gpr[RSP] + 0x28 + (slot == 15 ? 8 : 0), pp);  // ForHwnd pp=arg6
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t sc = make_object(c, kSwapChain);
        if (!sc) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, sc + 16, c.gpr[RDX]);
        uint64_t desc = slot == 15 ? c.gpr[9] : c.gpr[8];
        if (desc && guest_range(c, desc, 36)) {
          // DESC1 (w,h,format@8,stereo,sample@16,usage,count@24) ->
          // normalize into classic desc storage GetDesc/GetDesc1 read.
          uint32_t w = 0, h = 0, fmt = 0, cnt = 0;
          guest_read(c, desc, w); guest_read(c, desc + 4, h);
          guest_read(c, desc + 8, fmt); guest_read(c, desc + 24, cnt);
          guest_write(c, sc + 48, w); guest_write(c, sc + 52, h);
          guest_write(c, sc + 48 + 16, fmt);
          guest_write(c, sc + 48 + 40, cnt);
        }
        if (slot == 15) guest_write(c, sc + 40, c.gpr[8]);  // hwnd
        if (!write_out(c, pp, sc, "CreateSwapChainForHwnd pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi CreateSwapChainFor%s sc=0x%llx dev=0x%llx\n",
                     slot == 15 ? "Hwnd" : "Composition",
                     (unsigned long long)sc, (unsigned long long)c.gpr[RDX]);
        milestone_note("swapchain_create_forhwnd"); c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 16 && slot <= 23) { c.gpr[RAX] = kSOk; return; }
      // Factory3 25 GetCreationFlags; Factory4 26 EnumAdapterByLuid /
      // 27 EnumWarpAdapter; Factory5 28 CheckFeatureSupport;
      // Factory6 29 EnumAdapterByGpuPreference; Factory7 30/31
      // Register/UnregisterAdaptersChangedEvent.
      if (slot == 25) { c.gpr[RAX] = 0; return; }
      if (slot == 26 || slot == 27 || slot == 29) {
        uint64_t pp = slot == 27 ? c.gpr[8] : c.gpr[9];
        if (slot == 29) { uint64_t v = 0;
          guest_read(c, c.gpr[RSP] + 0x28, v); pp = v; }
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        if ((slot == 26 || slot == 29) && c.gpr[RDX] != 0 && slot == 29) {
          guest_write(c, pp, (uint64_t)0); c.gpr[RAX] = kDxgiNotFound; return;
        }
        uint64_t ad = make_adapter(c);
        guest_write(c, pp, ad);
        c.gpr[RAX] = ad ? kSOk : kEFail; return;
      }
      if (slot == 28) {  // CheckFeatureSupport(feature,pData,size)
        if (c.gpr[8] && guest_range(c, c.gpr[8], (uint32_t)c.gpr[9])) {
          std::memset(c.mem + c.gpr[8], 0, (size_t)(uint32_t)c.gpr[9]);
          // DXGI_FEATURE_PRESENT_ALLOW_TEARING=0: Vulkan present on
          // Adreno supports immediate/tearing present.
          if (c.gpr[RDX] == 0 && (uint32_t)c.gpr[9] >= 4)
            guest_write(c, c.gpr[8], (uint32_t)1);
        }
        c.gpr[RAX] = c.gpr[8] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 30) {
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)1);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 31) { c.gpr[RAX] = kSOk; return; }
      break;
    case kAdapter:
      if (slot == 7) {  // EnumOutputs(index, ppOutput): one display
        if ((uint32_t)c.gpr[RDX] != 0 || !c.gpr[8]) {
          if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0);
          c.gpr[RAX] = kDxgiNotFound; return;
        }
        uint64_t out = make_object(c, kOutput);
        if (!write_out(c, c.gpr[8], out, "EnumOutputs pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi EnumOutputs[0] output=0x%llx\n",
                     (unsigned long long)out);
        c.gpr[RAX] = out ? kSOk : kEFail; return;
      }
      if (slot == 8 || slot == 10) {  // GetDesc / GetDesc1(pDesc)
        c.gpr[RAX] = fill_adapter_desc(c, c.gpr[RDX], slot == 10)
                         ? kSOk : kEInvalidArg;
        return;
      }
      if (slot == 9) {  // CheckInterfaceSupport(riid, pUMDVersion)
        Guid g{};
        if (!c.gpr[RDX] || !guest_read(c, c.gpr[RDX], g)) {
          c.gpr[RAX] = kEInvalidArg; return; }
        if (is_d3d11_device_iid(g) || is_dxgi_device_iid(g)) {
          if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0x00010000ull);
          c.gpr[RAX] = kSOk; return;
        }
        log_iid("CheckInterfaceSupport unsupported", kind, g);
        c.gpr[RAX] = kDxgiUnsupported; return;
      }
      if (slot == 11) {  // GetDesc2 = Desc1 + Flags
        if (!fill_adapter_desc(c, c.gpr[RDX], true)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        if (guest_range(c, c.gpr[RDX], 316))
          guest_write(c, c.gpr[RDX] + 312, (uint32_t)0);
        c.gpr[RAX] = kSOk; return;
      }
      // Adapter3: 12/13 content-protection event, 14
      // QueryVideoMemoryInfo, 15 SetVideoMemoryReservation, 16/17
      // budget-change event. Adapter4: 18 GetDesc3.
      if (slot == 12 || slot == 16) {
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)1);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 13 || slot == 15 || slot == 17) { c.gpr[RAX] = kSOk; return; }
      if (slot == 14) {  // DXGI_QUERY_VIDEO_MEMORY_INFO (32B)
        if (!c.gpr[8] || !guest_range(c, c.gpr[8], 32)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::memset(c.mem + c.gpr[8], 0, 32);
        guest_write(c, c.gpr[8], (uint64_t)4ull << 30);  // Budget
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 18) {  // GetDesc3 = Desc2 + Flags3
        if (!fill_adapter_desc(c, c.gpr[RDX], true)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        if (guest_range(c, c.gpr[RDX], 320)) {
          guest_write(c, c.gpr[RDX] + 312, (uint32_t)0);
          guest_write(c, c.gpr[RDX] + 316, (uint32_t)0);
        }
        c.gpr[RAX] = kSOk; return;
      }
      break;
    case kSwapChain:
      if (slot == 7) {  // GetDevice(riid, ppDevice)
        Guid g{};
        if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g) ||
            !device) { c.gpr[RAX] = kEInvalidArg; return; }
        if (!is_d3d11_device_iid(g) && !guid_eq(g, kIidUnknown)) {
          guest_write(c, c.gpr[8], (uint64_t)0);
          log_iid("SwapChain GetDevice E_NOINTERFACE", kind, g);
          c.gpr[RAX] = kENoInterface; return;
        }
        add_ref(c, device);
        guest_write(c, c.gpr[8], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 8 || slot == 22) {  // Present / Present1
        if (!g_init) dx11_init(nullptr);
        dx11_present();
        { uint64_t ev = 0; guest_read(c, self + 224, ev);
          if (ev && !release_semaphore_handle(ev)) signal_event_handle(ev); } if(dx11_present_count()<=3||dx11_present_count()%10==0) milestone_print("present");
        if (dx11_present_count() <= 3 || dx11_present_count() % 60 == 0)
          std::fprintf(stderr, "checkpoint dxgi Present count=%llu\n",
                       (unsigned long long)dx11_present_count());
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 18) {  // GetDesc1 (DXGI_SWAP_CHAIN_DESC1, 36B)
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], 36)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::memset(c.mem + c.gpr[RDX], 0, 36);
        uint32_t w = 0, h = 0, fmt = 0, cnt = 0;
        guest_read(c, self + 48, w); guest_read(c, self + 52, h);
        guest_read(c, self + 48 + 16, fmt); guest_read(c, self + 48 + 40, cnt);
        guest_write(c, c.gpr[RDX], w); guest_write(c, c.gpr[RDX] + 4, h);
        guest_write(c, c.gpr[RDX] + 8, fmt);
        guest_write(c, c.gpr[RDX] + 16, (uint32_t)1);  // SampleDesc.Count
        guest_write(c, c.gpr[RDX] + 24, cnt ? cnt : 2);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 20) {  // GetHwnd
        if (c.gpr[RDX]) { uint64_t hw = 0; guest_read(c, self + 40, hw);
                          guest_write(c, c.gpr[RDX], hw); }
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 23) { c.gpr[RAX] = 0; return; }  // IsTemporaryMonoSupported
      // SwapChain2: 29 SetSourceSize 30 GetSourceSize 31
      // SetMaximumFrameLatency 32 GetMaximumFrameLatency 33
      // GetFrameLatencyWaitableObject 34/35 matrix. SwapChain3: 36
      // GetCurrentBackBufferIndex 37 CheckColorSpaceSupport 38
      // SetColorSpace1 39 ResizeBuffers1. SwapChain4: 40 SetHDRMetaData.
      if (slot == 29) {  // SetSourceSize
        guest_write(c, self + 48, (uint32_t)c.gpr[RDX]);
        guest_write(c, self + 52, (uint32_t)c.gpr[8]);
        post_swapchain_window_message(&c, self, "SetSourceSize",
                                      (uint32_t)c.gpr[RDX],
                                      (uint32_t)c.gpr[8]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 30) {
        uint32_t w = 0, h = 0;
        guest_read(c, self + 48, w); guest_read(c, self + 52, h);
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], w);
        if (c.gpr[8]) guest_write(c, c.gpr[8], h);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 31) { set_field32(c, self, 216, (uint32_t)c.gpr[RDX]);
                        c.gpr[RAX] = kSOk; return; }
      if (slot == 32) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX],
                                     field32(c, self, 216) ? field32(c, self, 216) : 1);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 33) {  // GetFrameLatencyWaitableObject
        uint64_t ev = 0; guest_read(c, self + 224, ev);
        if (!ev || !sync_handle_live(ev)) {
          long lat = (long)field32(c, self, 216);
          if (lat < 1) lat = 1;
          ev = create_semaphore_handle(lat, lat);
          guest_write(c, self + 224, ev);
          std::fprintf(stderr,
              "checkpoint dxgi frame_latency_waitable event=0x%llx "
              "latency=%ld\n",
              (unsigned long long)ev, lat);
        }
        c.gpr[RAX] = ev; return;
      }
      if (slot == 34 || slot == 38 || slot == 40) { c.gpr[RAX] = kSOk; return; }
      if (slot == 35) {
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 24))
          std::memset(c.mem + c.gpr[RDX], 0, 24);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 36) { c.gpr[RAX] = 0; return; }  // back buffer index
      if (slot == 37) {  // CheckColorSpaceSupport: PRESENT for sRGB
        if (c.gpr[8]) guest_write(c, c.gpr[8],
            (uint32_t)(c.gpr[RDX] <= 3 ? 0x1 : 0));
        c.gpr[RAX] = c.gpr[8] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 39) {  // ResizeBuffers1(count,w,h,format,flags,...)
        if (c.gpr[8]) guest_write(c, self + 48, (uint32_t)c.gpr[8]);
        if (c.gpr[9]) guest_write(c, self + 52, (uint32_t)c.gpr[9]);
        post_swapchain_window_message(&c, self, "ResizeBuffers1",
                                      (uint32_t)c.gpr[8],
                                      (uint32_t)c.gpr[9]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 19 && slot <= 28) { c.gpr[RAX] = kSOk; return; }
      if (slot == 10) { set_field32(c, self, 32, c.gpr[RDX] ? 1 : 0);
                         post_swapchain_window_message(
                             &c, self, "SetFullscreenState");
                         c.gpr[RAX] = kSOk; return; }
      if (slot == 11) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], field32(c, self, 32));
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 12) {  // GetDesc
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 72))
          std::memcpy(c.mem + c.gpr[RDX], c.mem + self + 48, 72);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 13) {  // ResizeBuffers(count,w,h,format,flags)
        if (c.gpr[8]) guest_write(c, self + 48, (uint32_t)c.gpr[8]);
        if (c.gpr[9]) guest_write(c, self + 52, (uint32_t)c.gpr[9]);
        post_swapchain_window_message(&c, self, "ResizeBuffers");
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 14) {  // ResizeTarget
        uint32_t aw = 0, ah = 0;
        if (c.gpr[RDX]) { guest_read(c, c.gpr[RDX], aw);
                          guest_read(c, c.gpr[RDX] + 4, ah); }
        post_swapchain_window_message(&c, self, "ResizeTarget", aw, ah);
        c.gpr[RAX] = kSOk; return; }
      if (slot == 15) {  // GetContainingOutput: the one display
        if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t out = make_object(c, kOutput);
        if (!write_out(c, c.gpr[RDX], out, "GetContainingOutput pp")) {
          c.gpr[RAX] = kEInvalidArg; return; }
        std::fprintf(stderr, "checkpoint dxgi GetContainingOutput output=0x%llx\n",
                     (unsigned long long)out);
        c.gpr[RAX] = out ? kSOk : kEFail; return;
      }
      if (slot == 16) {  // GetFrameStatistics: zeroed, honest no data
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 32))
          std::memset(c.mem + c.gpr[RDX], 0, 32);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 17) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)dx11_present_count());
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 9) {  // GetBuffer(index, riid, ppSurface)
        if (!c.gpr[9]) { c.gpr[RAX] = kEInvalidArg; return; }
        Guid g{};
        if (c.gpr[8] && guest_read(c, c.gpr[8], g))
          log_iid("GetBuffer", kind, g);
        uint64_t buf = make_object(c, kChild);
        if (!buf) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, buf + 16, device);
        // Real backbuffer Texture2D desc from swapchain desc:
        // zeroed desc (w/h/format=0) after GetBuffer is an init-abort
        // candidate before shader/present. Classic swap desc:
        // w@48 h@52 format@64 usage@84; Texture2D desc at obj+128.
        uint32_t bw=0,bh=0,bfmt=0,busage=0;
        guest_read(c,self+48,bw); guest_read(c,self+52,bh);
        guest_read(c,self+64,bfmt); guest_read(c,self+84,busage);
        if(!bw)bw=1280; if(!bh)bh=720; if(!bfmt)bfmt=28;
        set_field32(c,buf,212,5); set_field32(c,buf,224,1); // backbuffer mark
        guest_write(c,buf+128,bw); guest_write(c,buf+132,bh);
        guest_write(c,buf+136,(uint32_t)1); guest_write(c,buf+140,(uint32_t)1);
        guest_write(c,buf+144,bfmt); guest_write(c,buf+148,(uint32_t)1);
        guest_write(c,buf+156,(uint32_t)0); // Usage DEFAULT
        guest_write(c,buf+160,(uint32_t)(0x20|0x8)); // RTV|SRV bind
        guest_write(c,buf+200,(uint64_t)bw*bh*4);
        set_field32(c,buf,208,bw*4);
        std::fprintf(stderr,"checkpoint dxgi GetBuffer desc %ux%u format=%u usage=0x%x\n",bw,bh,bfmt,busage);
        if (!write_out(c, c.gpr[9], buf, "GetBuffer pp")) {
          milestone_note("create_fail"); c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi GetBuffer index=%llu buf=0x%llx\n",
                     (unsigned long long)c.gpr[RDX], (unsigned long long)buf);
        milestone_note("getbuffer");
        c.gpr[RAX] = kSOk; return;
      }
      break;
    case kDevice: {
      // ID3D11Device inherits IUnknown only: Create* start at slot 3
      // (old mapping was +4, GetFeatureLevel etc. landed wrong).
      auto stack_arg_at = [&](int i) {
        uint64_t v = 0;
        guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)i * 8, v);
        return v;
      };
      if (slot >= 3 && slot <= 28) {  // Create*/OpenSharedResource
        // pp out-pointer position per ID3D11Device vtable (this=rcx):
        // 3-10 desc/init/pp or resource/desc/pp -> pp=r9
        // 11 InputLayout pp=stack1, 12/13/15-18 shaders pp=stack0,
        // 14 GSWithSO pp=stack6, 19 ClassLinkage pp=rdx,
        // 20-27 desc/pp -> pp=r8, 28 OpenSharedResource pp=r9.
        // (Old mapping wrote pp=r8/r9 for shaders: linkage/desc
        // pointers got overwritten with the object, pp stayed null.)
        uint64_t pp = 0;
        if (slot == 11) pp = stack_arg_at(1);
        else if (slot == 14) pp = stack_arg_at(6);
        else if (slot >= 12 && slot <= 18) pp = stack_arg_at(0);
        else if (slot == 19) pp = c.gpr[RDX];
        else if (slot >= 20 && slot <= 27) pp = c.gpr[8];  // incl 27 DeferredContext(flags,pp)
        else pp = c.gpr[9];
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        bool shader = slot >= 12 && slot <= 18;
        if (shader && (!c.gpr[RDX] || !c.gpr[8])) {
          guest_write(c, pp, (uint64_t)0);
          std::fprintf(stderr, "checkpoint d3d11 CreateShader slot=%d E_INVALIDARG bytecode=0x%llx len=%llu\n",
                       slot, (unsigned long long)c.gpr[RDX],
                       (unsigned long long)c.gpr[8]);
          milestone_note("create_fail");
          c.gpr[RAX] = kEInvalidArg; return;
        }
        uint64_t obj = make_object(c, slot == 27 ? kContext : kChild);
        if (!obj) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, obj + 16, self);
        set_field32(c, obj, 212, (uint32_t)slot);  // creation slot
        // Store desc (slots 3-10,20-26 desc at rdx; views resource
        // at rdx + desc at r8) so GetDesc/Map see real sizes.
        uint64_t desc = (slot >= 7 && slot <= 10) ? c.gpr[8] : c.gpr[RDX];
        if (slot >= 7 && slot <= 10) guest_write(c, obj + 192, c.gpr[RDX]);
        if (desc && guest_range(c, desc, 64) && slot != 19 && slot != 27 && slot != 28)
          std::memcpy(c.mem + obj + 128, c.mem + desc, 64);
        if (slot >= 7 && slot <= 10) {
          // View creation: guest passes desc=null for default view
          // (device seq Tex2D->SRV r8=0 ->RTV r8=0). Zeroed stored
          // desc reads back Format=0/ViewDimension=UNKNOWN on
          // GetDesc -- init-abort candidate. Synthesize real desc
          // from resource creation slot + stored resource desc.
          uint64_t res = c.gpr[RDX];
          uint32_t rslot = (res && guest_range(c,res,228)) ? field32(c,res,212) : 0;
          auto rf = [&](uint32_t off){ return (res&&guest_range(c,res,228))?field32(c,res,128+off):0; };
          if (!desc) {
            uint32_t fmt=0,dim=0,array=1,mips=1,samples=1,misc=0;
            if (rslot==4){fmt=rf(12);mips=rf(4);array=rf(8);}
            else if (rslot==5){fmt=rf(16);mips=rf(8);array=rf(12);samples=rf(20);misc=rf(40);}
            else if (rslot==6){fmt=rf(16);mips=rf(12);}
            // typeless -> default typed view format
            switch(fmt){case 27:fmt=28;break;case 53:fmt=54;break;case 39:fmt=41;break;
              case 44:fmt=45;break;case 55:fmt=56;break;case 60:fmt=61;break;
              case 9:fmt=10;break;case 15:fmt=16;break;case 31:fmt=32;break;
              case 34:fmt=35;break;case 62:fmt=63;break;case 19:fmt=20;break;
              case 22:fmt=23;break;case 25:fmt=26;break;default:break;}
            bool cube=(misc&4)!=0;
            if (slot==7) dim = rslot==3?1:rslot==4?(array>1?3:2):rslot==6?8:
                cube?(array>6?10:9):samples>1?(array>1?7:6):(array>1?5:4);
            else if (slot==10) dim = rslot==4?(array>1?2:1):
                samples>1?(array>1?5:4):(array>1?3:2);  // DSV dims
            else dim = rslot==3?1:rslot==4?(array>1?3:2):rslot==6?8:
                samples>1?(array>1?7:6):(array>1?5:4);  // UAV/RTV dims
            std::memset(c.mem+obj+128,0,40);
            set_field32(c,obj,128,fmt); set_field32(c,obj,132,dim);
            uint32_t u = slot==10?140:136;  // DSV union after Flags
            if (slot==7) {  // SRV: MostDetailedMip=0, MipLevels=-1
              set_field32(c,obj,u,0); set_field32(c,obj,u+4,0xFFFFFFFFu);
              if (dim==3||dim==5||dim==7){set_field32(c,obj,u+8,0);set_field32(c,obj,u+12,array?array:1);}
              if (dim==10){set_field32(c,obj,u+8,0);set_field32(c,obj,u+12,array/6?array/6:1);}
              if (dim==1){uint32_t bw=rf(0),stride=rf(20);
                set_field32(c,obj,u,0);
                set_field32(c,obj,u+4,stride?bw/stride:bw/4);}
            } else {  // RTV/UAV/DSV: MipSlice=0 (+array slice/count)
              set_field32(c,obj,u,0);
              if (dim==3||dim==5||dim==7||(slot==10&&(dim==2||dim==3||dim==5))){
                set_field32(c,obj,u+4,0); set_field32(c,obj,u+8,array?array:1);}
              if (dim==1&&slot!=10){uint32_t bw=rf(0),stride=rf(20);
                set_field32(c,obj,u+4,stride?bw/stride:bw/4);}
            }
            std::fprintf(stderr,"checkpoint d3d11 view slot=%d desc=null synth format=%u dim=%u res_slot=%u mips=%u array=%u\n",
              slot,fmt,dim,rslot,mips,array);
          } else {
            std::fprintf(stderr,"checkpoint d3d11 view slot=%d desc format=%u dim=%u res_slot=%u\n",
              slot,field32(c,obj,128),field32(c,obj,132),rslot);
          }
        }
        uint64_t backing_size = 0;
        uint32_t d0 = 0, d1 = 0, d2 = 0;
        guest_read(c, obj + 128, d0); guest_read(c, obj + 132, d1);
        guest_read(c, obj + 136, d2);
        if (slot == 3) backing_size = d0;                       // ByteWidth
        else if (slot == 4) backing_size = (uint64_t)d0 * 4;    // Width
        else if (slot == 5) backing_size = (uint64_t)d0 * d1 * 4;
        else if (slot == 6) backing_size = (uint64_t)d0 * d1 * d2 * 4;
        if (backing_size > (256ull << 20)) backing_size = 256ull << 20;
        guest_write(c, obj + 200, backing_size);
        if (shader) {  // store real DXBC bytecode, log magic/len
          uint32_t magic=0; guest_read(c,c.gpr[RDX],magic);
          uint64_t len=c.gpr[8];
          uint64_t store=alloc_guest(c,len?len:1);
          if(store&&guest_range(c,c.gpr[RDX],len))
            std::memcpy(guest_ptr(c,store),guest_ptr(c,c.gpr[RDX]),(size_t)len);
          guest_write(c,obj+24,store); guest_write(c,obj+200,len);
          g_shader_bytes+=len;
          std::fprintf(stderr,"checkpoint d3d11 shader slot=%d len=%llu dxbc=%d\n",
            slot,(unsigned long long)len,magic==0x43425844u?1:0);
        }
        if (slot==9||slot==59) { uint64_t res=c.gpr[RDX];
          if(res&&guest_range(c,res,228)&&field32(c,res,224)==1){
            std::fprintf(stderr,"checkpoint d3d11 RTV from backbuffer res=0x%llx desc=0x%llx\n",
              (unsigned long long)res,(unsigned long long)c.gpr[8]);
            if(!g_rtv_bb.load()){g_post_rtv_armed=true;milestone_note("rtv_bb");}else g_rtv_bb++;
          } }
        if (slot == 5) set_field32(c, obj, 208, d0 * 4);  // row pitch
        if (!write_out(c, pp, obj, "Create pp")) {
          std::fprintf(stderr, "checkpoint d3d11 Create slot=%d FAIL bad pp=0x%llx\n",
                       slot, (unsigned long long)pp);
          milestone_note("create_fail");
          c.gpr[RAX] = kEInvalidArg; return;
        }
        static const char* kCreateNames[] = {"","","","Buffer","Texture1D",
          "Texture2D","Texture3D","ShaderResourceView","UnorderedAccessView",
          "RenderTargetView","DepthStencilView","InputLayout","VertexShader",
          "GeometryShader","GeometryShaderWithStreamOutput","PixelShader",
          "HullShader","DomainShader","ComputeShader","ClassLinkage",
          "BlendState","DepthStencilState","RasterizerState","SamplerState",
          "Query","Predicate","Counter","DeferredContext","OpenSharedResource"};
        static std::atomic<uint64_t> create_logs{0};
        if (create_logs++ < 200)
          std::fprintf(stderr, "checkpoint d3d11 Create%s slot=%d obj=0x%llx size=%llu\n",
                       kCreateNames[slot], slot, (unsigned long long)obj,
                       (unsigned long long)backing_size);
        // Category milestone: first of each kind prints summary,
        // later ones only count (grep tail stays readable).
        auto cat = [&](std::atomic<uint64_t>& ctr, const char* name) {
          if (ctr.load() == 0) milestone_note(name); else ctr++;
        };
        if (slot == 3) cat(g_buffer, "buffer");
        else if (slot >= 4 && slot <= 6) cat(g_texture, "texture");
        else if (slot == 7 || slot == 8) cat(g_view, "view");
        else if (slot == 9) cat(g_rtv, "rtv");
        else if (slot == 10) cat(g_dsv, "dsv");
        else if (slot == 11) cat(g_input_layout, "input_layout");
        else if (slot >= 12 && slot <= 18) cat(g_shader, "shader");
        else if (slot >= 20 && slot <= 23) cat(g_state, "state");
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 29) {  // CheckFormatSupport(format, pSupport)
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0x3FFFF);
        c.gpr[RAX] = c.gpr[8] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 30) {  // CheckMultisampleQualityLevels
        if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)1);
        c.gpr[RAX] = c.gpr[9] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 31) {  // CheckCounterInfo: zeroed
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 16))
          std::memset(c.mem + c.gpr[RDX], 0, 16);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 32) {  // CheckCounter: no counters implemented
        std::fprintf(stderr, "checkpoint d3d11 CheckCounter E_NOTIMPL\n");
        c.gpr[RAX] = kENotImpl; return;
      }
      if (slot == 33) {  // CheckFeatureSupport(feature, pData, size)
        uint32_t feature = (uint32_t)c.gpr[RDX];
        uint32_t size = (uint32_t)c.gpr[9];
        if (!c.gpr[8] || !size || !guest_range(c, c.gpr[8], size)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        uint32_t in_fmt = 0; guest_read(c, c.gpr[8], in_fmt);
        std::fprintf(stderr, "checkpoint d3d11 CheckFeatureSupport feature=%u size=%u in=%u\n",
                     feature, size, in_fmt);
        std::memset(c.mem + c.gpr[8], 0, size);
        if (feature == 2 || feature == 3) guest_write(c, c.gpr[8], in_fmt);
        auto put32 = [&](uint32_t off, uint32_t v) {
          if (off + 4 <= size) guest_write(c, c.gpr[8] + off, v);
        };
        switch (feature) {
          case 0: put32(0, 1); put32(4, 1); break;   // THREADING: both TRUE
          case 2: case 3: put32(4, 0x3FFFF); break;  // FORMAT_SUPPORT[2]
          case 7: case 9: case 11: case 13: put32(0, 1); break;  // D3D9 opts
          case 16: put32(0, 40); put32(4, 40); break;  // GPU VA bits
          // FL11_0 on Adreno/Vulkan: zeroed OPTIONS structs read as
          // "capability absent" and are a silent init-abort candidate
          // (com_fails=0). Fill the fields Vulkan actually backs.
          case 5:  // D3D11_OPTIONS
            put32(0,1);   // OutputMergerLogicOp
            put32(4,1);   // UAVOnlyRenderingForcedSampleCount
            put32(8,1);   // DiscardAPIsSeenByDriver
            put32(12,1);  // FlagsForUpdateAndCopySeenByDriver
            put32(16,1);  // ClearView
            put32(20,1);  // CopyWithOverlap
            put32(24,1);  // ConstantBufferPartialUpdate
            put32(28,1);  // ConstantBufferOffsetting
            put32(32,1);  // MapNoOverwriteOnDynamicConstantBuffer
            put32(36,1);  // MapNoOverwriteOnDynamicBufferSRV
            put32(40,1);  // MultisampleRTVWithForcedSampleCountOne
            put32(44,1);  // SAD4ShaderInstructions
            put32(48,1);  // ExtendedDoublesShaderInstructions
            put32(52,1);  // ExtendedResourceSharing
            break;
          case 8:  // SHADER_MIN_PRECISION_SUPPORT: 16-bit both stages
            put32(0,1); put32(4,1); break;
          case 10:  // D3D11_OPTIONS1
            put32(0,0);   // TiledResourcesTier 0 (not claimed)
            put32(4,1);   // MinMaxFiltering
            put32(8,1);   // ClearViewAlsoSupportsDepthOnlyFormats
            put32(12,1);  // MapOnDefaultBuffers
            break;
          case 12: put32(0,1); break;  // MARKER: Profile
          case 14:  // D3D11_OPTIONS2
            put32(0,1);   // PSSpecifiedStencilRefSupported
            put32(4,1);   // TypedUAVLoadAdditionalFormats
            put32(8,0);   // ROVsSupported (not claimed)
            put32(12,0);  // ConservativeRasterizationTier
            put32(16,0);  // TiledResourcesTier
            put32(20,1);  // MapOnDefaultTextures
            put32(24,1);  // StandardSwizzle
            put32(28,1);  // UnifiedMemoryArchitecture
            break;
          case 15:  // D3D11_OPTIONS3
            put32(0,1);   // VPAndRTArrayIndexFromAnyShaderFeedingRasterizer
            break;
          case 17:  // D3D11_OPTIONS4: NV12 shared texture
            put32(0,1); break;
          case 18:  // SHADER_CACHE: MaximumCacheSizeMB
            put32(0,256); break;
          case 19:  // COMMAND_QUEUE_PRIORITY: both supported
            put32(0,1); put32(4,1); break;
          case 1: case 4: case 6:
            break;  // DOUBLES/D3D10_X/ARCH: zeroed = not supported
          default:
            std::fprintf(stderr, "checkpoint d3d11 CheckFeatureSupport feature=%u E_INVALIDARG\n",
                         feature);
            c.gpr[RAX] = kEInvalidArg; return;
        }
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 34 && slot <= 36) {
        c.gpr[RAX] = private_data(c, self, slot == 34); return;
      }
      if (slot == 37) { c.gpr[RAX] = field32(c, self, 24); return; }
      if (slot == 38) { c.gpr[RAX] = field32(c, self, 28); return; }
      if (slot == 39) { c.gpr[RAX] = kSOk; return; }
      if (slot == 40) {  // GetImmediateContext
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 41) { set_field32(c, self, 36, (uint32_t)c.gpr[RDX]);
                        c.gpr[RAX] = kSOk; return; }
      if (slot == 42) { c.gpr[RAX] = field32(c, self, 36); return; }
      // Device1: 43 GetImmediateContext1 44 CreateDeferredContext1
      // 45/46 CreateBlend/RasterizerState1 47 CreateDeviceContextState
      // 48 OpenSharedResource1 49 OpenSharedResourceByName.
      // Device2: 50 GetImmediateContext2 51 CreateDeferredContext2
      // 52 GetResourceTiling 53 CheckMultisampleQualityLevels1.
      // Device3: 54-60 Create*1/2 61 GetImmediateContext3 62
      // CreateDeferredContext3 63 WriteToSubresource 64
      // ReadFromSubresource. Device4: 65/66 device-removed event.
      // Device5: 67 OpenSharedFence 68 CreateFence.
      if (slot == 43 || slot == 50 || slot == 61) {
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 44 || slot == 51 || slot == 62) {
        uint64_t pp = c.gpr[8];  // CreateDeferredContext1/2/3(flags,pp)
        if (!pp) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t ctx = make_object(c, kContext);
        if (!ctx) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, ctx + 16, self);
        guest_write(c, pp, ctx);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 52) {  // GetResourceTiling: zeroed tiling struct
        if (c.gpr[8] && guest_range(c, c.gpr[8], 32))
          std::memset(guest_ptr(c, c.gpr[8]), 0, 32);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 53) {  // CheckMultisampleQualityLevels1
        if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)1);
        c.gpr[RAX] = c.gpr[9] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 65) {  // RegisterDeviceRemovedEvent(handle, cookie*)
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)1);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 66) { c.gpr[RAX] = kSOk; return; }  // Unregister
      if ((slot >= 45 && slot <= 49) || (slot >= 54 && slot <= 60) ||
          slot == 67 || slot == 68) {
        // CreateBlend/RasterizerState1/2, CreateDeviceContextState,
        // OpenSharedResource1/ByName, CreateTexture2D1/3D1,
        // CreateSRV1/UAV1/RTV1, CreateQuery1, OpenSharedFence,
        // CreateFence: all create a child object; pp position varies.
        uint64_t pp = 0;
        if (slot == 47) pp = stack_arg_at(2);
        else if (slot == 49) pp = stack_arg_at(0);  // OpenSharedResourceByName(name,access,riid,pp)
        else if (slot == 68) pp = stack_arg_at(0);
        else if (slot == 45 || slot == 46 || slot == 56 || slot == 60)
          pp = c.gpr[8];            // desc, pp
        else pp = c.gpr[9];         // desc/resource, init/desc, pp
        if (!pp) { milestone_note("create_fail");
                   c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t obj = make_object(c, kChild);
        if (!obj) { milestone_note("create_fail");
                    c.gpr[RAX] = kEFail; return; }
        guest_write(c, obj + 16, self);
        set_field32(c, obj, 212, (uint32_t)slot);
        if (slot == 47) {  // pChosenFeatureLevel at stack1
          uint64_t chosen = stack_arg_at(1);
          if (chosen) guest_write(c, chosen, field32(c, self, 24));
        }
        if (!write_out(c, pp, obj, "Create1 pp")) {
          milestone_note("create_fail");
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint d3d11 Create1 slot=%d obj=0x%llx\n",
                     slot, (unsigned long long)obj);
        if (slot == 59) { if (!g_rtv.load()) milestone_note("rtv"); else g_rtv++; }
        else if (slot == 54 || slot == 55) {
          if (!g_texture.load()) milestone_note("texture"); else g_texture++;
        } else if (slot == 57 || slot == 58) {
          if (!g_view.load()) milestone_note("view"); else g_view++;
        } else if (slot == 45 || slot == 46 || slot == 56) {
          if (!g_state.load()) milestone_note("state"); else g_state++;
        }
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 63 || slot == 64) {  // void subresource copy: logged
        std::fprintf(stderr, "checkpoint d3d11 Device slot=%d subresource no-op\n",
                     slot);
        c.gpr[RAX] = kSOk; return;
      }
      break;
    }
    case kContext: {
      if (slot == 3) {  // GetDevice
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 4 && slot <= 6) {
        c.gpr[RAX] = private_data(c, self, slot == 4); return;
      }
      if (slot == 14) {  // Map(resource,sub,type,flags,pMapped)
        // Thunk-entry rsp: 5th arg (flags) at +0x28, 6th
        // (pMapped) at +0x30. Reading +0x28 took flags=0 as the
        // out pointer and failed every fake-path Map with
        // E_INVALIDARG (device 2026-12-29 run_14 FatalAppExitW
        // mapresource after bridge demotion, see validated_host_ptr).
        uint64_t mapped = 0;
        guest_read(c, c.gpr[RSP] + 0x30, mapped);
        if (!mapped || !guest_range(c, mapped, 24)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        uint64_t res = c.gpr[RDX];
        uint64_t backing = 0, bsize = 0;
        uint32_t pitch = 0;
        if (res && guest_range(c, res, 216) &&
            (Kind)field32(c, res, 12) == kChild) {
          guest_read(c, res + 24, backing);
          guest_read(c, res + 200, bsize);
          pitch = field32(c, res, 208);
          if (!backing) {
            backing = alloc_guest(c, bsize ? bsize : (1 << 20));
            if (backing) guest_write(c, res + 24, backing);
          }
        } else {
          backing = alloc_guest(c, 1 << 20);
          bsize = 1 << 20;
        }
        if (!backing) { c.gpr[RAX] = kEFail; return; }
        guest_write(c, mapped, backing);
        guest_write(c, mapped + 8, pitch ? pitch : (uint32_t)4096);
        guest_write(c, mapped + 12, (uint32_t)(bsize ? bsize : (1 << 20)));
        static std::atomic<uint64_t> map_logs{0};
        if (map_logs++ < 32)
          std::fprintf(stderr, "checkpoint d3d11 Map res=0x%llx size=%llu pitch=%u\n",
                       (unsigned long long)res, (unsigned long long)bsize,
                       pitch);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 29) {  // GetData(async,pData,size,flags): done, zeroed
        if (c.gpr[8] && c.gpr[9] && guest_range(c,c.gpr[8],c.gpr[9]))
          std::memset(guest_ptr(c,c.gpr[8]),0,(size_t)c.gpr[9]);
        c.gpr[RAX]=kSOk; return;
      }
      if (handle_context_state(c, self, slot)) { c.gpr[RAX]=kSOk; return; }
      if (slot == 111) {  // Flush (was 109=CSGetConstantBuffers)
        if (!g_flush.load()) milestone_note("flush"); else g_flush++;
        c.gpr[RAX]=kSOk; return;
      }
      if (slot == 112) { c.gpr[RAX]=0; return; }  // GetType immediate
      if (slot == 113) { c.gpr[RAX]=0; return; }  // GetContextFlags
      if (slot == 114) {  // FinishCommandList(restore, ppCommandList)
        if (!c.gpr[8]) { c.gpr[RAX]=kEInvalidArg; return; }
        uint64_t cl=make_object(c,kChild);
        if (!cl) { c.gpr[RAX]=kEFail; return; }
        guest_write(c,cl+16,device);
        if (!write_out(c,c.gpr[8],cl,"FinishCommandList pp")) {
          c.gpr[RAX]=kEInvalidArg; return; }
        c.gpr[RAX]=kSOk; return;
      }
      if (slot==41||slot==42) {  // Dispatch: compute, not draw
        if (!g_dispatch.load()) milestone_note("dispatch");
        else g_dispatch++;
      }
      if (slot==12||slot==13||slot==20||slot==21||slot==38||slot==39||
          slot==40) {  // graphics Draw* variants only
        uint64_t d=g_draw.load();
        if (!d) { milestone_note("draw");
          std::lock_guard<std::mutex> lk(g_ctx_m); CtxState& st=ctx_state(self);
          std::fprintf(stderr,"checkpoint d3d11 first_draw slot=%d rdx=0x%llx r8=0x%llx r9=0x%llx om_rtv0=0x%llx dsv=0x%llx viewports=%u ia_layout=0x%llx vs=0x%llx ps=0x%llx topology=%u\n",
            slot,(unsigned long long)c.gpr[RDX],(unsigned long long)c.gpr[8],
            (unsigned long long)c.gpr[9],(unsigned long long)st.rtv[0],
            (unsigned long long)st.dsv,st.num_viewports,
            (unsigned long long)st.ia_layout,(unsigned long long)st.shader[0],
            (unsigned long long)st.shader[1],st.topology);
        } else { g_draw++; if((d+1)%1000==0) milestone_print("draw"); }
      }
      if (slot>=50 && slot<=53) {  // Clear RTV/UAVUint/UAVFloat/DSV
        if (!g_clear.load()) milestone_note("clear"); else g_clear++;
      }
      if (slot == 146 || slot == 147) {
        // Context4 Signal(fence,value) / Wait(fence,value): advance
        // the fence completed value + signal pending events (was
        // no-op S_OK: fence completion via context never advanced,
        // SetEventOnCompletion waiters parked forever).
        uint64_t fence = c.gpr[RDX], value = c.gpr[8];
        if (fence && guest_range(c, fence, 288)) {
          uint64_t completed = 0; guest_read(c, fence + 256, completed);
          if (slot == 146 && value > completed) {
            guest_write(c, fence + 256, value);
            uint64_t pv = 0, pev = 0;
            guest_read(c, fence + 264, pv); guest_read(c, fence + 272, pev);
            if (pev && value >= pv) {
              signal_event_handle(pev);
              guest_write(c, fence + 272, (uint64_t)0);
            }
          }
        }
        c.gpr[RAX] = kSOk; return;
      }
      // Remaining context methods: void state/draw, accept no-op
      // until Vulkan backend records them; never E_NOTIMPL for void ABI.
      c.gpr[RAX] = kSOk; return;
    }
    case kChild: {
      // Child slot meaning depends on creation slot (field 212):
      // resource 3-6: 7 GetType 8 SetEvictionPriority
      //   9 GetEvictionPriority 10 GetDesc
      // view 7-10: 7 GetResource 8 GetDesc
      // state/query 20-26: 7 GetDesc. Shader/layout/linkage: none.
      // (Old code: slot8 always GetDesc memcpy + slot7 GetType
      // never wrote dimension -- guest read uninitialized/UNKNOWN.)
      uint32_t cslot = field32(c, self, 212);
      if (slot == 3) {  // ID3D11DeviceChild::GetDevice
        if (!c.gpr[RDX] || !device) { c.gpr[RAX] = kEInvalidArg; return; }
        add_ref(c, device);
        guest_write(c, c.gpr[RDX], device);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot >= 4 && slot <= 6) {
        c.gpr[RAX] = private_data(c, self, slot == 4); return;
      }
      auto copy_desc = [&](uint32_t size) {
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], size)) {
          c.gpr[RAX] = kEInvalidArg; return; }
        std::memcpy(guest_ptr(c,c.gpr[RDX]), guest_ptr(c,self+128), size);
        c.gpr[RAX] = kSOk;
      };
      if (cslot >= 3 && cslot <= 6) {  // ID3D11Resource
        if (slot == 7) {  // GetType(pResourceDimension)
          if (!c.gpr[RDX]) { c.gpr[RAX]=kEInvalidArg; return; }
          guest_write(c, c.gpr[RDX], cslot-2);  // BUFFER1 TEX1D2 2D3 3D4
          c.gpr[RAX]=kSOk; return;
        }
        if (slot == 8) { set_field32(c,self,216,(uint32_t)c.gpr[RDX]);
                         c.gpr[RAX]=kSOk; return; }  // SetEvictionPriority
        if (slot == 9) { c.gpr[RAX]=field32(c,self,216); return; }
        if (slot == 10) {  // GetDesc: Buffer24 Tex1D32 Tex2D44 Tex3D40
          copy_desc(cslot==3?24:cslot==4?32:cslot==5?44:40); return; }
      } else if (cslot >= 7 && cslot <= 10) {  // view
        if (slot == 7) {  // GetResource
          uint64_t parent = 0; guest_read(c, self + 192, parent);
          if (!c.gpr[RDX]) { c.gpr[RAX]=kEInvalidArg; return; }
          if (parent) add_ref(c, parent);
          guest_write(c, c.gpr[RDX], parent);
          c.gpr[RAX] = kSOk; return;
        }
        if (slot == 8) { copy_desc(40); return; }  // view GetDesc
      } else if ((cslot >= 20 && cslot <= 26) || cslot==45 || cslot==46 ||
                 cslot==56 || cslot==60) {
        if (slot == 7) { copy_desc(cslot==21||cslot==23?52:cslot==22||cslot==46||cslot==56?40:cslot==60?12:cslot>=24&&cslot!=45?8:64); return; }
      }
      if (cslot == 67 || cslot == 68) {  // ID3D11Fence (7-10 after DeviceChild)
        // Fence state at +256/+264/+272: +232 is kHostPtrOff (DXVK
        // bridge host pointer) -- storing completed there made the
        // bridge treat the value as a host COM pointer.
        uint64_t completed = 0; guest_read(c, self + 256, completed);
        if (slot == 8) { c.gpr[RAX] = completed; return; }
        if (slot == 9) {  // SetEventOnCompletion(value, event)
          if (!c.gpr[8]) { c.gpr[RAX] = kEInvalidArg; return; }
          if (completed >= c.gpr[RDX]) signal_event_handle(c.gpr[8]);
          else {
            guest_write(c, self + 264, c.gpr[RDX]);
            guest_write(c, self + 272, c.gpr[8]);
          }
          std::fprintf(stderr,
              "checkpoint d3d11 fence SetEventOnCompletion value=%llu "
              "completed=%llu event=0x%llx\n",
              (unsigned long long)c.gpr[RDX],
              (unsigned long long)completed,
              (unsigned long long)c.gpr[8]);
          c.gpr[RAX] = kSOk; return;
        }
        if (slot == 10) {  // Signal(value)
          if (c.gpr[RDX] > completed) {
            completed = c.gpr[RDX];
            guest_write(c, self + 256, completed);
          }
          uint64_t pv = 0, pev = 0;
          guest_read(c, self + 264, pv); guest_read(c, self + 272, pev);
          if (pev && completed >= pv) {
            signal_event_handle(pev);
            guest_write(c, self + 272, (uint64_t)0);
          }
          c.gpr[RAX] = kSOk; return;
        }
        if (slot == 7) {  // CreateSharedHandle: no sharing, honest fail
          c.gpr[RAX] = kENotImpl; return;
        }
      }
      std::fprintf(stderr,"checkpoint d3d11 child create_slot=%u slot=%d E_NOTIMPL\n",
                   cslot, slot);
      c.gpr[RAX] = kENotImpl; return;
    }
    case kDxgiDevice: {
      // IDXGIDevice: 3-6 DXGIObject, 7 GetAdapter, 8 CreateSurface,
      // 9 QueryResourceResidency, 10/11 GPU thread priority.
      if (slot == 7) {
        if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
        uint64_t ad = make_adapter(c);
        if (!ad) { c.gpr[RAX] = kEFail; return; }
        if (!write_out(c, c.gpr[RDX], ad, "GetAdapter pp")) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::fprintf(stderr, "checkpoint dxgi GetAdapter adapter=0x%llx\n",
                     (unsigned long long)ad);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 6) { c.gpr[RAX] = get_parent(c, kind); return; }
      if (slot == 10) { set_field32(c, self, 32, (uint32_t)c.gpr[RDX]);
                        c.gpr[RAX] = kSOk; return; }
      if (slot == 11) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], field32(c, self, 32));
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 8 || slot == 9) {
        std::fprintf(stderr, "checkpoint dxgi Device slot=%d E_NOTIMPL\n", slot);
        c.gpr[RAX] = kENotImpl; return;
      }
      // Device1: 12 SetMaximumFrameLatency 13 GetMaximumFrameLatency
      // (real store; likely the call after QI IDXGIDevice1).
      // Device2: 14 OfferResources 15 ReclaimResources 16
      // EnqueueSetEvent. Device3: 17 Trim. Device4: 18
      // OfferResources1 19 ReclaimResources1.
      if (slot == 12) {
        set_field32(c, self, 216, (uint32_t)c.gpr[RDX]);
        std::fprintf(stderr, "checkpoint dxgi SetMaximumFrameLatency=%u\n",
                     (uint32_t)c.gpr[RDX]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 13) {
        uint32_t v = field32(c, self, 216);
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], v ? v : 1);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      if (slot == 15 || slot == 19) {  // ReclaimResources[1]: all reclaimed
        uint64_t p = slot == 15 ? c.gpr[9] : 0;
        if (slot == 19) guest_read(c, c.gpr[RSP] + 0x28, p);
        if (p && guest_range(c, p, 4))
          std::memset(c.mem + p, 0, 4 * (size_t)(uint32_t)c.gpr[8]);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 16) {  // EnqueueSetEvent(event): work is synchronous
        bool ok = c.gpr[RDX] && signal_event_handle(c.gpr[RDX]);
        static std::atomic<int> logs{0};
        if (logs.fetch_add(1) < 16)
          std::fprintf(stderr,
              "checkpoint dxgi EnqueueSetEvent event=0x%llx signaled=%d\n",
              (unsigned long long)c.gpr[RDX], (int)ok);
        c.gpr[RAX] = ok ? kSOk : kEInvalidArg; return;
      }
      if (slot == 14 || slot == 17 || slot == 18) {
        c.gpr[RAX] = kSOk; return;  // Offer/Trim/Offer1 void-ish
      }
      break;  // 3-5 private data below
    }
    case kOutput: {
      // IDXGIOutput: 7 GetDesc 8 GetDisplayModeList 9
      // FindClosestMatchingMode 10 WaitForVBlank 11/12 ownership
      // 13-15 gamma 16/17 display surface 18 GetFrameStatistics.
      // Output1: 19/20 mode list1 21 surface data1 22 DuplicateOutput.
      if (slot == 6) { c.gpr[RAX] = get_parent(c, kind); return; }
      if (slot >= 3 && slot <= 5) {
        c.gpr[RAX] = slot == 4 ? kENotImpl : private_data(c, self, slot == 5);
        return;
      }
      if (slot == 7) {  // DXGI_OUTPUT_DESC (96B)
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], 96)) {
          c.gpr[RAX] = kEInvalidArg; return;
        }
        std::memset(guest_ptr(c, c.gpr[RDX]), 0, 96);
        const char* name = "\\.\\DISPLAY1";
        for (size_t i = 0; name[i]; i++)
          guest_write(c, c.gpr[RDX] + i * 2, (uint16_t)name[i]);
        guest_write(c, c.gpr[RDX] + 72, (uint32_t)1280);  // right
        guest_write(c, c.gpr[RDX] + 76, (uint32_t)720);  // bottom
        guest_write(c, c.gpr[RDX] + 80, (uint32_t)1);     // attached
        std::fprintf(stderr, "checkpoint dxgi Output GetDesc 1280x720 attached=1\n");
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 8 || slot == 19) {  // GetDisplayModeList[1]
        // Full mode list, not one 1920x1080: an engine enumerating
        // modes to match its config resolution (window was
        // 1922x1114) and finding no match is a silent-shutdown
        // candidate with com_fails=0. Respect caller capacity:
        // *pNumModes in = capacity, out = total available.
        uint64_t pnum = slot == 8 ? c.gpr[9] : 0;
        uint64_t pdesc = 0;
        if (slot == 19) { guest_read(c, c.gpr[RSP] + 0x28, pnum);
                          guest_read(c, c.gpr[RSP] + 0x30, pdesc); }
        else guest_read(c, c.gpr[RSP] + 0x28, pdesc);
        if (!pnum) { c.gpr[RAX] = kEInvalidArg; return; }
        uint32_t fmt = (uint32_t)c.gpr[RDX];
        static const uint32_t kRes[][2] = {
          {640,480},{800,600},{1024,768},{1280,720},{1280,800},
          {1366,768},{1600,900},{1680,1050},{1920,1080},{1920,1200},
          {2560,1080},{2560,1440},{3440,1440},{3840,2160}};
        static const uint32_t kRef[] = {60, 120};
        const uint32_t total = (uint32_t)(sizeof kRes/sizeof kRes[0]) * 2;
        uint32_t want = 0; guest_read(c, pnum, want);
        guest_write(c, pnum, total);
        if (pdesc && want) {
          // Stride bug (device 2026-12-27 timeout 450s dispatch
          // frozen 11.35M after gate batch): DXGI_MODE_DESC is
          // 28 bytes, MODE_DESC1 is 32 (Stereo). Writing 28 modes
          // at 32-byte stride into a 28*want guest buffer overran
          // it by 4*fill bytes -- heap corruption, guest spin.
          const uint32_t stride = slot == 19 ? 32 : 28;
          uint32_t fill = want < total ? want : total;
          for (uint32_t i = 0; i < fill; i++) {
            uint64_t d = pdesc + (uint64_t)i * stride;
            if (!guest_range(c, d, stride)) break;
            std::memset(guest_ptr(c, d), 0, stride);
            guest_write(c, d, kRes[i/2][0]);
            guest_write(c, d + 4, kRes[i/2][1]);
            guest_write(c, d + 8, kRef[i%2]);  // refresh num
            guest_write(c, d + 12, (uint32_t)1);
            guest_write(c, d + 16, fmt ? fmt : (uint32_t)28);
            // ScanlineOrdering=0, Scaling=0 (unspecified)
          }
        }
        std::fprintf(stderr,
          "checkpoint dxgi GetDisplayModeList fmt=%u total=%u want=%u\n",
          fmt, total, want);
        c.gpr[RAX] = kSOk; return;
      }
      if (slot == 9 || slot == 20) {  // closest mode = requested, logged
        uint64_t dst = slot == 9 ? c.gpr[8] : c.gpr[9];
        const uint32_t msz = slot == 20 ? 32 : 28;  // DESC1 vs DESC
        if (dst && c.gpr[RDX] && guest_range(c, dst, msz) &&
            guest_range(c, c.gpr[RDX], msz))
          std::memcpy(guest_ptr(c, dst), guest_ptr(c, c.gpr[RDX]), msz);
        c.gpr[RAX] = dst ? kSOk : kEInvalidArg; return;
      }
      if (slot == 10 || slot == 11 || slot == 12 || slot == 14) {
        c.gpr[RAX] = kSOk; return;  // vblank/ownership/gamma set
      }
      if (slot == 13 || slot == 15 || slot == 18) {
        if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 32))
          std::memset(guest_ptr(c, c.gpr[RDX]), 0, 32);
        c.gpr[RAX] = c.gpr[RDX] ? kSOk : kEInvalidArg; return;
      }
      std::fprintf(stderr, "checkpoint dxgi Output slot=%d E_NOTIMPL\n", slot);
      c.gpr[RAX] = kENotImpl; return;
    }
    case kBlob: {
      if (slot == 3) {  // GetBufferPointer
        uint64_t ptr = 0; guest_read(c, self + 24, ptr);
        c.gpr[RAX] = ptr; return;
      }
      if (slot == 4) {  // GetBufferSize
        uint64_t sz = 0; guest_read(c, self + 200, sz);
        c.gpr[RAX] = sz; return;
      }
      c.gpr[RAX] = kENotImpl; return;
    }
    case kMultithread: {
      // 3 Enter 4 Leave 5 SetMultithreadProtected 6
      // GetMultithreadProtected; state stored on the device (+220)
      // so every wrapper QI sees the same value.
      if (slot == 3 || slot == 4) { c.gpr[RAX] = kSOk; return; }
      if (slot == 5) {
        uint32_t old = device ? field32(c, device, 220) : 0;
        if (device) set_field32(c, device, 220, c.gpr[RDX] ? 1 : 0);
        c.gpr[RAX] = old; return;
      }
      if (slot == 6) {
        c.gpr[RAX] = device ? field32(c, device, 220) : 0; return;
      }
      c.gpr[RAX] = kENotImpl; return;
    }
    case kDebug: {
      // IDXGIDebug 3 ReportLiveObjects; Debug1 4/5 leak tracking
      // on/off, 6 IsLeakTrackingEnabled. ID3D11Debug/InfoQueue share
      // this object; extra slots honest E_NOTIMPL logged.
      if (slot == 3 || slot == 4 || slot == 5) { c.gpr[RAX] = kSOk; return; }
      if (slot == 6) { c.gpr[RAX] = 0; return; }
      std::fprintf(stderr, "checkpoint dxgi Debug slot=%d E_NOTIMPL\n", slot);
      c.gpr[RAX] = kENotImpl; return;
    }
    default: break;
  }
  if (slot >= 3 && slot <= 6 && kind != kDevice && kind != kContext) {
    // IDXGIObject private-data slots (3 set,4 set-interface,5 get,6 parent)
    if (slot == 6) { c.gpr[RAX] = get_parent(c, kind); return; }
    if (slot == 4) { c.gpr[RAX] = kENotImpl; return; }
    c.gpr[RAX] = private_data(c, self, slot == 5); return;
  }
  c.gpr[RAX] = kENotImpl;
}
const char* com_slot_name(uint32_t kind, int slot) {
  // Verified vtable maps: Device Create* 3-28 (3 Buffer 4 Tex1D
  // 5 Tex2D 6 Tex3D 7 SRV 8 UAV 9 RTV 10 DSV 11 InputLayout
  // 12-18 shaders 19 ClassLinkage 20-23 states 24 Query
  // 25 Predicate 26 Counter 27 DeferredContext 28 OpenShared),
  // Context 3-112, SwapChain 7 GetDevice 8 Present 9 GetBuffer
  // 12 GetDesc 13 ResizeBuffers 18 GetDesc1 22 Present1.
  if (kind == kContext) {
    static const char* n[] = {"QI","AddRef","Release","GetDevice","GetPrivateData","SetPrivateData","SetPrivateDataInterface","VSSetConstantBuffers","PSSetShaderResources","PSSetShader","PSSetSamplers","VSSetShader","DrawIndexed","Draw","Map","Unmap","PSSetConstantBuffers","IASetInputLayout","IASetVertexBuffers","IASetIndexBuffer","DrawIndexedInstanced","DrawInstanced","GSSetConstantBuffers","GSSetShader","IASetPrimitiveTopology","VSSetShaderResources","VSSetSamplers","Begin","End","GetData","SetPredication","GSSetShaderResources","GSSetSamplers","OMSetRenderTargets","OMSetRenderTargetsAndUAV","OMSetBlendState","OMSetDepthStencilState","SOSetTargets","DrawAuto","DrawIndexedInstancedIndirect","DrawInstancedIndirect","Dispatch","DispatchIndirect","RSSetState","RSSetViewports","RSSetScissorRects","CopySubresourceRegion","CopyResource","UpdateSubresource","CopyStructureCount","ClearRenderTargetView","ClearUAVUint","ClearUAVFloat","ClearDepthStencilView","GenerateMips","SetResourceMinLOD","GetResourceMinLOD","ResolveSubresource","ExecuteCommandList","HSSetShaderResources","HSSetShader","HSSetSamplers","HSSetConstantBuffers","DSSetShaderResources","DSSetShader","DSSetSamplers","DSSetConstantBuffers","CSSetShaderResources","CSSetUAV","CSSetShader","CSSetSamplers","CSSetConstantBuffers","VSGetConstantBuffers","PSGetShaderResources","PSGetShader","PSGetSamplers","VSGetShader","PSGetConstantBuffers","IAGetInputLayout","IAGetVertexBuffers","IAGetIndexBuffer","GSGetConstantBuffers","GSGetShader","IAGetPrimitiveTopology","VSGetShaderResources","VSGetSamplers","GetPredication","GSGetShaderResources","GSGetSamplers","OMGetRenderTargets","OMGetRenderTargetsAndUAV","OMGetBlendState","OMGetDepthStencilState","SOGetTargets","RSGetState","RSGetViewports","RSGetScissorRects","HSGetShaderResources","HSGetShader","HSGetSamplers","HSGetConstantBuffers","DSGetShaderResources","DSGetShader","DSGetSamplers","DSGetConstantBuffers","CSGetShaderResources","CSGetUAV","CSGetShader","CSGetSamplers","CSGetConstantBuffers","ClearState","Flush","GetType","GetContextFlags","FinishCommandList"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    static const char* x[] = {"CopySubresourceRegion1","UpdateSubresource1","DiscardResource","DiscardView","VSSetConstantBuffers1","HSSetConstantBuffers1","DSSetConstantBuffers1","GSSetConstantBuffers1","PSSetConstantBuffers1","CSSetConstantBuffers1","VSGetConstantBuffers1","HSGetConstantBuffers1","DSGetConstantBuffers1","GSGetConstantBuffers1","PSGetConstantBuffers1","CSGetConstantBuffers1","SwapDeviceContextState","ClearView","DiscardView1","UpdateTileMappings","CopyTileMappings","UpdateTiles","CopyTiles","ResizeTilePool","TiledResourceBarrier","IsAnnotationEnabled","SetMarkerInt","BeginEventInt","EndEvent","SetHardwareProtectionState","GetHardwareProtectionState","Signal","Wait"};
    if (slot >= 115 && slot < 115 + (int)(sizeof x/sizeof x[0]))
      return x[slot - 115];
    return "ContextExt";
  }
  if (kind == kDevice) {
    static const char* n[] = {"QI","AddRef","Release","CreateBuffer","CreateTexture1D","CreateTexture2D","CreateTexture3D","CreateShaderResourceView","CreateUnorderedAccessView","CreateRenderTargetView","CreateDepthStencilView","CreateInputLayout","CreateVertexShader","CreateGeometryShader","CreateGeometryShaderWithStreamOutput","CreatePixelShader","CreateHullShader","CreateDomainShader","CreateComputeShader","CreateClassLinkage","CreateBlendState","CreateDepthStencilState","CreateRasterizerState","CreateSamplerState","CreateQuery","CreatePredicate","CreateCounter","CreateDeferredContext","OpenSharedResource","CheckFormatSupport","CheckMultisampleQualityLevels","CheckCounterInfo","CheckCounter","CheckFeatureSupport","GetPrivateData","SetPrivateData","SetPrivateDataInterface","GetFeatureLevel","GetCreationFlags","GetDeviceRemovedReason","GetImmediateContext","SetExceptionMode","GetExceptionMode","GetImmediateContext1","CreateDeferredContext1","CreateBlendState1","CreateRasterizerState1","CreateDeviceContextState","OpenSharedResource1","OpenSharedResourceByName","GetImmediateContext2","CreateDeferredContext2","GetResourceTiling","CheckMultisampleQualityLevels1","CreateTexture2D1","CreateTexture3D1","CreateRasterizerState2","CreateShaderResourceView1","CreateUnorderedAccessView1","CreateRenderTargetView1","CreateQuery1","GetImmediateContext3","CreateDeferredContext3","WriteToSubresource","ReadFromSubresource","RegisterDeviceRemovedEvent","UnregisterDeviceRemovedEvent","OpenSharedFence","CreateFence"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "DeviceExt";
  }
  if (kind == kSwapChain) {
    static const char* n[] = {"QI","AddRef","Release","SetPrivateData","SetPrivateDataInterface","GetPrivateData","GetParent","GetDevice","Present","GetBuffer","SetFullscreenState","GetFullscreenState","GetDesc","ResizeBuffers","ResizeTarget","GetContainingOutput","GetFrameStatistics","GetLastPresentCount","GetDesc1","GetFullscreenDesc","GetHwnd","GetCoreWindow","Present1","IsTemporaryMonoSupported","GetRestrictToOutput","SetBackgroundColor","GetBackgroundColor","SetRotation","GetRotation","SetSourceSize","GetSourceSize","SetMaximumFrameLatency","GetMaximumFrameLatency","GetFrameLatencyWaitableObject","SetMatrixTransform","GetMatrixTransform","GetCurrentBackBufferIndex","CheckColorSpaceSupport","SetColorSpace1","ResizeBuffers1","SetHDRMetaData"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "SwapChainExt";
  }
  if (kind == kChild) {
    static const char* n[] = {"QI","AddRef","Release","GetDevice","GetPrivateData","SetPrivateData","SetPrivateDataInterface","Child7","Child8","Child9","Child10"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "ChildExt";
  }
  if (kind == kFactory) {
    static const char* n[] = {"QI","AddRef","Release","SetPrivateData","SetPrivateDataInterface","GetPrivateData","GetParent","EnumAdapters","MakeWindowAssociation","GetWindowAssociation","CreateSwapChain","CreateSoftwareAdapter","EnumAdapters1","IsCurrent","IsWindowedStereoEnabled","CreateSwapChainForHwnd","CreateSwapChainForCoreWindow","GetSharedResourceAdapterLuid","RegisterStereoStatusWindow","RegisterStereoStatusEvent","UnregisterStereoStatus","RegisterOcclusionStatusWindow","RegisterOcclusionStatusEvent","UnregisterOcclusionStatus","CreateSwapChainForComposition","GetCreationFlags","EnumAdapterByLuid","EnumWarpAdapter","CheckFeatureSupport","EnumAdapterByGpuPreference","RegisterAdaptersChangedEvent","UnregisterAdaptersChangedEvent"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "FactoryExt";
  }
  if (kind == kAdapter) {
    static const char* n[] = {"QI","AddRef","Release","SetPrivateData","SetPrivateDataInterface","GetPrivateData","GetParent","EnumOutputs","GetDesc","CheckInterfaceSupport","GetDesc1","GetDesc2","RegisterContentProtectionEvent","UnregisterContentProtectionEvent","QueryVideoMemoryInfo","SetVideoMemoryReservation","RegisterVideoMemoryBudgetEvent","UnregisterVideoMemoryBudgetEvent","GetDesc3"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "AdapterExt";
  }
  if (kind == kOutput) {
    static const char* n[] = {"QI","AddRef","Release","SetPrivateData","SetPrivateDataInterface","GetPrivateData","GetParent","GetDesc","GetDisplayModeList","FindClosestMatchingMode","WaitForVBlank","TakeOwnership","ReleaseOwnership","GetGammaControlCapabilities","SetGammaControl","GetGammaControl","SetDisplaySurface","GetDisplaySurfaceData","GetFrameStatistics","GetDisplayModeList1","FindClosestMatchingMode1","GetDisplaySurfaceData1","DuplicateOutput","SupportsOverlays","CheckOverlaySupport","CheckOverlayColorSpaceSupport","DuplicateOutput1","GetDesc1","CheckHardwareCompositionSupport"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "OutputExt";
  }
  if (kind == kDxgiDevice) {
    static const char* n[] = {"QI","AddRef","Release","SetPrivateData","SetPrivateDataInterface","GetPrivateData","GetParent","GetAdapter","CreateSurface","QueryResourceResidency","SetGPUThreadPriority","GetGPUThreadPriority","SetMaximumFrameLatency","GetMaximumFrameLatency","OfferResources","ReclaimResources","EnqueueSetEvent","Trim","OfferResources1","ReclaimResources1"};
    if (slot >= 0 && slot < (int)(sizeof n/sizeof n[0])) return n[slot];
    return "DxgiDeviceExt";
  }
  return "COM";
}
void com_dispatch(GuestCtx& c, int slot) {
  // Sampled profiler (2026-12-30 FPS): steady_clock x2 on EVERY
  // COM call (hundreds/frame) was itself frame cost. Time 1/64,
  // scale x64; counts stay exact.
  static thread_local uint64_t fc_seq = 0;
  bool fc_sample = (fc_seq++ & 63) == 0;
  auto fc_t0 = fc_sample ? std::chrono::steady_clock::now()
                         : std::chrono::steady_clock::time_point{};
  uint64_t self=c.gpr[RCX], rdx=c.gpr[RDX], r8=c.gpr[8], r9=c.gpr[9];
  // Root-cause cut beyond setter dedupe (2027-01-02): field32 ->
  // guest_read -> guest_page_mapped VMA scan on EVERY COM call
  // (13k+/frame). Self arrived via its own vtable, guest already
  // dereferenced it: identity mode direct header read, no probe.
  uint32_t kind = 0;
  if (guest_range(c,self,160)) {
    if (c.identity_mem) std::memcpy(&kind, guest_ptr(c,self)+12, 4);
    else kind = field32(c,self,12);
  }
  com_dispatch_inner(c, slot, kind);
  { // TLS-batched counters: 2 shared atomic RMW per COM call
    // bounced one cache line across guest threads (audit
    // 2027-01-02). Publish every 256 calls/thread; frame_cost
    // lag <256/thread, totals exact at publish.
    static thread_local uint64_t pend_com = 0, pend_ctx = 0;
    static thread_local uint64_t pend_ck[CK_N] = {};
    pend_com++; if (kind == kContext) pend_ctx++;
    int ck = CK_OTHER;
    if (kind == kSwapChain && (slot == 8 || slot == 22)) ck = CK_PRESENT;
    else if (kind == kContext) {
      if (slot==12||slot==13||slot==20||slot==21||slot==38||slot==39||slot==40) ck = CK_DRAW;
      else if (slot==41||slot==42) ck = CK_DISPATCH;
      else if (slot==8||slot==25||slot==31||slot==33||slot==34||slot==59||slot==63||slot==67||slot==68) ck = CK_BIND;
      else if (slot==7||slot==9||slot==10||slot==11||slot==16||slot==22||slot==23||slot==24||slot==26||slot==32||slot==35||slot==36||slot==43||slot==60||slot==61||slot==62||slot==64||slot==65||slot==66||slot==69||slot==70||slot==71) ck = CK_SETTER;
      else if (slot>=14 && slot<=58) ck = CK_ACTION;
    }
    pend_ck[ck]++;
    if (pend_com >= 256) {
      g_fc_com_calls.fetch_add(pend_com, std::memory_order_relaxed);
      if (pend_ctx)
        g_fc_ctx_calls.fetch_add(pend_ctx, std::memory_order_relaxed);
      for (int i = 0; i < CK_N; i++)
        if (pend_ck[i]) { g_ck[i].fetch_add(pend_ck[i], std::memory_order_relaxed); pend_ck[i]=0; }
      pend_com = pend_ctx = 0;
    }
    if (fc_sample) {
      uint64_t ns = (uint64_t)std::chrono::duration_cast<
          std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - fc_t0).count() * 64;
      g_fc_bridge_ns += ns;
      if (kind == 5 && slot >= 0 && slot < 160) g_slot_ns[slot] += ns;
      if (kind == kSwapChain && (slot == 8 || slot == 22))
        g_fc_present_ns += ns;
    } }
  // Name/snprintf only when a note will actually record:
  // post_rtv disarms after draw+1200 presents and com_fail
  // records failures only, yet name was computed every call.
  bool note_needed = g_post_rtv_armed.load(std::memory_order_relaxed) ||
      ((uint32_t)c.gpr[RAX] & 0x80000000u);
  if (!note_needed) return;
  if (kind == kChild && guest_range(c,self,228)) {
    // Name by creation slot: Tex2D.GetDesc / SRV.GetDesc etc.
    static thread_local char buf[40];
    uint32_t cs = field32(c,self,212);
    const char* what = slot==7?(cs>=7&&cs<=10?"GetResource":cs>=3&&cs<=6?"GetType":"GetDesc")
      : slot==8?(cs>=7&&cs<=10?"GetDesc":"SetEvictionPriority")
      : slot==9?"GetEvictionPriority" : slot==10?"GetDesc" : com_slot_name(kind,slot);
    std::snprintf(buf,sizeof buf,"%s.%s",cs>=3&&cs<=68?com_slot_name(kDevice,(int)cs)+6:"Child",what);
    post_rtv_note(buf, kind, slot, rdx, r8, r9, c.gpr[RAX]);
    com_fail_note(buf, kind, slot, rdx, r8, r9, c.gpr[RAX]);
  } else {
    post_rtv_note(com_slot_name(kind,slot), kind, slot, rdx, r8, r9, c.gpr[RAX]);
    com_fail_note(com_slot_name(kind,slot), kind, slot, rdx, r8, r9, c.gpr[RAX]);
  }
}
template <int N> void com_thunk(GuestCtx& c) { com_dispatch(c, N); }
template <int... Is> void register_thunks(std::integer_sequence<int, Is...>) {
  (register_guest_fn(kComBase + (uint64_t)Is * 16, &com_thunk<Is>), ...);
}
void ensure_thunks() {
  static std::once_flag once;
  std::call_once(once, [] { register_thunks(std::make_integer_sequence<int, kSlots>{}); });
}
uint64_t stack_arg(GuestCtx& c, int idx) {  // arg5 at rsp+0x28
  uint64_t v = 0;
  guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)idx * 8, v);
  return v;
}
void s_create_dxgi_factory1(GuestCtx& c) {  // (riid, ppFactory)
  ensure_thunks();
  Guid g{};
  if (!c.gpr[RCX] || !c.gpr[RDX] || !guest_read(c, c.gpr[RCX], g)) {
    c.gpr[RAX] = kEInvalidArg; return;
  }
  if (bridge_enabled()) {
    const Backend* b = load_backend();
    if (!b || !b->create_dxgi_factory1) {
      guest_write(c, c.gpr[RDX], (uint64_t)0);
      std::fprintf(stderr, "checkpoint dxvk_bridge factory FAIL no backend\n");
      c.gpr[RAX] = kEFail; return;
    }
    void* out = nullptr;
    uint64_t ha[12] = {(uint64_t)(uintptr_t)guest_ptr(c, c.gpr[RCX]),
                       (uint64_t)(uintptr_t)&out};
    uint32_t hr = (uint32_t)call_host_free(b->create_dxgi_factory1, ha);
    if ((int32_t)hr >= 0 && out) {
      uint64_t wrap = wrap_host(c, kFactory, out);
      guest_write(c, c.gpr[RDX], wrap);
      std::fprintf(stderr,
          "checkpoint dxvk_bridge CreateDXGIFactory1 wrap=0x%llx\n",
          (unsigned long long)wrap);
      c.gpr[RAX] = wrap ? kSOk : kEFail;
    } else {
      guest_write(c, c.gpr[RDX], (uint64_t)0);
      c.gpr[RAX] = hr;
    }
    return;
  }
  if (!iid_allowed(kFactory, g)) {
    guest_write(c, c.gpr[RDX], (uint64_t)0);
    log_iid("E_NOINTERFACE factory", kFactory, g);
    c.gpr[RAX] = kENoInterface; return;
  }
  uint64_t f = make_object(c, kFactory);
  if (!f) { c.gpr[RAX] = kEFail; return; }
  guest_write(c, c.gpr[RDX], f);
  if (!g_init) dx11_init(nullptr);
  std::fprintf(stderr, "checkpoint dxgi CreateDXGIFactory factory=0x%llx\n",
               (unsigned long long)f);
  c.gpr[RAX] = kSOk;
}
void s_create_dxgi_factory2(GuestCtx& c) {  // (flags, riid, ppFactory)
  uint64_t flags = c.gpr[RCX];
  c.gpr[RCX] = c.gpr[RDX]; c.gpr[RDX] = c.gpr[8];
  s_create_dxgi_factory1(c);
  std::fprintf(stderr, "checkpoint dxgi CreateDXGIFactory2 flags=%llu result=0x%llx\n",
               (unsigned long long)flags, (unsigned long long)c.gpr[RAX]);
}
void s_dxgi_debug_interface(GuestCtx& c) {  // (flags, riid, ppDebug)
  ensure_thunks();
  Guid g{};
  if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
    c.gpr[RAX] = kEInvalidArg; return;
  }
  if (bridge_enabled()) {
    const Backend* b = load_backend();
    if (!b || !b->dxgi_get_debug_interface1) {
      guest_write(c, c.gpr[8], (uint64_t)0);
      c.gpr[RAX] = kENotImpl; return;
    }
    void* out = nullptr;
    uint64_t ha[12] = {c.gpr[RCX],
                       (uint64_t)(uintptr_t)guest_ptr(c, c.gpr[RDX]),
                       (uint64_t)(uintptr_t)&out};
    uint32_t hr = (uint32_t)call_host_free(b->dxgi_get_debug_interface1, ha);
    if ((int32_t)hr >= 0 && out)
      guest_write(c, c.gpr[8], wrap_host(c, kDebug, out));
    else
      guest_write(c, c.gpr[8], (uint64_t)0);
    c.gpr[RAX] = hr; return;
  }
  if (!iid_allowed(kDebug, g)) {
    guest_write(c, c.gpr[8], (uint64_t)0);
    log_iid("E_NOINTERFACE debug", kDebug, g);
    c.gpr[RAX] = kENoInterface; return;
  }
  uint64_t dbg = make_object(c, kDebug);
  if (!dbg) { c.gpr[RAX] = kEFail; return; }
  guest_write(c, c.gpr[8], dbg);
  std::fprintf(stderr, "checkpoint dxgi DXGIGetDebugInterface1 dbg=0x%llx\n",
               (unsigned long long)dbg);
  c.gpr[RAX] = kSOk;
}
// Shared D3D11CreateDevice / ...AndSwapChain core. Stack layout
// differs only after sdkVersion (arg7): plain ppDevice/pLevel/ppCtx
// at stack 3/4/5; AndSwapChain swapDesc/ppSwap/ppDevice/pLevel/ppCtx
// at stack 3/4/5/6/7.
void d3d11_create_common(GuestCtx& c, bool with_swap) {
  ensure_thunks();
  uint64_t adapter = c.gpr[RCX];
  uint32_t driver = (uint32_t)c.gpr[RDX];
  uint32_t flags = (uint32_t)c.gpr[9];
  uint64_t levels = stack_arg(c, 0);
  uint32_t num_levels = (uint32_t)stack_arg(c, 1);
  uint32_t sdk = (uint32_t)stack_arg(c, 2);
  uint64_t swap_desc = with_swap ? stack_arg(c, 3) : 0;
  uint64_t pp_swap = with_swap ? stack_arg(c, 4) : 0;
  uint64_t pp_device = stack_arg(c, with_swap ? 5 : 3);
  uint64_t p_level = stack_arg(c, with_swap ? 6 : 4);
  uint64_t pp_ctx = stack_arg(c, with_swap ? 7 : 5);
  uint32_t first_levels[4] = {0, 0, 0, 0};
  if (levels)
    for (int i = 0; i < 4 && i < (int)num_levels; i++)
      guest_read(c, levels + i * 4, first_levels[i]);
  std::fprintf(stderr,
      "checkpoint d3d11_create%s adapter=0x%llx driver=%u software=0x%llx "
      "flags=0x%x levels=0x%llx num=%u [%x %x %x %x] sdk=%u ppdev=0x%llx "
      "plevel=0x%llx ppctx=0x%llx ppswap=0x%llx\n",
      with_swap ? "_and_swapchain" : "", (unsigned long long)adapter, driver,
      (unsigned long long)c.gpr[8], flags, (unsigned long long)levels,
      num_levels, first_levels[0], first_levels[1], first_levels[2],
      first_levels[3], sdk, (unsigned long long)pp_device,
      (unsigned long long)p_level, (unsigned long long)pp_ctx,
      (unsigned long long)pp_swap);
  auto fail = [&](uint32_t hr, const char* why) {
    if (pp_device) guest_write(c, pp_device, (uint64_t)0);
    if (pp_ctx) guest_write(c, pp_ctx, (uint64_t)0);
    if (pp_swap) guest_write(c, pp_swap, (uint64_t)0);
    if (p_level) guest_write(c, p_level, (uint32_t)0);
    std::fprintf(stderr, "checkpoint d3d11_create FAIL hr=0x%x %s\n", hr, why);
    c.gpr[RAX] = hr;
  };
  if (bridge_enabled()) {
    const Backend* b = load_backend();
    void* fn = with_swap ? (b ? b->create_device_and_swapchain : nullptr)
                         : (b ? b->create_device : nullptr);
    if (!fn) { fail(kEFail, "dxvk_bridge no backend"); return; }
    void* host_adapter = nullptr;
    if (adapter) {
      host_adapter = host_ptr_of(c, adapter);
      if (!host_adapter) { fail(kEInvalidArg, "fake adapter to bridged create"); return; }
    }
    std::vector<uint8_t> desc_copy;
    void* desc_ptr = nullptr;
    if (with_swap) {
      if (!swap_desc || !guest_range(c, swap_desc, 72)) {
        fail(kEInvalidArg, "bad swapchain desc"); return;
      }
      desc_copy.assign(guest_ptr(c, swap_desc), guest_ptr(c, swap_desc) + 72);
      uint64_t ghwnd = 0;
      std::memcpy(&ghwnd, desc_copy.data() + 48, 8);
      if (ghwnd) g_last_guest_hwnd.store(ghwnd);
      void* hw = g_host_window.load();
      if (ghwnd && !hw) {
        fail(kDxgiUnsupported, "dxvk_bridge no host window set"); return;
      }
      uint64_t hv = ghwnd ? (uint64_t)(uintptr_t)window_token() : 0;
      std::memcpy(desc_copy.data() + 48, &hv, 8);
      desc_ptr = desc_copy.data();
    }
    void *out_dev = nullptr, *out_ctx = nullptr, *out_swap = nullptr;
    uint32_t out_level = 0;
    uint64_t ha[12] = {};
    ha[0] = (uint64_t)(uintptr_t)host_adapter;
    ha[1] = driver;
    ha[2] = c.gpr[8];  // software module handle
    ha[3] = flags;
    ha[4] = levels ? (uint64_t)(uintptr_t)guest_ptr(c, levels) : 0;
    ha[5] = num_levels;
    ha[6] = sdk;
    if (with_swap) {
      ha[7] = (uint64_t)(uintptr_t)desc_ptr;
      ha[8] = (uint64_t)(uintptr_t)&out_swap;
      ha[9] = (uint64_t)(uintptr_t)&out_dev;
      ha[10] = (uint64_t)(uintptr_t)&out_level;
      ha[11] = (uint64_t)(uintptr_t)&out_ctx;
    } else {
      ha[7] = (uint64_t)(uintptr_t)&out_dev;
      ha[8] = (uint64_t)(uintptr_t)&out_level;
      ha[9] = (uint64_t)(uintptr_t)&out_ctx;
    }
    uint32_t hr = (uint32_t)call_host_free(fn, ha);
    if ((int32_t)hr < 0 || !out_dev) {
      fail(hr ? hr : kEFail, "dxvk_bridge create"); return;
    }
    uint64_t dev = wrap_host(c, kDevice, out_dev);
    uint64_t ctx = out_ctx ? wrap_host(c, kContext, out_ctx, 0, dev) : 0;
    uint64_t swap = out_swap ? wrap_host(c, kSwapChain, out_swap) : 0;
    if (ctx) guest_write(c, ctx + 16, dev);
    if (dev) { set_field32(c, dev, 24, out_level); set_field32(c, dev, 28, flags); }
    if (pp_device) guest_write(c, pp_device, dev);
    if (pp_ctx) guest_write(c, pp_ctx, ctx);
    if (pp_swap) guest_write(c, pp_swap, swap);
    if (p_level) guest_write(c, p_level, out_level);
    if (!g_init) dx11_init(nullptr);
    milestone_note(with_swap ? "swapchain_and_device" : "device_create");
    std::fprintf(stderr,
        "checkpoint dxvk_bridge d3d11_create OK dev=0x%llx ctx=0x%llx "
        "swap=0x%llx level=0x%x\n", (unsigned long long)dev,
        (unsigned long long)ctx, (unsigned long long)swap, out_level);
    c.gpr[RAX] = kSOk;
    return;
  }
  if (sdk != 7) { fail(kEInvalidArg, "sdk!=7"); return; }
  if (adapter && driver != 0) { fail(kEInvalidArg, "adapter+driverType"); return; }
  if (driver == 2 || driver == 3) {  // REFERENCE/SOFTWARE: none here
    fail(kDxgiUnsupported, "reference/software driver"); return;
  }
  if (driver != 0 && driver != 1 && driver != 5) {
    fail(kEInvalidArg, "driverType"); return;
  }
  uint32_t level = 0xb000;  // D3D_FEATURE_LEVEL_11_0 default
  if (levels && num_levels) {
    bool found = false;
    for (uint32_t i = 0; i < num_levels && i < 16; i++) {
      uint32_t lv = 0;
      // Accept up to 11_1: COM prep objects answer the 11_1 surface
      // the same way; rejecting an 11_1-only request list left
      // ppDevice null for the guest to dereference.
      if (guest_read(c, levels + i * 4, lv) && lv <= 0xb100 && lv >= 0x9100) {
        level = lv; found = true; break;
      }
    }
    if (!found) { fail(kDxgiUnsupported, "no supported feature level"); return; }
  }
  uint64_t dev = make_object(c, kDevice);
  uint64_t ctx = make_object(c, kContext);
  if (!dev || !ctx) { fail(kEFail, "alloc"); return; }
  set_field32(c, dev, 24, level);
  set_field32(c, dev, 28, flags);
  guest_write(c, dev + 16, ctx);   // immediate context
  guest_write(c, ctx + 16, dev);   // owning device
  uint64_t sc = 0;
  if (with_swap) {
    sc = make_object(c, kSwapChain);
    if (!sc) { fail(kEFail, "swapchain alloc"); return; }
    guest_write(c, sc + 16, dev);
    if (swap_desc && guest_range(c, swap_desc, 72))
      std::memcpy(c.mem + sc + 48, c.mem + swap_desc, 72);
    if (pp_swap) guest_write(c, pp_swap, sc);
  }
  if (pp_device) guest_write(c, pp_device, dev);
  if (p_level) guest_write(c, p_level, level);
  if (pp_ctx) guest_write(c, pp_ctx, ctx);
  if (!g_init) dx11_init(nullptr);
  uint64_t dev_vt = 0, dev_slot0 = 0;
  guest_read(c, dev, dev_vt);
  if (dev_vt) guest_read(c, dev_vt, dev_slot0);
  std::fprintf(stderr,
      "checkpoint d3d11_create OK dev=0x%llx ctx=0x%llx swap=0x%llx level=0x%x dev_vt=0x%llx slot0=0x%llx\n",
      (unsigned long long)dev, (unsigned long long)ctx,
      (unsigned long long)sc, level, (unsigned long long)dev_vt,
      (unsigned long long)dev_slot0);
  milestone_note(sc ? "swapchain_and_device" : "device_create");
  c.gpr[RAX] = kSOk;
}
void s_d3d11_create_device(GuestCtx& c) { d3d11_create_common(c, false); }
void s_d3d11_create_device_swap(GuestCtx& c) { d3d11_create_common(c, true); }
void s_d3d_create_blob(GuestCtx& c) {  // (size, ppBlob)
  ensure_thunks();
  if (!c.gpr[RDX]) { c.gpr[RAX] = kEInvalidArg; return; }
  uint64_t blob = make_object(c, kBlob);
  uint64_t backing = alloc_guest(c, c.gpr[RCX] ? c.gpr[RCX] : 1);
  if (!blob || !backing) { c.gpr[RAX] = kEFail; return; }
  guest_write(c, blob + 24, backing);
  guest_write(c, blob + 200, c.gpr[RCX]);
  guest_write(c, c.gpr[RDX], blob);
  c.gpr[RAX] = kSOk;
}
uint64_t make_blob(GuestCtx& c, uint64_t src, uint64_t len) {
  uint64_t blob = make_object(c, kBlob);
  uint64_t backing = alloc_guest(c, len ? len : 1);
  if (!blob || !backing) return 0;
  if (src && len && guest_range(c, src, len))
    std::memcpy(guest_ptr(c, backing), guest_ptr(c, src), (size_t)len);
  guest_write(c, blob + 24, backing);
  guest_write(c, blob + 200, len);
  return blob;
}
void s_d3d_compile(GuestCtx& c) {
  // DXBC container input: accept + store verbatim in a blob (real,
  // no compilation claimed). HLSL source: no compiler yet, honest
  // E_NOTIMPL + error blob, entry/target logged.
  ensure_thunks();
  uint64_t pp_code = stack_arg(c, 5), pp_err = stack_arg(c, 6);
  if (pp_code) guest_write(c, pp_code, (uint64_t)0);
  if (pp_err) guest_write(c, pp_err, (uint64_t)0);
  uint32_t magic = 0;
  if (c.gpr[RCX] && c.gpr[RDX] >= 4) guest_read(c, c.gpr[RCX], magic);
  if (magic == 0x43425844u && pp_code) {  // 'DXBC'
    uint64_t blob = make_blob(c, c.gpr[RCX], c.gpr[RDX]);
    if (!blob) { c.gpr[RAX] = kEFail; return; }
    guest_write(c, pp_code, blob);
    std::fprintf(stderr, "checkpoint d3d11 D3DCompile DXBC stored len=%llu\n",
                 (unsigned long long)c.gpr[RDX]);
    milestone_note("compile_dxbc");
    c.gpr[RAX] = kSOk; return;
  }
  char entry[64] = "?", target[64] = "?";
  auto read_str = [&](uint64_t at, char* out) {
    if (!at || !guest_range(c, at, 1)) return;
    for (int i = 0; i < 63; i++) {
      char ch = 0; guest_read(c, at + i, ch); out[i] = ch;
      if (!ch) break;
    }
    out[63] = 0;
  };
  read_str(stack_arg(c, 1), entry);
  read_str(stack_arg(c, 2), target);
  if (pp_err) {
    const char* msg = "HLSL compilation not implemented in recomp runtime";
    uint64_t eb = make_blob(c, 0, std::strlen(msg) + 1);
    if (eb) { uint64_t bp=0; guest_read(c, eb+24, bp);
      if (bp) std::memcpy(guest_ptr(c,bp), msg, std::strlen(msg)+1);
      guest_write(c, pp_err, eb); }
  }
  std::fprintf(stderr, "checkpoint d3d11 D3DCompile E_NOTIMPL entry=%s target=%s len=%llu\n",
               entry, target, (unsigned long long)c.gpr[RDX]);
  milestone_note("compile_fail");
  c.gpr[RAX] = kENotImpl;
}
}  // namespace
// Real accessors (freeze log 2027-01-02: these lived in the anon
// namespace, so log.cpp weak fallbacks won and heartbeat always
// showed shader=0 draw=0 last_com=none during a freeze).
uint64_t dx11_shader_count(){return g_shader.load(std::memory_order_relaxed);}
uint64_t dx11_draw_count(){return g_draw.load(std::memory_order_relaxed);}
const char* dx11_last_com_name(){int l=g_last_ctx_slot.load(std::memory_order_relaxed);return l>=0?com_slot_name(5,l):"none";}
void dx11_set_host_window(void* native_window) {
  void* old = g_host_window.exchange(native_window);
  // Only a true resume (presented, window lost to background,
  // new window) needs invalidate+ResizeBuffers; initial/foreground
  // window changes must take the known-good path untouched
  // (3a2826a regression: shader1996 draw0 clear-only stall).
  if (g_had_window.load() && !native_window) g_bg_seen.store(true);
  if (native_window && old != native_window &&
      (g_bg_seen.load() || (g_had_window.load() && old)))
    g_window_changed.store(true);
  forward_window_to_sdl(native_window);
  std::fprintf(stderr, "checkpoint dxvk_bridge host_window=%p\n",
               native_window);
}
void* dx11_host_window() { return g_host_window.load(); }
bool dxvk_bridge_enabled() { return bridge_enabled(); }
bool dxvk_libs_present(const char* dir) {
  if (!dir || !*dir) return false;
  std::string d(dir);
  while (d.size() > 1 && d.back() == '/') d.pop_back();
  for (const char* name :
       {"libdxvk_d3d11.so", "libdxvk_dxgi.so", "libSDL3.so"}) {
    std::FILE* f = std::fopen((d + "/" + name).c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
  }
  return true;
}
bool dxvk_backend_loadable() { return load_backend() != nullptr; }
DxvkShellSetup dxvk_shell_setup(DxvkShellMode mode,
                                const char* native_lib_dir,
                                const char* files_dir,
                                void* native_window) {
  DxvkShellSetup r;
  r.libs_present = dxvk_libs_present(native_lib_dir);
  r.window_set = native_window != nullptr;
  dx11_set_host_window(native_window);
  if (native_lib_dir && *native_lib_dir)
    setenv("DMC5RT_DXVK_DIR", native_lib_dir, 1);
  if (files_dir && *files_dir) {
    setenv("DXVK_LOG_PATH", files_dir, 1);
    // Persist compiled shaders across runs (log warn: "No path found
    // for shader cache"): present1-3 shader creation is the slow
    // loading phase, cache makes reruns skip recompile.
    setenv("DXVK_SHADER_CACHE_PATH", files_dir, 1);
  }
  setenv("DXVK_WSI_DRIVER", "SDL3", 1);
  auto finish = [&](bool env_on, bool clear, const char* reason) {
    setenv("DMC5RT_DXVK", env_on ? "1" : "0", 1);
    r.run_clear_loop = clear;
    r.reason = reason;
    std::fprintf(stderr,
        "checkpoint dxvk_shell mode=%d enabled=%d libs=%d window=%d "
        "backend=%d clear_loop=%d env_dxvk=%d dir=%s reason=%s\n",
        (int)mode, r.enabled ? 1 : 0, r.libs_present ? 1 : 0,
        r.window_set ? 1 : 0, r.backend_ok ? 1 : 0, clear ? 1 : 0,
        env_on ? 1 : 0, native_lib_dir ? native_lib_dir : "(null)",
        reason);
    return r;
  };
  if (mode == DxvkShellMode::Off)
    return finish(false, true, "disabled_by_mode");
  if (!r.libs_present) {
    // Auto + no libs = shell-only APK (build.yml): env off, the
    // Vulkan clear diagnostic owns the surface, no DXVK claim.
    // Force + no libs = honest fail: env stays on so guest D3D11
    // creation returns E_FAIL instead of fake-COM success.
    if (mode == DxvkShellMode::Force)
      return finish(true, false, "libs_absent_forced");
    return finish(false, true, "libs_absent_shell_only");
  }
  if (!r.window_set)
    // Libs bundled but no surface yet: env on, swapchain creation
    // fails DXGI_ERROR_UNSUPPORTED until a window is set.
    return finish(true, false, "no_host_window");
  reset_failed_backend();
  setenv("DMC5RT_DXVK", "1", 1);  // probe under the real env
  r.backend_ok = dxvk_backend_loadable();
  if (!r.backend_ok)
    return finish(true, false, "backend_load_failed");
  r.enabled = true;
  return finish(true, false, "ready");
}
uint64_t com_bridge_wrap_host(GuestCtx& c, uint32_t kind, void* host_obj) {
  return wrap_host(c, (Kind)kind, host_obj);
}
void* com_bridge_host_ptr(GuestCtx& c, uint64_t guest_obj) {
  return host_ptr_of(c, guest_obj);
}
void com_bridge_set_backend_for_test(const DxvkBackendFns* fns) {
  if (fns) { g_test_backend = *fns; g_test_backend_set = true; }
  else g_test_backend_set = false;
}
void register_dx_shims() {
  register_shim("dxgi.dll", "CreateDXGIFactory", s_create_dxgi_factory1);
  register_shim("dxgi.dll", "CreateDXGIFactory1", s_create_dxgi_factory1);
  register_shim("dxgi.dll", "CreateDXGIFactory2", s_create_dxgi_factory2);
  register_shim("dxgi.dll", "DXGIGetDebugInterface1", s_dxgi_debug_interface);
  register_shim("d3d11.dll", "D3D11CreateDevice", s_d3d11_create_device);
  register_shim("d3d11.dll", "D3D11CreateDeviceAndSwapChain",
                s_d3d11_create_device_swap);
  register_shim("d3dcompiler_47.dll", "D3DCompile", s_d3d_compile);
  register_shim("d3dcompiler_47.dll", "D3DCreateBlob", s_d3d_create_blob);
  register_shim("d3dcompiler_47.dll", "D3DCompile2", s_d3d_compile);
  for (const char* dll : {"d3dcompiler_43.dll","d3dcompiler_46.dll"}) {
    register_shim(dll, "D3DCompile", s_d3d_compile);
    register_shim(dll, "D3DCreateBlob", s_d3d_create_blob);
  }
}
}  // namespace dmc5rt

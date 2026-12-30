# Step 4 COM bridge — method list (dxvk-test branch)

Guest lifted x64 code calls the same guest-vtable thunks as the fake
COM prep; when a wrapper carries a host pointer (`+232`), 
`bridge_dispatch` in `runtime/src/dx11_vulkan.cpp` unwraps it,
translates args (guest COM → host COM, guest ptr → host ptr, HWND →
host window, COM out → new guest wrapper, COM arrays unwrapped) and
calls the real host vtable slot (DXVK-native D3D11/DXGI on Android).
Guest never sees a host vtable. Same host object + interface = same
guest wrapper (identity map).

Activation (opt-in, fake-COM gate work unchanged):
`DMC5RT_DXVK=1`, `DMC5RT_DXVK_DIR=<dir with libdxvk_d3d11.so/
libdxvk_dxgi.so/libSDL3.so>`, `DXVK_WSI_DRIVER=SDL3`, host window
via `dx11_set_host_window()`. Without a host window, swapchain
creation fails honestly (`DXGI_ERROR_UNSUPPORTED`) instead of
passing a fake HWND to DXVK. No backend = honest `E_FAIL`, never
fake success. Backend load preloads `libSDL3.so` (WSI shim,
`RTLD_GLOBAL`, DXVK dlopens it by bare name) then dxgi then d3d11,
each failure logged with dir + dlerror; a failed probe does not
poison a later corrected dir.

APK shell integration (`dxvk_shell_setup()` in
`runtime/src/dx11_vulkan.cpp`, called from `native_main.cpp` on
surface creation; Java passes `nativeLibraryDir` + `filesDir` +
intent extra `dmc5rt_dxvk`): mode `-1` auto (default: DXVK on iff
libs bundled in jniLibs), `0` off, `1` force
(`adb shell am start -n dev.rinto02.dmc5recomp/.MainActivity --ei
dmc5rt_dxvk 1`). Setup sets host window, `DMC5RT_DXVK`,
`DMC5RT_DXVK_DIR`, `DXVK_WSI_DRIVER=SDL3`, `DXVK_LOG_PATH=filesDir`,
dlopen-probes the backend, logs
`[dxvk-shell-v1] mode= enabled= libs= window= backend= clear_loop=
reason=` and shows ready/FAIL on the status line. Auto + no libs =
shell-only APK, env off, Vulkan clear diagnostic owns the surface.
Force/bundled + absent/broken libs or no window = env stays on
(guest D3D11 creation fails honestly), clear loop does not take
the surface. CI ("Build DMC5 Recomp") bundles the DXVK libs into the one shell
APK (artifact `dmc5-recomp-apk`). The game runs in it only as a
Termux-built library (`docs/APP-LIB.md`) — no game frame claim.

Termux/link_entry: `DMC5RT_DXVK=1 DMC5RT_DXVK_DIR=<libs dir>
ENTRY_CALL=1 bash tools/link_entry.sh` — env exported through to
the harness, `DXVK_WSI_DRIVER`/`DXVK_LOG_PATH` defaulted,
`checkpoint dxvk_env enabled=1 dir= libs_present= wsi= log_path=
host_window=none-termux` logged (also `dxvk_env` in
link-summary.json). Termux has no ANativeWindow, so swapchain
creation fails `DXGI_ERROR_UNSUPPORTED` there; swapchain/Present
proof needs the APK shell window.

## Bridged now (device + swapchain first, per plan)

- Entry: `CreateDXGIFactory/1`, `DXGIGetDebugInterface1`,
  `D3D11CreateDevice`, `D3D11CreateDeviceAndSwapChain`
  (swapchain desc copied, OutputWindow patched to host window).
- IUnknown on every bridged kind: QueryInterface (kind from IID,
  incl. child resource/view/shader/state IIDs), AddRef, Release
  (host ref + guest count, wrapper retired at 0).
- IDXGIObject (factory/adapter/output/swapchain/dxgi-device):
  SetPrivateData / SetPrivateDataInterface / GetPrivateData /
  GetParent (kind from riid).
- Factory slots 7–31: EnumAdapters[/1], MakeWindowAssociation,
  GetWindowAssociation, CreateSwapChain, CreateSoftwareAdapter,
  IsCurrent, IsWindowedStereoEnabled, CreateSwapChainForHwnd/
  ForCoreWindow/ForComposition (ForCoreWindow/ForComposition
  translate to host ForHwnd with the shell ANativeWindow: DXVK
  Android has no composition/CoreWindow surface, and the guest
  retry loop on the failing host call was the 2026-12-28 APK
  stall -- device_create + adapter desc, then COM slot 24 loop,
  swapchains=0; bridge calls now log first-per-kind/slot + first
  hr failures live as `bridge_com`), GetSharedResourceAdapterLuid,
  Register/UnregisterStereoStatus[Window], Register/Unregister
  OcclusionStatus[Window], CreateSwapChainForCompositionSurfaceHandle,
  GetCreationFlags, EnumAdapterByLuid, EnumWarpAdapter,
  CheckFeatureSupport.
- Adapter slots 7–18: EnumOutputs, GetDesc/1/2/3 (**WCHAR override**,
  below), CheckInterfaceSupport, content-protection/budget events,
  QueryVideoMemoryInfo, SetVideoMemoryReservation.
- Output slots 7–28: GetDesc/1 (**WCHAR override**),
  GetDisplayModeList[/1], FindClosestMatchingMode[/1], WaitForVBlank,
  ownership, gamma, display surface data[/1], GetFrameStatistics,
  DuplicateOutput[/1], SupportsOverlays, CheckOverlaySupport,
  CheckOverlayColorSpaceSupport, CheckHardwareCompositionSupport.
- SwapChain slots 7–40: GetDevice, Present/Present1 (milestone
  accounting), GetBuffer (backbuffer marked), fullscreen state,
  GetDesc/1, ResizeBuffers/1, ResizeTarget, GetContainingOutput,
  frame statistics, GetHwnd/CoreWindow, rotation/source-size/
  latency/matrix/color-space/HDR metadata.
- DXGI device slots 7–19: GetAdapter, CreateSurface, QueryResource
  Residency, GPU thread priority, Offer/ReclaimResources[/1],
  EnqueueSetEvent, Trim.
- D3D11 Device slots 3–68: CreateBuffer/Texture1D/2D/3D, SRV/UAV/
  RTV/DSV, InputLayout, VS/GS/PS/HS/DS/CS, ClassLinkage, blend/
  depth-stencil/rasterizer/sampler states, Query/Predicate/Counter,
  deferred context, OpenSharedResource[/ByName], CheckFormatSupport,
  CheckMultisampleQualityLevels, CheckCounterInfo, CheckCounter,
  CheckFeatureSupport, GetPrivateData/SetPrivateData[/Interface],
  GetFeatureLevel, GetCreationFlags, GetDeviceRemovedReason,
  GetImmediateContext[/1/2/3], Set/GetExceptionMode, CreateBlendState1,
  CreateRasterizerState1/2, CreateDeviceContextState, CreateFence,
  CreateQuery1, feature-check helpers.
- Child (resource/view/state/linkage): GetDevice, private data,
  resource GetType/GetDesc/SetEvictionPriority/GetEvictionPriority,
  view GetResource/GetDesc, state GetDesc, ClassLinkage
  GetClassInstance/CreateClassInstance.
- Blob GetBufferPointer (copied to guest backing) / GetBufferSize;
  Multithread Enter/Leave/Set/GetMultithreadProtected; Debug
  ReportLiveObjects / SetMuteDebugOutput / GetMuteDebugOutput.
- Context slots 3-147 (full category): ID3D11DeviceContext
  VS/PS/GS/HS/DS/CS/IA/OM/RS/SO setters+getters, Draw*/Dispatch*,
  Map/Unmap, Clear*, Copy*/Update/Resolve, Begin/End/GetData
  (query type/misc stored at CreateQuery desc/out; GetData flush+
  retry on S_FALSE, bounded 32-poll fallback S_OK with type-correct
  data -- never-ready query poll loop, device 2026-12-28),
  predication, command lists, ClearState/Flush/GetType/flags;
  Context1 Copy/Update1, Discard, Set/GetConstantBuffers1,
  SwapDeviceContextState, ClearView/DiscardView1; Context2 tiled
  resources + annotation; Context3 hardware protection; Context4
  Signal/Wait. COM arrays in/out (incl. second array/out for
  OMSet/GetRenderTargetsAndUAV) unwrapped/wrapped with identity.
  Hand overrides: float scalars ClearDepthStencilView (xmm3),
  SetResourceMinLOD (xmm2), GetResourceMinLOD float return (xmm0);
  Map pData (identity direct, flat copy-in/out on Unmap); shader
  getters (ppShader + class-instance array + in/out count);
  SetMarkerInt/BeginEventInt UTF-16 -> host wchar_t.

## WCHAR desc override

dxvk-native structs use host `wchar_t` (4B on Android/Linux); guest
Win64 `WCHAR` is UTF-16 (2B). Adapter `GetDesc/1/2/3` and Output
`GetDesc/1` are intercepted: host writes into a host-sized buffer,
name is translated to UTF-16, fields copied at guest offsets
(adapter desc 304/312/316/312B, output desc 96/148B). Passing the
guest pointer straight through would corrupt memory past the struct.
Idea from ttom795/Spiderman_Android (all-rights-reserved license —
architecture reference only, no code copied; clean-room here).

## Not bridged yet (honest E_NOTIMPL, logged once per slot)

- D3DCompile stays `E_NOTIMPL` (game ships precompiled shaders;
  compile path is a later category).
- Anything without a signature returns `E_NOTIMPL` + log line
  `dxvk_bridge E_NOTIMPL kind= slot= name=` — never fake success.

## Proof

Host: `tests/com_bridge_host_test.cpp` (mock DXVK backend, host
wchar layout) — shell setup Auto/Off/Force x absent/broken libs/no
window/env/clear-loop decision, wrap identity, WCHAR desc + canary,
device+swapchain
create, GetBuffer wrap, Present forward, context draw/dispatch, array in/out, OM second out/array,
shader getter, float overrides, Map/Unmap copy, wide marker,
unknown slot E_NOTIMPL, Release,
XAudio2_9 LoadLibrary. Device proof pending: triangle PASS already
proven on this branch (2026-12-27); game shader/Present/title are
NOT proven by this step.

## Viewport / render-target audit (2026-12-28, staged branch)

Device evidence (APK logs 2026-12-28): `presents>=1 shader>0
clear=31` but `om_rt=0 viewport=0 ia_layout=0 draw=0`, and no
`bridge_com kind=5 slot=33/44` first-call line and no fake-path
`OMSetRenderTargets`/`RSSetViewports` line in any supplied log.
Context calls that did arrive: ClearRenderTargetView, CopyResource,
UpdateSubresource, ExecuteCommandList, FinishCommandList, ClearState.
Verdict: the guest had not reached binding yet (loading stall
upstream); zero counters are not evidence of a binding bug.

- Viewport: bridge slot 44 sig `sp` (num, guest array pointer
  translated to host-backed guest memory; 24B float struct layout
  identical guest/host). Fake path stores + logs. No logic change;
  host test added (was untested).
- Render targets: bridge slot 33 sig `sac` + DSV COM arg, array
  unwrapped to host objects; slot 34 second UAV array. Fake path
  stores + logs. No logic change; host test extended to
  num=0/null unbind-all.
- Added first-binding proof lines `first_om_bind` /
  `first_viewport` with values, so the next device run separates
  "never called" from "called with bad values" in one log.

Device proof lines: `bridge_com kind=5 slot=33
name=OMSetRenderTargets`, `checkpoint d3d11 first_om_bind num>=1
rtv0!=0`, `bridge_com kind=5 slot=44 name=RSSetViewports`,
`checkpoint d3d11 first_viewport num>=1 w>0 h>0`, then
`milestone_summary ... om_rt>0 viewport>0`. Missing slot lines =
guest still has not reached binding (stall upstream, not binding).
Update 2026-12-30: draw/frame/picture are device-proven through this
bridge (presents=5040 shader=3650 draw=44145, custom Turnip; stock
Adreno 825 driver renders black). Title/main menu remain unproven.
See `docs/STATUS.md`.

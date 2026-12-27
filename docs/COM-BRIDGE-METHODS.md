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
libdxvk_dxgi.so>`, host window via `dx11_set_host_window()` (APK
shell). Without a host window, swapchain creation fails honestly
(`DXGI_ERROR_UNSUPPORTED`) instead of passing a fake HWND to DXVK.
No backend = honest `E_FAIL`, never fake success.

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
  ForCoreWindow/ForComposition, GetSharedResourceAdapterLuid,
  Register/UnregisterStereoStatus[Window], Register/Unregister
  OcclusionStatus[Window], CreateSwapChainForCompositionSurfaceHandle,
  GetCreationFlags, EnumAdapterByLuid, EnumWarpAdapter,
  CheckFeatureSupport.
- Adapter slots 7–18: EnumOutputs, GetDesc/1/2/3 (**WCHAR override**,
  below), CheckInterfaceSupport, content-protection/budget events,
  QueryVideoMemoryInfo, SetVideoMemoryReservation.
- Output slots 7–21, 27: GetDesc/1 (**WCHAR override**),
  GetDisplayModeList[/1], FindClosestMatchingMode[/1], WaitForVBlank,
  ownership, gamma, display surface data[/1], GetFrameStatistics,
  DuplicateOutput.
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
  Map/Unmap, Clear*, Copy*/Update/Resolve, Begin/End/GetData,
  predication, command lists, ClearState/Flush/GetType/flags;
  Context1 Copy/Update1, Discard, Set/GetConstantBuffers1,
  SwapDeviceContextState, ClearView/DiscardView1; Context2 tiled
  resources + annotation; Context3 hardware protection; Context4
  Signal/Wait. COM arrays in/out (incl. second array/out for
  OMSet/GetRenderTargetsAndUAV) unwrapped/wrapped with identity.
  Hand overrides: float scalars ClearDepthStencilView (xmm2),
  SetResourceMinLOD (xmm1), GetResourceMinLOD float return (xmm0);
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
wchar layout) — wrap identity, WCHAR desc + canary, device+swapchain
create, GetBuffer wrap, Present forward, context draw/dispatch, array in/out, OM second out/array,
shader getter, float overrides, Map/Unmap copy, wide marker,
unknown slot E_NOTIMPL, Release,
XAudio2_9 LoadLibrary. Device proof pending: triangle PASS already
proven on this branch (2026-12-27); game shader/Present/title are
NOT proven by this step.

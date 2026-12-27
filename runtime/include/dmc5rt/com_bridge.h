#pragma once
#include "dmc5rt/guest.h"
#include <cstdint>
// Step 4 COM bridge: guest COM wrappers (vtable thunks in guest
// memory) forwarding to real host COM objects (DXVK's D3D11/DXGI on
// Android). Guest code never sees a host vtable: it calls the same
// pseudo-address thunks as the fake COM prep, com_dispatch unwraps
// the host pointer stored in the wrapper, translates arguments
// (guest COM -> host COM, guest pointers -> host pointers, HWND ->
// host window, COM out-params -> new guest wrappers) and calls the
// real host vtable slot. See docs/COM-BRIDGE-METHODS.md for the
// method list and which interfaces are bridged vs still fake.
//
// Activation is opt-in so the fake-COM gate work is unchanged:
//   DMC5RT_DXVK=1            enable (dlopen DXVK, honest fail if absent)
//   DMC5RT_DXVK_DIR=<dir>    where libdxvk_d3d11.so/libdxvk_dxgi.so
//                            and libSDL3.so (WSI shim) live
//   DXVK_WSI_DRIVER=SDL3     DXVK WSI backend (the bundled shim)
// Swapchain creation also needs the host window (ANativeWindow* on
// Android) set by the shell via dx11_set_host_window(); without it
// swapchain creation fails honestly instead of passing a fake HWND
// to DXVK. The APK shell does all of this in one call,
// dxvk_shell_setup() below; Termux/link_entry passes the env through.
namespace dmc5rt {
void dx11_set_host_window(void* native_window);
void* dx11_host_window();
bool dxvk_bridge_enabled();
// True when dir holds all three loadable-by-path DXVK libs
// (libdxvk_d3d11.so, libdxvk_dxgi.so, libSDL3.so). Existence only;
// dxvk_shell_setup also dlopen-probes them.
bool dxvk_libs_present(const char* dir);
// dlopen DXVK now (cached) and report whether the backend entry
// points resolved. Honest probe for shell status: a bundled-but-
// broken lib set fails here, not later as a fake-COM success.
bool dxvk_backend_loadable();

// Shell integration (APK native_main, host-tested): one call sets
// the host window, DMC5RT_DXVK / DMC5RT_DXVK_DIR / DXVK_WSI_DRIVER /
// DXVK_LOG_PATH env, and probes the backend.
//   Auto:  DXVK on iff libs are bundled in native_lib_dir; absent
//          libs = shell-only APK, env off, clear loop may run.
//   Off:   env off, clear loop may run (diagnostic).
//   Force: DXVK required; absent/broken libs or no window keep
//          DMC5RT_DXVK=1 so guest D3D11 creation fails honestly
//          (E_FAIL / DXGI_ERROR_UNSUPPORTED), never fake success,
//          and the clear loop must not take the surface.
enum class DxvkShellMode : int { Auto = -1, Off = 0, Force = 1 };
struct DxvkShellSetup {
  bool enabled = false;       // bridge ready: libs+window+backend ok
  bool libs_present = false;
  bool window_set = false;
  bool backend_ok = false;
  bool run_clear_loop = true; // false: surface reserved for DXVK
  const char* reason = "unset";  // static string, log/status safe
};
DxvkShellSetup dxvk_shell_setup(DxvkShellMode mode,
                                const char* native_lib_dir,
                                const char* files_dir,
                                void* native_window);
// Wrap a host COM object (first qword = host vtable) in a guest
// wrapper of the given kind (Kind values in dx11_vulkan.cpp:
// 1 factory, 2 adapter, 3 swapchain, 4 device, 5 context, 6 child,
// 7 dxgi-device, 8 blob, 9 multithread, 10 debug, 11 output).
// Takes ownership of one host reference. Returns guest wrapper VA.
uint64_t com_bridge_wrap_host(GuestCtx& c, uint32_t kind, void* host_obj);
void* com_bridge_host_ptr(GuestCtx& c, uint64_t guest_obj);
// Host-test backend injection: free-function entry points with the
// real D3D11CreateDevice/CreateDXGIFactory signatures (host ABI).
struct DxvkBackendFns {
  void* create_device = nullptr;
  void* create_device_and_swapchain = nullptr;
  void* create_dxgi_factory1 = nullptr;
  void* create_dxgi_factory2 = nullptr;
  void* dxgi_get_debug_interface1 = nullptr;
};
void com_bridge_set_backend_for_test(const DxvkBackendFns* fns);
}  // namespace dmc5rt

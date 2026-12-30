/* The SDL3 functions DXVK's WSI resolves, backed by a plain window handle.
 * Android: SDL_Window* is the ANativeWindow*. Host test: a headless surface. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#ifdef __ANDROID__
#include <android/native_window.h>
#include <vulkan/vulkan_android.h>
#endif
#define API __attribute__((visibility("default")))

static SDL_DisplayMode g_mode = { .displayID = 1, .w = 1280, .h = 720,
    .pixel_density = 1.0f, .refresh_rate = 60.0f,
    .refresh_rate_numerator = 60, .refresh_rate_denominator = 1,
    .format = SDL_PIXELFORMAT_XRGB8888 };

API const char *SDL_GetError(void) { return "dxvk-test shim"; }
API bool SDL_InitSubSystem(SDL_InitFlags f) { (void)f; return true; }
API void SDL_QuitSubSystem(SDL_InitFlags f) { (void)f; }
API void SDL_free(void *p) { (void)p; }
API SDL_DisplayID *SDL_GetDisplays(int *n) {
    static SDL_DisplayID d[2] = { 1, 0 }; if (n) *n = 1; return d; }
API bool SDL_GetDisplayBounds(SDL_DisplayID d, SDL_Rect *r) {
    (void)d; r->x = r->y = 0; r->w = g_mode.w; r->h = g_mode.h; return true; }
API bool SDL_GetDisplayUsableBounds(SDL_DisplayID d, SDL_Rect *r) { return SDL_GetDisplayBounds(d, r); }
API const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID d) { (void)d; return &g_mode; }
API const SDL_DisplayMode *SDL_GetDesktopDisplayMode(SDL_DisplayID d) { (void)d; return &g_mode; }
API SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID d, int *n) {
    static SDL_DisplayMode *m[2] = { &g_mode, 0 }; (void)d; if (n) *n = 1; return m; }
API bool SDL_GetClosestFullscreenDisplayMode(SDL_DisplayID d, int w, int h, float r, bool hd, SDL_DisplayMode *out) {
    (void)d; (void)w; (void)h; (void)r; (void)hd; *out = g_mode; return true; }
API SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *w) { (void)w; return 1; }
API SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *w) { (void)w; return 0; }
/* Guest display is 1280x720 (DXGI mode list, window client and
 * swapchain desc all agree, clamped 2026-12-28); the physical
 * surface is 2620x1215. This shim still defaulted to 1920x1080
 * after the clamp, so DXVK built its presenter for 1920x1080
 * while the guest backbuffer stayed 1280x720 and
 * every vkQueuePresentKHR returned VK_SUBOPTIMAL_KHR and DXVK
 * recreated the swapchain on every Present (123 recreations in
 * the 2026-12-28 presents=120 device log). Track the guest size,
 * report that, and pin the native buffers to it so the surface
 * currentExtent matches the swapchain extent; the compositor
 * scales to the panel. */
static int g_win_w = 1280, g_win_h = 720;
/* Background survival: DXVK's presenter keeps the SDL_Window* it was
 * created with forever, but Android destroys/recreates the surface
 * (recents, lock). So SDL_Window* is a stable token and the real
 * ANativeWindow lives here, swapped by the shell via
 * dmc5_sdl_set_window() on surfaceCreated/Destroyed. Presenter
 * surface recreation then lands on the NEW window. */
static void *g_current_window = 0;
API void dmc5_sdl_set_window(void *w) { g_current_window = w; }
API void *dmc5_sdl_current_window(void) { return g_current_window; }
API bool SDL_GetWindowSizeInPixels(SDL_Window *w, int *cx, int *cy) {
    (void)w;
    if (cx) *cx = g_win_w;
    if (cy) *cy = g_win_h;
    return true;
}
API bool SDL_SetWindowSize(SDL_Window *w, int x, int y) {
    if (x > 0 && y > 0) {
        g_win_w = x; g_win_h = y;
        g_mode.w = x; g_mode.h = y;
#ifdef __ANDROID__
        if (g_current_window) ANativeWindow_setBuffersGeometry((ANativeWindow *)g_current_window, x, y,
                                                WINDOW_FORMAT_RGBA_8888);
#endif
    }
    return true;
}
API bool SDL_SetWindowPosition(SDL_Window *w, int x, int y) { (void)w; (void)x; (void)y; return true; }
API bool SDL_SetWindowFullscreen(SDL_Window *w, bool f) { (void)w; (void)f; return true; }
API bool SDL_SetWindowFullscreenMode(SDL_Window *w, const SDL_DisplayMode *m) { (void)w; (void)m; return true; }
API bool SDL_Vulkan_LoadLibrary(const char *p) { (void)p; return true; }
API char const *const *SDL_Vulkan_GetInstanceExtensions(Uint32 *n) {
    static const char *const e[] = { "VK_KHR_surface",
#ifdef __ANDROID__
        "VK_KHR_android_surface"
#else
        "VK_EXT_headless_surface"
#endif
    };
    *n = 2; return e;
}
API bool SDL_Vulkan_CreateSurface(SDL_Window *w, VkInstance inst,
                                  const VkAllocationCallbacks *a, VkSurfaceKHR *out) {
#ifdef __ANDROID__
    /* w is a stable token, NOT an ANativeWindow (background
     * survival). No current window = background/no surface yet:
     * fail cleanly instead of handing the token to the driver,
     * which hung CreateSwapChain (2026-12-30 presents=0 log). */
    if (!g_current_window) {
        fprintf(stderr, "checkpoint sdl_create_surface no_current_window\n");
        return false;
    }
    /* Resume only: the NEW ANativeWindow may carry panel geometry;
     * re-pin guest buffers before surface recreation so the
     * swapchain extent/compositor pair matches the first boot.
     * Initial surface must take the known-good foreground path:
     * re-pinning geometry here (3a2826a) regressed boot to
     * presents8880 shader1996 draw0 clear-only stall
     * (2026-12-30 run_1_44ew). SDL_SetWindowSize already pinned
     * the initial window. */
    static int surface_creates = 0;
    int32_t grc = 0;
    if (surface_creates > 0)
        grc = ANativeWindow_setBuffersGeometry(
            (ANativeWindow *)g_current_window, g_win_w, g_win_h,
            WINDOW_FORMAT_RGBA_8888);
    surface_creates++;
    VkAndroidSurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
                                         0, 0, (ANativeWindow *)g_current_window };
    PFN_vkCreateAndroidSurfaceKHR f = (PFN_vkCreateAndroidSurfaceKHR)
        vkGetInstanceProcAddr(inst, "vkCreateAndroidSurfaceKHR");
    if (!f) return false;
    VkResult vr = f(inst, &ci, a, out);
    fprintf(stderr,
            "checkpoint sdl_create_surface window=%p geometry=%dx%d "
            "rc=%d vr=%d surface=%p creates=%d\n",
            g_current_window, g_win_w, g_win_h, (int)grc, (int)vr,
            (void *)(uintptr_t)*out, surface_creates);
    return vr == VK_SUCCESS;
#else
    (void)w;
    VkHeadlessSurfaceCreateInfoEXT ci = { VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, 0, 0 };
    PFN_vkCreateHeadlessSurfaceEXT f = (PFN_vkCreateHeadlessSurfaceEXT)
        vkGetInstanceProcAddr(inst, "vkCreateHeadlessSurfaceEXT");
#endif
    return f && f(inst, &ci, a, out) == VK_SUCCESS;
}

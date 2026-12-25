/* Beer OpenGL (BGL): WGL and the GDI pixel-format functions.
 *
 * opengl32.dll's wgl* exports, the WGL extensions handed out by wglGetProcAddress (ARB_pixel_format,
 * ARB_create_context(_profile), EXT_swap_control, *_extensions_string) and gdi32's ChoosePixelFormat /
 * DescribePixelFormat / SetPixelFormat / GetPixelFormat / SwapBuffers. Handles are plain pointers: HGLRC is the
 * BglContext, HDC/HWND come from the loader. */
#include "bgl_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

BglHost g_bgl_host;

void bgl_set_host(const BglHost *host) { g_bgl_host = *host; }

static __thread BglContext *t_current;
static __thread uint64_t t_current_dc;

BglContext *bgl_current(void) { return t_current; }

void bgl_set_error(BglContext *ctx, GLenum error)
{
    if (ctx && !ctx->error) ctx->error = error;
}

static void set_last_error(uint32_t error)
{
    if (g_bgl_host.set_last_error) g_bgl_host.set_last_error(error);
}

/* ---- Pixel formats -------------------------------------------------------------------------------------------- */

typedef struct { int depth, stencil; } BglPixelFormat;
static const BglPixelFormat g_formats[] = { { 24, 8 }, { 24, 0 }, { 0, 0 } };   /* 1-based on the Win32 side */
#define BGL_FORMAT_COUNT ((int)(sizeof(g_formats) / sizeof(g_formats[0])))

enum {
    WGL_NUMBER_PIXEL_FORMATS_ARB = 0x2000, WGL_DRAW_TO_WINDOW_ARB = 0x2001, WGL_DRAW_TO_BITMAP_ARB = 0x2002,
    WGL_ACCELERATION_ARB = 0x2003, WGL_NEED_PALETTE_ARB = 0x2004, WGL_NEED_SYSTEM_PALETTE_ARB = 0x2005,
    WGL_SWAP_LAYER_BUFFERS_ARB = 0x2006, WGL_SWAP_METHOD_ARB = 0x2007, WGL_NUMBER_OVERLAYS_ARB = 0x2008,
    WGL_NUMBER_UNDERLAYS_ARB = 0x2009, WGL_TRANSPARENT_ARB = 0x200A, WGL_SHARE_DEPTH_ARB = 0x200C,
    WGL_SHARE_STENCIL_ARB = 0x200D, WGL_SHARE_ACCUM_ARB = 0x200E, WGL_SUPPORT_GDI_ARB = 0x200F,
    WGL_SUPPORT_OPENGL_ARB = 0x2010, WGL_DOUBLE_BUFFER_ARB = 0x2011, WGL_STEREO_ARB = 0x2012,
    WGL_PIXEL_TYPE_ARB = 0x2013, WGL_COLOR_BITS_ARB = 0x2014, WGL_RED_BITS_ARB = 0x2015, WGL_RED_SHIFT_ARB = 0x2016,
    WGL_GREEN_BITS_ARB = 0x2017, WGL_GREEN_SHIFT_ARB = 0x2018, WGL_BLUE_BITS_ARB = 0x2019,
    WGL_BLUE_SHIFT_ARB = 0x201A, WGL_ALPHA_BITS_ARB = 0x201B, WGL_ALPHA_SHIFT_ARB = 0x201C,
    WGL_ACCUM_BITS_ARB = 0x201D, WGL_ACCUM_RED_BITS_ARB = 0x201E, WGL_ACCUM_ALPHA_BITS_ARB = 0x2021,
    WGL_DEPTH_BITS_ARB = 0x2022, WGL_STENCIL_BITS_ARB = 0x2023, WGL_AUX_BUFFERS_ARB = 0x2024,
    WGL_FULL_ACCELERATION_ARB = 0x2027, WGL_SWAP_EXCHANGE_ARB = 0x2028, WGL_TYPE_RGBA_ARB = 0x202B,
    WGL_SAMPLE_BUFFERS_ARB = 0x2041, WGL_SAMPLES_ARB = 0x2042, WGL_FRAMEBUFFER_SRGB_CAPABLE_ARB = 0x20A9,
};

/* Value of a WGL_ARB_pixel_format attribute for format `index` (1-based); 0 for an unknown attribute. */
static int format_attribute(int index, int attribute, int *value)
{
    const BglPixelFormat *f = &g_formats[index - 1];
    switch (attribute) {
    case WGL_NUMBER_PIXEL_FORMATS_ARB: *value = BGL_FORMAT_COUNT; return 1;
    case WGL_DRAW_TO_WINDOW_ARB: case WGL_SUPPORT_OPENGL_ARB: case WGL_DOUBLE_BUFFER_ARB: *value = 1; return 1;
    case WGL_ACCELERATION_ARB: *value = WGL_FULL_ACCELERATION_ARB; return 1;
    case WGL_SWAP_METHOD_ARB: *value = WGL_SWAP_EXCHANGE_ARB; return 1;
    case WGL_PIXEL_TYPE_ARB: *value = WGL_TYPE_RGBA_ARB; return 1;
    case WGL_COLOR_BITS_ARB: *value = 32; return 1;
    case WGL_RED_BITS_ARB: case WGL_GREEN_BITS_ARB: case WGL_BLUE_BITS_ARB: case WGL_ALPHA_BITS_ARB: *value = 8; return 1;
    case WGL_RED_SHIFT_ARB: *value = 16; return 1;
    case WGL_GREEN_SHIFT_ARB: *value = 8; return 1;
    case WGL_BLUE_SHIFT_ARB: *value = 0; return 1;
    case WGL_ALPHA_SHIFT_ARB: *value = 24; return 1;
    case WGL_DEPTH_BITS_ARB: *value = f->depth; return 1;
    case WGL_STENCIL_BITS_ARB: *value = f->stencil; return 1;
    case WGL_DRAW_TO_BITMAP_ARB: case WGL_NEED_PALETTE_ARB: case WGL_NEED_SYSTEM_PALETTE_ARB:
    case WGL_SWAP_LAYER_BUFFERS_ARB: case WGL_NUMBER_OVERLAYS_ARB: case WGL_NUMBER_UNDERLAYS_ARB:
    case WGL_TRANSPARENT_ARB: case WGL_SHARE_DEPTH_ARB: case WGL_SHARE_STENCIL_ARB: case WGL_SHARE_ACCUM_ARB:
    case WGL_SUPPORT_GDI_ARB: case WGL_STEREO_ARB: case WGL_ACCUM_BITS_ARB: case WGL_AUX_BUFFERS_ARB:
    case WGL_SAMPLE_BUFFERS_ARB: case WGL_SAMPLES_ARB: case WGL_FRAMEBUFFER_SRGB_CAPABLE_ARB:
        *value = 0; return 1;
    default:
        if (attribute >= WGL_ACCUM_RED_BITS_ARB && attribute <= WGL_ACCUM_ALPHA_BITS_ARB) { *value = 0; return 1; }
        *value = 0;
        return 0;
    }
}

/* PIXELFORMATDESCRIPTOR (40 bytes). */
static void describe(int index, uint8_t *pfd)
{
    const BglPixelFormat *f = &g_formats[index - 1];
    memset(pfd, 0, 40);
    const uint16_t size = 40, version = 1;
    const uint32_t flags = 0x4 /* DRAW_TO_WINDOW */ | 0x20 /* SUPPORT_OPENGL */ | 0x1 /* DOUBLEBUFFER */ |
                           0x8000 /* SUPPORT_COMPOSITION */;
    memcpy(pfd + 0, &size, 2);
    memcpy(pfd + 2, &version, 2);
    memcpy(pfd + 4, &flags, 4);
    pfd[8] = 0;                       /* PFD_TYPE_RGBA */
    pfd[9] = 32;                      /* cColorBits */
    pfd[10] = 8; pfd[11] = 16;        /* red bits / shift */
    pfd[12] = 8; pfd[13] = 8;         /* green */
    pfd[14] = 8; pfd[15] = 0;         /* blue */
    pfd[16] = 8; pfd[17] = 24;        /* alpha */
    pfd[23] = (uint8_t)f->depth;
    pfd[24] = (uint8_t)f->stencil;
    pfd[26] = 0;                      /* PFD_MAIN_PLANE */
}

/* ---- Window surfaces ------------------------------------------------------------------------------------------ */

static pthread_mutex_t g_surface_lock = PTHREAD_MUTEX_INITIALIZER;
static BglSurface *g_surfaces;

static BglSurface *surface_for_window(uint64_t hwnd, int create)
{
    if (!hwnd) return NULL;
    pthread_mutex_lock(&g_surface_lock);
    BglSurface *s = g_surfaces;
    while (s && s->hwnd != hwnd) s = s->next;
    if (!s && create && (s = calloc(1, sizeof(*s)))) {
        s->hwnd = hwnd;
        s->next = g_surfaces;
        g_surfaces = s;
    }
    pthread_mutex_unlock(&g_surface_lock);
    return s;
}

static uint64_t window_from_dc(uint64_t hdc)
{
    return g_bgl_host.window_from_dc ? g_bgl_host.window_from_dc(hdc) : 0;
}

/* Brings the surface's images to the window's current client size. */
static int surface_sync_size(BglSurface *surface)
{
    int width = 0, height = 0;
    if (!g_bgl_host.client_size || !g_bgl_host.client_size(surface->hwnd, &width, &height)) width = height = 0;
    if (width <= 0) width = surface->width ? (int)surface->width : 1;
    if (height <= 0) height = surface->height ? (int)surface->height : 1;
    return bgl_surface_resize(surface, (uint32_t)width, (uint32_t)height);
}

/* ---- gdi32 / opengl32 pixel-format entry points ------------------------------------------------------------ */

static int BGL_MS bgl_ChoosePixelFormat(uint64_t hdc, const uint8_t *pfd)
{
    (void)hdc;
    if (!pfd) { set_last_error(87); return 0; }
    if (pfd[23] == 0) return 3;                     /* no depth requested */
    return pfd[24] == 0 ? 2 : 1;
}

static int BGL_MS bgl_DescribePixelFormat(uint64_t hdc, int index, uint32_t size, uint8_t *pfd)
{
    (void)hdc;
    if (pfd && index >= 1 && index <= BGL_FORMAT_COUNT && size >= 40) describe(index, pfd);
    else if (pfd && (index < 1 || index > BGL_FORMAT_COUNT)) { set_last_error(2000); return 0; }
    return BGL_FORMAT_COUNT;
}

static int BGL_MS bgl_SetPixelFormat(uint64_t hdc, int index, const void *pfd)
{
    (void)pfd;
    if (index < 1 || index > BGL_FORMAT_COUNT) { set_last_error(2000); return 0; }   /* ERROR_INVALID_PIXEL_FORMAT */
    BglSurface *surface = surface_for_window(window_from_dc(hdc), 1);
    if (!surface) { set_last_error(6); return 0; }
    if (surface->pixel_format && surface->pixel_format != index) { set_last_error(2000); return 0; }
    surface->pixel_format = index;
    return 1;
}

static int BGL_MS bgl_GetPixelFormat(uint64_t hdc)
{
    BglSurface *surface = surface_for_window(window_from_dc(hdc), 0);
    return surface ? surface->pixel_format : 0;
}

static int BGL_MS bgl_wglChoosePixelFormatARB(uint64_t hdc, const int *iattribs, const float *fattribs,
                                              uint32_t max_formats, int *formats, uint32_t *count)
{
    (void)hdc; (void)fattribs;
    if (!formats || !count) { set_last_error(87); return 0; }
    uint32_t n = 0;
    for (int index = 1; index <= BGL_FORMAT_COUNT; ++index) {
        int match = 1;
        for (const int *a = iattribs; match && a && a[0]; a += 2) {
            int value = 0;
            if (!format_attribute(index, a[0], &value)) continue;
            const int minimum = a[0] == WGL_COLOR_BITS_ARB || (a[0] >= WGL_RED_BITS_ARB && a[0] <= WGL_ALPHA_SHIFT_ARB &&
                                                              (a[0] - WGL_RED_BITS_ARB) % 2 == 0) ||
                                a[0] == WGL_DEPTH_BITS_ARB || a[0] == WGL_STENCIL_BITS_ARB ||
                                a[0] == WGL_SAMPLES_ARB || a[0] == WGL_AUX_BUFFERS_ARB ||
                                (a[0] >= WGL_ACCUM_BITS_ARB && a[0] <= WGL_ACCUM_ALPHA_BITS_ARB);
            if (minimum ? value < a[1] : value != a[1]) match = 0;
        }
        if (match && n < max_formats) formats[n++] = index;
    }
    *count = n;
    return 1;
}

static int BGL_MS bgl_wglGetPixelFormatAttribivARB(uint64_t hdc, int index, int layer, uint32_t n,
                                                   const int *attributes, int *values)
{
    (void)hdc; (void)layer;
    if (!attributes || !values) { set_last_error(87); return 0; }
    for (uint32_t i = 0; i < n; ++i) {
        if (attributes[i] == WGL_NUMBER_PIXEL_FORMATS_ARB) { values[i] = BGL_FORMAT_COUNT; continue; }
        if (index < 1 || index > BGL_FORMAT_COUNT) { set_last_error(2000); return 0; }
        if (!format_attribute(index, attributes[i], &values[i])) { set_last_error(0xC0072008); return 0; }
    }
    return 1;
}

static int BGL_MS bgl_wglGetPixelFormatAttribfvARB(uint64_t hdc, int index, int layer, uint32_t n,
                                                   const int *attributes, float *values)
{
    if (!attributes || !values) { set_last_error(87); return 0; }
    for (uint32_t i = 0; i < n; ++i) {
        int value = 0;
        if (!bgl_wglGetPixelFormatAttribivARB(hdc, index, layer, 1, &attributes[i], &value)) return 0;
        values[i] = (float)value;
    }
    return 1;
}

/* ---- Contexts ------------------------------------------------------------------------------------------------- */

enum {
    WGL_CONTEXT_MAJOR_VERSION_ARB = 0x2091, WGL_CONTEXT_MINOR_VERSION_ARB = 0x2092, WGL_CONTEXT_LAYER_PLANE_ARB = 0x2093,
    WGL_CONTEXT_FLAGS_ARB = 0x2094, WGL_CONTEXT_PROFILE_MASK_ARB = 0x9126,
    ERROR_INVALID_VERSION_ARB = 0xC0072095, ERROR_INVALID_PROFILE_ARB = 0xC0072096,
};

static BglContext *context_create(uint64_t hdc, BglContext *share, int major, int minor, int profile, int flags)
{
    if (!bgl_vk_init()) { set_last_error(1450); return NULL; }   /* ERROR_NO_SYSTEM_RESOURCES */
    BglSurface *surface = surface_for_window(window_from_dc(hdc), 0);
    if (!surface || !surface->pixel_format) { set_last_error(2000); return NULL; }
    BglContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) { set_last_error(8); return NULL; }
    ctx->major = major;
    ctx->minor = minor;
    ctx->profile = profile;
    ctx->flags = flags;
    ctx->objects = share ? share->objects : bgl_share_create();
    if (!ctx->objects) { free(ctx); set_last_error(8); return NULL; }
    bgl_state_defaults(ctx);
    ctx->swap_interval = 1;
    fprintf(stderr, "[GL] context %p created: requested %d.%d %s%s%s\n", (void *)ctx, major, minor,
            profile == 1 ? "core" : "compatibility", flags & 2 ? " forward-compatible" : "", flags & 1 ? " debug" : "");
    return ctx;
}

static uint64_t BGL_MS bgl_wglCreateContext(uint64_t hdc)
{
    return (uint64_t)(uintptr_t)context_create(hdc, NULL, 1, 0, 2, 0);
}

static uint64_t BGL_MS bgl_wglCreateLayerContext(uint64_t hdc, int layer)
{
    if (layer != 0) { set_last_error(87); return 0; }
    return bgl_wglCreateContext(hdc);
}

static uint64_t BGL_MS bgl_wglCreateContextAttribsARB(uint64_t hdc, uint64_t share, const int *attribs)
{
    int major = 1, minor = 0, profile = 1, flags = 0, profile_given = 0;
    for (const int *a = attribs; a && a[0]; a += 2) {
        switch (a[0]) {
        case WGL_CONTEXT_MAJOR_VERSION_ARB: major = a[1]; break;
        case WGL_CONTEXT_MINOR_VERSION_ARB: minor = a[1]; break;
        case WGL_CONTEXT_FLAGS_ARB: flags = a[1]; break;
        case WGL_CONTEXT_PROFILE_MASK_ARB: profile = a[1]; profile_given = 1; break;
        case WGL_CONTEXT_LAYER_PLANE_ARB: if (a[1]) { set_last_error(87); return 0; } break;
        default: break;   /* robustness, release behaviour, no-error: accepted */
        }
    }
    const int version = major * 10 + minor;
    if (major < 1 || version > 46 || (major == 1 && minor > 5) || (major == 2 && minor > 1) || (major == 3 && minor > 3)) {
        set_last_error(ERROR_INVALID_VERSION_ARB);
        return 0;
    }
    if (profile_given && profile != 1 && profile != 2) { set_last_error(ERROR_INVALID_PROFILE_ARB); return 0; }
    if (version < 32) profile = 2;   /* profiles exist from 3.2; older requests are compatibility contexts */
    return (uint64_t)(uintptr_t)context_create(hdc, (BglContext *)(uintptr_t)share, major, minor, profile, flags);
}

static int make_current(uint64_t hdc, BglContext *ctx)
{
    BglContext *old = t_current;
    BglSurface *surface = NULL;
    /* Refuse before releasing the old context: a failed call leaves it current (it was marked free first, and
     * another thread could then take a context this thread still recorded into). */
    if (ctx) {
        if (ctx->current && !pthread_equal(ctx->thread, pthread_self())) { set_last_error(170); return 0; }   /* ERROR_BUSY */
        surface = surface_for_window(window_from_dc(hdc), 0);
        if (!surface || !surface->pixel_format) { set_last_error(2000); return 0; }
    }
    if (old && old != ctx) {
        bgl_flush(old, 0);
        old->current = 0;
    }
    if (!ctx) {
        t_current = NULL;
        t_current_dc = 0;
        return 1;
    }
    /* Before the size check: a resize destroys the window's images at once, and this context's open list may still
     * draw to them (GLFW makes the same context current again after a resize). */
    bgl_flush(ctx, 0);
    if (!surface_sync_size(surface)) {
        if (old != ctx) { t_current = NULL; t_current_dc = 0; }
        set_last_error(8);
        return 0;
    }
    ctx->draw = ctx->read = surface;
    ctx->hdc = hdc;
    ctx->thread = pthread_self();
    ctx->current = 1;
    if (!ctx->viewport_initialized) {
        ctx->viewport[2] = ctx->scissor[2] = (GLint)surface->width;
        ctx->viewport[3] = ctx->scissor[3] = (GLint)surface->height;
        ctx->viewport_initialized = 1;
    }
    t_current = ctx;
    t_current_dc = hdc;
    return 1;
}

static int BGL_MS bgl_wglMakeCurrent(uint64_t hdc, uint64_t hglrc)
{
    return make_current(hdc, (BglContext *)(uintptr_t)hglrc);
}

static int BGL_MS bgl_wglMakeContextCurrentARB(uint64_t draw, uint64_t read, uint64_t hglrc)
{
    (void)read;
    return make_current(draw, (BglContext *)(uintptr_t)hglrc);
}

static int BGL_MS bgl_wglDeleteContext(uint64_t hglrc)
{
    BglContext *ctx = (BglContext *)(uintptr_t)hglrc;
    if (!ctx) { set_last_error(6); return 0; }
    if (ctx == t_current) make_current(0, NULL);
    else if (ctx->current) { set_last_error(170); return 0; }
    bgl_context_release_vk(ctx);   /* objects of the share group stay with the other contexts */
    free(ctx->vaos.items);
    free(ctx->framebuffers.items);
    free(ctx);
    return 1;
}

static uint64_t BGL_MS bgl_wglGetCurrentContext(void) { return (uint64_t)(uintptr_t)t_current; }
static uint64_t BGL_MS bgl_wglGetCurrentDC(void) { return t_current ? t_current_dc : 0; }
static uint64_t BGL_MS bgl_wglGetCurrentReadDCARB(void) { return bgl_wglGetCurrentDC(); }

static int BGL_MS bgl_wglShareLists(uint64_t a, uint64_t b)
{
    BglContext *source = (BglContext *)(uintptr_t)a, *target = (BglContext *)(uintptr_t)b;
    if (!source || !target) { set_last_error(6); return 0; }
    target->objects = source->objects;   /* the target must not have created objects yet */
    return 1;
}

static int BGL_MS bgl_wglCopyContext(uint64_t a, uint64_t b, uint32_t mask)
{
    (void)a; (void)b; (void)mask;
    return 0;
}

/* ---- Swapping ------------------------------------------------------------------------------------------------- */

static int BGL_MS bgl_SwapBuffers(uint64_t hdc)
{
    BglContext *ctx = t_current;
    BglSurface *surface = surface_for_window(window_from_dc(hdc), 0);
    if (!surface || !surface->pixel_format) { set_last_error(2000); return 0; }
    if (!ctx) return 1;   /* nothing rendered through this thread */
    bgl_debug_frame(ctx);
    const int ok = bgl_present(ctx, surface);
    /* The back buffer's contents are undefined after a swap: a resize can take effect now. */
    if (ok && ctx->draw == surface) surface_sync_size(surface);
    return 1;
}

static int BGL_MS bgl_wglSwapLayerBuffers(uint64_t hdc, uint32_t planes)
{
    (void)planes;
    return bgl_SwapBuffers(hdc);
}

static int BGL_MS bgl_wglSwapIntervalEXT(int interval)
{
    if (!t_current) { set_last_error(2000); return 0; }
    t_current->swap_interval = interval;
    return 1;
}

static int BGL_MS bgl_wglGetSwapIntervalEXT(void) { return t_current ? t_current->swap_interval : 1; }

/* ---- Extensions and procedure addresses ----------------------------------------------------------------------- */

static const char g_wgl_extensions[] =
    "WGL_ARB_extensions_string WGL_EXT_extensions_string WGL_ARB_pixel_format WGL_ARB_create_context "
    "WGL_ARB_create_context_profile WGL_ARB_make_current_read WGL_EXT_swap_control";

static const char *BGL_MS bgl_wglGetExtensionsStringARB(uint64_t hdc) { (void)hdc; return g_wgl_extensions; }
static const char *BGL_MS bgl_wglGetExtensionsStringEXT(void) { return g_wgl_extensions; }

static uint64_t BGL_MS bgl_wglGetProcAddress(const char *name)
{
    if (!name || !bgl_lookup(name) || !g_bgl_host.proc_address) return 0;
    return g_bgl_host.proc_address(name);
}

/* Layer planes, palettes and GDI font lists: not supported (as on most ICDs). */
static int BGL_MS bgl_wgl_false(void) { return 0; }

static const struct { const char *name; void *fn; } g_wgl_entries[] = {
    { "ChoosePixelFormat", (void *)bgl_ChoosePixelFormat },
    { "DescribePixelFormat", (void *)bgl_DescribePixelFormat },
    { "GetPixelFormat", (void *)bgl_GetPixelFormat },
    { "SetPixelFormat", (void *)bgl_SetPixelFormat },
    { "SwapBuffers", (void *)bgl_SwapBuffers },
    { "wglChoosePixelFormat", (void *)bgl_ChoosePixelFormat },
    { "wglChoosePixelFormatARB", (void *)bgl_wglChoosePixelFormatARB },
    { "wglCopyContext", (void *)bgl_wglCopyContext },
    { "wglCreateContext", (void *)bgl_wglCreateContext },
    { "wglCreateContextAttribsARB", (void *)bgl_wglCreateContextAttribsARB },
    { "wglCreateLayerContext", (void *)bgl_wglCreateLayerContext },
    { "wglDeleteContext", (void *)bgl_wglDeleteContext },
    { "wglDescribeLayerPlane", (void *)bgl_wgl_false },
    { "wglDescribePixelFormat", (void *)bgl_DescribePixelFormat },
    { "wglGetCurrentContext", (void *)bgl_wglGetCurrentContext },
    { "wglGetCurrentDC", (void *)bgl_wglGetCurrentDC },
    { "wglGetCurrentReadDCARB", (void *)bgl_wglGetCurrentReadDCARB },
    { "wglGetExtensionsStringARB", (void *)bgl_wglGetExtensionsStringARB },
    { "wglGetExtensionsStringEXT", (void *)bgl_wglGetExtensionsStringEXT },
    { "wglGetLayerPaletteEntries", (void *)bgl_wgl_false },
    { "wglGetPixelFormat", (void *)bgl_GetPixelFormat },
    { "wglGetPixelFormatAttribfvARB", (void *)bgl_wglGetPixelFormatAttribfvARB },
    { "wglGetPixelFormatAttribivARB", (void *)bgl_wglGetPixelFormatAttribivARB },
    { "wglGetProcAddress", (void *)bgl_wglGetProcAddress },
    { "wglGetSwapIntervalEXT", (void *)bgl_wglGetSwapIntervalEXT },
    { "wglMakeContextCurrentARB", (void *)bgl_wglMakeContextCurrentARB },
    { "wglMakeCurrent", (void *)bgl_wglMakeCurrent },
    { "wglRealizeLayerPalette", (void *)bgl_wgl_false },
    { "wglSetLayerPaletteEntries", (void *)bgl_wgl_false },
    { "wglSetPixelFormat", (void *)bgl_SetPixelFormat },
    { "wglShareLists", (void *)bgl_wglShareLists },
    { "wglSwapIntervalEXT", (void *)bgl_wglSwapIntervalEXT },
    { "wglSwapLayerBuffers", (void *)bgl_wglSwapLayerBuffers },
    { "wglUseFontBitmapsA", (void *)bgl_wgl_false },
    { "wglUseFontBitmapsW", (void *)bgl_wgl_false },
    { "wglUseFontOutlinesA", (void *)bgl_wgl_false },
    { "wglUseFontOutlinesW", (void *)bgl_wgl_false },
};

/* The opengl32.dll exports: the wgl* functions (not the ARB/EXT ones, which only wglGetProcAddress hands out) and
 * the OpenGL 1.0-1.1 functions. Iterate with index 0, 1, ... until NULL. */
const char *bgl_opengl32_export(unsigned index)
{
    const unsigned wgl_count = sizeof(g_wgl_entries) / sizeof(g_wgl_entries[0]);
    for (unsigned i = 0; i < wgl_count; ++i) {
        const char *name = g_wgl_entries[i].name;
        if (strncmp(name, "wgl", 3) || strstr(name, "ARB") || strstr(name, "EXT")) continue;
        if (index-- == 0) return name;
    }
    for (unsigned i = 0; i < g_bgl_entry_count; ++i)
        if (g_bgl_entries[i].opengl32_export && index-- == 0) return g_bgl_entries[i].name;
    return NULL;
}

void *bgl_lookup(const char *name)
{
    if (!name || (name[0] != 'g' && name[0] != 'w' && name[0] != 'C' && name[0] != 'D' && name[0] != 'G' &&
                  name[0] != 'S'))
        return NULL;
    unsigned low = 0, high = g_bgl_entry_count;
    while (low < high) {
        const unsigned mid = (low + high) / 2;
        const int order = strcmp(g_bgl_entries[mid].name, name);
        if (!order) return g_bgl_entries[mid].fn;
        if (order < 0) low = mid + 1;
        else high = mid;
    }
    for (unsigned i = 0; i < sizeof(g_wgl_entries) / sizeof(g_wgl_entries[0]); ++i)
        if (!strcmp(g_wgl_entries[i].name, name)) return g_wgl_entries[i].fn;
    return NULL;
}

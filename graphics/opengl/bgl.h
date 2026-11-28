/* Beer OpenGL (BGL): OpenGL / WGL on Vulkan. The interface loader.c uses (no floating point here: loader.c is built
 * without SSE). Design: docs/opengl-design.md. */
#pragma once
#include <stdint.h>

/* Services of the loader's window system, installed once at startup. */
typedef struct {
    uint64_t (*window_from_dc)(uint64_t hdc);              /* HWND drawn through `hdc`, 0 if none */
    int (*client_size)(uint64_t hwnd, int *width, int *height);
    void (*note_render_window)(uint64_t hwnd);              /* `hwnd` presents GL frames: it keeps the native surface */
    uint64_t (*proc_address)(const char *name);             /* guest-callable thunk for a Beer export, 0 if none */
    void (*set_last_error)(uint32_t error);                 /* the calling thread's GetLastError value */
} BglHost;

void bgl_set_host(const BglHost *host);

/* The implementation of a GL, WGL or GDI pixel-format function for find_impl; NULL when `name` is not one. */
void *bgl_lookup(const char *name);

/* opengl32.dll's export names (wgl* and the OpenGL 1.0-1.1 functions): index 0, 1, ... until NULL. */
const char *bgl_opengl32_export(unsigned index);

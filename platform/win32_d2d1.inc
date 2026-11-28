/* Direct2D (d2d1.dll): the part JavaFX's DirectWrite glyph rasterizer uses (DWGlyph.getD2DMask: every grayscale glyph,
 * which includes all WebView/WebKit text). Genuine d2d1.dll cannot run on Beer's D3D11: its device setup requires a
 * private, undocumented d3d11.dll interface (26c5dc23-e49c-4b0a-8f79-e7b1ac804d32).
 *
 *   D2D1CreateFactory -> ID2D1Factory::CreateWicBitmapRenderTarget(Beer WIC bitmap, 32bpp BGR/BGRA/PBGRA)
 *   ID2D1RenderTarget: BeginDraw, Clear, SetTransform/GetTransform, Set/GetTextAntialiasMode, CreateSolidColorBrush,
 *                      DrawGlyphRun, EndDraw, Flush, GetSize/GetPixelSize/GetPixelFormat/GetDpi/SetDpi
 *   ID2D1SolidColorBrush: color and opacity
 *
 * DrawGlyphRun rasterizes with the program's own DirectWrite (DWriteCreateFactory of the loaded dwrite.dll):
 * IDWriteFactory::CreateGlyphRunAnalysis with the target's transform, ClearType 3x1 coverage averaged to one value
 * per pixel (aliased coverage when no ClearType texture exists), blended over the bitmap with the brush color.
 * Everything else (geometries, bitmaps, layers, HWND/DXGI/DC targets) returns E_NOTIMPL / does nothing.
 * Included after platform/win32_wic.inc (WicObject). */

#pragma GCC push_options
#pragma GCC target("sse2")

#define D2D_E_NOTIMPL      UINT64_C(0x80004001)
#define D2D_E_NOINTERFACE  UINT64_C(0x80004002)
#define D2D_E_POINTER      UINT64_C(0x80004003)
#define D2D_E_INVALIDARG   UINT64_C(0x80070057)
#define D2D_E_OUTOFMEMORY  UINT64_C(0x8007000e)
#define D2D_E_WRONG_STATE  UINT64_C(0x88990001)   /* D2DERR_WRONG_STATE */
#define D2D_E_UNSUPPORTED_PIXEL_FORMAT UINT64_C(0x88982f80)

typedef struct { float r, g, b, a; } D2dColor;
typedef struct { float m11, m12, m21, m22, dx, dy; } D2dMatrix;

typedef struct D2dObject {
    void **vtbl;
    _Atomic(u32) refs;
    int kind;                      /* 0 factory, 1 render target, 2 solid brush */
    struct D2dObject *factory;     /* render target / brush: retained factory */
    WicObject *bitmap;             /* render target: retained WIC bitmap */
    D2dMatrix transform;
    u32 text_aa, aa;               /* D2D1_TEXT_ANTIALIAS_MODE, D2D1_ANTIALIAS_MODE */
    float dpi_x, dpi_y;
    int drawing;
    D2dColor color;                /* brush */
    float opacity;
} D2dObject;

static void *g_d2d_factory_vtbl[17], *g_d2d_target_vtbl[57], *g_d2d_brush_vtbl[10];

static int d2d_iid(const u8 *g, u32 d1, u16 d2, u16 d3, u8 a, u8 b, u8 c, u8 d, u8 e, u8 f, u8 h, u8 i)
{
    return beer_wmi_guid_is(g, d1, d2, d3, a, b, c, d, e, f, h, i);
}
static int d2d_iid_unknown(const u8 *g) { return d2d_iid(g, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46); }
/* ID2D1Resource / RenderTarget / Brush / SolidColorBrush share 2cd906xx-12e2-11dc-9fed-001143a055f9. */
static int d2d_iid_2cd906(const u8 *g, u8 last)
{
    return d2d_iid(g, 0x2cd90600u | last, 0x12e2, 0x11dc, 0x9f, 0xed, 0x00, 0x11, 0x43, 0xa0, 0x55, 0xf9);
}

static u64 __attribute__((ms_abi)) d2d_QI(D2dObject *o, const u8 *iid, void **out)
{
    if (!out) return D2D_E_POINTER;
    *out = NULL;
    int ok = iid && d2d_iid_unknown(iid);
    if (iid && o->kind == 0)
        ok |= d2d_iid(iid, 0x06152247u, 0x6f50, 0x465a, 0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07);   /* ID2D1Factory */
    if (iid && o->kind == 1) ok |= d2d_iid_2cd906(iid, 0x91) || d2d_iid_2cd906(iid, 0x94);   /* Resource, RenderTarget */
    if (iid && o->kind == 2)
        ok |= d2d_iid_2cd906(iid, 0x91) || d2d_iid_2cd906(iid, 0xa8) || d2d_iid_2cd906(iid, 0xa9);   /* ...Brush */
    if (!ok) return D2D_E_NOINTERFACE;
    o->refs++;
    *out = o;
    return 0;
}
static u64 __attribute__((ms_abi)) d2d_AddRef(D2dObject *o) { return ++o->refs; }
static u64 __attribute__((ms_abi)) d2d_Release(D2dObject *o)
{
    const u32 left = --o->refs;
    if (!left) {
        if (o->bitmap) ((u64 (__attribute__((ms_abi)) *)(void *))o->bitmap->vtbl[2])(o->bitmap);
        if (o->factory) d2d_Release(o->factory);
        free(o);
    }
    return left;
}
static u64 __attribute__((ms_abi)) d2d_NotImpl(void) { return D2D_E_NOTIMPL; }
static void __attribute__((ms_abi)) d2d_GetFactory(D2dObject *o, void **factory)
{
    if (!factory) return;
    D2dObject *f = o->kind == 0 ? o : o->factory;
    d2d_AddRef(f);
    *factory = f;
}

static D2dObject *d2d_new(int kind, void **vtbl)
{
    D2dObject *o = calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->vtbl = vtbl;
    o->refs = 1;
    o->kind = kind;
    o->transform = (D2dMatrix){ 1, 0, 0, 1, 0, 0 };
    o->dpi_x = o->dpi_y = 96.0f;
    o->opacity = 1.0f;
    return o;
}

/* ---- factory ---- */
static void __attribute__((ms_abi)) d2d_factory_GetDesktopDpi(D2dObject *o, float *x, float *y)
{
    (void)o;
    if (x) *x = 96.0f;
    if (y) *y = 96.0f;
}
static u64 __attribute__((ms_abi)) d2d_factory_ReloadSystemMetrics(D2dObject *o) { (void)o; return 0; }

/* D2D1_RENDER_TARGET_PROPERTIES { type; { format; alphaMode }; dpiX; dpiY; usage; minLevel } */
typedef struct { u32 type, format, alpha_mode; float dpi_x, dpi_y; u32 usage, min_level; } D2dTargetProps;

static u64 __attribute__((ms_abi))
d2d_factory_CreateWicBitmapRenderTarget(D2dObject *o, WicObject *bitmap, const D2dTargetProps *props, void **out)
{
    if (!out) return D2D_E_POINTER;
    *out = NULL;
    if (!bitmap || !props) return D2D_E_INVALIDARG;
    /* Only Beer's own writable WIC bitmaps: their pixels are reachable and 32bpp BGR(A). */
    if (bitmap->vtbl != g_wic_bitmap_vtbl || bitmap->kind != WIC_BITMAP || !bitmap->image) return D2D_E_INVALIDARG;
    const int native = wic_native_format(bitmap->format);
    if (native != 0x0e && native != 0x0f && native != 0x10) return D2D_E_UNSUPPORTED_PIXEL_FORMAT;
    /* format 0 (DXGI_FORMAT_UNKNOWN) or 87 (B8G8R8A8_UNORM) / 88 (B8G8R8X8_UNORM) match those layouts. */
    if (props->format && props->format != 87 && props->format != 88) return D2D_E_UNSUPPORTED_PIXEL_FORMAT;
    if (props->type == 1) return D2D_E_NOTIMPL;     /* D2D1_RENDER_TARGET_TYPE_HARDWARE: software only */
    D2dObject *t = d2d_new(1, g_d2d_target_vtbl);
    if (!t) return D2D_E_OUTOFMEMORY;
    d2d_AddRef(o);
    t->factory = o;
    ((u64 (__attribute__((ms_abi)) *)(void *))bitmap->vtbl[1])(bitmap);
    t->bitmap = bitmap;
    if (props->dpi_x > 0 && props->dpi_y > 0) { t->dpi_x = props->dpi_x; t->dpi_y = props->dpi_y; }
    if (getenv("BEER_D2D_DIAGNOSTICS"))
        fprintf(stderr, "[D2D] WIC render target %ux%u format %#x dpi %.0f\n", bitmap->image->width,
                bitmap->image->height, native, t->dpi_x);
    *out = t;
    return 0;
}

/* ---- solid color brush ---- */
static void __attribute__((ms_abi)) d2d_brush_SetOpacity(D2dObject *o, float opacity) { o->opacity = opacity; }
static float __attribute__((ms_abi)) d2d_brush_GetOpacity(D2dObject *o) { return o->opacity; }
static void __attribute__((ms_abi)) d2d_brush_SetTransform(D2dObject *o, const D2dMatrix *m) { (void)o; (void)m; }
static void __attribute__((ms_abi)) d2d_brush_GetTransform(D2dObject *o, D2dMatrix *m)
{
    (void)o;
    if (m) *m = (D2dMatrix){ 1, 0, 0, 1, 0, 0 };
}
static void __attribute__((ms_abi)) d2d_brush_SetColor(D2dObject *o, const D2dColor *c) { if (c) o->color = *c; }
/* GetColor returns D2D1_COLOR_F by value: MSVC member functions return it through a hidden pointer. */
static D2dColor *__attribute__((ms_abi)) d2d_brush_GetColor(D2dObject *o, D2dColor *ret) { *ret = o->color; return ret; }

/* ---- render target ---- */
static u64 __attribute__((ms_abi))
d2d_target_CreateSolidColorBrush(D2dObject *o, const D2dColor *color, const float *brush_props, void **out)
{
    if (!out) return D2D_E_POINTER;
    *out = NULL;
    if (!color) return D2D_E_INVALIDARG;
    D2dObject *b = d2d_new(2, g_d2d_brush_vtbl);
    if (!b) return D2D_E_OUTOFMEMORY;
    d2d_AddRef(o->factory);
    b->factory = o->factory;
    b->color = *color;
    if (brush_props) b->opacity = brush_props[0];   /* D2D1_BRUSH_PROPERTIES { opacity; transform } */
    *out = b;
    return 0;
}
static void __attribute__((ms_abi)) d2d_target_SetTransform(D2dObject *o, const D2dMatrix *m) { if (m) o->transform = *m; }
static void __attribute__((ms_abi)) d2d_target_GetTransform(D2dObject *o, D2dMatrix *m) { if (m) *m = o->transform; }
static void __attribute__((ms_abi)) d2d_target_SetAntialiasMode(D2dObject *o, u32 mode) { o->aa = mode; }
static u64 __attribute__((ms_abi)) d2d_target_GetAntialiasMode(D2dObject *o) { return o->aa; }
static void __attribute__((ms_abi)) d2d_target_SetTextAntialiasMode(D2dObject *o, u32 mode) { o->text_aa = mode; }
static u64 __attribute__((ms_abi)) d2d_target_GetTextAntialiasMode(D2dObject *o) { return o->text_aa; }
static void __attribute__((ms_abi)) d2d_target_SetTextRenderingParams(D2dObject *o, void *params) { (void)o; (void)params; }
static void __attribute__((ms_abi)) d2d_target_GetTextRenderingParams(D2dObject *o, void **params) { (void)o; if (params) *params = NULL; }
static void __attribute__((ms_abi)) d2d_target_SetTags(D2dObject *o, u64 a, u64 b) { (void)o; (void)a; (void)b; }
static void __attribute__((ms_abi)) d2d_target_GetTags(D2dObject *o, u64 *a, u64 *b) { (void)o; if (a) *a = 0; if (b) *b = 0; }
static void __attribute__((ms_abi)) d2d_target_BeginDraw(D2dObject *o) { o->drawing = 1; }
static u64 __attribute__((ms_abi)) d2d_target_EndDraw(D2dObject *o, u64 *tag1, u64 *tag2)
{
    if (tag1) *tag1 = 0;
    if (tag2) *tag2 = 0;
    if (!o->drawing) return D2D_E_WRONG_STATE;
    o->drawing = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) d2d_target_Flush(D2dObject *o, u64 *tag1, u64 *tag2)
{
    (void)o;
    if (tag1) *tag1 = 0;
    if (tag2) *tag2 = 0;
    return 0;
}
static void __attribute__((ms_abi)) d2d_target_SetDpi(D2dObject *o, float x, float y)
{
    if (x > 0 && y > 0) { o->dpi_x = x; o->dpi_y = y; }
    else if (x == 0 && y == 0) { o->dpi_x = o->dpi_y = 96.0f; }
}
static void __attribute__((ms_abi)) d2d_target_GetDpi(D2dObject *o, float *x, float *y)
{
    if (x) *x = o->dpi_x;
    if (y) *y = o->dpi_y;
}
typedef struct { float w, h; } D2dSizeF;
typedef struct { u32 w, h; } D2dSizeU;
typedef struct { u32 format, alpha_mode; } D2dPixelFormat;
static D2dSizeF *__attribute__((ms_abi)) d2d_target_GetSize(D2dObject *o, D2dSizeF *ret)
{
    ret->w = o->bitmap->image->width * 96.0f / o->dpi_x;
    ret->h = o->bitmap->image->height * 96.0f / o->dpi_y;
    return ret;
}
static D2dSizeU *__attribute__((ms_abi)) d2d_target_GetPixelSize(D2dObject *o, D2dSizeU *ret)
{
    ret->w = o->bitmap->image->width;
    ret->h = o->bitmap->image->height;
    return ret;
}
static D2dPixelFormat *__attribute__((ms_abi)) d2d_target_GetPixelFormat(D2dObject *o, D2dPixelFormat *ret)
{
    const int native = wic_native_format(o->bitmap->format);
    ret->format = native == 0x0e ? 88 : 87;                       /* B8G8R8X8 / B8G8R8A8 */
    ret->alpha_mode = native == 0x0e ? 3 : native == 0x10 ? 1 : 2;   /* IGNORE / PREMULTIPLIED / STRAIGHT */
    return ret;
}
static u64 __attribute__((ms_abi)) d2d_target_GetMaximumBitmapSize(D2dObject *o) { (void)o; return 16384; }
static u64 __attribute__((ms_abi)) d2d_target_IsSupported(D2dObject *o, const D2dTargetProps *p)
{
    (void)o;
    return p && p->type != 1 && (!p->format || p->format == 87 || p->format == 88);
}

/* Writes one premultiplied color with coverage cov (0..255) over pixel px (BGRA, premultiplied unless straight). */
static void d2d_blend(u8 *px, const float src[4], u32 cov, int straight)
{
    if (!cov) return;
    const float a = src[3] * (float)cov / 255.0f;
    if (straight) {
        const float da = px[3] / 255.0f, out_a = a + da * (1.0f - a);
        for (int k = 0; k < 3; ++k) {
            const float d = px[k] / 255.0f * da, c = src[k] * (float)cov / 255.0f + d * (1.0f - a);
            px[k] = (u8)(out_a > 0 ? c / out_a * 255.0f + 0.5f : 0);
        }
        px[3] = (u8)(out_a * 255.0f + 0.5f);
        return;
    }
    for (int k = 0; k < 3; ++k) px[k] = (u8)(src[k] * (float)cov / 255.0f * 255.0f + px[k] * (1.0f - a) + 0.5f);
    px[3] = (u8)(a * 255.0f + px[3] * (1.0f - a) + 0.5f);
}

static void __attribute__((ms_abi)) d2d_target_Clear(D2dObject *o, const D2dColor *c)
{
    WicImage *im = o->bitmap->image;
    const int native = wic_native_format(o->bitmap->format);
    const D2dColor col = c ? *c : (D2dColor){ 0, 0, 0, 0 };
    const float a = native == 0x0e ? 1.0f : col.a, mul = native == 0x0f ? 1.0f : a;   /* straight BGRA keeps color */
    u8 px[4] = { (u8)(col.b * mul * 255.0f + 0.5f), (u8)(col.g * mul * 255.0f + 0.5f),
                 (u8)(col.r * mul * 255.0f + 0.5f), (u8)(a * 255.0f + 0.5f) };
    for (size_t i = 0; i < (size_t)im->width * im->height; ++i) memcpy(im->bgra + i * 4, px, 4);
}

/* The program's DirectWrite factory (shared), from the loaded dwrite.dll. */
static void *d2d_dwrite_factory(void)
{
    static void *factory;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!factory) {
        const u64 module = impl_GetModuleHandleA("dwrite.dll");
        typedef u64 (__attribute__((ms_abi)) *CreateFn)(u32, const u8 *, void **);
        const CreateFn create = module ? (CreateFn)(uintptr_t)impl_GetProcAddress(module, "DWriteCreateFactory") : NULL;
        static const u8 iid_factory[16] = { 0x5a, 0xee, 0x59, 0xb8, 0x38, 0xd8, 0x5b, 0x4b,
                                            0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48 };   /* IDWriteFactory */
        if (create && create(0 /* SHARED */, iid_factory, &factory) != 0) factory = NULL;
        if (!factory) fprintf(stderr, "[D2D] DrawGlyphRun: no DirectWrite factory (dwrite.dll not loaded?)\n");
    }
    pthread_mutex_unlock(&lock);
    return factory;
}

/* DrawGlyphRun(baselineOrigin (D2D1_POINT_2F by value), glyphRun, brush, measuringMode). */
static void __attribute__((ms_abi))
d2d_target_DrawGlyphRun(D2dObject *o, u64 origin_bits, const void *run, D2dObject *brush, u32 measuring)
{
    if (!run || !brush || brush->vtbl != g_d2d_brush_vtbl) return;
    void *factory = d2d_dwrite_factory();
    if (!factory) return;
    float origin[2];
    memcpy(origin, &origin_bits, 8);
    const D2dMatrix *m = &o->transform;
    const float scale_x = o->dpi_x / 96.0f, scale_y = o->dpi_y / 96.0f;
    /* Device position of the baseline origin; the glyphs get the linear part of the transform (and the DPI scale). */
    const float ox = (origin[0] * m->m11 + origin[1] * m->m21 + m->dx) * scale_x;
    const float oy = (origin[0] * m->m12 + origin[1] * m->m22 + m->dy) * scale_y;
    const D2dMatrix linear = { m->m11 * scale_x, m->m12 * scale_y, m->m21 * scale_x, m->m22 * scale_y, 0, 0 };
    typedef u64 (__attribute__((ms_abi)) *AnalysisFn)(void *, const void *, float, const D2dMatrix *, u32, u32, float,
                                                      float, void **);
    void *analysis = NULL;
    const AnalysisFn create = (AnalysisFn)(*(void ***)factory)[23];
    /* Rendering mode: ClearType natural for antialiased text (averaged below), aliased when asked. */
    const u32 mode = o->text_aa == 3 ? 1 : 4;
    if (create(factory, run, 1.0f, &linear, mode, measuring, ox, oy, &analysis) != 0 || !analysis) {
        if (getenv("BEER_D2D_DIAGNOSTICS")) fprintf(stderr, "[D2D] CreateGlyphRunAnalysis failed\n");
        return;
    }
    typedef u64 (__attribute__((ms_abi)) *BoundsFn)(void *, u32, s32 *);
    typedef u64 (__attribute__((ms_abi)) *TextureFn)(void *, u32, const s32 *, u8 *, u32);
    typedef u64 (__attribute__((ms_abi)) *ReleaseFn)(void *);
    void **av = *(void ***)analysis;
    s32 r[4] = { 0, 0, 0, 0 };
    u32 type = mode == 1 ? 0 : 1;                       /* DWRITE_TEXTURE_ALIASED_1x1 / CLEARTYPE_3x1 */
    if (((BoundsFn)av[3])(analysis, type, r) != 0 || r[2] <= r[0] || r[3] <= r[1]) {
        type = 0;
        if (((BoundsFn)av[3])(analysis, type, r) != 0 || r[2] <= r[0] || r[3] <= r[1]) {
            ((ReleaseFn)av[2])(analysis);
            return;                                     /* nothing to draw (blank glyphs) */
        }
    }
    const u32 w = (u32)(r[2] - r[0]), h = (u32)(r[3] - r[1]), bpp = type == 1 ? 3 : 1;
    const u64 size = (u64)w * h * bpp;
    u8 *cov = size <= (64u << 20) ? malloc(size) : NULL;
    if (!cov || ((TextureFn)av[4])(analysis, type, r, cov, (u32)size) != 0) {
        free(cov);
        ((ReleaseFn)av[2])(analysis);
        return;
    }
    ((ReleaseFn)av[2])(analysis);
    WicImage *im = o->bitmap->image;
    const int native = wic_native_format(o->bitmap->format);
    const float alpha = brush->color.a * brush->opacity;
    const float src[4] = { brush->color.b * alpha, brush->color.g * alpha, brush->color.r * alpha, alpha };
    for (u32 y = 0; y < h; ++y) {
        const s32 py = r[1] + (s32)y;
        if (py < 0 || (u32)py >= im->height) continue;
        for (u32 x = 0; x < w; ++x) {
            const s32 pxx = r[0] + (s32)x;
            if (pxx < 0 || (u32)pxx >= im->width) continue;
            const u8 *c = cov + ((size_t)y * w + x) * bpp;
            const u32 v = bpp == 3 ? ((u32)c[0] + c[1] + c[2] + 1) / 3 : c[0];
            u8 *px = im->bgra + ((size_t)py * im->width + (u32)pxx) * 4;
            d2d_blend(px, src, v, native == 0x0f);
            if (native == 0x0e) px[3] = 255;
        }
    }
    free(cov);
}

static void d2d_vtables_init_once(void)
{
    void **tables[] = { g_d2d_factory_vtbl, g_d2d_target_vtbl, g_d2d_brush_vtbl };
    const size_t sizes[] = { 17, 57, 10 };
    for (size_t t = 0; t < 3; ++t) {
        for (size_t i = 0; i < sizes[t]; ++i) tables[t][i] = (void *)d2d_NotImpl;
        tables[t][0] = (void *)d2d_QI; tables[t][1] = (void *)d2d_AddRef; tables[t][2] = (void *)d2d_Release;
    }
    void **f = g_d2d_factory_vtbl;
    f[3] = (void *)d2d_factory_ReloadSystemMetrics; f[4] = (void *)d2d_factory_GetDesktopDpi;
    f[13] = (void *)d2d_factory_CreateWicBitmapRenderTarget;
    void **b = g_d2d_brush_vtbl;
    b[3] = (void *)d2d_GetFactory; b[4] = (void *)d2d_brush_SetOpacity; b[5] = (void *)d2d_brush_SetTransform;
    b[6] = (void *)d2d_brush_GetOpacity; b[7] = (void *)d2d_brush_GetTransform;
    b[8] = (void *)d2d_brush_SetColor; b[9] = (void *)d2d_brush_GetColor;
    void **t = g_d2d_target_vtbl;
    t[3] = (void *)d2d_GetFactory; t[8] = (void *)d2d_target_CreateSolidColorBrush;
    t[29] = (void *)d2d_target_DrawGlyphRun; t[30] = (void *)d2d_target_SetTransform;
    t[31] = (void *)d2d_target_GetTransform; t[32] = (void *)d2d_target_SetAntialiasMode;
    t[33] = (void *)d2d_target_GetAntialiasMode; t[34] = (void *)d2d_target_SetTextAntialiasMode;
    t[35] = (void *)d2d_target_GetTextAntialiasMode; t[36] = (void *)d2d_target_SetTextRenderingParams;
    t[37] = (void *)d2d_target_GetTextRenderingParams; t[38] = (void *)d2d_target_SetTags;
    t[39] = (void *)d2d_target_GetTags; t[42] = (void *)d2d_target_Flush; t[47] = (void *)d2d_target_Clear;
    t[48] = (void *)d2d_target_BeginDraw; t[49] = (void *)d2d_target_EndDraw;
    t[50] = (void *)d2d_target_GetPixelFormat; t[51] = (void *)d2d_target_SetDpi; t[52] = (void *)d2d_target_GetDpi;
    t[53] = (void *)d2d_target_GetSize; t[54] = (void *)d2d_target_GetPixelSize;
    t[55] = (void *)d2d_target_GetMaximumBitmapSize; t[56] = (void *)d2d_target_IsSupported;
}

/* D2D1CreateFactory(factoryType, riid, pFactoryOptions, ppIFactory). Single- and multi-threaded both get this
 * factory (its objects are used from one thread at a time by the programs this serves). */
static u64 __attribute__((ms_abi)) impl_D2D1CreateFactory(u32 type, const u8 *iid, const void *options, void **out)
{
    (void)options;
    if (!out) return D2D_E_POINTER;
    *out = NULL;
    if (type > 1 || !iid) return D2D_E_INVALIDARG;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, d2d_vtables_init_once);
    D2dObject *f = d2d_new(0, g_d2d_factory_vtbl);
    if (!f) return D2D_E_OUTOFMEMORY;
    const u64 hr = d2d_QI(f, iid, out);
    d2d_Release(f);
    if (getenv("BEER_D2D_DIAGNOSTICS")) fprintf(stderr, "[D2D] D2D1CreateFactory -> %#llx\n", (unsigned long long)hr);
    return hr;
}
#pragma GCC pop_options

/* Windows Imaging Component (windowscodecs.dll) — the part programs use to load a still image:
 *   IWICImagingFactory::CreateDecoderFromFilename -> IWICBitmapDecoder::GetFrame(0) -> IWICBitmapFrameDecode,
 *   IWICImagingFactory::CreateFormatConverter -> IWICFormatConverter::Initialize(frame, format) -> CopyPixels.
 * Unreal Engine's Windows splash screen loads Content/Splash/Splash.bmp exactly this way and does not check the
 * factory's creation result, so a missing WIC crashed the splash thread (Stellar Blade).
 *
 * Decoders: BMP (1/4/8-bit palette, 16-bit 5-5-5, 24-bit, 32-bit; bottom-up or top-down; BI_RGB/BI_BITFIELDS).
 * PNG: the shared icon decoder's bounded 8-bit, non-interlaced subset.
 * Other containers answer WINCODEC_ERR_COMPONENTNOTFOUND, as Windows does without a codec for them.
 * Every frame is decoded to 32-bit BGRA; the converter writes 32bpp BGR/BGRA/PBGRA/RGBA/PRGBA and 24bpp BGR/RGB.
 * Writable bitmaps: CreateBitmap with 32bpp BGR/BGRA/PBGRA, owned native pixels,
 * IWICBitmapSource readback, resolution metadata and shared-read/exclusive-write locks.
 * Other writable formats, palettes and bitmap-source converter input remain unsupported.
 * Included after platform/win32_wmi.inc (GUID helper, E_NOTIMPL slot). */

/* These vtables are called directly by guest code, without an import bridge.
 * GCC needs SSE enabled to preserve Win64 nonvolatile XMM6-XMM15 when a COM
 * method calls SysV libc. Restore the loader's options after this include. */
#pragma GCC push_options
#pragma GCC target("sse2")

#define WIC_E_NOINTERFACE        UINT64_C(0x80004002)
#define WIC_E_POINTER            UINT64_C(0x80004003)
#define WIC_E_INVALIDARG         UINT64_C(0x80070057)
#define WIC_E_OUTOFMEMORY        UINT64_C(0x8007000e)
#define WIC_E_FILENOTFOUND       UINT64_C(0x80070002)
#define WIC_E_NOTINITIALIZED     UINT64_C(0x88982f0c)
#define WIC_E_COMPONENTNOTFOUND  UINT64_C(0x88982f50)
#define WIC_E_BADIMAGE           UINT64_C(0x88982f60)
#define WIC_E_UNSUPPORTEDFORMAT  UINT64_C(0x88982f80)
#define WIC_E_INSUFFICIENTBUFFER UINT64_C(0x88982f8c)
#define WIC_E_ALREADYLOCKED      UINT64_C(0x88982f0d)

typedef struct { _Atomic(u32) refs; u32 width, height; u8 *bgra; int png; } WicImage; /* top-down, 4 bytes/pixel */
enum { WIC_FACTORY, WIC_DECODER, WIC_FRAME, WIC_CONVERTER, WIC_BITMAP, WIC_LOCK, WIC_STREAM };
typedef struct WicObject {
    void **vtbl;
    _Atomic(u32) refs;
    int kind;
    WicImage *image;               /* decoded BGRA or mutable bitmap's native BGR(A) bytes */
    u8 format[16];                 /* converter output or mutable bitmap's native format */
    pthread_mutex_t bitmap_mutex;  /* mutable bitmap access; never held for a lock's lifetime */
    u32 readers, writer;
    double dpi_x, dpi_y;
    struct WicObject *parent;      /* lock retains the owning bitmap */
    s32 rect[4];                   /* locked rectangle */
    u32 lock_flags;
    const u8 *stream_data;         /* IWICStream: the memory it reads (caller's, or stream_owned) */
    u8 *stream_owned;              /* InitializeFromFilename's copy of the file */
    u64 stream_size, stream_pos;
} WicObject;

static void wic_image_release(WicImage *image)
{
    if (image && --image->refs == 0) { free(image->bgra); free(image); }
}

/* {6fddc324-4e03-4bfe-b185-3d77768dc9xx}: the WIC native pixel formats, told apart by the last byte. */
static int wic_native_format(const u8 *g)
{
    static const u8 base[15] = { 0x24,0xc3,0xdd,0x6f, 0x03,0x4e, 0xfe,0x4b, 0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9 };
    return g && !memcmp(g, base, 15) ? g[15] : -1;
}
static void wic_set_native_format(u8 *g, u8 last)
{
    static const u8 base[15] = { 0x24,0xc3,0xdd,0x6f, 0x03,0x4e, 0xfe,0x4b, 0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9 };
    memcpy(g, base, 15);
    g[15] = last;
}
/* Output layouts: bytes per pixel, red/blue swapped against BGRA, alpha premultiplied, alpha forced opaque. */
typedef struct { int bytes, rgb, premultiply, opaque; } WicLayout;
static int wic_layout(const u8 *format, WicLayout *layout)
{
    switch (wic_native_format(format)) {
    case 0x0c: *layout = (WicLayout){ 3, 0, 0, 1 }; return 1;              /* 24bppBGR */
    case 0x0d: *layout = (WicLayout){ 3, 1, 0, 1 }; return 1;              /* 24bppRGB */
    case 0x0e: *layout = (WicLayout){ 4, 0, 0, 1 }; return 1;              /* 32bppBGR */
    case 0x0f: *layout = (WicLayout){ 4, 0, 0, 0 }; return 1;              /* 32bppBGRA */
    case 0x10: *layout = (WicLayout){ 4, 0, 1, 0 }; return 1;              /* 32bppPBGRA */
    default: break;
    }
    if (beer_wmi_guid_is(format, 0xf5c7ad2d, 0x6a8d, 0x43dd, 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9)) {
        *layout = (WicLayout){ 4, 1, 0, 0 }; return 1;                     /* 32bppRGBA */
    }
    if (beer_wmi_guid_is(format, 0x3cc4a650, 0xa527, 0x4d37, 0xa9, 0x16, 0x31, 0x42, 0xc7, 0xeb, 0xed, 0xba)) {
        *layout = (WicLayout){ 4, 1, 1, 0 }; return 1;                     /* 32bppPRGBA */
    }
    return 0;
}

/* ---- BMP ---- */
static u32 wic_le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u16 wic_le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }

static u64 wic_decode_bmp(const u8 *data, size_t size, WicImage **out)
{
    if (size < 54 || data[0] != 'B' || data[1] != 'M') return WIC_E_COMPONENTNOTFOUND;
    const u32 pixels_at = wic_le32(data + 10), header = wic_le32(data + 14);
    if (header < 40 || 14 + (size_t)header > size) return WIC_E_BADIMAGE;
    const s32 width = (s32)wic_le32(data + 18), raw_height = (s32)wic_le32(data + 22);
    const u16 bpp = wic_le16(data + 28);
    const u32 compression = wic_le32(data + 30);
    u32 colors = wic_le32(data + 46);
    const int top_down = raw_height < 0;
    const u32 height = (u32)(top_down ? -(s64)raw_height : raw_height);
    if (width <= 0 || height == 0 || width > 32768 || height > 32768) return WIC_E_BADIMAGE;
    if (compression != 0 && compression != 3) return WIC_E_UNSUPPORTEDFORMAT;       /* BI_RGB, BI_BITFIELDS */
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return WIC_E_UNSUPPORTEDFORMAT;
    const size_t stride = (((size_t)width * bpp + 31) / 32) * 4;
    if (pixels_at > size || stride * height > size - pixels_at) return WIC_E_BADIMAGE;
    const u8 *palette = data + 14 + header;
    if (bpp <= 8) {
        if (!colors || colors > (1u << bpp)) colors = 1u << bpp;
        if ((size_t)(palette - data) + colors * 4 > size) return WIC_E_BADIMAGE;
    }
    /* 32-bit images carry alpha only with BI_BITFIELDS masks that include an alpha channel (or a V4+ header);
     * plain BI_RGB 32-bit pixels are opaque. */
    const int has_alpha = bpp == 32 && compression == 3 && header >= 56 && wic_le32(data + 14 + 52) != 0;
    WicImage *image = calloc(1, sizeof(*image));
    if (!image || !(image->bgra = malloc((size_t)width * height * 4))) { free(image); return WIC_E_OUTOFMEMORY; }
    image->refs = 1; image->width = (u32)width; image->height = height;
    for (u32 y = 0; y < height; ++y) {
        const u8 *row = data + pixels_at + stride * (top_down ? y : height - 1 - y);
        u8 *dst = image->bgra + (size_t)y * width * 4;
        for (s32 x = 0; x < width; ++x, dst += 4) {
            u32 index;
            switch (bpp) {
            case 1: index = (row[x >> 3] >> (7 - (x & 7))) & 1u; break;
            case 4: index = (row[x >> 1] >> ((x & 1) ? 0 : 4)) & 15u; break;
            case 8: index = row[x]; break;
            case 16: {
                const u16 v = wic_le16(row + x * 2);                                  /* 5-5-5 */
                dst[0] = (u8)((v & 31) * 255 / 31); dst[1] = (u8)(((v >> 5) & 31) * 255 / 31);
                dst[2] = (u8)(((v >> 10) & 31) * 255 / 31); dst[3] = 255;
                continue;
            }
            case 24: dst[0] = row[x * 3]; dst[1] = row[x * 3 + 1]; dst[2] = row[x * 3 + 2]; dst[3] = 255; continue;
            default: memcpy(dst, row + x * 4, 4); if (!has_alpha) dst[3] = 255; continue;
            }
            if (index >= colors) index = 0;
            dst[0] = palette[index * 4]; dst[1] = palette[index * 4 + 1]; dst[2] = palette[index * 4 + 2]; dst[3] = 255;
        }
    }
    *out = image;
    return 0;
}

static u64 wic_decode_image(const u8 *data, size_t size, WicImage **out)
{
    if (!beer_icon_is_png(data, size)) return wic_decode_bmp(data, size, out);
    int width, height;
    if (size >= (256u << 20) || !beer_icon_png_size(data, size, &width, &height)) return WIC_E_BADIMAGE;
    if (data[24] != 8 || data[28] != 0) return WIC_E_UNSUPPORTEDFORMAT;
    const size_t pixels = (size_t)width * height;
    WicImage *image = calloc(1, sizeof(*image));
    if (!image || !(image->bgra = malloc(pixels * sizeof(u32)))) {
        free(image);
        return WIC_E_OUTOFMEMORY;
    }
    image->refs = 1;
    /* The shared decoder writes 0xAARRGGBB, i.e. BGRA bytes on x86. */
    if (!beer_icon_decode_png_argb(data, size, (u32 *)image->bgra, pixels, &width, &height)) {
        wic_image_release(image);
        return WIC_E_BADIMAGE;
    }
    image->width = (u32)width;
    image->height = (u32)height;
    image->png = 1;
    *out = image;
    return 0;
}

/* ---- COM objects ---- */
static void *g_wic_factory_vtbl[28];
static void *g_wic_decoder_vtbl[14];
static void *g_wic_frame_vtbl[11];
static void *g_wic_converter_vtbl[10];
static void *g_wic_bitmap_vtbl[11];
static void *g_wic_lock_vtbl[7];
static void *g_wic_stream_vtbl[18];

static WicObject *wic_new(int kind, void **vtbl, WicImage *image)
{
    WicObject *o = calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->vtbl = vtbl; o->refs = 1; o->kind = kind; o->image = image;
    if (image) image->refs++;
    return o;
}
static u64 __attribute__((ms_abi)) wic_AddRef(WicObject *o) { return ++o->refs; }
static u64 __attribute__((ms_abi)) wic_Release(WicObject *o)
{
    const u32 left = --o->refs;
    if (!left) {
        if (o->kind == WIC_LOCK) {
            WicObject *parent = o->parent;
            pthread_mutex_lock(&parent->bitmap_mutex);
            if (o->lock_flags & 2) parent->writer = 0;
            else --parent->readers;
            pthread_mutex_unlock(&parent->bitmap_mutex);
            wic_Release(parent);
        }
        if (o->kind == WIC_BITMAP) pthread_mutex_destroy(&o->bitmap_mutex);
        free(o->stream_owned);
        wic_image_release(o->image);
        free(o);
    }
    return left;
}
static int wic_iid_is_unknown(const u8 *iid) { return beer_wmi_guid_is(iid, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46); }
static int wic_iid_is_source(const u8 *iid)   /* IWICBitmapSource {00000120-a8f2-4877-ba0a-fd2b6645fb94} */
{
    return beer_wmi_guid_is(iid, 0x00000120, 0xa8f2, 0x4877, 0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94);
}
static u64 __attribute__((ms_abi)) wic_QI(WicObject *o, const u8 *iid, void **out)
{
    if (!out) return WIC_E_POINTER;
    *out = NULL;
    int ok = wic_iid_is_unknown(iid);
    switch (o->kind) {
    case WIC_FACTORY:      /* IWICImagingFactory, IWICImagingFactory2 (whose extra method answers E_NOTIMPL) */
        ok |= beer_wmi_guid_is(iid, 0xec5ec8a9, 0xc395, 0x4314, 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70);
        ok |= beer_wmi_guid_is(iid, 0x7b816b45, 0x1996, 0x4476, 0xb1, 0x32, 0xde, 0x9e, 0x24, 0x7c, 0x8a, 0xf0);
        break;
    case WIC_DECODER:      /* IWICBitmapDecoder */
        ok |= beer_wmi_guid_is(iid, 0x9edde9e7, 0x8dee, 0x47ea, 0x99, 0xdf, 0xe6, 0xfa, 0xf2, 0xed, 0x44, 0xbf);
        break;
    case WIC_FRAME:        /* IWICBitmapFrameDecode */
        ok |= wic_iid_is_source(iid) ||
              beer_wmi_guid_is(iid, 0x3b16811b, 0x6a43, 0x4ec9, 0xa8, 0x13, 0x3d, 0x93, 0x0c, 0x13, 0xb9, 0x40);
        break;
    case WIC_CONVERTER:    /* IWICFormatConverter */
        ok |= wic_iid_is_source(iid) ||
              beer_wmi_guid_is(iid, 0x00000301, 0xa8f2, 0x4877, 0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94);
        break;
    case WIC_BITMAP:       /* IWICBitmap also inherits IWICBitmapSource */
        ok |= wic_iid_is_source(iid) ||
              beer_wmi_guid_is(iid, 0x00000121, 0xa8f2, 0x4877, 0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94);
        break;
    case WIC_STREAM:       /* IWICStream {135ff860-22b7-4ddf-b0f6-218f4f299a43}, ISequentialStream, IStream */
        ok |= beer_wmi_guid_is(iid, 0x135ff860, 0x22b7, 0x4ddf, 0xb0, 0xf6, 0x21, 0x8f, 0x4f, 0x29, 0x9a, 0x43) ||
              beer_wmi_guid_is(iid, 0x0c733a30, 0x2a1c, 0x11ce, 0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d) ||
              beer_wmi_guid_is(iid, 0x0000000c, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
        break;
    case WIC_LOCK:         /* IWICBitmapLock is not a bitmap source */
        ok |= beer_wmi_guid_is(iid, 0x00000123, 0xa8f2, 0x4877, 0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94);
        break;
    }
    if (!ok) return WIC_E_NOINTERFACE;
    wic_AddRef(o);
    *out = o;
    return 0;
}

/* IWICBitmapSource (frames and converters). */
static u64 __attribute__((ms_abi)) wic_GetSize(WicObject *o, u32 *width, u32 *height)
{
    if (!width || !height) return WIC_E_INVALIDARG;
    if (!o->image) return WIC_E_NOTINITIALIZED;
    *width = o->image->width; *height = o->image->height;
    return 0;
}
static u64 __attribute__((ms_abi)) wic_GetPixelFormat(WicObject *o, u8 *format)
{
    if (!format) return WIC_E_INVALIDARG;
    if (!o->image) return WIC_E_NOTINITIALIZED;
    if (o->kind == WIC_CONVERTER || o->kind == WIC_BITMAP) memcpy(format, o->format, 16);
    else wic_set_native_format(format, 0x0f);                         /* frames decode to 32bppBGRA */
    return 0;
}
static u64 __attribute__((ms_abi)) wic_GetResolution(WicObject *o, double *x, double *y)
{
    if (!x || !y) return WIC_E_INVALIDARG;
    if (o->kind == WIC_BITMAP) {
        pthread_mutex_lock(&o->bitmap_mutex);
        memcpy(x, &o->dpi_x, sizeof(*x)); memcpy(y, &o->dpi_y, sizeof(*y));
        pthread_mutex_unlock(&o->bitmap_mutex);
    } else { *x = 96.0; *y = 96.0; }
    return 0;
}
static u64 __attribute__((ms_abi)) wic_CopyPalette(void) { return UINT64_C(0x88982f45); }   /* PALETTEUNAVAILABLE */
static u64 __attribute__((ms_abi)) wic_CopyPixels(WicObject *o, const s32 *rect, u32 stride, u32 size, u8 *buffer)
{
    if (!o->image) return WIC_E_NOTINITIALIZED;
    if (!buffer) return WIC_E_INVALIDARG;
    WicLayout layout = { 4, 0, 0, 0 };
    if (o->kind == WIC_CONVERTER && !wic_layout(o->format, &layout)) return WIC_E_UNSUPPORTEDFORMAT;
    const WicImage *image = o->image;
    s32 x0 = 0, y0 = 0, w = (s32)image->width, h = (s32)image->height;
    if (rect) { x0 = rect[0]; y0 = rect[1]; w = rect[2]; h = rect[3]; }
    if (x0 < 0 || y0 < 0 || w < 0 || h < 0 || (u32)(x0 + w) > image->width || (u32)(y0 + h) > image->height)
        return WIC_E_INVALIDARG;
    if (!w || !h) return 0;
    const u64 row_bytes = (u64)w * (u64)layout.bytes;
    if (stride < row_bytes) return WIC_E_INVALIDARG;
    if ((u64)stride * (u64)(h - 1) + row_bytes > size) return WIC_E_INSUFFICIENTBUFFER;
    for (s32 y = 0; y < h; ++y) {
        const u8 *src = image->bgra + ((size_t)(y0 + y) * image->width + (size_t)x0) * 4;
        u8 *dst = buffer + (size_t)y * stride;
        for (s32 x = 0; x < w; ++x, src += 4, dst += layout.bytes) {
            u8 b = src[0], g = src[1], r = src[2], a = layout.opaque ? 255 : src[3];
            if (layout.premultiply) { b = (u8)((b * a + 127) / 255); g = (u8)((g * a + 127) / 255); r = (u8)((r * a + 127) / 255); }
            dst[0] = layout.rgb ? r : b; dst[1] = g; dst[2] = layout.rgb ? b : r;
            if (layout.bytes == 4) dst[3] = a;
        }
    }
    return 0;
}

/* Writable bitmaps keep native BGR/BGRA/PBGRA bytes, including premultiplied
 * alpha, rather than applying the decoded-frame converter a second time. */
static int wic_bitmap_rect(WicObject *o, const s32 *rect, s32 out[4])
{
    out[0] = out[1] = 0;
    out[2] = (s32)o->image->width; out[3] = (s32)o->image->height;
    if (rect) memcpy(out, rect, 4 * sizeof(*out));
    return out[0] >= 0 && out[1] >= 0 && out[2] > 0 && out[3] > 0 &&
        (u64)(u32)out[0] + (u32)out[2] <= o->image->width &&
        (u64)(u32)out[1] + (u32)out[3] <= o->image->height;
}
static u64 __attribute__((ms_abi))
wic_bitmap_CopyPixels(WicObject *o, const s32 *rect, u32 stride, u32 size, u8 *buffer)
{
    s32 r[4];
    if (!buffer || !wic_bitmap_rect(o, rect, r)) return WIC_E_INVALIDARG;
    const u64 row = (u64)(u32)r[2] * 4;
    if (stride < row) return WIC_E_INVALIDARG;
    if ((u64)stride * (u32)(r[3] - 1) + row > size) return WIC_E_INSUFFICIENTBUFFER;
    pthread_mutex_lock(&o->bitmap_mutex);
    if (o->writer) { pthread_mutex_unlock(&o->bitmap_mutex); return WIC_E_ALREADYLOCKED; }
    const size_t source_stride = (size_t)o->image->width * 4;
    for (s32 y = 0; y < r[3]; ++y)
        memcpy(buffer + (size_t)y * stride,
               o->image->bgra + (size_t)(r[1] + y) * source_stride + (size_t)r[0] * 4,
               (size_t)row);
    pthread_mutex_unlock(&o->bitmap_mutex);
    return 0;
}
static u64 __attribute__((ms_abi))
wic_bitmap_Lock(WicObject *o, const s32 *rect, u32 flags, void **out)
{
    if (!out) return WIC_E_POINTER;
    *out = NULL;
    s32 r[4];
    const int valid_rect = wic_bitmap_rect(o, rect, r);
    if (!flags || (flags & ~3u) || !valid_rect) {
        if (getenv("BEER_WIC_DIAGNOSTICS"))
            fprintf(stderr, "[WIC LOCK INVALID] bitmap=%p flags=%#x rect=%d,%d,%d,%d image=%ux%u\n",
                    o, flags, r[0], r[1], r[2], r[3], o->image->width, o->image->height);
        return WIC_E_INVALIDARG;
    }
    WicObject *lock = wic_new(WIC_LOCK, g_wic_lock_vtbl, NULL);
    if (!lock) return WIC_E_OUTOFMEMORY;
    pthread_mutex_lock(&o->bitmap_mutex);
    if (o->writer || ((flags & 2) && o->readers)) {
        if (getenv("BEER_WIC_DIAGNOSTICS"))
            fprintf(stderr, "[WIC LOCK BUSY] bitmap=%p flags=%#x readers=%u writer=%u\n",
                o, flags, o->readers, o->writer);
        pthread_mutex_unlock(&o->bitmap_mutex);
        free(lock);
        return WIC_E_ALREADYLOCKED;
    }
    if (flags & 2) o->writer = 1; else ++o->readers;
    wic_AddRef(o);
    lock->parent = o; lock->lock_flags = flags;
    memcpy(lock->rect, r, sizeof(r));
    pthread_mutex_unlock(&o->bitmap_mutex);
    *out = lock;
    if (getenv("BEER_WIC_DIAGNOSTICS"))
        fprintf(stderr, "[WIC LOCK] bitmap=%p flags=%#x rect=%d,%d,%d,%d\n",
                o, flags, r[0], r[1], r[2], r[3]);
    return 0;
}
static u64 __attribute__((ms_abi)) wic_lock_GetSize(WicObject *o, u32 *width, u32 *height)
{
    if (!width || !height) return WIC_E_INVALIDARG;
    *width = (u32)o->rect[2]; *height = (u32)o->rect[3];
    return 0;
}
static u64 __attribute__((ms_abi)) wic_lock_GetStride(WicObject *o, u32 *stride)
{
    if (!stride) return WIC_E_INVALIDARG;
    *stride = o->parent->image->width * 4;
    return 0;
}
static u64 __attribute__((ms_abi)) wic_lock_GetDataPointer(WicObject *o, u32 *size, u8 **data)
{
    if (!size || !data) return WIC_E_INVALIDARG;
    const size_t stride = (size_t)o->parent->image->width * 4;
    *data = o->parent->image->bgra + (size_t)o->rect[1] * stride + (size_t)o->rect[0] * 4;
    *size = (u32)((size_t)(o->rect[3] - 1) * stride + (size_t)o->rect[2] * 4);
    return 0;
}
static u64 __attribute__((ms_abi)) wic_lock_GetPixelFormat(WicObject *o, u8 *format)
{
    if (!format) return WIC_E_INVALIDARG;
    memcpy(format, o->parent->format, 16);
    return 0;
}
static u64 __attribute__((ms_abi, target("sse2")))
wic_bitmap_SetResolution(WicObject *o, double x, double y)
{
    if (!(x > 0 && y > 0) || !__builtin_isfinite(x) || !__builtin_isfinite(y)) return WIC_E_INVALIDARG;
    pthread_mutex_lock(&o->bitmap_mutex);
    o->dpi_x = x; o->dpi_y = y;
    pthread_mutex_unlock(&o->bitmap_mutex);
    return 0;
}

/* IWICBitmapDecoder. */
static u64 __attribute__((ms_abi)) wic_decoder_GetContainerFormat(WicObject *o, u8 *format)
{
    if (!format) return WIC_E_INVALIDARG;
    static const u8 bmp[16] = { 0x7e,0xd8,0xf1,0x0a, 0xfe,0xfc, 0x88,0x41, 0xbd,0xeb,0xa7,0x90,0x64,0x71,0xcb,0xe3 };
    static const u8 png[16] = { 0xf4,0xfa,0x7c,0x1b, 0x3f,0x71, 0x3c,0x47, 0xbb,0xcd,0x61,0x37,0x42,0x5f,0xae,0xaf };
    memcpy(format, o->image->png ? png : bmp, 16);
    return 0;
}
static u64 __attribute__((ms_abi)) wic_decoder_GetFrameCount(WicObject *o, u32 *count)
{
    (void)o;
    if (!count) return WIC_E_INVALIDARG;
    *count = 1;
    return 0;
}
static u64 __attribute__((ms_abi)) wic_decoder_GetFrame(WicObject *o, u32 index, void **frame)
{
    if (!frame) return WIC_E_INVALIDARG;
    *frame = NULL;
    if (index != 0) return WIC_E_INVALIDARG;
    WicObject *f = wic_new(WIC_FRAME, g_wic_frame_vtbl, o->image);
    if (!f) return WIC_E_OUTOFMEMORY;
    *frame = f;
    return 0;
}

/* IWICFormatConverter. */
static u64 __attribute__((ms_abi))
wic_converter_Initialize(WicObject *o, WicObject *source, const u8 *format, u32 dither, void *palette, double alpha_threshold, u32 palette_type)
{
    (void)dither; (void)palette; (void)alpha_threshold; (void)palette_type;
    WicLayout layout;
    if (!source || !format) return WIC_E_INVALIDARG;
    if (!wic_layout(format, &layout)) return WIC_E_UNSUPPORTEDFORMAT;
    /* Sources are Beer's own frames and converters: the vtable identifies them. */
    if (source->vtbl != g_wic_frame_vtbl && source->vtbl != g_wic_converter_vtbl) return WIC_E_INVALIDARG;
    if (!source->image) return WIC_E_NOTINITIALIZED;
    if (o->image) return UINT64_C(0x88982f87);                                       /* WRONGSTATE */
    o->image = source->image;
    o->image->refs++;
    memcpy(o->format, format, 16);
    return 0;
}
static u64 __attribute__((ms_abi)) wic_converter_CanConvert(WicObject *o, const u8 *from, const u8 *to, s32 *can)
{
    (void)o; (void)from;
    WicLayout layout;
    if (!can) return WIC_E_INVALIDARG;
    *can = wic_layout(to, &layout) ? 1 : 0;
    return 0;
}

/* IWICImagingFactory. */
static void wic_wide_to_utf8(const u16 *in, char *out, size_t capacity)
{
    size_t n = 0;
    for (; *in && n + 4 < capacity; ++in) {
        u32 c = *in;
        if (c >= 0xd800 && c < 0xdc00 && in[1] >= 0xdc00 && in[1] < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (in[1] - 0xdc00); ++in; }
        if (c < 0x80) out[n++] = (char)c;
        else if (c < 0x800) { out[n++] = (char)(0xc0 | c >> 6); out[n++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[n++] = (char)(0xe0 | c >> 12); out[n++] = (char)(0x80 | ((c >> 6) & 63)); out[n++] = (char)(0x80 | (c & 63)); }
        else { out[n++] = (char)(0xf0 | c >> 18); out[n++] = (char)(0x80 | ((c >> 12) & 63)); out[n++] = (char)(0x80 | ((c >> 6) & 63)); out[n++] = (char)(0x80 | (c & 63)); }
    }
    out[n] = 0;
}
static u64 __attribute__((ms_abi))
wic_factory_CreateDecoderFromFilename(WicObject *o, const u16 *name, const u8 *vendor, u32 access, u32 options, void **decoder)
{
    (void)o; (void)vendor; (void)access; (void)options;
    if (!name || !decoder) return WIC_E_INVALIDARG;
    *decoder = NULL;
    char guest[4096], host[PATH_MAX];
    wic_wide_to_utf8(name, guest, sizeof(guest));
    if (!resolve_windows_host_path(guest, host, sizeof(host))) return WIC_E_FILENOTFOUND;
    FILE *file = fopen(host, "rb");
    if (!file) return WIC_E_FILENOTFOUND;
    u8 *data = NULL;
    long size = 0;
    if (fseek(file, 0, SEEK_END) == 0 && (size = ftell(file)) > 0 && size < (256L << 20) && fseek(file, 0, SEEK_SET) == 0) {
        data = malloc((size_t)size);
        if (data && fread(data, 1, (size_t)size, file) != (size_t)size) { free(data); data = NULL; }
    }
    fclose(file);
    if (!data) return WIC_E_BADIMAGE;
    WicImage *image = NULL;
    u64 hr = wic_decode_image(data, (size_t)size, &image);
    free(data);
    fprintf(stderr, "[WIC] CreateDecoderFromFilename(\"%s\") -> 0x%llx (%ux%u)\n", guest, (unsigned long long)hr,
            image ? image->width : 0, image ? image->height : 0);
    if (hr) return hr;
    WicObject *d = wic_new(WIC_DECODER, g_wic_decoder_vtbl, image);
    wic_image_release(image);                                         /* the decoder took its own reference */
    if (!d) return WIC_E_OUTOFMEMORY;
    *decoder = d;
    return 0;
}
/* ---- IWICStream over memory (InitializeFromMemory: the caller's buffer, not copied, as on Windows) or a file
 * (InitializeFromFilename: read whole). IStream: Read, Write (E_ACCESSDENIED), Seek, Stat; the rest E_NOTIMPL. ---- */
static u64 __attribute__((ms_abi)) wic_factory_CreateStream(WicObject *o, void **stream)
{
    (void)o;
    if (!stream) return WIC_E_INVALIDARG;
    *stream = wic_new(WIC_STREAM, g_wic_stream_vtbl, NULL);
    return *stream ? 0 : WIC_E_OUTOFMEMORY;
}
static u64 __attribute__((ms_abi)) wic_stream_InitializeFromMemory(WicObject *o, const u8 *buffer, u32 size)
{
    if (!buffer) return WIC_E_INVALIDARG;
    if (o->stream_data) return UINT64_C(0x88982f0f);                    /* WINCODEC_ERR_WRONGSTATE */
    o->stream_data = buffer; o->stream_size = size; o->stream_pos = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) wic_stream_InitializeFromFilename(WicObject *o, const u16 *name, u32 access)
{
    (void)access;
    if (!name) return WIC_E_INVALIDARG;
    if (o->stream_data) return UINT64_C(0x88982f0f);
    char guest[4096], host[PATH_MAX];
    wic_wide_to_utf8(name, guest, sizeof(guest));
    if (!resolve_windows_host_path(guest, host, sizeof(host))) return WIC_E_FILENOTFOUND;
    FILE *file = fopen(host, "rb");
    if (!file) return WIC_E_FILENOTFOUND;
    long size = 0;
    u8 *data = NULL;
    if (fseek(file, 0, SEEK_END) == 0 && (size = ftell(file)) >= 0 && size < (256L << 20) && fseek(file, 0, SEEK_SET) == 0) {
        data = malloc(size ? (size_t)size : 1);
        if (data && size && fread(data, 1, (size_t)size, file) != (size_t)size) { free(data); data = NULL; }
    }
    fclose(file);
    if (!data) return WIC_E_BADIMAGE;
    o->stream_owned = data; o->stream_data = data; o->stream_size = (u64)size; o->stream_pos = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) wic_stream_Read(WicObject *o, void *buffer, u32 count, u32 *read)
{
    if (!buffer && count) return WIC_E_POINTER;
    if (!o->stream_data) return WIC_E_NOTINITIALIZED;
    u64 left = o->stream_pos < o->stream_size ? o->stream_size - o->stream_pos : 0;
    u32 n = count < left ? count : (u32)left;
    if (n) memcpy(buffer, o->stream_data + o->stream_pos, n);
    o->stream_pos += n;
    if (read) *read = n;
    return n == count ? 0 : 1;                                        /* S_FALSE at the end */
}
static u64 __attribute__((ms_abi)) wic_stream_Write(WicObject *o, const void *buffer, u32 count, u32 *written)
{
    (void)o; (void)buffer; (void)count;
    if (written) *written = 0;
    return UINT64_C(0x80030005);                                      /* STG_E_ACCESSDENIED: read-only memory */
}
static u64 __attribute__((ms_abi)) wic_stream_Seek(WicObject *o, s64 move, u32 origin, u64 *position)
{
    if (!o->stream_data) return WIC_E_NOTINITIALIZED;
    s64 base = origin == 0 ? 0 : origin == 1 ? (s64)o->stream_pos : origin == 2 ? (s64)o->stream_size : -1;
    if (base < 0 || origin > 2) return UINT64_C(0x80030001);          /* STG_E_INVALIDFUNCTION */
    s64 at = base + move;
    if (at < 0 || (u64)at > o->stream_size) return UINT64_C(0x80030019);   /* STG_E_SEEKERROR */
    o->stream_pos = (u64)at;
    if (position) *position = o->stream_pos;
    return 0;
}
static u64 __attribute__((ms_abi)) wic_stream_Stat(WicObject *o, u8 *stat, u32 flags)
{
    (void)flags;
    if (!stat) return WIC_E_POINTER;
    memset(stat, 0, 80);                                              /* STATSTG */
    *(u32 *)(stat + 8) = 2;                                           /* STGTY_STREAM */
    *(u64 *)(stat + 16) = o->stream_size;                             /* cbSize */
    return 0;
}
/* The whole content of a stream to decode: ours directly, any other IStream through Seek/Read. *owned is set when the
 * bytes were copied (the caller frees it). */
static const u8 *wic_stream_bytes(void *stream, size_t *size, u8 **owned)
{
    *owned = NULL;
    WicObject *w = stream;
    if (w->vtbl == g_wic_stream_vtbl) {
        *size = (size_t)w->stream_size;
        return w->stream_data;
    }
    typedef u64 (__attribute__((ms_abi)) *SeekFn)(void *, s64, u32, u64 *);
    typedef u64 (__attribute__((ms_abi)) *ReadFn)(void *, void *, u32, u32 *);
    void *const *vt = *(void *const **)stream;
    u64 end = 0;
    if (((SeekFn)vt[5])(stream, 0, 2, &end) & 0x80000000u || end > (256u << 20)) return NULL;
    if (((SeekFn)vt[5])(stream, 0, 0, NULL) & 0x80000000u) return NULL;
    u8 *data = malloc(end ? (size_t)end : 1);
    if (!data) return NULL;
    u32 got = 0;
    if (end && (((ReadFn)vt[3])(stream, data, (u32)end, &got) & 0x80000000u || got != end)) { free(data); return NULL; }
    *owned = data;
    *size = (size_t)end;
    return data;
}
static u64 __attribute__((ms_abi))
wic_factory_CreateDecoderFromStream(WicObject *o, void *stream, const u8 *vendor, u32 options, void **decoder)
{
    (void)o; (void)vendor; (void)options;
    if (!stream || !decoder) return WIC_E_INVALIDARG;
    *decoder = NULL;
    size_t size = 0;
    u8 *owned = NULL;
    const u8 *data = wic_stream_bytes(stream, &size, &owned);
    if (!data) return WIC_E_BADIMAGE;
    WicImage *image = NULL;
    u64 hr = wic_decode_image(data, size, &image);
    fprintf(stderr, "[WIC] CreateDecoderFromStream(%zu bytes, magic %02x %02x %02x %02x) -> 0x%llx (%ux%u)\n", size,
            size > 0 ? data[0] : 0, size > 1 ? data[1] : 0, size > 2 ? data[2] : 0, size > 3 ? data[3] : 0,
            (unsigned long long)hr, image ? image->width : 0, image ? image->height : 0);
    free(owned);
    if (hr) return hr;
    WicObject *d = wic_new(WIC_DECODER, g_wic_decoder_vtbl, image);
    wic_image_release(image);
    if (!d) return WIC_E_OUTOFMEMORY;
    *decoder = d;
    return 0;
}
static u64 __attribute__((ms_abi)) wic_factory_CreateFormatConverter(WicObject *o, void **converter)
{
    (void)o;
    if (!converter) return WIC_E_INVALIDARG;
    *converter = wic_new(WIC_CONVERTER, g_wic_converter_vtbl, NULL);
    return *converter ? 0 : WIC_E_OUTOFMEMORY;
}

static u64 __attribute__((ms_abi))
wic_factory_CreateBitmap(WicObject *o, u32 width, u32 height, const u8 *format, u32 option, void **out)
{
    (void)o;
    if (!out) return WIC_E_POINTER;
    *out = NULL;
    if (!format || !width || !height || width > INT32_MAX || height > INT32_MAX ||
        (option != 1 && option != 2)) return WIC_E_INVALIDARG;
    const int native = wic_native_format(format);
    if (getenv("BEER_WIC_DIAGNOSTICS"))
        fprintf(stderr, "[WIC BITMAP] size=%ux%u native-format=%#x option=%u\n", width, height, native, option);
    if (native != 0x0e && native != 0x0f && native != 0x10) return WIC_E_UNSUPPORTEDFORMAT;
    const u64 bytes = (u64)width * height * 4;
    if (bytes > UINT32_MAX) return WIC_E_OUTOFMEMORY;
    WicImage *image = calloc(1, sizeof(*image));
    if (!image) return WIC_E_OUTOFMEMORY;
    image->refs = 1; image->width = width; image->height = height;
    image->bgra = calloc(1, (size_t)bytes);
    if (!image->bgra) { wic_image_release(image); return WIC_E_OUTOFMEMORY; }
    WicObject *bitmap = wic_new(WIC_BITMAP, g_wic_bitmap_vtbl, image);
    wic_image_release(image);
    if (!bitmap) return WIC_E_OUTOFMEMORY;
    if (pthread_mutex_init(&bitmap->bitmap_mutex, NULL) != 0) {
        wic_image_release(bitmap->image); free(bitmap); return WIC_E_OUTOFMEMORY;
    }
    memcpy(bitmap->format, format, 16);
    bitmap->dpi_x = bitmap->dpi_y = 96.0;
    *out = bitmap;
    return 0;
}

static void wic_vtables_init_once(void)
{
    void **tables[] = { g_wic_factory_vtbl, g_wic_decoder_vtbl, g_wic_frame_vtbl, g_wic_converter_vtbl,
                       g_wic_bitmap_vtbl, g_wic_lock_vtbl, g_wic_stream_vtbl };
    const size_t sizes[] = { 28, 14, 11, 10, 11, 7, 18 };
    for (size_t t = 0; t < 7; ++t) {
        for (size_t i = 0; i < sizes[t]; ++i) tables[t][i] = (void *)wmi_NotImpl;
        tables[t][0] = (void *)wic_QI; tables[t][1] = (void *)wic_AddRef; tables[t][2] = (void *)wic_Release;
    }
    g_wic_factory_vtbl[3] = (void *)wic_factory_CreateDecoderFromFilename;
    g_wic_factory_vtbl[4] = (void *)wic_factory_CreateDecoderFromStream;
    g_wic_factory_vtbl[14] = (void *)wic_factory_CreateStream;
    /* IWICStream: IStream Read 3, Write 4, Seek 5, Stat 12; InitializeFromFilename 15, InitializeFromMemory 16. */
    g_wic_stream_vtbl[3] = (void *)wic_stream_Read;
    g_wic_stream_vtbl[4] = (void *)wic_stream_Write;
    g_wic_stream_vtbl[5] = (void *)wic_stream_Seek;
    g_wic_stream_vtbl[12] = (void *)wic_stream_Stat;
    g_wic_stream_vtbl[15] = (void *)wic_stream_InitializeFromFilename;
    g_wic_stream_vtbl[16] = (void *)wic_stream_InitializeFromMemory;
    g_wic_factory_vtbl[10] = (void *)wic_factory_CreateFormatConverter;
    g_wic_factory_vtbl[17] = (void *)wic_factory_CreateBitmap;
    g_wic_decoder_vtbl[5] = (void *)wic_decoder_GetContainerFormat;
    g_wic_decoder_vtbl[12] = (void *)wic_decoder_GetFrameCount;
    g_wic_decoder_vtbl[13] = (void *)wic_decoder_GetFrame;
    void **sources[] = { g_wic_frame_vtbl, g_wic_converter_vtbl, g_wic_bitmap_vtbl };
    for (size_t s = 0; s < 3; ++s) {
        sources[s][3] = (void *)wic_GetSize; sources[s][4] = (void *)wic_GetPixelFormat;
        sources[s][5] = (void *)wic_GetResolution; sources[s][6] = (void *)wic_CopyPalette;
        sources[s][7] = (void *)wic_CopyPixels;
    }
    g_wic_converter_vtbl[8] = (void *)wic_converter_Initialize;
    g_wic_converter_vtbl[9] = (void *)wic_converter_CanConvert;
    g_wic_bitmap_vtbl[7] = (void *)wic_bitmap_CopyPixels;
    g_wic_bitmap_vtbl[8] = (void *)wic_bitmap_Lock;
    g_wic_bitmap_vtbl[10] = (void *)wic_bitmap_SetResolution;
    g_wic_lock_vtbl[3] = (void *)wic_lock_GetSize;
    g_wic_lock_vtbl[4] = (void *)wic_lock_GetStride;
    g_wic_lock_vtbl[5] = (void *)wic_lock_GetDataPointer;
    g_wic_lock_vtbl[6] = (void *)wic_lock_GetPixelFormat;
}
static void wic_vtables_init(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, wic_vtables_init_once);
}

/* CoCreateInstance hook: CLSID_WICImagingFactory {cacaf262-9370-4615-a13b-9f5539da4c0a} and
 * CLSID_WICImagingFactory2 {317d06e8-5f24-433d-bdf7-79ce68d8abc2}. Returns the HRESULT, or 1 when not WIC. */
static u64 beer_wic_create_instance(const u8 *clsid, const u8 *iid, void **out)
{
    if (!beer_wmi_guid_is(clsid, 0xcacaf262, 0x9370, 0x4615, 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a) &&
        !beer_wmi_guid_is(clsid, 0x317d06e8, 0x5f24, 0x433d, 0xbd, 0xf7, 0x79, 0xce, 0x68, 0xd8, 0xab, 0xc2))
        return 1;
    if (!out) return WIC_E_POINTER;
    wic_vtables_init();
    WicObject *factory = wic_new(WIC_FACTORY, g_wic_factory_vtbl, NULL);
    if (!factory) return WIC_E_OUTOFMEMORY;
    const u64 hr = wic_QI(factory, iid, out);
    wic_Release(factory);
    return hr;
}
#pragma GCC pop_options

#define _GNU_SOURCE
#include "win32_gdi.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <limits.h>
#include <sys/mman.h>

#include "overlay_font.h"
#include "win32_resource.h"
#include "xwayland_backend.h"

/* ---------------------------------------------------------------- objects */

enum { OBJ_NONE, OBJ_BITMAP, OBJ_FONT, OBJ_BRUSH, OBJ_PEN, OBJ_REGION, OBJ_ICON };

/* A region is a small shape tree: rectangles, rounded rectangles / ellipses, and CombineRgn results.
 * Point queries evaluate the tree. Coordinates follow GDI: right and bottom edges are exclusive. */
typedef struct Rgn {
    int kind;                    /* 0 rect, 1 round rect (ellipse when the radii cover the box), 2 combine */
    int32_t l, t, r, b, ew, eh;  /* bounds; ellipse width/height for round rects */
    int mode;                    /* combine: RGN_AND 1, RGN_OR 2, RGN_XOR 3, RGN_DIFF 4 */
    struct Rgn *a, *b2;
} Rgn;
static void rgn_free(Rgn *r);

typedef struct {
    int w, h, bpp, stride, topdown, is_dib;
    uint8_t *bits;
    size_t mapping_len;          /* nonzero: pixels owned by mmap, not malloc */
} Surface;

static void surface_release(Surface *s)
{
    if (s->mapping_len) munmap(s->bits, s->mapping_len);
    else free(s->bits);
    memset(s, 0, sizeof(*s));
}

typedef struct {
    int type, stock;
    Surface surface;             /* OBJ_BITMAP */
    Surface icon_mask;           /* OBJ_ICON: surface is the optional color plane */
    uint32_t icon_flag, hotspot_x, hotspot_y;
    uint8_t logfont[92];         /* OBJ_FONT (LOGFONTW) */
    uint32_t color;              /* OBJ_BRUSH / OBJ_PEN, COLORREF */
    int style, width;
    Rgn *region;                 /* OBJ_REGION */
} Obj;

#define OBJ_MAX 8192
#define OBJ_BASE 0xD1000000ULL
#define DC_MAX 2048
#define DC_BASE 0xDC100000ULL

typedef struct {
    int used, is_window;
    uint64_t bitmap, font, brush, pen;
    uint32_t text_color, bk_color, text_align;
    int bk_mode;
    int pos_x, pos_y;            /* MoveToEx / LineTo current position (logical) */
    int rop2;                    /* SetROP2 mode; 0 = R2_COPYPEN (13) */
    /* Mapping (MM_TEXT): device = logical - window origin + viewport origin. Clip rectangle in device pixels. */
    int win_x, win_y, view_x, view_y;
    int clip_on, clip_l, clip_t, clip_r, clip_b;
    int drawn;                   /* drawn to since beer_gdi_dc_take_drawn (a window's canvas waits to be presented) */
} Dc;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Obj *g_objects[OBJ_MAX];
static Dc g_dcs[DC_MAX];
static Dc g_window_dc;
static Surface g_window;
static int g_window_dirty;
static int g_initialised;
static uint64_t g_stock[20];
static uint64_t g_default_bitmap;

#define LOCK() pthread_mutex_lock(&g_lock)
#define UNLOCK() pthread_mutex_unlock(&g_lock)

static Obj *obj_get(uint64_t handle)
{
    if (handle < OBJ_BASE + 1 || handle >= OBJ_BASE + OBJ_MAX + 1) return NULL;
    return g_objects[handle - OBJ_BASE - 1];
}

static uint64_t obj_new(int type)
{
    for (int i = 0; i < OBJ_MAX; ++i)
        if (!g_objects[i]) {
            g_objects[i] = calloc(1, sizeof(Obj));
            if (!g_objects[i]) return 0;
            g_objects[i]->type = type;
            return OBJ_BASE + 1 + (uint64_t)i;
        }
    return 0;
}

static void obj_free(uint64_t handle)
{
    Obj *o = obj_get(handle);
    if (!o) return;
    if (o->type == OBJ_BITMAP) surface_release(&o->surface);
    if (o->type == OBJ_ICON) { surface_release(&o->surface); surface_release(&o->icon_mask); }
    if (o->type == OBJ_REGION) rgn_free(o->region);
    free(o);
    g_objects[handle - OBJ_BASE - 1] = NULL;
}

static uint64_t make_brush(uint32_t color, int style)
{
    uint64_t h = obj_new(OBJ_BRUSH);
    Obj *o = obj_get(h);
    if (!o) return 0;
    o->color = color;
    o->style = style;
    return h;
}

static uint64_t make_pen(uint32_t color, int style, int width)
{
    uint64_t h = obj_new(OBJ_PEN);
    Obj *o = obj_get(h);
    if (!o) return 0;
    o->color = color;
    o->style = style;
    o->width = width;
    return h;
}

static void fill_logfont(uint8_t *lf, int height, int width, int weight, int italic, int underline,
                         int strike, int charset, const uint16_t *face)
{
    memset(lf, 0, 92);
    memcpy(lf + 0, &height, 4);
    memcpy(lf + 4, &width, 4);
    memcpy(lf + 16, &weight, 4);
    lf[20] = (uint8_t)italic; lf[21] = (uint8_t)underline; lf[22] = (uint8_t)strike; lf[23] = (uint8_t)charset;
    for (int i = 0; face && i < 31 && face[i]; ++i) memcpy(lf + 28 + i * 2, &face[i], 2);
}

static uint64_t make_font(int height, int width, int weight, int italic, int underline, int strike,
                          int charset, const uint16_t *face)
{
    uint64_t h = obj_new(OBJ_FONT);
    Obj *o = obj_get(h);
    if (!o) return 0;
    fill_logfont(o->logfont, height, width, weight, italic, underline, strike, charset, face);
    return h;
}

static int surface_alloc(Surface *s, int w, int h, int bpp, int topdown)
{
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return 0;
    s->w = w; s->h = h; s->bpp = bpp; s->topdown = topdown;
    s->stride = ((w * bpp + 31) / 32) * 4;
    s->bits = calloc(1, (size_t)s->stride * (size_t)h);
    return s->bits != NULL;
}

static void gdi_init(void)
{
    if (g_initialised) return;
    g_initialised = 1;
    static const uint32_t brush_colors[] = { 0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0x000000 };
    for (int i = 0; i < 5; ++i) g_stock[i] = make_brush(brush_colors[i], 0);
    g_stock[5] = make_brush(0, 1);
    g_stock[6] = make_pen(0xFFFFFF, 0, 1);
    g_stock[7] = make_pen(0x000000, 0, 1);
    g_stock[8] = make_pen(0, 5, 0);
    static const uint16_t fixed[] = { 'C', 'o', 'u', 'r', 'i', 'e', 'r', 0 };
    static const uint16_t system[] = { 'S', 'y', 's', 't', 'e', 'm', 0 };
    static const uint16_t gui[] = { 'S', 'e', 'g', 'o', 'e', ' ', 'U', 'I', 0 };
    g_stock[10] = make_font(-12, 0, 400, 0, 0, 0, 0, fixed);
    g_stock[11] = make_font(-12, 0, 400, 0, 0, 0, 0, fixed);
    g_stock[12] = make_font(-13, 0, 400, 0, 0, 0, 0, gui);
    g_stock[13] = make_font(-13, 0, 700, 0, 0, 0, 0, system);
    g_stock[14] = make_font(-13, 0, 400, 0, 0, 0, 0, system);
    g_stock[16] = make_font(-12, 0, 400, 0, 0, 0, 0, fixed);
    g_stock[17] = make_font(-12, 0, 400, 0, 0, 0, 0, gui);
    g_stock[18] = make_brush(0xFFFFFF, 0);
    g_stock[19] = make_pen(0, 0, 1);
    for (int i = 0; i < 20; ++i) {
        Obj *o = obj_get(g_stock[i]);
        if (o) o->stock = 1;
    }
    g_default_bitmap = obj_new(OBJ_BITMAP);
    Obj *d = obj_get(g_default_bitmap);
    if (d) { surface_alloc(&d->surface, 1, 1, 32, 1); d->stock = 1; }
    g_window_dc.is_window = 1;
    g_window_dc.used = 1;
    g_window_dc.bitmap = g_default_bitmap;
    g_window_dc.font = g_stock[17];
    g_window_dc.brush = g_stock[0];
    g_window_dc.pen = g_stock[7];
    g_window_dc.bk_color = 0xFFFFFF;
    g_window_dc.bk_mode = 2;
}

static Dc *dc_get(uint64_t handle)
{
    gdi_init();
    if (handle == 0 || handle == BEER_GDI_WINDOW_DC) return &g_window_dc;
    if (handle >= DC_BASE && handle < DC_BASE + DC_MAX && g_dcs[handle - DC_BASE].used)
        return &g_dcs[handle - DC_BASE];
    return NULL;
}

/* -------------------------------------------------------------- surfaces */

static void window_surface_ensure(void)
{
    XwaylandWindowState state;
    int w = 1280, h = 720;
    if (xwayland_window_get_state(&state) && state.client_width > 0 && state.client_height > 0) {
        w = state.client_width;
        h = state.client_height;
    }
    if (g_window.bits && g_window.w == w && g_window.h == h) return;
    surface_release(&g_window);
    memset(&g_window, 0, sizeof(g_window));
    surface_alloc(&g_window, w, h, 32, 1);
}

static Surface *dc_surface(Dc *dc)
{
    if (!dc) return NULL;
    if (dc->is_window) {
        window_surface_ensure();
        return g_window.bits ? &g_window : NULL;
    }
    Obj *bmp = obj_get(dc->bitmap);
    if (!bmp || bmp->type != OBJ_BITMAP) bmp = obj_get(g_default_bitmap);
    return bmp && bmp->surface.bits ? &bmp->surface : NULL;
}

/* The clip rectangle of the DC being drawn to (set by dc_begin, under the GDI lock): writes outside it are dropped. */
static const Surface *g_clip_surface;
static int g_clip_l, g_clip_t, g_clip_r, g_clip_b;
/* Starts drawing to a DC: its clip rectangle applies to the surface's pixel writes until dc_end. */
static void dc_begin(const Dc *d, const Surface *s)
{
    g_clip_surface = NULL;
    if (!d || !s || !d->clip_on) return;
    g_clip_surface = s;
    g_clip_l = d->clip_l; g_clip_t = d->clip_t; g_clip_r = d->clip_r; g_clip_b = d->clip_b;
}
static void dc_end(void) { g_clip_surface = NULL; }
static int dc_dx(const Dc *d) { return d ? d->view_x - d->win_x : 0; }
static int dc_dy(const Dc *d) { return d ? d->view_y - d->win_y : 0; }
static int clip_contains(const Surface *d, int x, int y, int w, int h)
{
    return d != g_clip_surface || (x >= g_clip_l && y >= g_clip_t && x + w <= g_clip_r && y + h <= g_clip_b);
}

static uint32_t s_get(const Surface *s, int x, int y)
{
    int row = s->topdown ? y : s->h - 1 - y;
    if (s->bpp == 1) return s->bits[(size_t)row * s->stride + x / 8] & (0x80u >> (x & 7)) ?
                            0x00ffffffu : 0;
    const uint8_t *p = s->bits + (size_t)row * s->stride + (size_t)x * (s->bpp / 8);
    if (s->bpp == 32) return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | 0xFF000000u;
}

static void s_put(Surface *s, int x, int y, uint32_t px)
{
    if (s == g_clip_surface && (x < g_clip_l || y < g_clip_t || x >= g_clip_r || y >= g_clip_b)) return;
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return;
    int row = s->topdown ? y : s->h - 1 - y;
    if (s->bpp == 1) {
        uint8_t *p = s->bits + (size_t)row * s->stride + x / 8;
        uint8_t bit = (uint8_t)(0x80u >> (x & 7));
        if (px & 0x00ffffffu) *p |= bit; else *p &= (uint8_t)~bit;
        return;
    }
    uint8_t *p = s->bits + (size_t)row * s->stride + (size_t)x * (s->bpp / 8);
    p[0] = (uint8_t)px; p[1] = (uint8_t)(px >> 8); p[2] = (uint8_t)(px >> 16);
    if (s->bpp == 32) p[3] = (uint8_t)(px >> 24);
}

static uint32_t from_colorref(uint32_t c)
{
    return ((c >> 16) & 0xff) | (c & 0xff00) | ((c & 0xff) << 16) | 0xFF000000u;
}

static uint32_t to_colorref(uint32_t px)
{
    return ((px >> 16) & 0xff) | (px & 0xff00) | ((px & 0xff) << 16);
}

static void mark_dirty(Dc *dc, const Surface *s)
{
    if (dc) dc->drawn = 1;
    if (dc && dc->is_window && s == &g_window) g_window_dirty = 1;
}

static void fill_rect_px(Surface *s, int x0, int y0, int x1, int y1, uint32_t px)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) s_put(s, x, y, px);
}

/* ------------------------------------------------------------------- DIBs */

typedef struct {
    uint32_t size;
    int32_t width, height;
    uint16_t planes, bit_count;
    uint32_t compression, size_image;
    int32_t x_ppm, y_ppm;
    uint32_t clr_used, clr_important;
} Bih;

/* Decodes a packed DIB (header + palette + pixels) into a 32bpp top-down surface. */
static int decode_dib(const uint8_t *info, const uint8_t *bits_override, Surface *out)
{
    Bih h;
    memcpy(&h, info, sizeof(h));
    if (h.size < 40 || h.planes != 1 || h.width <= 0 || h.height == 0) return 0;
    if (h.compression != 0 && h.compression != 3) return 0;
    int w = h.width, ht = h.height < 0 ? -h.height : h.height;
    int topdown = h.height < 0;
    const uint8_t *palette = info + h.size;
    uint32_t colors = h.bit_count <= 8 ? (h.clr_used ? h.clr_used : 1u << h.bit_count) : 0;
    size_t header_extra = (h.compression == 3 && h.size == 40) ? 12 : 0;
    const uint8_t *bits = bits_override ? bits_override : info + h.size + header_extra + (size_t)colors * 4;
    if (h.bit_count == 16 && h.compression == 0) { /* 5-5-5 */ }
    if (!surface_alloc(out, w, ht, 32, 1)) return 0;
    size_t stride = (((size_t)w * h.bit_count + 31) / 32) * 4;
    for (int y = 0; y < ht; ++y) {
        const uint8_t *row = bits + stride * (size_t)(topdown ? y : ht - 1 - y);
        for (int x = 0; x < w; ++x) {
            uint32_t px = 0xFF000000u;
            switch (h.bit_count) {
            case 32: px = (uint32_t)row[x*4] | (uint32_t)row[x*4+1] << 8 | (uint32_t)row[x*4+2] << 16 |
                          (uint32_t)row[x*4+3] << 24; break;
            case 24: px |= (uint32_t)row[x*3] | (uint32_t)row[x*3+1] << 8 | (uint32_t)row[x*3+2] << 16; break;
            case 16: {
                uint32_t v = row[x*2] | row[x*2+1] << 8;
                uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
                px |= (b << 3 | b >> 2) | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2) << 16; break;
            }
            case 8: { uint32_t i = row[x]; if (i < colors) px |= (uint32_t)palette[i*4] | (uint32_t)palette[i*4+1] << 8 | (uint32_t)palette[i*4+2] << 16; break; }
            case 4: { uint32_t i = (row[x/2] >> ((x & 1) ? 0 : 4)) & 15; if (i < colors) px |= (uint32_t)palette[i*4] | (uint32_t)palette[i*4+1] << 8 | (uint32_t)palette[i*4+2] << 16; break; }
            case 1: { uint32_t i = (row[x/8] >> (7 - (x & 7))) & 1; if (i < colors) px |= (uint32_t)palette[i*4] | (uint32_t)palette[i*4+1] << 8 | (uint32_t)palette[i*4+2] << 16; break; }
            default: surface_release(out); return 0;
            }
            s_put(out, x, y, px);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ blits */

static uint32_t apply_rop(uint32_t rop, uint32_t s, uint32_t d, uint32_t p)
{
    switch (rop) {
    case 0x00CC0020: return s;
    case 0x00EE0086: return s | d;
    case 0x008800C6: return s & d;
    case 0x00660046: return s ^ d;
    case 0x00440328: return s & ~d;
    case 0x00330008: return ~s;
    case 0x001100A6: return ~(s | d);
    case 0x00BB0226: return ~s | d;
    case 0x00C000CA: return s & p;
    case 0x00F00021: return p;
    case 0x00FB0A09: return p | ~s | d;
    case 0x005A0049: return p ^ d;
    case 0x00550009: return ~d;
    case 0x00000042: return 0;
    case 0x00FF0062: return 0xFFFFFFFFu;
    default: return s;
    }
}

/* GetSysColor: the Windows 10 default colours (COLORREF), COLOR_SCROLLBAR (0) .. COLOR_MENUBAR (30). */
static const uint32_t g_sys_colors[31] = {
    0xC8C8C8, 0x000000, 0xD1B499, 0xDBCDBF, 0xF0F0F0, 0xFFFFFF, 0x646464, 0x000000, 0x000000, 0x000000,
    0xB4B4B4, 0xFCF7F4, 0xABABAB, 0xD77800, 0xFFFFFF, 0xF0F0F0, 0xA0A0A0, 0x6D6D6D, 0x000000, 0x000000,
    0xFFFFFF, 0x696969, 0xE3E3E3, 0x000000, 0xE1FFFF, 0xB5B5B5, 0xCC6600, 0xEAD1B9, 0xF2E4D7, 0xFF9933,
    0xF0F0F0,
};
uint32_t beer_gdi_sys_color(int index)
{
    return index >= 0 && index < 31 ? g_sys_colors[index] : 0;
}
static uint32_t brush_pixel(uint64_t hbrush)
{
    Obj *b = obj_get(hbrush);
    if (b && b->type == OBJ_BRUSH) return from_colorref(b->color);
    if (hbrush >= 1 && hbrush <= 31) return from_colorref(g_sys_colors[hbrush - 1]);   /* COLOR_xxx + 1 */
    return 0xFFFFFFFFu;
}

static void blit_generic(Dc *ddc, Surface *d, int dx, int dy, int dw, int dh, const Surface *s, int sx,
                         int sy, int sw, int sh, uint32_t rop)
{
    if (!dw || !dh || (s && (!sw || !sh))) return;
    int adw = dw < 0 ? -dw : dw, adh = dh < 0 ? -dh : dh;
    uint32_t pattern = brush_pixel(ddc ? ddc->brush : 0);
    const int need_src = s != NULL;
    /* Fast path: unscaled 32bpp copy. */
    if (need_src && rop == 0x00CC0020 && adw == sw && adh == sh && dw > 0 && dh > 0 && sw > 0 && sh > 0 &&
        d->bpp == 32 && s->bpp == 32 && d->topdown == s->topdown && sx >= 0 && sy >= 0 &&
        sx + sw <= s->w && sy + sh <= s->h && dx >= 0 && dy >= 0 && dx + dw <= d->w && dy + dh <= d->h &&
        clip_contains(d, dx, dy, dw, dh)) {
        for (int y = 0; y < dh; ++y) {
            int sr = s->topdown ? sy + y : s->h - 1 - (sy + y);
            int dr = d->topdown ? dy + y : d->h - 1 - (dy + y);
            memcpy(d->bits + (size_t)dr * d->stride + (size_t)dx * 4,
                   s->bits + (size_t)sr * s->stride + (size_t)sx * 4, (size_t)dw * 4);
        }
        return;
    }
    for (int j = 0; j < adh; ++j) {
        int y = dy + (dh < 0 ? adh - 1 - j : j);
        if (y < 0 || y >= d->h) continue;
        for (int i = 0; i < adw; ++i) {
            int x = dx + (dw < 0 ? adw - 1 - i : i);
            if (x < 0 || x >= d->w) continue;
            uint32_t sp = 0;
            if (need_src) {
                int fx = (int)(((int64_t)i * (sw < 0 ? -sw : sw)) / adw);
                int fy = (int)(((int64_t)j * (sh < 0 ? -sh : sh)) / adh);
                int px = sx + (sw < 0 ? -fx : fx), py = sy + (sh < 0 ? -fy : fy);
                if (px < 0 || py < 0 || px >= s->w || py >= s->h) continue;
                sp = s_get(s, px, py);
            }
            uint32_t out = apply_rop(rop, sp, s_get(d, x, y), pattern);
            s_put(d, x, y, out | 0xFF000000u);
        }
    }
}

static int do_stretch(uint64_t hdst, int x, int y, int w, int h, uint64_t hsrc, int sx, int sy, int sw, int sh,
                      uint32_t rop)
{
    Dc *dd = dc_get(hdst), *sd = dc_get(hsrc);
    Surface *d = dc_surface(dd);
    if (!d) return 0;
    Surface *s = NULL;
    /* ROPs that do not use a source (PATCOPY, DSTINVERT, BLACKNESS, ...) ignore hsrc. */
    int uses_src = !(rop == 0x00F00021 || rop == 0x005A0049 || rop == 0x00550009 || rop == 0x00000042 ||
                     rop == 0x00FF0062);
    if (uses_src) {
        s = dc_surface(sd);
        if (!s) return 0;
    }
    dc_begin(dd, d);
    blit_generic(dd, d, x + dc_dx(dd), y + dc_dy(dd), w, h, s, sx + dc_dx(sd), sy + dc_dy(sd), sw, sh, rop);
    dc_end();
    mark_dirty(dd, d);
    return 1;
}

/* ------------------------------------------------------------------- text */


static void draw_glyph(Surface *s, int x, int y, const OverlayFont *font, unsigned ch, uint32_t color_px)
{
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t *glyph = font->glyphs + (size_t)(ch - 32) * font->cell_w * font->cell_h;
    for (int row = 0; row < font->cell_h; ++row) {
        int py = y + row;
        if (py < 0 || py >= s->h) continue;
        for (int col = 0; col < font->cell_w; ++col) {
            int px = x + col;
            unsigned a = glyph[row * font->cell_w + col];
            if (!a || px < 0 || px >= s->w) continue;
            uint32_t d = s_get(s, px, py);
            uint32_t out = 0xFF000000u;
            for (int sh = 0; sh <= 16; sh += 8) {
                unsigned dc = (d >> sh) & 0xff, sc = (color_px >> sh) & 0xff;
                out |= (uint32_t)((dc * (255 - a) + sc * a) / 255) << sh;
            }
            s_put(s, px, py, out);
        }
    }
}


#include "win32_gdi_text.inc"

static void draw_text(Dc *dc, Surface *s, int x, int y, const uint16_t *text, int count, uint64_t hfont)
{
    GdiFont *font = gf_for(hfont);
    const int cell_h = font->height;
    int width = gf_width(font, text, count);
    uint32_t align = dc->text_align;
    if ((align & 6) == 6) x -= width / 2;
    else if (align & 2) x -= width;
    if ((align & 24) == 24) y -= font->ascent;                                  /* TA_BASELINE */
    else if (align & 8) y -= cell_h;
    if (dc->bk_mode == 2) fill_rect_px(s, x, y, x + width, y + cell_h, from_colorref(dc->bk_color));
    uint32_t color = from_colorref(dc->text_color);
    gf_draw(font, s, x, y, text, count, color);
    if (gf_underline(hfont)) fill_rect_px(s, x, y + font->ascent + 1, x + width, y + font->ascent + 2, color);
}

static int wlen(const uint16_t *t, int count)
{
    if (count >= 0) return count;
    int n = 0;
    while (t[n]) ++n;
    return n;
}

/* ----------------------------------------------------------- present path */

void beer_gdi_flush_window(void)
{
    LOCK();
    if (g_window_dirty && g_window.bits) {
        static uint8_t *rgba;
        static size_t capacity;
        size_t need = (size_t)g_window.w * g_window.h * 4;
        if (capacity < need) { free(rgba); rgba = malloc(need); capacity = rgba ? need : 0; }
        if (rgba) {
            for (int y = 0; y < g_window.h; ++y)
                for (int x = 0; x < g_window.w; ++x) {
                    uint32_t px = s_get(&g_window, x, y);
                    uint8_t *o = rgba + ((size_t)y * g_window.w + x) * 4;
                    o[0] = (uint8_t)(px >> 16); o[1] = (uint8_t)(px >> 8); o[2] = (uint8_t)px; o[3] = 0xFF;
                }
            xwayland_window_present_rgba8(rgba, g_window.w, g_window.h, g_window.w * 4);
        }
        g_window_dirty = 0;
    }
    UNLOCK();
}

int beer_gdi_window_dirty(void) { return g_window_dirty; }

/* Whether the DC was drawn to since the last call (and clears it). Java2D keeps window DCs from GetDCEx and draws
 * without ReleaseDC, so the window's canvas is presented when its DC was drawn to instead. */
int beer_gdi_dc_take_drawn(uint64_t hdc)
{
    LOCK();
    Dc *d = hdc ? dc_get(hdc) : NULL;
    const int drawn = d && d->drawn;
    if (d) d->drawn = 0;
    UNLOCK();
    return drawn;
}

/* ------------------------------------------------------------- USER32 API */

uint64_t GDI_MS beer_GetWindowDC(uint64_t window) { (void)window; return BEER_GDI_WINDOW_DC; }

static int class_is(const char *class_name, const char *expected)
{
    return class_name && !strcasecmp(class_name, expected);
}

int beer_gdi_paint_standard_control(const char *class_name, const uint16_t *text,
                                    int x, int y, int width, int height)
{
    const int is_static = class_is(class_name, "Static");
    const int is_button = class_is(class_name, "Button");
    if (!is_static && !is_button) return 0;
    if (width <= 0 || height <= 0) return 1;

    static const uint16_t empty[] = {0};
    if (!text || (uintptr_t)text <= 0xffffu) text = empty;

    LOCK();
    Dc *dc = dc_get(BEER_GDI_WINDOW_DC);
    Surface *surface = dc_surface(dc);
    if (dc && surface) {
        const uint32_t face = from_colorref(0xF0F0F0u); /* COLOR_BTNFACE */
        fill_rect_px(surface, x, y, x + width, y + height, face);
        if (is_button) {
            /* A simple native-looking push-button frame. This is deliberately
             * generic USER32 behavior, not dialog- or title-specific drawing. */
            fill_rect_px(surface, x, y, x + width, y + 1, 0xFFFFFFFFu);
            fill_rect_px(surface, x, y, x + 1, y + height, 0xFFFFFFFFu);
            fill_rect_px(surface, x, y + height - 1, x + width, y + height,
                         0xFF606060u);
            fill_rect_px(surface, x + width - 1, y, x + width, y + height,
                         0xFF606060u);
        }

        int count = 0;
        while (text[count] && count < 1023) ++count;
        GdiFont *font = gf_for(dc->font);
        const int cell_h = font->height;
        int text_x = x + (is_button ? (width - gf_width(font, text, count)) / 2 : 0);
        int text_y = y + (height - cell_h) / 2;
        uint32_t saved_background = dc->bk_color;
        int saved_mode = dc->bk_mode;
        dc->bk_color = 0xF0F0F0u;
        dc->bk_mode = 1; /* TRANSPARENT: the control background is already filled. */
        draw_text(dc, surface, text_x, text_y, text, count, dc->font);
        dc->bk_color = saved_background;
        dc->bk_mode = saved_mode;
        mark_dirty(dc, surface);
    }
    UNLOCK();
    if (getenv("BEER_GDI_DIAGNOSTICS"))
        fprintf(stderr, "[GDI] painted %s child control at %d,%d %dx%d\n",
                class_name, x, y, width, height);
    beer_gdi_flush_window();
    return 1;
}

static uint64_t bitmap_from_surface(Surface *s)
{
    uint64_t h = obj_new(OBJ_BITMAP);
    Obj *o = obj_get(h);
    if (!o) { surface_release(s); return 0; }
    o->surface = *s;
    memset(s, 0, sizeof(*s)); /* ownership transferred to the bitmap */
    return h;
}

/* A 13x13 classic check box or radio button cell of OBM_CHECKBOXES. */
static void obm_check_cell(Surface *s, int x0, int y0, int radio, int checked, int pushed, int disabled)
{
    const uint32_t face = from_colorref(pushed || disabled ? 0xF0F0F0 : 0xFFFFFF);
    const uint32_t ink = from_colorref(disabled ? 0xA0A0A0 : 0x333333);
    fill_rect_px(s, x0, y0, x0 + 13, y0 + 13, from_colorref(0xF0F0F0));
    if (radio) {
        for (int y = 0; y < 13; ++y)
            for (int x = 0; x < 13; ++x) {
                const int dx = 2 * x - 12, dy = 2 * y - 12, d = dx * dx + dy * dy;   /* doubled offsets from the centre */
                if (d <= 100) s_put(s, x0 + x, y0 + y, face);
                if (d > 100 && d <= 144) s_put(s, x0 + x, y0 + y, ink);
                if (checked && d <= 24) s_put(s, x0 + x, y0 + y, ink);
            }
        return;
    }
    fill_rect_px(s, x0, y0, x0 + 13, y0 + 13, face);
    fill_rect_px(s, x0, y0, x0 + 13, y0 + 1, ink); fill_rect_px(s, x0, y0 + 12, x0 + 13, y0 + 13, ink);
    fill_rect_px(s, x0, y0, x0 + 1, y0 + 13, ink); fill_rect_px(s, x0 + 12, y0, x0 + 13, y0 + 13, ink);
    if (checked)
        for (int i = 0; i < 7; ++i) {
            const int x = x0 + 3 + i, y = i < 3 ? y0 + 5 + i : y0 + 7 - (i - 2);
            fill_rect_px(s, x, y, x + 1, y + 2, ink);
        }
}
/* System (OEM) bitmaps, LoadBitmap(NULL, OBM_*): the classic check boxes Inno Setup sizes its lists from. */
static uint64_t obm_bitmap(uint32_t id)
{
    Surface s = {0};
    int w = 0, h = 0;
    if (id == 32759) { w = 52; h = 39; }                       /* OBM_CHECKBOXES: 4 x 3 cells of 13 x 13 */
    else if (id == 32760) { w = 13; h = 13; }                  /* OBM_CHECK */
    else return 0;
    if (!surface_alloc(&s, w, h, 32, 1)) return 0;
    fill_rect_px(&s, 0, 0, w, h, from_colorref(0xF0F0F0));
    if (id == 32759) {
        /* columns: unchecked, checked, radio off, radio on; rows: normal, pushed, disabled */
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 4; ++col)
                obm_check_cell(&s, col * 13, row * 13, col >= 2, col & 1, row == 1, row == 2);
    } else {
        for (int i = 0; i < 7; ++i) fill_rect_px(&s, 3 + i, i < 3 ? 5 + i : 7 - (i - 2), 4 + i, (i < 3 ? 5 + i : 7 - (i - 2)) + 2,
                                                 from_colorref(0));
    }
    return bitmap_from_surface(&s);
}
/* A bitmap from a packed DIB (a RT_BITMAP resource: BITMAPINFOHEADER, palette, bits). */
uint64_t beer_gdi_bitmap_from_dib(const uint8_t *dib, uint32_t size)
{
    if (!dib || size < 40) return 0;
    Surface s = {0};
    LOCK();
    gdi_init();
    uint64_t h = decode_dib(dib, NULL, &s) ? bitmap_from_surface(&s) : 0;
    UNLOCK();
    return h;
}
uint64_t GDI_MS beer_LoadBitmapW(uint64_t instance, uint64_t name)
{
    if (!instance && name >= 32734 && name <= 32767) {
        LOCK();
        gdi_init();
        const uint64_t h = obm_bitmap((uint32_t)name);
        UNLOCK();
        return h;
    }
    uint64_t res = beer_resource_find(instance, name, 2 /* RT_BITMAP */, 0);
    uint32_t size = 0;
    const uint8_t *data = res ? beer_resource_data(instance, res, &size) : NULL;
    if (!data || size < 40) return 0;
    Surface s = {0};
    LOCK();
    gdi_init();
    uint64_t h = decode_dib(data, NULL, &s) ? bitmap_from_surface(&s) : 0;
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_LoadBitmapA(uint64_t instance, uint64_t name)
{
    uint16_t wide[256];
    if (name > 0xffff) {
        const char *a = (const char *)(uintptr_t)name;
        size_t i = 0;
        for (; i < 255 && a[i]; ++i) wide[i] = (uint8_t)a[i];
        wide[i] = 0;
        name = (uint64_t)(uintptr_t)wide;
    }
    return beer_LoadBitmapW(instance, name);
}

uint64_t GDI_MS beer_LoadImageW(uint64_t instance, uint64_t name, uint32_t type, int cx, int cy, uint32_t flags)
{
    (void)cx; (void)cy;
    if (type != 0 /* IMAGE_BITMAP */ || (flags & 0x10 /* LR_LOADFROMFILE */)) return 0;
    return beer_LoadBitmapW(instance, name);
}

uint64_t GDI_MS beer_LoadImageA(uint64_t instance, uint64_t name, uint32_t type, int cx, int cy, uint32_t flags)
{
    (void)cx; (void)cy;
    if (type != 0 || (flags & 0x10)) return 0;
    return beer_LoadBitmapA(instance, name);
}

/* True-color readback. Indexed/bitfield conversion is deliberately unsupported,
 * rather than reporting success with uninitialised caller pixels. */
int GDI_MS beer_GetDIBits(uint64_t dc, uint64_t bitmap, uint32_t start, uint32_t lines,
                         void *bits, void *info, uint32_t usage)
{
    if (!info || usage != 0) return 0;
    Bih h;
    memcpy(&h, info, sizeof(h));
    if (h.size < sizeof(h)) return 0;
    LOCK();
    Obj *o = obj_get(bitmap);
    if (!dc_get(dc) || !o || o->type != OBJ_BITMAP) { UNLOCK(); return 0; }
    Surface *s = &o->surface;
    if (!h.bit_count) {
        if (s->bpp == 1) { UNLOCK(); return 0; } /* Indexed format queries need a palette. */
        /* Header-only format query: no palette for these true-color surfaces. */
        h.width = s->w; h.height = s->h;
        h.planes = 1; h.bit_count = (uint16_t)s->bpp;
        h.compression = 0; h.size_image = (uint32_t)(s->stride * s->h);
        h.clr_used = h.clr_important = 0;
        memcpy(info, &h, sizeof(h));
        UNLOCK();
        return h.height;
    }
    if (h.planes != 1 || (h.bit_count != 24 && h.bit_count != 32) || h.compression ||
        h.width != s->w || (h.height != s->h && h.height != -s->h)) {
        UNLOCK(); return 0;
    }
    const size_t stride = ((size_t)s->w * h.bit_count + 31) / 32 * 4;
    h.size_image = (uint32_t)(stride * s->h);
    h.clr_used = h.clr_important = 0;
    if (!bits) {
        memcpy(info, &h, sizeof(h));
        const int height = s->h;
        UNLOCK(); return height;
    }
    if (start >= (uint32_t)s->h || !lines) { UNLOCK(); return 0; }
    if (lines > (uint32_t)s->h - start) lines = (uint32_t)s->h - start;
    for (uint32_t row = 0; row < lines; ++row) {
        int y = h.height < 0 ? (int)(start + row) : s->h - 1 - (int)(start + row);
        uint8_t *dst = (uint8_t *)bits + row * stride;
        memset(dst, 0, stride);
        for (int x = 0; x < s->w; ++x) {
            uint32_t px = s_get(s, x, y);
            uint8_t *p = dst + (size_t)x * (h.bit_count / 8);
            p[0] = (uint8_t)px; p[1] = (uint8_t)(px >> 8); p[2] = (uint8_t)(px >> 16);
            if (h.bit_count == 32) p[3] = (uint8_t)(px >> 24);
        }
    }
    memcpy(info, &h, sizeof(h));
    UNLOCK();
    return (int)lines;
}

int GDI_MS beer_FillRect(uint64_t dc, const int32_t *rect, uint64_t brush)
{
    if (!rect) return 0;
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    if (s) {
        const int dx = dc_dx(d), dy = dc_dy(d);
        dc_begin(d, s);
        fill_rect_px(s, rect[0] + dx, rect[1] + dy, rect[2] + dx, rect[3] + dy, brush_pixel(brush));
        dc_end();
        mark_dirty(d, s);
    }
    UNLOCK();
    return s != NULL;
}

/* One line of DrawText: returns the pixel width; draws only when `draw`. */
static int draw_text_block(Dc *d, Surface *s, int32_t *rect, const uint16_t *text, int n, uint32_t format,
                           int draw, int *out_width)
{
    uint64_t hfont = d->font;
    GdiFont *font = gf_for(hfont);
    const int cell_h = font->height;
    int box_w = rect[2] - rect[0];
    uint16_t clean[1024];
    int m = 0;
    for (int i = 0; i < n && m < 1023; ++i) {
        if (!(format & 0x800) && text[i] == '&' && i + 1 < n) { ++i; }   /* DT_NOPREFIX off: drop '&' */
        clean[m++] = text[i];
    }
    /* Split into lines. */
    int line_start[256], line_len[256], lines = 0;
    int start = 0, last_space = -1;
    const int wrap = (format & 0x10) && !(format & 0x20) && box_w > 0;   /* DT_WORDBREAK without DT_SINGLELINE */
    for (int i = 0; i <= m && lines < 255; ++i) {
        int is_break = i == m || (!(format & 0x20) && clean[i] == '\n');
        if (!is_break && wrap && gf_width(font, clean + start, i - start + 1) > box_w && i > start) {
            /* Too wide: break at the last space on the line (the space is dropped), else inside the word. */
            const int cut = last_space > start ? last_space : i;
            line_start[lines] = start; line_len[lines] = cut - start; ++lines;
            start = last_space > start ? last_space + 1 : i;
            last_space = -1;
            if (lines >= 255) break;
        }
        if (is_break) {
            int len = i - start;
            if (len > 0 && clean[start + len - 1] == '\r') --len;
            line_start[lines] = start; line_len[lines] = len; ++lines;
            start = i + 1;
            last_space = -1;
        } else if (clean[i] == ' ') last_space = i;
    }
    if (!lines) { line_start[0] = 0; line_len[0] = 0; lines = 1; }
    int total_h = lines * cell_h, max_w = 0;
    for (int l = 0; l < lines; ++l)
        if (gf_width(font, clean + line_start[l], line_len[l]) > max_w)
            max_w = gf_width(font, clean + line_start[l], line_len[l]);
    if (out_width) *out_width = max_w;
    if (!draw) return total_h;
    int y = rect[1];
    if (format & 8) y = rect[3] - total_h;
    else if (format & 4) y = rect[1] + (rect[3] - rect[1] - total_h) / 2;
    uint32_t saved_align = d->text_align;
    d->text_align = 0;
    for (int l = 0; l < lines; ++l, y += cell_h) {
        int w = gf_width(font, clean + line_start[l], line_len[l]);
        int x = rect[0];
        if (format & 1) x = rect[0] + (box_w - w) / 2;
        else if (format & 2) x = rect[2] - w;
        draw_text(d, s, x, y, clean + line_start[l], line_len[l], hfont);
    }
    d->text_align = saved_align;
    return total_h;
}

int GDI_MS beer_DrawTextW(uint64_t dc, const uint16_t *text, int count, int32_t *rect, uint32_t format)
{
    if (!text || !rect) return 0;
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    int height = 0;
    if (d && s) {
        int n = wlen(text, count), width = 0;
        if (format & 0x400) { /* DT_CALCRECT */
            height = draw_text_block(d, s, rect, text, n, format, 0, &width);
            if (getenv("BEER_GDI_DIAGNOSTICS")) {
                Obj *fo = obj_get(d->font);
                int32_t lf_height = 0;
                if (fo && fo->type == OBJ_FONT) memcpy(&lf_height, fo->logfont, 4);
                GdiFont *gf = gf_for(d->font);
                char face_name[33] = {0};
                if (fo && fo->type == OBJ_FONT)
                    for (int k = 0; k < 32; ++k) { uint16_t ch = 0; memcpy(&ch, fo->logfont + 28 + 2 * k, 2);
                        if (!ch) break; face_name[k] = ch < 128 ? (char)ch : '?'; }
                fprintf(stderr, "[GDI] DrawText CALCRECT dc=0x%llx font=0x%llx '%s' lfHeight=%d em=%d h=%d n=%d fmt=0x%x -> %dx%d\n",
                        (unsigned long long)dc, (unsigned long long)d->font, face_name, lf_height, gf->em, gf->height, n,
                        format, width, height);
            }
            rect[3] = rect[1] + height;
            if (!((format & 0x10) && rect[2] - rect[0] > 0 && width > rect[2] - rect[0])) rect[2] = rect[0] + width;
        } else {
            int32_t device[4] = { rect[0] + dc_dx(d), rect[1] + dc_dy(d), rect[2] + dc_dx(d), rect[3] + dc_dy(d) };
            if (getenv("BEER_GDI_TEXT_TRACE") && n >= 3 && text[0] == (uint16_t)getenv("BEER_GDI_TEXT_TRACE")[0] &&
                text[1] == (uint16_t)getenv("BEER_GDI_TEXT_TRACE")[1])
                fprintf(stderr, "[GDI] DrawText dc=0x%llx rect=%d,%d-%d,%d origin=%d,%d clip=%d:%d,%d-%d,%d surface=%dx%d\n",
                        (unsigned long long)dc, rect[0], rect[1], rect[2], rect[3], dc_dx(d), dc_dy(d), d->clip_on,
                        d->clip_l, d->clip_t, d->clip_r, d->clip_b, s->w, s->h);
            dc_begin(d, s);
            height = draw_text_block(d, s, device, text, n, format, 1, &width);
            dc_end();
            mark_dirty(d, s);
        }
    }
    UNLOCK();
    return height;
}

int GDI_MS beer_DrawTextA(uint64_t dc, const char *text, int count, int32_t *rect, uint32_t format)
{
    uint16_t wide[1024];
    if (!text) return 0;
    int n = 0;
    while (n < 1023 && (count < 0 ? text[n] : n < count)) { wide[n] = (uint8_t)text[n]; ++n; }
    wide[n] = 0;
    return beer_DrawTextW(dc, wide, n, rect, format);
}

/* Direct access to the pixels a DC draws into (GDI+ renders into DCs). Bits are bottom-up unless *topdown;
 * *bpp is 32 or 24. The pointer stays valid until the DC's bitmap changes. Returns 0 for a DC without pixels. */
int beer_gdi_dc_surface(uint64_t dc, uint8_t **bits, int *width, int *height, int *stride, int *bpp, int *topdown)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    const int ok = s && s->bits;
    if (ok) {
        *bits = s->bits; *width = s->w; *height = s->h; *stride = s->stride; *bpp = s->bpp; *topdown = s->topdown;
        if (d) d->drawn = 1;
        if (d && d->is_window) g_window_dirty = 1;
    }
    UNLOCK();
    return ok;
}

/* For UpdateLayeredWindow: copies a width x height block at (src_x, src_y) of the bitmap selected into dc as
 * top-down 0xAARRGGBB pixels (memory order B, G, R, A, as a 32 bpp DIB holds them); pixels outside the bitmap are
 * transparent black. *has_alpha is 1 for a 32 bpp source, whose fourth byte is (premultiplied) alpha. */
int beer_gdi_read_dc_argb(uint64_t dc, int src_x, int src_y, int width, int height, uint32_t *out, int *has_alpha)
{
    if (!out || width <= 0 || height <= 0) return 0;
    LOCK();
    Surface *s = dc_surface(dc_get(dc));
    if (!s || !s->bits) { UNLOCK(); return 0; }
    if (has_alpha) *has_alpha = s->bpp == 32;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const int sx = src_x + x, sy = src_y + y;
            uint32_t px = 0;
            if (sx >= 0 && sy >= 0 && sx < s->w && sy < s->h) {
                px = s_get(s, sx, sy);
                if (s->bpp != 32) px |= 0xFF000000u;
            }
            out[(size_t)y * (size_t)width + (size_t)x] = px;
        }
    UNLOCK();
    return 1;
}

/* -------------------------------------------------------------- GDI32 API */

uint64_t GDI_MS beer_GetStockObject(int index)
{
    LOCK();
    gdi_init();
    uint64_t h = index >= 0 && index < 20 ? g_stock[index] : 0;
    if (index == 15) h = 0;
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_CreateCompatibleDC(uint64_t dc)
{
    (void)dc;
    LOCK();
    gdi_init();
    uint64_t h = 0;
    for (int i = 0; i < DC_MAX; ++i)
        if (!g_dcs[i].used) {
            memset(&g_dcs[i], 0, sizeof(g_dcs[i]));
            g_dcs[i].used = 1;
            g_dcs[i].bitmap = g_default_bitmap;
            g_dcs[i].font = g_stock[17];
            g_dcs[i].brush = g_stock[0];
            g_dcs[i].pen = g_stock[7];
            g_dcs[i].bk_color = 0xFFFFFF;
            g_dcs[i].bk_mode = 2;
            h = DC_BASE + (uint64_t)i;
            break;
        }
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_CreateCompatibleBitmap(uint64_t dc, int width, int height)
{
    (void)dc;
    Surface s = {0};
    if (!surface_alloc(&s, width, height, 32, 1)) return 0;
    LOCK();
    gdi_init();
    uint64_t h = bitmap_from_surface(&s);
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_CreateBitmap(int width, int height, uint32_t planes, uint32_t bits, const void *data)
{
    if (planes != 1 || (bits != 1 && bits != 24 && bits != 32)) return 0;
    Surface s = {0};
    if (!surface_alloc(&s, width, height, (int)bits, 1)) return 0;
    /* CreateBitmap input scanlines are WORD aligned, unlike DIB scanlines. */
    if (data) {
        size_t source_stride = ((size_t)width * bits + 15) / 16 * 2;
        for (int y = 0; y < height; ++y)
            memcpy(s.bits + (size_t)y * s.stride, (const uint8_t *)data + (size_t)y * source_stride,
                   ((size_t)width * bits + 7) / 8);
    }
    LOCK();
    gdi_init();
    uint64_t h = bitmap_from_surface(&s);
    UNLOCK();
    return h;
}

static int surface_clone(const Surface *source, Surface *out)
{
    if (!surface_alloc(out, source->w, source->h, source->bpp, source->topdown)) return 0;
    memcpy(out->bits, source->bits, (size_t)source->stride * source->h);
    return 1;
}

/* Native Win64 ICONINFO (the PE32 pointer-bearing layout is not forwarded). */
typedef struct {
    uint32_t icon, x, y, padding;
    uint64_t mask, color;
} BeerIconInfo;
_Static_assert(sizeof(BeerIconInfo) == 32, "Win64 ICONINFO layout");

uint64_t GDI_MS beer_CreateIconIndirect(const void *info)
{
    if (!info) return 0;
    BeerIconInfo i;
    memcpy(&i, info, sizeof(i));
    LOCK();
    Obj *mask = obj_get(i.mask), *color = obj_get(i.color);
    if (!mask || mask->type != OBJ_BITMAP || mask->surface.bpp != 1 ||
        (i.color && (!color || color->type != OBJ_BITMAP ||
         (color->surface.bpp != 24 && color->surface.bpp != 32) ||
         color->surface.w != mask->surface.w || color->surface.h != mask->surface.h)) ||
        (!i.color && (mask->surface.h & 1))) { UNLOCK(); return 0; }
    uint64_t handle = obj_new(OBJ_ICON);
    Obj *icon = obj_get(handle);
    if (!icon) { UNLOCK(); return 0; }
    if (!surface_clone(&mask->surface, &icon->icon_mask) ||
        (color && !surface_clone(&color->surface, &icon->surface))) {
        obj_free(handle); UNLOCK(); return 0;
    }
    icon->icon_flag = !!i.icon;
    icon->hotspot_x = i.icon ? (uint32_t)mask->surface.w / 2 : i.x;
    icon->hotspot_y = i.icon ? (uint32_t)mask->surface.h / (i.color ? 2 : 4) : i.y;
    UNLOCK();
    return handle;
}

int GDI_MS beer_GetIconInfo(uint64_t handle, void *info)
{
    if (!info) return 0;
    LOCK();
    Obj *icon = obj_get(handle);
    if (!icon || icon->type != OBJ_ICON) { UNLOCK(); return 0; }
    Surface mask = {0}, color = {0};
    if (!surface_clone(&icon->icon_mask, &mask) ||
        (icon->surface.bits && !surface_clone(&icon->surface, &color))) {
        surface_release(&mask); surface_release(&color); UNLOCK(); return 0;
    }
    BeerIconInfo i = { icon->icon_flag, icon->hotspot_x, icon->hotspot_y, 0, 0, 0 };
    i.mask = bitmap_from_surface(&mask);
    if (color.bits) i.color = bitmap_from_surface(&color);
    if (!i.mask || (icon->surface.bits && !i.color)) {
        if (i.mask) obj_free(i.mask);
        if (i.color) obj_free(i.color);
        UNLOCK(); return 0;
    }
    memcpy(info, &i, sizeof(i));
    UNLOCK();
    return 1;
}

int GDI_MS beer_DestroyIcon(uint64_t handle)
{
    LOCK();
    Obj *o = obj_get(handle);
    int ok = o && o->type == OBJ_ICON;
    if (ok) obj_free(handle);
    UNLOCK();
    return ok;
}

/* Built-in IDB_VIEW_SMALL_COLOR strip. Only this system list is implemented;
 * its handle is unique even if the caller destroys it before its toolbar. */
#define VIEW_ICON_COUNT 13
static uint64_t view_lists[1024];
static uint64_t next_view_list = 0xe1600000;

static uint64_t *view_list_slot(uint64_t handle)
{
    for (size_t i = 0; i < sizeof(view_lists) / sizeof(*view_lists); ++i)
        if (view_lists[i] == handle) return &view_lists[i];
    return NULL;
}

uint64_t beer_gdi_create_view_imagelist(void)
{
    LOCK();
    uint64_t *slot = view_list_slot(0);
    uint64_t list = slot ? (*slot = ++next_view_list) : 0;
    UNLOCK();
    return list;
}

int GDI_MS beer_ImageList_Destroy(uint64_t list)
{
    LOCK();
    uint64_t *slot = list ? view_list_slot(list) : NULL;
    if (slot) *slot = 0;
    UNLOCK();
    return slot != NULL;
}

int GDI_MS beer_ImageList_GetImageCount(uint64_t list)
{
    LOCK();
    int count = list && view_list_slot(list) ? VIEW_ICON_COUNT : 0;
    UNLOCK();
    return count;
}

/* Original pixel glyphs: list layouts, sort keys, folder/up, network and menu. */
static const uint16_t view_glyphs[VIEW_ICON_COUNT][12] = {
    {0,0,0x73b,0x73b,0x73b,0,0,0x73b,0x73b,0x73b},
    {0,0xaaa,0xaaa,0,0xaaa,0xaaa,0,0xaaa,0xaaa},
    {0,0x9fe,0,0,0x9fe,0,0,0x9fe,0,0,0x9fe},
    {0,0xfff,0x888,0x888,0xfff,0x888,0x888,0xfff,0x888,0x888,0xfff},
    {0,0x600,0x900,0xf00,0x900,0x900,0,0x020,0x070,0x0f8,0x020},
    {0,0x200,0x600,0x200,0x200,0x700,0,0x020,0x070,0x0f8,0x020},
    {0,0xf80,0xa80,0xf80,0x880,0xf80,0,0x020,0x070,0x0f8,0x020},
    {0,0xf80,0x200,0x200,0x200,0x200,0,0x020,0x070,0x0f8,0x020},
    {0,0x780,0x7fe,0x7fe,0x7de,0x78e,0x706,0x7de,0x7de,0x7fe,0x7fe},
    {0,0xf0f,0x909,0x909,0xf0f,0x606,0x3fc,0x060,0x0f0},
    {0,0xf0f,0x909,0x909,0xf0f,0x606,0x090,0x060,0x090},
    {0,0x780,0x7fe,0x7fe,0x7de,0x7de,0x70e,0x7de,0x7de,0x7fe,0x7fe},
    {0,0xfff,0x801,0xbf1,0x801,0xbf1,0x801,0x875,0x821,0x801,0xfff},
};

uint64_t GDI_MS beer_ImageList_GetIcon(uint64_t list, int index, uint32_t flags)
{
    if (index < 0 || index >= VIEW_ICON_COUNT || (flags & ~1u) ||
        !beer_ImageList_GetImageCount(list)) return 0;
    uint32_t pixels[16 * 16] = {0};
    uint8_t mask[16 * 2];
    memset(mask, 0xff, sizeof(mask));
    const uint32_t ink = index == 8 || index == 11 ? 0xffbd821e : 0xff325e83;
    for (int y = 0; y < 12; ++y) {
        for (int x = 0; x < 12; ++x) {
            if (!(view_glyphs[index][y] & (0x800u >> x))) continue;
            const int px = x + 2, py = y + 2;
            pixels[py * 16 + px] = ink;
            mask[py * 2 + px / 8] &= (uint8_t)~(0x80u >> (px & 7));
        }
    }
    BeerIconInfo info = { .icon = 1 };
    info.mask = beer_CreateBitmap(16, 16, 1, 1, mask);
    info.color = beer_CreateBitmap(16, 16, 1, 32, pixels);
    uint64_t icon = info.mask && info.color ? beer_CreateIconIndirect(&info) : 0;
    if (info.mask) beer_DeleteObject(info.mask);
    if (info.color) beer_DeleteObject(info.color);
    return icon;
}

static uint64_t create_dib_section(const void *info, void **bits, int low32)
{
    if (bits) *bits = NULL;
    if (!info) { errno = EINVAL; return 0; }
    Bih h;
    memcpy(&h, info, sizeof(h));
    if (h.size < 40 || h.height == INT_MIN ||
        (h.bit_count != 32 && h.bit_count != 24) || (h.compression != 0 && h.compression != 3)) {
        errno = EINVAL;
        return 0;
    }
    if (low32 && h.compression == 3) {
        uint32_t masks[3];
        memcpy(masks, (const uint8_t *)info + 40, sizeof(masks));
        if (masks[0] != 0xff0000 || masks[1] != 0xff00 || masks[2] != 0xff) {
            errno = ENOTSUP; return 0;
        }
    }
    Surface s = {0};
    int height = h.height < 0 ? -h.height : h.height;
    if (low32) {
        if (h.planes != 1 || h.width <= 0 || h.width > 16384 || height <= 0 || height > 16384) {
            errno = EINVAL; return 0;
        }
        s.w = h.width; s.h = height; s.bpp = h.bit_count; s.topdown = h.height < 0;
        s.stride = ((s.w * s.bpp + 31) / 32) * 4;
        size_t bytes = (size_t)s.stride * (size_t)s.h;
        void *pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
        if (pixels == MAP_FAILED) return 0;
        if ((uintptr_t)pixels + bytes > 0x80000000ull) {
            munmap(pixels, bytes); errno = ENOMEM; return 0;
        }
        s.bits = pixels;
        s.mapping_len = bytes;
    } else if (!surface_alloc(&s, h.width, height, h.bit_count, h.height < 0)) return 0;
    s.is_dib = 1;
    void *pixels = s.bits;
    LOCK();
    gdi_init();
    uint64_t handle = bitmap_from_surface(&s);
    UNLOCK();
    if (!handle) errno = ENOMEM;
    if (handle && bits) *bits = pixels;
    return handle;
}

uint64_t GDI_MS beer_CreateDIBSection(uint64_t dc, const void *info, uint32_t usage, void **bits,
                                      uint64_t section, uint32_t offset)
{
    (void)dc; (void)usage; (void)section; (void)offset;
    return create_dib_section(info, bits, 0);
}

/* Internal PE32 path: same live bitmap storage, different allocator/owner.
 * Section-backed DIBs and palette-index input are not supported here. */
uint64_t beer_gdi_create_dib_section_low32(const void *info, void **bits)
{
    return create_dib_section(info, bits, 1);
}

uint32_t GDI_MS beer_GetDIBColorTable(uint64_t dc, uint32_t first, uint32_t count, void *colors)
{
    (void)first; (void)count; (void)colors;
    LOCK();
    Surface *s = dc_surface(dc_get(dc));
    /* All DIB sections currently supported by this backend are true-color
     * 24/32bpp, which have no RGBQUAD color table. Never fabricate entries or
     * overwrite the caller's buffer. Indexed DIB creation remains unsupported. */
    if (!s || !s->is_dib) errno = EINVAL;
    UNLOCK();
    return 0;
}

int GDI_MS beer_DeleteDC(uint64_t dc)
{
    LOCK();
    int ok = 0;
    if (dc >= DC_BASE && dc < DC_BASE + DC_MAX && g_dcs[dc - DC_BASE].used) {
        g_dcs[dc - DC_BASE].used = 0;
        ok = 1;
    }
    UNLOCK();
    return ok;
}

int GDI_MS beer_DeleteObject(uint64_t object)
{
    LOCK();
    Obj *o = obj_get(object);
    int ok = 0;
    if (o && o->type != OBJ_ICON) {
        ok = 1;
        if (!o->stock) obj_free(object);
    }
    UNLOCK();
    return ok;
}

uint64_t GDI_MS beer_SelectObject(uint64_t dc, uint64_t object)
{
    LOCK();
    Dc *d = dc_get(dc);
    Obj *o = obj_get(object);
    uint64_t previous = 0;
    if (d && o) {
        switch (o->type) {
        case OBJ_BITMAP:
            if (!d->is_window) { previous = d->bitmap; d->bitmap = object; }
            break;
        case OBJ_FONT: previous = d->font; d->font = object; break;
        case OBJ_BRUSH: previous = d->brush; d->brush = object; break;
        case OBJ_PEN: previous = d->pen; d->pen = object; break;
        }
    }
    UNLOCK();
    return previous;
}

int GDI_MS beer_GetObjectW(uint64_t object, int size, void *out)
{
    LOCK();
    Obj *o = obj_get(object);
    int written = 0;
    if (o && !out) {
        written = o->type == OBJ_BITMAP ? (o->surface.is_dib ? 96 : 32) : o->type == OBJ_FONT ? 92 :
                  o->type == OBJ_BRUSH ? 16 : o->type == OBJ_PEN ? 16 : 0;
    } else if (o) {
        uint8_t tmp[96] = {0};
        int full = 0;
        if (o->type == OBJ_BITMAP) {
            const Surface *s = &o->surface;
            int32_t v[4] = { 0, s->w, s->h, s->stride };
            uint16_t planes = 1, bpp = (uint16_t)s->bpp;
            memcpy(tmp, v, 16);
            memcpy(tmp + 16, &planes, 2);
            memcpy(tmp + 18, &bpp, 2);
            uint64_t bits = s->is_dib ? (uint64_t)(uintptr_t)s->bits : 0;
            memcpy(tmp + 24, &bits, 8);
            full = 32;
            if (s->is_dib) {
                Bih h = { 40, s->w, s->topdown ? -s->h : s->h, 1, (uint16_t)s->bpp, 0, (uint32_t)(s->stride * s->h),
                          0, 0, 0, 0 };
                memcpy(tmp + 32, &h, 40);
                full = 96;
            }
        } else if (o->type == OBJ_FONT) {
            memcpy(tmp, o->logfont, 92);
            full = 92;
        } else if (o->type == OBJ_BRUSH) {
            uint32_t v[2] = { (uint32_t)o->style, o->color };
            memcpy(tmp, v, 8);
            full = 16;
        } else if (o->type == OBJ_PEN) {
            uint32_t v[4] = { (uint32_t)o->style, (uint32_t)o->width, 0, o->color };
            memcpy(tmp, v, 16);
            full = 16;
        }
        written = size < full ? size : full;
        if (o->type == OBJ_BITMAP && size < 32) written = 0;
        if (written > 0) memcpy(out, tmp, (size_t)written);
    }
    UNLOCK();
    return written;
}

uint32_t GDI_MS beer_GetObjectType(uint64_t object)
{
    LOCK();
    Obj *o = obj_get(object);
    uint32_t t = 0;
    if (o) t = o->type == OBJ_PEN ? 1 : o->type == OBJ_BRUSH ? 2 : o->type == OBJ_BITMAP ? 7 :
               o->type == OBJ_REGION ? 8 : o->type == OBJ_FONT ? 6 : 0;
    else if (object == BEER_GDI_WINDOW_DC || (object >= DC_BASE && object < DC_BASE + DC_MAX)) t = 3;
    UNLOCK();
    return t;
}

int GDI_MS beer_GetDeviceCaps(uint64_t dc, int index)
{
    (void)dc;
    int sw = 1920, sh = 1080;
    xwayland_get_screen_size(&sw, &sh);
    switch (index) {
    case 0: return 0x0400;                 /* DRIVERVERSION */
    case 2: return 1;                      /* TECHNOLOGY: DT_RASDISPLAY */
    case 4: return sw * 254 / 960;         /* HORZSIZE (mm at 96 dpi) */
    case 6: return sh * 254 / 960;         /* VERTSIZE */
    case 8: return sw;                     /* HORZRES */
    case 10: return sh;                    /* VERTRES */
    case 12: return 32;                    /* BITSPIXEL */
    case 14: return 1;                     /* PLANES */
    case 16: return -1;                    /* NUMBRUSHES */
    case 18: return -1;                    /* NUMPENS */
    case 22: return 0;                     /* NUMFONTS */
    case 24: return -1;                    /* NUMCOLORS */
    case 38: return 0x7e99;                /* RASTERCAPS */
    case 40: case 42: return 36;           /* ASPECTX / ASPECTY */
    case 44: return 51;                    /* ASPECTXY */
    case 88: case 90: return 96;           /* LOGPIXELSX / LOGPIXELSY */
    case 104: return 0;                    /* SIZEPALETTE */
    case 108: return 24;                   /* COLORRES */
    case 110: return sw;                   /* PHYSICALWIDTH */
    case 111: return sh;                   /* PHYSICALHEIGHT */
    case 114: case 115: return 1000;       /* SCALINGFACTORX/Y */
    case 116: { int hz = 60; return hz; }  /* VREFRESH */
    default: return 0;
    }
}

uint64_t GDI_MS beer_CreateFontW(int height, int width, int escapement, int orientation, int weight,
                                 uint32_t italic, uint32_t underline, uint32_t strike, uint32_t charset,
                                 uint32_t out_precision, uint32_t clip_precision, uint32_t quality,
                                 uint32_t pitch_family, const uint16_t *face)
{
    (void)escapement; (void)orientation; (void)out_precision; (void)clip_precision; (void)quality;
    (void)pitch_family;
    LOCK();
    gdi_init();
    uint64_t h = make_font(height, width, weight, (int)italic, (int)underline, (int)strike, (int)charset, face);
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_CreateFontA(int height, int width, int escapement, int orientation, int weight,
                                 uint32_t italic, uint32_t underline, uint32_t strike, uint32_t charset,
                                 uint32_t out_precision, uint32_t clip_precision, uint32_t quality,
                                 uint32_t pitch_family, const char *face)
{
    uint16_t wide[32] = {0};
    for (int i = 0; face && i < 31 && face[i]; ++i) wide[i] = (uint8_t)face[i];
    return beer_CreateFontW(height, width, escapement, orientation, weight, italic, underline, strike,
                            charset, out_precision, clip_precision, quality, pitch_family, wide);
}

uint64_t GDI_MS beer_CreateFontIndirectW(const uint8_t *lf)
{
    if (!lf) return 0;
    int32_t v[5];
    memcpy(v, lf, 20);
    uint16_t face[32];
    memcpy(face, lf + 28, 64);
    face[31] = 0;
    return beer_CreateFontW(v[0], v[1], v[2], v[3], v[4], lf[20], lf[21], lf[22], lf[23], 0, 0, 0, 0, face);
}

uint64_t GDI_MS beer_CreateSolidBrush(uint32_t color)
{
    LOCK();
    gdi_init();
    uint64_t h = make_brush(color, 0);
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_CreatePen(int style, int width, uint32_t color)
{
    LOCK();
    gdi_init();
    uint64_t h = make_pen(color, style, width);
    UNLOCK();
    return h;
}

#define DC_SETTER(NAME, FIELD, TYPE) \
    TYPE GDI_MS NAME(uint64_t dc, TYPE value) \
    { \
        LOCK(); \
        Dc *d = dc_get(dc); \
        TYPE previous = d ? (TYPE)d->FIELD : 0; \
        if (d) d->FIELD = value; \
        UNLOCK(); \
        return previous; \
    }

DC_SETTER(beer_SetBkColor, bk_color, uint32_t)
DC_SETTER(beer_SetTextColor, text_color, uint32_t)
DC_SETTER(beer_SetTextAlign, text_align, uint32_t)

int GDI_MS beer_SetBkMode(uint64_t dc, int mode)
{
    LOCK();
    Dc *d = dc_get(dc);
    int previous = d ? d->bk_mode : 0;
    if (d) d->bk_mode = mode;
    UNLOCK();
    return previous;
}

uint32_t GDI_MS beer_GetBkColor(uint64_t dc)
{
    LOCK();
    Dc *d = dc_get(dc);
    uint32_t c = d ? d->bk_color : 0;
    UNLOCK();
    return c;
}

uint32_t GDI_MS beer_GetTextColor(uint64_t dc)
{
    LOCK();
    Dc *d = dc_get(dc);
    uint32_t c = d ? d->text_color : 0;
    UNLOCK();
    return c;
}

int GDI_MS beer_GetTextExtentPoint32W(uint64_t dc, const uint16_t *text, int count, int32_t *size)
{
    if (!size) return 0;
    LOCK();
    Dc *d = dc_get(dc);
    GdiFont *font = gf_for(d ? d->font : 0);
    size[0] = text ? gf_width(font, text, wlen(text, count)) : 0;
    size[1] = font->height;
    UNLOCK();
    return 1;
}

int GDI_MS beer_GetTextExtentPoint32A(uint64_t dc, const char *text, int count, int32_t *size)
{
    if (!size) return 0;
    int n = 0;
    while (text && (count < 0 ? text[n] : n < count)) ++n;
    uint16_t wide[1024];
    if (n > 1023) n = 1023;
    for (int i = 0; i < n; ++i) wide[i] = (uint8_t)text[i];
    LOCK();
    Dc *d = dc_get(dc);
    GdiFont *font = gf_for(d ? d->font : 0);
    size[0] = gf_width(font, wide, n);
    size[1] = font->height;
    UNLOCK();
    return 1;
}

int GDI_MS beer_GetTextMetricsW(uint64_t dc, uint8_t *metrics)
{
    if (!metrics) return 0;
    LOCK();
    Dc *d = dc_get(dc);
    GdiFont *font = gf_for(d ? d->font : 0);
    Obj *o = obj_get(d ? d->font : 0);
    int32_t weight = 400;
    if (o && o->type == OBJ_FONT) memcpy(&weight, o->logfont + 16, 4);
    if (!weight) weight = 400;
    const int em = font->em < 0 ? font->height * 4 / 5 : font->em;
    /* tmHeight, tmAscent, tmDescent, tmInternalLeading, tmExternalLeading, tmAveCharWidth, tmMaxCharWidth, tmWeight,
     * tmOverhang, tmDigitizedAspectX/Y */
    int32_t v[11] = { font->height, font->ascent, font->descent, font->height > em ? font->height - em : 0, 0,
                      font->avg_width, font->max_width, weight, 0, 96, 96 };
    memset(metrics, 0, 60);
    memcpy(metrics, v, 44);
    uint16_t chars[4] = { 32, 0xfffc, '?', ' ' };
    memcpy(metrics + 44, chars, 8);
    if (o && o->type == OBJ_FONT) { metrics[52] = o->logfont[20]; metrics[53] = o->logfont[21]; metrics[54] = o->logfont[22]; }
    /* tmPitchAndFamily: TMPF_FIXED_PITCH (1) is set for a variable-pitch font; TMPF_VECTOR | TMPF_TRUETYPE */
    metrics[55] = (uint8_t)((font->fixed ? 0 : 1) | (font->overlay ? 0 : 6) | (font->fixed ? 0x30 : 0x20));
    metrics[56] = o && o->type == OBJ_FONT ? o->logfont[23] : 0;                  /* tmCharSet */
    UNLOCK();
    return 1;
}

int GDI_MS beer_TextOutW(uint64_t dc, int x, int y, const uint16_t *text, int count)
{
    if (!text) return 0;
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    if (d && s) {
        dc_begin(d, s);
        draw_text(d, s, x + dc_dx(d), y + dc_dy(d), text, wlen(text, count), d->font);
        dc_end();
        mark_dirty(d, s);
    }
    UNLOCK();
    return s != NULL;
}

int GDI_MS beer_TextOutA(uint64_t dc, int x, int y, const char *text, int count)
{
    uint16_t wide[1024];
    if (!text) return 0;
    int n = 0;
    while (n < 1023 && (count < 0 ? text[n] : n < count)) { wide[n] = (uint8_t)text[n]; ++n; }
    return beer_TextOutW(dc, x, y, wide, n);
}

int GDI_MS beer_ExtTextOutW(uint64_t dc, int x, int y, uint32_t options, const int32_t *rect,
                            const uint16_t *text, uint32_t count, const int *dx)
{
    (void)dx;
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    if (d && s) {
        const int ox = dc_dx(d), oy = dc_dy(d);
        dc_begin(d, s);
        if ((options & 2 /* ETO_OPAQUE */) && rect)
            fill_rect_px(s, rect[0] + ox, rect[1] + oy, rect[2] + ox, rect[3] + oy, from_colorref(d->bk_color));
        if (text && count) {
            int saved = d->bk_mode;
            if (options & 2) d->bk_mode = 1;
            draw_text(d, s, x + ox, y + oy, text, (int)count, d->font);
            d->bk_mode = saved;
        }
        dc_end();
        mark_dirty(d, s);
    }
    UNLOCK();
    return s != NULL;
}

int GDI_MS beer_BitBlt(uint64_t dst, int x, int y, int w, int h, uint64_t src, int sx, int sy, uint32_t rop)
{
    LOCK();
    int ok = do_stretch(dst, x, y, w, h, src, sx, sy, w, h, rop);
    UNLOCK();
    return ok;
}

int GDI_MS beer_StretchBlt(uint64_t dst, int x, int y, int w, int h, uint64_t src, int sx, int sy, int sw, int sh,
                           uint32_t rop)
{
    LOCK();
    int ok = do_stretch(dst, x, y, w, h, src, sx, sy, sw, sh, rop);
    UNLOCK();
    return ok;
}

int GDI_MS beer_PatBlt(uint64_t dc, int x, int y, int w, int h, uint32_t rop)
{
    LOCK();
    int ok = do_stretch(dc, x, y, w, h, 0, 0, 0, w, h, rop);
    UNLOCK();
    return ok;
}

int GDI_MS beer_Rectangle(uint64_t dc, int left, int top, int right, int bottom)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    if (d && s) {
        Obj *brush = obj_get(d->brush), *pen = obj_get(d->pen);
        left += dc_dx(d); right += dc_dx(d); top += dc_dy(d); bottom += dc_dy(d);
        dc_begin(d, s);
        int hollow = brush && brush->style == 1;
        int no_pen = pen && pen->style == 5;
        if (!hollow) fill_rect_px(s, left, top, right, bottom, from_colorref(brush ? brush->color : 0xFFFFFF));
        if (!no_pen) {
            uint32_t c = from_colorref(pen ? pen->color : 0);
            fill_rect_px(s, left, top, right, top + 1, c);
            fill_rect_px(s, left, bottom - 1, right, bottom, c);
            fill_rect_px(s, left, top, left + 1, bottom, c);
            fill_rect_px(s, right - 1, top, right, bottom, c);
        }
        dc_end();
        mark_dirty(d, s);
    }
    UNLOCK();
    return s != NULL;
}

/* ---- current position and lines (Delphi draws bevels and frames with MoveTo/LineTo) ---- */
int GDI_MS beer_MoveToEx(uint64_t dc, int x, int y, int32_t *previous)
{
    LOCK();
    Dc *d = dc_get(dc);
    if (d) {
        if (previous) { previous[0] = d->pos_x; previous[1] = d->pos_y; }
        d->pos_x = x; d->pos_y = y;
    }
    UNLOCK();
    return d != NULL;
}
int GDI_MS beer_GetCurrentPositionEx(uint64_t dc, int32_t *point)
{
    LOCK();
    Dc *d = dc_get(dc);
    if (d && point) { point[0] = d->pos_x; point[1] = d->pos_y; }
    UNLOCK();
    return d != NULL && point != NULL;
}
/* A line from the current position to (x, y), excluding the end point, in the pen's colour and width. */
int GDI_MS beer_LineTo(uint64_t dc, int x, int y)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    if (d && s) {
        Obj *pen = obj_get(d->pen);
        if (!(pen && pen->style == 5)) {                                    /* PS_NULL draws nothing */
            const uint32_t c = from_colorref(pen ? pen->color : 0);
            const int width = pen && pen->width > 1 ? pen->width : 1, half = width / 2;
            const int ox = dc_dx(d), oy = dc_dy(d), ex = x + ox, ey = y + oy;
            int x0 = d->pos_x + ox, y0 = d->pos_y + oy;
            const int dx = abs(ex - x0), dy = -abs(ey - y0), sx = x0 < ex ? 1 : -1, sy = y0 < ey ? 1 : -1;
            int err = dx + dy;
            dc_begin(d, s);
            while (x0 != ex || y0 != ey) {
                fill_rect_px(s, x0 - half, y0 - half, x0 - half + width, y0 - half + width, c);
                const int e2 = 2 * err;
                if (e2 >= dy) { err += dy; x0 += sx; }
                if (e2 <= dx) { err += dx; y0 += sy; }
            }
            dc_end();
            mark_dirty(d, s);
        }
    }
    if (d) { d->pos_x = x; d->pos_y = y; }
    UNLOCK();
    return d != NULL;
}
int GDI_MS beer_SetROP2(uint64_t dc, int mode)
{
    LOCK();
    Dc *d = dc_get(dc);
    int previous = 0;
    if (d) { previous = d->rop2 ? d->rop2 : 13; d->rop2 = mode; }
    UNLOCK();
    return previous;
}
int GDI_MS beer_GetROP2(uint64_t dc)
{
    LOCK();
    Dc *d = dc_get(dc);
    const int mode = d ? (d->rop2 ? d->rop2 : 13) : 0;
    UNLOCK();
    return mode;
}
/* Clipping: the DC's surface, narrowed by its clip rectangle. GetClipBox reports it in logical coordinates;
 * Delphi only paints a graphic control (TLabel, Inno's TBitmapImage) whose rectangle RectVisible reports. */
int GDI_MS beer_GetClipBox(uint64_t dc, int32_t *rect)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    int l = 0, t = 0, r = s ? s->w : 0, b = s ? s->h : 0;
    if (d && d->clip_on) {
        if (d->clip_l > l) l = d->clip_l;
        if (d->clip_t > t) t = d->clip_t;
        if (d->clip_r < r) r = d->clip_r;
        if (d->clip_b < b) b = d->clip_b;
    }
    const int dx = dc_dx(d), dy = dc_dy(d);
    UNLOCK();
    if (!rect) return 0;
    if (r <= l || b <= t) { rect[0] = rect[1] = rect[2] = rect[3] = 0; return 1; }   /* NULLREGION */
    rect[0] = l - dx; rect[1] = t - dy; rect[2] = r - dx; rect[3] = b - dy;
    return 2;                                                                       /* SIMPLEREGION */
}
int GDI_MS beer_RectVisible(uint64_t dc, const int32_t *rect)
{
    int32_t clip[4];
    if (!rect || beer_GetClipBox(dc, clip) != 2) return 0;
    const int32_t l = rect[0] < rect[2] ? rect[0] : rect[2], r = rect[0] < rect[2] ? rect[2] : rect[0];
    const int32_t t = rect[1] < rect[3] ? rect[1] : rect[3], b = rect[1] < rect[3] ? rect[3] : rect[1];
    return l < clip[2] && r > clip[0] && t < clip[3] && b > clip[1];
}
int GDI_MS beer_PtVisible(uint64_t dc, int x, int y)
{
    int32_t clip[4];
    return beer_GetClipBox(dc, clip) == 2 && x >= clip[0] && y >= clip[1] && x < clip[2] && y < clip[3];
}
/* Window and viewport origins (MM_TEXT). mode: 1 offset, 2 viewport, 4 only report. */
static int origin_op(uint64_t dc, int x, int y, int mode, int32_t *previous)
{
    LOCK();
    Dc *d = dc_get(dc);
    if (d) {
        int *px = (mode & 2) ? &d->view_x : &d->win_x, *py = (mode & 2) ? &d->view_y : &d->win_y;
        if (previous) { previous[0] = *px; previous[1] = *py; }
        if (mode & 4) { }
        else if (mode & 1) { *px += x; *py += y; }
        else { *px = x; *py = y; }
    }
    UNLOCK();
    return d != NULL;
}
int GDI_MS beer_SetWindowOrgEx(uint64_t dc, int x, int y, int32_t *previous) { return origin_op(dc, x, y, 0, previous); }
int GDI_MS beer_OffsetWindowOrgEx(uint64_t dc, int x, int y, int32_t *previous) { return origin_op(dc, x, y, 1, previous); }
int GDI_MS beer_GetWindowOrgEx(uint64_t dc, int32_t *point) { return origin_op(dc, 0, 0, 4, point); }
int GDI_MS beer_SetViewportOrgEx(uint64_t dc, int x, int y, int32_t *previous) { return origin_op(dc, x, y, 2, previous); }
int GDI_MS beer_OffsetViewportOrgEx(uint64_t dc, int x, int y, int32_t *previous) { return origin_op(dc, x, y, 3, previous); }
int GDI_MS beer_GetViewportOrgEx(uint64_t dc, int32_t *point) { return origin_op(dc, 0, 0, 6, point); }
/* IntersectClipRect / ExcludeClipRect (logical coordinates): the clip stays one rectangle; an excluded rectangle that
 * covers a whole side shrinks it, any other exclusion is ignored (over-painting such areas is harmless here). */
static int clip_result(const Dc *d) { return d->clip_r > d->clip_l && d->clip_b > d->clip_t ? 2 : 1; }
static void clip_init(Dc *d, const Surface *s)
{
    if (!d->clip_on) { d->clip_on = 1; d->clip_l = 0; d->clip_t = 0; d->clip_r = s->w; d->clip_b = s->h; }
}
static void rgn_bounds(const Rgn *r, int32_t *l, int32_t *t, int32_t *rr, int32_t *b);
/* SelectClipRgn(dc, region): the clip becomes the region (device coordinates; kept as its bounding rectangle like
 * the other clip calls); NULL removes the clip. Java2D clips every window draw through it. */
int GDI_MS beer_SelectClipRgn(uint64_t dc, uint64_t region)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    Obj *o = region ? obj_get(region) : NULL;
    int result = 0;                                                     /* ERROR */
    if (d && !region) {
        d->clip_on = 0;
        result = 2;                                                     /* SIMPLEREGION */
    } else if (d && s && o && o->type == OBJ_REGION) {
        int32_t l, t, r, b;
        rgn_bounds(o->region, &l, &t, &r, &b);
        d->clip_on = 1;
        d->clip_l = l > 0 ? l : 0; d->clip_t = t > 0 ? t : 0;
        d->clip_r = r < s->w ? r : s->w; d->clip_b = b < s->h ? b : s->h;
        result = clip_result(d);
    }
    UNLOCK();
    return result;
}

/* A window DC as GetDC/GetDCEx hands it out on Windows: default origins and no clip. Beer reuses one DC per
 * window, so what the previous user set must not carry over (Java2D offsets each window DC by the frame insets). */
void beer_gdi_dc_reset(uint64_t dc)
{
    LOCK();
    Dc *d = dc_get(dc);
    if (d) {
        d->win_x = d->win_y = d->view_x = d->view_y = 0;
        d->clip_on = 0;
    }
    UNLOCK();
}

/* ScrollDC(dc, dx, dy, scroll, clip, update region, update rect): moves the pixels of the scroll rectangle (the
 * whole DC when NULL) by dx,dy, keeping the destination inside the clip rectangle and the DC's clip. Java2D's
 * copyArea (Swing scrolling and region moves). Beer keeps every pixel, so nothing needs repainting: the update
 * region and rectangle come back empty. */
int GDI_MS beer_ScrollDC(uint64_t dc, int dx, int dy, const int32_t *scroll, const int32_t *clip,
                         uint64_t update_region, int32_t *update_rect)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    int ok = 0;
    if (d && s && s->bits && (s->bpp == 32 || s->bpp == 24)) {
        const int ox = dc_dx(d), oy = dc_dy(d);
        int sl = 0, st = 0, sr = s->w, sb = s->h;
        if (scroll) { sl = scroll[0] + ox; st = scroll[1] + oy; sr = scroll[2] + ox; sb = scroll[3] + oy; }
        /* destination: the moved scroll rectangle, inside the clip rectangle, the DC clip and the surface */
        int l = sl + dx, t = st + dy, r = sr + dx, b = sb + dy;
        if (clip) {
            if (clip[0] + ox > l) l = clip[0] + ox;
            if (clip[1] + oy > t) t = clip[1] + oy;
            if (clip[2] + ox < r) r = clip[2] + ox;
            if (clip[3] + oy < b) b = clip[3] + oy;
        }
        if (d->clip_on) {
            if (d->clip_l > l) l = d->clip_l;
            if (d->clip_t > t) t = d->clip_t;
            if (d->clip_r < r) r = d->clip_r;
            if (d->clip_b < b) b = d->clip_b;
        }
        if (l < 0) l = 0;
        if (t < 0) t = 0;
        if (r > s->w) r = s->w;
        if (b > s->h) b = s->h;
        /* the source must exist on the surface as well */
        if (l - dx < 0) l = dx;
        if (t - dy < 0) t = dy;
        if (r - dx > s->w) r = s->w + dx;
        if (b - dy > s->h) b = s->h + dy;
        ok = 1;
        if (r > l && b > t) {
            const size_t bytes = (size_t)(r - l) * (size_t)(s->bpp / 8);
            uint8_t *rows = malloc(bytes * (size_t)(b - t));
            if (rows) {
                /* copied out first, so overlapping moves are safe; rows may be stored bottom-up (as in s_put) */
                for (int y = t; y < b; ++y) {
                    const int row = s->topdown ? (y - dy) : (s->h - 1 - (y - dy));
                    memcpy(rows + (size_t)(y - t) * bytes, s->bits + (size_t)row * s->stride + (size_t)(l - dx) * (s->bpp / 8), bytes);
                }
                for (int y = t; y < b; ++y) {
                    const int row = s->topdown ? y : (s->h - 1 - y);
                    memcpy(s->bits + (size_t)row * s->stride + (size_t)l * (s->bpp / 8), rows + (size_t)(y - t) * bytes, bytes);
                }
                free(rows);
                mark_dirty(d, s);
            } else {
                ok = 0;
            }
        }
    }
    UNLOCK();
    if (ok && update_region) beer_SetRectRgn(update_region, 0, 0, 0, 0);
    if (ok && update_rect) update_rect[0] = update_rect[1] = update_rect[2] = update_rect[3] = 0;
    return ok;
}

int GDI_MS beer_IntersectClipRect(uint64_t dc, int l, int t, int r, int b)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    int result = 0;
    if (d && s) {
        l += dc_dx(d); r += dc_dx(d); t += dc_dy(d); b += dc_dy(d);
        clip_init(d, s);
        if (l > d->clip_l) d->clip_l = l;
        if (t > d->clip_t) d->clip_t = t;
        if (r < d->clip_r) d->clip_r = r;
        if (b < d->clip_b) d->clip_b = b;
        result = clip_result(d);
    }
    UNLOCK();
    return result;
}
int GDI_MS beer_ExcludeClipRect(uint64_t dc, int l, int t, int r, int b)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    int result = 0;
    if (d && s) {
        l += dc_dx(d); r += dc_dx(d); t += dc_dy(d); b += dc_dy(d);
        clip_init(d, s);
        const int spans_x = l <= d->clip_l && r >= d->clip_r, spans_y = t <= d->clip_t && b >= d->clip_b;
        if (spans_x && t <= d->clip_t && b > d->clip_t) d->clip_t = b;
        else if (spans_x && b >= d->clip_b && t < d->clip_b) d->clip_b = t;
        else if (spans_y && l <= d->clip_l && r > d->clip_l) d->clip_l = r;
        else if (spans_y && r >= d->clip_r && l < d->clip_r) d->clip_r = l;
        result = clip_result(d);
    }
    UNLOCK();
    return result;
}

int GDI_MS beer_StretchDIBits(uint64_t dc, int xd, int yd, int wd, int hd, int xs, int ys, int ws, int hs,
                              const void *bits, const void *info, uint32_t usage, uint32_t rop)
{
    (void)usage;
    if (!info || !bits) return 0;
    Surface src = {0};
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    int lines = 0;
    if (s && decode_dib(info, bits, &src)) {
        /* Source rows are given bottom-up in DIB space; decode already returned a top-down image,
         * but ys counts from the bottom of a bottom-up DIB. */
        Bih h;
        memcpy(&h, info, sizeof(h));
        int sy = h.height > 0 ? src.h - ys - hs : ys;
        dc_begin(d, s);
        blit_generic(d, s, xd + dc_dx(d), yd + dc_dy(d), wd, hd, &src, xs, sy, ws, hs, rop);
        dc_end();
        mark_dirty(d, s);
        lines = hs < 0 ? -hs : hs;
    }
    surface_release(&src);
    UNLOCK();
    return lines;
}

int GDI_MS beer_SetDIBitsToDevice(uint64_t dc, int xd, int yd, uint32_t w, uint32_t h, int xs, int ys,
                                  uint32_t start, uint32_t lines, const void *bits, const void *info,
                                  uint32_t usage)
{
    (void)start; (void)lines;
    return beer_StretchDIBits(dc, xd, yd, (int)w, (int)h, xs, ys, (int)w, (int)h, bits, info, usage, 0x00CC0020);
}

uint32_t GDI_MS beer_SetPixel(uint64_t dc, int x, int y, uint32_t color)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    uint32_t result = 0xFFFFFFFFu;
    x += dc_dx(d); y += dc_dy(d);
    if (s && x >= 0 && y >= 0 && x < s->w && y < s->h) {
        dc_begin(d, s);
        s_put(s, x, y, from_colorref(color));
        dc_end();
        mark_dirty(d, s);
        result = color;
    }
    UNLOCK();
    return result;
}

uint32_t GDI_MS beer_GetPixel(uint64_t dc, int x, int y)
{
    LOCK();
    Dc *d = dc_get(dc);
    Surface *s = dc_surface(d);
    uint32_t result = 0xFFFFFFFFu;
    x += dc_dx(d); y += dc_dy(d);
    if (s && x >= 0 && y >= 0 && x < s->w && y < s->h) result = to_colorref(s_get(s, x, y));
    UNLOCK();
    return result;
}

int GDI_MS beer_GdiFlush(void)
{
    beer_gdi_flush_window();
    return 1;
}

int GDI_MS beer_SetStretchBltMode(uint64_t dc, int mode) { (void)dc; (void)mode; return 1; }
/* SaveDC/RestoreDC: a stack of DC states (objects, colours, modes, position, origins, clip) per DC. Delphi saves the
 * DC around each graphic control it paints with a moved origin and a clip rectangle. */
#define DC_SAVE_DEPTH 32
static struct DcSaves { Dc state[DC_SAVE_DEPTH]; int depth; } *g_dc_saves[DC_MAX + 1];
static struct DcSaves *dc_saves(uint64_t dc, int create)
{
    size_t index;
    if (dc == 0 || dc == BEER_GDI_WINDOW_DC) index = DC_MAX;
    else if (dc >= DC_BASE && dc < DC_BASE + DC_MAX) index = (size_t)(dc - DC_BASE);
    else return NULL;
    if (!g_dc_saves[index] && create) g_dc_saves[index] = calloc(1, sizeof(struct DcSaves));
    return g_dc_saves[index];
}
int GDI_MS beer_SaveDC(uint64_t dc)
{
    LOCK();
    Dc *d = dc_get(dc);
    struct DcSaves *saves = d ? dc_saves(dc, 1) : NULL;
    int level = 0;
    if (saves && saves->depth < DC_SAVE_DEPTH) { saves->state[saves->depth++] = *d; level = saves->depth; }
    UNLOCK();
    return level;
}
int GDI_MS beer_RestoreDC(uint64_t dc, int saved)
{
    LOCK();
    Dc *d = dc_get(dc);
    struct DcSaves *saves = d ? dc_saves(dc, 0) : NULL;
    int ok = 0;
    if (saves && saves->depth > 0) {
        const int level = saved < 0 ? saves->depth + saved + 1 : saved;    /* negative: relative to the top */
        if (level >= 1 && level <= saves->depth) {
            const int used = d->used, is_window = d->is_window;
            *d = saves->state[level - 1];
            d->used = used; d->is_window = is_window;
            saves->depth = level - 1;
            ok = 1;
        }
    }
    UNLOCK();
    return ok;
}

int GDI_MS beer_AlphaBlend(uint64_t dst, int x, int y, int w, int h, uint64_t src, int sx, int sy, int sw, int sh,
                           uint32_t blend)
{
    LOCK();
    Dc *dd = dc_get(dst), *sd = dc_get(src);
    Surface *d = dc_surface(dd), *s = dc_surface(sd);
    int ok = d && s && w > 0 && h > 0 && sw > 0 && sh > 0;
    if (ok) {
        unsigned constant = (blend >> 16) & 0xff;
        int per_pixel = (blend >> 24) & 1;
        for (int j = 0; j < h; ++j)
            for (int i = 0; i < w; ++i) {
                int px = x + i, py = y + j;
                int qx = sx + (int)((int64_t)i * sw / w), qy = sy + (int)((int64_t)j * sh / h);
                if (px < 0 || py < 0 || px >= d->w || py >= d->h || qx < 0 || qy < 0 || qx >= s->w || qy >= s->h)
                    continue;
                uint32_t sp = s_get(s, qx, qy), dp = s_get(d, px, py);
                unsigned sa = per_pixel ? (sp >> 24) : 255;
                unsigned k = sa * constant / 255;       /* effective source weight */
                uint32_t out = 0xFF000000u;
                for (int sh2 = 0; sh2 <= 16; sh2 += 8) {
                    unsigned sc = (sp >> sh2) & 0xff, dc = (dp >> sh2) & 0xff;
                    /* Source colours are premultiplied when AC_SRC_ALPHA is used. */
                    unsigned contrib = per_pixel ? sc * constant / 255 : sc * constant / 255;
                    unsigned v = contrib + dc * (255 - k) / 255;
                    out |= (uint32_t)(v > 255 ? 255 : v) << sh2;
                }
                s_put(d, px, py, out);
            }
        mark_dirty(dd, d);
    }
    UNLOCK();
    return ok;
}

int GDI_MS beer_TransparentBlt(uint64_t dst, int x, int y, int w, int h, uint64_t src, int sx, int sy, int sw,
                               int sh, uint32_t color)
{
    LOCK();
    Dc *dd = dc_get(dst), *sd = dc_get(src);
    Surface *d = dc_surface(dd), *s = dc_surface(sd);
    int ok = d && s && w > 0 && h > 0 && sw > 0 && sh > 0;
    if (ok) {
        uint32_t key = from_colorref(color) & 0xFFFFFF;
        for (int j = 0; j < h; ++j)
            for (int i = 0; i < w; ++i) {
                int px = x + i, py = y + j;
                int qx = sx + (int)((int64_t)i * sw / w), qy = sy + (int)((int64_t)j * sh / h);
                if (px < 0 || py < 0 || px >= d->w || py >= d->h || qx < 0 || qy < 0 || qx >= s->w || qy >= s->h)
                    continue;
                uint32_t sp = s_get(s, qx, qy);
                if ((sp & 0xFFFFFF) != key) s_put(d, px, py, sp | 0xFF000000u);
            }
        mark_dirty(dd, d);
    }
    UNLOCK();
    return ok;
}

/* ---- Regions ---- */
static void rgn_free(Rgn *r)
{
    if (!r) return;
    rgn_free(r->a);
    rgn_free(r->b2);
    free(r);
}

static Rgn *rgn_clone(const Rgn *r)
{
    if (!r) return NULL;
    Rgn *c = malloc(sizeof(*c));
    if (!c) return NULL;
    *c = *r;
    c->a = rgn_clone(r->a);
    c->b2 = rgn_clone(r->b2);
    if ((r->a && !c->a) || (r->b2 && !c->b2)) { rgn_free(c); return NULL; }
    return c;
}

static int rgn_contains(const Rgn *r, int32_t x, int32_t y)
{
    if (!r) return 0;
    if (r->kind == 2) {
        const int a = rgn_contains(r->a, x, y), b = rgn_contains(r->b2, x, y);
        switch (r->mode) {
        case 1: return a && b;
        case 2: return a || b;
        case 3: return a != b;
        case 4: return a && !b;
        default: return a;
        }
    }
    if (x < r->l || x >= r->r || y < r->t || y >= r->b) return 0;
    if (r->kind == 0 || r->ew <= 0 || r->eh <= 0) return 1;
    /* Round rect: outside the corner ellipses (radii ew/2, eh/2) a point in the box is inside. */
    const double rx = r->ew / 2.0, ry = r->eh / 2.0, px = x + 0.5, py = y + 0.5;
    const double cx = px < r->l + rx ? r->l + rx : px > r->r - rx ? r->r - rx : px;
    const double cy = py < r->t + ry ? r->t + ry : py > r->b - ry ? r->b - ry : py;
    const double dx = (px - cx) / rx, dy = (py - cy) / ry;
    return dx * dx + dy * dy <= 1.0;
}

static void rgn_bounds(const Rgn *r, int32_t *l, int32_t *t, int32_t *rr, int32_t *b)
{
    if (!r) { *l = *t = *rr = *b = 0; return; }
    if (r->kind != 2) { *l = r->l; *t = r->t; *rr = r->r; *b = r->b; return; }
    int32_t al, at, ar, ab, bl, bt, br, bb;
    rgn_bounds(r->a, &al, &at, &ar, &ab);
    rgn_bounds(r->b2, &bl, &bt, &br, &bb);
    if (r->mode == 1) {                    /* AND: intersection of the bounds */
        *l = al > bl ? al : bl; *t = at > bt ? at : bt; *rr = ar < br ? ar : br; *b = ab < bb ? ab : bb;
    } else if (r->mode == 4 || r->mode == 5) {
        *l = al; *t = at; *rr = ar; *b = ab;
    } else {                               /* OR / XOR: union of the bounds */
        const int ae = al >= ar || at >= ab, be = bl >= br || bt >= bb;
        if (ae) { *l = bl; *t = bt; *rr = br; *b = bb; return; }
        if (be) { *l = al; *t = at; *rr = ar; *b = ab; return; }
        *l = al < bl ? al : bl; *t = at < bt ? at : bt; *rr = ar > br ? ar : br; *b = ab > bb ? ab : bb;
    }
    if (*l >= *rr || *t >= *b) *l = *t = *rr = *b = 0;
}

static void rgn_offset(Rgn *r, int32_t dx, int32_t dy)
{
    if (!r) return;
    r->l += dx; r->r += dx; r->t += dy; r->b += dy;
    rgn_offset(r->a, dx, dy);
    rgn_offset(r->b2, dx, dy);
}

/* NULLREGION 1, SIMPLEREGION 2, COMPLEXREGION 3 */
static int rgn_complexity(const Rgn *r)
{
    int32_t l, t, rr, b;
    rgn_bounds(r, &l, &t, &rr, &b);
    if (l >= rr || t >= b) return 1;
    return r->kind == 0 ? 2 : 3;
}

static uint64_t region_new(Rgn *shape)
{
    if (!shape) return 0;
    uint64_t h = obj_new(OBJ_REGION);
    Obj *o = obj_get(h);
    if (!o) { rgn_free(shape); return 0; }
    o->region = shape;
    return h;
}

static Rgn *rgn_shape(int kind, int32_t l, int32_t t, int32_t r, int32_t b, int32_t ew, int32_t eh)
{
    Rgn *g = calloc(1, sizeof(*g));
    if (!g) return NULL;
    g->kind = kind;
    g->l = l < r ? l : r; g->r = l < r ? r : l;   /* GDI normalizes the corners */
    g->t = t < b ? t : b; g->b = t < b ? b : t;
    g->ew = ew < 0 ? -ew : ew; g->eh = eh < 0 ? -eh : eh;
    return g;
}

uint64_t GDI_MS beer_CreateRectRgn(int left, int top, int right, int bottom)
{
    LOCK();
    uint64_t h = region_new(rgn_shape(0, left, top, right, bottom, 0, 0));
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_CreateRoundRectRgn(int left, int top, int right, int bottom, int ew, int eh)
{
    LOCK();
    uint64_t h = region_new(rgn_shape(1, left, top, right, bottom, ew, eh));
    UNLOCK();
    return h;
}

uint64_t GDI_MS beer_CreateEllipticRgn(int left, int top, int right, int bottom)
{
    LOCK();
    uint64_t h = region_new(rgn_shape(1, left, top, right, bottom, right - left, bottom - top));
    UNLOCK();
    return h;
}

int GDI_MS beer_CombineRgn(uint64_t dest, uint64_t src1, uint64_t src2, int mode)
{
    LOCK();
    Obj *d = obj_get(dest), *a = obj_get(src1), *b = obj_get(src2);
    int result = 0;                                   /* ERROR */
    if (d && d->type == OBJ_REGION && a && a->type == OBJ_REGION && mode >= 1 && mode <= 5 &&
        (mode == 5 || (b && b->type == OBJ_REGION))) {
        Rgn *shape;
        if (mode == 5) {
            shape = rgn_clone(a->region);
        } else {
            shape = calloc(1, sizeof(*shape));
            if (shape) {
                shape->kind = 2;
                shape->mode = mode;
                shape->a = rgn_clone(a->region);
                shape->b2 = rgn_clone(b->region);
                if (!shape->a || !shape->b2) { rgn_free(shape); shape = NULL; }
            }
        }
        if (shape) {                                  /* dest may be one of the sources: replace after cloning */
            rgn_free(d->region);
            d->region = shape;
            result = rgn_complexity(shape);
        }
    }
    UNLOCK();
    return result;
}

int GDI_MS beer_PtInRegion(uint64_t region, int x, int y)
{
    LOCK();
    Obj *o = obj_get(region);
    const int inside = o && o->type == OBJ_REGION && rgn_contains(o->region, x, y);
    if (getenv("BEER_INPUT_DIAGNOSTICS")) {
        static int logs, last_x = -99999, last_y = -99999, last_inside = -1;
        if ((x != last_x || y != last_y || inside != last_inside) && logs++ < 300) {
            int32_t l = 0, t = 0, r = 0, b = 0;
            if (o && o->type == OBJ_REGION) rgn_bounds(o->region, &l, &t, &r, &b);
            fprintf(stderr, "[GDI] PtInRegion(%d,%d) region=%d,%d-%d,%d kind=%d -> %d\n", x, y, l, t, r, b,
                    o && o->type == OBJ_REGION && o->region ? o->region->kind : -1, inside);
        }
        last_x = x; last_y = y; last_inside = inside;
    }
    UNLOCK();
    return inside;
}

int GDI_MS beer_OffsetRgn(uint64_t region, int dx, int dy)
{
    LOCK();
    Obj *o = obj_get(region);
    int result = 0;
    if (o && o->type == OBJ_REGION) {
        rgn_offset(o->region, dx, dy);
        result = rgn_complexity(o->region);
    }
    UNLOCK();
    return result;
}

int GDI_MS beer_GetRgnBox(uint64_t region, int32_t *rect)
{
    LOCK();
    Obj *o = obj_get(region);
    int result = 0;
    if (o && o->type == OBJ_REGION && rect) {
        rgn_bounds(o->region, &rect[0], &rect[1], &rect[2], &rect[3]);
        result = rgn_complexity(o->region);
    }
    UNLOCK();
    return result;
}

int GDI_MS beer_SetRectRgn(uint64_t region, int left, int top, int right, int bottom)
{
    LOCK();
    Obj *o = obj_get(region);
    Rgn *shape = o && o->type == OBJ_REGION ? rgn_shape(0, left, top, right, bottom, 0, 0) : NULL;
    if (shape) { rgn_free(o->region); o->region = shape; }
    UNLOCK();
    return shape != NULL;
}

/* GetRegionData: RGNDATAHEADER (dwSize 32, iType RDH_RECTANGLES, nCount, nRgnSize, rcBound) then the rectangles.
 * A region is reported as its bounding rectangle (one rectangle, none when empty). Returns the bytes needed; with
 * a NULL or short buffer nothing is written (Windows returns the size for NULL, 0 for a short buffer). */
uint32_t GDI_MS beer_GetRegionData(uint64_t region, uint32_t size, void *data)
{
    LOCK();
    Obj *o = obj_get(region);
    int32_t box[4] = { 0, 0, 0, 0 };
    const int valid = o && o->type == OBJ_REGION;
    if (valid) rgn_bounds(o->region, &box[0], &box[1], &box[2], &box[3]);
    UNLOCK();
    if (!valid) return 0;
    const uint32_t count = box[2] > box[0] && box[3] > box[1] ? 1u : 0u, needed = 32u + 16u * count;
    if (!data) return needed;
    if (size < needed) return 0;
    uint32_t *header = data;
    header[0] = 32; header[1] = 1; header[2] = count; header[3] = 16u * count;
    memcpy(header + 4, box, sizeof(box));
    if (count) memcpy((char *)data + 32, box, sizeof(box));
    return needed;
}

/* SetWindowRgn hands the region to the system: it must not be used or deleted by the caller afterwards.
 * Beer composes the window itself, so the shape is accepted and released. */
int GDI_MS beer_SetWindowRgn(uint64_t window, uint64_t region, int redraw)
{
    (void)window; (void)redraw;
    if (region) beer_DeleteObject(region);
    return 1;
}

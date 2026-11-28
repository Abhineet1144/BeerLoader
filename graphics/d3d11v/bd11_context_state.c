#include "bd11_context_state.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Keep the owned-pointer inventory in one place. Never walk srv_res, and never
 * limit ownership walks to srv_end/rtv_count: all represented slots are owned. */
static void state_refs(B11PipelineState *s, int retain)
{
#define REF(p) do { if (retain) b11_retain(p); else if (p) b11_release(p); } while (0)
    for (int stage = 0; stage < B11_STAGE_COUNT; ++stage) {
        REF(s->shader[stage]);
        for (int i = 0; i < B11_MAX_CBV; ++i) REF(s->cb[stage][i]);
        for (int i = 0; i < B11_MAX_SRV; ++i) REF(s->srv[stage][i]);
        for (int i = 0; i < B11_MAX_SAMPLER; ++i) REF(s->sampler[stage][i]);
        for (int i = 0; i < B11_MAX_UAV; ++i) REF(s->uav[stage][i]);
    }
    for (int i = 0; i < B11_MAX_VB; ++i) REF(s->vb[i]);
    for (int i = 0; i < B11_MAX_RT; ++i) REF(s->rtv[i]);
    REF(s->ib); REF(s->layout); REF(s->dsv);
    REF(s->blend); REF(s->depth); REF(s->raster); REF(s->predicate);
#undef REF
}

void b11_pipeline_state_init(B11PipelineState *s)
{
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < 4; ++i) s->blend_factor[i] = 1.0f;
    s->sample_mask = UINT32_MAX;
}

void b11_pipeline_state_capture(B11PipelineState *dst, const B11PipelineState *src)
{
    if (dst == src) return;
    memcpy(dst, src, sizeof(*dst));
    state_refs(dst, 1);
}

void b11_pipeline_state_dispose(B11PipelineState *s)
{
    /* Detach first, including for recursive destruction callbacks. */
    B11PipelineState old = *s;
    memset(s, 0, sizeof(*s));
    state_refs(&old, 0);
}

void b11_pipeline_state_copy(B11PipelineState *dst, const B11PipelineState *src)
{
    if (dst == src) return;
    B11PipelineState copy;
    b11_pipeline_state_capture(&copy, src); /* retain before releasing aliases */
    b11_pipeline_state_dispose(dst);
    *dst = copy;
}

void b11_pipeline_state_reset(B11PipelineState *s)
{
    b11_pipeline_state_dispose(s);
    b11_pipeline_state_init(s);
}

void b11_context_state_invalidate(B11Context *ctx)
{
    ctx->dirty = B11_DIRTY_ALL;
    ctx->generation = ctx->obj.dev->cmd_generation - 1; /* guaranteed mismatch, including wrap */
    ctx->rendering_valid = 0;
    memset(ctx->bound_vb_va, 0, sizeof(ctx->bound_vb_va));
    ctx->bound_ib_va = 0;
}

B11HR b11_context_state_create(B11Device *dev, uint32_t level, B11ContextState **out)
{
    if (!out) return B11_E_INVALIDARG;
    *out = NULL;
    if (!dev || !dev->feature_level || level != dev->feature_level) return B11_E_INVALIDARG;
    B11ContextState *s = calloc(1, sizeof(*s));
    if (!s) return B11_E_OUTOFMEMORY;
    atomic_init(&s->refs, 1);
    s->dev = dev;
    s->feature_level = level;
    b11_retain(&dev->obj);
    b11_pipeline_state_init(&s->st);
    *out = s;
    return B11_S_OK;
}

void b11_context_state_retain(B11ContextState *s)
{
    if (s) atomic_fetch_add(&s->refs, 1);
}

void b11_context_state_release(B11ContextState *s)
{
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1) return;
    B11Device *dev = s->dev;
    b11_pipeline_state_dispose(&s->st);
    free(s);
    b11_release(&dev->obj);
}
/* ---- COM: ID3DDeviceContextState (Device1::CreateDeviceContextState, Context1::SwapDeviceContextState) ----
 * Direct2D (JavaFX WebView text, through WIC render targets) creates its own state object and swaps it in around
 * its drawing so the application's pipeline state is preserved. The object wraps one bank; a swap's previous state
 * (possibly the lazily created default bank) is wrapped on the way out. Only the device's exact feature level and
 * the D3D11 device interfaces are accepted as the emulated interface: no D3D10 or lower-level emulation. */
typedef struct {
    void **vtable;
    _Atomic uint32_t refs;
    B11ContextState *bank;        /* owned */
} B11StateCom;

#define B11_IID(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    { (uint8_t)(a), (uint8_t)((a) >> 8), (uint8_t)((a) >> 16), (uint8_t)((a) >> 24), (uint8_t)(b), (uint8_t)((b) >> 8), \
      (uint8_t)(c), (uint8_t)((c) >> 8), d0, d1, d2, d3, d4, d5, d6, d7 }
static const uint8_t k_iid_unknown[16] = B11_IID(0x00000000u, 0x0000, 0x0000, 0xc0, 0, 0, 0, 0, 0, 0, 0x46);
static const uint8_t k_iid_child[16] = B11_IID(0x1841e5c8u, 0x16b0, 0x489b, 0xbc, 0xc8, 0x44, 0xcf, 0xb0, 0xd5, 0xde, 0xae);
static const uint8_t k_iid_state[16] = B11_IID(0x5c1e0d8au, 0x7c23, 0x48f9, 0x8c, 0x59, 0xa9, 0x29, 0x58, 0xce, 0xff, 0x11);
static const uint8_t k_iid_dev[4][16] = {
    B11_IID(0xdb6f6ddbu, 0xac77, 0x4e88, 0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40),   /* ID3D11Device */
    B11_IID(0xa04bfb29u, 0x08ef, 0x43d6, 0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86),   /* ID3D11Device1 */
    B11_IID(0x9d06dffau, 0xd1e5, 0x4d07, 0x83, 0xa8, 0x1b, 0xb1, 0x23, 0xf2, 0xf8, 0x41),   /* ID3D11Device2 */
    B11_IID(0xa05c8c37u, 0xd2c6, 0x4732, 0xb3, 0xa0, 0x9c, 0xe0, 0xb0, 0xdc, 0x9a, 0xe6),   /* ID3D11Device3 */
};

static void *g_state_com_vtable[7];

static B11HR B11_MS state_com_qi(B11StateCom *self, const uint8_t *riid, void **out)
{
    if (!out) return B11_E_INVALIDARG;
    *out = NULL;
    if (!riid || (memcmp(riid, k_iid_unknown, 16) && memcmp(riid, k_iid_child, 16) && memcmp(riid, k_iid_state, 16)))
        return B11_E_NOINTERFACE;
    atomic_fetch_add(&self->refs, 1);
    *out = self;
    return B11_S_OK;
}
static uint32_t B11_MS state_com_addref(B11StateCom *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static uint32_t B11_MS state_com_release(B11StateCom *self)
{
    const uint32_t left = atomic_fetch_sub(&self->refs, 1) - 1;
    if (!left) {
        b11_context_state_release(self->bank);
        free(self);
    }
    return left;
}
static void B11_MS state_com_get_device(B11StateCom *self, void **device)
{
    if (!device) return;
    b11_add_ref(&self->bank->dev->obj);
    *device = self->bank->dev;
}
static B11HR B11_MS state_com_private_data(void) { return B11_E_NOTIMPL; }   /* no private storage on this object */

static void state_com_init_vtable(void)
{
    void **v = g_state_com_vtable;
    v[0] = (void *)state_com_qi; v[1] = (void *)state_com_addref; v[2] = (void *)state_com_release;
    v[3] = (void *)state_com_get_device;
    v[4] = v[5] = v[6] = (void *)state_com_private_data;
}

static B11StateCom *state_com_wrap(B11ContextState *bank)   /* takes the caller's bank reference */
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, state_com_init_vtable);
    B11StateCom *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->vtable = g_state_com_vtable;
    atomic_init(&s->refs, 1);
    s->bank = bank;
    return s;
}

/* ID3D11Device1::CreateDeviceContextState(Flags, pFeatureLevels, FeatureLevels, SDKVersion, EmulatedInterface,
 * pChosenFeatureLevel, ppContextState). The chosen level is the first listed one the device supports, which must
 * be the device's own level (lower-level emulation is not implemented). */
B11HR B11_MS b11_dev_create_device_context_state(B11Device *dev, uint32_t flags, const uint32_t *levels, uint32_t count,
                                                 uint32_t sdk, const uint8_t *emulated, uint32_t *chosen, void **out)
{
    (void)sdk;
    if (out) *out = NULL;
    if (flags & ~1u || !levels || !count || !emulated) return B11_E_INVALIDARG;
    int known = 0;
    for (int i = 0; i < 4; ++i) known |= !memcmp(emulated, k_iid_dev[i], 16);
    if (!known) return B11_E_NOTIMPL;                  /* D3D10 device emulation */
    uint32_t level = 0;
    for (uint32_t i = 0; i < count && !level; ++i)
        if (levels[i] <= dev->feature_level) level = levels[i];
    if (!level) return B11_E_INVALIDARG;
    if (level != dev->feature_level) return B11_E_NOTIMPL;   /* lower feature-level emulation */
    if (chosen) *chosen = level;
    if (!out) return B11_S_FALSE;
    B11ContextState *bank = NULL;
    const B11HR hr = b11_context_state_create(dev, level, &bank);
    if (hr) return hr;
    B11StateCom *s = state_com_wrap(bank);
    if (!s) { b11_context_state_release(bank); return B11_E_OUTOFMEMORY; }
    *out = s;
    return B11_S_OK;
}

/* ID3D11DeviceContext1::SwapDeviceContextState(pState, ppPreviousState). */
void B11_MS b11_ctx_swap_device_context_state(B11Context *ctx, void *state, void **previous)
{
    if (previous) *previous = NULL;
    B11StateCom *incoming = state;
    if (!ctx || !incoming || incoming->vtable != g_state_com_vtable) return;
    B11ContextState *prev = NULL;
    if (b11_context_state_swap(ctx, incoming->bank, previous ? &prev : NULL)) return;
    if (previous && prev) {
        B11StateCom *wrapped = state_com_wrap(prev);
        if (!wrapped) { b11_context_state_release(prev); return; }
        *previous = wrapped;
    }
}

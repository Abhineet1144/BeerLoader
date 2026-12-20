#include "wasapi_compat.h"
#include "audio_backend.h"

#include <stdatomic.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define S_OK UINT64_C(0)
#define S_FALSE UINT64_C(1)
#define E_NOINTERFACE UINT64_C(0x80004002)
#define E_POINTER UINT64_C(0x80004003)
#define E_FAIL UINT64_C(0x80004005)
#define E_OUTOFMEMORY UINT64_C(0x8007000e)
#define E_INVALIDARG UINT64_C(0x80070057)
#define AUDCLNT_E_NOT_INITIALIZED UINT64_C(0x88890001)
#define AUDCLNT_E_ALREADY_INITIALIZED UINT64_C(0x88890002)
#define AUDCLNT_E_UNSUPPORTED_FORMAT UINT64_C(0x88890008)
#define AUDCLNT_E_OUT_OF_ORDER UINT64_C(0x88890007)
#define AUDCLNT_E_BUFFER_SIZE_ERROR UINT64_C(0x88890016)

/* GUIDs use their in-memory Win64 byte order. */
static const uint8_t clsid_mmdevice_enumerator[16] = {
    0x95,0x03,0xde,0xbc,0x2f,0xe5,0x7c,0x46,0x8e,0x3d,0xc4,0x57,0x92,0x91,0x69,0x2e
};
static const uint8_t iid_iunknown[16] = {
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x46
};
static const uint8_t iid_device_enumerator[16] = {
    0xd2,0x64,0x56,0xa9,0x14,0x96,0x35,0x4f,0xa7,0x46,0xde,0x8d,0xb6,0x36,0x17,0xe6
};
static const uint8_t iid_device[16] = {
    0x3f,0x06,0x66,0xd6,0x87,0x15,0x43,0x4e,0x81,0xf1,0xb9,0x48,0xe8,0x07,0x36,0x3f
};
static const uint8_t iid_audio_client[16] = {
    0x4c,0xad,0xb9,0x1c,0xfa,0xdb,0x32,0x4c,0xb1,0x78,0xc2,0xf5,0x68,0xa7,0x03,0xb2
};
static const uint8_t iid_render_client[16] = {
    0xfc,0xac,0x94,0xf2,0x46,0x31,0x83,0x44,0xa7,0xbf,0xad,0xdc,0xa7,0xc2,0x60,0xe2
};
static const uint8_t iid_session_control[16] = {   /* IAudioSessionControl */
    0x99,0xa5,0xb1,0xf4,0x66,0x72,0x19,0x43,0xa8,0xca,0xe7,0x0a,0xcb,0x11,0xe8,0xcd
};
static const uint8_t iid_endpoint[16] = {           /* IMMEndpoint */
    0x88,0x97,0xe0,0x1b,0x94,0x68,0x89,0x40,0x85,0x86,0x9a,0x2a,0x6c,0x26,0x5a,0xc5
};
static const uint8_t iid_audio_clock[16] = {
    0x4f,0x31,0x63,0xcd,0xba,0x3f,0x1b,0x4a,0x81,0x2c,0xef,0x96,0x35,0x87,0x28,0xe7
};

typedef struct WaveFormat {
    uint16_t tag;
    uint16_t channels;
    uint32_t rate;
    uint32_t average_bytes;
    uint16_t block_align;
    uint16_t bits;
    uint16_t extra;
} __attribute__((packed)) WaveFormat;

typedef struct BeerWasapi BeerWasapi;
typedef struct BeerWasapiInterface {
    void **vtable;
    BeerWasapi *owner;
} BeerWasapiInterface;

struct BeerWasapi {
    atomic_uint references;
    BeerWasapiInterface enumerator;
    BeerWasapiInterface collection;
    BeerWasapiInterface device;
    BeerWasapiInterface audio_client;
    BeerWasapiInterface render_client;
    BeerWasapiInterface audio_clock;
    BeerWasapiInterface session;          /* IAudioSessionControl */
    BeerWasapiInterface property_store;   /* IPropertyStore of the endpoint */
    BeerWasapiInterface endpoint;         /* IMMEndpoint of the device */
    WaveFormat format;
    uint32_t buffer_frames;
    uint32_t acquired_frames;
    size_t acquired_capacity;
    int float_staging;            /* the engine mixes floats in place: sticky once seen (a packet's tail can be silent) */
    int float_client;             /* initialised with a 32-bit float format: every packet is converted to PCM16 */
    FILE *dump;                   /* BEER_WASAPI_DUMP output, opened on the first packet */
    uint8_t *acquired_buffer;
    atomic_uint_fast64_t submitted_frames;
    BeerAudioStream *stream;      /* this client's own sound-server stream */
    atomic_uint_fast64_t event_handle;
    atomic_uint_fast64_t clock_frames;
    atomic_int started;
    atomic_int worker_running;
    pthread_t worker;
    int initialized;
};

static BeerWasapiSignalEventFn g_signal_event;

static int guid_equal(const void *a, const uint8_t b[16])
{ return a && memcmp(a, b, 16) == 0; }

static BeerWasapiInterface *wasapi_interface(void *self)
{ return (BeerWasapiInterface *)self; }

static uint64_t __attribute__((ms_abi)) wasapi_add_ref(void *self)
{
    BeerWasapi *owner = wasapi_interface(self)->owner;
    return atomic_fetch_add_explicit(&owner->references, 1, memory_order_relaxed) + 1;
}

static uint64_t __attribute__((ms_abi)) wasapi_release(void *self)
{
    BeerWasapi *owner = wasapi_interface(self)->owner;
    uint32_t references = atomic_fetch_sub_explicit(&owner->references, 1,
                                                     memory_order_acq_rel) - 1;
    if (!references) {
        if (atomic_exchange_explicit(&owner->worker_running, 0,
                                     memory_order_acq_rel))
            pthread_join(owner->worker, NULL);
        beer_audio_stream_close(owner->stream);
        free(owner->acquired_buffer);
        free(owner);
    }
    return references;
}

static void *select_interface(BeerWasapi *owner, const void *iid)
{
    if (guid_equal(iid, iid_iunknown)) return &owner->enumerator;
    if (guid_equal(iid, iid_device_enumerator)) return &owner->enumerator;
    if (guid_equal(iid, iid_device)) return &owner->device;
    if (guid_equal(iid, iid_audio_client)) return &owner->audio_client;
    if (guid_equal(iid, iid_render_client)) return &owner->render_client;
    if (guid_equal(iid, iid_audio_clock)) return &owner->audio_clock;
    if (guid_equal(iid, iid_session_control)) return &owner->session;
    if (guid_equal(iid, iid_endpoint)) return &owner->endpoint;
    return NULL;
}

/* Interfaces the compat layer does not provide: logged (a few times) so a game's failed probe is visible. */
static void wasapi_log_unsupported(const char *what, const void *iid)
{
    static _Atomic(unsigned) count;
    if (atomic_fetch_add(&count, 1) >= 24) return;
    const uint8_t *g = iid;
    if (!g) { fprintf(stderr, "[WASAPI] %s\n", what); return; }
    fprintf(stderr, "[WASAPI] %s {%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x} -> E_NOINTERFACE\n", what,
            g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

static uint64_t __attribute__((ms_abi)) wasapi_query(void *self, const void *iid,
                                                      void **output)
{
    if (!output) return E_POINTER;
    *output = NULL;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    void *selected = select_interface(owner, iid);
    if (!selected) { wasapi_log_unsupported("QueryInterface", iid); return E_NOINTERFACE; }
    wasapi_add_ref(selected);
    *output = selected;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) enumerator_get_default(void *self,
                                                               uint32_t flow,
                                                               uint32_t role,
                                                               void **device)
{
    (void)flow; (void)role;
    if (!device) return E_POINTER;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    wasapi_add_ref(&owner->device);
    *device = &owner->device;
    return S_OK;
}

/* GetDevice(id): there is one render endpoint, so every id names it. FMOD looks the default device up again by
 * the id GetId returned and gives up on WASAPI (silence) when this fails. */
static uint64_t __attribute__((ms_abi)) enumerator_get_device(void *self,
                                                              const uint16_t *id,
                                                              void **device)
{
    if (!device) return E_POINTER;
    *device = NULL;
    if (!id) return E_POINTER;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    wasapi_add_ref(&owner->device);
    *device = &owner->device;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) collection_get_count(void *self,
                                                             uint32_t *count)
{
    (void)self;
    if (!count) return E_POINTER;
    *count = 1;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) collection_item(void *self, uint32_t index,
                                                        void **device)
{
    if (!device) return E_POINTER;
    *device = NULL;
    if (index != 0) return E_INVALIDARG;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    wasapi_add_ref(&owner->device);
    *device = &owner->device;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) enumerator_enum_endpoints(
    void *self, uint32_t flow, uint32_t state_mask, void **collection)
{
    (void)flow;
    (void)state_mask;
    if (!collection) return E_POINTER;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    wasapi_add_ref(&owner->collection);
    *collection = &owner->collection;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) enumerator_notify(void *self, void *callback)
{ (void)self; (void)callback; return S_OK; }

static BeerWasapi *wasapi_owner_new(void);

static uint64_t __attribute__((ms_abi)) device_activate(void *self, const void *iid,
                                                        uint32_t context,
                                                        void *parameters,
                                                        void **object)
{
    (void)parameters;
    if (!object) return E_POINTER;
    *object = NULL;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    void *selected = select_interface(owner, iid);
    /* Every Activate(IAudioClient) creates an independent client, as on Windows: engines open several streams on
     * one endpoint, and handing back the same, already initialized client made Initialize fail
     * (AUDCLNT_E_ALREADY_INITIALIZED) and RE9's audio retry it about 1700 times. */
    BeerWasapi *fresh = NULL;
    if (selected && selected == (void *)&owner->audio_client) {
        fresh = wasapi_owner_new();
        if (!fresh) return E_OUTOFMEMORY;
        selected = &fresh->audio_client;
    }
    static atomic_uint diagnostics;
    unsigned diagnostic = atomic_fetch_add_explicit(&diagnostics, 1,
                                                     memory_order_relaxed);
    if (diagnostic < 32) {
        const uint8_t zero[16] = {0};
        const uint8_t *id = iid ? iid : zero;
        fprintf(stderr,
                "[WASAPI] IMMDevice::Activate context=0x%x "
                "iid=%02x%02x%02x%02x-%02x%02x-%02x%02x-"
                "%02x%02x-%02x%02x%02x%02x%02x%02x -> %s\n",
                context, id[3], id[2], id[1], id[0], id[5], id[4],
                id[7], id[6], id[8], id[9], id[10], id[11], id[12],
                id[13], id[14], id[15], selected ? "S_OK" : "E_NOINTERFACE");
    }
    if (!selected) return E_NOINTERFACE;
    if (!fresh) wasapi_add_ref(selected);            /* a fresh client starts with its one reference */
    *object = selected;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) device_get_state(void *self, uint32_t *state)
{ (void)self; if (!state) return E_POINTER; *state = 1; return S_OK; }
/* Strings handed to the guest are released with CoTaskMemFree (free). */
static uint16_t *wasapi_wide_dup(const char *text)
{
    size_t n = strlen(text);
    uint16_t *wide = calloc(n + 1, sizeof(*wide));
    for (size_t i = 0; wide && i < n; ++i) wide[i] = (uint8_t)text[i];
    return wide;
}

static uint64_t __attribute__((ms_abi)) device_open_property_store(void *self, uint32_t access, void **store)
{
    (void)access;
    if (!store) return E_POINTER;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    wasapi_add_ref(&owner->property_store);
    *store = &owner->property_store;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) device_get_id(void *self, uint16_t **id)
{
    (void)self;
    if (!id) return E_POINTER;
    *id = wasapi_wide_dup("{0.0.0.00000000}.{beer00000-0000-0000-0000-000000000001}");
    return *id ? S_OK : E_FAIL;
}

/* IPropertyStore of the endpoint. Each key answers with its Windows type:
 *  - device and interface names (PKEY_Device_*, PKEY_DeviceInterface_FriendlyName): VT_LPWSTR;
 *  - PKEY_AudioEngine_DeviceFormat / _OEMFormat: VT_BLOB with the endpoint's WAVEFORMATEXTENSIBLE, 48 kHz
 *    stereo 32-bit float as Windows audio devices report it. Audio engines derive their stream format from it:
 *    Wwise keeps the container and only switches the subtype to float, so a 16-bit PCM device format turned into
 *    an invalid 16-bit "float" format that Initialize rejected, and RE9 retried forever. Float streams are
 *    accepted and converted to PCM16 on release;
 *  - PKEY_AudioEndpoint_FormFactor (Speakers) and _PhysicalSpeakers (front left + right): VT_UI4;
 *  - anything else: VT_EMPTY, as Windows returns for a property the device does not have.
 * Answering every key with the name made audio engines read a string as a format blob (RE9 crashed reading
 * WAVEFORMATEX.nChannels through a null pointer). Strings and blobs are CoTaskMem (host heap) allocations,
 * released by PropVariantClear. */
static const uint8_t pkey_device_name_fmtid[16] = {        /* {a45c254e-df1c-4efd-8020-67d146a850e0} */
    0x4e,0x25,0x5c,0xa4,0x1c,0xdf,0xfd,0x4e,0x80,0x20,0x67,0xd1,0x46,0xa8,0x50,0xe0
};
static const uint8_t pkey_interface_name_fmtid[16] = {     /* {026e516e-b814-414b-83cd-856d6fef4822} */
    0x6e,0x51,0x6e,0x02,0x14,0xb8,0x4b,0x41,0x83,0xcd,0x85,0x6d,0x6f,0xef,0x48,0x22
};
static const uint8_t pkey_device_format_fmtid[16] = {      /* {f19f064d-082c-4e27-bc73-6882a1bb8e4c} */
    0x4d,0x06,0x9f,0xf1,0x2c,0x08,0x27,0x4e,0xbc,0x73,0x68,0x82,0xa1,0xbb,0x8e,0x4c
};
static const uint8_t pkey_oem_format_fmtid[16] = {         /* {e4870e26-3cc5-4cd2-ba46-ca0a9a70ed04} */
    0x26,0x0e,0x87,0xe4,0xc5,0x3c,0xd2,0x4c,0xba,0x46,0xca,0x0a,0x9a,0x70,0xed,0x04
};
static const uint8_t pkey_endpoint_fmtid[16] = {           /* {1da5d803-d492-4edd-8c23-e0c0ffee7f0e} */
    0x03,0xd8,0xa5,0x1d,0x92,0xd4,0xdd,0x4e,0x8c,0x23,0xe0,0xc0,0xff,0xee,0x7f,0x0e
};
static const uint8_t ksdataformat_subtype_float[16] = {    /* {00000003-0000-0010-8000-00aa00389b71} */
    0x03,0x00,0x00,0x00,0x00,0x00,0x10,0x00,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71
};

static uint64_t __attribute__((ms_abi)) store_get_count(void *self, uint32_t *count)
{ (void)self; if (!count) return E_POINTER; *count = 0; return S_OK; }
static uint64_t __attribute__((ms_abi)) store_get_at(void *self, uint32_t index, void *key)
{ (void)self; (void)index; (void)key; return E_FAIL; }
static uint64_t __attribute__((ms_abi)) store_get_value(void *self, const void *key, uint8_t *value)
{
    (void)self;
    if (!value || !key) return E_POINTER;
    memset(value, 0, 24);                                  /* PROPVARIANT: vt at +0, value at +8 */
    const uint8_t *fmtid = key;
    uint32_t pid;
    memcpy(&pid, fmtid + 16, 4);
    if (!memcmp(fmtid, pkey_device_name_fmtid, 16) || !memcmp(fmtid, pkey_interface_name_fmtid, 16)) {
        uint16_t *name = wasapi_wide_dup("Beer Audio Output");
        if (!name) return E_OUTOFMEMORY;
        *(uint16_t *)value = 31;                           /* VT_LPWSTR */
        *(uint16_t **)(value + 8) = name;
        return S_OK;
    }
    if (!memcmp(fmtid, pkey_device_format_fmtid, 16) || !memcmp(fmtid, pkey_oem_format_fmtid, 16)) {
        uint8_t *format = calloc(1, 40);                   /* WAVEFORMATEXTENSIBLE */
        if (!format) return E_OUTOFMEMORY;
        const WaveFormat base = {0xfffe, 2, 48000, 384000, 8, 32, 22};
        const uint16_t valid_bits = 32;
        const uint32_t channel_mask = 3;                   /* SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT */
        memcpy(format, &base, sizeof(base));
        memcpy(format + 18, &valid_bits, 2);
        memcpy(format + 20, &channel_mask, 4);
        memcpy(format + 24, ksdataformat_subtype_float, 16);
        *(uint16_t *)value = 65;                           /* VT_BLOB: cbSize at +8, pBlobData at +16 */
        *(uint32_t *)(value + 8) = 40;
        *(uint8_t **)(value + 16) = format;
        return S_OK;
    }
    if (!memcmp(fmtid, pkey_endpoint_fmtid, 16) && (pid == 0 || pid == 3)) {
        *(uint16_t *)value = 19;                           /* VT_UI4 */
        *(uint32_t *)(value + 8) = pid == 0 ? 1u : 3u;     /* FormFactor Speakers / front left + right */
        return S_OK;
    }
    return S_OK;                                           /* VT_EMPTY */
}
static uint64_t __attribute__((ms_abi)) store_ok(void *self, ...)
{ (void)self; return S_OK; }

/* IAudioSessionControl: one always-active session; names and notifications are accepted and ignored. */
static uint64_t __attribute__((ms_abi)) session_get_state(void *self, int *state)
{ (void)self; if (!state) return E_POINTER; *state = 1; return S_OK; }   /* AudioSessionStateActive */
static uint64_t __attribute__((ms_abi)) session_get_string(void *self, uint16_t **text)
{ (void)self; if (!text) return E_POINTER; *text = wasapi_wide_dup(""); return *text ? S_OK : E_FAIL; }
static uint64_t __attribute__((ms_abi)) session_get_grouping(void *self, uint8_t *guid)
{ (void)self; if (!guid) return E_POINTER; memset(guid, 0, 16); return S_OK; }
static uint64_t __attribute__((ms_abi)) session_ok(void *self, ...)
{ (void)self; return S_OK; }

/* Mono or stereo 16-bit PCM (returns 1) or 32-bit float (returns 2): WAVE_FORMAT_PCM / WAVE_FORMAT_IEEE_FLOAT, or
 * WAVE_FORMAT_EXTENSIBLE with the matching KSDATAFORMAT_SUBTYPE (FMOD Ex always uses the extensible form, and asks
 * for float in the systems it opens after the first). Float packets are converted to PCM16 in ReleaseBuffer. */
static int supported_format(const WaveFormat *format)
{
    if (!format || format->channels < 1 || format->channels > 2 || !format->rate ||
        (format->bits != 16 && format->bits != 32) ||
        format->block_align != format->channels * (format->bits / 8u))
        return 0;
    const int kind = format->bits == 16 ? 1 : 2;
    if (format->tag == (kind == 1 ? 1 : 3)) return kind;
    if (format->tag != 0xfffe || format->extra < 22) return 0;
    static const uint8_t subtype_tail[14] = {0x00,0x00, 0x00,0x00, 0x10,0x00,
                                             0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71};
    const uint8_t *extensible = (const uint8_t *)format + sizeof(*format);
    uint16_t valid_bits;
    memcpy(&valid_bits, extensible, sizeof(valid_bits));
    return (valid_bits == 0 || valid_bits == format->bits) &&
           extensible[6] == (kind == 1 ? 1 : 3) && !memcmp(extensible + 8, subtype_tail, 14) ? kind : 0;
}

static uint64_t audio_client_initialize_body(BeerWasapi *owner, uint32_t share_mode, int64_t buffer_duration,
                                             const WaveFormat *format);
static uint64_t __attribute__((ms_abi)) audio_client_initialize(
    void *self, uint32_t share_mode, uint32_t stream_flags,
    int64_t buffer_duration, int64_t periodicity, const WaveFormat *format,
    const void *session_guid)
{
    (void)session_guid;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    const uint64_t result = audio_client_initialize_body(owner, share_mode, buffer_duration, format);
    fprintf(stderr,
            "[WASAPI] IAudioClient::Initialize mode=%u flags=0x%x "
            "duration=%lld periodicity=%lld format=%u/%u/%u/%u -> 0x%llx\n",
            share_mode, stream_flags, (long long)buffer_duration,
            (long long)periodicity, format ? format->tag : 0,
            format ? format->channels : 0, format ? format->rate : 0,
            format ? format->bits : 0, (unsigned long long)result);
    return result;
}
static uint64_t audio_client_initialize_body(BeerWasapi *owner, uint32_t share_mode, int64_t buffer_duration,
                                             const WaveFormat *format)
{
    if (owner->initialized) return AUDCLNT_E_ALREADY_INITIALIZED;
    const int kind = supported_format(format);
    if (!kind) {
        static int logged;
        if (format && logged++ < 4) {
            const uint8_t *bytes = (const uint8_t *)format;
            const unsigned size = 18u + (format->tag == 0xfffe ? format->extra : 0u);
            fprintf(stderr, "[WASAPI] unsupported format bytes:");
            for (unsigned i = 0; i < size && i < 40; ++i) fprintf(stderr, " %02x", bytes[i]);
            fprintf(stderr, "\n");
        }
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    /* The stream is always PCM16; a float client's packets are converted on release. */
    owner->format = *format;
    owner->format.tag = 1;
    owner->format.extra = 0;
    owner->format.bits = 16;
    owner->format.block_align = (uint16_t)(format->channels * 2u);
    owner->format.average_bytes = format->rate * owner->format.block_align;
    owner->float_client = kind == 2;
    owner->float_staging = kind == 2;
    uint64_t duration = buffer_duration > 0 ? (uint64_t)buffer_duration : UINT64_C(1000000);
    /* Shared mode never hands out less than a few device periods (Wine's drivers use three): RDR2 asks for one 10 ms
     * period, and with exactly 10 ms any scheduling hiccup leaves its mixer no room to write ahead. */
    if (share_mode == 0 && duration < UINT64_C(300000)) duration = UINT64_C(300000);
    owner->buffer_frames = (uint32_t)((duration * format->rate + 9999999u) / 10000000u);
    if (owner->buffer_frames < format->rate / 100u) owner->buffer_frames = format->rate / 100u;
    owner->stream = beer_audio_stream_open(format->rate, format->channels, "WASAPI");
    if (!owner->stream) return E_FAIL;
    owner->initialized = 1;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) audio_client_get_buffer_size(void *self,
                                                                     uint32_t *frames)
{
    BeerWasapi *owner = wasapi_interface(self)->owner;
    if (!frames) return E_POINTER;
    if (!owner->initialized) return AUDCLNT_E_NOT_INITIALIZED;
    *frames = owner->buffer_frames;
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) audio_client_get_latency(void *self, int64_t *latency)
{ if (!latency) return E_POINTER; if (!wasapi_interface(self)->owner->initialized) return AUDCLNT_E_NOT_INITIALIZED; *latency = 1000000; return S_OK; }
static uint32_t wasapi_current_padding(const BeerWasapi *owner)
{
    uint64_t submitted = atomic_load_explicit(&owner->submitted_frames,
                                              memory_order_acquire);
    uint64_t consumed = atomic_load_explicit(&owner->clock_frames,
                                             memory_order_acquire);
    uint64_t pending = submitted > consumed ? submitted - consumed : 0;
    if (pending > owner->buffer_frames) pending = owner->buffer_frames;
    return (uint32_t)pending;
}

static uint64_t __attribute__((ms_abi)) audio_client_get_padding(void *self, uint32_t *frames)
{
    if (!frames) return E_POINTER;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    if (!owner->initialized) return AUDCLNT_E_NOT_INITIALIZED;
    *frames = wasapi_current_padding(owner);
    if (getenv("BEER_WASAPI_DIAGNOSTICS")) {
        static atomic_uint diagnostics;
        unsigned index = atomic_fetch_add_explicit(
            &diagnostics, 1, memory_order_relaxed);
        if (index < 32)
            fprintf(stderr, "[WASAPI] IAudioClient::GetCurrentPadding -> %u\n",
                    *frames);
    }
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) audio_client_is_supported(void *self,
    uint32_t mode, const WaveFormat *format, WaveFormat **closest)
{ (void)self; (void)mode; if (closest) *closest=NULL; return supported_format(format) ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT; }
static uint64_t __attribute__((ms_abi)) audio_client_get_mix_format(void *self,
                                                                    WaveFormat **format)
{
    /* The shared-mode mix format on Windows is always 32-bit float WAVE_FORMAT_EXTENSIBLE, and engines build
     * their stream format from it: Wwise copies the base fields and marks the result float, so the old 16-bit
     * PCM mix format became an invalid 16-bit "float" request that Initialize rejected (RE9 retried forever).
     * Float streams are accepted and converted to PCM16 on release. */
    (void)self;
    if (!format) return E_POINTER;
    uint8_t *mix = calloc(1, 40);                          /* WAVEFORMATEXTENSIBLE, CoTaskMem (host heap) */
    if (!mix) return E_FAIL;
    const WaveFormat base = {0xfffe, 2, 48000, 384000, 8, 32, 22};
    const uint16_t valid_bits = 32;
    const uint32_t channel_mask = 3;                       /* SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT */
    memcpy(mix, &base, sizeof(base));
    memcpy(mix + 18, &valid_bits, 2);
    memcpy(mix + 20, &channel_mask, 4);
    memcpy(mix + 24, ksdataformat_subtype_float, 16);
    *format = (WaveFormat *)mix;
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) audio_client_get_period(void *self,
    int64_t *default_period, int64_t *minimum_period)
{ (void)self; if(default_period)*default_period=100000; if(minimum_period)*minimum_period=100000; return S_OK; }

/* "Sound follows game speed" (audio/audio_backend.c) and the game's scaled clock (platform/beer_time.c); weak so the
 * unit tests link without the loader. */
int beer_audio_speed_permille(void) __attribute__((weak));
uint64_t beer_time_monotonic_ns_for(int clock) __attribute__((weak));
static uint64_t wasapi_speed(void)
{
    const int speed = beer_audio_speed_permille ? beer_audio_speed_permille() : 1000;
    return speed >= 50 && speed <= 10000 ? (uint64_t)speed : 1000u;
}

/* Audio kept queued at the sound server beyond the client's own buffer (BEER_AUDIO_LATENCY_MS, default 40). */
static unsigned latency_margin_ms(void)
{
    static int margin = -1;
    if (margin < 0) {
        const char *value = getenv("BEER_AUDIO_LATENCY_MS");
        margin = value ? atoi(value) : 40;
        if (margin < 0) margin = 0;
        if (margin > 500) margin = 500;
    }
    return (unsigned)margin;
}

static void *wasapi_event_worker(void *opaque)
{
    BeerWasapi *owner = opaque;
    const struct timespec period = {0, 10000000}; /* 10 ms device period */
    struct timespec last_tick;
    clock_gettime(CLOCK_MONOTONIC, &last_tick);
    while (atomic_load_explicit(&owner->worker_running, memory_order_acquire)) {
        nanosleep(&period, NULL);
        /* A late tick (busy CPU) must still advance the device clock by the real time that passed. A fixed 10 ms step
         * made the game believe the buffer was fuller than the sound server's was, so it mixed too little audio and
         * the stream ran dry (the audible blip when the load rises). */
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t elapsed_ns = (int64_t)(now_ts.tv_sec - last_tick.tv_sec) * 1000000000ll + (now_ts.tv_nsec - last_tick.tv_nsec);
        last_tick = now_ts;
        if (!atomic_load_explicit(&owner->started, memory_order_acquire)) continue;
        if (elapsed_ns < 10000000ll) elapsed_ns = 10000000ll;
        if (elapsed_ns > 200000000ll) elapsed_ns = 200000000ll;
        /* A render endpoint's clock reports the position consumed from its
         * submitted stream, not wall-clock time since Start. Cap the synthetic
         * device period at the number of frames actually released by the
         * render client so media schedulers cannot observe unsubmitted audio. */
        uint32_t rate = owner->format.rate ? owner->format.rate : 48000;
        uint64_t current = atomic_load_explicit(&owner->clock_frames,
                                                memory_order_relaxed);
        uint64_t submitted = atomic_load_explicit(&owner->submitted_frames,
                                                  memory_order_acquire);
        /* The device position follows what the sound server has really played, plus a fixed margin.  The game
         * keeps padding = submitted - position below its buffer size, so the server always holds margin + buffer
         * of audio.  A wall-clock position let the game run only ~a buffer ahead of real time: PipeWire, which
         * pulls ~21 ms quanta, found the stream empty on nearly every cycle (crackling, dropouts).  Following the
         * server also keeps it locked to the sound card's clock over long sessions. */
        int exact = 0;
        uint64_t heard = beer_audio_stream_bytes_heard(owner->stream, &exact);
        uint64_t advanced;
        /* At a game speed other than 1x (sound following it) the stream is consumed that much faster: the margin
         * stays the same length of real time and the fallback clock advances at the game's rate. */
        const uint64_t speed = wasapi_speed();
        if (exact && owner->format.block_align) {
            advanced = heard / owner->format.block_align + (uint64_t)latency_margin_ms() * rate / 1000u * speed / 1000u;
            if (advanced < current) advanced = current;
        } else {
            advanced = current + (uint64_t)elapsed_ns * rate / 1000000000ull * speed / 1000u;
        }
        if (advanced > submitted) advanced = submitted;
        atomic_store_explicit(&owner->clock_frames, advanced,
                              memory_order_release);
        uint64_t event = atomic_load_explicit(&owner->event_handle,
                                              memory_order_acquire);
        if (event && g_signal_event) {
            g_signal_event(event);
            static atomic_uint diagnostics;
            unsigned index = atomic_fetch_add_explicit(&diagnostics, 1,
                                                        memory_order_relaxed);
            if (getenv("BEER_WASAPI_DIAGNOSTICS") && index < 16)
                fprintf(stderr, "[WASAPI] periodic event=%#llx position=%llu\n",
                        (unsigned long long)event,
                        (unsigned long long)atomic_load_explicit(
                            &owner->clock_frames, memory_order_relaxed));
        }
    }
    return NULL;
}

static uint64_t __attribute__((ms_abi)) audio_client_start(void *self)
{
    BeerWasapi *owner = wasapi_interface(self)->owner;
    if (!owner->initialized) return AUDCLNT_E_NOT_INITIALIZED;
    atomic_store_explicit(&owner->started, 1, memory_order_release);
    uint64_t event = atomic_load_explicit(&owner->event_handle,
                                          memory_order_acquire);
    if (getenv("BEER_WASAPI_DIAGNOSTICS"))
        fprintf(stderr, "[WASAPI] IAudioClient::Start event=%#llx\n",
                (unsigned long long)event);
    if (event && g_signal_event) g_signal_event(event);
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) audio_client_stop(void *self)
{
    BeerWasapi *owner=wasapi_interface(self)->owner;
    if(!owner->initialized)return AUDCLNT_E_NOT_INITIALIZED;
    atomic_store_explicit(&owner->started, 0, memory_order_release);
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) audio_client_reset(void *self)
{
    BeerWasapi *owner=wasapi_interface(self)->owner;
    if(!owner->initialized)return AUDCLNT_E_NOT_INITIALIZED;
    beer_audio_stream_reset(owner->stream);
    atomic_store_explicit(&owner->submitted_frames, 0, memory_order_release);
    atomic_store_explicit(&owner->clock_frames, 0, memory_order_release);
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) audio_client_set_event(void *self, uint64_t event)
{
    BeerWasapi *owner = wasapi_interface(self)->owner;
    if (!event) return E_INVALIDARG;
    atomic_store_explicit(&owner->event_handle, event, memory_order_release);
    if (getenv("BEER_WASAPI_DIAGNOSTICS"))
        fprintf(stderr, "[WASAPI] IAudioClient::SetEventHandle(%#llx)\n",
                (unsigned long long)event);
    if (atomic_load_explicit(&owner->started, memory_order_acquire) &&
        g_signal_event) g_signal_event(event);
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) audio_client_get_service(void *self,
                                                                 const void *iid,
                                                                 void **service)
{
    if (!service) return E_POINTER;
    *service = NULL;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    void *selected = select_interface(owner, iid);
    if (selected != &owner->render_client && selected != &owner->audio_clock && selected != &owner->session) {
        wasapi_log_unsupported("IAudioClient::GetService", iid);
        return E_NOINTERFACE;
    }
    if (getenv("BEER_WASAPI_DIAGNOSTICS"))
        fprintf(stderr, "[WASAPI] IAudioClient::GetService -> %s\n",
                selected == &owner->render_client ? "render" : selected == &owner->session ? "session" : "clock");
    wasapi_add_ref(selected);
    *service = selected;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) render_get_buffer(void *self, uint32_t frames,
                                                           uint8_t **data)
{
    if (!data) return E_POINTER;
    *data = NULL;
    BeerWasapi *owner = wasapi_interface(self)->owner;
    if (!owner->initialized) return AUDCLNT_E_NOT_INITIALIZED;
    if (owner->acquired_buffer) return AUDCLNT_E_OUT_OF_ORDER;
    /* Zero frames is a valid request (the buffer is full): FMOD makes it every time it has filled the whole buffer
     * and treats a failure as a lost device, closing and reopening its output about once a second. */
    if (frames > owner->buffer_frames) return AUDCLNT_E_BUFFER_SIZE_ERROR;
    /* Reserve engine-mix staging capacity in addition to the endpoint's
     * declared PCM payload. Some clients perform an in-place float-to-PCM
     * conversion in the render packet; ReleaseBuffer still submits only the
     * byte count described by WAVEFORMATEX. */
    size_t staging_align = (size_t)owner->format.channels * sizeof(float);
    if (staging_align < owner->format.block_align)
        staging_align = owner->format.block_align;
    size_t capacity = (size_t)(frames ? frames : 1) * staging_align;
    owner->acquired_buffer = calloc(1, capacity);
    if (!owner->acquired_buffer) return E_FAIL;
    owner->acquired_frames = frames;
    owner->acquired_capacity = capacity;
    *data = owner->acquired_buffer;
    if (getenv("BEER_WASAPI_DIAGNOSTICS")) {
        static atomic_uint diagnostics;
        unsigned index = atomic_fetch_add_explicit(
            &diagnostics, 1, memory_order_relaxed);
        if (index < 32)
            fprintf(stderr,
                    "[WASAPI] IAudioRenderClient::GetBuffer frames=%u\n",
                    frames);
    }
    return S_OK;
}

int16_t beer_wasapi_float_bits_to_s16(uint32_t bits)
{
    uint32_t sign = bits >> 31;
    uint32_t exponent = (bits >> 23) & UINT32_C(0xff);
    uint32_t fraction = bits & UINT32_C(0x7fffff);

    /* Silence denormals and NaNs. Infinities and values at or beyond unity
     * saturate, matching a conventional float engine-mix conversion. */
    if (!exponent || (exponent == UINT32_C(0xff) && fraction)) return 0;
    if (exponent >= 127)
        return sign ? INT16_MIN : INT16_MAX;
    if (exponent <= 111) return 0;

    uint32_t mantissa = UINT32_C(0x800000) | fraction;
    uint32_t shift = 135 - exponent;
    uint32_t magnitude = (mantissa + (UINT32_C(1) << (shift - 1))) >> shift;
    if (sign)
        return magnitude >= 32768 ? INT16_MIN : (int16_t)-(int32_t)magnitude;
    return magnitude >= 32767 ? INT16_MAX : (int16_t)magnitude;
}

static int convert_float_staging_packet(BeerWasapi *owner, uint32_t frames)
{
    if (owner->format.tag != 1 || owner->format.bits != 16 ||
        !owner->format.channels ||
        owner->format.block_align != owner->format.channels * sizeof(int16_t))
        return 0;

    size_t samples = (size_t)frames * owner->format.channels;
    size_t float_bytes = samples * sizeof(uint32_t);
    size_t pcm_bytes = samples * sizeof(int16_t);
    if (owner->acquired_capacity < float_bytes || pcm_bytes >= float_bytes)
        return 0;
    if (owner->float_client) goto convert;

    /* A PCM16 client normally writes only the declared packet bytes. Some
     * engine mixers use the extra endpoint buffer capacity as an in-place
     * float staging area before conversion. Detect that representation from
     * the complete packet instead of selecting behavior by executable name. */
    size_t tail_nonzero = 0;
    for (size_t offset = pcm_bytes; offset < float_bytes; ++offset)
        tail_nonzero += owner->acquired_buffer[offset] != 0;
    /* The tail only proves the float layout while the sound is playing; the last packet of a short sound has a silent
     * tail and was mistaken for PCM16, which played raw float bits as a click. Once seen, the layout is sticky. */
    if (!tail_nonzero && !owner->float_staging) return 0;

    size_t finite_unit_samples = 0;
    for (size_t sample = 0; sample < samples; ++sample) {
        uint32_t bits;
        memcpy(&bits, owner->acquired_buffer + sample * sizeof(bits), sizeof(bits));
        uint32_t absolute = bits & UINT32_C(0x7fffffff);
        uint32_t exponent = absolute & UINT32_C(0x7f800000);
        if (exponent != UINT32_C(0x7f800000) &&
            absolute <= UINT32_C(0x3f800000))
            ++finite_unit_samples;
    }
    if (finite_unit_samples < samples * 7u / 8u) return 0;

    owner->float_staging = 1;
convert:
    for (size_t sample = 0; sample < samples; ++sample) {
        uint32_t bits;
        int16_t pcm;
        memcpy(&bits, owner->acquired_buffer + sample * sizeof(bits), sizeof(bits));
        pcm = beer_wasapi_float_bits_to_s16(bits);
        memcpy(owner->acquired_buffer + sample * sizeof(pcm), &pcm, sizeof(pcm));
    }

    if (getenv("BEER_WASAPI_DIAGNOSTICS")) {
        static atomic_uint diagnostics;
        unsigned index = atomic_fetch_add_explicit(
            &diagnostics, 1, memory_order_relaxed);
        if (index < 8)
            fprintf(stderr,
                    "[WASAPI] converted detected float staging to PCM16 (%zu samples)\n",
                    samples);
    }
    return 1;
}

static void diagnose_render_packet(const BeerWasapi *owner, uint32_t frames,
                                   uint32_t flags, size_t bytes)
{
    const char *setting = getenv("BEER_WASAPI_PACKET_DIAGNOSTICS");
    if (!setting || setting[0] != '1' || (flags & 2u) || !frames) return;

    static atomic_uint packet_count;
    unsigned packet = atomic_fetch_add_explicit(&packet_count, 1,
                                                memory_order_relaxed) + 1;
    if (packet > 64) return;

    uint32_t pcm_peak = 0;
    size_t pcm_nonzero = 0;
    size_t pcm_clipped = 0;
    for (size_t offset = 0; offset + sizeof(int16_t) <= bytes;
         offset += sizeof(int16_t)) {
        int16_t sample;
        memcpy(&sample, owner->acquired_buffer + offset, sizeof(sample));
        int32_t magnitude = sample < 0 ? -(int32_t)sample : sample;
        if ((uint32_t)magnitude > pcm_peak) pcm_peak = (uint32_t)magnitude;
        if (sample) pcm_nonzero++;
        if (magnitude >= 32760) pcm_clipped++;
    }

    /* Inspect possible IEEE-754 staging values without converting them so
     * this diagnostic remains safe in the loader's no-SIMD boundary. */
    size_t float_values = 0;
    size_t float_unit_range = 0;
    size_t float_nan_or_inf = 0;
    for (size_t offset = 0; offset + sizeof(uint32_t) <= owner->acquired_capacity;
         offset += sizeof(uint32_t)) {
        uint32_t bits;
        memcpy(&bits, owner->acquired_buffer + offset, sizeof(bits));
        uint32_t absolute = bits & UINT32_C(0x7fffffff);
        if (absolute) float_values++;
        if ((absolute & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000))
            float_nan_or_inf++;
        else if (absolute <= UINT32_C(0x3f800000))
            float_unit_range++;
    }

    size_t staging_tail_nonzero = 0;
    for (size_t offset = bytes; offset < owner->acquired_capacity; ++offset)
        if (owner->acquired_buffer[offset]) staging_tail_nonzero++;

    fprintf(stderr,
            "[WASAPI PACKET] index=%u frames=%u bytes=%zu capacity=%zu "
            "pcm-nonzero=%zu pcm-peak=%u pcm-clipped=%zu "
            "float-nonzero=%zu float-unit=%zu float-nan-inf=%zu tail-nonzero=%zu\n",
            packet, frames, bytes, owner->acquired_capacity, pcm_nonzero,
            pcm_peak, pcm_clipped, float_values, float_unit_range,
            float_nan_or_inf, staging_tail_nonzero);
}

/* BEER_WASAPI_DUMP=<dir>: every released packet as the client wrote it (float clients: interleaved f32 before the
 * PCM16 conversion; silent packets as zeros) to <dir>/wasapi-<pid>-<stream>.raw, to tell a damaged game mix from
 * damage done on the way to the sound server. */
static void dump_render_packet(BeerWasapi *owner, uint32_t frames, uint32_t flags)
{
    static const char *dir;
    static int checked;
    if (!checked) { dir = getenv("BEER_WASAPI_DUMP"); checked = 1; }
    if (!dir || !*dir || !frames) return;
    if (!owner->dump) {
        char path[512];
        snprintf(path, sizeof(path), "%s/wasapi-%d-%p-%uch-%uhz-%s.raw", dir, (int)getpid(), (void *)owner,
                 owner->format.channels, owner->format.rate, owner->float_client ? "f32" : "s16");
        owner->dump = fopen(path, "wb");
        if (!owner->dump) return;
        fprintf(stderr, "[WASAPI] dumping released packets to %s\n", path);
    }
    const size_t bytes = (size_t)frames * owner->format.channels * (owner->float_client ? 4u : 2u);
    if (flags & 2u) {
        static const uint8_t zero[4096];
        for (size_t left = bytes; left; ) { size_t n = left < sizeof(zero) ? left : sizeof(zero); fwrite(zero, 1, n, owner->dump); left -= n; }
    } else {
        fwrite(owner->acquired_buffer, 1, bytes, owner->dump);
    }
}

static uint64_t __attribute__((ms_abi)) render_release_buffer(void *self,
                                                               uint32_t frames,
                                                               uint32_t flags)
{
    BeerWasapi *owner = wasapi_interface(self)->owner;
    if (!owner->acquired_buffer || frames > owner->acquired_frames)
        return AUDCLNT_E_OUT_OF_ORDER;
    size_t bytes = (size_t)frames * owner->format.block_align;
    diagnose_render_packet(owner, frames, flags, bytes);
    dump_render_packet(owner, frames, flags);
    if (frames) {
        /* A silent packet still has to reach the sound server as zeros: dropping it starves the stream and the
         * restart after the gap clicks. */
        if (flags & 2u) memset(owner->acquired_buffer, 0, bytes);
        else convert_float_staging_packet(owner, frames);
        if (!beer_audio_stream_submit(owner->stream, owner->acquired_buffer, bytes, 1, NULL, NULL))
            return E_FAIL;
    }
    owner->submitted_frames += frames;
    if (getenv("BEER_WASAPI_DIAGNOSTICS")) {
        static atomic_uint diagnostics;
        unsigned index = atomic_fetch_add_explicit(
            &diagnostics, 1, memory_order_relaxed);
        if (index < 32)
            fprintf(stderr,
                    "[WASAPI] IAudioRenderClient::ReleaseBuffer frames=%u "
                    "flags=0x%x total=%llu\n",
                    frames, flags,
                    (unsigned long long)owner->submitted_frames);
    }
    free(owner->acquired_buffer);
    owner->acquired_buffer = NULL;
    owner->acquired_frames = 0;
    owner->acquired_capacity = 0;
    return S_OK;
}

static uint64_t __attribute__((ms_abi)) clock_get_frequency(void *self, uint64_t *frequency)
{ BeerWasapi *o=wasapi_interface(self)->owner; if(!frequency)return E_POINTER; *frequency=o->format.rate ? o->format.rate : 48000; return S_OK; }
static uint64_t __attribute__((ms_abi)) clock_get_position(void *self,
                                                           uint64_t *position,
                                                           uint64_t *qpc)
{
    BeerWasapi *owner = wasapi_interface(self)->owner;
    if (!position) return E_POINTER;
    *position = atomic_load_explicit(&owner->clock_frames, memory_order_acquire);
    if (qpc) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        /* IAudioClock::GetPosition reports the correlation timestamp as the
         * performance counter converted to 100-nanosecond units (Beer's QPC
         * is 10 MHz, so the same numbers QueryPerformanceCounter returns; the
         * old nanosecond value was 100 times too large). It comes from the
         * game's scaled clock, which runs at the game speed. */
        const uint64_t ns = beer_time_monotonic_ns_for ? beer_time_monotonic_ns_for(1 /* BEER_CLOCK_QPC */)
                                                       : (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
        *qpc = ns / 100u;
    }
    static atomic_uint diagnostics;
    unsigned index = atomic_fetch_add_explicit(&diagnostics, 1, memory_order_relaxed);
    if (index < 32)
        fprintf(stderr, "[WASAPI] IAudioClock::GetPosition -> %llu\n",
                (unsigned long long)*position);
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) clock_get_characteristics(void *self,
                                                                  uint32_t *flags)
{ (void)self; if(!flags)return E_POINTER; *flags=1; return S_OK; }

static void *enumerator_vtable[8] = {
    wasapi_query, wasapi_add_ref, wasapi_release, enumerator_enum_endpoints,
    enumerator_get_default, enumerator_get_device, enumerator_notify, enumerator_notify
};
static void *collection_vtable[5] = {
    wasapi_query, wasapi_add_ref, wasapi_release,
    collection_get_count, collection_item
};
static void *device_vtable[7] = {
    wasapi_query, wasapi_add_ref, wasapi_release, device_activate,
    device_open_property_store, device_get_id, device_get_state
};
static void *property_store_vtable[8] = {
    wasapi_query, wasapi_add_ref, wasapi_release, store_get_count, store_get_at, store_get_value, store_ok, store_ok
};
/* The only endpoint is the render device: eRender (0). */
static uint64_t __attribute__((ms_abi)) endpoint_get_data_flow(void *self, uint32_t *flow)
{ (void)self; if (!flow) return E_POINTER; *flow = 0; return S_OK; }
static void *endpoint_vtable[4] = {
    wasapi_query, wasapi_add_ref, wasapi_release, endpoint_get_data_flow
};
static void *session_vtable[12] = {
    wasapi_query, wasapi_add_ref, wasapi_release, session_get_state, session_get_string, session_ok,
    session_get_string, session_ok, session_get_grouping, session_ok, session_ok, session_ok
};
static void *audio_client_vtable[15] = {
    wasapi_query, wasapi_add_ref, wasapi_release, audio_client_initialize,
    audio_client_get_buffer_size, audio_client_get_latency, audio_client_get_padding,
    audio_client_is_supported, audio_client_get_mix_format, audio_client_get_period,
    audio_client_start, audio_client_stop, audio_client_reset,
    audio_client_set_event, audio_client_get_service
};
static void *render_client_vtable[5] = {
    wasapi_query, wasapi_add_ref, wasapi_release,
    render_get_buffer, render_release_buffer
};
static void *audio_clock_vtable[6] = {
    wasapi_query, wasapi_add_ref, wasapi_release,
    clock_get_frequency, clock_get_position, clock_get_characteristics
};

/* One Beer WASAPI object graph: enumerator, endpoint and one audio client with its services. */
static BeerWasapi *wasapi_owner_new(void)
{
    BeerWasapi *owner = calloc(1, sizeof(*owner));
    if (!owner) return NULL;
    atomic_init(&owner->references, 1);
    owner->enumerator = (BeerWasapiInterface){enumerator_vtable, owner};
    owner->collection = (BeerWasapiInterface){collection_vtable, owner};
    owner->device = (BeerWasapiInterface){device_vtable, owner};
    owner->audio_client = (BeerWasapiInterface){audio_client_vtable, owner};
    owner->render_client = (BeerWasapiInterface){render_client_vtable, owner};
    owner->audio_clock = (BeerWasapiInterface){audio_clock_vtable, owner};
    owner->session = (BeerWasapiInterface){session_vtable, owner};
    owner->property_store = (BeerWasapiInterface){property_store_vtable, owner};
    owner->endpoint = (BeerWasapiInterface){endpoint_vtable, owner};
    atomic_init(&owner->event_handle, 0);
    atomic_init(&owner->clock_frames, 0);
    atomic_init(&owner->started, 0);
    atomic_init(&owner->worker_running, 1);
    if (pthread_create(&owner->worker, NULL, wasapi_event_worker, owner) != 0) {
        atomic_store_explicit(&owner->worker_running, 0, memory_order_release);
        free(owner);
        return NULL;
    }
    return owner;
}

uint64_t beer_wasapi_create_instance(const void *class_id, const void *interface_id,
                                     void **object)
{
    if (!object) return E_POINTER;
    *object = NULL;
    if (!guid_equal(class_id, clsid_mmdevice_enumerator) ||
        !guid_equal(interface_id, iid_device_enumerator))
        return E_NOINTERFACE;
    BeerWasapi *owner = wasapi_owner_new();
    if (!owner) return E_FAIL;
    *object = &owner->enumerator;
    return S_OK;
}

/* ActivateAudioInterfaceAsync: activates an interface (IAudioClient and friends) on the render endpoint, like
 * IMMDevice::Activate, and reports it through an IActivateAudioInterfaceAsyncOperation passed to the caller's
 * IActivateAudioInterfaceCompletionHandler::ActivateCompleted. Windows completes on a worker thread; completing
 * before returning is equivalent for callers, which wait on their handler (Stellar Blade's audio reinitialisation
 * on focus change imports it by ordinal; missing, its delay-load raised an exception that ended the game). The
 * device path (default render device or a device id) is not distinguished: Beer has one render endpoint. */
typedef struct {
    void **vtbl;
    atomic_uint refs;
    uint64_t result;
    void *object;
} BeerActivateOperation;
static const uint8_t iid_activate_operation[16] =   /* {72a22d78-cde4-431d-b8cc-843a71199b6d} */
    { 0x78,0x2d,0xa2,0x72, 0xe4,0xcd, 0x1d,0x43, 0xb8,0xcc,0x84,0x3a,0x71,0x19,0x9b,0x6d };
static const uint8_t iid_unknown_wasapi[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
static const uint8_t iid_agile_object[16] =         /* {94ea2b94-e9cc-49e0-c0ff-ee64ca8f5b90} */
    { 0x94,0x2b,0xea,0x94, 0xcc,0xe9, 0xe0,0x49, 0xc0,0xff,0xee,0x64,0xca,0x8f,0x5b,0x90 };
typedef uint64_t __attribute__((ms_abi)) (*ComUnaryFn)(void *);
static uint64_t __attribute__((ms_abi)) activate_op_add_ref(BeerActivateOperation *op)
{ return atomic_fetch_add(&op->refs, 1) + 1; }
static uint64_t __attribute__((ms_abi)) activate_op_release(BeerActivateOperation *op)
{
    const unsigned left = atomic_fetch_sub(&op->refs, 1) - 1;
    if (!left) {
        if (op->object) ((ComUnaryFn)(*(void ***)op->object)[2])(op->object);
        free(op);
    }
    return left;
}
static uint64_t __attribute__((ms_abi)) activate_op_query(BeerActivateOperation *op, const void *iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!guid_equal(iid, iid_unknown_wasapi) && !guid_equal(iid, iid_activate_operation) &&
        !guid_equal(iid, iid_agile_object))
        return E_NOINTERFACE;
    activate_op_add_ref(op);
    *out = op;
    return S_OK;
}
static uint64_t __attribute__((ms_abi)) activate_op_get_result(BeerActivateOperation *op, uint64_t *hr, void **object)
{
    if (!hr || !object) return E_POINTER;
    *hr = (uint32_t)op->result;
    *object = op->object;
    if (op->object) ((ComUnaryFn)(*(void ***)op->object)[1])(op->object);      /* the caller's reference */
    return S_OK;
}
static void *activate_op_vtable[4] = {
    (void *)activate_op_query, (void *)activate_op_add_ref, (void *)activate_op_release, (void *)activate_op_get_result
};

uint64_t __attribute__((ms_abi)) beer_ActivateAudioInterfaceAsync(const uint16_t *device_path, const void *iid,
                                                                  void *parameters, void *completion_handler,
                                                                  void **operation)
{
    (void)device_path;
    if (!iid || !completion_handler || !operation) return E_POINTER;
    *operation = NULL;
    BeerActivateOperation *op = calloc(1, sizeof(*op));
    if (!op) return E_OUTOFMEMORY;
    op->vtbl = activate_op_vtable;
    atomic_init(&op->refs, 2);                         /* the caller's and the completion call's */
    BeerWasapi *owner = wasapi_owner_new();
    op->result = owner ? device_activate(&owner->device, iid, 0x17, parameters, &op->object) : E_OUTOFMEMORY;
    fprintf(stderr, "[WASAPI] ActivateAudioInterfaceAsync -> 0x%llx\n", (unsigned long long)op->result);
    *operation = op;
    typedef uint64_t __attribute__((ms_abi)) (*ActivateCompletedFn)(void *, void *);
    ((ActivateCompletedFn)(*(void ***)completion_handler)[3])(completion_handler, op);
    activate_op_release(op);
    return S_OK;
}

void beer_wasapi_set_event_signaler(BeerWasapiSignalEventFn signal_event)
{
    g_signal_event = signal_event;
}

void beer_wasapi_shutdown(void)
{
    if (beer_audio_available()) beer_audio_shutdown();
}

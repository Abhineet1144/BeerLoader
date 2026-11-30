/* DirectSound for 32-bit programs: IDirectSound8 / IDirectSoundBuffer8 objects in the 32-bit heap whose vtables point
 * at this layer's thunks, feeding Beer's sound-server streams like the 64-bit implementation in loader.c (a ring
 * buffer per secondary buffer; Unlock hands the written region to the stream, the play cursor follows what was
 * handed over). FitGirl/Inno installers play their music through BASS.dll, which loads dsound.dll dynamically and
 * has no other output: without it BASS_Init fails, so there is no music and the installer hides its music button.
 * Contract: Microsoft Learn "IDirectSound8 interface" / "IDirectSoundBuffer8 interface" and the DSBUFFERDESC,
 * DSCAPS, DSBCAPS and WAVEFORMATEX(-TENSIBLE) layouts (32-bit: every pointer is 4 bytes). */
#define W32_DS_METHODS  12
#define W32_DSB_METHODS 24
typedef struct {
    u32 vtable;                       /* what the guest sees; the rest is ours */
    u32 refs;
} W32DirectSound;
typedef struct {
    u32 vtable;
    u32 refs;
    u32 data;                         /* 32-bit heap ring (secondary buffers), handed out by Lock */
    u32 size, flags, rate;
    u16 channels, bits;
    u32 playing, looping;
    s32 volume, pan;                  /* hundredths of a dB (0 = full, -10000 = silent) */
    BeerAudioStream *stream;          /* host side: opened on Play */
    pthread_mutex_t lock;
} W32DsBuffer;
static u32 g_w32_ds_vtable, g_w32_dsb_vtable;
static W32DirectSound *g_w32_ds;

enum {
    W32_DSERR_INVALIDPARAM = 0x8878000au, W32_DSERR_OUTOFMEMORY = 0x8878000eu, W32_DSERR_BADFORMAT = 0x88780064u,
    W32_DSERR_UNSUPPORTED = 0x80004001u, W32_DSERR_NOAGGREGATION = 0x80040110u,
};

/* WAVEFORMATEX at `p`: 16-bit integer PCM (WAVE_FORMAT_PCM or EXTENSIBLE with the PCM subtype) is what the stream
 * backend plays; anything else is DSERR_BADFORMAT and BASS retries with 16-bit. */
static int w32_ds_read_format(u32 p, u32 *rate, u16 *channels, u16 *bits)
{
    const u8 *f = (const u8 *)(uintptr_t)p;
    if (!f) return 0;
    const u16 tag = *(const u16 *)f;
    *channels = *(const u16 *)(f + 2);
    *rate = *(const u32 *)(f + 4);
    *bits = *(const u16 *)(f + 14);
    if (tag == 0xFFFE) {                                         /* WAVE_FORMAT_EXTENSIBLE: SubFormat at +24 */
        if (*(const u16 *)(f + 16) < 22 || *(const u32 *)(f + 24) != 1) return 0;
    } else if (tag != 1) return 0;
    return *bits == 16 && *channels >= 1 && *channels <= 8 && *rate >= 100 && *rate <= 384000;
}

/* 10^(-dB/20) in 16.16 fixed point for 0..100 dB (the loader is built without SSE, so no floating point). */
static const u32 g_w32_ds_gain[101] = {
    65536, 58409, 52057, 46396, 41350, 36854, 32846, 29274, 26090, 23253, 20724, 18471, 16462, 14672, 13076,
    11654, 10387, 9257, 8250, 7353, 6554, 5841, 5206, 4640, 4135, 3685, 3285, 2927, 2609, 2325, 2072, 1847, 1646,
    1467, 1308, 1165, 1039, 926, 825, 735, 655, 584, 521, 464, 414, 369, 328, 293, 261, 233, 207, 185, 165, 147,
    131, 117, 104, 93, 83, 74, 66, 58, 52, 46, 41, 37, 33, 29, 26, 23, 21, 18, 16, 15, 13, 12, 10, 9, 8, 7, 7, 6,
    5, 5, 4, 4, 3, 3, 3, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1 };

/* Hands a written ring region to the stream, scaled by the buffer volume. */
static int w32_ds_submit(W32DsBuffer *b, const u8 *pcm, u32 bytes)
{
    /* Whole frames only: the sound server rejects a partial frame as an invalid write (PA_ERR_INVALID) and the
     * stream then stays muted -- a quarter of an 88200-byte stereo ring is 22050 bytes, half a frame over. */
    const u32 frame = (u32)b->channels * (b->bits / 8u);
    if (frame) bytes -= bytes % frame;
    if (!pcm || !bytes) return 1;
    if (b->volume >= 0) return beer_audio_stream_submit(b->stream, pcm, bytes, 0, NULL, NULL);
    s16 scaled[4096];
    const s32 gain = b->volume <= -10000 ? 0 : (s32)g_w32_ds_gain[(-b->volume + 50) / 100];
    while (bytes >= 2) {
        u32 n = bytes / 2 < 4096 ? bytes / 2 : 4096;
        for (u32 i = 0; i < n; ++i) scaled[i] = (s16)((((const s16 *)pcm)[i] * gain) >> 16);
        if (!beer_audio_stream_submit(b->stream, scaled, n * 2, 0, NULL, NULL)) return 0;
        pcm += n * 2; bytes -= n * 2;
    }
    return 1;
}

static u32 w32_ds_cursor(W32DsBuffer *b)
{
    return b->size ? (u32)(beer_audio_stream_bytes_played(b->stream) % b->size) : 0;
}

static u64 w32_ds_buffer_call(int index, const u32 *args)
{
    W32DsBuffer *b = W32_PTR(0);
    if (!b) return W32_DSERR_INVALIDPARAM;
    switch (index) {
    case 0: {                                                                    /* QueryInterface */
        u32 *out = W32_PTR(2);
        if (!out) return 0x80004003u;
        *out = args[0]; ++b->refs;                                               /* IDirectSoundBuffer(8), IUnknown */
        return 0;
    }
    case 1: return ++b->refs;
    case 2:
        if (--b->refs) return b->refs;
        beer_audio_stream_close(b->stream);
        if (b->data) w32_heap_free((void *)(uintptr_t)b->data);
        pthread_mutex_destroy(&b->lock);
        w32_heap_free(b);
        return 0;
    case 3: {                                                                    /* GetCaps(DSBCAPS*) */
        u32 *caps = W32_PTR(1);
        if (!caps || caps[0] < 20) return W32_DSERR_INVALIDPARAM;
        caps[1] = b->flags; caps[2] = b->size; caps[3] = 0; caps[4] = 0;
        return 0;
    }
    case 4: {                                                                    /* GetCurrentPosition(play, write) */
        u32 *play = W32_PTR(1), *write = W32_PTR(2);
        const u32 pos = b->playing ? w32_ds_cursor(b) : 0;
        if (play) *play = pos;
        if (write) *write = b->size ? (pos + b->size / 4u) % b->size : 0;
        return 0;
    }
    case 5: {                                                                    /* GetFormat(fmt, size, written) */
        u8 value[18] = {0};
        *(u16 *)value = 1; *(u16 *)(value + 2) = b->channels; *(u32 *)(value + 4) = b->rate;
        *(u32 *)(value + 8) = b->rate * b->channels * (b->bits / 8u);
        *(u16 *)(value + 12) = (u16)(b->channels * (b->bits / 8u)); *(u16 *)(value + 14) = b->bits;
        if (args[3]) *(u32 *)W32_PTR(3) = sizeof(value);
        if (args[1]) memcpy(W32_PTR(1), value, args[2] < sizeof(value) ? args[2] : sizeof(value));
        return 0;
    }
    case 6: if (!args[1]) return W32_DSERR_INVALIDPARAM; *(s32 *)W32_PTR(1) = b->volume; return 0;
    case 7: if (!args[1]) return W32_DSERR_INVALIDPARAM; *(s32 *)W32_PTR(1) = b->pan; return 0;
    case 8: if (!args[1]) return W32_DSERR_INVALIDPARAM; *(u32 *)W32_PTR(1) = b->rate; return 0;
    case 9:                                                                      /* GetStatus */
        if (!args[1]) return W32_DSERR_INVALIDPARAM;
        *(u32 *)W32_PTR(1) = b->playing ? (1u | (b->looping ? 4u : 0u)) : 0;    /* DSBSTATUS_PLAYING | LOOPING */
        return 0;
    case 10: return 0x88780082u;                                                 /* Initialize: DSERR_ALREADYINITIALIZED */
    case 11: {                                                                   /* Lock(off, bytes, p1, b1, p2, b2, flags) */
        u32 *p1 = W32_PTR(3), *b1 = W32_PTR(4), *p2 = W32_PTR(5), *b2 = W32_PTR(6);
        if (!b->data || !p1 || !b1) return W32_DSERR_INVALIDPARAM;
        u32 offset = args[1], bytes = args[2];
        if (args[7] & 1u) offset = b->playing ? (w32_ds_cursor(b) + b->size / 4u) % b->size : 0;   /* FROMWRITECURSOR */
        if ((args[7] & 2u) || !bytes || bytes > b->size) bytes = b->size;                        /* ENTIREBUFFER */
        offset %= b->size;
        const u32 first = bytes < b->size - offset ? bytes : b->size - offset;
        *p1 = b->data + offset; *b1 = first;
        if (p2) *p2 = bytes > first ? b->data : 0;
        if (b2) *b2 = bytes - first;
        else if (bytes > first) *b1 = first;                                    /* no second part wanted */
        return 0;
    }
    case 12: {                                                                   /* Play(reserved, priority, flags) */
        if (!b->data) return 0;                                                  /* the primary buffer: nothing to do */
        pthread_mutex_lock(&b->lock);
        if (!b->stream) b->stream = beer_audio_stream_open(b->rate, b->channels, "DirectSound (32-bit)");
        if (!b->stream) { pthread_mutex_unlock(&b->lock); return 0x88780014u; } /* DSERR_BUFFERLOST */
        const int was_playing = b->playing;
        b->playing = 1; b->looping = args[3] & 1u;
        /* What was written before Play starts the sound (a quarter ring, as the 64-bit buffer seeds). */
        if (!was_playing) w32_ds_submit(b, (const u8 *)(uintptr_t)b->data, b->size / 4u);
        pthread_mutex_unlock(&b->lock);
        fprintf(stderr, "[AUDIO] DirectSound32 Play: %u Hz, %u ch, %u-byte ring, looping=%u\n",
                b->rate, b->channels, b->size, b->looping);
        return 0;
    }
    case 13: return 0;                                                           /* SetCurrentPosition */
    case 14: {                                                                   /* SetFormat (primary buffer) */
        u32 rate; u16 channels, bits;
        if (!w32_ds_read_format(args[1], &rate, &channels, &bits)) return W32_DSERR_BADFORMAT;
        b->rate = rate; b->channels = channels; b->bits = bits;
        return 0;
    }
    case 15: {                                                                   /* SetVolume */
        const s32 v = (s32)args[1];
        if (v > 0 || v < -10000) return W32_DSERR_INVALIDPARAM;
        b->volume = v;
        return 0;
    }
    case 16: b->pan = (s32)args[1]; return 0;                                    /* SetPan (not applied) */
    case 17: if (args[1]) b->rate = args[1]; return 0;                           /* SetFrequency (0 = original) */
    case 18:                                                                     /* Stop */
        pthread_mutex_lock(&b->lock);
        b->playing = 0;
        beer_audio_stream_reset(b->stream);
        pthread_mutex_unlock(&b->lock);
        return 0;
    case 19: {                                                                   /* Unlock(p1, b1, p2, b2) */
        pthread_mutex_lock(&b->lock);
        int ok = 1;
        if (b->playing) {
            ok = w32_ds_submit(b, W32_PTR(1), args[2]);
            if (ok) ok = w32_ds_submit(b, W32_PTR(3), args[4]);
        }
        pthread_mutex_unlock(&b->lock);
        return ok ? 0 : W32_DSERR_INVALIDPARAM;
    }
    case 20: return 0;                                                           /* Restore */
    case 21: return W32_DSERR_UNSUPPORTED;                                       /* SetFX: no effects */
    case 22: return 0;                                                           /* AcquireResources */
    case 23: if (args[4]) *(u32 *)W32_PTR(4) = 0; return 0x80004002u;            /* GetObjectInPath: E_NOINTERFACE */
    default: return W32_DSERR_UNSUPPORTED;
    }
}

static u64 w32_ds_call(int index, const u32 *args)
{
    W32DirectSound *ds = W32_PTR(0);
    if (!ds) return W32_DSERR_INVALIDPARAM;
    switch (index) {
    case 0: {
        u32 *out = W32_PTR(2);
        if (!out) return 0x80004003u;
        *out = args[0]; ++ds->refs;                                              /* IDirectSound(8), IUnknown */
        return 0;
    }
    case 1: return ++ds->refs;
    case 2: return ds->refs > 1 ? --ds->refs : 1;                                /* the device object stays */
    case 3: {                                                                    /* CreateSoundBuffer(desc, out, outer) */
        const u32 *desc = W32_PTR(1);
        u32 *out = W32_PTR(2);
        if (!desc || !out || desc[0] < 20) return W32_DSERR_INVALIDPARAM;
        if (args[3]) return W32_DSERR_NOAGGREGATION;
        *out = 0;
        const u32 flags = desc[1], bytes = desc[2];
        W32DsBuffer *b = w32_heap_alloc(sizeof(*b), 1);
        if (!b) return W32_DSERR_OUTOFMEMORY;
        b->vtable = g_w32_dsb_vtable; b->refs = 1; b->flags = flags;
        b->rate = 44100; b->channels = 2; b->bits = 16;
        pthread_mutex_init(&b->lock, NULL);
        if (!(flags & 1u)) {                                                     /* a secondary buffer */
            if (!w32_ds_read_format(desc[4], &b->rate, &b->channels, &b->bits) || bytes < 4 || bytes > (64u << 20)) {
                pthread_mutex_destroy(&b->lock); w32_heap_free(b);
                return desc[4] ? W32_DSERR_BADFORMAT : W32_DSERR_INVALIDPARAM;
            }
            b->size = bytes - bytes % (b->channels * 2u);
            b->data = (u32)(uintptr_t)w32_heap_alloc(b->size, 1);
            if (!b->data) { pthread_mutex_destroy(&b->lock); w32_heap_free(b); return W32_DSERR_OUTOFMEMORY; }
        }
        *out = (u32)(uintptr_t)b;
        fprintf(stderr, "[AUDIO] DirectSound32 buffer: %s, %u bytes, %u Hz, %u ch\n",
                (flags & 1u) ? "primary" : "secondary", b->size, b->rate, b->channels);
        return 0;
    }
    case 4: {                                                                    /* GetCaps(DSCAPS*) */
        u32 *caps = W32_PTR(1);
        if (!caps || caps[0] < 96) return W32_DSERR_INVALIDPARAM;
        memset(caps + 1, 0, 92);
        caps[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x100 | 0x200 | 0x400 | 0x800;   /* mono/stereo, 8/16-bit, any rate */
        caps[2] = 100; caps[3] = 200000;                                         /* secondary sample-rate range */
        caps[4] = 1;                                                             /* dwPrimaryBuffers */
        return 0;
    }
    case 5: if (args[2]) *(u32 *)W32_PTR(2) = 0; return W32_DSERR_UNSUPPORTED;  /* DuplicateSoundBuffer */
    case 6: return 0;                                                            /* SetCooperativeLevel */
    case 7: return 0;                                                            /* Compact */
    case 8: if (!args[1]) return W32_DSERR_INVALIDPARAM; *(u32 *)W32_PTR(1) = 4; return 0;   /* stereo speakers */
    case 9: return 0;                                                            /* SetSpeakerConfig */
    case 10: return 0;                                                           /* Initialize(device guid): one device */
    case 11: if (args[1]) *(u32 *)W32_PTR(1) = 0; return 0;                      /* VerifyCertification: not certified */
    default: return W32_DSERR_UNSUPPORTED;
    }
}

#define W32_DS_M(n)  static u64 w32_ds_m##n(const u32 *a)  { return w32_ds_call(n, a); }
#define W32_DSB_M(n) static u64 w32_dsb_m##n(const u32 *a) { return w32_ds_buffer_call(n, a); }
W32_DS_M(0) W32_DS_M(1) W32_DS_M(2) W32_DS_M(3) W32_DS_M(4) W32_DS_M(5) W32_DS_M(6) W32_DS_M(7) W32_DS_M(8)
W32_DS_M(9) W32_DS_M(10) W32_DS_M(11)
W32_DSB_M(0) W32_DSB_M(1) W32_DSB_M(2) W32_DSB_M(3) W32_DSB_M(4) W32_DSB_M(5) W32_DSB_M(6) W32_DSB_M(7)
W32_DSB_M(8) W32_DSB_M(9) W32_DSB_M(10) W32_DSB_M(11) W32_DSB_M(12) W32_DSB_M(13) W32_DSB_M(14) W32_DSB_M(15)
W32_DSB_M(16) W32_DSB_M(17) W32_DSB_M(18) W32_DSB_M(19) W32_DSB_M(20) W32_DSB_M(21) W32_DSB_M(22) W32_DSB_M(23)
static const char *const g_w32_ds_names[W32_DS_METHODS] = {
    "IDirectSound::QueryInterface", "IDirectSound::AddRef", "IDirectSound::Release", "IDirectSound::CreateSoundBuffer",
    "IDirectSound::GetCaps", "IDirectSound::DuplicateSoundBuffer", "IDirectSound::SetCooperativeLevel",
    "IDirectSound::Compact", "IDirectSound::GetSpeakerConfig", "IDirectSound::SetSpeakerConfig",
    "IDirectSound::Initialize", "IDirectSound::VerifyCertification" };
static const char *const g_w32_dsb_names[W32_DSB_METHODS] = {
    "IDirectSoundBuffer::QueryInterface", "IDirectSoundBuffer::AddRef", "IDirectSoundBuffer::Release",
    "IDirectSoundBuffer::GetCaps", "IDirectSoundBuffer::GetCurrentPosition", "IDirectSoundBuffer::GetFormat",
    "IDirectSoundBuffer::GetVolume", "IDirectSoundBuffer::GetPan", "IDirectSoundBuffer::GetFrequency",
    "IDirectSoundBuffer::GetStatus", "IDirectSoundBuffer::Initialize", "IDirectSoundBuffer::Lock",
    "IDirectSoundBuffer::Play", "IDirectSoundBuffer::SetCurrentPosition", "IDirectSoundBuffer::SetFormat",
    "IDirectSoundBuffer::SetVolume", "IDirectSoundBuffer::SetPan", "IDirectSoundBuffer::SetFrequency",
    "IDirectSoundBuffer::Stop", "IDirectSoundBuffer::Unlock", "IDirectSoundBuffer::Restore",
    "IDirectSoundBuffer::SetFX", "IDirectSoundBuffer::AcquireResources", "IDirectSoundBuffer::GetObjectInPath" };
/* Argument bytes per method (stdcall pops them), `this` included. */
#define W32_DS_API_ENTRIES \
    {"IDirectSound::QueryInterface", w32_ds_m0, 12}, {"IDirectSound::AddRef", w32_ds_m1, 4}, \
    {"IDirectSound::Release", w32_ds_m2, 4}, {"IDirectSound::CreateSoundBuffer", w32_ds_m3, 16}, \
    {"IDirectSound::GetCaps", w32_ds_m4, 8}, {"IDirectSound::DuplicateSoundBuffer", w32_ds_m5, 12}, \
    {"IDirectSound::SetCooperativeLevel", w32_ds_m6, 12}, {"IDirectSound::Compact", w32_ds_m7, 4}, \
    {"IDirectSound::GetSpeakerConfig", w32_ds_m8, 8}, {"IDirectSound::SetSpeakerConfig", w32_ds_m9, 8}, \
    {"IDirectSound::Initialize", w32_ds_m10, 8}, {"IDirectSound::VerifyCertification", w32_ds_m11, 8}, \
    {"IDirectSoundBuffer::QueryInterface", w32_dsb_m0, 12}, {"IDirectSoundBuffer::AddRef", w32_dsb_m1, 4}, \
    {"IDirectSoundBuffer::Release", w32_dsb_m2, 4}, {"IDirectSoundBuffer::GetCaps", w32_dsb_m3, 8}, \
    {"IDirectSoundBuffer::GetCurrentPosition", w32_dsb_m4, 12}, {"IDirectSoundBuffer::GetFormat", w32_dsb_m5, 16}, \
    {"IDirectSoundBuffer::GetVolume", w32_dsb_m6, 8}, {"IDirectSoundBuffer::GetPan", w32_dsb_m7, 8}, \
    {"IDirectSoundBuffer::GetFrequency", w32_dsb_m8, 8}, {"IDirectSoundBuffer::GetStatus", w32_dsb_m9, 8}, \
    {"IDirectSoundBuffer::Initialize", w32_dsb_m10, 12}, {"IDirectSoundBuffer::Lock", w32_dsb_m11, 32}, \
    {"IDirectSoundBuffer::Play", w32_dsb_m12, 16}, {"IDirectSoundBuffer::SetCurrentPosition", w32_dsb_m13, 8}, \
    {"IDirectSoundBuffer::SetFormat", w32_dsb_m14, 8}, {"IDirectSoundBuffer::SetVolume", w32_dsb_m15, 8}, \
    {"IDirectSoundBuffer::SetPan", w32_dsb_m16, 8}, {"IDirectSoundBuffer::SetFrequency", w32_dsb_m17, 8}, \
    {"IDirectSoundBuffer::Stop", w32_dsb_m18, 4}, {"IDirectSoundBuffer::Unlock", w32_dsb_m19, 20}, \
    {"IDirectSoundBuffer::Restore", w32_dsb_m20, 4}, {"IDirectSoundBuffer::SetFX", w32_dsb_m21, 16}, \
    {"IDirectSoundBuffer::AcquireResources", w32_dsb_m22, 16}, {"IDirectSoundBuffer::GetObjectInPath", w32_dsb_m23, 20}, \
    {"DirectSoundCreate", w32_DirectSoundCreate, 12}, {"DirectSoundCreate8", w32_DirectSoundCreate, 12}, \
    {"DirectSoundEnumerateA", w32_DirectSoundEnumerateA, 8}, {"DirectSoundEnumerateW", w32_DirectSoundEnumerateW, 8}, \
    {"DirectSoundCaptureEnumerateA", w32_DirectSoundCaptureEnumerate, 8}, \
    {"DirectSoundCaptureEnumerateW", w32_DirectSoundCaptureEnumerate, 8}, \
    {"DirectSoundCaptureCreate", w32_DirectSoundCaptureCreate, 12}, {"DirectSoundCaptureCreate8", w32_DirectSoundCaptureCreate, 12},

static void w32_ds_vtables(void)
{
    if (g_w32_dsb_vtable) return;
    u32 *ds = w32_heap_alloc(W32_DS_METHODS * 4, 1), *dsb = w32_heap_alloc(W32_DSB_METHODS * 4, 1);
    for (int i = 0; i < W32_DS_METHODS; ++i) ds[i] = w32_thunk_for("dsound.dll", g_w32_ds_names[i]);
    for (int i = 0; i < W32_DSB_METHODS; ++i) dsb[i] = w32_thunk_for("dsound.dll", g_w32_dsb_names[i]);
    g_w32_ds_vtable = (u32)(uintptr_t)ds;
    g_w32_dsb_vtable = (u32)(uintptr_t)dsb;
}
/* DirectSoundCreate(8)(device guid, out, outer): one shared device object on the default output. */
static u64 w32_DirectSoundCreate(const u32 *args)
{
    u32 *out = W32_PTR(1);
    if (!out) return W32_DSERR_INVALIDPARAM;
    *out = 0;
    if (args[2]) return W32_DSERR_NOAGGREGATION;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    w32_ds_vtables();
    if (!g_w32_ds) {
        g_w32_ds = w32_heap_alloc(sizeof(*g_w32_ds), 1);
        if (g_w32_ds) { g_w32_ds->vtable = g_w32_ds_vtable; g_w32_ds->refs = 1; }
    }
    if (g_w32_ds) ++g_w32_ds->refs;
    pthread_mutex_unlock(&lock);
    if (!g_w32_ds) return W32_DSERR_OUTOFMEMORY;
    *out = (u32)(uintptr_t)g_w32_ds;
    fprintf(stderr, "[AUDIO] DirectSoundCreate (32-bit) -> Beer sound-server backend\n");
    return 0;
}
/* DirectSoundEnumerate: like Windows, the "Primary Sound Driver" (NULL GUID) first, then the device itself with its
 * own GUID. BASS lists only GUID-bearing entries as devices: with the primary entry alone it saw no output device,
 * BASS_Init failed before ever calling DirectSoundCreate and FitGirl installers hid their music button.
 * Callback: BOOL CALLBACK(LPGUID, LPCSTR/LPCWSTR description, LPCSTR/LPCWSTR module, LPVOID context); FALSE stops. */
static const u8 g_w32_ds_device_guid[16] = { 0x42, 0x45, 0x45, 0x52, 0x00, 0x00, 0x53, 0x4e,
                                             0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 };
static u32 w32_ds_text(const char *text, int wide)
{
    const size_t n = strlen(text) + 1;
    u8 *out = w32_heap_alloc(wide ? n * 2 : n, 1);
    if (!out) return 0;
    for (size_t i = 0; i < n; ++i) { if (wide) ((u16 *)out)[i] = (u8)text[i]; else out[i] = (u8)text[i]; }
    return (u32)(uintptr_t)out;
}
static u64 w32_ds_enumerate(const u32 *args, int wide)
{
    if (!args[0]) return W32_DSERR_INVALIDPARAM;
    u8 *guid = w32_heap_alloc(16, 0);
    const u32 primary = w32_ds_text("Primary Sound Driver", wide), none = w32_ds_text("", wide);
    const u32 device = w32_ds_text("Speakers (Beer)", wide);
    const u32 module = w32_ds_text("{0.0.0.00000000}.{42454552-0000-4e53-4400-000000000001}", wide);
    if (!guid || !primary || !none || !device || !module) return W32_DSERR_OUTOFMEMORY;
    memcpy(guid, g_w32_ds_device_guid, 16);
    const u32 first[4] = { 0, primary, none, args[1] };
    if (w32_call(args[0], 4, first)) {
        const u32 second[4] = { (u32)(uintptr_t)guid, device, module, args[1] };
        w32_call(args[0], 4, second);
    }
    w32_heap_free((void *)(uintptr_t)module); w32_heap_free((void *)(uintptr_t)device);
    w32_heap_free((void *)(uintptr_t)none); w32_heap_free((void *)(uintptr_t)primary); w32_heap_free(guid);
    return 0;
}
static u64 w32_DirectSoundEnumerateA(const u32 *args) { return w32_ds_enumerate(args, 0); }
static u64 w32_DirectSoundEnumerateW(const u32 *args) { return w32_ds_enumerate(args, 1); }
/* No capture devices: the enumeration succeeds and lists nothing; creating one fails as on a machine without one. */
static u64 w32_DirectSoundCaptureEnumerate(const u32 *args) { return args[0] ? 0 : W32_DSERR_INVALIDPARAM; }
static u64 w32_DirectSoundCaptureCreate(const u32 *args) { if (args[1]) *(u32 *)W32_PTR(1) = 0; return 0x88780078u; }   /* DSERR_NODRIVER */

/* CoCreateInstance(CLSID_DirectSound8 {3901CC3F-84B5-4FA4-BA35-AA8172B8A09B} or CLSID_DirectSound
 * {47D4D946-62E8-11CF-93BC-444553540000}): BASS creates its device this way and then calls Initialize(guid). */
static int w32_ds_clsid(const u8 *clsid)
{
    static const u8 ds8[16] = { 0x3f,0xcc,0x01,0x39, 0xb5,0x84, 0xa4,0x4f, 0xba,0x35,0xaa,0x81,0x72,0xb8,0xa0,0x9b };
    static const u8 ds[16]  = { 0x46,0xd9,0xd4,0x47, 0xe8,0x62, 0xcf,0x11, 0x93,0xbc,0x44,0x45,0x53,0x54,0x00,0x00 };
    return !memcmp(clsid, ds8, 16) || !memcmp(clsid, ds, 16);
}
static u64 w32_ds_create_for_com(u32 *out)
{
    const u32 call[3] = { 0, (u32)(uintptr_t)out, 0 };
    return w32_DirectSoundCreate(call);
}

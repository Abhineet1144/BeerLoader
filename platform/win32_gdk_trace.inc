/* ---- BEER_GDK_TRACE=1: the game <-> GDK runtime (xgameruntime.dll) boundary ----
 * A GDK title resolves the runtime's InitializeApiImpl* / QueryApiImpl with GetProcAddress. QueryApiImpl(provider GUID,
 * IID, void **api) hands out the API objects (users, saves, store, ...) whose methods the game calls. With the switch
 * set those entry points are wrapped: every call is logged with its GUIDs and HRESULT, and every object returned is
 * given a proxy whose methods log (object, slot, first arguments, result) and forward to the real object. Diagnostic
 * only: it finds which call fails before anything of the Gaming Services side is emulated.
 * BEER_GDK_TRACE_IID_FILTER limits proxies to comma-separated exact IIDs (case-insensitive; no whitespace trimming).
 * Unset means all interfaces; set but empty means none. Initialization tracing is unchanged.
 * BEER_GDK_TRACE_RESULTS_ONLY=1 omits all method/init arguments. Independently, BEER_GDK_TRACE_ASYNC_NAMES=1
 * explicitly opts into reading only known XAsync Begin identities, logging constant public names or "other",
 * the opaque async-block pointer and HRESULT. Raw identity strings are never logged, even in legacy mode.
 * BEER_GDK_TOKEN_RESULT_TRACE=1 independently enables metadata-only token diagnostics below (also requires
 * BEER_GDK_TRACE and an included IID). No request/result text or credential bytes are read or printed. */

#include <sys/uio.h>

/* Direct Win64 vtable entries call SysV helpers/libc without the loader's dispatch trampoline. Like WIC, enable
 * SSE locally so GCC preserves Win64's nonvolatile XMM6-XMM15 even with the loader's -mno-sse/-mno-sse2 flags. */
#pragma GCC push_options
#pragma GCC target("sse2")

static int gdk_trace_results_only(void)
{
    const char *value = getenv("BEER_GDK_TRACE_RESULTS_ONLY");
    return value && !strcmp(value, "1");
}

static int gdk_trace_iid_matches(const char *iid)
{
    const char *filter = getenv("BEER_GDK_TRACE_IID_FILTER");
    if (!filter) return 1;
    if (!iid || strlen(iid) != 36) return 0;
    while (*filter) {
        const char *end = strchr(filter, ',');
        const size_t length = end ? (size_t)(end - filter) : strlen(filter);
        if (length == 36 && !strncasecmp(filter, iid, length)) return 1;
        if (!end) break;
        filter = end + 1;
    }
    return 0;
}

static int gdk_trace_async_names(u32 slot, const char *iid)
{
    if (slot != 7 || strcasecmp(iid, "073b7dcb-1fcf-4030-94be-e3c9eb623428")) return 0;
    const char *value = getenv("BEER_GDK_TRACE_ASYNC_NAMES");
    return value && !strcmp(value, "1");
}

static const char *gdk_trace_async_name(u64 identity)
{
    /* Public XUser APIs; no guessed "SilentlyAsync" API or GetResult slot mapping.
     * Called only after the explicit flag + exact IID/Begin-slot gate. Never return guest text. */
    static const char *const names[] = { "XUserGetTokenAndSignatureAsync", "XUserAddAsync" };
    char text[128];
    xbox_read_string(identity, text, sizeof(text));
    for (size_t n = 0; n < sizeof(names) / sizeof(*names); ++n)
        if (!strcmp(text, names[n])) return names[n];
    return "other";
}

typedef u64 (__attribute__((ms_abi)) *GdkFn)(u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64);

static u64 g_gdk_query_real, g_gdk_init_real[3];
static const char *const g_gdk_init_names[3] = { "InitializeApiImpl", "InitializeApiImplEx", "InitializeApiImplEx2" };

static void gdk_guid_text(const void *p, char *out, size_t cap)
{
    const u8 *g = p;
    if (!g) { snprintf(out, cap, "(null)"); return; }
    snprintf(out, cap, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", *(const u32 *)g, *(const u16 *)(g + 4),
             *(const u16 *)(g + 6), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* ---- Proxy objects ---- */
#define GDK_PROXY_SLOTS 96
#define GDK_PROXY_MAX 256
typedef struct { const u64 *vtbl; u64 real; u32 id; char iid[40]; u32 calls[GDK_PROXY_SLOTS]; } GdkProxy;
static GdkProxy g_gdk_proxies[GDK_PROXY_MAX];
static _Atomic(u32) g_gdk_proxy_count;
static u64 g_gdk_proxy_vtbl[GDK_PROXY_SLOTS];

/* Private mapping verified ONLY for native xgameruntime.dll SHA256
 * 38d212d8fc4f2723e2d0cad88a0a78144d0e0ced9bcce4a83468e7e90c6e88df.
 * External IID 01acd177-91f9-4763-a38e-ccbb55ce32e0 and internal IID
 * 5131d685-4394-4ee6-8c18-bfb5d4aef1ff alias the same native vtable.
 * Vtable RVA 31b780: 23=Async efc40, 24=ResultSize f0020, 25=Result effd0.
 * Anchor to the loader's actual native module, not a base inferred from a method address.
 * This is a layout gate, not a cryptographic file-version check; reject unrelated IIDs. */
static _Atomic(u64) g_gdk_token_native_base;

static int gdk_token_trace_enabled(void)
{
    const char *value = getenv("BEER_GDK_TOKEN_RESULT_TRACE");
    return value && !strcmp(value, "1");
}

static int gdk_token_trace_matches(const GdkProxy *p, u32 slot, const u64 *vtbl)
{
    if (slot < 23 || slot > 25 ||
        (strcasecmp(p->iid, "5131d685-4394-4ee6-8c18-bfb5d4aef1ff") &&
         strcasecmp(p->iid, "01acd177-91f9-4763-a38e-ccbb55ce32e0"))
        || !gdk_token_trace_enabled() || !g_gdk_token_native_base) return 0;
    const u64 base = g_gdk_token_native_base;
    return (u64)(uintptr_t)vtbl == base + 0x31b780
        && vtbl[23] == base + 0xefc40 && vtbl[24] == base + 0xf0020 && vtbl[25] == base + 0xeffd0;
}

/* Only fixed scalar metadata/output pointers are copied. A short read, guard page,
 * unmapped address or blocked syscall makes metadata unavailable, never a guest fault.
 * Do not follow any token/signature pointer, even when its range is valid. */
static int gdk_token_safe_copy(void *out, u64 address, size_t size)
{
    if (!address || !size || address > UINT64_MAX - size) return 0;
    struct iovec local = { out, size }, remote = { (void *)(uintptr_t)address, size };
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

typedef struct { u64 token_size, signature_size, token, signature; } GdkTokenMetadata;
_Static_assert(sizeof(GdkTokenMetadata) == 32, "Win64 XUserGetTokenAndSignatureData layout");

static int gdk_token_range(u64 pointer, u64 size, u64 buffer, u64 available)
{
    if (!pointer) return !size;
    return pointer >= buffer && pointer - buffer <= available && size <= available - (pointer - buffer);
}

static void gdk_token_trace(u32 slot, u64 result, u64 a, u64 b, u64 c, u64 d, u64 e,
                            u64 f, u64 g, u64 h, u64 i)
{
    /* These private methods return HRESULT, not pointers: read outputs only for exact
     * zero-extended S_OK. Failures, S_FALSE and pointer-like/huge returns are untouched. */
    if (slot == 23) {
        /* a=user b=options c=method d=url e=headerCount f=headers g=bodySize h=body i=async */
        fprintf(stderr, "[GDK TOKEN] Async(async %llx) -> 0x%x user_present=%d method_present=%d url_present=%d "
                "headerCount=%llu headers_present=%d bodySize=%llu body_present=%d\n",
                (unsigned long long)i, (u32)result, !!a, !!c, !!d, (unsigned long long)e, !!f,
                (unsigned long long)g, !!h);
    } else if (slot == 24) {
        /* a=async b=size_t* */
        u64 size = 0;
        const int read = result == 0 && b && gdk_token_safe_copy(&size, b, sizeof(size));
        fprintf(stderr, "[GDK TOKEN] ResultSize(async %llx) -> 0x%x size_present=%d size_read=%d size=%llu\n",
                (unsigned long long)a, (u32)result, !!b, read, (unsigned long long)(read ? size : 0));
    } else {
        /* a=async b=bufferSize c=buffer d=Data** e=size_t* bufferUsed.
         * Public Data is 32 bytes: size_t tokenSize, signatureSize, then two pointers.
         * bufferUsed is optional: absent output uses supplied capacity, not an invented used size. */
        u64 returned = 0, used = 0, available = 0;
        GdkTokenMetadata metadata = {0};
        int read = 0, valid = 0, used_read = 0;
        const char *bounds_source = "none";
        if (result == 0 && c && d && b >= sizeof(metadata) && c <= UINT64_MAX - b
            && gdk_token_safe_copy(&returned, d, sizeof(returned)) && returned == c
            && (!e || ((used_read = gdk_token_safe_copy(&used, e, sizeof(used)))
                   && used >= sizeof(metadata) && used <= b))) {
            available = e ? used : b;
            bounds_source = e ? "bufferUsed" : "capacity";
            read = gdk_token_safe_copy(&metadata, c, sizeof(metadata));
            valid = read && metadata.token_size <= available - sizeof(metadata)
            && metadata.signature_size <= available - sizeof(metadata)
            && gdk_token_range(metadata.token, metadata.token_size, c, available)
            && gdk_token_range(metadata.signature, metadata.signature_size, c, available);
        }
        char used_text[32];
        if (used_read) snprintf(used_text, sizeof(used_text), "%llu", (unsigned long long)used);
        else snprintf(used_text, sizeof(used_text), "unavailable");
        fprintf(stderr, "[GDK TOKEN] Result(async %llx) -> 0x%x bufferSize=%llu buffer_present=%d "
            "data_out_present=%d used_out_present=%d used_read=%d bufferUsed=%s bounds_source=%s availableBytes=%llu "
            "metadata_read=%d metadata_valid=%d "
                "tokenSize=%llu signatureSize=%llu token_present=%d signature_present=%d\n",
                (unsigned long long)a, (u32)result, (unsigned long long)b, !!c, !!d, !!e, used_read,
            used_text, bounds_source, (unsigned long long)available, read, valid,
                (unsigned long long)(valid ? metadata.token_size : 0),
                (unsigned long long)(valid ? metadata.signature_size : 0),
                valid && !!metadata.token, valid && !!metadata.signature);
    }
}

static u64 gdk_proxy_forward(GdkProxy *p, u32 slot, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h, u64 i,
                             u64 j, u64 k)
{
    const u64 *vtbl = *(const u64 *const *)(uintptr_t)p->real;
    const GdkFn fn = (GdkFn)(uintptr_t)vtbl[slot];
    const u64 result = fn(p->real, a, b, c, d, e, f, g, h, i, j, k);
    const int token_trace = gdk_token_trace_matches(p, slot, vtbl);
    if (token_trace)
        gdk_token_trace(slot, result, a, b, c, d, e, f, g, h, i);
                                              /* every operation, outside generic limit */
    const u32 n = __atomic_add_fetch(&p->calls[slot], 1, __ATOMIC_RELAXED);
    const int failed = !(result >> 32) && ((u32)result & 0x80000000u);   /* an HRESULT failure, not a pointer */
    static u32 limit;   /* BEER_GDK_TRACE_LIMIT: calls logged per method (default 8); failures always */
    if (!limit) { const char *e = getenv("BEER_GDK_TRACE_LIMIT"); limit = e && atoi(e) > 0 ? (u32)atoi(e) : 8; }
    if (gdk_trace_async_names(slot, p->iid)) {
        const char *name = gdk_trace_async_name(d);
        fprintf(stderr, "[GDK] XAsyncBegin(async %llx, %s) -> 0x%x\n", (unsigned long long)a, name, (u32)result);
        return result;                         /* this opt-in never logs other Begin arguments */
    }
    if (gdk_trace_results_only() || token_trace) {
        if (n <= limit || failed)
            fprintf(stderr, "[GDK] obj%u(%s) slot %u -> 0x%llx\n", p->id, p->iid, slot, (unsigned long long)result);
        return result;                         /* preserve generic results; token opt-in never logs legacy raw args */
    }
    if (n <= limit || failed)
        fprintf(stderr, "[GDK] obj%u(%s) slot %u (%llx, %llx, %llx, %llx) -> 0x%llx%s (fn %p)\n", p->id, p->iid, slot,
                (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d,
                (unsigned long long)result, failed ? "  <-- FAILED" : "", (void *)fn);
    return result;
}
#define GDK_SLOT(N) \
    static u64 __attribute__((ms_abi)) gdk_slot_##N(GdkProxy *p, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, \
                                                    u64 h, u64 i, u64 j, u64 k) \
    { return gdk_proxy_forward(p, N, a, b, c, d, e, f, g, h, i, j, k); }
#define GDK_SLOTS8(B) GDK_SLOT(B##0) GDK_SLOT(B##1) GDK_SLOT(B##2) GDK_SLOT(B##3) GDK_SLOT(B##4) GDK_SLOT(B##5) \
                      GDK_SLOT(B##6) GDK_SLOT(B##7)
GDK_SLOT(0) GDK_SLOT(1) GDK_SLOT(2) GDK_SLOT(3) GDK_SLOT(4) GDK_SLOT(5) GDK_SLOT(6) GDK_SLOT(7) GDK_SLOT(8) GDK_SLOT(9)
GDK_SLOTS8(1) GDK_SLOT(18) GDK_SLOT(19) GDK_SLOTS8(2) GDK_SLOT(28) GDK_SLOT(29) GDK_SLOTS8(3) GDK_SLOT(38) GDK_SLOT(39)
GDK_SLOTS8(4) GDK_SLOT(48) GDK_SLOT(49) GDK_SLOTS8(5) GDK_SLOT(58) GDK_SLOT(59) GDK_SLOTS8(6) GDK_SLOT(68) GDK_SLOT(69)
GDK_SLOTS8(7) GDK_SLOT(78) GDK_SLOT(79) GDK_SLOTS8(8) GDK_SLOT(88) GDK_SLOT(89)
GDK_SLOT(90) GDK_SLOT(91) GDK_SLOT(92) GDK_SLOT(93) GDK_SLOT(94) GDK_SLOT(95)
static void gdk_proxy_vtbl_init(void)
{
    static const void *const fns[GDK_PROXY_SLOTS] = {
#define F(N) (const void *)gdk_slot_##N
        F(0), F(1), F(2), F(3), F(4), F(5), F(6), F(7), F(8), F(9), F(10), F(11), F(12), F(13), F(14), F(15), F(16),
        F(17), F(18), F(19), F(20), F(21), F(22), F(23), F(24), F(25), F(26), F(27), F(28), F(29), F(30), F(31), F(32),
        F(33), F(34), F(35), F(36), F(37), F(38), F(39), F(40), F(41), F(42), F(43), F(44), F(45), F(46), F(47), F(48),
        F(49), F(50), F(51), F(52), F(53), F(54), F(55), F(56), F(57), F(58), F(59), F(60), F(61), F(62), F(63), F(64),
        F(65), F(66), F(67), F(68), F(69), F(70), F(71), F(72), F(73), F(74), F(75), F(76), F(77), F(78), F(79), F(80),
        F(81), F(82), F(83), F(84), F(85), F(86), F(87), F(88), F(89), F(90), F(91), F(92), F(93), F(94), F(95),
#undef F
    };
    for (int s = 0; s < GDK_PROXY_SLOTS; ++s) g_gdk_proxy_vtbl[s] = (u64)(uintptr_t)fns[s];
}
/* A proxy for `real` (interface iid). Methods past the proxy's slot count are not reachable through it, so an object
 * whose vtable is longer than GDK_PROXY_SLOTS is passed through unwrapped. */
static u64 gdk_proxy_wrap(u64 real, const char *iid)
{
    if (!real || !gdk_trace_iid_matches(iid)) return real;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);                /* one proxy per real object/IID: preserve exact interface identity */
    const u32 have = atomic_load(&g_gdk_proxy_count);
    for (u32 k = 0; k < have && k < GDK_PROXY_MAX; k++)
        if (g_gdk_proxies[k].real == real && !strcasecmp(g_gdk_proxies[k].iid, iid)) {
            pthread_mutex_unlock(&lock); return (u64)(uintptr_t)&g_gdk_proxies[k];
        }
    const u32 id = atomic_fetch_add(&g_gdk_proxy_count, 1);
    if (id >= GDK_PROXY_MAX) { pthread_mutex_unlock(&lock); return real; }
    GdkProxy *p = &g_gdk_proxies[id];
    p->vtbl = g_gdk_proxy_vtbl;
    p->real = real;
    p->id = id;
    snprintf(p->iid, sizeof(p->iid), "%s", iid);
    pthread_mutex_unlock(&lock);
    return (u64)(uintptr_t)p;
}

/* ---- Wrapped exports ---- */
static int beer_xnet_provide(const u8 *provider, const u8 *iid, u64 *api, u64 *hr, u64 caller, u64 caller_rsp);   /* win32_xnetworking.inc */
static int xnet_enabled(void);
static u64 __attribute__((ms_abi)) gdk_trace_QueryApiImpl(const u8 *provider, const u8 *iid, u64 *api)
{
    const u64 caller = g_dispatch_incoming_return, caller_rsp = g_saved_guest_rsp;   /* before nested guest calls */
    char provider_text[40], iid_text[40];
    gdk_guid_text(provider, provider_text, sizeof(provider_text));
    gdk_guid_text(iid, iid_text, sizeof(iid_text));
    const u64 hr = call_guest_nested((GuestNtCall)(uintptr_t)g_gdk_query_real, (u64)(uintptr_t)provider,
                                     (u64)(uintptr_t)iid, (u64)(uintptr_t)api, 0, 0, 0, 0, 0, 0, 0, 0);
    u64 hr_out = hr;
    if (beer_xnet_provide(provider, iid, api, &hr_out, caller, caller_rsp)) return hr_out;
    u64 object = api ? *api : 0;
    if (!((u32)hr & 0x80000000u)) beer_xbox_signin_provider(provider, object);
    static int tracing = -1;
    if (tracing < 0) tracing = getenv("BEER_GDK_TRACE") && !strcmp(getenv("BEER_GDK_TRACE"), "1");
    if (!tracing) return hr;                    /* only here for the sign-in prompt / XNetworking (FH6 path) */
    static _Atomic(u32) query_lines;
    if ((u32)hr || atomic_fetch_add(&query_lines, 1) < 64)
        fprintf(stderr, "[GDK] QueryApiImpl(provider %s, iid %s) -> 0x%llx object 0x%llx\n", provider_text, iid_text,
                (unsigned long long)hr, (unsigned long long)object);
    if (!((u32)hr & 0x80000000u) && api && object) {
        const u64 proxy = gdk_proxy_wrap(object, iid_text);
        *api = proxy;
        static _Atomic(u32) announced[GDK_PROXY_MAX];
        if (proxy != object && !atomic_exchange(&announced[((GdkProxy *)(uintptr_t)proxy)->id], 1))
            fprintf(stderr, "[GDK]   object 0x%llx (provider %s) -> obj%u\n", (unsigned long long)object, provider_text,
                    ((GdkProxy *)(uintptr_t)proxy)->id);
    }
    return hr;
}
static u64 gdk_trace_init(int which, u64 a, u64 b, u64 c, u64 d)
{
    const u64 hr = call_guest_nested((GuestNtCall)(uintptr_t)g_gdk_init_real[which], a, b, c, d, 0, 0, 0, 0, 0, 0, 0);
    if (gdk_trace_results_only())
        fprintf(stderr, "[GDK] %s -> 0x%llx\n", g_gdk_init_names[which], (unsigned long long)hr);
    else
        fprintf(stderr, "[GDK] %s(%llx, %llx, %llx, %llx) -> 0x%llx\n", g_gdk_init_names[which], (unsigned long long)a,
                (unsigned long long)b, (unsigned long long)c, (unsigned long long)d, (unsigned long long)hr);
    return hr;
}
static u64 __attribute__((ms_abi)) gdk_trace_init0(u64 a, u64 b, u64 c, u64 d) { return gdk_trace_init(0, a, b, c, d); }
static u64 __attribute__((ms_abi)) gdk_trace_init1(u64 a, u64 b, u64 c, u64 d) { return gdk_trace_init(1, a, b, c, d); }
static u64 __attribute__((ms_abi)) gdk_trace_init2(u64 a, u64 b, u64 c, u64 d) { return gdk_trace_init(2, a, b, c, d); }

static u64 gdk_trace_thunk(const char *label, u64 fn)
{
    if (g_nstubs >= MAX_STUBS) return 0;
    g_snames[g_nstubs] = strdup(label);
    emit_impl_thunk(g_nstubs, fn);
    return (u64)(g_tramp + g_nstubs++ * THUNK_SZ);
}

/* GetProcAddress result for module `hmod`: the traced wrapper when it is one of xgameruntime.dll's API entry points. */
static u64 beer_gdk_trace_wrap(u64 hmod, const char *name, u64 address)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_TRACE") && !strcmp(getenv("BEER_GDK_TRACE"), "1");
    if ((!on && !xbox_signin_enabled() && !xnet_enabled()) || !address || (uintptr_t)name <= 0xffffu) return address;
    const GuestDll *dll = guest_dll_from_handle(hmod);
    if (!dll || strcasecmp(dll->name, "xgameruntime.dll")) return address;
    if (dll->image && dll->image_size >= 0x31b780 + 26 * sizeof(u64)
        && (u64)(uintptr_t)dll->image <= UINT64_MAX - dll->image_size)
        g_gdk_token_native_base = (u64)(uintptr_t)dll->image;
    if (!g_gdk_proxy_vtbl[0]) gdk_proxy_vtbl_init();
    u64 wrapped = 0;
    if (!strcmp(name, "QueryApiImpl")) {
        g_gdk_query_real = address;
        wrapped = gdk_trace_thunk("xgameruntime!QueryApiImpl(trace)", (u64)(uintptr_t)gdk_trace_QueryApiImpl);
    }
    for (int i = 0; i < 3 && !wrapped && on; ++i)
        if (!strcmp(name, g_gdk_init_names[i])) {
            g_gdk_init_real[i] = address;
            static const ImplFn fns[3] = { (ImplFn)gdk_trace_init0, (ImplFn)gdk_trace_init1, (ImplFn)gdk_trace_init2 };
            wrapped = gdk_trace_thunk(g_gdk_init_names[i], (u64)(uintptr_t)fns[i]);
        }
    if (wrapped) fprintf(stderr, "[GDK] tracing %s (real 0x%llx)\n", name, (unsigned long long)address);
    return wrapped ? wrapped : address;
}

/* ---- BEER_GDK_SERVICE_PROBE=1: a stand-in for the Gaming Services COM server ----
 * xgameruntime.dll creates CLSID 834366da-2d43-4fe3-8dcd-42ff2274bd0d (in-proc or local server) and asks for IID
 * d8adeeb3-9e06-4568-a634-d5e8dd1843ee before it initializes. The probe answers with an object whose every method is
 * logged (slot, first arguments) and returns E_NOTIMPL, to learn the interface the runtime expects. Diagnostic. */
#define GDK_PROBE_SLOTS 64
typedef struct { const u64 *vtbl; _Atomic(u32) refs; } GdkProbe;
static u64 g_gdk_probe_vtbl[GDK_PROBE_SLOTS];
static GdkProbe g_gdk_probe = { g_gdk_probe_vtbl, 1 };
static u64 gdk_probe_call(u32 slot, u64 a, u64 b, u64 c, u64 d)
{
    static _Atomic(u32) counts[GDK_PROBE_SLOTS];
    if (atomic_fetch_add(&counts[slot], 1) < 16)
        fprintf(stderr, "[GDKSVC] slot %u (%llx, %llx, %llx, %llx) -> E_NOTIMPL\n", slot, (unsigned long long)a,
                (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);
    return 0x80004001u;
}
static u64 __attribute__((ms_abi)) gdk_probe_qi(GdkProbe *self, const u8 *iid, void **out)
{
    char text[40];
    gdk_guid_text(iid, text, sizeof(text));
    static const u8 unknown[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
    static const u8 broker[16] = { 0xb3,0xee,0xad,0xd8, 0x06,0x9e, 0x68,0x45, 0xa6,0x34,0xd5,0xe8,0xdd,0x18,0x43,0xee };
    const int ok = iid && (!memcmp(iid, unknown, 16) || !memcmp(iid, broker, 16));
    fprintf(stderr, "[GDKSVC] QueryInterface(%s) -> %s\n", text, ok ? "S_OK" : "E_NOINTERFACE");
    if (!out) return 0x80004003u;
    *out = ok ? (void *)self : NULL;
    if (ok) atomic_fetch_add(&self->refs, 1);
    return ok ? 0 : 0x80004002u;
}
static u64 __attribute__((ms_abi)) gdk_probe_addref(GdkProbe *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static u64 __attribute__((ms_abi)) gdk_probe_release(GdkProbe *self) { return atomic_fetch_sub(&self->refs, 1) - 1; }
#define GDK_PROBE_SLOT(N) \
    static u64 __attribute__((ms_abi)) gdk_probe_slot_##N(GdkProbe *s, u64 a, u64 b, u64 c, u64 d) \
    { (void)s; return gdk_probe_call(N, a, b, c, d); }
/* IGameCoreTelemetryService_V1 (IID d8adeeb3, from gamingservicesproxy.dll's MIDL tables): methods 3 and 4 are
 * HRESULT (BOOLEAN *out). Beer collects no telemetry: both answer FALSE. */
static u64 __attribute__((ms_abi)) gdk_telemetry_query(GdkProbe *s, u8 *out, u32 slot)
{
    (void)s;
    if (out) *out = 0;
    static _Atomic(u32) logged;
    if (atomic_fetch_add(&logged, 1) < 8) fprintf(stderr, "[GDKSVC] telemetry query slot %u -> S_OK (FALSE)\n", slot);
    return 0;
}
static u64 __attribute__((ms_abi)) gdk_probe_slot_3(GdkProbe *s, u64 a, u64 b, u64 c, u64 d)
{ (void)b; (void)c; (void)d; return gdk_telemetry_query(s, (u8 *)(uintptr_t)a, 3); }
static u64 __attribute__((ms_abi)) gdk_probe_slot_4(GdkProbe *s, u64 a, u64 b, u64 c, u64 d)
{ (void)b; (void)c; (void)d; return gdk_telemetry_query(s, (u8 *)(uintptr_t)a, 4); }
GDK_PROBE_SLOT(5) GDK_PROBE_SLOT(6) GDK_PROBE_SLOT(7) GDK_PROBE_SLOT(8)
GDK_PROBE_SLOT(9) GDK_PROBE_SLOT(10) GDK_PROBE_SLOT(11) GDK_PROBE_SLOT(12) GDK_PROBE_SLOT(13) GDK_PROBE_SLOT(14)
GDK_PROBE_SLOT(15) GDK_PROBE_SLOT(16) GDK_PROBE_SLOT(17) GDK_PROBE_SLOT(18) GDK_PROBE_SLOT(19) GDK_PROBE_SLOT(20)
GDK_PROBE_SLOT(21) GDK_PROBE_SLOT(22) GDK_PROBE_SLOT(23) GDK_PROBE_SLOT(24) GDK_PROBE_SLOT(25) GDK_PROBE_SLOT(26)
GDK_PROBE_SLOT(27) GDK_PROBE_SLOT(28) GDK_PROBE_SLOT(29) GDK_PROBE_SLOT(30) GDK_PROBE_SLOT(31) GDK_PROBE_SLOT(32)
/* Creates the probe for the Gaming Services class; 0 = not this class or probing is off. */
static int beer_gdk_service_probe(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 service[16] = { 0xda,0x66,0x43,0x83, 0x43,0x2d, 0xe3,0x4f, 0x8d,0xcd,0x42,0xff,0x22,0x74,0xbd,0x0d };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, service, 16)) return 0;
    if (!g_gdk_probe_vtbl[0]) {
        g_gdk_probe_vtbl[0] = (u64)(uintptr_t)gdk_probe_qi;
        g_gdk_probe_vtbl[1] = (u64)(uintptr_t)gdk_probe_addref;
        g_gdk_probe_vtbl[2] = (u64)(uintptr_t)gdk_probe_release;
        static const void *const slots[] = {
            gdk_probe_slot_3, gdk_probe_slot_4, gdk_probe_slot_5, gdk_probe_slot_6, gdk_probe_slot_7, gdk_probe_slot_8,
            gdk_probe_slot_9, gdk_probe_slot_10, gdk_probe_slot_11, gdk_probe_slot_12, gdk_probe_slot_13,
            gdk_probe_slot_14, gdk_probe_slot_15, gdk_probe_slot_16, gdk_probe_slot_17, gdk_probe_slot_18,
            gdk_probe_slot_19, gdk_probe_slot_20, gdk_probe_slot_21, gdk_probe_slot_22, gdk_probe_slot_23,
            gdk_probe_slot_24, gdk_probe_slot_25, gdk_probe_slot_26, gdk_probe_slot_27, gdk_probe_slot_28,
            gdk_probe_slot_29, gdk_probe_slot_30, gdk_probe_slot_31, gdk_probe_slot_32 };
        for (size_t i = 0; i < sizeof(slots) / sizeof(*slots); ++i) g_gdk_probe_vtbl[3 + i] = (u64)(uintptr_t)slots[i];
    }
    *hr = gdk_probe_qi(&g_gdk_probe, iid, out);
    return 1;
}

/* ---- IGameWnfServer (CLSID 42a916ac-911d-47db-8676-8862ec17cc54, local server) / IGameWnfClient ----
 * The Gaming Services notification plumbing (MIDL tables in gamingservicesproxy.dll):
 *   IGameWnfServer {ef8615e3-b070-48de-b115-302ff9a8a1b8}: 3 HRESULT (IGameWnfClient **out)
 *   IGameWnfClient {66e7f310-e333-40ec-98c3-e4e22c945505}: 3 HRESULT ([out] HSTRING: name of a service-owned event) */
/* label: log name; inspectable: also answers IInspectable (WinRT-style interfaces). */
typedef struct { const u64 *vtbl; _Atomic(u32) refs; const u8 *iid; const char *label; int inspectable; } GdkSimpleObj;
static u64 __attribute__((ms_abi)) gdk_simple_qi(GdkSimpleObj *self, const u8 *iid, void **out)
{
    static const u8 unknown[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
    static const u8 inspectable[16] = { 0xe0,0xe2,0x86,0xaf, 0x2d,0xb1, 0x6a,0x4c, 0x9c,0x5a,0xd7,0xaa,0x65,0x10,0x1e,0x90 };
    char text[40];
    gdk_guid_text(iid, text, sizeof(text));
    const int ok = iid && (!memcmp(iid, unknown, 16) || !memcmp(iid, self->iid, 16)
                           || (self->inspectable && !memcmp(iid, inspectable, 16)));
    fprintf(stderr, "[GDKSVC] %s QueryInterface(%s) -> %s\n", self->label, text,
            ok ? "S_OK" : "E_NOINTERFACE");
    if (!out) return 0x80004003u;
    *out = ok ? (void *)self : NULL;
    if (ok) atomic_fetch_add(&self->refs, 1);
    return ok ? 0 : 0x80004002u;
}
static u64 __attribute__((ms_abi)) gdk_simple_addref(GdkSimpleObj *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static u64 __attribute__((ms_abi)) gdk_simple_release(GdkSimpleObj *self) { return atomic_fetch_sub(&self->refs, 1) - 1; }
static const u8 g_iid_wnf_server[16] = { 0xe3,0x15,0x86,0xef, 0x70,0xb0, 0xde,0x48, 0xb1,0x15,0x30,0x2f,0xf9,0xa8,0xa1,0xb8 };
static const u8 g_iid_wnf_client[16] = { 0x10,0xf3,0xe7,0x66, 0x33,0xe3, 0xec,0x40, 0x98,0xc3,0xe4,0xe2,0x2c,0x94,0x55,0x05 };
static u64 g_wnf_client_vtbl[4], g_wnf_server_vtbl[4];
static GdkSimpleObj g_wnf_client = { g_wnf_client_vtbl, 1, g_iid_wnf_client, "WnfClient", 0 };
static GdkSimpleObj g_wnf_server = { g_wnf_server_vtbl, 1, g_iid_wnf_server, "WnfServer", 0 };
/* IGameWnfClient method 3: [out] HSTRING, the name of an event the service owns; the runtime opens it with
 * OpenEventW(SYNCHRONIZE) and waits on it for state-change notifications. The stand-in service owns one named,
 * never-signalled event (no notifications) and hands out its name. */
static u64 __attribute__((ms_abi)) gdk_wnf_client_handle(GdkSimpleObj *self, u64 *text)
{
    (void)self;
    if (!text) return 0x80004003u;
    static u16 name[64];
    static u32 name_len;
    if (!name_len) {
        char narrow[64];
        int n = snprintf(narrow, sizeof(narrow), "Local\\BeerGameWnf_%d", (int)getpid());
        for (int i = 0; i < n; i++) name[i] = (u16)(unsigned char)narrow[i];
        name[n] = 0;
        if (!impl_CreateEventW(0, 1, 0, (u64)(uintptr_t)name)) return 0x80004005u;  /* kept open: the service's copy */
        name_len = (u32)n;
    }
    BeerHString *str = NULL;
    const u64 hr = impl_WindowsCreateString(name, name_len, &str);
    *text = hr ? 0 : (u64)(uintptr_t)str;
    fprintf(stderr, "[GDKSVC] WnfClient event name -> hr=0x%llx\n", (unsigned long long)hr);
    return hr;
}
static u64 __attribute__((ms_abi)) gdk_wnf_server_client(GdkSimpleObj *self, void **out)
{
    (void)self;
    if (!out) return 0x80004003u;
    atomic_fetch_add(&g_wnf_client.refs, 1);
    *out = &g_wnf_client;
    fprintf(stderr, "[GDKSVC] WnfServer.GetClient -> client\n");
    return 0;
}
/* CoCreateInstance of the WNF server class (local server); 0 = not this class or the service stand-in is off. */
static int beer_gdk_wnf_server(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 clsid_wnf[16] = { 0xac,0x16,0xa9,0x42, 0x1d,0x91, 0xdb,0x47, 0x86,0x76,0x88,0x62,0xec,0x17,0xcc,0x54 };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, clsid_wnf, 16)) return 0;
    if (!g_wnf_server_vtbl[0]) {
        g_wnf_server_vtbl[0] = g_wnf_client_vtbl[0] = (u64)(uintptr_t)gdk_simple_qi;
        g_wnf_server_vtbl[1] = g_wnf_client_vtbl[1] = (u64)(uintptr_t)gdk_simple_addref;
        g_wnf_server_vtbl[2] = g_wnf_client_vtbl[2] = (u64)(uintptr_t)gdk_simple_release;
        g_wnf_server_vtbl[3] = (u64)(uintptr_t)gdk_wnf_server_client;
        g_wnf_client_vtbl[3] = (u64)(uintptr_t)gdk_wnf_client_handle;
    }
    *hr = gdk_simple_qi(&g_wnf_server, iid, out);
    return 1;
}

/* ---- GamePlatformXRuntimeService (CLSID 8a27d3ce-19f3-4ce7-8e51-cbbdc8dee291, Gaming Services local server) ----
 * From gamingservicesproxy.dll's MIDL tables:
 *   IGamePlatformXRuntimeServer {1fec1b52-5b90-4316-b6b2-cbeee255c3d7}:
 *     3 HRESULT ([in] IGamePlatformXRuntimeClient *client, [out] hyper *cookie)   register for notifications
 *     4 HRESULT ([in] hyper cookie)                                               unregister
 *   IGamePlatformXRuntimeClient {36366c1f-b5ff-42b3-a4e8-03dd891a56cc}: 3 HRESULT ([in] long, [in] string)
 * An idle service: registrations are accepted and kept, no notification is ever sent. */
static const u8 g_iid_xruntime_server[16] = { 0x52,0x1b,0xec,0x1f, 0x90,0x5b, 0x16,0x43, 0xb6,0xb2,0xcb,0xee,0xe2,0x55,0xc3,0xd7 };
static u64 g_xruntime_vtbl[5];
static GdkSimpleObj g_xruntime_server = { g_xruntime_vtbl, 1, g_iid_xruntime_server, "XRuntimeServer", 0 };
#define GDK_XRUNTIME_SLOTS 16
static void *g_xruntime_clients[GDK_XRUNTIME_SLOTS];
static pthread_mutex_t g_xruntime_lock = PTHREAD_MUTEX_INITIALIZER;
static u64 __attribute__((ms_abi)) gdk_xruntime_register(GdkSimpleObj *self, void *client, u64 *cookie)
{
    (void)self;
    if (!client || !cookie) return 0x80070057u;
    pthread_mutex_lock(&g_xruntime_lock);
    int slot = -1;
    for (int i = 0; i < GDK_XRUNTIME_SLOTS; i++) if (!g_xruntime_clients[i]) { slot = i; break; }
    if (slot >= 0) g_xruntime_clients[slot] = client;
    pthread_mutex_unlock(&g_xruntime_lock);
    if (slot < 0) return 0x8007000Eu;
    u64 (__attribute__((ms_abi)) *addref)(void *) = (void *)(uintptr_t)(*(u64 **)client)[1];
    addref(client);
    *cookie = (u64)slot + 1;
    fprintf(stderr, "[GDKSVC] XRuntimeServer.Register -> cookie %d\n", slot + 1);
    return 0;
}
static u64 __attribute__((ms_abi)) gdk_xruntime_unregister(GdkSimpleObj *self, u64 cookie)
{
    (void)self;
    void *client = NULL;
    pthread_mutex_lock(&g_xruntime_lock);
    if (cookie >= 1 && cookie <= GDK_XRUNTIME_SLOTS) { client = g_xruntime_clients[cookie - 1]; g_xruntime_clients[cookie - 1] = NULL; }
    pthread_mutex_unlock(&g_xruntime_lock);
    fprintf(stderr, "[GDKSVC] XRuntimeServer.Unregister(%llu)%s\n", (unsigned long long)cookie, client ? "" : " (unknown)");
    if (!client) return 0x80070057u;
    u64 (__attribute__((ms_abi)) *release)(void *) = (void *)(uintptr_t)(*(u64 **)client)[2];
    release(client);
    return 0;
}
static int beer_gdk_xruntime_server(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 clsid_xrt[16] = { 0xce,0xd3,0x27,0x8a, 0xf3,0x19, 0xe7,0x4c, 0x8e,0x51,0xcb,0xbd,0xc8,0xde,0xe2,0x91 };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, clsid_xrt, 16)) return 0;
    if (!g_xruntime_vtbl[0]) {
        g_xruntime_vtbl[0] = (u64)(uintptr_t)gdk_simple_qi;
        g_xruntime_vtbl[1] = (u64)(uintptr_t)gdk_simple_addref;
        g_xruntime_vtbl[2] = (u64)(uintptr_t)gdk_simple_release;
        g_xruntime_vtbl[3] = (u64)(uintptr_t)gdk_xruntime_register;
        g_xruntime_vtbl[4] = (u64)(uintptr_t)gdk_xruntime_unregister;
    }
    *hr = gdk_simple_qi(&g_xruntime_server, iid, out);
    return 1;
}

/* ---- GameCoreInitService (CLSID d0425b83-0b06-45f7-87bb-2824e4d6da9e, Gaming Services local server) ----
 *   IGameCoreInitService_V1 {f8c70f35-75d0-420c-a481-2506c766a586}:
 *     3 HRESULT ([in] wstring, [in] IStream *)    the runtime announces the title (its config) to the service
 *     4 HRESULT ([in] wstring)                    and withdraws it
 * No outputs: the stand-in records what it was given and accepts. */
static const u8 g_iid_init_service[16] = { 0x35,0x0f,0xc7,0xf8, 0xd0,0x75, 0x0c,0x42, 0xa4,0x81,0x25,0x06,0xc7,0x66,0xa5,0x86 };
static u64 g_init_service_vtbl[5];
static GdkSimpleObj g_init_service = { g_init_service_vtbl, 1, g_iid_init_service, "InitService", 0 };
static void gdk_narrow(const u16 *w, char *out, size_t cap)
{
    size_t n = 0;
    if (w) while (w[n] && n + 1 < cap) { out[n] = w[n] < 0x80 ? (char)w[n] : '?'; n++; }
    out[n] = 0;
}
/* The title this process registered (InitService method 3): its package full name, the answer to PackageIo's
 * "which package is this executable" (Gaming Services maps a title's files to the title it registered). */
static u16 g_gdk_title_package[128];
static u16 g_gdk_title_dir[520];      /* install directory (Windows path), from PackageIo method 3 */
static u32 g_gdk_title_package_len;
static pthread_mutex_t g_gdk_title_lock = PTHREAD_MUTEX_INITIALIZER;
static u64 __attribute__((ms_abi)) gdk_init_service_begin(GdkSimpleObj *self, const u16 *text, void *stream)
{
    (void)self;
    char name[512];
    gdk_narrow(text, name, sizeof(name));
    if (text) {
        pthread_mutex_lock(&g_gdk_title_lock);
        u32 n = 0;
        while (text[n] && n + 1 < sizeof(g_gdk_title_package) / 2) { g_gdk_title_package[n] = text[n]; n++; }
        g_gdk_title_package[n] = 0;
        g_gdk_title_package_len = n;
        pthread_mutex_unlock(&g_gdk_title_lock);
    }
    u64 size = ~0ull;
    if (stream) {   /* IStream::Stat (slot 12): STATSTG.cbSize at offset 8 */
        u8 st[80] = {0};
        typedef u64 (__attribute__((ms_abi)) *StatFn)(void *, void *, u32);
        if (!((StatFn)(uintptr_t)(*(u64 **)stream)[12])(stream, st, 1 /* STATFLAG_NONAME */)) memcpy(&size, st + 8, 8);
    }
    fprintf(stderr, "[GDKSVC] InitService method 3 (\"%s\", stream %p, %lld bytes) -> S_OK\n", name, stream, (long long)size);
    if (stream && size != ~0ull && size < (1u << 20) && getenv("BEER_GDK_SERVICE_DUMP")) {
        typedef u64 (__attribute__((ms_abi)) *SeekFn)(void *, s64, u32, u64 *);
        typedef u64 (__attribute__((ms_abi)) *ReadFn)(void *, void *, u32, u32 *);
        u8 *buf = malloc(size + 1);
        u32 got = 0;
        if (buf && !((SeekFn)(uintptr_t)(*(u64 **)stream)[5])(stream, 0, 0, NULL)
            && !((ReadFn)(uintptr_t)(*(u64 **)stream)[3])(stream, buf, (u32)size, &got)) {
            FILE *f = fopen(getenv("BEER_GDK_SERVICE_DUMP"), "wb");
            if (f) { fwrite(buf, 1, got, f); fclose(f); }
            ((SeekFn)(uintptr_t)(*(u64 **)stream)[5])(stream, 0, 0, NULL);
        }
        free(buf);
    }
    return 0;
}
static u64 __attribute__((ms_abi)) gdk_init_service_end(GdkSimpleObj *self, const u16 *text)
{
    (void)self;
    char name[512];
    gdk_narrow(text, name, sizeof(name));
    fprintf(stderr, "[GDKSVC] InitService method 4 (\"%s\") -> S_OK\n", name);
    return 0;
}
static int beer_gdk_init_service(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 clsid_init[16] = { 0x83,0x5b,0x42,0xd0, 0x06,0x0b, 0xf7,0x45, 0x87,0xbb,0x28,0x24,0xe4,0xd6,0xda,0x9e };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, clsid_init, 16)) return 0;
    if (!g_init_service_vtbl[0]) {
        g_init_service_vtbl[0] = (u64)(uintptr_t)gdk_simple_qi;
        g_init_service_vtbl[1] = (u64)(uintptr_t)gdk_simple_addref;
        g_init_service_vtbl[2] = (u64)(uintptr_t)gdk_simple_release;
        g_init_service_vtbl[3] = (u64)(uintptr_t)gdk_init_service_begin;
        g_init_service_vtbl[4] = (u64)(uintptr_t)gdk_init_service_end;
    }
    *hr = gdk_simple_qi(&g_init_service, iid, out);
    return 1;
}

/* ---- GrtsUsersSkuSpecificServer (CLSID d271b28b-505c-406f-bcc8-46cabb249e2e, Gaming Services local server) ----
 * The XUser service (Xbox sign-in). From gamingservicesproxy.dll's MIDL tables (WinRT-style, slots 3-5 IInspectable):
 *   IUsersXalServer {903de535-e51b-48d3-b30c-33f95f2bf1bc}:
 *     6 HRESULT ([in] IUsersClient *callback, [in] hyper, [in] hyper, [out] IUsersSkuSpecificServerConnection **)
 *     7 HRESULT ([in] hyper, [in] hyper)
 *     8 HRESULT ([in] hyper, [in] hyper, [out] 16-byte auth state): see gdk_users_server_m8
 *   IUsersSkuSpecificServerConnection (versions 1-9): the per-process connection, below.
 * This stands in for a machine where Gaming Services runs and nobody is signed in to Xbox: connecting works, and every
 * user or token request is answered as such. It never invents a user, a sign-in or a token. */
#define GDK_E_GAMEUSER_NO_DEFAULT_USER 0x89245106u
static const u8 g_iid_users_xal_server[16] = { 0x35,0xe5,0x3d,0x90, 0x1b,0xe5, 0xd3,0x48, 0xb3,0x0c,0x33,0xf9,0x5f,0x2b,0xf1,0xbc };
static u64 g_users_server_vtbl[9];
static GdkSimpleObj g_users_server = { g_users_server_vtbl, 1, g_iid_users_xal_server, "UsersXalServer", 1 };
static void *g_users_client;
static u64 __attribute__((ms_abi)) gdk_insp_iids(GdkSimpleObj *self, u32 *count, void **iids)
{ (void)self; if (count) *count = 0; if (iids) *iids = NULL; return 0; }
static u64 __attribute__((ms_abi)) gdk_insp_class(GdkSimpleObj *self, u64 *name) { (void)self; if (name) *name = 0; return 0; }
static u64 __attribute__((ms_abi)) gdk_insp_trust(GdkSimpleObj *self, u32 *level) { (void)self; if (level) *level = 0; return 0; }
/* The connection (IUsersSkuSpecificServerConnection, versions 1-9, one object). MIDL shapes:
 *   v1 6 (enum, [out] async)            7 (user, enum, url, method, headers, [out] async)   8 (... + body)
 *      9 (user, enum, [out] async)       10 (user, enum, long, [out] async)                   11 (user, HSTRING, [out] async)
 *   v2 6 (user)    v3 6 (user, [out] async)    v4 6 (user, enum, HSTRING, [out] async)    v5 6 (user, [out] small)
 *   v6 6-10 (user, ...)    v7 6 ([out] small)  7 (user, [out] iface)
 *   v8 6 (user, enum, HSTRING, small, [out] async)  7-10 ([out] 48-byte struct)  11-13 (not decoded)
 *   v9 6 (user, enum, HSTRING, [out] async)
 *   IUsersXalServerConnection {dea131f9}: 6 (HSTRING, [out] small), 7 ()
 * Nobody is signed in: adding a user answers E_GAMEUSER_NO_DEFAULT_USER, anything about a particular user
 * E_GAMEUSER_USER_NOT_FOUND. The user-independent queries (v7 6, v8 7-13) are not known yet: they log, E_NOTIMPL. */
#define GDK_E_GAMEUSER_USER_NOT_FOUND 0x89245104u
typedef struct { const u64 *vtbl; int version; } GdkConnFace;
static _Atomic(u32) g_users_conn_refs = 1;
static const u8 g_iid_users_conn[10][16] = {
    { 0x63,0x0d,0x07,0x6f,0x98,0xdf,0x65,0x48,0xad,0x33,0x80,0x9b,0x89,0xdc,0xf0,0xef },   /* v1 {6f070d63-df98-4865-ad33-809b89dcf0ef} */
    { 0xd8,0x4b,0x0f,0x39,0x60,0x36,0x9e,0x40,0x8f,0xaf,0xda,0xcd,0xb4,0x40,0xa0,0xee },   /* v2 {390f4bd8-3660-409e-8faf-dacdb440a0ee} */
    { 0xfe,0xea,0x73,0xad,0x34,0xc0,0x8b,0x41,0x89,0xc0,0x23,0x1a,0x66,0xc8,0xde,0x26 },   /* v3 {ad73eafe-c034-418b-89c0-231a66c8de26} */
    { 0x87,0x10,0xe1,0xef,0xc4,0x73,0x16,0x49,0xae,0xde,0x30,0x90,0x61,0x81,0x23,0xb9 },   /* v4 {efe11087-73c4-4916-aede-3090618123b9} */
    { 0xd6,0x4e,0x04,0x87,0x31,0xfa,0xe8,0x4b,0xb8,0xd5,0xb1,0x81,0xc7,0x21,0x03,0x51 },   /* v5 {87044ed6-fa31-4be8-b8d5-b181c7210351} */
    { 0x30,0x30,0xf9,0xdf,0x6a,0x6e,0x62,0x40,0x96,0x6b,0xd9,0x3e,0xee,0x7c,0x01,0x8c },   /* v6 {dff93030-6e6a-4062-966b-d93eee7c018c} */
    { 0x50,0xf5,0x7f,0x20,0xc9,0xcb,0xa9,0x4a,0xb5,0xa3,0x0b,0x85,0xe8,0x59,0x3e,0x2f },   /* v7 {207ff550-cbc9-4aa9-b5a3-0b85e8593e2f} */
    { 0x6a,0x1e,0x1f,0x5a,0x0f,0x3d,0x58,0x4a,0x8e,0x2e,0x9a,0x39,0xe7,0x80,0x3c,0x11 },   /* v8 {5a1f1e6a-3d0f-4a58-8e2e-9a39e7803c11} */
    { 0x8d,0x2e,0x92,0x68,0x1c,0x98,0x8a,0x4e,0xa8,0xab,0xb8,0xa9,0x5b,0x1e,0x5b,0x11 },   /* v9 {68922e8d-981c-4e8a-a8ab-b8a95b1e5b11} */
    { 0xf9,0x31,0xa1,0xde,0xb5,0xb1,0xcd,0x4c,0xa7,0x5c,0xb9,0x07,0x2a,0x4f,0xaf,0x9e },   /* IUsersXalServerConnection {dea131f9-b1b5-4ccd-a75c-b9072a4faf9e} */
};
static u64 g_users_conn_vtbl1[12];
static u64 g_users_conn_vtbl2[7];
static u64 g_users_conn_vtbl3[7];
static u64 g_users_conn_vtbl4[7];
static u64 g_users_conn_vtbl5[7];
static u64 g_users_conn_vtbl6[11];
static u64 g_users_conn_vtbl7[8];
static u64 g_users_conn_vtbl8[14];
static u64 g_users_conn_vtbl9[7];
static u64 g_users_conn_vtbl10[8];
static GdkConnFace g_users_conn_face[10] = {
    { g_users_conn_vtbl1, 1 }, { g_users_conn_vtbl2, 2 }, { g_users_conn_vtbl3, 3 }, { g_users_conn_vtbl4, 4 }, { g_users_conn_vtbl5, 5 }, { g_users_conn_vtbl6, 6 }, { g_users_conn_vtbl7, 7 }, { g_users_conn_vtbl8, 8 }, { g_users_conn_vtbl9, 9 }, { g_users_conn_vtbl10, 10 }
};
static u64 __attribute__((ms_abi)) gdk_conn_qi(GdkConnFace *self, const u8 *iid, void **out)
{
    static const u8 unknown[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
    static const u8 inspectable[16] = { 0xe0,0xe2,0x86,0xaf, 0x2d,0xb1, 0x6a,0x4c, 0x9c,0x5a,0xd7,0xaa,0x65,0x10,0x1e,0x90 };
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid) return 0x80070057u;
    GdkConnFace *face = NULL;
    if (!memcmp(iid, unknown, 16) || !memcmp(iid, inspectable, 16)) face = &g_users_conn_face[0];
    for (int k = 0; k < 10 && !face; k++) if (!memcmp(iid, g_iid_users_conn[k], 16)) face = &g_users_conn_face[k];
    if (!face) {
        char text[40];
        gdk_guid_text(iid, text, sizeof(text));
        fprintf(stderr, "[GDKSVC] UsersConnection QueryInterface(%s) -> E_NOINTERFACE\n", text);
        return 0x80004002u;
    }
    (void)self;
    atomic_fetch_add(&g_users_conn_refs, 1);
    *out = face;
    return 0;
}
static u64 __attribute__((ms_abi)) gdk_conn_addref(GdkConnFace *self) { (void)self; return atomic_fetch_add(&g_users_conn_refs, 1) + 1; }
static u64 __attribute__((ms_abi)) gdk_conn_release(GdkConnFace *self) { (void)self; return atomic_fetch_sub(&g_users_conn_refs, 1) - 1; }
#define GDK_CONN_METHOD(v, n, code, what) \
    static u64 __attribute__((ms_abi)) gdk_conn_v##v##_m##n(GdkConnFace *self, u64 a, u64 b, u64 c, u64 d) \
    { (void)self; fprintf(stderr, "[GDKSVC] UsersConnection%d method %d (0x%llx, 0x%llx, 0x%llx, 0x%llx) -> %s\n", v, n, \
      (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d, what); return code; }
GDK_CONN_METHOD(1, 6, GDK_E_GAMEUSER_NO_DEFAULT_USER, "no signed-in user")
GDK_CONN_METHOD(1, 7, GDK_E_GAMEUSER_NO_DEFAULT_USER, "no signed-in user")
GDK_CONN_METHOD(1, 8, GDK_E_GAMEUSER_NO_DEFAULT_USER, "no signed-in user")
GDK_CONN_METHOD(1, 9, GDK_E_GAMEUSER_NO_DEFAULT_USER, "no signed-in user")
GDK_CONN_METHOD(1, 10, GDK_E_GAMEUSER_NO_DEFAULT_USER, "no signed-in user")
GDK_CONN_METHOD(1, 11, GDK_E_GAMEUSER_NO_DEFAULT_USER, "no signed-in user")
GDK_CONN_METHOD(2, 6, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(3, 6, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(4, 6, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(5, 6, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(6, 6, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(6, 7, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(6, 8, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(6, 9, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(6, 10, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(7, 6, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(7, 7, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(8, 6, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
GDK_CONN_METHOD(8, 7, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(8, 8, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(8, 9, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(8, 10, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(8, 11, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(8, 12, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(8, 13, 0x80004001u, "E_NOTIMPL")
GDK_CONN_METHOD(9, 6, GDK_E_GAMEUSER_USER_NOT_FOUND, "no such user")
/* IUsersXalServerConnection (asked for on the undocked path): 6 ([in] HSTRING, [out] small), 7 (). */
static u64 __attribute__((ms_abi)) gdk_conn_xal_m6(GdkConnFace *self, u64 text, u8 *out)
{
    (void)self;
    u32 len = 0;
    const u16 *w = text ? (const u16 *)(uintptr_t)impl_WindowsGetStringRawBuffer((const BeerHString *)(uintptr_t)text, &len) : NULL;
    char narrow[256];
    u32 n = 0;
    for (; w && n < len && n + 1 < sizeof(narrow); n++) narrow[n] = w[n] < 0x80 ? (char)w[n] : '?';
    narrow[n] = 0;
    if (out) *out = 0;
    fprintf(stderr, "[GDKSVC] UsersXalServerConnection method 6 (\"%s\") -> E_NOTIMPL\n", narrow);
    return 0x80004001u;
}
static u64 __attribute__((ms_abi)) gdk_conn_xal_m7(GdkConnFace *self)
{ (void)self; fprintf(stderr, "[GDKSVC] UsersXalServerConnection method 7 () -> S_OK\n"); return 0; }
static void gdk_conn_init(void)
{
    { u64 *t = g_users_conn_vtbl10;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_xal_m6; t[7] = (u64)(uintptr_t)gdk_conn_xal_m7; }
    { u64 *t = g_users_conn_vtbl1;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v1_m6; t[7] = (u64)(uintptr_t)gdk_conn_v1_m7; t[8] = (u64)(uintptr_t)gdk_conn_v1_m8; t[9] = (u64)(uintptr_t)gdk_conn_v1_m9; t[10] = (u64)(uintptr_t)gdk_conn_v1_m10; t[11] = (u64)(uintptr_t)gdk_conn_v1_m11; }
    { u64 *t = g_users_conn_vtbl2;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v2_m6; }
    { u64 *t = g_users_conn_vtbl3;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v3_m6; }
    { u64 *t = g_users_conn_vtbl4;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v4_m6; }
    { u64 *t = g_users_conn_vtbl5;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v5_m6; }
    { u64 *t = g_users_conn_vtbl6;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v6_m6; t[7] = (u64)(uintptr_t)gdk_conn_v6_m7; t[8] = (u64)(uintptr_t)gdk_conn_v6_m8; t[9] = (u64)(uintptr_t)gdk_conn_v6_m9; t[10] = (u64)(uintptr_t)gdk_conn_v6_m10; }
    { u64 *t = g_users_conn_vtbl7;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v7_m6; t[7] = (u64)(uintptr_t)gdk_conn_v7_m7; }
    { u64 *t = g_users_conn_vtbl8;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v8_m6; t[7] = (u64)(uintptr_t)gdk_conn_v8_m7; t[8] = (u64)(uintptr_t)gdk_conn_v8_m8; t[9] = (u64)(uintptr_t)gdk_conn_v8_m9; t[10] = (u64)(uintptr_t)gdk_conn_v8_m10; t[11] = (u64)(uintptr_t)gdk_conn_v8_m11; t[12] = (u64)(uintptr_t)gdk_conn_v8_m12; t[13] = (u64)(uintptr_t)gdk_conn_v8_m13; }
    { u64 *t = g_users_conn_vtbl9;
      t[0] = (u64)(uintptr_t)gdk_conn_qi; t[1] = (u64)(uintptr_t)gdk_conn_addref; t[2] = (u64)(uintptr_t)gdk_conn_release;
      t[3] = (u64)(uintptr_t)gdk_insp_iids; t[4] = (u64)(uintptr_t)gdk_insp_class; t[5] = (u64)(uintptr_t)gdk_insp_trust;
      t[6] = (u64)(uintptr_t)gdk_conn_v9_m6; }
}
static u64 __attribute__((ms_abi)) gdk_users_connect(GdkSimpleObj *self, void *client, u64 a, u64 b, void **out)
{
    (void)self;
    if (!out) return 0x80004003u;
    if (client && !g_users_client) {
        g_users_client = client;
        ((u64 (__attribute__((ms_abi)) *)(void *))(uintptr_t)(*(u64 **)client)[1])(client);
    }
    atomic_fetch_add(&g_users_conn_refs, 1);
    *out = &g_users_conn_face[0];
    fprintf(stderr, "[GDKSVC] UsersXalServer.Connect(client %p, 0x%llx, 0x%llx) -> connection\n", client,
            (unsigned long long)a, (unsigned long long)b);
    return 0;
}
static u64 __attribute__((ms_abi)) gdk_users_server_m7(GdkSimpleObj *self, u64 a, u64 b)
{ (void)self; fprintf(stderr, "[GDKSVC] UsersXalServer method 7 (0x%llx, 0x%llx) -> S_OK\n", (unsigned long long)a, (unsigned long long)b); return 0; }
/* Method 8 (client version major, minor, [out] 16-byte state): the auth-stack query behind the runtime's
 * "UndockedAuthEnabled" check (xgameruntime asks only when HKLM\Software\Microsoft\GamingServices has no such DWORD).
 * The state is { HSTRING detail; u32 value; u8 pad; u8 undocked; } (offsets 0, 8, 0xd), logged as PcGdkAuthState.
 * Undocked = Gaming Services hosts Xbox sign-in itself (current Gaming Services); docked = the legacy path through
 * Windows' XblAuthManager. The stand-in is the former. It reports which stack answers, not whether anyone is signed in. */
static u64 __attribute__((ms_abi)) gdk_users_server_m8(GdkSimpleObj *self, u64 major, u64 minor, u8 *state)
{
    (void)self;
    if (!state) return 0x80004003u;
    memset(state, 0, 16);
    state[0xd] = 1;
    fprintf(stderr, "[GDKSVC] UsersXalServer auth state (client %llx.%llx) -> undocked\n",
            (unsigned long long)major, (unsigned long long)minor);
    return 0;
}
static int beer_gdk_users_server(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 clsid_users[16] = { 0x8b,0xb2,0x71,0xd2, 0x5c,0x50, 0x6f,0x40, 0xbc,0xc8,0x46,0xca,0xbb,0x24,0x9e,0x2e };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, clsid_users, 16)) return 0;
    if (!g_users_server_vtbl[0]) {
        u64 *v = g_users_server_vtbl;
        v[0] = (u64)(uintptr_t)gdk_simple_qi; v[1] = (u64)(uintptr_t)gdk_simple_addref;
        v[2] = (u64)(uintptr_t)gdk_simple_release; v[3] = (u64)(uintptr_t)gdk_insp_iids;
        v[4] = (u64)(uintptr_t)gdk_insp_class; v[5] = (u64)(uintptr_t)gdk_insp_trust;
        gdk_conn_init();
        g_users_server_vtbl[6] = (u64)(uintptr_t)gdk_users_connect;
        g_users_server_vtbl[7] = (u64)(uintptr_t)gdk_users_server_m7;
        g_users_server_vtbl[8] = (u64)(uintptr_t)gdk_users_server_m8;
    }
    *hr = gdk_simple_qi(&g_users_server, iid, out);
    return 1;
}

/* ---- GameCorePackageIo (CLSID 1cd4bef6-aeb3-41d7-abbc-61c35ccbd4ad, Gaming Services local server) ----
 *   IGameCorePackageIo_V3 {e4cdee6b-7333-4cd1-bb77-8f2e520c36fb} (package identity / install information):
 *     3 ([in, unique] wstring, [out] 16-byte struct)       4 ([in] wstring, [out] ?)
 *     5 ([in] wstring, [in] long, [out] cvarray, [out] long) 6 ([in] wstring, [in] long, [in] carray, [out] array)
 *     7 ([in] wstring, [in] long, [out] array, [out] long)  8 ([in] wstring, [out] HSTRING-sized user_marshal)
 *     9 ([in] wstring)                                       10 ([out] 32-byte struct)
 *     11 ([in] wstring, [in] long, [in, unique] wstring, [out] user_marshal(8))
 * Method 3 is provided (below); the rest log what they are given and answer E_NOTIMPL. */
static const u8 g_iid_package_io[16] = { 0x6b,0xee,0xcd,0xe4, 0x33,0x73, 0xd1,0x4c, 0xbb,0x77,0x8f,0x2e,0x52,0x0c,0x36,0xfb };
static u64 g_package_io_vtbl[12];
static GdkSimpleObj g_package_io = { g_package_io_vtbl, 1, g_iid_package_io, "PackageIo", 0 };
/* The first argument of most methods is a wide string; print it when it looks like one. */
static void gdk_maybe_wide(u64 p, char *out, size_t cap)
{
    out[0] = 0;
    if (p < 0x10000 || p > 0x7fffffffffffull) return;
    const u16 *w = (const u16 *)(uintptr_t)p;
    size_t n = 0;
    while (n + 1 < cap && n < 200 && w[n] >= 0x20 && w[n] < 0x7f) { out[n] = (char)w[n]; n++; }
    out[n] = 0;
    if (n < 2 || w[n]) out[0] = 0;
}
#define GDK_PACKAGE_IO_METHOD(n) \
    static u64 __attribute__((ms_abi)) gdk_package_io_m##n(GdkSimpleObj *self, u64 a, u64 b, u64 c, u64 d) \
    { (void)self; char text[208]; gdk_maybe_wide(a, text, sizeof(text)); \
      fprintf(stderr, "[GDKSVC] PackageIo method " #n " (0x%llx \"%s\", 0x%llx, 0x%llx, 0x%llx) -> E_NOTIMPL (from %p)\n", \
              (unsigned long long)a, text, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d, \
              __builtin_return_address(0)); \
      return 0x80004001u; }
/* Method 3 ([in] executable path, [out] { HSTRING extra; HSTRING package_full_name; }): which package a running
 * executable belongs to. xgameruntime stores the full name (and the family name derived from it) as the process's
 * package identity; the first string is optional (stored only when non-empty; its meaning is not known, so it is left
 * empty). The answer is the title this process registered with the init service. Before any registration: E_NOTIMPL. */
static u64 __attribute__((ms_abi)) gdk_package_io_m3(GdkSimpleObj *self, const u16 *path, u64 *out)
{
    (void)self;
    char text[260];
    gdk_narrow(path, text, sizeof(text));
    if (!out) return 0x80004003u;
    out[0] = out[1] = 0;
    pthread_mutex_lock(&g_gdk_title_lock);
    if (path) {   /* the title's install directory: where its MicrosoftGame.config is */
        u32 n = 0, cut = 0;
        while (path[n] && n + 1 < sizeof(g_gdk_title_dir) / 2) { g_gdk_title_dir[n] = path[n]; if (path[n] == '\\') cut = n; n++; }
        g_gdk_title_dir[cut] = 0;
    }
    BeerHString *name = NULL;
    const u64 hr = g_gdk_title_package_len ? impl_WindowsCreateString(g_gdk_title_package, g_gdk_title_package_len, &name)
                                           : 0x80004001u;
    char package[128];
    gdk_narrow(g_gdk_title_package, package, sizeof(package));
    pthread_mutex_unlock(&g_gdk_title_lock);
    if (!hr) out[1] = (u64)(uintptr_t)name;
    fprintf(stderr, "[GDKSVC] PackageIo package of \"%s\" -> %s (hr 0x%llx)\n", text, hr ? "(no title registered)" : package,
            (unsigned long long)hr);
    return hr;
}
GDK_PACKAGE_IO_METHOD(4) GDK_PACKAGE_IO_METHOD(5) GDK_PACKAGE_IO_METHOD(6)
GDK_PACKAGE_IO_METHOD(7) GDK_PACKAGE_IO_METHOD(8) GDK_PACKAGE_IO_METHOD(9) GDK_PACKAGE_IO_METHOD(10)
GDK_PACKAGE_IO_METHOD(11)
static int beer_gdk_package_io(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 clsid_pio[16] = { 0xf6,0xbe,0xd4,0x1c, 0xb3,0xae, 0xd7,0x41, 0xab,0xbc,0x61,0xc3,0x5c,0xcb,0xd4,0xad };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, clsid_pio, 16)) return 0;
    if (!g_package_io_vtbl[0]) {
        u64 *v = g_package_io_vtbl;
        v[0] = (u64)(uintptr_t)gdk_simple_qi; v[1] = (u64)(uintptr_t)gdk_simple_addref; v[2] = (u64)(uintptr_t)gdk_simple_release;
        v[3] = (u64)(uintptr_t)gdk_package_io_m3; v[4] = (u64)(uintptr_t)gdk_package_io_m4; v[5] = (u64)(uintptr_t)gdk_package_io_m5;
        v[6] = (u64)(uintptr_t)gdk_package_io_m6; v[7] = (u64)(uintptr_t)gdk_package_io_m7; v[8] = (u64)(uintptr_t)gdk_package_io_m8;
        v[9] = (u64)(uintptr_t)gdk_package_io_m9; v[10] = (u64)(uintptr_t)gdk_package_io_m10; v[11] = (u64)(uintptr_t)gdk_package_io_m11;
    }
    *hr = gdk_simple_qi(&g_package_io, iid, out);
    return 1;
}

/* ---- GameCorePackageService (CLSID e97eaba8-9bcd-4930-992e-2adc66176817, Gaming Services local server) ----
 *   IGameCorePackageService_V10 {3c573f62-4649-4424-9978-adb20c1aaf14}: the XPackage backend (35 methods: package
 *   enumeration, details (method 33: an 80-byte record), mounting, chunk installs, install monitors). xgameruntime
 *   creates it lazily and reports REGDB_E_CLASSNOTREG as E_GAMEPACKAGE_APP_NOT_PACKAGED.
 * Method 32 (enumeration) is provided; the rest log what they are given and answer E_NOTIMPL. */
static const u8 g_iid_package_service[16] = { 0x62,0x3f,0x57,0x3c,0x49,0x46,0x24,0x44,0x99,0x78,0xad,0xb2,0x0c,0x1a,0xaf,0x14 };
static u64 g_package_service_vtbl[38];
static GdkSimpleObj g_package_service = { g_package_service_vtbl, 1, g_iid_package_service, "PackageService", 0 };
#define GDK_PACKAGE_SERVICE_METHOD(n) \
    static u64 __attribute__((ms_abi)) gdk_package_service_m##n(GdkSimpleObj *self, u64 a, u64 b, u64 c, u64 d) \
    { (void)self; char text[208]; gdk_maybe_wide(a, text, sizeof(text)); \
      fprintf(stderr, "[GDKSVC] PackageService method " #n " (0x%llx \"%s\", 0x%llx, 0x%llx, 0x%llx) -> E_NOTIMPL (from %p)\n", \
              (unsigned long long)a, text, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d, \
              __builtin_return_address(0)); \
      return 0x80004001u; }
/* MicrosoftGame.config values: the first <tag attr="..."> or <tag>text</tag>. The file is small UTF-8 XML. */
static int gdk_config_value(const char *xml, const char *tag, const char *attr, char *out, size_t cap)
{
    char open[64];
    snprintf(open, sizeof(open), "<%s", tag);
    const char *at = xml;
    while ((at = strstr(at, open)) && at[strlen(open)] != ' ' && at[strlen(open)] != '>' && at[strlen(open)] != '/') at++;
    if (!at) return 0;
    const char *end = strchr(at, '>');
    if (!end) return 0;
    const char *from, *to;
    if (attr) {
        char key[64];
        snprintf(key, sizeof(key), " %s=\"", attr);
        from = strstr(at, key);
        if (!from || from > end) return 0;
        from += strlen(key);
        to = strchr(from, '"');
    } else {
        from = end + 1;
        to = strchr(from, '<');
    }
    if (!to) return 0;
    while (from < to && (*from == ' ' || *from == '\n' || *from == '\r' || *from == '\t')) from++;
    while (to > from && (to[-1] == ' ' || to[-1] == '\n' || to[-1] == '\r' || to[-1] == '\t')) to--;
    size_t n = (size_t)(to - from) < cap - 1 ? (size_t)(to - from) : cap - 1;
    memcpy(out, from, n);
    out[n] = 0;
    return 1;
}
static u64 gdk_hstring_from_utf8(const char *text)
{
    if (!text || !*text) return 0;
    u16 wide[512];
    u32 n = 0;
    for (; text[n] && n < 511; n++) wide[n] = (u8)text[n];
    BeerHString *h = NULL;
    return impl_WindowsCreateString(wide, n, &h) ? 0 : (u64)(uintptr_t)h;
}
/* Method 32 ([in] package identifier, [in] long, [in] long, [out] count, [out] records): enumerate packages. The
 * 80-byte record, as xgameruntime turns it into XPackageDetails:
 *   +0 HSTRING (optional, unknown)   +8 HSTRING package full name   +0x10 version (u16 revision, build, minor, major)
 *   +0x18 kind (0 game)   +0x1c flags (1 installing, 2 age restricted)   +0x20 display name   +0x28 description
 *   +0x30 publisher   +0x38 store id   +0x40 HSTRING (optional, unknown)   +0x48 title id (u32)
 * The registered title is the one package: its values come from its MicrosoftGame.config; it is fully installed.
 * Any other identifier: no packages. The records and strings are the caller's (CoTaskMemFree, WindowsDeleteString). */
static u64 __attribute__((ms_abi)) gdk_package_service_m32(GdkSimpleObj *self, const u16 *identifier, u32 kind, u32 scope,
                                                           u32 *count, u8 **records)
{
    (void)self;
    if (!count || !records) return 0x80004003u;
    *count = 0;
    *records = NULL;
    char wanted[128], title[128], dir[520];
    gdk_narrow(identifier, wanted, sizeof(wanted));
    pthread_mutex_lock(&g_gdk_title_lock);
    gdk_narrow(g_gdk_title_package, title, sizeof(title));
    gdk_narrow(g_gdk_title_dir, dir, sizeof(dir));
    pthread_mutex_unlock(&g_gdk_title_lock);
    if (!title[0] || (wanted[0] && strcasecmp(wanted, title))) {
        fprintf(stderr, "[GDKSVC] PackageService enumerate(\"%s\", %u, %u) -> no packages\n", wanted, kind, scope);
        return 0;
    }
    /* Z:\path -> /path for reading the config */
    char host[600], xml[16384] = {0};
    snprintf(host, sizeof(host), "%s/MicrosoftGame.config", (dir[0] && dir[1] == ':') ? dir + 2 : dir);
    for (char *c = host; *c; c++) if (*c == '\\') *c = '/';
    FILE *f = fopen(host, "rb");
    if (f) { size_t got = fread(xml, 1, sizeof(xml) - 1, f); xml[got] = 0; fclose(f); }
    const char *text = xml;
    if ((u8)text[0] == 0xef && (u8)text[1] == 0xbb && (u8)text[2] == 0xbf) text += 3;
    char version[64] = "", display[256] = "", description[256] = "", publisher[256] = "", store[64] = "", title_id[32] = "";
    gdk_config_value(text, "Identity", "Version", version, sizeof(version));
    gdk_config_value(text, "ShellVisuals", "DefaultDisplayName", display, sizeof(display));
    gdk_config_value(text, "ShellVisuals", "Description", description, sizeof(description));
    gdk_config_value(text, "ShellVisuals", "PublisherDisplayName", publisher, sizeof(publisher));
    gdk_config_value(text, "StoreId", NULL, store, sizeof(store));
    gdk_config_value(text, "TitleId", NULL, title_id, sizeof(title_id));
    u8 *r = (u8 *)(uintptr_t)impl_CoTaskMemAlloc(80);
    if (!r) return 0x8007000Eu;
    memset(r, 0, 80);
    *(u64 *)(r + 8) = gdk_hstring_from_utf8(title);
    unsigned v[4] = {0, 0, 0, 0};
    sscanf(version, "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]);
    *(u16 *)(r + 0x10) = (u16)v[3]; *(u16 *)(r + 0x12) = (u16)v[2];
    *(u16 *)(r + 0x14) = (u16)v[1]; *(u16 *)(r + 0x16) = (u16)v[0];
    *(u32 *)(r + 0x18) = 0;                          /* XPackageKind::Game */
    *(u32 *)(r + 0x1c) = 0;                          /* installed, not age restricted */
    *(u64 *)(r + 0x20) = gdk_hstring_from_utf8(display);
    *(u64 *)(r + 0x28) = gdk_hstring_from_utf8(description);
    *(u64 *)(r + 0x30) = gdk_hstring_from_utf8(publisher);
    *(u64 *)(r + 0x38) = gdk_hstring_from_utf8(store);
    *(u32 *)(r + 0x48) = (u32)strtoul(title_id, NULL, 16);
    *records = r;
    *count = 1;
    fprintf(stderr, "[GDKSVC] PackageService enumerate(\"%s\", %u, %u) -> %s v%s \"%s\" store %s title %s%s\n", wanted, kind,
            scope, title, version, display, store, title_id, f ? "" : " (MicrosoftGame.config not read)");
    return 0;
}
GDK_PACKAGE_SERVICE_METHOD(3)
GDK_PACKAGE_SERVICE_METHOD(4)
GDK_PACKAGE_SERVICE_METHOD(5)
GDK_PACKAGE_SERVICE_METHOD(6)
GDK_PACKAGE_SERVICE_METHOD(7)
GDK_PACKAGE_SERVICE_METHOD(8)
GDK_PACKAGE_SERVICE_METHOD(9)
GDK_PACKAGE_SERVICE_METHOD(10)
GDK_PACKAGE_SERVICE_METHOD(11)
GDK_PACKAGE_SERVICE_METHOD(12)
GDK_PACKAGE_SERVICE_METHOD(13)
GDK_PACKAGE_SERVICE_METHOD(14)
GDK_PACKAGE_SERVICE_METHOD(15)
GDK_PACKAGE_SERVICE_METHOD(16)
GDK_PACKAGE_SERVICE_METHOD(17)
GDK_PACKAGE_SERVICE_METHOD(18)
GDK_PACKAGE_SERVICE_METHOD(19)
GDK_PACKAGE_SERVICE_METHOD(20)
GDK_PACKAGE_SERVICE_METHOD(21)
GDK_PACKAGE_SERVICE_METHOD(22)
GDK_PACKAGE_SERVICE_METHOD(23)
GDK_PACKAGE_SERVICE_METHOD(24)
GDK_PACKAGE_SERVICE_METHOD(25)
GDK_PACKAGE_SERVICE_METHOD(26)
GDK_PACKAGE_SERVICE_METHOD(27)
GDK_PACKAGE_SERVICE_METHOD(28)
GDK_PACKAGE_SERVICE_METHOD(29)
GDK_PACKAGE_SERVICE_METHOD(30)
GDK_PACKAGE_SERVICE_METHOD(31)
GDK_PACKAGE_SERVICE_METHOD(33)
GDK_PACKAGE_SERVICE_METHOD(34)
GDK_PACKAGE_SERVICE_METHOD(35)
GDK_PACKAGE_SERVICE_METHOD(36)
GDK_PACKAGE_SERVICE_METHOD(37)
static int beer_gdk_package_service(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 clsid_ps[16] = { 0xa8,0xab,0x7e,0xe9,0xcd,0x9b,0x30,0x49,0x99,0x2e,0x2a,0xdc,0x66,0x17,0x68,0x17 };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, clsid_ps, 16)) return 0;
    if (!g_package_service_vtbl[0]) {
        u64 *v = g_package_service_vtbl;
        v[0] = (u64)(uintptr_t)gdk_simple_qi; v[1] = (u64)(uintptr_t)gdk_simple_addref; v[2] = (u64)(uintptr_t)gdk_simple_release;
        v[3] = (u64)(uintptr_t)gdk_package_service_m3; v[4] = (u64)(uintptr_t)gdk_package_service_m4; v[5] = (u64)(uintptr_t)gdk_package_service_m5; v[6] = (u64)(uintptr_t)gdk_package_service_m6; v[7] = (u64)(uintptr_t)gdk_package_service_m7; v[8] = (u64)(uintptr_t)gdk_package_service_m8; v[9] = (u64)(uintptr_t)gdk_package_service_m9; v[10] = (u64)(uintptr_t)gdk_package_service_m10; v[11] = (u64)(uintptr_t)gdk_package_service_m11; v[12] = (u64)(uintptr_t)gdk_package_service_m12; v[13] = (u64)(uintptr_t)gdk_package_service_m13; v[14] = (u64)(uintptr_t)gdk_package_service_m14; v[15] = (u64)(uintptr_t)gdk_package_service_m15; v[16] = (u64)(uintptr_t)gdk_package_service_m16; v[17] = (u64)(uintptr_t)gdk_package_service_m17; v[18] = (u64)(uintptr_t)gdk_package_service_m18; v[19] = (u64)(uintptr_t)gdk_package_service_m19; v[20] = (u64)(uintptr_t)gdk_package_service_m20; v[21] = (u64)(uintptr_t)gdk_package_service_m21; v[22] = (u64)(uintptr_t)gdk_package_service_m22; v[23] = (u64)(uintptr_t)gdk_package_service_m23; v[24] = (u64)(uintptr_t)gdk_package_service_m24; v[25] = (u64)(uintptr_t)gdk_package_service_m25; v[26] = (u64)(uintptr_t)gdk_package_service_m26; v[27] = (u64)(uintptr_t)gdk_package_service_m27; v[28] = (u64)(uintptr_t)gdk_package_service_m28; v[29] = (u64)(uintptr_t)gdk_package_service_m29; v[30] = (u64)(uintptr_t)gdk_package_service_m30; v[31] = (u64)(uintptr_t)gdk_package_service_m31; v[32] = (u64)(uintptr_t)gdk_package_service_m32; v[33] = (u64)(uintptr_t)gdk_package_service_m33; v[34] = (u64)(uintptr_t)gdk_package_service_m34; v[35] = (u64)(uintptr_t)gdk_package_service_m35; v[36] = (u64)(uintptr_t)gdk_package_service_m36; v[37] = (u64)(uintptr_t)gdk_package_service_m37;
    }
    *hr = gdk_simple_qi(&g_package_service, iid, out);
    return 1;
}

/* ---- GameInviteService (CLSID 22372f89-f1f5-49b3-9fa5-42dffc914d1f, Gaming Services local server) ----
 *   IGameInviteServer_V1 {f6a5d79e-ae9d-4cac-bbcc-7f145e07ec2a}:
 *     3 HRESULT ([in] callback {44564d39-2e0e-46c5-acd4-c24260c440f6}, [out] IUnknown **registration)
 * Idle: the callback is held until the registration is released; no invite is ever delivered. */
typedef struct { const u64 *vtbl; _Atomic(u32) refs; void *callback; } GdkInviteToken;
static u64 __attribute__((ms_abi)) gdk_invite_token_qi(GdkInviteToken *self, const u8 *iid, void **out)
{
    static const u8 unknown[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid || memcmp(iid, unknown, 16)) return 0x80004002u;
    atomic_fetch_add(&self->refs, 1);
    *out = self;
    return 0;
}
static u64 __attribute__((ms_abi)) gdk_invite_token_addref(GdkInviteToken *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static u64 __attribute__((ms_abi)) gdk_invite_token_release(GdkInviteToken *self)
{
    const u32 left = atomic_fetch_sub(&self->refs, 1) - 1;
    if (!left) {
        if (self->callback) ((u64 (__attribute__((ms_abi)) *)(void *))(uintptr_t)(*(u64 **)self->callback)[2])(self->callback);
        fprintf(stderr, "[GDKSVC] InviteServer registration released\n");
        free(self);
    }
    return left;
}
static const u64 g_invite_token_vtbl[3] = {
    (u64)(uintptr_t)gdk_invite_token_qi, (u64)(uintptr_t)gdk_invite_token_addref, (u64)(uintptr_t)gdk_invite_token_release,
};
static const u8 g_iid_invite_server[16] = { 0x9e,0xd7,0xa5,0xf6, 0x9d,0xae, 0xac,0x4c, 0xbb,0xcc,0x7f,0x14,0x5e,0x07,0xec,0x2a };
static u64 g_invite_server_vtbl[4];
static GdkSimpleObj g_invite_server = { g_invite_server_vtbl, 1, g_iid_invite_server, "InviteServer", 0 };
static u64 __attribute__((ms_abi)) gdk_invite_register(GdkSimpleObj *self, void *callback, void **out)
{
    (void)self;
    if (!out) return 0x80004003u;
    *out = NULL;
    GdkInviteToken *t = calloc(1, sizeof(*t));
    if (!t) return 0x8007000Eu;
    t->vtbl = g_invite_token_vtbl;
    t->refs = 1;
    t->callback = callback;
    if (callback) ((u64 (__attribute__((ms_abi)) *)(void *))(uintptr_t)(*(u64 **)callback)[1])(callback);
    *out = t;
    fprintf(stderr, "[GDKSVC] InviteServer.Register(callback %p) -> registration\n", callback);
    return 0;
}
static int beer_gdk_invite_server(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    static const u8 clsid_invite[16] = { 0x89,0x2f,0x37,0x22, 0xf5,0xf1, 0xb3,0x49, 0x9f,0xa5,0x42,0xdf,0xfc,0x91,0x4d,0x1f };
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_SERVICE_PROBE") && !strcmp(getenv("BEER_GDK_SERVICE_PROBE"), "1");
    if (!on || !clsid || memcmp(clsid, clsid_invite, 16)) return 0;
    if (!g_invite_server_vtbl[0]) {
        g_invite_server_vtbl[0] = (u64)(uintptr_t)gdk_simple_qi;
        g_invite_server_vtbl[1] = (u64)(uintptr_t)gdk_simple_addref;
        g_invite_server_vtbl[2] = (u64)(uintptr_t)gdk_simple_release;
        g_invite_server_vtbl[3] = (u64)(uintptr_t)gdk_invite_register;
    }
    *hr = gdk_simple_qi(&g_invite_server, iid, out);
    return 1;
}

/* ---- Recorder for a service whose interface has no MIDL description (BEER_GDK_SERVICE_RECORD=<clsid>) ----
 * Diagnostic only: CoCreateInstance of that class returns an object answering QueryInterface for the requested IID;
 * every other slot logs its index and first four arguments and returns E_NOTIMPL. */
#define GDK_RECORD_SLOTS 48
static u64 g_record_vtbl[GDK_RECORD_SLOTS];
static u8 g_record_iid[16];
static GdkSimpleObj g_record_obj = { g_record_vtbl, 1, g_record_iid, "Recorder", 0 };
#define GDK_RECORD_SLOT(n) \
    static u64 __attribute__((ms_abi)) gdk_record_m##n(void *self, u64 a, u64 b, u64 c, u64 d) \
    { (void)self; fprintf(stderr, "[GDKSVC] Recorder slot %d (0x%llx, 0x%llx, 0x%llx, 0x%llx) -> E_NOTIMPL\n", n, \
      (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d); return 0x80004001u; }
GDK_RECORD_SLOT(3) GDK_RECORD_SLOT(4) GDK_RECORD_SLOT(5) GDK_RECORD_SLOT(6) GDK_RECORD_SLOT(7) GDK_RECORD_SLOT(8)
GDK_RECORD_SLOT(9) GDK_RECORD_SLOT(10) GDK_RECORD_SLOT(11) GDK_RECORD_SLOT(12) GDK_RECORD_SLOT(13) GDK_RECORD_SLOT(14)
GDK_RECORD_SLOT(15) GDK_RECORD_SLOT(16) GDK_RECORD_SLOT(17) GDK_RECORD_SLOT(18) GDK_RECORD_SLOT(19) GDK_RECORD_SLOT(20)
GDK_RECORD_SLOT(21) GDK_RECORD_SLOT(22) GDK_RECORD_SLOT(23) GDK_RECORD_SLOT(24) GDK_RECORD_SLOT(25) GDK_RECORD_SLOT(26)
GDK_RECORD_SLOT(27) GDK_RECORD_SLOT(28) GDK_RECORD_SLOT(29) GDK_RECORD_SLOT(30) GDK_RECORD_SLOT(31) GDK_RECORD_SLOT(32)
GDK_RECORD_SLOT(33) GDK_RECORD_SLOT(34) GDK_RECORD_SLOT(35) GDK_RECORD_SLOT(36) GDK_RECORD_SLOT(37) GDK_RECORD_SLOT(38)
GDK_RECORD_SLOT(39) GDK_RECORD_SLOT(40) GDK_RECORD_SLOT(41) GDK_RECORD_SLOT(42) GDK_RECORD_SLOT(43) GDK_RECORD_SLOT(44)
GDK_RECORD_SLOT(45) GDK_RECORD_SLOT(46) GDK_RECORD_SLOT(47)
static int beer_gdk_record_service(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    const char *want = getenv("BEER_GDK_SERVICE_RECORD");
    if (!g_record_vtbl[0]) {
        static u64 (__attribute__((ms_abi)) *const slots[])(void *, u64, u64, u64, u64) = {
            gdk_record_m3, gdk_record_m4, gdk_record_m5, gdk_record_m6, gdk_record_m7, gdk_record_m8, gdk_record_m9,
            gdk_record_m10, gdk_record_m11, gdk_record_m12, gdk_record_m13, gdk_record_m14, gdk_record_m15, gdk_record_m16,
            gdk_record_m17, gdk_record_m18, gdk_record_m19, gdk_record_m20, gdk_record_m21, gdk_record_m22, gdk_record_m23,
            gdk_record_m24, gdk_record_m25, gdk_record_m26, gdk_record_m27, gdk_record_m28, gdk_record_m29, gdk_record_m30,
            gdk_record_m31, gdk_record_m32, gdk_record_m33, gdk_record_m34, gdk_record_m35, gdk_record_m36, gdk_record_m37,
            gdk_record_m38, gdk_record_m39, gdk_record_m40, gdk_record_m41, gdk_record_m42, gdk_record_m43, gdk_record_m44,
            gdk_record_m45, gdk_record_m46, gdk_record_m47 };
        g_record_vtbl[0] = (u64)(uintptr_t)gdk_simple_qi;
        g_record_vtbl[1] = (u64)(uintptr_t)gdk_simple_addref;
        g_record_vtbl[2] = (u64)(uintptr_t)gdk_simple_release;
        for (int k = 3; k < GDK_RECORD_SLOTS; k++) g_record_vtbl[k] = (u64)(uintptr_t)slots[k - 3];
    }
    if (!want || !clsid || !iid) return 0;
    char text[40];
    gdk_guid_text(clsid, text, sizeof(text));
    if (strncasecmp(text, want, 36)) return 0;
    memcpy(g_record_iid, iid, 16);
    *hr = gdk_simple_qi(&g_record_obj, iid, out);
    return 1;
}
/* The same recorder for a WinRT class's activation factory (BEER_GDK_WINRT_RECORD=<class name>); IInspectable too. */
static u8 g_record_winrt_iid[16];
static GdkSimpleObj g_record_winrt = { g_record_vtbl, 1, g_record_winrt_iid, "WinRtRecorder", 1 };
static int beer_gdk_record_winrt(const char *name, const u8 *iid, void **out, u64 *hr)
{
    const char *want = getenv("BEER_GDK_WINRT_RECORD");
    if (!want || !name || !iid) return 0;
    const size_t len = strlen(name);   /* comma-separated list of class names */
    const char *at = want;
    while ((at = strstr(at, name)) && ((at != want && at[-1] != ',') || (at[len] && at[len] != ','))) at += len;
    if (!at) return 0;
    beer_gdk_record_service(NULL, NULL, NULL, NULL);   /* fills the shared slot table; matches no class */
    memcpy(g_record_winrt_iid, iid, 16);
    *hr = gdk_simple_qi(&g_record_winrt, iid, out);
    return 1;
}

#pragma GCC pop_options

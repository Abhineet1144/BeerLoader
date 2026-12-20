/* ---- XNetworking for games run with the GDK runtime's local services (manager: Xbox services; FH6) ----
 * With ForceUseLocalServices (BEER_GDK_LOCAL_SERVICES=1) xgameruntime.dll refuses its XNetworking provider
 * (37e56907-2f10-41e8-b72f-36edb185331a) with 0x8924010d: on Windows that part is served by Gaming Services.
 * Forza Horizon 6 cannot load its online save without it ("LOAD FAILED E:0-17"). Beer answers that one
 * QueryApiImpl itself with an object implementing the same interface (IID bf2346b2-39af-4658-b5ea-44713c7e83b3),
 * in the order of the public XNetworking API (verified against the runtime's own implementation):
 *    3 QueryPreferredLocalUdpMultiplayerPort(uint16*)          12 QuerySecurityInformationForUrlUtf16AsyncResultSize
 *    4 QueryPreferredLocalUdpMultiplayerPortAsync(async)       13 QuerySecurityInformationForUrlUtf16AsyncResult
 *    5 QueryPreferredLocalUdpMultiplayerPortAsyncResult        14 VerifyServerCertificate(winhttp request, info)
 *    6 RegisterPreferredLocalUdpMultiplayerPortChanged         15 GetConnectivityHint(hint*)
 *    7 UnregisterPreferredLocalUdpMultiplayerPortChanged       16 RegisterConnectivityHintChanged
 *    8 QuerySecurityInformationForUrlAsync(url, async)         17 UnregisterConnectivityHintChanged
 *    9 QuerySecurityInformationForUrlAsyncResultSize           18 QueryConfigurationSetting(setting, u64*)
 *   10 QuerySecurityInformationForUrlAsyncResult               19 SetConfigurationSetting(setting, u64)
 *   11 QuerySecurityInformationForUrlUtf16Async(url, async)    20 QueryStatistics(type, buffer*)
 * Asynchronous calls complete through the runtime's own XAsync provider (073b7dcb-...: 4 GetResultSize, 7 Begin,
 * 9 Schedule, 10 Complete, 11 GetResult; 18 XTaskQueueSubmitCallback (19 is the delayed variant, 22 XTaskQueueTerminate)). The answers describe this computer: connectivity from its network
 * interfaces, no certificate pinning (the title configures none), the default Xbox multiplayer port. */

#include <ifaddrs.h>
#include <net/if.h>

static const u8 g_xnet_provider[16] = { 0x07,0x69,0xe5,0x37, 0x10,0x2f, 0xe8,0x41, 0xb7,0x2f,0x36,0xed,0xb1,0x85,0x33,0x1a };
static const u8 g_xnet_iid[16]      = { 0xb2,0x46,0x23,0xbf, 0xaf,0x39, 0x58,0x46, 0xb5,0xea,0x44,0x71,0x3c,0x7e,0x83,0xb3 };
static const u8 g_xasync_provider[16] = { 0xcb,0x7d,0x3b,0x07, 0xcf,0x1f, 0x30,0x40, 0x94,0xbe,0xe3,0xc9,0xeb,0x62,0x34,0x28 };
#define XNET_PREFERRED_UDP_PORT 3074u      /* the Xbox multiplayer port Windows reports by default */
#define XNET_E_NOTREADY_LOCAL 0x8924010du

static int xnet_enabled(void)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_GDK_LOCAL_SERVICES") && !strcmp(getenv("BEER_GDK_LOCAL_SERVICES"), "1");
    return on;
}

/* The runtime's XAsync provider object, asked for the way the game asks for it. */
static u64 xnet_async_object(void)
{
    static _Atomic(u64) object;
    u64 o = atomic_load(&object);
    if (o || !g_gdk_query_real) return o;
    u64 got = 0;
    const u64 hr = call_guest_nested((GuestNtCall)(uintptr_t)g_gdk_query_real, (u64)(uintptr_t)g_xasync_provider,
                                     (u64)(uintptr_t)g_xasync_provider, (u64)(uintptr_t)&got, 0, 0, 0, 0, 0, 0, 0, 0);
    if ((u32)hr & 0x80000000u) { fprintf(stderr, "[XNET] XAsync provider unavailable (0x%x)\n", (u32)hr); return 0; }
    atomic_store(&object, got);
    return got;
}
static u64 xnet_async_call(u32 slot, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    const u64 o = xnet_async_object();
    if (!o) return 0x8000ffffu;
    const u64 fn = (*(const u64 **)(uintptr_t)o)[slot];
    return (u32)call_guest_nested((GuestNtCall)(uintptr_t)fn, o, a, b, c, d, e, 0, 0, 0, 0, 0);
}

/* First calls of each method are logged (names only; no URLs: they may carry tokens). */
static void xnet_log(const char *what, u64 hr)
{
    static _Atomic(u32) lines;
    if (atomic_fetch_add(&lines, 1) < 200) fprintf(stderr, "[XNET] %s -> 0x%llx\n", what, (unsigned long long)hr);
}

/* ---- answers ---- */
typedef struct {                       /* XNetworkingConnectivityHint */
    u32 level;                         /* Unknown 0, None 1, LocalAccess 2, InternetAccess 3, ConstrainedInternetAccess 4 */
    u32 cost;                          /* Unknown 0, Unrestricted 1, Fixed 2, Variable 3 */
    u32 iana_interface_type;
    u8 network_initialized, approaching_data_limit, over_data_limit, roaming;
} XNetConnectivityHint;

static void xnet_connectivity(XNetConnectivityHint *hint)
{
    memset(hint, 0, sizeof(*hint));
    hint->network_initialized = 1;
    hint->level = 1;                   /* None, unless an interface other than loopback is up with an address */
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) == 0) {
        for (struct ifaddrs *it = list; it; it = it->ifa_next) {
            if (!it->ifa_addr || !(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
            if (it->ifa_addr->sa_family != AF_INET && it->ifa_addr->sa_family != AF_INET6) continue;
            hint->level = 3;
            hint->cost = 1;
            hint->iana_interface_type = !strncmp(it->ifa_name, "wl", 2) ? 71u /* IEEE 802.11 */ : 6u /* Ethernet */;
            break;
        }
        freeifaddrs(list);
    }
}

/* XNetworkingSecurityInformation { u32 enabledHttpSecurityProtocolFlags; size_t thumbprintCount; thumbprints* } */
typedef struct { u32 protocols; u32 pad; u64 thumbprint_count; u64 thumbprints; } XNetSecurityInfo;
#define XNET_TLS12_TLS13 (0x00000800u | 0x00002000u)   /* WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | TLS1_3 */

/* ---- XAsync operations ----
 * One provider routine for both kinds: Begin schedules the work, DoWork completes with the result size, GetResult
 * copies the result (fixed-size, computed at the call), Cleanup frees the context. */
typedef struct { u64 size; u8 result[32]; } XNetAsync;
static u8 g_xnet_identity_port, g_xnet_identity_security;     /* XAsync identities (addresses only) */
static u64 g_xnet_provider_thunk;

enum { XASYNC_BEGIN, XASYNC_DOWORK, XASYNC_GETRESULT, XASYNC_CANCEL, XASYNC_CLEANUP };
typedef struct { u64 async; u64 buffer_size; u64 buffer; u64 context; } XAsyncProviderData;

static u64 __attribute__((ms_abi)) xnet_async_provider(u32 op, const XAsyncProviderData *data)
{
    XNetAsync *work = (XNetAsync *)(uintptr_t)data->context;
    static const char *const names[] = { "async Begin", "async DoWork", "async GetResult", "async Cancel", "async Cleanup" };
    xnet_log(op < 5 ? names[op] : "async ?", data->buffer_size);
    switch (op) {
    case XASYNC_BEGIN: return xnet_async_call(9, data->async, 0, 0, 0, 0);                /* XAsyncSchedule */
    case XASYNC_DOWORK: xnet_async_call(10, data->async, 0, work->size, 0, 0); return 0x8000000au; /* Complete; E_PENDING */
    case XASYNC_GETRESULT:
        if (data->buffer_size < work->size) return 0x80070057u;
        memcpy((void *)(uintptr_t)data->buffer, work->result, work->size);
        return 0;
    case XASYNC_CLEANUP: free(work); return 0;
    default: return 0;
    }
}

static u64 xnet_begin(u64 async, u8 *identity, const char *name, const void *result, u64 size)
{
    if (!async) return 0x80070057u;
    XNetAsync *work = calloc(1, sizeof(*work));
    if (!work) return 0x8007000eu;
    work->size = size;
    memcpy(work->result, result, size);
    const u64 hr = xnet_async_call(7, async, (u64)(uintptr_t)work, (u64)(uintptr_t)identity, (u64)(uintptr_t)name,
                                   g_xnet_provider_thunk);                                  /* XAsyncBegin */
    if ((u32)hr & 0x80000000u) { free(work); fprintf(stderr, "[XNET] XAsyncBegin -> 0x%x\n", (u32)hr); }
    return hr;
}

/* ---- the interface ---- */
typedef struct { const u64 *vtbl; } XNetObject;
static u64 g_xnet_vtbl[21];
static XNetObject g_xnet_object = { g_xnet_vtbl };

static int xnet_trace_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_XNET_TRACE") && !strcmp(getenv("BEER_XNET_TRACE"), "1");
    return on;
}

static u64 __attribute__((ms_abi)) xnet_qi(XNetObject *self, const u8 *iid, u64 *out)
{
    static const u8 unknown[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
    if (!out) return 0x80004003u;
    if (!memcmp(iid, g_xnet_iid, 16) || !memcmp(iid, unknown, 16) || !memcmp(iid, g_xnet_provider, 16)) {
        *out = (u64)(uintptr_t)self;
        if (xnet_trace_on()) xnet_log("QueryInterface (known)", 0);
        return 0;
    }
    *out = 0;
    char text[40];
    gdk_guid_text(iid, text, sizeof(text));
    fprintf(stderr, "[XNET] QueryInterface(%s) -> E_NOINTERFACE\n", text);
    return 0x80004002u;
}
static u64 __attribute__((ms_abi)) xnet_addref(XNetObject *self)
{
    (void)self;
    if (xnet_trace_on()) xnet_log("AddRef", 0);
    return 2;
}
static u64 __attribute__((ms_abi)) xnet_release(XNetObject *self)
{
    (void)self;
    if (xnet_trace_on()) xnet_log("Release", 0);
    return 1;
}

static u64 __attribute__((ms_abi)) xnet_port(XNetObject *self, u16 *port)
{
    (void)self;
    if (!port) return 0x80070057u;
    *port = XNET_PREFERRED_UDP_PORT;
    xnet_log("QueryPreferredLocalUdpMultiplayerPort", 0);
    return 0;
}
static u64 __attribute__((ms_abi)) xnet_port_async(XNetObject *self, u64 async)
{
    (void)self;
    const u16 port = XNET_PREFERRED_UDP_PORT;
    xnet_log("QueryPreferredLocalUdpMultiplayerPortAsync", 0);
    return xnet_begin(async, &g_xnet_identity_port, "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync", &port, sizeof(port));
}
static u64 __attribute__((ms_abi)) xnet_port_result(XNetObject *self, u64 async, u16 *port)
{
    (void)self;
    if (!port) return 0x80070057u;
    const u64 hr = xnet_async_call(11, async, (u64)(uintptr_t)&g_xnet_identity_port, sizeof(*port), (u64)(uintptr_t)port, 0);
    xnet_log("QueryPreferredLocalUdpMultiplayerPortAsyncResult", hr);
    return hr;
}
static _Atomic(u64) g_xnet_tokens = 1;
static u64 g_xnet_fire_thunk;

/* A registration gets the current state once, through the game's task queue (completion port), the way the
 * change notifications arrive: the game waits for it before going online. The state does not change afterwards. */
typedef struct { u64 callback, context; int connectivity; } XNetFire;
static void __attribute__((ms_abi)) xnet_fire(XNetFire *fire, u8 canceled)
{
    if (!canceled) {
        if (fire->connectivity) {
            XNetConnectivityHint hint;
            xnet_connectivity(&hint);
            call_guest_nested((GuestNtCall)(uintptr_t)fire->callback, fire->context, (u64)(uintptr_t)&hint, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        } else {
            call_guest_nested((GuestNtCall)(uintptr_t)fire->callback, fire->context, XNET_PREFERRED_UDP_PORT, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        }
        xnet_log(fire->connectivity ? "connectivity hint delivered" : "preferred port delivered", 0);
    }
    free(fire);
}
static u64 xnet_register(int connectivity, u64 queue, u64 context, u64 callback, u64 *token)
{
    if (xnet_trace_on())
        fprintf(stderr, "[XNET] Register%sChanged(queue 0x%llx, callback 0x%llx) entered; async object 0x%llx\n",
                connectivity ? "ConnectivityHint" : "PreferredLocalUdpMultiplayerPort", (unsigned long long)queue,
                (unsigned long long)callback, (unsigned long long)xnet_async_object());
    if (!callback || !token) return 0x80070057u;
    *token = atomic_fetch_add(&g_xnet_tokens, 1);
    XNetFire *fire = calloc(1, sizeof(*fire));
    u64 hr = 0x8007000eu;
    if (fire) {
        fire->callback = callback; fire->context = context; fire->connectivity = connectivity;
        hr = xnet_async_call(18, queue, 1 /* XTaskQueuePort::Completion */, (u64)(uintptr_t)fire, g_xnet_fire_thunk, 0);
        if ((u32)hr & 0x80000000u) free(fire);
    }
    xnet_log(connectivity ? "RegisterConnectivityHintChanged (current hint queued)"
                          : "RegisterPreferredLocalUdpMultiplayerPortChanged (current port queued)", hr);
    return 0;
}
static u64 __attribute__((ms_abi)) xnet_register_port(XNetObject *self, u64 queue, u64 context, u64 callback, u64 *token)
{
    (void)self;
    return xnet_register(0, queue, context, callback, token);
}
static u64 __attribute__((ms_abi)) xnet_register_connectivity(XNetObject *self, u64 queue, u64 context, u64 callback, u64 *token)
{
    (void)self;
    return xnet_register(1, queue, context, callback, token);
}
static u64 __attribute__((ms_abi)) xnet_unregister(XNetObject *self, u64 token, u64 wait)
{
    (void)self; (void)token; (void)wait;
    xnet_log("Unregister(...)Changed", 1);
    return 1;                                                   /* bool: unregistered */
}
static u64 xnet_security_begin(u64 async, const char *name)
{
    XNetSecurityInfo info = { XNET_TLS12_TLS13, 0, 0, 0 };
    const u64 hr = xnet_begin(async, &g_xnet_identity_security, name, &info, sizeof(info));
    xnet_log(name, hr);
    return hr;
}
static u64 __attribute__((ms_abi)) xnet_security_async(XNetObject *self, const char *url, u64 async)
{
    (void)self;
    if (!url) return 0x80070057u;
    return xnet_security_begin(async, "XNetworkingQuerySecurityInformationForUrlAsync");
}
static u64 __attribute__((ms_abi)) xnet_security_async_utf16(XNetObject *self, const u16 *url, u64 async)
{
    (void)self;
    if (!url) return 0x80070057u;
    return xnet_security_begin(async, "XNetworkingQuerySecurityInformationForUrlUtf16Async");
}
static u64 __attribute__((ms_abi)) xnet_security_size(XNetObject *self, u64 async, u64 *size)
{
    (void)self;
    if (!size) return 0x80070057u;
    const u64 hr = xnet_async_call(4, async, (u64)(uintptr_t)size, 0, 0, 0);            /* XAsyncGetResultSize */
    xnet_log("QuerySecurityInformation...ResultSize", hr);
    return hr;
}
static u64 __attribute__((ms_abi)) xnet_security_result(XNetObject *self, u64 async, u64 size, u64 buffer, u64 *used,
                                                        u64 *info)
{
    (void)self;
    if (!buffer || !info) return 0x80070057u;
    const u64 hr = xnet_async_call(11, async, (u64)(uintptr_t)&g_xnet_identity_security, size, buffer, (u64)(uintptr_t)used);
    *info = ((u32)hr & 0x80000000u) ? 0 : buffer;
    xnet_log("QuerySecurityInformation...Result", hr);
    return hr;
}
static u64 __attribute__((ms_abi)) xnet_verify_certificate(XNetObject *self, u64 request, const XNetSecurityInfo *info)
{
    /* Without pinned thumbprints there is nothing beyond the TLS validation the transport already did. */
    (void)self; (void)request;
    if (!info) return 0x80070057u;
    xnet_log("VerifyServerCertificate", 0);
    return 0;
}
static u64 __attribute__((ms_abi)) xnet_connectivity_hint(XNetObject *self, XNetConnectivityHint *hint)
{
    (void)self;
    if (!hint) return 0x80070057u;
    xnet_connectivity(hint);
    static _Atomic(u32) logged;
    if (atomic_fetch_add(&logged, 1) < 3)
        fprintf(stderr, "[XNET] connectivity hint: level %u cost %u interface %u initialized %u\n", hint->level, hint->cost,
                hint->iana_interface_type, hint->network_initialized);
    return 0;
}
static _Atomic(u64) g_xnet_settings[8];
static u64 __attribute__((ms_abi)) xnet_query_setting(XNetObject *self, u32 setting, u64 *value)
{
    (void)self;
    if (!value || setting >= 8) return 0x80070057u;
    *value = atomic_load(&g_xnet_settings[setting]);
    xnet_log("QueryConfigurationSetting", setting);
    return 0;
}
static u64 __attribute__((ms_abi)) xnet_set_setting(XNetObject *self, u32 setting, u64 value)
{
    (void)self;
    if (setting >= 8) return 0x80070057u;
    atomic_store(&g_xnet_settings[setting], value);
    xnet_log("SetConfigurationSetting", setting);
    return 0;
}
static u64 __attribute__((ms_abi)) xnet_statistics(XNetObject *self, u32 type, void *buffer)
{
    (void)self; (void)type;
    if (!buffer) return 0x80070057u;
    memset(buffer, 0, 16);             /* XNetworkingTcpQueuedReceivedBufferUsageStatistics: nothing queued */
    xnet_log("QueryStatistics", type);
    return 0;
}

static int g_xnet_ready;
static void xnet_init(void)
{
    static const struct { const char *name; ImplFn fn; } slots[21] = {
        { "QueryInterface", (ImplFn)xnet_qi }, { "AddRef", (ImplFn)xnet_addref }, { "Release", (ImplFn)xnet_release },
        { "QueryPreferredLocalUdpMultiplayerPort", (ImplFn)xnet_port },
        { "QueryPreferredLocalUdpMultiplayerPortAsync", (ImplFn)xnet_port_async },
        { "QueryPreferredLocalUdpMultiplayerPortAsyncResult", (ImplFn)xnet_port_result },
        { "RegisterPreferredLocalUdpMultiplayerPortChanged", (ImplFn)xnet_register_port },
        { "UnregisterPreferredLocalUdpMultiplayerPortChanged", (ImplFn)xnet_unregister },
        { "QuerySecurityInformationForUrlAsync", (ImplFn)xnet_security_async },
        { "QuerySecurityInformationForUrlAsyncResultSize", (ImplFn)xnet_security_size },
        { "QuerySecurityInformationForUrlAsyncResult", (ImplFn)xnet_security_result },
        { "QuerySecurityInformationForUrlUtf16Async", (ImplFn)xnet_security_async_utf16 },
        { "QuerySecurityInformationForUrlUtf16AsyncResultSize", (ImplFn)xnet_security_size },
        { "QuerySecurityInformationForUrlUtf16AsyncResult", (ImplFn)xnet_security_result },
        { "VerifyServerCertificate", (ImplFn)xnet_verify_certificate },
        { "GetConnectivityHint", (ImplFn)xnet_connectivity_hint },
        { "RegisterConnectivityHintChanged", (ImplFn)xnet_register_connectivity },
        { "UnregisterConnectivityHintChanged", (ImplFn)xnet_unregister },
        { "QueryConfigurationSetting", (ImplFn)xnet_query_setting },
        { "SetConfigurationSetting", (ImplFn)xnet_set_setting },
        { "QueryStatistics", (ImplFn)xnet_statistics },
    };
    char label[96];
    for (int i = 0; i < 21; ++i) {
        snprintf(label, sizeof(label), "XNetworking(Beer)::%s", slots[i].name);
        if (!(g_xnet_vtbl[i] = gdk_trace_thunk(label, (u64)(uintptr_t)slots[i].fn))) return;
    }
    g_xnet_provider_thunk = gdk_trace_thunk("XNetworking(Beer)::XAsyncProvider", (u64)(uintptr_t)xnet_async_provider);
    g_xnet_fire_thunk = gdk_trace_thunk("XNetworking(Beer)::ChangedNotification", (u64)(uintptr_t)xnet_fire);
    g_xnet_ready = g_xnet_provider_thunk && g_xnet_fire_thunk;
}

/* Called from the QueryApiImpl wrapper after the runtime answered. Replaces only the local-services refusal of the
 * XNetworking provider; 1 when it did (hr and *api updated). */
/* BEER_XNET_TRACE=1: names the module+offset of the caller and of the return addresses found on its stack. */
static void xnet_trace_caller(u64 caller, u64 rsp)
{
    const char *name; u64 rva;
    if ((name = beer_guest_module_of(caller, &rva))) fprintf(stderr, "[XNET]   caller %s+0x%llx\n", name, (unsigned long long)rva);
    u64 stack[96];
    struct iovec local = { stack, sizeof(stack) }, remote = { (void *)(uintptr_t)rsp, sizeof(stack) };
    if (!rsp || process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof(stack)) return;
    for (int i = 0, shown = 0; i < 96 && shown < 16; ++i)
        if ((name = beer_guest_module_of(stack[i], &rva))) {
            fprintf(stderr, "[XNET]   stack+0x%x %s+0x%llx\n", i * 8, name, (unsigned long long)rva);
            ++shown;
        }
}

static int beer_xnet_provide(const u8 *provider, const u8 *iid, u64 *api, u64 *hr, u64 caller, u64 caller_rsp)
{
    if ((u32)*hr != XNET_E_NOTREADY_LOCAL || !xnet_enabled() || !provider || !api || memcmp(provider, g_xnet_provider, 16))
        return 0;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, xnet_init);
    if (!g_xnet_ready) return 0;
    const u64 result = xnet_qi(&g_xnet_object, iid, api);
    fprintf(stderr, "[XNET] the runtime has no XNetworking in local-services mode; Beer provides it -> 0x%llx (asked from 0x%llx)\n",
            (unsigned long long)result, (unsigned long long)caller);
    if (xnet_trace_on()) xnet_trace_caller(caller, caller_rsp);
    *hr = result;
    return 1;
}

/* ---- BEER_HC_TRACE=1: the trace of Microsoft's libHttpClient and of the PlayFab SDKs built on it ----
 * The PlayFab DLLs (core, game saves, multiplayer) write their diagnostics through libHttpClient's HCTrace, which is
 * off unless the title enables it. With the switch, Beer sets the trace level to verbose and registers a client
 * callback that copies the messages to the log, once libHttpClient.dll has been initialised. Diagnostic only. */
static void __attribute__((ms_abi)) beer_hc_trace_message(const char *area, u32 level, u64 thread, u64 timestamp,
                                                         const char *message)
{
    (void)timestamp;
    char area_text[64], text[1024];
    xbox_read_string((u64)(uintptr_t)area, area_text, sizeof(area_text));
    xbox_read_string((u64)(uintptr_t)message, text, sizeof(text));
    fprintf(stderr, "[HC] %u %s [%llx] %s\n", level, area_text, (unsigned long long)thread, text);
}
static void beer_hc_trace_attach(GuestDll *dll)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_HC_TRACE") && !strcmp(getenv("BEER_HC_TRACE"), "1");
    if (!on || strcmp(dll->name, "libhttpclient.dll")) return;
    const u64 set_level = guest_dll_export(dll, "HCSettingsSetTraceLevel");
    const u64 set_callback = guest_dll_export(dll, "HCTraceSetClientCallback");
    if (!set_level || !set_callback) return;
    const u64 callback = gdk_trace_thunk("libHttpClient trace (Beer)", (u64)(uintptr_t)beer_hc_trace_message);
    typedef u64 __attribute__((ms_abi)) (*Fn1)(u64);
    const u64 hr = ((Fn1)(uintptr_t)set_level)(5 /* HCTraceLevel::Verbose */);
    ((Fn1)(uintptr_t)set_callback)(callback);
    fprintf(stderr, "[HC] libHttpClient trace to the log (verbose) -> 0x%llx\n", (unsigned long long)hr);
}

/* ---- PlayFab game saves without Gaming Services (BEER_GDK_LOCAL_SERVICES=1) ----
 * PlayFab's GameSave SDK has two providers: one that leaves syncing to Gaming Services (GRTS, out of process) and an
 * in-process one that syncs with PlayFab itself into a local folder. Under Beer there is no Gaming Services process,
 * so PlayFab picks the in-process provider (as it does on Windows without GRTS), and that provider needs the folder:
 * titles written for GRTS (FH6) pass none, and PFGameSaveFilesInitialize fails (FH6: LOAD FAILED E:0-17). When the
 * title gives no folder, Beer gives one in the prefix: C:\Users\Player\AppData\Local\PlayFabGameSaves\<exe name>.
 * PFGameSaveFilesInitArgs: +0x10 const char *saveFolder (UTF-8). The saves themselves are PlayFab's. */
static u64 g_pfgs_initialize_real;
static u64 __attribute__((ms_abi)) beer_pfgs_initialize(const u8 *args)
{
    static u8 copy[0x40];
    static char folder[260];
    u64 save_folder = 0;
    if (args && process_vm_readv(getpid(), &(struct iovec){ &save_folder, 8 }, 1,
                                 &(struct iovec){ (void *)(args + 0x10), 8 }, 1, 0) == 8) {
        char given[8] = "";
        xbox_read_string(save_folder, given, sizeof(given));
        if (!save_folder || !given[0]) {
            const char *exe = g_exe_path ? g_exe_path : "game";
            const char *base = strrchr(exe, '\\') ? strrchr(exe, '\\') + 1 : strrchr(exe, '/') ? strrchr(exe, '/') + 1 : exe;
            char stem[96];
            snprintf(stem, sizeof(stem), "%s", base);
            char *dot = strrchr(stem, '.');
            if (dot) *dot = 0;
            snprintf(folder, sizeof(folder), "%s\\PlayFabGameSaves\\%s", g_local_appdata, stem);
            char host[PATH_MAX];
            snprintf(host, sizeof(host), "%s/Users/Player/AppData/Local/PlayFabGameSaves/%s", g_drive_c_path, stem);
            mkdir_tree(host);
            memcpy(copy, args, sizeof(copy));          /* the args struct is smaller; the tail is unread stack */
            const u64 ours = (u64)(uintptr_t)folder;
            memcpy(copy + 0x10, &ours, 8);
            args = copy;
            fprintf(stderr, "[PFGS] the title gives PlayFab no save folder; using %s\n", folder);
        }
    }
    const u64 hr = call_guest_nested((GuestNtCall)(uintptr_t)g_pfgs_initialize_real, (u64)(uintptr_t)args,
                                     0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    fprintf(stderr, "[PFGS] PFGameSaveFilesInitialize -> 0x%llx\n", (unsigned long long)hr);
    return hr;
}

/* An import a module takes from a guest DLL ("dll!function"): the Beer function to put in front of it, or NULL. */
static ImplFn beer_guest_import_wrap(const char *import, u64 address)
{
    if (!xnet_enabled() || !address) return NULL;
    const char *bang = strchr(import, '!');
    if (!bang || strcmp(bang + 1, "PFGameSaveFilesInitialize") || strncasecmp(import, "PlayFabGameSave.dll!", 20))
        return NULL;
    g_pfgs_initialize_real = address;
    return (ImplFn)beer_pfgs_initialize;
}

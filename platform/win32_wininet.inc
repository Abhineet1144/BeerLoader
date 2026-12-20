/* WinINet (HTTP only) on top of Beer's WinHTTP. Included from loader.c after win32_winhttp.h.
 *
 * WinINet and WinHTTP share the handle model (session -> connect -> request), the HTTP_QUERY_* levels and modifiers,
 * the HTTP_ADDREQ_FLAG_* modifiers, the INTERNET_FLAG_SECURE / WINHTTP_FLAG_SECURE bit and the 12xxx error codes, so
 * each WinINet handle is the WinHTTP handle underneath. Requests are synchronous: INTERNET_FLAG_ASYNC sessions are
 * logged and served synchronously. The transport is WinHTTP's: offline unless BEER_WINHTTP_NETWORK=1, in which case
 * a send fails with ERROR_INTERNET_NAME_NOT_RESOLVED exactly like a computer without a network.
 *
 * InternetOpenUrl creates a hidden connect handle; closing the request it returned also closes that handle. */

#define WININET_ERROR_INVALID_OPTION     12009u
#define WININET_ERROR_UNRECOGNIZED_SCHEME 12006u
#define WININET_SERVICE_HTTP             3u
#define WININET_FLAG_SECURE              0x00800000u
#define WININET_FLAG_ASYNC               0x10000000u

static u16 *wininet_widen(const char *text, int64_t length)
{
    if (!text) return NULL;
    size_t n = length < 0 ? strlen(text) : (size_t)length;
    u16 *out = malloc((n + 1) * sizeof(u16));
    if (!out) return NULL;
    /* Code page: ASCII/Latin-1 is what URLs, verbs and header names carry. */
    for (size_t i = 0; i < n; ++i) out[i] = (u8)text[i];
    out[n] = 0;
    return out;
}

static void wininet_trace_a(const char *what, const char *text)
{
    fprintf(stderr, "[WININET] %s(\"%s\")  from 0x%llx\n", what, text ? text : "", (unsigned long long)winhttp_caller());
}

/* ---- hidden connect handles owned by InternetOpenUrl requests ---- */
static pthread_mutex_t g_wininet_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { void *request, *connect; } g_wininet_owned[64];

static void wininet_own(void *request, void *connect)
{
    pthread_mutex_lock(&g_wininet_lock);
    for (size_t i = 0; i < sizeof(g_wininet_owned) / sizeof(*g_wininet_owned); ++i)
        if (!g_wininet_owned[i].request) { g_wininet_owned[i].request = request; g_wininet_owned[i].connect = connect; break; }
    pthread_mutex_unlock(&g_wininet_lock);
}

static void *wininet_disown(void *request)
{
    void *connect = NULL;
    pthread_mutex_lock(&g_wininet_lock);
    for (size_t i = 0; i < sizeof(g_wininet_owned) / sizeof(*g_wininet_owned); ++i)
        if (request && g_wininet_owned[i].request == request) {
            connect = g_wininet_owned[i].connect;
            g_wininet_owned[i].request = g_wininet_owned[i].connect = NULL;
            break;
        }
    pthread_mutex_unlock(&g_wininet_lock);
    return connect;
}

/* ---- sessions and connections ---- */
static u64 __attribute__((ms_abi))
impl_InternetOpenW(const u16 *agent, u32 access, const u16 *proxy, const u16 *bypass, u32 flags)
{
    if (flags & WININET_FLAG_ASYNC) fprintf(stderr, "[WININET] InternetOpen: INTERNET_FLAG_ASYNC served synchronously\n");
    /* INTERNET_OPEN_TYPE_PRECONFIG (0) / DIRECT (1) / PROXY (3): WinHTTP's DEFAULT_PROXY / NO_PROXY / NAMED_PROXY. */
    return (u64)beer_WinHttpOpen(agent, access, proxy, bypass, 0);
}

static u64 __attribute__((ms_abi))
impl_InternetOpenA(const char *agent, u32 access, const char *proxy, const char *bypass, u32 flags)
{
    wininet_trace_a("InternetOpenA", agent);
    u16 *a = wininet_widen(agent, -1), *p = wininet_widen(proxy, -1), *b = wininet_widen(bypass, -1);
    u64 r = impl_InternetOpenW(a, access, p, b, flags);
    free(a); free(p); free(b);
    return r;
}

static u64 __attribute__((ms_abi))
impl_InternetConnectW(void *session, const u16 *server, u32 port, const u16 *user, const u16 *password,
                      u32 service, u32 flags, u64 context)
{
    (void)user; (void)password; (void)flags; (void)context;
    if (service != WININET_SERVICE_HTTP) {
        fprintf(stderr, "[WININET] InternetConnect: service %u not supported (HTTP only)\n", service);
        g_last_error = 87;
        return 0;
    }
    return (u64)beer_WinHttpConnect(session, server, port, 0);   /* INTERNET_DEFAULT_PORT (0): scheme default */
}

static u64 __attribute__((ms_abi))
impl_InternetConnectA(void *session, const char *server, u32 port, const char *user, const char *password,
                      u32 service, u32 flags, u64 context)
{
    wininet_trace_a("InternetConnectA", server);
    u16 *s = wininet_widen(server, -1);
    u64 r = impl_InternetConnectW(session, s, port, NULL, NULL, service, flags, context);
    (void)user; (void)password;
    free(s);
    return r;
}

/* ---- requests ---- */
static u64 __attribute__((ms_abi))
impl_HttpOpenRequestW(void *connect, const u16 *verb, const u16 *object, const u16 *version, const u16 *referrer,
                      const u16 **accept_types, u32 flags, u64 context)
{
    (void)context;
    return (u64)beer_WinHttpOpenRequest(connect, verb, object, version, referrer, accept_types,
                                        flags & WININET_FLAG_SECURE);
}

static u64 __attribute__((ms_abi))
impl_HttpOpenRequestA(void *connect, const char *verb, const char *object, const char *version, const char *referrer,
                      const char **accept_types, u32 flags, u64 context)
{
    u16 *v = wininet_widen(verb, -1), *o = wininet_widen(object, -1), *ver = wininet_widen(version, -1),
        *ref = wininet_widen(referrer, -1);
    u16 *types[17] = {0};
    for (size_t i = 0; accept_types && accept_types[i] && i + 1 < sizeof(types) / sizeof(*types); ++i)
        types[i] = wininet_widen(accept_types[i], -1);
    u64 r = impl_HttpOpenRequestW(connect, v, o, ver, ref, accept_types ? (const u16 **)types : NULL, flags, context);
    for (size_t i = 0; types[i]; ++i) free(types[i]);
    free(v); free(o); free(ver); free(ref);
    return r;
}

static u64 __attribute__((ms_abi))
impl_HttpAddRequestHeadersW(void *request, const u16 *headers, u32 length, u32 modifiers)
{
    return (u64)beer_WinHttpAddRequestHeaders(request, headers, length, modifiers);
}

static u64 __attribute__((ms_abi))
impl_HttpAddRequestHeadersA(void *request, const char *headers, u32 length, u32 modifiers)
{
    u16 *h = wininet_widen(headers, length == 0xffffffffu ? -1 : (int64_t)length);
    u64 r = impl_HttpAddRequestHeadersW(request, h, 0xffffffffu, modifiers);
    free(h);
    return r;
}

/* HttpSendRequest = WinHttpSendRequest + WinHttpReceiveResponse: WinINet returns with the response headers read. */
static u64 __attribute__((ms_abi))
impl_HttpSendRequestW(void *request, const u16 *headers, u32 headers_length, void *optional, u32 optional_length)
{
    if (!beer_WinHttpSendRequest(request, headers, headers && headers_length ? headers_length : 0,
                                 optional, optional_length, optional_length, 0))
        return 0;
    return (u64)beer_WinHttpReceiveResponse(request, NULL);
}

static u64 __attribute__((ms_abi))
impl_HttpSendRequestA(void *request, const char *headers, u32 headers_length, void *optional, u32 optional_length)
{
    u16 *h = headers && headers_length ? wininet_widen(headers, headers_length == 0xffffffffu ? -1 : (int64_t)headers_length)
                                       : NULL;
    u64 r = impl_HttpSendRequestW(request, h, h ? 0xffffffffu : 0, optional, optional_length);
    free(h);
    return r;
}

static u64 __attribute__((ms_abi))
impl_InternetOpenUrlW(void *session, const u16 *url, const u16 *headers, u32 headers_length, u32 flags, u64 context)
{
    BeerUrlComponents uc;
    memset(&uc, 0, sizeof(uc));
    uc.struct_size = sizeof(uc);
    uc.host_name_length = uc.url_path_length = uc.extra_info_length = 1;
    if (beer_winhttp_crack_url(url, 0, 0, &uc)) { g_last_error = WININET_ERROR_UNRECOGNIZED_SCHEME; return 0; }
    if (uc.n_scheme != BEER_INTERNET_SCHEME_HTTP && uc.n_scheme != BEER_INTERNET_SCHEME_HTTPS) {
        g_last_error = WININET_ERROR_UNRECOGNIZED_SCHEME;
        return 0;
    }
    u16 host[256], object[2048];
    size_t hn = uc.host_name_length < 255 ? uc.host_name_length : 255;
    memcpy(host, (const u16 *)uc.host_name, hn * sizeof(u16));
    host[hn] = 0;
    size_t on = 0;
    for (u32 i = 0; i < uc.url_path_length && on + 1 < 2048; ++i) object[on++] = ((const u16 *)uc.url_path)[i];
    for (u32 i = 0; i < uc.extra_info_length && on + 1 < 2048; ++i) object[on++] = ((const u16 *)uc.extra_info)[i];
    object[on] = 0;
    void *connect = beer_WinHttpConnect(session, host, uc.port, 0);
    if (!connect) return 0;
    static const u16 get[] = {'G', 'E', 'T', 0};
    void *request = beer_WinHttpOpenRequest(connect, get, object, NULL, NULL, NULL,
                                            uc.n_scheme == BEER_INTERNET_SCHEME_HTTPS ? WININET_FLAG_SECURE : 0);
    (void)flags; (void)context;
    if (!request || !impl_HttpSendRequestW(request, headers, headers_length, NULL, 0)) {
        u32 error = g_last_error;
        if (request) beer_WinHttpCloseHandle(request);
        beer_WinHttpCloseHandle(connect);
        g_last_error = error;
        return 0;
    }
    wininet_own(request, connect);
    return (u64)request;
}

static u64 __attribute__((ms_abi))
impl_InternetOpenUrlA(void *session, const char *url, const char *headers, u32 headers_length, u32 flags, u64 context)
{
    wininet_trace_a("InternetOpenUrlA", url);
    u16 *u = wininet_widen(url, -1);
    u16 *h = headers && headers_length ? wininet_widen(headers, headers_length == 0xffffffffu ? -1 : (int64_t)headers_length)
                                       : NULL;
    u64 r = impl_InternetOpenUrlW(session, u, h, h ? 0xffffffffu : 0, flags, context);
    free(u); free(h);
    return r;
}

/* ---- responses ---- */
static u64 __attribute__((ms_abi)) impl_InternetReadFile(void *request, void *buffer, u32 length, u32 *read)
{
    return (u64)beer_WinHttpReadData(request, buffer, length, read);
}

static u64 __attribute__((ms_abi))
impl_InternetQueryDataAvailable(void *request, u32 *available, u32 flags, u64 context)
{
    (void)flags; (void)context;
    return (u64)beer_WinHttpQueryDataAvailable(request, available);
}

#define WININET_QUERY_CUSTOM      65535u
#define WININET_QUERY_FLAG_NUMBER 0x20000000u
#define WININET_QUERY_FLAG_SYSTEMTIME 0x40000000u

static u64 __attribute__((ms_abi))
impl_HttpQueryInfoW(void *request, u32 level, void *buffer, u32 *length, u32 *index)
{
    /* HTTP_QUERY_CUSTOM: the buffer holds the header name on input. */
    u16 name[256];
    const u16 *query_name = NULL;
    if ((level & 0xffffu) == WININET_QUERY_CUSTOM && buffer) {
        size_t n = 0;
        for (; n + 1 < 256 && ((const u16 *)buffer)[n]; ++n) name[n] = ((const u16 *)buffer)[n];
        name[n] = 0;
        query_name = name;
    }
    return (u64)beer_WinHttpQueryHeaders(request, level, query_name, buffer, length, index);
}

static u64 __attribute__((ms_abi))
impl_HttpQueryInfoA(void *request, u32 level, void *buffer, u32 *length, u32 *index)
{
    if (!length) { g_last_error = 87; return 0; }
    if (level & (WININET_QUERY_FLAG_NUMBER | WININET_QUERY_FLAG_SYSTEMTIME))
        return (u64)beer_WinHttpQueryHeaders(request, level, NULL, buffer, length, index);
    u16 name[256];
    const u16 *query_name = NULL;
    if ((level & 0xffffu) == WININET_QUERY_CUSTOM && buffer) {
        size_t n = 0;
        for (; n + 1 < 256 && ((const char *)buffer)[n]; ++n) name[n] = (u8)((const char *)buffer)[n];
        name[n] = 0;
        query_name = name;
    }
    u32 wbytes = 0;
    u32 saved_index = index ? *index : 0;
    beer_WinHttpQueryHeaders(request, level, query_name, NULL, &wbytes, index);
    if (g_last_error != 122u) return 0;          /* header missing or no response: error already set */
    if (index) *index = saved_index;
    u16 *wide = malloc(wbytes + sizeof(u16));
    if (!wide) { g_last_error = 8; return 0; }
    u32 got = wbytes;
    if (!beer_WinHttpQueryHeaders(request, level, query_name, wide, &got, index)) { free(wide); return 0; }
    u32 chars = got / sizeof(u16);
    if (!buffer || *length < chars + 1) {
        if (index) *index = saved_index;
        *length = chars + 1;
        free(wide);
        g_last_error = 122u;                     /* ERROR_INSUFFICIENT_BUFFER, length includes the terminator */
        return 0;
    }
    for (u32 i = 0; i < chars; ++i) ((char *)buffer)[i] = wide[i] < 256 ? (char)wide[i] : '?';
    ((char *)buffer)[chars] = 0;
    *length = chars;
    free(wide);
    g_last_error = 0;
    return 1;
}

/* ---- options, state, close ---- */
static u64 __attribute__((ms_abi)) impl_InternetSetOptionW(void *handle, u32 option, void *buffer, u32 length)
{
    /* Timeouts: INTERNET_OPTION_CONNECT_TIMEOUT 2, SEND 5/7, RECEIVE 6/8 -> WINHTTP_OPTION_CONNECT/SEND/RECEIVE 3/5/6. */
    u32 mapped = option == 2u ? 3u : option == 5u || option == 7u ? 5u : option == 6u || option == 8u ? 6u : 0u;
    fprintf(stderr, "[WININET] InternetSetOption(%p, %u, length=%u)\n", handle, option, length);
    if (mapped && handle) return (u64)beer_WinHttpSetOption(handle, mapped, buffer, length);
    if (option == 63u /* INTERNET_OPTION_HTTP_DECODING */ && handle) return (u64)beer_WinHttpSetOption(handle, 118u, buffer, length);
    return 1;   /* Security flags, proxy, per-connection settings: accepted; curl handles TLS and proxies itself. */
}

static u64 __attribute__((ms_abi)) impl_InternetSetOptionA(void *handle, u32 option, void *buffer, u32 length)
{
    return impl_InternetSetOptionW(handle, option, buffer, length);
}

static u64 __attribute__((ms_abi)) impl_InternetQueryOptionW(void *handle, u32 option, void *buffer, u32 *length)
{
    fprintf(stderr, "[WININET] InternetQueryOption(%p, %u)\n", handle, option);
    if (!length) { g_last_error = 87; return 0; }
    if (option == 31u /* INTERNET_OPTION_SECURITY_FLAGS */ || option == 2u || option == 5u || option == 6u) {
        u32 value = option == 31u ? 0u : option == 2u ? 60000u : 30000u;
        if (!buffer || *length < 4) { *length = 4; g_last_error = 122u; return 0; }
        memcpy(buffer, &value, 4);
        *length = 4;
        return 1;
    }
    g_last_error = WININET_ERROR_INVALID_OPTION;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_InternetQueryOptionA(void *handle, u32 option, void *buffer, u32 *length)
{
    return impl_InternetQueryOptionW(handle, option, buffer, length);
}

static u64 __attribute__((ms_abi)) impl_InternetCloseHandle(void *handle)
{
    void *connect = wininet_disown(handle);
    u64 r = (u64)beer_WinHttpCloseHandle(handle);
    if (connect) beer_WinHttpCloseHandle(connect);
    return r;
}

static u64 __attribute__((ms_abi)) impl_InternetSetStatusCallback(void *handle, void *callback)
{
    fprintf(stderr, "[WININET] InternetSetStatusCallback(%p, %p): requests are synchronous; no callbacks\n", handle, callback);
    return 0;
}

static u64 __attribute__((ms_abi)) impl_InternetGetConnectedState(u32 *flags, u32 reserved)
{
    (void)reserved;
    if (flags) *flags = 0x02u;   /* INTERNET_CONNECTION_LAN */
    return 1;
}

static u64 __attribute__((ms_abi)) impl_InternetCheckConnection(const void *url, u32 flags, u32 reserved)
{
    (void)url; (void)flags; (void)reserved;
    return 1;
}

static u64 __attribute__((ms_abi)) impl_InternetAttemptConnect(u32 reserved) { (void)reserved; return 0; }

static u64 __attribute__((ms_abi))
impl_InternetCrackUrlW(const u16 *url, u32 length, u32 flags, BeerUrlComponents *components)
{
    return impl_WinHttpCrackUrl(url, length, flags, components);
}

/* ---- shlwapi UrlEscape ---- */
#define URL_ESCAPE_SPACES_ONLY     0x04000000u
#define URL_DONT_ESCAPE_EXTRA_INFO 0x02000000u
#define URL_ESCAPE_SEGMENT_ONLY    0x00002000u
#define URL_ESCAPE_PERCENT         0x00001000u
#define URL_ESCAPE_AS_UTF8         0x00040000u

static int url_needs_escape(u32 c, u32 flags)
{
    if (flags & URL_ESCAPE_SPACES_ONLY) return c == ' ';
    if (c == '%') return (flags & URL_ESCAPE_PERCENT) != 0;
    if (c <= 0x20 || c >= 0x7f) return 1;
    if (strchr("\"<>[\\]^`{|}", (int)c)) return 1;
    if ((flags & URL_ESCAPE_SEGMENT_ONLY) && (c == '/' || c == '?' || c == '#')) return 1;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_UrlEscapeW(const u16 *url, u16 *out, u32 *out_length, u32 flags)
{
    if (!url || !out || !out_length) return 0x80070057ull;   /* E_INVALIDARG */
    static const char hex[] = "0123456789ABCDEF";
    u16 tmp[4096];
    size_t n = 0;
    int extra = 0;
    for (size_t i = 0; url[i] && n + 13 < sizeof(tmp) / sizeof(*tmp); ++i) {
        u32 c = url[i];
        /* Without SEGMENT_ONLY, '?' or '#' ends the path; what follows is copied unchanged. */
        if (!(flags & (URL_ESCAPE_SEGMENT_ONLY | URL_ESCAPE_SPACES_ONLY)) && (c == '?' || c == '#')) extra = 1;
        if (extra || !url_needs_escape(c, flags)) { tmp[n++] = (u16)c; continue; }
        u8 bytes[4];
        size_t nb = 0;
        if (c < 0x80 || !(flags & URL_ESCAPE_AS_UTF8)) bytes[nb++] = (u8)c;
        else if (c < 0x800) { bytes[nb++] = (u8)(0xc0 | (c >> 6)); bytes[nb++] = (u8)(0x80 | (c & 0x3f)); }
        else { bytes[nb++] = (u8)(0xe0 | (c >> 12)); bytes[nb++] = (u8)(0x80 | ((c >> 6) & 0x3f)); bytes[nb++] = (u8)(0x80 | (c & 0x3f)); }
        for (size_t b = 0; b < nb; ++b) { tmp[n++] = '%'; tmp[n++] = (u16)hex[bytes[b] >> 4]; tmp[n++] = (u16)hex[bytes[b] & 15]; }
    }
    if (*out_length < n + 1) { *out_length = (u32)(n + 1); return 0x80004003ull; }   /* E_POINTER */
    memcpy(out, tmp, n * sizeof(u16));
    out[n] = 0;
    *out_length = (u32)n;
    return 0;
}

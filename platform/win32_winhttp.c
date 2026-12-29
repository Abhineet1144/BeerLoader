#include "win32_winhttp.h"

#include <curl/curl.h>
#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define ERROR_INVALID_HANDLE 6u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_INSUFFICIENT_BUFFER 122u
#define ERROR_WINHTTP_INVALID_OPTION 12009u
#define ERROR_WINHTTP_AUTODETECTION_FAILED 12180u
#define API_SEND_REQUEST 5u
#define INVALID_STATUS_CALLBACK ((BeerWinHttpStatusCallback)(intptr_t)-1)
/* Verified against the Microsoft WinSDK winhttp.h (win32metadata).
 * 83 is CONFIGURE_PASSPORT_AUTH, not DISABLE_FEATURE. */
#define WINHTTP_OPTION_DISABLE_FEATURE 63u
#define WINHTTP_DISABLE_COOKIES 1u
#define WINHTTP_DISABLE_REDIRECTS 2u
/* Microsoft win32metadata generation/WinSDK/RecompiledIdlHeaders/um/winhttp.h:
 * ENABLE_HTTP_PROTOCOL=133, HTTP_PROTOCOL_USED=134 (73 is MAX_CONNS_PER_SERVER),
 * HTTP2=1, HTTP3=2. Learn's ENABLE_HTTP_PROTOCOL default is 0 (HTTP/1.1).
 * Narrow transport limitation: HTTP3 and unknown bits are rejected, not silently
 * removed. HTTP2 enables curl's genuine TLS negotiation with HTTP/1.1 fallback;
 * this does not guarantee HTTP2, implement h2c, or expose HTTP3 support. */
#define WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL 133u
#define WINHTTP_OPTION_HTTP_PROTOCOL_USED 134u
#define WINHTTP_PROTOCOL_FLAG_HTTP2 1u
#define WINHTTP_PROTOCOL_FLAG_HTTP3 2u /* Deliberately unsupported, including HTTP2|HTTP3. */

enum { TYPE_SESSION = 1, TYPE_CONNECT = 2, TYPE_REQUEST = 3, TYPE_WEBSOCKET = 4 };
enum { STATE_OPEN, STATE_SENDING, STATE_FAILED };

typedef struct Handle {
    uint32_t type;
    struct Handle *next;             /* registry */
    struct Handle *parent;
    int refs;                        /* the application's handle plus pending work */
    int closed;
    int async;
    int secure;
    int state;
    BeerWinHttpStatusCallback callback;
    uint32_t notify;
    uint64_t context;
    uint32_t port;
    char host[256];
    char verb[16];
    char object[2048];
    char agent[256];                 /* WinHttpOpen's agent string (inherited) */
    /* Network transport (BEER_WINHTTP_NETWORK=1): timeouts in ms (inherited), request and buffered response. */
    int timeout_resolve, timeout_connect, timeout_send, timeout_receive;
    int decompress, no_redirect;
    uint32_t disabled_features;      /* Request-only; no authentication policy changes. */
    uint32_t enabled_protocols;      /* Zero-init default; snapshot inherited by each child. */
    uint32_t used_protocol;          /* Advanced flag, not curl's version enum. */
    int protocol_frozen;             /* Request policy cannot change once send starts. */
    long actual_http_version;        /* CURLINFO_HTTP_VERSION, captured before publication. */
    CURLSH *cookie_share;            /* Session-only, memory-only, lazily initialized. */
    pthread_mutex_t cookie_io;       /* Never take g_lock from a curl cookie callback. */
    char *req_headers;               /* "Name: value\r\n" lines */
    uint8_t *body;
    size_t body_len, body_expected;
    int sent, responded;
    long status;
    char *resp_headers;              /* the final response's header block, CRLF lines, status line first */
    size_t resp_headers_len;
    uint8_t *resp_body;
    size_t resp_len, resp_off;
    /* WebSocket: the request asked for the upgrade (WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET); after a 101 the request
     * holds the connected libcurl handle until WinHttpWebSocketCompleteUpgrade moves it to the WebSocket handle. */
    int ws_upgrade;
    CURL *ws_curl;
    pthread_mutex_t ws_io;           /* libcurl handles are not thread-safe: one send and one receive may overlap */
    int ws_close_sent, ws_close_received;
    uint16_t ws_close_status;
    uint8_t ws_close_reason[123];
    uint32_t ws_close_reason_len;
} Handle;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Handle *g_handles;
static BeerWinHttpSetErrorFn g_set_error;
static _Thread_local uint32_t g_trace_error; /* Diagnostic mirror; never reads or changes guest last error. */
static BeerWinHttpWorkerStartFn g_start_worker;
static uint64_t (*g_caller)(void);
static void (*g_invoke_callback)(BeerWinHttpStatusCallback, void *, uint64_t, uint32_t, void *, uint32_t);

void beer_winhttp_set_caller(uint64_t (*caller)(void)) { g_caller = caller; }
static unsigned long long caller(void) { return g_caller ? (unsigned long long)g_caller() : 0; }

void beer_winhttp_set_callback_invoker(void (*invoke)(BeerWinHttpStatusCallback, void *, uint64_t,
                                                     uint32_t, void *, uint32_t))
{
    g_invoke_callback = invoke;
}

void beer_winhttp_configure(BeerWinHttpSetErrorFn set_error, BeerWinHttpWorkerStartFn start_worker)
{
    g_set_error = set_error;
    g_start_worker = start_worker;
}

/* WinHTTP functions leave ERROR_SUCCESS behind when they succeed; callers that read GetLastError after a later
 * failure that set no error of its own (a NULL from a hooked or replaced function) see 0. */
static void clear_error(void)
{
    g_trace_error = 0;
    if (g_set_error) g_set_error(0);
}

static int fail(uint32_t error)
{
    g_trace_error = error;
    if (g_set_error) g_set_error(error);
    return 0;
}

static void narrow(const uint16_t *text, char *out, size_t size)
{
    size_t n = 0;
    for (; text && text[n] && n + 1 < size; ++n) out[n] = text[n] >= 32 && text[n] < 127 ? (char)text[n] : '?';
    out[n] = 0;
}

/* Looks up a live handle of one of the given types and takes a reference. */
static Handle *acquire(void *opaque, uint32_t types)
{
    pthread_mutex_lock(&g_lock);
    Handle *found = NULL;
    for (Handle *h = g_handles; h; h = h->next)
        if (h == opaque && !h->closed) { found = h; break; }
    if (found && types && !((1u << found->type) & types)) {
        pthread_mutex_unlock(&g_lock);
        fprintf(stderr, "[WINHTTP] handle %p has the wrong type for this call  from 0x%llx\n", opaque, caller());
        fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        return NULL;
    }
    if (found) ++found->refs;
    pthread_mutex_unlock(&g_lock);
    if (!found) {
        fprintf(stderr, "[WINHTTP] invalid handle %p  from 0x%llx\n", opaque, caller());
        fail(ERROR_INVALID_HANDLE);
    }
    return found;
}

static void notify(Handle *h, uint32_t status, void *info, uint32_t length)
{
    BeerWinHttpStatusCallback callback = h->callback;
    if (!callback || callback == INVALID_STATUS_CALLBACK || !(h->notify & status)) return;
    if (g_invoke_callback) g_invoke_callback(callback, h, h->context, status, info, length);
    else callback(h, h->context, status, info, length);
}

static void ws_cleanup(CURL *curl);
static void cookie_cleanup(Handle *session);

/* Drops a reference; the last one removes the handle, after WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING (the final
 * notification a handle receives, so applications free their context there). */
static void release(Handle *h)
{
    pthread_mutex_lock(&g_lock);
    const int last = --h->refs == 0;
    if (last)
        for (Handle **link = &g_handles; *link; link = &(*link)->next)
            if (*link == h) { *link = h->next; break; }
    pthread_mutex_unlock(&g_lock);
    if (!last) return;
    void *value = h;
    notify(h, BEER_WINHTTP_STATUS_HANDLE_CLOSING, &value, sizeof(value));
    Handle *parent = h->parent;
    free(h->req_headers);
    free(h->body);
    free(h->resp_headers);
    free(h->resp_body);
    if (h->ws_curl) ws_cleanup(h->ws_curl);
    if (h->type == TYPE_WEBSOCKET) pthread_mutex_destroy(&h->ws_io);
    if (h->type == TYPE_SESSION) cookie_cleanup(h);
    free(h);
    if (parent) release(parent);
}

static Handle *create(uint32_t type, Handle *parent)
{
    Handle *h = calloc(1, sizeof(*h));
    if (!h) { fail(8 /* ERROR_NOT_ENOUGH_MEMORY */); return NULL; }
    h->type = type;
    h->refs = 1;
    if (type == TYPE_SESSION && pthread_mutex_init(&h->cookie_io, NULL)) {
        free(h);
        fail(8);
        return NULL;
    }
    if (parent) {
        /* Children inherit the parent's callback, notifications and mode; they keep the parent alive. */
        h->parent = parent;
        h->async = parent->async;
        h->callback = parent->callback;
        h->notify = parent->notify;
        h->context = parent->context;
        h->secure = parent->secure;
        h->port = parent->port;
        memcpy(h->host, parent->host, sizeof(h->host));
        memcpy(h->agent, parent->agent, sizeof(h->agent));
        h->timeout_resolve = parent->timeout_resolve;
        h->timeout_connect = parent->timeout_connect;
        h->timeout_send = parent->timeout_send;
        h->timeout_receive = parent->timeout_receive;
        h->decompress = parent->decompress;
        h->no_redirect = parent->no_redirect;
        pthread_mutex_lock(&g_lock);
        h->enabled_protocols = parent->enabled_protocols;
        ++parent->refs;
        pthread_mutex_unlock(&g_lock);
    }
    pthread_mutex_lock(&g_lock);
    h->next = g_handles;
    g_handles = h;
    pthread_mutex_unlock(&g_lock);
    return h;
}

void *BEER_MSABI beer_WinHttpOpen(const uint16_t *agent, uint32_t access_type, const uint16_t *proxy,
                                  const uint16_t *bypass, uint32_t flags)
{
    clear_error();
    (void)proxy; (void)bypass;
    char text[128];
    narrow(agent, text, sizeof(text));
    Handle *h = create(TYPE_SESSION, NULL);
    if (h) {
        h->async = (flags & BEER_WINHTTP_FLAG_ASYNC) != 0;
        if (agent) { char a[256]; narrow(agent, a, sizeof(a)); memcpy(h->agent, a, sizeof(h->agent)); }
        /* Windows defaults: resolve infinite, connect 60 s, send 30 s, receive 30 s. */
        h->timeout_resolve = 0; h->timeout_connect = 60000; h->timeout_send = 30000; h->timeout_receive = 30000;
    }
    fprintf(stderr, "[WINHTTP] Open(agent=\"%s\", access=%u, flags=0x%x) -> %p  from 0x%llx\n", text, access_type, flags,
            (void *)h, caller());
    return h;
}

void *BEER_MSABI beer_WinHttpConnect(void *session, const uint16_t *server, uint32_t port, uint32_t reserved)
{
    clear_error();
    (void)reserved;
    Handle *parent = acquire(session, 1u << TYPE_SESSION);
    if (!parent) return NULL;
    Handle *h = NULL;
    if (!server || !server[0]) fail(ERROR_INVALID_PARAMETER);
    else if ((h = create(TYPE_CONNECT, parent))) {
        narrow(server, h->host, sizeof(h->host));
        h->port = port;
    }
    release(parent);
    if (h) {
        void *value = h;
        notify(h, BEER_WINHTTP_STATUS_HANDLE_CREATED, &value, sizeof(value));
    }
    fprintf(stderr, "[WINHTTP] Connect(%s:%u) -> %p\n", h ? h->host : "?", port, (void *)h);
    return h;
}

static uint32_t add_accept_types(Handle *h, const uint16_t **accept_types);

void *BEER_MSABI beer_WinHttpOpenRequest(void *connect, const uint16_t *verb, const uint16_t *object,
                                         const uint16_t *version, const uint16_t *referrer,
                                         const uint16_t **accept_types, uint32_t flags)
{
    clear_error();
    (void)version; (void)referrer;
    Handle *parent = acquire(connect, 1u << TYPE_CONNECT);
    if (!parent) return NULL;
    Handle *h = create(TYPE_REQUEST, parent);
    release(parent);
    if (!h) return NULL;
    if (verb && verb[0]) narrow(verb, h->verb, sizeof(h->verb));
    else strcpy(h->verb, "GET");
    if (object && object[0]) narrow(object, h->object, sizeof(h->object));
    else strcpy(h->object, "/");
    h->secure = (flags & BEER_WINHTTP_FLAG_SECURE) != 0;
    if (!h->port) h->port = h->secure ? 443 : 80;
    const uint32_t error = add_accept_types(h, accept_types);
    if (error) {
        h->callback = NULL;          /* No notifications for a request that failed creation. */
        release(h);
        fail(error);
        return NULL;
    }
    void *value = h;
    notify(h, BEER_WINHTTP_STATUS_HANDLE_CREATED, &value, sizeof(value));
    fprintf(stderr, "[WINHTTP] OpenRequest(%s %s://%s:%u%s) -> %p\n", h->verb, h->secure ? "https" : "http",
            h->host, h->port, h->object, (void *)h);
    return h;
}

BeerWinHttpStatusCallback BEER_MSABI beer_WinHttpSetStatusCallback(void *handle, BeerWinHttpStatusCallback callback,
                                                                   uint32_t notification_flags, uint64_t reserved)
{
    clear_error();
    (void)reserved;
    Handle *h = acquire(handle, 0);
    if (!h) return INVALID_STATUS_CALLBACK;
    pthread_mutex_lock(&g_lock);
    BeerWinHttpStatusCallback previous = h->callback;
    h->callback = callback;
    h->notify = notification_flags;
    pthread_mutex_unlock(&g_lock);
    release(h);
    fprintf(stderr, "[WINHTTP] SetStatusCallback(%p, flags=0x%x)\n", handle, notification_flags);
    return previous;
}

int BEER_MSABI beer_WinHttpSetOption(void *handle, uint32_t option, const void *buffer, uint32_t length)
{
    clear_error();
    /* Global options may be set on a NULL handle. */
    Handle *h = handle ? acquire(handle, 0) : NULL;
    if (handle && !h) return 0;
    if (option == WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL) {
        if (!h) return fail(ERROR_INVALID_PARAMETER);
        if (h->type != TYPE_SESSION && h->type != TYPE_REQUEST) {
            release(h); return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        }
        if (!buffer || length != sizeof(uint32_t)) { release(h); return fail(ERROR_INVALID_PARAMETER); }
        uint32_t protocols;
        memcpy(&protocols, buffer, sizeof(protocols));
        if (protocols & ~WINHTTP_PROTOCOL_FLAG_HTTP2) {
            release(h); return fail(ERROR_WINHTTP_INVALID_OPTION);
        }
        pthread_mutex_lock(&g_lock);
        const int frozen = h->protocol_frozen;
        if (!frozen) h->enabled_protocols = protocols;
        pthread_mutex_unlock(&g_lock);
        if (frozen) { release(h); return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE); }
    } else if (option == WINHTTP_OPTION_HTTP_PROTOCOL_USED) {
        if (h) release(h);
        return fail(ERROR_WINHTTP_INVALID_OPTION); /* Query-only. */
    } else if (option == WINHTTP_OPTION_DISABLE_FEATURE) {
        if (!h) return fail(ERROR_INVALID_PARAMETER);
        if (h->type != TYPE_REQUEST) { release(h); return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_TYPE); }
        if (!buffer || length != sizeof(uint32_t)) { release(h); return fail(ERROR_INVALID_PARAMETER); }
        uint32_t features;
        memcpy(&features, buffer, sizeof(features));
        if (features & ~(WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS)) {
            release(h);
            return fail(ERROR_WINHTTP_INVALID_OPTION);
        }
        pthread_mutex_lock(&g_lock);
        /* This transport accepts each request only once. Freeze the policy before send,
         * rather than racing an async perform or claiming to remove already-sent cookies. */
        const int sent = h->sent;
        if (!sent) h->disabled_features = features;
        pthread_mutex_unlock(&g_lock);
        if (sent) { release(h); return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE); }
    } else if (option == BEER_WINHTTP_OPTION_CONTEXT_VALUE) {
        if (!h || !buffer || length < sizeof(uint64_t)) { if (h) release(h); return fail(ERROR_INVALID_PARAMETER); }
        memcpy(&h->context, buffer, sizeof(uint64_t));
    } else if (h && option == 114u /* WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET */) {
        if (h->type != TYPE_REQUEST) { release(h); return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_TYPE); }
        h->ws_upgrade = 1;
    } else if (h && buffer && length >= 4 && (option == 118u /* DECOMPRESSION */ || option == 88u /* REDIRECT_POLICY */)) {
        uint32_t v;
        memcpy(&v, buffer, 4);
        if (option == 118u) h->decompress = v != 0;
        else h->no_redirect = v == 0;            /* WINHTTP_OPTION_REDIRECT_POLICY_NEVER */
    }
    fprintf(stderr, "[WINHTTP] SetOption(%p, %u, length=%u)\n", handle, option, length);
    if (h) release(h);
    return 1;
}

int BEER_MSABI beer_WinHttpQueryOption(void *handle, uint32_t option, void *buffer, uint32_t *length)
{
    clear_error();
    Handle *h = acquire(handle, 0);
    if (!h) return 0;
    int ok = 0;
    if (!length) fail(ERROR_INVALID_PARAMETER);
    else if (option == BEER_WINHTTP_OPTION_CONTEXT_VALUE) {
        if (!buffer || *length < sizeof(uint64_t)) { *length = sizeof(uint64_t); fail(ERROR_INSUFFICIENT_BUFFER); }
        else { memcpy(buffer, &h->context, sizeof(uint64_t)); *length = sizeof(uint64_t); ok = 1; }
    } else if (option == WINHTTP_OPTION_HTTP_PROTOCOL_USED) {
        pthread_mutex_lock(&g_lock);
        if (h->type != TYPE_REQUEST) fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        else if (!h->responded) fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
        else if (!buffer || *length < sizeof(uint32_t)) {
            *length = sizeof(uint32_t); fail(ERROR_INSUFFICIENT_BUFFER);
        } else {
            memcpy(buffer, &h->used_protocol, sizeof(uint32_t));
            *length = sizeof(uint32_t); ok = 1;
        }
        pthread_mutex_unlock(&g_lock);
    } else fail(ERROR_WINHTTP_INVALID_OPTION);
    fprintf(stderr, "[WINHTTP] QueryOption(%p, %u) -> %d\n", handle, option, ok);
    release(h);
    return ok;
}

int BEER_MSABI beer_WinHttpSetTimeouts(void *handle, int resolve, int connect, int send, int receive)
{
    clear_error();
    Handle *h = acquire(handle, 0);
    fprintf(stderr, "[WINHTTP] SetTimeouts(%p, %d, %d, %d, %d)  from 0x%llx\n", handle, resolve, connect, send, receive, caller());
    if (!h) return 0;
    if (resolve < -1 || connect < -1 || send < -1 || receive < -1) { release(h); return fail(ERROR_INVALID_PARAMETER); }
    h->timeout_resolve = resolve; h->timeout_connect = connect; h->timeout_send = send; h->timeout_receive = receive;
    release(h);
    return 1;
}

/* ---- Network transport -------------------------------------------------------------------------------------
 * Off unless BEER_WINHTTP_NETWORK=1: then requests are carried by libcurl (dlopen'd on first use, so nothing is
 * loaded otherwise). Without it every send fails the way an offline Windows computer reports it. The request runs
 * in WinHttpReceiveResponse (on a worker thread for asynchronous sessions) and the whole response is buffered;
 * WinHttpQueryHeaders / QueryDataAvailable / ReadData read from that buffer. Header values and bodies are never
 * logged: they carry tokens. */
#define API_RECEIVE_RESPONSE 1u
#define API_QUERY_DATA_AVAILABLE 2u
#define API_READ_DATA 3u
#define API_WRITE_DATA 4u
#define STATUS_SENDREQUEST_COMPLETE 0x00400000u
#define STATUS_WRITE_COMPLETE 0x00100000u
#define STATUS_HEADERS_AVAILABLE 0x00020000u
#define STATUS_DATA_AVAILABLE 0x00040000u
#define STATUS_READ_COMPLETE 0x00080000u
#define ERROR_WINHTTP_TIMEOUT 12002u
#define ERROR_WINHTTP_CANNOT_CONNECT 12029u
#define ERROR_WINHTTP_CONNECTION_ERROR 12030u
#define ERROR_WINHTTP_HEADER_NOT_FOUND 12150u
#define ERROR_WINHTTP_INVALID_HEADER 12153u
#define ERROR_WINHTTP_HEADER_ALREADY_EXISTS 12155u
#define ERROR_WINHTTP_SECURE_FAILURE 12175u
#define ERROR_WINHTTP_INVALID_SERVER_RESPONSE 12152u

static struct {
    int state;                       /* 0 unknown, 1 ready, -1 off or unavailable */
    CURL *(*easy_init)(void);
    CURLcode (*easy_setopt)(CURL *, CURLoption, ...);
    CURLcode (*easy_perform)(CURL *);
    CURLcode (*easy_getinfo)(CURL *, CURLINFO, ...);
    void (*easy_cleanup)(CURL *);
    const char *(*easy_strerror)(CURLcode);
    struct curl_slist *(*slist_append)(struct curl_slist *, const char *);
    void (*slist_free_all)(struct curl_slist *);
    CURLcode (*global_init)(long);
    CURLSH *(*share_init)(void);
    CURLSHcode (*share_setopt)(CURLSH *, CURLSHoption, ...);
    CURLSHcode (*share_cleanup)(CURLSH *);
    time_t (*getdate)(const char *, const time_t *);
    /* WebSocket (libcurl 7.86+, built with ws support); NULL: upgrades fail as unsupported. */
    CURLcode (*ws_send)(CURL *, const void *, size_t, size_t *, curl_off_t, unsigned int);
    CURLcode (*ws_recv)(CURL *, void *, size_t, size_t *, const struct curl_ws_frame **);
} C;
static pthread_once_t g_net_once = PTHREAD_ONCE_INIT;

static void net_init(void)
{
    const char *on = getenv("BEER_WINHTTP_NETWORK");
    C.state = -1;
    if (!on || strcmp(on, "1")) return;
    void *lib = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libcurl-gnutls.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "[WINHTTP] BEER_WINHTTP_NETWORK=1 but libcurl is not installed; staying offline\n"); return; }
#define LOADC(field, name) if (!(*(void **)&C.field = dlsym(lib, name))) { fprintf(stderr, "[WINHTTP] libcurl lacks %s\n", name); return; }
    LOADC(easy_init, "curl_easy_init"); LOADC(easy_setopt, "curl_easy_setopt"); LOADC(easy_perform, "curl_easy_perform");
    LOADC(easy_getinfo, "curl_easy_getinfo"); LOADC(easy_cleanup, "curl_easy_cleanup"); LOADC(easy_strerror, "curl_easy_strerror");
    LOADC(slist_append, "curl_slist_append"); LOADC(slist_free_all, "curl_slist_free_all"); LOADC(global_init, "curl_global_init");
    LOADC(share_init, "curl_share_init"); LOADC(share_setopt, "curl_share_setopt"); LOADC(share_cleanup, "curl_share_cleanup");
#undef LOADC
    *(void **)&C.getdate = dlsym(lib, "curl_getdate");
    *(void **)&C.ws_send = dlsym(lib, "curl_ws_send");
    *(void **)&C.ws_recv = dlsym(lib, "curl_ws_recv");
    if (C.global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return;
    C.state = 1;
    fprintf(stderr, "[WINHTTP] network transport on (libcurl)\n");
}
static int net_on(void) { pthread_once(&g_net_once, net_init); return C.state == 1; }

static void cookie_lock(CURL *easy, curl_lock_data data, curl_lock_access access, void *opaque)
{
    (void)easy; (void)data; (void)access;
    pthread_mutex_lock(&((Handle *)opaque)->cookie_io);
}

static void cookie_unlock(CURL *easy, curl_lock_data data, void *opaque)
{
    (void)easy; (void)data;
    pthread_mutex_unlock(&((Handle *)opaque)->cookie_io);
}

static void cookie_cleanup(Handle *session)
{
    /* Children/pending workers (including upgraded sockets) retain their parent chain;
     * all easy handles have been cleaned up before the final session release. */
    if (session->cookie_share) C.share_cleanup(session->cookie_share);
    pthread_mutex_destroy(&session->cookie_io);
}

static CURLSH *session_cookies(Handle *request)
{
    Handle *session = request;
    while (session->parent) session = session->parent;
    pthread_mutex_lock(&g_lock);
    if (!session->cookie_share) {
        CURLSH *share = C.share_init();
        if (share) {
            if (C.share_setopt(share, CURLSHOPT_USERDATA, session) != CURLSHE_OK ||
                C.share_setopt(share, CURLSHOPT_LOCKFUNC, cookie_lock) != CURLSHE_OK ||
                C.share_setopt(share, CURLSHOPT_UNLOCKFUNC, cookie_unlock) != CURLSHE_OK ||
                C.share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE) != CURLSHE_OK) {
                C.share_cleanup(share);
            } else session->cookie_share = share;
        }
    }
    CURLSH *share = session->cookie_share;
    pthread_mutex_unlock(&g_lock);
    return share;
}

/* Appends n bytes to a growable buffer. */
static int append(char **buf, size_t *len, const char *data, size_t n)
{
    char *grown = realloc(*buf, *len + n + 1);
    if (!grown) return 0;
    memcpy(grown + *len, data, n);
    *len += n;
    grown[*len] = 0;
    *buf = grown;
    return 1;
}

static int name_matches(const char *line, const char *name, size_t name_len)
{
    const size_t line_len = strcspn(line, "\r\n");
    return name_len < line_len && line[name_len] == ':' && !strncasecmp(line, name, name_len);
}

/* Returns 0 or a truthful error. Stage the entire call so failures never publish partial changes.
 * REPLACE retains the existing missing-name behavior; coalescing modifies only the first match. */
static uint32_t add_headers(Handle *h, const char *text, size_t text_len, uint32_t modifiers)
{
    const int replace = (modifiers & 0x80000000u) != 0, if_new = (modifiers & 0x10000000u) != 0;
    const char *separator = modifiers & 0x01000000u ? "; " : modifiers & 0x40000000u ? ", " : NULL;
    char *staged = NULL, *out = NULL;
    size_t staged_len = 0;
    uint32_t error = 8;               /* ERROR_NOT_ENOUGH_MEMORY */
    if (!text_len) return 0;
    if (h->req_headers && !append(&staged, &staged_len, h->req_headers, strlen(h->req_headers))) goto failed;
    const char *p = text;
    const char *limit = text + text_len;
    while (p < limit) {
        const char *end = p;
        while (end < limit && *end != '\r' && *end != '\n') ++end;
        if (end < limit && (*end != '\r' || limit - end < 2 || end[1] != '\n')) {
            error = ERROR_INVALID_PARAMETER; goto failed;
        }
        const char *colon = memchr(p, ':', (size_t)(end - p));
        if (!colon || colon == p) { error = ERROR_INVALID_PARAMETER; goto failed; }
        for (const char *q = p; q < colon; ++q) {
            const unsigned char ch = (unsigned char)*q;
            if (ch <= 32 || ch >= 127 || strchr("()<>@,;:\\\"/[]?={}", ch)) {
                error = ERROR_INVALID_PARAMETER; goto failed;
            }
        }
        for (const char *q = colon + 1; q < end; ++q) {
            const unsigned char ch = (unsigned char)*q;
            if ((ch < 32 && ch != '\t') || ch == 127) { error = ERROR_INVALID_PARAMETER; goto failed; }
        }
        const size_t name_len = (size_t)(colon - p);
        const char *value = colon + 1;
        while (value < end && (*value == ' ' || *value == '\t')) ++value;
        int present = 0;
        size_t out_len = 0;
        for (const char *line = staged ? staged : ""; *line;) {
            const char *line_end = strstr(line, "\r\n");
            if (!line_end) line_end = line + strlen(line);
            const char *next = *line_end ? line_end + 2 : line_end;
            const int same = name_matches(line, p, name_len);
            if (same && if_new) { error = ERROR_WINHTTP_HEADER_ALREADY_EXISTS; goto failed; }
            if (same && !present && separator && !replace) {
                if (!append(&out, &out_len, line, (size_t)(line_end - line)) ||
                    !append(&out, &out_len, separator, 2) ||
                    !append(&out, &out_len, value, (size_t)(end - value)) ||
                    !append(&out, &out_len, "\r\n", 2)) goto failed;
            } else if (!(same && replace)) {
                if (!append(&out, &out_len, line, (size_t)(next - line))) goto failed;
            }
            present |= same;
            line = next;
        }
        if (!(present && separator && !replace) && !(replace && value == end)) {
            if (!append(&out, &out_len, p, (size_t)(end - p)) || !append(&out, &out_len, "\r\n", 2)) goto failed;
        }
        free(staged);
        staged = out;
        out = NULL;
        p = end < limit ? end + 2 : end;
    }
    free(h->req_headers);
    h->req_headers = staged;
    return 0;
failed:
    free(out);
    free(staged);
    return error;
}

/* Only -1 scans for a terminator. Carry the copied length so embedded NULs cannot hide invalid trailing text. */
static char *narrow_headers(const uint16_t *headers, uint32_t length, size_t *text_len)
{
    size_t n = 0;
    if (length == 0xffffffffu) while (headers[n]) ++n;
    else n = length;
    *text_len = n;
    char *text = malloc(n + 1);
    if (!text) return NULL;
    for (size_t i = 0; i < n; ++i) text[i] = headers[i] < 128 ? (char)headers[i] : '?';
    text[n] = 0;
    return text;
}

/* OpenRequest stores the accepted types as an ordinary, replaceable request header.
 * Use the same simple UTF16-to-header conversion as narrow_headers. */
static uint32_t add_accept_types(Handle *h, const uint16_t **accept_types)
{
    if (!accept_types || !accept_types[0]) return 0;
    size_t length = strlen("Accept: ");
    for (size_t i = 0; accept_types[i]; ++i) {
        size_t n = 0;
        while (accept_types[i][n]) ++n;
        const size_t separator = i ? 2 : 0;
        if (length > SIZE_MAX - separator - 1 || n > SIZE_MAX - length - separator - 1) return 8;
        length += separator + n;
    }
    char *text = malloc(length + 1);
    if (!text) return 8;
    memcpy(text, "Accept: ", strlen("Accept: "));
    size_t off = strlen("Accept: ");
    for (size_t i = 0; accept_types[i]; ++i) {
        if (i) { text[off++] = ','; text[off++] = ' '; }
        for (const uint16_t *p = accept_types[i]; *p; ++p) text[off++] = *p < 128 ? (char)*p : '?';
    }
    text[off] = 0;
    const uint32_t error = add_headers(h, text, length, 0x20000000u);
    free(text);
    return error;
}

int BEER_MSABI beer_WinHttpAddRequestHeaders(void *request, const uint16_t *headers, uint32_t length, uint32_t modifiers)
{
    clear_error();
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    if (!headers) { release(h); return fail(ERROR_INVALID_PARAMETER); }
    size_t text_len = 0;
    char *text = narrow_headers(headers, length, &text_len);
    pthread_mutex_lock(&g_lock);
    const uint32_t error = text ? add_headers(h, text, text_len, modifiers) : 8;
    pthread_mutex_unlock(&g_lock);
    const char *trace = getenv("BEER_WINHTTP_REQUEST_TRACE");
    if (trace && !strcmp(trace, "1"))
        fprintf(stderr, "[WINHTTP-HEADERS] handle=%p flags=0x%x chars=%u error=%u\n",
                (void *)h, modifiers, length, error);
    free(text);
    release(h);
    return error ? fail(error) : 1;
}

int BEER_MSABI beer_WinHttpSetCredentials(void *request, uint32_t targets, uint32_t scheme, const uint16_t *user,
                                          const uint16_t *password, void *params)
{
    clear_error();
    (void)targets; (void)scheme; (void)user; (void)password; (void)params;
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    release(h);
    return 1;
}

static void *deliver_send_error(void *opaque)
{
    Handle *h = opaque;
    struct { uint64_t result; uint32_t error; uint32_t pad; } async_result = { API_SEND_REQUEST, BEER_ERROR_WINHTTP_NAME_NOT_RESOLVED, 0 };
    h->state = STATE_FAILED;
    if (!h->closed) notify(h, BEER_WINHTTP_STATUS_REQUEST_ERROR, &async_result, sizeof(async_result));
    release(h);
    return NULL;
}

/* An asynchronous completion: runs on a worker thread, owns one reference to the request. */
typedef struct {
    Handle *h;
    uint32_t status;                 /* notification, or 0 to run the request first (ReceiveResponse) */
    uint32_t value;
    void *buffer;
} Completion;

static void notify_error(Handle *h, uint32_t api, uint32_t error)
{
    struct { uint64_t result; uint32_t error; uint32_t pad; } r = { api, error, 0 };
    h->state = STATE_FAILED;
    if (!h->closed) notify(h, BEER_WINHTTP_STATUS_REQUEST_ERROR, &r, sizeof(r));
}

static size_t on_body(char *data, size_t size, size_t count, void *opaque)
{
    Handle *h = opaque;
    const size_t n = size * count;
    return append((char **)&h->resp_body, &h->resp_len, data, n) ? n : 0;
}
static int response_trace(void);

/* Diagnostic-only, bounded by the callback length. Output strings are fixed constants;
 * never copy or print a status reason, header value, unknown name or challenge token.
 * Header bytes include the name, colon, value and callback's line ending. */
static void trace_response_header(Handle *h, const char *data, size_t n)
{
    if (!response_trace()) return;
    if (n >= 5 && !memcmp(data, "HTTP/", 5)) {
        size_t i = 5;
        /* HTTP/1.x and curl's HTTP/2 or HTTP/3 status lines. */
        const size_t major = i;
        while (i < n && data[i] >= '0' && data[i] <= '9') ++i;
        if (i == major) return;
        if (i < n && data[i] == '.') {
            const size_t minor = ++i;
            while (i < n && data[i] >= '0' && data[i] <= '9') ++i;
            if (i == minor) return;
        }
        if (i == n || data[i++] != ' ' || n - i < 3) return;
        if (data[i] < '1' || data[i] > '5' || data[i + 1] < '0' || data[i + 1] > '9' ||
            data[i + 2] < '0' || data[i + 2] > '9') return;
        const unsigned status = (data[i] - '0') * 100u + (data[i + 1] - '0') * 10u + data[i + 2] - '0';
        i += 3;
        if (i < n && data[i] != ' ' && data[i] != '\r' && data[i] != '\n') return;
        fprintf(stderr, "[WINHTTP-RESPONSE] handle=%p status=%u\n", (void *)h, status);
        return;
    }
    static const char *const names[] = {
        "Set-Cookie", "WWW-Authenticate", "Location", "Content-Length", "Content-Encoding"
    };
    const char *colon = memchr(data, ':', n);
    if (!colon) return;
    const size_t name_len = (size_t)(colon - data);
    for (size_t j = 0; j < sizeof(names) / sizeof(*names); ++j) {
        if (name_len != strlen(names[j]) || strncasecmp(data, names[j], name_len)) continue;
        if (j == 1) {
            size_t i = name_len + 1;
            while (i < n && (data[i] == ' ' || data[i] == '\t')) ++i;
            const size_t start = i;
            while (i < n && data[i] != ' ' && data[i] != '\t' && data[i] != '\r' && data[i] != '\n') ++i;
            static const char *const schemes[] = { "Bearer", "Basic", "Digest", "Negotiate", "NTLM" };
            const char *scheme = "other";
            for (size_t k = 0; k < sizeof(schemes) / sizeof(*schemes); ++k)
                if (i - start == strlen(schemes[k]) && !strncasecmp(data + start, schemes[k], i - start)) {
                    scheme = schemes[k];
                    break;
                }
            fprintf(stderr, "[WINHTTP-RESPONSE] handle=%p name=%s bytes=%zu scheme=%s\n",
                    (void *)h, names[j], n, scheme);
        } else {
            fprintf(stderr, "[WINHTTP-RESPONSE] handle=%p name=%s bytes=%zu\n", (void *)h, names[j], n);
        }
        return;
    }
}

static size_t on_header(char *data, size_t size, size_t count, void *opaque)
{
    Handle *h = opaque;
    const size_t n = size * count;
    trace_response_header(h, data, n);
    if (n >= 5 && !strncmp(data, "HTTP/", 5)) {          /* a new response (after a redirect or 100 Continue) */
        free(h->resp_headers);
        h->resp_headers = NULL;
        h->resp_headers_len = 0;
    }
    return append(&h->resp_headers, &h->resp_headers_len, data, n) ? n : 0;
}

static void publish_response(Handle *h, long code, long version)
{
    pthread_mutex_lock(&g_lock);
    h->actual_http_version = version;
    h->used_protocol = version == CURL_HTTP_VERSION_2_0 ? WINHTTP_PROTOCOL_FLAG_HTTP2 : 0;
    h->status = code;
    h->responded = 1;
    pthread_mutex_unlock(&g_lock);
    if (response_trace())
        fprintf(stderr, "[WINHTTP-PROTOCOL] handle=%p actual=%ld enabledFlags=%u\n",
                (void *)h, version, h->enabled_protocols);
}

/* Runs the request; 0 on success or a WinHTTP error code. */
static uint32_t perform(Handle *h)
{
    CURL *curl = C.easy_init();
    if (!curl) return 8;
    char url[sizeof(h->host) + sizeof(h->object) + 32];
    const int ws = h->ws_upgrade && C.ws_send && C.ws_recv && !strcmp(h->verb, "GET");
    const char *scheme = ws ? (h->secure ? "wss" : "ws") : (h->secure ? "https" : "http");
    if (h->port == (h->secure ? 443u : 80u)) snprintf(url, sizeof(url), "%s://%s%s", scheme, h->host, h->object);
    else snprintf(url, sizeof(url), "%s://%s:%u%s", scheme, h->host, h->port, h->object);
    struct curl_slist *list = NULL;
    char *manual_cookies = NULL;
    size_t manual_len = 0;
    const int auto_cookies = !(h->disabled_features & WINHTTP_DISABLE_COOKIES);
    uint32_t setup_error = 8;
    const char *trace = getenv("BEER_WINHTTP_REQUEST_TRACE");
    size_t header_count = 0, header_bytes = 0, largest_header = 0;
    int has_accept = 0;
    for (char *line = h->req_headers; line && *line;) {
        char *next = strstr(line, "\r\n");
        const size_t n = next ? (size_t)(next - line) : strlen(line);
        if (name_matches(line, "Accept", 6)) has_accept = 1;
        /* curl copies each string. Never silently omit an accepted header (tokens can be large),
         * and retain the old list on allocation failure so cleanup remains complete. */
        char *one = malloc(n + 1);
        if (!one) goto header_oom;
        memcpy(one, line, n);
        one[n] = 0;
        /* HTTPHEADER Cookie overrides curl's generated cookie header. COOKIE instead
         * combines custom pairs with target-matched jar cookies on every redirect leg;
         * custom pairs are request-local, not imported into the session jar. */
        const int manual = auto_cookies && name_matches(line, "Cookie", 6);
        struct curl_slist *grown = list;
        if (manual) {
            const char *value = one + 7;
            while (*value == ' ' || *value == '\t') ++value;
            if ((manual_len && !append(&manual_cookies, &manual_len, "; ", 2)) ||
                !append(&manual_cookies, &manual_len, value, strlen(value))) {
                free(one);
                goto header_oom;
            }
        } else grown = C.slist_append(list, one);
        free(one);
        if (!manual && !grown) goto header_oom;
        list = grown;
        ++header_count;
        header_bytes += n + 2;
        if (n > largest_header) largest_header = n;
        if (trace && !strcmp(trace, "1")) {
            const char *colon = memchr(line, ':', n);
            if (colon)
                fprintf(stderr, "[WINHTTP-HEADER] handle=%p name=%.*s bytes=%zu\n", (void *)h,
                        (int)(colon - line), line, n);
        }
        line = next ? next + 2 : line + n;
    }
    /* WINHTTP_DEFAULT_ACCEPT_TYPES (NULL) means no Accept header, not curl's wildcard default. */
    if (!has_accept) {
        struct curl_slist *grown = C.slist_append(list, "Accept:");
        if (!grown) goto header_oom;
        list = grown;
    }
    struct curl_slist *grown = C.slist_append(list, "Expect:"); /* WinHTTP does not send 100-continue */
    if (!grown) goto header_oom;
    list = grown;
    if (trace && !strcmp(trace, "1"))
        /* Sizes only: no header values, payloads, tokens or signatures. */
        fprintf(stderr, "[WINHTTP-REQUEST] handle=%p headers=%zu bytes=%zu largest=%zu body=%zu declared=%zu\n",
                (void *)h, header_count, header_bytes, largest_header, h->body_len, h->body_expected);
    /* The session's agent string is the User-Agent unless the request sets its own; none at all when it is empty. */
    int has_agent = 0;
    for (const char *line = h->req_headers; line && *line;) {
        if (name_matches(line, "User-Agent", 10)) { has_agent = 1; break; }
        const char *next = strstr(line, "\r\n");
        line = next ? next + 2 : line + strlen(line);
    }
    if (!has_agent) C.easy_setopt(curl, CURLOPT_USERAGENT, h->agent[0] ? h->agent : NULL);
    /* Never inherit curl's automatic HTTP2 TLS default. WebSocket handshakes
     * require HTTP/1.1 regardless of the enabled advanced protocol mask. */
    const long http_mode = !h->ws_upgrade && (h->enabled_protocols & WINHTTP_PROTOCOL_FLAG_HTTP2) ?
                           CURL_HTTP_VERSION_2TLS : CURL_HTTP_VERSION_1_1;
    if (C.easy_setopt(curl, CURLOPT_HTTP_VERSION, http_mode) != CURLE_OK) {
        setup_error = ERROR_WINHTTP_INVALID_OPTION;
        goto header_oom; /* e.g. runtime curl built without HTTP2: truthful failure. */
    }
    C.easy_setopt(curl, CURLOPT_URL, url);
    if (auto_cookies) {
        CURLSH *share = session_cookies(h);
        if (!share) goto header_oom;
        /* Empty COOKIEFILE enables the engine without reading a file. No COOKIEJAR
         * is ever set: even persistent server cookies live only until session disposal.
         * Matching/expiry/redirect processing uses curl, not an RFC2109-identical parser. */
        if (C.easy_setopt(curl, CURLOPT_SHARE, share) != CURLE_OK ||
            C.easy_setopt(curl, CURLOPT_COOKIEFILE, "") != CURLE_OK ||
            (manual_cookies && C.easy_setopt(curl, CURLOPT_COOKIE, manual_cookies) != CURLE_OK)) {
            setup_error = ERROR_WINHTTP_INVALID_OPTION;
            goto header_oom;
        }
    }
    /* WebSocket upgrade: libcurl sends the handshake headers itself and keeps the connection after the 101. */
    if (ws) C.easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
    else C.easy_setopt(curl, CURLOPT_CUSTOMREQUEST, h->verb);
    if (!strcmp(h->verb, "HEAD")) C.easy_setopt(curl, CURLOPT_NOBODY, 1L);
    if (h->body_len || strcmp(h->verb, "GET")) {
        C.easy_setopt(curl, CURLOPT_POSTFIELDS, h->body ? (char *)h->body : "");
        C.easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)h->body_len);
        if (!strcmp(h->verb, "GET") || !strcmp(h->verb, "HEAD")) C.easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        C.easy_setopt(curl, CURLOPT_CUSTOMREQUEST, h->verb);
    }
    C.easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    C.easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
    C.easy_setopt(curl, CURLOPT_WRITEDATA, h);
    C.easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
    C.easy_setopt(curl, CURLOPT_HEADERDATA, h);
    C.easy_setopt(curl, CURLOPT_FOLLOWLOCATION,
                  h->no_redirect || (h->disabled_features & WINHTTP_DISABLE_REDIRECTS) ? 0L : 1L);
    C.easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    C.easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (h->decompress) C.easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    if (h->timeout_connect > 0) C.easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)h->timeout_connect);
    if (h->timeout_receive > 0 && !ws) {      /* no progress for that long: the receive timeout */
        C.easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        C.easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, (long)((h->timeout_receive + 999) / 1000));
    }
    const CURLcode rc = C.easy_perform(curl);
    long code = 0;
    C.easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    long version = 0;
    const CURLcode version_rc = C.easy_getinfo(curl, CURLINFO_HTTP_VERSION, &version);
    C.slist_free_all(list);
    free(manual_cookies);
    if (version_rc != CURLE_OK) {
        C.easy_cleanup(curl);
        return ERROR_WINHTTP_INVALID_OPTION; /* Cannot truthfully publish protocol metadata. */
    }
    if (ws && code && code != 101) {
        /* The server refused the upgrade: an ordinary response for the application (the body is not kept). */
        C.easy_cleanup(curl);
        publish_response(h, code, version);
        fprintf(stderr, "[WINHTTP] WebSocket upgrade %s -> %ld (refused)\n", url, code);
        return 0;
    }
    if (ws && rc == CURLE_OK) {
        h->ws_curl = curl;
        publish_response(h, code ? code : 101, version);
        fprintf(stderr, "[WINHTTP] WebSocket upgrade %s://%s%s -> %ld\n", scheme, h->host, h->object, h->status);
        return 0;
    }
    C.easy_cleanup(curl);
    if (rc != CURLE_OK) {
        fprintf(stderr, "[WINHTTP] %s %s://%s%s failed: %s\n", h->verb, h->secure ? "https" : "http", h->host, h->object,
                C.easy_strerror(rc));
        switch (rc) {
        case CURLE_COULDNT_RESOLVE_HOST: case CURLE_COULDNT_RESOLVE_PROXY: return BEER_ERROR_WINHTTP_NAME_NOT_RESOLVED;
        case CURLE_COULDNT_CONNECT: return ERROR_WINHTTP_CANNOT_CONNECT;
        case CURLE_OPERATION_TIMEDOUT: return ERROR_WINHTTP_TIMEOUT;
        case CURLE_SSL_CONNECT_ERROR: case CURLE_PEER_FAILED_VERIFICATION: case CURLE_SSL_CERTPROBLEM:
        case CURLE_SSL_CIPHER: case CURLE_SSL_CACERT_BADFILE: return ERROR_WINHTTP_SECURE_FAILURE;
        case CURLE_WEIRD_SERVER_REPLY: return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
        default: return ERROR_WINHTTP_CONNECTION_ERROR;
        }
    }
    publish_response(h, code, version);
    fprintf(stderr, "[WINHTTP] %s %s://%s%s -> %ld (%zu bytes)\n", h->verb, h->secure ? "https" : "http", h->host,
            h->object, code, h->resp_len);
    return 0;

header_oom:
    C.slist_free_all(list);
    C.easy_cleanup(curl);
    free(manual_cookies);
    return setup_error; /* No partial request is transmitted. */
}

static void *complete(void *opaque)
{
    Completion *c = opaque;
    Handle *h = c->h;
    if (!c->status) {                                         /* ReceiveResponse */
        const uint32_t error = h->closed ? 0 : perform(h);
        if (error) notify_error(h, API_RECEIVE_RESPONSE, error);
        else if (!h->closed) notify(h, STATUS_HEADERS_AVAILABLE, NULL, 0);
    } else if (!h->closed) {
        if (c->status == STATUS_READ_COMPLETE) notify(h, c->status, c->buffer, c->value);
        else if (c->status == STATUS_SENDREQUEST_COMPLETE) notify(h, c->status, NULL, 0);
        else notify(h, c->status, &c->value, sizeof(c->value));
    }
    free(c);
    release(h);
    return NULL;
}

/* Queues an asynchronous completion; the caller's reference to h passes to it. */
static int queue_completion(Handle *h, uint32_t status, uint32_t value, void *buffer)
{
    Completion *c = calloc(1, sizeof(*c));
    if (!c) { release(h); return fail(8); }
    c->h = h; c->status = status; c->value = value; c->buffer = buffer;
    if (!g_start_worker || !g_start_worker(complete, c)) { free(c); release(h); return fail(8); }
    return 1;
}

int BEER_MSABI beer_WinHttpSendRequest(void *request, const uint16_t *headers, uint32_t headers_length,
                                       void *optional, uint32_t optional_length, uint32_t total_length,
                                       uint64_t context)
{
    clear_error();
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    h->context = context;
    if (!net_on()) {
        pthread_mutex_lock(&g_lock);
        h->protocol_frozen = 1;
        pthread_mutex_unlock(&g_lock);
        fprintf(stderr, "[WINHTTP] SendRequest(%s %s://%s:%u%s, %s): no network transport; failing as offline\n",
                h->verb, h->secure ? "https" : "http", h->host, h->port, h->object, h->async ? "async" : "sync");
        if (!h->async) {
            h->state = STATE_FAILED;
            release(h);
            return fail(BEER_ERROR_WINHTTP_NAME_NOT_RESOLVED);
        }
        /* Asynchronous: the call is accepted and the outcome arrives through the callback on another thread,
         * as Windows reports name resolution failures. The reference taken above belongs to that work. */
        h->state = STATE_SENDING;
        if (!g_start_worker || !g_start_worker(deliver_send_error, h)) {
            h->state = STATE_FAILED;
            release(h);
            return fail(BEER_ERROR_WINHTTP_NAME_NOT_RESOLVED);
        }
        return 1;
    }
    if (h->sent) { release(h); return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE); }
    if (headers && headers_length) {
        size_t text_len = 0;
        char *text = narrow_headers(headers, headers_length, &text_len);
        pthread_mutex_lock(&g_lock);
        const uint32_t error = text ? add_headers(h, text, text_len, 0x20000000u) : 8;
        pthread_mutex_unlock(&g_lock);
        free(text);
        if (error) { release(h); return fail(error); }
    }
    if (optional_length && !optional) { release(h); return fail(ERROR_INVALID_PARAMETER); }
    h->body_expected = total_length > optional_length ? total_length : optional_length;
    if (optional_length && !append((char **)&h->body, &h->body_len, optional, optional_length)) { release(h); return fail(8); }
    pthread_mutex_lock(&g_lock);
    h->protocol_frozen = 1;
    h->sent = 1;
    pthread_mutex_unlock(&g_lock);
    h->state = STATE_SENDING;
    if (!h->async) { release(h); return 1; }
    return queue_completion(h, STATUS_SENDREQUEST_COMPLETE, 0, NULL);
}

int BEER_MSABI beer_WinHttpWriteData(void *request, const void *buffer, uint32_t length, uint32_t *written)
{
    clear_error();
    if (written) *written = 0;
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    if (!net_on() || !h->sent || h->responded) {
        fprintf(stderr, "[WINHTTP] WriteData(%p): no request being sent\n", request);
        release(h);
        return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    }
    if ((!buffer && length) || !append((char **)&h->body, &h->body_len, buffer, length)) { release(h); return fail(ERROR_INVALID_PARAMETER); }
    if (!h->async) { if (written) *written = length; release(h); return 1; }
    return queue_completion(h, STATUS_WRITE_COMPLETE, length, NULL);
}

int BEER_MSABI beer_WinHttpReceiveResponse(void *request, void *reserved)
{
    clear_error();
    (void)reserved;
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    if (!net_on() || !h->sent || h->responded) {
        fprintf(stderr, "[WINHTTP] ReceiveResponse(%p): no request was sent\n", request);
        release(h);
        return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    }
    if (h->async) return queue_completion(h, 0, 0, NULL);
    const uint32_t error = perform(h);
    release(h);
    return error ? fail(error) : 1;
}

/* WINHTTP_QUERY_* header indexes with a fixed name. */
static const char *query_name(uint32_t level)
{
    static const char *const names[] = {
        "Mime-Version", "Content-Type", "Content-Transfer-Encoding", "Content-ID", "Content-Description",
        "Content-Length", "Content-Language", "Allow", "Public", "Date", "Expires", "Last-Modified", "Message-ID", "URI",
        "Derived-From", "Cost", "Link", "Pragma", NULL, NULL, NULL, NULL, NULL, "Connection", "Accept", "Accept-Charset",
        "Accept-Encoding", "Accept-Language", "Authorization", "Content-Encoding", "Forwarded", "From",
        "If-Modified-Since", "Location", "Orig-URI", "Referer", "Retry-After", "Server", "Title", "User-Agent",
        "WWW-Authenticate", "Proxy-Authenticate", "Accept-Ranges", "Set-Cookie", "Cookie", NULL, "Refresh",
        "Content-Disposition", "Age", "Cache-Control", "Content-Base", "Content-Location", "Content-MD5",
        "Content-Range", "ETag", "Host", "If-Match", "If-None-Match", "If-Range", "If-Unmodified-Since", "Max-Forwards",
        "Proxy-Authorization", "Range", "Transfer-Encoding", "Upgrade", "Vary", "Via", "Warning", "Expect",
        "Proxy-Connection", "Unless-Modified-Since",
    };
    return level < sizeof(names) / sizeof(*names) ? names[level] : NULL;
}

/* Writes text as UTF-16 with WinHTTP's size rules (bytes; the terminator counts only when the buffer is too small). */
static int put_wide(const char *text, size_t n, void *buffer, uint32_t *length)
{
    const uint32_t need = (uint32_t)(n + 1) * 2;
    if (!buffer || *length < need) { *length = need; return fail(ERROR_INSUFFICIENT_BUFFER); }
    uint16_t *out = buffer;
    for (size_t i = 0; i < n; ++i) out[i] = (uint8_t)text[i];
    out[n] = 0;
    *length = (uint32_t)n * 2;
    return 1;
}

/* HTTP dates are UTC. curl_getdate accepts RFC 1123, RFC 850 and asctime, but can normalize invalid calendar
 * dates (e.g. February 30). Check the parsed fields against UTC before publishing the Win32 WORD[8] layout. */
static int put_systemtime(const char *value, size_t n, void *buffer, uint32_t *length)
{
    char date[128], weekday[10], month[4];
    unsigned year, day, hour, minute, second;
    int used = 0;
    if (n >= sizeof(date) || !net_on() || !C.getdate) return fail(ERROR_WINHTTP_INVALID_HEADER);
    memcpy(date, value, n);
    date[n] = 0;
    if (sscanf(date, "%9[A-Za-z], %2u %3[A-Za-z] %4u %2u:%2u:%2u GMT %n",
               weekday, &day, month, &year, &hour, &minute, &second, &used) != 7 || !used) {
        used = 0;
        if (sscanf(date, "%9[A-Za-z], %2u-%3[A-Za-z]-%2u %2u:%2u:%2u GMT %n",
                   weekday, &day, month, &year, &hour, &minute, &second, &used) == 7 && used) {
            year += year >= 70 ? 1900 : 2000; /* curl_getdate's documented two-digit-year rule. */
        } else {
            used = 0;
            if (sscanf(date, "%9[A-Za-z] %3[A-Za-z] %2u %2u:%2u:%2u %4u %n",
                       weekday, month, &day, &hour, &minute, &second, &year, &used) != 7 || !used)
                return fail(ERROR_WINHTTP_INVALID_HEADER);
        }
    }
    static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    unsigned mon = 0;
    while (mon < 12 && strcasecmp(month, months[mon])) ++mon;
    const time_t epoch = C.getdate(date, NULL);
    struct tm utc;
    if ((size_t)used != n || mon == 12 || epoch == (time_t)-1 || !gmtime_r(&epoch, &utc) ||
        year != (unsigned)(utc.tm_year + 1900) || mon != (unsigned)utc.tm_mon || day != (unsigned)utc.tm_mday ||
        hour != (unsigned)utc.tm_hour || minute != (unsigned)utc.tm_min || second != (unsigned)utc.tm_sec)
        return fail(ERROR_WINHTTP_INVALID_HEADER);
    const uint16_t result[8] = { (uint16_t)year, (uint16_t)(mon + 1), (uint16_t)utc.tm_wday, (uint16_t)day,
                                 (uint16_t)hour, (uint16_t)minute, (uint16_t)second, 0 };
    if (!buffer || *length < sizeof(result)) {
        *length = sizeof(result);
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }
    memcpy(buffer, result, sizeof(result));
    *length = sizeof(result);
    return 1;
}

static int query_headers(void *request, uint32_t info_level, const uint16_t *name, void *buffer,
                         uint32_t *length, uint32_t *index)
{
    clear_error();
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    if (!length) { release(h); return fail(ERROR_INVALID_PARAMETER); }
    const uint32_t level = info_level & 0xffffu, modifiers = info_level & 0xffff0000u;
    const int number = (modifiers & 0x20000000u) != 0, request_headers = (modifiers & 0x80000000u) != 0;
    if (!h->responded && !request_headers) {
        fprintf(stderr, "[WINHTTP] QueryHeaders(%p): no response\n", request);
        release(h);
        return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    }
    const char *block = request_headers ? (h->req_headers ? h->req_headers : "") : (h->resp_headers ? h->resp_headers : "");
    int ok = 0;
    char text[64];
    const char *value = NULL;
    size_t value_len = 0;
    if (level == 19u || level == 20u || level == 18u) {        /* STATUS_CODE, STATUS_TEXT, VERSION */
        const char *line_end = strstr(block, "\r\n");
        const size_t line_len = line_end ? (size_t)(line_end - block) : strlen(block);
        const char *sp1 = memchr(block, ' ', line_len);
        if (level == 19u) { snprintf(text, sizeof(text), "%ld", h->status); value = text; value_len = strlen(text); }
        else if (level == 18u) { value = block; value_len = sp1 ? (size_t)(sp1 - block) : line_len; }
        else {
            const char *sp2 = sp1 ? memchr(sp1 + 1, ' ', line_len - (size_t)(sp1 + 1 - block)) : NULL;
            value = sp2 ? sp2 + 1 : "";
            value_len = sp2 ? line_len - (size_t)(value - block) : 0;
        }
        if (number && level == 19u) {
            if (!buffer || *length < 4) { *length = 4; ok = fail(ERROR_INSUFFICIENT_BUFFER); }
            else { uint32_t v = (uint32_t)h->status; memcpy(buffer, &v, 4); *length = 4; ok = 1; }
            release(h);
            return ok;
        }
    } else if (level == 22u || level == 21u) {                 /* RAW_HEADERS_CRLF, RAW_HEADERS (NUL separated) */
        size_t n = strlen(block);
        char *copy = malloc(n + 1);
        if (!copy) { release(h); return fail(8); }
        memcpy(copy, block, n + 1);
        if (level == 21u) {
            size_t w = 0;
            for (size_t i = 0; i < n; ++i) {
                if (copy[i] == '\r' && i + 1 < n && copy[i + 1] == '\n') { copy[w++] = 0; ++i; }
                else copy[w++] = copy[i];
            }
            n = w;
        }
        ok = put_wide(copy, n, buffer, length);
        free(copy);
        release(h);
        return ok;
    } else {
        char wanted[128];
        const char *header = NULL;
        if (level == 0xffffu) { narrow(name, wanted, sizeof(wanted)); header = wanted; }
        else header = query_name(level);
        if (!header || !*header) { release(h); return fail(ERROR_WINHTTP_HEADER_NOT_FOUND); }
        const size_t header_len = strlen(header);
        uint32_t skip = index ? *index : 0;
        const char *line = strstr(block, "\r\n");
        line = line ? line + 2 : block + strlen(block);       /* past the status line */
        if (request_headers) line = block;
        while (*line) {
            const char *end = strstr(line, "\r\n");
            if (!end) end = line + strlen(line);
            if (name_matches(line, header, header_len)) {
                if (!skip) {
                    value = line + header_len + 1;
                    while (value < end && (*value == ' ' || *value == '\t')) ++value;
                    value_len = (size_t)(end - value);
                    break;
                }
                --skip;
            }
            line = *end ? end + 2 : end;
        }
        if (!value) { release(h); return fail(ERROR_WINHTTP_HEADER_NOT_FOUND); }
        if (number) {
            char digits[32];
            const size_t n = value_len < sizeof(digits) - 1 ? value_len : sizeof(digits) - 1;
            memcpy(digits, value, n); digits[n] = 0;
            const unsigned long long v = strtoull(digits, NULL, 10);
            const uint32_t size = (modifiers & 0x08000000u) ? 8 : 4;
            if (!buffer || *length < size) { *length = size; ok = fail(ERROR_INSUFFICIENT_BUFFER); }
            else { memcpy(buffer, &v, size); *length = size; ok = 1; if (index) ++*index; }
            release(h);
            return ok;
        }
    }
    ok = modifiers & 0x40000000u ? put_systemtime(value, value_len, buffer, length) :
                                  put_wide(value, value_len, buffer, length);
    if (ok && index) ++*index;
    release(h);
    return ok;
}

/* Cached BEER_WINHTTP_RESPONSE_TRACE=1: query metadata and allowlisted response
 * header metadata only, never values, URLs or buffer contents. */
static int response_trace(void)
{
    static atomic_int enabled = -1;
    int on = atomic_load_explicit(&enabled, memory_order_relaxed);
    if (on < 0) {
        const char *value = getenv("BEER_WINHTTP_RESPONSE_TRACE");
        on = value && !strcmp(value, "1");
        atomic_store_explicit(&enabled, on, memory_order_relaxed);
    }
    return on;
}

int BEER_MSABI beer_WinHttpQueryHeaders(void *request, uint32_t info_level, const uint16_t *name, void *buffer,
                                        uint32_t *length, uint32_t *index)
{
    const int success = query_headers(request, info_level, name, buffer, length, index);
    const uint32_t error = g_trace_error;
    if (response_trace())
        fprintf(stderr, "[WINHTTP-QUERY] handle=%p info=0x%x success=%d error=%u outputBytes=%u output_present=%d\n",
                request, info_level, success, error, length ? *length : 0, buffer != NULL);
    return success;
}

int BEER_MSABI beer_WinHttpQueryDataAvailable(void *request, uint32_t *available)
{
    clear_error();
    if (available) *available = 0;
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    if (!h->responded) {
        fprintf(stderr, "[WINHTTP] QueryDataAvailable(%p): no response\n", request);
        release(h);
        return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    }
    const size_t left = h->resp_len - h->resp_off;
    const uint32_t n = left > 0x7fffffffu ? 0x7fffffffu : (uint32_t)left;
    if (!h->async) { if (available) *available = n; release(h); return 1; }
    if (available) *available = n;
    return queue_completion(h, STATUS_DATA_AVAILABLE, n, NULL);
}

int BEER_MSABI beer_WinHttpReadData(void *request, void *buffer, uint32_t length, uint32_t *read)
{
    clear_error();
    if (read) *read = 0;
    Handle *h = acquire(request, 1u << TYPE_REQUEST);
    if (!h) return 0;
    if (!h->responded) {
        fprintf(stderr, "[WINHTTP] ReadData(%p): no response\n", request);
        release(h);
        return fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    }
    if (!buffer && length) { release(h); return fail(ERROR_INVALID_PARAMETER); }
    pthread_mutex_lock(&g_lock);
    const size_t left = h->resp_len - h->resp_off;
    const uint32_t n = left < length ? (uint32_t)left : length;
    if (n) memcpy(buffer, h->resp_body + h->resp_off, n);
    h->resp_off += n;
    pthread_mutex_unlock(&g_lock);
    if (!h->async) { if (read) *read = n; release(h); return 1; }
    if (read) *read = n;
    return queue_completion(h, STATUS_READ_COMPLETE, n, buffer);
}

int BEER_MSABI beer_WinHttpCloseHandle(void *handle)
{
    clear_error();
    pthread_mutex_lock(&g_lock);
    Handle *h = NULL;
    for (Handle *it = g_handles; it; it = it->next)
        if (it == handle && !it->closed) { h = it; break; }
    if (h) h->closed = 1;
    pthread_mutex_unlock(&g_lock);
    if (!h) return fail(ERROR_INVALID_HANDLE);
    fprintf(stderr, "[WINHTTP] CloseHandle(%p)  from 0x%llx\n", handle, caller());
    release(h);
    return 1;
}

int BEER_MSABI beer_WinHttpGetIEProxyConfigForCurrentUser(void *config)
{
    clear_error();
    /* WINHTTP_CURRENT_USER_IE_PROXY_CONFIG: no automatic detection, no script, no proxy. */
    if (!config) return fail(ERROR_INVALID_PARAMETER);
    memset(config, 0, 32);
    return 1;
}

int BEER_MSABI beer_WinHttpGetDefaultProxyConfiguration(void *info)
{
    clear_error();
    /* WINHTTP_PROXY_INFO: WINHTTP_ACCESS_TYPE_NO_PROXY. */
    if (!info) return fail(ERROR_INVALID_PARAMETER);
    memset(info, 0, 24);
    *(uint32_t *)info = 1;
    return 1;
}

int BEER_MSABI beer_WinHttpGetProxyForUrl(void *session, const uint16_t *url, void *options, void *info)
{
    clear_error();
    (void)url; (void)options; (void)info;
    Handle *h = acquire(session, 1u << TYPE_SESSION);
    if (!h) return 0;
    release(h);
    return fail(ERROR_WINHTTP_AUTODETECTION_FAILED);
}

int BEER_MSABI beer_WinHttpDetectAutoProxyConfigUrl(uint32_t flags, uint16_t **url)
{
    clear_error();
    (void)flags;
    if (url) *url = NULL;
    return fail(ERROR_WINHTTP_AUTODETECTION_FAILED);
}

/* ---- WebSocket (WinHttpWebSocket*) ---------------------------------------------------------------------------
 * Over the libcurl connection kept from the upgrade. Asynchronous handles complete each operation on a worker
 * thread with the documented notifications: READ_COMPLETE / WRITE_COMPLETE (WINHTTP_WEB_SOCKET_STATUS),
 * CLOSE_COMPLETE, SHUTDOWN_COMPLETE, or REQUEST_ERROR (WINHTTP_WEB_SOCKET_ASYNC_RESULT). Pings are answered by
 * libcurl. Payloads are never logged. */
#define STATUS_CLOSE_COMPLETE 0x02000000u
#define STATUS_SHUTDOWN_COMPLETE 0x04000000u
#define ERROR_INVALID_OPERATION 4317u
#define ERROR_WINHTTP_OPERATION_CANCELLED 12017u
enum { WS_BINARY_MESSAGE = 0, WS_BINARY_FRAGMENT = 1, WS_UTF8_MESSAGE = 2, WS_UTF8_FRAGMENT = 3, WS_CLOSE = 4 };
enum { WS_OP_SEND = 0, WS_OP_RECEIVE = 1, WS_OP_CLOSE = 2, WS_OP_SHUTDOWN = 3 };

static void ws_cleanup(CURL *curl) { if (C.easy_cleanup) C.easy_cleanup(curl); }

/* BEER_WINHTTP_WS_TRACE=1: one line per WebSocket operation (sizes and types only, never payloads). */
static int ws_trace(void)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_WINHTTP_WS_TRACE") && !strcmp(getenv("BEER_WINHTTP_WS_TRACE"), "1");
    return on;
}

static int ws_socket(Handle *h)
{
    curl_socket_t fd = CURL_SOCKET_BAD;
    if (C.easy_getinfo(h->ws_curl, CURLINFO_ACTIVESOCKET, &fd) != CURLE_OK) return -1;
    return (int)fd;
}

/* Waits up to 200 ms for the socket; the caller re-checks for a closed handle in between. */
static void ws_wait(Handle *h, short events)
{
    struct pollfd p = { ws_socket(h), events, 0 };
    if (p.fd >= 0) poll(&p, 1, 200);
}

/* Sends one frame (or a fragment: more of the message follows); 0 or a WinHTTP error. */
static uint32_t ws_send_frame(Handle *h, const void *buffer, size_t length, unsigned flags)
{
    /* libcurl: advance by *sent after every call; CURLE_AGAIN -> wait until writable and retry the rest. */
    size_t off = 0;
    for (;;) {
        size_t n = 0;
        pthread_mutex_lock(&h->ws_io);
        const CURLcode rc = C.ws_send(h->ws_curl, (const char *)buffer + off, length - off, &n, 0, flags);
        pthread_mutex_unlock(&h->ws_io);
        off += n;
        if (rc == CURLE_OK) { if (off >= length) return 0; continue; }
        if (rc == CURLE_AGAIN) {
            if (h->closed) return ERROR_WINHTTP_OPERATION_CANCELLED;
            ws_wait(h, POLLOUT);
            continue;
        }
        fprintf(stderr, "[WINHTTP] WebSocket send failed: %s\n", C.easy_strerror(rc));
        return ERROR_WINHTTP_CONNECTION_ERROR;
    }
}

static uint32_t ws_send_close(Handle *h, uint16_t status, const void *reason, uint32_t length)
{
    if (h->ws_close_sent) return 0;
    uint8_t payload[125];
    size_t n = 0;
    if (status && status != 1005) {             /* 1005: no status code in the frame */
        payload[0] = (uint8_t)(status >> 8);
        payload[1] = (uint8_t)status;
        if (length) memcpy(payload + 2, reason, length);
        n = 2 + length;
    }
    h->ws_close_sent = 1;
    return ws_send_frame(h, payload, n, CURLWS_CLOSE);
}

/* Receives the next data frame (or part of it) into buffer; pings and pongs are skipped. */
static uint32_t ws_receive(Handle *h, void *buffer, uint32_t length, uint32_t *read, uint32_t *type)
{
    *read = 0;
    *type = WS_BINARY_MESSAGE;
    for (;;) {
        if (h->closed) return ERROR_WINHTTP_OPERATION_CANCELLED;
        size_t n = 0;
        const struct curl_ws_frame *meta = NULL;
        uint8_t scratch[125];
        pthread_mutex_lock(&h->ws_io);
        CURLcode rc = C.ws_recv(h->ws_curl, length ? buffer : scratch, length ? length : sizeof(scratch), &n, &meta);
        int flags = meta ? meta->flags : 0;
        curl_off_t left = meta ? meta->bytesleft : 0;
        if (rc == CURLE_OK && (flags & CURLWS_CLOSE)) {
            /* The close payload (status + reason) may have landed in a short application buffer: gather it. */
            uint8_t close[125];
            size_t got = n < sizeof(close) ? n : sizeof(close);
            memcpy(close, length ? buffer : scratch, got);
            while (left > 0 && got < sizeof(close)) {
                size_t more = 0;
                rc = C.ws_recv(h->ws_curl, close + got, sizeof(close) - got, &more, &meta);
                if (rc == CURLE_AGAIN) continue;
                if (rc != CURLE_OK) break;
                got += more;
                left = meta ? meta->bytesleft : 0;
            }
            rc = CURLE_OK;
            h->ws_close_received = 1;
            h->ws_close_status = got >= 2 ? (uint16_t)(close[0] << 8 | close[1]) : 1005;
            h->ws_close_reason_len = got > 2 ? (uint32_t)(got - 2) : 0;
            if (h->ws_close_reason_len > sizeof(h->ws_close_reason)) h->ws_close_reason_len = sizeof(h->ws_close_reason);
            memcpy(h->ws_close_reason, close + 2, h->ws_close_reason_len);
        }
        pthread_mutex_unlock(&h->ws_io);
        if (rc == CURLE_AGAIN) { ws_wait(h, POLLIN); continue; }
        if (rc != CURLE_OK) {
            fprintf(stderr, "[WINHTTP] WebSocket receive failed: %s\n", C.easy_strerror(rc));
            return ERROR_WINHTTP_CONNECTION_ERROR;
        }
        if (flags & CURLWS_CLOSE) {
            fprintf(stderr, "[WINHTTP] WebSocket %p: server closed (%u)\n", (void *)h, h->ws_close_status);
            *type = WS_CLOSE;
            return 0;
        }
        if (flags & (CURLWS_PING | CURLWS_PONG)) continue;
        if (!length && n) continue;                  /* cannot happen: Windows requires a buffer */
        const int fragment = left > 0 || (flags & CURLWS_CONT);
        *type = (flags & CURLWS_TEXT) ? (fragment ? WS_UTF8_FRAGMENT : WS_UTF8_MESSAGE)
                                      : (fragment ? WS_BINARY_FRAGMENT : WS_BINARY_MESSAGE);
        *read = (uint32_t)n;
        return 0;
    }
}

typedef struct {
    Handle *h;
    int op;
    uint32_t type;
    void *buffer;
    uint32_t length;
    uint16_t status;
    uint8_t reason[123];
} WsWork;

static void ws_notify_error(Handle *h, int op, uint32_t error)
{
    struct { uint64_t result; uint32_t error; uint32_t pad; uint32_t operation; uint32_t pad2; } r = { 0, error, 0, (uint32_t)op, 0 };
    if (!h->closed) notify(h, BEER_WINHTTP_STATUS_REQUEST_ERROR, &r, sizeof(r));
}

static uint32_t ws_close_and_drain(Handle *h, uint16_t status, const void *reason, uint32_t length)
{
    uint32_t error = ws_send_close(h, status, reason, length);
    while (!error && !h->ws_close_received) {      /* WinHttpWebSocketClose waits for the server's close frame */
        uint8_t discard[4096];
        uint32_t n, type;
        error = ws_receive(h, discard, sizeof(discard), &n, &type);
    }
    return error;
}

static void *ws_run(void *opaque)
{
    WsWork *w = opaque;
    Handle *h = w->h;
    struct { uint32_t bytes; uint32_t type; } st = { 0, 0 };
    uint32_t error = 0;
    switch (w->op) {
    case WS_OP_SEND: {
        const unsigned flags = (w->type == WS_UTF8_MESSAGE || w->type == WS_UTF8_FRAGMENT ? CURLWS_TEXT : CURLWS_BINARY) |
                               (w->type == WS_BINARY_FRAGMENT || w->type == WS_UTF8_FRAGMENT ? CURLWS_CONT : 0);
        error = ws_send_frame(h, w->buffer, w->length, flags);
        if (ws_trace()) fprintf(stderr, "[WINHTTP] ws %p send type %u, %u bytes -> %u\n", (void *)h, w->type, w->length, error);
        st.bytes = w->length; st.type = w->type;
        if (!error && !h->closed) notify(h, STATUS_WRITE_COMPLETE, &st, sizeof(st));
        break;
    }
    case WS_OP_RECEIVE:
        error = ws_receive(h, w->buffer, w->length, &st.bytes, &st.type);
        if (ws_trace()) fprintf(stderr, "[WINHTTP] ws %p receive (buffer %u) -> type %u, %u bytes, error %u\n", (void *)h,
                                w->length, st.type, st.bytes, error);
        if (!error && !h->closed) notify(h, STATUS_READ_COMPLETE, &st, sizeof(st));
        break;
    case WS_OP_CLOSE:
        error = ws_close_and_drain(h, w->status, w->reason, w->length);
        if (!error && !h->closed) notify(h, STATUS_CLOSE_COMPLETE, NULL, 0);
        break;
    case WS_OP_SHUTDOWN:
        error = ws_send_close(h, w->status, w->reason, w->length);
        if (!error && !h->closed) notify(h, STATUS_SHUTDOWN_COMPLETE, NULL, 0);
        break;
    }
    if (error && error != ERROR_WINHTTP_OPERATION_CANCELLED) ws_notify_error(h, w->op, error);
    free(w);
    release(h);
    return NULL;
}

/* Runs a WebSocket operation inline (synchronous handle) or on a worker; returns the Win32 error of the call. */
static uint32_t ws_start(Handle *h, WsWork *w)
{
    if (!h->async) {
        uint32_t error = 0, n = 0, type = 0;
        switch (w->op) {
        case WS_OP_SEND: {
            const unsigned flags = (w->type == WS_UTF8_MESSAGE || w->type == WS_UTF8_FRAGMENT ? CURLWS_TEXT : CURLWS_BINARY) |
                                   (w->type == WS_BINARY_FRAGMENT || w->type == WS_UTF8_FRAGMENT ? CURLWS_CONT : 0);
            error = ws_send_frame(h, w->buffer, w->length, flags);
            break;
        }
        case WS_OP_CLOSE: error = ws_close_and_drain(h, w->status, w->reason, w->length); break;
        case WS_OP_SHUTDOWN: error = ws_send_close(h, w->status, w->reason, w->length); break;
        default: (void)n; (void)type; break;
        }
        free(w);
        release(h);
        return error;
    }
    if (!g_start_worker || !g_start_worker(ws_run, w)) { free(w); release(h); return 8; }
    return 0;
}

void *BEER_MSABI beer_WinHttpWebSocketCompleteUpgrade(void *request, uint64_t context)
{
    clear_error();
    Handle *r = acquire(request, 1u << TYPE_REQUEST);
    if (!r) return NULL;
    if (!r->ws_curl || r->status != 101) {
        fprintf(stderr, "[WINHTTP] WebSocketCompleteUpgrade(%p): no WebSocket upgrade on this request\n", request);
        release(r);
        fail(BEER_ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
        return NULL;
    }
    Handle *h = create(TYPE_WEBSOCKET, r);
    if (!h) { release(r); return NULL; }
    pthread_mutex_init(&h->ws_io, NULL);
    /* The request handle may be closed right away (and gets its HANDLE_CLOSING then): the WebSocket hangs off the
     * connection, like on Windows. */
    pthread_mutex_lock(&g_lock);
    h->ws_curl = r->ws_curl;
    r->ws_curl = NULL;
    h->parent = r->parent;
    ++r->parent->refs;
    --r->refs;                       /* the reference create() took for the WebSocket; acquire's is still held */
    pthread_mutex_unlock(&g_lock);
    h->context = context;
    memcpy(h->verb, r->verb, sizeof(h->verb));
    memcpy(h->object, r->object, sizeof(h->object));
    release(r);
    void *value = h;
    notify(h, BEER_WINHTTP_STATUS_HANDLE_CREATED, &value, sizeof(value));
    fprintf(stderr, "[WINHTTP] WebSocketCompleteUpgrade(%p) -> %p (%s%s)\n", request, (void *)h, h->host, h->object);
    return h;
}

uint32_t BEER_MSABI beer_WinHttpWebSocketSend(void *socket, uint32_t type, void *buffer, uint32_t length)
{
    Handle *h = acquire(socket, 1u << TYPE_WEBSOCKET);
    if (!h) return ERROR_INVALID_HANDLE;
    if (type > WS_UTF8_FRAGMENT || (length && !buffer)) { release(h); return ERROR_INVALID_PARAMETER; }
    if (h->ws_close_sent) { release(h); return ERROR_INVALID_OPERATION; }
    WsWork *w = calloc(1, sizeof(*w));
    if (!w) { release(h); return 8; }
    w->h = h; w->op = WS_OP_SEND; w->type = type; w->buffer = buffer; w->length = length;
    return ws_start(h, w);
}

uint32_t BEER_MSABI beer_WinHttpWebSocketReceive(void *socket, void *buffer, uint32_t length, uint32_t *read, uint32_t *type)
{
    Handle *h = acquire(socket, 1u << TYPE_WEBSOCKET);
    if (!h) return ERROR_INVALID_HANDLE;
    if (!buffer || !length) { release(h); return ERROR_INVALID_PARAMETER; }
    if (h->ws_close_received) { release(h); return ERROR_INVALID_OPERATION; }
    if (!h->async) {
        uint32_t n = 0, t = 0;
        const uint32_t error = ws_receive(h, buffer, length, &n, &t);
        if (!error) { if (read) *read = n; if (type) *type = t; }
        release(h);
        return error;
    }
    WsWork *w = calloc(1, sizeof(*w));
    if (!w) { release(h); return 8; }
    w->h = h; w->op = WS_OP_RECEIVE; w->buffer = buffer; w->length = length;
    return ws_start(h, w);
}

static uint32_t ws_close_call(void *socket, uint16_t status, const void *reason, uint32_t length, int op)
{
    Handle *h = acquire(socket, 1u << TYPE_WEBSOCKET);
    if (!h) return ERROR_INVALID_HANDLE;
    if (length > 123 || (length && !reason) || (length && (!status || status == 1005))) { release(h); return ERROR_INVALID_PARAMETER; }
    WsWork *w = calloc(1, sizeof(*w));
    if (!w) { release(h); return 8; }
    w->h = h; w->op = op; w->status = status; w->length = length;
    if (length) memcpy(w->reason, reason, length);
    fprintf(stderr, "[WINHTTP] WebSocket%s(%p, %u)\n", op == WS_OP_CLOSE ? "Close" : "Shutdown", socket, status);
    return ws_start(h, w);
}

uint32_t BEER_MSABI beer_WinHttpWebSocketClose(void *socket, uint16_t status, void *reason, uint32_t length)
{
    return ws_close_call(socket, status, reason, length, WS_OP_CLOSE);
}

uint32_t BEER_MSABI beer_WinHttpWebSocketShutdown(void *socket, uint16_t status, void *reason, uint32_t length)
{
    return ws_close_call(socket, status, reason, length, WS_OP_SHUTDOWN);
}

uint32_t BEER_MSABI beer_WinHttpWebSocketQueryCloseStatus(void *socket, uint16_t *status, void *reason, uint32_t length,
                                                          uint32_t *consumed)
{
    Handle *h = acquire(socket, 1u << TYPE_WEBSOCKET);
    if (!h) return ERROR_INVALID_HANDLE;
    if (!status || !consumed || (length && !reason)) { release(h); return ERROR_INVALID_PARAMETER; }
    if (!h->ws_close_received) { release(h); return ERROR_INVALID_OPERATION; }
    *status = h->ws_close_status;
    *consumed = h->ws_close_reason_len;
    const uint32_t error = length < h->ws_close_reason_len ? ERROR_INSUFFICIENT_BUFFER : 0;
    if (!error && h->ws_close_reason_len) memcpy(reason, h->ws_close_reason, h->ws_close_reason_len);
    release(h);
    return error;
}

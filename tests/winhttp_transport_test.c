/* WinHTTP transport contract: offline by default; with BEER_WINHTTP_NETWORK=1 real requests against a local server,
 * synchronous and asynchronous (status callback sequence), request headers, body via SendRequest + WriteData,
 * QueryHeaders (status number, custom header, raw headers, missing header), ReadData until empty.
 * Build: make test-winhttp-transport */
#include "../platform/win32_winhttp.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Thread_local uint32_t g_error;
static void set_error(uint32_t e) { g_error = e; }
static int start_worker(void *(*fn)(void *), void *arg)
{
    pthread_t t;
    if (pthread_create(&t, NULL, fn, arg)) return 0;
    pthread_detach(t);
    return 1;
}

static int g_port;
static const char trace_unauthorized[] =
    "HTTP/1.1 401 synthetic-reason-secret\r\n"
    "wWw-AuThEnTiCaTe: bEaReR synthetic-challenge-secret\r\n"
    "WWW-Authenticate: Basic synthetic-basic-secret\r\n"
    "WWW-Authenticate: Digest synthetic-digest-secret\r\n"
    "WWW-Authenticate: Negotiate synthetic-negotiate-secret\r\n"
    "WWW-Authenticate: NTLM synthetic-ntlm-secret\r\n"
    "WWW-Authenticate: Bearer-synthetic-token-secret opaque\r\n"
    "WWW-Authenticate: Bearer,synthetic-comma-secret\r\n"
    "sEt-CoOkIe: synthetic-cookie-secret=synthetic-value-secret; HttpOnly\r\n"
    "Content-Length: 0\r\nContent-Encoding: identity\r\n"
    "X-synthetic-name-secret: synthetic-header-secret\r\nConnection: close\r\n\r\n";
static const char trace_redirect[] =
    "HTTP/1.1 100 synthetic-interim-secret\r\nX-synthetic-interim-name-secret: hidden\r\n\r\n"
    "HTTP/1.1 302 synthetic-redirect-reason-secret\r\n"
    "Location: /trace-final?synthetic-location-secret\r\n"
    "Set-Cookie: synthetic-redirect-cookie-secret=hidden\r\n"
    "Content-Length: 10\r\nConnection: close\r\n\r\ndiscard-me";
static const char trace_final[] =
    "HTTP/1.1 200 synthetic-final-reason-secret\r\n"
    "Content-Length: 22\r\nConnection: close\r\n\r\nsynthetic-body-secret!";

static void *serve(void *opaque)
{
    const int listener = (int)(intptr_t)opaque;
    for (;;) {
        const int c = accept(listener, NULL, NULL);
        if (c < 0) return NULL;
        char req[65536] = { 0 };
        size_t got = 0;
        char *end = NULL;
        while (got < sizeof(req) - 1) {
            const ssize_t n = read(c, req + got, sizeof(req) - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            req[got] = 0;
            if ((end = strstr(req, "\r\n\r\n"))) {
                const char *cl = strcasestr(req, "\r\nContent-Length:");
                const size_t want = cl && cl < end ? strtoul(cl + 17, NULL, 10) : 0;
                if (got >= (size_t)(end + 4 - req) + want) break;
            }
        }
        const char *special = !strncmp(req, "GET /trace-401 ", 15) ? trace_unauthorized :
                              !strncmp(req, "GET /trace-redirect ", 20) ? trace_redirect :
                              !strncmp(req, "GET /trace-final?", 17) ? trace_final : NULL;
        if (special) {
            /* Cookie transport is independent of diagnostics; authentication remains unchanged. */
            assert(!strcasestr(req, "\r\nAuthorization:"));
            if (special == trace_unauthorized) assert(!strcasestr(req, "\r\nCookie:"));
            else {
                assert(strstr(req, "synthetic-cookie-secret=synthetic-value-secret"));
                if (special == trace_final) assert(strstr(req, "synthetic-redirect-cookie-secret=hidden"));
            }
            size_t sent = 0, reply_len = strlen(special);
            while (sent < reply_len) {
                const ssize_t written = write(c, special + sent, reply_len - sent);
                assert(written > 0);
                sent += (size_t)written;
            }
            close(c);
            continue;
        }
        if (!strncmp(req, "GET /cookie", 11) || !strncmp(req, "GET /scoped", 11)) {
            char path[128] = "", cookies[2048] = "";
            sscanf(req, "GET %127s", path);
            const char *cookie = strcasestr(req, "\r\nCookie:");
            if (cookie) {
                cookie += 9;
                while (*cookie == ' ' || *cookie == '\t') ++cookie;
                const size_t n = strcspn(cookie, "\r\n");
                assert(n < sizeof(cookies));
                memcpy(cookies, cookie, n);
                /* Combination must be one header, not a hidden second Cookie line. */
                assert(!strcasestr(cookie + n, "\r\nCookie:"));
            }
            const char *set = !strcmp(path, "/cookie-seed") ?
                "Set-Cookie: root=synthetic-root; Path=/; HttpOnly\r\n"
                "Set-Cookie: scoped=synthetic-path; Path=/scoped\r\n"
                "Set-Cookie: defaultpath=synthetic-default\r\n"
                "Set-Cookie: rejected=synthetic-domain; Domain=example.invalid; Path=/\r\n"
                "Set-Cookie: expired=synthetic-expired; Expires=Sun, 06 Nov 1994 08:49:37 GMT; Path=/\r\n"
                "Set-Cookie: persistent=synthetic-memory; Max-Age=3600; Path=/\r\n" :
                !strcmp(path, "/cookie/nested-seed") ? "Set-Cookie: nested=synthetic-nested\r\n" :
                !strcmp(path, "/cookie-delete") ? "Set-Cookie: root=synthetic-deleted; Max-Age=0; Path=/\r\n" :
                !strcmp(path, "/cookie-disabled") ? "Set-Cookie: blocked=synthetic-disabled; Path=/\r\n" :
                !strcmp(path, "/cookie-secure") ? "Set-Cookie: secure=synthetic-secure; Secure; Path=/\r\n" :
                !strcmp(path, "/cookie-redirect") ?
                "Set-Cookie: hop=synthetic-hop; Path=/\r\nLocation: /cookie-echo\r\n" :
                !strcmp(path, "/cookie-parallel-a") ? "Set-Cookie: parallel_a=synthetic-a; Path=/\r\n" :
                !strcmp(path, "/cookie-parallel-b") ? "Set-Cookie: parallel_b=synthetic-b; Path=/\r\n" : "";
            char reply[4096];
            const int n = snprintf(reply, sizeof(reply),
                "HTTP/1.1 %s\r\n%sX-Seen-Cookie: %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                !strcmp(path, "/cookie-redirect") ? "302 Found" : "200 OK", set, cookies);
            assert(n > 0 && n < (int)sizeof(reply));
            size_t sent = 0;
            while (sent < (size_t)n) {
                const ssize_t written = write(c, reply + sent, (size_t)n - sent);
                assert(written > 0);
                sent += (size_t)written;
            }
            close(c);
            continue;
        }
        char method[16] = "", token[64] = "-", agent[64] = "-", accept_types[256] = "<absent>";
        char request_path[2048], version[16] = "";
        assert(sscanf(req, "%15s %2047s %15s", method, request_path, version) == 3);
        const char *t = strcasestr(req, "\r\nX-Token: ");
        if (t) sscanf(t + 11, "%63[^\r]", token);
        const char *a = strcasestr(req, "\r\nUser-Agent: ");
        if (a) sscanf(a + 14, "%63[^\r]", agent);
        const char *accept_header = strcasestr(req, "\r\nAccept:");
        if (accept_header && end && accept_header < end) {
            accept_header += strlen("\r\nAccept:");
            while (*accept_header == ' ' || *accept_header == '\t') ++accept_header;
            const size_t n = strcspn(accept_header, "\r\n");
            assert(n < sizeof(accept_types));
            memcpy(accept_types, accept_header, n);
            accept_types[n] = 0;
            assert(!strcasestr(accept_header + n, "\r\nAccept:"));
        }
        const char *padding = strcasestr(req, "\r\nX-Padding: ");
        padding = padding ? padding + strlen("\r\nX-Padding: ") : "";
        const size_t padding_len = strcspn(padding, "\r\n");
        const char *body = end ? end + 4 : "";
        const size_t body_len = end ? got - (size_t)(body - req) : 0;
        char reply[100000];
        const char *payload = body_len ? body : "hello from beer";
        const size_t payload_len = body_len ? body_len : strlen(payload);
        const int n = snprintf(reply, sizeof(reply),
                               "HTTP/1.1 201 Created Here\r\nContent-Type: text/plain\r\nX-Method: %s\r\nX-Seen-Token: %s\r\n"
                               "X-Agent: %s\r\nX-Seen-Accept: %s\r\nX-Seen-Padding: %.*s\r\nX-Multi: one\r\nX-Multi: two\r\n"
                               "X-Seen-Version: %s\r\nDate: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
                               "Last-Modified: Sunday, 06-Nov-94 08:49:37 GMT\r\n"
                               "Expires: Sun Nov  6 08:49:37 1994\r\n"
                               "X-Date: Tue, 29 Feb 2000 23:59:58 GMT\r\n"
                               "X-Date: not a date\r\nX-Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
                               "X-Bad-Date: \r\nX-Bad-Date: nonsense\r\n"
                               "X-Bad-Date: Fri, 30 Feb 2024 08:49:37 GMT\r\n"
                               "X-Bad-Date: Thu, 29 Feb 1900 08:49:37 GMT\r\n"
                               "X-Bad-Date: Sun, 06 Nov 1994 24:49:37 GMT\r\n"
                               "X-Bad-Date: Sun, 06 Nov 1994 08:60:37 GMT\r\n"
                               "X-Bad-Date: Sun, 06 Nov 1994 08:49:60 GMT\r\n"
                               "X-Bad-Date: Sun, 06 Nov 1994 08:49:37 GMT junk\r\n"
                               "X-Bad-Date: Friday, 30-Feb-24 08:49:37 GMT\r\n"
                               "X-Bad-Date: Fri Feb 30 08:49:37 2024\r\n"
                               "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                               method, token, agent, accept_types, (int)padding_len, padding, version, payload_len);
        assert(n > 0 && (size_t)n + payload_len < sizeof(reply));
        memcpy(reply + n, payload, payload_len);
        size_t sent = 0, reply_len = (size_t)n + payload_len;
        while (sent < reply_len) {
            const ssize_t written = write(c, reply + sent, reply_len - sent);
            assert(written > 0);
            sent += (size_t)written;
        }
        close(c);
    }
}

static void wide(const char *s, uint16_t *out) { while ((*out++ = (uint8_t)*s++)) {} }
static void narrow_eq(const uint16_t *w, const char *s) { while (*s) assert(*w++ == (uint8_t)*s++); assert(*w == 0); }

static void add_text(void *r, const char *text, uint32_t flags)
{
    uint16_t headers[512];
    assert(strlen(text) < sizeof(headers) / sizeof(*headers));
    wide(text, headers);
    assert(beer_WinHttpAddRequestHeaders(r, headers, 0xffffffffu, flags));
}

static void query_eq(void *r, const char *header, uint32_t flags, uint32_t ordinal, const char *expected)
{
    uint16_t name[128];
    struct { uint16_t before, text[512], after; } out;
    memset(&out, 0xa5, sizeof(out));
    wide(header, name);
    uint32_t size = sizeof(out.text), index = ordinal;
    assert(beer_WinHttpQueryHeaders(r, 0xffffu | flags, name, out.text, &size, &index));
    assert(index == ordinal + 1 && size == strlen(expected) * 2);
    narrow_eq(out.text, expected);
    assert(out.before == 0xa5a5 && out.after == 0xa5a5);
    assert(out.text[strlen(expected) + 1] == 0xa5a5);
}

static void raw_eq(void *r, const char *expected)
{
    uint16_t out[2048];
    uint32_t size = sizeof(out);
    assert(beer_WinHttpQueryHeaders(r, 22u | 0x80000000u, NULL, out, &size, NULL));
    assert(size == strlen(expected) * 2);
    narrow_eq(out, expected);
}

static void systemtime_tests(void *r)
{
    const uint16_t expected[8] = { 1994, 11, 0, 6, 8, 49, 37, 0 };
    const uint16_t leap[8] = { 2000, 2, 2, 29, 23, 59, 58, 0 };
    struct { uint16_t before, words[8], after; } out, saved;
    uint16_t name[32];
    uint32_t size, index;
    const uint32_t flag = 0x40000000u;
    const char *tz = getenv("TZ");
    char *saved_tz = tz ? strdup(tz) : NULL;
    assert(!tz || saved_tz);
    for (int zone = 0; zone < 2; ++zone) {
        assert(!setenv("TZ", zone ? "EST5EDT,M3.2.0,M11.1.0" : "UTC0", 1));
        tzset();
        /* Fixed-name RFC 1123, RFC 850 and asctime conversions, exact 16-byte ABI and UTC under non-UTC TZ. */
        const uint32_t levels[] = { 9, 11, 10 };
        for (size_t i = 0; i < sizeof(levels) / sizeof(*levels); ++i) {
            memset(&out, 0xa5, sizeof(out));
            size = sizeof(out.words); index = 0;
            assert(beer_WinHttpQueryHeaders(r, levels[i] | flag, NULL, out.words, &size, &index));
            assert(!g_error && size == 16 && index == 1);
            assert(!memcmp(out.words, expected, 16) && out.before == 0xa5a5 && out.after == 0xa5a5);
        }
        wide("X-Date", name);
        memset(&out, 0xa5, sizeof(out)); saved = out;
        size = 0; index = 0;
        assert(!beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, NULL, &size, &index));
        assert(g_error == 122 && size == 16 && index == 0);
        for (uint32_t capacity = 0; capacity < 16; ++capacity) {
            size = capacity;
            assert(!beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, out.words, &size, &index));
            assert(g_error == 122 && size == 16 && index == 0 && !memcmp(&out, &saved, sizeof(out)));
        }
        size = 16;
        assert(beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, out.words, &size, &index));
        assert(!g_error && size == 16 && index == 1 && !memcmp(out.words, leap, 16));
        assert(out.before == 0xa5a5 && out.after == 0xa5a5);
        saved = out;
        size = 16;
        assert(!beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, out.words, &size, &index));
        assert(g_error == 12153 && size == 16 && index == 1 && !memcmp(&out, &saved, sizeof(out)));
        size = 0;
        assert(!beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, NULL, &size, &index));
        assert(g_error == 12153 && size == 0 && index == 1);
        index = 2; size = 16;
        assert(beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, out.words, &size, &index));
        assert(!g_error && size == 16 && index == 3 && !memcmp(out.words, expected, 16));
        saved = out; size = 19;
        assert(!beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, out.words, &size, &index));
        assert(g_error == 12150 && size == 19 && index == 3 && !memcmp(&out, &saved, sizeof(out)));
        wide("X-Missing-Date", name); index = 0;
        assert(!beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, NULL, &size, &index));
        assert(g_error == 12150 && size == 19 && index == 0);
        wide("X-Bad-Date", name);
        for (uint32_t ordinal = 0; ordinal < 10; ++ordinal) {
            /* Parse failures must not write, change length, or advance enumeration, even with a small buffer. */
            for (int small = 0; small < 2; ++small) {
                size = small ? 1 : 16; index = ordinal;
                assert(!beer_WinHttpQueryHeaders(r, 0xffffu | flag, name, out.words, &size, &index));
                assert(g_error == 12153 && size == (small ? 1u : 16u) && index == ordinal);
                assert(!memcmp(&out, &saved, sizeof(out)));
            }
        }
        /* A larger capacity still writes only 16 bytes; enumeration is optional. */
        memset(&out, 0xa5, sizeof(out)); size = sizeof(out.words) + sizeof(out.after);
        assert(beer_WinHttpQueryHeaders(r, 9u | flag, NULL, out.words, &size, NULL));
        assert(!g_error && size == 16 && !memcmp(out.words, expected, 16));
        assert(out.before == 0xa5a5 && out.after == 0xa5a5);
        /* The unmodified query remains UTF-16 text, not a SYSTEMTIME. */
        query_eq(r, "Date", 0, 0, "Sun, 06 Nov 1994 08:49:37 GMT");
    }
    if (saved_tz) { assert(!setenv("TZ", saved_tz, 1)); free(saved_tz); }
    else assert(!unsetenv("TZ"));
    tzset();
    puts("winhttp SYSTEMTIME: RFC1123/RFC850/asctime, UTC, size guards, invalid dates and index rollback: PASS");
}

static void reject_text(void *r, const char *text, uint32_t flags, uint32_t error, const char *unchanged)
{
    uint16_t headers[512];
    assert(strlen(text) < sizeof(headers) / sizeof(*headers));
    wide(text, headers);
    assert(!beer_WinHttpAddRequestHeaders(r, headers, 0xffffffffu, flags) && g_error == error);
    raw_eq(r, unchanged);
}

/* Async bookkeeping */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static uint32_t g_events[64];
static int g_event_count;
static uint32_t g_last_value;
static void BEER_MSABI on_status(void *handle, uint64_t context, uint32_t status, void *info, uint32_t length)
{
    (void)handle; (void)context;
    pthread_mutex_lock(&g_lock);
    if (status == 0x00040000u || status == 0x00100000u) g_last_value = *(uint32_t *)info;
    if (status == 0x00080000u) g_last_value = length;
    if (status == 0x00200000u) g_last_value = ((uint32_t *)info)[2];
    if (g_event_count < 64) g_events[g_event_count++] = status;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
}
static uint32_t wait_event(void)
{
    pthread_mutex_lock(&g_lock);
    static int seen;
    while (g_event_count <= seen) pthread_cond_wait(&g_cond, &g_lock);
    const uint32_t e = g_events[seen++];
    pthread_mutex_unlock(&g_lock);
    return e;
}

static void response_fixture(const uint16_t *host, const uint16_t *get, const uint16_t *agent)
{
    void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
    void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
    assert(s && c);
    for (int redirect = 0; redirect < 2; ++redirect) {
        uint16_t path[32];
        wide(redirect ? "/trace-redirect" : "/trace-401", path);
        void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        assert(r && beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0) && !g_error);
        assert(beer_WinHttpReceiveResponse(r, NULL) && !g_error);
        uint32_t status = 0, size = sizeof(status), index = 0;
        assert(beer_WinHttpQueryHeaders(r, 19u | 0x20000000u, NULL, &status, &size, &index));
        /* Preserve the existing numeric status query's index behavior. */
        assert(!g_error && status == (redirect ? 200u : 401u) && size == 4 && index == 0);
        if (!redirect) {
            query_eq(r, "WWW-Authenticate", 0, 0, "bEaReR synthetic-challenge-secret");
            query_eq(r, "Set-Cookie", 0, 0, "synthetic-cookie-secret=synthetic-value-secret; HttpOnly");
        } else {
            /* Curl follows the redirect and discards its body; no assumed body concatenation. */
            query_eq(r, "Content-Length", 0, 0, "22");
            uint16_t name[32], out[128];
            wide("Location", name); size = sizeof(out);
            assert(!beer_WinHttpQueryHeaders(r, 0xffffu, name, out, &size, NULL) && g_error == 12150);
        }
        uint32_t available = 99, got = 99;
        assert(beer_WinHttpQueryDataAvailable(r, &available) && !g_error && available == (redirect ? 22u : 0u));
        char body[64]; memset(body, 0xa5, sizeof(body));
        assert(beer_WinHttpReadData(r, body, sizeof(body), &got) && !g_error && got == available);
        if (redirect) assert(!memcmp(body, "synthetic-body-secret!", 22));
        else assert((unsigned char)body[0] == 0xa5);
        got = 99;
        assert(beer_WinHttpReadData(r, body, sizeof(body), &got) && !g_error && got == 0);
        assert(beer_WinHttpCloseHandle(r));
    }
    assert(beer_WinHttpCloseHandle(c) && beer_WinHttpCloseHandle(s));
}

static void response_trace_tests(void)
{
    /* Fresh execs isolate the cached opt-in and curl state; no fork after server threads start.
     * A file rather than a pipe avoids blocking on diagnostic output. */
    for (int mode = 0; mode < 3; ++mode) {
        FILE *capture = tmpfile();
        assert(capture);
        fflush(NULL);
        const pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            assert(dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
            unsetenv("BEER_WINHTTP_RESPONSE_TRACE");
            unsetenv("BEER_WINHTTP_REQUEST_TRACE");
            if (mode) assert(!setenv("BEER_WINHTTP_RESPONSE_TRACE", mode == 1 ? "1" : "true", 1));
            execl("/proc/self/exe", "winhttp_transport_test", "--response-fixture", (char *)NULL);
            _exit(127);
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(!fseek(capture, 0, SEEK_END));
        const long length = ftell(capture);
        assert(length >= 0);
        char *log = calloc((size_t)length + 1, 1);
        assert(log && !fseek(capture, 0, SEEK_SET));
        assert(fread(log, 1, (size_t)length, capture) == (size_t)length);
        fclose(capture);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) fputs(log, stderr);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert(!strstr(log, "synthetic-") && !strstr(log, "discard-me"));
        if (mode != 1) {
            assert(!strstr(log, "[WINHTTP-RESPONSE]") && !strstr(log, "[WINHTTP-QUERY]"));
            assert(!strstr(log, "[WINHTTP-PROTOCOL]"));
        } else {
            assert(strstr(log, " actual=2 enabledFlags=0\n")); /* curl numeric HTTP/1.1, not advanced bit 2. */
            const char *const statuses[] = { "401", "100", "302", "200" };
            for (size_t i = 0; i < 4; ++i) {
                char expected[32]; snprintf(expected, sizeof(expected), " status=%s\n", statuses[i]);
                assert(strstr(log, expected));
            }
            const char *const schemes[] = { "Bearer", "Basic", "Digest", "Negotiate", "NTLM", "other" };
            for (size_t i = 0; i < 6; ++i) {
                char expected[32]; snprintf(expected, sizeof(expected), " scheme=%s\n", schemes[i]);
                assert(strstr(log, expected));
            }
            /* Verify every response line is precisely fixed metadata, including exact callback bytes. */
            unsigned lines = 0;
            for (const char *line = log; (line = strstr(line, "[WINHTTP-RESPONSE]")); ++line) {
                void *handle = NULL; int offset = 0;
                assert(sscanf(line, "[WINHTTP-RESPONSE] handle=%p %n", &handle, &offset) == 1 && handle && offset);
                const char *suffix = line + offset;
                int matched = 0;
                for (size_t i = 0; i < 4; ++i) {
                    char expected[32]; snprintf(expected, sizeof(expected), "status=%s\n", statuses[i]);
                    if (!strncmp(suffix, expected, strlen(expected))) matched = 1;
                }
                const char *const blocks[] = { trace_unauthorized, trace_redirect, trace_final };
                unsigned challenge = 0;
                for (size_t b = 0; b < 3; ++b) {
                    for (const char *p = blocks[b], *end; (end = strstr(p, "\r\n")); p = end + 2) {
                        const char *name = NULL, *scheme = NULL;
                        if (!strncasecmp(p, "Set-Cookie:", 11)) name = "Set-Cookie";
                        else if (!strncasecmp(p, "WWW-Authenticate:", 17)) {
                            name = "WWW-Authenticate";
                            scheme = schemes[challenge < 5 ? challenge : 5];
                            ++challenge;
                        } else if (!strncmp(p, "Location:", 9)) name = "Location";
                        else if (!strncmp(p, "Content-Length:", 15)) name = "Content-Length";
                        else if (!strncmp(p, "Content-Encoding:", 17)) name = "Content-Encoding";
                        if (name) {
                            char expected[128];
                            snprintf(expected, sizeof(expected), "name=%s bytes=%zu%s%s\n", name,
                                     (size_t)(end + 2 - p), scheme ? " scheme=" : "", scheme ? scheme : "");
                            if (!strncmp(suffix, expected, strlen(expected))) matched = 1;
                        }
                    }
                }
                assert(matched);
                ++lines;
            }
            assert(lines == 18 && strstr(log, "[WINHTTP-QUERY]"));
            assert(strstr(log, " name=Set-Cookie ") && strstr(log, " name=Location ") &&
                   strstr(log, " name=Content-Length ") && strstr(log, " name=Content-Encoding "));
        }
        free(log);
    }
    puts("winhttp response trace: opt-in, 401 empty EOF, challenges/privacy and real curl redirect: PASS");
}

static void *cookie_request(void *connection, const char *path)
{
    uint16_t object[128];
    wide(path, object);
    void *r = beer_WinHttpOpenRequest(connection, NULL, object, NULL, NULL, NULL, 0);
    assert(r);
    return r;
}

static void cookie_receive(void *r)
{
    assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0));
    assert(beer_WinHttpReceiveResponse(r, NULL));
}

/* Order is deliberately not assumed: curl orders its generated pairs before custom
 * pairs. Both must survive, including duplicate names; assertions never print values. */
static void cookie_pairs(void *r, const char *expected)
{
    uint16_t name[32], out[2048];
    wide("X-Seen-Cookie", name);
    uint32_t size = sizeof(out);
    assert(beer_WinHttpQueryHeaders(r, 0xffffu, name, out, &size, NULL));
    char actual[2048], wanted[2048];
    assert(size / 2 < sizeof(actual) && strlen(expected) < sizeof(wanted));
    for (size_t i = 0; i <= size / 2; ++i) actual[i] = (char)out[i];
    strcpy(wanted, expected);
    char *pairs[32], *save = NULL;
    size_t count = 0;
    for (char *p = strtok_r(actual, ";", &save); p; p = strtok_r(NULL, ";", &save)) {
        while (*p == ' ') ++p;
        assert(count < 32);
        pairs[count++] = p;
    }
    size_t matched = 0;
    for (char *p = strtok_r(wanted, ";", &save); p; p = strtok_r(NULL, ";", &save)) {
        while (*p == ' ') ++p;
        size_t i = 0;
        while (i < count && (!pairs[i] || strcmp(pairs[i], p))) ++i;
        assert(i < count);
        pairs[i] = NULL;
        ++matched;
    }
    assert(count == matched);
}

static void cookie_check(void *connection, const char *path, const char *expected)
{
    void *r = cookie_request(connection, path);
    cookie_receive(r);
    cookie_pairs(r, expected);
    assert(beer_WinHttpCloseHandle(r));
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    unsigned sends, responses, closes;
} CookieEvents;

static void BEER_MSABI cookie_status(void *h, uint64_t context, uint32_t status, void *info, uint32_t length)
{
    (void)h; (void)info; (void)length;
    CookieEvents *events = (void *)(uintptr_t)context;
    pthread_mutex_lock(&events->lock);
    assert(status != BEER_WINHTTP_STATUS_REQUEST_ERROR);
    if (status == 0x00400000u) ++events->sends;
    if (status == 0x00020000u) ++events->responses;
    if (status == BEER_WINHTTP_STATUS_HANDLE_CLOSING) ++events->closes;
    pthread_cond_broadcast(&events->cond);
    pthread_mutex_unlock(&events->lock);
}

static void cookie_wait(CookieEvents *events, unsigned *counter, unsigned count)
{
    struct timespec until;
    assert(!clock_gettime(CLOCK_REALTIME, &until));
    until.tv_sec += 15;
    pthread_mutex_lock(&events->lock);
    while (*counter < count) assert(!pthread_cond_timedwait(&events->cond, &events->lock, &until));
    pthread_mutex_unlock(&events->lock);
}

static void cookie_tests(const uint16_t *host)
{
    const char *root = "root=synthetic-root; defaultpath=synthetic-default; persistent=synthetic-memory";
    void *s = beer_WinHttpOpen(NULL, 1, NULL, NULL, 0);
    void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
    void *r = cookie_request(c, "/cookie-seed");
    uint32_t bits = 1;
    assert(!beer_WinHttpSetOption(NULL, 63, &bits, 4) && g_error == 87);
    assert(!beer_WinHttpSetOption(s, 63, &bits, 4) && g_error == 12018);
    assert(!beer_WinHttpSetOption(c, 63, &bits, 4) && g_error == 12018);
    assert(!beer_WinHttpSetOption(r, 63, NULL, 4) && g_error == 87);
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    void *guard = mmap(NULL, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED);
    const uint32_t lengths[] = { 0, 1, 3, 5, 8 };
    for (size_t i = 0; i < sizeof(lengths) / sizeof(*lengths); ++i)
        assert(!beer_WinHttpSetOption(r, 63, guard, lengths[i]) && g_error == 87);
    assert(!munmap(guard, page));
    for (uint32_t bad = 4; bad; bad <<= 1)
        assert(!beer_WinHttpSetOption(r, 63, &bad, 4) && g_error == 12009);
    bits = 5; /* Unsupported combination must not partially disable cookies. */
    assert(!beer_WinHttpSetOption(r, 63, &bits, 4) && g_error == 12009);
    bits = 1;
    assert(beer_WinHttpSetOption(r, 63, &bits, 4));
    bits = 0;
    assert(beer_WinHttpSetOption(r, 63, &bits, 4));
    bits = 1;
    cookie_receive(r); cookie_pairs(r, "");
    assert(!beer_WinHttpSetOption(r, 63, &bits, 4) && g_error == 12019);
    assert(beer_WinHttpCloseHandle(r));
    cookie_check(c, "/cookie-echo", root);
    cookie_check(c, "/scoped/echo", "root=synthetic-root; defaultpath=synthetic-default; persistent=synthetic-memory; scoped=synthetic-path");
    cookie_check(c, "/scoped-other", root); /* Path boundary, not a string prefix. */
    cookie_check(c, "/cookie/nested-seed", root);
    cookie_check(c, "/cookie/echo", "root=synthetic-root; defaultpath=synthetic-default; persistent=synthetic-memory; nested=synthetic-nested");
    cookie_check(c, "/cookie-echo", root); /* Default path derived from source directory. */
    void *other = beer_WinHttpOpen(NULL, 1, NULL, NULL, 0);
    void *oc = beer_WinHttpConnect(other, host, (uint32_t)g_port, 0);
    cookie_check(oc, "/cookie-echo", "");
    assert(beer_WinHttpCloseHandle(oc) && beer_WinHttpCloseHandle(other));
    void *c2 = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
    cookie_check(c2, "/cookie-echo", root);
    r = cookie_request(c2, "/cookie-echo");
    add_text(r, "Cookie: manual=synthetic-manual\r\ncOoKiE: root=synthetic-custom", 0x20000000u);
    cookie_receive(r);
    cookie_pairs(r, "root=synthetic-root; defaultpath=synthetic-default; persistent=synthetic-memory; manual=synthetic-manual; root=synthetic-custom");
    assert(beer_WinHttpCloseHandle(r));
    cookie_check(c2, "/cookie-echo", root); /* Manual pairs did not overwrite/import into jar. */
    r = cookie_request(c2, "/cookie-disabled");
    assert(beer_WinHttpSetOption(r, 63, &bits, 4));
    add_text(r, "Cookie: manual=synthetic-manual", 0x20000000u);
    cookie_receive(r); cookie_pairs(r, "manual=synthetic-manual");
    assert(beer_WinHttpCloseHandle(r));
    r = cookie_request(c2, "/cookie-disabled");
    assert(beer_WinHttpSetOption(r, 63, &bits, 4));
    cookie_receive(r); cookie_pairs(r, "");
    assert(beer_WinHttpCloseHandle(r));
    cookie_check(c2, "/cookie-echo", root); /* Disabled responses weren't cached. */
    cookie_check(c2, "/cookie-delete", root);
    const char *remaining = "defaultpath=synthetic-default; persistent=synthetic-memory";
    cookie_check(c2, "/cookie-echo", remaining);
    r = cookie_request(c2, "/cookie-redirect");
    bits = 3;
    assert(beer_WinHttpSetOption(r, 63, &bits, 4));
    cookie_receive(r); cookie_pairs(r, "");
    uint32_t status = 0, size = 4;
    assert(beer_WinHttpQueryHeaders(r, 19u | 0x20000000u, NULL, &status, &size, NULL) && status == 302);
    assert(beer_WinHttpCloseHandle(r));
    cookie_check(c2, "/cookie-echo", remaining);
    r = cookie_request(c2, "/cookie-redirect");
    add_text(r, "Cookie: manual=synthetic-manual", 0x20000000u);
    cookie_receive(r);
    cookie_pairs(r, "defaultpath=synthetic-default; persistent=synthetic-memory; hop=synthetic-hop; manual=synthetic-manual");
    assert(beer_WinHttpCloseHandle(r));

    /* A second loopback IP is not curl's special secure localhost/127.0.0.1
     * origin. No TLS validation override or real network credentials are used. */
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g_port) };
    assert(inet_pton(AF_INET, "127.0.0.2", &addr.sin_addr) == 1);
    assert(listener >= 0 && !bind(listener, (struct sockaddr *)&addr, sizeof(addr)) && !listen(listener, 8));
    pthread_t server;
    assert(!pthread_create(&server, NULL, serve, (void *)(intptr_t)listener));
    uint16_t host2[32]; wide("127.0.0.2", host2);
    void *c3 = beer_WinHttpConnect(s, host2, (uint32_t)g_port, 0);
    cookie_check(c3, "/cookie-echo", ""); /* Host-only cookies must not cross hosts. */
    cookie_check(c3, "/cookie-secure", "");
    cookie_check(c3, "/cookie-echo", ""); /* Secure cookie never sent over HTTP. */
    assert(beer_WinHttpCloseHandle(c3));
    assert(!pthread_cancel(server) && !pthread_join(server, NULL));
    close(listener);

    /* Closing a session's public handle does not invalidate retained children/jar. */
    assert(beer_WinHttpCloseHandle(s));
    assert(!beer_WinHttpSetOption(s, 63, &bits, 4) && g_error == 6);
    cookie_check(c2, "/cookie-echo", "defaultpath=synthetic-default; persistent=synthetic-memory; hop=synthetic-hop");
    assert(beer_WinHttpCloseHandle(c) && beer_WinHttpCloseHandle(c2));

    /* Two async performs share a new session: exercises lazy publication, curl
     * cookie locking, updates from both workers, and final child-held disposal. */
    CookieEvents events = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    s = beer_WinHttpOpen(NULL, 1, NULL, NULL, BEER_WINHTTP_FLAG_ASYNC);
    c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
    void *requests[2] = { cookie_request(c, "/cookie-parallel-a"), cookie_request(c, "/cookie-parallel-b") };
    for (size_t i = 0; i < 2; ++i) {
        assert(beer_WinHttpSetStatusCallback(requests[i], cookie_status, 0xffffffffu, 0) != (BeerWinHttpStatusCallback)(intptr_t)-1);
        assert(beer_WinHttpSendRequest(requests[i], NULL, 0, NULL, 0, 0, (uintptr_t)&events));
    }
    cookie_wait(&events, &events.sends, 2);
    for (size_t i = 0; i < 2; ++i) assert(beer_WinHttpReceiveResponse(requests[i], NULL));
    cookie_wait(&events, &events.responses, 2);
    r = cookie_request(c, "/cookie-echo");
    assert(beer_WinHttpSetStatusCallback(r, cookie_status, 0xffffffffu, 0) != (BeerWinHttpStatusCallback)(intptr_t)-1);
    assert(beer_WinHttpCloseHandle(s) && beer_WinHttpCloseHandle(c));
    assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, (uintptr_t)&events));
    cookie_wait(&events, &events.sends, 3);
    assert(beer_WinHttpReceiveResponse(r, NULL));
    cookie_wait(&events, &events.responses, 3);
    cookie_pairs(r, "parallel_a=synthetic-a; parallel_b=synthetic-b");
    assert(beer_WinHttpCloseHandle(requests[0]) && beer_WinHttpCloseHandle(requests[1]) && beer_WinHttpCloseHandle(r));
    cookie_wait(&events, &events.closes, 3);
    assert(!pthread_cond_destroy(&events.cond) && !pthread_mutex_destroy(&events.lock));
    puts("winhttp session cookies: isolation, scope, expiry, manual combination, disable guards, redirects, async/lifetime: PASS");
}

static void protocol_tests(const uint16_t *host, const uint16_t *get, const uint16_t *path)
{
    /* Real HTTP/1.1 loopback only: HTTP2 enablement selects TLS negotiation,
     * not an HTTP2 success claim. Trace checks below distinguish inherited modes. */
    for (int mode = 0; mode < 8; ++mode) {
        void *s = beer_WinHttpOpen(NULL, 1, NULL, NULL, 0);
        uint32_t enabled = mode == 2 || mode == 4;
        if (mode == 1 || enabled) assert(beer_WinHttpSetOption(s, 133, &enabled, 4) && !g_error);
        uint32_t bad[] = { 2, 3, 4, 0xffffffffu };
        /* Reject before creating children so their eventual traced mask proves
         * the session did not partially accept even HTTP2|HTTP3. */
        for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i)
            assert(!beer_WinHttpSetOption(s, 133, &bad[i], 4) && g_error == 12009);
        for (uint32_t n = 0; n <= 8; ++n) if (n != 4)
            assert(!beer_WinHttpSetOption(s, 133, &enabled, n) && g_error == 87);
        assert(!beer_WinHttpSetOption(s, 133, NULL, 4) && g_error == 87);
        void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
        if (mode >= 6) {
            enabled = 1;
            assert(beer_WinHttpSetOption(s, 133, &enabled, 4));
            if (mode == 7) {
                assert(beer_WinHttpCloseHandle(c));
                c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
            }
        }
        void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        assert(s && c && r);
        if (mode == 2) {
            uint32_t zero = 0;
            assert(beer_WinHttpSetOption(s, 133, &zero, 4)); /* Existing child snapshot stays 1. */
        }
        if (mode >= 3 && mode <= 5) {
            enabled = mode != 4;
            assert(beer_WinHttpSetOption(r, 133, &enabled, 4) && !g_error);
        }
        for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
            assert(!beer_WinHttpSetOption(r, 133, &bad[i], 4) && g_error == 12009);
        }
        for (uint32_t n = 0; n <= 8; ++n) if (n != 4) {
            assert(!beer_WinHttpSetOption(r, 133, &enabled, n) && g_error == 87);
        }
        assert(!beer_WinHttpSetOption(r, 133, NULL, 4) && g_error == 87);
        assert(!beer_WinHttpSetOption(NULL, 133, &enabled, 4) && g_error == 87);
        assert(!beer_WinHttpSetOption((void *)(uintptr_t)1, 133, &enabled, 4) && g_error == 6);
        assert(!beer_WinHttpSetOption(c, 133, &enabled, 4) && g_error == 12018);
        assert(!beer_WinHttpSetOption(r, 134, &enabled, 4) && g_error == 12009);
        struct { uint32_t before, value, after; } out, saved;
        memset(&out, 0xa5, sizeof(out)); saved = out;
        uint32_t size = 8;
        assert(!beer_WinHttpQueryOption(r, 134, &out.value, &size) && g_error == 12019);
        assert(size == 8 && !memcmp(&out, &saved, sizeof(out)));
        assert(!beer_WinHttpQueryOption(s, 134, &out.value, &size) && g_error == 12018);
        assert(!beer_WinHttpQueryOption(c, 134, &out.value, &size) && g_error == 12018);
        assert(!beer_WinHttpQueryOption(NULL, 134, &out.value, &size) && g_error == 6);
        assert(!beer_WinHttpQueryOption((void *)(uintptr_t)1, 134, &out.value, &size) && g_error == 6);
        assert(!beer_WinHttpQueryOption(r, 134, &out.value, NULL) && g_error == 87);
        assert(!memcmp(&out, &saved, sizeof(out)) && size == 8);
        assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0));
        enabled ^= 1;
        assert(!beer_WinHttpSetOption(r, 133, &enabled, 4) && g_error == 12019);
        assert(!beer_WinHttpQueryOption(r, 134, &out.value, &size) && g_error == 12019);
        assert(size == 8 && !memcmp(&out, &saved, sizeof(out)));
        assert(beer_WinHttpReceiveResponse(r, NULL) && !g_error);
        query_eq(r, "X-Seen-Version", 0, 0, "HTTP/1.1");
        size = 0;
        assert(!beer_WinHttpQueryOption(r, 134, NULL, &size) && g_error == 122 && size == 4);
        for (uint32_t n = 0; n < 4; ++n) {
            size = n;
            assert(!beer_WinHttpQueryOption(r, 134, &out.value, &size) && g_error == 122 && size == 4);
            assert(!memcmp(&out, &saved, sizeof(out)));
        }
        for (uint32_t n = 4; n <= 8; ++n) {
            out = saved; size = n;
            assert(beer_WinHttpQueryOption(r, 134, &out.value, &size) && !g_error && size == 4);
            assert(out.value == 0 && out.before == saved.before && out.after == saved.after);
        }
        assert(!beer_WinHttpSetOption(r, 133, &enabled, 4) && g_error == 12019);
        assert(beer_WinHttpCloseHandle(r));
        assert(!beer_WinHttpSetOption(r, 133, &enabled, 4) && g_error == 6);
        assert(!beer_WinHttpQueryOption(r, 134, &out.value, &size) && g_error == 6);
        assert(beer_WinHttpCloseHandle(c) && beer_WinHttpCloseHandle(s));
    }
    puts("winhttp protocols: default/0/1, snapshot inheritance/override, HTTP3 rejection, freeze, actual HTTP/1.1 and DWORD canaries: PASS");
}

static void protocol_trace_tests(void)
{
    for (int on = 0; on < 2; ++on) {
        FILE *capture = tmpfile();
        assert(capture); fflush(NULL);
        pid_t child = fork(); assert(child >= 0);
        if (!child) {
            assert(dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
            unsetenv("BEER_WINHTTP_REQUEST_TRACE");
            assert(!setenv("BEER_WINHTTP_RESPONSE_TRACE", on ? "1" : "0", 1));
            execl("/proc/self/exe", "winhttp_transport_test", "--protocol-fixture", (char *)NULL);
            _exit(127);
        }
        int status; assert(waitpid(child, &status, 0) == child);
        assert(!fseek(capture, 0, SEEK_END)); long length = ftell(capture); assert(length >= 0);
        char *log = calloc((size_t)length + 1, 1); assert(log && !fseek(capture, 0, SEEK_SET));
        assert(fread(log, 1, (size_t)length, capture) == (size_t)length); fclose(capture);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) fputs(log, stderr);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        const unsigned expected[] = { 0, 0, 1, 1, 0, 1, 0, 1 };
        unsigned count = 0;
        for (char *p = log; (p = strstr(p, "[WINHTTP-PROTOCOL]")); ++p) {
            void *handle = NULL; long actual = 0; unsigned flags = 99; int consumed = 0;
            assert(sscanf(p, "[WINHTTP-PROTOCOL] handle=%p actual=%ld enabledFlags=%u%n",
                          &handle, &actual, &flags, &consumed) == 3);
            assert(handle && actual == 2 && consumed && p[consumed] == '\n');
            assert(on && count < 8 && flags == expected[count++]);
        }
        assert(count == (on ? 8u : 0u)); free(log);
    }
    puts("winhttp protocol trace: scalar-only opt-in, inherited/overridden modes and actual curl numeric HTTP/1.1: PASS");
}

int main(int argc, char **argv)
{
    beer_winhttp_configure(set_error, start_worker);
    uint16_t host[32], get[8], post[8], path[64], hdr[128], name[32], agent[32];
    wide("127.0.0.1", host); wide("GET", get); wide("POST", post); wide("/thing?x=1", path); wide("Beer-Test/1", agent);

    const int fixture = argc == 2 && !strcmp(argv[1], "--response-fixture");
    const int protocol_fixture = argc == 2 && !strcmp(argv[1], "--protocol-fixture");
    if (!fixture && !protocol_fixture) { response_trace_tests(); protocol_trace_tests(); }

    if (!fixture && !protocol_fixture) {   /* Offline by default (child process: the transport decision is made once per process). */
        const pid_t child = fork();
        if (!child) {
            unsetenv("BEER_WINHTTP_NETWORK");
            void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
            void *c = beer_WinHttpConnect(s, host, 80, 0);
            void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
            assert(s && c && r);
            add_text(r, "X-Offline: valid", 0x10000000u);
            reject_text(r, "x-offline: duplicate", 0x10000000u, 12155, "X-Offline: valid\r\n");
            reject_text(r, "malformed", 0x20000000u, 87, "X-Offline: valid\r\n");
            assert(!beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0) && g_error == 12007);
            _exit(0);
        }
        int st = 0;
        waitpid(child, &st, 0);
        assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        puts("winhttp offline by default: PASS");
    }

    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    assert(!bind(listener, (struct sockaddr *)&addr, sizeof(addr)) && !listen(listener, 8));
    socklen_t len = sizeof(addr);
    getsockname(listener, (struct sockaddr *)&addr, &len);
    g_port = ntohs(addr.sin_port);
    pthread_t server;
    pthread_create(&server, NULL, serve, (void *)(intptr_t)listener);
    setenv("BEER_WINHTTP_NETWORK", "1", 1);

    if (fixture) { response_fixture(host, get, agent); return 0; }
    if (protocol_fixture) { protocol_tests(host, get, path); return 0; }

    cookie_tests(host);

    {
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
        void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
        void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        assert(s && c && r && beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0));
        assert(beer_WinHttpReceiveResponse(r, NULL));
        systemtime_tests(r);
        assert(beer_WinHttpCloseHandle(r) && beer_WinHttpCloseHandle(c) && beer_WinHttpCloseHandle(s));
    }

    {   /* OpenRequest Accept types: default absent, copied list, and ordinary explicit overrides. */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
        void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
        uint16_t json[32], text[32];
        wide("application/json", json); wide("text/plain", text);
        const uint16_t *types[] = { json, text, NULL }, *empty[] = { NULL };
        for (int mode = 0; mode < 7; ++mode) {
            const uint16_t **accepted = mode == 1 ? empty : mode >= 2 && mode != 3 && mode != 5 ? types : NULL;
            void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, accepted, 0);
            assert(s && c && r);
            raw_eq(r, accepted == types ? "Accept: application/json, text/plain\r\n" : "");
            if (mode == 3 || mode == 4) add_text(r, "aCcEpT: image/png", 0x80000000u);
            if (mode == 6) add_text(r, "Accept:", 0x80000000u);
            /* The request owns a copy, not pointers into the caller's list. */
            json[0] = 'X'; text[0] = 'X';
            if (mode == 5) wide("Accept: image/png", hdr);
            assert(beer_WinHttpSendRequest(r, mode == 5 ? hdr : NULL, mode == 5 ? 0xffffffffu : 0,
                                           NULL, 0, 0, 0));
            assert(beer_WinHttpReceiveResponse(r, NULL));
            query_eq(r, "X-Seen-Accept", 0, 0, mode >= 3 && mode <= 5 ? "image/png" :
                     mode == 2 ? "application/json, text/plain" : "<absent>");
            json[0] = 'a'; text[0] = 't';
            assert(beer_WinHttpCloseHandle(r));
        }
        assert(beer_WinHttpCloseHandle(c) && beer_WinHttpCloseHandle(s));
        puts("winhttp OpenRequest Accept types and explicit overrides: PASS");
    }

    {   /* Documented modifiers, validation, exact lengths and failure rollback; synthetic loopback headers only. */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
        void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
        for (int semicolon = 0; semicolon <= 1; ++semicolon) {
            void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
            add_text(r, "A: x\r\nX-Token: one\r\nX-Token: two", 0x20000000u);
            add_text(r, "x-token: three", semicolon ? 0x01000000u : 0x40000000u);
            const char *merged = semicolon ? "one; three" : "one, three";
            const char *raw = semicolon ? "A: x\r\nX-Token: one; three\r\nX-Token: two\r\n" :
                                          "A: x\r\nX-Token: one, three\r\nX-Token: two\r\n";
            raw_eq(r, raw);
            query_eq(r, "X-Token", 0x80000000u, 0, merged);
            query_eq(r, "x-token", 0x80000000u, 1, "two");
            reject_text(r, "X-New: staged\r\nx-TOKEN: duplicate", 0x10000000u, 12155, raw);
            reject_text(r, "X-Token: replacement\r\nmissing-colon", 0x80000000u, 87, raw);
            reject_text(r, "X-Token: staged\r\n: empty-name", 0x40000000u, 87, raw);
            static const char *invalid[] = { "missing-colon", ": value", "Bad Name: value", "Bad(Name): value",
                "X-Test: a\nb", "X-Test: a\rb", "X-Test: a\r", "X-Test: a\001b", "X-Test: a\177b", "\r\n" };
            for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
                reject_text(r, invalid[i], 0x20000000u, 87, raw);
            wide("X-Staged: valid\r\nmalformed", hdr);
            assert(!beer_WinHttpSendRequest(r, hdr, 0xffffffffu, NULL, 0, 0, 0) && g_error == 87);
            raw_eq(r, raw);          /* Error survives caller and request remains retryable. */
            assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0));
            assert(beer_WinHttpReceiveResponse(r, NULL));
            query_eq(r, "X-Seen-Token", 0, 0, merged);
            beer_WinHttpCloseHandle(r);
        }
        void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        /* A very short stored line must not be indexed with an unrelated long header name. */
        add_text(r, "A: x", 0x20000000u);
        uint16_t long_name[128];
        wide("A-Very-Long-Unrelated-Header-Name", long_name);
        uint16_t out[32]; uint32_t size = sizeof(out);
        assert(!beer_WinHttpQueryHeaders(r, 0xffffu | 0x80000000u, long_name, out, &size, NULL) && g_error == 12150);
        add_text(r, "X-Long-Unrelated-Header: ok", 0x10000000u);
        const char *raw = "A: x\r\nX-Long-Unrelated-Header: ok\r\n";
        reject_text(r, "X-New: one\r\nx-new: two", 0x10000000u, 12155, raw);
        const uint16_t embedded[] = { 'X', ':', ' ', 'a', 0, 'b' };
        assert(!beer_WinHttpAddRequestHeaders(r, embedded, 6, 0x20000000u) && g_error == 87);
        raw_eq(r, raw);
        uint16_t canary[128] = { 0 }; wide("X-Bounded: yesX-Canary: ignored", canary);
        uint16_t saved[128]; memcpy(saved, canary, sizeof(saved));
        assert(beer_WinHttpAddRequestHeaders(r, canary, strlen("X-Bounded: yes"), 0x20000000u));
        assert(!memcmp(saved, canary, sizeof(saved)));
        query_eq(r, "X-Bounded", 0x80000000u, 0, "yes");
        /* Zero-length input may point at unreadable memory. A finite nonterminated range ends at a guard page. */
        const size_t page = (size_t)sysconf(_SC_PAGESIZE);
        char *guard = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(guard != MAP_FAILED && !mprotect(guard + page, page, PROT_NONE));
        assert(beer_WinHttpAddRequestHeaders(r, (uint16_t *)(guard + page), 0, 0x20000000u));
        raw_eq(r, "A: x\r\nX-Long-Unrelated-Header: ok\r\nX-Bounded: yes\r\n");
        assert(beer_WinHttpSendRequest(r, (uint16_t *)(guard + page), 0, NULL, 0, 0, 0));
        raw_eq(r, "A: x\r\nX-Long-Unrelated-Header: ok\r\nX-Bounded: yes\r\n");
        beer_WinHttpCloseHandle(r);
        r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        const char *bounded = "X-Guard: ok";
        uint16_t *at_end = (uint16_t *)(guard + page) - strlen(bounded);
        for (size_t i = 0; i < strlen(bounded); ++i) at_end[i] = (uint8_t)bounded[i];
        assert(beer_WinHttpAddRequestHeaders(r, at_end, strlen(bounded), 0x20000000u));
        raw_eq(r, "X-Guard: ok\r\n");
        assert(beer_WinHttpSendRequest(r, at_end, strlen(bounded), NULL, 0, 0, 0));
        raw_eq(r, "X-Guard: ok\r\nX-Guard: ok\r\n");
        assert(!munmap(guard, page * 2));
        add_text(r, "X-Fresh: first\r\nx-fresh: second", 0x40000000u);
        query_eq(r, "X-Fresh", 0x80000000u, 0, "first, second");
        add_text(r, "X-Guard: replaced", 0x80000000u);
        query_eq(r, "X-Guard", 0x80000000u, 0, "replaced");
        add_text(r, "X-Guard:", 0x80000000u);
        raw_eq(r, "X-Fresh: first, second\r\n");
        beer_WinHttpCloseHandle(r); beer_WinHttpCloseHandle(c); beer_WinHttpCloseHandle(s);
        puts("winhttp header modifiers, validation, bounds and rollback: PASS");
    }
    {   /* Synchronous GET with a custom header. */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
        void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
        void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        wide("X-Token: abc123\r\n", hdr);
        assert(beer_WinHttpAddRequestHeaders(r, hdr, 0xffffffffu, 0x20000000u));
        assert(!beer_WinHttpReceiveResponse(r, NULL) && g_error == 12019);      /* not sent yet */
        assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0));
        assert(beer_WinHttpReceiveResponse(r, NULL));
        uint32_t code = 0, size = 4;
        assert(beer_WinHttpQueryHeaders(r, 19 | 0x20000000u, NULL, &code, &size, NULL) && code == 201);
        uint16_t text[256]; size = sizeof(text);
        assert(beer_WinHttpQueryHeaders(r, 20, NULL, text, &size, NULL)); narrow_eq(text, "Created Here");
        wide("X-Seen-Token", name); size = sizeof(text);
        assert(beer_WinHttpQueryHeaders(r, 0xffff, name, text, &size, NULL) && size == 12); narrow_eq(text, "abc123");
        wide("X-Agent", name); size = sizeof(text);
        assert(beer_WinHttpQueryHeaders(r, 0xffff, name, text, &size, NULL)); narrow_eq(text, "Beer-Test/1");
        wide("X-Multi", name);
        uint32_t index = 0; size = sizeof(text);
        assert(beer_WinHttpQueryHeaders(r, 0xffff, name, text, &size, &index) && index == 1); narrow_eq(text, "one");
        size = sizeof(text);
        assert(beer_WinHttpQueryHeaders(r, 0xffff, name, text, &size, &index) && index == 2); narrow_eq(text, "two");
        size = sizeof(text);
        assert(!beer_WinHttpQueryHeaders(r, 0xffff, name, text, &size, &index) && g_error == 12150);
        size = 2;
        assert(!beer_WinHttpQueryHeaders(r, 1, NULL, text, &size, NULL) && g_error == 122 && size == 22);   /* "text/plain" */
        size = sizeof(text);
        assert(beer_WinHttpQueryHeaders(r, 5 | 0x20000000u, NULL, &code, &(uint32_t){4}, NULL) && code == 15);
        uint16_t raw[2048]; size = sizeof(raw);
        assert(beer_WinHttpQueryHeaders(r, 22, NULL, raw, &size, NULL) && raw[0] == 'H' && raw[size / 2 - 1] == '\n');
        uint32_t avail = 0;
        assert(beer_WinHttpQueryDataAvailable(r, &avail) && avail == 15);
        char body[64] = { 0 }; uint32_t got = 0, total = 0;
        while (beer_WinHttpReadData(r, body + total, 4, &got) && got) total += got;
        assert(total == 15 && !strcmp(body, "hello from beer"));
        assert(beer_WinHttpCloseHandle(r) && beer_WinHttpCloseHandle(c) && beer_WinHttpCloseHandle(s));
        puts("winhttp sync GET: PASS");
    }
    {   /* Asynchronous POST: body split between SendRequest and WriteData; the callback sequence. */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0x10000000u);
        void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
        void *r = beer_WinHttpOpenRequest(c, post, path, NULL, NULL, NULL, 0);
        assert(beer_WinHttpSetStatusCallback(r, on_status, 0xffffffffu, 0) != (BeerWinHttpStatusCallback)(intptr_t)-1);
        wide("Content-Type: application/json", hdr);
        static char part1[] = "{\"a\":", part2[] = "1}";
        assert(beer_WinHttpSendRequest(r, hdr, 0xffffffffu, part1, 5, 7, 42));
        assert(wait_event() == 0x00400000u);                                     /* SENDREQUEST_COMPLETE */
        uint32_t written = 0;
        assert(beer_WinHttpWriteData(r, part2, 2, &written));
        assert(wait_event() == 0x00100000u && g_last_value == 2);                /* WRITE_COMPLETE */
        assert(beer_WinHttpReceiveResponse(r, NULL));
        assert(wait_event() == 0x00020000u);                                     /* HEADERS_AVAILABLE */
        uint16_t text[64]; uint32_t size = sizeof(text);
        wide("X-Method", name);
        assert(beer_WinHttpQueryHeaders(r, 0xffff, name, text, &size, NULL)); narrow_eq(text, "POST");
        assert(beer_WinHttpQueryDataAvailable(r, NULL));
        assert(wait_event() == 0x00040000u && g_last_value == 7);                /* DATA_AVAILABLE */
        static char body[16];
        assert(beer_WinHttpReadData(r, body, sizeof(body), NULL));
        assert(wait_event() == 0x00080000u && g_last_value == 7 && !memcmp(body, "{\"a\":1}", 7));
        assert(beer_WinHttpReadData(r, body, sizeof(body), NULL));
        assert(wait_event() == 0x00080000u && g_last_value == 0);                /* end of the response */
        assert(beer_WinHttpCloseHandle(r));
        assert(wait_event() == 0x00000800u);                                     /* HANDLE_CLOSING */
        beer_WinHttpCloseHandle(c); beer_WinHttpCloseHandle(s);
        puts("winhttp async POST: PASS");
    }
    {   /* Header lines must not disappear at the old 8192-byte serialization boundary.
         * Also verify a split binary POST, including an embedded NUL and high-bit bytes. */
        static const unsigned char payload[] = { 'A', 0, 'B', 0x80, 0xff, '\r', '\n' };
        for (size_t line_len = 8191; line_len <= 8193; ++line_len) {
            void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
            void *c = beer_WinHttpConnect(s, host, (uint32_t)g_port, 0);
            void *r = beer_WinHttpOpenRequest(c, post, path, NULL, NULL, NULL, 0);
            const size_t prefix_len = strlen("X-Padding: ");
            char *header = malloc(line_len + 1);
            uint16_t *wh = malloc((line_len + 1) * sizeof(*wh));
            uint16_t *seen = malloc((line_len + 1) * sizeof(*seen));
            assert(s && c && r && header && wh && seen);
            memcpy(header, "X-Padding: ", prefix_len);
            memset(header + prefix_len, 'z', line_len - prefix_len);
            header[line_len] = 0;
            wide(header, wh);
            assert(beer_WinHttpAddRequestHeaders(r, wh, 0xffffffffu, 0x20000000u));
            assert(beer_WinHttpSendRequest(r, NULL, 0, (void *)payload, 3, sizeof(payload), 0));
            uint32_t written = 0;
            assert(beer_WinHttpWriteData(r, payload + 3, sizeof(payload) - 3, &written));
            assert(written == sizeof(payload) - 3);
            assert(beer_WinHttpReceiveResponse(r, NULL));
            wide("X-Seen-Padding", name);
            uint32_t size = (uint32_t)((line_len + 1) * sizeof(*seen));
            assert(beer_WinHttpQueryHeaders(r, 0xffff, name, seen, &size, NULL));
            narrow_eq(seen, header + prefix_len);
            unsigned char received[32] = { 0 };
            uint32_t got = 0;
            assert(beer_WinHttpReadData(r, received, sizeof(received), &got));
            assert(got == sizeof(payload) && !memcmp(received, payload, sizeof(payload)));
            assert(beer_WinHttpReadData(r, received, sizeof(received), &got) && !got);
            beer_WinHttpCloseHandle(r); beer_WinHttpCloseHandle(c); beer_WinHttpCloseHandle(s);
            free(header); free(wh); free(seen);
        }
        puts("winhttp long headers and binary POST: PASS");
    }
    {   /* A connection failure is reported as such (nothing listens on port 1). */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
        void *c = beer_WinHttpConnect(s, host, 1, 0);
        void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0));
        assert(!beer_WinHttpReceiveResponse(r, NULL) && g_error == 12029);
        beer_WinHttpCloseHandle(r); beer_WinHttpCloseHandle(c); beer_WinHttpCloseHandle(s);
        puts("winhttp connection refused: PASS");
    }
    assert(!pthread_cancel(server) && !pthread_join(server, NULL));
    close(listener);
    return 0;
}

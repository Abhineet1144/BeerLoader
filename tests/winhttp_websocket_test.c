/* WinHTTP WebSocket contract against a local server (RFC 6455 handshake, unmasked server frames): upgrade with
 * WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET + 101, WebSocketCompleteUpgrade, text and binary messages, a message larger
 * than the receive buffer (fragment types, then the final message type), server pings (answered by libcurl, not
 * shown to the application), close from the client (Close waits for the server's close; QueryCloseStatus) and from
 * the server (Receive reports the close buffer type), and the asynchronous notifications.
 * Build: make test-winhttp-websocket */
#include "../platform/win32_winhttp.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint32_t g_error;
static void set_error(uint32_t e) { g_error = e; }
static int start_worker(void *(*fn)(void *), void *arg)
{
    pthread_t t;
    if (pthread_create(&t, NULL, fn, arg)) return 0;
    pthread_detach(t);
    return 1;
}

/* SHA-1 (for Sec-WebSocket-Accept). */
static void sha1(const uint8_t *data, size_t len, uint8_t out[20])
{
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    const size_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t *m = calloc(1, total);
    memcpy(m, data, len);
    m[len] = 0x80;
    for (int i = 0; i < 8; ++i) m[total - 1 - i] = (uint8_t)((uint64_t)len * 8 >> (8 * i));
#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = (uint32_t)m[off + 4 * i] << 24 | m[off + 4 * i + 1] << 16 | m[off + 4 * i + 2] << 8 | m[off + 4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const uint32_t t = ROL(a, 5) + f + e + k + w[i];
            e = d; d = c; c = ROL(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 20; ++i) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
    free(m);
}
static void base64(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[v >> 18 & 63]; out[o++] = t[v >> 12 & 63];
        out[o++] = i + 1 < n ? t[v >> 6 & 63] : '='; out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

static int read_full(int fd, void *buf, size_t n)
{
    for (size_t got = 0; got < n;) {
        const ssize_t r = read(fd, (char *)buf + got, n - got);
        if (r <= 0) return 0;
        got += (size_t)r;
    }
    return 1;
}
static void write_frame(int fd, int opcode, const void *data, size_t n)
{
    uint8_t head[10];
    size_t hl = 2;
    head[0] = (uint8_t)(0x80 | opcode);
    if (n < 126) head[1] = (uint8_t)n;
    else if (n < 65536) { head[1] = 126; head[2] = (uint8_t)(n >> 8); head[3] = (uint8_t)n; hl = 4; }
    else { head[1] = 127; for (int i = 0; i < 8; ++i) head[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i)); hl = 10; }
    if (write(fd, head, hl) < 0 || (n && write(fd, data, n) < 0)) perror("write");
}

/* Echo server: a ping before every echo; "close-me" -> the server closes with 4001 "bye"; a close is answered. */
static void *serve(void *opaque)
{
    const int listener = (int)(intptr_t)opaque;
    for (;;) {
        const int c = accept(listener, NULL, NULL);
        if (c < 0) return NULL;
        char req[8192];
        size_t got = 0;
        while (got < sizeof(req) - 1) {
            const ssize_t r = read(c, req + got, sizeof(req) - 1 - got);
            if (r <= 0) break;
            got += (size_t)r; req[got] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        char key[128] = "", token[64] = "-";
        const char *k = strcasestr(req, "\r\nSec-WebSocket-Key: ");
        if (k) sscanf(k + 21, "%127[^\r]", key);
        const char *t = strcasestr(req, "\r\nX-Token: ");
        if (t) sscanf(t + 11, "%63[^\r]", token);
        if (!k || !strcasestr(req, "\r\nUpgrade: websocket")) {
            const char *no = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            if (write(c, no, strlen(no)) < 0) perror("write");
            close(c);
            continue;
        }
        char cat[256];
        snprintf(cat, sizeof(cat), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
        uint8_t digest[20];
        sha1((const uint8_t *)cat, strlen(cat), digest);
        char accept_key[64], reply[512];
        base64(digest, 20, accept_key);
        const int n = snprintf(reply, sizeof(reply), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                               "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\nX-Seen-Token: %s\r\n\r\n", accept_key, token);
        if (write(c, reply, (size_t)n) < 0) perror("write");
        for (;;) {
            uint8_t head[2];
            if (!read_full(c, head, 2)) break;
            const int opcode = head[0] & 15;
            uint64_t len = head[1] & 127;
            if (len == 126) { uint8_t b[2]; read_full(c, b, 2); len = (uint64_t)b[0] << 8 | b[1]; }
            else if (len == 127) { uint8_t b[8]; read_full(c, b, 8); len = 0; for (int i = 0; i < 8; ++i) len = len << 8 | b[i]; }
            uint8_t mask[4];
            assert(head[1] & 0x80);                              /* clients mask */
            read_full(c, mask, 4);
            uint8_t *payload = malloc(len + 1);
            read_full(c, payload, len);
            for (uint64_t i = 0; i < len; ++i) payload[i] ^= mask[i & 3];
            payload[len] = 0;
            if (opcode == 8) { write_frame(c, 8, payload, len); free(payload); break; }
            if (opcode == 10) { free(payload); continue; }          /* pong */
            write_frame(c, 9, "p", 1);                                /* ping first */
            if (opcode == 1 && len == 8 && !memcmp(payload, "close-me", 8)) {
                write_frame(c, 8, "\x0f\xa1" "bye", 5);              /* 4001 */
                free(payload);
                uint8_t drain[256];
                while (read(c, drain, sizeof(drain)) > 0) {}
                break;
            }
            write_frame(c, opcode, payload, len);
            free(payload);
        }
        close(c);
    }
}

static void wide(const char *s, uint16_t *out) { while ((*out++ = (uint8_t)*s++)) {} }

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static uint32_t g_events[64], g_info[64][2];
static int g_event_count, g_seen;
static void BEER_MSABI on_status(void *handle, uint64_t context, uint32_t status, void *info, uint32_t length)
{
    (void)handle; (void)context;
    pthread_mutex_lock(&g_lock);
    if (g_event_count < 64) {
        g_info[g_event_count][0] = g_info[g_event_count][1] = 0;
        if ((status == 0x00080000u || status == 0x00100000u) && info && length >= 8) memcpy(g_info[g_event_count], info, 8);
        if (status == 0x00200000u) { g_info[g_event_count][0] = ((uint32_t *)info)[2]; g_info[g_event_count][1] = ((uint32_t *)info)[4]; }
        g_events[g_event_count++] = status;
    }
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
}
static uint32_t wait_event(uint32_t info[2])
{
    pthread_mutex_lock(&g_lock);
    while (g_event_count <= g_seen) pthread_cond_wait(&g_cond, &g_lock);
    const int i = g_seen++;
    if (info) { info[0] = g_info[i][0]; info[1] = g_info[i][1]; }
    pthread_mutex_unlock(&g_lock);
    return g_events[i];
}

static void *upgrade(void *connect, int async)
{
    uint16_t get[8], path[32], hdr[64];
    wide("GET", get); wide("/ws?x=1", path);
    void *r = beer_WinHttpOpenRequest(connect, get, path, NULL, NULL, NULL, 0);
    assert(r && beer_WinHttpSetOption(r, 114, NULL, 0));
    wide("X-Token: abc", hdr);
    assert(beer_WinHttpAddRequestHeaders(r, hdr, 0xffffffffu, 0x20000000u));
    if (async) assert(beer_WinHttpSetStatusCallback(r, on_status, 0xffffffffu, 0) != (BeerWinHttpStatusCallback)(intptr_t)-1);
    assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0));
    if (async) assert(wait_event(NULL) == 0x00400000u);
    assert(beer_WinHttpReceiveResponse(r, NULL));
    if (async) assert(wait_event(NULL) == 0x00020000u);
    uint32_t code = 0, size = 4;
    assert(beer_WinHttpQueryHeaders(r, 19 | 0x20000000u, NULL, &code, &size, NULL) && code == 101);
    uint16_t name[32], text[32];
    wide("X-Seen-Token", name); size = sizeof(text);
    assert(beer_WinHttpQueryHeaders(r, 0xffff, name, text, &size, NULL) && text[0] == 'a' && text[2] == 'c');
    void *ws = beer_WinHttpWebSocketCompleteUpgrade(r, 77);
    assert(ws);
    if (async) assert(wait_event(NULL) == 0x00000400u);            /* HANDLE_CREATED for the WebSocket */
    assert(beer_WinHttpCloseHandle(r));                             /* the request may go; the socket stays */
    if (async) assert(wait_event(NULL) == 0x00000800u);
    return ws;
}

int main(void)
{
    beer_winhttp_configure(set_error, start_worker);
    setenv("BEER_WINHTTP_NETWORK", "1", 1);
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    assert(!bind(listener, (struct sockaddr *)&addr, sizeof(addr)) && !listen(listener, 8));
    socklen_t alen = sizeof(addr);
    getsockname(listener, (struct sockaddr *)&addr, &alen);
    pthread_t server;
    pthread_create(&server, NULL, serve, (void *)(intptr_t)listener);
    uint16_t host[32], agent[16];
    wide("127.0.0.1", host); wide("Beer-Test/1", agent);

    {   /* Synchronous. */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
        void *c = beer_WinHttpConnect(s, host, ntohs(addr.sin_port), 0);
        void *ws = upgrade(c, 0);
        assert(!beer_WinHttpWebSocketSend(ws, 2, "hello", 5));
        char buf[4096]; uint32_t n = 0, type = 9;
        assert(!beer_WinHttpWebSocketReceive(ws, buf, sizeof(buf), &n, &type) && n == 5 && type == 2 && !memcmp(buf, "hello", 5));
        static uint8_t big[70000], back[70000];
        for (size_t i = 0; i < sizeof(big); ++i) big[i] = (uint8_t)(i * 7);
        assert(!beer_WinHttpWebSocketSend(ws, 0, big, sizeof(big)));
        size_t total = 0;
        int fragments = 0;
        for (;;) {
            assert(!beer_WinHttpWebSocketReceive(ws, back + total, 4096 < sizeof(back) - total ? 4096 : (uint32_t)(sizeof(back) - total), &n, &type));
            total += n;
            if (type == 1) { ++fragments; continue; }
            assert(type == 0);
            break;
        }
        assert(total == sizeof(big) && fragments > 0 && !memcmp(big, back, sizeof(big)));
        uint16_t status = 0; uint32_t consumed = 0;
        assert(beer_WinHttpWebSocketQueryCloseStatus(ws, &status, buf, sizeof(buf), &consumed) == 4317);   /* not closed yet */
        assert(!beer_WinHttpWebSocketClose(ws, 1000, "done", 4));
        assert(!beer_WinHttpWebSocketQueryCloseStatus(ws, &status, buf, sizeof(buf), &consumed) && status == 1000 && consumed == 4 && !memcmp(buf, "done", 4));
        assert(beer_WinHttpWebSocketSend(ws, 2, "x", 1) == 4317);     /* after close */
        assert(beer_WinHttpWebSocketSend(ws, 4, "x", 1) == 87);       /* the close type is not a send type */
        assert(beer_WinHttpCloseHandle(ws) && beer_WinHttpCloseHandle(c) && beer_WinHttpCloseHandle(s));
        puts("winhttp websocket sync (echo, fragments, ping, client close): PASS");
    }
    {   /* Asynchronous: a pending receive, a send, the server's close. */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0x10000000u);
        void *c = beer_WinHttpConnect(s, host, ntohs(addr.sin_port), 0);
        void *ws = upgrade(c, 1);
        static char buf[256];
        uint32_t info[2];
        assert(!beer_WinHttpWebSocketReceive(ws, buf, sizeof(buf), NULL, NULL));
        assert(!beer_WinHttpWebSocketSend(ws, 2, "hi", 2));
        uint32_t e1 = wait_event(info), i1[2] = { info[0], info[1] };
        uint32_t e2 = wait_event(info), i2[2] = { info[0], info[1] };
        if (e1 == 0x00080000u) { uint32_t t = e1; e1 = e2; e2 = t; uint32_t a = i1[0], b = i1[1]; i1[0] = i2[0]; i1[1] = i2[1]; i2[0] = a; i2[1] = b; }
        assert(e1 == 0x00100000u && i1[0] == 2 && i1[1] == 2);                  /* WRITE_COMPLETE {2 bytes, UTF8} */
        assert(e2 == 0x00080000u && i2[0] == 2 && i2[1] == 2 && !memcmp(buf, "hi", 2)); /* READ_COMPLETE */
        assert(!beer_WinHttpWebSocketReceive(ws, buf, sizeof(buf), NULL, NULL));
        assert(!beer_WinHttpWebSocketSend(ws, 2, "close-me", 8));
        e1 = wait_event(info); i1[0] = info[0]; i1[1] = info[1];
        e2 = wait_event(info); i2[0] = info[0]; i2[1] = info[1];
        if (e1 == 0x00080000u) { uint32_t t = e1; e1 = e2; e2 = t; uint32_t a = i1[0], b = i1[1]; i1[0] = i2[0]; i1[1] = i2[1]; i2[0] = a; i2[1] = b; }
        assert(e1 == 0x00100000u);
        assert(e2 == 0x00080000u && i2[0] == 0 && i2[1] == 4);                  /* the close buffer type */
        uint16_t status = 0; uint32_t consumed = 0;
        assert(!beer_WinHttpWebSocketQueryCloseStatus(ws, &status, buf, sizeof(buf), &consumed) && status == 4001 && consumed == 3);
        assert(!beer_WinHttpWebSocketShutdown(ws, 1000, NULL, 0));
        assert(wait_event(NULL) == 0x04000000u);                                /* SHUTDOWN_COMPLETE */
        assert(beer_WinHttpCloseHandle(ws));
        assert(wait_event(NULL) == 0x00000800u);
        beer_WinHttpCloseHandle(c); beer_WinHttpCloseHandle(s);
        puts("winhttp websocket async (notifications, server close, shutdown): PASS");
    }
    {   /* A refused upgrade is an ordinary response. */
        void *s = beer_WinHttpOpen(agent, 1, NULL, NULL, 0);
        void *c = beer_WinHttpConnect(s, host, ntohs(addr.sin_port), 0);
        uint16_t get[8], path[16];
        wide("GET", get); wide("/plain", path);
        void *r = beer_WinHttpOpenRequest(c, get, path, NULL, NULL, NULL, 0);
        assert(beer_WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0) && beer_WinHttpReceiveResponse(r, NULL));
        uint32_t code = 0, size = 4;
        assert(beer_WinHttpQueryHeaders(r, 19 | 0x20000000u, NULL, &code, &size, NULL) && code == 400);
        assert(!beer_WinHttpWebSocketCompleteUpgrade(r, 0) && g_error == 12019);
        beer_WinHttpCloseHandle(r); beer_WinHttpCloseHandle(c); beer_WinHttpCloseHandle(s);
        puts("winhttp websocket not upgraded: PASS");
    }
    return 0;
}

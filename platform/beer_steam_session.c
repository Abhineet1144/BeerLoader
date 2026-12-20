#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "beer_steam_session.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_OWNED 8192
#define REPLY_TIMEOUT_S 30

static struct {
    pthread_mutex_t lock;
    int fd;
    int active;
    uint32_t appid;
    uint64_t steamid;
    char persona[128];
    uint32_t *owned;
    size_t owned_count;
    unsigned next_id;
    char *pending;               /* received bytes not yet split into lines */
    size_t pending_len;
    char *events[256];           /* matchmaking event lines kept for the game (oldest first) */
    unsigned event_count;
    char *p2p[256];              /* peer-to-peer signaling lines (p2p_event, p2p_fail), oldest first */
    unsigned p2p_count;
    char *invites[16];           /* lobby_invite lines, oldest first */
    unsigned invite_count;
} g = { PTHREAD_MUTEX_INITIALIZER, -1, 0, 0, 0, "", NULL, 0, 1, NULL, 0, { NULL }, 0, { NULL }, 0, { NULL }, 0 };

static pthread_once_t session_trace_once = PTHREAD_ONCE_INIT;
static int session_trace_enabled;

static void session_trace_init(void)
{
    const char *value = getenv("BEER_STEAM_SESSION_TRACE");
    session_trace_enabled = value && !strcmp(value, "1");
}

struct session_trace {
    struct timespec start;
    int enabled, timed;
};

static struct session_trace session_trace_begin(void)
{
    int saved_errno = errno;
    struct session_trace trace = {0};
    pthread_once(&session_trace_once, session_trace_init);
    trace.enabled = session_trace_enabled;
    if (trace.enabled) trace.timed = !clock_gettime(CLOCK_MONOTONIC, &trace.start);
    errno = saved_errno;
    return trace;
}

/* Return literals only: never print caller-controlled operation/field/reply text. */
static const char *session_trace_op(const char *op)
{
    static const char *const allowed[] = {
        "game_session", "games_played", "auth_ticket", "web_api_ticket",
        "cancel_auth_ticket", "app_ticket", "app_dlc", "mms_request", "mms_send",
        "networking_config", "networking_certificate", "p2p_send", "invite_lobby"
    };
    if (op) {
        if (!strcmp(op, "encrypted_ticket")) return "encrypted_app_ticket";
        for (size_t i = 0; i < sizeof(allowed) / sizeof(*allowed); i++)
            if (!strcmp(op, allowed[i])) return allowed[i];
    }
    return "other";
}

/* Caller holds g.lock. replied is transport matching only, NOT authenticated success.
 * active is the pre-existing local cache, before any caller processes this reply.
 * A failed monotonic clock sample is represented by elapsed_us=0. */
static void session_trace_end(struct session_trace trace, const char *op, int replied)
{
    int saved_errno = errno;
    if (trace.enabled) {
        struct timespec end;
        unsigned long long elapsed_us = 0;
        if (trace.timed && !clock_gettime(CLOCK_MONOTONIC, &end)) {
            time_t seconds = end.tv_sec - trace.start.tv_sec;
            long nanos = end.tv_nsec - trace.start.tv_nsec;
            if (nanos < 0) { seconds--; nanos += 1000000000L; }
            if (seconds >= 0)
                elapsed_us = (unsigned long long)seconds * 1000000ULL + (unsigned long long)nanos / 1000ULL;
        }
        fprintf(stderr, "[STEAM-SESSION-TRACE] op=%s elapsed_us=%llu replied=%d active=%d\n",
                session_trace_op(op), elapsed_us, !!replied, !!g.active);
    }
    errno = saved_errno;
}

/* Keeps a broadcast line the game must see later (matchmaking events); others are dropped. Takes the line. */
static void keep_event_line(char *line)
{
    if (strstr(line, "\"event\":\"lobby_invite\"")) {
        if (g.invite_count == sizeof(g.invites) / sizeof(*g.invites)) {
            free(g.invites[0]);
            memmove(g.invites, g.invites + 1, sizeof(g.invites) - sizeof(*g.invites));
            g.invite_count--;
        }
        g.invites[g.invite_count++] = line;
        return;
    }
    if (strstr(line, "\"event\":\"p2p_event\"") || strstr(line, "\"event\":\"p2p_fail\"")) {
        if (g.p2p_count == sizeof(g.p2p) / sizeof(*g.p2p)) {
            free(g.p2p[0]);
            memmove(g.p2p, g.p2p + 1, sizeof(g.p2p) - sizeof(*g.p2p));
            g.p2p_count--;
        }
        g.p2p[g.p2p_count++] = line;
        return;
    }
    if (!strstr(line, "\"event\":\"mms_event\"")) { free(line); return; }
    if (g.event_count == sizeof(g.events) / sizeof(*g.events)) {      /* full: drop the oldest */
        free(g.events[0]);
        memmove(g.events, g.events + 1, sizeof(g.events) - sizeof(*g.events));
        g.event_count--;
    }
    g.events[g.event_count++] = line;
}

/* Splits complete lines out of g.pending; returns the line containing want (caller frees) or NULL. */
static char *take_lines(const char *want)
{
    for (;;) {
        char *newline = g.pending ? memchr(g.pending, '\n', g.pending_len) : NULL;
        if (!newline) return NULL;
        size_t len = (size_t)(newline - g.pending);
        char *line = malloc(len + 1);
        if (!line) return NULL;
        memcpy(line, g.pending, len);
        line[len] = 0;
        memmove(g.pending, newline + 1, g.pending_len - len - 1);
        g.pending_len -= len + 1;
        if (want && strstr(line, want)) return line;
        keep_event_line(line);
    }
}

int beer_steam_session_socket_path(char *out, size_t cap)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    int n = runtime && *runtime ? snprintf(out, cap, "%s/beer/steam.sock", runtime)
                                : snprintf(out, cap, "/tmp/beer-%d/steam.sock", (int)getuid());
    return n > 0 && (size_t)n < cap;
}

static int connect_provider(void)
{
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!beer_steam_session_socket_path(addr.sun_path, sizeof(addr.sun_path))) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr))) { close(fd); return -1; }
    struct timeval tv = { REPLY_TIMEOUT_S, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* Value of a top-level key in one JSON line: a string (unescaped into out) or a bare number. */
static int json_value(const char *json, const char *key, char *out, size_t cap)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\":", key);
    const char *p = strstr(json, pattern);
    if (!p || !cap) return 0;
    p += strlen(pattern);
    size_t n = 0;
    if (*p == '"') {
        for (p++; *p && *p != '"'; p++) {
            char c = *p;
            if (c == '\\' && p[1]) c = *++p;
            if (n + 1 < cap) out[n++] = c;
        }
    } else {
        while (*p && *p != ',' && *p != '}' && n + 1 < cap) out[n++] = *p++;
    }
    out[n] = 0;
    return 1;
}

/* Sends a request and returns the reply line carrying the same id (other broadcast events, such as
 * download progress, are skipped). Caller holds the lock and frees the line. */
static char *request(const char *op, const char *fields)
{
    struct session_trace trace = session_trace_begin();
    if (g.fd < 0 && (g.fd = connect_provider()) < 0) {
        session_trace_end(trace, op, 0);
        return NULL;
    }
    char id[32];
    /* Provider replies are broadcast: different game processes must not reuse game1/game2. */
    snprintf(id, sizeof(id), "game%ld-%u", (long)getpid(), g.next_id++);
    char *line = NULL;
    int n = asprintf(&line, "{\"op\":\"%s\",\"id\":\"%s\"%s%s}\n", op, id, fields ? "," : "",
                     fields ? fields : "");
    if (n <= 0 || send(g.fd, line, (size_t)n, MSG_NOSIGNAL) != n) { free(line); goto lost; }
    free(line);
    char want[64];
    snprintf(want, sizeof(want), "\"id\":\"%s\"", id);
    for (;;) {
        char *reply = take_lines(want);
        if (reply) {
            session_trace_end(trace, op, 1);
            return reply;
        }
        char chunk[16384];
        ssize_t got = recv(g.fd, chunk, sizeof(chunk), 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            fprintf(stderr, "[STEAM] provider request %s failed: %s\n", op,
                got == 0 ? "connection closed" : strerror(errno));
            goto lost;
        }
        char *grown = realloc(g.pending, g.pending_len + (size_t)got);
        if (!grown) goto lost;
        g.pending = grown;
        memcpy(g.pending + g.pending_len, chunk, (size_t)got);
        g.pending_len += (size_t)got;
    }
lost:
    if (g.fd >= 0) close(g.fd);
    g.fd = -1;
    free(g.pending);
    g.pending = NULL;
    g.pending_len = 0;
    session_trace_end(trace, op, 0);
    return NULL;
}

static int reply_ok(const char *reply, char *err, size_t errlen)
{
    char ok[8] = "";
    if (reply && json_value(reply, "ok", ok, sizeof(ok)) && !strcmp(ok, "true")) return 1;
    if (err && errlen) {
        if (!reply) snprintf(err, errlen, "the Beer Steam provider is not running");
        else if (!json_value(reply, "error", err, errlen)) snprintf(err, errlen, "the Steam provider refused");
    }
    return 0;
}

int beer_steam_session_open(uint32_t appid, char *err, size_t errlen)
{
    char fields[64];
    snprintf(fields, sizeof(fields), "\"appid\":\"%u\"", appid);
    pthread_mutex_lock(&g.lock);
    char *reply = request("game_session", fields);
    int ok = reply_ok(reply, err, errlen);
    if (ok) {
        char text[64] = "";
        json_value(reply, "steamid", text, sizeof(text));
        g.steamid = strtoull(text, NULL, 10);
        json_value(reply, "persona", g.persona, sizeof(g.persona));
        free(g.owned);
        g.owned = calloc(MAX_OWNED, sizeof(*g.owned));
        g.owned_count = 0;
        const char *list = strstr(reply, "\"owned\":[");
        for (const char *p = list ? list + 9 : NULL; p && g.owned && *p && *p != ']' && g.owned_count < MAX_OWNED;) {
            char *end;
            unsigned long id = strtoul(p, &end, 10);
            if (end == p) break;
            g.owned[g.owned_count++] = (uint32_t)id;
            p = *end == ',' ? end + 1 : end;
        }
        g.appid = appid;
        g.active = g.steamid != 0;
        if (!g.active && err) snprintf(err, errlen, "the provider returned no SteamID");
        ok = g.active;
    }
    pthread_mutex_unlock(&g.lock);
    free(reply);
    return ok;
}

int beer_steam_session_active(void)
{
    pthread_mutex_lock(&g.lock);
    int active = g.active;
    pthread_mutex_unlock(&g.lock);
    return active;
}

uint64_t beer_steam_session_steamid(void)
{
    pthread_mutex_lock(&g.lock);
    uint64_t id = g.active ? g.steamid : 0;
    pthread_mutex_unlock(&g.lock);
    return id;
}

const char *beer_steam_session_persona(void)
{
    return g.active ? g.persona : "";
}

int beer_steam_session_owns(uint32_t appid)
{
    pthread_mutex_lock(&g.lock);
    int owned = 0;
    for (size_t i = 0; g.active && i < g.owned_count && !owned; i++) owned = g.owned[i] == appid;
    pthread_mutex_unlock(&g.lock);
    return owned;
}

static size_t ticket_request(const char *op, uint32_t appid, const void *userdata, size_t userdata_len,
                             uint8_t *out, size_t cap)
{
    char fields[2200];
    int n = snprintf(fields, sizeof(fields), "\"appid\":\"%u\"", appid);
    if (userdata && userdata_len && userdata_len <= 1024) {
        n += snprintf(fields + n, sizeof(fields) - (size_t)n, ",\"userdata\":\"");
        for (size_t i = 0; i < userdata_len; i++)
            n += snprintf(fields + n, sizeof(fields) - (size_t)n, "%02x", ((const uint8_t *)userdata)[i]);
        snprintf(fields + n, sizeof(fields) - (size_t)n, "\"");
    }
    pthread_mutex_lock(&g.lock);
    int active = g.active;
    char *reply = active ? request(op, fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    char err[256];
    size_t len = 0;
    if (!active) {
        fprintf(stderr, "[STEAM] %s for app %u: no Steam session is open\n", op, appid);
        return 0;
    }
    if (reply_ok(reply, err, sizeof(err))) {
        const char *hex = strstr(reply, "\"ticket\":\"");
        for (hex = hex ? hex + 10 : NULL; hex && hex[0] && hex[1] && hex[0] != '"' && len < cap; hex += 2) {
            unsigned value;
            if (sscanf(hex, "%2x", &value) != 1) break;
            out[len++] = (uint8_t)value;
        }
        if (hex && *hex != '"') len = 0;       /* did not fit */
    } else {
        fprintf(stderr, "[STEAM] %s for app %u failed: %s\n", op, appid, err);
    }
    free(reply);
    return len;
}

/* Auth session or Web API ticket from the provider: op "auth_ticket" or "web_api_ticket". */
static size_t session_ticket(const char *op, uint32_t appid, const char *identity, uint8_t *out, size_t cap,
                             uint32_t *handle)
{
    char fields[400], escaped[260];
    size_t e = 0;
    for (const char *c = identity ? identity : ""; *c && e + 7 < sizeof(escaped); ++c) {
        const unsigned char ch = (unsigned char)*c;
        if (ch == '"' || ch == '\\') { escaped[e++] = '\\'; escaped[e++] = (char)ch; }
        else if (ch >= 0x20) escaped[e++] = (char)ch;
    }
    escaped[e] = 0;
    if (identity) snprintf(fields, sizeof(fields), "\"appid\":\"%u\",\"identity\":\"%s\"", appid, escaped);
    else snprintf(fields, sizeof(fields), "\"appid\":\"%u\"", appid);
    pthread_mutex_lock(&g.lock);
    char *reply = g.active ? request(op, fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    char err[256], text[32] = "";
    size_t len = 0;
    *handle = 0;
    if (reply_ok(reply, err, sizeof(err))) {
        json_value(reply, "handle", text, sizeof(text));
        *handle = (uint32_t)strtoul(text, NULL, 10);
        const char *hex = strstr(reply, "\"ticket\":\"");
        for (hex = hex ? hex + 10 : NULL; hex && hex[0] && hex[1] && hex[0] != '"' && len < cap; hex += 2) {
            unsigned value;
            if (sscanf(hex, "%2x", &value) != 1) break;
            out[len++] = (uint8_t)value;
        }
        if (!hex || *hex != '"' || !*handle) len = 0;
    } else {
        fprintf(stderr, "[STEAM] %s for app %u failed: %s\n", op, appid, err);
    }
    free(reply);
    return len;
}

size_t beer_steam_session_auth_ticket(uint32_t appid, uint8_t *out, size_t cap, uint32_t *handle)
{
    return session_ticket("auth_ticket", appid, NULL, out, cap, handle);
}

size_t beer_steam_session_web_api_ticket(uint32_t appid, const char *identity, uint8_t *out, size_t cap,
                                         uint32_t *handle)
{
    return session_ticket("web_api_ticket", appid, identity ? identity : "", out, cap, handle);
}

void beer_steam_session_cancel_auth_ticket(uint32_t appid, uint32_t handle)
{
    char fields[96];
    snprintf(fields, sizeof(fields), "\"appid\":\"%u\",\"handle\":\"%u\"", appid, handle);
    pthread_mutex_lock(&g.lock);
    char *reply = g.active ? request("cancel_auth_ticket", fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    free(reply);
}

int beer_steam_session_app_dlc(uint32_t appid, char *dlc, size_t dlc_cap, char *languages, size_t languages_cap)
{
    char fields[64];
    snprintf(fields, sizeof(fields), "\"appid\":\"%u\"", appid);
    pthread_mutex_lock(&g.lock);
    char *reply = g.active ? request("app_dlc", fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    int ok = reply_ok(reply, NULL, 0);
    if (ok) {
        if (!json_value(reply, "dlc", dlc, dlc_cap)) dlc[0] = 0;
        if (!json_value(reply, "languages", languages, languages_cap)) languages[0] = 0;
    }
    free(reply);
    return ok;
}

size_t beer_steam_session_app_ticket(uint32_t appid, uint8_t *out, size_t cap)
{
    return ticket_request("app_ticket", appid, NULL, 0, out, cap);
}

size_t beer_steam_session_encrypted_ticket(uint32_t appid, const void *userdata, size_t userdata_len,
                                           uint8_t *out, size_t cap)
{
    return ticket_request("encrypted_ticket", appid, userdata, userdata_len, out, cap);
}

/* ---- Matchmaking relay ---- */

static char *hex_of(const void *data, size_t len)
{
    char *text = malloc(len * 2 + 1);
    if (!text) return NULL;
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        text[2 * i] = digits[((const uint8_t *)data)[i] >> 4];
        text[2 * i + 1] = digits[((const uint8_t *)data)[i] & 15];
    }
    text[2 * len] = 0;
    return text;
}

/* Decodes the hex string value of key in line into out; returns the byte count, -1 if absent or too big. */
static long hex_field(const char *line, const char *key, uint8_t *out, size_t cap)
{
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
    const char *hex = strstr(line, pattern);
    if (!hex) return -1;
    hex += strlen(pattern);
    size_t len = 0;
    for (; hex[0] && hex[1] && hex[0] != '"'; hex += 2) {
        unsigned value;
        if (len >= cap || sscanf(hex, "%2x", &value) != 1) return -1;
        out[len++] = (uint8_t)value;
    }
    return *hex == '"' ? (long)len : -1;
}

static char *mms_line(const char *op, uint32_t appid, uint32_t emsg, const void *body, size_t len)
{
    char *hex = hex_of(body, len), *fields = NULL;
    if (!hex) return NULL;
    if (asprintf(&fields, "\"appid\":\"%u\",\"emsg\":\"%u\",\"body\":\"%s\"", appid, emsg, hex) < 0) fields = NULL;
    free(hex);
    pthread_mutex_lock(&g.lock);
    char *reply = fields && g.active ? request(op, fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    free(fields);
    return reply;
}

long beer_steam_session_mms_request(uint32_t appid, uint32_t emsg, const void *body, size_t len,
                                    uint8_t *out, size_t cap)
{
    char *reply = mms_line("mms_request", appid, emsg, body, len);
    char err[256];
    long got = -1;
    if (reply_ok(reply, err, sizeof(err))) got = hex_field(reply, "body", out, cap);
    else fprintf(stderr, "[STEAM] matchmaking request %u for app %u failed: %s\n", emsg, appid, err);
    free(reply);
    return got;
}

int beer_steam_session_mms_send(uint32_t appid, uint32_t emsg, const void *body, size_t len)
{
    char *reply = mms_line("mms_send", appid, emsg, body, len);
    char err[256];
    int ok = reply_ok(reply, err, sizeof(err));
    if (!ok) fprintf(stderr, "[STEAM] matchmaking message %u for app %u failed: %s\n", emsg, appid, err);
    free(reply);
    return ok;
}

int beer_steam_session_games_played(uint32_t appid, uint32_t pid)
{
    char fields[96], err[256];
    snprintf(fields, sizeof(fields), "\"appid\":\"%u\",\"pid\":\"%u\"", appid, pid);
    pthread_mutex_lock(&g.lock);
    char *reply = g.active ? request("games_played", fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    int ok = reply_ok(reply, err, sizeof(err));
    if (!ok) fprintf(stderr, "[STEAM] games_played for app %u failed: %s\n", appid, err);
    free(reply);
    return ok;
}

/* Collects what the provider sent since the last request (caller holds the lock). */
static void collect_pending_locked(void)
{
    if (g.fd >= 0) {
        for (;;) {
            char chunk[16384];
            ssize_t got = recv(g.fd, chunk, sizeof(chunk), MSG_DONTWAIT);
            if (got <= 0) break;
            char *grown = realloc(g.pending, g.pending_len + (size_t)got);
            if (!grown) break;
            g.pending = grown;
            memcpy(g.pending + g.pending_len, chunk, (size_t)got);
            g.pending_len += (size_t)got;
        }
        take_lines(NULL);
    }
}

long beer_steam_session_networking_config(uint32_t appid, uint8_t *out, size_t cap, char *err, size_t errlen)
{
    if (!out || !cap) return -1;
    char fields[64];
    snprintf(fields, sizeof(fields), "\"appid\":\"%u\"", appid);
    pthread_mutex_lock(&g.lock);
    char *reply = g.active ? request("networking_config", fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    long length = reply_ok(reply, err, errlen) ? hex_field(reply, "body", out, cap) : -1;
    free(reply);
    return length;
}

long beer_steam_session_networking_certificate(uint32_t appid, const uint8_t key[32],
                                               uint8_t *out, size_t cap, char *err, size_t errlen)
{
    if (!key || !out || !cap) return -1;
    char *hex = hex_of(key, 32), *fields = NULL;
    if (!hex) return -1;
    if (asprintf(&fields, "\"appid\":\"%u\",\"key\":\"%s\"", appid, hex) < 0) fields = NULL;
    free(hex);
    pthread_mutex_lock(&g.lock);
    char *reply = fields && g.active ? request("networking_certificate", fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    free(fields);
    long length = reply_ok(reply, err, errlen) ? hex_field(reply, "body", out, cap) : -1;
    free(reply);
    return length;
}

int beer_steam_session_p2p_send(uint32_t appid, uint64_t dest, const void *body, size_t len)
{
    char *hex = hex_of(body, len), *fields = NULL;
    if (!hex) return 0;
    if (asprintf(&fields, "\"appid\":\"%u\",\"dest\":\"%llu\",\"body\":\"%s\"", appid,
                 (unsigned long long)dest, hex) < 0) fields = NULL;
    free(hex);
    pthread_mutex_lock(&g.lock);
    char *reply = fields && g.active ? request("p2p_send", fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    free(fields);
    char err[256];
    const int ok = reply_ok(reply, err, sizeof(err));
    if (!ok) fprintf(stderr, "[STEAM-NET] signaling to %llu for app %u failed: %s\n", (unsigned long long)dest, appid, err);
    free(reply);
    return ok;
}

long beer_steam_session_next_p2p_event(uint64_t *src, uint64_t *dest, uint32_t *appid, int *failed,
                                       uint8_t *out, size_t cap)
{
    if (pthread_mutex_trylock(&g.lock)) return -1;
    collect_pending_locked();
    long len = -1;
    while (g.p2p_count && len < 0) {
        char *line = g.p2p[0];
        memmove(g.p2p, g.p2p + 1, (g.p2p_count - 1) * sizeof(*g.p2p));
        g.p2p_count--;
        char text[32] = "";
        json_value(line, "src", text, sizeof(text));
        *src = strtoull(text, NULL, 10);
        json_value(line, "dest", text, sizeof(text));
        *dest = strtoull(text, NULL, 10);
        json_value(line, "appid", text, sizeof(text));
        *appid = (uint32_t)strtoul(text, NULL, 10);
        *failed = strstr(line, "\"event\":\"p2p_fail\"") != NULL;
        if (*failed) {
            json_value(line, "reason", text, sizeof(text));
            uint32_t reason = (uint32_t)strtoul(text, NULL, 10);
            if (cap >= 4) memcpy(out, &reason, 4);
            len = 4;
        } else {
            len = hex_field(line, "body", out, cap);
        }
        free(line);
    }
    pthread_mutex_unlock(&g.lock);
    return len;
}

long beer_steam_session_next_mms_event(uint32_t *emsg, uint8_t *out, size_t cap)
{
    /* Called from the game's callback pump: never wait behind a request that is waiting for Steam (its reply
     * loop queues the events that arrive meanwhile). */
    if (pthread_mutex_trylock(&g.lock)) return -1;
    collect_pending_locked();
    long len = -1;
    while (g.event_count && len < 0) {
        char *line = g.events[0];
        memmove(g.events, g.events + 1, (g.event_count - 1) * sizeof(*g.events));
        g.event_count--;
        char text[16] = "";
        json_value(line, "emsg", text, sizeof(text));
        *emsg = (uint32_t)strtoul(text, NULL, 10);
        len = hex_field(line, "body", out, cap);
        free(line);
    }
    pthread_mutex_unlock(&g.lock);
    return len;
}

int beer_steam_session_invite_lobby(uint32_t appid, uint64_t lobby, uint64_t friend_id)
{
    char fields[160];
    snprintf(fields, sizeof(fields), "\"appid\":\"%u\",\"lobby\":\"%llu\",\"friend\":\"%llu\"", appid,
             (unsigned long long)lobby, (unsigned long long)friend_id);
    pthread_mutex_lock(&g.lock);
    char *reply = g.active ? request("invite_lobby", fields) : NULL;
    pthread_mutex_unlock(&g.lock);
    char err[256];
    const int ok = reply_ok(reply, err, sizeof(err));
    if (!ok) fprintf(stderr, "[STEAM] invite of %llu to lobby %llu failed: %s\n", (unsigned long long)friend_id,
                     (unsigned long long)lobby, reply ? err : "no Steam session is open");
    else fprintf(stderr, "[STEAM] invited %llu to lobby %llu\n", (unsigned long long)friend_id, (unsigned long long)lobby);
    free(reply);
    return ok;
}

int beer_steam_session_next_invite(uint64_t *from, uint32_t *appid, uint64_t *lobby, char *name, size_t name_cap)
{
    if (pthread_mutex_trylock(&g.lock)) return 0;
    if (g.fd >= 0) collect_pending_locked();
    int found = 0;
    if (g.invite_count) {
        char *line = g.invites[0];
        memmove(g.invites, g.invites + 1, (g.invite_count - 1) * sizeof(*g.invites));
        g.invite_count--;
        char text[32] = "";
        json_value(line, "from", text, sizeof(text));
        *from = strtoull(text, NULL, 10);
        json_value(line, "appid", text, sizeof(text));
        *appid = (uint32_t)strtoul(text, NULL, 10);
        json_value(line, "lobby", text, sizeof(text));
        *lobby = strtoull(text, NULL, 10);
        if (name && name_cap && !json_value(line, "name", name, name_cap)) name[0] = 0;
        free(line);
        found = *lobby != 0;
    }
    pthread_mutex_unlock(&g.lock);
    return found;
}

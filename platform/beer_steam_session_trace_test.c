/* Offline only. Include the implementation to exercise actual private request metadata,
 * unknown operations, and diagnostic clock/output failures without production test hooks.
 * This does not test a real provider, the 30s production timeout, or FH6 shutdown. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>

static int fail_clock, clock_calls;
static int test_clock_gettime(clockid_t clock, struct timespec *out)
{
    assert(clock == CLOCK_MONOTONIC);
    clock_calls++;
    if (fail_clock) { errno = EIO; return -1; }
    return clock_gettime(clock, out);
}
#define clock_gettime test_clock_gettime
#include "beer_steam_session.c"
#undef clock_gettime

static const char *labels[64];
static int replied_values[64], active_values[64], records;
static int enabled;

static void expect_record(const char *label, int replied, int active)
{
    assert(records < 64);
    labels[records] = label;
    replied_values[records] = replied;
    active_values[records++] = active;
}

static int prepare_socket(const char *payload)
{
    if (g.fd >= 0) close(g.fd);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    g.fd = pair[0];
    if (payload) {
        /* Wrong-id and broadcast secrets must not appear in the diagnostic either. */
        assert(dprintf(pair[1], "{\"id\":\"foreign-private-id\",\"persona\":\"private-persona\"}\n"
                       "{\"id\":\"game%ld-%u\",%s}\n", (long)getpid(), g.next_id, payload) > 0);
    }
    return pair[1];
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    enabled = !strcmp(argv[1], "1");
    FILE *capture = tmpfile();
    assert(capture);
    fflush(stderr);
    int original_stderr = dup(STDERR_FILENO);
    assert(original_stderr >= 0 && dup2(fileno(capture), STDERR_FILENO) >= 0);

    errno = EDOM;
    struct session_trace trace = session_trace_begin();
    assert(errno == EDOM && trace.enabled == enabled);
    /* First use freezes the exact opt-in, even if the environment changes later. */
    assert(!setenv("BEER_STEAM_SESSION_TRACE", enabled ? "0" : "1", 1));
    errno = ERANGE;
    assert(session_trace_begin().enabled == enabled && errno == ERANGE);

    static const char *const ops[] = {
        "game_session", "games_played", "auth_ticket", "web_api_ticket",
        "cancel_auth_ticket", "app_ticket", "encrypted_ticket", "mms_request",
        "mms_send", "networking_config", "networking_certificate", "p2p_send", "invite_lobby",
        "private-operation\nforged-token=secret"
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++) {
        g.active = i % 2;
        int peer = prepare_socket("\"ok\":false,\"error\":\"private-error\",\"ticket\":\"private-token\"");
        pthread_mutex_lock(&g.lock);
        errno = EDOM;
        char *reply = request(ops[i], "\"identity\":\"private-identity\",\"body\":\"private-body\"");
        assert(reply && errno == EDOM);
        pthread_mutex_unlock(&g.lock);
        char error[64];
        assert(!reply_ok(reply, error, sizeof(error)) && !strcmp(error, "private-error"));
        assert(g.active == (int)(i % 2));
        const char *label = i == 6 ? "encrypted_app_ticket" : i == 13 ? "other" : ops[i];
        expect_record(label, 1, g.active);
        free(reply);
        close(peer);
    }

    /* A transport reply with ok=true but no SteamID must not become auth success. */
    g.active = 0;
    int peer = prepare_socket("\"ok\":true,\"steamid\":\"0\",\"persona\":\"private-persona\"");
    char error[128];
    assert(!beer_steam_session_open(480, error, sizeof(error)) && !g.active);
    expect_record("game_session", 1, 0);
    close(peer);

    /* Receive timeout and EOF; local cached active stays true on transport loss. */
    g.active = 1;
    peer = prepare_socket(NULL);
    struct timeval timeout = {0, 20000};
    assert(!setsockopt(g.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    pthread_mutex_lock(&g.lock);
    assert(!request("games_played", NULL) && g.fd == -1 && g.active == 1);
    pthread_mutex_unlock(&g.lock);
    expect_record("games_played", 0, 1);
    close(peer);

    peer = prepare_socket(NULL);
    assert(!shutdown(peer, SHUT_WR));
    pthread_mutex_lock(&g.lock);
    assert(!request("auth_ticket", NULL) && g.fd == -1 && g.active == 1);
    pthread_mutex_unlock(&g.lock);
    expect_record("auth_ticket", 0, 1);
    close(peer);

    /* Send failure uses MSG_NOSIGNAL exactly as before. */
    peer = prepare_socket(NULL);
    close(peer);
    pthread_mutex_lock(&g.lock);
    errno = 0;
    assert(!request("p2p_send", NULL) && errno == EPIPE && g.fd == -1 && g.active == 1);
    pthread_mutex_unlock(&g.lock);
    expect_record("p2p_send", 0, 1);

    /* Private empty runtime directory guarantees no real provider is contacted. */
    char dir[] = "/tmp/beer-session-trace-XXXXXX";
    assert(mkdtemp(dir) && !setenv("XDG_RUNTIME_DIR", dir, 1));
    pthread_mutex_lock(&g.lock);
    errno = 0;
    assert(!request("networking_config", NULL) && errno == ENOENT && g.active == 1);
    pthread_mutex_unlock(&g.lock);
    expect_record("networking_config", 0, 1);
    assert(!rmdir(dir));

    /* Clock failures and a failing diagnostic sink may not clobber errno. */
    fail_clock = 1;
    errno = EDOM;
    trace = session_trace_begin();
    assert(errno == EDOM);
    session_trace_end(trace, "not-allowlisted", 0);
    assert(errno == EDOM);
    expect_record("other", 0, 1);
    fail_clock = 0;
    trace = session_trace_begin();
    fail_clock = 1;
    errno = ERANGE;
    session_trace_end(trace, NULL, 0);
    assert(errno == ERANGE);
    expect_record("other", 0, 1);
    fail_clock = 0;
    fflush(stderr);
    int full = open("/dev/full", O_WRONLY);
    assert(full >= 0 && dup2(full, STDERR_FILENO) >= 0);
    close(full);
    errno = EDOM;
    session_trace_end(trace, "auth_ticket", 1);
    assert(errno == EDOM);
    clearerr(stderr);
    assert(dup2(fileno(capture), STDERR_FILENO) >= 0);

    fflush(stderr);
    off_t size = lseek(fileno(capture), 0, SEEK_END);
    assert(size >= 0);
    char *text = calloc((size_t)size + 1, 1);
    assert(text && pread(fileno(capture), text, (size_t)size, 0) == size);
    int seen = 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (strncmp(line, "[STEAM-SESSION-TRACE]", 21)) continue;
        char op[64];
        unsigned long long elapsed;
        int replied, active, end = 0;
        assert(sscanf(line, "[STEAM-SESSION-TRACE] op=%63[a-z0-9_] elapsed_us=%llu replied=%d active=%d%n",
                      op, &elapsed, &replied, &active, &end) == 4);
        assert(end > 0 && !line[end] && seen < records);
        assert(!strcmp(op, labels[seen]) && replied == replied_values[seen] && active == active_values[seen]);
        if (seen == 15) assert(elapsed >= 1000); /* actual short synthetic receive timeout */
        if (seen >= records - 2) assert(elapsed == 0); /* failed clock samples */
        seen++;
    }
    assert(seen == (enabled ? records : 0));
    if (!enabled) assert(!clock_calls);
    free(text);
    fclose(capture);
    assert(dup2(original_stderr, STDERR_FILENO) >= 0);
    close(original_stderr);
    free(g.owned);
    puts("steam session trace offline tests passed");
    return 0;
}
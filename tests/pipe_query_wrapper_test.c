/* CPU-only actual included-loader wrappers. Private mkdtemp runtime, synthetic
 * local Unix pipes only; no PE execution, provider or existing runtime access.
 * No async accept worker is started: timing/completion races are not tested. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>
#include <sys/wait.h>

/* SetEvent's retained diagnostics reference this external TLS slot. There is
 * no guest SYSCALL/stack in the fixture; do not link the syscall runtime. */
__thread uint64_t beer_win32_syscall_guest_rsp;

static FILE *capture;
static int tracing;

static void expect_log(const char *operation, u64 handle, u32 timeout,
                       u32 capacity, u64 result, u32 error)
{
    assert(g_last_error == error && !fflush(stderr));
    char expected[512], actual[512];
    snprintf(expected, sizeof(expected),
             "[PIPE-QUERY] operation=%s handle=%llu timeout=%u capacity=%u return=%llu last_error=%u\n",
             operation, (unsigned long long)handle, timeout, capacity,
             (unsigned long long)result, error);
    off_t end = lseek(fileno(capture), 0, SEEK_END);
    assert(end >= 0 && (size_t)end < sizeof(actual));
    ssize_t n = pread(fileno(capture), actual, sizeof(actual) - 1, 0);
    assert(n == end);
    actual[n] = 0;
    assert(!strcmp(actual, tracing ? expected : ""));
    assert(!strstr(actual, "DO_NOT_LOG") && !strstr(actual, "private"));
    assert(!ftruncate(fileno(capture), 0));
    assert(lseek(fileno(capture), 0, SEEK_SET) == 0);
}

/* Fixture cleanup avoids pulling unrelated async-file/IOCP close machinery
 * into this GC-linked test. Pipe release itself is the real loader helper. */
static void release(u64 handle)
{
    u32 id = fh_index(handle);
    assert(g_fh_used[id]);
    beer_pipe_released(id);
    assert(!close(g_fh_fd[id]));
    g_fh_used[id] = 0;
    g_fh_fd[id] = -1;
}

static void contracts(int enabled)
{
    char runtime[] = "/tmp/beer-pipe-private-XXXXXX";
    assert(mkdtemp(runtime));
    assert(!setenv("XDG_RUNTIME_DIR", runtime, 1));
    assert(!setenv("BEER_PIPE_QUERY_TRACE", enabled ? "1" : "0", 1));
    tracing = enabled;
    capture = tmpfile();
    assert(capture && !fflush(stderr));
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);

    const char name[] = "\\\\.\\pipe\\DO_NOT_LOG_private";
    const char missing[] = "\\\\.\\pipe\\DO_NOT_LOG_missing";
    const char invalid[] = "DO_NOT_LOG_invalid";
    u16 wide[sizeof(name)];
    for (size_t i = 0; i < sizeof(name); ++i) wide[i] = (u8)name[i];
    g_last_error = 777; errno = EDOM;
    assert(beer_create_named_pipe(invalid, 0, 0) == INVALID_HANDLE_VALUE64);
    assert(errno == EDOM);
    expect_log("PIPE_CREATE", 0, 0, 0, INVALID_HANDLE_VALUE64, 123);
    /* Toggle after first call: actual wrappers share the once-only pipe cache. */
    assert(!setenv("BEER_PIPE_QUERY_TRACE", enabled ? "0" : "1", 1));
    errno = EDOM;
    assert(beer_pipe_open_client(invalid) == INVALID_HANDLE_VALUE64);
    assert(errno == EDOM);
    expect_log("PIPE_OPEN", 0, 0, 0, INVALID_HANDLE_VALUE64, 123);
    assert(beer_pipe_open_client(missing) == INVALID_HANDLE_VALUE64);
    expect_log("PIPE_OPEN", 0, 0, 0, INVALID_HANDLE_VALUE64, 2);
    errno = EDOM;
    assert(!beer_WaitNamedPipeA(invalid, UINT32_MAX) && errno == EDOM);
    expect_log("PIPE_WAIT", 0, UINT32_MAX, 0, 0, 123);
    assert(!beer_WaitNamedPipeA(missing, 0));
    expect_log("PIPE_WAIT", 0, 0, 0, 0, 121);
    assert(!beer_WaitNamedPipeA(missing, 1));
    expect_log("PIPE_WAIT", 0, 1, 0, 0, 121);
    errno = EDOM;
    assert(!beer_ConnectNamedPipe(INVALID_HANDLE_VALUE64, NULL) && errno == EDOM);
    expect_log("PIPE_CONNECT", INVALID_HANDLE_VALUE64, 0, 0, 0, 6);
    u32 count = 0xabcdef01, available = count, left = count;
    assert(!beer_PeekNamedPipe(INVALID_HANDLE_VALUE64, NULL, UINT32_MAX,
                              &count, &available, &left));
    assert(count == 0xabcdef01 && available == count && left == count);
    expect_log("PIPE_PEEK", INVALID_HANDLE_VALUE64, 0, UINT32_MAX, 0, 6);
    assert(!beer_DisconnectNamedPipe(INVALID_HANDLE_VALUE64));
    expect_log("PIPE_DISCONNECT", INVALID_HANDLE_VALUE64, 0, 0, 0, 6);

    /* A/W create wrappers reach one shared hook; no wrapper buffer/timeout
     * metadata is invented at the narrower create_named_pipe hook. */
    u64 server = beer_CreateNamedPipeA(name, 3, 1, 1, 17, 19, 23, NULL);
    assert(server != INVALID_HANDLE_VALUE64);
    expect_log("PIPE_CREATE", 0, 0, 0, server, 0);
    u64 second = beer_CreateNamedPipeW(wide, 3, 1, 1, 29, 31, 37, NULL);
    assert(second != INVALID_HANDLE_VALUE64 && second != server);
    expect_log("PIPE_CREATE", 0, 0, 0, second, 0);
    release(second);
    g_last_error = 777;
    assert(beer_WaitNamedPipeA(name, UINT32_MAX));
    expect_log("PIPE_WAIT", 0, UINT32_MAX, 0, 1, 777);
    assert(beer_WaitNamedPipeW(wide, 123));
    expect_log("PIPE_WAIT", 0, 123, 0, 1, 777);
    assert(!beer_ConnectNamedPipe(server, NULL));
    expect_log("PIPE_CONNECT", server, 0, 0, 0, 536);
    assert(!beer_PeekNamedPipe(server, NULL, 0, &count, &available, &left));
    expect_log("PIPE_PEEK", server, 0, 0, 0, 536);

    u64 client = beer_pipe_open_client(name);
    assert(client != INVALID_HANDLE_VALUE64);
    expect_log("PIPE_OPEN", 0, 0, 0, client, 0);
    /* Pending local client makes the synchronous accept deterministic. */
    assert(beer_ConnectNamedPipe(server, NULL));
    expect_log("PIPE_CONNECT", server, 0, 0, 1, 0);
    assert(!beer_ConnectNamedPipe(server, NULL));
    expect_log("PIPE_CONNECT", server, 0, 0, 0, 535);
    assert(!beer_ConnectNamedPipe(client, NULL));
    expect_log("PIPE_CONNECT", client, 0, 0, 0, 6);
    const char payload[] = "DO_NOT_LOG_payload\nprivate";
    assert(send(fh_get(client), payload, sizeof(payload), 0) == sizeof(payload));
    unsigned char buffer[sizeof(payload) + 2];
    memset(buffer, 0xa5, sizeof(buffer));
    g_last_error = 777; errno = EDOM;
    assert(beer_PeekNamedPipe(server, buffer + 1, sizeof(payload), &count, &available, &left));
    assert(errno == EDOM && !memcmp(buffer + 1, payload, sizeof(payload)));
    assert(buffer[0] == 0xa5 && buffer[sizeof(buffer) - 1] == 0xa5);
    assert(count == sizeof(payload) && available == count && left == 0);
    expect_log("PIPE_PEEK", server, 0, sizeof(payload), 1, 777);
    assert(beer_PeekNamedPipe(server, NULL, 0, &count, &available, &left));
    assert(count == 0 && available == sizeof(payload) && left == 0);
    expect_log("PIPE_PEEK", server, 0, 0, 1, 777);
    assert(!beer_DisconnectNamedPipe(client));
    expect_log("PIPE_DISCONNECT", client, 0, 0, 0, 6);
    g_last_error = 777;
    assert(beer_DisconnectNamedPipe(server));
    expect_log("PIPE_DISCONNECT", server, 0, 0, 1, 777);
    assert(!g_pipe_info[fh_index(server)].connected);
    release(client);
    release(server);

    assert(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    close(saved);
    fclose(capture);
    assert(!rmdir(beer_runtime_dir()) && !rmdir(runtime));
}

int main(void)
{
    assert(!setvbuf(stderr, NULL, _IONBF, 0));
    for (int enabled = 0; enabled <= 1; ++enabled) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) { contracts(enabled); _exit(0); }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    puts("pipe query wrappers: offline local pipe success/failure/privacy/cache tests passed (no async worker coverage)");
    return 0;
}
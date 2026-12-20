#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../platform/win32_pipe_trace.h"
#include "../platform/win32_process_trace.h"

/* Standalone helper only. Actual pipe wrappers have a separate local fixture. */
static _Thread_local uint32_t synthetic_last_error;

static void emit(enum BeerPipeQueryTraceEvent event)
{
    synthetic_last_error = UINT32_MAX;
    errno = EDOM;
    assert(beer_pipe_query_trace(&synthetic_last_error, event, UINT64_MAX,
                                UINT32_MAX, UINT32_MAX, UINT64_MAX) == UINT64_MAX);
    assert(errno == EDOM && synthetic_last_error == UINT32_MAX);
}

static void check_case(const char *value, int enabled)
{
    const char secret[] = "/private/pipe-name/key/payload\nDO_NOT_LOG";
    assert(setenv("PIPE_TEST_PRIVATE", secret, 1) == 0);
    if (value) assert(setenv("BEER_PIPE_QUERY_TRACE", value, 1) == 0);
    else assert(unsetenv("BEER_PIPE_QUERY_TRACE") == 0);
    /* Initialize the unrelated gate in the opposite state: caches must not mix. */
    assert(setenv("BEER_PROCESS_QUERY_TRACE", enabled ? "0" : "1", 1) == 0);
    beer_process_query_trace_init();
    assert(beer_process_query_trace_enabled == !enabled);

    FILE *capture = tmpfile();
    assert(capture && fflush(stderr) == 0);
    int saved_stderr = dup(STDERR_FILENO);
    assert(saved_stderr >= 0);
    assert(dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
    emit(BEER_PIPE_CREATE);
    /* Each fork starts with untouched once state; verify both cache directions. */
    assert(setenv("BEER_PIPE_QUERY_TRACE", enabled ? "0" : "1", 1) == 0);
    for (int i = 1; i < BEER_PIPE_QUERY_EVENT_COUNT; ++i)
        emit((enum BeerPipeQueryTraceEvent)i);
    emit((enum BeerPipeQueryTraceEvent)-1);
    emit(BEER_PIPE_QUERY_EVENT_COUNT);
    synthetic_last_error = 0;
    errno = ERANGE;
    assert(beer_pipe_query_trace(&synthetic_last_error, BEER_PIPE_PEEK,
                                0, 0, 0, 0) == 0);
    assert(errno == ERANGE && synthetic_last_error == 0);
    assert(fflush(stderr) == 0);
    assert(dup2(saved_stderr, STDERR_FILENO) == STDERR_FILENO);
    close(saved_stderr);

    char actual[4096];
    off_t end = lseek(fileno(capture), 0, SEEK_END);
    assert(end >= 0 && (size_t)end < sizeof(actual));
    ssize_t length = pread(fileno(capture), actual, sizeof(actual) - 1, 0);
    assert(length == end);
    actual[length] = '\0';
    fclose(capture);
    assert(!strstr(actual, secret) && !strstr(actual, "DO_NOT_LOG"));
    assert(!strstr(actual, "PIPE_TEST_PRIVATE"));
    assert(!strstr(actual, "BEER_PIPE_QUERY_TRACE"));
    if (!enabled) { assert(length == 0); return; }

    const char *const labels[] = {
        "PIPE_CREATE", "PIPE_CONNECT", "PIPE_WAIT", "PIPE_OPEN",
        "PIPE_PEEK", "PIPE_DISCONNECT"
    };
    char expected[4096] = "";
    size_t used = 0;
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
        int n = snprintf(expected + used, sizeof(expected) - used,
            "[PIPE-QUERY] operation=%s handle=18446744073709551615 "
            "timeout=4294967295 capacity=4294967295 return=18446744073709551615 "
            "last_error=4294967295\n", labels[i]);
        assert(n > 0 && (size_t)n < sizeof(expected) - used);
        used += (size_t)n;
    }
    const char zero[] = "[PIPE-QUERY] operation=PIPE_PEEK handle=0 timeout=0 capacity=0 return=0 last_error=0\n";
    assert(used + sizeof(zero) <= sizeof(expected));
    memcpy(expected + used, zero, sizeof(zero));
    /* Whole-output equality rejects extra fields, names, buffers and lines. */
    assert(strcmp(actual, expected) == 0);

    int full = open("/dev/full", O_WRONLY);
    assert(full >= 0 && dup2(full, STDERR_FILENO) == STDERR_FILENO);
    close(full);
    emit(BEER_PIPE_CONNECT);
}

int main(void)
{
    const char *const values[] = {
        NULL, "", "0", "true", "yes", "01", "10", "1 ", " 1", "1\n", "1"
    };
    assert(setvbuf(stderr, NULL, _IONBF, 0) == 0);
    /* Reference the unrelated helper without emitting or initializing its cache. */
    (void)beer_process_query_trace;
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            check_case(values[i], values[i] && strcmp(values[i], "1") == 0);
            _exit(0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    puts("pipe query trace: helper opt-in/cache/privacy/scalars/error tests passed");
    return 0;
}
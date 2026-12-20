#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../platform/win32_process_trace.h"

/* Standalone helper ONLY: no loader API wrappers, process enumeration, PE
 * path queries, provider connection or game execution is covered here. */
static _Thread_local uint32_t synthetic_last_error;

static void emit(enum BeerProcessQueryTraceEvent event)
{
    synthetic_last_error = UINT32_MAX;
    errno = EDOM;
    uint64_t result = beer_process_query_trace(&synthetic_last_error, event,
        UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT64_MAX);
    assert(result == UINT64_MAX);
    assert(errno == EDOM && synthetic_last_error == UINT32_MAX);
}

static void check_case(const char *value, int enabled)
{
    const char secret[] = "/private/process-name/command-line-password\nDO_NOT_LOG";
    assert(setenv("PROCESS_TEST_PRIVATE", secret, 1) == 0);
    if (value) assert(setenv("BEER_PROCESS_QUERY_TRACE", value, 1) == 0);
    else assert(unsetenv("BEER_PROCESS_QUERY_TRACE") == 0);

    FILE *capture = tmpfile();
    assert(capture && fflush(stderr) == 0);
    int saved_stderr = dup(STDERR_FILENO);
    assert(saved_stderr >= 0);
    assert(dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);

    emit(BEER_PROCESS_QUERY_SYSTEM);
    /* Each child starts with an untouched pthread_once; both cache directions. */
    assert(setenv("BEER_PROCESS_QUERY_TRACE", enabled ? "0" : "1", 1) == 0);
    for (int i = 1; i < BEER_PROCESS_QUERY_EVENT_COUNT; ++i)
        emit((enum BeerProcessQueryTraceEvent)i);
    emit((enum BeerProcessQueryTraceEvent)-1);
    emit(BEER_PROCESS_QUERY_EVENT_COUNT);
    /* Zero scalar/unknown fields and a successful return must remain literal. */
    synthetic_last_error = 0;
    errno = ERANGE;
    assert(beer_process_query_trace(&synthetic_last_error, BEER_PROCESS_QUERY_OPEN,
                                    0, 0, 0, 0) == 0);
    assert(errno == ERANGE && synthetic_last_error == 0);
    assert(fflush(stderr) == 0);
    assert(dup2(saved_stderr, STDERR_FILENO) == STDERR_FILENO);
    close(saved_stderr);

    char actual[8192];
    off_t end = lseek(fileno(capture), 0, SEEK_END);
    assert(end >= 0 && (size_t)end < sizeof(actual));
    ssize_t length = pread(fileno(capture), actual, sizeof(actual) - 1, 0);
    assert(length == end);
    actual[length] = '\0';
    fclose(capture);
    assert(!strstr(actual, secret) && !strstr(actual, "DO_NOT_LOG"));
    assert(!strstr(actual, "PROCESS_TEST_PRIVATE"));
    assert(!strstr(actual, "BEER_PROCESS_QUERY_TRACE"));
    if (!enabled) {
        assert(length == 0);
        return;
    }

    const char *const labels[] = {
        "NtQuerySystemInformation", "NtQueryInformationProcess", "OpenProcess",
        "CreateToolhelp32Snapshot", "GetModuleFileNameExA", "GetModuleFileNameExW",
        "GetModuleBaseNameA", "GetModuleBaseNameW",
        "QueryFullProcessImageNameA", "QueryFullProcessImageNameW"
    };
    char expected[8192] = "";
    size_t used = 0;
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
        int n = snprintf(expected + used, sizeof(expected) - used,
            "[PROCESS-QUERY] operation=%s class=4294967295 pid=4294967295 "
            "capacity=4294967295 result=18446744073709551615 last_error=4294967295\n",
            labels[i]);
        assert(n > 0 && (size_t)n < sizeof(expected) - used);
        used += (size_t)n;
    }
    const char zero[] = "[PROCESS-QUERY] operation=OpenProcess class=0 pid=0 capacity=0 result=0 last_error=0\n";
    assert(used + sizeof(zero) <= sizeof(expected));
    memcpy(expected + used, zero, sizeof(zero));
    /* Whole-output equality rejects extra fields, lines, strings or buffers. */
    assert(strcmp(actual, expected) == 0);

    int full = open("/dev/full", O_WRONLY);
    assert(full >= 0 && dup2(full, STDERR_FILENO) == STDERR_FILENO);
    close(full);
    emit(BEER_PROCESS_QUERY_INFORMATION);
}

int main(void)
{
    const char *const values[] = {
        NULL, "", "0", "true", "yes", "01", "10", "1 ", " 1", "1\n", "1"
    };
    assert(setvbuf(stderr, NULL, _IONBF, 0) == 0);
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
    puts("process query trace: helper-only opt-in/cache/privacy/scalars/error tests passed");
    return 0;
}
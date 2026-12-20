#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <regex.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../platform/win32_timer_trace.h"

/* Helper-only fixture. Does not include loader.c, run callbacks, arm timers,
 * validate scheduling, or claim coverage of the timer API call sites. */
static _Thread_local uint32_t synthetic_last_error;

static void emit(enum BeerTimerTraceEvent event, uintptr_t object,
                 uint64_t due, uint32_t period, int present)
{
    synthetic_last_error = UINT32_C(0xfedcba98);
    errno = EDOM;
    beer_timer_schedule_trace(&synthetic_last_error, event, object, due, period, present);
    assert(errno == EDOM);
    assert(synthetic_last_error == UINT32_C(0xfedcba98));
}

static void check_case(const char *value, int enabled)
{
    /* Secrets are deliberately never passed as strings to the helper. Even
     * the synthetic object's bytes must not be dereferenced or printed. */
    char secret[] = "arbitrary-private-context-password-DO-NOT-LOG";
    assert(setenv("TIMER_TEST_PRIVATE", secret, 1) == 0);
    if (value) assert(setenv("BEER_TIMER_SCHEDULE_TRACE", value, 1) == 0);
    else assert(unsetenv("BEER_TIMER_SCHEDULE_TRACE") == 0);

    FILE *capture = tmpfile();
    assert(capture);
    assert(fflush(stderr) == 0);
    int saved_stderr = dup(STDERR_FILENO);
    assert(saved_stderr >= 0);
    assert(dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);

    emit(BEER_TIMER_TP_CREATE, (uintptr_t)secret, 0, 0, 0);
    /* Cache must survive either direction of environment mutation. */
    assert(setenv("BEER_TIMER_SCHEDULE_TRACE", enabled ? "0" : "1", 1) == 0);
    for (int event = BEER_TIMER_TP_ARM; event < BEER_TIMER_TRACE_EVENT_COUNT; ++event)
        emit((enum BeerTimerTraceEvent)event, UINTPTR_MAX, UINT64_MAX, UINT32_MAX, 7);
    emit((enum BeerTimerTraceEvent)-1, 0, 0, 0, 0);
    emit(BEER_TIMER_TRACE_EVENT_COUNT, 0, 0, 0, 0);
    assert(fflush(stderr) == 0);
    assert(dup2(saved_stderr, STDERR_FILENO) == STDERR_FILENO);
    close(saved_stderr);

    char output[8192];
    ssize_t length = pread(fileno(capture), output, sizeof(output) - 1, 0);
    assert(length >= 0 && (size_t)length < sizeof(output) - 1);
    output[length] = '\0';
    fclose(capture);
    assert(!strstr(output, secret));
    assert(!strstr(output, "TIMER_TEST_PRIVATE"));
    assert(!strstr(output, "BEER_TIMER_SCHEDULE_TRACE"));
    if (!enabled) {
        assert(length == 0);
        return;
    }

    const char *const labels[] = {
        "tp-create", "tp-arm", "tp-disarm", "tp-wait-callbacks", "tp-close",
        "tp-callback-start", "tp-callback-end", "queue-create", "queue-arm",
        "queue-disarm", "queue-close", "queue-callback-start", "queue-callback-end"
    };
    regex_t fields;
    assert(regcomp(&fields,
        "^\\[TIMER-SCHEDULE\\] elapsed_ns=[0-9]+ object=0x[0-9a-f]+ "
        "event=(tp-(create|arm|disarm|wait-callbacks|close|callback-start|callback-end)|"
        "queue-(create|arm|disarm|close|callback-start|callback-end)) "
        "due_100ns=[0-9]+ period_ms=[0-9]+ callback_present=[01]$",
        REG_EXTENDED | REG_NOSUB) == 0);
    char *save = NULL;
    char *line = strtok_r(output, "\n", &save);
    uint64_t previous = 0;
    for (int i = 0; i < BEER_TIMER_TRACE_EVENT_COUNT; ++i) {
        assert(line && regexec(&fields, line, 0, NULL, 0) == 0);
        uint64_t elapsed, due;
        uintptr_t object;
        uint32_t period;
        unsigned present;
        char label[64];
        int consumed = -1;
        assert(sscanf(line, "[TIMER-SCHEDULE] elapsed_ns=%" SCNu64
                      " object=0x%" SCNxPTR " event=%63s due_100ns=%" SCNu64
                      " period_ms=%" SCNu32 " callback_present=%u%n",
                      &elapsed, &object, label, &due, &period, &present, &consumed) == 6);
        assert(consumed == (int)strlen(line));
        assert(strcmp(label, labels[i]) == 0);
        assert(elapsed >= previous);
        if (i == 0) {
            assert(elapsed == 0 && object == (uintptr_t)secret);
            assert(due == 0 && period == 0 && present == 0);
        } else {
            assert(object == UINTPTR_MAX && due == UINT64_MAX);
            assert(period == UINT32_MAX && present == 1);
        }
        previous = elapsed;
        line = strtok_r(NULL, "\n", &save);
    }
    assert(!line);
    regfree(&fields);

    /* Exercise a real failing diagnostic write as well as successful writes. */
    int full = open("/dev/full", O_WRONLY);
    assert(full >= 0);
    assert(dup2(full, STDERR_FILENO) == STDERR_FILENO);
    close(full);
    emit(BEER_TIMER_TP_ARM, 0, 0, 0, 0);
}

int main(void)
{
    const char *const values[] = { NULL, "", "0", "true", "yes", "01", "10", "1 ", " 1", "1\n", "1" };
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
    puts("timer schedule trace: helper-only opt-in/cache/privacy/fields/error tests passed");
    return 0;
}
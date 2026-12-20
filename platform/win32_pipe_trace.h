#ifndef BEER_WIN32_PIPE_TRACE_H
#define BEER_WIN32_PIPE_TRACE_H

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Diagnostic only: fixed operation labels and numeric API scalars. No guest
 * pointers, names, paths, keys, payloads or output-buffer reads. Fields absent
 * from the hooked function are zero; create/open handles are in return. */
enum BeerPipeQueryTraceEvent {
    BEER_PIPE_CREATE,
    BEER_PIPE_CONNECT,
    BEER_PIPE_WAIT,
    BEER_PIPE_OPEN,
    BEER_PIPE_PEEK,
    BEER_PIPE_DISCONNECT,
    BEER_PIPE_QUERY_EVENT_COUNT
};

static pthread_once_t beer_pipe_query_trace_once = PTHREAD_ONCE_INIT;
static int beer_pipe_query_trace_enabled;

static void beer_pipe_query_trace_init(void)
{
    const char *value = getenv("BEER_PIPE_QUERY_TRACE");
    beer_pipe_query_trace_enabled = value && value[0] == '1' && value[1] == '\0';
}

static uint64_t beer_pipe_query_trace(uint32_t *host_last_error,
                                     enum BeerPipeQueryTraceEvent event,
                                     uint64_t handle, uint32_t timeout,
                                     uint32_t capacity, uint64_t result)
{
    static const char *const labels[] = {
        "PIPE_CREATE", "PIPE_CONNECT", "PIPE_WAIT", "PIPE_OPEN",
        "PIPE_PEEK", "PIPE_DISCONNECT"
    };
    const int saved_errno = errno;
    const uint32_t saved_error = *host_last_error;
    pthread_once(&beer_pipe_query_trace_once, beer_pipe_query_trace_init);
    if (beer_pipe_query_trace_enabled && (unsigned)event < BEER_PIPE_QUERY_EVENT_COUNT)
        fprintf(stderr, "[PIPE-QUERY] operation=%s handle=%" PRIu64
                " timeout=%" PRIu32 " capacity=%" PRIu32 " return=%" PRIu64
                " last_error=%" PRIu32 "\n",
                labels[event], handle, timeout, capacity, result, saved_error);
    *host_last_error = saved_error;
    errno = saved_errno;
    return result;
}

#endif
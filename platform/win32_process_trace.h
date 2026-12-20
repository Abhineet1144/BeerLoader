#ifndef BEER_WIN32_PROCESS_TRACE_H
#define BEER_WIN32_PROCESS_TRACE_H

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Diagnostic only. No guest pointers, strings, handle/PID classification,
 * provider requests or host process reads. Unknown/not applicable scalars are
 * zero; result is the API's unmodified return, not a success interpretation. */
enum BeerProcessQueryTraceEvent {
    BEER_PROCESS_QUERY_SYSTEM,
    BEER_PROCESS_QUERY_INFORMATION,
    BEER_PROCESS_QUERY_OPEN,
    BEER_PROCESS_QUERY_SNAPSHOT,
    BEER_PROCESS_QUERY_MODULE_A,
    BEER_PROCESS_QUERY_MODULE_W,
    BEER_PROCESS_QUERY_BASE_A,
    BEER_PROCESS_QUERY_BASE_W,
    BEER_PROCESS_QUERY_IMAGE_A,
    BEER_PROCESS_QUERY_IMAGE_W,
    BEER_PROCESS_QUERY_EVENT_COUNT
};

static pthread_once_t beer_process_query_trace_once = PTHREAD_ONCE_INIT;
static int beer_process_query_trace_enabled;

static void beer_process_query_trace_init(void)
{
    const char *value = getenv("BEER_PROCESS_QUERY_TRACE");
    beer_process_query_trace_enabled = value && value[0] == '1' && value[1] == '\0';
}

static uint64_t beer_process_query_trace(uint32_t *host_last_error,
                                        enum BeerProcessQueryTraceEvent event,
                                        uint32_t info_class, uint32_t target_pid,
                                        uint32_t capacity, uint64_t result)
{
    static const char *const labels[] = {
        "NtQuerySystemInformation", "NtQueryInformationProcess", "OpenProcess",
        "CreateToolhelp32Snapshot", "GetModuleFileNameExA", "GetModuleFileNameExW",
        "GetModuleBaseNameA", "GetModuleBaseNameW",
        "QueryFullProcessImageNameA", "QueryFullProcessImageNameW"
    };
    const int saved_errno = errno;
    const uint32_t saved_error = *host_last_error;
    pthread_once(&beer_process_query_trace_once, beer_process_query_trace_init);
    if (beer_process_query_trace_enabled && (unsigned)event < BEER_PROCESS_QUERY_EVENT_COUNT)
        fprintf(stderr, "[PROCESS-QUERY] operation=%s class=%" PRIu32
                " pid=%" PRIu32 " capacity=%" PRIu32 " result=%" PRIu64
                " last_error=%" PRIu32 "\n",
                labels[event], info_class, target_pid, capacity, result, saved_error);
    *host_last_error = saved_error;
    errno = saved_errno;
    return result;
}

#endif
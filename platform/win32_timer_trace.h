#ifndef BEER_WIN32_TIMER_TRACE_H
#define BEER_WIN32_TIMER_TRACE_H

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* Host-only diagnostic inputs: no guest pointers, callback addresses or context.
 * object is an opaque numeric identity, never dereferenced. No thread ID is
 * emitted: this helper deliberately has no dependency on loader thread state. */
enum BeerTimerTraceEvent {
    BEER_TIMER_TP_CREATE, BEER_TIMER_TP_ARM, BEER_TIMER_TP_DISARM,
    BEER_TIMER_TP_WAIT, BEER_TIMER_TP_CLOSE,
    BEER_TIMER_TP_CALLBACK_START, BEER_TIMER_TP_CALLBACK_END,
    BEER_TIMER_QUEUE_CREATE, BEER_TIMER_QUEUE_ARM, BEER_TIMER_QUEUE_DISARM,
    BEER_TIMER_QUEUE_CLOSE,
    BEER_TIMER_QUEUE_CALLBACK_START, BEER_TIMER_QUEUE_CALLBACK_END,
    BEER_TIMER_TRACE_EVENT_COUNT
};

static pthread_once_t beer_timer_trace_once = PTHREAD_ONCE_INIT;
static int beer_timer_trace_enabled;
static pthread_mutex_t beer_timer_trace_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct timespec beer_timer_trace_first;
static int beer_timer_trace_started;

static void beer_timer_trace_init(void)
{
    const char *value = getenv("BEER_TIMER_SCHEDULE_TRACE");
    beer_timer_trace_enabled = value && value[0] == '1' && value[1] == '\0';
}

static void beer_timer_schedule_trace(uint32_t *host_last_error,
                                     enum BeerTimerTraceEvent event,
                                     uintptr_t object, uint64_t due_100ns,
                                     uint32_t period_ms, int callback_present)
{
    static const char *const labels[] = {
        "tp-create", "tp-arm", "tp-disarm", "tp-wait-callbacks", "tp-close",
        "tp-callback-start", "tp-callback-end",
        "queue-create", "queue-arm", "queue-disarm", "queue-close",
        "queue-callback-start", "queue-callback-end"
    };
    const int saved_errno = errno;
    const uint32_t saved_error = *host_last_error;
    pthread_once(&beer_timer_trace_once, beer_timer_trace_init);
    if (beer_timer_trace_enabled && (unsigned)event < BEER_TIMER_TRACE_EVENT_COUNT) {
        struct timespec now;
        pthread_mutex_lock(&beer_timer_trace_mutex);
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            if (!beer_timer_trace_started) {
                beer_timer_trace_first = now;
                beer_timer_trace_started = 1;
            }
            const uint64_t elapsed_ns =
                (uint64_t)(now.tv_sec - beer_timer_trace_first.tv_sec) * UINT64_C(1000000000)
                + (uint64_t)(now.tv_nsec - beer_timer_trace_first.tv_nsec);
            fprintf(stderr, "[TIMER-SCHEDULE] elapsed_ns=%" PRIu64
                    " object=0x%" PRIxPTR " event=%s due_100ns=%" PRIu64
                    " period_ms=%" PRIu32 " callback_present=%u\n",
                    elapsed_ns, object, labels[event], due_100ns, period_ms,
                    callback_present != 0);
        }
        pthread_mutex_unlock(&beer_timer_trace_mutex);
    }
    *host_last_error = saved_error;
    errno = saved_errno;
}

#endif
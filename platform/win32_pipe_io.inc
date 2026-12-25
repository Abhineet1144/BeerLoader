/* Overlapped named-pipe I/O on handles bound to a completion port (Chromium's Mojo channels, Boost.Asio).
 * An operation that cannot finish at once is queued and finished by one pump thread; per handle, reads and writes each
 * finish in the order they were issued. Every queued operation ends with one completion packet, also when it is
 * cancelled (ERROR_OPERATION_ABORTED), its handle is closed or the pipe breaks. Pipes without a port keep the polled
 * path in ReadFile/GetOverlappedResult. */
#include <sys/eventfd.h>

typedef struct BeerPipeOp {
    struct BeerPipeOp *next;
    u64 id, handle;
    WIN_OVERLAPPED *overlapped;
    u8 *buffer;
    u32 length, done;
    int write, fd;                 /* fd: our own duplicate, so a closed and reused descriptor is never touched */
} BeerPipeOp;
static BeerPipeOp *g_pipe_ops;     /* issue order */
static u64 g_pipe_op_serial;
static int g_pipe_op_wake = -1;
static pthread_mutex_t g_pipe_op_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pipe_op_cv = PTHREAD_COND_INITIALIZER;       /* some operation finished */

/* With g_pipe_op_mtx held: one attempt. 1 finished (*error is the Win32 result), 0 would block. */
static int pipe_op_attempt(BeerPipeOp *op, u32 *error)
{
    *error = 0;
    for (;;) {
        const ssize_t n = op->write ? send(op->fd, op->buffer + op->done, op->length - op->done, MSG_DONTWAIT | MSG_NOSIGNAL)
                                    : recv(op->fd, op->buffer, op->length, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n < 0 || (!op->write && n == 0 && op->length)) {   /* NO_DATA / BROKEN_PIPE */
            beer_pipe_event(op->write ? "write failed" : "read failed", op->handle, n < 0 ? errno : 0, 0);
            *error = op->write ? 232 : 109;
            return 1;
        }
        beer_pipe_dump(op->write ? "write" : "read", op->handle, op->buffer + op->done, n);
        op->done += (u32)n;
        if (!op->write || op->done == op->length) return 1;
    }
}
static void pipe_op_store(WIN_OVERLAPPED *overlapped, u32 bytes, u32 error)
{
    overlapped->InternalHigh = bytes;
    __atomic_store_n(&overlapped->Internal, error == 0 ? 0u : error == 995 ? 0xC0000120u : 0xC000014Bu, __ATOMIC_RELEASE);
    if (overlapped->hEvent & ~1ull) impl_SetEvent(overlapped->hEvent & ~1ull);
}
/* With g_pipe_op_mtx held: takes *link out of the queue and reports it. The guest may free the OVERLAPPED as soon as
 * its status is stored, so nothing reads it afterwards. */
static void pipe_op_finish(BeerPipeOp **link, u32 error)
{
    BeerPipeOp *op = *link;
    *link = op->next;
    const int packet = !(op->overlapped->hEvent & 1u);
    const u32 bytes = error ? 0 : op->done;
    pipe_op_store(op->overlapped, bytes, error);
    if (packet) iocp_file_post(op->handle, (u64)(uintptr_t)op->overlapped, bytes, error);
    close(op->fd);
    free(op);
    pthread_cond_broadcast(&g_pipe_op_cv);
}
static int pipe_op_is_first(const BeerPipeOp *op)
{
    for (const BeerPipeOp *p = g_pipe_ops; p != op; p = p->next)
        if (p->handle == op->handle && p->write == op->write) return 0;
    return 1;
}

static void *pipe_op_pump(void *unused)
{
    (void)unused;
    struct pollfd *polls = NULL;
    u64 *ids = NULL;
    size_t capacity = 0;
    for (;;) {
        size_t count = 1;
        pthread_mutex_lock(&g_pipe_op_mtx);
        size_t total = 1;
        for (BeerPipeOp *op = g_pipe_ops; op; op = op->next) ++total;
        if (total > capacity) {
            const size_t wanted = total * 2 + 64;
            struct pollfd *more = realloc(polls, wanted * sizeof(*polls));
            if (more) polls = more;
            u64 *more_ids = realloc(ids, wanted * sizeof(*ids));
            if (more_ids) ids = more_ids;
            if (more && more_ids) capacity = wanted;
        }
        if (!capacity) { pthread_mutex_unlock(&g_pipe_op_mtx); usleep(1000); continue; }
        polls[0] = (struct pollfd){ g_pipe_op_wake, POLLIN, 0 };
        for (BeerPipeOp *op = g_pipe_ops; op && count < capacity; op = op->next)
            if (pipe_op_is_first(op)) {
                polls[count] = (struct pollfd){ op->fd, op->write ? POLLOUT : POLLIN, 0 };
                ids[count++] = op->id;
            }
        pthread_mutex_unlock(&g_pipe_op_mtx);
        if (poll(polls, count, -1) <= 0) continue;
        if (polls[0].revents) { u64 drained; if (read(g_pipe_op_wake, &drained, sizeof(drained)) < 0) {} }
        pthread_mutex_lock(&g_pipe_op_mtx);
        for (size_t i = 1; i < count; ++i) {
            if (!polls[i].revents) continue;
            BeerPipeOp **link = &g_pipe_ops;
            while (*link && (*link)->id != ids[i]) link = &(*link)->next;
            u32 error;
            if (*link && pipe_op_attempt(*link, &error)) pipe_op_finish(link, error);   /* else cancelled meanwhile */
        }
        pthread_mutex_unlock(&g_pipe_op_mtx);
    }
    return NULL;
}

/* ReadFile/WriteFile on a connected pipe with a completion port. */
static u64 beer_pipe_overlapped(u64 handle, int fd, void *buffer, u32 length, u32 *transferred, WIN_OVERLAPPED *overlapped, int writing)
{
    BeerPipeOp now = { .handle = handle, .overlapped = overlapped, .buffer = buffer, .length = length, .write = writing, .fd = fd };
    if (transferred) *transferred = 0;
    overlapped->InternalHigh = 0;
    overlapped->Internal = 0x103u;
    pthread_mutex_lock(&g_pipe_op_mtx);
    BeerPipeOp **tail = &g_pipe_ops;
    int queued_before = 0;
    for (; *tail; tail = &(*tail)->next) queued_before |= (*tail)->handle == handle && (*tail)->write == writing;
    u32 error = 0;
    if (!queued_before && pipe_op_attempt(&now, &error)) {
        pthread_mutex_unlock(&g_pipe_op_mtx);
        const int event = overlapped->hEvent != 0, packet = !(overlapped->hEvent & 1u);
        const int inline_result = (file_notify_flags(handle) & 1u) || event;
        pipe_op_store(overlapped, error ? 0 : now.done, error);
        if (error) { g_last_error = error; return 0; }              /* failed at once: no packet */
        if (transferred) *transferred = now.done;
        if (packet) iocp_file_completed(handle, (u64)(uintptr_t)overlapped, now.done, 0);
        g_last_error = inline_result ? 0 : 997;                     /* ERROR_IO_PENDING, as for files (impl_ReadFile_body) */
        return inline_result;
    }
    static int started;
    BeerPipeOp *op = malloc(sizeof(*op));
    if (op) { *op = now; op->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3); }
    if (op && op->fd >= 0 && !started) {
        pthread_t thread;
        if (g_pipe_op_wake < 0) g_pipe_op_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (g_pipe_op_wake >= 0 && !pthread_create(&thread, NULL, pipe_op_pump, NULL)) { pthread_detach(thread); started = 1; }
    }
    if (!op || op->fd < 0 || !started) {
        pthread_mutex_unlock(&g_pipe_op_mtx);
        if (op && op->fd >= 0) close(op->fd);
        free(op);
        pipe_op_store(overlapped, 0, 995);
        g_last_error = 1450;                                         /* ERROR_NO_SYSTEM_RESOURCES */
        return 0;
    }
    op->id = ++g_pipe_op_serial;
    op->next = NULL;
    *tail = op;
    pthread_mutex_unlock(&g_pipe_op_mtx);
    const u64 one = 1;
    if (write(g_pipe_op_wake, &one, sizeof(one)) < 0) {}
    g_last_error = 997;
    return 0;
}

/* CancelIo[Ex], CloseHandle: the number of operations ended. */
static int beer_pipe_ops_cancel(u64 handle, void *only)
{
    int ended = 0;
    pthread_mutex_lock(&g_pipe_op_mtx);
    for (BeerPipeOp **link = &g_pipe_ops; *link;) {
        if ((*link)->handle == handle && (!only || (*link)->overlapped == only)) { pipe_op_finish(link, 995); ++ended; }
        else link = &(*link)->next;
    }
    pthread_mutex_unlock(&g_pipe_op_mtx);
    return ended;
}
/* GetOverlappedResult: waits while `overlapped` is a queued operation; 0 when it still is after the timeout. */
static int beer_pipe_op_wait(const WIN_OVERLAPPED *overlapped, u32 timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    if (timeout_ms != 0xFFFFFFFFu) {
        until.tv_sec += timeout_ms / 1000;
        until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) { until.tv_nsec -= 1000000000L; ++until.tv_sec; }
    }
    int queued;
    pthread_mutex_lock(&g_pipe_op_mtx);
    for (;;) {
        queued = 0;
        for (const BeerPipeOp *op = g_pipe_ops; op && !queued; op = op->next) queued = op->overlapped == overlapped;
        if (!queued || !timeout_ms) break;
        if (timeout_ms == 0xFFFFFFFFu) pthread_cond_wait(&g_pipe_op_cv, &g_pipe_op_mtx);
        else if (pthread_cond_timedwait(&g_pipe_op_cv, &g_pipe_op_mtx, &until) == ETIMEDOUT) timeout_ms = 0;
    }
    pthread_mutex_unlock(&g_pipe_op_mtx);
    return !queued;
}

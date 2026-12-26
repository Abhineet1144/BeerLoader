#define _GNU_SOURCE
#include "bd12.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* BEER_BD12_GPU_PROF=1: where GPU time goes, per shader.
 *
 * Every draw, dispatch, copy and clear is preceded by a timestamp (VK_PIPELINE_STAGE_2_ALL_COMMANDS: written once
 * all earlier work of the command buffer has finished), and the list ends with one. The time between a timestamp
 * and the next is charged to the operation recorded right after the first, so overlapping work is charged once and
 * barriers/waits land on the operation that waited. Closed recordings wait in a queue and are read at report time
 * once the GPU has finished them; their pools are then reused. The report (every 2 s with BEER_BD12_PROF's window) lists the most expensive shaders. Diagnostic only:
 * the timestamps themselves serialise the GPU slightly. */

#define SLOTS 8192
#define TABLE 4096
#define PENDING 512

/* A recording in flight: its timestamp pool and what each timestamp starts. */
typedef struct BD12GpuProfList {
    VkQueryPool pool;
    uint32_t count;
    uint64_t when_ns;            /* host time the recording was closed */
    uint64_t frame;              /* present epoch at close (BEER_BD12_GPU_PROF_FRAME) */
    uint32_t ops[5];             /* list mode: draws, dispatches, AS builds/copies, CUDA launches, other */
    uint64_t first_hash;         /* list mode: shader of the first draw or dispatch */
    uint64_t tag[SLOTS];         /* kind << 56 | shader hash (low 56 bits) */
    uint32_t run[SLOTS];         /* operations covered by this timestamp (runs mode; otherwise 1) */
    int run_break;               /* runs mode: the next operation starts a new run (render pass boundary) */
} BD12GpuProfList;

/* BEER_BD12_GPU_PROF=lists: two timestamps per command list instead of one per operation (which serialises the GPU):
 * one when the GPU starts consuming the list (no stage: not ordered after earlier work) and one when all its work has
 * finished. Reports the GPU time of each kind of list and how long the GPU had no list in flight (idle gaps). */
static int lists_mode(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_GPU_PROF"); on = v && !strcmp(v, "lists"); }
    return on;
}
/* BEER_BD12_GPU_PROF=runs: one timestamp per run of operations instead of one per operation, so the measurement
 * disturbs the frame far less (per-operation timestamps add ~2 us to each of ~1,700 operations in RE8). A run is all
 * consecutive draws of one render pass (tagged with the first draw's pipeline), or consecutive dispatches of one
 * shader; every other operation is its own run. */
static int runs_mode(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_GPU_PROF"); on = v && !strcmp(v, "runs"); }
    return on;
}
typedef struct { uint64_t t0, t1; } Interval;
#define INTERVALS 16384
static Interval g_iv[INTERVALS];
static uint32_t g_iv_count;
static int by_start(const void *a, const void *b)
{
    const Interval *x = a, *y = b;
    return x->t0 < y->t0 ? -1 : x->t0 > y->t0;
}

typedef struct { uint64_t tag; uint64_t ns; uint64_t calls; } Entry;

/* BEER_BD12_GPU_PROF_FRAME=<ms>: GPU time summed per frame (recordings grouped by the present epoch they were closed
 * in); frames above the threshold are printed with their five most expensive operations. */
#define FRAME_RING 512
#define FRAME_TAGS 512   /* distinct operations per frame before the rest are lumped as ~0 (RE9 frames use hundreds) */
typedef struct { uint64_t frame, ns, lists; uint32_t tag_count; Entry tags[FRAME_TAGS]; int printed; } FrameAgg;
static FrameAgg g_frames[FRAME_RING];
static uint64_t frame_threshold_ns(void)
{
    static int64_t t = -1;
    if (t < 0) { const char *v = getenv("BEER_BD12_GPU_PROF_FRAME"); t = v && *v ? strtol(v, NULL, 10) * 1000000ll : 0; }
    return (uint64_t)t;
}
static FrameAgg *frame_agg(uint64_t frame)
{
    FrameAgg *f = &g_frames[frame % FRAME_RING];
    if (f->frame != frame) { memset(f, 0, sizeof(*f)); f->frame = frame; }
    return f;
}
static void frame_charge(FrameAgg *f, uint64_t tag, uint64_t ns)
{
    f->ns += ns;
    for (uint32_t i = 0; i < f->tag_count; ++i)
        if (f->tags[i].tag == tag) { f->tags[i].ns += ns; f->tags[i].calls++; return; }
    if (f->tag_count < FRAME_TAGS) f->tags[f->tag_count++] = (Entry){ tag, ns, 1 };
    else { f->tags[FRAME_TAGS - 1].tag = ~0ull; f->tags[FRAME_TAGS - 1].ns += ns; f->tags[FRAME_TAGS - 1].calls++; }
}

float g_bd12_timestamp_period = 1.0f;
static Entry g_table[TABLE];
static uint64_t g_total_ns;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static BD12GpuProfList *g_free[PENDING];
static uint32_t g_free_count;
static BD12GpuProfList *g_pending[PENDING];   /* closed recordings, oldest first */
static uint32_t g_pending_count;
static BD12Device *g_device;

static int enabled(void)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_BD12_GPU_PROF") != NULL;
    return on;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void charge_n(uint64_t tag, uint64_t ns, uint64_t calls)
{
    size_t s = (size_t)((tag * 0x9E3779B97F4A7C15ull) >> 52) & (TABLE - 1);
    for (size_t n = 0; n < TABLE; ++n, s = (s + 1) & (TABLE - 1)) {
        if (g_table[s].tag == tag || !g_table[s].calls) {
            g_table[s].tag = tag;
            g_table[s].ns += ns;
            g_table[s].calls += calls;
            return;
        }
    }
}

static void charge(uint64_t tag, uint64_t ns) { charge_n(tag, ns, 1); }

/* Caller holds g_lock. Reads finished recordings (oldest first) and returns their pools to the free list. A
 * recording still not readable after 3 s was never executed (or executed much later) and is dropped. */
static void harvest_locked(void)
{
    static uint64_t values[SLOTS];
    uint32_t kept = 0;
    const uint64_t now = now_ns();
    for (uint32_t i = 0; i < g_pending_count; ++i) {
        BD12GpuProfList *p = g_pending[i];
        int done = 0;
        if (p->count < 2) done = 1;
        else if (g_device->vk.GetQueryPoolResults(g_device->device, p->pool, 0, p->count, p->count * sizeof(uint64_t),
                                                  values, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            if (lists_mode()) {
                if (values[1] >= values[0]) {
                    const uint64_t t0 = (uint64_t)((double)values[0] * g_bd12_timestamp_period);
                    const uint64_t t1 = (uint64_t)((double)values[1] * g_bd12_timestamp_period);
                    /* Kind of list: 240 AS builds, 241 CUDA (DLSS), 242 draws, 243 compute only, 244 no work. */
                    const uint32_t kind = p->ops[2] ? 240u : p->ops[3] ? 241u : p->ops[0] ? 242u : p->ops[1] ? 243u : 244u;
                    if (t1 - t0 < 1000000000ull) {
                        charge(((uint64_t)kind << 56) | (p->first_hash & 0x00ffffffffffffffull), t1 - t0);
                        g_total_ns += t1 - t0;
                        if (g_iv_count < INTERVALS) g_iv[g_iv_count++] = (Interval){ t0, t1 };
                    }
                }
                if (g_free_count < PENDING) g_free[g_free_count++] = p;
                else { g_device->vk.DestroyQueryPool(g_device->device, p->pool, NULL); free(p); }
                continue;
            }
            FrameAgg *f = frame_threshold_ns() ? frame_agg(p->frame) : NULL;
            if (f) ++f->lists;
            for (uint32_t q = 0; q + 1 < p->count; ++q) {
                if (values[q + 1] < values[q]) continue;
                const uint64_t ns = (uint64_t)((double)(values[q + 1] - values[q]) * g_bd12_timestamp_period);
                if (ns > 1000000000ull) continue;
                charge_n(p->tag[q], ns, p->run[q] ? p->run[q] : 1);
                if (f) frame_charge(f, p->tag[q], ns);
                g_total_ns += ns;
            }
            done = 1;
        } else if (now - p->when_ns > 3000000000ull) {
            done = 1;
        }
        if (done && g_free_count < PENDING) g_free[g_free_count++] = p;
        else if (done) { g_device->vk.DestroyQueryPool(g_device->device, p->pool, NULL); free(p); }
        else g_pending[kept++] = p;
    }
    g_pending_count = kept;
}

void bd12_gpuprof_list_begin(BD12CmdList *list)
{
    if (!enabled()) return;
    if (list->gpuprof) bd12_gpuprof_list_destroy(list);   /* an earlier recording never closed */
    pthread_mutex_lock(&g_lock);
    g_device = list->device;
    BD12GpuProfList *p = g_free_count ? g_free[--g_free_count] : NULL;
    pthread_mutex_unlock(&g_lock);
    if (!p) {
        p = calloc(1, sizeof(*p));
        if (!p) return;
        VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                       .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SLOTS };
        if (list->device->vk.CreateQueryPool(list->device->device, &info, NULL, &p->pool) != VK_SUCCESS) {
            free(p);
            return;
        }
    }
    list->device->vk.ResetQueryPool(list->device->device, p->pool, 0, SLOTS);   /* host reset (Vulkan 1.2) */
    p->count = 0;
    p->run_break = 0;
    list->gpuprof = p;
    if (lists_mode()) {
        memset(p->ops, 0, sizeof(p->ops));
        p->first_hash = 0;
        list->device->vk.CmdWriteTimestamp2(list->command_buffer, VK_PIPELINE_STAGE_2_NONE, p->pool, p->count++);
    }
}

void bd12_gpuprof_mark(BD12CmdList *list, uint32_t kind, uint64_t tag)
{
    BD12GpuProfList *p = list->gpuprof;
    if (!p || p->count >= SLOTS - 1) return;
    if (lists_mode() && kind != 255) {
        const uint32_t slot = kind < 10 ? (kind < 4 ? 0u : 4u) : kind == 100 || kind == 101 ? 1u :
                              kind == 200 || kind == 201 ? 2u : kind == 102 ? 3u : 4u;
        p->ops[slot]++;
        if (!p->first_hash && slot < 2) p->first_hash = tag;
        return;
    }
    if (kind == 250) { p->run_break = 1; return; }       /* render pass boundary: only meaningful in runs mode */
    const uint64_t full = ((uint64_t)kind << 56) | (tag & 0x00ffffffffffffffull);
    if (runs_mode() && kind != 255) {
        if (p->count && !p->run_break) {
            const uint64_t prev = p->tag[p->count - 1];
            if (kind < 4 ? (prev >> 56) < 4 : prev == full) { p->run[p->count - 1]++; return; }
        }
        p->run_break = 0;
    }
    p->run[p->count] = 1;
    p->tag[p->count] = full;
    list->device->vk.CmdWriteTimestamp2(list->command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, p->pool,
                                        p->count++);
}

void bd12_gpuprof_list_end(BD12CmdList *list)
{
    BD12GpuProfList *p = list->gpuprof;
    if (!p) return;
    bd12_gpuprof_mark(list, 255, 0);                      /* closes the last operation's interval */
    p->when_ns = now_ns();
    p->frame = __atomic_load_n(&list->device->epoch, __ATOMIC_RELAXED);
    list->gpuprof = NULL;
    pthread_mutex_lock(&g_lock);
    if (g_pending_count == PENDING) harvest_locked();
    if (g_pending_count < PENDING) { g_pending[g_pending_count++] = p; p = NULL; }
    pthread_mutex_unlock(&g_lock);
    if (p) { list->device->vk.DestroyQueryPool(list->device->device, p->pool, NULL); free(p); }
}

void bd12_gpuprof_list_destroy(BD12CmdList *list)
{
    BD12GpuProfList *p = list->gpuprof;
    if (!p) return;
    list->gpuprof = NULL;
    list->device->vk.DestroyQueryPool(list->device->device, p->pool, NULL);   /* never submitted */
    free(p);
}

static int by_time(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    return x->ns < y->ns ? 1 : x->ns > y->ns ? -1 : 0;
}

void bd12_gpuprof_report(void)
{
    if (!enabled()) return;
    static Entry snapshot[TABLE];
    pthread_mutex_lock(&g_lock);
    if (g_device) harvest_locked();
    memcpy(snapshot, g_table, sizeof(snapshot));
    const uint64_t total = g_total_ns;
    memset(g_table, 0, sizeof(g_table));
    g_total_ns = 0;
    pthread_mutex_unlock(&g_lock);
    qsort(snapshot, TABLE, sizeof(*snapshot), by_time);
    static const char *const names[] = { "draw", "draw-idx", "draw-ind", "draw-idx-ind", "copy-buf", "copy-buf-img",
                                         "copy-img-buf", "copy-img", "clear", "resolve" };
    if (frame_threshold_ns() && g_device) {
        /* Frames at least 4 presents old are complete (their recordings were harvested above). */
        const uint64_t now_frame = __atomic_load_n(&g_device->epoch, __ATOMIC_RELAXED);
        uint64_t sum = 0, n = 0;
        for (int i = 0; i < FRAME_RING; ++i) {
            FrameAgg *f = &g_frames[i];
            if (!f->frame || f->frame + 4 > now_frame) continue;
            sum += f->ns; ++n;
            if (f->printed || f->ns < frame_threshold_ns()) continue;
            f->printed = 1;
            qsort(f->tags, f->tag_count, sizeof(Entry), by_time);
            fprintf(stderr, "[GPU FRAME] frame %llu: %.1f ms GPU in %llu lists:", (unsigned long long)f->frame,
                    f->ns / 1e6, (unsigned long long)f->lists);
            for (uint32_t t = 0; t < f->tag_count && t < 8; ++t) {
                const uint32_t kind = (uint32_t)(f->tags[t].tag >> 56);
                fprintf(stderr, " %s %014llx %.2fms/%llu", kind < 10 ? names[kind] : kind == 100 ? "dispatch" :
                        kind == 101 ? "dispatch-ind" : kind == 102 ? "cuda" : kind == 200 ? "as-build" : kind == 201 ? "as-copy" :
                        f->tags[t].tag == ~0ull ? "rest" : "other", (unsigned long long)(f->tags[t].tag & 0x00ffffffffffffffull),
                        f->tags[t].ns / 1e6, (unsigned long long)f->tags[t].calls);
            }
            fputc('\n', stderr);
        }
        if (n) fprintf(stderr, "[GPU FRAME] average of the last %llu complete frames: %.1f ms\n", (unsigned long long)n,
                       sum / 1e6 / n);
    }
    if (lists_mode()) {
        static Interval iv[INTERVALS];
        pthread_mutex_lock(&g_lock);
        const uint32_t n = g_iv_count;
        memcpy(iv, g_iv, n * sizeof(*iv));
        g_iv_count = 0;
        pthread_mutex_unlock(&g_lock);
        if (n) {
            qsort(iv, n, sizeof(*iv), by_start);
            uint64_t busy = 0, end = iv[0].t0, gaps = 0, gap_ns = 0, big = 0, big_ns = 0;
            for (uint32_t i = 0; i < n; ++i) {
                if (iv[i].t0 > end) {
                    const uint64_t g = iv[i].t0 - end;
                    ++gaps; gap_ns += g;
                    if (g > 200000) { ++big; big_ns += g; }
                    end = iv[i].t0;
                }
                if (iv[i].t1 > end) { busy += iv[i].t1 - end; end = iv[i].t1; }
            }
            const uint64_t span = end - iv[0].t0;
            fprintf(stderr, "[GPU LISTS] %u lists over %.1f ms of GPU clock: in flight %.1f ms (%.0f%%), nothing in "
                    "flight %.1f ms in %llu gaps (%.1f ms in %llu gaps over 0.2 ms); list times add up to %.1f ms\n",
                    n, span / 1e6, busy / 1e6, span ? 100.0 * busy / span : 0, gap_ns / 1e6,
                    (unsigned long long)gaps, big_ns / 1e6, (unsigned long long)big, total / 1e6);
        }
    }
    fprintf(stderr, "[GPU PROF] measured %.1f ms of GPU time in this window\n", total / 1e6);
    {   /* Totals per kind of operation over every entry, not only the top 20. */
        uint64_t kns[16] = { 0 }, kcalls[16] = { 0 };
        for (int i = 0; i < TABLE && snapshot[i].calls; ++i) {
            const uint32_t kind = (uint32_t)(snapshot[i].tag >> 56);
            const int k = kind < 10 ? (int)kind : kind == 100 ? 10 : kind == 101 ? 11 : kind == 102 ? 12 : kind == 200 ? 13 :
                          kind == 201 ? 14 : 15;
            kns[k] += snapshot[i].ns; kcalls[k] += snapshot[i].calls;
        }
        static const char *const kn[16] = { "draw", "draw-idx", "draw-ind", "draw-idx-ind", "copy-buf", "copy-buf-img",
                                            "copy-img-buf", "copy-img", "clear", "resolve", "dispatch", "dispatch-ind",
                                            "cuda", "as-build", "as-copy", "other" };
        fprintf(stderr, "[GPU PROF] by kind:");
        for (int k = 0; k < 16; ++k)
            if (kcalls[k]) fprintf(stderr, " %s %.1fms/%llu", kn[k], kns[k] / 1e6, (unsigned long long)kcalls[k]);
        fputc('\n', stderr);
    }
    for (int i = 0; i < (runs_mode() ? 45 : 20) && snapshot[i].calls; ++i) {
        const uint32_t kind = (uint32_t)(snapshot[i].tag >> 56);
        const char *name = kind < 10 ? names[kind] : kind == 100 ? "dispatch" : kind == 101 ? "dispatch-ind" : kind == 102 ? "cuda" :
                           kind == 200 ? "as-build" : kind == 201 ? "as-copy" : kind == 202 ? "rays" : kind == 240 ? "list-as" :
                           kind == 241 ? "list-dlss" : kind == 242 ? "list-draws" : kind == 243 ? "list-compute" :
                           kind == 244 ? "list-empty" : "other";
        fprintf(stderr, "[GPU PROF]   %5.1f%% %8.2f ms %7llu x %-12s %014llx\n", total ? 100.0 * snapshot[i].ns / total : 0,
                snapshot[i].ns / 1e6, (unsigned long long)snapshot[i].calls, name,
                (unsigned long long)(snapshot[i].tag & 0x00ffffffffffffffull));
    }
}

/* Submission timeline (BEER_BD12_TIMELINE=1) ------------------------------------------------------------------------
 * Two small command buffers around every submission write the GPU time it starts and ends. All queue families count the
 * same clock, so the file shows where queues overlap, where one waits for another, and where the GPU has nothing. */
#define TL_SLOTS 4096u
typedef struct {
    uint64_t cpu_ns, wait_sem[8], wait_value[8], signal_sem[4], signal_value[4];
    uint32_t queue, lists, waits, signals, used;
} TimelineSlot;
static struct {
    BD12Device *device;
    VkQueryPool queries;
    VkCommandPool pool[3];
    VkCommandBuffer cb[3][TL_SLOTS][2];
    TimelineSlot slot[TL_SLOTS];
    uint64_t next;
} *g_tl;
static pthread_mutex_t g_tl_create = PTHREAD_MUTEX_INITIALIZER;

int g_bd12_timeline_live = -1;   /* gfx_timeline {"on":0/1} switches it while a game runs */
static int timeline_on(void)
{
    if (g_bd12_timeline_live < 0) { const char *v = getenv("BEER_BD12_TIMELINE"); g_bd12_timeline_live = v && *v && strcmp(v, "0"); }
    return g_bd12_timeline_live;
}

int bd12_timeline_wrap(BD12Queue *queue, uint32_t lists, const BD12FenceOp *waits, uint32_t wait_count,
                       const BD12FenceOp *signals, uint32_t signal_count, VkCommandBuffer *begin, VkCommandBuffer *end)
{
    if (!timeline_on() || queue->index > 2) return 0;
    BD12Device *device = queue->device;
    pthread_mutex_lock(&g_tl_create);
    if (!g_tl) {
        g_tl = calloc(1, sizeof(*g_tl));
        const VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                             .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = TL_SLOTS * 2 };
        if (!g_tl || device->vk.CreateQueryPool(device->device, &info, NULL, &g_tl->queries) != VK_SUCCESS) {
            free(g_tl);
            g_tl = NULL;
            pthread_mutex_unlock(&g_tl_create);
            return 0;
        }
        g_tl->device = device;
        device->vk.ResetQueryPool(device->device, g_tl->queries, 0, TL_SLOTS * 2);
    }
    const uint32_t q = queue->index, s = (uint32_t)(g_tl->next % TL_SLOTS);
    if (!g_tl->pool[q]) {
        const VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex =
            q == 1 ? device->compute_family : q == 2 ? device->copy_family : device->queue_family };
        if (device->vk.CreateCommandPool(device->device, &pool, NULL, &g_tl->pool[q]) != VK_SUCCESS) g_tl->pool[q] = VK_NULL_HANDLE;
    }
    VkCommandBuffer *cb = g_tl->cb[q][s];
    if (!cb[0] && g_tl->pool[q]) {
        const VkCommandBufferAllocateInfo allocate = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_tl->pool[q], .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 };
        const VkCommandBufferBeginInfo info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        if (device->vk.AllocateCommandBuffers(device->device, &allocate, cb) == VK_SUCCESS)
            for (uint32_t e = 0; e < 2; ++e) {
                device->vk.BeginCommandBuffer(cb[e], &info);
                device->vk.CmdWriteTimestamp2(cb[e], e ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                                              g_tl->queries, s * 2 + e);
                device->vk.EndCommandBuffer(cb[e]);
            }
        else cb[0] = VK_NULL_HANDLE;
    }
    const int ok = cb[0] != VK_NULL_HANDLE;
    if (ok) {
        ++g_tl->next;
        /* Thousands of submissions old by now: finished. */
        device->vk.ResetQueryPool(device->device, g_tl->queries, s * 2, 2);
        TimelineSlot *t = &g_tl->slot[s];
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        *t = (TimelineSlot){ .cpu_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec, .queue = q, .lists = lists,
                             .waits = wait_count < 8 ? wait_count : 8, .signals = signal_count < 4 ? signal_count : 4, .used = 1 };
        for (uint32_t i = 0; i < t->waits; ++i) { t->wait_sem[i] = (uint64_t)waits[i].fence->semaphore; t->wait_value[i] = waits[i].value; }
        for (uint32_t i = 0; i < t->signals; ++i) { t->signal_sem[i] = (uint64_t)signals[i].fence->semaphore; t->signal_value[i] = signals[i].value; }
        *begin = cb[0];
        *end = cb[1];
    }
    pthread_mutex_unlock(&g_tl_create);
    return ok;
}

/* One line per finished submission of the newest three quarters of the ring: queue, GPU start and end (ns), CPU submit
 * time (ns), command buffers, then w:<semaphore>:<value> and s:<semaphore>:<value>. */
int bd12_timeline_write(const char *path)
{
    if (!g_tl || !path || !path[0]) return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    int written = 0;
    pthread_mutex_lock(&g_tl_create);
    const uint64_t newest = g_tl->next, first = newest > TL_SLOTS * 3 / 4 ? newest - TL_SLOTS * 3 / 4 : 0;
    const double period = g_bd12_timestamp_period > 0 ? g_bd12_timestamp_period : 1.0;
    for (uint64_t n = first; n < newest; ++n) {
        const uint32_t s = (uint32_t)(n % TL_SLOTS);
        const TimelineSlot *t = &g_tl->slot[s];
        uint64_t r[2];
        if (!t->used || g_tl->device->vk.GetQueryPoolResults(g_tl->device->device, g_tl->queries, s * 2, 2, sizeof(r), r, 8,
                                                             VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) continue;
        fprintf(f, "%u %.0f %.0f %llu %u", t->queue, r[0] * period, r[1] * period, (unsigned long long)t->cpu_ns, t->lists);
        for (uint32_t i = 0; i < t->waits; ++i) fprintf(f, " w:%llx:%llu", (unsigned long long)t->wait_sem[i], (unsigned long long)t->wait_value[i]);
        for (uint32_t i = 0; i < t->signals; ++i) fprintf(f, " s:%llx:%llu", (unsigned long long)t->signal_sem[i], (unsigned long long)t->signal_value[i]);
        fputc('\n', f);
        ++written;
    }
    pthread_mutex_unlock(&g_tl_create);
    fclose(f);
    return written;
}

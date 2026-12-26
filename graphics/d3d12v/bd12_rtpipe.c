#define _GNU_SOURCE
#include "bd12.h"
#include "d3d12_dxil_translator.h"
#include "d3d12_shader_translator.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

/* DXR state objects on VK_KHR_ray_tracing_pipeline.
 *
 * Shader identifiers are the real Vulkan shader group handles (32 bytes on every driver tested), so a shader binding
 * table the application fills with identifiers from GetShaderIdentifier is directly usable by vkCmdTraceRaysKHR:
 * D3D12 and Vulkan agree on record alignment (32 bytes) and table alignment (64 bytes).
 *
 * All shaders of a state object share one descriptor layout: the global root signature drives set 0 exactly like a
 * compute dispatch (per-draw resolved set + the bindless heap mirror as set 1).
 *
 * Local root signatures: each shader reads its arguments from its own shader record (the bytes after the 32-byte
 * identifier), which dxil-spirv addresses through ShaderRecordBufferKHR: root constants are read in place, root
 * descriptors are buffer device addresses (BD12 GPU virtual addresses are real Vulkan device addresses), and
 * descriptor tables are GPU descriptor handles turned into heap indices (handle >> 7), read from the heap mirror.
 * The record layout is D3D12's, so the application's shader tables are used as they are. */

#define RT_ALL_STAGES (VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR | \
                       VK_SHADER_STAGE_MISS_BIT_KHR | VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR)

typedef struct RtLinkEntry RtLinkEntry;
static void link_release(BD12Device *device, RtLinkEntry **used, uint32_t count);
struct BD12RtPipeline {
    BD12ComputePipeline base;     /* layout, set layout, bindings: shared with the compute dispatch path */
    BD12Device *device;
    BD12RtDesc desc;
    int built, ok;
    uint32_t group_count;
    char (*group_names)[128];
    uint8_t *handles;             /* group_count * handle size */
    uint32_t handle_size;
    int uses_mirror;              /* the heap mirror (set 1) is bound even without bindless push words */
    RtLinkEntry **links;          /* the libraries this pipeline uses, one per group (linked pipelines) */
    int is_library;               /* base.pipeline is a library of g_link_table: kept, never dispatched */
    int shared_layout;            /* the layouts belong to g_link (linked pipelines) */
    pthread_mutex_t lock;
};

/* ---- blob interning: thousands of state objects share a few dozen libraries ---- */

typedef struct Blob { uint64_t hash; size_t size; uint8_t *data; struct Blob *next; } Blob;
static Blob *g_blobs[1024];
static pthread_mutex_t g_blob_lock = PTHREAD_MUTEX_INITIALIZER;

const uint8_t *bd12_rt_intern_blob(const uint8_t *code, size_t size)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) { h ^= code[i]; h *= 1099511628211ull; }
    pthread_mutex_lock(&g_blob_lock);
    Blob *b = g_blobs[h % 1024];
    for (; b; b = b->next)
        if (b->hash == h && b->size == size && !memcmp(b->data, code, size)) break;
    if (!b) {
        b = calloc(1, sizeof(*b));
        if (b) {
            b->data = malloc(size);
            if (!b->data) { free(b); b = NULL; }
            else {
                memcpy(b->data, code, size);
                b->hash = h; b->size = size;
                b->next = g_blobs[h % 1024];
                g_blobs[h % 1024] = b;
            }
        }
    }
    pthread_mutex_unlock(&g_blob_lock);
    return b ? b->data : NULL;
}

static __thread uint64_t g_rt_translate_ns, g_rt_create_ns;   /* this thread's build-time totals */

/* Persistent ray tracing pipeline cache. NVIDIA's shader disk cache did not shorten repeat ray tracing pipeline builds
 * (PBZ: ~0.85 s each on every launch), while games time them: PBZ's boot probe treats a creation over 500 ms as "not
 * cached" and keeps ray tracing off. A VkPipelineCache of ray tracing pipelines only (never rotated) is loaded from
 * BEER_CACHE_DIR/rtpipelines-<program>.bin and saved by a background thread when a build burst has been quiet for 3 s
 * (games often leave through TerminateProcess, which skips exit handlers). The driver ignores data from another GPU
 * or driver version. BEER_RT_PIPELINE_CACHE=0 disables it. */
static VkPipelineCache g_rt_cache;
static char g_rt_cache_path[600];
/* Writer-preferring: with the default reader preference the saver never got the
 * lock while build threads kept taking read locks. */
static pthread_rwlock_t g_rt_cache_lock = PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP;
static uint64_t g_rt_cache_new, g_rt_cache_last_ns;
static size_t g_rt_cache_disk_size;   /* bytes of cache data in the file (loaded or last saved) */
static BD12Device *g_rt_cache_device;
static uint64_t bd12_rt_now_ns(void);
static void *rt_cache_saver(void *unused)
{
    (void)unused;
    for (;;) {
        sleep(1);
        BD12Device *device = g_rt_cache_device;
        if (!device || !__atomic_load_n(&g_rt_cache_new, __ATOMIC_ACQUIRE)) continue;
        static uint64_t last_save_ns;
        const uint64_t now = bd12_rt_now_ns();
        if (!last_save_ns) last_save_ns = now;
        /* quiet for 3 s, or every 30 s during a long burst (a boot replay can compile for minutes); a big cache less
         * often, 1 s per 4 MB: PBZ's first boot rewrote up to 694 MB sixteen times */
        const uint64_t megabytes = g_rt_cache_disk_size >> 20;
        const uint64_t burst_ns = (megabytes > 120 ? megabytes / 4 : 30) * 1000000000ull;
        if (now - __atomic_load_n(&g_rt_cache_last_ns, __ATOMIC_ACQUIRE) < 3000000000ull &&
            now - last_save_ns < burst_ns)
            continue;
        last_save_ns = now;
        const uint64_t saving = __atomic_exchange_n(&g_rt_cache_new, 0, __ATOMIC_ACQ_REL);
        const uint64_t t_lock = bd12_rt_now_ns();
        pthread_rwlock_wrlock(&g_rt_cache_lock);
        const uint64_t t_locked = bd12_rt_now_ns();
        size_t size = 0;
        void *blob = NULL;
        const VkResult r1 = device->vk.GetPipelineCacheData(device->device, g_rt_cache, &size, NULL);
        VkResult r2 = VK_SUCCESS;
        /* The cache only grows: the same size means every build since came out of it (a repeat launch), and copying
         * hundreds of MB would hold up builds and memory for nothing. */
        const int unchanged = r1 == VK_SUCCESS && size == g_rt_cache_disk_size;
        if (r1 == VK_SUCCESS && size && !unchanged && (blob = malloc(size)) &&
            (r2 = device->vk.GetPipelineCacheData(device->device, g_rt_cache, &size, blob)) != VK_SUCCESS) {
            free(blob);
            blob = NULL;
        }
        pthread_rwlock_unlock(&g_rt_cache_lock);
        if (unchanged) {
            static int said;
            if (!said++) fprintf(stderr, "[BD12 RT] pipeline cache unchanged (%zu MB, checked in %.1f ms): not saved again\n",
                                 size >> 20, (bd12_rt_now_ns() - t_locked) / 1e6);
            continue;
        }
        fprintf(stderr, "[BD12 RT] pipeline cache save: lock waited %.1f ms, data %zu bytes (%d/%d), copy took %.1f ms\n",
                (t_locked - t_lock) / 1e6, size, (int)r1, (int)r2, (bd12_rt_now_ns() - t_locked) / 1e6);
        if (!blob) continue;
        char tmp[620];
        snprintf(tmp, sizeof(tmp), "%s.tmp", g_rt_cache_path);
        FILE *f = fopen(tmp, "wb");
        int ok = 0;
        if (f) { ok = fwrite(blob, 1, size, f) == size; ok = fclose(f) == 0 && ok; }
        if (!ok) fprintf(stderr, "[BD12 RT] pipeline cache: cannot write %s: %s\n", tmp, strerror(errno));
        if (ok && rename(tmp, g_rt_cache_path) == 0) {
            g_rt_cache_disk_size = size;
            fprintf(stderr, "[BD12 RT] pipeline cache saved: %zu MB (%llu new pipelines)\n", size >> 20,
                    (unsigned long long)saving);
        } else unlink(tmp);
        free(blob);
    }
    return NULL;
}
static BD12Device *g_rt_cache_init_device;
static void rt_cache_init_once(void)
{
    BD12Device *device = g_rt_cache_init_device;
    if (getenv("BEER_RT_PIPELINE_CACHE") && !strcmp(getenv("BEER_RT_PIPELINE_CACHE"), "0")) return;
    const char *root = getenv("BEER_CACHE_DIR"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
    char dir[400];
    if (root && *root) snprintf(dir, sizeof(dir), "%s", root);
    else if (xdg && *xdg) snprintf(dir, sizeof(dir), "%s/beer", xdg);
    else snprintf(dir, sizeof(dir), "%s/.cache/beer", home ? home : "/tmp");
    char program[96] = "unknown";
    const char *guest = getenv("BEER_GUEST_EXE");
    if (guest && *guest) {
        const char *base = guest;
        for (const char *c = guest; *c; ++c) if (*c == '/' || *c == '\\') base = c + 1;
        size_t k = 0;
        for (; base[k] && k + 1 < sizeof(program); ++k) {
            const char ch = base[k];
            program[k] = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                         ch == '-' || ch == '_' || ch == '.' ? ch : '_';
        }
        program[k] = 0;
    }
    snprintf(g_rt_cache_path, sizeof(g_rt_cache_path), "%s/rtpipelines-%s.bin", dir, program);
    void *blob = NULL;
    size_t blob_size = 0;
    FILE *f = fopen(g_rt_cache_path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        const long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && (blob = malloc((size_t)n)) && fread(blob, 1, (size_t)n, f) == (size_t)n) blob_size = (size_t)n;
        else { free(blob); blob = NULL; }
        fclose(f);
    }
    VkPipelineCacheCreateInfo info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                       .initialDataSize = blob_size, .pInitialData = blob };
    if (device->vk.CreatePipelineCache(device->device, &info, NULL, &g_rt_cache) != VK_SUCCESS) {
        info.initialDataSize = 0; info.pInitialData = NULL;
        if (device->vk.CreatePipelineCache(device->device, &info, NULL, &g_rt_cache) != VK_SUCCESS) g_rt_cache = VK_NULL_HANDLE;
    }
    free(blob);
    if (!g_rt_cache) return;
    if (info.initialDataSize) g_rt_cache_disk_size = blob_size;
    fprintf(stderr, "[BD12 RT] pipeline cache %s: %zu MB loaded\n", g_rt_cache_path, blob_size >> 20);
    g_rt_cache_device = device;
    pthread_t thread;
    if (pthread_create(&thread, NULL, rt_cache_saver, NULL) == 0) pthread_detach(thread);
}
static void rt_cache_init(BD12Device *device)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!g_rt_cache_init_device) g_rt_cache_init_device = device;
    pthread_mutex_unlock(&lock);
    pthread_once(&once, rt_cache_init_once);
}
static uint64_t bd12_rt_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void sbt_prepare(BD12Device *device);
static void rt_registry_remove(BD12RtPipeline *p);
BD12RtPipeline *bd12_rt_pipeline_create(BD12Device *device, const BD12RtDesc *desc)
{
    sbt_prepare(device);
    BD12RtPipeline *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->device = device;
    p->desc = *desc;
    pthread_mutex_init(&p->lock, NULL);
    return p;
}

static void rt_registry_remove(BD12RtPipeline *p);
static void handle_map_update(BD12RtPipeline *p, int add);
void bd12_rt_pipeline_destroy(BD12RtPipeline *p)
{
    if (!p) return;
    rt_registry_remove(p);
    if (p->built && p->ok) handle_map_update(p, 0);
    BD12Device *device = p->device;
    if (p->built && p->ok) {
        /* Not while the saver reads the pipeline cache out: on NVIDIA, destroying a pipeline that came from the cache
         * during vkGetPipelineCacheData crashed inside the driver (PBZ released precache state objects meanwhile). */
        pthread_rwlock_wrlock(&g_rt_cache_lock);
        if (!p->is_library) device->vk.DestroyPipeline(device->device, p->base.pipeline, NULL);
        if (p->links) link_release(device, p->links, p->group_count);
        free(p->links);
        pthread_rwlock_unlock(&g_rt_cache_lock);
        if (!p->shared_layout) device->vk.DestroyPipelineLayout(device->device, p->base.layout, NULL);
        if (p->base.set_layout && !p->shared_layout) device->vk.DestroyDescriptorSetLayout(device->device, p->base.set_layout, NULL);
    }
    for (uint32_t i = 0; i < p->desc.library_count; ++i) free(p->desc.libraries[i].exports);
    free(p->desc.libraries);
    free(p->desc.hit_groups);
    free(p->desc.locals);
    free(p->base.bindings);
    free(p->base.bindless);
    free(p->base.binding_types);
    free(p->group_names);
    free(p->handles);
    free(p);
}

const BD12RtDesc *bd12_rt_pipeline_desc(const BD12RtPipeline *p)
{
    return p ? &p->desc : NULL;
}

/* Local root signature of a library entry point: its export name (after renaming), then an association with that
 * name, with a hit group that contains it, or the default one. */
typedef struct { const BD12RtDesc *desc; const BD12RtLibrary *lib; } LocalLookup;

static const BD12RtLocalSig *local_for_export(const BD12RtDesc *d, const char *export_name)
{
    for (uint32_t i = 0; i < d->local_count; ++i)
        if (d->locals[i].export_name[0] && !strcmp(d->locals[i].export_name, export_name)) return &d->locals[i];
    for (uint32_t h = 0; h < d->hit_group_count; ++h) {
        const BD12RtHitGroup *hg = &d->hit_groups[h];
        if (strcmp(hg->closest_hit, export_name) && strcmp(hg->any_hit, export_name) && strcmp(hg->intersection, export_name))
            continue;
        for (uint32_t i = 0; i < d->local_count; ++i)
            if (!strcmp(d->locals[i].export_name, hg->name)) return &d->locals[i];
    }
    for (uint32_t i = 0; i < d->local_count; ++i)
        if (!d->locals[i].export_name[0]) return &d->locals[i];
    return NULL;
}

static const BeerD3D12LocalParam *local_lookup(void *user, const char *entry, uint32_t *count)
{
    const LocalLookup *l = user;
    const char *export_name = l->lib->export_count ? NULL : entry;
    for (uint32_t e = 0; e < l->lib->export_count && !export_name; ++e) {
        const char *from = l->lib->exports[e].rename_from[0] ? l->lib->exports[e].rename_from : l->lib->exports[e].name;
        if (!strcmp(from, entry)) export_name = l->lib->exports[e].name;
    }
    const BD12RtLocalSig *sig = export_name ? local_for_export(l->desc, export_name) : NULL;
    *count = sig ? sig->param_count : 0;
    return sig && sig->param_count ? sig->params : NULL;
}

typedef struct {
    char name[128];
    uint32_t stage;               /* dxil-spirv stage */
    uint8_t *spirv;
    size_t spirv_size;
    VkShaderModule module;
} RtShader;

static VkShaderStageFlagBits vk_stage(uint32_t dxil_stage)
{
    switch (dxil_stage) {
    case 7: return VK_SHADER_STAGE_INTERSECTION_BIT_KHR;
    case 8: return VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
    case 9: return VK_SHADER_STAGE_MISS_BIT_KHR;
    case 10: return VK_SHADER_STAGE_ANY_HIT_BIT_KHR;
    case 11: return VK_SHADER_STAGE_RAYGEN_BIT_KHR;
    case 12: return VK_SHADER_STAGE_CALLABLE_BIT_KHR;
    default: return 0;
    }
}

static int find_shader(const RtShader *shaders, uint32_t count, const char *name)
{
    if (!name || !*name) return -1;
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(shaders[i].name, name)) return (int)i;
    return -1;
}

/* Stable shader identifiers (opt-in, BEER_BD12_RT_HANDLE_REPLAY=1). D3D12 gives a shader the same identifier in every
 * state object that holds it, and AddToStateObject keeps the parent's identifiers valid; UE5 relies on it: its hit
 * group table lives in a GPU-only buffer, and records written before the pipeline grew are not written again. A new
 * Vulkan pipeline has new group handles, so those records then ran other groups (PBZ path tracing: each object in
 * its own flat colour). With the capture/replay feature the handle a group got in its first pipeline is requested
 * again for the same group (same export name and same SPIR-V) in every later pipeline. 0 = off. */
uint32_t g_bd12_rt_replay_size;
#define REPLAY_MAP_BITS 16u
typedef struct { uint64_t key; uint8_t handle[64]; int used; } ReplayEntry;
static ReplayEntry *g_replay_map;
static pthread_mutex_t g_replay_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t replay_hash(const void *data, size_t size, uint64_t x)
{
    const uint8_t *b = data;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) { uint64_t w; memcpy(&w, b + i, 8); x = (x ^ w) * 1099511628211ull; x ^= x >> 29; }
    for (; i < size; ++i) x = (x ^ b[i]) * 1099511628211ull;
    return x;
}
/* find: copies the stored handle and returns 1. add: stores it unless the key is already there. */
static int replay_map(uint64_t key, uint8_t *handle, int add)
{
    int found = 0;
    pthread_mutex_lock(&g_replay_lock);
    if (!g_replay_map) g_replay_map = calloc(1u << REPLAY_MAP_BITS, sizeof(*g_replay_map));
    uint32_t i = (uint32_t)(key ^ (key >> 32)) & ((1u << REPLAY_MAP_BITS) - 1);
    for (uint32_t probe = 0; g_replay_map && probe < 512; ++probe, i = (i + 1) & ((1u << REPLAY_MAP_BITS) - 1)) {
        ReplayEntry *e = &g_replay_map[i];
        if (e->used && e->key != key) continue;
        if (e->used) { if (!add) memcpy(handle, e->handle, 64); found = 1; break; }
        if (add) { e->key = key; memcpy(e->handle, handle, 64); e->used = 1; }
        break;
    }
    pthread_mutex_unlock(&g_replay_lock);
    return found;
}

/* Capture/replay: groups being compiled whose handle is not known yet. A pipeline that needs one of them waits for it,
 * so it can ask for the same handle; pipelines without a group in common compile side by side. */
static pthread_mutex_t g_replay_busy_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_replay_busy_done = PTHREAD_COND_INITIALIZER;
static uint64_t *g_replay_busy;
static uint32_t g_replay_busy_count, g_replay_busy_capacity;
/* Fills known[] and handles for the keys, claims the unknown ones. All or nothing, so two waiters cannot deadlock. */
static uint32_t replay_claim(const uint64_t *keys, uint32_t count, uint8_t *handles, uint8_t *known)
{
    uint32_t asked;
    pthread_mutex_lock(&g_replay_busy_lock);
    for (;;) {
        int wait = 0;
        asked = 0;
        for (uint32_t i = 0; i < count && !wait; ++i) {
            known[i] = replay_map(keys[i], handles + (size_t)i * 64, 0) != 0;
            if (known[i]) { ++asked; continue; }
            for (uint32_t k = 0; k < g_replay_busy_count && !wait; ++k) wait = g_replay_busy[k] == keys[i];
        }
        if (!wait) break;
        pthread_cond_wait(&g_replay_busy_done, &g_replay_busy_lock);
    }
    if (g_replay_busy_count + count > g_replay_busy_capacity) {
        const uint32_t capacity = (g_replay_busy_count + count) * 2;
        uint64_t *grown = realloc(g_replay_busy, capacity * sizeof(*grown));
        if (grown) { g_replay_busy = grown; g_replay_busy_capacity = capacity; }
    }
    for (uint32_t i = 0; i < count; ++i)
        if (!known[i] && g_replay_busy_count < g_replay_busy_capacity) g_replay_busy[g_replay_busy_count++] = keys[i];
    pthread_mutex_unlock(&g_replay_busy_lock);
    return asked;
}
static void replay_release(const uint64_t *keys, uint32_t count, const uint8_t *known)
{
    pthread_mutex_lock(&g_replay_busy_lock);
    for (uint32_t i = 0; i < count; ++i)
        for (uint32_t k = 0; !known[i] && k < g_replay_busy_count; ++k)
            if (g_replay_busy[k] == keys[i]) { g_replay_busy[k] = g_replay_busy[--g_replay_busy_count]; break; }
    pthread_cond_broadcast(&g_replay_busy_done);
    pthread_mutex_unlock(&g_replay_busy_lock);
}

/* vkCreateRayTracingPipelinesKHR. BEER_BD12_RT_DEFERRED=1 (opt-in): pipelines with many shaders go through a deferred
 * host operation that several threads join, because the driver compiles a pipeline on the calling thread alone
 * otherwise (PBZ's 240-material pipelines: a minute, and the game gives up on its render thread after two). */
typedef struct RtJoin { BD12Device *device; VkDeferredOperationKHR op; } RtJoin;
static void *rt_join(void *argument)
{
    const RtJoin *j = argument;
    VkResult r;
    while ((r = j->device->vk_rt.DeferredOperationJoinKHR(j->device->device, j->op)) == VK_THREAD_IDLE_KHR) usleep(1000);
    return NULL;     /* VK_SUCCESS: complete; VK_THREAD_DONE_KHR: nothing left for this thread */
}
static VkResult rt_create(BD12Device *device, const VkRayTracingPipelineCreateInfoKHR *info, VkPipeline *pipeline)
{
    static int enabled = -1;
    if (enabled < 0) { const char *e = getenv("BEER_BD12_RT_DEFERRED"); enabled = e && *e == '1'; }
    VkDeferredOperationKHR op = VK_NULL_HANDLE;
    if (!enabled || info->stageCount < 16 || !device->vk_rt.DeferredOperationJoinKHR || !device->vk_rt.CreateDeferredOperationKHR ||
        !device->vk_rt.GetDeferredOperationMaxConcurrencyKHR || !device->vk_rt.GetDeferredOperationResultKHR ||
        !device->vk_rt.DestroyDeferredOperationKHR ||
        device->vk_rt.CreateDeferredOperationKHR(device->device, NULL, &op) != VK_SUCCESS)
        return device->vk_rt.CreateRayTracingPipelinesKHR(device->device, VK_NULL_HANDLE, g_rt_cache, 1, info, NULL, pipeline);
    VkResult r = device->vk_rt.CreateRayTracingPipelinesKHR(device->device, op, g_rt_cache, 1, info, NULL, pipeline);
    if (r == VK_OPERATION_DEFERRED_KHR) {
        enum { JOINERS = 12 };
        const uint32_t concurrency = device->vk_rt.GetDeferredOperationMaxConcurrencyKHR(device->device, op);
        const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        uint32_t want = concurrency < JOINERS ? concurrency : JOINERS, started = 0;
        if (cpus > 4 && want > (uint32_t)cpus - 4) want = (uint32_t)cpus - 4;
        pthread_t threads[JOINERS];
        RtJoin join = { device, op };
        while (started + 1 < want && pthread_create(&threads[started], NULL, rt_join, &join) == 0) ++started;
        rt_join(&join);
        for (uint32_t i = 0; i < started; ++i) pthread_join(threads[i], NULL);
        while ((r = device->vk_rt.GetDeferredOperationResultKHR(device->device, op)) == VK_NOT_READY) usleep(1000);
        static unsigned logged;
        if (logged++ < 12) fprintf(stderr, "[BD12 RT] %u shaders compiled by %u threads (driver allows %u)\n", info->stageCount,
                                   started + 1, concurrency);
    } else if (r == VK_OPERATION_NOT_DEFERRED_KHR) r = VK_SUCCESS;
    device->vk_rt.DestroyDeferredOperationKHR(device->device, op, NULL);
    return r;
}

/* Translations of the libraries of linked pipelines, kept for the process: a grown pipeline brings one new library and
 * hundreds of old ones, whose translation took a second. Possible because binding numbers and push words are
 * process-wide there: a library's code does not depend on the pipeline it is translated for. Keyed by the interned
 * code, the entry points and their local root signatures. */
typedef struct RtTranslation {
    uint64_t key;
    BeerD3D12RtShader *shaders;
    uint32_t count, descriptor_count;
    BeerD3D12ShaderDescriptor *descriptors;
    struct RtTranslation *next;
} RtTranslation;
static RtTranslation *g_translations[1024];
static pthread_mutex_t g_translation_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_translation_bytes;
static uint64_t translation_key(const BD12RtLibrary *lib, BeerD3D12LocalSigLookup lookup, void *user)
{
    const uint64_t id[2] = { (uint64_t)(uintptr_t)lib->code, lib->size };
    uint64_t h = replay_hash(id, sizeof(id), 1469598103934665603ull);
    for (uint32_t e = 0; e < lib->export_count; ++e) {
        const char *from = lib->exports[e].rename_from[0] ? lib->exports[e].rename_from : lib->exports[e].name;
        uint32_t n = 0;
        const BeerD3D12LocalParam *params = lookup(user, from, &n);
        h = replay_hash(from, strlen(from) + 1, h);
        h = replay_hash(&n, sizeof(n), h);
        if (params && n) h = replay_hash(params, n * sizeof(*params), h);
    }
    return h;
}
static int merge_descriptors(BeerD3D12TranslatedShader *shared, const BeerD3D12ShaderDescriptor *add, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t k = 0;
        for (; k < shared->descriptor_count; ++k) {
            const BeerD3D12ShaderDescriptor *o = &shared->descriptors[k];
            if (o->bindless == add[i].bindless && (o->bindless ? o->push_word == add[i].push_word : o->binding == add[i].binding)) break;
        }
        if (k < shared->descriptor_count) continue;
        if (shared->descriptor_count == BEER_D3D12_MAX_SHADER_DESCRIPTORS) return 0;
        shared->descriptors[shared->descriptor_count++] = add[i];
    }
    return 1;
}
/* beer_d3d12_dxil_translate_library through the cache. The SPIR-V given out is the caller's to free. */
static int translate_cached(const BD12RtLibrary *lib, BeerD3D12TranslatedShader *shared, BeerD3D12RtShader *out, uint32_t capacity,
                            uint32_t *count, BeerD3D12LocalSigLookup lookup, void *user)
{
    const uint64_t key = translation_key(lib, lookup, user);
    pthread_mutex_lock(&g_translation_lock);
    const RtTranslation *t = g_translations[key % 1024];
    while (t && t->key != key) t = t->next;
    pthread_mutex_unlock(&g_translation_lock);         /* entries are never changed or freed */
    if (!t) {
        BeerD3D12TranslatedShader *own = calloc(1, sizeof(*own));
        RtTranslation *made = calloc(1, sizeof(*made));
        uint32_t n = 0;
        if (!own || !made || !beer_d3d12_dxil_translate_library(lib->code, lib->size, own, out, capacity, &n, lookup, user)) {
            free(own); free(made);
            return 0;
        }
        made->key = key;
        made->count = n;
        made->descriptor_count = own->descriptor_count;
        made->shaders = malloc((n ? n : 1) * sizeof(*made->shaders));
        made->descriptors = malloc((own->descriptor_count ? own->descriptor_count : 1) * sizeof(*made->descriptors));
        if (!made->shaders || !made->descriptors) {
            for (uint32_t i = 0; i < n; ++i) free(out[i].spirv);
            free(made->shaders); free(made->descriptors); free(made); free(own);
            return 0;
        }
        memcpy(made->shaders, out, n * sizeof(*out));
        memcpy(made->descriptors, own->descriptors, own->descriptor_count * sizeof(*made->descriptors));
        free(own);
        pthread_mutex_lock(&g_translation_lock);        /* the same key twice: both stay, the newer one is found */
        for (uint32_t i = 0; i < n; ++i) g_translation_bytes += out[i].spirv_size;
        made->next = g_translations[key % 1024];
        g_translations[key % 1024] = made;
        pthread_mutex_unlock(&g_translation_lock);
        t = made;
    }
    for (uint32_t i = 0; i < t->count && i < capacity; ++i) {
        out[i] = t->shaders[i];
        out[i].spirv = malloc(t->shaders[i].spirv_size);
        if (!out[i].spirv) { while (i) free(out[--i].spirv); return 0; }
        memcpy(out[i].spirv, t->shaders[i].spirv, t->shaders[i].spirv_size);
    }
    *count = t->count;
    if (merge_descriptors(shared, t->descriptors, t->descriptor_count)) return 1;
    for (uint32_t i = 0; i < t->count; ++i) free(out[i].spirv);
    return 0;
}

/* Linked pipelines (opt-in, BEER_BD12_RT_LIBRARIES=1). D3D12 gives a shader one identifier in every state object, and
 * UE relies on it: each material is first a state object of its own, whose identifier goes into the shader table, and
 * then part of a large pipeline that grows by one material when a new one comes into view. Vulkan handles belong to a
 * pipeline, NVIDIA gives those of destroyed pipelines out again, and a whole creation took 27 s for 385 materials.
 * Here every shader group is a pipeline library, compiled once and kept for the process. With
 * VK_EXT_pipeline_library_group_handles its handle is valid in every pipeline that links it.
 * Libraries and the pipelines that link them need the same layout, so there is one, with a block of bindings for each
 * kind of descriptor (d3d12_dxil_translator.c assign() numbers them); a shader uses only a few of them. */
int g_bd12_rt_libraries;
#define RT_LINK_CACHE_GROUPS 16u   /* pipelines from this size on keep their translations */
#define RT_LINK_PUSH_BYTES 64u     /* the DXR translator's 16 push words */
static pthread_mutex_t g_link_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { VkDescriptorSetLayout set; VkPipelineLayout layout; int failed; } g_link;
/* A library lives while a pipeline uses it, and the RT_LINK_IDLE most recently released ones stay (~2.5 MB each on NVIDIA;
 * games build thousands of one-material state objects at the menu and release them). */
#define RT_LINK_IDLE 400u
#define RT_LINK_BUCKETS 4096u
struct RtLinkEntry { uint64_t key, released; VkPipeline library; uint32_t users; struct RtLinkEntry *next; };
static RtLinkEntry *g_link_table[RT_LINK_BUCKETS];
static uint32_t g_link_idle, g_link_live;
static uint64_t g_link_clock;

static const VkDescriptorType g_link_types[BEER_RT_BLOCKS] = {
    [BEER_RT_CBV] = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, [BEER_RT_SRV_IMAGE] = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
    [BEER_RT_SRV_TEXEL] = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, [BEER_RT_SRV_SSBO] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    [BEER_RT_ACCEL] = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, [BEER_RT_UAV_IMAGE] = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    [BEER_RT_UAV_TEXEL] = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, [BEER_RT_UAV_SSBO] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    [BEER_RT_SAMPLER] = VK_DESCRIPTOR_TYPE_SAMPLER };
/* Is the set-0 variable at this binding an array in the module? DXIL libraries give global constant buffers an unbounded
 * range (256 descriptors in assign()) although the code uses a single buffer. */
static int spirv_binding_is_array(const uint32_t *w, size_t n, uint32_t binding)
{
    for (size_t k = 5; k < n && (w[k] >> 16); k += w[k] >> 16) {
        if ((w[k] & 0xffff) != 71 || (w[k] >> 16) < 4 || w[k + 2] != 33 || w[k + 3] != binding) continue;
        const uint32_t id = w[k + 1];
        uint32_t set = 0, pointer = 0, pointee = 0;
        for (size_t j = 5; j < n && (w[j] >> 16); j += w[j] >> 16) {
            const uint32_t op = w[j] & 0xffff;
            if (op == 71 && (w[j] >> 16) >= 4 && w[j + 1] == id && w[j + 2] == 34) set = w[j + 3];
            else if (op == 59 && w[j + 2] == id) { pointer = w[j + 1]; break; }           /* OpVariable */
        }
        if (set || !pointer) continue;
        for (size_t j = 5; j < n && (w[j] >> 16) && !pointee; j += w[j] >> 16)
            if ((w[j] & 0xffff) == 32 && w[j + 1] == pointer) pointee = w[j + 3];         /* OpTypePointer */
        for (size_t j = 5; j < n && (w[j] >> 16); j += w[j] >> 16)
            if (((w[j] & 0xffff) == 28 || (w[j] & 0xffff) == 29) && w[j + 1] == pointee) return 1;   /* Op(Runtime)Array */
    }
    return 0;
}
/* The common layout, when these bindings fit it. */
static int link_layout(BD12Device *device, const VkDescriptorSetLayoutBinding *need, uint32_t count,
                       VkDescriptorSetLayout *set, VkPipelineLayout *layout)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (need[i].binding < BEER_RT_BLOCKS * BEER_RT_BLOCK && need[i].descriptorCount == 1 &&
            need[i].descriptorType == g_link_types[need[i].binding / BEER_RT_BLOCK]) continue;
        static unsigned logged;
        if (logged++ < 8) fprintf(stderr, "[BD12 RT] binding %u (type %d, %u descriptors) does not fit the common layout: pipeline "
                                  "not linked\n", need[i].binding, (int)need[i].descriptorType, need[i].descriptorCount);
        return 0;
    }
    pthread_mutex_lock(&g_link_lock);
    if (!g_link.layout && !g_link.failed) {
        VkDescriptorSetLayoutBinding all[BEER_RT_BLOCKS * BEER_RT_BLOCK];
        for (uint32_t i = 0; i < BEER_RT_BLOCKS * BEER_RT_BLOCK; ++i)
            all[i] = (VkDescriptorSetLayoutBinding){ .binding = i, .descriptorType = g_link_types[i / BEER_RT_BLOCK],
                                                     .descriptorCount = 1, .stageFlags = RT_ALL_STAGES };
        const VkDescriptorSetLayoutCreateInfo si = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                     .bindingCount = BEER_RT_BLOCKS * BEER_RT_BLOCK, .pBindings = all };
        VkDescriptorSetLayout sets[2] = { VK_NULL_HANDLE, bd12_mirror_layout(device) };
        const VkPushConstantRange range = { .stageFlags = RT_ALL_STAGES, .size = RT_LINK_PUSH_BYTES };
        const VkPipelineLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2,
            .pSetLayouts = sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
        if (!sets[1] || device->vk.CreateDescriptorSetLayout(device->device, &si, NULL, &sets[0]) != VK_SUCCESS) g_link.failed = 1;
        else if (device->vk.CreatePipelineLayout(device->device, &li, NULL, &g_link.layout) != VK_SUCCESS) {
            device->vk.DestroyDescriptorSetLayout(device->device, sets[0], NULL);
            g_link.layout = VK_NULL_HANDLE;
            g_link.failed = 1;
        } else g_link.set = sets[0];
        fprintf(stderr, "[BD12 RT] linked pipelines: common layout %s\n", g_link.failed ? "FAILED" : "made");
    }
    *set = g_link.set;
    *layout = g_link.layout;
    pthread_mutex_unlock(&g_link_lock);
    return g_link.layout != VK_NULL_HANDLE;
}
static RtLinkEntry *link_take(uint64_t key)       /* g_link_lock held; the caller becomes a user */
{
    RtLinkEntry *e = g_link_table[key % RT_LINK_BUCKETS];
    while (e && e->key != key) e = e->next;
    if (e && !e->users++) --g_link_idle;
    return e;
}
/* Gives up `count` uses and destroys the libraries released longest ago beyond RT_LINK_IDLE. The caller holds
 * g_rt_cache_lock (no pipeline is destroyed while the saver reads the pipeline cache). */
static void link_release(BD12Device *device, RtLinkEntry **used, uint32_t count)
{
    pthread_mutex_lock(&g_link_lock);
    for (uint32_t i = 0; i < count; ++i)
        if (used[i] && !--used[i]->users) { used[i]->released = ++g_link_clock; ++g_link_idle; }
    while (g_link_idle > RT_LINK_IDLE) {
        RtLinkEntry **oldest = NULL;
        for (uint32_t b = 0; b < RT_LINK_BUCKETS; ++b)
            for (RtLinkEntry **at = &g_link_table[b]; *at; at = &(*at)->next)
                if (!(*at)->users && (!oldest || (*at)->released < (*oldest)->released)) oldest = at;
        if (!oldest) break;
        RtLinkEntry *gone = *oldest;
        *oldest = gone->next;
        device->vk.DestroyPipeline(device->device, gone->library, NULL);
        free(gone);
        --g_link_idle;
        --g_link_live;
    }
    pthread_mutex_unlock(&g_link_lock);
}
typedef struct RtLinkJob {
    BD12Device *device;
    const VkRayTracingPipelineCreateInfoKHR *info;       /* the whole pipeline: its stages and groups */
    const VkRayTracingPipelineInterfaceCreateInfoKHR *interface;
    const uint64_t *keys, *group_keys;                   /* with and without the layout and sizes */
    RtLinkEntry **used;                                  /* one per group */
    uint32_t next, built;
    int failed;
} RtLinkJob;
static void *link_worker(void *argument)
{
    RtLinkJob *j = argument;
    for (;;) {
        const uint32_t g = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
        if (g >= j->info->groupCount || __atomic_load_n(&j->failed, __ATOMIC_RELAXED)) return NULL;
        if (j->used[g]) continue;
        VkRayTracingShaderGroupCreateInfoKHR group = j->info->pGroups[g];
        VkPipelineShaderStageCreateInfo stages[4];
        uint32_t count = 0;
        uint32_t *members[4] = { &group.generalShader, &group.closestHitShader, &group.anyHitShader, &group.intersectionShader };
        for (int m = 0; m < 4; ++m)
            if (*members[m] != VK_SHADER_UNUSED_KHR) { stages[count] = j->info->pStages[*members[m]]; *members[m] = count++; }
        VkRayTracingPipelineCreateInfoKHR info = *j->info;
        info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        info.pStages = stages; info.stageCount = count;
        info.pGroups = &group; info.groupCount = 1;
        info.pLibraryInterface = j->interface;
        VkPipeline library = VK_NULL_HANDLE;
        /* BEER_BD12_RT_LIB_LOG=1 (diagnostic): every library with its code hash and whether the cache had it */
        static int lib_log = -1;
        if (lib_log < 0) { const char *v = getenv("BEER_BD12_RT_LIB_LOG"); lib_log = v && *v == '1'; }
        VkPipelineCreationFeedback feedback = { 0 }, stage_feedback[4] = { { 0 } };
        const VkPipelineCreationFeedbackCreateInfo feedback_info = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = info.pNext,
            .pPipelineCreationFeedback = &feedback, .pipelineStageCreationFeedbackCount = count,
            .pPipelineStageCreationFeedbacks = stage_feedback };
        if (lib_log) info.pNext = &feedback_info;
        const uint64_t t_library = bd12_rt_now_ns();
        if (!count || j->device->vk_rt.CreateRayTracingPipelinesKHR(j->device->device, VK_NULL_HANDLE, g_rt_cache, 1, &info,
                                                                   NULL, &library) != VK_SUCCESS) {
            __atomic_store_n(&j->failed, 1, __ATOMIC_RELAXED);
            return NULL;
        }
        if (lib_log)
            fprintf(stderr, "[RT LIB] key %016llx code %016llx payload %u attr %u depth %u stages %u: %.1f ms, flags %x, stage flags %x\n",
                    (unsigned long long)j->keys[g], (unsigned long long)j->group_keys[g], j->interface->maxPipelineRayPayloadSize,
                    j->interface->maxPipelineRayHitAttributeSize, info.maxPipelineRayRecursionDepth, count,
                    (bd12_rt_now_ns() - t_library) / 1e6, feedback.flags, stage_feedback[0].flags);
        pthread_mutex_lock(&g_link_lock);
        RtLinkEntry *e = link_take(j->keys[g]);          /* the same group twice, or built by another pipeline meanwhile */
        const int duplicate = e != NULL;
        if (!e && (e = calloc(1, sizeof(*e)))) {
            *e = (RtLinkEntry){ .key = j->keys[g], .library = library, .users = 1, .next = g_link_table[j->keys[g] % RT_LINK_BUCKETS] };
            g_link_table[j->keys[g] % RT_LINK_BUCKETS] = e;
            ++g_link_live;
        }
        pthread_mutex_unlock(&g_link_lock);
        if (duplicate || !e) j->device->vk.DestroyPipeline(j->device->device, library, NULL);
        if (!e) { __atomic_store_n(&j->failed, 1, __ATOMIC_RELAXED); return NULL; }
        j->used[g] = e;
        __atomic_add_fetch(&j->built, 1, __ATOMIC_RELAXED);
    }
}
/* The pipeline from its groups' libraries, in group order. A single group that is not a ray generation shader stays the
 * library itself (*is_library): it is never dispatched. Anything but VK_SUCCESS: the caller creates it whole. */
static VkResult link_create(BD12Device *device, const VkRayTracingPipelineCreateInfoKHR *info, const uint64_t *group_keys,
                            uint32_t payload, uint32_t attributes, VkPipeline *pipeline, int *is_library, RtLinkEntry ***links)
{
    const uint32_t n = info->groupCount;
    uint64_t *keys = calloc(n, sizeof(*keys));
    VkPipeline *libraries = calloc(n, sizeof(*libraries));
    RtLinkEntry **used = calloc(n, sizeof(*used));
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (keys && libraries && used) {
        const VkRayTracingPipelineInterfaceCreateInfoKHR interface = {
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_INTERFACE_CREATE_INFO_KHR,
            .maxPipelineRayPayloadSize = payload, .maxPipelineRayHitAttributeSize = attributes };
        const uint64_t shape[4] = { (uint64_t)(uintptr_t)info->layout, payload, attributes, info->maxPipelineRayRecursionDepth };
        uint32_t missing = 0;
        pthread_mutex_lock(&g_link_lock);
        for (uint32_t g = 0; g < n; ++g) {
            keys[g] = replay_hash(shape, sizeof(shape), group_keys[g]);
            if (!(used[g] = link_take(keys[g]))) ++missing;
        }
        pthread_mutex_unlock(&g_link_lock);
        const uint64_t t0 = bd12_rt_now_ns();
        RtLinkJob job = { .device = device, .info = info, .interface = &interface, .keys = keys, .group_keys = group_keys, .used = used };
        enum { WORKERS = 12 };
        pthread_t threads[WORKERS];
        uint32_t want = missing < WORKERS ? missing : WORKERS, started = 0;
        const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        if (cpus > 4 && want > (uint32_t)cpus - 4) want = (uint32_t)cpus - 4;
        while (started + 1 < want && pthread_create(&threads[started], NULL, link_worker, &job) == 0) ++started;
        if (missing) link_worker(&job);
        for (uint32_t i = 0; i < started; ++i) pthread_join(threads[i], NULL);
        const uint64_t t1 = bd12_rt_now_ns();
        r = VK_ERROR_INITIALIZATION_FAILED;
        for (uint32_t g = 0; g < n; ++g) libraries[g] = used[g] ? used[g]->library : VK_NULL_HANDLE;
        const uint32_t general = info->pGroups[0].generalShader;
        if (!job.failed && n == 1 && (general == VK_SHADER_UNUSED_KHR || info->pStages[general].stage != VK_SHADER_STAGE_RAYGEN_BIT_KHR)) {
            *pipeline = libraries[0];
            *is_library = 1;
            r = VK_SUCCESS;
        } else if (!job.failed) {
            const VkPipelineLibraryCreateInfoKHR list = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
                                                          .libraryCount = n, .pLibraries = libraries };
            VkRayTracingPipelineCreateInfoKHR whole = *info;
            whole.stageCount = 0; whole.pStages = NULL;
            whole.groupCount = 0; whole.pGroups = NULL;
            whole.pLibraryInfo = &list;
            whole.pLibraryInterface = &interface;
            r = device->vk_rt.CreateRayTracingPipelinesKHR(device->device, VK_NULL_HANDLE, g_rt_cache, 1, &whole, NULL, pipeline);
        }
        if (n > 1 || r != VK_SUCCESS) fprintf(stderr, "[BD12 RT] linked %u groups: %u compiled in %.0f ms, link %.0f ms, %llu MB of SPIR-V kept, %u libraries (%u unused)%s\n", n, missing,
                (t1 - t0) / 1e6, (bd12_rt_now_ns() - t1) / 1e6, (unsigned long long)(g_translation_bytes >> 20), g_link_live, g_link_idle, r == VK_SUCCESS ? "" : " -- FAILED, creating it whole");
    }
    free(keys);
    free(libraries);
    if (r != VK_SUCCESS && used) { link_release(device, used, n); free(used); used = NULL; }
    *links = used;
    return r;
}

static int build(BD12RtPipeline *p)
{
    uint8_t *replay_handles = NULL;      /* group_count * 64: what is asked for, then what the pipeline got */
    uint64_t *replay_keys = NULL, *replay_shader_hash = NULL;
    uint8_t *replay_known = NULL;        /* set while this pipeline's new groups are claimed (replay_claim) */
    BD12Device *device = p->device;
    BD12RtDesc *d = &p->desc;
    BeerD3D12TranslatedShader *shared = calloc(1, sizeof(*shared));
    /* No fixed limits: path-tracing state objects carry hundreds of hit groups, and a group left out has no
     * identifier, so its records would trace nothing. */
    RtShader *shaders = NULL;
    uint32_t shader_count = 0, shader_capacity = 0;
    VkPipelineShaderStageCreateInfo *stages = NULL;
    VkRayTracingShaderGroupCreateInfoKHR *groups = NULL;
    uint32_t group_capacity = 0;
    enum { LIBRARY_ENTRIES = 4096 };
    BeerD3D12RtShader *translated = calloc(LIBRARY_ENTRIES, sizeof(*translated));
    BD12ShaderBinding bindings[BEER_D3D12_MAX_SHADER_DESCRIPTORS];
    BD12ShaderBinding *copy = NULL, *bindless = NULL;
    VkDescriptorType *types = NULL;
    VkDescriptorSetLayoutBinding *layout_bindings = NULL;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t group_count = 0, set_count = 0, bindless_count = 0, bindless_words = 0, copy_count = 0;
    int ok = 0, uses_mirror = 0, shared_layouts = 0, is_library = 0;
    RtLinkEntry **links = NULL;
    if (!shared || !translated) { free(shared); free(translated); return 0; }

    /* 1. translate every library, keeping the exported entry points */
    for (uint32_t l = 0; l < d->library_count; ++l) {
        uint32_t count = 0;
        const BD12RtLibrary *lib = &d->libraries[l];
        LocalLookup lookup = { d, lib };
        const uint64_t t_translate = bd12_rt_now_ns();
        const int translated_ok = g_bd12_rt_libraries && lib->export_count &&
                                  d->hit_group_count >= RT_LINK_CACHE_GROUPS ?
            translate_cached(lib, shared, translated, LIBRARY_ENTRIES, &count, local_lookup, &lookup) :
            beer_d3d12_dxil_translate_library(lib->code, lib->size, shared, translated, LIBRARY_ENTRIES, &count,
                                              local_lookup, &lookup);
        __atomic_add_fetch(&g_rt_translate_ns, bd12_rt_now_ns() - t_translate, __ATOMIC_RELAXED);
        if (translated_ok && getenv("BEER_DXR_DUMP")) {   /* BEER_DXR_DUMP=<dir>: the library and its SPIR-V by name */
            char path[640];
            for (uint32_t i = 0; i < count; ++i) {
                snprintf(path, sizeof(path), "%s/%s.spv", getenv("BEER_DXR_DUMP"), translated[i].name);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(translated[i].spirv, 1, translated[i].spirv_size, f); fclose(f); }
                snprintf(path, sizeof(path), "%s/%s.dxil", getenv("BEER_DXR_DUMP"), translated[i].name);
                f = fopen(path, "wb");
                if (f) { fwrite(lib->code, 1, lib->size, f); fclose(f); }
            }
        }
        if (!translated_ok) {
            fprintf(stderr, "[BD12 RT] DXIL library %u could not be translated\n", l);
            goto done;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const char *export_name = NULL;
            if (!lib->export_count) export_name = translated[i].name;
            for (uint32_t e = 0; e < lib->export_count && !export_name; ++e) {
                const char *from = lib->exports[e].rename_from[0] ? lib->exports[e].rename_from : lib->exports[e].name;
                if (!strcmp(from, translated[i].name)) export_name = lib->exports[e].name;
            }
            if (export_name && getenv("BEER_DXR_DUMP") && strcmp(export_name, translated[i].name))
                fprintf(stderr, "[DXR DUMP] %s is %s (pipeline %p)\n", export_name, translated[i].name, (void *)p);
            if (export_name && getenv("BEER_DXR_DUMP_MATCH") && strstr(export_name, getenv("BEER_DXR_DUMP_MATCH"))) {
                /* BEER_DXR_DUMP_MATCH=<export substring> with BEER_DXR_DUMP_TO=<dir>: that export's SPIR-V once per
                 * pipeline shape, to compare what one shader becomes in different pipelines */
                char path[700];
                snprintf(path, sizeof(path), "%s/%s.L%u.H%u.spv", getenv("BEER_DXR_DUMP_TO") ? getenv("BEER_DXR_DUMP_TO") : "/tmp",
                         export_name, d->library_count, d->hit_group_count);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(translated[i].spirv, 1, translated[i].spirv_size, f); fclose(f); }
                fprintf(stderr, "[DXR DUMP] wrote %s (%zu bytes)\n", path, (size_t)translated[i].spirv_size);
            }
            if (export_name && getenv("BEER_DXR_CULL0") && strstr(export_name, getenv("BEER_DXR_CULL0"))) {
                /* BEER_DXR_CULL0=<export substring> (diagnostic): that shader's ray queries get cull mask 0, so no
                 * instance is ever visited; tells a traversal hang from one in the rest of the shader. */
                uint32_t *w = (uint32_t *)translated[i].spirv;
                const size_t n = translated[i].spirv_size / 4;
                uint32_t uint_type = 0, zero = 0, patched = 0;
                for (size_t k = 5; k < n && (w[k] >> 16); k += w[k] >> 16) {
                    const uint32_t op = w[k] & 0xffff, len = w[k] >> 16;
                    if (op == 21 && len == 4 && w[k + 2] == 32 && w[k + 3] == 0) uint_type = w[k + 1];   /* OpTypeInt 32 0 */
                    if (op == 43 && len == 4 && uint_type && w[k + 1] == uint_type && w[k + 3] == 0 && !zero) zero = w[k + 2];
                    if (op == 4473 && len >= 9 && zero) { w[k + 4] = zero; ++patched; }   /* OpRayQueryInitializeKHR */
                }
                fprintf(stderr, "[DXR] %s: %u ray queries get cull mask 0\n", export_name, patched);
            }
            if (export_name && getenv("BEER_DXR_NOWRITE") && strstr(export_name, getenv("BEER_DXR_NOWRITE"))) {
                /* BEER_DXR_NOWRITE=<export substring> (diagnostic): that shader's OpImageWrite become OpNop */
                uint32_t *w = (uint32_t *)translated[i].spirv;
                const size_t n = translated[i].spirv_size / 4;
                uint32_t patched = 0;
                for (size_t k = 5; k < n && (w[k] >> 16); ) {
                    const uint32_t op = w[k] & 0xffff, len = w[k] >> 16;
                    if (op == 99) { for (uint32_t j = 0; j < len; ++j) w[k + j] = (1u << 16) | 0u; ++patched; }
                    k += len;
                }
                fprintf(stderr, "[DXR] %s: %u image writes removed\n", export_name, patched);
            }
            if (export_name && getenv("BEER_DXR_DUMP")) {
                char path[640];
                snprintf(path, sizeof(path), "%s/%s.spv", getenv("BEER_DXR_DUMP"), export_name);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(translated[i].spirv, 1, translated[i].spirv_size, f); fclose(f); }
                fprintf(stderr, "[DXR] export %s = %s\n", export_name, translated[i].name);
            }
            if (!export_name || find_shader(shaders, shader_count, export_name) >= 0) { free(translated[i].spirv); continue; }
            if (shader_count == shader_capacity) {
                const uint32_t capacity = shader_capacity ? shader_capacity * 2 : 64;
                RtShader *grown = realloc(shaders, capacity * sizeof(*grown));
                if (!grown) {
                    for (uint32_t k = i; k < count; ++k) free(translated[k].spirv);
                    goto done;
                }
                memset(grown + shader_capacity, 0, (capacity - shader_capacity) * sizeof(*grown));
                shaders = grown;
                shader_capacity = capacity;
            }
            RtShader *s = &shaders[shader_count++];
            if (translated[i].uses_heap) uses_mirror = 1;
            snprintf(s->name, sizeof(s->name), "%s", export_name);
            s->stage = translated[i].stage;
            s->spirv = translated[i].spirv;
            s->spirv_size = translated[i].spirv_size;
        }
    }
    if (!shader_count) goto done;

    const int big = d->library_count > 50;      /* stage log for the large pipelines (a build that never returned) */
    if (big) fprintf(stderr, "[BD12 RT] pipeline %p: %u libraries translated, %u shaders, %u descriptors\n", (void *)p,
                     d->library_count, shader_count, shared->descriptor_count);
    /* 2. one descriptor layout for the whole pipeline */
    for (uint32_t i = 0; i < shared->descriptor_count; ++i) {
        const BeerD3D12ShaderDescriptor *s = &shared->descriptors[i];
        bindings[i] = (BD12ShaderBinding){
            .type = s->type, .space = s->register_space, .reg = s->register_index,
            .is_buffer = s->resource_type == BEER_D3D12_SHADER_RESOURCE_BUFFER,
            .is_accel = s->resource_type == BEER_D3D12_SHADER_RESOURCE_ACCEL,
            .count = s->count ? s->count : 1, .binding = s->binding, .bindless = s->bindless,
            .push_word = s->push_word, .heap_class = s->heap_class, .is_ssbo = s->ssbo
        };
    }
    copy = calloc(shared->descriptor_count ? shared->descriptor_count : 1, sizeof(*copy));
    bindless = calloc(shared->descriptor_count ? shared->descriptor_count : 1, sizeof(*bindless));
    types = calloc(shared->descriptor_count ? shared->descriptor_count : 1, sizeof(*types));
    layout_bindings = calloc(shared->descriptor_count ? shared->descriptor_count : 1, sizeof(*layout_bindings));
    if (!copy || !bindless || !types || !layout_bindings) goto done;
    for (uint32_t i = 0; i < shared->descriptor_count; ++i) {
        if (bindings[i].bindless) {
            bindless[bindless_count++] = bindings[i];
            if (bindings[i].push_word + 1 > bindless_words) bindless_words = bindings[i].push_word + 1;
        } else copy[copy_count++] = bindings[i];
    }
    /* Dense binding numbers (deterministic: array order), applied to every module. */
    {
        BD12ShaderBinding scratch[BEER_D3D12_MAX_SHADER_DESCRIPTORS];
        /* Stable identifiers: the translator's register-derived numbers are kept as they are (dense numbers depend on
         * the pipeline's other libraries, and the same shader must be the same SPIR-V everywhere). */
        static int stable = -1;
        if (stable < 0) { const char *w = getenv("BEER_BD12_RT_STABLE_CODE"); stable = (w && *w == '1') || g_bd12_rt_replay_size || g_bd12_rt_libraries; }
        if (stable)
            for (uint32_t i = 0; i < copy_count; ++i) { copy[i].source_binding = copy[i].binding; copy[i].stage = 0; }
        for (uint32_t s = 0; s < shader_count && !stable; ++s) {
            uint32_t next = 0;
            memcpy(scratch, copy, copy_count * sizeof(*copy));
            uint32_t *dense = bd12_densify_bindings((const uint32_t *)shaders[s].spirv, shaders[s].spirv_size, scratch, copy_count, &next);
            if (!dense) goto done;
            free(shaders[s].spirv);
            shaders[s].spirv = (uint8_t *)dense;
            /* `copy` keeps the translator's numbers until every module is done: it is what the next one is matched
             * against. Overwritten after the first, all others kept numbers that are not in the layout. */
            if (s + 1 == shader_count) memcpy(copy, scratch, copy_count * sizeof(*copy));
        }
        if (!shader_count) goto done;
    }
    for (uint32_t i = 0; g_bd12_rt_libraries && i < copy_count; ++i) {
        int array = copy[i].count <= 1;
        for (uint32_t k = 0; k < shader_count && !array; ++k)
            array = spirv_binding_is_array((const uint32_t *)shaders[k].spirv, shaders[k].spirv_size / 4, copy[i].binding);
        if (!array) copy[i].count = 1;
    }
    for (uint32_t i = 0; i < copy_count; ++i) {
        if (!bd12_binding_descriptor_type(&copy[i], &types[i])) goto done;
        layout_bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = copy[i].binding, .descriptorType = types[i], .descriptorCount = copy[i].count ? copy[i].count : 1,
            .stageFlags = RT_ALL_STAGES
        };
    }
    const int linked = g_bd12_rt_libraries && bindless_words * 4 <= RT_LINK_PUSH_BYTES &&
                       link_layout(device, layout_bindings, copy_count, &set_layout, &layout);
    shared_layouts = linked;
    if (!linked) { set_layout = VK_NULL_HANDLE; layout = VK_NULL_HANDLE; }
    if (!linked) {
        VkDescriptorBindingFlags *binding_flags = calloc(copy_count ? copy_count : 1, sizeof(*binding_flags));
        VkDescriptorSetLayoutBindingFlagsCreateInfo flags_info;
        VkDescriptorSetLayoutCreateInfo info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                 .pNext = binding_flags ? bd12_layout_partial_arrays(device, layout_bindings,
                                                          copy_count, binding_flags, &flags_info) : NULL,
                                                 .bindingCount = copy_count, .pBindings = layout_bindings };
        const VkResult layout_result = device->vk.CreateDescriptorSetLayout(device->device, &info, NULL, &set_layout);
        free(binding_flags);
        if (layout_result != VK_SUCCESS) goto done;
    }
    if (!linked) {
        VkDescriptorSetLayout set_layouts[2] = { set_layout, VK_NULL_HANDLE };
        set_count = 1;
        if (bindless_words || uses_mirror) {
            set_layouts[1] = bd12_mirror_layout(device);
            if (!set_layouts[1]) goto done;
            set_count = 2;
        }
        VkPushConstantRange range = { .stageFlags = RT_ALL_STAGES, .size = bindless_words * 4 };
        VkPipelineLayoutCreateInfo info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                            .setLayoutCount = set_count, .pSetLayouts = set_layouts,
                                            .pushConstantRangeCount = bindless_words ? 1u : 0u, .pPushConstantRanges = &range };
        if (device->vk.CreatePipelineLayout(device->device, &info, NULL, &layout) != VK_SUCCESS) goto done;
    }

    if (big) fprintf(stderr, "[BD12 RT] pipeline %p: layout made (%u set bindings, %u heap tables, %u push words)\n",
                     (void *)p, copy_count, bindless_count, bindless_words);
    /* 3. modules, stages and groups */
    group_capacity = shader_count + d->hit_group_count;
    stages = calloc(shader_count, sizeof(*stages));
    groups = calloc(group_capacity ? group_capacity : 1, sizeof(*groups));
    if (!stages || !groups) goto done;
    for (uint32_t i = 0; i < shader_count; ++i) {
        if (bd12_create_shader_module(device, (const uint32_t *)shaders[i].spirv, shaders[i].spirv_size,
                                      &shaders[i].module) != VK_SUCCESS) {
            fprintf(stderr, "[BD12 RT] shader module for %s rejected\n", shaders[i].name);
            goto done;
        }
        {   /* every set-0 binding a module declares must be in the pipeline's layout */
            const uint32_t *w = (const uint32_t *)shaders[i].spirv;
            const size_t n = shaders[i].spirv_size / 4;
            uint32_t lost = 0, last = 0;
            for (size_t k = 5; k < n && (w[k] >> 16); k += w[k] >> 16) {
                if ((w[k] & 0xffff) != 71 || (w[k] >> 16) < 4 || w[k + 2] != 33) continue;
                int heap = 0, known = 0;
                for (size_t j = 5; j < n && (w[j] >> 16); j += w[j] >> 16)
                    if ((w[j] & 0xffff) == 71 && (w[j] >> 16) >= 4 && w[j + 1] == w[k + 1] && w[j + 2] == 34) heap = w[j + 3] != 0;
                for (uint32_t c = 0; c < copy_count && !known; ++c) known = copy[c].binding == w[k + 3];
                if (!heap && !known) { ++lost; last = w[k + 3]; }
            }
            static unsigned logged;
            if (lost && logged++ < 12)
                fprintf(stderr, "[BD12 RT] %s: %u bindings are not in the layout (e.g. %u)\n", shaders[i].name, lost, last);
        }
        stages[i] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                       .stage = vk_stage(shaders[i].stage), .module = shaders[i].module, .pName = "main" };
    }
    p->group_names = calloc(group_capacity ? group_capacity : 1, sizeof(*p->group_names));
    if (!p->group_names) goto done;
    for (uint32_t i = 0; i < shader_count && group_count < group_capacity; ++i) {
        const uint32_t st = shaders[i].stage;
        if (st != 9 && st != 11 && st != 12) continue;       /* general groups: miss, raygen, callable */
        groups[group_count] = (VkRayTracingShaderGroupCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR, .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
            .generalShader = i, .closestHitShader = VK_SHADER_UNUSED_KHR, .anyHitShader = VK_SHADER_UNUSED_KHR,
            .intersectionShader = VK_SHADER_UNUSED_KHR };
        snprintf(p->group_names[group_count++], 128, "%s", shaders[i].name);
    }
    for (uint32_t h = 0; h < d->hit_group_count && group_count < group_capacity; ++h) {
        const BD12RtHitGroup *hg = &d->hit_groups[h];
        groups[group_count] = (VkRayTracingShaderGroupCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = hg->type ? VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR : VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
            .generalShader = VK_SHADER_UNUSED_KHR, .closestHitShader = VK_SHADER_UNUSED_KHR, .anyHitShader = VK_SHADER_UNUSED_KHR,
            .intersectionShader = VK_SHADER_UNUSED_KHR };
        int index;
        if ((index = find_shader(shaders, shader_count, hg->closest_hit)) >= 0) groups[group_count].closestHitShader = (uint32_t)index;
        if ((index = find_shader(shaders, shader_count, hg->any_hit)) >= 0) groups[group_count].anyHitShader = (uint32_t)index;
        if ((index = find_shader(shaders, shader_count, hg->intersection)) >= 0) groups[group_count].intersectionShader = (uint32_t)index;
        snprintf(p->group_names[group_count++], 128, "%s", hg->name);
    }
    {
        VkRayTracingPipelineCreateInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
            .stageCount = shader_count, .pStages = stages, .groupCount = group_count, .pGroups = groups,
            .maxPipelineRayRecursionDepth = d->max_recursion ? (d->max_recursion < device->rt_max_recursion ? d->max_recursion : device->rt_max_recursion) : 1,
            .layout = layout
        };
        uint32_t replay_asked = 0;
        if (g_bd12_rt_replay_size && group_count) {
            replay_handles = calloc(group_count, 64);
            replay_keys = calloc(group_count, sizeof(*replay_keys));
            replay_shader_hash = calloc(shader_count ? shader_count : 1, sizeof(*replay_shader_hash));
            if (replay_handles && replay_keys && replay_shader_hash) {
                info.flags |= VK_PIPELINE_CREATE_RAY_TRACING_SHADER_GROUP_HANDLE_CAPTURE_REPLAY_BIT_KHR;
                for (uint32_t i = 0; i < shader_count; ++i)
                    replay_shader_hash[i] = replay_hash(shaders[i].spirv, shaders[i].spirv_size, 1469598103934665603ull);
                for (uint32_t g = 0; g < group_count; ++g) {
                    const uint32_t members[4] = { groups[g].generalShader, groups[g].closestHitShader, groups[g].anyHitShader,
                                                  groups[g].intersectionShader };
                    uint64_t key = replay_hash(p->group_names[g], strlen(p->group_names[g]), 1469598103934665603ull + groups[g].type);
                    /* Same export name and same SPIR-V. BEER_BD12_RT_HANDLE_REPLAY_BYNAME=1 (diagnostic) matches by name
                     * alone, D3D12's rule; NVIDIA refuses the handle when the code differs (binding numbers differ
                     * between pipelines), and large pipelines then failed to build at all (PBZ, 2026-12-26). */
                    static int exact = -1;
                    if (exact < 0) { const char *e = getenv("BEER_BD12_RT_HANDLE_REPLAY_BYNAME"); exact = !(e && *e == '1'); }
                    for (int m = 0; exact && m < 4; ++m) {
                        const uint64_t h = members[m] < shader_count ? replay_shader_hash[members[m]] : 0x9e3779b97f4a7c15ull;
                        key = replay_hash(&h, 8, key);
                    }
                    replay_keys[g] = key;
                    {   /* the same export name with other code keeps no identifier: counted, first ones named */
                        const uint64_t by_name = replay_hash(p->group_names[g], strlen(p->group_names[g]), 0x51ed270b0badc0deull);
                        uint8_t entry[64] = { 0 };
                        static unsigned differ, named;
                        if (replay_map(by_name, entry, 0)) {
                            uint64_t first; memcpy(&first, entry, 8);
                            if (first != key && (++differ, named++ < 12))
                                fprintf(stderr, "[BD12 RT] %s has other code than in its first pipeline (%u so far; this "
                                        "pipeline: %u groups)\n", p->group_names[g], differ, group_count);
                        } else {
                            memcpy(entry, &key, 8);
                            replay_map(by_name, entry, 1);
                        }
                    }
                }
                replay_known = calloc(group_count, 1);
                if (!replay_known) goto done;
                replay_asked = replay_claim(replay_keys, group_count, replay_handles, replay_known);
                for (uint32_t g = 0; g < group_count; ++g)
                    if (replay_known[g]) groups[g].pShaderGroupCaptureReplayHandle = replay_handles + (size_t)g * 64;
            }
        }
        if (big) fprintf(stderr, "[BD12 RT] pipeline %p: modules made, creating %u groups (%u ask for their identifier)\n",
                         (void *)p, group_count, replay_asked);
        const uint64_t t_create = bd12_rt_now_ns();
        rt_cache_init(device);
        /* BEER_BD12_RT_CREATE_SERIAL=1 (diagnostic): one creation at a time */
        static pthread_mutex_t serial = PTHREAD_MUTEX_INITIALIZER;
        static int serialise = -1;
        if (serialise < 0) {
            const char *o = getenv("BEER_BD12_RT_CREATE_SERIAL");
            serialise = o && *o == '1';
        }
        if (serialise) pthread_mutex_lock(&serial);
        pthread_rwlock_rdlock(&g_rt_cache_lock);
        VkResult r = VK_INCOMPLETE;
        if (linked && group_count) {
            uint64_t *keys = calloc(group_count, sizeof(*keys)), *code = calloc(shader_count, sizeof(*code));
            for (uint32_t i = 0; keys && code && i < shader_count; ++i)
                code[i] = replay_hash(shaders[i].spirv, shaders[i].spirv_size, 1469598103934665603ull);
            for (uint32_t g = 0; keys && code && g < group_count; ++g) {      /* the export's name and its code */
                const uint32_t m[4] = { groups[g].generalShader, groups[g].closestHitShader, groups[g].anyHitShader,
                                        groups[g].intersectionShader };
                keys[g] = replay_hash(p->group_names[g], strlen(p->group_names[g]), 1469598103934665603ull + groups[g].type);
                for (int k = 0; k < 4; ++k) {
                    const uint64_t h = m[k] < shader_count ? code[m[k]] : 0x9e3779b97f4a7c15ull;
                    keys[g] = replay_hash(&h, 8, keys[g]);
                }
            }
            /* sizes rounded up: a library links only into pipelines with the same ones */
            if (keys && code)
                r = link_create(device, &info, keys, (d->max_payload + 63u) / 64u * 64u + (d->max_payload ? 0u : 64u),
                                d->max_attributes > 8 ? 32 : 8, &pipeline, &is_library, &links);
            free(keys);
            free(code);
        }
        if (r != VK_SUCCESS) { pipeline = VK_NULL_HANDLE; r = rt_create(device, &info, &pipeline); }
        if (r != VK_SUCCESS && replay_asked) {   /* the driver could not give the handles again: new ones */
            fprintf(stderr, "[BD12 RT] pipeline %p: %u of %u identifiers could not be kept (%d); created with new ones\n",
                    (void *)p, replay_asked, group_count, (int)r);
            for (uint32_t g = 0; g < group_count; ++g) groups[g].pShaderGroupCaptureReplayHandle = NULL;
            replay_asked = 0;
            pipeline = VK_NULL_HANDLE;
            r = device->vk_rt.CreateRayTracingPipelinesKHR(device->device, VK_NULL_HANDLE, g_rt_cache, 1, &info, NULL, &pipeline);
        }
        pthread_rwlock_unlock(&g_rt_cache_lock);
        if (serialise) pthread_mutex_unlock(&serial);
        if (r == VK_SUCCESS && (info.flags & VK_PIPELINE_CREATE_RAY_TRACING_SHADER_GROUP_HANDLE_CAPTURE_REPLAY_BIT_KHR)) {
            const uint32_t size = g_bd12_rt_replay_size;
            uint8_t *got = calloc(group_count, size);
            if (got && device->vk_rt.GetRayTracingCaptureReplayShaderGroupHandlesKHR(device->device, pipeline, 0, group_count,
                                                                                    (size_t)group_count * size, got) == VK_SUCCESS)
                for (uint32_t g = 0; g < group_count; ++g) {
                    uint8_t entry[64] = { 0 };
                    memcpy(entry, got + (size_t)g * size, size);
                    replay_map(replay_keys[g], entry, 1);
                }
            free(got);
            static unsigned logged;
            if (logged++ < 400 || replay_asked > 64)
                fprintf(stderr, "[BD12 RT] pipeline %p: %u of %u groups kept their identifier\n", (void *)p, replay_asked,
                        group_count);
        }
        if (replay_known) { replay_release(replay_keys, group_count, replay_known); free(replay_known); replay_known = NULL; }
        if (r == VK_SUCCESS && g_rt_cache) {
            __atomic_add_fetch(&g_rt_cache_new, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&g_rt_cache_last_ns, bd12_rt_now_ns(), __ATOMIC_RELEASE);
        }
        __atomic_add_fetch(&g_rt_create_ns, bd12_rt_now_ns() - t_create, __ATOMIC_RELAXED);
        if (r != VK_SUCCESS) { fprintf(stderr, "[BD12 RT] vkCreateRayTracingPipelinesKHR failed: %d\n", (int)r); goto done; }
    }
    if (big) fprintf(stderr, "[BD12 RT] pipeline %p: created\n", (void *)p);
    p->handle_size = device->rt_handle_size;
    p->handles = malloc((size_t)group_count * p->handle_size);
    if (!p->handles || device->vk_rt.GetRayTracingShaderGroupHandlesKHR(device->device, pipeline, 0, group_count,
                                                                         (size_t)group_count * p->handle_size, p->handles) != VK_SUCCESS)
        goto done;
    p->group_count = group_count;
    p->base.device = device;
    p->base.layout = layout;
    p->base.pipeline = pipeline;
    p->base.set_layout = set_layout;
    p->shared_layout = linked;
    p->is_library = is_library;
    p->links = links;
    links = NULL;
    p->base.bindings = copy;
    p->base.binding_types = types;
    p->base.binding_count = copy_count;
    p->base.bindless = bindless;
    p->base.bindless_count = bindless_count;
    p->base.bindless_words = bindless_words;
    p->uses_mirror = uses_mirror;
    copy = NULL; types = NULL; bindless = NULL;
    set_layout = VK_NULL_HANDLE; layout = VK_NULL_HANDLE; pipeline = VK_NULL_HANDLE;
    ok = 1;
    if (getenv("BEER_DXR_PROBE")) {
        fprintf(stderr, "[BD12 RT] pipeline %p built: %u shaders, %u groups, %u descriptors (%u bindless words), %u local root signatures%s\n",
                (void *)p, shader_count, group_count, copy_count, bindless_words, d->local_count, uses_mirror ? ", local tables" : "");
        if (getenv("BEER_DXR_LIST") && copy_count <= 6) {
            for (uint32_t i = 0; i < shader_count; ++i)
                fprintf(stderr, "[BD12 RT]   shader %s stage=%u\n", shaders[i].name, shaders[i].stage);
            for (uint32_t i = 0; i < p->base.binding_count; ++i)
                fprintf(stderr, "[BD12 RT]   binding type=%u space=%u reg=%u count=%u accel=%u\n", p->base.bindings[i].type,
                        p->base.bindings[i].space, p->base.bindings[i].reg, p->base.bindings[i].count, p->base.bindings[i].is_accel);
        }
    }
done:
    for (uint32_t i = 0; i < shader_count; ++i) {
        if (shaders[i].module) device->vk.DestroyShaderModule(device->device, shaders[i].module, NULL);
        free(shaders[i].spirv);
    }
    if (links) {
        pthread_rwlock_rdlock(&g_rt_cache_lock);
        link_release(device, links, group_count);
        pthread_rwlock_unlock(&g_rt_cache_lock);
        free(links);
    }
    if (pipeline && !is_library) device->vk.DestroyPipeline(device->device, pipeline, NULL);
    if (layout && !shared_layouts) device->vk.DestroyPipelineLayout(device->device, layout, NULL);
    if (set_layout && !shared_layouts) device->vk.DestroyDescriptorSetLayout(device->device, set_layout, NULL);
    free(copy); free(bindless); free(types); free(layout_bindings);
    free(shaders); free(stages); free(groups); free(translated);
    free(shared);
    free(replay_handles); free(replay_keys); free(replay_shader_hash);
    return ok;
}

/* Diagnostic (BEER_DXR_PROBE): every built pipeline, to find which one a shader table's identifiers came from. */
static BD12RtPipeline *g_rt_built[512];
static uint32_t g_rt_built_count;

/* BEER_DXR_SBT_CHECK=1 (diagnostic): the first records of the raygen, miss and hit tables of the first dispatches are
 * copied (on the GPU, before the trace) to a readback buffer; a thread names the pipeline and group each identifier
 * belongs to, so a dispatch whose table holds another pipeline's identifiers shows up even when the trace hangs. */
static pthread_mutex_t g_sbt_lock = PTHREAD_MUTEX_INITIALIZER;
static BD12RtPipeline **g_all;
static uint32_t g_all_count, g_all_capacity;
#define SBT_SLOTS 16u
static BD12Buffer *g_sbt_rb;
static struct { BD12RtPipeline *bound; uint32_t dims[3]; int used, reported; uint64_t when_ns; } g_sbt_meta[SBT_SLOTS];
static void rt_registry_remove(BD12RtPipeline *p)
{
    pthread_mutex_lock(&g_sbt_lock);
    for (uint32_t i = 0; i < g_all_count; ++i)
        if (g_all[i] == p) { g_all[i] = g_all[--g_all_count]; break; }
    pthread_mutex_unlock(&g_sbt_lock);
}
static const char *sbt_name(const uint8_t *id, BD12RtPipeline *bound, char *out, size_t size)
{
    int zero = 1;
    for (int k = 0; k < 32; ++k) zero &= !id[k];
    if (zero) { snprintf(out, size, "zero"); return out; }
    snprintf(out, size, "UNKNOWN %02x%02x%02x%02x", id[0], id[1], id[2], id[3]);
    for (uint32_t g = 0; bound && bound->handles && g < bound->group_count; ++g)
        if (!memcmp(bound->handles + (size_t)g * bound->handle_size, id, 32)) {
            snprintf(out, size, "%s (group %u of the bound pipeline)", bound->group_names[g], g);
            return out;
        }
    pthread_mutex_lock(&g_sbt_lock);
    for (uint32_t i = 0; i < g_all_count; ++i) {
        BD12RtPipeline *q = g_all[i];
        if (!q || !q->handles) continue;
        for (uint32_t g = 0; g < q->group_count; ++g)
            if (!memcmp(q->handles + (size_t)g * q->handle_size, id, 32)) {
                snprintf(out, size, "%s of %s%p (%u groups, %u libraries, %u hit groups, %u locals; bound: %u groups, "
                         "%u libraries, %u hit groups, %u locals; same desc bytes: %s)", q->group_names[g],
                         q == bound ? "the bound pipeline " : "OTHER pipeline ", (void *)q, q->group_count,
                         q->desc.library_count, q->desc.hit_group_count, q->desc.local_count, bound->group_count,
                         bound->desc.library_count, bound->desc.hit_group_count, bound->desc.local_count,
                         q->desc.library_count == bound->desc.library_count && q->desc.library_count &&
                         q->desc.libraries[0].size == bound->desc.libraries[0].size &&
                         !memcmp(q->desc.libraries[0].code, bound->desc.libraries[0].code, q->desc.libraries[0].size) ?
                         "library 0 identical" : "libraries differ");
                pthread_mutex_unlock(&g_sbt_lock);
                return out;
            }
    }
    pthread_mutex_unlock(&g_sbt_lock);
    return out;
}
static void *sbt_poll(void *unused)
{
    (void)unused;
    fprintf(stderr, "[DXR SBT] reporter running\n");
    for (int round = 0; round < 3000; ++round) {
        usleep(100000);
        if (round == 50) fprintf(stderr, "[DXR SBT] reporter heartbeat (used %d %d)\n", g_sbt_meta[0].used, g_sbt_meta[1].used);
        for (uint32_t k = 0; k < SBT_SLOTS; ++k) {
            if (!g_sbt_meta[k].used || g_sbt_meta[k].reported) continue;
            const uint8_t *rec = (const uint8_t *)g_sbt_rb->cpu + k * 96;
            int any = 0;
            for (int b = 0; b < 96; ++b) any |= rec[b];
            if (!any && bd12_rt_now_ns() - g_sbt_meta[k].when_ns < 3000000000ull) continue;   /* not executed yet */
            g_sbt_meta[k].reported = 1;
            char a[200], b[200], c[200];
            fprintf(stderr, "[DXR SBT] dispatch %u (%ux%ux%u, pipeline %p): raygen=%s miss=%s hit=%s\n", k + 1,
                    g_sbt_meta[k].dims[0], g_sbt_meta[k].dims[1], g_sbt_meta[k].dims[2], (void *)g_sbt_meta[k].bound,
                    sbt_name(rec, g_sbt_meta[k].bound, a, sizeof(a)), sbt_name(rec + 32, g_sbt_meta[k].bound, b, sizeof(b)),
                    sbt_name(rec + 64, g_sbt_meta[k].bound, c, sizeof(c)));
        }
    }
    return NULL;
}
static void sbt_capture(BD12CmdList *list, BD12RtPipeline *p, const uint64_t *v, const uint32_t *dims)
{
    static unsigned next;
    if (!getenv("BEER_DXR_SBT_CHECK") || next >= SBT_SLOTS) return;
    fprintf(stderr, "[DXR SBT] capture %u (readback %p cpu %p)\n", next + 1, (void *)g_sbt_rb, g_sbt_rb ? g_sbt_rb->cpu : NULL);
    BD12Device *device = list->device;
    if (!g_sbt_rb || !g_sbt_rb->cpu) { next = SBT_SLOTS; return; }   /* made at state object creation (sbt_prepare) */
    const unsigned k = next++;
    g_sbt_meta[k].bound = p;
    memcpy(g_sbt_meta[k].dims, dims, sizeof(g_sbt_meta[k].dims));
    g_sbt_meta[k].when_ns = bd12_rt_now_ns();
    g_sbt_meta[k].used = 1;
    uint64_t vas[3] = { v[0], v[2], v[5] };
    {   /* BEER_DXR_SBT_CHECK=miss: the first three miss records instead (cells named raygen, miss, hit in the report) */
        const char *mode = getenv("BEER_DXR_SBT_CHECK");
        if (mode && *mode == 'm') {
            const uint64_t stride = v[4] ? v[4] : 32;
            vas[0] = v[2];
            vas[1] = v[3] >= 2 * stride ? v[2] + stride : 0;
            vas[2] = v[3] >= 3 * stride ? v[2] + 2 * stride : 0;
        }
    }
    bd12_cmd_global_barrier(list);
    for (int t = 0; t < 3; ++t) {
        VkDeviceSize offset = 0;
        BD12Buffer *src = vas[t] ? bd12_va_resolve(device, vas[t], &offset) : NULL;
        if (src && offset + 32 <= src->size) bd12_cmd_copy_buffer(list, g_sbt_rb, k * 96 + t * 32, src, offset, 32);
        else fprintf(stderr, "[DXR SBT] dispatch %u table %d at 0x%llx: %s\n", k + 1, t, (unsigned long long)vas[t],
                     src ? "past its buffer" : "no buffer");
    }
    bd12_cmd_global_barrier(list);
}

/* Creating the readback buffer while a command list records deadlocked the game; it is made with the first state
 * object instead. */
static void sbt_prepare(BD12Device *device)
{
    static int done;
    if (done || !getenv("BEER_DXR_SBT_CHECK")) return;
    done = 1;
    fprintf(stderr, "[DXR SBT] preparing readback buffer\n");
    g_sbt_rb = bd12_buffer_create_committed(device, BD12_HEAP_UPLOAD, 65536);   /* host-coherent */
    if (!g_sbt_rb || !g_sbt_rb->cpu) { fprintf(stderr, "[DXR SBT] readback buffer unavailable\n"); return; }
    memset(g_sbt_rb->cpu, 0, SBT_SLOTS * 96);
    pthread_t thread;
    const int created = pthread_create(&thread, NULL, sbt_poll, NULL);
    if (created == 0) pthread_detach(thread);
    else fprintf(stderr, "[DXR SBT] reporter thread: %s\n", strerror(created));
}

/* Shader identifiers across pipelines. D3D12 gives a shader the same identifier in every state object that contains it,
 * and titles rely on it: PBZ (UE5) builds each ray generation shader into a small state object of its own, writes the
 * shader table with that object's identifier and dispatches with the full pipeline (GPU hang). Vulkan group handles
 * differ per pipeline, so every live pipeline's handles are mapped to their export names, and at DispatchRays a table
 * record holding another pipeline's handle is rewritten, in a scratch copy of the table, to the bound pipeline's handle
 * of the same export. Works for tables the CPU can read at record time (upload heaps); others are left as they are. */
#define HANDLE_MAP_BITS 18u
typedef struct { uint8_t handle[32]; char name[128]; int used; } HandleEntry;
static HandleEntry *g_handle_map;
static uint32_t g_handle_map_count;
static pthread_mutex_t g_handle_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t handle_hash(const uint8_t *h)
{
    uint64_t x = 1469598103934665603ull;
    for (int i = 0; i < 32; ++i) { x ^= h[i]; x *= 1099511628211ull; }
    return (uint32_t)(x ^ (x >> 32)) & ((1u << HANDLE_MAP_BITS) - 1);
}
static void handle_map_update(BD12RtPipeline *p, int add)
{
    if (!p->handles || p->handle_size != 32) return;
    pthread_mutex_lock(&g_handle_lock);
    if (!g_handle_map) g_handle_map = calloc(1u << HANDLE_MAP_BITS, sizeof(*g_handle_map));
    for (uint32_t g = 0; g_handle_map && g < p->group_count; ++g) {
        const uint8_t *h = p->handles + (size_t)g * 32;
        uint32_t i = handle_hash(h);
        for (uint32_t probe = 0; probe < 64; ++probe, i = (i + 1) & ((1u << HANDLE_MAP_BITS) - 1)) {
            HandleEntry *e = &g_handle_map[i];
            if (add) {
                if (e->used == 1 && memcmp(e->handle, h, 32)) continue;
                if (e->used != 1) ++g_handle_map_count;
                memcpy(e->handle, h, 32);
                snprintf(e->name, sizeof(e->name), "%s", p->group_names[g]);
                e->used = 1;
                break;
            }
            if (!e->used) break;
            if (e->used == 1 && !memcmp(e->handle, h, 32)) { e->used = 2; --g_handle_map_count; break; }   /* tombstone */
        }
    }
    pthread_mutex_unlock(&g_handle_lock);
}
/* The bound pipeline's handle for the export whose handle (from any live pipeline) is `h`, or NULL. */
static const uint8_t *handle_translate(const BD12RtPipeline *p, const uint8_t *h)
{
    char name[128] = "";
    pthread_mutex_lock(&g_handle_lock);
    uint32_t i = g_handle_map ? handle_hash(h) : 0;
    for (uint32_t probe = 0; g_handle_map && probe < 64; ++probe, i = (i + 1) & ((1u << HANDLE_MAP_BITS) - 1)) {
        const HandleEntry *e = &g_handle_map[i];
        if (!e->used) break;
        if (e->used == 1 && !memcmp(e->handle, h, 32)) { snprintf(name, sizeof(name), "%s", e->name); break; }
    }
    pthread_mutex_unlock(&g_handle_lock);
    if (!name[0]) return NULL;
    for (uint32_t g = 0; g < p->group_count; ++g)
        if (!strcmp(p->group_names[g], name)) return p->handles + (size_t)g * p->handle_size;
    return NULL;
}
/* A shader table region for the bound pipeline: its own address, or a scratch copy with foreign handles translated. */
static uint64_t sbt_fix_region(BD12CmdList *list, BD12RtPipeline *p, uint64_t va, uint64_t size, uint64_t stride)
{
    static int off = -1;
    if (off < 0) { const char *e = getenv("BEER_DXR_SBT_TRANSLATE"); off = e && *e == '0'; }
    if (off || !va || !size || p->handle_size != 32) return va;
    if (!stride) stride = size;
    const uint64_t count = size / stride;
    if (!count || stride < 32) return va;
    VkDeviceSize offset = 0;
    BD12Buffer *b = bd12_va_resolve(list->device, va, &offset);
    if (!b || !b->cpu || offset + size > b->size) {
        /* Not readable on the CPU: its records cannot be checked or rewritten. Reported, because a table whose
         * records were written with an earlier (smaller) state object's identifiers then runs wrong hit shaders. */
        static unsigned unreadable;
        if (count > 1 && unreadable++ < 12)
            fprintf(stderr, "[DXR] shader table at 0x%llx (%llu records, stride %llu) is not CPU-readable (%s): identifiers "
                    "not checked\n", (unsigned long long)va, (unsigned long long)count, (unsigned long long)stride,
                    !b ? "address not resolved" : !b->cpu ? "GPU-only buffer" : "range past the buffer");
        return va;
    }
    const uint8_t *src = (const uint8_t *)b->cpu + offset;
    if (count > 1) {   /* census of a multi-record table (first tables, then one in 2000) */
        static unsigned census;
        const unsigned c = census++;
        if (c < 12 || c % 2000 == 0) {
            uint64_t own_n = 0, zero_n = 0, other_n = 0, unknown_n = 0;
            for (uint64_t r = 0; r < count; ++r) {
                const uint8_t *id = src + r * stride;
                int own = 0, zero = 1;
                for (int k = 0; k < 32; ++k) zero &= !id[k];
                for (uint32_t g = 0; g < p->group_count && !own; ++g) own = !memcmp(p->handles + (size_t)g * 32, id, 32);
                if (own) ++own_n; else if (zero) ++zero_n; else if (handle_translate(p, id)) ++other_n; else ++unknown_n;
            }
            fprintf(stderr, "[DXR] shader table at 0x%llx: %llu records (stride %llu): %llu the bound pipeline's, %llu zero, "
                    "%llu another pipeline's (translatable), %llu unknown; pipeline has %u groups\n", (unsigned long long)va,
                    (unsigned long long)count, (unsigned long long)stride, (unsigned long long)own_n,
                    (unsigned long long)zero_n, (unsigned long long)other_n, (unsigned long long)unknown_n, p->group_count);
        }
    }
    int foreign = 0;
    for (uint64_t r = 0; r < count && !foreign; ++r) {
        const uint8_t *id = src + r * stride;
        int own = 0, zero = 1;
        for (int k = 0; k < 32; ++k) zero &= !id[k];
        for (uint32_t g = 0; g < p->group_count && !own; ++g) own = !memcmp(p->handles + (size_t)g * 32, id, 32);
        foreign = !own && !zero && handle_translate(p, id);
    }
    if (!foreign) return va;
    BD12Buffer *scratch;
    VkDeviceSize scratch_offset;
    void *ptr;
    if (!bd12_scratch_alloc(list->allocator, size + 64, &scratch, &scratch_offset, &ptr) || !scratch->va) return va;
    const uint64_t base = scratch->va + scratch_offset, aligned = (base + 63) & ~63ull;
    uint8_t *dst = (uint8_t *)ptr + (aligned - base);
    memcpy(dst, src, size);
    uint32_t translated = 0;
    for (uint64_t r = 0; r < count; ++r) {
        uint8_t *id = dst + r * stride;
        int own = 0;
        for (uint32_t g = 0; g < p->group_count && !own; ++g) own = !memcmp(p->handles + (size_t)g * 32, id, 32);
        if (own) continue;
        const uint8_t *mine = handle_translate(p, id);
        if (mine) { memcpy(id, mine, 32); ++translated; }
    }
    static unsigned logged;
    if (logged++ < 10)
        fprintf(stderr, "[DXR] shader table at 0x%llx: %u of %llu records held another pipeline's identifier; translated\n",
                (unsigned long long)va, translated, (unsigned long long)count);
    return aligned;
}

static int ensure_built(BD12RtPipeline *p)
{
    pthread_mutex_lock(&p->lock);
    if (!p->built) {
        p->built = 1;
        const uint64_t t0 = bd12_rt_now_ns(), tr0 = g_rt_translate_ns, cr0 = g_rt_create_ns;
        p->ok = build(p);
        {   /* first builds and every slow one: games time ray tracing PSO creation (PBZ's boot probe: 500 ms) */
            const uint64_t total = bd12_rt_now_ns() - t0;
            static unsigned logged;
            if (logged < 30 || total > 400000000ull) {
                ++logged;
                fprintf(stderr, "[BD12 RT] pipeline %p built in %.1f ms (translate %.1f ms, vkCreate %.1f ms)%s\n", (void *)p,
                        total / 1e6, (g_rt_translate_ns - tr0) / 1e6, (g_rt_create_ns - cr0) / 1e6, p->ok ? "" : " FAILED");
            }
        }
        if (p->ok) {
            handle_map_update(p, 1);
            const uint32_t at = __atomic_fetch_add(&g_rt_built_count, 1, __ATOMIC_RELAXED);
            if (at < 512) __atomic_store_n(&g_rt_built[at], p, __ATOMIC_RELEASE);
            if (getenv("BEER_DXR_SBT_CHECK") || getenv("BEER_DXR_RAYGEN_CHECK")) {   /* every pipeline, for the table checks */
                pthread_mutex_lock(&g_sbt_lock);
                if (g_all_count == g_all_capacity) {
                    const uint32_t capacity = g_all_capacity ? g_all_capacity * 2 : 1024;
                    BD12RtPipeline **grown = realloc(g_all, capacity * sizeof(*grown));
                    if (grown) { g_all = grown; g_all_capacity = capacity; }
                }
                if (g_all_count < g_all_capacity) g_all[g_all_count++] = p;
                pthread_mutex_unlock(&g_sbt_lock);
            }
        }
    }
    const int ok = p->ok;
    pthread_mutex_unlock(&p->lock);
    return ok;
}

const uint8_t *bd12_rt_pipeline_identifier(BD12RtPipeline *p, const char *name)
{
    if (!p || !name || !ensure_built(p)) return NULL;
    for (uint32_t i = 0; i < p->group_count; ++i)
        if (!strcmp(p->group_names[i], name)) return p->handles + (size_t)i * p->handle_size;
    return NULL;
}

/* A wait right after each DispatchRays. Without it Phantom Blade Zero's fog read stale ray-traced shadows (white blocks,
 * flicker) although the application's own image barrier covers those writes; why is not known. BEER_BD12_RT_SYNC=<mode>
 * or the control command gfx_rt_sync selects it: 0 off, 1 (default) ray tracing shader writes -> shader reads, 2: the same with every
 * stage and access, 3: execution only (no cache flush). */
int g_bd12_rt_sync_live = 1;
static void __attribute__((constructor)) rays_sync_init(void)
{
    const char *v = getenv("BEER_BD12_RT_SYNC");
    if (v && *v) g_bd12_rt_sync_live = atoi(v);
}
static void rays_sync(BD12CmdList *list)
{
    const int mode = g_bd12_rt_sync_live;
    list->rt_writes = 1;
    if (mode == 1)
        bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                    VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
                                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    else if (mode == 2) bd12_cmd_global_barrier(list);
    else if (mode == 3)
        bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
}

/* Ray tracing load (the [BD12 FPS] line): DispatchRays calls and launched rays since the last take. */
static uint64_t g_rt_dispatches, g_rt_rays;
uint64_t g_bd12_rt_totals[2];   /* resource monitor: DispatchRays calls and rays since start (never reset) */
void bd12_rt_stats_take(uint64_t *dispatches, uint64_t *rays)
{
    *dispatches = __atomic_exchange_n(&g_rt_dispatches, 0, __ATOMIC_RELAXED);
    *rays = __atomic_exchange_n(&g_rt_rays, 0, __ATOMIC_RELAXED);
}

/* D3D12_DISPATCH_RAYS_DESC: raygen record {va, size}, then miss, hit group and callable tables {va, size, stride}, then
 * width, height, depth. */
/* BEER_DXR_LIVE capture: a line "cap <n>" in the live file (n changed) copies, for the next dispatch of every ray
 * generation shader, the start of its miss and hit tables to the readback buffer of BEER_DXR_SBT_CHECK (which must be
 * set too); the records are printed about a second later with the group each identifier belongs to. */
#define LIVE_CAP_SLOTS 14u
#define LIVE_CAP_BASE 4096u
#define LIVE_CAP_SIZE 4096u          /* miss: 384 bytes, hit: 3712 bytes */
static struct { char name[128]; BD12RtPipeline *bound; uint64_t miss_stride, miss_size, hit_stride, hit_size, when_ns;
                int used, printed; } g_live_cap[LIVE_CAP_SLOTS];
static __thread int tl_live_cap = -1;
static void live_capture(BD12CmdList *list, const uint64_t *v)
{
    const int k = tl_live_cap;
    tl_live_cap = -1;
    if (k < 0 || !g_sbt_rb || !g_sbt_rb->cpu) return;
    BD12Device *device = list->device;
    memset((uint8_t *)g_sbt_rb->cpu + LIVE_CAP_BASE + (size_t)k * LIVE_CAP_SIZE, 0, LIVE_CAP_SIZE);
    bd12_cmd_global_barrier(list);
    const uint64_t vas[2] = { v[2], v[5] }, sizes[2] = { v[3] < 384 ? v[3] : 384, v[6] < 3712 ? v[6] : 3712 };
    for (int t = 0; t < 2; ++t) {
        VkDeviceSize offset = 0;
        BD12Buffer *src = vas[t] && sizes[t] ? bd12_va_resolve(device, vas[t], &offset) : NULL;
        if (src && offset + sizes[t] <= src->size)
            bd12_cmd_copy_buffer(list, g_sbt_rb, LIVE_CAP_BASE + (size_t)k * LIVE_CAP_SIZE + (t ? 384 : 0), src, offset, sizes[t]);
    }
    bd12_cmd_global_barrier(list);
    g_live_cap[k].when_ns = bd12_rt_now_ns();
    g_live_cap[k].used = 1;
}
static void live_capture_print(void)
{
    if (!g_sbt_rb || !g_sbt_rb->cpu) return;
    const uint64_t now = bd12_rt_now_ns();
    for (unsigned k = 0; k < LIVE_CAP_SLOTS; ++k) {
        if (!g_live_cap[k].used || g_live_cap[k].printed || now - g_live_cap[k].when_ns < 1500000000ull) continue;
        g_live_cap[k].printed = 1;
        const uint8_t *base = (const uint8_t *)g_sbt_rb->cpu + LIVE_CAP_BASE + (size_t)k * LIVE_CAP_SIZE;
        for (int t = 0; t < 2; ++t) {
            const uint64_t stride = t ? g_live_cap[k].hit_stride : g_live_cap[k].miss_stride;
            const uint64_t size = t ? g_live_cap[k].hit_size : g_live_cap[k].miss_size, limit = t ? 3712 : 384;
            fprintf(stderr, "[DXR CAP] %s %s table: %llu bytes, stride %llu\n", g_live_cap[k].name, t ? "hit" : "miss",
                    (unsigned long long)size, (unsigned long long)stride);
            unsigned shown = 0;
            for (uint64_t r = 0; stride >= 32 && (r + 1) * stride <= limit && (r + 1) * stride <= size && shown < 14; ++r) {
                const uint8_t *rec = base + (t ? 384 : 0) + r * stride;
                int any = 0;
                for (uint64_t i = 0; i < stride; ++i) any |= rec[i];
                if (!any) continue;
                ++shown;
                char who[200], hex[600];
                size_t n = 0;
                for (uint64_t i = 32; i < stride && n + 10 < sizeof(hex); i += 4) {
                    uint32_t w; memcpy(&w, rec + i, 4);
                    n += (size_t)snprintf(hex + n, sizeof(hex) - n, " %08x", w);
                }
                hex[n] = 0;
                fprintf(stderr, "[DXR CAP]   %s[%llu] id %02x%02x%02x%02x = %s | data:%s\n", t ? "hit" : "miss",
                        (unsigned long long)r, rec[0], rec[1], rec[2], rec[3],
                        sbt_name(rec, g_live_cap[k].bound, who, sizeof(who)), hex);
            }
        }
    }
}

int bd12_cmd_dispatch_rays(BD12CmdList *list, BD12RtPipeline *p, const uint8_t *desc)
{
    bd12_canary_check("DispatchRays entry");
    if (!p || !desc || !ensure_built(p) || p->is_library) return 0;
    { static unsigned shown; if (shown < 40 && getenv("BEER_DXR_PROBE")) { ++shown; fprintf(stderr, "[DXR] dispatch %ux%ux%u with pipeline %p\n", *(const uint32_t *)(desc + 88), *(const uint32_t *)(desc + 92), *(const uint32_t *)(desc + 96), (void *)p); } }
    { static void *last; if (last != (void *)p && getenv("BEER_DXR_PROBE")) { last = p; fprintf(stderr, "[DXR] dispatching pipeline %p (%u bindings, %u bindless words)\n", (void *)p, p->base.binding_count, p->base.bindless_words); } }
    {   /* BEER_DXR_NAMES=1: the shader groups of the pipeline behind each of the first dispatches */
        static int names = -1;
        static unsigned shown;
        if (names < 0) names = getenv("BEER_DXR_NAMES") != NULL;
        if (names && shown < 12) {
            ++shown;
            fprintf(stderr, "[DXR] dispatch %u: %ux%ux%u pipeline %p groups:", shown, *(const uint32_t *)(desc + 88),
                    *(const uint32_t *)(desc + 92), *(const uint32_t *)(desc + 96), (void *)p);
            for (uint32_t g = 0; g < p->group_count && g < 8; ++g) fprintf(stderr, " %s", p->group_names[g]);
            fprintf(stderr, " (miss stride %llu, hit stride %llu)\n", (unsigned long long)((const uint64_t *)desc)[3],
                    (unsigned long long)((const uint64_t *)desc)[6]);
        }
    }
    {   /* BEER_DXR_LIVE=<file> (diagnostic): names each ray generation shader the first time it is dispatched, and
         * drops the dispatches whose ray generation shader's name contains one of the file's lines. The file is read
         * again about once a second, so passes can be switched off and on while the game runs. */
        static int live = -1;
        static const char *path;
        static char seen[64][128], skips[16][128];
        static unsigned seen_count, skip_count, cap_count;
        static int cap_generation, cap_armed;
        static uint64_t read_ns;
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        if (live < 0) { path = getenv("BEER_DXR_LIVE"); live = path && *path; }
        if (live) {
            char name[128] = "?";
            VkDeviceSize offset = 0;
            const uint64_t va = ((const uint64_t *)desc)[0];
            BD12Buffer *b = va ? bd12_va_resolve(list->device, va, &offset) : NULL;
            if (b && b->cpu && offset + 32 <= b->size && p->handle_size == 32) {
                const uint8_t *id = (const uint8_t *)b->cpu + offset;
                uint32_t g = 0;
                for (; g < p->group_count; ++g) if (!memcmp(p->handles + (size_t)g * 32, id, 32)) break;
                if (g < p->group_count) snprintf(name, sizeof(name), "%s", p->group_names[g]);
                else {
                    const uint8_t *mine = handle_translate(p, id);
                    if (mine) snprintf(name, sizeof(name), "%s", p->group_names[(size_t)(mine - p->handles) / 32]);
                }
            }
            int drop = 0;
            pthread_mutex_lock(&lock);
            const uint64_t now = bd12_rt_now_ns();
            if (now - read_ns > 1000000000ull) {
                read_ns = now;
                skip_count = 0;
                FILE *f = fopen(path, "r");
                if (f) {
                    while (skip_count < 16 && fgets(skips[skip_count], 128, f)) {
                        skips[skip_count][strcspn(skips[skip_count], "\r\n")] = 0;
                        if (!strncmp(skips[skip_count], "cap ", 4)) {
                            const int n = atoi(skips[skip_count] + 4);
                            if (n != cap_generation) {
                                cap_generation = n;
                                memset(g_live_cap, 0, sizeof(g_live_cap));
                                cap_count = 0;
                                cap_armed = 1;
                            }
                            continue;
                        }
                        if (skips[skip_count][0]) ++skip_count;
                    }
                    fclose(f);
                }
            }
            unsigned k = 0;
            for (; k < seen_count; ++k) if (!strcmp(seen[k], name)) break;
            if (k == seen_count && seen_count < 64) {
                snprintf(seen[seen_count++], 128, "%s", name);
                const uint64_t *q = (const uint64_t *)desc;
                fprintf(stderr, "[DXR LIVE] raygen %s: %ux%ux%u, pipeline %p (%u groups), miss %llu records stride %llu, hit %llu "
                        "records stride %llu, callable %llu records\n", name, *(const uint32_t *)(desc + 88),
                        *(const uint32_t *)(desc + 92), *(const uint32_t *)(desc + 96), (void *)p, p->group_count,
                        (unsigned long long)(q[4] ? q[3] / q[4] : 0), (unsigned long long)q[4],
                        (unsigned long long)(q[7] ? q[6] / q[7] : 0), (unsigned long long)q[7],
                        (unsigned long long)(q[10] ? q[9] / q[10] : 0));
            }
            for (unsigned i = 0; i < skip_count && !drop; ++i) drop = strstr(name, skips[i]) != NULL;
            if (cap_armed && !drop) {
                unsigned c = 0;
                for (; c < cap_count; ++c) if (!strcmp(g_live_cap[c].name, name)) break;
                if (c == cap_count && cap_count < LIVE_CAP_SLOTS) {
                    const uint64_t *q = (const uint64_t *)desc;
                    snprintf(g_live_cap[c].name, sizeof(g_live_cap[c].name), "%s", name);
                    g_live_cap[c].bound = p;
                    g_live_cap[c].miss_size = q[3]; g_live_cap[c].miss_stride = q[4];
                    g_live_cap[c].hit_size = q[6]; g_live_cap[c].hit_stride = q[7];
                    ++cap_count;
                    tl_live_cap = (int)c;
                }
                live_capture_print();
            }
            pthread_mutex_unlock(&lock);
            if (drop) return 1;
        }
    }
    {   /* BEER_DXR_SKIP=<substring> (diagnostic): dispatches whose pipeline has a matching shader group are dropped */
        const char *skip = getenv("BEER_DXR_SKIP");
        for (uint32_t g = 0; skip && *skip && g < p->group_count; ++g)
            if (strstr(p->group_names[g], skip)) return 1;
    }
    bd12_canary_check("RT pipeline build");
    BD12Device *device = list->device;
    BD12ComputePipeline *pso = &p->base;
    if (!list->compute.root_signature && !list->resolve_hook) return 0;
    uint64_t v[11];
    memcpy(v, desc, sizeof(v));          /* 88 bytes */
    uint32_t dims[3];
    memcpy(dims, desc + 88, sizeof(dims));
    if (!dims[0] || !dims[1] || !dims[2]) return 1;
    bd12_cmd_end_rendering(list);
    /* Capture (BEER_BD12_CAPTURE_DIR + BEER_BD12_CAPTURE_CS=d7a0 + a traced frame): buffers and storage images bound to
     * the dispatch, before and after, like compute shaders. */
    static const uint64_t capture_hash = 0xd7a0000000000000ull;
    const int capture = bd12_capture_wants(capture_hash);
    if (capture) bd12_capture_begin();
    VkDescriptorSet set = bd12_resolve_descriptor_set(list, &list->compute, pso->bindings, pso->binding_types, pso->binding_count, pso->set_layout);
    if (capture) bd12_capture_record(list, 0, capture_hash, (uint32_t)(v[0] ? dims[0] : 0), dims[1], dims[2]);
    bd12_canary_check("DispatchRays descriptor resolve");
    if (!set || ((pso->bindless_words || p->uses_mirror) && !bd12_mirror_prepare(list))) {
        if (capture) bd12_capture_end();
        return 0;
    }
    device->vk.CmdBindPipeline(list->command_buffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pso->pipeline);
    device->vk.CmdBindDescriptorSets(list->command_buffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pso->layout, 0, 1, &set, 0, NULL);
    if (pso->bindless_words || p->uses_mirror)       /* words 0: binds the heap mirror only (local tables) */
        bd12_cmd_bind_bindless(list, &list->compute, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pso->layout, RT_ALL_STAGES,
                               pso->bindless, pso->bindless_count, pso->bindless_words);
    {   /* Diagnostic: whose identifier is in the ray-generation record? */
        static unsigned checked;
        if (getenv("BEER_DXR_PROBE") && checked < 6) {
            ++checked;
            VkDeviceSize offset = 0;
            BD12Buffer *b = bd12_va_resolve(device, v[0], &offset);
            const uint8_t *rec = b && b->cpu ? (const uint8_t *)b->cpu + offset : NULL;
            if (!rec) {
                fprintf(stderr, "[DXR] raygen record at %llx: %s\n", (unsigned long long)v[0],
                        b ? "not host-visible (default heap)" : "no buffer");
            } else {
                int found = 0;
                const uint32_t n = __atomic_load_n(&g_rt_built_count, __ATOMIC_ACQUIRE);
                for (uint32_t k = 0; k < n && k < 512 && !found; ++k) {
                    BD12RtPipeline *q = __atomic_load_n(&g_rt_built[k], __ATOMIC_ACQUIRE);
                    for (uint32_t g = 0; q && g < q->group_count; ++g)
                        if (!memcmp(q->handles + (size_t)g * q->handle_size, rec, q->handle_size)) {
                            fprintf(stderr, "[DXR] raygen record = \"%s\" of pipeline %p (bound %p)%s\n", q->group_names[g],
                                    (void *)q, (void *)p, q == p ? "" : "  <-- DIFFERENT PIPELINE");
                            found = 1;
                            break;
                        }
                }
                if (!found)
                    fprintf(stderr, "[DXR] raygen record %02x%02x%02x%02x... matches no built pipeline (%u built)\n",
                            rec[0], rec[1], rec[2], rec[3], n);
            }
        }
    }
    sbt_capture(list, p, v, dims);
    live_capture(list, v);
    {   /* BEER_DXR_RAYGEN_CHECK=1: compare the raygen record (when its buffer is host-visible) with the bound pipeline */
        static int check = -1;
        static unsigned shown;
        if (check < 0) check = getenv("BEER_DXR_RAYGEN_CHECK") != NULL;
        if (check && shown < 12) {
            ++shown;
            VkDeviceSize off = 0;
            BD12Buffer *b = v[0] ? bd12_va_resolve(device, v[0], &off) : NULL;
            const uint8_t *rec = b && b->cpu && off + 32 <= b->size ? (const uint8_t *)b->cpu + off : NULL;
            int match = -1;
            for (uint32_t g = 0; rec && g < p->group_count && match < 0; ++g)
                if (!memcmp(p->handles + (size_t)g * p->handle_size, rec, 32)) match = (int)g;
            fprintf(stderr, "[DXR RAYGEN] dispatch %ux%ux%u: record at 0x%llx %s%s%s\n", dims[0], dims[1], dims[2],
                    (unsigned long long)v[0], !b ? "no buffer" : !b->cpu ? "not host-visible" : !rec ? "out of range" :
                    match >= 0 ? "matches group " : "MATCHES NO GROUP of the bound pipeline",
                    match >= 0 ? p->group_names[match] : "", "");
            if (rec && match < 0) {
                char owner[200];
                fprintf(stderr, "[DXR RAYGEN]   the record's identifier is %s\n", sbt_name(rec, p, owner, sizeof(owner)));
            }
            if (rec && match < 0)
                fprintf(stderr, "[DXR RAYGEN]   record %02x%02x%02x%02x%02x%02x%02x%02x, bound group 0 %02x%02x%02x%02x%02x%02x%02x%02x\n",
                        rec[0], rec[1], rec[2], rec[3], rec[4], rec[5], rec[6], rec[7], p->handles[0], p->handles[1],
                        p->handles[2], p->handles[3], p->handles[4], p->handles[5], p->handles[6], p->handles[7]);
        }
    }
    {   /* BEER_DXR_CB_LOG=1: elements 28-31 of the first CBV of the first dispatches, and what the heap holds at each
         * word read as a slot index (UE5 bindless shaders take heap indices from their constant buffers) */
        static int cb_log = -1;
        static unsigned shown;
        if (cb_log < 0) cb_log = getenv("BEER_DXR_CB_LOG") != NULL;
        extern int bd12_debug_cbv_cpu(BD12CmdList *, BD12BindState *, const BD12ShaderBinding *, const uint8_t **, VkDeviceSize *);
        for (uint32_t i = 0; cb_log && shown < 8 && i < pso->binding_count; ++i) {
            const BD12ShaderBinding *b = &pso->bindings[i];
            const uint8_t *cpu = NULL;
            VkDeviceSize size = 0;
            if (b->type != BD12_RANGE_CBV || b->bindless) continue;
            ++shown;
            if (!bd12_debug_cbv_cpu(list, &list->compute, b, &cpu, &size) || size < 32 * 16) {
                fprintf(stderr, "[DXR CB] dispatch %ux%u binding %u (b%u space %u): not host-visible or short (%llu)\n",
                        dims[0], dims[1], b->binding, b->reg, b->space, (unsigned long long)size);
                break;
            }
            const BD12DescriptorHeap *heap = list->heaps[0];
            fprintf(stderr, "[DXR CB] dispatch %ux%u %s binding %u (b%u space %u):", dims[0], dims[1],
                    p->group_count ? p->group_names[0] : "?", b->binding, b->reg, b->space);
            for (int e = 28; e < 32; ++e) {
                const uint32_t *w = (const uint32_t *)(cpu + e * 16);
                fprintf(stderr, " [%d]", e);
                for (int c = 0; c < 4; ++c) {
                    const uint32_t idx = w[c];
                    const BD12Descriptor *d = heap && idx < heap->count ? &heap->descriptors[idx] : NULL;
                    fprintf(stderr, " %u", idx);
                    if (d) fprintf(stderr, "(k%u%s%s)", d->kind, d->image ? (d->image->desc.type == VK_IMAGE_TYPE_3D ? ",3d" : ",img") : "",
                                   d->kind && !bd12_descriptor_alive(d) ? ",DEAD" : "");
                }
            }
            fprintf(stderr, "\n");
            break;
        }
    }
    v[0] = sbt_fix_region(list, p, v[0], v[1], v[1]);
    v[2] = sbt_fix_region(list, p, v[2], v[3], v[4]);
    v[5] = sbt_fix_region(list, p, v[5], v[6], v[7]);
    v[8] = sbt_fix_region(list, p, v[8], v[9], v[10]);
    VkStridedDeviceAddressRegionKHR raygen = { v[0], v[1], v[1] };
    VkStridedDeviceAddressRegionKHR miss = { v[2], v[4], v[3] };
    VkStridedDeviceAddressRegionKHR hit = { v[5], v[7], v[6] };
    VkStridedDeviceAddressRegionKHR callable = { v[8], v[10], v[9] };
    bd12_canary_check("DispatchRays bind");
    bd12_ckpt_mark(list, 202u, v[0], 0, dims[0], dims[1], dims[2]);   /* GPU checkpoint kind 202: DispatchRays */
    bd12_gpuprof_mark(list, 202u, (uint64_t)(dims[0] & 0xffffffu) << 24 | (dims[1] & 0xffffu));   /* tag: width, height */
    device->vk_rt.CmdTraceRaysKHR(list->command_buffer, &raygen, &miss, &hit, &callable, dims[0], dims[1], dims[2]);
    __atomic_add_fetch(&g_rt_dispatches, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_rt_rays, (uint64_t)dims[0] * dims[1] * dims[2], __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_rt_totals[0], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_rt_totals[1], (uint64_t)dims[0] * dims[1] * dims[2], __ATOMIC_RELAXED);
    bd12_canary_check("vkCmdTraceRays");
    rays_sync(list);
    bd12_capture_rays_step(list, dims);
    if (capture) {
        bd12_capture_record(list, 1, capture_hash, dims[0], dims[1], dims[2]);
        bd12_capture_end();
    }
    return 1;
}

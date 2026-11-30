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
        /* quiet for 3 s, or every 30 s during a long burst (a boot replay can compile for minutes) */
        if (now - __atomic_load_n(&g_rt_cache_last_ns, __ATOMIC_ACQUIRE) < 3000000000ull &&
            now - last_save_ns < 30000000000ull)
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
        if (r1 == VK_SUCCESS && size && (blob = malloc(size)) &&
            (r2 = device->vk.GetPipelineCacheData(device->device, g_rt_cache, &size, blob)) != VK_SUCCESS) {
            free(blob);
            blob = NULL;
        }
        pthread_rwlock_unlock(&g_rt_cache_lock);
        fprintf(stderr, "[BD12 RT] pipeline cache save: lock waited %.1f ms, data %zu bytes (%d/%d), copy took %.1f ms\n",
                (t_locked - t_lock) / 1e6, size, (int)r1, (int)r2, (bd12_rt_now_ns() - t_locked) / 1e6);
        if (!blob) continue;
        char tmp[620];
        snprintf(tmp, sizeof(tmp), "%s.tmp", g_rt_cache_path);
        FILE *f = fopen(tmp, "wb");
        int ok = 0;
        if (f) { ok = fwrite(blob, 1, size, f) == size; ok = fclose(f) == 0 && ok; }
        if (!ok) fprintf(stderr, "[BD12 RT] pipeline cache: cannot write %s: %s\n", tmp, strerror(errno));
        if (ok && rename(tmp, g_rt_cache_path) == 0)
            fprintf(stderr, "[BD12 RT] pipeline cache saved: %zu MB (%llu new pipelines)\n", size >> 20,
                    (unsigned long long)saving);
        else unlink(tmp);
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

void bd12_rt_pipeline_destroy(BD12RtPipeline *p)
{
    if (!p) return;
    BD12Device *device = p->device;
    if (p->built && p->ok) {
        /* Not while the saver reads the pipeline cache out: on NVIDIA, destroying a pipeline that came from the cache
         * during vkGetPipelineCacheData crashed inside the driver (PBZ released precache state objects meanwhile). */
        pthread_rwlock_wrlock(&g_rt_cache_lock);
        device->vk.DestroyPipeline(device->device, p->base.pipeline, NULL);
        pthread_rwlock_unlock(&g_rt_cache_lock);
        device->vk.DestroyPipelineLayout(device->device, p->base.layout, NULL);
        if (p->base.set_layout) device->vk.DestroyDescriptorSetLayout(device->device, p->base.set_layout, NULL);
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

static int build(BD12RtPipeline *p)
{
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
    int ok = 0, uses_mirror = 0;
    if (!shared || !translated) { free(shared); free(translated); return 0; }

    /* 1. translate every library, keeping the exported entry points */
    for (uint32_t l = 0; l < d->library_count; ++l) {
        uint32_t count = 0;
        const BD12RtLibrary *lib = &d->libraries[l];
        LocalLookup lookup = { d, lib };
        const uint64_t t_translate = bd12_rt_now_ns();
        const int translated_ok = beer_d3d12_dxil_translate_library(lib->code, lib->size, shared, translated,
                                                                    LIBRARY_ENTRIES, &count, local_lookup, &lookup);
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
        for (uint32_t s = 0; s < shader_count; ++s) {
            uint32_t next = 0;
            memcpy(scratch, copy, copy_count * sizeof(*copy));
            uint32_t *dense = bd12_densify_bindings((const uint32_t *)shaders[s].spirv, shaders[s].spirv_size, scratch, copy_count, &next);
            if (!dense) goto done;
            free(shaders[s].spirv);
            shaders[s].spirv = (uint8_t *)dense;
            if (s == 0) memcpy(copy, scratch, copy_count * sizeof(*copy));
        }
        if (!shader_count) goto done;
    }
    for (uint32_t i = 0; i < copy_count; ++i) {
        if (!bd12_binding_descriptor_type(&copy[i], &types[i])) goto done;
        layout_bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = copy[i].binding, .descriptorType = types[i], .descriptorCount = copy[i].count ? copy[i].count : 1,
            .stageFlags = RT_ALL_STAGES
        };
    }
    {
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
    {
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

    /* 3. modules, stages and groups */
    group_capacity = shader_count + d->hit_group_count;
    stages = calloc(shader_count, sizeof(*stages));
    groups = calloc(group_capacity ? group_capacity : 1, sizeof(*groups));
    if (!stages || !groups) goto done;
    for (uint32_t i = 0; i < shader_count; ++i) {
        VkShaderModuleCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                          .codeSize = shaders[i].spirv_size, .pCode = (const uint32_t *)shaders[i].spirv };
        if (device->vk.CreateShaderModule(device->device, &info, NULL, &shaders[i].module) != VK_SUCCESS) {
            fprintf(stderr, "[BD12 RT] shader module for %s rejected\n", shaders[i].name);
            goto done;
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
        const uint64_t t_create = bd12_rt_now_ns();
        rt_cache_init(device);
        pthread_rwlock_rdlock(&g_rt_cache_lock);
        const VkResult r = device->vk_rt.CreateRayTracingPipelinesKHR(device->device, VK_NULL_HANDLE, g_rt_cache, 1, &info,
                                                                      NULL, &pipeline);
        pthread_rwlock_unlock(&g_rt_cache_lock);
        if (r == VK_SUCCESS && g_rt_cache) {
            __atomic_add_fetch(&g_rt_cache_new, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&g_rt_cache_last_ns, bd12_rt_now_ns(), __ATOMIC_RELEASE);
        }
        __atomic_add_fetch(&g_rt_create_ns, bd12_rt_now_ns() - t_create, __ATOMIC_RELAXED);
        if (r != VK_SUCCESS) { fprintf(stderr, "[BD12 RT] vkCreateRayTracingPipelinesKHR failed: %d\n", (int)r); goto done; }
    }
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
    if (pipeline) device->vk.DestroyPipeline(device->device, pipeline, NULL);
    if (layout) device->vk.DestroyPipelineLayout(device->device, layout, NULL);
    if (set_layout) device->vk.DestroyDescriptorSetLayout(device->device, set_layout, NULL);
    free(copy); free(bindless); free(types); free(layout_bindings);
    free(shaders); free(stages); free(groups); free(translated);
    free(shared);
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
static const char *sbt_name(const uint8_t *id, BD12RtPipeline *bound, char *out, size_t size)
{
    int zero = 1;
    for (int k = 0; k < 32; ++k) zero &= !id[k];
    if (zero) { snprintf(out, size, "zero"); return out; }
    snprintf(out, size, "UNKNOWN %02x%02x%02x%02x", id[0], id[1], id[2], id[3]);
    pthread_mutex_lock(&g_sbt_lock);
    for (uint32_t i = 0; i < g_all_count; ++i) {
        BD12RtPipeline *q = g_all[i];
        if (!q || !q->handles) continue;
        for (uint32_t g = 0; g < q->group_count; ++g)
            if (!memcmp(q->handles + (size_t)g * q->handle_size, id, 32)) {
                snprintf(out, size, "%s of %s%p", q->group_names[g], q == bound ? "the bound pipeline " : "OTHER pipeline ",
                         (void *)q);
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
    const uint64_t vas[3] = { v[0], v[2], v[5] };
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
            const uint32_t at = __atomic_fetch_add(&g_rt_built_count, 1, __ATOMIC_RELAXED);
            if (at < 512) __atomic_store_n(&g_rt_built[at], p, __ATOMIC_RELEASE);
            if (getenv("BEER_DXR_SBT_CHECK")) {   /* every pipeline, for the shader-table check */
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

/* Ray tracing load (the [BD12 FPS] line): DispatchRays calls and launched rays since the last take. */
static uint64_t g_rt_dispatches, g_rt_rays;
void bd12_rt_stats_take(uint64_t *dispatches, uint64_t *rays)
{
    *dispatches = __atomic_exchange_n(&g_rt_dispatches, 0, __ATOMIC_RELAXED);
    *rays = __atomic_exchange_n(&g_rt_rays, 0, __ATOMIC_RELAXED);
}

/* D3D12_DISPATCH_RAYS_DESC: raygen record {va, size}, then miss, hit group and callable tables {va, size, stride}, then
 * width, height, depth. */
int bd12_cmd_dispatch_rays(BD12CmdList *list, BD12RtPipeline *p, const uint8_t *desc)
{
    bd12_canary_check("DispatchRays entry");
    if (!p || !desc || !ensure_built(p)) return 0;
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
    VkStridedDeviceAddressRegionKHR raygen = { v[0], v[1], v[1] };
    VkStridedDeviceAddressRegionKHR miss = { v[2], v[4], v[3] };
    VkStridedDeviceAddressRegionKHR hit = { v[5], v[7], v[6] };
    VkStridedDeviceAddressRegionKHR callable = { v[8], v[10], v[9] };
    bd12_canary_check("DispatchRays bind");
    bd12_ckpt_mark(list, 202u, v[0], 0, dims[0], dims[1], dims[2]);   /* GPU checkpoint kind 202: DispatchRays */
    device->vk_rt.CmdTraceRaysKHR(list->command_buffer, &raygen, &miss, &hit, &callable, dims[0], dims[1], dims[2]);
    __atomic_add_fetch(&g_rt_dispatches, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_rt_rays, (uint64_t)dims[0] * dims[1] * dims[2], __ATOMIC_RELAXED);
    bd12_canary_check("vkCmdTraceRays");
    if (capture) {
        bd12_capture_record(list, 1, capture_hash, dims[0], dims[1], dims[2]);
        bd12_capture_end();
    }
    return 1;
}

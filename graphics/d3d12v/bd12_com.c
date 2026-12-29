#define _GNU_SOURCE
/* BD12 COM shim, part 1: device, queue, fence, heaps, resources, descriptors,
 * root signatures and the other creation-time objects. Command lists, command
 * allocators and pipeline states are in bd12_com_list.c. */

#include "bd12_com.h"
#include "../beer_fake_caps.h"
int beer_fake_caps_state;
#include <sys/syscall.h>
#include <unistd.h>
#include <signal.h>
#include "bd12_formats.h"
#include "d3d12_dxil_translator.h"
#include "bd12_cuda.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef void (*SignalEventFn)(uint64_t);
SignalEventFn beer_d3d12_get_event_signaler(void);  /* d3d12_api.c */

#define IID(...) { __VA_ARGS__ }
const uint8_t com_iid_iunknown[16] = IID(0, 0, 0, 0, 0, 0, 0, 0xc0,
                                         0, 0, 0, 0, 0, 0, 0, 0x46);
static const uint8_t iid_device[16] = IID(0xf1, 0x19, 0x98, 0x18, 0xb6, 0x1d,
    0x57, 0x4b, 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7);
static const uint8_t iid_device1[16] = IID(0x80, 0xce, 0xac, 0x77, 0x8e, 0x63,
    0x65, 0x4e, 0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e);
static const uint8_t iid_device2[16] = IID(0x1e, 0xa4, 0xba, 0x30, 0x5b, 0xb1,
    0x5c, 0x47, 0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28);
/* ID3D12Device3..5: exposed only when acceleration structures work. */
static const uint8_t iid_device3[16] = IID(0x15, 0xdc, 0xda, 0x81, 0xad, 0x2b,
    0x92, 0x43, 0x93, 0xc5, 0x10, 0x13, 0x45, 0xc4, 0xaa, 0x98);
static const uint8_t iid_device4[16] = IID(0x17, 0xdf, 0x65, 0xe8, 0xee, 0xa9,
    0xf9, 0x46, 0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5);
static const uint8_t iid_device5[16] = IID(0x3b, 0x17, 0x4f, 0x8b, 0xea, 0x2f,
    0x80, 0x4b, 0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d);
static const uint8_t iid_device6[16] = IID(0x1b, 0x22, 0x0b, 0xc7, 0xe4, 0x40, 0x17, 0x4a, 0x89, 0xaf, 0x02, 0x5a, 0x07, 0x27, 0xa6, 0xdc);
static const uint8_t iid_device7[16] = IID(0x53, 0x4b, 0x01, 0x5c, 0xa1, 0x68, 0x9b, 0x4b, 0x8b, 0xd1, 0xdd, 0x60, 0x46, 0xb9, 0x35, 0x8b);
static const uint8_t iid_device8[16] = IID(0xbb, 0xe6, 0x18, 0x92, 0x44, 0xf9, 0x7e, 0x4f, 0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3);
/* ID3D12Device10 {517f8718-aa66-49f9-b02b-a7ab89c06031}: resources created in an enhanced-barrier layout. */
static const uint8_t iid_device10[16] = IID(0x18, 0x87, 0x7f, 0x51, 0x66, 0xaa, 0xf9, 0x49, 0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31);
static const uint8_t iid_device9[16] = IID(0x62, 0xe9, 0x80, 0x4c, 0x32, 0xf0, 0x60, 0x4f, 0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c);
static const uint8_t iid_device_downlevel[16] = IID(0x3f, 0xee, 0xea, 0x74,
    0x4b, 0x2f, 0x6d, 0x47, 0x82, 0xba, 0x2b, 0x85, 0xcb, 0x49, 0xe3, 0x10);
static const uint8_t iid_queue[16] = IID(0xa6, 0x70, 0xc8, 0x0e, 0x7e, 0x5d,
    0x22, 0x4c, 0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed);
static const uint8_t iid_queue_downlevel[16] = IID(0xef, 0xc5, 0xa8, 0x38,
    0xcb, 0x7c, 0x81, 0x4e, 0x91, 0x4f, 0xa6, 0xe9, 0xd0, 0x72, 0xc4, 0x94);
static const uint8_t iid_fence[16] = IID(0xcf, 0x3d, 0x75, 0x0a, 0xd8, 0xc4,
    0x91, 0x4b, 0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76);
static const uint8_t iid_descriptor_heap[16] = IID(0x1d, 0x47, 0xfb, 0x8e,
    0x6c, 0x61, 0x49, 0x4f, 0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51);
static const uint8_t iid_query_heap[16] = IID(0xae, 0x58, 0x96, 0x0d, 0x45,
    0xed, 0x9e, 0x46, 0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4);
static const uint8_t iid_resource[16] = IID(0xbe, 0x42, 0x64, 0x69, 0x2e, 0xa7,
    0x59, 0x40, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad);
static const uint8_t iid_heap[16] = IID(0x02, 0x25, 0x3b, 0x6b, 0x51, 0x6e,
    0xb3, 0x45, 0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3);
static const uint8_t iid_command_signature[16] = IID(0x7c, 0x79, 0x6a, 0xc3,
    0x80, 0xec, 0x0a, 0x4f, 0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1);
static const uint8_t iid_root_signature[16] = IID(0x66, 0x6b, 0x4a, 0xc5, 0xdf,
    0x72, 0xe8, 0x4e, 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14);

int com_iid_equal(const uint8_t *a, const uint8_t *b)
{
    return a && memcmp(a, b, 16) == 0;
}

/* Objects ---------------------------------------------------------------- */

void com_obj_init(ComObj *obj, uint32_t kind, void **vtable, ComDevice *dev,
                  void (*destroy)(ComObj *))
{
    obj->vtable = vtable;
    obj->refs = 1;
    obj->kind = kind;
    obj->dev = dev;
    obj->destroy = destroy;
}

uint32_t MS com_add_ref(ComObj *obj)
{
    return obj ? __atomic_add_fetch(&obj->refs, 1, __ATOMIC_RELAXED) : 0;
}

static void com_obj_private_clear(ComObj *self);
uint64_t g_bd12_fence_release_calls, g_bd12_fence_completed_calls;   /* profiler */
static int fence_diag(void);
uint32_t MS com_release(ComObj *obj)
{
    if (!obj) return 0;
    if (obj->kind == COM_FENCE) __atomic_add_fetch(&g_bd12_fence_release_calls, 1, __ATOMIC_RELAXED);
    uint32_t refs = __atomic_sub_fetch(&obj->refs, 1, __ATOMIC_ACQ_REL);
    if (!refs) {
        if (obj->private_data) com_obj_private_clear(obj);
        obj->destroy(obj);
    }
    return refs;
}

/* Returns the object itself for an IUnknown or kind-specific IID. */
HR com_obj_query(ComObj *self, const uint8_t *riid, void **out,
                    const uint8_t *own_iid, const uint8_t *extra_iid)
{
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!riid || !self) return HR_E_NOINTERFACE;
    if (!com_iid_equal(riid, com_iid_iunknown) &&
        !com_iid_equal(riid, own_iid) &&
        !(extra_iid && com_iid_equal(riid, extra_iid))) {
        if (getenv("BEER_COM_DIAGNOSTICS")) {
            fprintf(stderr, "[BD12 QI] refused %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x"
                    " (object kind %u)\n",
                    riid[3], riid[2], riid[1], riid[0], riid[5], riid[4], riid[7], riid[6],
                    riid[8], riid[9], riid[10], riid[11], riid[12], riid[13], riid[14], riid[15], self->kind);
        }
        return HR_E_NOINTERFACE;
    }
    com_add_ref(self);
    *out = self;
    return HR_OK;
}

/* Generic ID3D12Object slots ----------------------------------------------- */

/* ID3D12Object private data: a per-object list of GUID-keyed blobs. Engines cache per-object state this way and
 * create it again whenever GetPrivateData misses: Unreal keeps a fence per object behind a private GUID, and with
 * the old no-op store Beast of Reincarnation created ~80 fences a frame that were never retired (the frame rate fell
 * from 180 to ~12 within a minute as they piled up). An interface entry holds a reference when it is a BD12 object
 * (one whose AddRef is com_add_ref); other interfaces are kept as plain pointers. */
typedef struct ComPrivateData {
    struct ComPrivateData *next;
    uint8_t guid[16];
    uint32_t size;
    ComObj *iface;               /* SetPrivateDataInterface entry (size == sizeof(void *)) */
    uint8_t data[];
} ComPrivateData;
static pthread_mutex_t g_private_lock = PTHREAD_MUTEX_INITIALIZER;
#define HR_MORE_DATA UINT64_C(0x887a0003)

static int private_iface_is_bd12(const ComObj *iface)
{
    return iface && iface->vtable && iface->vtable[1] == (void *)com_add_ref;
}

/* Removes the entry for `guid`; returns it unlinked (caller frees it outside the lock), or NULL. */
static ComPrivateData *private_unlink_locked(ComObj *self, const uint8_t *guid)
{
    for (ComPrivateData **link = &self->private_data; *link; link = &(*link)->next)
        if (!memcmp((*link)->guid, guid, 16)) {
            ComPrivateData *entry = *link;
            *link = entry->next;
            return entry;
        }
    return NULL;
}

static void private_free(ComPrivateData *entry)
{
    if (!entry) return;
    if (entry->iface && private_iface_is_bd12(entry->iface)) com_release(entry->iface);
    free(entry);
}

/* Frees every entry: the object is being destroyed. */
static void com_obj_private_clear(ComObj *self)
{
    pthread_mutex_lock(&g_private_lock);
    ComPrivateData *entry = self->private_data;
    self->private_data = NULL;
    pthread_mutex_unlock(&g_private_lock);
    while (entry) {
        ComPrivateData *next = entry->next;
        private_free(entry);
        entry = next;
    }
}

HR MS com_obj_get_private(ComObj *self, const uint8_t *guid, uint32_t *size,
                             void *data)
{
    if (!self || !guid || !size) return HR_E_INVALIDARG;
    pthread_mutex_lock(&g_private_lock);
    const ComPrivateData *entry = NULL;
    for (const ComPrivateData *e = self->private_data; e; e = e->next)
        if (!memcmp(e->guid, guid, 16)) { entry = e; break; }
    if (!entry) {
        pthread_mutex_unlock(&g_private_lock);
        *size = 0;
        return HR_NOT_FOUND;
    }
    if (!data) {                                     /* size query */
        *size = entry->size;
        pthread_mutex_unlock(&g_private_lock);
        return HR_OK;
    }
    if (*size < entry->size) {
        *size = entry->size;
        pthread_mutex_unlock(&g_private_lock);
        return HR_MORE_DATA;
    }
    memcpy(data, entry->data, entry->size);
    *size = entry->size;
    if (entry->iface && private_iface_is_bd12(entry->iface)) com_add_ref(entry->iface);   /* caller owns one */
    pthread_mutex_unlock(&g_private_lock);
    return HR_OK;
}

static HR private_store(ComObj *self, const uint8_t *guid, uint32_t size, const void *data, ComObj *iface)
{
    ComPrivateData *entry = NULL;
    if (size && data) {
        entry = malloc(sizeof(*entry) + size);
        if (!entry) return HR_E_OUTOFMEMORY;
        memcpy(entry->guid, guid, 16);
        entry->size = size;
        entry->iface = iface;
        memcpy(entry->data, data, size);
        if (iface && private_iface_is_bd12(iface)) com_add_ref(iface);
    }
    pthread_mutex_lock(&g_private_lock);
    ComPrivateData *old = private_unlink_locked(self, guid);
    if (entry) { entry->next = self->private_data; self->private_data = entry; }
    pthread_mutex_unlock(&g_private_lock);
    private_free(old);
    return HR_OK;
}

/* SetPrivateData(guid, size, data): size 0 / NULL data removes the entry. */
HR MS com_obj_set_private(ComObj *self, const uint8_t *guid, uint32_t size,
                             const void *data)
{
    if (!self || !guid || (size && !data)) return HR_E_INVALIDARG;
    return private_store(self, guid, size, data, NULL);
}
/* SetPrivateDataInterface(guid, iface): stores the interface pointer; NULL removes the entry. */
HR MS com_obj_set_private_iface(ComObj *self, const uint8_t *guid,
                                   void *iface)
{
    if (!self || !guid) return HR_E_INVALIDARG;
    return private_store(self, guid, iface ? (uint32_t)sizeof(iface) : 0, iface ? (const void *)&iface : NULL,
                         (ComObj *)iface);
}
HR MS com_obj_set_name(ComObj *self, const uint16_t *name)
{
    (void)self; (void)name;
    return HR_OK;
}
HR MS com_obj_get_device(ComObj *self, const uint8_t *riid, void **out)
{
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!self || !self->dev) return HR_E_NOINTERFACE;
    ComObj *device = &self->dev->obj;
    (void)riid;
    com_add_ref(device);
    *out = device;
    return HR_OK;
}
static HR MS obj_notimpl(void)
{
    /* Names the guest caller of an unimplemented COM method (COM calls reach here without a trampoline). */
    static unsigned logged;
    if (logged < 32) {
        ++logged;
        fprintf(stderr, "[BD12] unimplemented COM method called from guest code at %p\n", __builtin_return_address(0));
    }
    return HR_E_NOTIMPL;
}
static HR MS obj_ok(void) { return HR_OK; }

/* Device state: deferred destruction, submission --------------------------- */

ComDevice *g_com_device;

/* Weak so standalone test builds link without the presenter. The presenter no
 * longer waits for its blit to finish, so a destroyed resource may still be
 * read by the previous frame's present blit. */
extern int __attribute__((weak)) vulkan_presenter_wait_source(void);
extern int __attribute__((weak)) vulkan_presenter_source_idle(void);
static void presenter_sync(void)
{
    if (vulkan_presenter_wait_source) vulkan_presenter_wait_source();
}
/* Whether the presenter's last copy has finished reading its source, without waiting. Deferred destruction used to
 * *wait* for it (presenter_sync) from com_reap on the game's submitting thread, once per freed object: RE9 frees
 * resources and heaps every frame, so its render thread waited for the GPU to finish the last presented frame and
 * CPU and GPU ran in lockstep (both ~80% busy, 17% behind Proton). Now freeing is postponed while the presenter is
 * busy instead (BEER_BD12_REAP_WAIT=1 restores the wait). */
static int presenter_idle(void)
{
    static int wait = -1;
    if (wait < 0) wait = getenv("BEER_BD12_REAP_WAIT") != NULL;
    if (wait) { presenter_sync(); return 1; }
    return vulkan_presenter_source_idle ? vulkan_presenter_source_idle() : 1;
}

/* A lane whose timeline has reached its newest submission is idle and bounds nothing. A busy lane has completed
 * everything up to its timeline value, and its pending work all has larger serials, so the minimum over busy
 * lanes (capped by the device serial read first) is a safe global completion point. */
uint64_t com_completed(ComDevice *dev)
{
    uint64_t done = __atomic_load_n(&dev->serial, __ATOMIC_ACQUIRE);
    for (uint32_t l = 0; l < dev->lane_count; ++l) {
        const uint64_t submitted = __atomic_load_n(&dev->lanes[l].submitted, __ATOMIC_ACQUIRE);
        const uint64_t lane_done = bd12_fence_completed(dev->lanes[l].retire);
        if (lane_done < submitted && lane_done < done) done = lane_done;
    }
    return done;
}

void com_wait_serial(ComDevice *dev, uint64_t serial)
{
    for (uint32_t l = 0; l < dev->lane_count; ++l) {
        const uint64_t submitted = __atomic_load_n(&dev->lanes[l].submitted, __ATOMIC_ACQUIRE);
        /* The lane's timeline reaches `serial` once its first submission at or after `serial` completes; that
         * submission exists when submitted >= serial, otherwise the newest one is the target. */
        const uint64_t target = submitted < serial ? submitted : serial;
        if (target) bd12_fence_wait(dev->lanes[l].retire, target, UINT64_MAX);
    }
}

void com_reap(ComDevice *dev)
{
    uint64_t done = com_completed(dev);
    for (;;) {
        pthread_mutex_lock(&dev->grave_lock);
        ComGrave *grave = dev->grave_head;
        if (!grave || grave->serial > done || !presenter_idle()) {   /* presenter busy: retry at the next reap */
            pthread_mutex_unlock(&dev->grave_lock);
            return;
        }
        dev->grave_head = grave->next;
        if (!dev->grave_head) dev->grave_tail = NULL;
        pthread_mutex_unlock(&dev->grave_lock);
        grave->fn(dev, grave->ptr);
        free(grave);
    }
}

void com_defer(ComDevice *dev, void (*fn)(ComDevice *, void *), void *ptr)
{
    pthread_mutex_lock(&dev->submit_lock);
    uint64_t serial = dev->serial;
    pthread_mutex_unlock(&dev->submit_lock);
    if (serial <= com_completed(dev) && presenter_idle()) {
        fn(dev, ptr);
        return;
    }
    ComGrave *grave = malloc(sizeof(*grave));
    if (!grave) return;  /* leak rather than risk a use-after-free */
    *grave = (ComGrave){ NULL, serial, fn, ptr };
    pthread_mutex_lock(&dev->grave_lock);
    if (dev->grave_tail) dev->grave_tail->next = grave; else dev->grave_head = grave;
    dev->grave_tail = grave;
    pthread_mutex_unlock(&dev->grave_lock);
}

static void dump_dispatch_flight(ComDevice *dev, uint64_t serial,
                                 BD12CmdList *const *lists, uint32_t count,
                                 const BD12FenceOp *waits, uint32_t wait_count,
                                 const BD12FenceOp *signals, uint32_t signal_count)
{
    const char *directory = getenv("BEER_BD12_FLIGHT_RECORDER");
    if (!directory || !*directory) return;
    if (strcmp(directory, "1") == 0) directory = "/tmp";

    ComFlightSubmission *current =
        &dev->flight[serial % COM_FLIGHT_SUBMISSIONS];
    memset(current, 0, sizeof(*current));
    current->serial = serial;
    current->wait_count = wait_count;
    current->signal_count = signal_count;
    memcpy(current->waits, waits, wait_count * sizeof(*waits));
    memcpy(current->signals, signals, signal_count * sizeof(*signals));
    for (uint32_t l = 0; l < count; ++l) {
        const BD12CmdList *list = lists[l];
        if (!list) continue;
        current->total_dispatch_count += list->dispatch_count;
        current->total_op_count += list->op_count;
        const uint64_t first_op = list->op_count > BD12_FLIGHT_OPS ?
            list->op_count - BD12_FLIGHT_OPS : 0;
        for (uint64_t o = first_op; o < list->op_count; ++o) {
            if (current->op_count == BD12_FLIGHT_OPS) {
                memmove(current->ops, current->ops + 1,
                        (BD12_FLIGHT_OPS - 1) * sizeof(current->ops[0]));
                --current->op_count;
            }
            current->ops[current->op_count++] =
                list->op_flight[o % BD12_FLIGHT_OPS];
        }
        const uint64_t first = list->dispatch_count > BD12_FLIGHT_DISPATCHES ?
            list->dispatch_count - BD12_FLIGHT_DISPATCHES : 0;
        for (uint64_t d = first; d < list->dispatch_count; ++d) {
            if (current->dispatch_count == BD12_FLIGHT_DISPATCHES) {
                memmove(current->dispatches, current->dispatches + 1,
                        (BD12_FLIGHT_DISPATCHES - 1) *
                            sizeof(current->dispatches[0]));
                --current->dispatch_count;
            }
            current->dispatches[current->dispatch_count++] =
                list->dispatch_flight[d % BD12_FLIGHT_DISPATCHES];
        }
    }

    char path[512], temporary[544];
    snprintf(path, sizeof(path), "%s/beer-bd12-flight-%u.log", directory,
             (unsigned)(serial & 1));
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    FILE *out = fopen(temporary, "w");
    if (!out) return;
    const uint64_t completed = com_completed(dev);
    fprintf(out, "latest=%llu completed=%llu history=%u\n",
            (unsigned long long)serial, (unsigned long long)completed,
            COM_FLIGHT_SUBMISSIONS);
    const uint64_t first_serial = serial >= COM_FLIGHT_SUBMISSIONS ?
        serial - COM_FLIGHT_SUBMISSIONS + 1 : 1;
    for (uint64_t s = first_serial; s <= serial; ++s) {
        const ComFlightSubmission *submission =
            &dev->flight[s % COM_FLIGHT_SUBMISSIONS];
        if (submission->serial != s) continue;
        fprintf(out, "submit=%llu state=%s dispatches=%u total-dispatches=%llu "
                     "ops=%u total-ops=%llu\n",
                (unsigned long long)s, s <= completed ? "completed" : "pending",
                submission->dispatch_count,
                (unsigned long long)submission->total_dispatch_count,
                submission->op_count,
                (unsigned long long)submission->total_op_count);
        for (uint32_t w = 0; w < submission->wait_count; ++w)
            fprintf(out, " submit=%llu wait fence=%p value=%llu%s\n", (unsigned long long)s, (void *)submission->waits[w].fence,
                    (unsigned long long)submission->waits[w].value, submission->waits[w].fence == dev->lanes[0].retire ? " (retire)" : "");
        for (uint32_t w = 0; w < submission->signal_count; ++w)
            fprintf(out, " submit=%llu signal fence=%p value=%llu%s\n", (unsigned long long)s, (void *)submission->signals[w].fence,
                    (unsigned long long)submission->signals[w].value, submission->signals[w].fence == dev->lanes[0].retire ? " (retire)" : "");
        for (uint32_t d = 0; d < submission->dispatch_count; ++d) {
            const BD12DispatchFlight *entry = &submission->dispatches[d];
            fprintf(out,
                    " submit=%llu dispatch=%u shader=%016llx mode=%s "
                    "groups=%u,%u,%u loops=%u barriers=%u uav3d=%u watchdog=%u\n",
                    (unsigned long long)s, d,
                    (unsigned long long)entry->shader_hash,
                    entry->indirect ? "indirect" : "direct", entry->x,
                    entry->y, entry->z, entry->loop_count,
                    entry->control_barrier_count,
                    entry->writes_3d_storage_image, entry->watchdog);
        }
        static const char *const op_names[] = {
            "draw", "draw-indexed", "draw-indirect", "draw-indexed-indirect",
            "copy-buffer", "copy-buffer-image", "copy-image-buffer",
            "copy-image", "clear", "resolve"
        };
        for (uint32_t o = 0; o < submission->op_count; ++o) {
            const BD12FlightOp *entry = &submission->ops[o];
            const char *name = entry->type < sizeof(op_names) / sizeof(op_names[0]) ?
                               op_names[entry->type] : "unknown";
            fprintf(out, " submit=%llu op=%u type=%s pipeline=%016llx "
                         "amount=%llu dims=%u,%u,%u\n",
                    (unsigned long long)s, o, name,
                    (unsigned long long)entry->pipeline_hash,
                    (unsigned long long)entry->amount, entry->width,
                    entry->height, entry->depth);
        }
    }
    if (fclose(out) == 0) rename(temporary, path);
    else remove(temporary);
}

VkResult com_submit(ComDevice *dev, uint32_t lane, BD12CmdList *const *lists, uint32_t count,
                    const BD12FenceOp *waits, uint32_t wait_count,
                    const BD12FenceOp *signals, uint32_t signal_count)
{
    if (lane >= dev->lane_count) lane = 0;
    ComLane *const l = &dev->lanes[lane];
    BD12FenceOp all_waits[10], all_signals[8];
    uint32_t total_waits = wait_count;
    uint32_t total_signals = signal_count;
    if (wait_count > 8 || signal_count > 7)
        return VK_ERROR_INITIALIZATION_FAILED;
    memcpy(all_waits, waits, wait_count * sizeof(*waits));
    BD12_PROF_BEGIN();
    {
        const uint64_t t_lock = bd12_prof_now();
        pthread_mutex_lock(&dev->submit_lock);
        BD12_PROF_ADD(BD12_PROF_SUBMIT_LOCK, t_lock);
    }
    total_signals = 0;
    for (uint32_t i = 0; i < signal_count; ++i)
        if (bd12_fence_claim(signals[i].fence, signals[i].value))
            all_signals[total_signals++] = signals[i];
    const uint64_t previous = dev->serial;
    const uint64_t serial = previous + 1;
    /* Submissions on one lane are ordered by its Vulkan queue, so no submission waits for the previous one (that
     * drained the GPU between every submission). Memory ordering across ExecuteCommandLists on a queue comes from
     * the barrier each list starts with (bd12_cmd_list_begin); across D3D12 queues, from the game's fences, as in
     * D3D12. BEER_BD12_CHAIN_SUBMITS=1 restores a wait on the lane's previous submission, for comparison. */
    static int chain = -1;
    if (chain < 0) chain = getenv("BEER_BD12_CHAIN_SUBMITS") != NULL;
    (void)previous;
    if (l->submitted && chain)
        all_waits[total_waits++] = (BD12FenceOp){ l->retire, l->submitted };
    /* Sparse binds are not ordered with command buffers by submission order: wait for the lane's last one. */
    if (l->sparse_wait) {
        all_waits[total_waits++] = (BD12FenceOp){ l->sparse_fence ? l->sparse_fence : l->retire, l->sparse_wait };
        l->sparse_wait = 0;
        l->sparse_fence = NULL;
    }
    all_signals[total_signals++] = (BD12FenceOp){ l->retire, serial };
    for (uint32_t i = 0; i < total_waits; ++i) __atomic_store_n(&all_waits[i].fence->last_use, serial, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < total_signals; ++i) __atomic_store_n(&all_signals[i].fence->last_use, serial, __ATOMIC_RELEASE);
    dump_dispatch_flight(dev, serial, lists, count, all_waits, total_waits, all_signals, total_signals);
    const uint64_t t_vk = bd12_prof_now();
    VkResult result = bd12_queue_submit(l->queue, lists, count, all_waits,
                                        total_waits, all_signals,
                                        total_signals);
    BD12_PROF_ADD(BD12_PROF_VK_SUBMIT, t_vk);
    if (result == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i)
            if (lists[i]) { lists[i]->inflight_fence = l->retire; lists[i]->inflight_serial = serial; }
        __atomic_store_n(&l->submitted, serial, __ATOMIC_RELEASE);   /* before the serial: see com_completed */
        __atomic_store_n(&dev->serial, serial, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&dev->submit_lock);
    { /* Diagnostic: BEER_BD12_SYNC_SUBMIT=1 drains the GPU after every submit. */
        static int drain = -1;
        if (drain < 0) drain = getenv("BEER_BD12_SYNC_SUBMIT") != NULL;
        if (drain && result == VK_SUCCESS) bd12_fence_wait(l->retire, serial, UINT64_MAX);
    }
    {
        const uint64_t t_reap = bd12_prof_now();
        com_reap(dev);
        BD12_PROF_ADD(BD12_PROF_REAP, t_reap);
    }
    BD12_PROF_END(BD12_PROF_SUBMIT);
    return result;
}

/* UpdateTileMappings on a sparse image, in queue order: the bind waits for the lane's previous submission and
 * signals the lane's retire timeline at a new serial, which the lane's next submission waits for (sparse binding
 * is not ordered by submission order). */
static VkResult com_bind_sparse(ComDevice *dev, uint32_t lane, VkImage image, const VkSparseImageMemoryBind *binds,
                                VkBuffer buffer, const VkSparseMemoryBind *buffer_binds, uint32_t count)
{
    if (lane >= dev->lane_count) lane = 0;
    /* BEER_BD12_SPARSE_LANE=<n> (diagnostic, multi-queue): run the bind on lane n instead. It then also waits for the
     * owning lane's previous submission, and the owning lane's next submission waits for the bind. */
    static int sparse_lane = -2;
    if (sparse_lane == -2) { const char *v = getenv("BEER_BD12_SPARSE_LANE"); sparse_lane = v && *v ? atoi(v) : -1; }
    const uint32_t owner = lane;
    if (sparse_lane >= 0 && (uint32_t)sparse_lane < dev->lane_count) lane = (uint32_t)sparse_lane;
    ComLane *const l = &dev->lanes[lane];
    ComLane *const o = &dev->lanes[owner];
    BD12Device *bd = dev->bd;
    pthread_mutex_lock(&dev->submit_lock);
    const uint64_t serial = dev->serial + 1;
    uint64_t wait_values[2];
    VkSemaphore wait_sems[2];
    uint32_t wait_n = 0;
    if (l->submitted) { wait_sems[wait_n] = l->retire->semaphore; wait_values[wait_n++] = l->submitted; }
    if (o != l && o->submitted) { wait_sems[wait_n] = o->retire->semaphore; wait_values[wait_n++] = o->submitted; }
    const VkTimelineSemaphoreSubmitInfo timeline = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = wait_n, .pWaitSemaphoreValues = wait_values,
        .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &serial
    };
    const VkSparseImageMemoryBindInfo image_binds = { .image = image, .bindCount = count, .pBinds = binds };
    const VkSparseBufferMemoryBindInfo buffer_bind_info = { .buffer = buffer, .bindCount = count, .pBinds = buffer_binds };
    const VkBindSparseInfo info = {
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .pNext = &timeline,
        .waitSemaphoreCount = wait_n, .pWaitSemaphores = wait_sems,
        .bufferBindCount = buffer ? 1u : 0u, .pBufferBinds = &buffer_bind_info,
        .imageBindCount = image ? 1u : 0u, .pImageBinds = &image_binds,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &l->retire->semaphore
    };
    __atomic_store_n(&l->retire->last_use, serial, __ATOMIC_RELEASE);
    beer_vulkan_queue_lock_at(l->queue->index);
    beer_vulkan_queue_trace_enter(l->queue->queue, "bd12 sparse bind");
    const VkResult result = bd->vk.QueueBindSparse(l->queue->queue, 1, &info, VK_NULL_HANDLE);
    beer_vulkan_queue_trace_leave(l->queue->queue);
    beer_vulkan_queue_unlock_at(l->queue->index);
    if (result == VK_SUCCESS) {
        l->sparse_wait = serial;
        l->sparse_fence = NULL;
        if (o != l) { o->sparse_wait = serial; o->sparse_fence = l->retire; }
        __atomic_store_n(&l->submitted, serial, __ATOMIC_RELEASE);
        __atomic_store_n(&dev->serial, serial, __ATOMIC_RELEASE);
    } else {
        beer_vulkan_record_result(result, "BD12 sparse tile bind");
    }
    pthread_mutex_unlock(&dev->submit_lock);
    return result;
}

/* Signal-only queue operations without a submission (BEER_BD12_SIGNAL_CPU=1, see kept_process_locked). */
static void kept_service(ComDevice *dev, int force);
static uint32_t g_kept_count;       /* kept Signals not yet delivered */
static uint32_t g_blocking_waits;   /* threads blocked in a fence wait outside the waiter list */
static uint32_t kept_wait_list(ComDevice *dev, VkSemaphore *semaphores, uint64_t *values, uint32_t max);
/* The waiter thread delivers kept Signals: it waits for their lanes' serials along with the fences. */
static int waiter_delivers(const ComDevice *dev) { return dev->waiter_started && dev->waiter_wake; }

/* Fence waiter: signals guest events when timeline values are reached. */

/* Whether a waiter's condition holds: its fence reached the value, or (multiple fences) all / any of them did. */
static int waiter_ready(const ComWaiter *w)
{
    if (beer_vulkan_device_lost()) return 1;
    if (!w->count) return bd12_fence_completed(((ComFence *)w->fence)->fence) >= w->value;
    for (uint32_t i = 0; i < w->count; ++i) {
        const int done = bd12_fence_completed(((ComFence *)w->fences[i])->fence) >= w->values[i];
        if (w->any && done) return 1;
        if (!w->any && !done) return 0;
    }
    return !w->any;
}
/* A fence the waiter still waits for (the first unfinished one), with its value. */
static ComFence *waiter_pending(const ComWaiter *w, uint64_t *value)
{
    if (!w->count) { *value = w->value; return (ComFence *)w->fence; }
    for (uint32_t i = 0; i < w->count; ++i)
        if (bd12_fence_completed(((ComFence *)w->fences[i])->fence) < w->values[i]) {
            *value = w->values[i];
            return (ComFence *)w->fences[i];
        }
    *value = w->values[0];
    return (ComFence *)w->fences[0];
}
static void waiter_free(ComWaiter *w)
{
    if (w->count) {
        for (uint32_t i = 0; i < w->count; ++i) com_release(w->fences[i]);
        free(w->fences);
        free(w->values);
    } else {
        com_release(w->fence);
    }
    free(w);
}


/* BEER_FENCE_LATENCY=<ms>: SetEventOnCompletion waits longer than this are printed, split into how long after the
 * wait began the fence's Signal reached the GPU (late submission) and how long the GPU then took (GPU time). */
static uint64_t fence_latency_ns(void)
{
    static int64_t t = -1;
    if (t < 0) { const char *v = getenv("BEER_FENCE_LATENCY"); t = v && *v ? strtol(v, NULL, 10) * 1000000ll : 0; }
    return (uint64_t)t;
}
static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void fence_latency_report(const ComWaiter *w)
{
    if (!fence_latency_ns() || w->count || !w->start_ns) return;
    const uint64_t now = mono_ns(), waited = now - w->start_ns;
    if (waited < fence_latency_ns()) return;
    const ComFence *f = (const ComFence *)w->fence;
    const uint32_t i = (uint32_t)(w->value & 15);
    if (f->sig_value[i] == w->value) {
        const int64_t late = (int64_t)(f->sig_ns[i] - w->start_ns);
        fprintf(stderr, "[FENCE LATENCY] %.6f s: waited %.1f ms for value %llu: Signal submitted %+.1f ms after the wait "
                "began, GPU finished %.1f ms after that (game called Signal %+.1f ms after the wait began, held %.1f ms) "
                "event=0x%llx\n", now / 1e9, waited / 1e6, (unsigned long long)w->value,
                late / 1e6, (now - f->sig_ns[i]) / 1e6, ((int64_t)(f->sig_call_ns[i] - w->start_ns)) / 1e6,
                (f->sig_ns[i] - f->sig_call_ns[i]) / 1e6, (unsigned long long)w->event);
    } else {
        fprintf(stderr, "[FENCE LATENCY] %.6f s: waited %.1f ms for value %llu (not a queue Signal / not recorded)\n",
                now / 1e9, waited / 1e6, (unsigned long long)w->value);
    }
}
static void *waiter_main(void *arg)
{
    ComDevice *dev = arg;
    pthread_mutex_lock(&dev->wait_lock);
    for (;;) {
        while (!dev->waiters && !(dev->waiter_wake && __atomic_load_n(&g_kept_count, __ATOMIC_ACQUIRE)))
            pthread_cond_wait(&dev->wait_cond, &dev->wait_lock);
        if (__atomic_load_n(&g_kept_count, __ATOMIC_ACQUIRE)) {   /* kept Signals whose serial has retired */
            pthread_mutex_unlock(&dev->wait_lock);
            kept_service(dev, 0);
            pthread_mutex_lock(&dev->wait_lock);
        }
        ComWaiter *ready = NULL, **link = &dev->waiters;
        while (*link) {
            ComWaiter *w = *link;
            if (waiter_ready(w)) {
                *link = w->next;
                w->next = ready;
                ready = w;
            } else {
                link = &w->next;
            }
        }
        if (ready) {
            pthread_mutex_unlock(&dev->wait_lock);
            SignalEventFn signal = beer_d3d12_get_event_signaler();
            while (ready) {
                ComWaiter *w = ready;
                ready = w->next;
                if (signal && w->event) signal(w->event);
                fence_latency_report(w);
                waiter_free(w);
            }
            pthread_mutex_lock(&dev->wait_lock);
            continue;
        }
        if (!dev->waiter_wake && !dev->waiters) continue;
        if (!dev->waiter_wake) {   /* no wake semaphore: poll the first pending fence (1 ms steps) */
            uint64_t value = 0;
            ComFence *first = waiter_pending(dev->waiters, &value);
            com_add_ref(&first->obj);
            pthread_mutex_unlock(&dev->wait_lock);
            bd12_fence_wait(first->fence, value, 1000000);
            com_release(&first->obj);
            pthread_mutex_lock(&dev->wait_lock);
            continue;
        }
        /* Wait for any pending fence at once, or for a new waiter (wake semaphore). Waiting on one fence with a 1 ms
         * timeout signalled every other event up to 1 ms late, and a waiter queued during that wait was not even
         * looked at until it timed out: CPU and GPU then took turns idling (RE9: both at ~60-80%). */
        enum { MAX_WAIT = 64 };
        VkSemaphore semaphores[MAX_WAIT];
        uint64_t values[MAX_WAIT];
        ComFence *held[MAX_WAIT];
        uint32_t n = 0;
        int finished = 0;   /* a waiter became ready after the pass above looked at it */
        for (ComWaiter *w = dev->waiters; w && n < MAX_WAIT - 1; w = w->next) {
            const uint32_t fences = w->count ? w->count : 1;
            uint32_t i = 0, done = 0;
            for (; i < fences && n < MAX_WAIT - 1; ++i) {
                ComFence *f = (ComFence *)(w->count ? w->fences[i] : w->fence);
                const uint64_t v = w->count ? w->values[i] : w->value;
                if (bd12_fence_completed(f->fence) >= v) { ++done; continue; }
                com_add_ref(&f->obj);
                held[n] = f;
                semaphores[n] = f->fence->semaphore;
                values[n++] = v;
            }
            if (done == fences || (done && w->count && w->any)) finished = 1;
        }
        if (finished) {   /* its fence is not in the list, so nothing would end the wait: the event came 100 ms late */
            pthread_mutex_unlock(&dev->wait_lock);
            for (uint32_t i = 0; i < n; ++i) com_release(&held[i]->obj);
            pthread_mutex_lock(&dev->wait_lock);
            continue;
        }
        const uint32_t fence_count = n;
        n += kept_wait_list(dev, semaphores + n, values + n, MAX_WAIT - 1 - n);   /* lanes of kept Signals */
        semaphores[n] = dev->waiter_wake->semaphore;
        values[n++] = dev->waiter_wake_value + 1;
        BD12Device *bd = dev->waiter_wake->device;
        pthread_mutex_unlock(&dev->wait_lock);
        VkSemaphoreWaitInfo info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .flags = VK_SEMAPHORE_WAIT_ANY_BIT,
            .semaphoreCount = n,
            .pSemaphores = semaphores,
            .pValues = values
        };
        const VkResult result = bd->vk.WaitSemaphores(bd->device, &info, 100000000ull);   /* 100 ms safety net */
        if (result != VK_SUCCESS && result != VK_TIMEOUT) beer_vulkan_record_result(result, "BD12 fence waiter");
        for (uint32_t i = 0; i < fence_count; ++i) com_release(&held[i]->obj);
        pthread_mutex_lock(&dev->wait_lock);
    }
    return NULL;
}

static void queue_waiter(ComDevice *dev, ComWaiter *w);
static void add_waiter(ComDevice *dev, ComFence *fence, uint64_t value,
                       uint64_t event)
{
    ComWaiter *w = calloc(1, sizeof(*w));
    if (!w) return;
    w->fence = &fence->obj;
    w->value = value;
    w->event = event;
    if (fence_latency_ns()) w->start_ns = mono_ns();
    com_add_ref(&fence->obj);
    queue_waiter(dev, w);
}
static void queue_waiter(ComDevice *dev, ComWaiter *w)
{
    pthread_mutex_lock(&dev->wait_lock);
    if (!dev->waiter_started) {
        if (!dev->waiter_wake && !getenv("BEER_BD12_WAITER_POLL")) dev->waiter_wake = bd12_fence_create(dev->bd, 0);
        pthread_t thread;
        if (pthread_create(&thread, NULL, waiter_main, dev) == 0) {
            pthread_detach(thread);
            dev->waiter_started = 1;
        }
    }
    w->next = dev->waiters;
    dev->waiters = w;
    pthread_cond_signal(&dev->wait_cond);
    if (dev->waiter_wake) {   /* interrupt a wait in progress so it includes this waiter */
        BD12Device *bd = dev->waiter_wake->device;
        VkSemaphoreSignalInfo info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                       .semaphore = dev->waiter_wake->semaphore,
                                       .value = ++dev->waiter_wake_value };
        bd->vk.SignalSemaphore(bd->device, &info);
    }
    const int delivers = waiter_delivers(dev);
    pthread_mutex_unlock(&dev->wait_lock);
    kept_service(dev, !delivers);   /* without the thread's delivery, a kept Signal this waiter needs goes to the GPU */
}

/* Fence ------------------------------------------------------------------- */

static void fence_free(ComDevice *dev, void *ptr)
{
    ComFence *f = ptr;
    /* The semaphore must outlive every submission that signals or waits on it; a GPU signal into a destroyed
     * semaphore faults (NVIDIA Xid 31, write to address 0) and hangs the game. */
    const uint64_t use = __atomic_load_n(&f->fence->last_use, __ATOMIC_ACQUIRE);
    if (use > com_completed(dev)) {
        fprintf(stderr, "[BD12] fence %p released while submission %llu still uses it (completed %llu); waiting\n",
                (void *)f->fence, (unsigned long long)use, (unsigned long long)com_completed(dev));
        com_wait_serial(dev, use);
    }
    bd12_fence_destroy(f->fence);
    free(f);
}
uint64_t g_bd12_fences_released;   /* profiler: fences whose last reference was released (freed after the GPU) */
static void fence_destroy(ComObj *o)
{
    __atomic_add_fetch(&g_bd12_fences_released, 1, __ATOMIC_RELAXED);
    com_defer(o->dev, fence_free, o);
}

static HR MS fence_query(ComObj *s, const uint8_t *r, void **o)
{ return com_obj_query(s, r, o, iid_fence, NULL); }
static uint64_t MS fence_completed(ComFence *f)
{
    kept_service(f->obj.dev, 0);
    const uint64_t calls = __atomic_add_fetch(&g_bd12_fence_completed_calls, 1, __ATOMIC_RELAXED);
    const uint64_t value = bd12_fence_completed(f->fence);
    if (fence_diag() && ++f->polls == 100000)   /* a fence a polling loop keeps waiting on */
        fprintf(stderr, "[FENCE] polled 100000x: fence=%p completed=%llu signaled=%llu last-signal=%llu caller=%p\n",
                (void *)f, (unsigned long long)value,
                (unsigned long long)__atomic_load_n(&f->fence->signaled, __ATOMIC_RELAXED),
                (unsigned long long)f->last_signal, __builtin_return_address(0));
    if (fence_diag() && !(calls % 1000000))   /* which fence a polling loop is spinning on */
        fprintf(stderr, "[FENCE] GetCompletedValue #%llu fence=%p completed=%llu signaled=%llu refs=%u caller=%p\n",
                (unsigned long long)calls, (void *)f, (unsigned long long)value,
                (unsigned long long)__atomic_load_n(&f->fence->signaled, __ATOMIC_RELAXED), f->obj.refs,
                __builtin_return_address(0));
    return value;
}
static int fence_diag(void)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_FENCE_DIAGNOSTICS") != NULL;
    return on;
}
static HR MS fence_set_event(ComFence *f, uint64_t value, uint64_t event)
{
    if (fence_diag())
        fprintf(stderr, "[FENCE] SetEventOnCompletion fence=%p value=%llu completed=%llu event=0x%llx\n", (void *)f,
                (unsigned long long)value, (unsigned long long)bd12_fence_completed(f->fence), (unsigned long long)event);
    kept_service(f->obj.dev, 0);
    if (bd12_fence_completed(f->fence) >= value) {
        SignalEventFn signal = beer_d3d12_get_event_signaler();
        if (signal && event) signal(event);
        return HR_OK;
    }
    if (!event) {
        __atomic_add_fetch(&g_blocking_waits, 1, __ATOMIC_SEQ_CST);
        kept_service(f->obj.dev, 1);
        bd12_fence_wait(f->fence, value, UINT64_MAX);
        __atomic_sub_fetch(&g_blocking_waits, 1, __ATOMIC_SEQ_CST);
        return HR_OK;
    }
    add_waiter(f->obj.dev, f, value, event);
    return HR_OK;
}
/* ID3D12Device1::SetEventOnMultipleFenceCompletion(fences, values, count, flags, event): the event is set when every
 * fence reaches its value (D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL = 0) or any one does (FLAG_ANY = 1); with no event the
 * call blocks until then. It answered E_NOTIMPL, so its event was never set: RE4's thread waiting on it held a lock
 * every other game thread needed, and the game stopped at its first loading screen. */
static HR MS dev_set_event_multiple(ComDevice *self, ComFence *const *fences, const uint64_t *values, uint32_t count,
                                    uint32_t flags, uint64_t event)
{
    if (getenv("BEER_BD12_NO_MULTI_FENCE_EVENT")) return HR_E_NOTIMPL;   /* diagnostic: the previous answer */
    if (fence_diag()) fprintf(stderr, "[FENCE] SetEventOnMultipleFenceCompletion called (count %u)\n", count);
    if (!count) {
        SignalEventFn signal = beer_d3d12_get_event_signaler();
        if (signal && event) signal(event);
        return HR_OK;
    }
    if (!fences || !values || flags > 1) return HR_E_INVALIDARG;
    for (uint32_t i = 0; i < count; ++i) if (!fences[i]) return HR_E_INVALIDARG;
    ComWaiter *w = calloc(1, sizeof(*w));
    if (!w || !(w->fences = calloc(count, sizeof(*w->fences))) || !(w->values = calloc(count, sizeof(*w->values)))) {
        if (w) { free(w->fences); free(w); }
        return HR_E_OUTOFMEMORY;
    }
    w->count = count;
    w->any = flags == 1;
    w->event = event;
    for (uint32_t i = 0; i < count; ++i) {
        w->fences[i] = &fences[i]->obj;
        w->values[i] = values[i];
        com_add_ref(&fences[i]->obj);
    }
    if (fence_diag())
        fprintf(stderr, "[FENCE] SetEventOnMultipleFenceCompletion count=%u %s event=0x%llx\n", count,
                w->any ? "any" : "all", (unsigned long long)event);
    kept_service(self, 0);
    if (waiter_ready(w)) {
        SignalEventFn signal = beer_d3d12_get_event_signaler();
        if (signal && event) signal(event);
        waiter_free(w);
        return HR_OK;
    }
    if (!event) {                                  /* block until the condition holds */
        __atomic_add_fetch(&g_blocking_waits, 1, __ATOMIC_SEQ_CST);
        kept_service(self, 1);
        while (!waiter_ready(w)) {
            uint64_t value = 0;
            ComFence *pending = waiter_pending(w, &value);
            bd12_fence_wait(pending->fence, value, w->any ? 1000000 : UINT64_MAX);
        }
        __atomic_sub_fetch(&g_blocking_waits, 1, __ATOMIC_SEQ_CST);
        waiter_free(w);
        return HR_OK;
    }
    queue_waiter(self, w);
    return HR_OK;
}
static void queue_flush_deferred(ComDevice *dev);
static HR MS fence_signal(ComFence *f, uint64_t value)
{
    if (fence_diag())
        fprintf(stderr, "[FENCE] CPU Signal fence=%p value=%llu\n", (void *)f, (unsigned long long)value);
    f->last_signal = value;
    if (fence_latency_ns()) { f->claim_value = value; f->claim_ns = mono_ns(); f->claim_by = -1; f->claim_tid = (long)syscall(SYS_gettid); }
    const int ok = bd12_fence_signal_cpu(f->fence, value);
    if (ok && f->obj.dev) queue_flush_deferred(f->obj.dev);   /* a held queue Wait may now be satisfiable */
    return ok ? HR_OK : HR_E_FAIL;
}
/* ID3D12Device3::EnqueueMakeResident(flags, count, objects, fence, value). BD12 never evicts, so every object is
 * already resident and the fence is signalled at once. Returning S_OK without signalling left a game's GPU wait on
 * that fence pending forever, and with every queue sharing one Vulkan queue that stalled all rendering (RE9). */
/* MakeResident / Evict / SetResidencyPriority: what the game says it needs. Beer never evicts by itself; with pageable
 * video memory the driver moves the least important memory out when the card is full, so an evicted object drops to
 * priority 0 and gets its own priority back when it is made resident (as vkd3d-proton does). Memory shared by several
 * objects (sub-allocated blocks) is left alone. BEER_BD12_RESIDENCY=0 ignores the calls again. */
enum { RESIDENCY_MAKE, RESIDENCY_EVICT, RESIDENCY_PRIORITY };
static void com_residency(int op, uint32_t count, void *const *objects, const uint32_t *priorities)
{
    static int off = -1;
    if (off < 0) { const char *v = getenv("BEER_BD12_RESIDENCY"); off = v && !strcmp(v, "0"); }
    static uint64_t calls[3], seen[3];
    const uint64_t n = __atomic_add_fetch(&calls[op], 1, __ATOMIC_RELAXED);
    const uint64_t total = __atomic_add_fetch(&seen[op], count, __ATOMIC_RELAXED);
    if (!(n & (n - 1)))
        fprintf(stderr, "[BD12] residency: %s call %llu, %llu objects so far\n", op == RESIDENCY_EVICT ? "Evict" :
                op == RESIDENCY_MAKE ? "MakeResident" : "SetResidencyPriority", (unsigned long long)n, (unsigned long long)total);
    if (off || !objects || !beer_vulkan_pageable_memory()) return;
    for (uint32_t i = 0; i < count; ++i) {
        const ComObj *o = objects[i];
        if (!o) continue;
        BD12Heap *h = NULL;
        if (o->kind == COM_HEAP) h = ((const ComHeap *)o)->heap;
        else if (o->kind == COM_RESOURCE && !((const ComResource *)o)->heap && !((const ComResource *)o)->reserved) {
            const ComResource *r = (const ComResource *)o;
            h = r->image && r->image->owns_heap ? r->image->heap : r->buffer && r->buffer->owns_heap ? r->buffer->heap : NULL;
        }
        if (h) bd12_heap_residency(h, op == RESIDENCY_EVICT ? 1 : op == RESIDENCY_MAKE ? 0 : -1, priorities ? priorities[i] : 0);
    }
}
static HR MS dev_make_resident(void *self, uint32_t count, void *const *objects)
{ (void)self; com_residency(RESIDENCY_MAKE, count, objects, NULL); return HR_OK; }
static HR MS dev_evict(void *self, uint32_t count, void *const *objects)
{ (void)self; com_residency(RESIDENCY_EVICT, count, objects, NULL); return HR_OK; }
static HR MS dev_set_residency_priority(void *self, uint32_t count, void *const *objects, const uint32_t *priorities)
{ (void)self; if (priorities) com_residency(RESIDENCY_PRIORITY, count, objects, priorities); return HR_OK; }

static HR MS dev_enqueue_make_resident(void *self, uint32_t flags, uint32_t count, void *const *objects,
                                       ComFence *fence, uint64_t value)
{
    (void)self; (void)flags;
    com_residency(RESIDENCY_MAKE, count, objects, NULL);
    return fence ? fence_signal(fence, value) : HR_E_INVALIDARG;
}
static void *fence_vtable[11] = {
    [0] = fence_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device, [8] = fence_completed,
    [9] = fence_set_event, [10] = fence_signal,
};

/* Queue -------------------------------------------------------------------- */

/* A queue operation held on the CPU (see queue_push). */
typedef struct QueueOp {
    int kind;                     /* QUEUE_OP_* */
    uint32_t count;
    BD12CmdList **lists;          /* QUEUE_OP_EXECUTE: recorded lists, owned by their allocators */
    ComFence *fence;              /* QUEUE_OP_SIGNAL / QUEUE_OP_WAIT (referenced while held) */
    uint64_t value;
    ComResource *texture;         /* QUEUE_OP_PRESENT (referenced while held) */
    uint64_t call_ns;             /* BEER_FENCE_LATENCY: when the game called Signal */
    long call_tid;                /* BEER_FENCE_LATENCY: host thread that called it */
    struct QueueTiles *tiles;     /* QUEUE_OP_TILES: UpdateTileMappings arguments (resource and heap referenced) */
} QueueOp;
enum { QUEUE_OP_EXECUTE, QUEUE_OP_SIGNAL, QUEUE_OP_WAIT, QUEUE_OP_PRESENT, QUEUE_OP_TILES };

/* UpdateTileMappings is a queue operation: a queue holding earlier work (behind a Wait) applies it in order, after
 * that work, or held lists still writing a heap tile's previous owner would land in the tile's new resource. */
typedef struct QueueTiles {
    struct ComResource *res;
    struct ComHeap *heap;
    uint32_t regions, ranges;
    uint32_t *coords, *range_flags, *heap_starts, *range_counts;
    uint8_t *sizes;
} QueueTiles;
static void queue_tiles_apply(struct ComQueue *q, QueueTiles *t);
static void queue_tiles_free(QueueTiles *t);

typedef struct ComQueue {
    ComObj obj;
    struct { void **vtable; } downlevel;
    uint32_t desc[4];
    uint32_t lane;                /* ComDevice.lanes index this queue submits to */
    QueueOp *held;                /* in submission order; guarded by dev->defer_lock */
    uint32_t held_count, held_capacity;
    struct ComQueue *next_deferred;
    int last_kind;                /* previous queue_run_op kind (submit-mix counters, BEER_BD12_PROF) */
    /* BEER_BD12_SUBMIT_BATCH: Waits and lists held for the next submission on this queue (queue_batch_*). */
    pthread_mutex_t batch_lock;
    BD12CmdList *batch_lists[64];
    uint32_t batch_list_count;
    BD12FenceOp batch_waits[8];
    ComFence *batch_wait_refs[8];          /* referenced until the batch is sent */
    uint32_t batch_wait_count;
} ComQueue;

/* Submit mix per BEER_BD12_PROF window: executes, signals, signals right after an execute on the same queue,
 * waits, presents. */
uint64_t g_bd12_qop_counts[5];

static Bd12ImagePresenter g_presenter;
void bd12_com_set_image_presenter(Bd12ImagePresenter p) { g_presenter = p; }
Bd12ImagePresenter bd12_com_get_image_presenter(void) { return g_presenter; }

static void queue_release_op(QueueOp *op)
{
    if (op->tiles) queue_tiles_free(op->tiles);
    free(op->lists);
    if (op->fence) com_release(&op->fence->obj);
    if (op->texture) com_release(&op->texture->obj);
}
static void queue_batch_flush(struct ComQueue *q);
static void queue_destroy(ComObj *o)
{
    ComQueue *q = (ComQueue *)o;
    ComDevice *dev = q->obj.dev;
    queue_batch_flush(q);
    if (dev) {
        pthread_mutex_lock(&dev->defer_lock);
        for (ComQueue **link = &dev->deferred; *link; link = &(*link)->next_deferred)
            if (*link == q) { *link = q->next_deferred; break; }
        pthread_mutex_unlock(&dev->defer_lock);
    }
    if (q->held_count)
        fprintf(stderr, "[BD12] queue %p destroyed with %u held operations\n", (void *)q, q->held_count);
    for (uint32_t i = 0; i < q->held_count; ++i) queue_release_op(&q->held[i]);
    free(q->held);
    free(q);
}

static HR MS queue_query(ComQueue *q, const uint8_t *riid, void **out)
{
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!riid) return HR_E_NOINTERFACE;
    if (com_iid_equal(riid, iid_queue_downlevel)) {
        com_add_ref(&q->obj);
        *out = &q->downlevel;
        return HR_OK;
    }
    return com_obj_query(&q->obj, riid, out, iid_queue, NULL);
}

static HR present_epilogue(ComQueue *q, ComResource *texture);

/* A Wait can go to the GPU once its value has been signalled or queued ahead of it: BD12Fence.signaled is
 * claimed inside com_submit (under submit_lock) before the Vulkan submission, and by CPU signals. */
static int queue_wait_ready(const QueueOp *op)
{
    return __atomic_load_n(&op->fence->fence->signaled, __ATOMIC_ACQUIRE) >= op->value;
}

/* Signal-only operations without a submission (opt-in BEER_BD12_SIGNAL_CPU=1). A Signal with no list before it on
 * its queue was a vkQueueSubmit of its own: PBZ makes ~47 per frame, and each submission leaves the GPU idle for
 * ~6-13 us (submitbench: 100 extra signal-only submissions cost 0.7 ms). D3D12 completes such a Signal when the
 * queue's earlier work has finished, so:
 *  - the lane's last submission has already retired: the fence is signalled from the CPU at once;
 *  - otherwise the Signal is kept with that submission's serial and signalled from the CPU once the serial has
 *    retired: by the fence waiter thread, which waits for the lanes' serials of kept Signals along with the fences
 *    (waiter_main), or by the next look at any fence (GetCompletedValue, SetEventOnCompletion, a queue operation).
 * Nothing but the waiter thread's events may block on a kept Signal: one is kept only while no blocking fence wait
 * and no held queue operation exists (and, before the waiter thread runs, no event waiter), and registering any of
 * those (or a queue Wait) first sends every kept Signal as the submission it used to be. A kept Signal whose fence gets a higher value submitted
 * meanwhile is dropped: that value covers it (it then completes with that submission, not before it). */
typedef struct KeptSignal { ComDevice *dev; ComFence *fence; uint64_t value, after; uint32_t lane; } KeptSignal;
enum { KEPT_MAX = 16 };
static pthread_mutex_t g_kept_lock = PTHREAD_MUTEX_INITIALIZER;
static KeptSignal g_kept[KEPT_MAX];
static uint64_t g_signal_stats[6];   /* signalled at once, kept, delivered by a look, sent as a submission, covered, refused */
static int signal_cpu_on(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_SIGNAL_CPU"); on = v && *v && strcmp(v, "0"); }
    return on;
}
static void signal_stats_note(uint32_t slot)
{
    const uint64_t n = __atomic_add_fetch(&g_signal_stats[slot], 1, __ATOMIC_RELAXED);
    if (slot <= 1 && !((g_signal_stats[0] + g_signal_stats[1]) & 8191) && n)
        fprintf(stderr, "[BD12] signal-only operations: %llu signalled from the CPU at once, %llu kept (%llu delivered by "
                "a look, %llu sent as a submission, %llu covered by a later value), %llu submitted as before\n",
                (unsigned long long)g_signal_stats[0], (unsigned long long)g_signal_stats[1],
                (unsigned long long)g_signal_stats[2], (unsigned long long)g_signal_stats[3],
                (unsigned long long)g_signal_stats[4], (unsigned long long)g_signal_stats[5]);
}
/* CPU signal, serialized with submissions so no higher value of the fence is submitted between claim and signal. */
static void signal_from_cpu(ComDevice *dev, BD12Fence *fence, uint64_t value)
{
    pthread_mutex_lock(&dev->submit_lock);
    bd12_fence_signal_cpu(fence, value);
    pthread_mutex_unlock(&dev->submit_lock);
}
/* Delivers kept Signals whose lane has retired their serial; with `force`, sends the others as submissions.
 * Returns nonzero when a fence was signalled or submitted. Caller holds g_kept_lock. */
static int kept_process_locked(int force)
{
    uint32_t keep = 0;
    int delivered = 0;
    const uint32_t count = g_kept_count;
    for (uint32_t i = 0; i < count; ++i) {
        KeptSignal k = g_kept[i];
        ComLane *l = &k.dev->lanes[k.lane];
        if (__atomic_load_n(&k.fence->fence->signaled, __ATOMIC_ACQUIRE) >= k.value) {
            signal_stats_note(4);
        } else if (bd12_fence_completed(l->retire) >= k.after) {
            signal_from_cpu(k.dev, k.fence->fence, k.value);
            signal_stats_note(2);
            delivered = 1;
        } else if (force) {
            const BD12FenceOp signal = { k.fence->fence, k.value };
            com_submit(k.dev, k.lane, NULL, 0, NULL, 0, &signal, 1);
            signal_stats_note(3);
            delivered = 1;
        } else {
            g_kept[keep++] = k;
            continue;
        }
        com_release(&k.fence->obj);
    }
    __atomic_store_n(&g_kept_count, keep, __ATOMIC_RELEASE);
    return delivered;
}
static void kept_service(ComDevice *dev, int force)
{
    if (!__atomic_load_n(&g_kept_count, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_kept_lock);
    const int delivered = kept_process_locked(force);
    pthread_mutex_unlock(&g_kept_lock);
    if (delivered) queue_flush_deferred(dev);   /* a queue Wait held for it can go */
}
/* For the waiter thread: the lane serials kept Signals wait for. */
static uint32_t kept_wait_list(ComDevice *dev, VkSemaphore *semaphores, uint64_t *values, uint32_t max)
{
    uint32_t n = 0;
    if (!__atomic_load_n(&g_kept_count, __ATOMIC_ACQUIRE)) return 0;
    pthread_mutex_lock(&g_kept_lock);
    for (uint32_t i = 0; i < g_kept_count && n < max; ++i) {
        if (g_kept[i].dev != dev) continue;
        semaphores[n] = dev->lanes[g_kept[i].lane].retire->semaphore;
        values[n++] = g_kept[i].after;
    }
    pthread_mutex_unlock(&g_kept_lock);
    return n;
}
/* Makes the waiter thread look at the kept Signals again. */
static void waiter_poke(ComDevice *dev)
{
    pthread_mutex_lock(&dev->wait_lock);
    if (waiter_delivers(dev)) {
        pthread_cond_signal(&dev->wait_cond);
        BD12Device *bd = dev->waiter_wake->device;
        VkSemaphoreSignalInfo info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                       .semaphore = dev->waiter_wake->semaphore,
                                       .value = ++dev->waiter_wake_value };
        bd->vk.SignalSemaphore(bd->device, &info);
    }
    pthread_mutex_unlock(&dev->wait_lock);
}
/* A Signal with nothing pending on its queue: 1 when it was signalled from the CPU or kept, 0 to submit it. */
static int signal_without_submit(ComQueue *q, const QueueOp *op)
{
    ComDevice *dev = q->obj.dev;
    const uint32_t lane = q->lane < dev->lane_count ? q->lane : 0;
    ComLane *l = &dev->lanes[lane];
    BD12Fence *fence = op->fence->fence;
    if (!l->retire) return 0;
    const uint64_t after = __atomic_load_n(&l->submitted, __ATOMIC_ACQUIRE);
    int done = 0, kept = 0;
    const int delivers = waiter_delivers(dev);
    pthread_mutex_lock(&g_kept_lock);
    if (__atomic_load_n(&fence->signaled, __ATOMIC_ACQUIRE) >= op->value) {
        done = 1;                                   /* cannot advance the fence: nothing to deliver */
    } else if (!after || bd12_fence_completed(l->retire) >= after) {
        signal_from_cpu(dev, fence, op->value);
        signal_stats_note(0);
        done = 1;
    } else if ((delivers || !dev->waiters) && !dev->deferred && !__atomic_load_n(&g_blocking_waits, __ATOMIC_SEQ_CST)) {
        uint32_t i = 0;
        while (i < g_kept_count && g_kept[i].fence != op->fence) ++i;
        if (i < g_kept_count) {
            if (g_kept[i].dev == dev && g_kept[i].lane == lane) {   /* a higher value of a fence already kept */
                g_kept[i].value = op->value;
                g_kept[i].after = after;
                done = 1;
            }
        } else if (g_kept_count < KEPT_MAX) {
            com_add_ref(&op->fence->obj);
            g_kept[g_kept_count] = (KeptSignal){ dev, op->fence, op->value, after, lane };
            __atomic_store_n(&g_kept_count, g_kept_count + 1, __ATOMIC_RELEASE);
            done = 1;
        }
        if (done) { signal_stats_note(1); kept = 1; }
    }
    if (!done) signal_stats_note(5);
    pthread_mutex_unlock(&g_kept_lock);
    if (kept && delivers) waiter_poke(dev);
    return done;
}

/* Submission batching (default on; BEER_BD12_SUBMIT_BATCH=0 sends every operation on its own). Each Execute, Signal
 * and Wait used to be its own vkQueueSubmit2: PBZ makes ~225 per frame (52 Execute, each followed by a Signal; 71
 * cross-queue Waits) and the GPU had nothing in flight ~15% of the frame. Now a Wait is kept for the next Execute on its queue and an Execute for the next
 * operation on it, so Wait + Execute + Signal go out as one submission. A Signal is never kept: it submits what is
 * pending with it at once, so fences (other queues' Waits, CPU waits) see it exactly as soon as before; kept lists
 * can only be awaited through a later Signal, which sends them. Present, tile mappings and queue destruction send
 * what is pending first. */
static int submit_batch_on(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_SUBMIT_BATCH"); on = !(v && !strcmp(v, "0")); }
    return on;
}
/* Sends what this queue holds, with `signal` (may be NULL) at the end. Caller holds q->batch_lock. */
static HR queue_batch_send_locked(ComQueue *q, const BD12FenceOp *signal)
{
    if (!q->batch_list_count && !q->batch_wait_count && !signal) return HR_OK;
    const VkResult r = com_submit(q->obj.dev, q->lane, q->batch_lists, q->batch_list_count, q->batch_waits,
                                  q->batch_wait_count, signal, signal ? 1u : 0u);
    for (uint32_t i = 0; i < q->batch_wait_count; ++i) com_release(&q->batch_wait_refs[i]->obj);
    q->batch_list_count = q->batch_wait_count = 0;
    return r == VK_SUCCESS ? HR_OK : HR_E_FAIL;
}
static void queue_batch_flush(ComQueue *q)
{
    if (!submit_batch_on()) return;
    pthread_mutex_lock(&q->batch_lock);
    queue_batch_send_locked(q, NULL);
    pthread_mutex_unlock(&q->batch_lock);
}
static HR queue_batch_op(ComQueue *q, QueueOp *op)
{
    HR hr = HR_OK;
    pthread_mutex_lock(&q->batch_lock);
    switch (op->kind) {
    case QUEUE_OP_EXECUTE:
        for (uint32_t i = 0; i < op->count && hr == HR_OK; ++i) {
            if (q->batch_list_count == 64) hr = queue_batch_send_locked(q, NULL);
            q->batch_lists[q->batch_list_count++] = op->lists[i];
        }
        break;
    case QUEUE_OP_WAIT:
        /* A fence is never below 0: nothing to wait for. PBZ puts such a Wait before most of its lists, which split
         * submissions and gave each a semaphore to acquire. */
        if (!op->value) break;
        /* Waits go before the lists of their submission: send held lists first (D3D12 orders them before it). */
        if (q->batch_list_count || q->batch_wait_count == 8) hr = queue_batch_send_locked(q, NULL);
        com_add_ref(&op->fence->obj);   /* the op's own reference ends when queue_push returns */
        q->batch_wait_refs[q->batch_wait_count] = op->fence;
        q->batch_waits[q->batch_wait_count++] = (BD12FenceOp){ op->fence->fence, op->value };
        break;
    case QUEUE_OP_SIGNAL: {
        if (signal_cpu_on() && !q->batch_list_count && !q->batch_wait_count && signal_without_submit(q, op)) break;
        const BD12FenceOp signal = { op->fence->fence, op->value };
        hr = queue_batch_send_locked(q, &signal);
        break;
    }
    default:
        hr = queue_batch_send_locked(q, NULL);
        break;
    }
    pthread_mutex_unlock(&q->batch_lock);
    return hr;
}

static HR queue_run_op(ComQueue *q, QueueOp *op)
{
    ComDevice *dev = q->obj.dev;
    {
        static const int slot[] = { 0, 1, 3, 4 };
        if (op->kind >= 0 && op->kind <= QUEUE_OP_PRESENT)
            __atomic_add_fetch(&g_bd12_qop_counts[slot[op->kind]], 1, __ATOMIC_RELAXED);
        if (op->kind == QUEUE_OP_SIGNAL && q->last_kind == QUEUE_OP_EXECUTE)
            __atomic_add_fetch(&g_bd12_qop_counts[2], 1, __ATOMIC_RELAXED);
        q->last_kind = op->kind;
    }
    if (op->kind == QUEUE_OP_TILES) {   /* flushes the batch itself, then binds in queue order */
        queue_tiles_apply(q, op->tiles);
        return HR_OK;
    }
    if (submit_batch_on()) {
        if (op->kind == QUEUE_OP_SIGNAL && fence_latency_ns()) {
            const uint32_t i = (uint32_t)(op->value & 15);
            op->fence->sig_ns[i] = mono_ns();
            op->fence->sig_call_ns[i] = op->call_ns ? op->call_ns : op->fence->sig_ns[i];
            op->fence->sig_value[i] = op->value;
        }
        const HR hr = queue_batch_op(q, op);
        if (op->kind != QUEUE_OP_PRESENT) return hr;
        if (hr != HR_OK) return hr;   /* PRESENT: pending work sent, now present */
        return present_epilogue(q, op->texture);
    }
    switch (op->kind) {
    case QUEUE_OP_EXECUTE:
        for (uint32_t done = 0; done < op->count; done += 64) {
            const uint32_t n = op->count - done < 64 ? op->count - done : 64;
            if (com_submit(dev, q->lane, op->lists + done, n, NULL, 0, NULL, 0) != VK_SUCCESS) return HR_E_FAIL;
        }
        return HR_OK;
    case QUEUE_OP_SIGNAL: {
        if (fence_latency_ns()) {
            const uint32_t i = (uint32_t)(op->value & 15);
            op->fence->sig_ns[i] = mono_ns();
            op->fence->sig_call_ns[i] = op->call_ns ? op->call_ns : op->fence->sig_ns[i];
            op->fence->sig_value[i] = op->value;
            op->fence->claim_value = op->value; op->fence->claim_ns = op->fence->sig_ns[i]; op->fence->claim_by = (int)q->desc[0]; op->fence->claim_tid = op->call_tid;
        }
        BD12FenceOp signal = { op->fence->fence, op->value };
        return com_submit(dev, q->lane, NULL, 0, NULL, 0, &signal, 1) == VK_SUCCESS ? HR_OK : HR_E_FAIL;
    }
    case QUEUE_OP_WAIT: {
        if (!op->value) return HR_OK;
        BD12FenceOp wait = { op->fence->fence, op->value };
        return com_submit(dev, q->lane, NULL, 0, &wait, 1, NULL, 0) == VK_SUCCESS ? HR_OK : HR_E_FAIL;
    }
    case QUEUE_OP_PRESENT:
        return present_epilogue(q, op->texture);
    }
    return HR_E_FAIL;
}

/* Runs every held operation that has become possible, across queues, until nothing moves (a released Signal can
 * release another queue's Wait). Caller holds dev->defer_lock. */
static void queue_flush_deferred_locked(ComDevice *dev)
{
    for (int progress = 1; progress;) {
        progress = 0;
        for (ComQueue **link = &dev->deferred; *link;) {
            ComQueue *q = *link;
            uint32_t ran = 0;
            while (ran < q->held_count) {
                QueueOp *op = &q->held[ran];
                if (op->kind == QUEUE_OP_WAIT && !queue_wait_ready(op)) break;
                if (op->kind == QUEUE_OP_WAIT && op->call_ns) {   /* BEER_FENCE_LATENCY: a Wait that held its queue */
                    const uint64_t now = mono_ns();
                    const ComFence *f = op->fence;
                    if (now - op->call_ns >= fence_latency_ns())
                        fprintf(stderr, "[FENCE HOLD] %.6f s: queue type %u held %.1f ms (%u ops) by Wait value %llu; "
                                "fence's last Signal value %llu by %s %d (tid %ld), %.1f ms after the Wait, released %.1f ms after it\n",
                                now / 1e9, q->desc[0], (now - op->call_ns) / 1e6, q->held_count,
                                (unsigned long long)op->value, (unsigned long long)f->claim_value,
                                f->claim_by < 0 ? "CPU" : "queue type", f->claim_by, f->claim_tid,
                                ((int64_t)(f->claim_ns - op->call_ns)) / 1e6, ((int64_t)(now - f->claim_ns)) / 1e6);
                }
                queue_run_op(q, op);
                queue_release_op(op);
                ++ran;
            }
            if (ran) {
                progress = 1;
                memmove(q->held, q->held + ran, (q->held_count - ran) * sizeof(*q->held));
                q->held_count -= ran;
            }
            if (!q->held_count) *link = q->next_deferred;
            else link = &q->next_deferred;
        }
    }
}
static void queue_flush_deferred(ComDevice *dev)
{
    pthread_mutex_lock(&dev->defer_lock);
    if (dev->deferred) queue_flush_deferred_locked(dev);
    pthread_mutex_unlock(&dev->defer_lock);
}

/* Submits a queue operation in queue order. A queue with held work keeps holding; a Wait that cannot be
 * satisfied yet starts holding. Everything else goes straight to the GPU, outside defer_lock so presents and
 * large submissions do not serialize other queues. `op` is consumed (its references move or are released). */
static HR queue_push(ComQueue *q, QueueOp *op)
{
    ComDevice *dev = q->obj.dev;
    kept_service(dev, op->kind == QUEUE_OP_WAIT);   /* a Wait may be for a kept Signal: send those first */
    pthread_mutex_lock(&dev->defer_lock);
    if (!q->held_count && !(op->kind == QUEUE_OP_WAIT && !queue_wait_ready(op))) {
        pthread_mutex_unlock(&dev->defer_lock);
        const HR hr = queue_run_op(q, op);
        const int signal = op->kind == QUEUE_OP_SIGNAL;
        queue_release_op(op);
        if (signal) queue_flush_deferred(dev);
        return hr;
    }
    if (q->held_count == q->held_capacity) {
        const uint32_t capacity = q->held_capacity ? q->held_capacity * 2 : 16;
        QueueOp *grown = realloc(q->held, capacity * sizeof(*grown));
        if (!grown) {
            pthread_mutex_unlock(&dev->defer_lock);
            queue_release_op(op);
            return HR_E_OUTOFMEMORY;
        }
        q->held = grown;
        q->held_capacity = capacity;
    }
    if (!q->held_count) {
        q->next_deferred = dev->deferred;
        dev->deferred = q;
        if (fence_diag())
            fprintf(stderr, "[FENCE] queue %p holds its work: Wait fence=%p value=%llu not yet signalled\n",
                    (void *)q, (void *)op->fence, (unsigned long long)op->value);
    }
    q->held[q->held_count++] = *op;
    pthread_mutex_unlock(&dev->defer_lock);
    kept_service(dev, 1);   /* held work may be waiting for a Signal kept since the check above */
    return HR_OK;
}
/* Lists without a single command are not submitted (BEER_BD12_SKIP_EMPTY=0 submits them). RE8 executes three such
 * compute lists and one copy list every frame, and submissions on a second queue stalled the main queue's work for
 * ~0.15 ms per frame on NVIDIA: 159.3 -> 163.9 fps. Fences stay in order: Signals and Waits are queued as before. */
static int skip_empty_lists(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("BEER_BD12_SKIP_EMPTY"), *prof = getenv("BEER_BD12_GPU_PROF");
        /* The GPU profiler writes timestamps into every list; in list barrier mode every list carries a barrier. */
        on = !(v && !strcmp(v, "0")) && !prof && bd12_list_barrier_mode() != BD12_LIST_BARRIER_LIST;
    }
    return on;
}

static void MS queue_execute(ComQueue *q, uint32_t count, ComObj *const *lists)
{
    BD12_PROF_BEGIN();
    {
        extern uint64_t g_bd12_render_tid;
        extern void beer_pin_render_thread(void);
        static __thread int pinned;
        g_bd12_render_tid = (uint64_t)syscall(SYS_gettid);
        if (!pinned) { pinned = 1; beer_pin_render_thread(); }
    }
    bd12_prof_report();
    QueueOp op = { .kind = QUEUE_OP_EXECUTE };
    op.lists = count ? malloc(count * sizeof(*op.lists)) : NULL;
    for (uint32_t i = 0; op.lists && i < count; ++i) {
        const uint64_t t_finish = bd12_prof_now();
        BD12CmdList *recorded = lists[i] ? com_list_finish(lists[i]) : NULL;
        BD12_PROF_ADD(BD12_PROF_LIST_FINISH, t_finish);
        if (recorded && recorded->empty && skip_empty_lists()) continue;
        if (recorded) { bd12_rp_trace_submit(recorded); op.lists[op.count++] = recorded; }
    }
    if (bd12_trace_active()) {   /* submission order of the traced frame (recording order is in the dispatch lines) */
        fprintf(stderr, "[TRACE] submit queue=%p type=%u lists", (void *)q, q->desc[0]);
        for (uint32_t i = 0; i < op.count; ++i) fprintf(stderr, " %p", (void *)op.lists[i]);
        fputc('\n', stderr);
    }
    if (op.count) queue_push(q, &op);
    else free(op.lists);
    BD12_PROF_END(BD12_PROF_EXECUTE);
}

static HR MS queue_signal(ComQueue *q, ComFence *f, uint64_t value)
{
    if (q && q->obj.kind != COM_QUEUE)
        fprintf(stderr, "[BD12] ID3D12CommandQueue::Signal on a non-queue object %p (kind=%d)\n", (void *)q, (int)q->obj.kind);
    if (!q || q->obj.kind != COM_QUEUE || !f || f->obj.kind != COM_FENCE || !f->fence) {
        fprintf(stderr, "[BD12] ID3D12CommandQueue::Signal(queue=%p fence=%p kind=%d inner=%p, %llu): invalid fence\n",
                (void *)q, (void *)f, f ? (int)f->obj.kind : -1, f ? (void *)f->fence : NULL,
                (unsigned long long)value);
        return HR_E_INVALIDARG;
    }
    if (fence_diag())
        fprintf(stderr, "[FENCE] queue %p Signal fence=%p value=%llu\n", (void *)q, (void *)f, (unsigned long long)value);
    if (bd12_trace_active())
        fprintf(stderr, "[TRACE] signal queue=%p type=%u fence=%p value=%llu\n", (void *)q, q->desc[0], (void *)f,
                (unsigned long long)value);
    com_add_ref(&f->obj);
    f->last_signal = value;
    QueueOp op = { .kind = QUEUE_OP_SIGNAL, .fence = f, .value = value, .call_ns = fence_latency_ns() ? mono_ns() : 0,
                   .call_tid = fence_latency_ns() ? (long)syscall(SYS_gettid) : 0 };
    return queue_push(q, &op);
}
static HR MS queue_wait(ComQueue *q, ComFence *f, uint64_t value)
{
    if (!q || !f || !f->fence) return HR_E_INVALIDARG;
    if (fence_diag())
        fprintf(stderr, "[FENCE] queue %p Wait fence=%p value=%llu\n", (void *)q, (void *)f, (unsigned long long)value);
    if (bd12_trace_active())
        fprintf(stderr, "[TRACE] wait queue=%p type=%u fence=%p value=%llu signaled=%llu\n", (void *)q, q->desc[0],
                (void *)f, (unsigned long long)value,
                (unsigned long long)__atomic_load_n(&f->fence->signaled, __ATOMIC_ACQUIRE));
    com_add_ref(&f->obj);
    QueueOp op = { .kind = QUEUE_OP_WAIT, .fence = f, .value = value, .call_ns = fence_latency_ns() ? mono_ns() : 0 };
    return queue_push(q, &op);
}
static HR MS queue_frequency(ComQueue *q, uint64_t *freq)
{
    (void)q;
    if (freq) *freq = 1000000000ull;
    return HR_OK;
}
static HR MS queue_clock(ComQueue *q, uint64_t *gpu, uint64_t *cpu)
{
    (void)q;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (gpu) *gpu = now;
    if (cpu) *cpu = now;
    return HR_OK;
}
static void *MS queue_get_desc(ComQueue *q, uint32_t *result)
{
    memcpy(result, q->desc, sizeof(q->desc));
    return result;
}
static void MS queue_marker(ComQueue *q, uint32_t a, const void *b, uint32_t c)
{ (void)q; (void)a; (void)b; (void)c; }
static void MS queue_end_event(ComQueue *q) { (void)q; }
/* UpdateTileMappings / CopyTileMappings. Reserved resources are fully resident (dev_create_reserved), so every
 * tile already has its own memory and a mapping changes nothing. What this cannot reproduce is two resources
 * sharing heap tiles, or a NULL-mapped tile reading zero after it was written; say so once, so a title that
 * depends on that shows up in the log. */
uint64_t g_bd12_reserved_stats[4];   /* live reserved resources, their bytes; tile-mapped heaps, their bytes */
static void MS queue_tile_noop(void)
{
    static _Atomic int reported;
    if (!atomic_exchange(&reported, 1))
        fprintf(stderr, "[BD12] tile mappings requested: reserved resources are fully resident, "
                        "mappings are not applied\n");
}

/* UpdateTileMappings on a sparse image (bd12_image_create_sparse). D3D12 semantics:
 * - regions: start coordinate {x, y, z, subresource} (in tiles; for packed mips x is the packed tile index) and
 *   size {NumTiles, UseBox, Width, u16 Height, u16 Depth}; with UseBox the box is walked x fastest, otherwise
 *   NumTiles consecutive tiles in the resource's tile order (GetResourceTiling: per array slice, the standard mips
 *   row by row, then the slice's packed tiles), which may run on into later subresources;
 * - ranges: flags NULL (1) unmap, SKIP (2) leave, REUSE_SINGLE_TILE (4) every tile on the range's first heap tile,
 *   NONE maps consecutive heap tiles from the start offset; NULL counts mean one tile per range, or every tile for a
 *   single range.
 * Packed tiles are skipped: the image's mip tail has private memory. */
static void MS dev_get_resource_tiling(ComDevice *self, ComResource *r, uint32_t *total_tiles, uint8_t *packed,
                                       uint32_t *tile_shape, uint32_t *subresource_count, uint32_t first,
                                       uint8_t *tilings);
static uint32_t rd32(const uint8_t *p);
/* A heap whose tiles a sparse resource maps must outlive the resource's use of it: the resource holds it. */
static pthread_mutex_t g_tile_hold_lock = PTHREAD_MUTEX_INITIALIZER;   /* not defer_lock: runs under it (QUEUE_OP_TILES) */
static void sparse_hold_heap(ComDevice *dev, ComResource *r, ComHeap *heap)
{
    (void)dev;
    pthread_mutex_lock(&g_tile_hold_lock);
    int known = 0;
    for (uint32_t i = 0; i < r->tile_heap_count; ++i) known |= r->tile_heaps[i] == heap;
    if (!known && r->tile_heap_count == r->tile_heap_capacity) {
        const uint32_t capacity = r->tile_heap_capacity ? r->tile_heap_capacity * 2 : 4;
        ComHeap **grown = realloc(r->tile_heaps, capacity * sizeof(*grown));
        if (grown) { r->tile_heaps = grown; r->tile_heap_capacity = capacity; }
    }
    if (!known && r->tile_heap_count < r->tile_heap_capacity) {
        r->tile_heaps[r->tile_heap_count++] = heap;
        com_add_ref(&heap->obj);
    }
    pthread_mutex_unlock(&g_tile_hold_lock);
}

/* UpdateTileMappings on a sparse buffer: tile n is bytes [n * 64 KiB, (n + 1) * 64 KiB); a region's start
 * coordinate X is its first tile (a box is Width tiles), ranges as for images. */
static void sparse_update_buffer_tiles(ComQueue *q, ComResource *r, uint32_t regions, const uint32_t *coords,
                                       const uint8_t *sizes, ComHeap *heap, uint32_t ranges,
                                       const uint32_t *range_flags, const uint32_t *heap_starts,
                                       const uint32_t *range_counts)
{
    BD12Buffer *b = r->buffer;
    const uint64_t buffer_tiles = (b->size + 65535) / 65536;
    uint64_t want = 0;
    for (uint32_t i = 0; i < regions; ++i) {
        const uint8_t *sz = sizes ? sizes + 16 * i : NULL;
        want += sz ? (rd32(sz + 4) ? rd32(sz + 8) : rd32(sz)) : 1;
    }
    if (!want || want > (64u << 20)) return;
    uint64_t *list = malloc(want * sizeof(*list));
    VkSparseMemoryBind *binds = malloc(want * sizeof(*binds));
    if (!list || !binds) { free(list); free(binds); return; }
    uint32_t listed = 0;
    for (uint32_t i = 0; i < regions; ++i) {
        const uint32_t first = coords ? coords[4 * i] : 0;
        const uint8_t *sz = sizes ? sizes + 16 * i : NULL;
        const uint32_t n = sz ? (rd32(sz + 4) ? rd32(sz + 8) : rd32(sz)) : 1;
        for (uint32_t t = 0; t < n; ++t) list[listed++] = (uint64_t)first + t;
    }
    uint32_t bound = 0, k = 0, mapped_any = 0;
    for (uint32_t ri = 0; ri < (ranges ? ranges : 1) && k < listed; ++ri) {
        const uint32_t flag = range_flags ? range_flags[ri] : 0;
        const uint32_t count = range_counts ? range_counts[ri] : (ranges <= 1 ? listed : 1);
        const uint32_t heap_start = heap_starts ? heap_starts[ri] : 0;
        for (uint32_t j = 0; j < count && k < listed; ++j) {
            const uint64_t tile = list[k++];
            if ((flag & 2) || tile >= buffer_tiles) continue;          /* SKIP, or past the end */
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkDeviceSize offset = 0;
            if (!(flag & 1)) {
                if (!heap || !heap->heap) continue;
                const uint64_t heap_tile = (uint64_t)heap_start + ((flag & 4) ? 0 : j);
                if ((heap_tile + 1) * 65536 > heap->heap->size || ((heap->heap->base + heap_tile * 65536) % 65536)) {
                    static _Atomic int warned;
                    if (!atomic_exchange(&warned, 1))
                        fprintf(stderr, "[BD12] buffer tile mapping outside heap or unaligned (tile %llu, heap %llu "
                                "bytes, base 0x%llx): skipped\n", (unsigned long long)heap_tile,
                                (unsigned long long)heap->heap->size, (unsigned long long)heap->heap->base);
                    continue;
                }
                memory = heap->heap->memory;
                offset = heap->heap->base + heap_tile * 65536;
                mapped_any = 1;
            }
            binds[bound++] = (VkSparseMemoryBind){ .resourceOffset = tile * 65536, .size = 65536,
                                                   .memory = memory, .memoryOffset = offset };
            {   static int full = -1;   /* BEER_TILE_LOG=2: every buffer tile bind */
                if (full < 0) { const char *v = getenv("BEER_TILE_LOG"); full = v && atoi(v) >= 2; }
                if (full)
                    fprintf(stderr, "[BD12 TILEB] buf=%p tile %llu -> %s heap=%p heap tile %llu (flag %u, lane %u)\n",
                            (void *)b, (unsigned long long)tile, memory ? "map" : "NULL", (void *)heap,
                            memory ? (unsigned long long)(offset - heap->heap->base) / 65536 : 0ull, flag,
                            (unsigned)q->lane);
            }
        }
    }
    if (mapped_any && heap) sparse_hold_heap(q->obj.dev, r, heap);
    if (bound) queue_batch_flush(q);   /* held lists come before the bind in queue order */
    if (bound) com_bind_sparse(q->obj.dev, q->lane, VK_NULL_HANDLE, NULL, b->buffer, binds, bound);
    {   static _Atomic uint64_t calls, tiles;
        const uint64_t n = atomic_fetch_add(&calls, 1) + 1, t = atomic_fetch_add(&tiles, bound) + bound;
        if (n == 1 || !(n & (n - 1)))
            fprintf(stderr, "[BD12] sparse buffer tile mappings: %llu calls, %llu tile binds\n", (unsigned long long)n,
                    (unsigned long long)t);
    }
    free(list);
    free(binds);
}

static void sparse_update_tile_mappings(ComQueue *q, ComResource *r, uint32_t regions, const uint32_t *coords,
                                        const uint8_t *sizes, ComHeap *heap, uint32_t ranges,
                                        const uint32_t *range_flags, const uint32_t *heap_starts,
                                        const uint32_t *range_counts)
{
    BD12Image *im = r->image;
    const uint32_t *g = im->sparse_block;
    const int is_3d = im->desc.type == VK_IMAGE_TYPE_3D;
    const uint32_t mips = im->desc.mip_levels ? im->desc.mip_levels : 1;
    const uint32_t layers = is_3d ? 1 : (im->desc.depth_or_layers ? im->desc.depth_or_layers : 1);
    const uint32_t standard = im->sparse_tail_lod < mips ? im->sparse_tail_lod : mips;
    uint32_t wt[16] = { 0 }, ht[16] = { 0 }, dt[16] = { 0 }, start[16] = { 0 }, standard_tiles = 0;
    for (uint32_t m = 0; m < standard && m < 16; ++m) {
        const uint32_t w = im->desc.width >> m ? im->desc.width >> m : 1;
        const uint32_t h = im->desc.height >> m ? im->desc.height >> m : 1;
        const uint32_t d = is_3d ? (im->desc.depth_or_layers >> m ? im->desc.depth_or_layers >> m : 1) : 1;
        wt[m] = (w + g[0] - 1) / g[0]; ht[m] = (h + g[1] - 1) / g[1]; dt[m] = (d + g[2] - 1) / g[2];
        start[m] = standard_tiles;
        standard_tiles += wt[m] * ht[m] * dt[m];
    }
    uint8_t packed[12] = { 0 };
    uint32_t total_tiles = 0, packed_tiles = 0;
    dev_get_resource_tiling(q->obj.dev, r, &total_tiles, packed, NULL, NULL, 0, NULL);
    memcpy(&packed_tiles, packed + 4, 4);
    const uint32_t per_slice = standard_tiles + packed_tiles;

    /* The tiles the regions name, as linear indices (decoded below). */
    uint64_t want = 0;
    for (uint32_t i = 0; i < regions; ++i) {
        const uint8_t *sz = sizes ? sizes + 16 * i : NULL;
        const uint32_t num = sz ? rd32(sz) : 1, box = sz ? rd32(sz + 4) : 0;
        want += box ? (uint64_t)rd32(sz + 8) * (*(const uint16_t *)(sz + 12)) * (*(const uint16_t *)(sz + 14)) : num;
    }
    if (!want || want > (64u << 20)) return;
    uint32_t *list = malloc(want * sizeof(*list));
    VkSparseImageMemoryBind *binds = malloc(want * sizeof(*binds));
    if (!list || !binds) { free(list); free(binds); return; }
    uint32_t listed = 0;
    for (uint32_t i = 0; i < regions; ++i) {
        const uint32_t *c = coords ? coords + 4 * i : NULL;
        const uint32_t cx = c ? c[0] : 0, cy = c ? c[1] : 0, cz = c ? c[2] : 0, sub = c ? c[3] : 0;
        const uint32_t mip = sub % mips, layer = sub / mips;
        const uint8_t *sz = sizes ? sizes + 16 * i : NULL;
        const uint32_t num = sz ? rd32(sz) : 1, box = sz ? rd32(sz + 4) : 0;
        if (box && mip < standard && mip < 16) {
            const uint32_t bw = rd32(sz + 8), bh = *(const uint16_t *)(sz + 12), bdp = *(const uint16_t *)(sz + 14);
            for (uint32_t z = 0; z < bdp; ++z)
                for (uint32_t y = 0; y < bh; ++y)
                    for (uint32_t x = 0; x < bw; ++x)
                        list[listed++] = layer * per_slice + start[mip] + ((cz + z) * ht[mip] + cy + y) * wt[mip] + cx + x;
        } else {
            const uint32_t first = layer * per_slice +
                                   (mip < standard && mip < 16 ? start[mip] + (cz * ht[mip] + cy) * wt[mip] + cx
                                                               : standard_tiles + cx);
            const uint32_t n = box ? rd32(sz + 8) * (*(const uint16_t *)(sz + 12)) * (*(const uint16_t *)(sz + 14))
                                   : num;
            for (uint32_t t = 0; t < n; ++t) list[listed++] = first + t;
        }
    }
    /* Walk the ranges over the listed tiles. */
    uint32_t bound = 0, k = 0, mapped_any = 0;
    for (uint32_t ri = 0; ri < (ranges ? ranges : 1) && k < listed; ++ri) {
        const uint32_t flag = range_flags ? range_flags[ri] : 0;
        const uint32_t count = range_counts ? range_counts[ri] : (ranges <= 1 ? listed : 1);
        const uint32_t heap_start = heap_starts ? heap_starts[ri] : 0;
        for (uint32_t j = 0; j < count && k < listed; ++j) {
            const uint32_t linear = list[k++];
            if (flag & 2) continue;                                   /* SKIP */
            const uint32_t layer = linear / per_slice, in_slice = linear % per_slice;
            if (layer >= layers || in_slice >= standard_tiles) continue;    /* packed: private memory */
            uint32_t mip = 0;
            while (mip + 1 < standard && in_slice >= start[mip + 1]) ++mip;
            const uint32_t local = in_slice - start[mip];
            const uint32_t x = local % wt[mip], y = (local / wt[mip]) % ht[mip], z = local / (wt[mip] * ht[mip]);
            const uint32_t w = im->desc.width >> mip ? im->desc.width >> mip : 1;
            const uint32_t h = im->desc.height >> mip ? im->desc.height >> mip : 1;
            const uint32_t d = is_3d ? (im->desc.depth_or_layers >> mip ? im->desc.depth_or_layers >> mip : 1) : 1;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkDeviceSize offset = 0;
            if (!(flag & 1)) {                                        /* NONE / REUSE_SINGLE_TILE: map */
                if (!heap || !heap->heap) continue;
                const uint64_t tile = (uint64_t)heap_start + ((flag & 4) ? 0 : j);
                if ((tile + 1) * 65536 > heap->heap->size || ((heap->heap->base + tile * 65536) % 65536)) {
                    static _Atomic int warned;
                    if (!atomic_exchange(&warned, 1))
                        fprintf(stderr, "[BD12] tile mapping outside heap or unaligned (tile %llu, heap %llu bytes, "
                                "base 0x%llx): skipped\n", (unsigned long long)tile,
                                (unsigned long long)heap->heap->size, (unsigned long long)heap->heap->base);
                    continue;
                }
                memory = heap->heap->memory;
                offset = heap->heap->base + tile * 65536;
                mapped_any = 1;
            }
            binds[bound++] = (VkSparseImageMemoryBind){
                .subresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, is_3d ? 0 : layer },
                .offset = { (int32_t)(x * g[0]), (int32_t)(y * g[1]), (int32_t)(z * g[2]) },
                .extent = { w - x * g[0] < g[0] ? w - x * g[0] : g[0], h - y * g[1] < g[1] ? h - y * g[1] : g[1],
                            d - z * g[2] < g[2] ? d - z * g[2] : g[2] },
                .memory = memory, .memoryOffset = offset
            };
        }
    }
    if (mapped_any && heap) sparse_hold_heap(q->obj.dev, r, heap);
    if (bound) queue_batch_flush(q);   /* held lists come before the bind in queue order */
    if (bound) com_bind_sparse(q->obj.dev, q->lane, im->image, binds, VK_NULL_HANDLE, NULL, bound);
    {   static _Atomic uint64_t calls, tiles;
        const uint64_t n = atomic_fetch_add(&calls, 1) + 1, t = atomic_fetch_add(&tiles, bound) + bound;
        if (n == 1 || !(n & (n - 1)))
            fprintf(stderr, "[BD12] sparse tile mappings: %llu calls, %llu tile binds\n", (unsigned long long)n,
                    (unsigned long long)t);
    }
    free(list);
    free(binds);
}

static void queue_tiles_apply(ComQueue *q, QueueTiles *t)
{
    ComResource *r = t->res;
    if (r->image && r->image->sparse)
        sparse_update_tile_mappings(q, r, t->regions, t->coords, t->sizes, t->heap, t->ranges, t->range_flags,
                                    t->heap_starts, t->range_counts);
    else if (r->buffer && r->buffer->sparse)
        sparse_update_buffer_tiles(q, r, t->regions, t->coords, t->sizes, t->heap, t->ranges, t->range_flags,
                                   t->heap_starts, t->range_counts);
}
static void queue_tiles_free(QueueTiles *t)
{
    com_release(&t->res->obj);
    if (t->heap) com_release(&t->heap->obj);
    free(t);
}

/* UpdateTileMappings: still a no-op (fully resident). BEER_TILE_LOG=1 logs what is asked for (first calls in detail,
 * then at powers of two) and any placed resource sharing a tile-mapped heap. */
static void MS queue_update_tile_mappings(ComQueue *q, ComResource *r, uint32_t regions, const uint32_t *coords,
                                          const uint8_t *sizes, ComHeap *heap, uint32_t ranges,
                                          const uint32_t *range_flags, const uint32_t *heap_starts,
                                          const uint32_t *range_counts, uint32_t flags)
{
    {   /* Diagnostic: a tile mapping while this queue still holds earlier operations (behind an unsatisfied Wait)
         * is held behind them (QUEUE_OP_TILES). */
        pthread_mutex_lock(&q->obj.dev->defer_lock);
        const uint32_t held = q->held_count;
        pthread_mutex_unlock(&q->obj.dev->defer_lock);
        static _Atomic uint32_t early;
        if (held && atomic_fetch_add(&early, 1) < 64)
            fprintf(stderr, "[BD12 TILE] UpdateTileMappings on queue type %u while it holds %u ops: applied after them (queue order)\n",
                    q->desc[0], held);
    }
    if (r && r->obj.kind == COM_RESOURCE && ((r->image && r->image->sparse) || (r->buffer && r->buffer->sparse))) {
        const uint32_t nr = ranges ? ranges : 0;
        const size_t bytes = sizeof(QueueTiles) + (coords ? 16ull * regions : 0) + (sizes ? 16ull * regions : 0) +
                             4ull * nr * ((range_flags != NULL) + (heap_starts != NULL) + (range_counts != NULL));
        QueueTiles *t = calloc(1, bytes);
        if (!t) return;
        uint8_t *p = (uint8_t *)(t + 1);
        t->regions = regions; t->ranges = ranges;
        if (coords) { t->coords = (uint32_t *)p; memcpy(p, coords, 16ull * regions); p += 16ull * regions; }
        if (sizes) { t->sizes = p; memcpy(p, sizes, 16ull * regions); p += 16ull * regions; }
        if (range_flags) { t->range_flags = (uint32_t *)p; memcpy(p, range_flags, 4ull * nr); p += 4ull * nr; }
        if (heap_starts) { t->heap_starts = (uint32_t *)p; memcpy(p, heap_starts, 4ull * nr); p += 4ull * nr; }
        if (range_counts) { t->range_counts = (uint32_t *)p; memcpy(p, range_counts, 4ull * nr); p += 4ull * nr; }
        t->res = r; com_add_ref(&r->obj);
        t->heap = heap; if (heap) com_add_ref(&heap->obj);
        QueueOp op = { .kind = QUEUE_OP_TILES, .tiles = t };
        queue_push(q, &op);
    } else {
        queue_tile_noop();
    }
    static int log = -1;
    if (log < 0) log = getenv("BEER_TILE_LOG") != NULL;
    if (heap && !atomic_load(&heap->tile_mapped) && !atomic_exchange(&heap->tile_mapped, 1)) {
        __atomic_add_fetch(&g_bd12_reserved_stats[2], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_reserved_stats[3], *(const uint64_t *)heap->desc, __ATOMIC_RELAXED);
        if (log)
            fprintf(stderr, "[BD12 TILE] heap %p first tile-mapped; %u placed resources already on it, heap size %llu\n",
                    (void *)heap, atomic_load(&heap->placed_count), (unsigned long long)*(const uint64_t *)heap->desc);
    }
    static _Atomic uint32_t calls;
    const uint32_t n = atomic_fetch_add(&calls, 1);
    if (log && (n < 40 || (n & (n - 1)) == 0)) {
        fprintf(stderr, "[BD12 TILE] #%u res=%p dim=%u fmt=%u %llux%ux%u mips=%u heap=%p regions=%u ranges=%u flags=0x%x",
                n, (void *)r, r ? r->dimension : 0, r ? r->dxgi_format : 0, r ? (unsigned long long)r->width : 0ull,
                r ? r->height : 0, r ? r->depth_or_layers : 0, r ? r->mips : 0, (void *)heap, regions, ranges, flags);
        for (uint32_t i = 0; i < regions && i < 3 && coords; ++i)
            fprintf(stderr, " | c%u=%u,%u,%u,s%u sz=%u box=%u", i, coords[i * 4], coords[i * 4 + 1], coords[i * 4 + 2],
                    coords[i * 4 + 3], sizes ? *(const uint32_t *)(sizes + 16 * i) : 1u,
                    sizes ? *(const uint32_t *)(sizes + 16 * i + 4) : 0u);
        for (uint32_t i = 0; i < ranges && i < 3; ++i)
            fprintf(stderr, " | r%u f=%u start=%u n=%u", i, range_flags ? range_flags[i] : 0u,
                    heap_starts ? heap_starts[i] : 0u, range_counts ? range_counts[i] : 0u);
        fputc('\n', stderr);
    }
}

static void *queue_vtable[19] = {
    [0] = queue_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device, [8] = queue_update_tile_mappings,
    [9] = queue_tile_noop, [10] = queue_execute, [11] = queue_marker,
    [12] = queue_marker, [13] = queue_end_event, [14] = queue_signal,
    [15] = queue_wait, [16] = queue_frequency, [17] = queue_clock,
    [18] = queue_get_desc,
};

static ComQueue *queue_from_downlevel(void *iface)
{
    return (ComQueue *)((uint8_t *)iface - offsetof(ComQueue, downlevel));
}
static HR MS dl_query(void *iface, const uint8_t *riid, void **out)
{
    return queue_query(queue_from_downlevel(iface), riid, out);
}
static uint32_t MS dl_add_ref(void *iface)
{
    return com_add_ref(&queue_from_downlevel(iface)->obj);
}
static uint32_t MS dl_release(void *iface)
{
    return com_release(&queue_from_downlevel(iface)->obj);
}

static HR MS dl_present(void *iface, ComObj *list, ComResource *texture,
                        uint64_t window, uint32_t flags)
{
    (void)window; (void)flags;
    ComQueue *q = queue_from_downlevel(iface);
    ComDevice *dev = q->obj.dev;
    if (!list || !texture || !texture->image) {
        bd12_trace_frame_advance();
        return HR_E_INVALIDARG;
    }
    (void)dev;
    BD12CmdList *recorded = com_list_finish(list);
    if (recorded) {
        QueueOp op = { .kind = QUEUE_OP_EXECUTE, .count = 1, .lists = malloc(sizeof(BD12CmdList *)) };
        if (op.lists) { op.lists[0] = recorded; queue_push(q, &op); }
    }
    com_add_ref(&texture->obj);
    QueueOp present = { .kind = QUEUE_OP_PRESENT, .texture = texture };
    return queue_push(q, &present);
}

/* Everything after the recorded work is submitted: epoch advance, capture hooks, then hand the image to the
 * presenter. Shared by the downlevel Present and the DXGI swapchain. */
static HR present_epilogue(ComQueue *q, ComResource *texture)
{
    ComDevice *dev = q->obj.dev;
    if (getenv("BEER_BD12_TS_LOG")) {
        extern BD12Buffer *g_ts_dst; extern VkDeviceSize g_ts_offset; extern uint32_t g_ts_count;
        static unsigned frame;
        if (g_ts_dst && g_ts_dst->cpu && (++frame % 30) == 0) {
            com_wait_serial(dev, dev->serial);
            const uint64_t *t = (const uint64_t *)((char *)g_ts_dst->cpu + g_ts_offset);
            fprintf(stderr, "[TS] count=%u t0=%llu t1=%llu delta_ns=%lld\n", g_ts_count,
                    (unsigned long long)t[0], (unsigned long long)(g_ts_count > 1 ? t[1] : 0),
                    (long long)(g_ts_count > 1 ? (long long)(t[1] - t[0]) : 0));
        }
    }
    bd12_device_advance_epoch(dev->bd);
    if (bd12_capture_rb_pending()) {
        com_wait_serial(dev, dev->serial);
        bd12_capture_rb_flush();
    }
    {   /* traced frame: write the files three presents later, after a drain. Engines record ahead and submit a
         * frame's command lists after its present (RE9 submits its main view then); flushing at the traced frame's
         * own present read readbacks the GPU had not written yet (zero DispatchMesh arguments, empty targets). */
        static int countdown;
        if (bd12_capture_pending() && !countdown) countdown = 3;
        if (countdown && !--countdown) {
            com_wait_serial(dev, dev->serial);
            bd12_capture_flush();
        }
        /* A frame breakdown whose frame drew no render pass (compute-only, or not a D3D12 frame): finish it empty. */
        static int frame_wait;
        frame_wait = bd12_frame_capture_state() == 1 && !bd12_capture_pending() ? frame_wait + 1 : 0;
        if (frame_wait > 8) { frame_wait = 0; bd12_capture_flush(); }
    }
    bd12_trace_frame_advance();
    bd12_cs_watch_report();
    if (!g_presenter) return HR_OK;
    BD12_PROF_BEGIN();
    const int presented = g_presenter(texture->image->image,
                     bd12_layout_for_state(BD12_STATE_PRESENT, 0),
                     (uint32_t)texture->width, texture->height,
                     texture->dxgi_format);
    BD12_PROF_END(BD12_PROF_PRESENT);
    if (!presented) return HR_E_NOTIMPL;
    return HR_OK;
}
static void *downlevel_vtable[4] = {
    [0] = dl_query, [1] = dl_add_ref, [2] = dl_release, [3] = dl_present,
};

/* Heaps -------------------------------------------------------------------- */

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static float rdf(const uint8_t *p) { float v; memcpy(&v, p, 4); return v; }

static BD12HeapType heap_type_from_props(const uint8_t *props)
{
    uint32_t type = rd32(props), page = rd32(props + 4);
    switch (type) {
    case 2: return BD12_HEAP_UPLOAD;
    case 3: return BD12_HEAP_READBACK;
    case 4: return page == 2 ? BD12_HEAP_UPLOAD :
                   page == 3 ? BD12_HEAP_READBACK : BD12_HEAP_DEFAULT;
    default: return BD12_HEAP_DEFAULT;
    }
}

static void heap_free(ComDevice *dev, void *ptr)
{
    (void)dev;
    ComHeap *h = ptr;
    if (atomic_load(&h->tile_mapped)) {
        __atomic_sub_fetch(&g_bd12_reserved_stats[2], 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&g_bd12_reserved_stats[3], *(const uint64_t *)h->desc, __ATOMIC_RELAXED);
    }
    bd12_heap_destroy(h->heap);
    free(h);
}
static void heap_destroy(ComObj *o) { com_defer(o->dev, heap_free, o); }
static HR MS heap_query(ComObj *s, const uint8_t *r, void **o)
{ return com_obj_query(s, r, o, iid_heap, NULL); }
static void *MS heap_get_desc(ComHeap *h, void *result)
{
    memcpy(result, h->desc, sizeof(h->desc));
    return result;
}
static void *heap_vtable[9] = {
    [0] = heap_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device, [8] = heap_get_desc,
};

static HR create_heap(ComDevice *dev, const uint8_t *desc, const uint8_t *riid,
                      void **out)
{
    if (!desc || !riid || !out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!com_iid_equal(riid, iid_heap) && !com_iid_equal(riid, com_iid_iunknown))
        return HR_E_NOINTERFACE;
    uint64_t size = rd64(desc);
    if (!size) return HR_E_INVALIDARG;
    size = (size + 65535) & ~(uint64_t)65535;
    ComHeap *h = calloc(1, sizeof(*h));
    if (!h) return HR_E_OUTOFMEMORY;
    h->heap = bd12_heap_create(dev->bd, heap_type_from_props(desc + 8), size);
    if (!h->heap) {
        free(h);
        return HR_E_OUTOFMEMORY;
    }
    memcpy(h->desc, desc, sizeof(h->desc));
    com_obj_init(&h->obj, COM_HEAP, heap_vtable, dev, heap_destroy);
    *out = h;
    return HR_OK;
}

/* Resources ------------------------------------------------------------------ */

static void resource_free(ComDevice *dev, void *ptr)
{
    (void)dev;
    ComResource *r = ptr;
    if (r->reserved) {
        __atomic_sub_fetch(&g_bd12_reserved_stats[0], 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&g_bd12_reserved_stats[1], r->reserved_bytes, __ATOMIC_RELAXED);
    }
    if (r->buffer) bd12_buffer_destroy(r->buffer);
    if (r->image) bd12_image_destroy(r->image);
    if (r->heap) com_release(&r->heap->obj);
    for (uint32_t i = 0; i < r->tile_heap_count; ++i) com_release(&r->tile_heaps[i]->obj);
    free(r->tile_heaps);
    free(r);
}
static void resource_destroy(ComObj *o)
{
    BD12_DESCRIPTORS_WRITTEN();   /* descriptors naming it now resolve as null: cached sets are stale */
    com_defer(o->dev, resource_free, o);
}

static HR MS resource_query(ComObj *s, const uint8_t *r, void **o)
{ return com_obj_query(s, r, o, iid_resource, NULL); }

static HR MS resource_map(ComResource *r, uint32_t sub, const void *range,
                          void **data)
{
    (void)range;
    if (data) *data = NULL;
    if (!r->buffer || !r->buffer->cpu) {
        static int logs;
        if (logs++ < 16)
            fprintf(stderr, "[BD12] Map(subresource %u) failed: %s resource fmt=%u %llux%u\n",
                    sub, r->image ? "texture" : "no-cpu", r->dxgi_format,
                    (unsigned long long)r->width, r->height);
        return HR_E_FAIL;
    }
    if (data) *data = r->buffer->cpu;
    return HR_OK;
}
static void MS resource_unmap(ComResource *r, uint32_t sub, const void *range)
{ (void)r; (void)sub; (void)range; }
static void *MS resource_get_desc(ComResource *r, void *result)
{
    memcpy(result, r->desc, sizeof(r->desc));
    return result;
}
static uint64_t MS resource_get_va(ComResource *r)
{
    return r->buffer ? r->buffer->va : 0;
}
static HR MS resource_get_heap_props(ComResource *r, void *props,
                                     uint32_t *flags)
{
    if (props) memcpy(props, r->props, sizeof(r->props));
    if (flags) *flags = r->heap_flags;
    return HR_OK;
}
static HR MS resource_write_sub(ComResource *r, uint32_t sub, const void *box,
                                const void *src, uint32_t row_pitch,
                                uint32_t depth_pitch)
{
    static int logs;
    if (logs++ < 16)
        fprintf(stderr, "[BD12] WriteToSubresource(%u) fmt=%u %llux%u pitch=%u box=%p NOT IMPLEMENTED\n",
                sub, r->dxgi_format, (unsigned long long)r->width, r->height,
                row_pitch, box);
    (void)src; (void)depth_pitch;
    return HR_E_NOTIMPL;
}
static HR MS resource_read_sub(ComResource *r, void *dst, uint32_t row_pitch,
                               uint32_t depth_pitch, uint32_t sub, const void *box)
{
    static int logs;
    if (logs++ < 16)
        fprintf(stderr, "[BD12] ReadFromSubresource(%u) fmt=%u %llux%u NOT IMPLEMENTED\n",
                sub, r->dxgi_format, (unsigned long long)r->width, r->height);
    (void)dst; (void)row_pitch; (void)depth_pitch; (void)box;
    return HR_E_NOTIMPL;
}

static void *resource_vtable[15] = {
    [0] = resource_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device, [8] = resource_map,
    [9] = resource_unmap, [10] = resource_get_desc, [11] = resource_get_va,
    [12] = resource_write_sub, [13] = resource_read_sub, [14] = resource_get_heap_props,
};

static uint32_t full_mip_count(uint64_t w, uint32_t h, uint32_t d)
{
    uint64_t m = w > h ? w : h;
    if (d > m) m = d;
    uint32_t n = 1;
    while (m > 1) { m >>= 1; ++n; }
    return n;
}

/* D3D12_RESOURCE_DESC1 entry points (CreateCommittedResource2, CreatePlacedResource1, GetResourceAllocationInfo2,
 * GetCopyableFootprints1) mark the description they pass down: only a DESC1 carries SamplerFeedbackMipRegion (+52). */
static __thread const uint8_t *t_desc1;

static int is_feedback_format(uint32_t format) { return format == 189 || format == 190; }

/* Sampler-feedback maps (DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE 189 / MIP_REGION_USED_OPAQUE 190) are R64_UINT
 * images with one texel per mip region of the paired texture's top mip, as dxil-spirv's WriteSamplerFeedback lowering
 * expects: each texel holds 4 bits per mip level (self, +x, +y, +xy neighbour region touched) written with 64-bit
 * image atomics, and the low 4 bits of the image width/height are log2 of the mip region width/height (the shader
 * reads the region size from OpImageQuerySize). So the extent is the region grid rounded to 16 with those bits set. */
void bd12_feedback_active_extent(const ComResource *r, uint32_t mip, uint32_t *w, uint32_t *h)
{
    uint32_t tw = (uint32_t)(r->width >> mip), th = r->height >> mip;
    if (!tw) tw = 1;
    if (!th) th = 1;
    *w = (tw + r->feedback_region[0] - 1) / r->feedback_region[0];
    *h = (th + r->feedback_region[1] - 1) / r->feedback_region[1];
}
void bd12_feedback_padded_extent(const ComResource *r, uint32_t *w, uint32_t *h)
{
    uint32_t aw, ah;
    bd12_feedback_active_extent(r, 0, &aw, &ah);
    const uint32_t lw = (uint32_t)__builtin_ctz(r->feedback_region[0]), lh = (uint32_t)__builtin_ctz(r->feedback_region[1]);
    *w = (aw & ~15u) | lw;
    *h = (ah & ~15u) | lh;
    if (*w < aw) *w += 16;
    if (*h < ah) *h += 16;
}

static void resource_parse(ComResource *r, const uint8_t *desc)
{
    memcpy(r->desc, desc, sizeof(r->desc));
    r->dimension = rd32(desc);
    r->width = rd64(desc + 16);
    r->height = rd32(desc + 24);
    uint16_t depth, mips;
    memcpy(&depth, desc + 28, 2);
    memcpy(&mips, desc + 30, 2);
    r->depth_or_layers = depth ? depth : 1;
    r->mips = mips;
    r->dxgi_format = rd32(desc + 32);
    r->feedback_region[0] = r->feedback_region[1] = 0;
    if (is_feedback_format(r->dxgi_format) && t_desc1 == desc) {
        r->feedback_region[0] = rd32(desc + 52);
        r->feedback_region[1] = rd32(desc + 56);
        static unsigned logged;
        if (logged++ < 5) fprintf(stderr, "[BD12] sampler-feedback map (format %u) for a %llux%u texture, %ux%u regions\n",
                                  r->dxgi_format, (unsigned long long)rd64(desc + 16), rd32(desc + 24),
                                  r->feedback_region[0], r->feedback_region[1]);
    }
    r->flags = rd32(desc + 48);
    if (r->dimension != 1 && !r->mips) {
        r->mips = full_mip_count(r->width, r->height,
                                 r->dimension == 4 ? r->depth_or_layers : 1);
        /* GetDesc reports the levels the texture really has, never the 0 it was created with. FH6 sizes its per-mip
         * view lists from it, and 0 made that size negative ("vector too long" while loading the world). */
        mips = (uint16_t)r->mips;
        memcpy(r->desc + 30, &mips, 2);
    }
    if (!r->height) r->height = 1;
}

static int image_desc_from(const ComResource *r, BD12ImageDesc *d)
{
    memset(d, 0, sizeof(*d));
    d->type = r->dimension == 2 ? VK_IMAGE_TYPE_1D :
              r->dimension == 4 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    d->allow_depth_stencil = (r->flags & 2) != 0;
    if (is_feedback_format(r->dxgi_format)) {
        /* D3D12 rules: 2D, region a power of two of at least 4x4 and at most half the texture. */
        const uint32_t rw = r->feedback_region[0], rh = r->feedback_region[1];
        const BeerVulkanModern *m = beer_vulkan_modern();
        if (!m || !m->image_int64_atomics || r->dimension != 3 || rw < 4 || rh < 4 || (rw & (rw - 1)) ||
            (rh & (rh - 1)) || (uint64_t)rw * 2 > r->width || rh * 2 > r->height) {
            fprintf(stderr, "[BD12] sampler-feedback map rejected (region %ux%u, texture %llux%u, int64 image atomics %d)\n",
                    rw, rh, (unsigned long long)r->width, r->height, m ? m->image_int64_atomics : 0);
            return 0;
        }
        d->type = VK_IMAGE_TYPE_2D;
        d->format = VK_FORMAT_R64_UINT;
        bd12_feedback_padded_extent(r, &d->width, &d->height);
        d->depth_or_layers = r->depth_or_layers;
        d->mip_levels = 1;
        d->samples = 1;
        d->allow_uav = 1;
        return 1;
    }
    d->format = bd12_dxgi_resource_to_vk(r->dxgi_format, d->allow_depth_stencil);
    if (d->format == VK_FORMAT_UNDEFINED) {
        static uint64_t logged[4];          /* once per DXGI format below 256 */
        const uint32_t f = r->dxgi_format;
        if (f < 256 && !(__atomic_fetch_or(&logged[f / 64], 1ull << (f % 64), __ATOMIC_RELAXED) & (1ull << (f % 64))))
            fprintf(stderr, "[BD12] texture with DXGI format %u (%llux%u) is not supported; creation fails\n", f,
                    (unsigned long long)r->width, r->height);
        return 0;
    }
    switch (r->dxgi_format) {                 /* DXGI_FORMAT_*_TYPELESS */
    case 1: case 5: case 9: case 15: case 19: case 23: case 27: case 33: case 39: case 44: case 48: case 53: case 60:
    case 70: case 73: case 76: case 79: case 82: case 90: case 92: case 94: case 97: d->typeless = 1; break;
    default: break;
    }
    d->width = (uint32_t)r->width;
    d->height = r->height;
    d->depth_or_layers = r->depth_or_layers;
    d->mip_levels = r->mips;
    uint32_t samples = rd32(r->desc + 36);
    d->samples = samples ? samples : 1;
    d->allow_render_target = (r->flags & 1) != 0;
    d->allow_uav = (r->flags & 4) != 0;
    d->cube_compatible = r->dimension == 3 && !(d->samples > 1) &&
                         r->depth_or_layers >= 6 && r->width == r->height;
    return 1;
}

static void res_finish_planes(ComResource *r)
{
    r->planes = 1;
    if (r->image && (r->image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) &&
        (r->image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT))
        r->planes = 2;
}

static HR create_resource_impl(ComDevice *dev, ComHeap *heap, uint64_t heap_offset, const uint8_t *props,
                               uint32_t heap_flags, const uint8_t *desc, uint32_t state, const uint8_t *riid,
                               void **out);
/* Set while CreateReservedResource creates its resource: textures become sparse-residency images. */
static __thread int t_create_reserved;
static void MS dev_get_resource_tiling(ComDevice *self, ComResource *r, uint32_t *total_tiles, uint8_t *packed,
                                       uint32_t *tile_shape, uint32_t *subresource_count, uint32_t first,
                                       uint8_t *tilings);
static HR create_resource(ComDevice *dev, ComHeap *heap, uint64_t heap_offset,
                          const uint8_t *props, uint32_t heap_flags,
                          const uint8_t *desc, uint32_t state,
                          const uint8_t *riid, void **out)
{
    BD12_PROF_BEGIN();
    const HR hr = create_resource_impl(dev, heap, heap_offset, props, heap_flags, desc, state, riid, out);
    BD12_PROF_END(BD12_PROF_RESOURCE);
    return hr;
}
static HR create_resource_impl(ComDevice *dev, ComHeap *heap, uint64_t heap_offset, const uint8_t *props,
                               uint32_t heap_flags, const uint8_t *desc, uint32_t state, const uint8_t *riid,
                               void **out)
{
    if (!desc || !riid) return HR_E_INVALIDARG;
    if (out) *out = NULL;
    if (!com_iid_equal(riid, iid_resource) &&
        !com_iid_equal(riid, com_iid_iunknown))
        return HR_E_NOINTERFACE;
    ComResource *r = calloc(1, sizeof(*r));
    if (!r) return HR_E_OUTOFMEMORY;
    resource_parse(r, desc);
    if (r->dimension == 0 || !r->width) { free(r); return HR_E_INVALIDARG; }
    if (props) memcpy(r->props, props, sizeof(r->props));
    r->heap_flags = heap_flags;
    BD12HeapType type = heap ? heap->heap->type :
                        props ? heap_type_from_props(props) : BD12_HEAP_DEFAULT;
    if (r->dimension == 1) {
        if (heap) {
            r->buffer = bd12_buffer_create_placed(heap->heap, heap_offset,
                                                  r->width);
        } else {
            if (t_create_reserved) r->buffer = bd12_buffer_create_sparse(dev->bd, r->width);
            if (!r->buffer) r->buffer = bd12_buffer_create_committed(dev->bd, type, r->width);
        }
        if (!r->buffer) goto fail;
        if (state == 0x400000u) bd12_mon_retag_buffer(r->buffer, BD12_MON_RAYTRACING);   /* acceleration structure */
    } else {
        BD12ImageDesc image_desc;
        if (getenv("BEER_BD12_RES_LOG"))
            fprintf(stderr, "[BD12 RES] image dim=%u fmt=%u %llux%u mips=%u layers=%u\n",
                    r->dimension, r->dxgi_format, (unsigned long long)r->width,
                    r->height, r->mips, r->depth_or_layers);
        if (!image_desc_from(r, &image_desc)) {
            fprintf(stderr, "[BD12] unsupported resource format %u\n",
                    r->dxgi_format);
            goto fail;
        }
        if (heap) {
            r->image = bd12_image_create_placed(heap->heap, heap_offset,
                                                &image_desc, state);
        } else {
            if (t_create_reserved && (r->dimension == 3 || r->dimension == 4)) {
                /* The tile layout GetResourceTiling reports: standard shape, packed tail from packed[0]. */
                uint32_t shape[3], tiles = 0;
                uint8_t packed[12] = { 0 };
                bd12_standard_tile_shape(r, shape);
                dev_get_resource_tiling(dev, r, &tiles, packed, NULL, NULL, 0, NULL);
                r->image = bd12_image_create_sparse(dev->bd, &image_desc, state, shape, packed[0]);
            }
            if (!r->image) r->image = bd12_image_create_committed(dev->bd, &image_desc, state);
        }
        if (!r->image) goto fail;
        res_finish_planes(r);
    }
    if (heap) {
        r->heap = heap;
        com_add_ref(&heap->obj);
    }
    com_obj_init(&r->obj, COM_RESOURCE, resource_vtable, dev, resource_destroy);
    if (!out) {
        com_release(&r->obj);
        return HR_FALSE;
    }
    *out = r;
    return HR_OK;
fail:
    if (r->buffer) bd12_buffer_destroy(r->buffer);
    free(r);
    return HR_E_OUTOFMEMORY;
}

/* Descriptor heaps ----------------------------------------------------------- */

/* Recorded work reads the heap's mirror descriptor sets (and the pool they come from) until the GPU is done. */
static void desc_heap_free(ComDevice *dev, void *ptr)
{
    (void)dev;
    ComDescHeap *h = ptr;
    bd12_descriptor_heap_destroy(h->heap);
    free(h);
}
static void desc_heap_destroy(ComObj *o) { com_defer(o->dev, desc_heap_free, o); }
static HR MS desc_heap_query(ComObj *s, const uint8_t *r, void **o)
{ return com_obj_query(s, r, o, iid_descriptor_heap, NULL); }
static void *MS desc_heap_get_desc(ComDescHeap *h, void *result)
{
    memcpy(result, h->desc, sizeof(h->desc));
    return result;
}
static uint64_t *MS desc_heap_get_cpu(ComDescHeap *h, uint64_t *result)
{
    *result = (uint64_t)(uintptr_t)h->heap->descriptors;
    return result;
}
static uint64_t *MS desc_heap_get_gpu(ComDescHeap *h, uint64_t *result)
{
    *result = h->heap->gpu_base;
    return result;
}
static void *desc_heap_vtable[11] = {
    [0] = desc_heap_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device, [8] = desc_heap_get_desc,
    [9] = desc_heap_get_cpu, [10] = desc_heap_get_gpu,
};

/* Root signatures -------------------------------------------------------------- */

/* Lists that were recorded but not yet submitted (or still executing) refer to the signature's parameters. */
static void root_sig_free(ComDevice *dev, void *ptr)
{
    (void)dev;
    ComRootSig *r = ptr;
    bd12_root_signature_destroy(r->rs);
    free(r);
}
static void root_sig_destroy(ComObj *o) { com_defer(o->dev, root_sig_free, o); }
static HR MS root_sig_query(ComObj *s, const uint8_t *r, void **o)
{ return com_obj_query(s, r, o, iid_root_signature, NULL); }
static void *root_sig_vtable[8] = {
    [0] = root_sig_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device,
};

static VkSamplerCreateInfo sampler_from_desc(const uint8_t *d, int is_static);

/* Root signatures serialized by Microsoft's tools (dxc, D3D12SerializeRootSignature on Windows, or embedded in shader
 * bytecode) are DXBC containers with an RTS0 part. Precompiled middleware passes them straight to CreateRootSignature
 * (Intel XeSS does; refusing them made its pipelines throw and PBZ aborted). RTS0's ranges, root descriptors and static
 * samplers have the same layouts as the D3D12 structures the BEERRSIG blob stores, so the part is rewritten into a
 * BEERRSIG blob, offsets resolved; every offset and count is bounds-checked against the part. */
static uint8_t *rts0_to_beer_blob(const uint8_t *blob, size_t size, size_t *out_size)
{
    if (size < 32 || memcmp(blob, "DXBC", 4) != 0) return NULL;
    const uint32_t chunk_count = rd32(blob + 28);
    if (chunk_count > 4096 || 32 + (size_t)chunk_count * 4 > size) return NULL;
    const uint8_t *part = NULL;
    size_t part_size = 0;
    for (uint32_t i = 0; i < chunk_count && !part; ++i) {
        const size_t offset = rd32(blob + 32 + (size_t)i * 4);
        if (offset + 8 > size) continue;
        const size_t length = rd32(blob + offset + 4);
        if (!memcmp(blob + offset, "RTS0", 4) && length <= size - offset - 8) { part = blob + offset + 8; part_size = length; }
    }
    if (!part || part_size < 24) return NULL;
    const uint32_t version = rd32(part), param_count = rd32(part + 4), param_offset = rd32(part + 8);
    const uint32_t sampler_count = rd32(part + 12), sampler_offset = rd32(part + 16), flags = rd32(part + 20);
    if (version < 1 || version > 3 || param_count > BD12_MAX_ROOT_PARAMETERS || sampler_count > 4096) return NULL;
    if ((size_t)param_offset + (size_t)param_count * 12 > part_size) return NULL;
    const size_t range_size = version == 1 ? 20 : 24, descriptor_size = version == 1 ? 8 : 12;
    const size_t sampler_size = version >= 3 ? 56 : 52;
    if (sampler_count && (size_t)sampler_offset + (size_t)sampler_count * sampler_size > part_size) return NULL;
    /* Upper bound of the output: header, per parameter type/visibility/count, all ranges, samplers. */
    size_t capacity = 24 + (size_t)param_count * 24 + (size_t)sampler_count * sampler_size;
    for (uint32_t i = 0; i < param_count; ++i) {
        const uint8_t *header = part + param_offset + (size_t)i * 12;
        if (rd32(header) != 0) continue;
        const size_t payload = rd32(header + 8);
        if (payload + 8 > part_size) return NULL;
        const size_t ranges = rd32(part + payload);
        if (ranges > 65536) return NULL;
        capacity += ranges * range_size;
    }
    uint8_t *out = malloc(capacity), *w = out;
    if (!out) return NULL;
#define PUT32(v) do { const uint32_t value_ = (v); memcpy(w, &value_, 4); w += 4; } while (0)
    memcpy(w, "BEERRSIG", 8); w += 8;
    PUT32(version); PUT32(param_count); PUT32(sampler_count); PUT32(flags);
    for (uint32_t i = 0; i < param_count; ++i) {
        const uint8_t *header = part + param_offset + (size_t)i * 12;
        const uint32_t type = rd32(header), visibility = rd32(header + 4);
        const size_t payload = rd32(header + 8);
        PUT32(type); PUT32(visibility);
        if (type == 0) {
            const uint32_t ranges = rd32(part + payload);
            const size_t ranges_offset = rd32(part + payload + 4);
            if (ranges_offset + (size_t)ranges * range_size > part_size) goto fail;
            PUT32(ranges);
            memcpy(w, part + ranges_offset, (size_t)ranges * range_size);
            w += (size_t)ranges * range_size;
        } else if (type == 1) {
            if (payload + 12 > part_size) goto fail;
            memcpy(w, part + payload, 12); w += 12;
        } else if (type >= 2 && type <= 4) {
            if (payload + descriptor_size > part_size) goto fail;
            memcpy(w, part + payload, descriptor_size); w += descriptor_size;
        } else goto fail;
    }
    if (sampler_count) { memcpy(w, part + sampler_offset, (size_t)sampler_count * sampler_size); w += (size_t)sampler_count * sampler_size; }
#undef PUT32
    *out_size = (size_t)(w - out);
    return out;
fail:
    free(out);
    return NULL;
}

/* Parses the BEERRSIG blob written by the compat serializer. */
static HR create_root_signature(ComDevice *dev, const uint8_t *blob,
                                size_t size, const uint8_t *riid, void **out)
{
    if (!blob || size < 24 || !riid || !out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!com_iid_equal(riid, iid_root_signature) &&
        !com_iid_equal(riid, com_iid_iunknown))
        return HR_E_NOINTERFACE;
    if (!memcmp(blob, "DXBC", 4)) {                    /* a Microsoft-serialized root signature (RTS0 part) */
        size_t converted_size = 0;
        uint8_t *converted = rts0_to_beer_blob(blob, size, &converted_size);
        if (!converted) {
            fprintf(stderr, "[BD12] CreateRootSignature: DXBC blob (%zu bytes) without a usable RTS0 part\n", size);
            return HR_E_INVALIDARG;
        }
        const HR hr = create_root_signature(dev, converted, converted_size, riid, out);
        free(converted);
        return hr;
    }
    if (memcmp(blob, "BEERRSIG", 8) != 0) return HR_E_INVALIDARG;
    uint32_t version = rd32(blob + 8), param_count = rd32(blob + 12);
    uint32_t sampler_count = rd32(blob + 16);
    if (param_count > BD12_MAX_ROOT_PARAMETERS) return HR_E_INVALIDARG;
    size_t range_size = version == 1 ? 20 : 24;
    BD12RootParameter params[BD12_MAX_ROOT_PARAMETERS];
    memset(params, 0, sizeof(params));
    BD12StaticSampler *statics = NULL;
    size_t pos = 24;
    HR hr = HR_E_INVALIDARG;
    for (uint32_t i = 0; i < param_count; ++i) {
        if (pos + 8 > size) goto done;
        uint32_t type = rd32(blob + pos), vis = rd32(blob + pos + 4);
        pos += 8;
        BD12RootParameter *p = &params[i];
        p->visibility = vis;
        if (type == 0) {
            if (pos + 4 > size) goto done;
            uint32_t n = rd32(blob + pos);
            pos += 4;
            if (n > 65536 || pos + (size_t)n * range_size > size) goto done;
            p->type = BD12_ROOT_TABLE;
            p->ranges = calloc(n ? n : 1, sizeof(BD12DescriptorRange));
            if (!p->ranges) { hr = HR_E_OUTOFMEMORY; goto done; }
            p->range_count = n;
            for (uint32_t k = 0; k < n; ++k) {
                const uint8_t *rg = blob + pos + (size_t)k * range_size;
                p->ranges[k] = (BD12DescriptorRange){
                    .type = rd32(rg), .count = rd32(rg + 4),
                    .base_register = rd32(rg + 8), .space = rd32(rg + 12),
                    .offset = version == 1 ? rd32(rg + 16) : rd32(rg + 20) };
            }
            pos += (size_t)n * range_size;
        } else if (type == 1) {
            if (pos + 12 > size) goto done;
            p->type = BD12_ROOT_CONSTANTS;
            p->shader_register = rd32(blob + pos);
            p->space = rd32(blob + pos + 4);
            p->dword_count = rd32(blob + pos + 8);
            pos += 12;
        } else if (type >= 2 && type <= 4) {
            size_t n = version == 1 ? 8 : 12;
            if (pos + n > size) goto done;
            p->type = type;  /* CBV=2, SRV=3, UAV=4 match BD12 */
            p->shader_register = rd32(blob + pos);
            p->space = rd32(blob + pos + 4);
            pos += n;
        } else {
            goto done;
        }
    }
    size_t sampler_size = version >= 3 ? 56 : 52;
    if (pos + (size_t)sampler_count * sampler_size > size) goto done;
    ComRootSig *r = calloc(1, sizeof(*r));
    if (!r) { hr = HR_E_OUTOFMEMORY; goto done; }
    r->rs = bd12_root_signature_create(dev->bd, params, param_count);
    if (!r->rs) { free(r); hr = HR_E_FAIL; goto done; }
    if (sampler_count) {
        statics = calloc(sampler_count, sizeof(*statics));
        if (!statics) { bd12_root_signature_destroy(r->rs); free(r);
                        hr = HR_E_OUTOFMEMORY; goto done; }
        for (uint32_t i = 0; i < sampler_count; ++i) {
            const uint8_t *s = blob + pos + (size_t)i * sampler_size;
            statics[i].reg = rd32(s + 40);
            statics[i].space = rd32(s + 44);
            statics[i].info = sampler_from_desc(s, 1);
        }
        bd12_root_signature_set_static_samplers(r->rs, statics, sampler_count);
    }
    com_obj_init(&r->obj, COM_ROOT_SIG, root_sig_vtable, dev, root_sig_destroy);
    *out = r;
    hr = HR_OK;
done:
    for (uint32_t i = 0; i < param_count; ++i) free(params[i].ranges);
    free(statics);
    return hr;
}

/* Command signatures ----------------------------------------------------------- */

static void signature_free(ComDevice *dev, void *ptr) { (void)dev; free(ptr); }
static void signature_destroy(ComObj *o) { com_defer(o->dev, signature_free, o); }
static HR MS signature_query(ComObj *s, const uint8_t *r, void **o)
{ return com_obj_query(s, r, o, iid_command_signature, NULL); }
static void *signature_vtable[8] = {
    [0] = signature_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device,
};

/* Query heaps (timestamps and occlusion are not modelled yet) -------------------- */

static void query_heap_free(ComDevice *dev, void *ptr)
{
    ComQueryHeap *h = ptr;
    if (h->pool)
        dev->bd->vk.DestroyQueryPool(dev->bd->device, h->pool, NULL);
    free(h->written);
    free(h);
}
/* The GPU may still be writing the pool: release it on the retire timeline. */
static void query_heap_destroy(ComObj *o) { com_defer(o->dev, query_heap_free, o); }
static HR MS query_heap_query(ComObj *s, const uint8_t *r, void **o)
{ return com_obj_query(s, r, o, iid_query_heap, NULL); }
static void *query_heap_vtable[8] = {
    [0] = query_heap_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = com_obj_get_device,
};

/* Samplers ------------------------------------------------------------------------ */

static VkSamplerAddressMode address_mode(uint32_t m)
{
    switch (m) {
    case 2: case 5: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static const VkSamplerReductionModeCreateInfo k_reduction_min = {
    .sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO,
    .reductionMode = VK_SAMPLER_REDUCTION_MODE_MIN
};
static const VkSamplerReductionModeCreateInfo k_reduction_max = {
    .sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO,
    .reductionMode = VK_SAMPLER_REDUCTION_MODE_MAX
};

static VkSamplerCreateInfo sampler_from_desc(const uint8_t *d, int is_static)
{
    uint32_t filter = rd32(d);
    /* D3D12_FILTER bits 7-8 are the reduction type: 1 comparison, 2 minimum,
     * 3 maximum. Only the comparison type enables depth comparison. */
    const uint32_t reduction = (filter >> 7) & 3u;
    VkSamplerCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (filter & 4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = (filter & 16) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = (filter & 1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR :
                                     VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = address_mode(rd32(d + 4)),
        .addressModeV = address_mode(rd32(d + 8)),
        .addressModeW = address_mode(rd32(d + 12)),
        .mipLodBias = rdf(d + 16),
        .anisotropyEnable = (filter & 0x40) != 0,
        .maxAnisotropy = (float)rd32(d + 20),
        .compareEnable = reduction == 1,
        .pNext = reduction == 2 ? &k_reduction_min :
                 reduction == 3 ? &k_reduction_max : NULL,
        .compareOp = (VkCompareOp)(rd32(d + 24) ? rd32(d + 24) - 1 : 0),
    };
    if (info.maxAnisotropy < 1.0f) info.maxAnisotropy = 1.0f;
    if (info.maxAnisotropy > 16.0f) info.maxAnisotropy = 16.0f;
    if (is_static) {
        uint32_t color = rd32(d + 28);
        info.minLod = rdf(d + 32);
        info.maxLod = rdf(d + 36);
        info.borderColor = color == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE :
                           color == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK :
                                        VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    } else {
        float c[4] = { rdf(d + 28), rdf(d + 32), rdf(d + 36), rdf(d + 40) };
        info.minLod = rdf(d + 44);
        info.maxLod = rdf(d + 48);
        info.borderColor = (c[0] > 0.5f) ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE :
                           (c[3] > 0.5f) ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK :
                                           VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (info.maxLod > 1000.0f) info.maxLod = VK_LOD_CLAMP_NONE;
    return info;
}

/* Device --------------------------------------------------------------------------- */

#define DEVICE_FROM(self) ((ComDevice *)(self))

static HR MS dev_query(ComDevice *self, const uint8_t *riid, void **out)
{
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!riid || (!com_iid_equal(riid, com_iid_iunknown) &&
                  !com_iid_equal(riid, iid_device) &&
                  !com_iid_equal(riid, iid_device1) &&
                  !com_iid_equal(riid, iid_device2) &&
                  !com_iid_equal(riid, iid_device_downlevel) &&
                  /* Device3-9: the ray tracing entry points check rt_enabled themselves; Device8's RESOURCE_DESC1
                   * methods are what current engines create every resource with. */
                  !com_iid_equal(riid, iid_device3) && !com_iid_equal(riid, iid_device4) &&
                  !com_iid_equal(riid, iid_device5) && !com_iid_equal(riid, iid_device6) &&
                  !com_iid_equal(riid, iid_device7) && !com_iid_equal(riid, iid_device8) &&
                  !com_iid_equal(riid, iid_device9) && !com_iid_equal(riid, iid_device10))) {
        static unsigned logged;
        if (riid && logged++ < 32)
            fprintf(stderr, "[BD12] ID3D12Device::QueryInterface %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
                            "%02x%02x%02x%02x%02x%02x -> E_NOINTERFACE (caller %p)\n",
                    riid[3], riid[2], riid[1], riid[0], riid[5], riid[4], riid[7], riid[6], riid[8], riid[9],
                    riid[10], riid[11], riid[12], riid[13], riid[14], riid[15], __builtin_return_address(0));
        return HR_E_NOINTERFACE;
    }
    com_add_ref(&self->obj);
    *out = self;
    return HR_OK;
}
static uint32_t MS dev_add_ref(ComDevice *self)
{
    return __atomic_add_fetch(&self->obj.refs, 1, __ATOMIC_RELAXED);
}
static uint32_t MS dev_release(ComDevice *self)
{
    /* The device is a process-wide singleton and is never destroyed. */
    uint32_t cur = __atomic_load_n(&self->obj.refs, __ATOMIC_RELAXED);
    while (cur > 1 && !__atomic_compare_exchange_n(&self->obj.refs, &cur,
                                                   cur - 1, 0, __ATOMIC_RELAXED,
                                                   __ATOMIC_RELAXED)) {}
    return cur > 1 ? cur - 1 : 1;
}
static uint32_t MS dev_node_count(ComDevice *self) { (void)self; return 1; }

static HR MS dev_create_queue(ComDevice *self, const uint32_t *desc,
                              const uint8_t *riid, void **out)
{
    (void)riid;
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    ComQueue *q = calloc(1, sizeof(*q));
    if (!q) return HR_E_OUTOFMEMORY;
    com_obj_init(&q->obj, COM_QUEUE, queue_vtable, self, queue_destroy);
    pthread_mutex_init(&q->batch_lock, NULL);
    q->downlevel.vtable = downlevel_vtable;
    if (desc) memcpy(q->desc, desc, sizeof(q->desc));
    /* D3D12_COMMAND_LIST_TYPE: 0 DIRECT, 2 COMPUTE, 3 COPY. Each type gets its own Vulkan queue when there are
     * enough lanes, so async compute and copies run beside graphics as on Windows. Queues of one type share a
     * lane (their work stays ordered, which D3D12 allows). */
    const uint32_t type = desc ? desc[0] : 0;
    q->lane = 0;
    if (type == 2 && self->lane_count > 1) q->lane = 1;
    else if (type == 3 && self->lane_count > 2) q->lane = 2;
    else if (type == 3 && self->lane_count > 1) q->lane = 1;
    {   /* BEER_BD12_MQ_LANES=<compute>,<copy>: which Vulkan queue each type uses (diagnostic, multi-queue only) */
        const char *v = getenv("BEER_BD12_MQ_LANES");
        unsigned c = 0, p = 0;
        if (v && sscanf(v, "%u,%u", &c, &p) == 2) {
            if (type == 2) q->lane = c < self->lane_count ? c : 0;
            else if (type == 3) q->lane = p < self->lane_count ? p : 0;
        }
    }
    /* Lane 1 on the compute-only family takes compute lists only, lane 2 on the copy family copy lists only, always:
     * their command pools belong to that family (bd12_cmd_allocator_create_for). */
    for (uint32_t lane = 1; lane < 3 && lane < self->lane_count; ++lane) {
        if ((lane == 1 ? self->bd->compute_family : self->bd->copy_family) == self->bd->queue_family) continue;
        if (type == lane + 1) q->lane = lane;
        else if (q->lane == lane) q->lane = 0;
    }
    fprintf(stderr, "[BD12] CreateCommandQueue type=%u priority=%u flags=0x%x -> Vulkan queue %u\n", type,
            desc ? desc[1] : 0, desc ? desc[2] : 0, q->lane);
    *out = q;
    return HR_OK;
}

static HR MS dev_create_allocator(ComDevice *self, uint32_t type,
                                  const uint8_t *riid, void **out)
{
    return com_create_allocator(self, type, riid, out);
}
static HR MS dev_create_graphics_pso(ComDevice *self, const void *desc,
                                     const uint8_t *riid, void **out)
{
    return com_create_pso(self, desc, 0, riid, out);
}
static HR MS dev_create_compute_pso(ComDevice *self, const void *desc,
                                    const uint8_t *riid, void **out)
{
    return com_create_pso(self, desc, 1, riid, out);
}
static HR MS dev_create_pso(ComDevice *self, const void *stream_desc,
                            const uint8_t *riid, void **out)
{
    return com_create_pso(self, stream_desc, 2, riid, out);
}
static HR MS dev_create_list(ComDevice *self, uint32_t node, uint32_t type,
                             ComObj *allocator, ComObj *pso,
                             const uint8_t *riid, void **out)
{
    (void)node;
    return com_create_list(self, type, allocator, pso, riid, out);
}

/* BEER_FAKE_CAPS (graphics/beer_fake_caps.h): every feature Beer can turn into a no-op is reported supported.
 * Returns 1 with *hr set when it answered; other features (architecture, format info, ...) keep the real
 * answer. Feature numbers are D3D12_FEATURE values. */
static int fake_feature(ComDevice *self, uint32_t feature, void *data, uint32_t size, HR *hr)
{
    uint32_t *f = data;
    *hr = HR_OK;
#define FILL(min_size, ...) do { if (size < (min_size)) { *hr = HR_E_INVALIDARG; return 1; } \
        const uint32_t v_[] = { __VA_ARGS__ }; memset(data, 0, size); memcpy(data, v_, sizeof(v_)); return 1; } while (0)
    switch (feature) {
    case 0:  /* OPTIONS: fp64, logic op, min precision 10/16, tiled tier 4, binding tier 3, stencil ref, typed UAV
              * loads, ROVs, conservative raster tier 3, 40-bit VA, 64KB swizzle, -, cross-adapter row major,
              * VP/RT index from any shader, resource heap tier 2 */
        FILL(60, 1, 1, 3, 4, 3, 1, 1, 1, 3, 40, 1, 0, 1, 1, 2);
    case 2:  /* FEATURE_LEVELS: the highest requested, up to 12_2 */
        if (size >= 24) {
            uint8_t *d = data;
            const uint32_t count = *(uint32_t *)d;
            const uint32_t *requested = *(const uint32_t **)(d + 8);
            uint32_t best = 0;
            for (uint32_t i = 0; requested && i < count; ++i)
                if (requested[i] <= 0xc200u && requested[i] > best) best = requested[i];
            *(uint32_t *)(d + 16) = best;
            *hr = best ? HR_OK : HR_E_INVALIDARG;
            return 1;
        }
        *hr = HR_E_INVALIDARG;
        return 1;
    case 3:  /* FORMAT_SUPPORT: every Support1/Support2 bit */
        if (size < 12) { *hr = HR_E_INVALIDARG; return 1; }
        f[1] = 0xffffffffu;
        f[2] = 0x7fffu;
        return 1;
    case 4:  /* MULTISAMPLE_QUALITY_LEVELS: one quality level at any sample count */
        if (size < 16) { *hr = HR_E_INVALIDARG; return 1; }
        f[3] = 1;
        return 1;
    case 7:  /* SHADER_MODEL: whatever was asked (the highest the caller knows) */
        if (size < 4) { *hr = HR_E_INVALIDARG; return 1; }
        return 1;
    case 8:  /* OPTIONS1: wave ops, lane counts, expanded compute states, int64 */
        FILL(24, 1, self->bd->wave_lane_min ? self->bd->wave_lane_min : 32,
             self->bd->wave_lane_max ? self->bd->wave_lane_max : 32, 0x2800, 1, 1);
    case 12: /* ROOT_SIGNATURE: up to 1.2 */
        if (size < 4) { *hr = HR_E_INVALIDARG; return 1; }
        if (f[0] > 3) f[0] = 3;
        if (!f[0]) *hr = HR_E_INVALIDARG;
        return 1;
    case 18: FILL(8, 1, 2);                         /* OPTIONS2: depth bounds, sample positions tier 2 */
    case 19: FILL(4, 0x1u | 0x4u | 0x8u);           /* SHADER_CACHE: single PSO, automatic in-process and disk */
    case 20:                                        /* COMMAND_QUEUE_PRIORITY: every priority */
        if (size < 12) { *hr = HR_E_INVALIDARG; return 1; }
        f[2] = 1;
        return 1;
    case 21: FILL(20, 1, 1, 7, 3, 1);               /* OPTIONS3: copy timestamps, casting, WriteBufferImmediate, view
                                                     * instancing tier 3, barycentrics */
    case 23: FILL(12, 1, 2, 1);                     /* OPTIONS4: 64KB MSAA, shared tier 2, 16-bit ops */
    case 27: FILL(12, 1, 2, 11);                    /* OPTIONS5: SRV-only tiled tier 3, render passes tier 2, DXR 1.1 */
    case 28: FILL(8, 1, 2);                         /* DISPLAYABLE */
    case 30: FILL(20, 1, 1, 2, 16, 1);              /* OPTIONS6: VRS tier 2, 16px tiles, background processing */
    case 32:                                        /* OPTIONS7: mesh shader tier 1, sampler feedback 1.0 */
        /* BEER_FAKE_OPTIONS7=mesh|feedback: only that half (diagnostic: which one a game's path depends on). */
        {
            const char *half = getenv("BEER_FAKE_OPTIONS7");
            if (half && !strcmp(half, "mesh")) FILL(8, 10, 0);
            /* feedback: fake sampler feedback beside the real mesh-shader tier (0 when mesh shaders are off). */
            if (half && !strcmp(half, "feedback"))
                FILL(8, self->bd->CmdDrawMeshTasksEXT ? (uint32_t)self->bd->modern->mesh_shader_tier : 0u, 100);
        }
        FILL(8, 10, 100);
    case 36: FILL(4, 1);                            /* OPTIONS8: unaligned block textures */
    case 37: FILL(24, 1, 1, 1, 1, 1, 10);           /* OPTIONS9: mesh stats/RT index, int64 atomics, WaveMMA tier 1 */
    case 39: FILL(8, 1, 1);                         /* OPTIONS10: VRS sum combiner, per-primitive rate in MS */
    case 40: FILL(4, 1);                            /* OPTIONS11: int64 atomics on descriptor-heap resources */
    case 41:                                        /* OPTIONS12: culled-primitive stats; no enhanced barriers or
                                                     * relaxed casting (they need ID3D12Device10 / List7) */
        /* BEER_FAKE_OPTIONS12=barriers: claim enhanced barriers (diagnostic: whether a game's support check needs
         * them; BD12 has no ID3D12GraphicsCommandList7::Barrier, so rendering with it is not expected to work). */
        if (getenv("BEER_FAKE_OPTIONS12")) FILL(12, 1, 1, 1);
        FILL(12, 1, 1, 0);
    case 42: FILL(24, 1, 1, 1, 1, 1, 1);            /* OPTIONS13 */
    case 43: FILL(12, 1, 1, 1);                     /* OPTIONS14 */
    case 44: FILL(8, 1, 1);                         /* OPTIONS15: triangle fans, dynamic strip cut */
    case 45:                                        /* OPTIONS16: dynamic depth bias; no GPU upload heaps */
        if (getenv("BEER_FAKE_OPTIONS16")) FILL(8, 1, 1);   /* diagnostic: claim GPU upload heaps */
        FILL(8, 1, 0);
    default: return 0;
    }
#undef FILL
}

/* BEER_D3D12_SHADER_MODEL=5.1|6.0..6.6 caps the shader model reported to games (the manager's D3D12 option).
 * Shader model 6 shaders run through dxil-spirv and, when they index the descriptor heap directly, need the
 * bindless heap mirror; 5.1 keeps a title on its DXBC shaders. Unset: the highest BD12 supports. */
static uint32_t shader_model_limit(uint32_t highest)
{
    const char *value = getenv("BEER_D3D12_SHADER_MODEL");
    unsigned major = 0, minor = 0;
    if (!value || sscanf(value, "%u.%u", &major, &minor) != 2 || major < 5 || major > 6 || minor > 9) return highest;
    const uint32_t limit = (major << 4) | minor;
    return limit < highest ? limit : highest;
}

static HR dev_check_feature_impl(ComDevice *self, uint32_t feature, void *data, uint32_t size);

/* D3D12_SAMPLER_FEEDBACK_TIER_0_9 (90) when feedback maps can be backed: R64_UINT storage images with 64-bit image
 * atomics (dxil-spirv's WriteSamplerFeedback lowering) and 64-bit shader integers. Tier 1.0 additionally requires
 * exact behaviour for every sampler mode, which a software implementation does not give (as in vkd3d-proton). */
static uint32_t sampler_feedback_tier(void)
{
    const BeerVulkanModern *m = beer_vulkan_modern();
    const VkPhysicalDeviceFeatures *f = beer_vulkan_enabled_features();
    return m && m->image_int64_atomics && f && f->shaderInt64 ? 90u : 0u;
}

/* DXR 1.1 is offered wherever the device has the Vulkan ray tracing extensions (rt_enabled); BEER_DXR=0 hides it.
 * BEER_DXR_PROBE=1 additionally logs what the application asks for. */
static int dxr_offered(ComDevice *self)
{
    static int env = -1;
    if (env < 0) {
        const char *e = getenv("BEER_DXR");
        env = !(e && strcmp(e, "0") == 0) || getenv("BEER_DXR_PROBE") != NULL;
    }
    return self->bd->rt_enabled && env;
}

/* Feature level 12_2 (DirectX 12 Ultimate) needs DXR 1.1, VRS tier 2, mesh shader tier 1, sampler feedback 0.9 and
 * shader model 6.5, each actually supported here: DXR only when it is offered (dxr_offered). */
static int dx12_ultimate(ComDevice *self)
{
    const BeerVulkanModern *m = self->bd->modern;
    return m && dxr_offered(self) && m->vrs_tier >= 2 && self->bd->CmdDrawMeshTasksEXT &&
           m->mesh_shader_tier >= 10 && sampler_feedback_tier() >= 90 && beer_d3d12_dxil_available() &&
           shader_model_limit(0x66) >= 0x65;
}

/* BEER_FEATURE_LOG=1: every CheckFeatureSupport with the words the caller passed in and the words returned. */
static HR MS dev_check_feature(ComDevice *self, uint32_t feature, void *data, uint32_t size)
{
    static int log = -1;
    if (log < 0) log = getenv("BEER_FEATURE_LOG") != NULL;
    uint32_t in[16] = { 0 };
    const uint32_t words = data ? (size / 4 < 16 ? size / 4 : 16) : 0;
    if (log && words) memcpy(in, data, words * 4);
    const HR hr = dev_check_feature_impl(self, feature, data, size);
    if (log) {
        char text[512];
        int n = snprintf(text, sizeof(text), "[FEATURE] %u size=%u hr=0x%x in:", feature, size, (unsigned)hr);
        for (uint32_t i = 0; i < words && n < (int)sizeof(text) - 12; ++i) n += snprintf(text + n, sizeof(text) - n, " %x", in[i]);
        n += snprintf(text + n, sizeof(text) - n, " out:");
        for (uint32_t i = 0; i < words && n < (int)sizeof(text) - 12; ++i)
            n += snprintf(text + n, sizeof(text) - n, " %x", ((const uint32_t *)data)[i]);
        fprintf(stderr, "%s\n", text);
    }
    return hr;
}

/* Pipeline libraries and shader caches are offered unless BEER_D3D12_PIPELINE_LIBRARY=0. */
int bd12_pipeline_library_enabled(void)
{
    static int value = -1;
    if (value < 0) {
        const char *library = getenv("BEER_D3D12_PIPELINE_LIBRARY");
        value = !(library && !strcmp(library, "0"));
    }
    return value;
}

static HR dev_check_feature_impl(ComDevice *self, uint32_t feature, void *data, uint32_t size)
{
    (void)self;
    if (!data || !size) return HR_E_INVALIDARG;
    /* BEER_FAKE_FEATURES=0,21,32: the BEER_FAKE_CAPS answer for these features only (diagnostic bisection). */
    const char *only = getenv("BEER_FAKE_FEATURES");
    int fake_this = beer_fake_caps();
    if (only && *only) {
        fake_this = 0;
        for (const char *p = only; *p; ) {
            char *end;
            const unsigned long v = strtoul(p, &end, 10);
            if (end == p) break;
            if (v == feature) fake_this = 1;
            p = *end ? end + 1 : end;
        }
    }
    if (fake_this) {
        HR hr;
        if (fake_feature(self, feature, data, size, &hr)) return hr;
    }
    { static unsigned seen_mask; if (feature < 32 && !(seen_mask & (1u << feature))) { seen_mask |= 1u << feature; fprintf(stderr, "[BD12] CheckFeatureSupport feature=%u size=%u\n", feature, size); } }
    /* The answers describe what BD12 really does on this Vulkan device. A driver never reports shader model 0,
     * resource binding tier 0 or root signature version 0; games read those as an unsupported GPU. */
    const VkPhysicalDeviceFeatures *vk_features = beer_vulkan_enabled_features();
    const int dxil = beer_d3d12_dxil_available();      /* shader model 6 shaders translate through dxil-spirv */
    const int bindless = self->bd->modern && self->bd->modern->descriptor_indexing;
    if (feature == 0 && size >= 60 && !getenv("BEER_DXR_FEATURES")) {   /* OPTIONS */
        uint32_t *f = data;
        memset(data, 0, size);
        f[0] = vk_features && vk_features->shaderFloat64;          /* DoublePrecisionFloatShaderOps */
        f[1] = vk_features && vk_features->logicOp;                /* OutputMergerLogicOp */
        /* TiledResourcesTier 2, the level of D3D12 hardware generally. Reserved resources are fully resident
         * (dev_create_reserved) and GetResourceTiling reports the standard tile layout. Tier 0 is not a safe
         * "unsupported": RE9 then takes a path that never builds a map its job threads look up and crashes. */
        f[3] = 2;
        f[4] = bindless ? 3 : 1;                                   /* ResourceBindingTier: heap-indexed tables */
        f[6] = vk_features && vk_features->shaderStorageImageReadWithoutFormat;   /* TypedUAVLoadAdditionalFormats */
        f[9] = 40;                                                 /* MaxGPUVirtualAddressBitsPerResource */
        f[14] = 2;                                                 /* ResourceHeapTier: buffers and textures mix */
        return HR_OK;
    }
    if ((feature == 1 && size >= 16) || (feature == 16 && size >= 20)) {   /* ARCHITECTURE(1): a discrete GPU */
        uint32_t *f = data;
        f[1] = f[2] = f[3] = 0;                                    /* not tile-based, not UMA */
        if (feature == 16) f[4] = 1;                               /* IsolatedMMU */
        return HR_OK;
    }
    if (feature == 7 && size >= 4 && !getenv("BEER_DXR_PROBE_SM")) {   /* SHADER_MODEL: highest supported <= asked */
        uint32_t *f = data;
        const uint32_t highest = shader_model_limit(dxil ? 0x66 : 0x51);
        if (f[0] > highest) f[0] = highest;
        return HR_OK;
    }
    if (feature == 12 && size >= 4 && !getenv("BEER_DXR_FEATURES")) {   /* ROOT_SIGNATURE: 1.0, 1.1 and 1.2 parse */
        uint32_t *f = data;
        if (f[0] > 3) f[0] = 3;
        if (!f[0]) return HR_E_INVALIDARG;
        return HR_OK;
    }
    if (feature == 18 && size >= 8) {                              /* OPTIONS2 */
        memset(data, 0, size);
        ((uint32_t *)data)[0] = bd12_depth_bounds_enabled();       /* DepthBoundsTestSupported */
        return HR_OK;
    }
    if (feature == 21 && size >= 20) {                             /* OPTIONS3 */
        uint32_t *f = data;
        memset(data, 0, size);
        /* BD12 creates textures with VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT and
         * resolves typed RTV/SRV/UAV views through the Vulkan-compatible
         * format class.  This is the D3D12 fully-typed casting contract.
         * Keep view instancing, barycentrics and WriteBufferImmediate disabled
         * until their command-list behavior is implemented. */
        f[1] = 1;                                                  /* CastingFullyTypedFormatSupported */
        /* BarycentricsSupported: SV_Barycentrics through VK_KHR_fragment_shader_barycentric. RE9 builds its meshlet
         * LOD feedback only with it; without, its streamed mesh-shader geometry (floors, walls) never loaded. */
        f[4] = dxil && self->bd->modern && self->bd->modern->barycentrics;
        return HR_OK;
    }
    if (feature == 23 && size >= 12 && !(self->bd->rt_enabled && getenv("BEER_DXR_FEATURES"))) {   /* OPTIONS4 */
        uint32_t *f = data;
        memset(data, 0, size);
        f[2] = dxil && self->bd->modern && self->bd->modern->native_16bit;   /* Native16BitShaderOpsSupported */
        return HR_OK;
    }
    if (feature == 37 && size >= 24) {                             /* OPTIONS9 */
        uint32_t *f = data;
        memset(data, 0, size);
        f[3] = dxil && self->bd->modern && self->bd->modern->shared_int64_atomics;   /* AtomicInt64OnGroupShared */
        /* AtomicInt64OnTypedResourceSupported: SM 6.6 64-bit atomics on R32G32_UINT/SINT UAVs, which dxil-spirv
         * declares as R64ui storage images (VK_EXT_shader_image_atomic_int64; textures are MUTABLE_FORMAT, so the
         * R64 alias is allowed). Like vkd3d-proton, only offered together with descriptor-heap (buffer) 64-bit
         * atomics. UE5 treats its absence as "SM6 atomic64 not supported": PBZ refused to start (SM6-DRV). */
        f[2] = dxil && self->bd->modern && self->bd->modern->image_int64_atomics && self->bd->modern->buffer_int64_atomics;
        return HR_OK;
    }
    if (feature == 40 && size >= 4) {                              /* OPTIONS11 */
        uint32_t *f = data;
        memset(data, 0, size);
        f[0] = dxil && self->bd->modern && self->bd->modern->buffer_int64_atomics;   /* AtomicInt64OnDescriptorHeapResource */
        return HR_OK;
    }
    if (feature == 20 && size >= 12) {                             /* COMMAND_QUEUE_PRIORITY: normal and high */
        uint32_t *f = data;
        f[2] = f[1] == 0 || f[1] == 100;
        return HR_OK;
    }
    /* DXR 1.1 (OPTIONS5) where it is offered; see dxr_offered. */
    if (dxr_offered(self)) {
        if (feature == 27 && size >= 12) {          /* OPTIONS5 */
            memset(data, 0, size);
            ((uint32_t *)data)[2] = 11;             /* RAYTRACING_TIER_1_1 */
            return HR_OK;
        }
        if (getenv("BEER_DXR_FEATURES")) {
            /* Report what the GPU really supports, so a game picks its full ray tracing paths. */
            uint32_t *f = data;
            if (feature == 0 && size >= 60) {              /* OPTIONS */
                memset(data, 0, size);
                f[0] = 1; f[2] = 0; f[3] = 3; f[4] = 3; f[5] = 1; f[6] = 1; f[7] = 1; f[8] = 3; f[9] = 40; f[14] = 2;
                return HR_OK;
            }
            if (feature == 8 && size >= 24) {              /* OPTIONS1: wave ops, 64-bit integers */
                memset(data, 0, size);
                f[0] = 1; f[1] = 32; f[2] = 32; f[3] = 0x2800; f[4] = 1; f[5] = 1;
                return HR_OK;
            }
            if (feature == 12 && size >= 4) { f[0] = 2; return HR_OK; }   /* ROOT_SIGNATURE: 1.1 */
            if (feature == 18 && size >= 8) { memset(data, 0, size); f[0] = 1; return HR_OK; }   /* OPTIONS2 */
            if (feature == 21 && size >= 20) {             /* OPTIONS3 */
                memset(data, 0, size);
                f[0] = 1; f[1] = 1; f[2] = 0xf; f[3] = 1; f[4] = 1;
                return HR_OK;
            }
        }
        if (feature == 7 && size >= 4 && getenv("BEER_DXR_PROBE_SM")) {
            *(uint32_t *)data = (uint32_t)strtoul(getenv("BEER_DXR_PROBE_SM"), NULL, 16);
            return HR_OK;                           /* SHADER_MODEL, e.g. 66 */
        }
    }
    if (feature == 8 && size >= 24) {
        /* OPTIONS1. Wave intrinsics exist only in shader model 6, where dxil-spirv maps them to subgroup
         * operations. TotalLaneCount is derived from the GPU's core counts (bd12_device_create). */
        uint32_t *f = data;
        memset(data, 0, size);
        f[0] = dxil;                                               /* WaveOps */
        f[4] = 1;                                                  /* ExpandedComputeResourceStates */
        f[5] = vk_features && vk_features->shaderInt64;            /* Int64ShaderOps */
        f[1] = self->bd->wave_lane_min;
        f[2] = self->bd->wave_lane_max;
        f[3] = self->bd->total_lane_count ? self->bd->total_lane_count : self->bd->wave_lane_max;
        return HR_OK;
    }
    switch (feature) {
    case 2:                                         /* FEATURE_LEVELS: the highest requested level up to 12_1, or
                                                     * 12_2 when every DirectX 12 Ultimate part is real */
        if (size >= 24) {
            uint8_t *d = data;
            const uint32_t count = *(uint32_t *)d;
            const uint32_t *requested = *(const uint32_t **)(d + 8);
            const uint32_t top = dx12_ultimate(self) ? 0xc200u : 0xc100u;
            uint32_t best = 0;
            for (uint32_t i = 0; requested && i < count; ++i)
                if (requested[i] <= top && requested[i] > best) best = requested[i];
            *(uint32_t *)(d + 16) = best;
            return best ? HR_OK : HR_E_INVALIDARG;
        }
        return HR_E_INVALIDARG;
    case 3:                                         /* FORMAT_SUPPORT: from the Vulkan format's features */
        if (size >= 12) {
            uint32_t *f = data;
            const uint32_t format = f[0];
            f[1] = f[2] = 0;
            const VkFormat vk = bd12_dxgi_to_vk(format);
            if (vk == VK_FORMAT_UNDEFINED || !self->bd->get_format_properties) {
                if (getenv("BEER_BD12_FORMAT_LOG")) fprintf(stderr, "[BD12] FORMAT_SUPPORT %u -> unknown format\n", format);
                return HR_OK;
            }
            VkFormatProperties props;
            self->bd->get_format_properties(self->bd->physical_device, vk, &props);
            const VkFormatFeatureFlags t = props.optimalTilingFeatures, b = props.bufferFeatures;
            uint32_t s1 = 0, s2 = 0;
            if (t & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
                s1 |= 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x1000 | 0x800000;   /* textures, load, sample, mip, gather */
            if (t & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) s1 |= 0x400;      /* sample comparison */
            if (t & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) s1 |= 0x4000 | 0x40000 | 0x200000 | 0x400000;
            if (t & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) s1 |= 0x8000;
            if (t & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) s1 |= 0x20 | 0x80 | 0x10000;
            if (t & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) { s1 |= 0x40000000; s2 |= 0x40 | 0x80; }  /* typed UAV load/store */
            if (t & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT) s2 |= 0x3f;                    /* UAV atomics */
            if (b & (VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT | VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT)) s1 |= 0x1 | 0x100;
            if (b & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) s1 |= 0x2;
            if (format == 42 || format == 57) s1 |= 0x4;                              /* R32_UINT / R16_UINT indices */
            if (format == 10 || format == 24 || format == 28 || format == 29 || format == 87 || format == 91)
                s1 |= 0x80000;                                                        /* swapchain formats: display */
            f[1] = s1;
            f[2] = s2;
            if (getenv("BEER_BD12_FORMAT_LOG")) {     /* which formats a game asks about, and the answer */
                static uint64_t asked[4];
                if (format < 256 && !(__atomic_fetch_or(&asked[format / 64], 1ull << (format % 64), __ATOMIC_RELAXED) &
                                      (1ull << (format % 64))))
                    fprintf(stderr, "[BD12] FORMAT_SUPPORT %u -> 0x%x 0x%x\n", format, s1, s2);
            }
            return HR_OK;
        }
        return HR_E_INVALIDARG;
    case 5: {                                       /* FORMAT_INFO: DXGI_FORMAT + UINT8 PlaneCount + padding */
        if (size != 8) return HR_E_INVALIDARG;
        const uint32_t format = rd32(data);
        const VkFormat vk = bd12_dxgi_to_vk(format);
        const uint8_t planes = !format || is_feedback_format(format) ? 1 :
            vk == VK_FORMAT_UNDEFINED ? 0 :
            vk == VK_FORMAT_D32_SFLOAT_S8_UINT ? 2 : 1;
        if (getenv("BEER_BD12_FORMAT_LOG")) {
            static unsigned logged;
            if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 32)
                fprintf(stderr, "[BD12] FORMAT_INFO format=%u planes=%u\n", format, planes);
        }
        if (!planes) return HR_E_INVALIDARG;
        ((uint8_t *)data)[4] = planes;
        return HR_OK;
    }
    case 6:                                         /* GPU_VIRTUAL_ADDRESS_SUPPORT: bits per resource / per process */
        if (size >= 8) {
            ((uint32_t *)data)[0] = 40;
            ((uint32_t *)data)[1] = 40;
            return HR_OK;
        }
        return HR_E_INVALIDARG;
    case 19:                                        /* SHADER_CACHE */
        if (size < 4) return HR_E_INVALIDARG;
        /* LIBRARY (bd12_pipelib.c) with the automatic in-process and on-disk caches (one VkPipelineCache saved under
         * ~/.cache/beer), as a driver offers them. BEER_D3D12_PIPELINE_LIBRARY=0 reports none. SINGLE_PSO is not
         * offered: GetCachedBlob and CachedPSO are not implemented. CreatePipelineLibrary itself always works. */
        *(uint32_t *)data = bd12_pipeline_library_enabled() ? 0x2u | 0x4u | 0x8u : 0u;
        return HR_OK;
    case 30:                                        /* OPTIONS6: variable-rate shading */
    case 39: {                                      /* OPTIONS10: VRS sum combiner, mesh per-primitive rate */
        memset(data, 0, size);
        const BeerVulkanModern *m = self->bd->modern;
        if (!self->bd->CmdSetFragmentShadingRateKHR || !m->vrs_tier) return HR_OK;
        uint32_t *f = data;
        if (feature == 30 && size >= 20) {
            f[0] = (uint32_t)m->vrs_additional_rates;          /* AdditionalShadingRatesSupported */
            f[1] = (uint32_t)m->vrs_primitive_multi_viewport;  /* PerPrimitiveShadingRateSupportedWithViewportIndexing */
            f[2] = (uint32_t)m->vrs_tier;                      /* VariableShadingRateTier */
            f[3] = m->vrs_tile;                                /* ShadingRateImageTileSize */
            f[4] = 0;                                          /* BackgroundProcessingSupported */
        } else if (feature == 39 && size >= 8) {
            f[0] = m->vrs_tier >= 2 && m->vrs_sum_combiner;    /* VariableRateShadingSumCombinerSupported */
            f[1] = self->bd->CmdDrawMeshTasksEXT && m->mesh_shading_rate;   /* MeshShaderPerPrimitiveShadingRate */
        }
        return HR_OK;
    }
    case 32:                                        /* OPTIONS7: mesh shader tier, sampler feedback tier */
        memset(data, 0, size);
        if (size >= 8 && self->bd->CmdDrawMeshTasksEXT)
            ((uint32_t *)data)[0] = (uint32_t)self->bd->modern->mesh_shader_tier;
        if (size >= 8) ((uint32_t *)data)[1] = sampler_feedback_tier();
        return HR_OK;
    case 7: case 12: case 18:
    case 21: case 23: case 27:
        memset(data, 0, size);
        return HR_OK;
    case 41:                                        /* OPTIONS12: enhanced barriers (ID3D12Device10, List7::Barrier) */
        if (size < 12) return HR_E_INVALIDARG;
        memset(data, 0, size);                      /* culled-primitive stats FALSE, no relaxed format casting */
        ((uint32_t *)data)[1] = 1;                  /* EnhancedBarriersSupported */
        return HR_OK;
    case 48: {                                      /* OPTIONS19 */
        if (size != 10 * sizeof(uint32_t)) return HR_E_INVALIDARG;
        uint32_t *f = data;
        memset(data, 0, size);
        /* BD12's bindless layout has 2,048 sampler slots and 2^20 view slots.
         * Static samplers are in a separate set, so they don't reduce heap capacity.
         * Report the standard D3D12 view heap limit, not the rounded backend size. */
        f[6] = 2048;                                /* MaxSamplerDescriptorHeapSize */
        f[7] = f[6];                                /* MaxSamplerDescriptorHeapSizeWithStaticSamplers */
        f[8] = 1000000;                             /* MaxViewDescriptorHeapSize */
        return HR_OK;
    }
    default:
        /* Every other defined D3D12_FEATURE answers "not supported" (all-zero data) with success, as a driver
         * does; E_NOTIMPL is fatal to callers such as DirectStorage that probe EXISTING_HEAPS, SERIALIZATION,
         * CROSS_NODE, ... Values outside the enumeration stay invalid. */
        {
            static uint64_t logged;
            if (feature < 64 && !(logged & (1ull << feature))) {
                logged |= 1ull << feature;
                fprintf(stderr, "[BD12] CheckFeatureSupport feature=%u size=%u -> zeroed (unsupported)\n", feature, size);
            }
        }
        if (feature < 64) { memset(data, 0, size); return HR_OK; }
        return HR_E_NOTIMPL;
    }
}

static HR MS dev_create_descriptor_heap(ComDevice *self, const uint32_t *desc,
                                        const uint8_t *riid, void **out)
{
    if (!desc || !riid || !out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!com_iid_equal(riid, iid_descriptor_heap) &&
        !com_iid_equal(riid, com_iid_iunknown))
        return HR_E_NOINTERFACE;
    uint32_t type = desc[0], count = desc[1];
    if (getenv("BEER_BD12_HEAP_LOG"))
        fprintf(stderr, "[BD12] descriptor heap type=%u count=%u flags=%u\n", type, count, desc[2]);
    if (type > 1 && type != 2 && type != 3) return HR_E_INVALIDARG;
    ComDescHeap *h = calloc(1, sizeof(*h));
    if (!h) return HR_E_OUTOFMEMORY;
    /* CBV_SRV_UAV=0, SAMPLER=1 share one descriptor layout; RTV/DSV heaps
     * reuse the same host array (type 0). */
    h->heap = bd12_descriptor_heap_create_ex(self->bd, type == 1 ? 1 : 0, count ? count : 1,
                                             (type >= 2 ? BD12_HEAP_FLAG_NO_PAYLOAD : 0) |
                                             (type < 2 && (desc[2] & 1) ? BD12_HEAP_FLAG_SHADER_VISIBLE : 0));
    if (!h->heap) { free(h); return HR_E_OUTOFMEMORY; }
    /* Shader-visible CBV/SRV/UAV heaps get a bindless mirror up front when
     * shader model 6 is exposed (BEER_DXR_PROBE_SM), so every later write is
     * mirrored. Otherwise the first bindless draw creates it (bd12_mirror.c). */
    if (type == 0 && (desc[2] & 1) && count >= 1024 && getenv("BEER_DXR_PROBE_SM"))
        bd12_mirror_enable(h->heap);
    memcpy(h->desc, desc, sizeof(h->desc));
    com_obj_init(&h->obj, COM_DESC_HEAP, desc_heap_vtable, self, desc_heap_destroy);
    *out = h;
    return HR_OK;
}

static uint32_t MS dev_increment_size(ComDevice *self, uint32_t type)
{
    (void)self; (void)type;
    return BD12_DESCRIPTOR_INCREMENT;
}

static HR MS dev_create_root_signature(ComDevice *self, uint32_t node,
                                       const void *blob, size_t size,
                                       const uint8_t *riid, void **out)
{
    (void)node;
    return create_root_signature(self, blob, size, riid, out);
}

/* One-descriptor heap view so the descriptor writers can target a raw CPU
 * handle (which is a pointer into a heap's descriptor array). */
static BD12DescriptorHeap temp_heap(ComDevice *dev, uint64_t handle)
{
    BD12DescriptorHeap heap = { 0 };
    heap.device = dev->bd;
    heap.count = 1;
    heap.descriptors = (BD12Descriptor *)(uintptr_t)handle;
    return heap;
}

static void clear_descriptor(uint64_t handle)
{
    memset((void *)(uintptr_t)handle, 0, sizeof(BD12Descriptor));
}

static void MS dev_create_cbv_impl(ComDevice *self, const uint8_t *desc, uint64_t dest);
static void MS dev_create_cbv(ComDevice *self, const uint8_t *desc, uint64_t dest)
{
    BD12_PROF_BEGIN();
    dev_create_cbv_impl(self, desc, dest);
    if (dest) bd12_heap_written((const void *)(uintptr_t)dest, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    BD12_PROF_END(BD12_PROF_VIEW);
}
static void MS dev_create_cbv_impl(ComDevice *self, const uint8_t *desc,
                              uint64_t dest)
{
    if (!dest) return;
    clear_descriptor(dest);
    if (!desc) return;
    uint64_t va = rd64(desc);
    uint32_t size = rd32(desc + 8);
    VkDeviceSize offset = 0;
    BD12Buffer *buffer = va ? bd12_va_resolve(self->bd, va, &offset) : NULL;
    if (!buffer) return;
    BD12DescriptorHeap heap = temp_heap(self, dest);
    bd12_descriptor_write_cbv(&heap, 0, buffer, offset, size);
}

static VkFormat view_format(const ComResource *r, uint32_t dxgi)
{
    if (!dxgi) return r->image ? r->image->desc.format : VK_FORMAT_UNDEFINED;
    VkFormat f = bd12_dxgi_to_vk(dxgi);
    if (f == VK_FORMAT_UNDEFINED && r->image) return r->image->desc.format;
    return f;
}

static uint32_t clamp_mips(uint32_t count, uint32_t base, uint32_t total)
{
    if (base >= total) base = total - 1;
    return (count == UINT32_MAX || count > total - base) ? total - base : count;
}

static void write_buffer_view(ComDevice *self, ComResource *r,
                              uint64_t first, uint32_t count, uint32_t stride,
                              uint32_t dxgi, int raw, int uav, uint64_t counter_va, uint64_t dest)
{
    if (!r->buffer) return;
    BD12DescriptorHeap heap = temp_heap(self, dest);
    VkFormat format = VK_FORMAT_R32_UINT;
    uint32_t element = 4;
    int typed_view = 0;
    if (dxgi && !raw) {
        VkFormat typed = bd12_dxgi_to_vk(dxgi);
        if (typed != VK_FORMAT_UNDEFINED) {
            format = typed;
            element = bd12_dxgi_bytes(dxgi);
            typed_view = 1;
        }
    } else if (stride) {
        element = stride;
    }
    if (!element) element = 4;
    VkDeviceSize offset = first * element;
    VkDeviceSize size = (VkDeviceSize)count * element;
    int ok = uav ?
        bd12_descriptor_write_buffer_uav(&heap, 0, r->buffer, offset, size, format) :
        bd12_descriptor_write_buffer_srv(&heap, 0, r->buffer, offset, size, format);
    if (!ok) {
        static int warned;
        if (warned++ < 8)
            fprintf(stderr, "[BD12] buffer %s view failed offset=%llu size=%llu "
                    "fmt=%d\n", uav ? "UAV" : "SRV", (unsigned long long)offset,
                    (unsigned long long)size, (int)format);
        clear_descriptor(dest);
        return;
    }
    heap.descriptors[0].offset = offset;
    heap.descriptors[0].range = size;
    if (!typed_view) {   /* raw or structured; SSBO-eligible like vkd3d-proton: raw, or a stride multiple of 16 */
        heap.descriptors[0].flags |= BD12_DESC_FLAG_UNTYPED;
        if (raw || (stride && stride % 16 == 0)) heap.descriptors[0].flags |= BD12_DESC_FLAG_SSBO;
    }
    heap.descriptors[0].counter_va = counter_va;
}

static void MS dev_create_srv_impl(ComDevice *self, ComResource *r,
                              const uint8_t *desc, uint64_t dest)
{
    if (!dest) return;
    clear_descriptor(dest);
    if (desc && !r && rd32(desc + 4) == 11) {          /* D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE */
        BD12Descriptor *d = (BD12Descriptor *)(uintptr_t)dest;
        d->kind = BD12_DESC_SRV_AS;
        d->offset = rd64(desc + 16);
        return;
    }
    /* A null raw/structured buffer view (DXGI_FORMAT_UNKNOWN or the RAW flag) reads as a null storage buffer. */
    if (!r && desc && rd32(desc + 4) == 1 && (rd32(desc) == 0 || (rd32(desc + 32) & 1))) {
        const uint32_t stride = rd32(desc + 28);
        ((BD12Descriptor *)(uintptr_t)dest)->flags |= BD12_DESC_FLAG_UNTYPED |
            ((rd32(desc + 32) & 1) || (stride && stride % 16 == 0) ? BD12_DESC_FLAG_SSBO : 0);
    }
    if (!r) return;
    uint32_t dim = desc ? rd32(desc + 4) : 0;
    if (r->buffer) {
        if (!desc || dim != 1) return;
        write_buffer_view(self, r, rd64(desc + 16), rd32(desc + 24),
                          rd32(desc + 28), rd32(desc), (rd32(desc + 32) & 1) != 0,
                          0, 0, dest);
        return;
    }
    if (!r->image) return;
    BD12DescriptorHeap heap = temp_heap(self, dest);
    VkFormat format = view_format(r, desc ? rd32(desc) : 0);
    uint32_t total_mips = r->mips, layers = r->depth_or_layers;
    VkImageViewType type;
    uint32_t mip = 0, mips = total_mips, first = 0, count = 1;
    if (!desc) {
        type = r->dimension == 4 ? VK_IMAGE_VIEW_TYPE_3D :
               r->dimension == 2 ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY :
                                    VK_IMAGE_VIEW_TYPE_1D) :
               (layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
        count = r->dimension == 4 ? 1 : layers;
    } else {
        switch (dim) {
        case 2: type = VK_IMAGE_VIEW_TYPE_1D;
                mip = rd32(desc + 16); mips = rd32(desc + 20); break;
        case 3: type = VK_IMAGE_VIEW_TYPE_1D_ARRAY;
                mip = rd32(desc + 16); mips = rd32(desc + 20);
                first = rd32(desc + 24); count = rd32(desc + 28); break;
        case 4: type = VK_IMAGE_VIEW_TYPE_2D;
                mip = rd32(desc + 16); mips = rd32(desc + 20); break;
        case 5: type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                mip = rd32(desc + 16); mips = rd32(desc + 20);
                first = rd32(desc + 24); count = rd32(desc + 28); break;
        case 6: type = VK_IMAGE_VIEW_TYPE_2D; mips = 1; break;
        case 7: type = VK_IMAGE_VIEW_TYPE_2D_ARRAY; mips = 1;
                first = rd32(desc + 16); count = rd32(desc + 20); break;
        case 8: type = VK_IMAGE_VIEW_TYPE_3D;
                mip = rd32(desc + 16); mips = rd32(desc + 20); break;
        case 9: type = VK_IMAGE_VIEW_TYPE_CUBE;
                mip = rd32(desc + 16); mips = rd32(desc + 20); count = 6; break;
        case 10: type = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
                mip = rd32(desc + 16); mips = rd32(desc + 20);
                /* First2DArrayFace is already a face index, NumCubes counts cubes. */
                first = rd32(desc + 24); count = rd32(desc + 28) * 6; break;
        default: return;
        }
    }
    mips = clamp_mips(mips, mip, total_mips);
    if (count == UINT32_MAX) count = layers - first;
    /* A stencil-plane format (X24_TYPELESS_G8_UINT, X32_TYPELESS_G8X24_UINT) reads the stencil aspect; any other
     * view of a depth-stencil image reads depth. Shader4ComponentMapping (desc + 8) is applied to the view. */
    const uint32_t view_dxgi = desc && rd32(desc) ? rd32(desc) : r->dxgi_format;
    const VkImageAspectFlags aspect =
        bd12_dxgi_reads_stencil(view_dxgi) && (r->image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ?
            VK_IMAGE_ASPECT_STENCIL_BIT : 0;
    bd12_descriptor_write_image_srv_view(&heap, 0, r->image, type, format, mip, mips, first, count, aspect,
                                         bd12_dxgi_srv_swizzle(view_dxgi, desc ? rd32(desc + 8) : 0, desc != NULL));
}

static void MS dev_create_uav_impl(ComDevice *self, ComResource *r, ComResource *counter,
                              const uint8_t *desc, uint64_t dest)
{
    if (!dest) return;
    clear_descriptor(dest);
    if (!r && desc && rd32(desc + 4) == 1 && (rd32(desc) == 0 || (rd32(desc + 32) & 1))) {   /* null raw/structured UAV */
        const uint32_t stride = rd32(desc + 20);
        ((BD12Descriptor *)(uintptr_t)dest)->flags |= BD12_DESC_FLAG_UNTYPED |
            ((rd32(desc + 32) & 1) || (stride && stride % 16 == 0) ? BD12_DESC_FLAG_SSBO : 0);
    }
    if (!r) return;
    uint32_t dim = desc ? rd32(desc + 4) : 0;
    if (r->buffer) {
        if (!desc || dim != 1) return;
        /* D3D12_BUFFER_UAV: FirstElement @8, NumElements @16, StructureByteStride @20, CounterOffsetInBytes @24,
         * Flags @32. The counter lives in `counter` (a separate resource) at CounterOffsetInBytes. */
        const uint64_t counter_va = counter && counter->buffer && counter->buffer->va
                                        ? counter->buffer->va + rd64(desc + 24) : 0;
        write_buffer_view(self, r, rd64(desc + 8), rd32(desc + 16),
                          rd32(desc + 20), rd32(desc), (rd32(desc + 32) & 1) != 0,
                          1, counter_va, dest);
        return;
    }
    if (!r->image) return;
    BD12DescriptorHeap heap = temp_heap(self, dest);
    VkFormat format = view_format(r, desc ? rd32(desc) : 0);
    VkImageViewType type;
    uint32_t mip = 0, first = 0, count = 1;
    switch (dim) {
    case 2: type = VK_IMAGE_VIEW_TYPE_1D; mip = rd32(desc + 8); break;
    case 3: type = VK_IMAGE_VIEW_TYPE_1D_ARRAY; mip = rd32(desc + 8);
            first = rd32(desc + 12); count = rd32(desc + 16); break;
    case 4: type = VK_IMAGE_VIEW_TYPE_2D; mip = rd32(desc + 8); break;
    case 5: type = VK_IMAGE_VIEW_TYPE_2D_ARRAY; mip = rd32(desc + 8);
            first = rd32(desc + 12); count = rd32(desc + 16); break;
    case 8: type = VK_IMAGE_VIEW_TYPE_3D; mip = rd32(desc + 8); break;
    default:
        if (desc) return;
        type = r->dimension == 4 ? VK_IMAGE_VIEW_TYPE_3D :
               r->depth_or_layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY :
                                        VK_IMAGE_VIEW_TYPE_2D;
        count = r->dimension == 4 ? 1 : r->depth_or_layers;
        break;
    }
    if (count == UINT32_MAX) count = r->depth_or_layers - first;
    bd12_descriptor_write_image_uav(&heap, 0, r->image, type, format, mip, first,
                                    count);
}

/* A view's null descriptor type: a buffer view or an image view, by the view dimension (or the resource). */
static int view_is_buffer(const ComResource *r, const uint8_t *desc)
{
    return desc ? rd32(desc + 4) == 1 : r && r->buffer;
}

/* Descriptor writes also produce the heap's Vulkan descriptors (bd12_heapdb.c) and refresh its mirror. */
static void MS dev_create_srv(ComDevice *self, ComResource *r,
                              const uint8_t *desc, uint64_t dest)
{
    BD12_PROF_BEGIN();
    dev_create_srv_impl(self, r, desc, dest);
    if (dest) bd12_heap_written((const void *)(uintptr_t)dest, 1,
                                view_is_buffer(r, desc) ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                                                        : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    BD12_PROF_END(BD12_PROF_VIEW);
}
static void MS dev_create_uav(ComDevice *self, ComResource *r, ComResource *counter,
                              const uint8_t *desc, uint64_t dest)
{
    BD12_PROF_BEGIN();
    dev_create_uav_impl(self, r, counter, desc, dest);
    if (dest) bd12_heap_written((const void *)(uintptr_t)dest, 1,
                                view_is_buffer(r, desc) ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
                                                        : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    if (dest) bd12_cuda_uav_created(self->bd, (const void *)(uintptr_t)dest);   /* NvAPI_D3D12_CaptureUAVInfo */
    BD12_PROF_END(BD12_PROF_VIEW);
}

static void MS dev_create_rtv(ComDevice *self, ComResource *r,
                              const uint8_t *desc, uint64_t dest)
{
    if (!dest) return;
    clear_descriptor(dest);
    if (!r || !r->image) return;
    BD12DescriptorHeap heap = temp_heap(self, dest);
    VkFormat format = view_format(r, desc ? rd32(desc) : 0);
    uint32_t dim = desc ? rd32(desc + 4) : 0, mip = 0, first = 0, count = 1;
    switch (dim) {
    case 2: case 4: mip = rd32(desc + 8); break;
    case 3: case 5: mip = rd32(desc + 8); first = rd32(desc + 12);
            count = rd32(desc + 16); break;
    case 7: first = rd32(desc + 8); count = rd32(desc + 12); break;
    case 8: mip = rd32(desc + 8); first = rd32(desc + 12);
            count = rd32(desc + 16); break;
    case 6: break;
    default:
        count = r->dimension == 4 ? 1 : r->depth_or_layers;
        break;
    }
    if (count == UINT32_MAX)
        count = (r->dimension == 4 ? r->depth_or_layers : r->depth_or_layers) - first;
    bd12_descriptor_write_rtv(&heap, 0, r->image, format, mip, first, count);
}

static void MS dev_create_dsv(ComDevice *self, ComResource *r,
                              const uint8_t *desc, uint64_t dest)
{
    if (!dest) return;
    clear_descriptor(dest);
    if (!r || !r->image) return;
    BD12DescriptorHeap heap = temp_heap(self, dest);
    VkFormat format = view_format(r, desc ? rd32(desc) : 0);
    if (format != r->image->desc.format) format = r->image->desc.format;
    uint32_t dim = desc ? rd32(desc + 4) : 0, flags = desc ? rd32(desc + 8) : 0;
    uint32_t mip = 0, first = 0, count = r->depth_or_layers;
    switch (dim) {
    case 1: case 3: mip = rd32(desc + 12); count = 1; break;
    case 2: case 4: mip = rd32(desc + 12); first = rd32(desc + 16);
            count = rd32(desc + 20); break;
    case 5: count = 1; break;
    case 6: first = rd32(desc + 12); count = rd32(desc + 16); break;
    default: break;
    }
    if (count == UINT32_MAX) count = r->depth_or_layers - first;
    bd12_descriptor_write_dsv(&heap, 0, r->image, format, mip, first, count,
                              (flags & 1) != 0, (flags & 2) != 0);
}

static void MS dev_create_sampler(ComDevice *self, const uint8_t *desc,
                                  uint64_t dest)
{
    if (!dest) return;
    clear_descriptor(dest);
    if (!desc) return;
    VkSamplerCreateInfo info = sampler_from_desc(desc, 0);
    BD12DescriptorHeap heap = temp_heap(self, dest);
    bd12_descriptor_write_sampler(&heap, 0, &info);
    bd12_heap_written((const void *)(uintptr_t)dest, 1, VK_DESCRIPTOR_TYPE_SAMPLER);
}

static void MS dev_copy_descriptors_simple(ComDevice *self, uint32_t count,
                                           uint64_t dest, uint64_t src,
                                           uint32_t type)
{
    (void)self; (void)type;
    if (!count || !dest || !src) return;
    BD12_PROF_BEGIN();
    memmove((void *)(uintptr_t)dest, (const void *)(uintptr_t)src,
            (size_t)count * sizeof(BD12Descriptor));
    bd12_heap_copied((const void *)(uintptr_t)dest, (const void *)(uintptr_t)src, count);
    BD12_PROF_END(BD12_PROF_DESC_COPY);
}

static void MS dev_copy_descriptors(ComDevice *self, uint32_t dest_ranges,
                                    const uint64_t *dest_starts,
                                    const uint32_t *dest_sizes,
                                    uint32_t src_ranges,
                                    const uint64_t *src_starts,
                                    const uint32_t *src_sizes, uint32_t type)
{
    (void)self; (void)type;
    if (!dest_ranges || !src_ranges || !dest_starts || !src_starts) return;
    BD12_PROF_BEGIN();
    uint32_t dr = 0, sr = 0, doff = 0, soff = 0;
    while (dr < dest_ranges && sr < src_ranges) {
        uint32_t dcount = dest_sizes ? dest_sizes[dr] : 1;
        uint32_t scount = src_sizes ? src_sizes[sr] : 1;
        if (doff >= dcount) { ++dr; doff = 0; continue; }
        if (soff >= scount) { ++sr; soff = 0; continue; }
        uint32_t n = dcount - doff;
        if (n > scount - soff) n = scount - soff;
        memmove((BD12Descriptor *)(uintptr_t)dest_starts[dr] + doff,
                (const BD12Descriptor *)(uintptr_t)src_starts[sr] + soff,
                (size_t)n * sizeof(BD12Descriptor));
        bd12_heap_copied((BD12Descriptor *)(uintptr_t)dest_starts[dr] + doff,
                         (const BD12Descriptor *)(uintptr_t)src_starts[sr] + soff, n);
        doff += n;
        soff += n;
    }
    BD12_PROF_END(BD12_PROF_DESC_COPY);
}

/* Allocation info and footprints ---------------------------------------------------- */

static uint64_t align_up(uint64_t v, uint64_t a)
{
    return a ? (v + a - 1) / a * a : v;
}

static uint64_t texture_size_estimate(ComDevice *dev, const uint8_t *desc,
                                      uint64_t *alignment)
{
    ComResource tmp;
    memset(&tmp, 0, sizeof(tmp));
    resource_parse(&tmp, desc);
    *alignment = 65536;
    BD12ImageDesc image_desc;
    VkDeviceSize size = 0, vk_align = 0;
    const uint64_t ct0 = bd12_prof_now();
    const int ok = image_desc_from(&tmp, &image_desc) &&
                   bd12_image_requirements(dev->bd, &image_desc, &size, &vk_align);
    BD12_CPROF_ADD(BD12_C_ALLOC_INFO, ct0);
    if (!ok) return 0;
    *alignment = vk_align ? vk_align : 1;            /* the driver's own; the caller applies D3D12's rules */
    return size;
}

static void *MS dev_get_allocation_info(ComDevice *self, uint64_t *result,
                                        uint32_t mask, uint32_t count,
                                        const uint8_t *descs)
{
    (void)mask;
    uint64_t total = 0, max_align = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *d = descs + (size_t)i * 56;
        uint64_t align = 65536, size;
        const uint64_t req = rd64(d + 8);
        if (rd32(d) == 1) {
            size = rd64(d + 16);
            if (req > align) align = req;
        } else {
            uint64_t vk_align = 65536;
            size = texture_size_estimate(self, d, &vk_align);
            if (!size) { size = 65536; vk_align = 65536; }
            /* D3D12 small-resource placement: a texture that asks for 4 KiB alignment gets it when it is not a render
             * target or depth buffer, not multisampled, and fits in 64 KiB at that alignment (and the driver needs no
             * more). Everything else: 64 KiB, 4 MiB for MSAA, or what the driver needs. Always reporting 64 KiB made
             * engines that pack thousands of small textures into their own heaps (RE Engine) use up to 16x the
             * memory: Onimusha's heaps were ~1.5 GB bigger than under vkd3d-proton at the title. */
            const uint32_t samples = rd32(d + 36), flags = rd32(d + 48);
            static int small_off = -1;            /* BEER_BD12_SMALL_RESOURCE=0: always 64 KiB (A/B) */
            if (small_off < 0) { const char *v = getenv("BEER_BD12_SMALL_RESOURCE"); small_off = v && !strcmp(v, "0"); }
            const int small = !small_off && req == 4096 && !(flags & 3) && samples <= 1 && vk_align <= 4096 &&
                              align_up(size, 4096) <= 65536;
            align = small ? 4096 : (samples > 1 ? 4194304 : 65536);
            if (!small && req > align) align = req;
            if (vk_align > align) align = vk_align;
        }
        if (align > max_align) max_align = align;
        total = align_up(total, align) + align_up(size, align);
    }
    if (!max_align) max_align = 65536;
    result[0] = align_up(total, max_align);
    result[1] = max_align;
    return result;
}

static void *MS dev_get_custom_heap_props(ComDevice *self, uint32_t *result,
                                          uint32_t node, uint32_t type)
{
    (void)self; (void)node;
    result[0] = 4;
    result[1] = type == 2 ? 2 : type == 3 ? 3 : 1;
    result[2] = type == 1 ? 2 : 1;
    result[3] = 1;
    result[4] = 1;
    return result;
}

static HR MS dev_create_committed(ComDevice *self, const uint8_t *props,
                                  uint32_t flags, const uint8_t *desc,
                                  uint32_t state, const void *clear,
                                  const uint8_t *riid, void **out)
{
    (void)clear;
    return create_resource(self, NULL, 0, props, flags, desc, state, riid, out);
}
static HR MS dev_create_heap(ComDevice *self, const uint8_t *desc,
                             const uint8_t *riid, void **out)
{
    return create_heap(self, desc, riid, out);
}
static HR MS dev_create_placed(ComDevice *self, ComHeap *heap, uint64_t offset,
                               const uint8_t *desc, uint32_t state,
                               const void *clear, const uint8_t *riid,
                               void **out)
{
    (void)clear;
    if (!heap) return HR_E_INVALIDARG;
    if (atomic_fetch_add(&heap->placed_count, 1) < 8 && atomic_load(&heap->tile_mapped) && getenv("BEER_TILE_LOG"))
        fprintf(stderr, "[BD12 TILE] placed resource on tile-mapped heap %p offset=%llu dim=%u width=%llu\n",
                (void *)heap, (unsigned long long)offset, desc ? *(const uint32_t *)desc : 0u,
                desc ? (unsigned long long)*(const uint64_t *)(desc + 16) : 0ull);
    return create_resource(self, heap, offset, heap->desc + 8, 0, desc, state,
                           riid, out);
}

static HR MS dev_create_reserved(ComDevice *self, const uint8_t *desc,
                                 uint32_t state, const void *clear,
                                 const uint8_t *riid, void **out)
{
    (void)clear;
    static int sparse = -1;
    if (sparse < 0) { const char *v = getenv("BEER_BD12_SPARSE"); sparse = !(v && !strcmp(v, "0")); }
    t_create_reserved = sparse;
    HR hr = create_resource(self, NULL, 0, NULL, 0, desc, state, riid, out);
    t_create_reserved = 0;
    if (hr == HR_OK && out && *out) {
        ComResource *r = *out;
        r->reserved = 1;
        const BD12Heap *h = r->buffer ? r->buffer->heap : r->image ? r->image->heap : NULL;
        r->reserved_bytes = h ? h->size : r->buffer && !r->buffer->sparse ? r->buffer->size : 0;
        __atomic_add_fetch(&g_bd12_reserved_stats[0], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_reserved_stats[1], r->reserved_bytes, __ATOMIC_RELAXED);
    }
    return hr;
}

static HR MS dev_create_fence(ComDevice *self, uint64_t initial, uint32_t flags,
                              const uint8_t *riid, void **out)
{
    (void)flags;
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!self || self->obj.kind != COM_DEVICE || !self->bd) {
        fprintf(stderr, "[BD12] ID3D12Device::CreateFence on a non-BD12 object %p (kind=%d vtable=%p)\n",
                (void *)self, self ? (int)self->obj.kind : -1, self ? (void *)self->obj.vtable : NULL);
        return HR_E_INVALIDARG;
    }
    if (!com_iid_equal(riid, iid_fence) && !com_iid_equal(riid, com_iid_iunknown)) {
        fprintf(stderr, "[BD12] CreateFence: unsupported IID %08x-%04x-%04x\n",
                *(const uint32_t *)riid, *(const uint16_t *)(riid + 4), *(const uint16_t *)(riid + 6));
        return HR_E_NOINTERFACE;
    }
    ComFence *f = calloc(1, sizeof(*f));
    if (!f) return HR_E_OUTOFMEMORY;
    f->fence = bd12_fence_create(self->bd, initial);
    if (!f->fence) { free(f); return HR_E_FAIL; }
    com_obj_init(&f->obj, COM_FENCE, fence_vtable, self, fence_destroy);
    *out = f;
    if (fence_diag())
        fprintf(stderr, "[FENCE] create fence=%p initial=%llu\n", (void *)f, (unsigned long long)initial);
    return HR_OK;
}

static HR MS dev_removed_reason(ComDevice *self)
{
    (void)self;
    return beer_vulkan_device_lost() ? HR_DEVICE_REMOVED : HR_OK;
}

/* Subresource footprints (placed copies between buffers and textures). */
static void MS dev_get_footprints(ComDevice *self, const uint8_t *desc,
                                  uint32_t first, uint32_t count,
                                  uint64_t base, uint8_t *layouts,
                                  uint32_t *rows, uint64_t *row_sizes,
                                  uint64_t *total)
{
    (void)self;
    ComResource r;
    memset(&r, 0, sizeof(r));
    resource_parse(&r, desc);
    uint64_t cursor = base, sum = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t sub = first + i;
        uint32_t fmt = r.dimension == 1 ? 0 : r.dxgi_format;
        uint32_t width, height = 1, depth = 1, nrows = 1;
        uint64_t row_size, pitch;
        if (r.dimension == 1) {
            width = (uint32_t)r.width;
            row_size = r.width;
            pitch = r.width;
        } else {
            uint32_t mip = r.mips ? sub % r.mips : 0;
            uint32_t bytes = bd12_dxgi_bytes(fmt);
            int block = bd12_dxgi_is_compressed(fmt);
            uint64_t w = r.width >> mip;
            if (!w) w = 1;
            height = r.height >> mip;
            if (!height) height = 1;
            depth = r.dimension == 4 ? r.depth_or_layers >> mip : 1;
            if (!depth) depth = 1;
            width = (uint32_t)w;
            nrows = block ? (height + 3) / 4 : height;
            /* Block-compressed footprints cover whole 4x4 blocks, as D3D12 reports them (UE5 checks this; a raw 2x2
             * mip size failed its "aligned to block size" checks on every small-mip upload). */
            if (block) { width = (width + 3) & ~3u; height = (height + 3) & ~3u; }
            row_size = block ? (w + 3) / 4 * bytes : w * bytes;
            pitch = align_up(row_size, 256);
        }
        cursor = align_up(cursor, 512);
        if (layouts) {
            uint8_t *l = layouts + (size_t)i * 32;
            memset(l, 0, 32);
            memcpy(l, &cursor, 8);
            memcpy(l + 8, &fmt, 4);
            memcpy(l + 12, &width, 4);
            memcpy(l + 16, &height, 4);
            memcpy(l + 20, &depth, 4);
            uint32_t p32 = (uint32_t)pitch;
            memcpy(l + 24, &p32, 4);
        }
        if (rows) rows[i] = nrows;
        if (row_sizes) row_sizes[i] = row_size;
        uint64_t bytes = pitch * nrows * depth;
        if (r.dimension != 1) {
            /* The last row of the last slice needs no padding. */
            bytes = pitch * ((uint64_t)nrows * depth - 1) + row_size;
        }
        sum = cursor + bytes - base;
        cursor += bytes;
    }
    if (total) *total = sum;
}

static HR MS dev_create_query_heap(ComDevice *self, const uint32_t *desc,
                                   const uint8_t *riid, void **out)
{
    if (!out || !desc) return HR_E_INVALIDARG;
    *out = NULL;
    if (!com_iid_equal(riid, iid_query_heap) &&
        !com_iid_equal(riid, com_iid_iunknown))
        return HR_E_NOINTERFACE;
    ComQueryHeap *h = calloc(1, sizeof(*h));
    if (!h) return HR_E_OUTOFMEMORY;
    h->heap_type = desc[0];
    h->count = desc[1];
    h->written = calloc(h->count ? 2 * (size_t)h->count : 1, 1);   /* + per-slot "begun since reset" (QUERY_IN_PASS) */
    /* Occlusion and timestamp heaps are real Vulkan pools; pipeline and
     * stream-output statistics keep the zero-filled behaviour. */
    if (h->written && h->count && (h->heap_type == 0 || h->heap_type == 1)) {
        VkQueryPoolCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = h->heap_type == 0 ? VK_QUERY_TYPE_OCCLUSION
                                           : VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = h->count
        };
        if (self->bd->vk.CreateQueryPool(self->bd->device, &info, NULL,
                                         &h->pool) == VK_SUCCESS)
            self->bd->vk.ResetQueryPool(self->bd->device, h->pool, 0, h->count);
        else
            h->pool = VK_NULL_HANDLE;
    }
    if (!h->written) { free(h); return HR_E_OUTOFMEMORY; }
    com_obj_init(&h->obj, COM_QUERY_HEAP, query_heap_vtable, self, query_heap_destroy);
    *out = h;
    return HR_OK;
}

static HR MS dev_create_command_signature(ComDevice *self, const uint8_t *desc,
                                          ComObj *root_sig, const uint8_t *riid,
                                          void **out)
{
    (void)root_sig;
    if (!desc || !out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!com_iid_equal(riid, iid_command_signature) &&
        !com_iid_equal(riid, com_iid_iunknown))
        return HR_E_NOINTERFACE;
    uint32_t stride = rd32(desc), n = rd32(desc + 4);
    const uint8_t *args = NULL;
    memcpy(&args, desc + 8, sizeof(args));
    if (!n || !args || n > 1024) return HR_E_INVALIDARG;
    ComSignature *s = calloc(1, sizeof(*s));
    if (!s) return HR_E_OUTOFMEMORY;
    s->stride = stride;
    s->arg_count = n;
    for (uint32_t i = 0; i < n && i < 8; ++i) s->arg_types[i] = rd32(args + i * 16);
    fprintf(stderr, "[BD12] CommandSignature stride=%u args=%u first=%u\n",
            stride, n, s->arg_types[0]);
    com_obj_init(&s->obj, COM_SIGNATURE, signature_vtable, self, signature_destroy);
    *out = s;
    return HR_OK;
}

/* ID3D12Device::GetResourceTiling with the D3D12 standard 64 KiB tile shapes. Buffers are 64 KiB x 1 x 1;
 * textures use the standard swizzle shape for their block size. A mip goes into the packed tail once it is
 * smaller than a tile in any dimension; every array slice has its own tail, after its standard mips.
 * Output structs: D3D12_PACKED_MIP_INFO {u8 standard, u8 packed, u32 tiles, u32 start} (12 bytes),
 * D3D12_TILE_SHAPE {u32 w, h, d}, D3D12_SUBRESOURCE_TILING {u32 width, u16 height, u16 depth, u32 start}. */
void bd12_standard_tile_shape(const ComResource *r, uint32_t shape[3])
{
    shape[0] = 65536; shape[1] = shape[2] = 1;
    if (r->dimension == 1) return;
    uint32_t bw = 1, bh = 1, bytes = 4;
    const VkFormat vk = bd12_dxgi_to_vk(r->dxgi_format);
    if (vk != VK_FORMAT_UNDEFINED) bd12_format_block(vk, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &bytes);
    if (!bytes) bytes = 4;
    uint32_t w, h, d = 1;                               /* in blocks */
    if (r->dimension == 4) {
        switch (bytes) {
        case 1:  w = 64; h = 32; d = 32; break;
        case 2:  w = 32; h = 32; d = 32; break;
        case 8:  w = 32; h = 16; d = 16; break;
        case 16: w = 16; h = 16; d = 16; break;
        default: w = 32; h = 32; d = 16; break;
        }
    } else if (r->dimension == 2) {
        w = 65536 / bytes; h = 1;
    } else {
        switch (bytes) {
        case 1:  w = 256; h = 256; break;
        case 2:  w = 256; h = 128; break;
        case 8:  w = 128; h = 64;  break;
        case 16: w = 64;  h = 64;  break;
        default: w = 128; h = 128; break;
        }
    }
    shape[0] = w * bw; shape[1] = h * bh; shape[2] = d;
}

static void MS dev_get_resource_tiling(ComDevice *self, ComResource *r, uint32_t *total_tiles, uint8_t *packed,
                                       uint32_t *tile_shape, uint32_t *subresource_count, uint32_t first,
                                       uint8_t *tilings)
{
    (void)self;
    if (!r) return;
    uint32_t shape[3];
    bd12_standard_tile_shape(r, shape);
    if (tile_shape) memcpy(tile_shape, shape, sizeof(shape));
    const int is_3d = r->dimension == 4;
    const uint32_t mips = r->dimension == 1 ? 1 : (r->mips ? r->mips : 1);
    const uint32_t layers = (r->dimension == 1 || is_3d) ? 1 : (r->depth_or_layers ? r->depth_or_layers : 1);
    const uint64_t width = r->width ? r->width : 1;
    const uint32_t height = r->dimension == 1 ? 1 : (r->height ? r->height : 1);
    const uint32_t depth = is_3d ? (r->depth_or_layers ? r->depth_or_layers : 1) : 1;

    uint32_t standard = 0, standard_tiles = 0;            /* per array slice */
    uint64_t packed_bytes = 0;
    uint32_t mip_tiles[16] = { 0 };
    for (uint32_t m = 0; m < mips && m < 16; ++m) {
        const uint64_t w = width >> m ? width >> m : 1;
        const uint32_t h = height >> m ? height >> m : 1, d = depth >> m ? depth >> m : 1;
        const int fits = r->dimension == 1 ||
                         (w >= shape[0] && h >= shape[1] && (!is_3d || d >= shape[2]));
        if (fits && standard == m) {
            mip_tiles[m] = (uint32_t)(((w + shape[0] - 1) / shape[0]) * ((h + shape[1] - 1) / shape[1]) *
                                      ((d + shape[2] - 1) / shape[2]));
            standard_tiles += mip_tiles[m];
            ++standard;
        } else {
            uint32_t bw = 1, bh = 1, bytes = 4;
            const VkFormat vk = bd12_dxgi_to_vk(r->dxgi_format);
            if (vk != VK_FORMAT_UNDEFINED) bd12_format_block(vk, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &bytes);
            packed_bytes += ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * (uint64_t)d * bytes;
        }
    }
    const uint32_t packed_mips = mips > standard ? mips - standard : 0;
    const uint32_t packed_tiles = packed_mips ? (uint32_t)((packed_bytes + 65535) / 65536) : 0;
    const uint32_t per_slice = standard_tiles + packed_tiles;
    if (total_tiles) *total_tiles = per_slice * layers;
    if (packed) {                                         /* all zero for a buffer, which has no mips */
        memset(packed, 0, 12);
        if (r->dimension != 1) packed[0] = (uint8_t)standard;
        packed[1] = (uint8_t)packed_mips;
        const uint32_t start = packed_mips ? standard_tiles : 0;
        memcpy(packed + 4, &packed_tiles, 4);
        memcpy(packed + 8, &start, 4);
    }
    if (!subresource_count) return;
    const uint32_t subresources = mips * layers;
    uint32_t wanted = *subresource_count, written = 0;
    for (uint32_t s = first; tilings && s < subresources && written < wanted; ++s, ++written) {
        const uint32_t m = s % mips, layer = s / mips;
        uint8_t *t = tilings + 12 * written;
        uint32_t wt = 0, start = 0xffffffffu;             /* D3D12_PACKED_TILE */
        uint16_t ht = 0, dt = 0;
        if (m < standard) {
            const uint64_t w = width >> m ? width >> m : 1;
            const uint32_t h = height >> m ? height >> m : 1, d = depth >> m ? depth >> m : 1;
            wt = (uint32_t)((w + shape[0] - 1) / shape[0]);
            ht = (uint16_t)((h + shape[1] - 1) / shape[1]);
            dt = (uint16_t)((d + shape[2] - 1) / shape[2]);
            start = layer * per_slice;
            for (uint32_t k = 0; k < m; ++k) start += mip_tiles[k];
        }
        memcpy(t, &wt, 4); memcpy(t + 4, &ht, 2); memcpy(t + 6, &dt, 2); memcpy(t + 8, &start, 4);
    }
    *subresource_count = written;
}
/* The adapter LUID, identical to the one DXGI reports for the GPU (dxgi_fill_adapter_desc): applications find the
 * device's IDXGIAdapter by it (IDXGIFactory4::EnumAdapterByLuid, or by matching DXGI_ADAPTER_DESC::AdapterLuid) to
 * read its memory and decide which features to offer. A zero LUID matched no adapter: RE Engine then showed 0 GB of
 * video memory and hid ray tracing. */
static uint64_t *MS dev_get_luid(ComDevice *self, uint64_t *result)
{
    (void)self;
    BeerHostGpuInfo gpu;
    *result = beer_vulkan_host_gpu_info(&gpu) ? gpu.luid : 1;   /* DXGI's fallback LUID is 1 as well */
    return result;
}

/* BEER_DXR_DUMP=<dir>: writes every state object as text (subobjects, exports, hit groups, associations) and each
 * distinct DXIL library as lib_<hash>.dxil, so translation can be studied and tested offline. */
static void dxr_ascii(const uint8_t *wide, char *out, size_t size)
{
    size_t i = 0;
    for (; wide && i + 1 < size; ++i) {
        uint16_t c;
        memcpy(&c, wide + i * 2, 2);
        if (!c) break;
        out[i] = c < 128 ? (char)c : '?';
    }
    out[i] = 0;
}

static void dxr_dump_state_object(const uint8_t *desc)
{
    const char *dir = getenv("BEER_DXR_DUMP");
    static unsigned counter;
    if (!dir || !*dir || counter > 400) return;
    const uint32_t count = rd32(desc + 4);
    const uint8_t *subs = (const uint8_t *)(uintptr_t)rd64(desc + 8);
    char path[600];
    snprintf(path, sizeof(path), "%s/so%04u.txt", dir, counter++);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "state object type=%u subobjects=%u\n", rd32(desc), count);
    for (uint32_t i = 0; subs && i < count && i < 64; ++i) {
        const uint32_t st = rd32(subs + i * 16);
        const uint8_t *sd = (const uint8_t *)(uintptr_t)rd64(subs + i * 16 + 8);
        fprintf(f, "[%u] type=%u at %p", i, st, (const void *)(subs + i * 16));
        char a[160], b[160], c[160], d[160];
        if (st == 5 && sd) {
            const uint8_t *code = (const uint8_t *)(uintptr_t)rd64(sd);
            const uint64_t bytes = rd64(sd + 8);
            uint64_t h = 1469598103934665603ull;
            for (uint64_t k = 0; code && k < bytes; ++k) { h ^= code[k]; h *= 1099511628211ull; }
            fprintf(f, " DXIL_LIBRARY bytes=%llu hash=%016llx exports=%u\n", (unsigned long long)bytes, (unsigned long long)h, rd32(sd + 16));
            const uint8_t *exports = (const uint8_t *)(uintptr_t)rd64(sd + 24);
            for (uint32_t k = 0; exports && k < rd32(sd + 16) && k < 64; ++k) {
                dxr_ascii((const uint8_t *)(uintptr_t)rd64(exports + k * 24), a, sizeof(a));
                dxr_ascii((const uint8_t *)(uintptr_t)rd64(exports + k * 24 + 8), b, sizeof(b));
                fprintf(f, "      export \"%s\" rename-from \"%s\"\n", a, b);
            }
            snprintf(path, sizeof(path), "%s/lib_%016llx.dxil", dir, (unsigned long long)h);
            if (code && access(path, F_OK) != 0) {
                FILE *lib = fopen(path, "wb");
                if (lib) { fwrite(code, 1, (size_t)bytes, lib); fclose(lib); }
            }
        } else if (st == 11 && sd) {
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd), a, sizeof(a));
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd + 16), b, sizeof(b));
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd + 24), c, sizeof(c));
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd + 32), d, sizeof(d));
            fprintf(f, " HIT_GROUP \"%s\" type=%u any=\"%s\" closest=\"%s\" intersection=\"%s\"\n", a, rd32(sd + 8), b, c, d);
        } else if (st == 9 && sd) {
            fprintf(f, " SHADER_CONFIG payload=%u attributes=%u\n", rd32(sd), rd32(sd + 4));
        } else if (st == 10 && sd) {
            fprintf(f, " PIPELINE_CONFIG max recursion=%u\n", rd32(sd));
        } else if ((st == 1 || st == 2) && sd) {
            ComRootSig *crs = (ComRootSig *)(uintptr_t)rd64(sd);
            fprintf(f, " %s_ROOT_SIGNATURE object=%p\n", st == 1 ? "GLOBAL" : "LOCAL", (void *)crs);
            const BD12RootSignature *rs = crs ? crs->rs : NULL;
            for (uint32_t k = 0; rs && k < rs->parameter_count; ++k) {
                const BD12RootParameter *rp = &rs->parameters[k];
                static const char *const type_names[] = { "TABLE", "CONSTANTS", "CBV", "SRV", "UAV" };
                fprintf(f, "      param %u %s vis=%u reg=%u space=%u dwords=%u ranges=%u", k, rp->type < 5 ? type_names[rp->type] : "?",
                        rp->visibility, rp->shader_register, rp->space, rp->dword_count, rp->range_count);
                for (uint32_t r = 0; r < rp->range_count; ++r)
                    fprintf(f, " [type%u n=%d base=%u space=%u off=%d]", rp->ranges[r].type, (int)rp->ranges[r].count,
                            rp->ranges[r].base_register, rp->ranges[r].space, (int)rp->ranges[r].offset);
                fprintf(f, "\n");
            }
            for (uint32_t k = 0; rs && k < rs->static_count; ++k)
                fprintf(f, "      static sampler reg=%u space=%u\n", rs->statics[k].reg, rs->statics[k].space);
        } else if (st == 7 && sd) {
            const uint8_t *target = (const uint8_t *)(uintptr_t)rd64(sd);
            fprintf(f, " ASSOCIATION to subobject at %p (type %u) exports:", (const void *)target, target ? rd32(target) : 0);
            const uint8_t *names = (const uint8_t *)(uintptr_t)rd64(sd + 16);
            for (uint32_t k = 0; names && k < rd32(sd + 8) && k < 64; ++k) {
                dxr_ascii((const uint8_t *)(uintptr_t)rd64(names + k * 8), a, sizeof(a));
                fprintf(f, " \"%s\"", a);
            }
            fprintf(f, "\n");
        } else if (st == 8 && sd) {
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd), a, sizeof(a));
            fprintf(f, " DXIL_ASSOCIATION subobject \"%s\" exports:", a);
            const uint8_t *names = (const uint8_t *)(uintptr_t)rd64(sd + 16);
            for (uint32_t k = 0; names && k < rd32(sd + 8) && k < 64; ++k) {
                dxr_ascii((const uint8_t *)(uintptr_t)rd64(names + k * 8), b, sizeof(b));
                fprintf(f, " \"%s\"", b);
            }
            fprintf(f, "\n");
        } else if (st == 6 && sd) {
            fprintf(f, " EXISTING_COLLECTION object=%p exports=%u\n", (void *)(uintptr_t)rd64(sd), rd32(sd + 8));
            const uint8_t *exports = (const uint8_t *)(uintptr_t)rd64(sd + 16);
            for (uint32_t k = 0; exports && k < rd32(sd + 8) && k < 64; ++k) {
                dxr_ascii((const uint8_t *)(uintptr_t)rd64(exports + k * 24), a, sizeof(a));
                dxr_ascii((const uint8_t *)(uintptr_t)rd64(exports + k * 24 + 8), b, sizeof(b));
                fprintf(f, "      export \"%s\" rename-from \"%s\"\n", a, b);
            }
        } else if (st == 0 && sd) {
            fprintf(f, " STATE_OBJECT_CONFIG flags=0x%x\n", rd32(sd));
        } else if (st == 12 && sd) {
            fprintf(f, " PIPELINE_CONFIG1 max recursion=%u flags=0x%x\n", rd32(sd), rd32(sd + 4));
        } else if (st == 3 && sd) {
            fprintf(f, " NODE_MASK 0x%x\n", rd32(sd));
        } else fprintf(f, "\n");
    }
    fclose(f);
}

/* ID3D12StateObject / ID3D12StateObjectProperties ---------------------------------- */
static const uint8_t iid_state_object[16] = IID(0x43, 0x69, 0x01, 0x47, 0xa8, 0xfc, 0x94, 0x45,
    0x93, 0xea, 0xaf, 0x25, 0x8b, 0x55, 0x34, 0x6d);
static const uint8_t iid_state_props[16] = IID(0x27, 0xa8, 0x5f, 0xde, 0xf9, 0x9b, 0x26, 0x4f,
    0x89, 0xff, 0xd7, 0xf5, 0x6f, 0xde, 0x38, 0x60);

static void so_free(ComDevice *dev, void *ptr)
{
    (void)dev;
    ComStateObject *so = ptr;
    bd12_rt_pipeline_destroy(so->rt);
    if (so->global_rs) com_release(so->global_rs);
    free(so);
}
static void so_destroy(ComObj *o) { com_defer(o->dev, so_free, o); }

static HR MS so_query(ComObj *s, const uint8_t *r, void **o)
{
    ComStateObject *so = (ComStateObject *)s;
    if (r && com_iid_equal(r, iid_state_props)) {
        if (!o) return HR_E_INVALIDARG;
        com_add_ref(s);
        *o = &so->props_vtable;
        return HR_OK;
    }
    return com_obj_query(s, r, o, iid_state_object, NULL);
}
#define SO_FROM_PROPS(p) ((ComStateObject *)((uint8_t *)(p) - offsetof(ComStateObject, props_vtable)))
static HR MS sop_query(void **p, const uint8_t *r, void **o)
{
    ComStateObject *so = SO_FROM_PROPS(p);
    if (r && com_iid_equal(r, iid_state_props)) {
        if (!o) return HR_E_INVALIDARG;
        com_add_ref(&so->obj);
        *o = p;
        return HR_OK;
    }
    return so_query(&so->obj, r, o);
}
static uint32_t MS sop_add_ref(void **p) { return com_add_ref(&SO_FROM_PROPS(p)->obj); }
static uint32_t MS sop_release(void **p) { return com_release(&SO_FROM_PROPS(p)->obj); }
static const void *MS sop_identifier(void **p, const uint16_t *name)
{
    static const uint8_t inert_identifier[32];        /* BEER_FAKE_CAPS state objects: a valid, empty identifier */
    if (!SO_FROM_PROPS(p)->rt && beer_fake_caps()) return inert_identifier;
    char ascii[128];
    dxr_ascii((const uint8_t *)name, ascii, sizeof(ascii));
    return bd12_rt_pipeline_identifier(SO_FROM_PROPS(p)->rt, ascii);
}
static uint64_t MS sop_shader_stack(void **p, const uint16_t *name) { (void)p; (void)name; return 2048; }
static uint64_t MS sop_pipeline_stack(void **p) { (void)p; return 8192; }
static void MS sop_set_pipeline_stack(void **p, uint64_t size) { (void)p; (void)size; }
static void *so_props_vtable[7] = {
    [0] = sop_query, [1] = sop_add_ref, [2] = sop_release, [3] = sop_identifier,
    [4] = sop_shader_stack, [5] = sop_pipeline_stack, [6] = sop_set_pipeline_stack,
};
static void *so_vtable[7] = {
    [0] = so_query, [1] = com_add_ref, [2] = com_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name,
};
/* GetDevice is slot 7; the state object has no methods of its own beyond ID3D12Object. */
static void *so_vtable8[8];

/* BEER_FAKE_CAPS: a state object with no pipeline; its rays are skipped and its identifiers are empty. */
static HR inert_state_object(ComDevice *self, const uint8_t *riid, void **out)
{
    ComStateObject *so = calloc(1, sizeof(*so));
    if (!so) return HR_E_OUTOFMEMORY;
    if (!so_vtable8[0]) {
        memcpy(so_vtable8, so_vtable, sizeof(so_vtable));
        so_vtable8[7] = (void *)com_obj_get_device;
    }
    so->props_vtable = so_props_vtable;
    com_obj_init(&so->obj, COM_PSO, so_vtable8, self, so_destroy);
    HR hr = so_query(&so->obj, riid ? riid : iid_state_object, out);
    com_release(&so->obj);
    return hr;
}

/* A local root signature as the shader-record arguments the translator needs (declaration order). Appended table
 * ranges get their real offset from the table start. Returns 0 when a parameter cannot be expressed. */
static int local_sig_from_rs(const BD12RootSignature *rs, BD12RtLocalSig *out)
{
    out->param_count = 0;
    if (!rs) return 1;
    if (rs->parameter_count > BD12_RT_LOCAL_MAX_PARAMS) return 0;
    if (rs->static_count) {
        static int logged;
        if (logged++ < 3) fprintf(stderr, "[BD12 RT] local root signature with %u static samplers: not supported yet\n", rs->static_count);
    }
    for (uint32_t k = 0; k < rs->parameter_count; ++k) {
        const BD12RootParameter *rp = &rs->parameters[k];
        BeerD3D12LocalParam *lp = &out->params[out->param_count++];
        memset(lp, 0, sizeof(*lp));
        lp->space = rp->space;
        lp->reg = rp->shader_register;
        switch (rp->type) {
        case 1: lp->kind = 0; lp->words = rp->dword_count; break;                 /* 32-bit constants */
        case 2: lp->kind = 1; lp->resource_class = 2; break;                      /* root CBV */
        case 3: lp->kind = 1; lp->resource_class = 0; break;                      /* root SRV */
        case 4: lp->kind = 1; lp->resource_class = 1; break;                      /* root UAV */
        case 0: {                                                                  /* descriptor table */
            lp->kind = 2;
            if (rp->range_count > BEER_D3D12_LOCAL_MAX_RANGES) return 0;
            uint32_t next = 0;
            for (uint32_t r = 0; r < rp->range_count; ++r) {
                const BD12DescriptorRange *dr = &rp->ranges[r];
                const uint32_t offset = dr->offset == BD12_RANGE_APPEND ? next : dr->offset;
                lp->ranges[r] = (BeerD3D12LocalRange){ dr->type, dr->space, dr->base_register, dr->count, offset };
                next = dr->count == UINT32_MAX ? offset : offset + dr->count;
            }
            lp->range_count = rp->range_count;
            break;
        }
        default: return 0;
        }
    }
    return 1;
}

static int add_local(BD12RtDesc *d, uint32_t *capacity, const char *export_name, const BD12RtLocalSig *sig)
{
    for (uint32_t i = 0; i < d->local_count; ++i)     /* the first association of an export wins */
        if (!strcmp(d->locals[i].export_name, export_name)) return 1;
    if (d->local_count == *capacity) {
        const uint32_t grown_capacity = *capacity ? *capacity * 2 : 8;
        BD12RtLocalSig *grown = realloc(d->locals, grown_capacity * sizeof(*grown));
        if (!grown) return 0;
        d->locals = grown;
        *capacity = grown_capacity;
    }
    BD12RtLocalSig *l = &d->locals[d->local_count++];
    *l = *sig;
    snprintf(l->export_name, sizeof(l->export_name), "%s", export_name);
    return 1;
}

static const BD12RtDesc *collection_desc(const void *object);   /* below: the ID3D12StateObject of a collection */

static HR MS dev_create_state_object(ComDevice *self, const uint8_t *desc,
                                     const uint8_t *riid, void **out)
{
    if (out) *out = NULL;
    if (!desc || !out) return HR_E_INVALIDARG;
    if (!self->bd->rt_enabled) return beer_fake_caps() ? inert_state_object(self, riid, out) : HR_E_NOTIMPL;
    dxr_dump_state_object(desc);
    const uint32_t count = rd32(desc + 4);
    const uint8_t *subs = (const uint8_t *)(uintptr_t)rd64(desc + 8);
    BD12RtDesc d;
    memset(&d, 0, sizeof(d));
    d.max_recursion = 1;
    ComObj *global_rs = NULL;
    uint32_t library_capacity = count, hit_group_capacity = count, local_capacity = 0;
    /* Existing collections (UE5 builds one per shader, then the pipeline from them) add their contents. */
    for (uint32_t i = 0; subs && i < count; ++i) {
        const uint8_t *sd = (const uint8_t *)(uintptr_t)rd64(subs + i * 16 + 8);
        const BD12RtDesc *c = rd32(subs + i * 16) == 6 && sd ? collection_desc((const void *)(uintptr_t)rd64(sd)) : NULL;
        if (c) { library_capacity += c->library_count; hit_group_capacity += c->hit_group_count; }
    }
    BD12RtLocalSig *pending = calloc(count ? count : 1, sizeof(*pending));   /* converted local root signatures */
    uint8_t *pending_state = calloc(count ? count : 1, 1);                     /* 1 converted, 2 also associated */
    d.libraries = calloc(library_capacity ? library_capacity : 1, sizeof(*d.libraries));
    d.hit_groups = calloc(hit_group_capacity ? hit_group_capacity : 1, sizeof(*d.hit_groups));
    if (!d.libraries || !d.hit_groups || !pending || !pending_state) goto fail;
    for (uint32_t i = 0; subs && i < count; ++i) {      /* local root signatures first: associations refer to them */
        const uint8_t *sd = (const uint8_t *)(uintptr_t)rd64(subs + i * 16 + 8);
        if (rd32(subs + i * 16) != 2 || !sd) continue;
        ComRootSig *crs = (ComRootSig *)(uintptr_t)rd64(sd);
        if (!local_sig_from_rs(crs ? crs->rs : NULL, &pending[i])) {
            fprintf(stderr, "[BD12 RT] local root signature with %u parameters cannot be expressed\n",
                    crs && crs->rs ? crs->rs->parameter_count : 0);
            goto fail;
        }
        pending_state[i] = 1;
    }
    for (uint32_t i = 0; subs && i < count; ++i) {
        const uint32_t st = rd32(subs + i * 16);
        const uint8_t *sd = (const uint8_t *)(uintptr_t)rd64(subs + i * 16 + 8);
        if (!sd) continue;
        if (st == 5) {
            const uint8_t *code = (const uint8_t *)(uintptr_t)rd64(sd);
            const uint64_t bytes = rd64(sd + 8);
            BD12RtLibrary *lib = &d.libraries[d.library_count];
            lib->code = code ? bd12_rt_intern_blob(code, (size_t)bytes) : NULL;
            lib->size = (size_t)bytes;
            if (!lib->code) goto fail;
            const uint32_t n = rd32(sd + 16);
            const uint8_t *exports = (const uint8_t *)(uintptr_t)rd64(sd + 24);
            if (n && exports) {
                lib->exports = calloc(n, sizeof(*lib->exports));
                if (!lib->exports) goto fail;
                lib->export_count = n;
                for (uint32_t k = 0; k < n; ++k) {
                    dxr_ascii((const uint8_t *)(uintptr_t)rd64(exports + k * 24), lib->exports[k].name, 128);
                    dxr_ascii((const uint8_t *)(uintptr_t)rd64(exports + k * 24 + 8), lib->exports[k].rename_from, 128);
                }
            }
            d.library_count++;
        } else if (st == 11) {
            BD12RtHitGroup *hg = &d.hit_groups[d.hit_group_count++];
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd), hg->name, 128);
            hg->type = rd32(sd + 8);
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd + 16), hg->any_hit, 128);
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd + 24), hg->closest_hit, 128);
            dxr_ascii((const uint8_t *)(uintptr_t)rd64(sd + 32), hg->intersection, 128);
        } else if (st == 9) {
            d.max_payload = rd32(sd);
            d.max_attributes = rd32(sd + 4);
        } else if (st == 10) {
            d.max_recursion = rd32(sd);
        } else if (st == 1) {
            ComRootSig *crs = (ComRootSig *)(uintptr_t)rd64(sd);
            if (crs) { global_rs = &crs->obj; d.global_root_signature = crs->rs; }
        } else if (st == 7) {                            /* SUBOBJECT_TO_EXPORTS_ASSOCIATION */
            const uint8_t *target = (const uint8_t *)(uintptr_t)rd64(sd);
            const uint32_t n = rd32(sd + 8);
            const uint8_t *names = (const uint8_t *)(uintptr_t)rd64(sd + 16);
            for (uint32_t j = 0; target && j < count; ++j) {
                if (subs + j * 16 != target || rd32(target) != 2 || !pending_state[j]) continue;
                pending_state[j] = 2;
                if (!n || !names) { if (!add_local(&d, &local_capacity, "", &pending[j])) goto fail; }
                for (uint32_t k = 0; k < n && names; ++k) {
                    char name[128];
                    dxr_ascii((const uint8_t *)(uintptr_t)rd64(names + k * 8), name, sizeof(name));
                    if (!add_local(&d, &local_capacity, name, &pending[j])) goto fail;
                }
            }
        } else if (st == 8) {
            static int logged;
            if (logged++ < 3) fprintf(stderr, "[BD12 RT] association to a subobject defined in DXIL: not supported yet\n");
        } else if (st == 6) {                            /* EXISTING_COLLECTION */
            const BD12RtDesc *c = collection_desc((const void *)(uintptr_t)rd64(sd));
            if (!c) { fprintf(stderr, "[BD12 RT] existing collection %p is not a Beer state object\n", (void *)(uintptr_t)rd64(sd)); goto fail; }
            if (rd32(sd + 8)) {
                static int logged;
                if (logged++ < 3) fprintf(stderr, "[BD12 RT] existing collection with an export list: every export is used\n");
            }
            for (uint32_t k = 0; k < c->library_count; ++k) {
                BD12RtLibrary *lib = &d.libraries[d.library_count];
                *lib = c->libraries[k];
                lib->exports = NULL;
                if (c->libraries[k].export_count) {
                    lib->exports = malloc(c->libraries[k].export_count * sizeof(*lib->exports));
                    if (!lib->exports) goto fail;
                    memcpy(lib->exports, c->libraries[k].exports, c->libraries[k].export_count * sizeof(*lib->exports));
                }
                d.library_count++;
            }
            for (uint32_t k = 0; k < c->hit_group_count; ++k) d.hit_groups[d.hit_group_count++] = c->hit_groups[k];
            for (uint32_t k = 0; k < c->local_count; ++k)
                if (!add_local(&d, &local_capacity, c->locals[k].export_name, &c->locals[k])) goto fail;
            if (c->max_payload > d.max_payload) d.max_payload = c->max_payload;
            if (c->max_attributes > d.max_attributes) d.max_attributes = c->max_attributes;
            if (c->max_recursion > d.max_recursion) d.max_recursion = c->max_recursion;
            if (!d.global_root_signature) d.global_root_signature = c->global_root_signature;
        }
    }
    /* A local root signature with no association is the default for exports that have none. */
    for (uint32_t j = 0; subs && j < count; ++j)
        if (pending_state[j] == 1 && pending[j].param_count && !add_local(&d, &local_capacity, "", &pending[j])) goto fail;
    free(pending);
    free(pending_state);
    pending = NULL;
    pending_state = NULL;
    if (!d.library_count) goto fail;
    ComStateObject *so = calloc(1, sizeof(*so));
    if (!so) goto fail;
    so->rt = bd12_rt_pipeline_create(self->bd, &d);
    if (!so->rt) { free(so); goto fail; }
    if (global_rs) { com_add_ref(global_rs); so->global_rs = global_rs; }
    if (!so_vtable8[0]) {
        memcpy(so_vtable8, so_vtable, sizeof(so_vtable));
        so_vtable8[7] = (void *)com_obj_get_device;
    }
    so->props_vtable = so_props_vtable;
    com_obj_init(&so->obj, COM_PSO, so_vtable8, self, so_destroy);
    if (riid && !com_iid_equal(riid, iid_state_object) && !com_iid_equal(riid, iid_state_props) &&
        !com_iid_equal(riid, com_iid_iunknown)) {
        com_release(&so->obj);
        return HR_E_NOINTERFACE;
    }
    HR hr = so_query(&so->obj, riid ? riid : iid_state_object, out);
    com_release(&so->obj);
    {   static unsigned created;
        ++created;
        if (getenv("BEER_DXR_PROBE")) {            /* which state object is which, and who created it */
            extern __thread uint64_t g_dispatch_incoming_return;
            fprintf(stderr, "[DXR] CreateStateObject #%u -> %p (libraries=%u, guest caller 0x%llx)\n", created, (void *)*out,
                    d.library_count, (unsigned long long)g_dispatch_incoming_return);
        } else if (created % 500 == 0 || created == 1) fprintf(stderr, "[DXR] CreateStateObject: %u created so far\n", created);
    }
    return hr;
fail:
    {   static unsigned failed;
        if (failed++ < 10) fprintf(stderr, "[DXR] CreateStateObject FAILED (#%u): libraries=%u hit_groups=%u subobjects=%u\n", failed, d.library_count, d.hit_group_count, count);
    }
    for (uint32_t i = 0; i < d.library_count; ++i) free(d.libraries[i].exports);
    free(d.libraries);
    free(d.hit_groups);
    free(d.locals);
    free(pending);
    free(pending_state);
    return beer_fake_caps() ? inert_state_object(self, riid, out) : HR_E_FAIL;
}

/* ID3D12Device7::AddToStateObject(desc, parent, riid, out): a new state object holding the parent's contents plus the
 * added subobjects, built as CreateStateObject builds one with the parent as an existing collection (UE5 grows its ray
 * tracing pipelines this way; E_NOTIMPL was fatal for PBZ). D3D12 keeps the parent's shader identifiers valid in the
 * result; here the result has its own identifiers, which UE queries from the grown object. */
static HR MS dev_add_to_state_object(ComDevice *self, const uint8_t *desc, ComObj *parent, const uint8_t *riid, void **out)
{
    if (out) *out = NULL;
    if (!desc || !parent || !out) return HR_E_INVALIDARG;
    const uint32_t count = rd32(desc + 4);
    const uint8_t *subs = (const uint8_t *)(uintptr_t)rd64(desc + 8);
    uint8_t *merged = calloc((size_t)count + 1, 16);
    if (!merged) return HR_E_OUTOFMEMORY;
    if (count && subs) memcpy(merged, subs, (size_t)count * 16);
    struct { uint64_t collection; uint32_t export_count, pad; uint64_t exports; } existing = {
        (uint64_t)(uintptr_t)parent, 0, 0, 0 };
    const uint32_t existing_type = 6;                     /* D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION */
    memcpy(merged + (size_t)count * 16, &existing_type, 4);
    const uint64_t existing_ptr = (uint64_t)(uintptr_t)&existing;
    memcpy(merged + (size_t)count * 16 + 8, &existing_ptr, 8);
    uint8_t merged_desc[16];
    memcpy(merged_desc, desc, 4);                         /* the type of the result (a pipeline, as its parent) */
    const uint32_t merged_count = count + 1;
    memcpy(merged_desc + 4, &merged_count, 4);
    const uint64_t merged_ptr = (uint64_t)(uintptr_t)merged;
    memcpy(merged_desc + 8, &merged_ptr, 8);
    const HR hr = dev_create_state_object(self, merged_desc, riid, out);
    free(merged);
    {   static unsigned grown;
        if (grown++ < 5 || getenv("BEER_DXR_PROBE"))
            fprintf(stderr, "[DXR] AddToStateObject #%u (+%u subobjects) -> 0x%x\n", grown, count, (unsigned)hr);
    }
    return hr;
}

/* The description of a state object the application passes back as an existing collection: either of its two
 * interfaces (ID3D12StateObject or ID3D12StateObjectProperties). */
static const BD12RtDesc *collection_desc(const void *object)
{
    if (!object) return NULL;
    void **vtable = *(void ***)object;
    const ComStateObject *so = vtable == so_vtable8 ? (const ComStateObject *)object :
                               vtable == so_props_vtable ? SO_FROM_PROPS((void **)object) : NULL;
    return so && so->rt ? bd12_rt_pipeline_desc(so->rt) : NULL;
}
static HR MS dev_create_committed1(ComDevice *self, const uint8_t *props,
                                   uint32_t flags, const uint8_t *desc,
                                   uint32_t state, const void *clear,
                                   const void *session, const uint8_t *riid,
                                   void **out)
{
    (void)session;
    return dev_create_committed(self, props, flags, desc, state, clear, riid, out);
}
static HR MS dev_create_heap1(ComDevice *self, const uint8_t *desc,
                              const void *session, const uint8_t *riid,
                              void **out)
{
    (void)session;
    return dev_create_heap(self, desc, riid, out);
}
/* ID3D12Device5::GetRaytracingAccelerationStructurePrebuildInfo */
static void MS dev_rt_prebuild(ComDevice *self, const void *inputs, uint64_t *info)
{
    uint64_t sizes[3] = { 0, 0, 0 };
    if (self->bd->rt_enabled) bd12_rt_prebuild(self->bd, inputs, sizes);
    else if (beer_fake_caps()) sizes[0] = sizes[1] = sizes[2] = 65536;   /* buffers the title can allocate */
    memcpy(info, sizes, sizeof(sizes));
}
static uint32_t MS dev_check_matching_identifier(void) { return 0; /* compatible */ }
static void MS dev_remove_device(void) {}

/* ID3D12Device4::CreateCommandList1(NodeMask, Type, Flags, riid, ppCommandList): a list that starts CLOSED. It is
 * built over a private allocator (the list keeps it alive) and closed straight away; the caller Reset()s it with
 * its own allocator before recording. */
static HR MS dev_create_list1(ComDevice *self, uint32_t node, uint32_t type, uint32_t flags,
                              const uint8_t *riid, void **out)
{
    (void)node; (void)flags;
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    void *allocator = NULL;
    HR hr = com_create_allocator(self, type, com_iid_iunknown, &allocator);
    if (hr != HR_OK || !allocator) return hr ? hr : HR_E_FAIL;
    void *list = NULL;
    hr = com_create_list(self, type, allocator, NULL, riid, &list);
    com_release(allocator);                        /* the list holds its own reference */
    if (hr != HR_OK || !list) return hr ? hr : HR_E_FAIL;
    void **vtable = *(void ***)list;
    ((HR (MS *)(void *))vtable[9])(list);          /* ID3D12GraphicsCommandList::Close */
    *out = list;
    return HR_OK;
}

/* ID3D12Device5 meta commands: none are exposed (vendor GPU decompression etc.). */
static HR MS dev_enumerate_meta_commands(ComDevice *self, uint32_t *count, void *descs)
{
    (void)self; (void)descs;
    if (count) *count = 0;
    return HR_OK;
}
static HR MS dev_meta_command_invalid(void) { return HR_E_INVALIDARG; }

/* GetResourceAllocationInfo1 (RESOURCE_DESC, 56 bytes) / 2 (RESOURCE_DESC1, 64 bytes: the same fields plus the
 * sampler feedback mip region): the combined allocation, and each resource's offset in it when asked. */
static void *dev_allocation_info_strided(ComDevice *self, uint64_t *result, uint32_t mask, uint32_t count,
                                         const uint8_t *descs, size_t stride, uint64_t *info1)
{
    uint64_t total = 0, max_align = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t one[2];
        if (stride == 64) t_desc1 = descs + (size_t)i * stride;   /* GetResourceAllocationInfo2: DESC1 */
        dev_get_allocation_info(self, one, mask, 1, descs + (size_t)i * stride);
        t_desc1 = NULL;
        const uint64_t offset = align_up(total, one[1]);
        if (info1) { info1[i * 3] = offset; info1[i * 3 + 1] = one[1]; info1[i * 3 + 2] = one[0]; }
        total = offset + one[0];
        if (one[1] > max_align) max_align = one[1];
    }
    if (!max_align) max_align = 65536;
    result[0] = align_up(total, max_align);
    result[1] = max_align;
    return result;
}
static void *MS dev_get_allocation_info1(ComDevice *self, uint64_t *result, uint32_t mask, uint32_t count,
                                         const uint8_t *descs, uint64_t *info1)
{ return dev_allocation_info_strided(self, result, mask, count, descs, 56, info1); }
static void *MS dev_get_allocation_info2(ComDevice *self, uint64_t *result, uint32_t mask, uint32_t count,
                                         const uint8_t *descs, uint64_t *info1)
{ return dev_allocation_info_strided(self, result, mask, count, descs, 64, info1); }

/* Device6: background shader optimisation has nothing to schedule. */
static HR MS dev_set_background_processing(ComDevice *self, uint32_t mode, uint32_t action, uint64_t event,
                                          int32_t *further)
{ (void)self; (void)mode; (void)action; (void)event; if (further) *further = 0; return HR_OK; }

/* Device8: RESOURCE_DESC1 variants of committed/placed resources and footprints. */
static HR MS dev_create_committed2(ComDevice *self, const uint8_t *props, uint32_t flags, const uint8_t *desc1,
                                   uint32_t state, const void *clear, const void *session, const uint8_t *riid,
                                   void **out)
{
    t_desc1 = desc1;
    const HR hr = dev_create_committed1(self, props, flags, desc1, state, clear, session, riid, out);
    t_desc1 = NULL;
    return hr;
}
static HR MS dev_create_placed1(ComDevice *self, ComHeap *heap, uint64_t offset, const uint8_t *desc1,
                                uint32_t state, const void *clear, const uint8_t *riid, void **out)
{
    t_desc1 = desc1;
    const HR hr = dev_create_placed(self, heap, offset, desc1, state, clear, riid, out);
    t_desc1 = NULL;
    return hr;
}
static void MS dev_get_footprints1(ComDevice *self, const uint8_t *desc1, uint32_t first, uint32_t count,
                                   uint64_t base, uint8_t *layouts, uint32_t *rows, uint64_t *row_sizes,
                                   uint64_t *total)
{
    t_desc1 = desc1;
    dev_get_footprints(self, desc1, first, count, base, layouts, rows, row_sizes, total);
    t_desc1 = NULL;
}
/* Device10: the Device8 creation calls with an initial enhanced-barrier layout in place of a resource state (buffers
 * are created UNDEFINED, i.e. COMMON). Castable formats need nothing more: textures are created MUTABLE_FORMAT (no
 * relaxed casting between block-compressed and uncompressed formats is offered, see OPTIONS12). */
static HR MS dev_create_committed3(ComDevice *self, const uint8_t *props, uint32_t flags, const uint8_t *desc1,
                                   uint32_t layout, const void *clear, const void *session, uint32_t castable_count,
                                   const uint32_t *castable, const uint8_t *riid, void **out)
{
    (void)castable_count; (void)castable;
    return dev_create_committed2(self, props, flags, desc1, bd12_state_for_barrier_layout(layout), clear, session,
                                 riid, out);
}
static HR MS dev_create_placed2(ComDevice *self, ComHeap *heap, uint64_t offset, const uint8_t *desc1, uint32_t layout,
                                const void *clear, uint32_t castable_count, const uint32_t *castable,
                                const uint8_t *riid, void **out)
{
    (void)castable_count; (void)castable;
    return dev_create_placed1(self, heap, offset, desc1, bd12_state_for_barrier_layout(layout), clear, riid, out);
}
static HR MS dev_create_reserved2(ComDevice *self, const uint8_t *desc, uint32_t layout, const void *clear,
                                  const void *session, uint32_t castable_count, const uint32_t *castable,
                                  const uint8_t *riid, void **out)
{
    (void)session; (void)castable_count; (void)castable;
    return dev_create_reserved(self, desc, bd12_state_for_barrier_layout(layout), clear, riid, out);
}

/* ID3D12Device8::CreateSamplerFeedbackUnorderedAccessView(targeted texture, feedback map, destination): a storage
 * image view of the feedback map (R64_UINT, see bd12_feedback_padded_extent). The targeted texture is the shader's paired
 * SRV, bound separately; WriteSamplerFeedback* reads its size and mip count from that SRV. */
static void MS dev_create_feedback_uav(ComDevice *self, ComResource *targeted, ComResource *feedback, uint64_t dest)
{
    (void)targeted;
    if (!dest) return;
    clear_descriptor(dest);
    if (feedback && feedback->image && is_feedback_format(feedback->dxgi_format)) {
        BD12DescriptorHeap heap = temp_heap(self, dest);
        const uint32_t layers = feedback->depth_or_layers ? feedback->depth_or_layers : 1;
        bd12_descriptor_write_image_uav(&heap, 0, feedback->image,
                                        layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
                                        VK_FORMAT_R64_UINT, 0, 0, layers);
    }
    bd12_heap_written((const void *)(uintptr_t)dest, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
}

/* Device9: queues ignore the creator id; driver shader caches are not offered (as on drivers without them). */
static HR MS dev_create_queue1(ComDevice *self, const uint32_t *desc, const uint8_t *creator, const uint8_t *riid,
                               void **out)
{ (void)creator; return dev_create_queue(self, desc, riid, out); }
static HR MS dev_create_shader_cache_session(ComDevice *self, const void *desc, const uint8_t *riid, void **out)
{ (void)self; (void)desc; (void)riid; if (out) *out = NULL; return 0x887a0004u; /* DXGI_ERROR_UNSUPPORTED */ }
static HR MS dev_shader_cache_control(ComDevice *self, uint32_t kinds, uint32_t control)
{ (void)self; (void)kinds; (void)control; return 0x887a0004u; }

static HR MS dev_create_shared_handle(ComDevice *self, ComObj *object, const void *attributes, uint32_t access,
                                      const uint16_t *name, uint64_t *handle)
{
    (void)self; (void)attributes; (void)access; (void)name;
    if (handle) *handle = 0;
    fprintf(stderr, "[BD12] CreateSharedHandle(object=%p kind=%u) -> E_NOTIMPL\n", (void *)object, object ? object->kind : 0);
    return HR_E_NOTIMPL;
}
static HR MS dev_open_shared_handle(ComDevice *self, uint64_t handle, const uint8_t *riid, void **out)
{
    (void)self; (void)riid;
    if (out) *out = NULL;
    fprintf(stderr, "[BD12] OpenSharedHandle(0x%llx) -> E_NOTIMPL\n", (unsigned long long)handle);
    return HR_E_NOTIMPL;
}
static HR MS dev_open_shared_handle_by_name(ComDevice *self, const uint16_t *name, uint32_t access, uint64_t *handle)
{
    (void)self; (void)name; (void)access;
    if (handle) *handle = 0;
    fprintf(stderr, "[BD12] OpenSharedHandleByName -> E_NOTIMPL\n");
    return HR_E_NOTIMPL;
}

static HR MS dev_create_pipeline_library(ComDevice *self, const void *blob, uint64_t size, const uint8_t *riid,
                                         void **out) { return com_create_pipeline_library(self, blob, (size_t)size, riid, out); }

static void *device_vtable[79] __attribute__((used)) = {
    [0] = dev_query, [1] = dev_add_ref, [2] = dev_release,
    [3] = com_obj_get_private, [4] = com_obj_set_private, [5] = com_obj_set_private_iface,
    [6] = com_obj_set_name, [7] = dev_node_count, [8] = dev_create_queue,
    [9] = dev_create_allocator, [10] = dev_create_graphics_pso,
    [11] = dev_create_compute_pso, [12] = dev_create_list,
    [13] = dev_check_feature, [14] = dev_create_descriptor_heap,
    [15] = dev_increment_size, [16] = dev_create_root_signature,
    [17] = dev_create_cbv, [18] = dev_create_srv, [19] = dev_create_uav,
    [20] = dev_create_rtv, [21] = dev_create_dsv, [22] = dev_create_sampler,
    [23] = dev_copy_descriptors, [24] = dev_copy_descriptors_simple,
    [25] = dev_get_allocation_info, [26] = dev_get_custom_heap_props,
    [27] = dev_create_committed, [28] = dev_create_heap,
    [29] = dev_create_placed, [30] = dev_create_reserved, [31] = dev_create_shared_handle,
    [32] = dev_open_shared_handle, [33] = dev_open_shared_handle_by_name, [34] = dev_make_resident, [35] = dev_evict,
    [36] = dev_create_fence, [37] = dev_removed_reason,
    [38] = dev_get_footprints, [39] = dev_create_query_heap, [40] = obj_ok,
    [41] = dev_create_command_signature, [42] = dev_get_resource_tiling,
    [43] = dev_get_luid, [44] = dev_create_pipeline_library, [45] = dev_set_event_multiple,
    [46] = dev_set_residency_priority, [47] = dev_create_pso,
    /* Device3 */ [48] = obj_notimpl, [49] = obj_notimpl, [50] = dev_enqueue_make_resident,
    /* Device4 */ [51] = dev_create_list1, [52] = obj_notimpl,
    [53] = dev_create_committed1, [54] = dev_create_heap1,
    [55] = obj_notimpl, [56] = dev_get_allocation_info1,
    /* Device5 */ [57] = obj_notimpl, [58] = dev_remove_device,
    [59] = dev_enumerate_meta_commands, [60] = dev_meta_command_invalid, [61] = dev_meta_command_invalid,
    [62] = dev_create_state_object, [63] = dev_rt_prebuild,
    [64] = dev_check_matching_identifier,
    /* Device6 */ [65] = dev_set_background_processing,
    /* Device7 */ [66] = dev_add_to_state_object, [67] = obj_notimpl,
    /* Device8 */ [68] = dev_get_allocation_info2, [69] = dev_create_committed2, [70] = dev_create_placed1,
    [71] = dev_create_feedback_uav, [72] = dev_get_footprints1,
    /* Device9 */ [73] = dev_create_shader_cache_session, [74] = dev_shader_cache_control, [75] = dev_create_queue1,
    /* Device10 */ [76] = dev_create_committed3, [77] = dev_create_placed2, [78] = dev_create_reserved2,
};

/* Diagnostics (BEER_API_RING=1): the device's vtable with every method reported to the loader's per-thread call ring
 * before and after it runs. Used only when the loader installs the callbacks. */
static void (*g_call_enter)(uint32_t slot, const uint64_t *r9_r8_rdx_rcx, uint64_t from);
static void (*g_call_leave)(uint32_t slot, uint64_t result);
void bd12_com_set_call_ring(void (*enter)(uint32_t, const uint64_t *, uint64_t), void (*leave)(uint32_t, uint64_t))
{ g_call_enter = enter; g_call_leave = leave; }
static void MS __attribute__((used)) bd12_ring_enter(uint32_t slot, const uint64_t *saved, uint64_t from)
{ g_call_enter(slot, saved, from); }
static void MS __attribute__((used)) bd12_ring_leave(uint32_t slot, uint64_t result) { g_call_leave(slot, result); }
static void *traced_device_vtable[79];
extern const char bd12_ring_thunks[];
#define BD12_RING_THUNK_SIZE 16
__asm__(
    ".text\n.balign 16\nbd12_ring_thunks:\n"
    ".set bd12_ring_slot,0\n"
    ".rept 79\n"
    "  .balign 16\n"
    "  mov $bd12_ring_slot,%eax\n"
    "  jmp bd12_ring_common\n"
    "  .set bd12_ring_slot,bd12_ring_slot+1\n"
    ".endr\n"
    ".balign 16\nbd12_ring_common:\n"
    "  push %rcx\n  push %rdx\n  push %r8\n  push %r9\n"
    "  sub $0x28,%rsp\n"
    "  mov %rax,0x20(%rsp)\n"
    "  mov %eax,%ecx\n"
    "  lea 0x28(%rsp),%rdx\n"
    "  mov 0x48(%rsp),%r8\n"
    "  call bd12_ring_enter\n"
    "  mov 0x20(%rsp),%rax\n"
    "  add $0x28,%rsp\n"
    "  pop %r9\n  pop %r8\n  pop %rdx\n  pop %rcx\n"
    "  sub $0x98,%rsp\n"
    "  mov %rax,0x80(%rsp)\n"
    ".irp off,0,8,16,24,32,40,48,56,64,72,80,88\n"
    "  mov 0xc0+\\off(%rsp),%r10\n"
    "  mov %r10,0x20+\\off(%rsp)\n"
    ".endr\n"
    "  lea device_vtable(%rip),%r11\n"
    "  call *(%r11,%rax,8)\n"
    "  mov %rax,0x88(%rsp)\n"
    "  mov 0x80(%rsp),%rcx\n"
    "  mov %rax,%rdx\n"
    "  call bd12_ring_leave\n"
    "  mov 0x88(%rsp),%rax\n"
    "  add $0x98,%rsp\n"
    "  ret\n");
static void *const *device_vtable_in_use(void)
{
    if (!g_call_enter || !g_call_leave) return device_vtable;
    for (uint32_t i = 0; i < 79; ++i)
        traced_device_vtable[i] = (void *)(uintptr_t)(bd12_ring_thunks + i * BD12_RING_THUNK_SIZE);
    return traced_device_vtable;
}

/* DXGI swap chain (IDXGISwapChain1-4) over BD12 textures ---------------------------------------------------- */
static const uint8_t iid_dxgi_object[16] = IID(0xb8, 0x2f, 0xc2, 0xae, 0xf3, 0x76, 0x39, 0x46, 0x9b, 0xe0, 0x28, 0xeb, 0x43, 0xa6, 0x7a, 0x2e);
static const uint8_t iid_dxgi_subobject[16] = IID(0x79, 0x03, 0x3e, 0x3d, 0xde, 0xf9, 0x58, 0x4d, 0xbb, 0x6c, 0x18, 0xd6, 0x29, 0x92, 0xf1, 0xa6);
static const uint8_t iid_swapchain[16] = IID(0xa0, 0x36, 0x0d, 0x31, 0xe7, 0xd2, 0x0a, 0x4c, 0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a);
static const uint8_t iid_swapchain1[16] = IID(0xf7, 0x45, 0x0a, 0x79, 0x42, 0x0d, 0x76, 0x48, 0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa);
static const uint8_t iid_swapchain2[16] = IID(0xc4, 0x2a, 0xbe, 0xa8, 0x9f, 0x19, 0x46, 0x49, 0xb3, 0x31, 0x79, 0x59, 0x9f, 0xb9, 0x8d, 0xe7);
static const uint8_t iid_swapchain3[16] = IID(0xdb, 0x9b, 0xd9, 0x94, 0xf8, 0xf1, 0xb0, 0x4a, 0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1);
static const uint8_t iid_swapchain4[16] = IID(0x5a, 0x5d, 0x58, 0x3d, 0x4a, 0xbd, 0x9e, 0x48, 0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb);

#define COM_SWAPCHAIN_KIND (COM_KIND_COUNT + 1)
#define SC_MAX_BUFFERS 16
#define HR_DXGI_INVALID_CALL UINT64_C(0x887a0001)

typedef struct ComSwapChain {
    ComObj obj;
    ComQueue *queue;
    uint64_t hwnd;
    uint32_t width, height, format, buffer_count, flags, usage, swap_effect, windowed;
    uint32_t sample_count, sample_quality;
    ComResource *buffers[SC_MAX_BUFFERS];
    uint32_t index, present_count, max_latency, fullscreen, source_w, source_h;
    uint64_t waitable;
    int waitable_is_semaphore;
} ComSwapChain;

static uint64_t (*g_event_factory)(void);
static void *g_dxgi_factory_object;
void bd12_com_set_event_factory(uint64_t (*fn)(void)) { g_event_factory = fn; }
static uint64_t (*g_latency_create)(uint32_t, uint32_t);
static void (*g_latency_release)(uint64_t, uint32_t);
static void (*g_latency_close)(uint64_t);
void bd12_com_set_latency_semaphore(uint64_t (*create)(uint32_t, uint32_t), void (*release_bounded)(uint64_t, uint32_t),
                                    void (*close)(uint64_t))
{
    g_latency_create = create; g_latency_release = release_bounded; g_latency_close = close;
}
void bd12_com_set_dxgi_factory(void *factory) { g_dxgi_factory_object = factory; }
/* The loader's IDXGIOutput for the one monitor: GetContainingOutput answers it, as Windows answers the output the
 * window is on. RE Engine leaves borderless and fullscreen modes (back to a captioned window) when it gets none. */
static void *g_dxgi_output_object;
void bd12_com_set_dxgi_output(void *output) { g_dxgi_output_object = output; }
void *bd12_com_dxgi_output_ref(void)
{
    return g_dxgi_output_object;            /* process-lifetime; its AddRef/Release do not count */
}

static void swapchain_release_buffers(ComSwapChain *sc)
{
    for (uint32_t i = 0; i < SC_MAX_BUFFERS; ++i)
        if (sc->buffers[i]) { com_release(&sc->buffers[i]->obj); sc->buffers[i] = NULL; }
}

static HR swapchain_create_buffers(ComSwapChain *sc)
{
    ComDevice *dev = sc->queue->obj.dev;
    for (uint32_t i = 0; i < sc->buffer_count; ++i) {
        uint8_t props[20] = {0}, desc[56] = {0};
        uint32_t heap_default = 1, one = 1, flags = 1;                    /* ALLOW_RENDER_TARGET */
        if (sc->usage & 0x80) flags |= 4;                                 /* DXGI_USAGE_UNORDERED_ACCESS */
        uint32_t dimension = 3;                                           /* TEXTURE2D */
        uint64_t width = sc->width;
        uint16_t depth = 1, mips = 1;
        memcpy(props, &heap_default, 4);
        memcpy(desc, &dimension, 4);
        memcpy(desc + 16, &width, 8);
        memcpy(desc + 24, &sc->height, 4);
        memcpy(desc + 28, &depth, 2);
        memcpy(desc + 30, &mips, 2);
        memcpy(desc + 32, &sc->format, 4);
        memcpy(desc + 36, &one, 4);
        memcpy(desc + 48, &flags, 4);
        void *out = NULL;
        HR hr = create_resource(dev, NULL, 0, props, 0, desc, 0 /* COMMON == PRESENT */, iid_resource, &out);
        if (hr != HR_OK || !out) {
            swapchain_release_buffers(sc);
            return hr ? hr : HR_E_FAIL;
        }
        sc->buffers[i] = out;
    }
    return HR_OK;
}

static void swapchain_destroy(ComObj *o)
{
    ComSwapChain *sc = (ComSwapChain *)o;
    swapchain_release_buffers(sc);
    if (sc->waitable && sc->waitable_is_semaphore && g_latency_close) g_latency_close(sc->waitable);
    if (sc->queue) com_release(&sc->queue->obj);
    free(sc);
}

static HR MS sc_query(ComSwapChain *sc, const uint8_t *riid, void **out)
{
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!riid) return HR_E_NOINTERFACE;
    if (com_iid_equal(riid, com_iid_iunknown) || com_iid_equal(riid, iid_dxgi_object) ||
        com_iid_equal(riid, iid_dxgi_subobject) || com_iid_equal(riid, iid_swapchain) ||
        com_iid_equal(riid, iid_swapchain1) || com_iid_equal(riid, iid_swapchain2) ||
        com_iid_equal(riid, iid_swapchain3) || com_iid_equal(riid, iid_swapchain4)) {
        com_add_ref(&sc->obj);
        *out = sc;
        return HR_OK;
    }
    if (getenv("BEER_COM_DIAGNOSTICS"))
        fprintf(stderr, "[BD12 QI] swapchain refused %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
                riid[3], riid[2], riid[1], riid[0], riid[5], riid[4], riid[7], riid[6], riid[8], riid[9],
                riid[10], riid[11], riid[12], riid[13], riid[14], riid[15]);
    return HR_E_NOINTERFACE;
}
static uint32_t MS sc_add_ref(ComSwapChain *sc) { return com_add_ref(&sc->obj); }
static uint32_t MS sc_release(ComSwapChain *sc) { return com_release(&sc->obj); }
static HR MS sc_set_private(ComSwapChain *sc, const uint8_t *g, uint32_t n, const void *d) { (void)sc; (void)g; (void)n; (void)d; return HR_OK; }
static HR MS sc_set_private_iface(ComSwapChain *sc, const uint8_t *g, void *i) { (void)sc; (void)g; (void)i; return HR_OK; }
static HR MS sc_get_private(ComSwapChain *sc, const uint8_t *g, uint32_t *n, void *d) { (void)sc; (void)g; (void)d; if (n) *n = 0; return HR_NOT_FOUND; }
static HR MS sc_get_parent(ComSwapChain *sc, const uint8_t *riid, void **out)
{
    (void)sc; (void)riid;
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!g_dxgi_factory_object) return HR_E_NOINTERFACE;
    *out = g_dxgi_factory_object;           /* the loader's factory is process-lifetime */
    return HR_OK;
}
static HR MS sc_get_device(ComSwapChain *sc, const uint8_t *riid, void **out)
{
    if (!out) return HR_E_INVALIDARG;
    if (com_iid_equal(riid, iid_queue)) return com_obj_query(&sc->queue->obj, riid, out, iid_queue, NULL);
    return com_obj_query(&sc->queue->obj.dev->obj, riid, out, iid_device, iid_device1);
}

static HR MS sc_present(ComSwapChain *sc, uint32_t sync, uint32_t flags)
{
    (void)sync; (void)flags;
    if (fence_diag() && (sc->present_count < 5 || sc->present_count % 300 == 0))
        fprintf(stderr, "[FENCE] swapchain %p Present #%u sync=%u flags=0x%x presenter=%p\n", (void *)sc,
                sc->present_count, sync, flags, (void *)g_presenter);
    /* DXGI_PRESENT_TEST only asks whether presenting would succeed (occlusion probe): it neither shows the
     * back buffer nor advances the buffer index. Treating it as a real present doubles every frame. */
    if (flags & 0x1u) return HR_OK;
    bd12_hitch_present();
    ComResource *texture = sc->buffers[sc->index % (sc->buffer_count ? sc->buffer_count : 1)];
    HR hr = HR_E_FAIL;
    if (texture) {                      /* in queue order: held behind any held work of the swapchain's queue */
        com_add_ref(&texture->obj);
        QueueOp op = { .kind = QUEUE_OP_PRESENT, .texture = texture };
        hr = queue_push(sc->queue, &op);
    }
    sc->index = (sc->index + 1) % (sc->buffer_count ? sc->buffer_count : 1);
    ++sc->present_count;
    /* A queued frame returns its latency slot (bounded by the maximum frame latency). */
    if (sc->waitable_is_semaphore && g_latency_release) g_latency_release(sc->waitable, sc->max_latency);
    return hr == HR_E_NOTIMPL ? HR_OK : hr;     /* no presenter attached: nothing to show, not an error */
}
static HR MS sc_present1(ComSwapChain *sc, uint32_t sync, uint32_t flags, const void *params)
{
    (void)params;
    return sc_present(sc, sync, flags);
}
static HR MS sc_get_buffer(ComSwapChain *sc, uint32_t index, const uint8_t *riid, void **out)
{
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (index >= sc->buffer_count || !sc->buffers[index]) return HR_DXGI_INVALID_CALL;
    return com_obj_query(&sc->buffers[index]->obj, riid, out, iid_resource, NULL);
}
static HR MS sc_set_fullscreen(ComSwapChain *sc, int32_t fullscreen, void *target)
{
    (void)target;
    sc->fullscreen = fullscreen != 0;
    return HR_OK;
}
static HR MS sc_get_fullscreen(ComSwapChain *sc, int32_t *fullscreen, void **target)
{
    if (fullscreen) *fullscreen = (int32_t)sc->fullscreen;
    if (target) *target = sc->fullscreen ? bd12_com_dxgi_output_ref() : NULL;
    return HR_OK;
}
static HR MS sc_get_desc(ComSwapChain *sc, uint8_t *d)
{
    if (!d) return HR_E_INVALIDARG;
    memset(d, 0, 72);
    uint32_t one = 1, zero = 0, sixty = 60;
    memcpy(d + 0, &sc->width, 4); memcpy(d + 4, &sc->height, 4);
    memcpy(d + 8, &sixty, 4); memcpy(d + 12, &one, 4);
    memcpy(d + 16, &sc->format, 4); memcpy(d + 20, &zero, 4); memcpy(d + 24, &zero, 4);
    memcpy(d + 28, &sc->sample_count, 4); memcpy(d + 32, &sc->sample_quality, 4);
    memcpy(d + 36, &sc->usage, 4); memcpy(d + 40, &sc->buffer_count, 4);
    memcpy(d + 48, &sc->hwnd, 8);
    uint32_t windowed = sc->fullscreen ? 0 : 1;
    memcpy(d + 56, &windowed, 4); memcpy(d + 60, &sc->swap_effect, 4); memcpy(d + 64, &sc->flags, 4);
    return HR_OK;
}
static HR swapchain_resize(ComSwapChain *sc, uint32_t count, uint32_t w, uint32_t h, uint32_t format,
                           uint32_t flags)
{
    uint32_t old_count = sc->buffer_count, old_w = sc->width, old_h = sc->height, old_fmt = sc->format;
    if (count) sc->buffer_count = count > SC_MAX_BUFFERS ? SC_MAX_BUFFERS : count;
    if (w) sc->width = w;
    if (h) sc->height = h;
    if (format) sc->format = format;
    sc->flags = flags;
    swapchain_release_buffers(sc);
    HR hr = swapchain_create_buffers(sc);
    if (hr != HR_OK) {
        sc->buffer_count = old_count; sc->width = old_w; sc->height = old_h; sc->format = old_fmt;
        swapchain_create_buffers(sc);
    }
    sc->index = 0;
    return hr;
}
static HR MS sc_resize_buffers(ComSwapChain *sc, uint32_t count, uint32_t w, uint32_t h, uint32_t format,
                               uint32_t flags)
{
    return swapchain_resize(sc, count, w, h, format, flags);
}
/* Window client resize for ResizeTarget, set by the loader (hwnd, client width, client height). */
static int (*g_window_client_resizer)(uint64_t hwnd, uint32_t width, uint32_t height);
void bd12_com_set_window_client_resizer(int (*fn)(uint64_t hwnd, uint32_t width, uint32_t height))
{
    g_window_client_resizer = fn;
}
/* IDXGISwapChain::ResizeTarget(DXGI_MODE_DESC): windowed, it resizes the window's client area to the mode's size
 * (zero keeps that dimension). Games size borderless windows this way (Onimusha). With no display mode switching,
 * a fullscreen target becomes a window of the mode's size too. */
static HR MS sc_resize_target(ComSwapChain *sc, const void *mode)
{
    if (!mode) return HR_E_INVALIDARG;
    uint32_t width, height;
    memcpy(&width, mode, 4);
    memcpy(&height, (const uint8_t *)mode + 4, 4);
    fprintf(stderr, "[BD12] ResizeTarget(%ux%u)%s\n", width, height, sc->fullscreen ? " fullscreen" : "");
    if (width && height && g_window_client_resizer && !g_window_client_resizer(sc->hwnd, width, height))
        return HR_E_FAIL;
    return HR_OK;
}
static HR MS sc_get_containing_output(ComSwapChain *sc, void **out)
{
    (void)sc;
    if (!out) return HR_E_INVALIDARG;
    *out = bd12_com_dxgi_output_ref();
    return *out ? HR_OK : HR_NOT_FOUND;
}
static HR MS sc_get_frame_statistics(ComSwapChain *sc, void *stats) { (void)sc; (void)stats; return HR_DXGI_INVALID_CALL; }
static HR MS sc_get_last_present_count(ComSwapChain *sc, uint32_t *count)
{
    if (!count) return HR_E_INVALIDARG;
    *count = sc->present_count;
    return HR_OK;
}
static HR MS sc_get_desc1(ComSwapChain *sc, uint8_t *d)
{
    if (!d) return HR_E_INVALIDARG;
    memset(d, 0, 48);
    memcpy(d + 0, &sc->width, 4); memcpy(d + 4, &sc->height, 4); memcpy(d + 8, &sc->format, 4);
    memcpy(d + 16, &sc->sample_count, 4); memcpy(d + 20, &sc->sample_quality, 4);
    memcpy(d + 24, &sc->usage, 4); memcpy(d + 28, &sc->buffer_count, 4);
    memcpy(d + 36, &sc->swap_effect, 4);   /* AlphaMode (40) stays DXGI_ALPHA_MODE_UNSPECIFIED */
    memcpy(d + 44, &sc->flags, 4);
    return HR_OK;
}
static HR MS sc_get_fullscreen_desc(ComSwapChain *sc, uint8_t *d)
{
    if (!d) return HR_E_INVALIDARG;
    memset(d, 0, 20);
    uint32_t sixty = 60, one = 1, windowed = sc->fullscreen ? 0 : 1;
    memcpy(d + 0, &sixty, 4); memcpy(d + 4, &one, 4); memcpy(d + 16, &windowed, 4);
    return HR_OK;
}
static HR MS sc_get_hwnd(ComSwapChain *sc, uint64_t *hwnd)
{
    if (!hwnd) return HR_E_INVALIDARG;
    *hwnd = sc->hwnd;
    return HR_OK;
}
static HR MS sc_get_core_window(ComSwapChain *sc, const uint8_t *riid, void **out)
{
    (void)sc; (void)riid;
    if (out) *out = NULL;
    return HR_DXGI_INVALID_CALL;
}
static uint32_t MS sc_is_temp_mono(ComSwapChain *sc) { (void)sc; return 0; }
static HR MS sc_get_restrict(ComSwapChain *sc, void **out) { (void)sc; if (out) *out = NULL; return HR_OK; }
static HR MS sc_set_bg(ComSwapChain *sc, const void *color) { (void)sc; (void)color; return HR_OK; }
static HR MS sc_get_bg(ComSwapChain *sc, float *color)
{
    (void)sc;
    if (color) color[0] = color[1] = color[2] = color[3] = 0.0f;
    return HR_OK;
}
static HR MS sc_set_rotation(ComSwapChain *sc, uint32_t r) { (void)sc; (void)r; return HR_OK; }
static HR MS sc_get_rotation(ComSwapChain *sc, uint32_t *r) { (void)sc; if (r) *r = 1; return HR_OK; }
static HR MS sc_set_source_size(ComSwapChain *sc, uint32_t w, uint32_t h) { sc->source_w = w; sc->source_h = h; return HR_OK; }
static HR MS sc_get_source_size(ComSwapChain *sc, uint32_t *w, uint32_t *h)
{
    if (w) *w = sc->source_w ? sc->source_w : sc->width;
    if (h) *h = sc->source_h ? sc->source_h : sc->height;
    return HR_OK;
}
static HR MS sc_set_max_latency(ComSwapChain *sc, uint32_t n)
{
    if (!n || n > 16) return HR_E_INVALIDARG;
    const uint32_t old = sc->max_latency;
    sc->max_latency = n;
    if (sc->waitable_is_semaphore && g_latency_release)       /* a larger budget is available at once */
        for (uint32_t i = old; i < n; ++i) g_latency_release(sc->waitable, n);
    return HR_OK;
}
static HR MS sc_get_max_latency(ComSwapChain *sc, uint32_t *n)
{
    if (!n) return HR_E_INVALIDARG;
    *n = sc->max_latency;
    return HR_OK;
}
static uint64_t MS sc_get_waitable(ComSwapChain *sc) { return sc->waitable; }
static HR MS sc_set_matrix(ComSwapChain *sc, const void *m) { (void)sc; (void)m; return HR_DXGI_INVALID_CALL; }
static HR MS sc_get_matrix(ComSwapChain *sc, void *m) { (void)sc; (void)m; return HR_DXGI_INVALID_CALL; }
static uint32_t MS sc_get_current_index(ComSwapChain *sc) { return sc->index; }
static HR MS sc_check_color_space(ComSwapChain *sc, uint32_t space, uint32_t *support)
{
    (void)sc;
    if (!support) return HR_E_INVALIDARG;
    if (beer_fake_caps()) { *support = 3u; return HR_OK; }   /* PRESENT | OVERLAY_PRESENT, presented as sRGB */
    *support = (space == 0 || space == 1) ? 1u : 0u;   /* sRGB / scRGB: DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT */
    return HR_OK;
}
static HR MS sc_set_color_space(ComSwapChain *sc, uint32_t space) { (void)sc; return space <= 1 || beer_fake_caps() ? HR_OK : HR_E_INVALIDARG; }
static HR MS sc_resize_buffers1(ComSwapChain *sc, uint32_t count, uint32_t w, uint32_t h, uint32_t format,
                                uint32_t flags, const uint32_t *masks, void *const *queues)
{
    (void)masks; (void)queues;
    return swapchain_resize(sc, count, w, h, format, flags);
}
static HR MS sc_set_hdr(ComSwapChain *sc, uint32_t type, uint32_t size, const void *data)
{
    (void)sc; (void)type; (void)size; (void)data;
    return HR_OK;
}

static void *swapchain_vtable[41] = {
    [0] = sc_query, [1] = sc_add_ref, [2] = sc_release,
    [3] = sc_set_private, [4] = sc_set_private_iface, [5] = sc_get_private, [6] = sc_get_parent,
    [7] = sc_get_device, [8] = sc_present, [9] = sc_get_buffer, [10] = sc_set_fullscreen,
    [11] = sc_get_fullscreen, [12] = sc_get_desc, [13] = sc_resize_buffers, [14] = sc_resize_target,
    [15] = sc_get_containing_output, [16] = sc_get_frame_statistics, [17] = sc_get_last_present_count,
    [18] = sc_get_desc1, [19] = sc_get_fullscreen_desc, [20] = sc_get_hwnd, [21] = sc_get_core_window,
    [22] = sc_present1, [23] = sc_is_temp_mono, [24] = sc_get_restrict, [25] = sc_set_bg,
    [26] = sc_get_bg, [27] = sc_set_rotation, [28] = sc_get_rotation,
    [29] = sc_set_source_size, [30] = sc_get_source_size, [31] = sc_set_max_latency,
    [32] = sc_get_max_latency, [33] = sc_get_waitable, [34] = sc_set_matrix, [35] = sc_get_matrix,
    [36] = sc_get_current_index, [37] = sc_check_color_space, [38] = sc_set_color_space,
    [39] = sc_resize_buffers1, [40] = sc_set_hdr,
};

int bd12_com_is_queue(const void *object)
{
    return object && *(void *const *)object == (void *)queue_vtable;
}

/* desc: DXGI_SWAP_CHAIN_DESC (72 bytes). */
uint64_t bd12_com_create_swapchain(void *queue_object, const uint8_t *desc, void **out)
{
    if (!out || !desc || !bd12_com_is_queue(queue_object)) return HR_E_INVALIDARG;
    *out = NULL;
    ComQueue *queue = queue_object;
    ComSwapChain *sc = calloc(1, sizeof(*sc));
    if (!sc) return HR_E_OUTOFMEMORY;
    memcpy(&sc->width, desc + 0, 4);
    memcpy(&sc->height, desc + 4, 4);
    memcpy(&sc->format, desc + 16, 4);
    memcpy(&sc->sample_count, desc + 28, 4);
    memcpy(&sc->sample_quality, desc + 32, 4);
    memcpy(&sc->usage, desc + 36, 4);
    memcpy(&sc->buffer_count, desc + 40, 4);
    memcpy(&sc->hwnd, desc + 48, 8);
    memcpy(&sc->windowed, desc + 56, 4);
    memcpy(&sc->swap_effect, desc + 60, 4);
    memcpy(&sc->flags, desc + 64, 4);
    if (!sc->buffer_count) sc->buffer_count = 2;
    if (sc->buffer_count > SC_MAX_BUFFERS) sc->buffer_count = SC_MAX_BUFFERS;
    if (!sc->width || !sc->height || !sc->format) { free(sc); return HR_E_INVALIDARG; }
    sc->max_latency = 1;
    sc->fullscreen = !sc->windowed;
    com_add_ref(&queue->obj);
    sc->queue = queue;
    com_obj_init(&sc->obj, COM_SWAPCHAIN_KIND, swapchain_vtable, queue->obj.dev, swapchain_destroy);
    HR hr = swapchain_create_buffers(sc);
    if (hr != HR_OK) { swapchain_destroy(&sc->obj); return hr; }
    /* DXGI's waitable object is a semaphore holding the free frame-latency slots (initially the maximum latency, 1):
     * a wait takes a slot and each Present returns one. Streamline DLSS-G drains it with WaitForSingleObject(h, 0)
     * until WAIT_TIMEOUT; the always-signaled event used before never ran out and FH6's render thread spun forever. */
    if ((sc->flags & 0x40 /* FRAME_LATENCY_WAITABLE_OBJECT */) && g_latency_create) {
        sc->waitable = g_latency_create(sc->max_latency, 16);
        sc->waitable_is_semaphore = sc->waitable != 0;
    }
    if ((sc->flags & 0x40) && !sc->waitable && g_event_factory) sc->waitable = g_event_factory();
    fprintf(stderr, "[BD12] swapchain %ux%u format=%u buffers=%u hwnd=%llx flags=0x%x waitable=%llx\n", sc->width,
            sc->height, sc->format, sc->buffer_count, (unsigned long long)sc->hwnd, sc->flags,
            (unsigned long long)sc->waitable);
    *out = sc;
    return HR_OK;
}

/* GPU watchdog (default on; BEER_GPU_WATCHDOG=0 off, =<seconds> threshold, default 5): once a second, a lane with
 * unfinished work whose completed serial has not moved for the threshold is a GPU hang (or device loss). The first
 * time, the full hang dump is requested (SIGUSR1: every thread's guest stack and wait, the BD12 queues and lanes,
 * GPU checkpoints with BEER_VK_CHECKPOINTS=1), so a random in-game hang leaves its evidence in the normal log. */
static void *gpu_watchdog_main(void *arg)
{
    ComDevice *dev = arg;
    const char *v = getenv("BEER_GPU_WATCHDOG");
    const unsigned threshold = v && atoi(v) > 1 ? (unsigned)atoi(v) : 5;
    uint64_t last_done[COM_MAX_LANES] = { 0 };
    unsigned still[COM_MAX_LANES] = { 0 };
    int reported = 0;
    for (;;) {
        sleep(1);
        for (uint32_t l = 0; l < dev->lane_count; ++l) {
            const uint64_t submitted = __atomic_load_n(&dev->lanes[l].submitted, __ATOMIC_ACQUIRE);
            const uint64_t done = dev->lanes[l].retire ? bd12_fence_completed(dev->lanes[l].retire) : submitted;
            if (done >= submitted || done != last_done[l]) { still[l] = 0; last_done[l] = done; continue; }
            if (++still[l] < threshold || reported) continue;
            reported = 1;
            fprintf(stderr, "[GPU WATCHDOG] lane %u has made no progress for %u s (completed %llu, submitted %llu): GPU hang "
                    "or device lost; dumping state\n", l, still[l], (unsigned long long)done, (unsigned long long)submitted);
            kill(getpid(), SIGUSR1);
        }
    }
    return NULL;
}

uint64_t MS beer_bd12_create_device(const uint8_t *riid, void **out)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!out) return HR_E_INVALIDARG;
    *out = NULL;
    if (!riid) return HR_E_INVALIDARG;
    pthread_mutex_lock(&lock);
    if (!g_com_device) {
        ComDevice *dev = calloc(1, sizeof(*dev));
        if (dev) {
            dev->bd = bd12_device_create();
            int lanes_ok = dev->bd != NULL;
            if (dev->bd) {
                uint32_t want = beer_vulkan_queue_count();
                if (want > COM_MAX_LANES) want = COM_MAX_LANES;
                for (uint32_t l = 0; l < want; ++l) {
                    dev->lanes[l].queue = bd12_queue_create_at(dev->bd, l);
                    dev->lanes[l].retire = bd12_fence_create(dev->bd, 0);
                    if (!dev->lanes[l].queue || !dev->lanes[l].retire) { lanes_ok = l > 0; break; }
                    dev->lane_count = l + 1;
                }
                if (dev->lane_count > 1)
                    fprintf(stderr, "[BD12] %u Vulkan queues: direct on 0, compute on 1, copy on %u\n",
                            dev->lane_count, dev->lane_count > 2 ? 2u : 1u);
            }
            if (!lanes_ok || !dev->lane_count) {
                fprintf(stderr, "[BD12] device creation failed\n");
                free(dev);
                dev = NULL;
            } else {
                pthread_mutex_init(&dev->submit_lock, NULL);
                {
                    const char *wd = getenv("BEER_GPU_WATCHDOG");
                    pthread_t watchdog;
                    if (!(wd && !strcmp(wd, "0")) && pthread_create(&watchdog, NULL, gpu_watchdog_main, dev) == 0)
                        pthread_detach(watchdog);
                }
                pthread_mutex_init(&dev->defer_lock, NULL);
                pthread_mutex_init(&dev->grave_lock, NULL);
                pthread_mutex_init(&dev->wait_lock, NULL);
                if (getenv("BEER_BD12_HITCH_SYSCALL"))
                    fprintf(stderr, "[LOCKS] com device: submit=%p defer=%p grave=%p wait=%p\n", (void *)&dev->submit_lock,
                            (void *)&dev->defer_lock, (void *)&dev->grave_lock, (void *)&dev->wait_lock);
                pthread_cond_init(&dev->wait_cond, NULL);
                com_obj_init(&dev->obj, COM_DEVICE, (void **)device_vtable_in_use(), dev, NULL);
                g_com_device = dev;
                fprintf(stderr, "[BD12] device ready (%s)\n", dev->bd->device_name);
            }
        }
    }
    pthread_mutex_unlock(&lock);
    if (!g_com_device) return HR_E_FAIL;
    /* D3D12CreateDevice hands out whichever device interface was asked for (ID3D12Device1..9 as well as the base
     * one), exactly as QueryInterface would; an unsupported one fails with E_NOINTERFACE (and is logged there). */
    return dev_query(g_com_device, riid, out);
}

/* Hang diagnostics (`kill -USR1`, loader.c on_dump_stacks): every D3D12 queue whose work BD12 holds on the CPU, with
 * the fence wait at its head, and each lane's submitted vs completed serial. Uses trylock: may print nothing when
 * a lock is held by the thread that took the signal. Diagnostic only, not async-signal-safe. */
void bd12_com_debug_dump(void)
{
    ComDevice *dev = g_com_device;
    if (!dev) return;
    bd12_rp_snap_dump();
    bd12_srv_dump_write();   /* BEER_BD12_SRV_DUMP */
    bd12_ckpt_dump();   /* BEER_VK_CHECKPOINTS: a hang often never fails a submit, so the lost-submit dump never runs */
    for (uint32_t l = 0; l < dev->lane_count; ++l)
        fprintf(stderr, "[STACKS] bd12 lane %u submitted=%llu retired=%llu\n", l,
                (unsigned long long)__atomic_load_n(&dev->lanes[l].submitted, __ATOMIC_ACQUIRE),
                (unsigned long long)(dev->lanes[l].retire ? bd12_fence_completed(dev->lanes[l].retire) : 0));
    /* BEER_BD12_FLIGHT_RECORDER: live timeline values of the fences in the recorded submissions (a GPU signal that does
     * not raise its timeline is invalid and can stall the queue). */
    for (uint32_t k = 0; k < COM_FLIGHT_SUBMISSIONS; ++k) {
        const ComFlightSubmission *sub = &dev->flight[k];
        if (!sub->serial) continue;
        for (uint32_t w = 0; w < sub->wait_count + sub->signal_count; ++w) {
            const BD12FenceOp *op = w < sub->wait_count ? &sub->waits[w] : &sub->signals[w - sub->wait_count];
            if (!op->fence) continue;
            fprintf(stderr, "[STACKS] bd12 flight submit=%llu %s fence=%p value=%llu: timeline=%llu claimed=%llu\n",
                    (unsigned long long)sub->serial, w < sub->wait_count ? "wait" : "signal", (void *)op->fence,
                    (unsigned long long)op->value, (unsigned long long)bd12_fence_completed(op->fence),
                    (unsigned long long)__atomic_load_n(&op->fence->signaled, __ATOMIC_ACQUIRE));
        }
    }
    /* BEER_BD12_HANG_KICK=1 (diagnostic): an empty submission to every lane that has unfinished work, then the retire
     * values again. A stuck submission that completes after the kick was never started by the driver. */
    if (getenv("BEER_BD12_HANG_KICK") && dev->bd) {
        int kicked = 0;
        for (uint32_t l = 0; l < dev->lane_count; ++l) {
            ComLane *ln = &dev->lanes[l];
            if (!ln->retire || bd12_fence_completed(ln->retire) >= __atomic_load_n(&ln->submitted, __ATOMIC_ACQUIRE)) continue;
            VkSubmitInfo2 empty = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
            beer_vulkan_queue_lock_at(ln->queue->index);
            const VkResult r = dev->bd->vk.QueueSubmit2(ln->queue->queue, 1, &empty, VK_NULL_HANDLE);
            beer_vulkan_queue_unlock_at(ln->queue->index);
            fprintf(stderr, "[STACKS] bd12 kick lane %u: empty submit -> %d\n", l, (int)r);
            kicked = 1;
        }
        if (kicked) {
            usleep(200000);
            for (uint32_t l = 0; l < dev->lane_count; ++l)
                fprintf(stderr, "[STACKS] bd12 after kick lane %u submitted=%llu retired=%llu\n", l,
                        (unsigned long long)__atomic_load_n(&dev->lanes[l].submitted, __ATOMIC_ACQUIRE),
                        (unsigned long long)(dev->lanes[l].retire ? bd12_fence_completed(dev->lanes[l].retire) : 0));
        }
    }
    if (dev->bd && dev->bd->zero_sem) {   /* non-main lanes wait for this (bd12_queue_submit); not in the flight log */
        uint64_t zero_done = 0;
        dev->bd->vk.GetSemaphoreCounterValue(dev->bd->device, dev->bd->zero_sem, &zero_done);
        fprintf(stderr, "[STACKS] bd12 heap zero fill: recorded=%llu submitted=%llu completed=%llu\n",
                (unsigned long long)dev->bd->zero_recorded, (unsigned long long)dev->bd->zero_submitted,
                (unsigned long long)zero_done);
    }
    if (pthread_mutex_trylock(&dev->defer_lock) != 0) {
        fprintf(stderr, "[STACKS] bd12 queues: defer_lock busy\n");
        return;
    }
    int any = 0;
    for (ComQueue *q = dev->deferred; q; q = q->next_deferred) {
        any = 1;
        const QueueOp *op = q->held_count ? &q->held[0] : NULL;
        fprintf(stderr, "[STACKS] bd12 queue %p (type %u, lane %u) holds %u ops; head kind=%d", (void *)q, q->desc[0],
                q->lane, q->held_count, op ? op->kind : -1);
        if (op && op->fence && op->fence->fence)
            fprintf(stderr, " fence=%p wants %llu signaled=%llu completed=%llu", (void *)op->fence,
                    (unsigned long long)op->value,
                    (unsigned long long)__atomic_load_n(&op->fence->fence->signaled, __ATOMIC_ACQUIRE),
                    (unsigned long long)bd12_fence_completed(op->fence->fence));
        fputc('\n', stderr);
    }
    if (!any) fprintf(stderr, "[STACKS] bd12 queues: none holding work\n");
    pthread_mutex_unlock(&dev->defer_lock);
}

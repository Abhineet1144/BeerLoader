#ifndef BD12_COM_H
#define BD12_COM_H

/* COM shim over BD12: guest-visible D3D12 objects (Win64 ms_abi vtables) that
 * forward 1:1 to the GPU-resident core. The only D3D12 implementation (D3D12CreateDevice always lands here). */

#include "bd12.h"
#include "bd12_pso.h"

#include <pthread.h>
#include <stdint.h>

#define MS __attribute__((ms_abi))

typedef uint64_t HR;
#define HR_OK UINT64_C(0)
#define HR_FALSE UINT64_C(1)
#define HR_E_NOTIMPL UINT64_C(0x80004001)
#define HR_E_NOINTERFACE UINT64_C(0x80004002)
#define HR_E_FAIL UINT64_C(0x80004005)
#define HR_E_INVALIDARG UINT64_C(0x80070057)
#define HR_E_OUTOFMEMORY UINT64_C(0x8007000e)
#define HR_NOT_FOUND UINT64_C(0x887a0002)
#define HR_DEVICE_REMOVED UINT64_C(0x887a0005)

enum {
    COM_DEVICE, COM_QUEUE, COM_ALLOCATOR, COM_LIST, COM_FENCE, COM_HEAP,
    COM_RESOURCE, COM_DESC_HEAP, COM_ROOT_SIG, COM_PSO, COM_SIGNATURE,
    COM_QUERY_HEAP, COM_KIND_COUNT
};

typedef struct ComDevice ComDevice;

#define COM_FLIGHT_SUBMISSIONS 16

typedef struct {
    uint64_t serial;
    uint64_t total_dispatch_count;
    uint64_t total_op_count;
    uint32_t dispatch_count;
    uint32_t op_count;
    uint32_t wait_count, signal_count;
    BD12FenceOp waits[9], signals[8];
    BD12DispatchFlight dispatches[BD12_FLIGHT_DISPATCHES];
    BD12FlightOp ops[BD12_FLIGHT_OPS];
} ComFlightSubmission;

/* Every guest-visible object starts with the vtable pointer. */
typedef struct ComObj {
    void **vtable;
    uint32_t refs;
    uint32_t kind;
    ComDevice *dev;
    void (*destroy)(struct ComObj *);
    struct ComPrivateData *private_data;   /* ID3D12Object::SetPrivateData entries (guarded by a global lock) */
} ComObj;

/* Deferred destruction: objects the GPU may still read are freed once the
 * internal retire timeline passes the serial current at release time. */
typedef struct ComGrave {
    struct ComGrave *next;
    uint64_t serial;
    void (*fn)(ComDevice *, void *);
    void *ptr;
} ComGrave;

typedef struct ComWaiter {
    struct ComWaiter *next;
    ComObj *fence;
    uint64_t value;
    uint64_t event;
    /* SetEventOnMultipleFenceCompletion: count > 0 replaces fence/value with these arrays; any = FLAG_ANY. */
    uint32_t count;
    int any;
    ComObj **fences;
    uint64_t *values;
    uint64_t start_ns;           /* diagnostic (BEER_FENCE_LATENCY): when the event was registered */
} ComWaiter;

/* One Vulkan queue with its own retire timeline. Every submission takes the next device-wide serial and signals
 * it on its lane's timeline, so each lane's timeline rises monotonically but lanes complete independently. */
#define COM_MAX_LANES 3
typedef struct ComLane {
    BD12Queue *queue;
    BD12Fence *retire;
    uint64_t submitted;           /* serial of the lane's newest submission (atomic) */
    uint64_t sparse_wait;         /* a sparse bind's serial the lane's next submission must wait for (submit_lock) */
    BD12Fence *sparse_fence;      /* the timeline that serial is on (NULL: this lane's retire) */
} ComLane;

struct ComDevice {
    ComObj obj;
    BD12Device *bd;
    /* Lane 0 is the main Vulkan queue (direct queues, presenter). With BEER_BD12_MULTI_QUEUE=1, D3D12 compute
     * queues use lane 1 and copy queues lane 2; otherwise every D3D12 queue uses lane 0. */
    ComLane lanes[COM_MAX_LANES];
    uint32_t lane_count;
    pthread_mutex_t submit_lock;  /* orders serials with submissions */
    uint64_t serial;              /* last submitted serial, any lane (atomic) */
    ComFlightSubmission flight[COM_FLIGHT_SUBMISSIONS];
    pthread_mutex_t grave_lock;
    ComGrave *grave_head, *grave_tail;
    pthread_mutex_t wait_lock;
    pthread_cond_t wait_cond;
    ComWaiter *waiters;
    int waiter_started;
    BD12Fence *waiter_wake;       /* host-signalled timeline: a new waiter interrupts the waiter thread's wait */
    uint64_t waiter_wake_value;   /* guarded by wait_lock */
    /* D3D12 queues run independently, but every BD12 submission goes to one Vulkan queue in order. A queue Wait
     * whose fence value has not been signalled or queued yet is therefore held on the CPU, with everything after
     * it on that queue, until a Signal claims the value (see queue_push in bd12_com.c). */
    pthread_mutex_t defer_lock;
    struct ComQueue *deferred;    /* queues with held operations */
};

extern ComDevice *g_com_device;
extern const uint8_t com_iid_iunknown[16];

/* Shared vtable slots for ID3D12Object-derived objects. */
HR MS com_obj_get_private(ComObj *self, const uint8_t *guid, uint32_t *size,
                          void *data);
HR MS com_obj_set_private(ComObj *self, const uint8_t *guid, uint32_t size,
                          const void *data);
HR MS com_obj_set_private_iface(ComObj *self, const uint8_t *guid, void *iface);
HR MS com_obj_set_name(ComObj *self, const uint16_t *name);
HR MS com_obj_get_device(ComObj *self, const uint8_t *riid, void **out);
HR com_obj_query(ComObj *self, const uint8_t *riid, void **out,
                 const uint8_t *own_iid, const uint8_t *extra_iid);
void com_obj_init(ComObj *obj, uint32_t kind, void **vtable, ComDevice *dev,
                  void (*destroy)(ComObj *));
uint32_t MS com_add_ref(ComObj *obj);
uint32_t MS com_release(ComObj *obj);
int com_iid_equal(const uint8_t *a, const uint8_t *b);
/* ID3D12PipelineLibrary and SHADER_CACHE support are offered (default; BEER_D3D12_PIPELINE_LIBRARY=0 turns off). */
int bd12_pipeline_library_enabled(void);
/* Frees ptr through fn once all GPU work submitted so far has completed. */
void com_defer(ComDevice *dev, void (*fn)(ComDevice *, void *), void *ptr);
void com_reap(ComDevice *dev);
/* Highest serial S such that every submission with serial <= S, on every lane, has completed. */
uint64_t com_completed(ComDevice *dev);
/* Waits until every submission with serial <= `serial` has completed. */
void com_wait_serial(ComDevice *dev, uint64_t serial);
/* One vkQueueSubmit2 on `lane` that also advances the serial and that lane's retire timeline. */
VkResult com_submit(ComDevice *dev, uint32_t lane, BD12CmdList *const *lists, uint32_t count,
                    const BD12FenceOp *waits, uint32_t wait_count,
                    const BD12FenceOp *signals, uint32_t signal_count);

typedef struct ComHeap {
    ComObj obj;
    BD12Heap *heap;
    uint8_t desc[48];
    _Atomic uint32_t placed_count;   /* diagnostics: placed resources / tile mappings using this heap */
    _Atomic uint32_t tile_mapped;
} ComHeap;

/* ID3D12QueryHeap: a Vulkan query pool. D3D12 heap types: 0 occlusion,
 * 1 timestamp, 2 pipeline statistics, 3 stream-output statistics. `written`
 * records (at record time) which queries were ended, so resolving a query that
 * never ran writes zero instead of waiting forever for its availability. */
typedef struct ComQueryHeap {
    ComObj obj;
    VkQueryPool pool;
    uint32_t heap_type;
    uint32_t count;
    uint8_t *written;
} ComQueryHeap;

typedef struct ComResource {
    ComObj obj;
    BD12Buffer *buffer;
    BD12Image *image;
    ComHeap *heap;                /* placed resources keep the heap alive */
    uint8_t desc[56];
    uint8_t props[20];
    uint32_t heap_flags;
    uint32_t dimension;           /* 1 buffer, 2 1D, 3 2D, 4 3D */
    uint64_t width;
    uint32_t height, depth_or_layers, mips, dxgi_format, flags;
    uint32_t planes;              /* 2 for combined depth/stencil */
    uint32_t reserved;            /* CreateReservedResource: fully-resident emulation */
    uint64_t reserved_bytes;      /* diagnostics: memory the fully-resident emulation gave it */
    struct ComHeap **tile_heaps;  /* heaps its tiles were mapped to (sparse): referenced until it is freed */
    uint32_t tile_heap_count, tile_heap_capacity;
    uint32_t feedback_region[2];  /* sampler-feedback map (format 189/190): mip region width, height */
} ComResource;
/* Sampler-feedback map extents (bd12_com.c): the region grid of the paired texture's `mip`, and the R64 image extent
 * (grid rounded to 16, low 4 bits = log2 of the region size). */
void bd12_feedback_active_extent(const ComResource *r, uint32_t mip, uint32_t *w, uint32_t *h);
void bd12_feedback_padded_extent(const ComResource *r, uint32_t *w, uint32_t *h);
/* D3D12 standard 64 KiB tile shape of a resource in texels (bd12_com.c, also used by CopyTiles). */
void bd12_standard_tile_shape(const ComResource *r, uint32_t shape[3]);

typedef struct ComDescHeap {
    ComObj obj;
    BD12DescriptorHeap *heap;
    uint32_t desc[4];
} ComDescHeap;

typedef struct ComRootSig {
    ComObj obj;
    BD12RootSignature *rs;
} ComRootSig;

typedef struct ComFence {
    ComObj obj;
    BD12Fence *fence;
    uint32_t polls;              /* diagnostic (BEER_FENCE_DIAGNOSTICS): GetCompletedValue calls */
    uint64_t last_signal;        /* diagnostic: the last value a queue or the CPU signalled */
    uint64_t sig_value[16], sig_ns[16], sig_call_ns[16];   /* diagnostic (BEER_FENCE_LATENCY): when queue Signals went to the GPU */
    uint64_t claim_value, claim_ns;   /* diagnostic (BEER_FENCE_LATENCY): last Signal that reached Beer's submit */
    int claim_by;                 /* -1 CPU Signal, else the D3D12 queue type that signalled */
    long claim_tid;               /* host thread that called that Signal */
} ComFence;

/* ID3D12StateObject (+ ID3D12StateObjectProperties as an embedded second interface). */
typedef struct ComStateObject {
    ComObj obj;
    void **props_vtable;
    BD12RtPipeline *rt;
    ComObj *global_rs;
} ComStateObject;

typedef struct ComSignature {
    ComObj obj;
    uint32_t stride;
    uint32_t arg_count;
    uint32_t arg_types[8];        /* D3D12_INDIRECT_ARGUMENT_TYPE */
} ComSignature;

/* Exported by bd12_com_list.c ------------------------------------------- */
HR com_create_allocator(ComDevice *dev, uint32_t type, const uint8_t *riid,
                        void **out);
HR com_create_list(ComDevice *dev, uint32_t type, ComObj *allocator,
                   ComObj *pso, const uint8_t *riid, void **out);
/* kind: 0 legacy graphics desc, 1 legacy compute desc, 2 stream desc. */
HR com_create_pso(ComDevice *dev, const void *desc, int kind,
                  const uint8_t *riid, void **out);
/* ID3D12Device1::CreatePipelineLibrary (bd12_pipelib.c). */
HR com_create_pipeline_library(ComDevice *dev, const void *blob, size_t size, const uint8_t *riid, void **out);
/* Closes the list if it is still open and returns its recorded commands. */
BD12CmdList *com_list_finish(ComObj *list);

/* Exported by bd12_com.c ------------------------------------------------- */
/* Presentation of a back buffer image (set by the loader). Returns nonzero on
 * success. layout is the layout the image is in. The callback must consume all
 * GPU references to image before returning; the guest may immediately release
 * the corresponding D3D12 resource during a swapchain/title transition. */
typedef int (*Bd12ImagePresenter)(VkImage image, VkImageLayout layout,
                                  uint32_t width, uint32_t height,
                                  uint32_t dxgi_format);
void bd12_com_set_image_presenter(Bd12ImagePresenter presenter);
Bd12ImagePresenter bd12_com_get_image_presenter(void);

uint64_t MS beer_bd12_create_device(const uint8_t *riid, void **device);

/* DXGI swap chain over BD12 textures (ID3D12CommandQueue as the creation "device"). */
int bd12_com_is_queue(const void *object);
uint64_t bd12_com_create_swapchain(void *queue, const uint8_t *desc, void **out);
void bd12_com_set_event_factory(uint64_t (*fn)(void));
/* The frame-latency waitable object (DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) is a semaphore, as in DXGI:
 * create(initial, maximum); release_bounded(handle, limit) adds one count unless it already holds `limit`; close. */
void bd12_com_set_latency_semaphore(uint64_t (*create)(uint32_t initial, uint32_t maximum),
                                    void (*release_bounded)(uint64_t handle, uint32_t limit),
                                    void (*close)(uint64_t handle));   /* creates a signaled manual-reset event handle */
void bd12_com_set_dxgi_factory(void *factory);
/* Resizes a window's client area (IDXGISwapChain::ResizeTarget); returns nonzero on success. */
void bd12_com_set_window_client_resizer(int (*fn)(uint64_t hwnd, uint32_t width, uint32_t height));

#endif

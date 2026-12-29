#define _GNU_SOURCE
#include "win32_virtual_memory.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>


/* ---- Bottom-up placement ------------------------------------------------------------------------------------
 * Windows places VirtualAlloc regions, heaps and thread stacks bottom-up: the lowest free range that fits, from
 * 64 KiB upward (randomised only for ASLR-enabled images, and still low). Linux mmap is top-down from 0x7fff...,
 * so guest pointers had all 47 bits set. Code written against Windows can depend on the difference: RE9's
 * protection (an image without DYNAMIC_BASE) keeps pointers to its own allocations in 32 bits and rebuilt them
 * with the high half of an unrelated address. Ranges handed out here, and host mappings found in the way, are
 * kept in a sorted list so a search does not probe them again. BEER_TOPDOWN_VM=1 disables the placement. */
#define BOTTOM_UP_LOW  UINT64_C(0x10000)
#define BOTTOM_UP_HIGH UINT64_C(0x100000000)

typedef struct { uintptr_t start, end; int foreign; } BottomUpRange;
static BottomUpRange *g_ranges;
static size_t g_range_count, g_range_capacity;
static pthread_mutex_t g_range_mutex = PTHREAD_MUTEX_INITIALIZER;
/* Everything in [BOTTOM_UP_LOW, g_full_below) is known to be taken, so searches start there instead of walking
 * every region from the bottom: the list grows over a session (each allocation and each host mapping found in the
 * way), and a search cost that grew with it made streaming stutter worse the longer a game ran. Lowered when a
 * region below it is released. */
static uintptr_t g_full_below = BOTTOM_UP_LOW;

static size_t range_first_ending_above_locked(uintptr_t address)
{
    size_t low = 0, high = g_range_count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if (g_ranges[mid].end <= address) low = mid + 1; else high = mid;
    }
    return low;
}

int beer_vm_bottom_up_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *off = getenv("BEER_TOPDOWN_VM");
        enabled = !(off && *off && strcmp(off, "0"));
    }
    return enabled;
}

static void range_insert_locked(uintptr_t start, uintptr_t end, int foreign)
{
    if (g_range_count == g_range_capacity) {
        size_t capacity = g_range_capacity ? g_range_capacity * 2 : 256;
        BottomUpRange *grown = realloc(g_ranges, capacity * sizeof(*grown));
        if (!grown) return;
        g_ranges = grown;
        g_range_capacity = capacity;
    }
    size_t low = 0, high = g_range_count;                        /* first range starting at or after `start` */
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if (g_ranges[mid].start < start) low = mid + 1; else high = mid;
    }
    const size_t at = low;
    /* Keep the list free of overlaps (the search relies on sorted ends): a host mapping recorded as foreign is
     * clipped at the next known range; a later probe records whatever lies beyond it. */
    if (at < g_range_count && end > g_ranges[at].start) end = g_ranges[at].start;
    if (end <= start) return;
    memmove(g_ranges + at + 1, g_ranges + at, (g_range_count - at) * sizeof(*g_ranges));
    g_ranges[at] = (BottomUpRange){ start, end, foreign };
    ++g_range_count;
}

/* End of the host mapping that overlaps [start, end), from /proc/self/maps (0 if none). */
static uintptr_t host_mapping_end(uintptr_t start, uintptr_t end)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return 0;
    char line[512];
    uintptr_t found = 0;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long a, b;
        if (sscanf(line, "%lx-%lx", &a, &b) != 2) continue;
        if (a >= end) break;
        if (b > start) { found = b; break; }
    }
    fclose(maps);
    return found;
}

void *beer_vm_map_bottom_up(size_t size, size_t alignment, int protection, int extra_flags)
{
#ifdef MAP_FIXED_NOREPLACE
    if (!beer_vm_bottom_up_enabled() || !size) return MAP_FAILED;
    if (alignment < 65536) alignment = 65536;
    size = (size + 0xffff) & ~(size_t)0xffff;
    pthread_mutex_lock(&g_range_mutex);
    /* Advance the known-full mark over ranges that start exactly where coverage ends. */
    for (size_t i = range_first_ending_above_locked(g_full_below);
         i < g_range_count && g_ranges[i].start <= g_full_below; ++i)
        g_full_below = g_ranges[i].end;
    uintptr_t candidate = g_full_below;
    void *result = MAP_FAILED;
    for (int attempts = 0; attempts < 4096; ++attempts) {
        candidate = (candidate + alignment - 1) & ~(uintptr_t)(alignment - 1);
        /* Skip known ranges that overlap the candidate. The list is sorted by start and its ranges do not overlap
         * (each is inserted in a gap), so their ends are sorted too: one forward pass from the first range ending
         * above the candidate finds the lowest gap. Rescanning from the bottom made each
         * allocation's cost grow with the number of live regions, under the lock every VirtualAlloc takes. */
        for (size_t i = range_first_ending_above_locked(candidate); i < g_range_count; ++i) {
            if (g_ranges[i].start >= candidate + size) break;
            if (g_ranges[i].end > candidate)
                candidate = (g_ranges[i].end + alignment - 1) & ~(uintptr_t)(alignment - 1);
        }
        if (candidate + size > BOTTOM_UP_HIGH || candidate + size < candidate) break;
        void *mapped = mmap((void *)candidate, size, protection,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | extra_flags, -1, 0);
        if (mapped == (void *)candidate) {
            range_insert_locked(candidate, candidate + size, 0);
            result = mapped;
            break;
        }
        if (mapped != MAP_FAILED) munmap(mapped, size);          /* a kernel that treated the address as a hint */
        else if (errno != EEXIST) break;
        /* A host mapping is in the way: remember it and continue after it. */
        uintptr_t host_end = host_mapping_end(candidate, candidate + size);
        if (!host_end) host_end = candidate + 65536;
        range_insert_locked(candidate, host_end, 1);
        candidate = host_end;
    }
    pthread_mutex_unlock(&g_range_mutex);
    return result;
#else
    (void)size; (void)alignment; (void)protection; (void)extra_flags;
    return MAP_FAILED;
#endif
}

void beer_vm_unmap_bottom_up(void *base, size_t size)
{
    const uintptr_t start = (uintptr_t)base;
    pthread_mutex_lock(&g_range_mutex);
    size_t low = 0, high = g_range_count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if (g_ranges[mid].start < start) low = mid + 1; else high = mid;
    }
    for (size_t i = low; i < g_range_count && g_ranges[i].start == start; ++i)
        if (!g_ranges[i].foreign) {
            if (start < g_full_below) g_full_below = start > BOTTOM_UP_LOW ? start : BOTTOM_UP_LOW;
            memmove(g_ranges + i, g_ranges + i + 1, (g_range_count - i - 1) * sizeof(*g_ranges));
            --g_range_count;
            break;
        }
    pthread_mutex_unlock(&g_range_mutex);
    munmap(base, size);
}

/* IsBadStringPtr is an obsolete snapshot probe, not a lifetime guarantee.
 * Read through the kernel rather than dereferencing guest memory or borrowing
 * the process-wide fault handler. A partial read can still contain the NUL
 * before an inaccessible page, so examine complete characters before failing. */
static int bad_string_pointer(const void *string, size_t maximum, size_t width)
{
    uintptr_t address = (uintptr_t)string;
    int saved_errno = errno;
    int bad = 0;
    while (maximum) {
        unsigned char bytes[256];
        size_t count = maximum < sizeof(bytes) / width ?
                       maximum : sizeof(bytes) / width;
        size_t available = (UINTPTR_MAX - address) / width;
        if (count > available) count = available;
        if (!address || !count) { bad = 1; break; }
        size_t length = count * width;
        struct iovec local = {bytes, length};
        struct iovec remote = {(void *)address, length};
        ssize_t got;
        do {
            got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        } while (got < 0 && errno == EINTR);
        if (got <= 0) { bad = 1; break; }
        for (size_t i = 0; i + width <= (size_t)got; i += width) {
            if (!bytes[i] && (width == 1 || !bytes[i + 1])) {
                errno = saved_errno;
                return 0;
            }
        }
        if ((size_t)got != length) { bad = 1; break; }
        address += length;
        maximum -= count;
    }
    errno = saved_errno;
    return bad;
}

int beer_is_bad_string_ptr_a(const char *string, size_t maximum)
{
    return bad_string_pointer(string, maximum, 1);
}

int beer_is_bad_string_ptr_w(const uint16_t *string, size_t maximum)
{
    return bad_string_pointer(string, maximum, 2);
}

typedef struct BeerAllocation {
    void *base;
    size_t size;
    uint32_t allocation_protect;
    uint32_t *page_protect; /* Requested guest protection; zero means reserved. */
    int write_watch;
} BeerAllocation;

/* Live VirtualAlloc regions, sorted by base and grown on demand: Windows bounds allocations only by address space
 * (an engine whose own arena fills falls back to one VirtualAlloc per object; Onimusha makes tens of thousands while
 * precompiling pipelines). The old fixed 16384-entry table failed every allocation past that and was scanned
 * linearly on each lookup. Entries move on insert/remove, so pointers into it are used only under the lock. */
static BeerAllocation *g_allocations;
static size_t g_allocation_count, g_allocation_capacity;
static pthread_mutex_t g_allocation_mutex = PTHREAD_MUTEX_INITIALIZER;

#if defined(SYS_userfaultfd) && defined(UFFD_USER_MODE_ONLY) && defined(UFFD_FEATURE_WP_ASYNC) && defined(PAGEMAP_SCAN)
#define BEER_HAS_WRITE_WATCH_BACKEND 1
static int g_watch_uffd = -1, g_watch_pagemap = -1;

/* All calls hold g_allocation_mutex. Async WP tracks writes in the kernel;
 * it does not dispatch faults to the guest or change its PAGE_* protection. */
static int watch_arm(void *address, size_t size)
{
    struct uffdio_writeprotect wp = {
        .range = { (uintptr_t)address, size }, .mode = UFFDIO_WRITEPROTECT_MODE_WP,
    };
    return ioctl(g_watch_uffd, UFFDIO_WRITEPROTECT, &wp);
}

static int watch_register(void *address, size_t size)
{
    if (g_watch_uffd < 0) {
        const uint64_t features = UFFD_FEATURE_PAGEFAULT_FLAG_WP | UFFD_FEATURE_WP_ASYNC |
                                  UFFD_FEATURE_WP_UNPOPULATED;
        struct uffdio_api api = { .api = UFFD_API, .features = features };
        int uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
        if (uffd < 0) { errno = ENOTSUP; return -1; }
        if (ioctl(uffd, UFFDIO_API, &api) < 0 || (api.features & features) != features) {
            close(uffd);
            errno = ENOTSUP;
            return -1;
        }
        int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pagemap < 0) {
            close(uffd);
            errno = ENOTSUP;
            return -1;
        }
        g_watch_uffd = uffd;
        g_watch_pagemap = pagemap;
    }
    /* A large PMD cannot represent a separate dirty bit for each Win32 page. */
    if (madvise(address, size, MADV_NOHUGEPAGE) < 0) return -1;
    struct uffdio_register registration = {
        .range = { (uintptr_t)address, size }, .mode = UFFDIO_REGISTER_MODE_WP,
    };
    if (ioctl(g_watch_uffd, UFFDIO_REGISTER, &registration) < 0) return -1;
    return watch_arm(address, size);
}
#else
static int watch_register(void *address, size_t size)
{
    (void)address;
    (void)size;
    errno = ENOTSUP;
    return -1;
}
#endif

/* Index of the first allocation whose base is above `value`. */
static size_t allocation_upper_bound_locked(uintptr_t value)
{
    size_t low = 0, high = g_allocation_count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if ((uintptr_t)g_allocations[mid].base <= value) low = mid + 1; else high = mid;
    }
    return low;
}

static BeerAllocation *insert_allocation_locked(void *base)
{
    if (g_allocation_count == g_allocation_capacity) {
        const size_t capacity = g_allocation_capacity ? g_allocation_capacity * 2 : 1024;
        BeerAllocation *grown = realloc(g_allocations, capacity * sizeof(*grown));
        if (!grown) return NULL;
        g_allocations = grown;
        g_allocation_capacity = capacity;
    }
    const size_t at = allocation_upper_bound_locked((uintptr_t)base);
    memmove(&g_allocations[at + 1], &g_allocations[at], (g_allocation_count - at) * sizeof(*g_allocations));
    ++g_allocation_count;
    memset(&g_allocations[at], 0, sizeof(g_allocations[at]));
    return &g_allocations[at];
}

static void remove_allocation_locked(BeerAllocation *allocation)
{
    const size_t at = (size_t)(allocation - g_allocations);
    memmove(&g_allocations[at], &g_allocations[at + 1], (g_allocation_count - at - 1) * sizeof(*g_allocations));
    --g_allocation_count;
}

static size_t page_size(void)
{
    static size_t value;
    if (!value) {
        long queried = sysconf(_SC_PAGESIZE);
        value = queried > 0 ? (size_t)queried : 4096u;
    }
    return value;
}

static uintptr_t align_down(uintptr_t value, size_t alignment)
{
    return value & ~((uintptr_t)alignment - 1u);
}

static size_t align_up_size(size_t value, size_t alignment)
{
    if (value > SIZE_MAX - (alignment - 1u)) return 0;
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static int windows_to_host_protection(uint32_t protection)
{
    switch (protection & UINT32_C(0xff)) {
    case BEER_PAGE_NOACCESS: return PROT_NONE;
    case BEER_PAGE_READONLY: return PROT_READ;
    case BEER_PAGE_READWRITE: return PROT_READ | PROT_WRITE;
    /* Conventional Windows x86 page tables cannot prohibit data reads while
     * allowing execution. Linux PROT_EXEC alone can instead enable an implicit
     * execute-only protection key. Preserve the x86 guest's effective access,
     * independently of the host, and keep requested flags in page metadata. */
    case BEER_PAGE_EXECUTE: return PROT_EXEC | PROT_READ;
    case BEER_PAGE_EXECUTE_READ: return PROT_EXEC | PROT_READ;
    case BEER_PAGE_EXECUTE_READWRITE: return PROT_EXEC | PROT_READ | PROT_WRITE;
    default: return -1;
    }
}

static uint32_t host_to_windows_protection(int read, int write, int execute)
{
    if (execute) {
        if (write) return BEER_PAGE_EXECUTE_READWRITE;
        if (read) return BEER_PAGE_EXECUTE_READ;
        return BEER_PAGE_EXECUTE;
    }
    if (write) return BEER_PAGE_READWRITE;
    if (read) return BEER_PAGE_READONLY;
    return BEER_PAGE_NOACCESS;
}

static BeerAllocation *find_allocation_locked(const void *address)
{
    const uintptr_t value = (uintptr_t)address;
    const size_t after = allocation_upper_bound_locked(value);
    if (!after) return NULL;
    BeerAllocation *candidate = &g_allocations[after - 1];
    return value - (uintptr_t)candidate->base < candidate->size ? candidate : NULL;
}

int beer_virtual_try_tracked_range(uintptr_t address, uintptr_t *base, size_t *size)
{
    if (pthread_mutex_trylock(&g_allocation_mutex) != 0) return -1;
    const BeerAllocation *allocation = find_allocation_locked((const void *)address);
    const int found = allocation != NULL;
    if (found) {
        *base = (uintptr_t)allocation->base;
        *size = allocation->size;
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    return found;
}

uint64_t g_beer_vm_live_bytes;   /* mapped by VirtualAlloc, not yet released */

static int query_proc_map(uintptr_t address, uintptr_t *start, uintptr_t *end,
                          int *read, int *write, int *execute, int *shared,
                          uintptr_t *next_start);
static BeerImageLookup g_image_lookup;

/* Memory Beer's VirtualAlloc did not hand out but the program owns: private, writable host memory that is not a
 * loaded image (the C heap behind HeapAlloc/malloc). On Windows heap memory lives in VirtualAlloc'd segments, so
 * MEM_DECOMMIT / MEM_COMMIT on pages of a heap block work there, and allocators rely on it: JavaFX's WebKit
 * decommits pages of its heap-allocated blocks and aborts when VirtualFree fails (TLauncher's launcher page). */
static int host_owned_writable_range(uintptr_t base, size_t length)
{
    if (!length) return 0;
    if (g_image_lookup) {
        uintptr_t image_base = 0;
        size_t image_size = 0;
        if (g_image_lookup(base, &image_base, &image_size) && image_size && base - image_base < image_size) return 0;
    }
    const uintptr_t end = base + length;
    for (uintptr_t at = base; at < end;) {
        uintptr_t start = 0, stop = 0, next = 0;
        int read = 0, write = 0, execute = 0, shared = 0;
        if (!query_proc_map(at, &start, &stop, &read, &write, &execute, &shared, &next) || !read || !write || shared)
            return 0;
        at = stop;
    }
    return 1;
}

/* ---- Placeholders ----
 * Kept apart from g_allocations because they have no pages to account for: a collector reserves tens of GiB this way,
 * and a per-page protection table for that would cost tens of MiB. Sorted by base, under g_allocation_mutex. */
typedef struct { uintptr_t base; size_t size; } BeerPlaceholder;
static BeerPlaceholder *g_placeholders;
static size_t g_placeholder_count, g_placeholder_capacity;

/* Index of the placeholder containing `value`, or -1. */
static ptrdiff_t placeholder_find_locked(uintptr_t value)
{
    size_t low = 0, high = g_placeholder_count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if (g_placeholders[mid].base <= value) low = mid + 1; else high = mid;
    }
    return low && value - g_placeholders[low - 1].base < g_placeholders[low - 1].size ? (ptrdiff_t)low - 1 : -1;
}

/* Room for `more` entries, so that the operations below cannot fail half way. */
static int placeholder_room_locked(size_t more)
{
    if (g_placeholder_count + more <= g_placeholder_capacity) return 1;
    const size_t capacity = g_placeholder_capacity ? g_placeholder_capacity * 2 : 256;
    BeerPlaceholder *grown = realloc(g_placeholders, capacity * sizeof(*grown));
    if (!grown) { errno = ENOMEM; return 0; }
    g_placeholders = grown;
    g_placeholder_capacity = capacity;
    return 1;
}

static void placeholder_insert_locked(uintptr_t base, size_t size)
{
    size_t at = g_placeholder_count;
    while (at && g_placeholders[at - 1].base > base) { g_placeholders[at] = g_placeholders[at - 1]; --at; }
    g_placeholders[at] = (BeerPlaceholder){ base, size };
    ++g_placeholder_count;
}

static void placeholder_remove_locked(size_t at, size_t count)
{
    memmove(&g_placeholders[at], &g_placeholders[at + count], (g_placeholder_count - at - count) * sizeof(*g_placeholders));
    g_placeholder_count -= count;
}

static int placeholder_range_valid(const void *address, size_t size)
{
    const size_t page = page_size();
    if (address && size && !((uintptr_t)address & (page - 1)) && !(size & (page - 1)) &&
        size <= UINTPTR_MAX - (uintptr_t)address) return 1;
    errno = EINVAL;
    return 0;
}

void *beer_placeholder_reserve(void *address, size_t size, size_t alignment)
{
    const size_t granularity = 65536;
    if (alignment < granularity) alignment = granularity;
    if (!size || (size & (page_size() - 1)) || (alignment & (alignment - 1)) ||
        ((uintptr_t)address & (granularity - 1)) || size > SIZE_MAX - alignment) { errno = EINVAL; return NULL; }
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    void *mapped;
    if (address) {
        mapped = mmap(address, size, PROT_NONE, flags | MAP_FIXED_NOREPLACE, -1, 0);
        if (mapped != MAP_FAILED && mapped != address) { munmap(mapped, size); errno = EEXIST; return NULL; }
    } else {
        mapped = beer_vm_map_bottom_up(size, alignment, PROT_NONE, MAP_NORESERVE);
        if (mapped == MAP_FAILED) {
            char *raw = mmap(NULL, size + alignment, PROT_NONE, flags, -1, 0);
            if (raw == MAP_FAILED) return NULL;
            char *base = (char *)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
            if (base > raw) munmap(raw, (size_t)(base - raw));
            if (raw + alignment > base) munmap(base + size, (size_t)(raw + alignment - base));
            mapped = base;
        }
    }
    if (mapped == MAP_FAILED) return NULL;
    if (!beer_placeholder_put(mapped, size)) { beer_vm_unmap_bottom_up(mapped, size); return NULL; }
    return mapped;
}

int beer_placeholder_put(void *address, size_t size)
{
    if (!placeholder_range_valid(address, size)) return 0;
    pthread_mutex_lock(&g_allocation_mutex);
    const int stored = placeholder_room_locked(1);
    if (stored) placeholder_insert_locked((uintptr_t)address, size);
    pthread_mutex_unlock(&g_allocation_mutex);
    return stored;
}

int beer_placeholder_take(void *address, size_t size)
{
    if (!placeholder_range_valid(address, size)) return 0;
    pthread_mutex_lock(&g_allocation_mutex);
    const ptrdiff_t at = placeholder_find_locked((uintptr_t)address);
    const int exact = at >= 0 && g_placeholders[at].base == (uintptr_t)address && g_placeholders[at].size == size;
    if (exact) placeholder_remove_locked((size_t)at, 1);
    pthread_mutex_unlock(&g_allocation_mutex);
    if (!exact) errno = EINVAL;
    return exact;
}

int beer_placeholder_split(void *address, size_t size)
{
    if (!placeholder_range_valid(address, size)) return 0;
    const uintptr_t start = (uintptr_t)address, end = start + size;
    int done = 0;
    errno = EINVAL;
    pthread_mutex_lock(&g_allocation_mutex);
    const ptrdiff_t at = placeholder_find_locked(start);
    BeerAllocation *allocation = at < 0 ? find_allocation_locked(address) : NULL;
    if (at >= 0) {
        const BeerPlaceholder whole = g_placeholders[at];
        if (size < whole.size && end <= whole.base + whole.size && placeholder_room_locked(2)) {
            g_placeholders[at] = (BeerPlaceholder){ start, size };
            if (whole.base < start) placeholder_insert_locked(whole.base, start - whole.base);
            if (end < whole.base + whole.size) placeholder_insert_locked(end, whole.base + whole.size - end);
            done = 1;
        }
    } else if (allocation && (uintptr_t)allocation->base == start && allocation->size == size && !allocation->write_watch &&
               placeholder_room_locked(1) &&
               mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == address) {
        g_beer_vm_live_bytes -= size;
        free(allocation->page_protect);
        remove_allocation_locked(allocation);
        placeholder_insert_locked(start, size);
        done = 1;
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    return done;
}

int beer_placeholder_coalesce(void *address, size_t size)
{
    if (!placeholder_range_valid(address, size)) return 0;
    const uintptr_t start = (uintptr_t)address, end = start + size;
    pthread_mutex_lock(&g_allocation_mutex);
    const ptrdiff_t at = placeholder_find_locked(start);
    size_t count = 0;
    uintptr_t reached = start;
    if (at >= 0 && g_placeholders[at].base == start)
        while (reached < end && (size_t)at + count < g_placeholder_count && g_placeholders[(size_t)at + count].base == reached)
            reached += g_placeholders[(size_t)at + count++].size;
    const int done = reached == end && count > 1;
    if (done) {
        g_placeholders[at].size = size;
        placeholder_remove_locked((size_t)at + 1, count - 1);
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    if (!done) errno = EINVAL;
    return done;
}

void *beer_placeholder_allocate(void *address, size_t size, uint32_t allocation_type, uint32_t protection)
{
    const int host_protection = windows_to_host_protection(protection), commit = (allocation_type & BEER_MEM_COMMIT) != 0;
    if (host_protection < 0 || !(allocation_type & BEER_MEM_RESERVE) ||
        (allocation_type & ~(BEER_MEM_RESERVE | BEER_MEM_COMMIT))) { errno = EINVAL; return NULL; }
    if (!placeholder_range_valid(address, size)) return NULL;
    const size_t pages = size / page_size();
    uint32_t *page_protect = calloc(pages, sizeof(*page_protect));
    if (!page_protect) { errno = ENOMEM; return NULL; }
    if (commit) for (size_t i = 0; i < pages; ++i) page_protect[i] = protection;
    void *result = NULL;
    errno = EINVAL;
    pthread_mutex_lock(&g_allocation_mutex);
    const ptrdiff_t at = placeholder_find_locked((uintptr_t)address);
    if (at >= 0 && g_placeholders[at].base == (uintptr_t)address && g_placeholders[at].size == size &&
        mmap(address, size, commit ? host_protection : PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == address) {
        BeerAllocation *slot = insert_allocation_locked(address);
        if (slot) {
            slot->base = address; slot->size = size; slot->allocation_protect = protection; slot->page_protect = page_protect;
            g_beer_vm_live_bytes += size;
            placeholder_remove_locked((size_t)at, 1);
            result = address;
        } else {
            (void)mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            errno = ENOMEM;
        }
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    if (!result) free(page_protect);
    return result;
}

/* VirtualAlloc(MEM_RESET / MEM_RESET_UNDO) on committed memory (a Beer allocation or host-owned heap memory, see
 * host_owned_writable_range): the pages' contents are no longer needed and may be discarded, but the range stays
 * committed and usable; the call returns the address. MADV_FREE discards lazily, like Windows. MEM_RESET_UNDO keeps
 * whatever is still there. WebKit (JavaFX) aborts when MEM_RESET fails (TLauncher's Play button). */
#define BEER_MEM_RESET      UINT32_C(0x00080000)
#define BEER_MEM_RESET_UNDO UINT32_C(0x01000000)
static void *virtual_reset(void *address, size_t size, uint32_t allocation_type)
{
    const uint32_t kind = allocation_type & (BEER_MEM_RESET | BEER_MEM_RESET_UNDO);
    if (!address || !size || kind == (BEER_MEM_RESET | BEER_MEM_RESET_UNDO) || (allocation_type & ~kind)) {
        errno = EINVAL;
        return NULL;
    }
    const size_t page = page_size();
    const uintptr_t base = align_down((uintptr_t)address, page);
    const size_t prefix = (uintptr_t)address - base;
    if (size > SIZE_MAX - prefix) { errno = EINVAL; return NULL; }
    const size_t length = align_up_size(size + prefix, page);
    if (!length) { errno = EINVAL; return NULL; }
    pthread_mutex_lock(&g_allocation_mutex);
    BeerAllocation *allocation = find_allocation_locked((void *)base);
    int valid = 0;
    if (allocation) {
        const size_t first = (base - (uintptr_t)allocation->base) / page;
        valid = length <= allocation->size - (base - (uintptr_t)allocation->base);
        for (size_t i = 0; valid && i < length / page; ++i)
            if (!allocation->page_protect[first + i]) valid = 0;          /* reserved but not committed */
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    if (!allocation) valid = host_owned_writable_range(base, length);
    if (!valid) { errno = EINVAL; return NULL; }
#ifdef MADV_FREE
    if (kind == BEER_MEM_RESET) (void)madvise((void *)base, length, MADV_FREE);
#endif
    if (getenv("BEER_VM_FREE_DIAGNOSTICS"))
        fprintf(stderr, "[VM RESET%s] address=%p length=%#zx %s\n", kind == BEER_MEM_RESET ? "" : " UNDO",
                (void *)base, length, allocation ? "allocation" : "host");
    return (void *)base;
}

static void *virtual_alloc_aligned(void *address, size_t size, uint32_t allocation_type,
                                   uint32_t protection, size_t alignment)
{
    const int write_watch = (allocation_type & BEER_MEM_WRITE_WATCH) != 0;
    if (write_watch && (!(allocation_type & BEER_MEM_RESERVE) ||
                        (allocation_type & (BEER_MEM_RESET | BEER_MEM_RESET_UNDO)))) {
        errno = EINVAL;
        return NULL;
    }
    if (allocation_type & (BEER_MEM_RESET | BEER_MEM_RESET_UNDO))
        return virtual_reset(address, size, allocation_type);
    if (!size || !(allocation_type & (BEER_MEM_RESERVE | BEER_MEM_COMMIT))) {
        errno = EINVAL;
        return NULL;
    }
    int host_protection = windows_to_host_protection(protection);
    if (host_protection < 0) {
        errno = EINVAL;
        return NULL;
    }
    size_t page = page_size();
    uintptr_t requested = align_down((uintptr_t)address, page);
    size_t prefix = address ? (uintptr_t)address - requested : 0;
    if (size > SIZE_MAX - prefix) { errno = ENOMEM; return NULL; }
    size_t mapped_size = align_up_size(size + prefix, page);
    if (!mapped_size) {
        errno = ENOMEM;
        return NULL;
    }
    if (!(allocation_type & BEER_MEM_COMMIT)) host_protection = PROT_NONE;
    if (address) {
        /* Commit (or re-commit) pages inside a region this loader already reserved. */
        pthread_mutex_lock(&g_allocation_mutex);
        BeerAllocation *existing = find_allocation_locked((void *)requested);
        int inside = existing &&
            mapped_size <= existing->size - (requested - (uintptr_t)existing->base);
        if (existing) {
            if (!inside || !(allocation_type & BEER_MEM_COMMIT) ||
                (allocation_type & BEER_MEM_RESERVE)) {
                pthread_mutex_unlock(&g_allocation_mutex);
                errno = EEXIST;
                return NULL;
            }
            if (mprotect((void *)requested, mapped_size, host_protection) != 0) {
                pthread_mutex_unlock(&g_allocation_mutex);
                return NULL;
            }
            size_t first = (requested - (uintptr_t)existing->base) / page;
            for (size_t i = 0; i < mapped_size / page; ++i)
                existing->page_protect[first + i] = protection;
            pthread_mutex_unlock(&g_allocation_mutex);
            return (void *)requested;
        }
        pthread_mutex_unlock(&g_allocation_mutex);
        /* A nonnull commit-only address must belong to an existing reservation;
         * mmap must not silently turn an invalid commit into a fresh reserve. Host-owned memory (the C heap,
         * see host_owned_writable_range) is already committed: Windows returns the address unchanged. */
        if (!(allocation_type & BEER_MEM_RESERVE)) {
            if (host_owned_writable_range(requested, mapped_size)) return (void *)requested;
            errno = EINVAL;
            return NULL;
        }
    }
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
    if (address) flags |= MAP_FIXED_NOREPLACE;
#endif
    void *mapped;
    if (!address) {
        /* Windows reserves in 64 KiB allocation-granularity units and returns
         * 64 KiB-aligned bases; runtimes and allocators rely on that. */
        size_t granularity = 65536;
        if (alignment > granularity) granularity = alignment;
        size_t region = align_up_size(mapped_size, granularity);
        if (!region) { errno = ENOMEM; return NULL; }
        size_t span = region + granularity;
        if (span < region) { errno = ENOMEM; return NULL; }
        /* Bottom-up like Windows, unless the caller asked for MEM_TOP_DOWN. */
        void *low = (allocation_type & UINT32_C(0x00100000)) ? MAP_FAILED
                  : beer_vm_map_bottom_up(region, granularity, host_protection, 0);
        if (low != MAP_FAILED) {
            mapped = low;
            mapped_size = region;
            goto mapped_done;
        }
        void *raw = mmap(NULL, span, host_protection, flags, -1, 0);
        if (raw == MAP_FAILED) return NULL;
        uintptr_t base = ((uintptr_t)raw + granularity - 1) & ~(uintptr_t)(granularity - 1);
        if (base > (uintptr_t)raw) munmap(raw, base - (uintptr_t)raw);
        uintptr_t tail = base + region, raw_end = (uintptr_t)raw + span;
        if (raw_end > tail) munmap((void *)tail, raw_end - tail);
        mapped = (void *)base;
        mapped_size = region;
    } else {
        mapped = mmap((void *)requested, mapped_size, host_protection, flags, -1, 0);
    }
mapped_done:
    if (mapped == MAP_FAILED) return NULL;
#ifndef MAP_FIXED_NOREPLACE
    if (address && mapped != (void *)requested) {
        munmap(mapped, mapped_size);
        errno = EEXIST;
        return NULL;
    }
#endif
    uint32_t *page_protect = calloc(mapped_size / page, sizeof(*page_protect));
    if (!page_protect) { munmap(mapped, mapped_size); errno = ENOMEM; return NULL; }
    if (allocation_type & BEER_MEM_COMMIT)
        for (size_t i = 0; i < mapped_size / page; ++i) page_protect[i] = protection;
    pthread_mutex_lock(&g_allocation_mutex);
    if (write_watch && watch_register(mapped, mapped_size) < 0) {
        const int error = errno;
        pthread_mutex_unlock(&g_allocation_mutex);
        free(page_protect);
        beer_vm_unmap_bottom_up(mapped, mapped_size);
        errno = error;
        return NULL;
    }
    BeerAllocation *slot = insert_allocation_locked(mapped);
    if (slot) {
        g_beer_vm_live_bytes += mapped_size;
        slot->base = mapped;
        slot->size = mapped_size;
        slot->allocation_protect = protection;
        slot->page_protect = page_protect;
        slot->write_watch = write_watch;
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    if (!slot) {
        free(page_protect);
        beer_vm_unmap_bottom_up(mapped, mapped_size);
        errno = ENOMEM;
        return NULL;
    }
    return mapped;
}

void *beer_virtual_alloc(void *address, size_t size, uint32_t allocation_type,
                         uint32_t protection)
{
    return virtual_alloc_aligned(address, size, allocation_type, protection, 0);
}

/* VirtualAlloc2 with an alignment requirement (power of two, 0 = allocation granularity). */
void *beer_virtual_alloc_aligned(size_t size, size_t alignment, uint32_t allocation_type,
                                 uint32_t protection)
{
    if (alignment & (alignment - 1)) { errno = EINVAL; return NULL; }
    return virtual_alloc_aligned(NULL, size, allocation_type, protection, alignment);
}

static int virtual_free(void *address, size_t size, uint32_t free_type, int allow_host_fallback,
                        size_t *decommitted)
{
    if (!address) { errno = EINVAL; return 0; }
    if (free_type == BEER_MEM_RELEASE) {
        if (size != 0) { errno = EINVAL; return 0; }
        pthread_mutex_lock(&g_allocation_mutex);
        BeerAllocation *allocation = find_allocation_locked(address);
        const ptrdiff_t placeholder = allocation ? -1 : placeholder_find_locked((uintptr_t)address);
        if (placeholder >= 0 && g_placeholders[placeholder].base == (uintptr_t)address) {
            const size_t placeholder_size = g_placeholders[placeholder].size;
            placeholder_remove_locked((size_t)placeholder, 1);
            pthread_mutex_unlock(&g_allocation_mutex);
            beer_vm_unmap_bottom_up(address, placeholder_size);
            return 1;
        }
        if (!allocation || allocation->base != address) {
            pthread_mutex_unlock(&g_allocation_mutex);
            errno = EINVAL;
            return 0;
        }
        void *base = allocation->base;
        size_t allocation_size = allocation->size;
        g_beer_vm_live_bytes -= allocation_size;
        free(allocation->page_protect);
        remove_allocation_locked(allocation);
        pthread_mutex_unlock(&g_allocation_mutex);
        beer_vm_unmap_bottom_up(base, allocation_size);
        return 1;
    }
    if (free_type == BEER_MEM_DECOMMIT) {
        size_t page = page_size();
        uintptr_t base = align_down((uintptr_t)address, page);
        size_t prefix = (uintptr_t)address - base;
        if (size > SIZE_MAX - prefix) { errno = EINVAL; return 0; }
        size_t length = align_up_size(prefix + size, page);
        if (size && !length) { errno = EINVAL; return 0; }
        pthread_mutex_lock(&g_allocation_mutex);
        BeerAllocation *allocation = find_allocation_locked((void *)base);
        /* A zero size decommits the entire reservation only when the caller
         * supplies its exact allocation base. The reservation remains owned. */
        if (!size) {
            if (!allocation || allocation->base != address) {
                pthread_mutex_unlock(&g_allocation_mutex);
                errno = EINVAL;
                return 0;
            }
            length = allocation->size;
        }
        if (!allocation && allow_host_fallback) {
            pthread_mutex_unlock(&g_allocation_mutex);
            /* Pages of host-owned memory (see host_owned_writable_range): drop their contents, which read back
             * as zeros like freshly committed pages. They stay mapped: the host allocator still owns them. */
            if (size && host_owned_writable_range(base, length)) {
                (void)madvise((void *)base, length, MADV_DONTNEED);
                if (getenv("BEER_VM_FREE_DIAGNOSTICS"))
                    fprintf(stderr, "[VM DECOMMIT HOST] address=%p length=%#zx\n", (void *)base, length);
                return 1;
            }
            pthread_mutex_lock(&g_allocation_mutex);
        }
        if (!allocation || length > allocation->size - (base - (uintptr_t)allocation->base)) {
            if (getenv("BEER_VM_FREE_DIAGNOSTICS"))
                fprintf(stderr, "[VM DECOMMIT RANGE] address=%p length=%#zx allocation=%p size=%#zx\n",
                        (void *)base, length, allocation ? allocation->base : NULL,
                        allocation ? allocation->size : 0);
            pthread_mutex_unlock(&g_allocation_mutex);
            errno = EINVAL;
            return 0;
        }
        if (mprotect((void *)base, length, PROT_NONE) != 0) {
            const int error = errno;
            pthread_mutex_unlock(&g_allocation_mutex);
            errno = error;
            return 0;
        }
        (void)madvise((void *)base, length, MADV_DONTNEED);
        size_t first = (base - (uintptr_t)allocation->base) / page;
        memset(allocation->page_protect + first, 0, length / page * sizeof(uint32_t));
    #ifdef BEER_HAS_WRITE_WATCH_BACKEND
        if (allocation->write_watch && watch_arm((void *)base, length) < 0) {
            const int error = errno;
            pthread_mutex_unlock(&g_allocation_mutex);
            errno = error;
            return 0;
        }
    #endif
        if (decommitted) *decommitted = length;
        pthread_mutex_unlock(&g_allocation_mutex);
        return 1;
    }
    errno = EINVAL;
    return 0;
}

int beer_virtual_free(void *address, size_t size, uint32_t free_type)
{
    if (free_type == (BEER_MEM_RELEASE | BEER_MEM_PRESERVE_PLACEHOLDER)) return beer_placeholder_split(address, size);
    if (free_type == (BEER_MEM_RELEASE | BEER_MEM_COALESCE_PLACEHOLDERS)) return beer_placeholder_coalesce(address, size);
    return virtual_free(address, size, free_type, 1, NULL);
}

int beer_virtual_free_tracked(void *address, size_t size, uint32_t free_type, size_t *decommitted)
{
    return virtual_free(address, size, free_type, 0, decommitted);
}

int beer_virtual_write_watch(void *address, size_t size, int reset,
                             void **pages, size_t *count, uint32_t *granularity)
{
#ifdef BEER_HAS_WRITE_WATCH_BACKEND
    const size_t page = page_size();
    const uintptr_t base = align_down((uintptr_t)address, page);
    const size_t prefix = (uintptr_t)address - base;
    if (!address || !size || size > SIZE_MAX - prefix ||
        (pages ? (!count || !*count || !granularity) : !reset)) return EINVAL;
    const size_t length = align_up_size(prefix + size, page);
    if (!length || length > UINTPTR_MAX - base) return EINVAL;
    pthread_mutex_lock(&g_allocation_mutex);
    BeerAllocation *allocation = find_allocation_locked((void *)base);
    if (!allocation || !allocation->write_watch ||
        length > allocation->size - (base - (uintptr_t)allocation->base)) {
        pthread_mutex_unlock(&g_allocation_mutex);
        return EINVAL;
    }
    int error = 0;
    if (!pages) {
        if (watch_arm((void *)base, length) < 0) error = errno;
    } else {
        const uintptr_t end = base + length;
        const size_t capacity = *count;
        size_t used = 0;
        for (uintptr_t cursor = base; cursor < end && used < capacity;) {
            struct page_region ranges[64];
            struct pm_scan_arg scan = {
                .size = sizeof(scan), .start = cursor, .end = end,
                .flags = PM_SCAN_CHECK_WPASYNC | (reset ? PM_SCAN_WP_MATCHING : 0),
                .vec = (uintptr_t)ranges, .vec_len = sizeof(ranges) / sizeof(*ranges),
                .max_pages = capacity - used, .category_mask = PAGE_IS_WRITTEN,
                .return_mask = PAGE_IS_WRITTEN,
            };
            const int found = ioctl(g_watch_pagemap, PAGEMAP_SCAN, &scan);
            if (found < 0) { error = errno; break; }
            if (scan.walk_end <= cursor) { error = EIO; break; }
            for (int i = 0; i < found; ++i)
                for (uintptr_t at = ranges[i].start; at < ranges[i].end; at += page)
                    pages[used++] = (void *)at;
            cursor = scan.walk_end;
        }
        if (!error) {
            *count = used;
            *granularity = (uint32_t)page;
        }
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    return error;
#else
    (void)address; (void)size; (void)reset; (void)pages; (void)count; (void)granularity;
    return ENOTSUP;
#endif
}

static int query_proc_map(uintptr_t address, uintptr_t *start, uintptr_t *end,
                          int *read, int *write, int *execute, int *shared,
                          uintptr_t *next_start)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return 0;
    char line[1024];
    int found = 0;
    *next_start = UINTPTR_MAX;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long first = 0, last = 0;
        char permissions[5] = {0};
        if (sscanf(line, "%lx-%lx %4s", &first, &last, permissions) != 3) continue;
        if ((uintptr_t)first > address && (uintptr_t)first < *next_start)
            *next_start = (uintptr_t)first;
        if (address >= (uintptr_t)first && address < (uintptr_t)last) {
            *start = (uintptr_t)first;
            *end = (uintptr_t)last;
            *read = permissions[0] == 'r';
            *write = permissions[1] == 'w';
            *execute = permissions[2] == 'x';
            *shared = permissions[3] == 's';
            found = 1;
            break;
        }
    }
    fclose(maps);
    return found;
}

static BeerImageLookup g_image_lookup;

void beer_virtual_set_image_lookup(BeerImageLookup lookup)
{
    g_image_lookup = lookup;
}

size_t beer_virtual_query(const void *address, BeerMemoryBasicInformation *info,
                          size_t info_size)
{
    if (!info || info_size < sizeof(*info)) return 0;
    uintptr_t value = (uintptr_t)address;
    uintptr_t start = 0, end = 0, next = UINTPTR_MAX;
    int read = 0, write = 0, execute = 0, shared = 0;
    memset(info, 0, sizeof(*info));
    if (value >= 0x7ffe0000u && value < 0x7ffe1000u) {   /* KUSER_SHARED_DATA: one private read-only page (Beer's backing is larger and shared) */
        info->base_address = info->allocation_base = 0x7ffe0000u;
        info->region_size = 0x1000;
        info->state = BEER_MEM_COMMIT;
        info->protect = info->allocation_protect = BEER_PAGE_READONLY;
        info->type = BEER_MEM_PRIVATE;
        return sizeof(*info);
    }
    /* Inside a VirtualAlloc region every field comes from the allocation table, so /proc/self/maps is not read:
     * parsing it costs thousands of read syscalls per query and holds the kernel's mmap lock while it is generated,
     * stalling every thread that maps memory or faults meanwhile (RE9's streaming thread queries constantly and
     * froze its job workers for 10-15 ms whenever new assets streamed in). */
    pthread_mutex_lock(&g_allocation_mutex);
    BeerAllocation *tracked = find_allocation_locked(address);
    if (tracked) {
        const size_t page = page_size();
        const size_t index = (value - (uintptr_t)tracked->base) / page, count = tracked->size / page;
        const uint32_t protection = tracked->page_protect[index];
        size_t last = index + 1;
        while (last < count && tracked->page_protect[last] == protection) ++last;
        info->base_address = (uintptr_t)tracked->base + index * page;
        info->region_size = (last - index) * page;
        info->allocation_base = (uint64_t)(uintptr_t)tracked->base;
        info->allocation_protect = tracked->allocation_protect;
        info->state = protection ? BEER_MEM_COMMIT : BEER_MEM_RESERVE;
        info->protect = protection ? protection : BEER_PAGE_NOACCESS;
        info->type = BEER_MEM_PRIVATE;
        pthread_mutex_unlock(&g_allocation_mutex);
        uintptr_t image_base = 0;
        size_t image_size = 0;
        if (g_image_lookup && g_image_lookup(value, &image_base, &image_size) && image_size &&
            value - image_base < image_size) {
            info->type = BEER_MEM_IMAGE;
            info->allocation_base = image_base;
            info->allocation_protect = BEER_PAGE_EXECUTE_WRITECOPY;
            const uintptr_t image_end = image_base + image_size;
            if (info->base_address + info->region_size > image_end)
                info->region_size = image_end - info->base_address;
        }
        return sizeof(*info);
    }
    const ptrdiff_t placeholder = placeholder_find_locked(value);
    if (placeholder >= 0) {
        const BeerPlaceholder found = g_placeholders[placeholder];
        pthread_mutex_unlock(&g_allocation_mutex);
        info->base_address = align_down(value, page_size());
        info->region_size = found.base + found.size - info->base_address;
        info->allocation_base = found.base;
        info->allocation_protect = info->protect = BEER_PAGE_NOACCESS;
        info->state = BEER_MEM_RESERVE;
        info->type = BEER_MEM_PRIVATE;
        return sizeof(*info);
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    if (!query_proc_map(value, &start, &end, &read, &write, &execute, &shared, &next)) {
        size_t page = page_size();
        start = align_down(value, page);
        end = next == UINTPTR_MAX ? UINTPTR_MAX : next;
        info->base_address = start;
        info->region_size = end > start ? end - start : page;
        info->state = BEER_MEM_FREE;
        return sizeof(*info);
    }
    /* VirtualQuery starts at the requested page, then scans FORWARD. Returning
     * an earlier VMA/allocation base gives incorrect sizes to region walkers. */
    uintptr_t query_start = align_down(value, page_size());
    info->base_address = query_start;
    info->region_size = end - query_start;
    info->state = BEER_MEM_COMMIT;
    info->protect = host_to_windows_protection(read, write, execute);
    info->type = shared ? BEER_MEM_MAPPED : BEER_MEM_PRIVATE;

    pthread_mutex_lock(&g_allocation_mutex);
    BeerAllocation *allocation = find_allocation_locked(address);
    if (allocation) {
        info->allocation_base = (uint64_t)(uintptr_t)allocation->base;
        info->allocation_protect = allocation->allocation_protect;
        info->type = BEER_MEM_PRIVATE;
        size_t page = page_size();
        size_t index = (value - (uintptr_t)allocation->base) / page;
        uint32_t protection = allocation->page_protect[index];
        size_t first = index, last = index + 1, count = allocation->size / page;
        while (last < count && allocation->page_protect[last] == protection) ++last;
        info->base_address = (uintptr_t)allocation->base + first * page;
        info->region_size = (last - first) * page;
        info->state = protection ? BEER_MEM_COMMIT : BEER_MEM_RESERVE;
        info->protect = protection ? protection : BEER_PAGE_NOACCESS;
    } else {
        info->allocation_base = start;
        info->allocation_protect = info->protect;
    }
    pthread_mutex_unlock(&g_allocation_mutex);
    /* Pages of a loaded image: MEM_IMAGE, one allocation from the image base (created PAGE_EXECUTE_WRITECOPY), and
     * no region past the image end. Integrity checks compare these against their own module. */
    uintptr_t image_base = 0;
    size_t image_size = 0;
    if (g_image_lookup && g_image_lookup(value, &image_base, &image_size) && image_size &&
        value - image_base < image_size) {
        info->type = BEER_MEM_IMAGE;
        info->allocation_base = image_base;
        info->allocation_protect = BEER_PAGE_EXECUTE_WRITECOPY;
        const uintptr_t image_end = image_base + image_size;
        if (info->base_address + info->region_size > image_end)
            info->region_size = image_end - info->base_address;
    }
    return sizeof(*info);
}

int beer_virtual_protect(void *address, size_t size, uint32_t new_protection,
                         uint32_t *old_protection)
{
    if (!address || !size) return 0;
    BeerMemoryBasicInformation info;
    if (!beer_virtual_query(address, &info, sizeof(info)) || info.state != BEER_MEM_COMMIT)
        return 0;
    int host_protection = windows_to_host_protection(new_protection);
    if (host_protection < 0) return 0;
    size_t page = page_size();
    uintptr_t base = align_down((uintptr_t)address, page);
    size_t prefix = (uintptr_t)address - base;
    if (size > SIZE_MAX - prefix) return 0;
    size_t length = align_up_size(prefix + size, page);
    if (!length) return 0;
    pthread_mutex_lock(&g_allocation_mutex);
    BeerAllocation *allocation = find_allocation_locked((void *)base);
    size_t first = allocation ? (base - (uintptr_t)allocation->base) / page : 0;
    if (allocation) {
        if (length > allocation->size - (base - (uintptr_t)allocation->base)) {
            pthread_mutex_unlock(&g_allocation_mutex);
            return 0;
        }
        for (size_t i = 0; i < length / page; ++i)
            if (!allocation->page_protect[first + i]) {
                pthread_mutex_unlock(&g_allocation_mutex);
                return 0;
            }
        info.protect = allocation->page_protect[first];
    }
    if (mprotect((void *)base, length, host_protection) != 0) {
        pthread_mutex_unlock(&g_allocation_mutex);
        return 0;
    }
    if (allocation)
        for (size_t i = 0; i < length / page; ++i)
            allocation->page_protect[first + i] = new_protection;
    pthread_mutex_unlock(&g_allocation_mutex);
    if (old_protection) *old_protection = info.protect;
    return 1;
}

void beer_virtual_memory_reset(void)
{
    pthread_mutex_lock(&g_allocation_mutex);
    for (size_t index = 0; index < g_allocation_count; ++index) {
        munmap(g_allocations[index].base, g_allocations[index].size);
        free(g_allocations[index].page_protect);
    }
    for (size_t index = 0; index < g_placeholder_count; ++index)
        munmap((void *)g_placeholders[index].base, g_placeholders[index].size);
    g_placeholder_count = 0;
    g_allocation_count = 0;
    g_beer_vm_live_bytes = 0;
    pthread_mutex_unlock(&g_allocation_mutex);
}

/* Diagnostics (BEER_MEM_PROF): live VirtualAlloc reservations and their mapped bytes. */
size_t beer_virtual_live_count(void)
{
    pthread_mutex_lock(&g_allocation_mutex);
    const size_t n = g_allocation_count;
    pthread_mutex_unlock(&g_allocation_mutex);
    return n;
}

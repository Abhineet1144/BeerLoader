#ifndef BEER_WIN32_VIRTUAL_MEMORY_H
#define BEER_WIN32_VIRTUAL_MEMORY_H

#include <stddef.h>
#include <stdint.h>

#define BEER_MEM_COMMIT      UINT32_C(0x00001000)
#define BEER_MEM_RESERVE     UINT32_C(0x00002000)
#define BEER_MEM_DECOMMIT    UINT32_C(0x00004000)
#define BEER_MEM_RELEASE     UINT32_C(0x00008000)
#define BEER_MEM_FREE        UINT32_C(0x00010000)
#define BEER_MEM_PRIVATE     UINT32_C(0x00020000)
#define BEER_MEM_MAPPED      UINT32_C(0x00040000)
#define BEER_MEM_WRITE_WATCH UINT32_C(0x00200000)
#define BEER_MEM_IMAGE       UINT32_C(0x01000000)
/* Placeholders (VirtualAlloc2, VirtualFree, MapViewOfFile3, UnmapViewOfFile2). The values overlap other flags; which
 * meaning applies follows from the call. */
#define BEER_MEM_COALESCE_PLACEHOLDERS UINT32_C(0x00000001)
#define BEER_MEM_PRESERVE_PLACEHOLDER  UINT32_C(0x00000002)
#define BEER_MEM_REPLACE_PLACEHOLDER   UINT32_C(0x00004000)
#define BEER_MEM_RESERVE_PLACEHOLDER   UINT32_C(0x00040000)

#define BEER_PAGE_NOACCESS          UINT32_C(0x01)
#define BEER_PAGE_READONLY          UINT32_C(0x02)
#define BEER_PAGE_READWRITE         UINT32_C(0x04)
#define BEER_PAGE_EXECUTE           UINT32_C(0x10)
#define BEER_PAGE_EXECUTE_READ      UINT32_C(0x20)
#define BEER_PAGE_EXECUTE_READWRITE UINT32_C(0x40)
#define BEER_PAGE_EXECUTE_WRITECOPY UINT32_C(0x80)

/* Windows AMD64 MEMORY_BASIC_INFORMATION layout (48 bytes). */
typedef struct BeerMemoryBasicInformation {
    uint64_t base_address;
    uint64_t allocation_base;
    uint32_t allocation_protect;
    uint32_t alignment1;
    uint64_t region_size;
    uint32_t state;
    uint32_t protect;
    uint32_t type;
    uint32_t alignment2;
} BeerMemoryBasicInformation;

void *beer_virtual_alloc(void *address, size_t size, uint32_t allocation_type,
                         uint32_t protection);
void *beer_virtual_alloc_aligned(size_t size, size_t alignment, uint32_t allocation_type,
                                 uint32_t protection);
/* A placeholder is reserved address space that cannot be committed. It can be split, joined with its neighbours, and
 * replaced as a whole by private memory or a section view without the address range ever becoming free, which is what
 * concurrent garbage collectors and ring buffers build on. All of these are atomic towards each other.
 * Contract: Microsoft Learn, VirtualAlloc2 (MEM_RESERVE_PLACEHOLDER, MEM_REPLACE_PLACEHOLDER), VirtualFree. */
void *beer_placeholder_reserve(void *address, size_t size, size_t alignment);
/* Turns exactly one whole placeholder into an ordinary private allocation. */
void *beer_placeholder_allocate(void *address, size_t size, uint32_t allocation_type, uint32_t protection);
/* VirtualFree(MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER): splits a range off a larger placeholder, or turns a private
 * allocation back into a placeholder. */
int beer_placeholder_split(void *address, size_t size);
/* VirtualFree(MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS): joins the adjacent placeholders that exactly fill the range. */
int beer_placeholder_coalesce(void *address, size_t size);
/* For section views: take gives up one exact placeholder whose pages stay mapped inaccessible, so the caller can map
 * over them; put makes such a range a placeholder again (its pages must already be mapped inaccessible). */
int beer_placeholder_take(void *address, size_t size);
int beer_placeholder_put(void *address, size_t size);
int beer_virtual_free(void *address, size_t size, uint32_t free_type);
/* NT reservation-only surface: no legacy Win32 host-heap decommit fallback.
 * Ownership validation and decommit execute under the same allocation lock.
 * On decommit success, optionally report the actual page-aligned size. */
int beer_virtual_free_tracked(void *address, size_t size, uint32_t free_type, size_t *decommitted);
/* Diagnostic snapshot: 1 = tracked (outputs set), 0 = absent, -1 = busy. */
int beer_virtual_try_tracked_range(uintptr_t address, uintptr_t *base, size_t *size);
/* Return 0 on success or an errno value. A NULL pages array resets the entire range. */
int beer_virtual_write_watch(void *address, size_t size, int reset,
                             void **pages, size_t *count, uint32_t *granularity);
/* Loaded PE images (the executable and guest DLLs): returns 1 and the image range when `address` is inside one.
 * VirtualQuery reports such pages as MEM_IMAGE with the image base as AllocationBase, as Windows does. */
typedef int (*BeerImageLookup)(uintptr_t address, uintptr_t *base, size_t *size);
void beer_virtual_set_image_lookup(BeerImageLookup lookup);
int beer_virtual_protect(void *address, size_t size, uint32_t new_protection,
                         uint32_t *old_protection);
/* BaseAddress is the requested address rounded DOWN to a page. RegionSize
 * covers only subsequent pages sharing state/protection/allocation identity;
 * AllocationBase alone identifies the beginning of the whole allocation. */
size_t beer_virtual_query(const void *address, BeerMemoryBasicInformation *info,
                          size_t info_size);
int beer_is_bad_string_ptr_a(const char *string, size_t maximum);
int beer_is_bad_string_ptr_w(const uint16_t *string, size_t maximum);
void beer_virtual_memory_reset(void);

/* Windows-style bottom-up placement for guest memory: the lowest free range in [64 KiB, 4 GiB), aligned to
 * `alignment` (at least the 64 KiB allocation granularity), mapped with MAP_FIXED_NOREPLACE so host mappings are
 * never replaced. Returns MAP_FAILED when the low range is full (callers then place memory as before).
 * beer_vm_unmap_bottom_up releases a range obtained here (or ignores any other range after unmapping it). */
void *beer_vm_map_bottom_up(size_t size, size_t alignment, int protection, int extra_flags);
void beer_vm_unmap_bottom_up(void *base, size_t size);
int beer_vm_bottom_up_enabled(void);

#endif

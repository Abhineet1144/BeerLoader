#include "win32_virtual_memory.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <unistd.h>

static void test_tracked_range(void)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    void *host = mmap(NULL, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(host != MAP_FAILED);
    uintptr_t base = 0;
    size_t size = 0;
    assert(beer_virtual_try_tracked_range((uintptr_t)host, &base, &size) == 0);
    assert(base == 0 && size == 0);
    assert(munmap(host, page) == 0);

    void *guest = beer_virtual_alloc(NULL, page, BEER_MEM_RESERVE, BEER_PAGE_READWRITE);
    assert(guest);
    const uintptr_t address = (uintptr_t)guest;
    assert(beer_virtual_try_tracked_range(address + page - 1, &base, &size) == 1);
    assert(base == address && size >= page);
    assert(beer_virtual_free(guest, 0, BEER_MEM_RELEASE));
    assert(beer_virtual_try_tracked_range(address, &base, &size) == 0);
}

static void test_string_pointer_probes(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *memory = mmap(NULL, page * 2, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(memory != MAP_FAILED);
    memset(memory, 'x', page);
    assert(mprotect(memory + page, page, PROT_NONE) == 0);

    assert(!beer_is_bad_string_ptr_a(NULL, 0));
    assert(!beer_is_bad_string_ptr_w(NULL, 0));
    assert(beer_is_bad_string_ptr_a(NULL, 1));
    assert(beer_is_bad_string_ptr_w(NULL, 1));
    assert(beer_is_bad_string_ptr_a(memory + page, 1));
    assert(beer_is_bad_string_ptr_w((uint16_t *)(memory + page), 1));
    assert(!beer_is_bad_string_ptr_a(memory, page));
    assert(beer_is_bad_string_ptr_a(memory, page + 1));
    assert(!beer_is_bad_string_ptr_w((uint16_t *)memory, page / 2));
    assert(beer_is_bad_string_ptr_w((uint16_t *)memory, page / 2 + 1));

    /* A terminator before an unreadable page must win over the short read. */
    memory[page - 1] = 0;
    assert(!beer_is_bad_string_ptr_a(memory + page - 3, SIZE_MAX));
    assert(!beer_is_bad_string_ptr_a(memory, SIZE_MAX));
    assert(beer_is_bad_string_ptr_w((uint16_t *)(memory + page - 2), 2));
    memory[page - 2] = 0;
    assert(!beer_is_bad_string_ptr_w((uint16_t *)(memory + page - 4), SIZE_MAX));
    assert(!beer_is_bad_string_ptr_w((uint16_t *)memory, SIZE_MAX));

    /* UTF-16 counts code units, including unaligned units across page edges. */
    memory[page - 2] = 'x';
    memory[page - 1] = 'x';
    assert(beer_is_bad_string_ptr_w((uint16_t *)(memory + page - 1), 1));
    assert(mprotect(memory + page, page, PROT_READ | PROT_WRITE) == 0);
    memory[page - 1] = memory[page] = 0;
    assert(!beer_is_bad_string_ptr_w((uint16_t *)(memory + page - 1), 1));
    assert(mprotect(memory, page, PROT_READ) == 0);
    errno = EDOM;
    assert(!beer_is_bad_string_ptr_a(memory + page - 1, 1));
    assert(errno == EDOM);
    assert(beer_is_bad_string_ptr_a((const char *)(UINTPTR_MAX - 1), SIZE_MAX));
    assert(beer_is_bad_string_ptr_w((const uint16_t *)(UINTPTR_MAX - 1), SIZE_MAX));
    assert(errno == EDOM);
    assert(munmap(memory, page * 2) == 0);
    assert(beer_is_bad_string_ptr_a(memory, 1));
}

static void test_allocate_query_protect_release(void)
{
    void *memory = beer_virtual_alloc(NULL, 6000, BEER_MEM_RESERVE | BEER_MEM_COMMIT,
                                      BEER_PAGE_READWRITE);
    assert(memory);
    BeerMemoryBasicInformation info;
    assert(beer_virtual_query(memory, &info, sizeof(info)) == sizeof(info));
    assert(info.base_address == (uint64_t)(uintptr_t)memory);
    assert(info.allocation_base == (uint64_t)(uintptr_t)memory);
    assert(info.region_size >= 6000);
    assert(info.state == BEER_MEM_COMMIT);
    assert(info.protect == BEER_PAGE_READWRITE);
    assert(info.type == BEER_MEM_PRIVATE);

    uint32_t old = 0;
    assert(beer_virtual_protect(memory, 4096, BEER_PAGE_READONLY, &old));
    assert(old == BEER_PAGE_READWRITE);
    assert(beer_virtual_query(memory, &info, sizeof(info)) == sizeof(info));
    assert(info.protect == BEER_PAGE_READONLY);
    assert(beer_virtual_free(memory, 0, BEER_MEM_RELEASE));
    assert(beer_virtual_query(memory, &info, sizeof(info)) == sizeof(info));
    assert(info.state == BEER_MEM_FREE);
}

static void test_decommit_validation(void)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *memory = beer_virtual_alloc(NULL, 65536,
        BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE);
    assert(memory);
    BeerMemoryBasicInformation info;
    memory[0] = 0x7a;
    errno = EDOM;
    assert(!beer_virtual_free(memory + page, 0, BEER_MEM_DECOMMIT) && errno == EINVAL);
    errno = EDOM;
    assert(!beer_virtual_free(memory + 65536 - page, 2 * page, BEER_MEM_DECOMMIT) && errno == EINVAL);
    errno = EDOM;
    assert(!beer_virtual_free(memory + 1, SIZE_MAX, BEER_MEM_DECOMMIT) && errno == EINVAL);
    assert(memory[0] == 0x7a);
    assert(beer_virtual_free(memory, 0, BEER_MEM_DECOMMIT));
    assert(beer_virtual_query(memory, &info, sizeof(info)));
    assert(info.state == BEER_MEM_RESERVE && info.region_size == 65536 &&
        info.allocation_base == (uintptr_t)memory);
    assert(beer_virtual_free(memory + page, page, BEER_MEM_DECOMMIT)); /* Already reserved is legal. */
    assert(beer_virtual_alloc(memory, page, BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == memory);
    assert(memory[0] == 0);
    /* Force a host mapping failure, distinct from invalid Win32 ownership. */
    assert(munmap(memory, page) == 0);
    errno = EDOM;
    assert(!beer_virtual_free(memory, page, BEER_MEM_DECOMMIT) && errno == ENOMEM);
    assert(beer_virtual_free(memory, 0, BEER_MEM_RELEASE));
    errno = EDOM;
    assert(!beer_virtual_free(memory, page, BEER_MEM_DECOMMIT) && errno == EINVAL);
    errno = EDOM;
    assert(!beer_virtual_free(NULL, page, BEER_MEM_DECOMMIT) && errno == EINVAL);
    errno = EDOM;
    assert(!beer_virtual_free(memory, 0, 0) && errno == EINVAL);
}

static void test_tracked_only_decommit(void)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    volatile unsigned char stack_sentinel = 0x5a;
    assert(!beer_virtual_free_tracked((void *)&stack_sentinel, 1, BEER_MEM_DECOMMIT, NULL));
    assert(errno == EINVAL && stack_sentinel == 0x5a);
    unsigned char *host = mmap(NULL, page, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(host != MAP_FAILED);
    memset(host, 0xa5, page);
    assert(!beer_virtual_free_tracked(host, page, BEER_MEM_DECOMMIT, NULL) && errno == EINVAL);
    for (size_t i = 0; i < page; ++i) assert(host[i] == 0xa5);
    assert(!munmap(host, page));
    unsigned char *guest = beer_virtual_alloc(NULL, page,
        BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE);
    assert(guest);
    guest[0] = 0x7b;
    assert(beer_virtual_free_tracked(guest, page, BEER_MEM_DECOMMIT, NULL));
    BeerMemoryBasicInformation info;
    assert(beer_virtual_query(guest, &info, sizeof(info)) && info.state == BEER_MEM_RESERVE);
    assert(beer_virtual_alloc(guest, page, BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == guest);
    assert(!guest[0]);
    assert(beer_virtual_free_tracked(guest, 0, BEER_MEM_RELEASE, NULL));
}

static void test_reserve_and_validation(void)
{
    void *memory = beer_virtual_alloc(NULL, 4096, BEER_MEM_RESERVE,
                                      BEER_PAGE_READWRITE);
    assert(memory);
    BeerMemoryBasicInformation info;
    assert(beer_virtual_query(memory, &info, sizeof(info)) == sizeof(info));
    assert(info.protect == BEER_PAGE_NOACCESS);
    assert(!beer_virtual_free(memory, 4096, BEER_MEM_RELEASE));
    assert(beer_virtual_free(memory, 0, BEER_MEM_RELEASE));
    assert(!beer_virtual_query(memory, &info, sizeof(info) - 1));
}

static void test_forward_query_and_commit_boundaries(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *memory = beer_virtual_alloc(NULL, page * 4,
        BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE);
    assert(memory);
    BeerMemoryBasicInformation info, allocation;
    assert(beer_virtual_query(memory, &allocation, sizeof(allocation)));
    for (size_t i = 0; i < 4; ++i) {
        assert(beer_virtual_query(memory + i * page + 19, &info, sizeof(info)));
        assert(info.base_address == (uintptr_t)memory + i * page);
        assert(info.region_size == allocation.region_size - i * page);
        assert(info.allocation_base == (uintptr_t)memory);
    }
    uint32_t old;
    assert(beer_virtual_protect(memory + 3 * page, page, BEER_PAGE_READONLY, &old));
    assert(beer_virtual_query(memory + page + 19, &info, sizeof(info)));
    assert(info.base_address == (uintptr_t)memory + page && info.region_size == 2 * page);
    assert(beer_virtual_free(memory + page, 2 * page, BEER_MEM_DECOMMIT));
    assert(beer_virtual_query(memory + 2 * page + 19, &info, sizeof(info)));
    assert(info.base_address == (uintptr_t)memory + 2 * page && info.region_size == page);
    assert(info.state == BEER_MEM_RESERVE);
    assert(beer_virtual_alloc(memory + page + 19, page, BEER_MEM_COMMIT,
        BEER_PAGE_READWRITE) == memory + page);
    memory[page + 19] = 0xA5;
    assert(beer_virtual_alloc(memory + page + 19, 1, BEER_MEM_COMMIT,
        BEER_PAGE_READWRITE) == memory + page);
    assert(memory[page + 19] == 0xA5); /* Recommit preserves existing data. */
    assert(!beer_virtual_alloc(memory, page, BEER_MEM_RESERVE | BEER_MEM_COMMIT,
        BEER_PAGE_READWRITE));
    assert(beer_virtual_free(memory, 0, BEER_MEM_RELEASE));
    assert(!beer_virtual_alloc(memory, page, BEER_MEM_COMMIT, BEER_PAGE_READWRITE));

    /* Apply the same forward-query contract to host-backed mappings outside
     * Beer's VirtualAlloc registry (e.g. PE image mappings). */
    memory = mmap(NULL, page * 4, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(memory != MAP_FAILED);
    assert(mprotect(memory + 3 * page, page, PROT_NONE) == 0);
    assert(beer_virtual_query(memory + page + 19, &info, sizeof(info)));
    assert(info.base_address == (uintptr_t)memory + page && info.region_size == 2 * page);
    assert(munmap(memory, page * 4) == 0);
}

/* Windows limits VirtualAlloc only by address space: tens of thousands of live regions must work (Beer once had a
 * fixed 16384-entry table). Every region is found again, queried at an interior address, and released. */
static void test_many_allocations(void)
{
    enum { COUNT = 40000 };
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char **regions = calloc(COUNT, sizeof(*regions));
    assert(regions);
    for (size_t i = 0; i < COUNT; ++i) {
        regions[i] = beer_virtual_alloc(NULL, page * 2, BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE);
        assert(regions[i]);
        regions[i][page] = (unsigned char)i;
    }
    BeerMemoryBasicInformation info;
    for (size_t i = 0; i < COUNT; i += 97) {
        assert(beer_virtual_query(regions[i] + page + 1, &info, sizeof(info)));
        assert(info.allocation_base == (uint64_t)(uintptr_t)regions[i] && info.state == BEER_MEM_COMMIT);
        assert(regions[i][page] == (unsigned char)i);
    }
    for (size_t i = 0; i < COUNT; i += 2) assert(beer_virtual_free(regions[i], 0, BEER_MEM_RELEASE));
    for (size_t i = 1; i < COUNT; i += 2) {
        assert(beer_virtual_query(regions[i], &info, sizeof(info)));
        assert(info.allocation_base == (uint64_t)(uintptr_t)regions[i]);
        assert(beer_virtual_free(regions[i], 0, BEER_MEM_RELEASE));
    }
    free(regions);
}

/* Placeholders: reserved without being committable, split, joined, replaced as a whole and restored. */
static void test_placeholders(void)
{
    const size_t unit = 65536;
    BeerMemoryBasicInformation info;
    unsigned char *base = beer_placeholder_reserve(NULL, unit * 4, 0);
    assert(base && !((uintptr_t)base & (unit - 1)));
    assert(beer_virtual_query(base + unit + 5, &info, sizeof(info)) && info.state == BEER_MEM_RESERVE);
    assert(info.allocation_base == (uintptr_t)base && info.region_size == unit * 3);
    assert(!beer_virtual_alloc(base, unit, BEER_MEM_COMMIT, BEER_PAGE_READWRITE));             /* cannot be committed */
    assert(!beer_placeholder_reserve(base, unit, 0) && errno == EEXIST);                       /* the range is taken */
    assert(!beer_placeholder_split(base, unit * 4) && !beer_placeholder_split(base + unit, unit * 4));
    const uint32_t preserve = BEER_MEM_RELEASE | BEER_MEM_PRESERVE_PLACEHOLDER, join = BEER_MEM_RELEASE | BEER_MEM_COALESCE_PLACEHOLDERS;
    assert(beer_virtual_free(base + unit, unit, preserve));                                     /* 1 | 1 | 2 units */
    assert(!beer_placeholder_allocate(base + unit * 2, unit, BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE));  /* only part of one */
    assert(!beer_placeholder_allocate(base, unit * 2, BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE));         /* more than one */
    assert(beer_placeholder_allocate(base + unit, unit, BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == base + unit);
    memset(base + unit, 7, unit);
    assert(!beer_virtual_free(base, unit * 4, join));                                           /* memory in between */
    assert(beer_virtual_query(base + unit, &info, sizeof(info)) && info.state == BEER_MEM_COMMIT && info.region_size == unit);
    assert(beer_virtual_free(base + unit, unit, preserve));                                     /* private memory back to a placeholder */
    assert(!beer_virtual_free(base, unit * 3, join));                                           /* ends inside one */
    assert(beer_virtual_free(base, unit * 4, join) && !beer_virtual_free(base, unit * 4, join));
    assert(beer_placeholder_allocate(base, unit * 4, BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == base);
    assert(base[unit] == 0);                                                                    /* fresh memory */
    assert(beer_virtual_free(base, 0, BEER_MEM_RELEASE));
    assert(beer_placeholder_reserve(base, unit * 2, 0) == base);
    assert(!beer_virtual_free(base + unit, 0, BEER_MEM_RELEASE) && beer_virtual_free(base, 0, BEER_MEM_RELEASE));
    assert(beer_virtual_query(base, &info, sizeof(info)) && info.state == BEER_MEM_FREE);
    /* A collector reserves far more than there is memory. */
    unsigned char *large = beer_placeholder_reserve(NULL, (size_t)1 << 40, 1u << 21);
    assert(large && !((uintptr_t)large & ((1u << 21) - 1)) && beer_virtual_free(large, 0, BEER_MEM_RELEASE));
}

static uintptr_t g_test_image;
static size_t g_test_image_size;
static int test_image_lookup(uintptr_t address, uintptr_t *base, size_t *size)
{
    if (address < g_test_image || address - g_test_image >= g_test_image_size) return 0;
    *base = g_test_image;
    *size = g_test_image_size;
    return 1;
}

/* Pages inside a registered image read back as MEM_IMAGE from the image base, and the region stops at the image end. */
static void test_image_pages(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *memory = beer_virtual_alloc(NULL, page * 4, BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE);
    assert(memory);
    g_test_image = (uintptr_t)memory;
    g_test_image_size = page * 3;
    beer_virtual_set_image_lookup(test_image_lookup);
    BeerMemoryBasicInformation info;
    assert(beer_virtual_query(memory + page + 5, &info, sizeof(info)));
    assert(info.type == BEER_MEM_IMAGE);
    assert(info.allocation_base == (uint64_t)(uintptr_t)memory);
    assert(info.allocation_protect == BEER_PAGE_EXECUTE_WRITECOPY);
    assert(info.base_address == (uint64_t)(uintptr_t)(memory + page));
    assert(info.base_address + info.region_size == (uint64_t)(uintptr_t)(memory + page * 3));
    assert(beer_virtual_query(memory + page * 3, &info, sizeof(info)));
    assert(info.type != BEER_MEM_IMAGE);                     /* past the image */
    beer_virtual_set_image_lookup(NULL);
    assert(beer_virtual_free(memory, 0, BEER_MEM_RELEASE));
}

static void test_write_watch(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    assert(!beer_virtual_alloc(NULL, page, BEER_MEM_COMMIT | BEER_MEM_WRITE_WATCH,
                               BEER_PAGE_READWRITE) && errno == EINVAL);
    unsigned char *map = beer_virtual_alloc(NULL, 4 * page,
        BEER_MEM_RESERVE | BEER_MEM_WRITE_WATCH, BEER_PAGE_READWRITE);
    if (!map && errno == ENOTSUP) { puts("write-watch backend unavailable; skipped"); return; }
    assert(map);
    assert(beer_virtual_alloc(map, 4 * page, BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == map);
    volatile unsigned char *memory = map;
    assert(memory[page] == 0);
    void *dirty[4] = {NULL, NULL, NULL, (void *)1};
    size_t count = 4;
    uint32_t granularity = 0, old = 0;
    assert(!beer_virtual_write_watch(map, 4 * page, 0, dirty, &count, &granularity));
    assert(count == 0 && granularity == page);
    memory[0] = 0;                    /* A same-value write is still a write. */
    memory[3 * page] = 3;
    assert(beer_virtual_protect(map + 3 * page, page, BEER_PAGE_READONLY, &old));
    count = 1;
    assert(!beer_virtual_write_watch(map + 1, 4 * page - 1, 1, dirty, &count, &granularity));
    assert(count == 1 && dirty[0] == map);
    count = 4;
    assert(!beer_virtual_write_watch(map, 4 * page, 0, dirty, &count, &granularity));
    assert(count == 1 && dirty[0] == map + 3 * page && dirty[3] == (void *)1);
    assert(beer_virtual_free(map + 3 * page, page, BEER_MEM_DECOMMIT));
    assert(beer_virtual_alloc(map + 3 * page, page, BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == map + 3 * page);
    assert(memory[3 * page] == 0);
    count = 4;
    assert(!beer_virtual_write_watch(map, 4 * page, 0, dirty, &count, &granularity) && !count);
    memory[page] = 9;
    count = 4;
    assert(!beer_virtual_write_watch(map, 4 * page, 0, dirty, &count, &granularity));
    assert(count == 1 && dirty[0] == map + page);
    assert(!beer_virtual_write_watch(map + page, page, 1, NULL, NULL, NULL));
    count = 4;
    assert(!beer_virtual_write_watch(map, 4 * page, 0, dirty, &count, &granularity) && !count);
    assert(beer_virtual_free(map, 0, BEER_MEM_RELEASE));
    assert(beer_virtual_write_watch(map, page, 1, NULL, NULL, NULL) == EINVAL);
}

int main(void)
{
    test_write_watch();
    test_many_allocations();
    test_placeholders();
    test_forward_query_and_commit_boundaries();
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *memory = beer_virtual_alloc(NULL, page * 2,
        BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE);
    assert(memory);
    memory[0] = 0xA5;
    uint32_t old = 0;
    BeerMemoryBasicInformation info;
    assert(beer_virtual_protect(memory, page, BEER_PAGE_EXECUTE, &old));
    assert(old == BEER_PAGE_READWRITE);
    assert(*(volatile unsigned char *)memory == 0xA5);
    assert(beer_virtual_query(memory, &info, sizeof(info)));
    assert(info.protect == BEER_PAGE_EXECUTE && info.region_size == page);
    assert(info.allocation_protect == BEER_PAGE_READWRITE);
    assert(beer_virtual_query(memory + page, &info, sizeof(info)));
    assert(info.protect == BEER_PAGE_READWRITE);
    assert(beer_virtual_protect(memory, page, BEER_PAGE_EXECUTE_READ, &old));
    assert(old == BEER_PAGE_EXECUTE);
    assert(beer_virtual_query(memory, &info, sizeof(info)));
    assert(info.protect == BEER_PAGE_EXECUTE_READ);
    assert(!beer_virtual_protect(memory, SIZE_MAX, BEER_PAGE_READWRITE, &old));
    assert(beer_virtual_free(memory, page, BEER_MEM_DECOMMIT));
    assert(beer_virtual_query(memory, &info, sizeof(info)));
    assert(info.state == BEER_MEM_RESERVE && info.protect == BEER_PAGE_NOACCESS);
    assert(!beer_virtual_protect(memory, page * 2, BEER_PAGE_READWRITE, &old));
    assert(beer_virtual_alloc(memory, page, BEER_MEM_COMMIT, BEER_PAGE_EXECUTE) == memory);
    assert(*(volatile unsigned char *)memory == 0);
    assert(beer_virtual_query(memory, &info, sizeof(info)));
    assert(info.state == BEER_MEM_COMMIT && info.protect == BEER_PAGE_EXECUTE);
    assert(beer_virtual_free(memory, 0, BEER_MEM_RELEASE));
    test_allocate_query_protect_release();
    test_decommit_validation();
    test_tracked_only_decommit();
    test_reserve_and_validation();
    test_tracked_range();
    test_string_pointer_probes();
    test_image_pages();
    beer_virtual_memory_reset();
    puts("Win32 virtual-memory tests passed");
    return 0;
}

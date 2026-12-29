#include "win32_nt_section.h"
#include "win32_virtual_memory.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void test_anonymous_section_is_shared(void)
{
    uint64_t section = 0;
    assert(beer_nt_section_create(&section, -1, 8192, 0x04, 0x08000000) == 0);
    assert(section != 0);

    void *first = NULL;
    void *second = NULL;
    size_t first_size = 0;
    size_t second_size = 4096;
    assert(beer_nt_section_map(section, &first, 0, NULL, &first_size, 1, 0, 0x04) == 0);
    assert(first && first_size == 8192);
    assert(beer_nt_section_map(section, &second, 0, NULL, &second_size, 1, 0, 0x04) == 0);
    assert(second && second_size == 4096);
    /* Views land on the 64 KiB allocation granularity, as on Windows. */
    assert(((uintptr_t)first & 0xffff) == 0 && ((uintptr_t)second & 0xffff) == 0);

    memcpy(first, "shared", 7);
    assert(memcmp(second, "shared", 7) == 0);
    assert(beer_nt_section_unmap(first) == 0);
    assert(beer_nt_section_unmap(second) == 0);
    assert(beer_nt_section_close(section));
    assert(!beer_nt_section_close(section));
}

static void test_file_backed_section(void)
{
    char path[] = "/tmp/beer-section-test-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    unlink(path);
    assert(write(fd, "payload", 7) == 7);

    uint64_t section = 0;
    assert(beer_nt_section_create(&section, fd, 0, 0x02, 0x08000000) == 0);
    assert(!beer_nt_section_is_image(section));
    close(fd);
    void *view = NULL;
    size_t size = 0;
    assert(beer_nt_section_map(section, &view, 0, NULL, &size, 1, 0, 0x02) == 0);
    assert(size == 7 && memcmp(view, "payload", 7) == 0);
    assert(beer_nt_section_unmap(view) == 0);
    assert(beer_nt_section_close(section));
}

static void test_image_section_identity(void)
{
    char path[] = "/tmp/beer-image-section-test-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    unlink(path);
    assert(write(fd, "MZ-image", 8) == 8);

    uint64_t section = 0;
    assert(beer_nt_section_create(&section, fd, 0, 0x02, 0x01000000) == 0);
    close(fd);
    assert(beer_nt_section_is_image(section));
    assert(beer_nt_section_close(section));
    assert(!beer_nt_section_is_image(section));
}


static void test_image_section_layout(void)
{
    /* Minimal PE32+: headers 0x200 bytes, one section with 4 bytes of data at RVA 0x1000, SizeOfImage 0x3000. */
    uint8_t file[0x204];
    memset(file, 0, sizeof(file));
    file[0] = 'M'; file[1] = 'Z';
    uint32_t pe = 0x40, v;
    memcpy(file + 0x3c, &pe, 4);
    memcpy(file + pe, "PE\0\0", 4);
    uint16_t h16 = 1; memcpy(file + pe + 6, &h16, 2);
    h16 = 0xf0; memcpy(file + pe + 20, &h16, 2);
    h16 = 0x20b; memcpy(file + pe + 24, &h16, 2);
    v = 0x3000; memcpy(file + pe + 24 + 56, &v, 4);
    v = 0x200; memcpy(file + pe + 24 + 60, &v, 4);
    uint8_t *sec = file + pe + 24 + 0xf0;
    v = 4; memcpy(sec + 8, &v, 4);
    v = 0x1000; memcpy(sec + 12, &v, 4);
    v = 4; memcpy(sec + 16, &v, 4);
    v = 0x200; memcpy(sec + 20, &v, 4);
    memcpy(file + 0x200, "CODE", 4);

    char path[] = "/tmp/beer-image-layout-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    unlink(path);
    assert(write(fd, file, sizeof(file)) == (ssize_t)sizeof(file));
    uint64_t section = 0;
    assert(beer_nt_section_create(&section, fd, 0, 0x02, 0x01000000) == 0);
    close(fd);
    void *view = NULL;
    size_t size = 0;
    assert(beer_nt_section_map(section, &view, 0, NULL, &size, 1, 0, 0x02) == 0);
    assert(size == 0x3000);
    assert(((uint8_t *)view)[0] == 'M' && memcmp((uint8_t *)view + 0x1000, "CODE", 4) == 0);
    assert(beer_nt_section_unmap(view) == 0);
    assert(beer_nt_section_close(section));
}

static void test_granular_mapping(void)
{
    /* Odd sizes and repeated calls keep returning 64 KiB-aligned, usable memory. */
    void *blocks[8];
    for (int i = 0; i < 8; ++i) {
        size_t length = 0x3000 + (size_t)i * 0x11000;
        blocks[i] = beer_mmap_granular(length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(blocks[i] != MAP_FAILED && ((uintptr_t)blocks[i] & 0xffff) == 0);
        memset(blocks[i], 0x5a, length);
        assert(munmap(blocks[i], length) == 0);
    }
}

static void test_invalid_inputs(void)
{
    uint64_t section = 123;
    assert(beer_nt_section_create(&section, -1, 0, 0x04, 0) == BEER_STATUS_INVALID_PARAMETER);
    assert(section == 0);
    void *view = NULL;
    size_t size = 4096;
    assert(beer_nt_section_map(0xdead, &view, 0, NULL, &size, 1, 0, 0x04) ==
           BEER_STATUS_INVALID_HANDLE);
}

/* A browser holds thousands of sections and views, and probes write access with a duplicate (which a full table would
 * refuse, making a writable region look read-only). Handles are multiples of 4, like NT's. */
static void test_many_sections(void)
{
    enum { COUNT = 3000 };
    static uint64_t sections[COUNT];
    static void *views[COUNT];
    for (int i = 0; i < COUNT; ++i) {
        size_t size = 0;
        assert(beer_nt_section_create(&sections[i], -1, 4096, 0x04, 0x08000000) == 0 && !(sections[i] & 3));
        assert(beer_nt_section_map(sections[i], &views[i], 0, NULL, &size, 1, 0, 0x04) == 0);
        *(int *)views[i] = i;
    }
    uint64_t copy = 0, refused = 0;
    uint32_t status = 1;
    assert(beer_nt_section_duplicate(sections[COUNT - 1], &copy, 2, 0, &status) && !status && copy && !(copy & 3));
    assert(beer_nt_section_close(copy));
    assert(beer_nt_section_duplicate(sections[7], &copy, 5, 0, &status) && !status);          /* read-only copy */
    assert(beer_nt_section_duplicate(copy, &refused, 2, 0, &status) && status == BEER_STATUS_ACCESS_DENIED && !refused);
    assert(beer_nt_section_close(copy));
    assert(!beer_nt_section_close(sections[7] + 1));
    for (int i = 0; i < COUNT; ++i) {
        assert(*(int *)views[i] == i && beer_nt_section_unmap(views[i]) == 0 && beer_nt_section_close(sections[i]));
    }
}

/* One section in several placeholders at once, moved and restored: how a collector remaps its heap. */
static void test_placeholder_views(void)
{
    const size_t unit = 65536;
    uint64_t section = 0;
    int64_t offset = 0;
    size_t size = unit;
    assert(beer_nt_section_create(&section, -1, (int64_t)unit * 2, 0x04, 0x08000000) == 0);
    unsigned char *space = beer_placeholder_reserve(NULL, unit * 3, 0);
    assert(space && beer_placeholder_split(space, unit) && beer_placeholder_split(space + unit, unit));
    void *view = space;
    assert(beer_nt_section_map(section, &view, 0, &offset, &size, 1, BEER_MEM_REPLACE_PLACEHOLDER, 0x04) == 0 && view == space);
    view = space + unit;
    assert(beer_nt_section_map(section, &view, 0, &offset, &size, 1, BEER_MEM_REPLACE_PLACEHOLDER, 0x04) == 0);
    space[5] = 42;
    assert(space[unit + 5] == 42);                                                               /* the same memory twice */
    assert(beer_nt_section_map(section, &view, 0, &offset, &size, 1, BEER_MEM_REPLACE_PLACEHOLDER, 0x04) == BEER_STATUS_CONFLICTING_ADDRESSES);
    assert(space[unit + 5] == 42);                                                               /* and left as it was */
    size = unit / 2;
    view = space + unit * 2;
    assert(beer_nt_section_map(section, &view, 0, &offset, &size, 1, BEER_MEM_REPLACE_PLACEHOLDER, 0x04) == BEER_STATUS_CONFLICTING_ADDRESSES);
    assert(beer_nt_section_unmap_to_placeholder(space) == 0 && beer_nt_section_unmap_to_placeholder(space + unit) == 0);
    assert(beer_nt_section_unmap_to_placeholder(space) != 0);
    assert(beer_placeholder_coalesce(space, unit * 3));
    assert(beer_virtual_free(space, 0, BEER_MEM_RELEASE));
    /* A view that never was a placeholder cannot become one, and an inaccessible view can still be committed. */
    view = NULL;
    size = unit;
    assert(beer_nt_section_map(section, &view, 0, &offset, &size, 1, 0, 0x01) == 0);
    assert(beer_nt_section_unmap_to_placeholder(view) != 0);
    assert(beer_nt_section_commit(view, unit, 0x01) == 1 && beer_nt_section_commit(view, unit, 0x04) == -1);
    assert(beer_nt_section_unmap(view) == 0 && beer_nt_section_close(section));
}

int main(void)
{
    test_placeholder_views();
    test_anonymous_section_is_shared();
    test_file_backed_section();
    test_image_section_identity();
    test_image_section_layout();
    test_granular_mapping();
    test_invalid_inputs();
    test_many_sections();
    beer_nt_section_reset();
    puts("Win32 NT section tests passed");
    return 0;
}

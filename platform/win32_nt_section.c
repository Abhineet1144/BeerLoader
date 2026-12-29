#define _GNU_SOURCE
#include "win32_nt_section.h"
#include "win32_virtual_memory.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* A browser process holds a section for every shared buffer, texture upload and Mojo pipe. */
#define BEER_NT_SECTION_CAPACITY 16384
#define BEER_NT_VIEW_CAPACITY 16384
#define BEER_NT_SECTION_HANDLE_BASE UINT64_C(0xb3000000)
#define BEER_NT_SECTION_HANDLE(slot) (BEER_NT_SECTION_HANDLE_BASE + (uint64_t)(slot) * 4u)   /* like NT: multiples of 4 */
#define BEER_NT_SECTION_HANDLE_END BEER_NT_SECTION_HANDLE(BEER_NT_SECTION_CAPACITY)
#define BEER_PAGE_WRITECOPY         UINT32_C(0x08)

void *beer_mmap_granular(size_t length, int prot, int flags, int fd, long offset)
{
    const size_t granularity = 0x10000;
    if (!length || length > SIZE_MAX - granularity) { errno = EINVAL; return MAP_FAILED; }
    /* Reserve one granule more, then keep the aligned part and give the slack back. */
    size_t span = length + granularity;
    uint8_t *raw = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return MAP_FAILED;
    uint8_t *base = (uint8_t *)(((uintptr_t)raw + granularity - 1) & ~(uintptr_t)(granularity - 1));
    size_t mapped_length = (length + 0xfff) & ~(size_t)0xfff;
    if (base > raw) munmap(raw, (size_t)(base - raw));
    if (raw + span > base + mapped_length) munmap(base + mapped_length, (size_t)(raw + span - (base + mapped_length)));
#ifdef MAP_FIXED_NOREPLACE
    flags &= ~MAP_FIXED_NOREPLACE;
#endif
    void *result = mmap(base, length, prot, flags | MAP_FIXED, fd, (off_t)offset);
    if (result == MAP_FAILED) {
        int saved = errno;
        munmap(base, mapped_length);
        errno = saved;
    }
    return result;
}

typedef struct {
    int used;
    int fd;
    size_t size;
    uint32_t protection;
    uint32_t attributes;
    uint32_t granted_access;
    int restricted;
} BeerNtSection;

enum {
    SECTION_MAP_WRITE = 0x02, SECTION_MAP_READ = 0x04,
    SECTION_MAP_EXECUTE = 0x08, SECTION_MAP_EXECUTE_EXPLICIT = 0x20,
};

typedef struct {
    int used;
    void *base;
    size_t size;
    int commit_protection; /* initial view rights */
    int image;             /* a SEC_IMAGE view: nothing to commit */
    int placeholder;       /* replaced a placeholder and may become one again */
} BeerNtView;

static BeerNtSection g_sections[BEER_NT_SECTION_CAPACITY];
static BeerNtView g_views[BEER_NT_VIEW_CAPACITY];
static pthread_mutex_t g_section_mutex = PTHREAD_MUTEX_INITIALIZER;

static int protection_to_posix(uint32_t protection)
{
    switch (protection & UINT32_C(0xff)) {
    case BEER_PAGE_NOACCESS: return PROT_NONE;
    case BEER_PAGE_READONLY: return PROT_READ;
    case BEER_PAGE_READWRITE:
    case BEER_PAGE_WRITECOPY: return PROT_READ | PROT_WRITE;
    case BEER_PAGE_EXECUTE: return PROT_EXEC;
    case BEER_PAGE_EXECUTE_READ: return PROT_READ | PROT_EXEC;
    case BEER_PAGE_EXECUTE_READWRITE:
    case BEER_PAGE_EXECUTE_WRITECOPY: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return -1;
    }
}

static int create_backing_fd(void)
{
    int fd;
#ifdef SYS_memfd_create
    fd = (int)syscall(SYS_memfd_create, "beer-nt-section", 1u /* MFD_CLOEXEC */);
    if (fd >= 0) return fd;
#endif
    char path[] = "/tmp/beer-nt-section-XXXXXX";
    fd = mkstemp(path);
    if (fd >= 0) {
        unlink(path);
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
}

/* NT handles are 32-bit values; code that widens one through a signed 32-bit type passes 0xFFFFFFFF_xxxxxxxx. */
static uint64_t normalize_handle(uint64_t handle)
{
    return (handle >> 32) == UINT64_C(0xffffffff) ? (handle & UINT64_C(0xffffffff)) : handle;
}

static int section_index(uint64_t handle)
{
    handle = normalize_handle(handle);
    if (handle <= BEER_NT_SECTION_HANDLE_BASE ||
        handle >= BEER_NT_SECTION_HANDLE_END)
        return -1;
    if (handle & 3u) return -1;
    int index = (int)((handle - BEER_NT_SECTION_HANDLE_BASE) / 4u);
    return g_sections[index].used ? index : -1;
}

int beer_nt_section_duplicate(uint64_t source, uint64_t *target, uint32_t access,
                              uint32_t options, uint32_t *status)
{
    source = normalize_handle(source);
    if (source <= BEER_NT_SECTION_HANDLE_BASE ||
        source >= BEER_NT_SECTION_HANDLE_END) return 0;
    pthread_mutex_lock(&g_section_mutex);
    int index = section_index(source);
    *status = BEER_STATUS_INVALID_HANDLE;
    if (index >= 0) {
        BeerNtSection copy = g_sections[index];
        *status = BEER_STATUS_NO_MEMORY;
        if (!(options & 2u) && copy.restricted && (access & ~copy.granted_access)) {
            *status = BEER_STATUS_ACCESS_DENIED;
        } else {
            for (int slot = 1; slot < BEER_NT_SECTION_CAPACITY; ++slot) {
                if (g_sections[slot].used) continue;
                int fd = fcntl(copy.fd, F_DUPFD_CLOEXEC, 0);
                if (fd < 0) break;
                copy.fd = fd;
                if (!(options & 2u)) {
                    copy.restricted = 1;
                    copy.granted_access = access;
                }
                g_sections[slot] = copy;
                *target = BEER_NT_SECTION_HANDLE(slot);
                *status = BEER_STATUS_SUCCESS;
                break;
            }
        }
        if (options & 1u) {
            close(g_sections[index].fd);
            memset(&g_sections[index], 0, sizeof(g_sections[index]));
        }
    }
    pthread_mutex_unlock(&g_section_mutex);
    return 1;
}


int beer_nt_section_export(uint64_t handle, int minimum_fd, int *fd, BeerSectionTransfer *transfer)
{
    handle = normalize_handle(handle);
    if (handle <= BEER_NT_SECTION_HANDLE_BASE ||
        handle >= BEER_NT_SECTION_HANDLE_END) return 0;
    *fd = -1;
    pthread_mutex_lock(&g_section_mutex);
    int index = section_index(handle);
    if (index >= 0) {
        const BeerNtSection *s = &g_sections[index];
        *fd = fcntl(s->fd, F_DUPFD_CLOEXEC, minimum_fd);
        *transfer = (BeerSectionTransfer){s->size, s->protection, s->attributes,
                                          s->granted_access, (unsigned)s->restricted};
    }
    pthread_mutex_unlock(&g_section_mutex);
    return *fd >= 0 ? 1 : -1;
}

int beer_nt_section_install(uint64_t handle, int fd, const BeerSectionTransfer *transfer)
{
    if (handle <= BEER_NT_SECTION_HANDLE_BASE ||
        handle >= BEER_NT_SECTION_HANDLE_END ||
        (handle & 3u) || !transfer->size || protection_to_posix(transfer->protection) < 0 ||
        transfer->restricted > 1 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return 0;
    pthread_mutex_lock(&g_section_mutex);
    BeerNtSection *s = &g_sections[(handle - BEER_NT_SECTION_HANDLE_BASE) / 4u];
    int available = !s->used;
    if (available)
        *s = (BeerNtSection){.used = 1, .fd = fd, .size = transfer->size,
            .protection = transfer->protection, .attributes = transfer->attributes,
            .granted_access = transfer->access, .restricted = (int)transfer->restricted};
    pthread_mutex_unlock(&g_section_mutex);
    return available;
}

uint64_t beer_nt_section_adopt(int fd, const BeerSectionTransfer *transfer)
{
    for (uint64_t slot = 1; slot < BEER_NT_SECTION_CAPACITY; ++slot)
        if (!g_sections[slot].used && beer_nt_section_install(BEER_NT_SECTION_HANDLE(slot), fd, transfer))
            return BEER_NT_SECTION_HANDLE(slot);                /* install re-checks the slot under the lock */
    return 0;
}

#define BEER_STATUS_INVALID_IMAGE_FORMAT UINT32_C(0xc000007b)
#define BEER_SEC_IMAGE UINT32_C(0x01000000)

/* SEC_IMAGE view: the file is laid out at its section RVAs in a private (copy-on-write style) region of
 * SizeOfImage bytes, like the native image mapper. Relocation and imports stay with the caller. */
static uint32_t map_image_view(int fd, void **base_address, size_t *view_size, void **mapped_out)
{
    uint8_t head[4096];
    ssize_t got = pread(fd, head, sizeof(head), 0);
    if (got < 0x40 || head[0] != 'M' || head[1] != 'Z') return BEER_STATUS_INVALID_IMAGE_FORMAT;
    uint32_t pe;
    memcpy(&pe, head + 0x3c, 4);
    if (pe + 0x18 > (uint32_t)got) return BEER_STATUS_INVALID_IMAGE_FORMAT;
    if (memcmp(head + pe, "PE\0\0", 4) != 0) return BEER_STATUS_INVALID_IMAGE_FORMAT;
    uint16_t sections, optional_size, magic;
    memcpy(&sections, head + pe + 6, 2);
    memcpy(&optional_size, head + pe + 20, 2);
    memcpy(&magic, head + pe + 24, 2);
    if ((magic != 0x20b && magic != 0x10b) || pe + 24 + optional_size > (uint32_t)got) return BEER_STATUS_INVALID_IMAGE_FORMAT;
    uint32_t image_size, headers_size;
    memcpy(&image_size, head + pe + 24 + 56, 4);
    memcpy(&headers_size, head + pe + 24 + 60, 4);
    if (!image_size || image_size > (UINT32_C(1) << 30)) return BEER_STATUS_INVALID_IMAGE_FORMAT;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    size_t length = ((size_t)image_size + (size_t)page - 1) & ~((size_t)page - 1);

    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    void *requested = *base_address;
#ifdef MAP_FIXED_NOREPLACE
    if (requested) flags |= MAP_FIXED_NOREPLACE;
#endif
    void *mapped = requested ? mmap(requested, length, PROT_READ | PROT_WRITE, flags, -1, 0)
                             : beer_mmap_granular(length, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (mapped == MAP_FAILED)
        return requested && (errno == EEXIST || errno == EINVAL)
            ? BEER_STATUS_CONFLICTING_ADDRESSES : BEER_STATUS_NO_MEMORY;
    if (requested && mapped != requested) {
        munmap(mapped, length);
        return BEER_STATUS_CONFLICTING_ADDRESSES;
    }
    if (headers_size > image_size) headers_size = image_size;
    if (pread(fd, mapped, headers_size, 0) < 0) { /* short header read leaves zeros */ }
    for (uint16_t i = 0; i < sections; ++i) {
        uint8_t entry[40];
        if (pread(fd, entry, sizeof(entry), (off_t)pe + 24 + optional_size + (off_t)i * 40) != (ssize_t)sizeof(entry)) break;
        uint32_t virtual_size, rva, raw_size, raw_offset;
        memcpy(&virtual_size, entry + 8, 4); memcpy(&rva, entry + 12, 4);
        memcpy(&raw_size, entry + 16, 4); memcpy(&raw_offset, entry + 20, 4);
        if (!raw_size || rva >= image_size) continue;
        size_t copy = raw_size;
        if (virtual_size && virtual_size < copy) copy = virtual_size;
        if (copy > image_size - rva) copy = image_size - rva;
        if (pread(fd, (uint8_t *)mapped + rva, copy, (off_t)raw_offset) < 0) { /* leave the section zeroed */ }
    }
    *mapped_out = mapped;
    *view_size = length;
    return BEER_STATUS_SUCCESS;
}

uint32_t beer_nt_section_create(uint64_t *handle, int file_fd,
                                int64_t maximum_size, uint32_t protection,
                                uint32_t allocation_attributes)
{
    if (handle) *handle = 0;
    if (!handle || maximum_size < 0 || protection_to_posix(protection) < 0)
        return BEER_STATUS_INVALID_PARAMETER;

    int fd = -1;
    size_t size = 0;
    if (file_fd >= 0) {
        struct stat status;
        if (fstat(file_fd, &status) != 0 || status.st_size < 0)
            return BEER_STATUS_INVALID_HANDLE;
        uint64_t file_size = (uint64_t)status.st_size;
        uint64_t requested = maximum_size > 0 ? (uint64_t)maximum_size : file_size;
        if (!requested) return BEER_STATUS_MAPPED_FILE_SIZE_ZERO;
        if (requested > SIZE_MAX) return BEER_STATUS_SECTION_TOO_BIG;
        fd = dup(file_fd);
        if (fd < 0) return BEER_STATUS_NO_MEMORY;
        size = (size_t)requested;
        if (requested > file_size && ftruncate(fd, (off_t)requested) != 0) {
            close(fd);
            return BEER_STATUS_INVALID_PARAMETER;
        }
    } else {
        if (maximum_size <= 0 || (uint64_t)maximum_size > SIZE_MAX)
            return BEER_STATUS_INVALID_PARAMETER;
        fd = create_backing_fd();
        if (fd < 0) return BEER_STATUS_NO_MEMORY;
        size = (size_t)maximum_size;
        if (ftruncate(fd, (off_t)size) != 0) {
            close(fd);
            return BEER_STATUS_NO_MEMORY;
        }
    }

    pthread_mutex_lock(&g_section_mutex);
    int index = -1;
    for (int candidate = 1; candidate < BEER_NT_SECTION_CAPACITY; ++candidate) {
        if (!g_sections[candidate].used) { index = candidate; break; }
    }
    if (index >= 0) {
        g_sections[index] = (BeerNtSection){
            .used = 1, .fd = fd, .size = size,
            .protection = protection, .attributes = allocation_attributes
        };
        *handle = BEER_NT_SECTION_HANDLE(index);
    }
    pthread_mutex_unlock(&g_section_mutex);
    if (index < 0) {
        close(fd);
        return BEER_STATUS_NO_MEMORY;
    }
    return BEER_STATUS_SUCCESS;
}

uint32_t beer_nt_section_map(uint64_t handle, void **base_address,
                             uint64_t zero_bits, int64_t *section_offset,
                             size_t *view_size, uint32_t inherit_disposition,
                             uint32_t allocation_type, uint32_t protection)
{
    (void)inherit_disposition;
    const int replace = (allocation_type & BEER_MEM_REPLACE_PLACEHOLDER) != 0;
    if (!base_address || !view_size || zero_bits > 21 || (replace && !*base_address))
        return BEER_STATUS_INVALID_PARAMETER;
    int prot = protection_to_posix(protection);
    if (prot < 0) return BEER_STATUS_INVALID_PARAMETER;

    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    int64_t offset_value = section_offset ? *section_offset : 0;
    if (offset_value < 0 || (offset_value & (page - 1)) != 0)
        return BEER_STATUS_INVALID_PARAMETER;

    pthread_mutex_lock(&g_section_mutex);
    int index = section_index(handle);
    if (index < 0) {
        pthread_mutex_unlock(&g_section_mutex);
        return BEER_STATUS_INVALID_HANDLE;
    }
    BeerNtSection section = g_sections[index];
    const int copy = (protection & 0xffu) == BEER_PAGE_WRITECOPY ||
                     (protection & 0xffu) == BEER_PAGE_EXECUTE_WRITECOPY;
    if (section.restricted) {
        uint32_t access = section.granted_access;
        int maximum = protection_to_posix(section.protection);
        int allowed = access & (SECTION_MAP_READ | SECTION_MAP_WRITE) ? PROT_READ : 0;
        if (copy ? (access & SECTION_MAP_READ) : (access & SECTION_MAP_WRITE)) allowed |= PROT_WRITE;
        if (access & (SECTION_MAP_EXECUTE | SECTION_MAP_EXECUTE_EXPLICIT)) allowed |= PROT_EXEC;
        if (copy && (maximum & PROT_READ)) maximum |= PROT_WRITE;
        if ((prot & ~(allowed & maximum)) ||
            ((section.attributes & BEER_SEC_IMAGE) && !(access & SECTION_MAP_READ))) {
            pthread_mutex_unlock(&g_section_mutex);
            return BEER_STATUS_ACCESS_DENIED;
        }
    }
    if ((uint64_t)offset_value >= section.size) {
        pthread_mutex_unlock(&g_section_mutex);
        return BEER_STATUS_INVALID_PARAMETER;
    }
    size_t available = section.size - (size_t)offset_value;
    if ((section.attributes & BEER_SEC_IMAGE) && replace) {
        pthread_mutex_unlock(&g_section_mutex);
        return BEER_STATUS_INVALID_PARAMETER;                    /* data and page-file sections only */
    }
    if (section.attributes & BEER_SEC_IMAGE) {
        int image_slot = -1;
        for (int candidate = 0; candidate < BEER_NT_VIEW_CAPACITY; ++candidate)
            if (!g_views[candidate].used) { image_slot = candidate; break; }
        if (image_slot < 0) {
            pthread_mutex_unlock(&g_section_mutex);
            return BEER_STATUS_NO_MEMORY;
        }
        void *image = NULL;
        size_t image_length = 0;
        uint32_t image_status = map_image_view(section.fd, base_address, &image_length, &image);
        if (!image_status)
            g_views[image_slot] = (BeerNtView){.used = 1, .base = image, .size = image_length, .image = 1};
        pthread_mutex_unlock(&g_section_mutex);
        if (image_status) return image_status;
        *base_address = image;
        *view_size = image_length;
        return BEER_STATUS_SUCCESS;
    }
    size_t length = *view_size ? *view_size : available;
    if (!length || length > available) {
        pthread_mutex_unlock(&g_section_mutex);
        return BEER_STATUS_INVALID_PARAMETER;
    }
    int view_index = -1;
    for (int candidate = 0; candidate < BEER_NT_VIEW_CAPACITY; ++candidate) {
        if (!g_views[candidate].used) { view_index = candidate; break; }
    }
    if (view_index < 0) {
        pthread_mutex_unlock(&g_section_mutex);
        return BEER_STATUS_NO_MEMORY;
    }

    int flags = copy ? MAP_PRIVATE : MAP_SHARED;
    void *requested = *base_address;
#ifdef MAP_FIXED_NOREPLACE
    if (requested && !replace) flags |= MAP_FIXED_NOREPLACE;
#endif
    /* A view can later be made writable with NtProtectVirtualMemory up to the section's own protection, so
     * map with the section's maximum rights and drop to the requested ones afterwards. */
    int fd_mode = fcntl(section.fd, F_GETFL);
    int section_prot = protection_to_posix(section.protection);
    int map_prot = prot;
    if (!section.restricted && section_prot > 0 && fd_mode >= 0 && (fd_mode & O_ACCMODE) == O_RDWR)
        map_prot |= section_prot & (PROT_READ | PROT_WRITE);
    int map_fd = section.fd;
    if (section.restricted && !copy && !(prot & PROT_WRITE) && (fd_mode & O_ACCMODE) == O_RDWR) {
        char fd_path[64];
        snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", section.fd);
        map_fd = open(fd_path, O_RDONLY | O_CLOEXEC);
        if (map_fd < 0) {
            pthread_mutex_unlock(&g_section_mutex);
            return BEER_STATUS_ACCESS_DENIED;
        }
    }
    /* A placeholder must be replaced as a whole. Its pages stay mapped until the view lands on them, so the range is
     * never free for another thread's mapping. */
    if (replace) {
        length = (length + (size_t)page - 1) & ~((size_t)page - 1);
        if (!beer_placeholder_take(requested, length)) {
            if (map_fd != section.fd) close(map_fd);
            pthread_mutex_unlock(&g_section_mutex);
            return BEER_STATUS_CONFLICTING_ADDRESSES;
        }
        flags |= MAP_FIXED;
    }
    void *mapped = requested ? mmap(requested, length, map_prot, flags, map_fd, (off_t)offset_value)
                             : beer_mmap_granular(length, map_prot, flags, map_fd, (long)offset_value);
    int map_errno = errno;
    if (map_fd != section.fd) close(map_fd);
    if (getenv("BEER_FILE_DIAGNOSTICS"))
        fprintf(stderr, "[SECTION] map handle=0x%llx prot=0x%x section_prot=0x%x fd_mode=0x%x -> %p len=0x%zx\n",
                (unsigned long long)handle, protection, section.protection, fd_mode, mapped, length);
    if (mapped != MAP_FAILED && map_prot != prot && mprotect(mapped, length, prot) != 0) {
        map_errno = errno;
        if (!replace) munmap(mapped, length);
        mapped = MAP_FAILED;
    }
    if (mapped == MAP_FAILED && replace) {                           /* the placeholder is still there afterwards */
        (void)mmap(requested, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        (void)beer_placeholder_put(requested, length);
    }
    if (mapped == MAP_FAILED) {
        pthread_mutex_unlock(&g_section_mutex);
        return requested && (map_errno == EEXIST || map_errno == EINVAL)
            ? BEER_STATUS_CONFLICTING_ADDRESSES : BEER_STATUS_NO_MEMORY;
    }
#ifndef MAP_FIXED_NOREPLACE
    if (requested && mapped != requested) {
        munmap(mapped, length);
        pthread_mutex_unlock(&g_section_mutex);
        return BEER_STATUS_CONFLICTING_ADDRESSES;
    }
#endif

    g_views[view_index] = (BeerNtView){.used = 1, .base = mapped, .size = length,
                                    .commit_protection = prot, .placeholder = replace};
    pthread_mutex_unlock(&g_section_mutex);
    *base_address = mapped;
    *view_size = length;
    return BEER_STATUS_SUCCESS;
}

int beer_nt_section_commit(void *address, size_t size, uint32_t protection)
{
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    uintptr_t start = (uintptr_t)address & ~((uintptr_t)page - 1);
    size_t prefix = (uintptr_t)address - start;
    int prot = protection_to_posix(protection);
    if (!size || size > SIZE_MAX - prefix || size + prefix > SIZE_MAX - ((size_t)page - 1)) {
        errno = EINVAL;
        return -1;
    }
    size_t length = (size + prefix + (size_t)page - 1) & ~((size_t)page - 1);
    pthread_mutex_lock(&g_section_mutex);
    for (int i = 0; i < BEER_NT_VIEW_CAPACITY; ++i) {
        BeerNtView *view = &g_views[i];
        if (!view->used || start < (uintptr_t)view->base ||
            start - (uintptr_t)view->base >= view->size) continue;
        size_t remaining = view->size - (start - (uintptr_t)view->base);
        /* The host mapping rounds the last file page up as well. */
        remaining = (remaining + (size_t)page - 1) & ~((size_t)page - 1);
        if (length > remaining || view->image || prot < 0 ||
            (prot & ~view->commit_protection)) {
            pthread_mutex_unlock(&g_section_mutex);
            errno = EINVAL;
            return -1;
        }
        int result = mprotect((void *)start, length, prot);
        int saved = errno;
        pthread_mutex_unlock(&g_section_mutex);
        errno = saved;
        return result == 0 ? 1 : -1;
    }
    pthread_mutex_unlock(&g_section_mutex);
    return 0;
}

uint32_t beer_nt_section_unmap_to_placeholder(void *base_address)
{
    if (!base_address) return BEER_STATUS_INVALID_PARAMETER;
    uint32_t status = BEER_STATUS_INVALID_PARAMETER;
    pthread_mutex_lock(&g_section_mutex);
    for (int i = 0; i < BEER_NT_VIEW_CAPACITY; ++i) {
        BeerNtView *view = &g_views[i];
        if (!view->used || view->base != base_address) continue;
        if (!view->placeholder) break;
        if (mmap(base_address, view->size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != base_address ||
            !beer_placeholder_put(base_address, view->size)) { status = BEER_STATUS_NO_MEMORY; break; }
        view->used = 0;
        status = BEER_STATUS_SUCCESS;
        break;
    }
    pthread_mutex_unlock(&g_section_mutex);
    return status;
}

uint32_t beer_nt_section_unmap(void *base_address)
{
    if (!base_address) return BEER_STATUS_INVALID_PARAMETER;
    pthread_mutex_lock(&g_section_mutex);
    int index = -1;
    size_t size = 0;
    for (int candidate = 0; candidate < BEER_NT_VIEW_CAPACITY; ++candidate) {
        if (g_views[candidate].used && g_views[candidate].base == base_address) {
            index = candidate;
            size = g_views[candidate].size;
            g_views[candidate].used = 0;
            break;
        }
    }
    int result = index < 0 ? -1 : munmap(base_address, size);
    pthread_mutex_unlock(&g_section_mutex);
    return result == 0 ? BEER_STATUS_SUCCESS : BEER_STATUS_INVALID_PARAMETER;
}

int beer_nt_section_is_image(uint64_t handle)
{
    pthread_mutex_lock(&g_section_mutex);
    int index = section_index(handle);
    int image = index >= 0 &&
                (g_sections[index].attributes & UINT32_C(0x01000000)) != 0;
    pthread_mutex_unlock(&g_section_mutex);
    return image;
}

int beer_nt_section_query(uint64_t handle, uint64_t *size, uint32_t *attributes)
{
    pthread_mutex_lock(&g_section_mutex);
    int index = section_index(handle);
    if (index >= 0) {
        if (size) *size = g_sections[index].size;
        if (attributes) *attributes = g_sections[index].attributes;
    }
    pthread_mutex_unlock(&g_section_mutex);
    return index >= 0;
}

int beer_nt_section_close(uint64_t handle)
{
    pthread_mutex_lock(&g_section_mutex);
    int index = section_index(handle);
    int fd = index >= 0 ? g_sections[index].fd : -1;
    if (index >= 0) memset(&g_sections[index], 0, sizeof(g_sections[index]));
    pthread_mutex_unlock(&g_section_mutex);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

void beer_nt_section_reset(void)
{
    pthread_mutex_lock(&g_section_mutex);
    for (int index = 0; index < BEER_NT_VIEW_CAPACITY; ++index) {
        if (g_views[index].used) munmap(g_views[index].base, g_views[index].size);
        memset(&g_views[index], 0, sizeof(g_views[index]));
    }
    for (int index = 1; index < BEER_NT_SECTION_CAPACITY; ++index) {
        if (g_sections[index].used) close(g_sections[index].fd);
        memset(&g_sections[index], 0, sizeof(g_sections[index]));
    }
    pthread_mutex_unlock(&g_section_mutex);
}

#ifndef BEER_WIN32_NT_SECTION_H
#define BEER_WIN32_NT_SECTION_H

#include <stddef.h>
#include <stdint.h>

#define BEER_STATUS_SUCCESS              UINT32_C(0x00000000)
#define BEER_STATUS_INVALID_HANDLE       UINT32_C(0xc0000008)
#define BEER_STATUS_ACCESS_DENIED         UINT32_C(0xc0000022)
#define BEER_STATUS_INVALID_PARAMETER    UINT32_C(0xc000000d)
#define BEER_STATUS_NO_MEMORY            UINT32_C(0xc0000017)
#define BEER_STATUS_CONFLICTING_ADDRESSES UINT32_C(0xc0000018)
#define BEER_STATUS_SECTION_TOO_BIG      UINT32_C(0xc0000040)
#define BEER_STATUS_MAPPED_FILE_SIZE_ZERO UINT32_C(0xc000011e)

/* Minimal NT section-object implementation. file_fd is borrowed and duplicated;
 * pass -1 for a page-file-backed section. Handles occupy their own namespace. */
uint32_t beer_nt_section_create(uint64_t *handle, int file_fd,
                                int64_t maximum_size, uint32_t protection,
                                uint32_t allocation_attributes);
uint32_t beer_nt_section_map(uint64_t handle, void **base_address,
                             uint64_t zero_bits, int64_t *section_offset,
                             size_t *view_size, uint32_t inherit_disposition,
                             uint32_t allocation_type, uint32_t protection);
uint32_t beer_nt_section_unmap(void *base_address);
/* UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER): the range of a view that replaced a placeholder becomes one again. */
uint32_t beer_nt_section_unmap_to_placeholder(void *base_address);
/* Recommit pages of an existing, eagerly mapped non-image section without
 * replacing its shared backing. Returns 1 on success, -1 on a recognized view
 * with invalid bounds/protection, or 0 if the address is not a section view.
 * This does not implement SEC_RESERVE per-page commitment accounting. */
int beer_nt_section_commit(void *address, size_t size, uint32_t protection);
int beer_nt_section_is_image(uint64_t handle);
/* Size and allocation attributes of a section; 0 for a handle outside the section namespace. */
int beer_nt_section_query(uint64_t handle, uint64_t *size, uint32_t *attributes);
/* Returns 0 for a handle outside the section namespace, otherwise 1 and an NT status. */
int beer_nt_section_duplicate(uint64_t source, uint64_t *target, uint32_t access,
                              uint32_t options, uint32_t *status);
typedef struct {
    size_t size;
    uint32_t protection, attributes, access;
    unsigned restricted;
} BeerSectionTransfer;
/* Returns 1 with an owned descriptor, 0 outside the namespace, or -1 on failure. */
int beer_nt_section_export(uint64_t handle, int minimum_fd, int *fd, BeerSectionTransfer *transfer);
/* Takes ownership of fd on success only. */
int beer_nt_section_install(uint64_t handle, int fd, const BeerSectionTransfer *transfer);
/* The same at a handle value of our own choosing: returns the handle, or 0 (fd still the caller's). */
uint64_t beer_nt_section_adopt(int fd, const BeerSectionTransfer *transfer);
int beer_nt_section_close(uint64_t handle);
void beer_nt_section_reset(void);

/* mmap at a kernel-chosen address that is a multiple of the 64 KiB allocation granularity, as every
 * Windows image, view and reservation is. Code locates module headers by rounding an address down to
 * 64 KiB and scanning for "MZ"; a 4 KiB-aligned image breaks it. Same arguments and result as mmap
 * with a NULL address (MAP_FIXED is added internally). */
void *beer_mmap_granular(size_t length, int prot, int flags, int fd, long offset);

#endif

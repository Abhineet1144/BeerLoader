/* cabinet.dll: the File Decompression Interface (FDI) used by Chromium's mini_installer to expand its CAB-packed
 * setup.exe. The cabinet is read through the caller's own open/read/seek callbacks, folders are inflated with zlib
 * (MSZIP; stored folders are copied), and each file is handed to the caller's notification and write callbacks in
 * the order Windows does: fdintCABINET_INFO, then per file fdintCOPY_FILE, writes, fdintCLOSE_FILE_INFO.
 * LZX and Quantum folders are not supported (FDIERROR_UNKNOWN_COMPRESSION_TYPE). Included from loader.c after
 * call_guest_nested and g_last_error are defined. */
#include <zlib.h>

typedef struct {
    u64 alloc, release, open, read, write, close, seek;
    s32 *erf;                                             /* ERF {int erfOper; int erfType; BOOL fError;} */
} BeerFdi;

enum { FDI_ERR_NONE = 0, FDI_ERR_CABINET_NOT_FOUND = 1, FDI_ERR_NOT_A_CABINET = 2, FDI_ERR_ALLOC_FAIL = 4,
       FDI_ERR_BAD_COMPR_TYPE = 5, FDI_ERR_CORRUPT = 6, FDI_ERR_USER_ABORT = 9 };

static void fdi_error(BeerFdi *fdi, s32 code)
{
    if (fdi && fdi->erf) { fdi->erf[0] = code; fdi->erf[1] = 0; fdi->erf[2] = code != FDI_ERR_NONE; }
}
static u64 fdi_call(u64 fn, u64 a, u64 b, u64 c)
{
    return call_guest_nested((BeerGuestCall)(uintptr_t)fn, a, b, c, 0, 0, 0, 0, 0, 0, 0, 0);
}

/* Reads the whole cabinet behind a guest handle: size by seeking to the end, then sequential reads. */
static u8 *fdi_read_all(BeerFdi *fdi, u64 handle, size_t *size_out)
{
    const s64 end = (s32)fdi_call(fdi->seek, handle, 0, 2);                      /* SEEK_END */
    if (end <= 0 || end > (s64)0x7fffffff) return NULL;
    if ((s32)fdi_call(fdi->seek, handle, 0, 0) < 0) return NULL;                 /* SEEK_SET */
    u8 *data = malloc((size_t)end);
    if (!data) return NULL;
    size_t done = 0;
    while (done < (size_t)end) {
        const size_t want = (size_t)end - done > 0x10000 ? 0x10000 : (size_t)end - done;
        const u32 got = (u32)fdi_call(fdi->read, handle, (u64)(uintptr_t)(data + done), want);
        if (got == 0 || got > want) { free(data); return NULL; }
        done += got;
    }
    *size_out = (size_t)end;
    return data;
}

static u16 fdi_u16(const u8 *p) { return (u16)(p[0] | (p[1] << 8)); }
static u32 fdi_u32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

/* Inflates one CFFOLDER (its CFDATA blocks) into a malloc'd buffer of `total` bytes (the folder's uncompressed size
 * is the sum of its CFDATA cbUncomp). Returns NULL and an FDIERROR in *error on failure. */
static u8 *fdi_inflate_folder(const u8 *cab, size_t cab_size, u32 data_offset, u16 blocks, u16 type, u32 cfdata_reserve,
                              size_t *total_out, s32 *error)
{
    size_t capacity = 0;
    {   /* size pass */
        size_t at = data_offset;
        for (u16 i = 0; i < blocks; ++i) {
            if (at + 8 + cfdata_reserve > cab_size) { *error = FDI_ERR_CORRUPT; return NULL; }
            const u16 compressed = fdi_u16(cab + at + 4), plain = fdi_u16(cab + at + 6);
            capacity += plain;
            at += 8 + cfdata_reserve + compressed;
        }
    }
    u8 *out = malloc(capacity ? capacity : 1);
    if (!out) { *error = FDI_ERR_ALLOC_FAIL; return NULL; }
    if ((type & 0xf) > 1) { free(out); *error = FDI_ERR_BAD_COMPR_TYPE; return NULL; }
    size_t at = data_offset, produced = 0;
    for (u16 i = 0; i < blocks; ++i) {
        const u16 compressed = fdi_u16(cab + at + 4), plain = fdi_u16(cab + at + 6);
        const u8 *payload = cab + at + 8 + cfdata_reserve;
        if (at + 8 + cfdata_reserve + compressed > cab_size) { free(out); *error = FDI_ERR_CORRUPT; return NULL; }
        if ((type & 0xf) == 0) {
            if (compressed != plain) { free(out); *error = FDI_ERR_CORRUPT; return NULL; }
            memcpy(out + produced, payload, plain);
        } else {
            /* MSZIP: "CK" then a raw deflate stream whose window is the previous block's output (up to 32 KiB). */
            if (compressed < 2 || payload[0] != 'C' || payload[1] != 'K') { free(out); *error = FDI_ERR_CORRUPT; return NULL; }
            z_stream z;
            memset(&z, 0, sizeof(z));
            if (inflateInit2(&z, -15) != Z_OK) { free(out); *error = FDI_ERR_ALLOC_FAIL; return NULL; }
            if (produced) inflateSetDictionary(&z, out + (produced > 32768 ? produced - 32768 : 0),
                                               (uInt)(produced > 32768 ? 32768 : produced));
            z.next_in = (Bytef *)(uintptr_t)(payload + 2);
            z.avail_in = (uInt)(compressed - 2);
            z.next_out = out + produced;
            z.avail_out = plain;
            const int rc = inflate(&z, Z_SYNC_FLUSH);
            const int ok = (rc == Z_OK || rc == Z_STREAM_END) && z.avail_out == 0;
            inflateEnd(&z);
            if (!ok) { free(out); *error = FDI_ERR_CORRUPT; return NULL; }
        }
        produced += plain;
        at += 8 + cfdata_reserve + compressed;
    }
    *total_out = produced;
    return out;
}

/* FDINOTIFICATION: natural alignment on x64 (verified against the Chromium mini_installer callback);
 * BEER_FDI_PACK4=1 selects the 4-byte packing of the 32-bit header instead. */
typedef struct __attribute__((packed)) {
    s32 cb; u64 psz1, psz2, psz3, pv; s64 hf;
    u16 date, time, attribs, set_id, cabinet, folder; s32 fdie;
} FdiNotify4;
typedef struct {
    s32 cb; u64 psz1, psz2, psz3, pv; s64 hf;
    u16 date, time, attribs, set_id, cabinet, folder; s32 fdie;
} FdiNotify8;

static s64 fdi_notify(u64 callback, int code, const char *psz1, const char *psz2, const char *psz3, u64 user, s64 hf,
                      u32 size, u16 date, u16 time, u16 attribs, u16 set_id, u16 cabinet, u16 folder)
{
    if (!getenv("BEER_FDI_PACK4")) {
        FdiNotify8 n = { (s32)size, (u64)(uintptr_t)psz1, (u64)(uintptr_t)psz2, (u64)(uintptr_t)psz3, user, hf,
                         date, time, attribs, set_id, cabinet, folder, 0 };
        return (s64)fdi_call(callback, (u64)code, (u64)(uintptr_t)&n, 0);
    }
    FdiNotify4 n = { (s32)size, (u64)(uintptr_t)psz1, (u64)(uintptr_t)psz2, (u64)(uintptr_t)psz3, user, hf,
                     date, time, attribs, set_id, cabinet, folder, 0 };
    return (s64)fdi_call(callback, (u64)code, (u64)(uintptr_t)&n, 0);
}

static u64 __attribute__((ms_abi)) beer_FDICreate(u64 alloc, u64 release, u64 open, u64 read, u64 write, u64 close,
                                                  u64 seek, s32 cpu, s32 *erf)
{
    (void)cpu;
    BeerFdi *fdi = calloc(1, sizeof(*fdi));
    if (!fdi) { if (erf) { erf[0] = FDI_ERR_ALLOC_FAIL; erf[1] = 0; erf[2] = 1; } return 0; }
    fdi->alloc = alloc; fdi->release = release; fdi->open = open; fdi->read = read; fdi->write = write;
    fdi->close = close; fdi->seek = seek; fdi->erf = erf;
    fdi_error(fdi, FDI_ERR_NONE);
    return (u64)(uintptr_t)fdi;
}
static u64 __attribute__((ms_abi)) beer_FDIDestroy(BeerFdi *fdi) { free(fdi); return fdi != NULL; }

static u64 __attribute__((ms_abi)) beer_FDIIsCabinet(BeerFdi *fdi, u64 handle, u8 *info)
{
    if (!fdi) return 0;
    size_t size = 0;
    u8 *cab = fdi_read_all(fdi, handle, &size);
    if (!cab || size < 36 || memcmp(cab, "MSCF", 4)) { free(cab); fdi_error(fdi, FDI_ERR_NOT_A_CABINET); return 0; }
    if (info) {                                    /* FDICABINETINFO, 4-byte packed */
        memset(info, 0, 24);
        const u32 total = fdi_u32(cab + 8), flags = fdi_u16(cab + 30);
        memcpy(info, &total, 4);
        memcpy(info + 4, cab + 26, 2);             /* cFolders */
        memcpy(info + 6, cab + 28, 2);             /* cFiles */
        memcpy(info + 8, cab + 32, 2);             /* setID */
        memcpy(info + 10, cab + 34, 2);            /* iCabinet */
        const u32 reserve = (flags & 4) != 0, prev = (flags & 1) != 0, next = (flags & 2) != 0;
        memcpy(info + 12, &reserve, 4); memcpy(info + 16, &prev, 4); memcpy(info + 20, &next, 4);
    }
    free(cab);
    fdi_error(fdi, FDI_ERR_NONE);
    return 1;
}

static u64 __attribute__((ms_abi)) beer_FDICopy(BeerFdi *fdi, const char *cabinet, const char *cab_path, s32 flags,
                                                u64 notify, u64 decrypt, u64 user)
{
    (void)flags; (void)decrypt;
    if (!fdi || !cabinet || !notify) { g_last_error = 87; return 0; }
    char path[1024];
    snprintf(path, sizeof(path), "%s%s", cab_path ? cab_path : "", cabinet);
    const u64 handle = fdi_call(fdi->open, (u64)(uintptr_t)path, 0x8000 /* _O_BINARY */, 0);
    if ((s64)handle < 0) { fdi_error(fdi, FDI_ERR_CABINET_NOT_FOUND); return 0; }
    size_t size = 0;
    u8 *cab = fdi_read_all(fdi, handle, &size);
    fdi_call(fdi->close, handle, 0, 0);
    if (!cab || size < 36 || memcmp(cab, "MSCF", 4)) { free(cab); fdi_error(fdi, FDI_ERR_NOT_A_CABINET); return 0; }

    const u32 files_at = fdi_u32(cab + 16);
    const u16 folders = fdi_u16(cab + 26), files = fdi_u16(cab + 28), cab_flags = fdi_u16(cab + 30);
    const u16 set_id = fdi_u16(cab + 32), cabinet_index = fdi_u16(cab + 34);
    size_t at = 36;
    u32 folder_reserve = 0, data_reserve = 0;
    if (cab_flags & 4) {
        const u16 header_reserve = fdi_u16(cab + at);
        folder_reserve = cab[at + 2]; data_reserve = cab[at + 3];
        at += 4 + header_reserve;
    }
    for (int strings = 0; strings < ((cab_flags & 1) ? 2 : 0) + ((cab_flags & 2) ? 2 : 0); ++strings) {
        while (at < size && cab[at]) ++at;
        ++at;
    }
    if (at > size || files_at >= size) { free(cab); fdi_error(fdi, FDI_ERR_CORRUPT); return 0; }
    const size_t folder_table = at;

    s64 reply = fdi_notify(notify, 0 /* fdintCABINET_INFO */, "", "", cab_path ? cab_path : "", user, 0, (u32)size, 0,
                           0, 0, set_id, cabinet_index, 0);
    if (reply == -1) { free(cab); fdi_error(fdi, FDI_ERR_USER_ABORT); return 0; }

    u8 **folder_data = calloc(folders ? folders : 1, sizeof(*folder_data));
    size_t *folder_size = calloc(folders ? folders : 1, sizeof(*folder_size));
    s32 error = FDI_ERR_NONE;
    size_t file_at = files_at;
    for (u16 f = 0; f < files && !error; ++f) {
        if (file_at + 16 > size) { error = FDI_ERR_CORRUPT; break; }
        const u32 bytes = fdi_u32(cab + file_at), offset = fdi_u32(cab + file_at + 4);
        const u16 folder = fdi_u16(cab + file_at + 8), date = fdi_u16(cab + file_at + 10);
        const u16 time = fdi_u16(cab + file_at + 12), attribs = fdi_u16(cab + file_at + 14);
        const char *name = (const char *)cab + file_at + 16;
        size_t name_len = 0;
        while (file_at + 16 + name_len < size && name[name_len]) ++name_len;
        file_at += 16 + name_len + 1;
        if (folder >= folders) { error = FDI_ERR_CORRUPT; break; }
        if (!folder_data[folder]) {
            const u8 *entry = cab + folder_table + (size_t)folder * (8 + folder_reserve);
            folder_data[folder] = fdi_inflate_folder(cab, size, fdi_u32(entry), fdi_u16(entry + 4),
                                                     fdi_u16(entry + 6), data_reserve, &folder_size[folder], &error);
            if (!folder_data[folder]) break;
        }
        if ((u64)offset + bytes > folder_size[folder]) { error = FDI_ERR_CORRUPT; break; }
        const s64 out = fdi_notify(notify, 2 /* fdintCOPY_FILE */, name, "", "", user, 0, bytes, date, time, attribs,
                                   set_id, cabinet_index, folder);
        if (out == -1) { error = FDI_ERR_USER_ABORT; break; }
        if (out == 0) continue;                                        /* the caller skips this file */
        u32 written = 0;
        while (written < bytes) {
            const u32 chunk = bytes - written > 0x8000 ? 0x8000 : bytes - written;
            const u32 got = (u32)fdi_call(fdi->write, (u64)out, (u64)(uintptr_t)(folder_data[folder] + offset + written),
                                          chunk);
            if (got != chunk) { error = FDI_ERR_USER_ABORT; break; }
            written += chunk;
        }
        const s64 closed = fdi_notify(notify, 3 /* fdintCLOSE_FILE_INFO */, name, "", "", user, out, bytes, date, time,
                                      attribs, set_id, cabinet_index, folder);
        if (!error && closed == -1) error = FDI_ERR_USER_ABORT;
    }
    for (u16 f = 0; f < folders; ++f) free(folder_data[f]);
    free(folder_data); free(folder_size); free(cab);
    fdi_error(fdi, error);
    if (error) g_last_error = 1;
    return error == FDI_ERR_NONE;
}

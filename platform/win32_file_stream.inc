/* ---- File-backed IStream: SHCreateStreamOnFileW / A / Ex ----
 * A COM IStream over a host file descriptor (Read/Write/Seek/SetSize/CopyTo/Stat/Clone; Commit and Revert succeed and
 * do nothing, as for a Windows file stream opened without STGM_TRANSACTED; region locks are not supported).
 * SHCreateStreamOnFileW used to be a stub returning E_FAIL: MSXML could not load a document from a path through it, so
 * the GDK runtime could not read MicrosoftGame.config (0x8924010B from InitializeApiImplEx2). */

typedef struct BeerFileStream {
    const u64 *vtbl;
    _Atomic(u32) refs;
    int fd;
    u64 position;
    u32 mode;                    /* STGM_* the stream was opened with */
    u16 name[260];               /* the path as given (Stat's pwcsName) */
} BeerFileStream;

static u64 g_file_stream_vtbl[14];

static u32 file_stream_hr_from_errno(int err)
{
    switch (err) {
    case ENOENT: return 0x80070002u;                               /* HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) */
    case ENOTDIR: return 0x80070003u;                              /* ERROR_PATH_NOT_FOUND */
    case EACCES: case EPERM: case EROFS: return 0x80070005u;       /* ERROR_ACCESS_DENIED */
    case EEXIST: return 0x80070050u;                               /* ERROR_FILE_EXISTS */
    case ENOSPC: return 0x80070070u;                               /* ERROR_DISK_FULL */
    default: return 0x80004005u;                                   /* E_FAIL */
    }
}

static u64 __attribute__((ms_abi)) file_stream_qi(BeerFileStream *self, const u8 *iid, void **out)
{
    static const u8 unknown[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
    static const u8 istream[16] = { 0x0c,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
    static const u8 sequential[16] = { 0x30,0x3a,0x73,0x0c, 0x1c,0x2a, 0xce,0x11, 0xad,0xe5,0x00,0xaa,0x00,0x44,0x77,0x3d };
    if (!out) return 0x80004003u;
    if (iid && (!memcmp(iid, unknown, 16) || !memcmp(iid, istream, 16) || !memcmp(iid, sequential, 16))) {
        atomic_fetch_add(&self->refs, 1);
        *out = self;
        return 0;
    }
    *out = NULL;
    return 0x80004002u;                                            /* E_NOINTERFACE */
}
static u64 __attribute__((ms_abi)) file_stream_addref(BeerFileStream *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static u64 __attribute__((ms_abi)) file_stream_release(BeerFileStream *self)
{
    const u32 left = atomic_fetch_sub(&self->refs, 1) - 1;
    if (!left) { close(self->fd); free(self); }
    return left;
}
static u64 __attribute__((ms_abi)) file_stream_read(BeerFileStream *self, void *buffer, u32 size, u32 *read_out)
{
    if (read_out) *read_out = 0;
    if (!buffer && size) return 0x80030009u;                      /* STG_E_INVALIDPOINTER */
    u32 total = 0;
    while (total < size) {
        const ssize_t n = pread(self->fd, (u8 *)buffer + total, size - total, (off_t)(self->position + total));
        if (n < 0) { if (errno == EINTR) continue; return 0x8003001Eu; }   /* STG_E_READFAULT */
        if (n == 0) break;
        total += (u32)n;
    }
    self->position += total;
    if (read_out) *read_out = total;
    return total < size ? 1u : 0u;                                 /* S_FALSE at end of file */
}
static u64 __attribute__((ms_abi)) file_stream_write(BeerFileStream *self, const void *buffer, u32 size, u32 *written_out)
{
    if (written_out) *written_out = 0;
    if ((self->mode & 3) == 0) return 0x80030005u;                 /* STG_E_ACCESSDENIED: opened STGM_READ */
    if (!buffer && size) return 0x80030009u;
    u32 total = 0;
    while (total < size) {
        const ssize_t n = pwrite(self->fd, (const u8 *)buffer + total, size - total, (off_t)(self->position + total));
        if (n < 0) { if (errno == EINTR) continue; return errno == ENOSPC ? 0x80030070u : 0x8003001Du; } /* MEDIUMFULL / WRITEFAULT */
        total += (u32)n;
    }
    self->position += total;
    if (written_out) *written_out = total;
    return 0;
}
static u64 __attribute__((ms_abi)) file_stream_seek(BeerFileStream *self, s64 move, u32 origin, u64 *new_position)
{
    struct stat st;
    s64 from;
    switch (origin) {
    case 0: from = 0; break;                                        /* STREAM_SEEK_SET */
    case 1: from = (s64)self->position; break;                      /* STREAM_SEEK_CUR */
    case 2: if (fstat(self->fd, &st)) return 0x80030019u; from = st.st_size; break;   /* STREAM_SEEK_END */
    default: return 0x80030001u;                                    /* STG_E_INVALIDFUNCTION */
    }
    const s64 target = from + move;
    if (target < 0) return 0x80030019u;                             /* STG_E_SEEKERROR */
    self->position = (u64)target;
    if (new_position) *new_position = self->position;
    return 0;
}
static u64 __attribute__((ms_abi)) file_stream_set_size(BeerFileStream *self, u64 size)
{
    if ((self->mode & 3) == 0) return 0x80030005u;
    return ftruncate(self->fd, (off_t)size) ? 0x80030070u : 0;
}
static u64 __attribute__((ms_abi)) file_stream_copy_to(BeerFileStream *self, u64 *target, u64 size, u64 *read_out,
                                                       u64 *written_out)
{
    typedef u64 (__attribute__((ms_abi)) *WriteFn)(u64 *, const void *, u32, u32 *);
    if (read_out) *read_out = 0;
    if (written_out) *written_out = 0;
    if (!target) return 0x80030009u;
    const WriteFn write_fn = (WriteFn)(uintptr_t)(*(const u64 *const *)target)[4];
    u8 chunk[65536];
    u64 copied_in = 0, copied_out = 0;
    while (copied_in < size) {
        u32 want = (u32)(size - copied_in < sizeof(chunk) ? size - copied_in : sizeof(chunk)), got = 0;
        file_stream_read(self, chunk, want, &got);
        if (!got) break;
        copied_in += got;
        u32 wrote = 0;
        const u64 hr = write_fn(target, chunk, got, &wrote);
        copied_out += wrote;
        if ((u32)hr & 0x80000000u) {
            if (read_out) *read_out = copied_in;
            if (written_out) *written_out = copied_out;
            return hr;
        }
        if (got < want) break;
    }
    if (read_out) *read_out = copied_in;
    if (written_out) *written_out = copied_out;
    return 0;
}
static u64 __attribute__((ms_abi)) file_stream_commit(BeerFileStream *self, u32 flags)
    { (void)flags; return fsync(self->fd) && errno != EINVAL ? 0x8003001Du : 0; }
static u64 __attribute__((ms_abi)) file_stream_revert(BeerFileStream *self) { (void)self; return 0; }
static u64 __attribute__((ms_abi)) file_stream_lock(BeerFileStream *self, u64 offset, u64 size, u32 type)
    { (void)self; (void)offset; (void)size; (void)type; return 0x80030001u; }   /* STG_E_INVALIDFUNCTION */
typedef struct {
    u64 name; u32 type, pad0; u64 size; u64 mtime, ctime, atime; u32 mode, locks; u8 clsid[16]; u32 state, reserved;
} BeerStatStg;
_Static_assert(sizeof(BeerStatStg) == 80, "STATSTG x64");
static u64 unix_to_filetime(time_t t) { return ((u64)t + 11644473600ull) * 10000000ull; }
static u64 __attribute__((ms_abi)) file_stream_stat(BeerFileStream *self, BeerStatStg *out, u32 flags)
{
    if (!out) return 0x80030009u;
    struct stat st;
    if (fstat(self->fd, &st)) return 0x80004005u;                  /* E_FAIL */
    memset(out, 0, sizeof(*out));
    out->type = 2;                                                  /* STGTY_STREAM */
    out->size = (u64)st.st_size;
    out->mtime = unix_to_filetime(st.st_mtime);
    out->ctime = unix_to_filetime(st.st_ctime);
    out->atime = unix_to_filetime(st.st_atime);
    out->mode = self->mode;
    if (!(flags & 1)) {                                             /* not STATFLAG_NONAME */
        size_t n = 0;
        while (self->name[n]) ++n;
        u16 *copy = (u16 *)(uintptr_t)impl_CoTaskMemAlloc((n + 1) * sizeof(u16));
        if (!copy) return 0x8007000Eu;                              /* E_OUTOFMEMORY */
        memcpy(copy, self->name, (n + 1) * sizeof(u16));
        out->name = (u64)(uintptr_t)copy;
    }
    return 0;
}
static BeerFileStream *file_stream_new(int fd, u32 mode, const u16 *name);
static u64 __attribute__((ms_abi)) file_stream_clone(BeerFileStream *self, void **out)
{
    if (!out) return 0x80030009u;
    const int fd = dup(self->fd);
    BeerFileStream *copy = fd >= 0 ? file_stream_new(fd, self->mode, self->name) : NULL;
    if (!copy) { if (fd >= 0) close(fd); *out = NULL; return 0x8007000Eu; }
    copy->position = self->position;
    *out = copy;
    return 0;
}
static BeerFileStream *file_stream_new(int fd, u32 mode, const u16 *name)
{
    if (!g_file_stream_vtbl[0]) {
        const void *const fns[14] = { file_stream_qi, file_stream_addref, file_stream_release, file_stream_read,
                                      file_stream_write, file_stream_seek, file_stream_set_size, file_stream_copy_to,
                                      file_stream_commit, file_stream_revert, file_stream_lock, file_stream_lock,
                                      file_stream_stat, file_stream_clone };
        for (int i = 0; i < 14; ++i) g_file_stream_vtbl[i] = (u64)(uintptr_t)fns[i];
    }
    BeerFileStream *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->vtbl = g_file_stream_vtbl;
    s->refs = 1;
    s->fd = fd;
    s->mode = mode;
    size_t n = 0;
    while (name && name[n] && n + 1 < sizeof(s->name) / sizeof(*s->name)) { s->name[n] = name[n]; ++n; }
    s->name[n] = 0;
    return s;
}

/* SHCreateStreamOnFileEx(path, grfMode, attributes, create, template, IStream **out). grfMode: STGM_READ 0 / WRITE 1 /
 * READWRITE 2, STGM_CREATE 0x1000 (create or truncate); otherwise the file must exist unless `create`. */
static u64 __attribute__((ms_abi))
beer_SHCreateStreamOnFileEx(const u16 *path, u32 mode, u32 attributes, u32 create, u64 template_stream, void **out)
{
    (void)attributes; (void)template_stream;
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!path) return 0x80070057u;
    char narrow[PATH_MAX], host[PATH_MAX];
    size_t k = 0;
    for (size_t i = 0; path[i] && k + 4 < sizeof(narrow); ++i) {   /* UTF-16 -> UTF-8 (BMP) */
        const u16 c = path[i];
        if (c < 0x80) narrow[k++] = (char)c;
        else if (c < 0x800) { narrow[k++] = (char)(0xC0 | (c >> 6)); narrow[k++] = (char)(0x80 | (c & 0x3F)); }
        else { narrow[k++] = (char)(0xE0 | (c >> 12)); narrow[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); narrow[k++] = (char)(0x80 | (c & 0x3F)); }
    }
    narrow[k] = 0;
    if (!resolve_windows_host_path(narrow, host, sizeof(host))) return 0x80070003u;
    const u32 access = mode & 3;
    int flags = access == 0 ? O_RDONLY : access == 1 ? O_WRONLY : O_RDWR;
    if (access == 1) flags = O_RDWR;                                /* Read is harmless and Clone/CopyTo need it */
    if (mode & 0x1000) flags |= O_CREAT | O_TRUNC;                  /* STGM_CREATE */
    else if (create) flags |= O_CREAT;
    flags |= O_CLOEXEC;
    const int fd = open(host, flags, 0644);
    if (fd < 0) return file_stream_hr_from_errno(errno);
    struct stat st;
    if (!fstat(fd, &st) && S_ISDIR(st.st_mode)) { close(fd); return 0x80070005u; }
    BeerFileStream *s = file_stream_new(fd, mode, path);
    if (!s) { close(fd); return 0x8007000Eu; }
    *out = s;
    return 0;
}
static u64 __attribute__((ms_abi)) beer_SHCreateStreamOnFileW(const u16 *path, u32 mode, void **out)
{
    return beer_SHCreateStreamOnFileEx(path, mode, 0x80 /* FILE_ATTRIBUTE_NORMAL */, 0, 0, out);
}
static u64 __attribute__((ms_abi)) beer_SHCreateStreamOnFileA(const char *path, u32 mode, void **out)
{
    if (!path) { if (out) *out = NULL; return 0x80070057u; }
    u16 wide[PATH_MAX];
    size_t n = 0;
    for (; path[n] && n + 1 < sizeof(wide) / sizeof(*wide); ++n) wide[n] = (u8)path[n];
    wide[n] = 0;
    return beer_SHCreateStreamOnFileW(wide, mode, out);
}

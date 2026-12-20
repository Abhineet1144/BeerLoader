/* Credential Manager (advapi32 / api-ms-win-security-credentials): CredWriteW, CredReadW, CredEnumerateW,
 * CredDeleteW, CredFree. A credential is keyed by (Type, TargetName). Credentials with Persist >= LOCAL_MACHINE are
 * kept in <prefix>/beer/credentials.bin (directory 0700, file 0600) so they survive restarts, as Windows keeps them
 * in the user's vault; CRED_PERSIST_SESSION ones live only in memory. Nothing is read or written until a program
 * calls one of these functions. Windows encrypts the vault with the user's DPAPI key; here the file's permissions
 * are the protection.
 *
 * CREDENTIALW (x64): Flags@0 Type@4 TargetName@8 Comment@16 LastWritten@24 CredentialBlobSize@32 CredentialBlob@40
 * Persist@48 AttributeCount@52 Attributes@56 TargetAlias@64 UserName@72 (80 bytes).
 * CREDENTIAL_ATTRIBUTEW: Keyword@0 Flags@8 ValueSize@12 Value@16 (24 bytes). */

typedef struct BeerCredAttr {
    u16 *keyword;
    u32 flags;
    u32 size;
    u8 *value;
} BeerCredAttr;

typedef struct BeerCred {
    u32 flags, type, persist, blob_size, attr_count;
    u64 last_written;
    u16 *target, *comment, *alias, *user;
    u8 *blob;
    BeerCredAttr *attrs;
    struct BeerCred *next;
} BeerCred;

static pthread_mutex_t g_cred_lock = PTHREAD_MUTEX_INITIALIZER;
static BeerCred *g_creds;
static int g_creds_loaded;

#define CRED_MAX_BLOB 5120u            /* CRED_MAX_CREDENTIAL_BLOB_SIZE */
#define CRED_PERSIST_SESSION 1u

static size_t cred_wlen(const u16 *s) { size_t n = 0; while (s && s[n]) ++n; return n; }
static u16 *cred_wdup(const u16 *s)
{
    if (!s) return NULL;
    const size_t n = cred_wlen(s);
    u16 *d = malloc((n + 1) * 2);
    if (d) { memcpy(d, s, n * 2); d[n] = 0; }
    return d;
}
static u16 cred_wlower(u16 c) { return c >= 'A' && c <= 'Z' ? (u16)(c + 32) : c; }
static int cred_wieq(const u16 *a, const u16 *b)
{
    if (!a || !b) return a == b;
    for (; *a && *b; ++a, ++b) if (cred_wlower(*a) != cred_wlower(*b)) return 0;
    return *a == *b;
}
/* CredEnumerate filter: "<prefix>*" (only a trailing '*' is allowed) or an exact name, case-insensitive. */
static int cred_filter_match(const u16 *filter, const u16 *target)
{
    if (!filter) return 1;
    const size_t n = cred_wlen(filter);
    if (n && filter[n - 1] == '*') {
        for (size_t i = 0; i + 1 < n; ++i) if (!target[i] || cred_wlower(target[i]) != cred_wlower(filter[i])) return 0;
        return 1;
    }
    return cred_wieq(filter, target);
}

static void cred_free_one(BeerCred *c)
{
    if (!c) return;
    free(c->target); free(c->comment); free(c->alias); free(c->user);
    if (c->blob) { memset(c->blob, 0, c->blob_size); free(c->blob); }
    for (u32 i = 0; i < c->attr_count; ++i) { free(c->attrs[i].keyword); free(c->attrs[i].value); }
    free(c->attrs);
    free(c);
}

static int cred_store_path(char *out, size_t cap, int make_dir)
{
    char dir[PATH_MAX];
    if (g_prefix_path[0]) {
        if (snprintf(dir, sizeof(dir), "%s/beer", g_prefix_path) >= (int)sizeof(dir)) return 0;
    } else {
        const char *home = getenv("HOME");
        if (!home || snprintf(dir, sizeof(dir), "%s/.local/share/beer", home) >= (int)sizeof(dir)) return 0;
    }
    if (make_dir) { mkdir(dir, 0700); chmod(dir, 0700); }
    return snprintf(out, cap, "%s/credentials.bin", dir) < (int)cap;
}

/* File format: "BCRD" u32 version(1) u32 count, then per credential: u32 flags type persist, u64 last_written,
 * strings target comment alias user (u32 length in UTF-16 units, 0xffffffff = NULL, then the units), u32 blob_size +
 * bytes, u32 attr_count, per attribute: string keyword, u32 flags, u32 size + bytes. */
static int cred_put(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f) == n; }
static int cred_put_u32(FILE *f, u32 v) { return cred_put(f, &v, 4); }
static int cred_put_str(FILE *f, const u16 *s)
{
    if (!s) return cred_put_u32(f, 0xffffffffu);
    const u32 n = (u32)cred_wlen(s);
    return cred_put_u32(f, n) && cred_put(f, s, n * 2u);
}
static int cred_get(FILE *f, void *p, size_t n) { return fread(p, 1, n, f) == n; }
static int cred_get_u32(FILE *f, u32 *v) { return cred_get(f, v, 4); }
static int cred_get_str(FILE *f, u16 **out)
{
    u32 n;
    *out = NULL;
    if (!cred_get_u32(f, &n)) return 0;
    if (n == 0xffffffffu) return 1;
    if (n > 65536) return 0;
    u16 *s = malloc((n + 1u) * 2u);
    if (!s || !cred_get(f, s, n * 2u)) { free(s); return 0; }
    s[n] = 0;
    *out = s;
    return 1;
}
static int cred_get_bytes(FILE *f, u32 *size, u8 **out, u32 limit)
{
    *out = NULL;
    if (!cred_get_u32(f, size) || *size > limit) return 0;
    if (!*size) return 1;
    *out = malloc(*size);
    return *out && cred_get(f, *out, *size);
}

static void cred_load_locked(void)
{
    if (g_creds_loaded) return;
    g_creds_loaded = 1;
    char path[PATH_MAX];
    if (!cred_store_path(path, sizeof(path), 0)) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char magic[4];
    u32 version, count;
    if (cred_get(f, magic, 4) && !memcmp(magic, "BCRD", 4) && cred_get_u32(f, &version) && version == 1 && cred_get_u32(f, &count)) {
        for (u32 i = 0; i < count && i < 4096; ++i) {
            BeerCred *c = calloc(1, sizeof(*c));
            int ok = c && cred_get_u32(f, &c->flags) && cred_get_u32(f, &c->type) && cred_get_u32(f, &c->persist)
                     && cred_get(f, &c->last_written, 8) && cred_get_str(f, &c->target) && cred_get_str(f, &c->comment)
                     && cred_get_str(f, &c->alias) && cred_get_str(f, &c->user)
                     && cred_get_bytes(f, &c->blob_size, &c->blob, CRED_MAX_BLOB) && cred_get_u32(f, &c->attr_count)
                     && c->attr_count <= 64 && c->target;
            if (ok && c->attr_count) {
                c->attrs = calloc(c->attr_count, sizeof(*c->attrs));
                ok = c->attrs != NULL;
                for (u32 k = 0; ok && k < c->attr_count; ++k)
                    ok = cred_get_str(f, &c->attrs[k].keyword) && cred_get_u32(f, &c->attrs[k].flags)
                         && cred_get_bytes(f, &c->attrs[k].size, &c->attrs[k].value, 256);
            }
            if (!ok) { cred_free_one(c); fprintf(stderr, "[CRED] %s is damaged; stopped reading at entry %u\n", path, i); break; }
            c->next = g_creds;
            g_creds = c;
        }
    }
    fclose(f);
}

static void cred_save_locked(void)
{
    char path[PATH_MAX], tmp[PATH_MAX + 8];
    if (!cred_store_path(path, sizeof(path), 1)) return;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { fprintf(stderr, "[CRED] cannot write %s: %s\n", tmp, strerror(errno)); return; }
    FILE *f = fdopen(fd, "wb");
    if (!f) { close(fd); return; }
    u32 count = 0;
    for (BeerCred *c = g_creds; c; c = c->next) if (c->persist != CRED_PERSIST_SESSION) ++count;
    int ok = cred_put(f, "BCRD", 4) && cred_put_u32(f, 1) && cred_put_u32(f, count);
    for (BeerCred *c = g_creds; ok && c; c = c->next) {
        if (c->persist == CRED_PERSIST_SESSION) continue;
        ok = cred_put_u32(f, c->flags) && cred_put_u32(f, c->type) && cred_put_u32(f, c->persist) && cred_put(f, &c->last_written, 8)
             && cred_put_str(f, c->target) && cred_put_str(f, c->comment) && cred_put_str(f, c->alias) && cred_put_str(f, c->user)
             && cred_put_u32(f, c->blob_size) && cred_put(f, c->blob, c->blob_size) && cred_put_u32(f, c->attr_count);
        for (u32 k = 0; ok && k < c->attr_count; ++k)
            ok = cred_put_str(f, c->attrs[k].keyword) && cred_put_u32(f, c->attrs[k].flags)
                 && cred_put_u32(f, c->attrs[k].size) && cred_put(f, c->attrs[k].value, c->attrs[k].size);
    }
    ok = (fflush(f) == 0) && ok;
    fsync(fileno(f));
    fclose(f);
    if (!ok || rename(tmp, path) != 0) { fprintf(stderr, "[CRED] saving %s failed\n", path); unlink(tmp); }
}

/* One allocation holding the CREDENTIALW and everything it points to, so CredFree releases it with one free(). */
static size_t cred_export_size(const BeerCred *c)
{
    size_t n = 80 + (size_t)c->attr_count * 24;
    const u16 *strs[] = { c->target, c->comment, c->alias, c->user };
    for (int i = 0; i < 4; ++i) if (strs[i]) n += (cred_wlen(strs[i]) + 1) * 2;
    n += c->blob_size;
    for (u32 k = 0; k < c->attr_count; ++k) n += (cred_wlen(c->attrs[k].keyword) + 1) * 2 + c->attrs[k].size;
    return (n + 7) & ~(size_t)7;
}
static u8 *cred_export_into(const BeerCred *c, u8 *out)
{
    u8 *p = out + 80 + (size_t)c->attr_count * 24;
    memset(out, 0, 80);
    #define CRED_STR(field, src) do { if (src) { const size_t l = (cred_wlen(src) + 1) * 2; memcpy(p, src, l); \
        const u64 v = (u64)(uintptr_t)p; memcpy(out + (field), &v, 8); p += l; } } while (0)
    memcpy(out + 0, &c->flags, 4);
    memcpy(out + 4, &c->type, 4);
    CRED_STR(8, c->target);
    CRED_STR(16, c->comment);
    memcpy(out + 24, &c->last_written, 8);
    memcpy(out + 32, &c->blob_size, 4);
    if (c->blob_size) { const u64 v = (u64)(uintptr_t)p; memcpy(out + 40, &v, 8); memcpy(p, c->blob, c->blob_size); p += c->blob_size; }
    memcpy(out + 48, &c->persist, 4);
    memcpy(out + 52, &c->attr_count, 4);
    if (c->attr_count) { const u64 v = (u64)(uintptr_t)(out + 80); memcpy(out + 56, &v, 8); }
    CRED_STR(64, c->alias);
    CRED_STR(72, c->user);
    for (u32 k = 0; k < c->attr_count; ++k) {
        u8 *a = out + 80 + (size_t)k * 24;
        memset(a, 0, 24);
        CRED_STR(0 + (size_t)(a - out), c->attrs[k].keyword);
        memcpy(a + 8, &c->attrs[k].flags, 4);
        memcpy(a + 12, &c->attrs[k].size, 4);
        if (c->attrs[k].size) { const u64 v = (u64)(uintptr_t)p; memcpy(a + 16, &v, 8); memcpy(p, c->attrs[k].value, c->attrs[k].size); p += c->attrs[k].size; }
    }
    #undef CRED_STR
    return out + cred_export_size(c);
}

static BeerCred *cred_find_locked(const u16 *target, u32 type, BeerCred ***link_out)
{
    BeerCred **link = &g_creds;
    for (; *link; link = &(*link)->next)
        if ((*link)->type == type && cred_wieq((*link)->target, target)) { if (link_out) *link_out = link; return *link; }
    return NULL;
}

static u64 __attribute__((ms_abi)) beer_CredWriteW(const u8 *cred, u32 flags)
{
    (void)flags;   /* CRED_PRESERVE_CREDENTIAL_BLOB: keep the stored blob when the new one is empty */
    if (!cred) { g_last_error = 87; return 0; }
    u32 type, blob_size, attr_count, persist;
    u64 target_p, blob_p, attrs_p;
    memcpy(&type, cred + 4, 4); memcpy(&target_p, cred + 8, 8); memcpy(&blob_size, cred + 32, 4); memcpy(&blob_p, cred + 40, 8);
    memcpy(&persist, cred + 48, 4); memcpy(&attr_count, cred + 52, 4); memcpy(&attrs_p, cred + 56, 8);
    const u16 *target = (const u16 *)(uintptr_t)target_p;
    if (!target || !*target || !type || type > 7 || persist < 1 || persist > 3 || blob_size > CRED_MAX_BLOB
        || (blob_size && !blob_p) || attr_count > 64 || (attr_count && !attrs_p)) { g_last_error = 87; return 0; }
    BeerCred *c = calloc(1, sizeof(*c));
    if (!c) { g_last_error = 8; return 0; }
    u64 p;
    memcpy(&c->flags, cred, 4);
    c->type = type; c->persist = persist; c->blob_size = blob_size; c->attr_count = attr_count;
    c->target = cred_wdup(target);
    memcpy(&p, cred + 16, 8); c->comment = cred_wdup((const u16 *)(uintptr_t)p);
    memcpy(&p, cred + 64, 8); c->alias = cred_wdup((const u16 *)(uintptr_t)p);
    memcpy(&p, cred + 72, 8); c->user = cred_wdup((const u16 *)(uintptr_t)p);
    if (blob_size) { c->blob = malloc(blob_size); if (c->blob) memcpy(c->blob, (const void *)(uintptr_t)blob_p, blob_size); }
    if (attr_count) {
        c->attrs = calloc(attr_count, sizeof(*c->attrs));
        for (u32 k = 0; c->attrs && k < attr_count; ++k) {
            const u8 *a = (const u8 *)(uintptr_t)attrs_p + (size_t)k * 24;
            u64 kw, val;
            memcpy(&kw, a, 8); memcpy(&c->attrs[k].flags, a + 8, 4); memcpy(&c->attrs[k].size, a + 12, 4); memcpy(&val, a + 16, 8);
            c->attrs[k].keyword = cred_wdup((const u16 *)(uintptr_t)kw);
            if (c->attrs[k].size > 256) c->attrs[k].size = 256;
            if (c->attrs[k].size && val) { c->attrs[k].value = malloc(c->attrs[k].size); if (c->attrs[k].value) memcpy(c->attrs[k].value, (const void *)(uintptr_t)val, c->attrs[k].size); }
            else c->attrs[k].size = 0;
        }
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    c->last_written = (u64)ts.tv_sec * 10000000ull + (u64)ts.tv_nsec / 100u + 116444736000000000ull;
    if (!c->target || (blob_size && !c->blob) || (attr_count && !c->attrs)) { cred_free_one(c); g_last_error = 8; return 0; }
    pthread_mutex_lock(&g_cred_lock);
    cred_load_locked();
    BeerCred **link = NULL;
    BeerCred *old = cred_find_locked(c->target, c->type, &link);
    if (old) {
        if ((flags & 1u) && !c->blob_size && old->blob_size) {   /* CRED_PRESERVE_CREDENTIAL_BLOB */
            c->blob = old->blob; c->blob_size = old->blob_size; old->blob = NULL; old->blob_size = 0;
        }
        *link = old->next;
        cred_free_one(old);
    }
    c->next = g_creds;
    g_creds = c;
    cred_save_locked();
    pthread_mutex_unlock(&g_cred_lock);
    return 1;
}

static u64 __attribute__((ms_abi)) beer_CredReadW(const u16 *target, u32 type, u32 flags, void **out)
{
    (void)flags;
    if (!target || !out) { g_last_error = 87; return 0; }
    *out = NULL;
    pthread_mutex_lock(&g_cred_lock);
    cred_load_locked();
    BeerCred *c = cred_find_locked(target, type, NULL);
    u8 *buf = c ? malloc(cred_export_size(c)) : NULL;
    if (buf) cred_export_into(c, buf);
    pthread_mutex_unlock(&g_cred_lock);
    if (!c) { g_last_error = 1168; return 0; }        /* ERROR_NOT_FOUND */
    if (!buf) { g_last_error = 8; return 0; }
    *out = buf;
    return 1;
}

static u64 __attribute__((ms_abi)) beer_CredEnumerateW(const u16 *filter, u32 flags, u32 *count, void ***out)
{
    if (!count || !out || (flags & 1u /* CRED_ENUMERATE_ALL_CREDENTIALS */ && filter)) { g_last_error = 87; return 0; }
    *count = 0;
    *out = NULL;
    pthread_mutex_lock(&g_cred_lock);
    cred_load_locked();
    u32 n = 0;
    size_t bytes = 0;
    for (BeerCred *c = g_creds; c; c = c->next) if (cred_filter_match(filter, c->target)) { ++n; bytes += cred_export_size(c); }
    void **list = n ? malloc((size_t)n * 8 + bytes) : NULL;
    if (list) {
        u8 *p = (u8 *)(list + n);
        u32 i = 0;
        for (BeerCred *c = g_creds; c; c = c->next)
            if (cred_filter_match(filter, c->target)) { list[i++] = p; p = cred_export_into(c, p); }
    }
    pthread_mutex_unlock(&g_cred_lock);
    if (!n) { g_last_error = 1168; return 0; }
    if (!list) { g_last_error = 8; return 0; }
    *count = n;
    *out = list;
    return 1;
}

static u64 __attribute__((ms_abi)) beer_CredDeleteW(const u16 *target, u32 type, u32 flags)
{
    (void)flags;
    if (!target) { g_last_error = 87; return 0; }
    pthread_mutex_lock(&g_cred_lock);
    cred_load_locked();
    BeerCred **link = NULL;
    BeerCred *c = cred_find_locked(target, type, &link);
    if (c) {
        const int persisted = c->persist != CRED_PERSIST_SESSION;
        *link = c->next;
        cred_free_one(c);
        if (persisted) cred_save_locked();
    }
    pthread_mutex_unlock(&g_cred_lock);
    if (!c) { g_last_error = 1168; return 0; }
    return 1;
}

static void __attribute__((ms_abi)) beer_CredFree(void *buffer) { free(buffer); }

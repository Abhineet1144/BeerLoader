/* Native registry services (NtOpenKey, NtQueryValueKey, ...) over Beer's registry (win32_registry.inc).
 *
 * Protection code calls these as raw system calls from its own stubs; they returned STATUS_NOT_IMPLEMENTED, which
 * a Windows kernel never does (FH6's protection opened, read and wrote keys at start-up and later terminated the
 * process). Absolute names are \Registry\Machine\... (HKLM) and \Registry\User\<sid>\... (HKCU); a RootDirectory
 * handle makes the name relative to that key. Key handles are the Reg* handles. */

typedef struct { u16 length, maximum; u32 pad; u64 buffer; } BeerNtUnicode;
typedef struct { u32 length, pad0; u64 root; u64 name; u32 attributes, pad1; u64 descriptor, qos; } BeerNtObjectAttributes;

#define NT_STATUS_OBJECT_NAME_NOT_FOUND 0xC0000034u
#define NT_STATUS_BUFFER_TOO_SMALL_REG  0xC0000023u
#define NT_STATUS_BUFFER_OVERFLOW_REG   0x80000005u
#define NT_STATUS_NO_MORE_ENTRIES_REG   0x8000001Au

static u32 nt_reg_status(u64 win32)
{
    switch (win32) {
    case 0: return 0;
    case 2: case 3: return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    case 5: return 0xC0000022u;                        /* ACCESS_DENIED */
    case 6: return 0xC0000008u;                        /* INVALID_HANDLE */
    case 87: return 0xC000000Du;                       /* INVALID_PARAMETER */
    case 234: return NT_STATUS_BUFFER_OVERFLOW_REG;
    case 259: return NT_STATUS_NO_MORE_ENTRIES_REG;
    default: return 0xC0000001u;                       /* UNSUCCESSFUL */
    }
}

/* A UNICODE_STRING as a NUL-terminated wide string (at most cap-1 characters); 0 if it is unreadable. */
static int nt_reg_unicode(const BeerNtUnicode *name, u16 *out, size_t cap)
{
    out[0] = 0;
    if (!name) return 1;
    size_t n = name->length / 2;
    if (n && !name->buffer) return 0;
    if (n >= cap) n = cap - 1;
    for (size_t i = 0; i < n; ++i) out[i] = ((const u16 *)(uintptr_t)name->buffer)[i];
    out[n] = 0;
    return 1;
}

static int nt_reg_prefix(const u16 *s, const char *prefix, const u16 **rest)
{
    size_t i = 0;
    for (; prefix[i]; ++i) {
        u16 c = s[i];
        if (c >= 'A' && c <= 'Z') c = (u16)(c + 32);
        if (c != (u16)prefix[i]) return 0;
    }
    if (s[i] && s[i] != '\\') return 0;
    *rest = s[i] == '\\' ? s + i + 1 : s + i;
    return 1;
}

/* Resolves OBJECT_ATTRIBUTES to (predefined or open key, relative wide name). */
static u32 nt_reg_resolve(const BeerNtObjectAttributes *oa, u64 *root, const u16 **sub, u16 *buffer, size_t cap)
{
    if (!oa || oa->length < 48) return 0xC000000Du;
    if (!nt_reg_unicode((const BeerNtUnicode *)(uintptr_t)oa->name, buffer, cap)) return 0xC0000005u;
    if (oa->root) { *root = oa->root; *sub = buffer; return 0; }
    const u16 *rest = NULL;
    if (nt_reg_prefix(buffer, "\\registry\\machine", &rest)) { *root = 0x80000002u; *sub = rest; return 0; }
    if (nt_reg_prefix(buffer, "\\registry\\user", &rest)) {
        /* \Registry\User\<sid>[\...]: the current user's hive (Beer has one user). */
        while (*rest && *rest != '\\') ++rest;
        if (*rest == '\\') ++rest;
        *root = 0x80000001u; *sub = rest; return 0;
    }
    return NT_STATUS_OBJECT_NAME_NOT_FOUND;
}

static void nt_reg_log(const char *service, const u16 *name, u32 status)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_NTREG_LOG") != NULL;
    if (!on) return;
    char narrow[256]; size_t i = 0;
    for (; name && name[i] && i + 1 < sizeof(narrow); ++i) narrow[i] = name[i] < 0x80 ? (char)name[i] : '?';
    narrow[i] = 0;
    fprintf(stderr, "[NTREG] %s(%s) -> 0x%x\n", service, narrow, status);
}

static u64 __attribute__((ms_abi)) impl_NtOpenKeyEx(u64 *handle, u32 access, const BeerNtObjectAttributes *oa, u32 options)
{
    (void)options;
    if (!handle) return 0xC0000005u;
    *handle = 0;
    u16 name[260]; u64 root = 0; const u16 *sub = NULL;
    u32 status = nt_reg_resolve(oa, &root, &sub, name, sizeof(name) / sizeof(*name));
    if (!status) status = nt_reg_status(impl_RegOpenKeyExW(root, sub, 0, access, handle));
    if (status) *handle = 0;
    nt_reg_log("NtOpenKey", name, status);
    return status;
}
static u64 __attribute__((ms_abi)) impl_NtOpenKey(u64 *handle, u32 access, const BeerNtObjectAttributes *oa)
{
    return impl_NtOpenKeyEx(handle, access, oa, 0);
}
static u64 __attribute__((ms_abi))
impl_NtCreateKey(u64 *handle, u32 access, const BeerNtObjectAttributes *oa, u32 title_index, const BeerNtUnicode *cls,
                 u32 options, u32 *disposition)
{
    (void)title_index; (void)cls;
    if (!handle) return 0xC0000005u;
    *handle = 0;
    u16 name[260]; u64 root = 0; const u16 *sub = NULL;
    u32 status = nt_reg_resolve(oa, &root, &sub, name, sizeof(name) / sizeof(*name));
    if (!status) status = nt_reg_status(impl_RegCreateKeyExW(root, sub, 0, NULL, options, access, NULL, handle, disposition));
    if (status) *handle = 0;
    nt_reg_log("NtCreateKey", name, status);
    return status;
}

/* KEY_VALUE_INFORMATION_CLASS: 0 Basic, 1 Full, 2 Partial, 3 FullAlign64, 4 PartialAlign64. */
static u32 nt_reg_value_info(u32 cls, const u16 *value_name, u32 type, const u8 *data, u32 data_size,
                             u8 *out, u32 capacity, u32 *result_length)
{
    u32 name_bytes = 0;
    while (value_name && value_name[name_bytes / 2]) name_bytes += 2;
    u32 header, need, data_offset = 0;
    switch (cls) {
    case 0: header = 12; need = header + name_bytes; break;
    case 1: case 3:
        header = 20;
        data_offset = (header + name_bytes + 7u) & ~7u;
        need = data_offset + data_size;
        break;
    case 2: header = 12; need = header + data_size; break;
    case 4: header = 8; need = header + data_size; break;
    default: return 0xC0000003u;                        /* INVALID_INFO_CLASS */
    }
    if (result_length) *result_length = need;
    if (capacity < header) return NT_STATUS_BUFFER_TOO_SMALL_REG;
    if (!out) return 0xC0000005u;
    u32 *w = (u32 *)out;
    switch (cls) {
    case 0: w[0] = 0; w[1] = type; w[2] = name_bytes; break;
    case 1: case 3: w[0] = 0; w[1] = type; w[2] = data_offset; w[3] = data_size; w[4] = name_bytes; break;
    case 2: w[0] = 0; w[1] = type; w[2] = data_size; break;
    case 4: w[0] = type; w[1] = data_size; break;
    }
    if (capacity < need) {           /* the fixed part is filled; the variable part only when it all fits */
        return NT_STATUS_BUFFER_OVERFLOW_REG;
    }
    if (cls == 0 || cls == 1 || cls == 3) memcpy(out + header, value_name, name_bytes);
    if (cls == 1 || cls == 3) memcpy(out + data_offset, data, data_size);
    if (cls == 2 || cls == 4) memcpy(out + header, data, data_size);
    return 0;
}

static u64 __attribute__((ms_abi))
impl_NtQueryValueKey(u64 key, const BeerNtUnicode *value, u32 cls, u8 *out, u32 capacity, u32 *result_length)
{
    u16 name[260];
    if (!nt_reg_unicode(value, name, sizeof(name) / sizeof(*name))) return 0xC0000005u;
    u32 type = 0, size = 0;
    u64 win32 = impl_RegQueryValueExW(key, name, NULL, &type, NULL, &size);
    u32 status = nt_reg_status(win32);
    if (!status) {
        u8 *data = size ? malloc(size) : NULL;
        u32 got = size;
        if (size && !data) status = 0xC000009Au;    /* INSUFFICIENT_RESOURCES */
        else status = nt_reg_status(impl_RegQueryValueExW(key, name, NULL, &type, data, &got));
        if (!status) status = nt_reg_value_info(cls, name, type, data, got, out, capacity, result_length);
        free(data);
    }
    nt_reg_log("NtQueryValueKey", name, status);
    return status;
}

static u64 __attribute__((ms_abi))
impl_NtEnumerateValueKey(u64 key, u32 index, u32 cls, u8 *out, u32 capacity, u32 *result_length)
{
    u16 name[260]; u32 name_chars = sizeof(name) / sizeof(*name), type = 0, size = 0;
    u32 status = nt_reg_status(impl_RegEnumValueW(key, index, name, &name_chars, NULL, &type, NULL, &size));
    if (!status) {
        u8 *data = size ? malloc(size) : NULL;
        u32 got = size;
        name_chars = sizeof(name) / sizeof(*name);
        status = nt_reg_status(impl_RegEnumValueW(key, index, name, &name_chars, NULL, &type, data, &got));
        if (!status) status = nt_reg_value_info(cls, name, type, data, got, out, capacity, result_length);
        free(data);
    }
    return status;
}

static u64 __attribute__((ms_abi))
impl_NtSetValueKey(u64 key, const BeerNtUnicode *value, u32 title_index, u32 type, const u8 *data, u32 size)
{
    (void)title_index;
    u16 name[260];
    if (!nt_reg_unicode(value, name, sizeof(name) / sizeof(*name))) return 0xC0000005u;
    u32 status = nt_reg_status(impl_RegSetValueExW(key, name, 0, type, data, size));
    nt_reg_log("NtSetValueKey", name, status);
    return status;
}

static u64 __attribute__((ms_abi)) impl_NtDeleteValueKey(u64 key, const BeerNtUnicode *value)
{
    u16 name[260];
    if (!nt_reg_unicode(value, name, sizeof(name) / sizeof(*name))) return 0xC0000005u;
    return nt_reg_status(impl_RegDeleteValueW(key, name));
}

static u64 __attribute__((ms_abi)) impl_NtFlushKey(u64 key)
{
    char path[192];
    return reg_key_path(key, path, sizeof(path)) ? 0 : 0xC0000008u;
}

/* The key's own name (last path element) as stored by the registry layer. */
static u32 nt_reg_key_name(u64 key, u16 *out, size_t cap, int full)
{
    char path[192];
    out[0] = 0;
    pthread_mutex_lock(&g_reg_mutex);
    const int known = reg_key_path(key, path, sizeof(path));
    pthread_mutex_unlock(&g_reg_mutex);
    if (!known) return 0;
    const char *src = path;
    char full_name[256];
    if (full) {
        const char *rest = strchr(path, '\\');
        const char *hive = !strncmp(path, "hklm", 4) ? "\\REGISTRY\\MACHINE" : !strncmp(path, "hkcu", 4) ?
                           "\\REGISTRY\\USER\\S-1-5-21-0-0-0-1000" : "\\REGISTRY\\MACHINE\\SOFTWARE\\Classes";
        snprintf(full_name, sizeof(full_name), "%s%s", hive, rest ? rest : "");
        src = full_name;
    } else {
        const char *last = strrchr(path, '\\');
        if (last) src = last + 1;
    }
    size_t n = 0;
    for (; src[n] && n + 1 < cap; ++n) out[n] = (u8)src[n];
    out[n] = 0;
    return (u32)(n * 2);
}

/* KEY_INFORMATION_CLASS: 0 Basic, 1 Node, 2 Full, 3 Name, 4 Cached. */
static u64 __attribute__((ms_abi)) impl_NtQueryKey(u64 key, u32 cls, u8 *out, u32 capacity, u32 *result_length)
{
    u16 name[260];
    const u32 name_bytes = nt_reg_key_name(key, name, sizeof(name) / sizeof(*name), cls == 3);
    if (!name_bytes && (u32)key < 0x80000000u) {
        char path[192];
        pthread_mutex_lock(&g_reg_mutex);
        const int known = reg_key_path(key, path, sizeof(path));
        pthread_mutex_unlock(&g_reg_mutex);
        if (!known) return 0xC0000008u;
    }
    u32 subkeys = 0, max_subkey = 0, max_class = 0, values = 0, max_value_name = 0, max_value_data = 0;
    u64 last_write = 0;
    impl_RegQueryInfoKeyW(key, NULL, NULL, NULL, &subkeys, &max_subkey, &max_class, &values, &max_value_name,
                          &max_value_data, NULL, &last_write);
    u32 header, need;
    switch (cls) {
    case 0: header = 16; need = header + name_bytes; break;            /* LastWriteTime, TitleIndex, NameLength */
    case 1: header = 24; need = header + name_bytes; break;            /* + ClassOffset, ClassLength */
    case 2: header = 44; need = header; break;                         /* Full: no name, no class */
    case 3: header = 4; need = header + name_bytes; break;
    case 4: header = 36; need = header; break;                         /* Cached */
    default: return 0xC0000003u;
    }
    if (result_length) *result_length = need;
    if (capacity < header) return NT_STATUS_BUFFER_TOO_SMALL_REG;
    if (!out) return 0xC0000005u;
    memset(out, 0, header);
    switch (cls) {
    case 0: memcpy(out, &last_write, 8); memcpy(out + 12, &name_bytes, 4); break;
    case 1: { memcpy(out, &last_write, 8); u32 v[3] = { (u32)-1, 0, name_bytes }; memcpy(out + 12, v, 12); break; }
    case 2: {
        u32 v[9] = { 0, (u32)-1, 0, subkeys, max_subkey * 2, max_class * 2, values, max_value_name * 2, max_value_data };
        memcpy(out, &last_write, 8); memcpy(out + 8, v, sizeof(v)); break;
    }
    case 3: memcpy(out, &name_bytes, 4); break;
    case 4: {
        u32 v[7] = { 0, subkeys, max_subkey * 2, values, max_value_name * 2, max_value_data, name_bytes };
        memcpy(out, &last_write, 8); memcpy(out + 8, v, sizeof(v)); break;
    }
    }
    if (capacity < need) return NT_STATUS_BUFFER_OVERFLOW_REG;
    if (cls == 0 || cls == 1 || cls == 3) memcpy(out + header, name, name_bytes);
    return 0;
}

static u64 __attribute__((ms_abi))
impl_NtEnumerateKey(u64 key, u32 index, u32 cls, u8 *out, u32 capacity, u32 *result_length)
{
    u16 name[260]; u32 name_chars = sizeof(name) / sizeof(*name);
    u64 last_write = 0;
    u32 status = nt_reg_status(impl_RegEnumKeyExW(key, index, name, &name_chars, NULL, NULL, NULL, &last_write));
    if (status) return status;
    const u32 name_bytes = name_chars * 2;
    u32 header;
    switch (cls) {
    case 0: header = 16; break;
    case 1: header = 24; break;
    default: return 0xC0000003u;
    }
    const u32 need = header + name_bytes;
    if (result_length) *result_length = need;
    if (capacity < header) return NT_STATUS_BUFFER_TOO_SMALL_REG;
    if (!out) return 0xC0000005u;
    memset(out, 0, header);
    memcpy(out, &last_write, 8);
    if (cls == 0) memcpy(out + 12, &name_bytes, 4);
    else { u32 v[3] = { (u32)-1, 0, name_bytes }; memcpy(out + 12, v, 12); }
    if (capacity < need) return NT_STATUS_BUFFER_OVERFLOW_REG;
    memcpy(out + header, name, name_bytes);
    return 0;
}

/* ---- NtDeviceIoControlFile / NtFsControlFile ----
 * (FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Code, InputBuffer, InputLength, OutputBuffer,
 * OutputLength). No Beer device implements a control code yet: requests fail as an unsupporting driver fails them
 * (STATUS_INVALID_DEVICE_REQUEST in the IO_STATUS_BLOCK), and each distinct code is reported once with the path. */
static u32 nt_io_control(const char *service, u64 file, u64 *iosb, u32 code, u32 in_length, u32 out_length)
{
    static u32 seen[64]; static int seen_count;
    int known = 0;
    for (int i = 0; i < seen_count; ++i) if (seen[i] == code) known = 1;
    if (!known) {
        if (seen_count < 64) seen[seen_count++] = code;
        char guest[260] = "";
        if (!fh_paths(file, guest, sizeof(guest), NULL, 0)) snprintf(guest, sizeof(guest), "handle 0x%llx", (unsigned long long)file);
        fprintf(stderr, "[NTIO] %s(%s, code 0x%x (device 0x%x function 0x%x), in %u, out %u) -> INVALID_DEVICE_REQUEST\n",
                service, guest, code, code >> 16, (code >> 2) & 0xfff, in_length, out_length);
    }
    const u32 status = 0xC0000010u;                    /* STATUS_INVALID_DEVICE_REQUEST */
    if (iosb) { iosb[0] = status; iosb[1] = 0; }
    return status;
}
static u64 __attribute__((ms_abi))
impl_NtDeviceIoControlFile(u64 file, u64 event, u64 apc, u64 apc_context, u64 *iosb, u32 code, void *in, u32 in_length,
                           void *out, u32 out_length)
{
    (void)event; (void)apc; (void)apc_context; (void)in; (void)out;
    return nt_io_control("NtDeviceIoControlFile", file, iosb, code, in_length, out_length);
}
static u64 __attribute__((ms_abi))
impl_NtFsControlFile(u64 file, u64 event, u64 apc, u64 apc_context, u64 *iosb, u32 code, void *in, u32 in_length,
                     void *out, u32 out_length)
{
    (void)event; (void)apc; (void)apc_context; (void)in; (void)out;
    return nt_io_control("NtFsControlFile", file, iosb, code, in_length, out_length);
}

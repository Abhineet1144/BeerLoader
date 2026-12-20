/* ---- FormatMessageW / FormatMessageA ----
 * Message text from a module's RT_MESSAGETABLE (FORMAT_MESSAGE_FROM_HMODULE), from a format string
 * (FROM_STRING), or (FROM_SYSTEM) from Beer's short table of common Windows errors; inserts %1..%99 with optional
 * !printf! specs from a va_list or an argument array (ARGUMENT_ARRAY), %0 %% %n %r %t %. %!, IGNORE_INSERTS and the
 * width mask; output to the caller's buffer or a LocalAlloc'd one (ALLOCATE_BUFFER: the buffer argument is then a
 * pointer that receives it). The previous placeholder wrote "?" into that pointer, and msxml6 read a string at
 * address 0x3f. */

#define FM_ALLOCATE_BUFFER 0x100u
#define FM_IGNORE_INSERTS  0x200u
#define FM_FROM_STRING     0x400u
#define FM_FROM_HMODULE    0x800u
#define FM_FROM_SYSTEM     0x1000u
#define FM_ARGUMENT_ARRAY  0x2000u
#define FM_MAX_WIDTH_MASK  0xffu

static u64 __attribute__((ms_abi)) impl_LocalAlloc(u32 flags, u64 size);

typedef struct { u16 *text; size_t length, capacity; } FmBuffer;
static int fm_put(FmBuffer *b, u16 c)
{
    if (b->length + 1 >= b->capacity) {
        const size_t grown = b->capacity ? b->capacity * 2 : 256;
        u16 *t = realloc(b->text, grown * sizeof(u16));
        if (!t) return 0;
        b->text = t; b->capacity = grown;
    }
    b->text[b->length++] = c;
    return 1;
}
static void fm_put_ascii(FmBuffer *b, const char *s) { while (*s) fm_put(b, (u8)*s++); }

/* A message table entry: UTF-16 copy of message `id` from `module` (language ignored: first table). */
static u16 *fm_from_module(u64 module, u32 id)
{
    const u64 resource = beer_resource_find(module, 1, 11, 0);    /* RT_MESSAGETABLE, name 1 */
    u32 size = 0;
    const u8 *table = resource ? beer_resource_data(module, resource, &size) : NULL;
    if (!table || size < 4) return NULL;
    const u32 blocks = *(const u32 *)table;
    for (u32 b = 0; b < blocks && 4 + (b + 1) * 12 <= size; ++b) {
        const u32 low = *(const u32 *)(table + 4 + b * 12), high = *(const u32 *)(table + 8 + b * 12);
        u32 entry = *(const u32 *)(table + 12 + b * 12);
        if (id < low || id > high) continue;
        for (u32 i = low; i < id && entry + 4 <= size; ++i) entry += *(const u16 *)(table + entry);
        if (entry + 4 > size) return NULL;
        const u16 length = *(const u16 *)(table + entry), flags = *(const u16 *)(table + entry + 2);
        if (length < 4 || entry + length > size) return NULL;
        const u8 *text = table + entry + 4;
        const size_t bytes = length - 4u;
        u16 *out = calloc(bytes + 2, sizeof(u16));
        if (!out) return NULL;
        if (flags & 1) memcpy(out, text, bytes & ~(size_t)1);            /* MESSAGE_RESOURCE_UNICODE */
        else for (size_t i = 0; i < bytes; ++i) out[i] = text[i];
        return out;
    }
    return NULL;
}
/* FROM_SYSTEM: the common Win32 errors' English text (Beer has no system message table). */
static u16 *fm_from_system(u32 id)
{
    static const struct { u32 id; const char *text; } table[] = {
        { 0, "The operation completed successfully.\r\n" }, { 1, "Incorrect function.\r\n" },
        { 2, "The system cannot find the file specified.\r\n" }, { 3, "The system cannot find the path specified.\r\n" },
        { 5, "Access is denied.\r\n" }, { 6, "The handle is invalid.\r\n" },
        { 8, "Not enough memory resources are available to process this command.\r\n" },
        { 87, "The parameter is incorrect.\r\n" },
        { 122, "The data area passed to a system call is too small.\r\n" },
        { 183, "Cannot create a file when that file already exists.\r\n" },
        { 0x80004001u, "Not implemented\r\n" }, { 0x80004002u, "No such interface supported\r\n" },
        { 0x80004005u, "Unspecified error\r\n" }, { 0x80070057u, "The parameter is incorrect.\r\n" },
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(*table); ++i)
        if (table[i].id == id) {
            const size_t n = strlen(table[i].text);
            u16 *out = calloc(n + 1, sizeof(u16));
            if (out) for (size_t k = 0; k < n; ++k) out[k] = (u8)table[i].text[k];
            return out;
        }
    return NULL;
}

/* One insert with a printf spec (default !s!): wide strings for s/ls/ws, ANSI for S/hs; integers as given. */
static void fm_insert(FmBuffer *out, const char *spec, u64 value)
{
    char conv = spec[strlen(spec) - 1];
    const int ansi = (strchr(spec, 'S') && !strstr(spec, "ls")) || strstr(spec, "hs") != NULL;
    if (conv == 's' || conv == 'S') {
        if (!value) { fm_put_ascii(out, "(null)"); return; }
        if (ansi || (conv == 'S' && !strstr(spec, "ls"))) {
            for (const u8 *s = (const u8 *)(uintptr_t)value; *s; ++s) fm_put(out, *s);
        } else {
            for (const u16 *s = (const u16 *)(uintptr_t)value; *s; ++s) fm_put(out, *s);
        }
        return;
    }
    if (conv == 'c' || conv == 'C') { fm_put(out, (u16)value); return; }
    char fmt[24], text[64];
    size_t k = 0;
    fmt[k++] = '%';
    for (const char *p = spec; *p && k + 4 < sizeof(fmt); ++p) {          /* keep flags/width/precision */
        if (strchr("-+ #0123456789.", *p)) fmt[k++] = *p;
    }
    const int wide64 = strstr(spec, "I64") || strstr(spec, "ll") || strstr(spec, "z") || strstr(spec, "p");
    if (conv == 'p') { fmt[k++] = 'l'; fmt[k++] = 'l'; fmt[k++] = 'x'; }
    else { fmt[k++] = 'l'; fmt[k++] = 'l'; fmt[k++] = conv; }
    fmt[k] = 0;
    long long v = wide64 ? (long long)value : (conv == 'd' || conv == 'i') ? (long long)(s32)value : (long long)(u32)value;
    snprintf(text, sizeof(text), fmt, v);
    fm_put_ascii(out, text);
}

/* Formats `source` into out (NUL-terminated). Returns 0 on success or a Win32 error. */
static u32 fm_format(const u16 *source, u32 flags, u64 args, FmBuffer *out)
{
    const u32 width = flags & FM_MAX_WIDTH_MASK;
    const u64 *array = NULL;
    u64 *va_cursor = NULL;
    if (args && !(flags & FM_IGNORE_INSERTS)) {
        if (flags & FM_ARGUMENT_ARRAY) array = (const u64 *)(uintptr_t)args;
        else va_cursor = (u64 *)(uintptr_t)args;                        /* va_list *: a char * into the arguments */
    }
    for (size_t i = 0; source[i]; ++i) {
        const u16 c = source[i];
        if (c == '\r' && source[i + 1] == '\n' && width) { ++i; fm_put(out, ' '); continue; }
        if (c != '%') { fm_put(out, (width && c == '\n') ? ' ' : c); continue; }
        const u16 n = source[++i];
        if (!n) break;
        if (n == '0') break;                                              /* %0: end, no trailing newline */
        if (flags & FM_IGNORE_INSERTS && n >= '1' && n <= '9') { fm_put(out, '%'); fm_put(out, n); continue; }
        switch (n) {
        case 'n': fm_put(out, '\r'); fm_put(out, '\n'); continue;
        case 'r': fm_put(out, '\r'); continue;
        case 't': fm_put(out, '\t'); continue;
        case '%': case '.': case '!': case ' ': fm_put(out, n == ' ' ? ' ' : n); continue;
        default: break;
        }
        if (n < '1' || n > '9') { fm_put(out, n); continue; }
        u32 index = n - '0';
        if (source[i + 1] >= '0' && source[i + 1] <= '9') index = index * 10 + (source[++i] - '0');
        char spec[16] = "s";
        if (source[i + 1] == '!') {
            size_t k = 0;
            i += 2;
            while (source[i] && source[i] != '!' && k + 1 < sizeof(spec)) spec[k++] = (char)source[i++];
            spec[k] = 0;
            if (!k) snprintf(spec, sizeof(spec), "s");
        }
        if (!array && !va_cursor) return 87;                              /* inserts without arguments */
        u64 value;
        if (array) value = array[index - 1];
        else {
            /* va_list: the arguments in order; every insert consumes the next slot as on x64 Windows. */
            u64 *slots = *(u64 **)va_cursor;
            value = slots[index - 1];
        }
        fm_insert(out, spec, value);
    }
    if (!fm_put(out, 0)) return 8;
    out->length--;                                                        /* the terminator is not counted */
    return 0;
}

static u64 fm_run(u32 flags, u64 source, u32 id, u64 args, FmBuffer *out)
{
    u16 *owned = NULL;
    const u16 *text = NULL;
    if (flags & FM_FROM_STRING) text = (const u16 *)(uintptr_t)source;
    else {
        if (flags & FM_FROM_HMODULE) owned = fm_from_module(source ? source : (u64)g_img, id);
        if (!owned && (flags & FM_FROM_SYSTEM)) owned = fm_from_system(id);
        text = owned;
    }
    if (!text) { g_last_error = 317; return 0; }                          /* ERROR_MR_MID_NOT_FOUND */
    const u32 err = fm_format(text, flags, args, out);
    free(owned);
    if (err) { g_last_error = err; return 0; }
    return 1;
}
/* Copies the formatted text to the caller: ALLOCATE_BUFFER (LocalAlloc; buffer receives it, at least `size` chars) or
 * the caller's buffer of `size` chars. Returns the length without the terminator, 0 on failure. */
static u64 fm_deliver(u32 flags, const void *text, size_t length, size_t char_size, void *buffer, u32 size)
{
    if (flags & FM_ALLOCATE_BUFFER) {
        if (!buffer) { g_last_error = 87; return 0; }
        const size_t chars = (length + 1 > size ? length + 1 : size);
        void *block = (void *)(uintptr_t)impl_LocalAlloc(0x40 /* LMEM_ZEROINIT */, chars * char_size);
        if (!block) { g_last_error = 8; return 0; }
        memcpy(block, text, (length + 1) * char_size);
        *(void **)buffer = block;
        g_last_error = 0;
        return length;
    }
    if (!buffer || length + 1 > size) { g_last_error = 122; return 0; }  /* ERROR_INSUFFICIENT_BUFFER */
    memcpy(buffer, text, (length + 1) * char_size);
    g_last_error = 0;
    return length;
}
static u64 __attribute__((ms_abi))
impl_FormatMessageW(u32 flags, u64 source, u32 id, u32 language, u16 *buffer, u32 size, u64 args)
{
    (void)language;
    FmBuffer out = {0};
    u64 result = 0;
    if (fm_run(flags, source, id, args, &out)) result = fm_deliver(flags, out.text, out.length, sizeof(u16), buffer, size);
    free(out.text);
    return result;
}
static u64 __attribute__((ms_abi))
impl_FormatMessageA(u32 flags, u64 source, u32 id, u32 language, char *buffer, u32 size, u64 args)
{
    (void)language;
    u16 *wide_source = NULL;
    if ((flags & FM_FROM_STRING) && source) {                            /* an ANSI format string */
        const char *s = (const char *)(uintptr_t)source;
        const size_t n = strlen(s);
        wide_source = calloc(n + 1, sizeof(u16));
        if (!wide_source) { g_last_error = 8; return 0; }
        for (size_t i = 0; i < n; ++i) wide_source[i] = (u8)s[i];
        source = (u64)(uintptr_t)wide_source;
    }
    FmBuffer out = {0};
    u64 result = 0;
    if (fm_run(flags, source, id, args, &out)) {
        char *narrow = malloc(out.length + 1);
        if (narrow) {
            for (size_t i = 0; i <= out.length; ++i) narrow[i] = out.text[i] < 0x100 ? (char)out.text[i] : '?';
            result = fm_deliver(flags, narrow, out.length, 1, buffer, size);
            free(narrow);
        }
    }
    free(out.text);
    free(wide_source);
    return result;
}

/* What the 32-bit 7-Zip console (FitGirl ships it as "lzma2.dll x -txz -si -so", with 7z.dll) needs beyond the
 * rest of this layer: OLEAUT32 imported by ordinal, byte-length BSTRs, a few kernel32/advapi32/user32 calls and the
 * msvcrt stdio / C++ runtime entries its startup touches. Without them 7z.dll failed to load (ordinal #150), the
 * tool printed nothing and exited 2, and the unpack stage after it reported "archive data corrupted". */

/* OLEAUT32 exports by ordinal (Windows' fixed numbering; 7-Zip and many Delphi programs import these by number). */
static const char *w32_ordinal_name(const char *dll, u32 ordinal)
{
    char key[64];
    w32_module_key(dll, key, sizeof(key));
    if (strcasecmp(key, "oleaut32")) return NULL;
    switch (ordinal) {
    case 2: return "SysAllocString";
    case 3: return "SysReAllocString";
    case 4: return "SysAllocStringLen";
    case 5: return "SysReAllocStringLen";
    case 6: return "SysFreeString";
    case 7: return "SysStringLen";
    case 8: return "VariantInit";
    case 9: return "VariantClear";
    case 10: return "VariantCopy";
    case 12: return "VariantChangeType";
    case 149: return "SysStringByteLen";
    case 150: return "SysAllocStringByteLen";
    default: return NULL;
    }
}

/* BSTRs here keep their byte length in the 4 bytes before the text (see w32_bstr_alloc). */
static u64 w32_SysStringByteLen(const u32 *args) { return args[0] ? *(const u32 *)((const u8 *)W32_PTR(0) - 4) : 0; }
static u64 w32_SysAllocStringByteLen(const u32 *args)                 /* (const char *bytes or NULL, UINT length) */
{
    u8 *block = w32_heap_alloc((size_t)args[1] + 6, 1);              /* length prefix + bytes + wide NUL */
    if (!block) return 0;
    *(u32 *)block = args[1];
    if (args[0]) memcpy(block + 4, W32_PTR(0), args[1]);
    return (u32)(uintptr_t)(block + 4);
}

static u64 w32_SetFileApisToOEM(const u32 *args) { (void)args; return 0; }  /* file names stay in the ANSI page */
/* Affinity is not applied (the host scheduler decides), as for SetThreadAffinityMask. */
static u64 w32_SetProcessAffinityMask(const u32 *args) { (void)args; return 1; }
static u64 w32_CharUpperW(const u32 *args)
{
    if (args[0] <= 0xffffu) return (u16)towupper((u16)args[0]);
    u16 *text = W32_PTR(0);
    for (size_t i = 0; text[i]; ++i) text[i] = (u16)towupper(text[i]);
    return args[0];
}

/* CharPrevExA(code page, start, current, flags): the code pages used here are single-byte, so one byte back. */
static u64 w32_CharPrevExA(const u32 *args) { return args[2] > args[1] ? args[2] - 1 : args[1]; }
/* DosDateTimeToFileTime(FAT date, FAT time, FILETIME *): the FAT fields as given (local time, no zone shift, as
 * Windows does), 2-second resolution. Date: bits 9-15 years since 1980, 5-8 month, 0-4 day; time: 11-15 hours,
 * 5-10 minutes, 0-4 seconds / 2. */
static u64 w32_DosDateTimeToFileTime(const u32 *args)
{
    u32 *out = W32_PTR(2);
    const u32 date = args[0] & 0xffff, time = args[1] & 0xffff;
    const int day = date & 31, month = (date >> 5) & 15, hour = time >> 11, minute = (time >> 5) & 63, second = (time & 31) * 2;
    if (!out || !day || !month || month > 12 || hour > 23 || minute > 59 || second > 59) { g_last_error = 87; return 0; }
    struct tm tm = { .tm_year = 80 + (int)(date >> 9), .tm_mon = month - 1, .tm_mday = day,
                     .tm_hour = hour, .tm_min = minute, .tm_sec = second };
    const u64 ticks = ((u64)timegm(&tm) + 11644473600ull) * 10000000ull;
    out[0] = (u32)ticks; out[1] = (u32)(ticks >> 32);
    return 1;
}

/* PathFindFileNameA: the part after the last '\\', '/' or ':' (FitGirl's run.exe). */
static u64 w32_PathFindFileNameA(const u32 *args)
{
    const char *path = W32_PTR(0), *name = path;
    if (!path) return 0;
    for (const char *c = path; *c; ++c) if ((*c == '\\' || *c == '/' || *c == ':') && c[1]) name = c + 1;
    return (u32)(uintptr_t)name;
}
static u64 w32_crt_c_exit(const u32 *args) { (void)args; fflush(NULL); return 0; }   /* CRT cleanup without exiting */

/* msvcrt stdio over this layer's FILE pool (32-byte slots; slot 0..2 are stdin/stdout/stderr, _file at +16). */
static u64 w32_crt_fileno(const u32 *args)
{
    const u8 *pool = w32_file_pool();
    const uintptr_t offset = (uintptr_t)args[0] - (uintptr_t)pool;
    if ((uintptr_t)args[0] < (uintptr_t)pool || offset >= W32_FILE_SLOTS * 32 || offset % 32) { errno = EINVAL; return (u32)-1; }
    if (offset / 32 < 3) return (u32)(offset / 32);
    return (u32)*(const s32 *)(pool + offset + 16);
}
static u64 w32_crt_isatty(const u32 *args)
{
    const int fd = w32_fd(args[0]);
    return fd >= 0 && isatty(fd) ? 0x40 : 0;                         /* msvcrt answers FDEV (0x40), not 1 */
}
static u64 w32_crt_fputs(const u32 *args)                           /* (text, stream) */
{
    FILE *f = w32_host_file(args[1]);
    return f && args[0] ? (u32)fputs(W32_PTR(0), f) : (u32)-1;
}
static u64 w32_crt_fgetc(const u32 *args) { FILE *f = w32_host_file(args[0]); return f ? (u32)fgetc(f) : (u32)-1; }

/* C++ runtime. Exceptions are not unwound in this layer, so a throw ends the process with 7-Zip's "fatal error"
 * code 2 after saying so; frame handlers are never reached and only have to exist. */
static u64 w32_crt_purecall(const u32 *args)
{
    (void)args;
    fprintf(stderr, "[WOW32] pure virtual function call\n");
    impl_ExitProcess(3);                                            /* R6025 ends the program like abort() */
    return 0;
}
static u64 w32_crt_terminate(const u32 *args) { (void)args; fprintf(stderr, "[WOW32] terminate()\n"); impl_ExitProcess(3); return 0; }
static u64 w32_crt_type_info_dtor(const u32 *args) { (void)args; return 0; }   /* thiscall, `this` in ecx: nothing owned */
static u64 w32_crt_CxxFrameHandler(const u32 *args) { (void)args; return 1; }   /* ExceptionContinueSearch */
static u64 w32_CxxThrowException(const u32 *args)
{
    fprintf(stderr, "[WOW32] C++ exception thrown (object 0x%x, type info 0x%x): C++ exceptions are not unwound "
                    "in 32-bit programs; ending the process\n", args[0], args[1]);
    impl_ExitProcess(2);
    return 0;
}

#define W32_7ZIP_API_ENTRIES \
    {"SysStringByteLen", w32_SysStringByteLen, 4}, {"SysAllocStringByteLen", w32_SysAllocStringByteLen, 8}, \
    {"SetFileApisToOEM", w32_SetFileApisToOEM, 0}, {"SetProcessAffinityMask", w32_SetProcessAffinityMask, 8}, \
    {"CharUpperW", w32_CharUpperW, 4}, \
    {"CharPrevExA", w32_CharPrevExA, 16}, {"DosDateTimeToFileTime", w32_DosDateTimeToFileTime, 12}, \
    {"PathFindFileNameA", w32_PathFindFileNameA, 4}, {"_c_exit", w32_crt_c_exit, 0}, \
    {"_fileno", w32_crt_fileno, 0}, {"_isatty", w32_crt_isatty, 0}, {"fputs", w32_crt_fputs, 0}, \
    {"fgetc", w32_crt_fgetc, 0}, {"_purecall", w32_crt_purecall, 0}, {"?terminate@@YAXXZ", w32_crt_terminate, 0}, \
    {"??1type_info@@UAE@XZ", w32_crt_type_info_dtor, 0}, {"__CxxFrameHandler", w32_crt_CxxFrameHandler, 0}, \
    {"_CxxThrowException", w32_CxxThrowException, 8}, \
    W32_FWD("OpenEventW", 12), W32_FWD("GetFileInformationByHandle", 8), W32_FWD("GetFileSecurityW", 20),

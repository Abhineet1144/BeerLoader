/* ---- Native process, thread, memory and hard-error services ----
 *
 * First-party implementations of the documented NT information contracts that
 * protected executables call through ntdll or directly through system calls
 * (see platform/win32_syscall.c). Only the information classes listed here are
 * answered. Every other class is logged once and fails with
 * STATUS_INVALID_INFO_CLASS, which is the native answer for an unsupported class.
 * Nothing here pretends that an unimplemented operation succeeded. */

#define NT_STATUS_SUCCESS               0x00000000u
#define NT_STATUS_PENDING               0x00000103u
#define NT_STATUS_INVALID_INFO_CLASS    0xC0000003u
#define NT_STATUS_INFO_LENGTH_MISMATCH  0xC0000004u
#define NT_STATUS_ACCESS_VIOLATION      0xC0000005u
#define NT_STATUS_INVALID_HANDLE        0xC0000008u
#define NT_STATUS_INVALID_PARAMETER     0xC000000Du
#define NT_STATUS_OBJECT_NAME_NOT_FOUND 0xC0000034u
#define NT_STATUS_PRIVILEGE_NOT_HELD    0xC0000061u
#define NT_STATUS_PORT_NOT_SET          0xC0000353u

static void native_info_unsupported(const char *service, u32 info_class)
{
    static _Atomic(u64) reported[64];
    u64 key = ((u64)(uintptr_t)service << 16) ^ info_class;
    for (int i = 0; i < 64; ++i) {
        u64 expected = 0;
        if (atomic_load(&reported[i]) == key) return;
        if (atomic_compare_exchange_strong(&reported[i], &expected, key)) break;
    }
    fprintf(stderr, "[NTINFO] %s class %u (0x%x) is not implemented -> STATUS_INVALID_INFO_CLASS\n",
            service, info_class, info_class);
}

static WinTEB *native_current_teb(void)
{
    u64 teb;
    __asm__ volatile("mov %%gs:0x30, %0" : "=r"(teb));
    return (WinTEB *)(uintptr_t)teb;
}

static int native_is_current_process(u64 process)
{
    return process == (u64)-1 || process == BEER_OWN_PROCESS_HANDLE;
}

/* Write a fixed-size information record with the native length checks. */
static u32 native_info_copy(void *buffer, u32 length, u32 *return_length, const void *data, u32 size)
{
    if (return_length) *return_length = size;
    if (length != size) return NT_STATUS_INFO_LENGTH_MISMATCH;
    if (!buffer) return NT_STATUS_ACCESS_VIOLATION;
    memcpy(buffer, data, size);
    return NT_STATUS_SUCCESS;
}

static _Atomic(u32) g_process_hard_error_mode = 1;

static u64 __attribute__((ms_abi))
impl_NtSetInformationProcess(u64 process, u32 info_class, const void *buffer, u32 length)
{
    if (!native_is_current_process(process)) return NT_STATUS_INVALID_HANDLE;
    switch (info_class) {
    case 12:    /* ProcessDefaultHardErrorMode: recorded; Beer has no system error UI to suppress */
        if (length != sizeof(u32)) return NT_STATUS_INFO_LENGTH_MISMATCH;
        if (!buffer) return NT_STATUS_ACCESS_VIOLATION;
        atomic_store(&g_process_hard_error_mode, *(const u32 *)buffer);
        return NT_STATUS_SUCCESS;
    case 15:    /* ProcessWorkingSetWatch (and 42, ...Ex): enabling page-fault recording succeeds once, then reports
                 * STATUS_PORT_ALREADY_SET, as on Windows. Beer records no faults (a later query finds none). */
    case 42: {
        static _Atomic(int) watching;
        if (atomic_exchange(&watching, 1)) return 0xC0000048u;   /* STATUS_PORT_ALREADY_SET */
        return NT_STATUS_SUCCESS;
    }
    case 29:    /* ProcessBreakOnTermination requires SeDebugPrivilege, which this process does not hold */
        if (length != sizeof(u32)) return NT_STATUS_INFO_LENGTH_MISMATCH;
        return NT_STATUS_PRIVILEGE_NOT_HELD;
    case 40: {  /* ProcessInstrumentationCallback */
        /* x64 takes either the bare callback pointer or PROCESS_INSTRUMENTATION_CALLBACK_INFORMATION
         * { ULONG Version (0); ULONG Reserved (0); PVOID Callback }. A process may set it on itself without
         * SeDebugPrivilege. The kernel then returns to it from every system service (R10 = the real return address);
         * Beer does the same for system calls the guest executes (win32_syscall.c), as Wine's dispatcher does.
         * Protectors check that the callback runs, and treat a refusal as tampering. */
        if (length != sizeof(u64) && length != 2 * sizeof(u64)) return NT_STATUS_INFO_LENGTH_MISMATCH;
        if (!buffer) return NT_STATUS_ACCESS_VIOLATION;
        u64 callback;
        if (length == 2 * sizeof(u64)) {
            const u32 *header = buffer;
            if (header[0] || header[1]) return NT_STATUS_INVALID_PARAMETER;
            callback = ((const u64 *)buffer)[1];
        } else {
            callback = *(const u64 *)buffer;
        }
        static _Atomic(u64) instrumentation_callback;
        if (atomic_exchange(&instrumentation_callback, callback) != callback)
            fprintf(stderr, "[NTINFO] instrumentation callback set: %#llx\n", (unsigned long long)callback);
        beer_win32_syscall_set_instrumentation_callback(callback);
        return NT_STATUS_SUCCESS;
    }
    default:
        native_info_unsupported("NtSetInformationProcess", info_class);
        return NT_STATUS_INVALID_INFO_CLASS;
    }
}

/* ThreadHideFromDebugger is a write-once thread attribute that can be read back. */
static __thread int t_hidden_from_debugger;
static _Atomic(u8) g_thread_hidden_from_debugger[MAX_THREADS];

/* Resolve a thread handle to the current thread (1), another Beer thread (index in *other), or invalid (0). */
static int native_thread_handle(u64 thread, int *other)
{
    *other = -1;
    if (thread == (u64)-2) return 1;
    int id = thread_id_from_handle(thread);
    if (id < 0) return 0;
    if ((u64)g_threads[id].tid == current_windows_thread_id()) return 1;
    *other = id;
    return 2;
}

static u64 __attribute__((ms_abi))
impl_NtQueryInformationThread(u64 thread, u32 info_class, void *buffer, u32 length, u32 *return_length)
{
    int other;
    int kind = native_thread_handle(thread, &other);
    if (!kind) return NT_STATUS_INVALID_HANDLE;
    switch (info_class) {
    case 0: {   /* ThreadBasicInformation */
        /* Another thread's TEB as recorded when it started; the initial thread's when the handle stands for it. */
        WinTEB *teb = kind == 1 ? native_current_teb() : (WinTEB *)(uintptr_t)atomic_load(&g_threads[other].teb);
        if (!teb && g_main_teb && g_threads[other].tid == ((WinTEB *)g_main_teb)->UniqueThread)
            teb = (WinTEB *)g_main_teb;
        struct {
            u32 ExitStatus; u32 _pad0;
            u64 TebBaseAddress;
            u64 UniqueProcess;
            u64 UniqueThread;
            u64 AffinityMask;
            s32 Priority;
            s32 BasePriority;
        } info = { NT_STATUS_PENDING, 0, (u64)(uintptr_t)teb, (u64)getpid(),
                   kind == 1 ? current_windows_thread_id() : (u64)g_threads[other].tid,
                   win_processor_mask(), 8, 8 };
        _Static_assert(sizeof(info) == 0x30, "THREAD_BASIC_INFORMATION Win64 size");
        if (kind == 2 && g_threads[other].done) info.ExitStatus = g_threads[other].exit_code;
        return native_info_copy(buffer, length, return_length, &info, sizeof(info));
    }
    case 9: {   /* ThreadQuerySetWin32StartAddress */
        const NtHdrs64 *nt = (const NtHdrs64 *)(g_img + ((const DosHdr *)g_img)->lfanew);
        u64 start = kind == 2 ? g_threads[other].fn : (u64)(uintptr_t)g_img + nt->opt.entry_rva;
        if (kind == 1) {
            for (int id = 1; id < g_thread_cnt; ++id)
                if (g_threads[id].used && (u64)g_threads[id].tid == current_windows_thread_id())
                    start = g_threads[id].fn;
        }
        return native_info_copy(buffer, length, return_length, &start, sizeof(start));
    }
    case 17: {  /* ThreadHideFromDebugger (BOOLEAN) */
        u8 hidden = kind == 1 ? (u8)t_hidden_from_debugger
                              : atomic_load(&g_thread_hidden_from_debugger[other]);
        return native_info_copy(buffer, length, return_length, &hidden, sizeof(hidden));
    }
    case 18: {  /* ThreadBreakOnTermination */
        u32 critical = 0;
        return native_info_copy(buffer, length, return_length, &critical, sizeof(critical));
    }
    case 20: {  /* ThreadIsTerminated */
        u32 terminated = kind == 2 ? (u32)g_threads[other].done : 0;
        return native_info_copy(buffer, length, return_length, &terminated, sizeof(terminated));
    }
    default:
        native_info_unsupported("NtQueryInformationThread", info_class);
        if (return_length) *return_length = 0;
        return NT_STATUS_INVALID_INFO_CLASS;
    }
}

static u64 __attribute__((ms_abi))
impl_NtSetInformationThreadNative(u64 thread, u32 info_class, const void *info, u32 size)
{
    if (info_class == 17) {     /* ThreadHideFromDebugger takes no buffer */
        int other;
        int kind = native_thread_handle(thread, &other);
        if (!kind) return NT_STATUS_INVALID_HANDLE;
        if (size != 0) return NT_STATUS_INFO_LENGTH_MISMATCH;
        if (kind == 1) t_hidden_from_debugger = 1;
        else atomic_store(&g_thread_hidden_from_debugger[other], 1);
        return NT_STATUS_SUCCESS;
    }
    return impl_NtSetInformationThread(thread, info_class, (void *)(uintptr_t)info, size);
}

static u64 __attribute__((ms_abi))
impl_NtDelayExecution(u32 alertable, const s64 *interval)
{
    if (!interval) return NT_STATUS_ACCESS_VIOLATION;
    s64 value = *interval;
    if (alertable && value <= 0) {   /* relative delay: deliver this thread's APCs (STATUS_USER_APC) */
        u64 ms = value ? ((u64)(-value) + 9999u) / 10000u : 0;
        return beer_alertable_wait(ms >= 0xFFFFFFFFu ? 0xFFFFFFFEu : (u32)ms, NULL, NULL, 0, 0xC0);
    }
    if (value < 0) {            /* relative, in 100 ns units */
        u64 ns = (u64)(-value) * 100u;
        struct timespec ts = { (time_t)(ns / 1000000000u), (long)(ns % 1000000000u) };
        const u64 wlog_t0 = wlog_enabled() ? wlog_now() : 0;
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
        if (wlog_t0) wlog_add(WLOG_DELAY, wlog_t0, ns / 1000u, g_dispatch_incoming_return);
    } else if (value > 0) {     /* absolute system time (FILETIME) */
        u64 unix_100ns = (u64)value > EPOCH_DIFF ? (u64)value - EPOCH_DIFF : 0;
        struct timespec ts = { (time_t)(unix_100ns / 10000000u), (long)(unix_100ns % 10000000u) * 100 };
        while (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    } else {
        sched_yield();
    }
    return NT_STATUS_SUCCESS;
}

/* Copy a guest UTF-16 string to ASCII without trusting the pointer (diagnostic text only). */
static void native_safe_narrow(u64 address, char *out, size_t size)
{
    size_t n = 0;
    while (address >= 0x10000 && n + 1 < size) {
        u16 ch = 0;
        struct iovec local = { &ch, 2 }, remote = { (void *)(uintptr_t)(address + n * 2), 2 };
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != 2 || !ch) break;
        out[n++] = ch < 0x80 ? (char)ch : '?';
    }
    out[n] = 0;
}

/* NtRaiseHardError: report the error and its string parameters. A STATUS_SERVICE_NOTIFICATION is shown
 * as a message box (beer_message_dialog); without a display it is answered as a dismissed dialog. */
static u64 __attribute__((ms_abi))
impl_NtRaiseHardError(u32 error_status, u32 parameter_count, u32 unicode_mask,
                      const u64 *parameters, u32 response_option, u32 *response)
{
    touch_trace_disarm();
    fprintf(stderr, "[HARDERROR] status=0x%08x option=%u", error_status, response_option);
    for (u32 i = 0; parameters && i < parameter_count && i < 8; ++i) {
        if (unicode_mask & (1u << i)) {
            const struct { u16 length, maximum; u32 pad; const u16 *buffer; } *text =
                (const void *)(uintptr_t)parameters[i];
            char narrow[256];
            size_t n = 0;
            for (; text && text->buffer && n < text->length / 2u && n + 1 < sizeof(narrow); ++n)
                narrow[n] = text->buffer[n] < 0x80 ? (char)text->buffer[n] : '?';
            narrow[n] = 0;
            fprintf(stderr, " [%u]=\"%s\"", i, narrow);
        } else {
            fprintf(stderr, " [%u]=0x%llx", i, (unsigned long long)parameters[i]);
        }
    }
    fputc('\n', stderr);
    if (!response) return NT_STATUS_ACCESS_VIOLATION;
    /* STATUS_SERVICE_NOTIFICATION carries a MessageBox: text, caption and MB_* type. Show it and map
     * the IDxxx answer to the HARDERROR_RESPONSE values. */
    if (error_status == 0x50000018u && parameters && parameter_count >= 3 && (unicode_mask & 3) == 3) {
        char text[2048], caption[256];
        for (int which = 0; which < 2; ++which) {
            u8 unicode[16] = {0};
            struct iovec local = { unicode, 16 }, remote = { (void *)(uintptr_t)parameters[which], 16 };
            char *out = which ? caption : text;
            size_t size = which ? sizeof(caption) : sizeof(text);
            out[0] = 0;
            if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == 16) {
                u64 buffer;
                memcpy(&buffer, unicode + 8, 8);
                native_safe_narrow(buffer, out, size);
                u16 length;
                memcpy(&length, unicode, 2);
                if ((size_t)length / 2 < size) out[length / 2] = 0;
            }
        }
        int chosen = beer_message_box_dialog(caption, text, (unsigned)parameters[2]);
        if (chosen >= 0) {
            static const u32 response_for_id[12] = { 0, 6, 3, 2, 7, 4, 8, 5, 0, 0, 9, 10 };
            *response = chosen < 12 ? response_for_id[chosen] : 6;
            return NT_STATUS_SUCCESS;
        }
    }
    switch (response_option) {
    case 0: *response = 4; break;   /* OptionAbortRetryIgnore -> ResponseIgnore */
    case 1: case 2: case 7: *response = 6; break;   /* Ok, OkCancel, OkNoWait -> ResponseOk */
    case 3: case 8: *response = 3; break;           /* RetryCancel, CancelTryContinue -> ResponseCancel */
    case 4: case 5: *response = 5; break;           /* YesNo, YesNoCancel -> ResponseNo */
    case 6: return NT_STATUS_PRIVILEGE_NOT_HELD;    /* OptionShutdownSystem */
    default: return NT_STATUS_INVALID_PARAMETER;
    }
    return NT_STATUS_SUCCESS;
}

/* NtOpenSection: the \KnownDlls object directory holds image sections for system DLLs. Beer's own
 * system modules are the only system DLLs in this process, so exactly those names are present. */
static u64 __attribute__((ms_abi))
impl_NtOpenSection(u64 *section_handle, u32 desired_access, const void *object_attributes)
{
    if (!section_handle || !object_attributes) return NT_STATUS_ACCESS_VIOLATION;
    *section_handle = 0;
    u16 path[512];
    if (!nt_object_path((const u8 *)object_attributes, path, sizeof(path) / sizeof(*path)))
        return NT_STATUS_INVALID_PARAMETER;
    static const char prefix[] = "\\KnownDlls\\";
    char name[128];
    size_t i = 0;
    for (; prefix[i]; ++i) {
        u16 ch = path[i];
        if (ch >= 'a' && ch <= 'z') ch = (u16)(ch - 32);
        char want = prefix[i] >= 'a' && prefix[i] <= 'z' ? (char)(prefix[i] - 32) : prefix[i];
        if (ch != (u8)want) goto not_found;
    }
    size_t n = 0;
    for (; path[i] && n + 1 < sizeof(name); ++i, ++n) {
        if (path[i] > 0x7f || path[i] == '\\') goto not_found;
        name[n] = (char)path[i];
    }
    name[n] = 0;
    {
        u64 file = synthetic_system_module_file(name);
        if (!file || file == INVALID_HANDLE_VALUE64) goto not_found;
        u64 status = impl_NtCreateSection(section_handle, desired_access, NULL, NULL,
                                          2 /* PAGE_READONLY */, 0x1000000 /* SEC_IMAGE */, file);
        beer_NtClose(file);
        return status;
    }
not_found:
    if (getenv("BEER_NT_SECTION_DIAGNOSTICS")) {
        char narrow[512];
        size_t k = 0;
        for (; path[k] && k + 1 < sizeof(narrow); ++k) narrow[k] = path[k] < 0x80 ? (char)path[k] : '?';
        narrow[k] = 0;
        fprintf(stderr, "[NTSECTION] open %s -> STATUS_OBJECT_NAME_NOT_FOUND\n", narrow);
    }
    return NT_STATUS_OBJECT_NAME_NOT_FOUND;
}

/* NtReadVirtualMemory / NtWriteVirtualMemory for the current process. The copy goes through
 * process_vm_readv/process_vm_writev, so an inaccessible range fails the way the native copy does
 * (STATUS_PARTIAL_COPY with the transferred byte count) and never faults the caller. */
#define NT_STATUS_PARTIAL_COPY 0x8000000Du

static u64 native_copy_virtual_memory(u64 process, u64 remote_address, u64 local_address, u64 size,
                                      u64 *transferred, int write)
{
    if (transferred) *transferred = 0;
    if (!native_is_current_process(process)) return NT_STATUS_INVALID_HANDLE;
    if (!size) return NT_STATUS_SUCCESS;
    if (remote_address + size < remote_address || remote_address + size > 0x00007FFFFFFF0000ull ||
        local_address + size < local_address || local_address + size > 0x00007FFFFFFF0000ull)
        return NT_STATUS_ACCESS_VIOLATION;
    struct iovec local = { (void *)(uintptr_t)local_address, size };
    struct iovec remote = { (void *)(uintptr_t)remote_address, size };
    ssize_t done = write ? process_vm_writev(getpid(), &local, 1, &remote, 1, 0)
                         : process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (done < 0) done = 0;
    if (transferred) *transferred = (u64)done;
    return (u64)done == size ? NT_STATUS_SUCCESS : NT_STATUS_PARTIAL_COPY;
}

static u64 __attribute__((ms_abi))
impl_NtReadVirtualMemory(u64 process, u64 base_address, void *buffer, u64 size, u64 *bytes_read)
{
    return native_copy_virtual_memory(process, base_address, (u64)(uintptr_t)buffer, size, bytes_read, 0);
}

static u64 __attribute__((ms_abi))
impl_NtWriteVirtualMemory(u64 process, u64 base_address, const void *buffer, u64 size, u64 *bytes_written)
{
    return native_copy_virtual_memory(process, base_address, (u64)(uintptr_t)buffer, size, bytes_written, 1);
}

/* ---- shlwapi PathRemoveFileSpec{A,W}: remove the trailing file name and its backslash, keeping a root
 * ("C:\", "\") intact. Returns TRUE when something was removed. ---- */
#define PATH_REMOVE_FILE_SPEC(name, type)                                                       \
static u64 __attribute__((ms_abi)) name(type *path)                                             \
{                                                                                               \
    if (!path || !path[0]) return 0;                                                            \
    size_t length = 0;                                                                          \
    while (path[length]) ++length;                                                              \
    size_t root = 0;                                                                            \
    if (length >= 2 && path[1] == ':') root = 2;                                                \
    if (length > root && path[root] == '\\') ++root;                                            \
    size_t slash = (size_t)-1;                                                                  \
    for (size_t i = root; i < length; ++i) if (path[i] == '\\') slash = i;                      \
    if (slash == (size_t)-1) {                                                                  \
        if (length == root) return 0;          /* already a root */                             \
        path[root] = 0;                        /* "C:\file" -> "C:\", "file" -> "" */           \
        return 1;                                                                               \
    }                                                                                           \
    path[slash] = 0;                                                                            \
    return 1;                                                                                   \
}
PATH_REMOVE_FILE_SPEC(impl_PathRemoveFileSpecW, u16)
PATH_REMOVE_FILE_SPEC(impl_PathRemoveFileSpecA, char)

/* shlwapi PathFindFileName{A,W}: return a pointer into the caller-owned path,
 * immediately after its last DOS separator. A trailing separator returns the
 * terminating NUL; a path without a separator returns the original pointer. */
#define PATH_FIND_FILE_NAME(name, type)                                                        \
static u64 __attribute__((ms_abi)) name(const type *path)                                      \
{                                                                                               \
    if (!path) return 0;                                                                         \
    const type *base = path;                                                                     \
    for (const type *cursor = path; *cursor; ++cursor)                                          \
        if (*cursor == '\\' || *cursor == '/') base = cursor + 1;                              \
    return (u64)(uintptr_t)base;                                                                 \
}
PATH_FIND_FILE_NAME(impl_PathFindFileNameW, u16)
PATH_FIND_FILE_NAME(impl_PathFindFileNameA, char)


/* ---- String-table resources (RT_STRING = 6). String id N lives in block N/16 + 1 as entry N%16; a
 * block is 16 consecutive { u16 length; u16 text[length]; } records. ---- */
static const u16 *native_string_resource(u64 module, u32 id, u32 *length)
{
    u64 resource = beer_resource_find(module ? module : (u64)(uintptr_t)g_img, (u64)(id / 16 + 1), 6, 0);
    u32 size = 0;
    const u8 *data = resource ? beer_resource_data(module ? module : (u64)(uintptr_t)g_img, resource, &size) : NULL;
    const u8 *end = data ? data + size : NULL;
    for (u32 entry = 0; data && data + 2 <= end; ++entry) {
        u16 count = *(const u16 *)data;
        if (data + 2 + (size_t)count * 2 > end) return NULL;
        if (entry == id % 16) { *length = count; return (const u16 *)(data + 2); }
        data += 2 + (size_t)count * 2;
    }
    return NULL;
}

static u64 __attribute__((ms_abi)) impl_LoadStringW(u64 module, u32 id, u16 *buffer, s32 capacity)
{
    if (!buffer) { g_last_error = 87; return 0; }
    u32 length = 0;
    const u16 *text = native_string_resource(module, id, &length);
    if (!text || !length) {
        if (capacity > 0) buffer[0] = 0;
        g_last_error = 1814;                    /* ERROR_RESOURCE_NAME_NOT_FOUND */
        return 0;
    }
    if (capacity == 0) {                        /* read-only pointer to the resource text */
        *(const u16 **)buffer = text;
        return length;
    }
    u32 copy = length < (u32)capacity - 1 ? length : (u32)capacity - 1;
    memcpy(buffer, text, copy * 2);
    buffer[copy] = 0;
    return copy;
}

/* ---- comctl32 TaskDialogIndirect (ordinal 345): shown with beer_message_dialog (answered with the
 * default button when no display is available). TASKDIALOGCONFIG is declared
 * with 1-byte packing: hInstance@0x0c pszWindowTitle@0x1c pszMainInstruction@0x2c pszContent@0x34.
 * MAKEINTRESOURCE strings are looked up in hInstance's string table. ---- */
static void task_dialog_text(const u8 *config, size_t offset, char *out, size_t size)
{
    u64 value;
    memcpy(&value, config + offset, sizeof(value));
    if (!value) { out[0] = 0; return; }
    if (value < 0x10000) {                      /* MAKEINTRESOURCE string id in hInstance (config+0x10) */
        u32 length = 0;
        u64 instance;
        memcpy(&instance, config + 0x0c, sizeof(instance));
        const u16 *text = native_string_resource(instance, (u32)value, &length);
        size_t n = 0;
        for (; text && n < length && n + 1 < size; ++n) out[n] = text[n] < 0x80 ? (char)text[n] : '?';
        out[n] = 0;
        if (!text) snprintf(out, size, "#%llu", (unsigned long long)value);
        return;
    }
    native_safe_narrow(value, out, size);
}

static u64 __attribute__((ms_abi))
impl_TaskDialogIndirect(const u8 *config, s32 *button, s32 *radio_button, u32 *verification_checked)
{
    if (!config || *(const u32 *)config < 0x60) return 0x80070057u;   /* E_INVALIDARG */
    char title[256], instruction[1024], content[2048];
    task_dialog_text(config, 0x1c, title, sizeof(title));
    task_dialog_text(config, 0x2c, instruction, sizeof(instruction));
    task_dialog_text(config, 0x34, content, sizeof(content));
    touch_trace_disarm();
    fprintf(stderr, "[TASKDIALOG] \"%s\": %s%s%s\n", title, instruction, content[0] ? " | " : "", content);
    if (getenv("BEER_TASKDIALOG_RAW"))
        for (int i = 0; i < 12; ++i)
            fprintf(stderr, "[TASKDIALOG]   +0x%02x = 0x%llx\n", i * 8, (unsigned long long)*(const u64 *)(config + i * 8));
    beer_log_guest_stack("TASKDIALOG");
    /* Buttons: custom TASKDIALOG_BUTTON { int id; PCWSTR text; } (packed, 12 bytes) from cButtons@0x3c
     * and pButtons@0x40, then the common buttons from dwCommonButtons@0x18. */
    int ids[8];
    const char *labels[8];
    static char custom_labels[8][64];
    int count = 0, cancel = -1;
    u32 custom_count, common, flags;
    u64 custom;
    s32 default_id;
    memcpy(&custom_count, config + 0x3c, 4);
    memcpy(&custom, config + 0x40, 8);
    memcpy(&common, config + 0x18, 4);
    memcpy(&flags, config + 0x14, 4);
    memcpy(&default_id, config + 0x48, 4);
    for (u32 i = 0; custom && i < custom_count && count < 8; ++i) {
        u8 entry[12];
        struct iovec local = { entry, 12 }, remote = { (void *)(uintptr_t)(custom + i * 12), 12 };
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != 12) break;
        u64 text_address;
        memcpy(&ids[count], entry, 4);
        memcpy(&text_address, entry + 4, 8);
        native_safe_narrow(text_address, custom_labels[count], sizeof(custom_labels[count]));
        labels[count] = custom_labels[count];
        ++count;
    }
    static const struct { u32 flag; int id; const char *label; } common_buttons[] = {
        { 0x01, 1, "OK" }, { 0x02, 6, "Yes" }, { 0x04, 7, "No" },
        { 0x10, 4, "Retry" }, { 0x08, 2, "Cancel" }, { 0x20, 8, "Close" },
    };
    for (size_t i = 0; i < sizeof(common_buttons) / sizeof(*common_buttons) && count < 8; ++i)
        if (common & common_buttons[i].flag) {
            if (common_buttons[i].id == 2) cancel = count;
            ids[count] = common_buttons[i].id;
            labels[count++] = common_buttons[i].label;
        }
    if (!count) { ids[count] = 1; labels[count++] = "OK"; }
    if (cancel < 0 && (flags & 0x8)) cancel = count - 1;   /* TDF_ALLOW_DIALOG_CANCELLATION */
    int default_index = 0;
    for (int i = 0; i < count; ++i) if (ids[i] == default_id) default_index = i;
    static char body[3200];
    snprintf(body, sizeof(body), "%s%s%s", instruction, instruction[0] && content[0] ? "\n\n" : "", content);
    int chosen = beer_message_dialog(title, body, ids, labels, count, default_index, cancel);
    if (button) *button = chosen >= 0 ? chosen : ids[default_index];
    if (radio_button) *radio_button = 0;
    if (verification_checked) *verification_checked = 0;
    return 0;                               /* S_OK */
}

/* InitCommonControlsEx: Beer's controls need no class registration. */
static u64 __attribute__((ms_abi)) impl_InitCommonControlsEx(const void *init) { return init ? 1 : 0; }

/* ---- WinRT strings (HSTRING), first-party. NULL is the empty string. A reference string
 * (WindowsCreateStringReference) lives in the caller's 24-byte HSTRING_HEADER and points at the
 * caller's NUL-terminated buffer; WindowsCreateString/Duplicate allocate a reference-counted copy. ---- */
typedef struct {
    u32 flags;                  /* 1 = reference string in a caller HSTRING_HEADER */
    u32 length;                 /* UTF-16 code units, excluding the terminator */
    _Atomic(u32) references;    /* heap strings only */
    u32 reserved;
    const u16 *buffer;          /* offset 16: the native HSTRING_HEADER layout, which callers may build inline */
} BeerHString;
_Static_assert(sizeof(BeerHString) <= 24, "HSTRING_HEADER is 24 bytes on x64");

#define BEER_E_INVALIDARG 0x80070057u
#define BEER_E_OUTOFMEMORY 0x8007000Eu

static u64 hstring_new(const u16 *source, u32 length, BeerHString **out)
{
    BeerHString *string = malloc(sizeof(*string) + ((size_t)length + 1) * 2);
    if (!string) return BEER_E_OUTOFMEMORY;
    u16 *text = (u16 *)(string + 1);
    if (length) memcpy(text, source, (size_t)length * 2);
    text[length] = 0;
    string->flags = 0;
    string->length = length;
    string->buffer = text;
    atomic_store(&string->references, 1);
    *out = string;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsCreateString(const u16 *source, u32 length, BeerHString **out)
{
    if (!out || (!source && length)) return BEER_E_INVALIDARG;
    *out = NULL;
    return length ? hstring_new(source, length, out) : 0;
}

static u64 __attribute__((ms_abi))
impl_WindowsCreateStringReference(const u16 *source, u32 length, BeerHString *header, BeerHString **out)
{
    if (!out || !header || (!source && length)) return BEER_E_INVALIDARG;
    *out = NULL;
    if (!length) return 0;
    if (source[length] != 0) return BEER_E_INVALIDARG;   /* the source must be NUL-terminated at length */
    memset(header, 0, 24);
    header->flags = 1;
    header->length = length;
    header->buffer = source;
    *out = header;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsDeleteString(BeerHString *string)
{
    if (string && !(string->flags & 1) && atomic_fetch_sub(&string->references, 1) == 1) free(string);
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsDuplicateString(BeerHString *string, BeerHString **out)
{
    if (!out) return BEER_E_INVALIDARG;
    *out = NULL;
    if (!string) return 0;
    if (string->flags & 1) return hstring_new(string->buffer, string->length, out);
    atomic_fetch_add(&string->references, 1);
    *out = string;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsGetStringRawBuffer(const BeerHString *string, u32 *length)
{
    static const u16 empty[1] = { 0 };
    if (length) *length = string ? string->length : 0;
    return (u64)(uintptr_t)(string ? string->buffer : empty);
}

static u64 __attribute__((ms_abi)) impl_WindowsGetStringLen(const BeerHString *string)
{
    return string ? string->length : 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsIsStringEmpty(const BeerHString *string)
{
    return !string || string->length == 0;
}

/* The rest of api-ms-win-core-winrt-string-l1-1-0. Results that come out empty are the NULL HSTRING, as on Windows.
 * A preallocated buffer (WindowsPreallocateStringBuffer) is a heap string marked with flags bit 2 until it is
 * promoted; its text is writable and must still end in NUL when promoted. */
#define BEER_E_BOUNDS 0x8000000Bu
static const u16 *hstring_text(const BeerHString *s, u32 *len)
{
    static const u16 empty[1] = { 0 };
    *len = s ? s->length : 0;
    return s ? s->buffer : empty;
}

static u64 __attribute__((ms_abi)) impl_WindowsPreallocateStringBuffer(u32 length, u16 **chars, BeerHString **buffer)
{
    static u16 empty_buffer[1];
    if (!chars || !buffer) return 0x80004003u;
    *chars = NULL;
    *buffer = NULL;
    if (!length) { empty_buffer[0] = 0; *chars = empty_buffer; return 0; }
    BeerHString *s = malloc(sizeof(*s) + ((size_t)length + 1) * 2);
    if (!s) return BEER_E_OUTOFMEMORY;
    u16 *text = (u16 *)(s + 1);
    memset(text, 0, ((size_t)length + 1) * 2);
    s->flags = 2;
    s->length = length;
    s->buffer = text;
    atomic_store(&s->references, 1);
    *chars = text;
    *buffer = s;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsPromoteStringBuffer(BeerHString *buffer, BeerHString **out)
{
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!buffer) return 0;                              /* a zero-length preallocation */
    if (!(buffer->flags & 2) || buffer->buffer[buffer->length] != 0) return BEER_E_INVALIDARG;
    buffer->flags &= ~2u;
    *out = buffer;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsDeleteStringBuffer(BeerHString *buffer)
{
    if (!buffer) return 0;
    if (!(buffer->flags & 2)) return BEER_E_INVALIDARG;
    free(buffer);
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsCompareStringOrdinal(const BeerHString *a, const BeerHString *b, s32 *result)
{
    if (!result) return BEER_E_INVALIDARG;
    u32 la, lb;
    const u16 *ta = hstring_text(a, &la), *tb = hstring_text(b, &lb);
    const u32 n = la < lb ? la : lb;
    for (u32 i = 0; i < n; ++i)
        if (ta[i] != tb[i]) { *result = ta[i] < tb[i] ? -1 : 1; return 0; }
    *result = la == lb ? 0 : la < lb ? -1 : 1;
    return 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsConcatString(const BeerHString *a, const BeerHString *b, BeerHString **out)
{
    if (!out) return BEER_E_INVALIDARG;
    *out = NULL;
    u32 la, lb;
    const u16 *ta = hstring_text(a, &la), *tb = hstring_text(b, &lb);
    if (!la && !lb) return 0;
    if ((u64)la + lb > 0x7fffffffu) return BEER_E_OUTOFMEMORY;
    u16 *joined = malloc(((size_t)la + lb) * 2);
    if (!joined) return BEER_E_OUTOFMEMORY;
    memcpy(joined, ta, (size_t)la * 2);
    memcpy(joined + la, tb, (size_t)lb * 2);
    const u64 hr = hstring_new(joined, la + lb, out);
    free(joined);
    return hr;
}

static u64 __attribute__((ms_abi))
impl_WindowsSubstringWithSpecifiedLength(const BeerHString *s, u32 start, u32 length, BeerHString **out)
{
    if (!out) return BEER_E_INVALIDARG;
    *out = NULL;
    u32 len;
    const u16 *t = hstring_text(s, &len);
    if (start > len || length > len - start) return BEER_E_BOUNDS;
    return length ? hstring_new(t + start, length, out) : 0;
}

static u64 __attribute__((ms_abi)) impl_WindowsSubstring(const BeerHString *s, u32 start, BeerHString **out)
{
    u32 len;
    hstring_text(s, &len);
    if (!out) return BEER_E_INVALIDARG;
    if (start > len) { *out = NULL; return BEER_E_BOUNDS; }
    return impl_WindowsSubstringWithSpecifiedLength(s, start, len - start, out);
}

static u64 __attribute__((ms_abi)) impl_WindowsStringHasEmbeddedNull(const BeerHString *s, s32 *has)
{
    if (!has) return BEER_E_INVALIDARG;
    u32 len;
    const u16 *t = hstring_text(s, &len);
    *has = 0;
    for (u32 i = 0; i < len; ++i) if (!t[i]) { *has = 1; break; }
    return 0;
}

static int hstring_in_set(u16 c, const u16 *set, u32 n) { for (u32 i = 0; i < n; ++i) if (set[i] == c) return 1; return 0; }

static u64 __attribute__((ms_abi)) impl_WindowsTrimStringStart(const BeerHString *s, const BeerHString *trim, BeerHString **out)
{
    if (!out || !trim) return BEER_E_INVALIDARG;
    u32 len, tn;
    const u16 *t = hstring_text(s, &len), *set = hstring_text(trim, &tn);
    u32 start = 0;
    while (start < len && hstring_in_set(t[start], set, tn)) ++start;
    return impl_WindowsSubstringWithSpecifiedLength(s, start, len - start, out);
}

static u64 __attribute__((ms_abi)) impl_WindowsTrimStringEnd(const BeerHString *s, const BeerHString *trim, BeerHString **out)
{
    if (!out || !trim) return BEER_E_INVALIDARG;
    u32 len, tn;
    const u16 *t = hstring_text(s, &len), *set = hstring_text(trim, &tn);
    while (len && hstring_in_set(t[len - 1], set, tn)) --len;
    return impl_WindowsSubstringWithSpecifiedLength(s, 0, len, out);
}

static u64 __attribute__((ms_abi))
impl_WindowsReplaceString(const BeerHString *s, const BeerHString *find, const BeerHString *with, BeerHString **out)
{
    if (!out) return BEER_E_INVALIDARG;
    *out = NULL;
    u32 len, fn, wn;
    const u16 *t = hstring_text(s, &len), *f = hstring_text(find, &fn), *w = hstring_text(with, &wn);
    if (!fn) return BEER_E_INVALIDARG;
    size_t cap = (size_t)len + 1, used = 0;
    u16 *res = malloc(cap * 2);
    if (!res) return BEER_E_OUTOFMEMORY;
    for (u32 i = 0; i < len;) {
        if (i + fn <= len && !memcmp(t + i, f, (size_t)fn * 2)) {
            if (used + wn >= cap) { cap = (used + wn) * 2 + 1; u16 *g = realloc(res, cap * 2); if (!g) { free(res); return BEER_E_OUTOFMEMORY; } res = g; }
            memcpy(res + used, w, (size_t)wn * 2); used += wn; i += fn;
        } else {
            if (used + 1 >= cap) { cap = cap * 2 + 1; u16 *g = realloc(res, cap * 2); if (!g) { free(res); return BEER_E_OUTOFMEMORY; } res = g; }
            res[used++] = t[i++];
        }
    }
    const u64 hr = used ? hstring_new(res, (u32)used, out) : 0;
    free(res);
    return hr;
}

/* ---- Windows.Gaming.UI.GameBar (IGameBarStatics), first-party. Beer has no Game Bar overlay, so it is
 * never visible and never redirects input; its change events can be registered but never fire, exactly
 * what a never-opened Game Bar reports. The statics object is a process-lifetime singleton. ---- */
typedef struct { const void *const *vtable; } BeerWinRtObject;

static const u8 g_iid_iunknown[16]     = { 0,0,0,0, 0,0, 0,0, 0xC0,0,0,0,0,0,0,0x46 };
static const u8 g_iid_iinspectable[16] = { 0xE0,0xE2,0x86,0xAF, 0x2D,0xB1, 0x6A,0x4C, 0x9C,0x5A,0xD7,0xAA,0x65,0x10,0x1E,0x90 };
static const u8 g_iid_iagile[16]       = { 0x94,0x2B,0xEA,0x94, 0xCC,0xE9, 0xE0,0x49, 0xC0,0xFF,0xEE,0x64,0xCA,0x8F,0x5B,0x90 };
static const u8 g_iid_game_bar_statics[16] = { 0x92,0xA2,0xB9,0x1D, 0x78,0xCC, 0x73,0x41, 0xBE,0x45,0xB6,0x1E,0x67,0x28,0x3E,0xA7 };
static _Atomic(s64) g_winrt_event_token = 1;

static u64 __attribute__((ms_abi)) game_bar_query_interface(BeerWinRtObject *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;               /* E_POINTER */
    *out = NULL;
    if (!iid) return 0x80070057u;
    if (memcmp(iid, g_iid_iunknown, 16) && memcmp(iid, g_iid_iinspectable, 16) &&
        memcmp(iid, g_iid_iagile, 16) && memcmp(iid, g_iid_game_bar_statics, 16))
        return 0x80004002u;                     /* E_NOINTERFACE */
    *out = self;
    return 0;
}
static u64 __attribute__((ms_abi)) game_bar_add_ref(BeerWinRtObject *self) { (void)self; return 2; }
static u64 __attribute__((ms_abi)) game_bar_release(BeerWinRtObject *self) { (void)self; return 1; }
static u64 __attribute__((ms_abi)) game_bar_get_iids(BeerWinRtObject *self, u32 *count, void **iids)
{
    (void)self;
    if (!count || !iids) return 0x80004003u;
    *count = 0;                                 /* no additional interfaces beyond IGameBarStatics' own */
    *iids = NULL;
    return 0;
}
static u64 __attribute__((ms_abi)) game_bar_get_runtime_class_name(BeerWinRtObject *self, BeerHString **name)
{
    (void)self;
    static const u16 class_name[] = { 'W','i','n','d','o','w','s','.','G','a','m','i','n','g','.',
                                      'U','I','.','G','a','m','e','B','a','r' };
    if (!name) return 0x80004003u;
    return impl_WindowsCreateString(class_name, (u32)(sizeof(class_name) / 2), name);
}
static u64 __attribute__((ms_abi)) game_bar_get_trust_level(BeerWinRtObject *self, u32 *level)
{
    (void)self;
    if (!level) return 0x80004003u;
    *level = 0;                                 /* BaseTrust */
    return 0;
}
static u64 __attribute__((ms_abi)) game_bar_add_event(BeerWinRtObject *self, void *handler, s64 *token)
{
    (void)self;
    if (!handler || !token) return 0x80004003u;
    *token = atomic_fetch_add(&g_winrt_event_token, 1);
    return 0;
}
static u64 __attribute__((ms_abi)) game_bar_remove_event(BeerWinRtObject *self, s64 token)
{
    (void)self; (void)token;
    return 0;
}
static u64 __attribute__((ms_abi)) game_bar_get_false(BeerWinRtObject *self, u8 *value)
{
    (void)self;
    if (!value) return 0x80004003u;
    *value = 0;
    return 0;
}
/* IUnknown, IInspectable, then IGameBarStatics: add_/remove_VisibilityChanged,
 * add_/remove_IsInputRedirectedChanged, get_Visible, get_IsInputRedirected. */
static const void *const g_game_bar_statics_vtable[] = {
    (const void *)game_bar_query_interface, (const void *)game_bar_add_ref, (const void *)game_bar_release,
    (const void *)game_bar_get_iids, (const void *)game_bar_get_runtime_class_name,
    (const void *)game_bar_get_trust_level,
    (const void *)game_bar_add_event, (const void *)game_bar_remove_event,
    (const void *)game_bar_add_event, (const void *)game_bar_remove_event,
    (const void *)game_bar_get_false, (const void *)game_bar_get_false,
};
static BeerWinRtObject g_game_bar_statics = { g_game_bar_statics_vtable };

/* ---- Windows.Networking.Connectivity.NetworkInformation (INetworkInformationStatics {5074f851-950d-4165-9c15-
 * 365619481eea}): GetConnectionProfiles, GetInternetConnectionProfile, GetLanIdentifiers, GetHostNames,
 * GetProxyConfigurationAsync, GetSortedEndpointPairs, add_/remove_NetworkStatusChanged. The status-changed event
 * registers and never fires (Beer reports no connectivity changes). The queries are not provided yet: each says
 * so and returns E_NOTIMPL. ---- */
static const u8 g_iid_network_information_statics[16] = { 0x51,0xf8,0x74,0x50, 0x0d,0x95, 0x65,0x41, 0x9c,0x15,0x36,0x56,0x19,0x48,0x1e,0xea };
static u64 __attribute__((ms_abi)) netinfo_query_interface(BeerWinRtObject *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid) return 0x80070057u;
    if (memcmp(iid, g_iid_iunknown, 16) && memcmp(iid, g_iid_iinspectable, 16) &&
        memcmp(iid, g_iid_iagile, 16) && memcmp(iid, g_iid_network_information_statics, 16))
        return 0x80004002u;
    *out = self;
    return 0;
}
static u64 __attribute__((ms_abi)) netinfo_get_runtime_class_name(BeerWinRtObject *self, BeerHString **name)
{
    (void)self;
    static const char text[] = "Windows.Networking.Connectivity.NetworkInformation";
    u16 wide[sizeof(text)];
    for (size_t i = 0; i < sizeof(text); i++) wide[i] = (u16)text[i];
    if (!name) return 0x80004003u;
    return impl_WindowsCreateString(wide, (u32)(sizeof(text) - 1), name);
}
#define NETINFO_UNPROVIDED(n, what) \
    static u64 __attribute__((ms_abi)) netinfo_##n(BeerWinRtObject *self, void *out) \
    { (void)self; if (out) *(void **)out = NULL; \
      fprintf(stderr, "[WINRT] NetworkInformation." what " is not provided (E_NOTIMPL)\n"); return 0x80004001u; }
NETINFO_UNPROVIDED(profiles, "GetConnectionProfiles")
NETINFO_UNPROVIDED(internet_profile, "GetInternetConnectionProfile")
NETINFO_UNPROVIDED(lan_ids, "GetLanIdentifiers")
NETINFO_UNPROVIDED(host_names, "GetHostNames")
NETINFO_UNPROVIDED(proxy_config, "GetProxyConfigurationAsync")
NETINFO_UNPROVIDED(endpoint_pairs, "GetSortedEndpointPairs")
static const void *const g_netinfo_statics_vtable[] = {
    (const void *)netinfo_query_interface, (const void *)game_bar_add_ref, (const void *)game_bar_release,
    (const void *)game_bar_get_iids, (const void *)netinfo_get_runtime_class_name, (const void *)game_bar_get_trust_level,
    (const void *)netinfo_profiles, (const void *)netinfo_internet_profile, (const void *)netinfo_lan_ids,
    (const void *)netinfo_host_names, (const void *)netinfo_proxy_config, (const void *)netinfo_endpoint_pairs,
    (const void *)game_bar_add_event, (const void *)game_bar_remove_event,
};
static BeerWinRtObject g_netinfo_statics = { g_netinfo_statics_vtable };

/* ---- Windows.Gaming.Input controller classes (Gamepad, RacingWheel, ArcadeStick, FlightStick, RawGameController),
 * first-party. Every Windows 10+ system has these classes; C++/WinRT throws (uncaught, FH6) when activation fails.
 * Beer reports no Windows.Gaming.Input controllers: each class's collection is an empty IVectorView<T> (also IIterable<T>,
 * with an iterator that has no current item), its Added/Removed events can be registered but never fire, and
 * FromGameController finds no match (NULL, S_OK). Games keep reading pads through XInput/DirectInput/GameInput.
 * Parameterized IIDs are the WinRT pinterface SHA-1 IIDs (checked against Wine's windows.gaming.input.dll). ---- */
static const u8 g_iid_gi_iactivationfactory[16] = { 0x35,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46 };
typedef struct {
    const char *name;               /* runtime class name */
    u8 statics[16], statics2[16];   /* statics2 all-zero: the class has none (FromGameController is in statics) */
    u8 vector_view[16], iterable[16], iterator[16];
    int statics_from_controller;    /* statics slot 11 is FromGameController */
} BeerGiClass;
static const BeerGiClass g_gi_classes[] = {
    { "Windows.Gaming.Input.Gamepad",
      { 0x29,0xe5,0xbc,0x8b,0x9c,0xd4,0xe9,0x39,0x95,0x60,0xe4,0x7d,0xde,0x96,0xb7,0xc8 },
      { 0xc5,0x6d,0x67,0x42,0x56,0x08,0xc4,0x47,0x92,0x13,0xb3,0x95,0x50,0x4c,0x3a,0x3c },
      { 0x69,0xbb,0x97,0xeb,0xc9,0x09,0x99,0x5a,0x86,0xb2,0x3e,0x36,0x08,0x52,0x84,0xd4 },
      { 0xa0,0x2b,0x13,0x47,0x17,0x6b,0xd2,0x5c,0xa8,0xbd,0xb5,0xd3,0x44,0x3c,0xcb,0x13 },
      { 0xe8,0x37,0x67,0x24,0xbc,0x12,0x64,0x5c,0xaf,0x52,0x06,0xdb,0x4b,0x13,0xfa,0x2f }, 0 },
    { "Windows.Gaming.Input.RacingWheel",
      { 0xd5,0x2c,0xc1,0x3a,0x1b,0x58,0x36,0x49,0x9f,0x94,0x69,0xf1,0xe6,0x51,0x4c,0x7d },
      { 0xaa,0xbc,0x66,0xe6,0xfd,0xed,0x23,0x43,0xa9,0xf6,0x3c,0x38,0x40,0x48,0xd1,0xed },
      { 0xb2,0x93,0x39,0x15,0x52,0x60,0x59,0x59,0x91,0xec,0x90,0x0c,0x53,0xfe,0xf1,0x20 },
      { 0x30,0x38,0x7c,0x9a,0x87,0x9a,0x87,0x52,0xa1,0xe2,0x8a,0x2a,0xf2,0x9c,0xf6,0x8c },
      { 0xb8,0x35,0xd7,0x23,0x36,0x4d,0x77,0x53,0xa2,0x45,0x69,0xdf,0x97,0xc9,0xfc,0xd9 }, 0 },
    { "Windows.Gaming.Input.ArcadeStick",
      { 0xc8,0xb8,0x37,0x5c,0xb1,0x37,0xd8,0x4a,0x94,0x58,0x20,0x0f,0x1a,0x30,0x01,0x8e },
      { 0x44,0xd7,0xb5,0x52,0x86,0xbb,0x5a,0x44,0xb5,0x9c,0x59,0x6f,0x0e,0x2a,0x49,0xdf },
      { 0x75,0xce,0xca,0xbe,0xcd,0xd0,0x9c,0x5a,0x84,0x5f,0x72,0xf0,0x85,0x50,0x3c,0xdf },
      { 0x57,0xf4,0x76,0x93,0xa5,0x2d,0x4a,0x54,0xa4,0x09,0xc6,0x36,0xf5,0xd8,0x1c,0x35 },
      { 0xaf,0x29,0x06,0xd3,0x9d,0xcc,0xe1,0x52,0x8b,0x1f,0x0f,0xfa,0x96,0x29,0xaf,0xee }, 0 },
    { "Windows.Gaming.Input.FlightStick",
      { 0x4a,0x92,0x14,0x55,0xcc,0xfe,0x5e,0x43,0x83,0xdc,0x5c,0xec,0x8a,0x18,0xa5,0x20 },
      { 0 },
      { 0x7e,0x06,0x9d,0x8b,0xf5,0xb6,0x2f,0x59,0xa9,0x0a,0xd7,0x2c,0x3d,0x98,0xd4,0xda },
      { 0x75,0xc1,0x7f,0x3b,0xbe,0xbe,0xef,0x52,0xa3,0xe9,0xdd,0xa7,0x5e,0xa1,0xac,0xfc },
      { 0x19,0x19,0xfa,0xf5,0x18,0x3f,0x60,0x55,0xbb,0x13,0xcf,0x70,0x18,0xac,0x41,0xd5 }, 1 },
    { "Windows.Gaming.Input.RawGameController",
      { 0x92,0x07,0x8d,0xeb,0x5a,0xe9,0x19,0x4b,0xaf,0xc7,0x0a,0x59,0xf8,0xbf,0x75,0x9e },
      { 0 },
      { 0x22,0xc3,0x9c,0x77,0xc0,0x40,0xc1,0x55,0x8d,0xc5,0xcc,0x6e,0x3a,0xfe,0x02,0xcf },
      { 0xcc,0x08,0x2f,0x8f,0xf4,0xf4,0x39,0x55,0x93,0x57,0x1f,0x07,0x33,0x4d,0x38,0x1f },
      { 0xdc,0x88,0xcc,0x51,0xfb,0x66,0xea,0x55,0x9a,0x1b,0xaa,0xdc,0xd7,0x1c,0xc0,0x8e }, 1 },
};
#define BEER_GI_CLASS_COUNT (sizeof(g_gi_classes) / sizeof(g_gi_classes[0]))
enum { GI_STATICS, GI_STATICS2, GI_FACTORY, GI_VIEW, GI_ITERABLE, GI_ITERATOR, GI_KINDS };
/* One process-lifetime object per (class, interface): a vtable pointer and the class. */
typedef struct { const void *const *vtable; const BeerGiClass *cls; int kind; } BeerGiObject;
static BeerGiObject g_gi_objects[BEER_GI_CLASS_COUNT][GI_KINDS];

static int gi_iid_is_zero(const u8 *iid) { for (int i = 0; i < 16; ++i) if (iid[i]) return 0; return 1; }
static u64 __attribute__((ms_abi)) gi_query_interface(BeerGiObject *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid) return 0x80070057u;
    const BeerGiClass *c = self->cls;
    BeerGiObject *row = g_gi_objects[c - g_gi_classes];
    BeerGiObject *target = NULL;
    if (!memcmp(iid, g_iid_iunknown, 16) || !memcmp(iid, g_iid_iinspectable, 16) || !memcmp(iid, g_iid_iagile, 16))
        target = self;
    else if (self->kind <= GI_FACTORY) {      /* the activation factory object answers for every statics interface */
        if (!memcmp(iid, c->statics, 16)) target = &row[GI_STATICS];
        else if (!gi_iid_is_zero(c->statics2) && !memcmp(iid, c->statics2, 16)) target = &row[GI_STATICS2];
        else if (!memcmp(iid, g_iid_gi_iactivationfactory, 16)) target = &row[GI_FACTORY];
    } else if (self->kind <= GI_ITERABLE) {   /* the empty collection: IVectorView<T> and IIterable<T> */
        if (!memcmp(iid, c->vector_view, 16)) target = &row[GI_VIEW];
        else if (!memcmp(iid, c->iterable, 16)) target = &row[GI_ITERABLE];
    } else if (!memcmp(iid, c->iterator, 16)) target = self;
    if (!target) return 0x80004002u;
    *out = target;
    return 0;
}
static u64 __attribute__((ms_abi)) gi_add_ref(BeerGiObject *self) { (void)self; return 2; }
static u64 __attribute__((ms_abi)) gi_release(BeerGiObject *self) { (void)self; return 1; }
static u64 __attribute__((ms_abi)) gi_get_iids(BeerGiObject *self, u32 *count, void **iids)
{
    (void)self;
    if (!count || !iids) return 0x80004003u;
    *count = 0;
    *iids = NULL;
    return 0;
}
static u64 __attribute__((ms_abi)) gi_get_runtime_class_name(BeerGiObject *self, BeerHString **name)
{
    if (!name) return 0x80004003u;
    u16 text[64];
    u32 n = 0;
    for (const char *s = self->cls->name; *s && n < 63; ++s) text[n++] = (u8)*s;
    return impl_WindowsCreateString(text, n, name);
}
static u64 __attribute__((ms_abi)) gi_get_trust_level(BeerGiObject *self, u32 *level)
{
    (void)self;
    if (!level) return 0x80004003u;
    *level = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) gi_add_event(BeerGiObject *self, void *handler, s64 *token)
{
    (void)self;
    if (!handler || !token) return 0x80004003u;
    *token = atomic_fetch_add(&g_winrt_event_token, 1);
    return 0;
}
static u64 __attribute__((ms_abi)) gi_remove_event(BeerGiObject *self, s64 token) { (void)self; (void)token; return 0; }
static u64 __attribute__((ms_abi)) gi_get_collection(BeerGiObject *self, void **out)
{
    if (!out) return 0x80004003u;
    *out = &g_gi_objects[self->cls - g_gi_classes][GI_VIEW];
    return 0;
}
static u64 __attribute__((ms_abi)) gi_from_controller(BeerGiObject *self, void *controller, void **out)
{
    (void)self; (void)controller;
    if (!out) return 0x80004003u;
    *out = NULL;                                  /* no Windows.Gaming.Input controller matches */
    return 0;
}
static u64 __attribute__((ms_abi)) gi_activate_instance(BeerGiObject *self, void **out)
{
    (void)self;
    if (out) *out = NULL;
    return 0x80004001u;                           /* E_NOTIMPL: controller classes are not activatable */
}
/* IVectorView<T>: GetAt, get_Size, IndexOf, GetMany. */
static u64 __attribute__((ms_abi)) gi_view_get_at(BeerGiObject *self, u32 index, void **item)
{
    (void)self; (void)index;
    if (item) *item = NULL;
    return 0x8000000Bu;                           /* E_BOUNDS */
}
static u64 __attribute__((ms_abi)) gi_view_get_size(BeerGiObject *self, u32 *size)
{
    (void)self;
    if (!size) return 0x80004003u;
    *size = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) gi_view_index_of(BeerGiObject *self, void *item, u32 *index, u8 *found)
{
    (void)self; (void)item;
    if (!index || !found) return 0x80004003u;
    *index = 0;
    *found = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) gi_view_get_many(BeerGiObject *self, u32 start, u32 capacity, void **items, u32 *actual)
{
    (void)self; (void)capacity; (void)items;
    if (!actual) return 0x80004003u;
    *actual = 0;
    return start ? 0x8000000Bu : 0;
}
/* IIterable<T>::First */
static u64 __attribute__((ms_abi)) gi_iterable_first(BeerGiObject *self, void **out)
{
    if (!out) return 0x80004003u;
    *out = &g_gi_objects[self->cls - g_gi_classes][GI_ITERATOR];
    return 0;
}
/* IIterator<T>: get_Current, get_HasCurrent, MoveNext, GetMany. */
static u64 __attribute__((ms_abi)) gi_iterator_get_current(BeerGiObject *self, void **item)
{
    (void)self;
    if (item) *item = NULL;
    return 0x8000000Bu;                           /* E_BOUNDS: no current item */
}
static u64 __attribute__((ms_abi)) gi_iterator_has_current(BeerGiObject *self, u8 *has)
{
    (void)self;
    if (!has) return 0x80004003u;
    *has = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) gi_iterator_get_many(BeerGiObject *self, u32 capacity, void **items, u32 *actual)
{
    (void)self; (void)capacity; (void)items;
    if (!actual) return 0x80004003u;
    *actual = 0;
    return 0;
}
#define GI_INSPECTABLE (const void *)gi_query_interface, (const void *)gi_add_ref, (const void *)gi_release, \
    (const void *)gi_get_iids, (const void *)gi_get_runtime_class_name, (const void *)gi_get_trust_level
/* I<Class>Statics: add_/remove_<Class>Added, add_/remove_<Class>Removed, get_<Class>s, [FromGameController]. */
static const void *const g_gi_statics_vtable[] = {
    GI_INSPECTABLE, (const void *)gi_add_event, (const void *)gi_remove_event, (const void *)gi_add_event,
    (const void *)gi_remove_event, (const void *)gi_get_collection, (const void *)gi_from_controller,
};
static const void *const g_gi_statics2_vtable[] = { GI_INSPECTABLE, (const void *)gi_from_controller };
static const void *const g_gi_factory_vtable[] = { GI_INSPECTABLE, (const void *)gi_activate_instance };
static const void *const g_gi_view_vtable[] = {
    GI_INSPECTABLE, (const void *)gi_view_get_at, (const void *)gi_view_get_size, (const void *)gi_view_index_of,
    (const void *)gi_view_get_many,
};
static const void *const g_gi_iterable_vtable[] = { GI_INSPECTABLE, (const void *)gi_iterable_first };
static const void *const g_gi_iterator_vtable[] = {
    GI_INSPECTABLE, (const void *)gi_iterator_get_current, (const void *)gi_iterator_has_current,
    (const void *)gi_iterator_has_current /* MoveNext: FALSE */, (const void *)gi_iterator_get_many,
};
static pthread_once_t g_gi_once = PTHREAD_ONCE_INIT;
static void gi_init(void)
{
    static const void *const *const vtables[GI_KINDS] = {
        g_gi_statics_vtable, g_gi_statics2_vtable, g_gi_factory_vtable,
        g_gi_view_vtable, g_gi_iterable_vtable, g_gi_iterator_vtable,
    };
    for (size_t c = 0; c < BEER_GI_CLASS_COUNT; ++c)
        for (int k = 0; k < GI_KINDS; ++k)
            g_gi_objects[c][k] = (BeerGiObject){ vtables[k], &g_gi_classes[c], k };
}
/* The activation factory for a Windows.Gaming.Input controller class name, as the interface asked for; 1 when the
 * class is one of these (the result then is the QueryInterface result), 0 otherwise. */
static int gi_activation_factory(const char *name, const u8 *iid, void **factory, u64 *result)
{
    for (size_t c = 0; c < BEER_GI_CLASS_COUNT; ++c)
        if (!strcmp(name, g_gi_classes[c].name)) {
            pthread_once(&g_gi_once, gi_init);
            *result = gi_query_interface(&g_gi_objects[c][GI_FACTORY], iid, factory);
            return 1;
        }
    return 0;
}
#undef GI_INSPECTABLE

/* ---- Windows.Media.SpeechSynthesis.SpeechSynthesizer statics (IInstalledVoicesStatic), first-party. Every Windows
 * install has installed voices; C++/WinRT throws when the class is missing (FH6 asks for AllVoices at start-up).
 * Beer reports one voice, the stock en-US "Microsoft David", as DefaultVoice and as the only entry of AllVoices.
 * Constructing a SpeechSynthesizer (speech output) is not provided: ActivateInstance answers E_NOTIMPL. IIDs checked
 * against Wine's windows.media.speech.dll (the IVectorView/IIterable/IIterator ones are pinterface SHA-1 IIDs). ---- */
static const u8 g_iid_sp_voices_static[16] = { 0xcc,0x6e,0x52,0x7d,0x33,0x75,0x3f,0x4c,0x85,0xbe,0x88,0x8c,0x2b,0xae,0xeb,0xdc };
static const u8 g_iid_sp_voice[16]         = { 0xa4,0xd6,0x27,0xb1,0x91,0x12,0x04,0x46,0xaa,0x9c,0x83,0x13,0x40,0x83,0x35,0x2c };
static const u8 g_iid_sp_view[16]          = { 0xce,0x63,0x8d,0xee,0xac,0x51,0x84,0x59,0x89,0x1b,0xd2,0x32,0xfa,0x7f,0x64,0x53 };
static const u8 g_iid_sp_iterable[16]      = { 0x52,0xbb,0x33,0x3c,0x98,0xbd,0x8c,0x5c,0xad,0xee,0xee,0x8d,0xa0,0x62,0x8e,0xfc };
static const u8 g_iid_sp_iterator[16]      = { 0x27,0x0a,0xd4,0x12,0x8d,0xae,0xb0,0x5f,0x8f,0xed,0x00,0x16,0x5d,0x59,0xc6,0xab };
enum { SP_FACTORY, SP_VOICE, SP_VIEW, SP_ITERABLE, SP_ITERATOR, SP_ACTIVATION, SP_KINDS };
typedef struct { const void *const *vtable; int kind; _Atomic(u32) position; } BeerSpObject;
static BeerSpObject g_sp_objects[SP_KINDS];

static u64 __attribute__((ms_abi)) sp_query_interface(BeerSpObject *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid) return 0x80070057u;
    BeerSpObject *target = NULL;
    if (!memcmp(iid, g_iid_iunknown, 16) || !memcmp(iid, g_iid_iinspectable, 16) || !memcmp(iid, g_iid_iagile, 16))
        target = self;
    else if (self->kind == SP_FACTORY || self->kind == SP_ACTIVATION) {
        if (!memcmp(iid, g_iid_sp_voices_static, 16)) target = &g_sp_objects[SP_FACTORY];
        else if (!memcmp(iid, g_iid_gi_iactivationfactory, 16)) target = &g_sp_objects[SP_ACTIVATION];
    } else if (self->kind == SP_VOICE) {
        if (!memcmp(iid, g_iid_sp_voice, 16)) target = self;
    } else if (self->kind == SP_VIEW || self->kind == SP_ITERABLE) {
        if (!memcmp(iid, g_iid_sp_view, 16)) target = &g_sp_objects[SP_VIEW];
        else if (!memcmp(iid, g_iid_sp_iterable, 16)) target = &g_sp_objects[SP_ITERABLE];
    } else if (!memcmp(iid, g_iid_sp_iterator, 16)) target = self;
    if (!target) return 0x80004002u;
    *out = target;
    return 0;
}
static u64 __attribute__((ms_abi)) sp_add_ref(BeerSpObject *self) { (void)self; return 2; }
static u64 __attribute__((ms_abi)) sp_release(BeerSpObject *self) { (void)self; return 1; }
static u64 __attribute__((ms_abi)) sp_get_iids(BeerSpObject *self, u32 *count, void **iids)
{
    (void)self;
    if (!count || !iids) return 0x80004003u;
    *count = 0;
    *iids = NULL;
    return 0;
}
static u64 sp_string(const char *text, BeerHString **out)
{
    if (!out) return 0x80004003u;
    u16 wide[96];
    u32 n = 0;
    for (; text[n] && n < 95; ++n) wide[n] = (u8)text[n];
    return impl_WindowsCreateString(wide, n, out);
}
static u64 __attribute__((ms_abi)) sp_get_runtime_class_name(BeerSpObject *self, BeerHString **name)
{
    return sp_string(self->kind == SP_VOICE ? "Windows.Media.SpeechSynthesis.VoiceInformation"
                                            : "Windows.Media.SpeechSynthesis.SpeechSynthesizer", name);
}
static u64 __attribute__((ms_abi)) sp_get_trust_level(BeerSpObject *self, u32 *level)
{
    (void)self;
    if (!level) return 0x80004003u;
    *level = 0;
    return 0;
}
/* IInstalledVoicesStatic: get_AllVoices, get_DefaultVoice. IActivationFactory is a separate object (its slot 6 is
 * ActivateInstance): no speech synthesizer instance is provided, E_NOTIMPL, logged. */
static u64 __attribute__((ms_abi)) sp_activate_instance(BeerSpObject *self, void **out)
{
    (void)self;
    if (out) *out = NULL;
    fprintf(stderr, "[WINRT] SpeechSynthesizer instance requested -> E_NOTIMPL (no speech output)\n");
    return 0x80004001u;
}
static u64 __attribute__((ms_abi)) sp_get_all_voices(BeerSpObject *self, void **out)
{
    (void)self;
    if (!out) return 0x80004003u;
    *out = &g_sp_objects[SP_VIEW];
    return 0;
}
static u64 __attribute__((ms_abi)) sp_get_default_voice(BeerSpObject *self, void **out)
{
    (void)self;
    if (!out) return 0x80004003u;
    *out = &g_sp_objects[SP_VOICE];
    return 0;
}
/* IVoiceInformation: get_DisplayName, get_Id, get_Language, get_Description, get_Gender (VoiceGender_Male = 0). */
static u64 __attribute__((ms_abi)) sp_voice_display_name(BeerSpObject *self, BeerHString **out)
{ (void)self; return sp_string("Microsoft David", out); }
static u64 __attribute__((ms_abi)) sp_voice_id(BeerSpObject *self, BeerHString **out)
{ (void)self; return sp_string("HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Speech_OneCore\\Voices\\Tokens\\MSTTS_V110_enUS_DavidM", out); }
static u64 __attribute__((ms_abi)) sp_voice_language(BeerSpObject *self, BeerHString **out)
{ (void)self; return sp_string("en-US", out); }
static u64 __attribute__((ms_abi)) sp_voice_description(BeerSpObject *self, BeerHString **out)
{ (void)self; return sp_string("Microsoft David - English (United States)", out); }
static u64 __attribute__((ms_abi)) sp_voice_gender(BeerSpObject *self, u32 *gender)
{
    (void)self;
    if (!gender) return 0x80004003u;
    *gender = 0;
    return 0;
}
/* IVectorView<VoiceInformation> with that one voice: GetAt, get_Size, IndexOf, GetMany. */
static u64 __attribute__((ms_abi)) sp_view_get_at(BeerSpObject *self, u32 index, void **item)
{
    (void)self;
    if (!item) return 0x80004003u;
    *item = index == 0 ? &g_sp_objects[SP_VOICE] : NULL;
    return index == 0 ? 0 : 0x8000000Bu;
}
static u64 __attribute__((ms_abi)) sp_view_get_size(BeerSpObject *self, u32 *size)
{
    (void)self;
    if (!size) return 0x80004003u;
    *size = 1;
    return 0;
}
static u64 __attribute__((ms_abi)) sp_view_index_of(BeerSpObject *self, void *item, u32 *index, u8 *found)
{
    (void)self;
    if (!index || !found) return 0x80004003u;
    *found = item == (void *)&g_sp_objects[SP_VOICE];
    *index = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) sp_view_get_many(BeerSpObject *self, u32 start, u32 capacity, void **items, u32 *actual)
{
    (void)self;
    if (!actual) return 0x80004003u;
    *actual = 0;
    if (start > 1) return 0x8000000Bu;
    if (start == 0 && capacity && items) { items[0] = &g_sp_objects[SP_VOICE]; *actual = 1; }
    return 0;
}
static u64 __attribute__((ms_abi)) sp_iterable_first(BeerSpObject *self, void **out)
{
    (void)self;
    if (!out) return 0x80004003u;
    /* One iterator object: First rewinds it (iteration of this one-voice list is not concurrent in practice). */
    atomic_store(&g_sp_objects[SP_ITERATOR].position, 0);
    *out = &g_sp_objects[SP_ITERATOR];
    return 0;
}
/* IIterator<VoiceInformation>: get_Current, get_HasCurrent, MoveNext, GetMany. */
static u64 __attribute__((ms_abi)) sp_iterator_current(BeerSpObject *self, void **item)
{
    if (!item) return 0x80004003u;
    const int at_voice = atomic_load(&self->position) == 0;
    *item = at_voice ? &g_sp_objects[SP_VOICE] : NULL;
    return at_voice ? 0 : 0x8000000Bu;
}
static u64 __attribute__((ms_abi)) sp_iterator_has_current(BeerSpObject *self, u8 *has)
{
    if (!has) return 0x80004003u;
    *has = atomic_load(&self->position) == 0;
    return 0;
}
static u64 __attribute__((ms_abi)) sp_iterator_move_next(BeerSpObject *self, u8 *has)
{
    if (atomic_load(&self->position) == 0) atomic_store(&self->position, 1);
    if (has) *has = 0;
    return 0;
}
static u64 __attribute__((ms_abi)) sp_iterator_get_many(BeerSpObject *self, u32 capacity, void **items, u32 *actual)
{
    if (!actual) return 0x80004003u;
    *actual = 0;
    if (atomic_load(&self->position) == 0 && capacity && items) {
        items[0] = &g_sp_objects[SP_VOICE];
        *actual = 1;
        atomic_store(&self->position, 1);
    }
    return 0;
}
#define SP_INSPECTABLE (const void *)sp_query_interface, (const void *)sp_add_ref, (const void *)sp_release, \
    (const void *)sp_get_iids, (const void *)sp_get_runtime_class_name, (const void *)sp_get_trust_level
static const void *const g_sp_factory_vtable[] = { SP_INSPECTABLE, (const void *)sp_get_all_voices,
                                                   (const void *)sp_get_default_voice };
static const void *const g_sp_voice_vtable[] = { SP_INSPECTABLE, (const void *)sp_voice_display_name,
    (const void *)sp_voice_id, (const void *)sp_voice_language, (const void *)sp_voice_description,
    (const void *)sp_voice_gender };
static const void *const g_sp_view_vtable[] = { SP_INSPECTABLE, (const void *)sp_view_get_at,
    (const void *)sp_view_get_size, (const void *)sp_view_index_of, (const void *)sp_view_get_many };
static const void *const g_sp_iterable_vtable[] = { SP_INSPECTABLE, (const void *)sp_iterable_first };
static const void *const g_sp_iterator_vtable[] = { SP_INSPECTABLE, (const void *)sp_iterator_current,
    (const void *)sp_iterator_has_current, (const void *)sp_iterator_move_next, (const void *)sp_iterator_get_many };
static const void *const g_sp_activation_vtable[] = { SP_INSPECTABLE, (const void *)sp_activate_instance };
#undef SP_INSPECTABLE
static BeerSpObject g_sp_objects[SP_KINDS] = {
    { g_sp_factory_vtable, SP_FACTORY, 0 }, { g_sp_voice_vtable, SP_VOICE, 0 }, { g_sp_view_vtable, SP_VIEW, 0 },
    { g_sp_iterable_vtable, SP_ITERABLE, 0 }, { g_sp_iterator_vtable, SP_ITERATOR, 0 },
    { g_sp_activation_vtable, SP_ACTIVATION, 0 },
};

/* ---- WinRT activation. Beer provides only the runtime classes implemented here; any other class
 * answers REGDB_E_CLASSNOTREG with a NULL factory (the native result for an unregistered class), and
 * is logged so missing classes are visible. ---- */
static int beer_gdk_record_winrt(const char *name, const u8 *iid, void **out, u64 *hr);
static u64 __attribute__((ms_abi)) impl_RoGetActivationFactory(const BeerHString *class_id, const u8 *iid, void **factory)
{
    char name[256];
    u32 length = 0;
    const u16 *text = (const u16 *)(uintptr_t)impl_WindowsGetStringRawBuffer(class_id, &length);
    size_t n = 0;
    for (; n < length && n + 1 < sizeof(name); ++n) name[n] = text[n] < 0x80 ? (char)text[n] : '?';
    name[n] = 0;
    if (!factory) return 0x80004003u;           /* E_POINTER */
    *factory = NULL;
    if (!strcmp(name, "Windows.Gaming.UI.GameBar"))
        return game_bar_query_interface(&g_game_bar_statics, iid, factory);
    u64 gi_result;
    if (gi_activation_factory(name, iid, factory, &gi_result)) return gi_result;
    if (!strcmp(name, "Windows.Media.SpeechSynthesis.SpeechSynthesizer"))
        return sp_query_interface(&g_sp_objects[SP_FACTORY], iid, factory);
    if (!strcmp(name, "Windows.Networking.Connectivity.NetworkInformation"))
        return netinfo_query_interface(&g_netinfo_statics, iid, factory);
    {   /* diagnostic recorder (platform/win32_gdk_trace.inc) */
        u64 record_hr;
        if (beer_gdk_record_winrt(name, iid, factory, &record_hr)) return record_hr;
    }
    fprintf(stderr, "[WINRT] RoGetActivationFactory(\"%s\") -> REGDB_E_CLASSNOTREG (class not provided) iid=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x hstring=%p len=%u\n",
            name, iid ? *(const u32 *)iid : 0, iid ? *(const u16 *)(iid + 4) : 0, iid ? *(const u16 *)(iid + 6) : 0,
            iid ? iid[8] : 0, iid ? iid[9] : 0, iid ? iid[10] : 0, iid ? iid[11] : 0, iid ? iid[12] : 0,
            iid ? iid[13] : 0, iid ? iid[14] : 0, iid ? iid[15] : 0, (const void *)class_id, length);
    if (class_id) {
        const u64 *w = (const u64 *)class_id;
        fprintf(stderr, "[WINRT]   header: %016llx %016llx %016llx text=%p\n", (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (const void *)text);
    }
    return 0x80040154u;                         /* REGDB_E_CLASSNOTREG */
}

/* RoActivateInstance(HSTRING class_id, IInspectable **instance): the class's IActivationFactory::ActivateInstance. */
static u64 __attribute__((ms_abi)) impl_RoActivateInstance(const BeerHString *class_id, void **instance)
{
    static const u8 iid_activation_factory[16] = { 0x35,0,0,0, 0,0, 0,0, 0xC0,0,0,0,0,0,0,0x46 };
    if (!instance) return 0x80004003u;
    *instance = NULL;
    void *factory = NULL;
    u64 hr = impl_RoGetActivationFactory(class_id, iid_activation_factory, &factory);
    if (!hr && factory) {
        typedef u64 (__attribute__((ms_abi)) *ActivateFn)(void *, void **);
        hr = ((ActivateFn)(*(void *const **)factory)[6])(factory, instance);
        ((u64 (__attribute__((ms_abi)) *)(void *))(*(void *const **)factory)[2])(factory);
    }
    if (hr) {
        u32 length = 0;
        const u16 *text = (const u16 *)(uintptr_t)impl_WindowsGetStringRawBuffer(class_id, &length);
        char name[256];
        size_t n = 0;
        for (; n < length && n + 1 < sizeof(name); ++n) name[n] = text[n] < 0x80 ? (char)text[n] : '?';
        name[n] = 0;
        fprintf(stderr, "[WINRT] RoActivateInstance(\"%s\") -> 0x%llx\n", name, (unsigned long long)hr);
    }
    return hr;
}

/* ---- ReadConsoleA/W: Beer attaches no console to the process, so every handle is a non-console
 * handle and the read fails as on Windows (FALSE, ERROR_INVALID_HANDLE, nothing read). ---- */
static u64 __attribute__((ms_abi))
impl_ReadConsoleW(u64 console, void *buffer, u32 count, u32 *read, const void *control)
{
    (void)console; (void)buffer; (void)count; (void)control;
    if (read) *read = 0;
    g_last_error = 6;                           /* ERROR_INVALID_HANDLE */
    return 0;
}
static u64 __attribute__((ms_abi))
impl_ReadConsoleA(u64 console, void *buffer, u32 count, u32 *read, const void *control)
{
    return impl_ReadConsoleW(console, buffer, count, read, control);
}

/* Console input records: with no console attached every handle is a non-console handle, so these
 * fail the same way (no events, ERROR_INVALID_HANDLE). */
static u64 __attribute__((ms_abi)) impl_ReadConsoleInputW(u64 console, void *records, u32 count, u32 *read)
{
    (void)console; (void)records; (void)count;
    if (read) *read = 0;
    g_last_error = 6;
    return 0;
}
static u64 __attribute__((ms_abi)) impl_GetNumberOfConsoleInputEvents(u64 console, u32 *count)
{
    (void)console;
    if (count) *count = 0;
    g_last_error = 6;
    return 0;
}
static u64 __attribute__((ms_abi)) impl_FlushConsoleInputBuffer(u64 console)
{
    (void)console;
    g_last_error = 6;
    return 0;
}

/* SwitchToThread: yield the processor to another ready thread. Linux does not report whether another
 * thread ran, so the call answers TRUE (a switch was requested) only when the host yield succeeded. */
static u64 __attribute__((ms_abi)) impl_SwitchToThread(void)
{
    return sched_yield() == 0 ? 1 : 0;
}

/* QueryIoRingCapabilities (kernelbase, Windows 11). Beer has no I/O ring, so it reports
 * HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) and clears the capabilities, as a system without the feature does.
 * The generic missing-export stub returned 0 (S_OK) and left the struct unwritten: DirectStorage then chose
 * its IoRing path and polled forever for completions that never came (RE9 stopped after five frames). */
static u64 __attribute__((ms_abi)) impl_QueryIoRingCapabilities(u8 *capabilities)
{
    if (capabilities) memset(capabilities, 0, 16);   /* IORING_CAPABILITIES: version, two queue sizes, flags */
    return 0x80070032ull;
}

/* PROPVARIANT (24 bytes on Win64): vt at +0, value at +8. Strings returned by property stores are
 * CoTaskMem (host heap) allocations; BSTRs belong to the OleAut32 allocator. */
static u64 __attribute__((ms_abi)) impl_PropVariantClear(u8 *value)
{
    if (!value) return 0;
    u16 vt = *(u16 *)value;
    void *data = *(void **)(value + 8);
    if ((vt == 30 || vt == 31 || vt == 72) && data) free(data);           /* VT_LPSTR / VT_LPWSTR / VT_CLSID */
    else if (vt == 0x1011) free(*(void **)(value + 16));                  /* VT_VECTOR | VT_UI1: pElems */
    else if (vt == 65 || vt == 70) free(*(void **)(value + 16));          /* VT_BLOB / VT_BLOB_OBJECT: pBlobData */
    else if (vt == 8 && data) impl_SysFreeString(data);                   /* VT_BSTR */
    else if ((vt == 9 || vt == 13) && data)                               /* VT_DISPATCH / VT_UNKNOWN */
        ((u64 (__attribute__((ms_abi)) *)(void *))(*(void ***)data)[2])(data);
    else if (vt != 0 && vt != 1 && vt != 2 && vt != 3 && vt != 4 && vt != 5 && vt != 10 &&
             vt != 11 && vt != 16 && vt != 17 && vt != 18 && vt != 19 && vt != 20 && vt != 21 &&
             vt != 22 && vt != 23 && vt != 64)
        return 0x80070057;                                                /* E_INVALIDARG: unsupported vt */
    memset(value, 0, 24);
    return 0;
}

/* PropVariantToStringAlloc: string and integer variants convert to a new CoTaskMem string;
 * VT_EMPTY yields an empty string, other types report TYPE_E_TYPEMISMATCH. */
static u64 __attribute__((ms_abi)) impl_PropVariantToStringAlloc(const u8 *value, u16 **out)
{
    if (!out) return 0x80004003;                                          /* E_POINTER */
    *out = NULL;
    if (!value) return 0x80070057;
    u16 vt = *(const u16 *)value;
    const u8 *data = value + 8;
    char number[32];
    const char *narrow = NULL;
    const u16 *wide = NULL;
    switch (vt) {
    case 0: case 1: narrow = ""; break;                                   /* VT_EMPTY / VT_NULL */
    case 31: case 8: wide = *(const u16 *const *)data; if (!wide) narrow = ""; break;
    case 30: narrow = *(const char *const *)data; if (!narrow) narrow = ""; break;
    case 2:  snprintf(number, sizeof(number), "%d", *(const int16_t *)data); narrow = number; break;
    case 18: snprintf(number, sizeof(number), "%u", *(const uint16_t *)data); narrow = number; break;
    case 3: case 22: snprintf(number, sizeof(number), "%d", *(const int32_t *)data); narrow = number; break;
    case 19: case 23: snprintf(number, sizeof(number), "%u", *(const uint32_t *)data); narrow = number; break;
    case 20: snprintf(number, sizeof(number), "%lld", (long long)*(const int64_t *)data); narrow = number; break;
    case 21: snprintf(number, sizeof(number), "%llu", (unsigned long long)*(const uint64_t *)data); narrow = number; break;
    case 16: snprintf(number, sizeof(number), "%d", *(const int8_t *)data); narrow = number; break;
    case 17: snprintf(number, sizeof(number), "%u", *data); narrow = number; break;
    case 11: narrow = *(const int16_t *)data ? "1" : "0"; break;          /* VT_BOOL */
    default: return 0x80028CA0;                                           /* TYPE_E_TYPEMISMATCH */
    }
    size_t length = 0;
    if (wide) while (wide[length]) length++;
    else length = strlen(narrow);
    u16 *copy = malloc((length + 1) * sizeof(u16));
    if (!copy) return 0x8007000E;                                         /* E_OUTOFMEMORY */
    for (size_t i = 0; i < length; i++) copy[i] = wide ? wide[i] : (u8)narrow[i];
    copy[length] = 0;
    *out = copy;
    return 0;
}

/* ---- PSAPI (K32*) module and memory information ---------------------------------------------- */

/* Base, SizeOfImage and entry point of a module this process has loaded: the executable, a guest
 * DLL, or one of Beer's system modules (each backed by a valid PE header). 0 for anything else. */
static int psapi_module_info(u64 module, u64 *base, u32 *size, u64 *entry)
{
    u64 b = module ? module : (u64)g_img;
    if (!b || (b != (u64)g_img && !guest_dll_from_handle(b) && !fake_pe_module_from_base(b))) return 0;
    const u8 *image = (const u8 *)(uintptr_t)b;
    if (image[0] != 'M' || image[1] != 'Z') return 0;
    u32 nt_offset;
    memcpy(&nt_offset, image + 0x3c, 4);
    const u8 *nt = image + nt_offset;
    if (nt_offset > 0x1000 || memcmp(nt, "PE\0\0", 4)) return 0;
    const u8 *opt = nt + 24;
    u32 entry_rva, image_size;
    memcpy(&entry_rva, opt + 16, 4);
    memcpy(&image_size, opt + 56, 4);
    *base = b;
    *size = image_size;
    *entry = entry_rva ? b + entry_rva : 0;
    return 1;
}

/* GetModuleInformation(hProcess, hModule, MODULEINFO { base, SizeOfImage, EntryPoint }, cb). */
static u64 __attribute__((ms_abi)) impl_K32GetModuleInformation(u64 process, u64 module, u8 *info, u32 cb)
{
    if (!native_is_current_process(process)) { g_last_error = 6; return 0; }    /* ERROR_INVALID_HANDLE */
    if (!info || cb < 24) { g_last_error = 122; return 0; }                      /* ERROR_INSUFFICIENT_BUFFER */
    u64 base, entry;
    u32 size;
    if (!psapi_module_info(module, &base, &size, &entry)) { g_last_error = 126; return 0; }   /* ERROR_MOD_NOT_FOUND */
    memset(info, 0, 24);
    memcpy(info, &base, 8);
    memcpy(info + 8, &size, 4);
    memcpy(info + 16, &entry, 8);
    g_last_error = 0;
    return 1;
}

/* GetProcessMemoryInfo(hProcess, PROCESS_MEMORY_COUNTERS[_EX], cb) from /proc/self: page faults,
 * peak/current working set (VmHWM/VmRSS) and committed memory (VmPeak/VmSize; private = VmSize). */
static u64 __attribute__((ms_abi)) impl_K32GetProcessMemoryInfo(u64 process, u8 *counters, u32 cb)
{
    if (!native_is_current_process(process)) { g_last_error = 6; return 0; }
    if (!counters || cb < 72) { g_last_error = 122; return 0; }
    unsigned long long peak = 0, size = 0, hwm = 0, rss = 0, minflt = 0, majflt = 0, kb;
    char line[256];
    FILE *status = fopen("/proc/self/status", "r");
    while (status && fgets(line, sizeof(line), status)) {
        if (sscanf(line, "VmPeak: %llu", &kb) == 1) peak = kb * 1024;
        else if (sscanf(line, "VmSize: %llu", &kb) == 1) size = kb * 1024;
        else if (sscanf(line, "VmHWM: %llu", &kb) == 1) hwm = kb * 1024;
        else if (sscanf(line, "VmRSS: %llu", &kb) == 1) rss = kb * 1024;
    }
    if (status) fclose(status);
    FILE *stat = fopen("/proc/self/stat", "r");
    if (stat) {
        /* Fields 10 and 12 are minflt and majflt; skip the comm field, which may contain spaces. */
        char buf[1024];
        size_t n = fread(buf, 1, sizeof(buf) - 1, stat);
        buf[n] = 0;
        char *p = strrchr(buf, ')');
        if (p) sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %llu %*u %llu", &minflt, &majflt);
        fclose(stat);
    }
    u32 struct_size = cb >= 80 ? 80 : 72, faults = (u32)(minflt + majflt);
    u64 fields[8] = { hwm, rss, 0, 0, 0, 0, size, peak };   /* working sets, pool quotas, pagefile (commit) */
    memset(counters, 0, struct_size);
    memcpy(counters, &struct_size, 4);
    memcpy(counters + 4, &faults, 4);
    memcpy(counters + 8, fields, sizeof(fields));
    if (struct_size == 80) memcpy(counters + 72, &size, 8);   /* PROCESS_MEMORY_COUNTERS_EX.PrivateUsage */
    g_last_error = 0;
    return 1;
}

/* GlobalMemoryStatus: MEMORYSTATUS (SIZE_T fields) from GlobalMemoryStatusEx's 64-bit values. */
static u64 __attribute__((ms_abi)) impl_GlobalMemoryStatus(u8 *status)
{
    if (!status) return 0;
    WIN_MEMORYSTATUSEX info;
    memset(&info, 0, sizeof(info));
    info.length = sizeof(info);
    if (!impl_GlobalMemoryStatusEx(&info)) return 0;
    const u8 *ex = (const u8 *)&info;
    u32 out_length = 56;
    memcpy(status, &out_length, 4);
    memcpy(status + 4, ex + 4, 4);                       /* dwMemoryLoad */
    memcpy(status + 8, ex + 8, 48);                      /* phys, page file, virtual: total/available */
    return 0;
}

/* AppPolicyGetProcessTerminationMethod: a desktop (non-packaged) process ends through ExitProcess. */
static u64 __attribute__((ms_abi)) impl_AppPolicyGetProcessTerminationMethod(u64 token, u32 *policy)
{
    (void)token;
    if (!policy) return 87;                              /* ERROR_INVALID_PARAMETER */
    *policy = 0;                                         /* AppPolicyProcessTerminationMethod_ExitProcess */
    return 0;
}

/* Toolhelp heap walking: Beer's snapshots do not record heap lists, so there are no entries. */
static u64 __attribute__((ms_abi)) impl_Heap32ListFirst(u64 snapshot, void *list)
{
    (void)snapshot; (void)list;
    g_last_error = 18;                                   /* ERROR_NO_MORE_FILES */
    return 0;
}
static u64 __attribute__((ms_abi)) impl_Heap32First(void *entry, u32 process, u64 heap)
{
    (void)entry; (void)process; (void)heap;
    g_last_error = 18;
    return 0;
}

/* NtGetContextThread / NtSetContextThread (ZwGetContextThread / ZwSetContextThread).
 * Beer does not expose another thread's register state, so only the debug-register part of an x64
 * CONTEXT (CONTEXT_AMD64 | CONTEXT_DEBUG_REGISTERS, Dr0-Dr3/Dr6/Dr7 at +0x48..+0x77) is supported:
 * Beer never arms hardware breakpoints for the guest, so they read as clear, and clearing them is
 * already satisfied. Requests for any other part fail with STATUS_NOT_SUPPORTED rather than returning
 * a partly filled context. This matches the kernel32 GetThreadContext above. */
#define BEER_CONTEXT_AMD64 0x100000u
#define BEER_CONTEXT_DEBUG_REGISTERS 0x10u
static u64 __attribute__((ms_abi)) impl_NtGetContextThread(u64 thread, u8 *context)
{
    (void)thread;
    if (!context) return 0xC000000Du;                    /* STATUS_INVALID_PARAMETER */
    u32 flags;
    memcpy(&flags, context + 0x30, 4);
    if (!(flags & BEER_CONTEXT_AMD64) || (flags & ~(BEER_CONTEXT_AMD64 | BEER_CONTEXT_DEBUG_REGISTERS)))
        return 0xC00000BBu;                              /* STATUS_NOT_SUPPORTED */
    if (flags & BEER_CONTEXT_DEBUG_REGISTERS) memset(context + 0x48, 0, 0x30);
    return 0;
}
static u64 __attribute__((ms_abi)) impl_NtSetContextThread(u64 thread, const u8 *context)
{
    (void)thread;
    if (!context) return 0xC000000Du;
    u32 flags;
    memcpy(&flags, context + 0x30, 4);
    if (!(flags & BEER_CONTEXT_AMD64) || (flags & ~(BEER_CONTEXT_AMD64 | BEER_CONTEXT_DEBUG_REGISTERS)))
        return 0xC00000BBu;
    static const u8 clear[0x30];
    if ((flags & BEER_CONTEXT_DEBUG_REGISTERS) && memcmp(context + 0x48, clear, sizeof(clear)))
        return 0xC00000BBu;                              /* arming breakpoints is not supported */
    return 0;
}

/* CoTaskMemAlloc / CoTaskMemRealloc: the task allocator is the host heap, matching CoTaskMemFree. */
static u64 __attribute__((ms_abi)) impl_CoTaskMemAlloc(u64 size)
{
    return (u64)(uintptr_t)malloc(size ? (size_t)size : 1);
}
static u64 __attribute__((ms_abi)) impl_CoTaskMemRealloc(void *block, u64 size)
{
    return (u64)(uintptr_t)realloc(block, size ? (size_t)size : 1);
}

/* GetNumaNodeProcessorMaskEx(node, GROUP_AFFINITY *): one node (0) holding every CPU, in group 0. */
static u64 __attribute__((ms_abi)) impl_GetNumaNodeProcessorMaskEx(u16 node, u8 *affinity)
{
    if (!affinity || node != 0) { g_last_error = 87; return 0; }
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    u64 mask = cpus >= 64 ? ~0ull : cpus > 0 ? (1ull << cpus) - 1 : 1;
    memset(affinity, 0, 16);                             /* KAFFINITY Mask; WORD Group; WORD Reserved[3] */
    memcpy(affinity, &mask, 8);
    g_last_error = 0;
    return 1;
}

/* GetKeyNameText(lParam, buffer, size): the US-layout name of the key in the scan code bits of a
 * keyboard message's lParam (bits 16-23, extended flag bit 24, "don't care" left/right bit 25). */
static const char *key_name_for(u32 scan, int extended, int either_side)
{
    static const char *const base[0x59] = {
        [0x01] = "Esc", [0x02] = "1", [0x03] = "2", [0x04] = "3", [0x05] = "4", [0x06] = "5", [0x07] = "6",
        [0x08] = "7", [0x09] = "8", [0x0A] = "9", [0x0B] = "0", [0x0C] = "-", [0x0D] = "=", [0x0E] = "Backspace",
        [0x0F] = "Tab", [0x10] = "Q", [0x11] = "W", [0x12] = "E", [0x13] = "R", [0x14] = "T", [0x15] = "Y",
        [0x16] = "U", [0x17] = "I", [0x18] = "O", [0x19] = "P", [0x1A] = "[", [0x1B] = "]", [0x1C] = "Enter",
        [0x1D] = "Ctrl", [0x1E] = "A", [0x1F] = "S", [0x20] = "D", [0x21] = "F", [0x22] = "G", [0x23] = "H",
        [0x24] = "J", [0x25] = "K", [0x26] = "L", [0x27] = ";", [0x28] = "'", [0x29] = "`", [0x2A] = "Shift",
        [0x2B] = "\\", [0x2C] = "Z", [0x2D] = "X", [0x2E] = "C", [0x2F] = "V", [0x30] = "B", [0x31] = "N",
        [0x32] = "M", [0x33] = ",", [0x34] = ".", [0x35] = "/", [0x36] = "Right Shift", [0x37] = "Num *",
        [0x38] = "Alt", [0x39] = "Space", [0x3A] = "Caps Lock", [0x3B] = "F1", [0x3C] = "F2", [0x3D] = "F3",
        [0x3E] = "F4", [0x3F] = "F5", [0x40] = "F6", [0x41] = "F7", [0x42] = "F8", [0x43] = "F9",
        [0x44] = "F10", [0x45] = "Pause", [0x46] = "Scroll Lock", [0x47] = "Num 7", [0x48] = "Num 8",
        [0x49] = "Num 9", [0x4A] = "Num -", [0x4B] = "Num 4", [0x4C] = "Num 5", [0x4D] = "Num 6",
        [0x4E] = "Num +", [0x4F] = "Num 1", [0x50] = "Num 2", [0x51] = "Num 3", [0x52] = "Num 0",
        [0x53] = "Num Del", [0x57] = "F11", [0x58] = "F12",
    };
    if (extended) {
        switch (scan) {
        case 0x1C: return "Num Enter";
        case 0x1D: return either_side ? "Ctrl" : "Right Ctrl";
        case 0x35: return "Num /";
        case 0x37: return "Prnt Scrn";
        case 0x38: return either_side ? "Alt" : "Right Alt";
        case 0x45: return "Num Lock";
        case 0x47: return "Home";
        case 0x48: return "Up";
        case 0x49: return "Page Up";
        case 0x4B: return "Left";
        case 0x4D: return "Right";
        case 0x4F: return "End";
        case 0x50: return "Down";
        case 0x51: return "Page Down";
        case 0x52: return "Insert";
        case 0x53: return "Delete";
        case 0x5B: return "Left Windows";
        case 0x5C: return "Right Windows";
        case 0x5D: return "Application";
        default: return NULL;
        }
    }
    if (scan == 0x36 && either_side) return "Shift";
    return scan < sizeof(base) / sizeof(*base) ? base[scan] : NULL;
}
static u64 __attribute__((ms_abi)) impl_GetKeyNameTextW(s32 lparam, u16 *buffer, s32 size)
{
    const char *name = key_name_for(((u32)lparam >> 16) & 0xFF, ((u32)lparam >> 24) & 1, ((u32)lparam >> 25) & 1);
    if (!buffer || size <= 0) return 0;
    if (!name) { buffer[0] = 0; return 0; }
    s32 n = 0;
    for (; name[n] && n < size - 1; n++) buffer[n] = (u8)name[n];
    buffer[n] = 0;
    return (u64)n;
}
static u64 __attribute__((ms_abi)) impl_GetKeyNameTextA(s32 lparam, char *buffer, s32 size)
{
    const char *name = key_name_for(((u32)lparam >> 16) & 0xFF, ((u32)lparam >> 24) & 1, ((u32)lparam >> 25) & 1);
    if (!buffer || size <= 0) return 0;
    if (!name) { buffer[0] = 0; return 0; }
    s32 n = 0;
    for (; name[n] && n < size - 1; n++) buffer[n] = name[n];
    buffer[n] = 0;
    return (u64)n;
}

/* HidP_GetCaps: Beer exposes no HID devices, so no valid preparsed data can exist. */
static u64 __attribute__((ms_abi)) impl_HidP_GetCaps(void *preparsed, void *caps)
{
    (void)preparsed; (void)caps;
    return 0xC0110001u;                                  /* HIDP_STATUS_INVALID_PREPARSED_DATA */
}

/* Console management with no console attached to the process (see ReadConsoleW above). */
static u64 __attribute__((ms_abi)) impl_AttachConsole(u32 process)
{
    (void)process;
    g_last_error = 6;                                    /* ERROR_INVALID_HANDLE: no console to attach to */
    return 0;
}
static u64 __attribute__((ms_abi)) impl_AllocConsole(void)
{
    g_last_error = 50;                                   /* ERROR_NOT_SUPPORTED: Beer creates no consoles */
    return 0;
}
static u64 __attribute__((ms_abi)) impl_FreeConsole(void)
{
    g_last_error = 87;                                   /* nothing is attached */
    return 0;
}
static u64 __attribute__((ms_abi)) impl_GetConsoleWindow(void) { return 0; }
static u64 __attribute__((ms_abi)) impl_console_invalid_handle(void)
{
    g_last_error = 6;
    return 0;
}
/* Redirected standard streams are not Windows console screen buffers. */
static u64 __attribute__((ms_abi)) impl_SetConsoleTextAttribute(u64 handle, u16 attributes)
{
    (void)handle; (void)attributes;
    g_last_error = 6;                                    /* ERROR_INVALID_HANDLE: no console */
    return 0;
}
/* GenerateConsoleCtrlEvent(event, process_group): the event goes to the processes sharing the caller's console.
 * Beer processes have no console, so it fails as it does on Windows for a process without one. */
static u64 __attribute__((ms_abi)) impl_GenerateConsoleCtrlEvent(u32 event, u32 process_group)
{
    (void)event; (void)process_group;
    g_last_error = 6;                                    /* ERROR_INVALID_HANDLE: no console */
    return 0;
}
/* A handler can be registered; with no console, no control event is ever delivered to it. */
static u64 __attribute__((ms_abi)) impl_SetConsoleCtrlHandler(u64 handler, u32 add)
{
    (void)handler; (void)add;
    return 1;
}

/* SetThreadExecutionState: Beer does not control the host's power management (keeping the display
 * or system awake), so the request reports failure (0) instead of claiming it took effect. */
static u64 __attribute__((ms_abi)) impl_SetThreadExecutionState(u32 flags)
{
    (void)flags;
    g_last_error = 50;                                   /* ERROR_NOT_SUPPORTED */
    return 0;
}

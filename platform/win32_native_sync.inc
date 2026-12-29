/* Native synchronization uses the same objects as Kernel32. Unsupported
 * namespace/security policies fail explicitly, rather than creating an
 * anonymous object in place of a requested named or secured one.
 * Contract: Microsoft Learn ZwCreateEvent/ZwSetEvent. */
typedef struct {
    u32 Length, Padding;
    u64 RootDirectory, ObjectName;
    u32 Attributes, Padding2;
    u64 SecurityDescriptor, SecurityQualityOfService;
} BeerSyncObjectAttributes;
_Static_assert(sizeof(BeerSyncObjectAttributes) == 48, "OBJECT_ATTRIBUTES Win64");

enum { BEER_OBJECT_LOCAL = 1, BEER_OBJECT_GLOBAL = 2 };
#define BEER_DIRECTORY_HANDLE_BASE 0x3a000000u
static pthread_mutex_t g_object_directory_lock = PTHREAD_MUTEX_INITIALIZER;
/* Slot zero is KernelBase's borrowed, process-lifetime local directory handle. */
static u8 g_object_directories[256] = { BEER_OBJECT_LOCAL };

static unsigned beer_object_directory_scope(u64 handle)
{
    if (handle - BEER_DIRECTORY_HANDLE_BASE >= sizeof(g_object_directories)) return 0;
    pthread_mutex_lock(&g_object_directory_lock);
    unsigned scope = g_object_directories[handle - BEER_DIRECTORY_HANDLE_BASE];
    pthread_mutex_unlock(&g_object_directory_lock);
    return scope;
}

static u32 beer_object_directory_close(u64 handle)
{
    if (handle == BEER_DIRECTORY_HANDLE_BASE) return 0xC0000235u; /* HANDLE_NOT_CLOSABLE */
    if (handle - BEER_DIRECTORY_HANDLE_BASE >= sizeof(g_object_directories)) return UINT32_MAX;
    pthread_mutex_lock(&g_object_directory_lock);
    u8 *slot = &g_object_directories[handle - BEER_DIRECTORY_HANDLE_BASE];
    u32 status = *slot ? NT_STATUS_SUCCESS : NT_STATUS_INVALID_HANDLE;
    if (*slot && !dup_ref_release(handle)) *slot = 0;
    pthread_mutex_unlock(&g_object_directory_lock);
    return status;
}

static int native_sync_read(void *dst, u64 src, size_t size)
{
    struct iovec local = { dst, size }, remote = { (void *)(uintptr_t)src, size };
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

static u32 native_sync_read_attributes(const BeerSyncObjectAttributes *input,
                                       BeerSyncObjectAttributes *attributes,
                                       u16 *name, size_t capacity, size_t *characters)
{
    *characters = 0;
    memset(attributes, 0, sizeof(*attributes));
    if (!input) return NT_STATUS_SUCCESS;
    if (!native_sync_read(attributes, (u64)(uintptr_t)input, sizeof(*attributes)))
        return NT_STATUS_ACCESS_VIOLATION;
    if (attributes->Length != sizeof(*attributes)) return NT_STATUS_INVALID_PARAMETER;
    if (!attributes->ObjectName) return NT_STATUS_SUCCESS;
    BeerProcessUnicodeString string;
    if (!native_sync_read(&string, attributes->ObjectName, sizeof(string))) return NT_STATUS_ACCESS_VIOLATION;
    if ((string.Length & 1) || string.Length > string.MaximumLength || string.Length / 2 >= capacity)
        return 0xC0000033u; /* STATUS_OBJECT_NAME_INVALID */
    *characters = string.Length / 2;
    if (*characters && !native_sync_read(name, string.Buffer, string.Length)) return NT_STATUS_ACCESS_VIOLATION;
    for (size_t i = 0; i < *characters; ++i)
        if (!name[i]) return 0xC0000033u;
    name[*characters] = 0;
    return NT_STATUS_SUCCESS;
}

static int native_sync_ascii_equal(const u16 *wide, size_t length, const char *ascii, int fold)
{
    if (length != strlen(ascii)) return 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned a = wide[i], b = (unsigned char)ascii[i];
        if (fold && a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (fold && b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return 0;
    }
    return 1;
}

static u64 __attribute__((ms_abi)) impl_BaseGetNamedObjectDirectory(u64 *handle)
{
    u64 status = beer_nt_probe_for_write(handle, sizeof(*handle), _Alignof(u64));
    if (!status) *handle = BEER_DIRECTORY_HANDLE_BASE;
    return status;
}

static u64 __attribute__((ms_abi))
impl_NtOpenDirectoryObject(u64 *handle, u32 access, const BeerSyncObjectAttributes *input)
{
    u64 status = beer_nt_probe_for_write(handle, sizeof(*handle), _Alignof(u64));
    if (status) return status;
    BeerSyncObjectAttributes attributes;
    u16 name[256];
    size_t length;
    status = native_sync_read_attributes(input, &attributes, name, 256, &length);
    if (status) return status;
    if (attributes.RootDirectory) return beer_object_directory_scope(attributes.RootDirectory)
        ? 0xC000003Au : NT_STATUS_INVALID_HANDLE; /* no subdirectories in these roots */
    if (attributes.SecurityDescriptor || attributes.SecurityQualityOfService || (attributes.Attributes & ~0x40u))
        return BEER_STATUS_NOT_IMPLEMENTED;
    const int fold = (attributes.Attributes & 0x40) != 0; /* OBJ_CASE_INSENSITIVE */
    unsigned scope = native_sync_ascii_equal(name, length, "\\BaseNamedObjects", fold) ? BEER_OBJECT_GLOBAL :
        native_sync_ascii_equal(name, length, "\\Sessions\\1\\BaseNamedObjects", fold) ? BEER_OBJECT_LOCAL : 0;
    if (!scope) return 0xC0000034u; /* STATUS_OBJECT_NAME_NOT_FOUND */
    /* No namespace ACLs are modeled. Only grant the supported directory rights. */
    if (access & ~0x121f000fu) return 0xC0000022u; /* STATUS_ACCESS_DENIED */
    pthread_mutex_lock(&g_object_directory_lock);
    unsigned slot;
    for (slot = 1; slot < sizeof(g_object_directories) && g_object_directories[slot]; ++slot) {}
    if (slot < sizeof(g_object_directories)) {
        g_object_directories[slot] = (u8)scope;
        *handle = BEER_DIRECTORY_HANDLE_BASE + slot;
    }
    pthread_mutex_unlock(&g_object_directory_lock);
    return slot == sizeof(g_object_directories) ? 0xC000009Au : NT_STATUS_SUCCESS;
}

static u32 native_sync_attributes(const BeerSyncObjectAttributes *attributes)
{
    if (!attributes) return NT_STATUS_SUCCESS;
    if (getenv("BEER_THREAD_DIAGNOSTICS")) {
        fprintf(stderr, "[NTOBJECT] length=%u root=0x%llx name=0x%llx flags=0x%x security=0x%llx qos=0x%llx\n",
                attributes->Length, (unsigned long long)attributes->RootDirectory,
                (unsigned long long)attributes->ObjectName, attributes->Attributes,
                (unsigned long long)attributes->SecurityDescriptor,
                (unsigned long long)attributes->SecurityQualityOfService);
    }
    if (attributes->Length != sizeof(*attributes)) return NT_STATUS_INVALID_PARAMETER;
    if (attributes->RootDirectory || attributes->ObjectName || attributes->Attributes ||
        attributes->SecurityDescriptor || attributes->SecurityQualityOfService)
        return BEER_STATUS_NOT_IMPLEMENTED;
    return NT_STATUS_SUCCESS;
}

/* Scoped named mutexes share the existing recursive wait/release backend.
 * They are process-local for now, like Beer's other mutex objects. */
static u32 native_mutant_lookup(unsigned scope, const u16 *name, size_t length, int fold,
                                 int open, int open_if, int owner, u64 *handle)
{
    for (size_t i = 0; i < length; ++i)
        if (name[i] == '\\') return 0xC0000033u;
    pthread_mutex_lock(&g_win_mutex_table);
    if (length) for (int i = 1; i < g_win_mutex_cnt; ++i) {
        WinMutex *mutex = &g_win_mutexes[i];
        if (!mutex->used || !mutex->name || mutex->scope != scope) continue;
        size_t j = 0;
        while (j < length && mutex->name[j] &&
               (fold ? beer_wupper(name[j]) == beer_wupper(mutex->name[j]) : name[j] == mutex->name[j])) ++j;
        if (j != length || mutex->name[j]) continue;
        u64 existing = MUTEX_HANDLE_BASE + (u32)i;
        u32 status = 0xC0000035u; /* OBJECT_NAME_COLLISION */
        if (open || open_if) {
            if (dup_ref_add(existing)) {
                *handle = existing;
                status = open ? NT_STATUS_SUCCESS : 0x40000000u; /* OBJECT_NAME_EXISTS */
            } else status = 0xC000009Au;
        }
        pthread_mutex_unlock(&g_win_mutex_table);
        return status;
    }
    if (open) { pthread_mutex_unlock(&g_win_mutex_table); return 0xC0000034u; }
    u16 *copy = length ? malloc((length + 1) * sizeof(*copy)) : NULL;
    u64 created = (!length || copy) ? win_mutex_alloc_locked(owner) : 0;
    if (created) {
        if (copy) { memcpy(copy, name, length * sizeof(*copy)); copy[length] = 0; }
        WinMutex *mutex = &g_win_mutexes[created - MUTEX_HANDLE_BASE];
        mutex->name = copy;
        mutex->scope = scope;
        *handle = created;
    } else free(copy);
    pthread_mutex_unlock(&g_win_mutex_table);
    return created ? NT_STATUS_SUCCESS : 0xC000009Au;
}

static u64 win_mutex_named(const u16 *name, int owner, int open)
{
    if (!name && !open) return win_mutex_alloc(owner);
    size_t length = 0;
    while (name && length <= 260 && name[length]) ++length;
    if (!length || length > 260) { g_last_error = 123; return 0; }
    unsigned scope = BEER_OBJECT_LOCAL;
    if (length >= 7 && native_sync_ascii_equal(name, 7, "Global\\", 0)) {
        scope = BEER_OBJECT_GLOBAL;
        name += 7; length -= 7;
    } else if (length >= 6 && native_sync_ascii_equal(name, 6, "Local\\", 0)) {
        name += 6; length -= 6;
    }
    if (!length) { g_last_error = 123; return 0; }
    u64 handle = 0;
    u32 status = native_mutant_lookup(scope, name, length, 0, open, 1, owner, &handle);
    g_last_error = status == NT_STATUS_SUCCESS ? 0 : status == 0x40000000u ? 183 :
        status == 0xC0000034u ? 2 : status == 0xC0000033u ? 123 : 8;
    return handle;
}

static u64 native_mutant(u64 *handle, u32 access, const BeerSyncObjectAttributes *input,
                         int open, int owner)
{
    u64 status = beer_nt_probe_for_write(handle, sizeof(*handle), _Alignof(u64));
    if (status) return status;
    if (access != 0x1f0001u && access != 0x10000000u && access != 0x02000000u)
        return BEER_STATUS_NOT_IMPLEMENTED; /* handle-specific rights are not yet tracked */
    BeerSyncObjectAttributes attributes;
    u16 name[261];
    size_t length;
    status = native_sync_read_attributes(input, &attributes, name, 261, &length);
    if (status) return status;
    if (attributes.SecurityDescriptor || attributes.SecurityQualityOfService || (attributes.Attributes & ~0xC0u))
        return BEER_STATUS_NOT_IMPLEMENTED; /* OBJ_CASE_INSENSITIVE and OBJ_OPENIF */
    if (!length && (open || attributes.ObjectName || attributes.RootDirectory)) return 0xC0000033u;
    const int fold = (attributes.Attributes & 0x40) != 0;
    unsigned scope = BEER_OBJECT_LOCAL;
    size_t skip = 0;
    if (attributes.RootDirectory) {
        scope = beer_object_directory_scope(attributes.RootDirectory);
        if (!scope) return NT_STATUS_INVALID_HANDLE;
    } else if (length) {
        static const char local[] = "\\Sessions\\1\\BaseNamedObjects\\", global[] = "\\BaseNamedObjects\\";
        if (length > sizeof(local) - 1 && native_sync_ascii_equal(name, sizeof(local) - 1, local, fold))
            skip = sizeof(local) - 1;
        else if (length > sizeof(global) - 1 && native_sync_ascii_equal(name, sizeof(global) - 1, global, fold)) {
            scope = BEER_OBJECT_GLOBAL;
            skip = sizeof(global) - 1;
        } else return 0xC000003Au; /* OBJECT_PATH_NOT_FOUND */
    }
    return native_mutant_lookup(scope, name + skip, length - skip, fold, open,
                                (attributes.Attributes & 0x80) != 0, owner, handle);
}

static u64 __attribute__((ms_abi))
impl_NtCreateMutant(u64 *handle, u32 access, const BeerSyncObjectAttributes *input, u8 owner)
    { return native_mutant(handle, access, input, 0, owner != 0); }

static u64 __attribute__((ms_abi))
impl_NtOpenMutant(u64 *handle, u32 access, const BeerSyncObjectAttributes *input)
    { return native_mutant(handle, access, input, 1, 0); }

static u64 __attribute__((ms_abi)) impl_NtReleaseMutant(u64 handle, s32 *previous)
{
    int id = win_mutex_id(handle);
    if (id < 0) return NT_STATUS_INVALID_HANDLE;
    if (previous) {
        u64 status = beer_nt_probe_for_write(previous, sizeof(*previous), _Alignof(s32));
        if (status) return status;
    }
    return win_mutex_release(id, previous) ? NT_STATUS_SUCCESS : 0xC0000046u; /* MUTANT_NOT_OWNED */
}

static u64 __attribute__((ms_abi))
impl_NtCreateSemaphore(u64 *handle, u32 access, const BeerSyncObjectAttributes *input,
                       s32 initial, s32 maximum)
{
    u64 status = beer_nt_probe_for_write(handle, sizeof(*handle), _Alignof(u64));
    if (status) return status;
    if (maximum <= 0 || initial < 0 || initial > maximum) return NT_STATUS_INVALID_PARAMETER;
    if (access != 0x1f0003u && access != 0x10000000u) return BEER_STATUS_NOT_IMPLEMENTED;
    BeerSyncObjectAttributes attributes;
    if (input && !native_sync_read(&attributes, (u64)(uintptr_t)input, sizeof(attributes)))
        return NT_STATUS_ACCESS_VIOLATION;
    status = native_sync_attributes(input ? &attributes : NULL);
    if (status) return status;
    u64 semaphore = sem_alloc((u32)initial, (u32)maximum);
    if (!semaphore) return 0xC000009Au;
    *handle = semaphore;
    return NT_STATUS_SUCCESS;
}

static u64 __attribute__((ms_abi)) impl_NtReleaseSemaphore(u64 handle, s32 count, s32 *previous)
{
    const int id = sem_id_from_handle(handle);
    if (id < 0) return NT_STATUS_INVALID_HANDLE;
    if (count <= 0) return NT_STATUS_INVALID_PARAMETER;
    if (previous) {
        u64 status = beer_nt_probe_for_write(previous, sizeof(*previous), _Alignof(s32));
        if (status) return status;
    }
    pthread_mutex_lock(&g_sem_mtx[id]);
    if (g_sem_val[id] > g_sem_max[id] || (u32)count > g_sem_max[id] - g_sem_val[id]) {
        pthread_mutex_unlock(&g_sem_mtx[id]);
        return 0xC0000047u; /* STATUS_SEMAPHORE_LIMIT_EXCEEDED */
    }
    if (previous) *previous = (s32)g_sem_val[id];
    g_sem_val[id] += (u32)count;
    pthread_cond_broadcast(&g_sem_cv[id]);
    pthread_mutex_unlock(&g_sem_mtx[id]);
    wait_object_notify(WAIT_OBJECT_SEMAPHORE | (u32)id);
    return NT_STATUS_SUCCESS;
}

static u64 __attribute__((ms_abi)) impl_NtWaitForSingleObject(u64 handle, u8 alertable, const s64 *timeout)
{
    s64 interval;
    if (!timeout) {
        u64 result = impl_WaitForSingleObjectEx(handle, UINT32_MAX, alertable);
        return result == UINT32_MAX ? NT_STATUS_INVALID_HANDLE : result;
    }
    if (!native_sync_read(&interval, (u64)(uintptr_t)timeout, sizeof(interval))) return NT_STATUS_ACCESS_VIOLATION;
    u64 remaining = interval < 0 ? 0u - (u64)interval : 0;
    /* Log the copied argument, not guest memory that can change during the
     * wait. Creator-selected events are traced even for short finite waits. */
    int trace = 0;
    struct timespec started;
    const int eid = event_id_from_handle(handle);
    const int selected = eid >= 0 && g_events[eid].traced;
    /* The shared short wait is outside the normal long-wait trace. Capture
     * only its return, with independent per-thread and process-wide limits. */
    int short_trace = 0;
    if (remaining == 2500000u && getenv("BEER_EXIT_CODE_TRACE") && getenv("BEER_EXIT_SHORT_WAIT_TRACE")) {
        static __thread unsigned thread_count;
        static atomic_uint short_count;
        if (thread_count < 4) {
            ++thread_count;
            short_trace = atomic_fetch_add_explicit(&short_count, 1, memory_order_relaxed) < 48;
        }
    }
    if (selected || (remaining >= 300000000u && getenv("BEER_NATIVE_LONG_WAIT_TRACE"))) {
        static atomic_uint selected_count, long_count;
        trace = selected ? atomic_fetch_add_explicit(&selected_count, 1, memory_order_relaxed) < 96
                         : atomic_fetch_add_explicit(&long_count, 1, memory_order_relaxed) < 32;
        if (trace) {
            const int saved_errno = errno;
            const u32 saved_error = g_last_error;
                fprintf(stderr, "[NATIVE-WAIT] begin tid=%u handle=0x%llx relative_100ns=%llu alertable=%u interval_100ns=%lld selected=%d\n",
                    (unsigned)current_windows_thread_id(), (unsigned long long)handle,
                    (unsigned long long)remaining, (unsigned)alertable, (long long)interval, selected);
                dbg_dump_guest_callchain(selected ? "NtWaitForSingleObject-selected" : "NtWaitForSingleObject-long");
                dbg_dump_exit_code("wait-entry");
            trace = clock_gettime(CLOCK_MONOTONIC, &started) == 0;
            g_last_error = saved_error;
            errno = saved_errno;
        }
    }
    for (;;) {
        if (interval > 0) {
            u64 now;
            impl_GetSystemTimeAsFileTime(&now);
            remaining = (u64)interval > now ? (u64)interval - now : 0;
        }
        u64 milliseconds = (remaining + 9999) / 10000;
        const u32 slice = milliseconds >= UINT32_MAX ? UINT32_MAX - 1 : (u32)milliseconds;
        u64 result = impl_WaitForSingleObjectEx(handle, slice, alertable);
        if (result == UINT32_MAX) result = NT_STATUS_INVALID_HANDLE;
        if (result != 0x102 || milliseconds == slice) {
            if (short_trace) {
                const int saved_errno = errno;
                const u32 saved_error = g_last_error;
                fprintf(stderr, "[EXIT-SHORT-WAIT] tid=%u handle=0x%llx status=0x%llx\n",
                        (unsigned)current_windows_thread_id(), (unsigned long long)handle,
                        (unsigned long long)result);
                dbg_dump_exit_code("short-wait-return");
                if (interval < 0) dbg_dump_exit_stack();
                if (result == 0x102 && beer_win32_syscall_frame) {
                    if (getenv("BEER_EXIT_POST_WAIT_SERVICE"))
                        beer_win32_syscall_next_observer = dbg_dump_exit_code_frame;
                    else if (getenv("BEER_EXIT_POST_WAIT_QPC"))
                        g_exit_post_wait_qpc = 1;
                }
                g_last_error = saved_error;
                errno = saved_errno;
            }
            if (trace) {
                const int saved_errno = errno;
                const u32 saved_error = g_last_error;
                struct timespec ended;
                if (clock_gettime(CLOCK_MONOTONIC, &ended) == 0) {
                        const s64 elapsed_us = (ended.tv_sec - started.tv_sec) * 1000000LL +
                                   (ended.tv_nsec - started.tv_nsec) / 1000;
                        fprintf(stderr, "[NATIVE-WAIT] end tid=%u handle=0x%llx elapsed_us=%lld status=0x%llx\n",
                            (unsigned)current_windows_thread_id(), (unsigned long long)handle,
                            (long long)elapsed_us, (unsigned long long)result);
                        dbg_dump_exit_code("wait-return");
                }
                g_last_error = saved_error;
                errno = saved_errno;
            }
            return result;
        }
        if (interval < 0) remaining -= (u64)slice * 10000;
    }
}

/* ZwWaitForMultipleObjects: WaitType 0 is WaitAll, 1 is WaitAny. The Kernel32 wait already
 * returns the native values (STATUS_WAIT_0+n, STATUS_ABANDONED_WAIT_0+n, STATUS_USER_APC,
 * STATUS_TIMEOUT); only its failure becomes STATUS_INVALID_HANDLE. */
static u64 __attribute__((ms_abi))
impl_NtWaitForMultipleObjects(u32 count, const u64 *handles, u32 wait_type, u8 alertable, const s64 *timeout)
{
    if (!count || count > 64) return 0xC00000EFu;                  /* STATUS_INVALID_PARAMETER_1 */
    if (wait_type > 1) return 0xC00000F1u;                         /* STATUS_INVALID_PARAMETER_3 */
    u64 list[64];
    if (!native_sync_read(list, (u64)(uintptr_t)handles, count * sizeof(u64))) return NT_STATUS_ACCESS_VIOLATION;
    const u32 all = wait_type == 0;
    if (!timeout) {
        u64 result = impl_WaitForMultipleObjectsEx(count, list, all, UINT32_MAX, alertable);
        return result == UINT32_MAX ? NT_STATUS_INVALID_HANDLE : result;
    }
    s64 interval;
    if (!native_sync_read(&interval, (u64)(uintptr_t)timeout, sizeof(interval))) return NT_STATUS_ACCESS_VIOLATION;
    u64 remaining = interval < 0 ? 0u - (u64)interval : 0;
    for (;;) {
        if (interval > 0) {
            u64 now;
            impl_GetSystemTimeAsFileTime(&now);
            remaining = (u64)interval > now ? (u64)interval - now : 0;
        }
        u64 milliseconds = (remaining + 9999) / 10000;
        const u32 slice = milliseconds >= UINT32_MAX ? UINT32_MAX - 1 : (u32)milliseconds;
        u64 result = impl_WaitForMultipleObjectsEx(count, list, all, slice, alertable);
        if (result == UINT32_MAX) return NT_STATUS_INVALID_HANDLE;
        if (result != 0x102 || milliseconds == slice) return result;
        if (interval < 0) remaining -= (u64)slice * 10000;
    }
}

static u64 __attribute__((ms_abi))
impl_NtCreateEvent(u64 *handle, u32 access, const BeerSyncObjectAttributes *input,
                   u32 type, u8 initial)
{
    u32 status = beer_nt_probe_for_write(handle, sizeof(*handle), _Alignof(u64));
    if (status) return status;
    if (type > 1) return 0xC00000F2u; /* STATUS_INVALID_PARAMETER_4 */
    BeerSyncObjectAttributes attributes;
    if (input) {
        if (!native_sync_read(&attributes, (u64)(uintptr_t)input, sizeof(attributes)))
            return NT_STATUS_ACCESS_VIOLATION;
        /* OBJ_EXCLUSIVE only controls opening the object by name. An unnamed
         * event has no name by which anyone could open it. */
        if (!attributes.ObjectName) attributes.Attributes &= ~0x20u;
    }
    status = native_sync_attributes(input ? &attributes : NULL);
    if (status) return status;
    /* Handle-specific restricted rights are not yet tracked by this backend. */
    if (access != 0x1f0003u && access != 0x10000000u) return BEER_STATUS_NOT_IMPLEMENTED;
    u64 event = event_alloc(type == 0, initial != 0);
    if (!event) return 0xC000009Au; /* STATUS_INSUFFICIENT_RESOURCES */
    *handle = event;
    event_trace_use("native-create-named", event_id_from_handle(event),
                    input && attributes.ObjectName != 0);
    return NT_STATUS_SUCCESS;
}

static u64 __attribute__((ms_abi)) impl_NtSetEvent(u64 handle, s32 *previous)
{
    return event_set_with_previous(handle, previous) ? NT_STATUS_SUCCESS : NT_STATUS_INVALID_HANDLE;
}

static u64 __attribute__((ms_abi)) impl_NtResetEvent(u64 handle, s32 *previous)
{
    int id = event_id_from_handle(handle);
    if (id < 0) return NT_STATUS_INVALID_HANDLE;
    WinEvent *event = &g_events[id];
    pthread_mutex_lock(&event->mtx);
    if (previous) *previous = event->signaled != 0;
    event->signaled = 0;
    pthread_mutex_unlock(&event->mtx);
    if (event->traced) beer_event_trace("nt-reset", id, 0);
    return NT_STATUS_SUCCESS;
}

static u64 __attribute__((ms_abi)) impl_NtClearEvent(u64 handle)
{
    return impl_NtResetEvent(handle, NULL);
}

/* Current-process threads use the established guest thread-entry backend.
 * Native CREATE_SUSPENDED is bit 0, unlike Kernel32's bit 2. Extended
 * attributes, alternate stack layouts, and additional flags are not ignored. */
static u64 __attribute__((ms_abi))
impl_NtCreateThreadEx(u64 *handle, u32 access, const BeerSyncObjectAttributes *attributes,
                      u64 process, u64 start, u64 argument, u32 flags, u64 zero_bits,
                      u64 stack_size, u64 maximum_stack_size, const void *attribute_list)
{
    if (getenv("BEER_THREAD_DIAGNOSTICS"))
        fprintf(stderr, "[NTTHREAD] start=0x%llx argument=0x%llx flags=0x%x zero_bits=%llu stack=%llu maximum=%llu attributes=%p\n",
                (unsigned long long)start, (unsigned long long)argument, flags,
                (unsigned long long)zero_bits, (unsigned long long)stack_size,
                (unsigned long long)maximum_stack_size, attribute_list);
    if (attribute_list && getenv("BEER_THREAD_DIAGNOSTICS")) {
        u64 values[5];
        if (diag_peek_u64((u64)(uintptr_t)attribute_list, values, 5))
            fprintf(stderr, "[NTTHREAD] attribute-list size=%llu first={0x%llx,%llu,0x%llx,0x%llx}\n",
                    (unsigned long long)values[0], (unsigned long long)values[1],
                    (unsigned long long)values[2], (unsigned long long)values[3],
                    (unsigned long long)values[4]);
    }
    if (!handle) return NT_STATUS_ACCESS_VIOLATION;
    if (!native_is_current_process(process)) return NT_STATUS_INVALID_HANDLE;
    if (!start) return NT_STATUS_INVALID_PARAMETER;
    u32 status = native_sync_attributes(attributes);
    if (status) return status;
    if (access != 0x1fffffu && access != 0x10000000u) return BEER_STATUS_NOT_IMPLEMENTED;
    /* CREATE_SUSPENDED (1), SKIP_THREAD_ATTACH (2), HIDE_FROM_DEBUGGER (4) and
     * BYPASS_PROCESS_FREEZE (0x40) are supported. Beer has no debugger port and no
     * process freeze, so flags 4 and 0x40 have nothing to change. Loader-worker
     * and loader-init flags still fail explicitly. */
    if ((flags & ~0x47u) || zero_bits) {
        fprintf(stderr, "[NTTHREAD] NtCreateThreadEx flags=0x%x zero_bits=%llu not implemented\n",
                flags, (unsigned long long)zero_bits);
        return BEER_STATUS_NOT_IMPLEMENTED;
    }
    /* PS_ATTRIBUTE_LIST: TotalLength, then 32-byte {Attribute, Size, Value, ReturnLength}.
     * Only CLIENT_ID (an output) is supported; any other attribute fails before a thread exists. */
    u64 client_id_out = 0, client_id_return = 0;
    if (attribute_list) {
        u64 total;
        if (!native_sync_read(&total, (u64)(uintptr_t)attribute_list, sizeof(total)))
            return NT_STATUS_ACCESS_VIOLATION;
        if (total < 8 || (total - 8) % 32) return NT_STATUS_INVALID_PARAMETER;
        for (u64 off = 8; off < total; off += 32) {
            u64 entry[4];
            if (!native_sync_read(entry, (u64)(uintptr_t)attribute_list + off, sizeof(entry)))
                return NT_STATUS_ACCESS_VIOLATION;
            if (entry[0] == 0x10003u && entry[1] >= 16 && entry[2]) {   /* PS_ATTRIBUTE_CLIENT_ID */
                client_id_out = entry[2];
                client_id_return = entry[3];
                continue;
            }
            fprintf(stderr, "[NTTHREAD] NtCreateThreadEx attribute 0x%llx size %llu not implemented\n",
                    (unsigned long long)entry[0], (unsigned long long)entry[1]);
            return BEER_STATUS_NOT_IMPLEMENTED;
        }
    }
    /* StackSize is the commit and MaximumStackSize the reserve; Beer sizes one reservation. */
    u64 stack = maximum_stack_size > stack_size ? maximum_stack_size : stack_size;
    u32 tid = 0;
    u64 thread = guest_create_thread(0, stack, start, argument, (flags & 1) ? 4 : 0, &tid, (flags & 2) != 0);
    if (!thread) return 0xC000009Au; /* STATUS_INSUFFICIENT_RESOURCES */
    if (client_id_out) {
        u64 *client_id = (u64 *)(uintptr_t)client_id_out;
        client_id[0] = (u64)getpid();
        client_id[1] = tid;
        if (client_id_return) *(u64 *)(uintptr_t)client_id_return = 16;
    }
    *handle = thread;
    return NT_STATUS_SUCCESS;
}

/* ZwSuspendThread / ZwResumeThread: the Kernel32 calls, with the previous suspend count stored through the
 * optional pointer. Protection watchdogs call them as raw system calls (FH6: suspend, inspect, resume). */
static u64 native_suspend_status(void)
{
    return g_last_error == 6 ? NT_STATUS_INVALID_HANDLE : 0xC0000001u;   /* STATUS_UNSUCCESSFUL */
}
static u64 __attribute__((ms_abi)) impl_NtSuspendThread(u64 thread, u32 *previous)
{
    static __thread unsigned traces;
    beer_thread_walk_trace("NtSuspendThread", &traces);
    g_last_error = 6;
    const u64 count = impl_SuspendThread(thread);
    if ((u32)count == 0xffffffffu) return native_suspend_status();
    if (previous) *previous = (u32)count;
    return NT_STATUS_SUCCESS;
}
static u64 __attribute__((ms_abi)) impl_NtResumeThread(u64 thread, u32 *previous)
{
    g_last_error = 6;
    const u64 count = impl_ResumeThread(thread);
    if ((u32)count == 0xffffffffu) return native_suspend_status();
    if (previous) *previous = (u32)count;
    return NT_STATUS_SUCCESS;
}

/* ZwTerminateProcess: the current process (NtCurrentProcess) or a child process handle, through TerminateProcess.
 * A NULL handle (ntdll's "every thread but this one" step of process exit) is not modelled and fails explicitly. */
static u64 __attribute__((ms_abi)) impl_NtTerminateProcess(u64 process, u32 status)
{
    if (!process) return BEER_STATUS_NOT_IMPLEMENTED;
    if (process == (u64)-1) {
        fprintf(stderr, "[NTPROC] NtTerminateProcess(self, 0x%x) on thread %u\n", status, (unsigned)current_windows_thread_id());
        dbg_dump_guest_callchain("NtTerminateProcess");
        dbg_dump_exit_code("NtTerminateProcess");
    }
    return impl_TerminateProcess(process, status) ? NT_STATUS_SUCCESS : NT_STATUS_INVALID_HANDLE;
}

/* ZwOpenThread: a current-process CLIENT_ID opens the same handle OpenThread gives.
 * Opening by object name and other processes' threads fail explicitly. */
static u64 __attribute__((ms_abi))
impl_NtOpenThread(u64 *handle, u32 access, const BeerSyncObjectAttributes *attributes, const u64 *client_id)
{
    if (!handle) return NT_STATUS_ACCESS_VIOLATION;
    BeerSyncObjectAttributes object;
    if (!attributes || !native_sync_read(&object, (u64)(uintptr_t)attributes, sizeof(object)))
        return NT_STATUS_ACCESS_VIOLATION;
    if (object.ObjectName) return client_id ? 0xC0000030u /* INVALID_PARAMETER_MIX */ : BEER_STATUS_NOT_IMPLEMENTED;
    if (!client_id) return NT_STATUS_INVALID_PARAMETER;
    u64 cid[2];
    if (!native_sync_read(cid, (u64)(uintptr_t)client_id, sizeof(cid))) return NT_STATUS_ACCESS_VIOLATION;
    if ((cid[0] && cid[0] != (u64)getpid()) || !cid[1] || cid[1] > UINT32_MAX)
        return 0xC000000Bu; /* STATUS_INVALID_CID */
    u64 thread = impl_OpenThread(access, (object.Attributes & 2u) != 0 /* OBJ_INHERIT */, (u32)cid[1]);
    if (!thread) return 0xC000000Bu;
    *handle = thread;
    return NT_STATUS_SUCCESS;
}
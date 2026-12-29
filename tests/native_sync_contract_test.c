#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>

static _Atomic u32 thread_calls;
static u64 __attribute__((ms_abi)) thread_probe(u64 argument)
{
    assert(argument == 0x12345678);
    atomic_fetch_add(&thread_calls, 1);
    return 42;
}

static void *wait_with_caller_array(void *handles)
{
    return (void *)(uintptr_t)beer_wait_multiple_raw(1, handles, 0, 5000);
}

static void *wait_on_native_event(void *arg)
{
    const s64 timeout = -50000000; /* five seconds */
    const u64 event = *(const u64 *)arg;
    return (void *)(uintptr_t)impl_NtWaitForSingleObject(event, 0, &timeout);
}

static void native_single_event_deadline_test(void)
{
    u64 event = 0;
    assert(impl_NtCreateEvent(&event, 0x1f0003, NULL, 0, 0) == 0);
    const s64 interval = -200000; /* twenty milliseconds */
    struct timespec before, after;
    assert(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    assert(impl_NtWaitForSingleObject(event, 0, &interval) == 0x102);
    assert(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    assert((after.tv_sec - before.tv_sec) * INT64_C(1000000000) +
           after.tv_nsec - before.tv_nsec >= INT64_C(20000000));

    const int id = event_id_from_handle(event);
    assert(id >= 0);
    pthread_t waiter;
    assert(pthread_create(&waiter, NULL, wait_on_native_event, &event) == 0);
    assert(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    for (;;) {
        pthread_mutex_lock(&g_events[id].mtx);
        const u32 blocked = g_events[id].waiter_count;
        pthread_mutex_unlock(&g_events[id].mtx);
        if (blocked) break;
        assert(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
        assert(after.tv_sec - before.tv_sec < 4);
        sched_yield();
    }
    s32 previous = -1;
    assert(impl_NtSetEvent(event, &previous) == 0 && previous == 0);
    void *result = (void *)1;
    assert(pthread_join(waiter, &result) == 0 && result == NULL);
    const s64 poll = 0;
    assert(impl_NtWaitForSingleObject(event, 0, &poll) == 0); /* manual-reset remains set */
    assert(beer_NtClose(event) == 0);
}

static void wait_handle_snapshot_test(void)
{
    const u64 event = impl_CreateEventA(0, 1, 0, 0);
    u64 *handles = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(event && handles != MAP_FAILED);
    *handles = event;
    assert(wait_global_wake());
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, wait_with_caller_array, handles));
    const u64 start = beer_wait_now_ms();
    while (!atomic_load(&g_wait_multi_waiters)) {
        assert(beer_wait_now_ms() - start < 2000);
        sched_yield();
    }
    assert(!mprotect(handles, 4096, PROT_NONE));
    assert(impl_SetEvent(event));
    void *result;
    assert(!pthread_join(thread, &result) && result == NULL);
    assert(!munmap(handles, 4096) && impl_CloseHandle(event));
    puts("multiple wait caller-array snapshot: PASS");
}

int main(void)
{
    unsetenv("BEER_WAIT_PER_OBJECT");
    unsetenv("BEER_WAIT_GLOBAL_WAKE");
    wait_handle_snapshot_test();
    native_single_event_deadline_test();
    {   /* WaitForMultipleObjects(bWaitAll): returns only when every object is signaled, and then takes them all
         * (FH6's frame pipeline waits on {manual signaled, manual unsignaled, semaphore}). */
        u64 a = impl_CreateEventA(0, 1, 1, 0), b = impl_CreateEventA(0, 1, 0, 0);
        u64 sem = impl_CreateSemaphoreA(0, 1, 10, 0);
        u64 set[3] = { a, b, sem };
        assert(a && b && sem);
        assert(impl_WaitForMultipleObjects(3, set, 1, 50) == 0x102);
        assert(impl_WaitForMultipleObjects(3, set, 1, 0) == 0x102);
        assert(impl_WaitForSingleObject(sem, 0) == 0);              /* the semaphore was not taken */
        assert(impl_ReleaseSemaphore(sem, 1, NULL));
        assert(impl_SetEvent(b));
        assert(impl_WaitForMultipleObjects(3, set, 1, 50) == 0);
        assert(impl_WaitForSingleObject(sem, 0) == 0x102);          /* taken by the wait-all */
        impl_CloseHandle(a); impl_CloseHandle(b); impl_CloseHandle(sem);
        puts("wait-all: PASS");
    }
    {   /* A mutex in a WaitForMultipleObjects array (it used to be WAIT_FAILED): signaled while unowned or owned by
         * the caller, taken by the wait. */
        u64 mutex = impl_CreateMutexW(0, 0, NULL), ev = impl_CreateEventA(0, 1, 0, 0);
        u64 set[2] = { ev, mutex };
        assert(mutex && ev);
        assert(impl_WaitForMultipleObjects(2, set, 0, 0) == 1);     /* wait-any: the mutex, now owned once */
        assert(impl_WaitForMultipleObjects(2, set, 1, 0) == 0x102); /* wait-all: the event is unsignaled, nothing taken */
        assert(impl_ReleaseMutex(mutex));
        assert(!impl_ReleaseMutex(mutex));                          /* the failed wait-all did not take it again */
        assert(impl_SetEvent(ev));
        assert(impl_WaitForMultipleObjects(2, set, 1, 0) == 0);     /* wait-all takes the mutex */
        assert(impl_ReleaseMutex(mutex) && !impl_ReleaseMutex(mutex));
        impl_CloseHandle(mutex); impl_CloseHandle(ev);
        puts("mutex in a multiple wait: PASS");
    }
    {   /* Global* on GlobalAlloc memory, and the window-text and COM entries that were quiet stubs. */
        const u64 h = impl_GlobalAlloc(0x42, 100);                  /* GHND */
        assert(h && ((u64(__attribute__((ms_abi)) *)(u64))find_impl("GlobalLock"))(h) == h);
        assert(((u64(__attribute__((ms_abi)) *)(u64))find_impl("GlobalSize"))(h) >= 100);
        const u64 h2 = ((u64(__attribute__((ms_abi)) *)(u64, u64, u32))find_impl("GlobalReAlloc"))(h, 5000, 0x42);
        assert(h2 && ((u64(__attribute__((ms_abi)) *)(u64))find_impl("GlobalSize"))(h2) >= 5000);
        assert(((u64(__attribute__((ms_abi)) *)(u64))find_impl("GlobalUnlock"))(h2) == 1 || g_last_error == 0);
        assert(impl_GlobalFree((void *)h2) == 0);
        assert(find_impl("GetWindowTextW") == (ImplFn)impl_GetWindowTextW);
        assert(find_impl("GetWindowTextLengthW") == (ImplFn)impl_GetWindowTextLengthW);
        u8 clsid[16]; memset(clsid, 0xcc, sizeof(clsid));
        assert(((u64(__attribute__((ms_abi)) *)(const u16 *, void *))find_impl("CLSIDFromProgID"))(u"No.Such", clsid) == 0x800401F3u);
        assert(clsid[0] == 0 && clsid[15] == 0);
        void *info = (void *)1;
        assert(((u64(__attribute__((ms_abi)) *)(u32, void **))find_impl("GetErrorInfo"))(0, &info) == 1 && !info);
        puts("Global*, window text, COM stubs: PASS");
    }
    {   /* A non-ASCII file name: create, stat, find and delete through the wide API (it was refused with error
         * 1113, and GetFileAttributesW masked the characters off). */
        char dir[] = "/tmp/beer-utf8-test-XXXXXX";
        assert(mkdtemp(dir));
        u16 path[128], pattern[128]; size_t i = 0;
        path[i++] = 'Z'; path[i++] = ':';
        for (const char *c = dir; *c; ++c) path[i++] = (u16)(*c == '/' ? '\\' : *c);
        memcpy(pattern, path, i * sizeof(u16));
        size_t j = i;
        pattern[j++] = '\\'; pattern[j++] = '*'; pattern[j] = 0;
        const u16 name[] = { '\\', 0x00e9, 0x4e16, 0x754c, 0xd83d, 0xde00, '.', 't', 'x', 't', 0 };   /* e-acute, CJK, emoji */
        memcpy(path + i, name, sizeof(name));
        const u64 file = impl_CreateFileW(path, 0x40000000u, 0, 0, 2 /* CREATE_ALWAYS */, 0x80, 0);
        assert(file != INVALID_HANDLE_VALUE64);
        impl_CloseHandle(file);
        char host[256];
        snprintf(host, sizeof(host), "%s/\xc3\xa9\xe4\xb8\x96\xe7\x95\x8c\xf0\x9f\x98\x80.txt", dir);
        assert(access(host, F_OK) == 0);                            /* the host name is the UTF-8 form */
        assert(impl_GetFileAttributesW(path) != 0xFFFFFFFFu);
        assert(impl_PathFileExistsW(path));
        u8 found[592];
        const u64 find = ((u64(__attribute__((ms_abi)) *)(const u16 *, void *))find_impl("FindFirstFileW"))(pattern, found);
        assert(find != INVALID_HANDLE_VALUE64);
        int seen = 0;
        do { seen |= !memcmp(found + 44, name + 1, sizeof(name) - sizeof(u16)); }
        while (((u64(__attribute__((ms_abi)) *)(u64, void *))find_impl("FindNextFileW"))(find, found));
        ((u64(__attribute__((ms_abi)) *)(u64))find_impl("FindClose"))(find);
        assert(seen);                                               /* the listed name is the one that opens */
        assert(impl_DeleteFileW(path));
        assert(access(host, F_OK) != 0);
        rmdir(dir);
        puts("non-ASCII file names: PASS");
    }
    {   /* Closed semaphore slots are all reused: create two, close both, many times over (FH6 exhausted the table). */
        for (int round = 0; round < 70000; ++round) {
            u64 x = impl_CreateSemaphoreA(0, 0, 1, 0), y = impl_CreateSemaphoreA(0, 0, 1, 0);
            assert(x && y);
            assert(impl_CloseHandle(x) && impl_CloseHandle(y));
        }
        puts("semaphore slot reuse: PASS");
    }
    {   /* Swapchain frame-latency waitable: starts with the latency budget, drains to WAIT_TIMEOUT (Streamline DLSS-G
         * polls it with a zero timeout until it times out) and a Present returns at most up to the limit. */
        u64 w = beer_latency_semaphore_create(1, 16);
        assert(w);
        assert(impl_WaitForSingleObject(w, 0) == 0);
        assert(impl_WaitForSingleObject(w, 0) == 0x102);
        beer_latency_semaphore_release(w, 1);
        beer_latency_semaphore_release(w, 1);                       /* already at the limit: no second count */
        assert(impl_WaitForSingleObject(w, 0) == 0);
        assert(impl_WaitForSingleObject(w, 0) == 0x102);
        beer_latency_semaphore_close(w);
        puts("latency waitable: PASS");
    }
    {   /* Native registry services (protection code calls them as raw system calls). */
        static const char path[] = "\\Registry\\Machine\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
        u16 wpath[96]; size_t i = 0;
        for (; path[i]; ++i) wpath[i] = (u8)path[i];
        wpath[i] = 0;
        BeerNtUnicode name = { (u16)(i * 2), (u16)(i * 2 + 2), 0, (u64)(uintptr_t)wpath };
        BeerNtObjectAttributes oa = { 48, 0, 0, (u64)(uintptr_t)&name, 0x40, 0, 0, 0 };
        u64 key = 0;
        assert(impl_NtOpenKey(&key, 0x20019, &oa) == 0 && key && !(key & 3));
        static const u16 value_name[] = { 'C','u','r','r','e','n','t','B','u','i','l','d',0 };
        BeerNtUnicode value = { 24, 26, 0, (u64)(uintptr_t)value_name };
        u8 info[256]; u32 length = 0;
        assert(impl_NtQueryValueKey(key, &value, 2, info, 4, &length) == NT_STATUS_BUFFER_TOO_SMALL_REG && length > 12);
        assert(impl_NtQueryValueKey(key, &value, 2, info, 12, &length) == NT_STATUS_BUFFER_OVERFLOW_REG);
        assert(impl_NtQueryValueKey(key, &value, 2, info, sizeof(info), &length) == 0);
        assert(((u32 *)info)[1] == 1 /* REG_SZ */ && ((u32 *)info)[2] == length - 12 && ((u16 *)(info + 12))[0] == '1');
        assert(impl_NtQueryValueKey(key, &value, 0, info, sizeof(info), &length) == 0 && ((u32 *)info)[2] == 24);
        static const u16 missing[] = { 'N','o','p','e',0 };
        BeerNtUnicode none = { 8, 10, 0, (u64)(uintptr_t)missing };
        assert(impl_NtQueryValueKey(key, &none, 2, info, sizeof(info), &length) == NT_STATUS_OBJECT_NAME_NOT_FOUND);
        assert(impl_NtQueryKey(key, 2, info, sizeof(info), &length) == 0 && length == 44);
        assert(beer_NtClose(key) == 0);
        assert(beer_NtClose(key) != 0);                    /* closed */
        puts("native registry: PASS");
    }
    {   /* App-model name helpers (GDK runtime) and the unpackaged-process answers. */
        static const char full_a[] = "Microsoft.GamingServices_39.118.30001.0_x64__8wekyb3d8bbwe";
        u16 full[96], out[96], pub[32]; size_t i = 0;
        for (; full_a[i]; ++i) full[i] = (u8)full_a[i];
        full[i] = 0;
        u32 length = 0;
        assert(impl_PackageFamilyNameFromFullName(full, &length, NULL) == 122 && length == 39);
        assert(impl_PackageFamilyNameFromFullName(full, &length, out) == 0);
        static const char family_a[] = "Microsoft.GamingServices_8wekyb3d8bbwe";
        for (i = 0; family_a[i]; ++i) assert(out[i] == (u8)family_a[i]);
        assert(!out[i]);
        u32 name_length = 96, pub_length = 32;
        assert(impl_PackageNameAndPublisherIdFromFamilyName(out, &name_length, full, &pub_length, pub) == 0);
        assert(name_length == 25 && pub_length == 14 && full[24] == 0 && pub[0] == '8');
        length = 5;
        assert(impl_GetCurrentPackagePath2(0, &length, out) == APPMODEL_ERROR_NO_PACKAGE && length == 5);   /* untouched */
        puts("appmodel names: PASS");
    }
    {   /* Named semaphores: one object per name; opening a name nobody created fails (ERROR_FILE_NOT_FOUND). */
        static const u16 name[] = { 'L','o','c','a','l','\\','B','e','e','r','S','e','m',0 };
        static const u16 plain[] = { 'B','e','e','r','S','e','m',0 };
        assert(impl_OpenSemaphoreW(0x1f0003, 0, (u64)(uintptr_t)plain) == 0 && g_last_error == 2);
        const u64 a = impl_CreateSemaphoreW(0, 1, 5, (u64)(uintptr_t)name);
        assert(a && g_last_error == 0);
        const u64 b = impl_OpenSemaphoreW(0x1f0003, 0, (u64)(uintptr_t)plain);
        assert(b == a);
        const u64 c = impl_CreateSemaphoreW(0, 0, 5, (u64)(uintptr_t)plain);
        assert(c == a && g_last_error == 183);
        assert(impl_WaitForSingleObject(b, 0) == 0);                  /* the count is shared */
        assert(impl_WaitForSingleObject(a, 0) == 0x102);
        assert(impl_CloseHandle(a) && impl_CloseHandle(c));
        assert(impl_ReleaseSemaphore(b, 1, NULL));                      /* still alive through b */
        assert(impl_CloseHandle(b));
        assert(impl_OpenSemaphoreW(0x1f0003, 0, (u64)(uintptr_t)plain) == 0 && g_last_error == 2);
        puts("named semaphores: PASS");
    }
    {   /* SHCreateStreamOnFile: a file-backed IStream (MSXML loads documents from paths through it). */
        typedef u64 (__attribute__((ms_abi)) *Fn)(void *, ...);
        char host[] = "/tmp/beer-stream-test-XXXXXX";
        const int fd = mkstemp(host);
        assert(fd >= 0);
        close(fd);
        u16 path[96]; size_t i = 0;
        path[i++] = 'Z'; path[i++] = ':';
        for (const char *c = host; *c; ++c) path[i++] = (u16)(*c == '/' ? '\\' : *c);
        path[i] = 0;
        void *stream = NULL;
        assert(beer_SHCreateStreamOnFileW(path, 0x1002 /* CREATE|READWRITE */, &stream) == 0 && stream);
        const u64 *vt = *(const u64 *const *)stream;
        u32 done = 0;
        assert(((Fn)vt[4])(stream, "hello stream", 12, &done) == 0 && done == 12);          /* Write */
        u64 position = 99;
        assert(((Fn)vt[5])(stream, (s64)0, 0u, &position) == 0 && position == 0);        /* Seek SET 0 */
        char text[32] = {0};
        assert(((Fn)vt[3])(stream, text, 32u, &done) == 1 && done == 12 && !memcmp(text, "hello stream", 12));
        BeerStatStg st;
        assert(((Fn)vt[12])(stream, &st, 1u) == 0 && st.size == 12 && st.type == 2);        /* Stat NONAME */
        assert(((Fn)vt[2])(stream) == 0);                                                   /* last Release */
        assert(beer_SHCreateStreamOnFileW(path, 0 /* READ */, &stream) == 0);
        vt = *(const u64 *const *)stream;
        assert(((Fn)vt[4])(stream, "x", 1, &done) == 0x80030005u);                          /* read-only */
        ((Fn)vt[2])(stream);
        unlink(host);
        assert(beer_SHCreateStreamOnFileW(path, 0, &stream) == 0x80070002u && !stream);       /* missing file */
        puts("file stream: PASS");
    }
    {   /* FormatMessage: inserts, ALLOCATE_BUFFER (the buffer argument receives a LocalAlloc pointer), sizes. */
        static const u16 fmt[] = { 'v','=','%','1','!','d','!',' ','n','=','%','2','%','n',0 };
        static const u16 name[] = { 'x','m','l',0 };
        u64 args[2] = { (u64)(s64)-7, (u64)(uintptr_t)name };
        u16 out[64];
        assert(impl_FormatMessageW(FM_FROM_STRING | FM_ARGUMENT_ARRAY, (u64)(uintptr_t)fmt, 0, 0, out, 64, (u64)(uintptr_t)args) == 12);
        static const u16 want[] = { 'v','=','-','7',' ','n','=','x','m','l','\r','\n',0 };
        assert(!memcmp(out, want, sizeof(want)));
        u16 *allocated = NULL;
        assert(impl_FormatMessageW(FM_FROM_STRING | FM_ARGUMENT_ARRAY | FM_ALLOCATE_BUFFER, (u64)(uintptr_t)fmt, 0, 0,
                                   (u16 *)&allocated, 0, (u64)(uintptr_t)args) == 12 && allocated && allocated[2] == '-');
        assert(impl_FormatMessageW(FM_FROM_STRING | FM_ARGUMENT_ARRAY, (u64)(uintptr_t)fmt, 0, 0, out, 5, (u64)(uintptr_t)args) == 0 &&
               g_last_error == 122);
        assert(impl_FormatMessageW(FM_FROM_STRING | FM_IGNORE_INSERTS, (u64)(uintptr_t)fmt, 0, 0, out, 64, 0) > 0 &&
               out[2] == '%' && out[3] == '1');
        char narrow[64];
        assert(impl_FormatMessageA(FM_FROM_SYSTEM, 0, 2, 0, narrow, 64, 0) > 0 && strstr(narrow, "cannot find the file"));
        assert(impl_FormatMessageW(FM_FROM_SYSTEM, 0, 0x12345, 0, out, 64, 0) == 0 && g_last_error == 317);
        puts("format message: PASS");
    }
    /* The established worker backend initializes TLS from the process PE. */
    static u8 image[4096];
    g_img = image;
    ((DosHdr *)image)->magic = MZ_MAGIC;
    ((DosHdr *)image)->lfanew = sizeof(DosHdr);
    NtHdrs64 *nt = (NtHdrs64 *)(image + sizeof(DosHdr));
    nt->sig = PE_SIG;
    nt->opt.magic = PE32PLUS;
    for (u32 type = 0; type < 2; ++type) {
        u64 event = 0;
        BeerSyncObjectAttributes attributes = { .Length = 48, .Attributes = 0x20 }; /* OBJ_EXCLUSIVE */
        assert(!impl_NtCreateEvent(&event, 0x1f0003, &attributes, type, 0));
        assert(event && impl_WaitForSingleObject(event, 0) == 0x102);
        s32 previous = -1;
        assert(!impl_NtSetEvent(event, &previous) && previous == 0);
        assert(!impl_NtSetEvent(event, &previous) && previous == 1);
        assert(impl_WaitForSingleObject(event, 0) == 0);
        assert(impl_WaitForSingleObject(event, 0) == (type ? 0x102 : 0));
        assert(impl_SetEvent(event));
        assert(!impl_NtResetEvent(event, &previous) && previous == 1);
        assert(!impl_NtResetEvent(event, &previous) && previous == 0);
        assert(impl_WaitForSingleObject(event, 0) == 0x102);
        assert(impl_SetEvent(event) && !impl_NtClearEvent(event));
        assert(impl_WaitForSingleObject(event, 0) == 0x102);
        assert(beer_NtClose(event) == 0);
        previous = -1;
        assert(impl_NtSetEvent(event, &previous) == NT_STATUS_INVALID_HANDLE && previous == -1);
        assert(impl_NtResetEvent(event, &previous) == NT_STATUS_INVALID_HANDLE && previous == -1);
        assert(!impl_NtCreateEvent(&event, 0x1f0003, NULL, type, 1));
        assert(impl_WaitForSingleObject(event, 0) == 0);
        assert(impl_CloseHandle(event));
    }
    u64 output = 0x1234;
    BeerSyncObjectAttributes attributes = { .Length = 48, .ObjectName = 1 };
    assert(impl_NtCreateEvent(&output, 0x1f0003, &attributes, 0, 0) == BEER_STATUS_NOT_IMPLEMENTED);
    attributes.ObjectName = 0;
    attributes.Length = 47;
    assert(impl_NtCreateEvent(&output, 0x1f0003, &attributes, 0, 0) == NT_STATUS_INVALID_PARAMETER);
    assert(impl_NtCreateEvent(&output, 0x1f0003, NULL, 2, 0) == 0xC00000F2u);
    assert(impl_NtCreateEvent(&output, 1, NULL, 0, 0) == BEER_STATUS_NOT_IMPLEMENTED);
    assert(output == 0x1234);
    assert(impl_NtCreateEvent(NULL, 0x1f0003, NULL, 0, 0) == NT_STATUS_ACCESS_VIOLATION);
    assert(impl_NtCreateEvent(&output, 0x1f0003, (const void *)1, 0, 0) == NT_STATUS_ACCESS_VIOLATION);
    assert(output == 0x1234);
    assert(find_impl("ZwCreateEvent") == (ImplFn)impl_NtCreateEvent);
    assert(find_impl("NtSetEvent") == (ImplFn)impl_NtSetEvent);
    assert(beer_win32_syscall_register("NtCreateEvent", (BeerWin32SyscallFn)impl_NtCreateEvent) == 0x48);
    assert(beer_win32_syscall_register("NtSetEvent", (BeerWin32SyscallFn)impl_NtSetEvent) == 0xe);
    assert(beer_win32_syscall_supported(0x48) && beer_win32_syscall_supported(0xe));
    assert(beer_win32_syscall_register("NtCreateThreadEx", (BeerWin32SyscallFn)impl_NtCreateThreadEx) == 0xc2);
    u64 thread = 0;
    assert(!impl_NtCreateThreadEx(&thread, 0x1fffff, NULL, UINT64_MAX,
                                 (u64)(uintptr_t)thread_probe, 0x12345678, 1, 0, 0, 0, NULL));
    assert(thread && !atomic_load(&thread_calls));
    assert(impl_WaitForSingleObject(thread, 0) == 0x102);
    /* A suspended thread takes an affinity mask before it runs (PlayFab Multiplayer pins its worker, then resumes). */
    assert(impl_SetThreadAffinityMask(thread, 1) != 0);
    assert(impl_SetThreadAffinityMask(thread, 1) == 1);
    assert(impl_ResumeThread(thread) == 1);
    assert(impl_WaitForSingleObject(thread, 5000) == 0);
    u32 exit_code = 0;
    assert(impl_GetExitCodeThread(thread, &exit_code) && exit_code == 42);
    assert(atomic_load(&thread_calls) == 1);
    assert(impl_CloseHandle(thread));
    thread = 0x1234;
    assert(impl_NtCreateThreadEx(&thread, 0x1fffff, NULL, 1,
                                (u64)(uintptr_t)thread_probe, 0, 0, 0, 0, 0, NULL) == NT_STATUS_INVALID_HANDLE);
    /* LOADER_WORKER (0x10) and unknown attributes still fail before a thread exists. */
    assert(impl_NtCreateThreadEx(&thread, 0x1fffff, NULL, UINT64_MAX,
                                (u64)(uintptr_t)thread_probe, 0, 0x10, 0, 0, 0, NULL) == BEER_STATUS_NOT_IMPLEMENTED);
    u64 bad_list[5] = { 40, 0x20007, 8, 0, 0 };
    assert(impl_NtCreateThreadEx(&thread, 0x1fffff, NULL, UINT64_MAX,
                                (u64)(uintptr_t)thread_probe, 0, 0, 0, 0, 0, bad_list) == BEER_STATUS_NOT_IMPLEMENTED);
    assert(thread == 0x1234);
    assert(atomic_load(&thread_calls) == 1);

    /* FH6's flags: HIDE_FROM_DEBUGGER | BYPASS_PROCESS_FREEZE, plus SKIP_THREAD_ATTACH,
     * with a reserve size and a CLIENT_ID output attribute. */
    u64 client_id[2] = { 0, 0 }, client_id_length = 0;
    u64 list[5] = { 40, 0x10003, sizeof(client_id), (u64)(uintptr_t)client_id, (u64)(uintptr_t)&client_id_length };
    assert(!impl_NtCreateThreadEx(&thread, 0x1fffff, NULL, UINT64_MAX,
                                 (u64)(uintptr_t)thread_probe, 0x12345678, 0x47, 0, 0, 0x100000, list));
    assert(client_id[0] == (u64)getpid() && client_id[1] && client_id_length == 16);
    u32 previous_count = 99;
    assert(find_impl("NtResumeThread") == (ImplFn)impl_NtResumeThread);
    assert(!impl_NtResumeThread(thread, &previous_count) && previous_count == 1);
    assert(impl_NtSuspendThread(0x1234, NULL) == NT_STATUS_INVALID_HANDLE);
    assert(impl_WaitForSingleObject(thread, 5000) == 0);
    assert(atomic_load(&thread_calls) == 2);

    /* NtOpenThread by CLIENT_ID reaches the same thread object. */
    BeerSyncObjectAttributes object = { .Length = sizeof(object) };
    u64 opened = 0;
    assert(find_impl("NtOpenThread") == (ImplFn)impl_NtOpenThread);
    assert(beer_win32_syscall_register("NtOpenThread", (BeerWin32SyscallFn)impl_NtOpenThread) == 0x12f);
    assert(!impl_NtOpenThread(&opened, 0x1fffff, &object, client_id) && opened);
    assert(impl_GetExitCodeThread(opened, &exit_code) && exit_code == 42);
    u64 other_process[2] = { (u64)getpid() + 1, client_id[1] };
    assert(impl_NtOpenThread(&opened, 0x1fffff, &object, other_process) == 0xC000000Bu);
    assert(impl_CloseHandle(opened));
    assert(impl_CloseHandle(thread));
    assert(find_impl("ZwCreateThreadEx") == (ImplFn)impl_NtCreateThreadEx);
    /* NtWaitForMultipleObjects: WaitAny returns the signalled index; a zero relative timeout polls. */
    assert(find_impl("NtWaitForMultipleObjects") == (ImplFn)impl_NtWaitForMultipleObjects);
    assert(beer_win32_syscall_register("NtWaitForMultipleObjects", (BeerWin32SyscallFn)impl_NtWaitForMultipleObjects) == 0x5b);
    u64 pair[2] = { 0, 0 };
    BeerSyncObjectAttributes plain = { .Length = sizeof(plain) };
    assert(!impl_NtCreateEvent(&pair[0], 0x1f0003, &plain, 0, 0));
    assert(!impl_NtCreateEvent(&pair[1], 0x1f0003, &plain, 0, 0));
    /* Windows handle values are multiples of 4; OVERLAPPED.hEvent | 1 is a tag (no completion-port packet). */
    assert(!(pair[0] & 3) && !(pair[1] & 3));
    s64 zero = 0;
    assert(impl_NtWaitForMultipleObjects(2, pair, 1, 0, &zero) == 0x102);
    assert(!impl_NtSetEvent(pair[1], NULL));
    assert(impl_NtWaitForMultipleObjects(2, pair, 1, 0, &zero) == 1);
    assert(impl_NtWaitForMultipleObjects(2, pair, 0, 0, &zero) == 0x102);
    assert(!impl_NtSetEvent(pair[0], NULL));
    assert(impl_NtWaitForMultipleObjects(2, pair, 0, 0, NULL) == 0);
    assert(impl_NtWaitForMultipleObjects(0, pair, 1, 0, &zero) == 0xC00000EFu);
    assert(impl_NtWaitForMultipleObjects(2, pair, 2, 0, &zero) == 0xC00000F1u);
    assert(impl_CloseHandle(pair[0]) && impl_CloseHandle(pair[1]));
    {   /* Windows.Gaming.Input.Gamepad: activation succeeds, no pads, Added/Removed register, statics2 by QI. */
        static const u16 name[] = { 'W','i','n','d','o','w','s','.','G','a','m','i','n','g','.','I','n','p','u','t','.',
                                    'G','a','m','e','p','a','d' };
        BeerHString *class_id = NULL;
        assert(!impl_WindowsCreateString(name, sizeof(name) / 2, &class_id));
        static const u8 iid_statics[16] = { 0x29,0xe5,0xbc,0x8b,0x9c,0xd4,0xe9,0x39,0x95,0x60,0xe4,0x7d,0xde,0x96,0xb7,0xc8 };
        static const u8 iid_statics2[16] = { 0xc5,0x6d,0x67,0x42,0x56,0x08,0xc4,0x47,0x92,0x13,0xb3,0x95,0x50,0x4c,0x3a,0x3c };
        static const u8 iid_iterable[16] = { 0xa0,0x2b,0x13,0x47,0x17,0x6b,0xd2,0x5c,0xa8,0xbd,0xb5,0xd3,0x44,0x3c,0xcb,0x13 };
        void **statics = NULL;
        assert(!impl_RoGetActivationFactory(class_id, iid_statics, (void **)&statics) && statics);
        typedef u64 (__attribute__((ms_abi)) *AddEvent)(void *, void *, s64 *);
        typedef u64 (__attribute__((ms_abi)) *GetOut)(void *, void **);
        typedef u64 (__attribute__((ms_abi)) *GetU32)(void *, u32 *);
        typedef u64 (__attribute__((ms_abi)) *Query)(void *, const u8 *, void **);
        void *const *vt = *(void *const **)statics;
        s64 token = 0;
        assert(!((AddEvent)vt[6])(statics, (void *)statics, &token) && token);
        void **pads = NULL;
        assert(!((GetOut)vt[10])(statics, (void **)&pads) && pads);
        u32 size = 99;
        assert(!((GetU32)(*(void *const **)pads)[7])(pads, &size) && size == 0);
        void **iterable = NULL, **iterator = NULL;
        assert(!((Query)(*(void *const **)pads)[0])(pads, iid_iterable, (void **)&iterable) && iterable);
        assert(!((GetOut)(*(void *const **)iterable)[6])(iterable, (void **)&iterator) && iterator);
        u8 has = 1;
        assert(!((u64 (__attribute__((ms_abi)) *)(void *, u8 *))(*(void *const **)iterator)[7])(iterator, &has) && !has);
        void *statics2 = NULL;
        assert(!((Query)vt[0])(statics, iid_statics2, &statics2) && statics2 && statics2 != (void *)statics);
        impl_WindowsDeleteString(class_id);
    }
    {   /* SpeechSynthesizer statics: one default voice, also the only AllVoices entry. */
        static const u16 name[] = { 'W','i','n','d','o','w','s','.','M','e','d','i','a','.','S','p','e','e','c','h',
            'S','y','n','t','h','e','s','i','s','.','S','p','e','e','c','h','S','y','n','t','h','e','s','i','z','e','r' };
        static const u8 iid_voices[16] = { 0xcc,0x6e,0x52,0x7d,0x33,0x75,0x3f,0x4c,0x85,0xbe,0x88,0x8c,0x2b,0xae,0xeb,0xdc };
        BeerHString *class_id = NULL, *display = NULL;
        assert(!impl_WindowsCreateString(name, sizeof(name) / 2, &class_id));
        void **statics = NULL, **all = NULL, **voice = NULL, **first = NULL;
        assert(!impl_RoGetActivationFactory(class_id, iid_voices, (void **)&statics) && statics);
        typedef u64 (__attribute__((ms_abi)) *GetOut)(void *, void **);
        typedef u64 (__attribute__((ms_abi)) *GetAt)(void *, u32, void **);
        assert(!((GetOut)(*(void *const **)statics)[6])(statics, (void **)&all) && all);
        assert(!((GetOut)(*(void *const **)statics)[7])(statics, (void **)&voice) && voice);
        assert(!((GetAt)(*(void *const **)all)[6])(all, 0, (void **)&first) && first == voice);
        assert(!((GetOut)(*(void *const **)voice)[6])(voice, (void **)&display) && display);
        impl_WindowsDeleteString(display);
        impl_WindowsDeleteString(class_id);
    }
    {   /* Free-threaded marshaler: standalone and aggregated (IMarshal delegates IUnknown to the outer object). */
        typedef u64 (__attribute__((ms_abi)) *Qi)(void *, const u8 *, void **);
        typedef u64 (__attribute__((ms_abi)) *Unk)(void *);
        void *ftm = NULL, *marshal = NULL, *unk = NULL;
        assert(beer_CoCreateFreeThreadedMarshaler(NULL, NULL) == 0x80070057u);
        assert(!beer_CoCreateFreeThreadedMarshaler(NULL, &ftm) && ftm);
        assert(!((Qi)(*(u64 **)ftm)[0])(ftm, g_ftm_iid_marshal, &marshal) && marshal && marshal != ftm);
        assert(!((Qi)(*(u64 **)marshal)[0])(marshal, g_ftm_iid_unknown, &unk) && unk == ftm);
        static const u8 iid_other[16] = { 1,2,3,4 };
        void *none = (void *)1;
        assert(((Qi)(*(u64 **)ftm)[0])(ftm, iid_other, &none) == 0x80004002u && !none);
        assert(((Unk)(*(u64 **)marshal)[3])(marshal) == 0x80004001u);           /* GetUnmarshalClass: refused */
        assert(((Unk)(*(u64 **)marshal)[2])(marshal) == 2);                     /* refs: create + QI(IMarshal) + QI(IUnknown) */
        assert(((Unk)(*(u64 **)unk)[2])(unk) == 1);
        assert(((Unk)(*(u64 **)ftm)[2])(ftm) == 0);

        /* Aggregated: the outer object counts IMarshal's AddRef/Release; the inner keeps its own count. */
        static u32 outer_refs;
        static u64 outer_vtbl[3];
        struct { u64 *vtbl; } outer = { outer_vtbl };
        u64 __attribute__((ms_abi)) outer_qi(void *s, const u8 *iid, void **o) { (void)iid; *o = s; outer_refs++; return 0; }
        u64 __attribute__((ms_abi)) outer_addref(void *s) { (void)s; return ++outer_refs; }
        u64 __attribute__((ms_abi)) outer_release(void *s) { (void)s; return --outer_refs; }
        outer_vtbl[0] = (u64)(uintptr_t)outer_qi; outer_vtbl[1] = (u64)(uintptr_t)outer_addref; outer_vtbl[2] = (u64)(uintptr_t)outer_release;
        outer_refs = 1;
        void *inner = NULL, *im = NULL, *back = NULL;
        assert(!beer_CoCreateFreeThreadedMarshaler(&outer, &inner) && inner);
        assert(!((Qi)(*(u64 **)inner)[0])(inner, g_ftm_iid_marshal, &im) && outer_refs == 2);
        assert(!((Qi)(*(u64 **)im)[0])(im, g_ftm_iid_unknown, &back) && back == &outer && outer_refs == 3);
        assert(((Unk)(*(u64 **)im)[2])(im) == 2 && outer_refs == 2);
        assert(((Unk)(*(u64 **)inner)[2])(inner) == 0);
    }
    {   /* RoGetAgileReference: holds the object, Resolve is QueryInterface on it. */
        typedef u64 (__attribute__((ms_abi)) *Qi)(void *, const u8 *, void **);
        typedef u64 (__attribute__((ms_abi)) *Unk)(void *);
        void *ftm = NULL, *ref = NULL, *got = NULL, *none = (void *)1;
        static const u8 iid_other[16] = { 9,9,9,9 };
        assert(!beer_CoCreateFreeThreadedMarshaler(NULL, &ftm));
        assert(beer_RoGetAgileReference(0, iid_other, ftm, &none) == 0x80004002u && !none);
        assert(!beer_RoGetAgileReference(0, g_ftm_iid_marshal, ftm, &ref) && ref);
        assert(((Unk)(*(u64 **)ftm)[2])(ftm) == 1);                              /* the reference keeps it alive */
        assert(!((Qi)(*(u64 **)ref)[3])(ref, g_ftm_iid_unknown, &got) && got == ftm);
        assert(((Unk)(*(u64 **)got)[2])(got) == 1);
        assert(((Unk)(*(u64 **)ref)[2])(ref) == 0);                              /* frees the reference and the object */
    }
    {   /* Apartment type follows CoInitializeEx; an uninitialized thread is in the implicit MTA. */
        u32 type = 9, qual = 9;
        u64 cookie = 0;
        assert(!beer_CoGetApartmentType(&type, &qual) && type == 1 && qual == 1);
        assert(impl_CoInitializeEx(0, 2) <= 1);
        assert(!beer_CoGetApartmentType(&type, &qual) && type == 0 && qual == 0);
        impl_CoUninitialize();
        assert(!beer_CoIncrementMTAUsage(&cookie) && cookie && !beer_CoDecrementMTAUsage(cookie));
        assert(beer_CoGetApartmentType(NULL, &qual) == 0x80070057u);
    }
    {   /* BCrypt ECDSA_P256 (XAL's proof key): generate, export public/private blobs, import, sign r||s, verify; a
         * signature from the imported private key verifies with the original key, a changed hash does not. */
        static const u16 alg_name[] = { 'E','C','D','S','A','_','P','2','5','6',0 };
        static const u16 pub_blob[] = { 'E','C','C','P','U','B','L','I','C','B','L','O','B',0 };
        static const u16 priv_blob[] = { 'E','C','C','P','R','I','V','A','T','E','B','L','O','B',0 };
        u64 alg = 0, key = 0, imported = 0, pub_only = 0;
        u32 got = 0;
        u8 pub[200], priv[200], hash[32], sig[64];
        assert(beer_BCryptOpenAlgorithmProvider(&alg, alg_name, NULL, 0) == 0 && alg);
        assert(beer_BCryptGenerateKeyPair(alg, &key, 256, 0) == 0 && key);
        assert(beer_BCryptExportKey(key, 0, pub_blob, NULL, 0, &got, 0) == 0xC0000008u);   /* not finalized yet */
        assert(beer_BCryptFinalizeKeyPair(key, 0) == 0);
        assert(beer_BCryptExportKey(key, 0, pub_blob, NULL, 0, &got, 0) == 0 && got == 72);
        assert(beer_BCryptExportKey(key, 0, pub_blob, pub, sizeof(pub), &got, 0) == 0 && got == 72);
        assert(pub[0] == 'E' && pub[1] == 'C' && pub[2] == 'S' && pub[3] == '1' && pub[4] == 32);
        assert(beer_BCryptExportKey(key, 0, priv_blob, priv, sizeof(priv), &got, 0) == 0 && got == 104 && priv[3] == '2');
        assert(!memcmp(pub + 8, priv + 8, 64));
        for (int i = 0; i < 32; ++i) hash[i] = (u8)(i * 7 + 1);
        assert(beer_BCryptImportKeyPair(alg, 0, priv_blob, &imported, priv, 104, 0) == 0 && imported);
        assert(beer_BCryptSignHash(imported, NULL, hash, 32, NULL, 0, &got, 0) == 0 && got == 64);
        assert(beer_BCryptSignHash(imported, NULL, hash, 32, sig, sizeof(sig), &got, 0) == 0 && got == 64);
        assert(beer_BCryptVerifySignature(key, NULL, hash, 32, sig, 64, 0) == 0);
        assert(beer_BCryptImportKeyPair(alg, 0, pub_blob, &pub_only, pub, 72, 0) == 0);
        assert(beer_BCryptVerifySignature(pub_only, NULL, hash, 32, sig, 64, 0) == 0);
        hash[0] ^= 1;
        assert(beer_BCryptVerifySignature(pub_only, NULL, hash, 32, sig, 64, 0) == 0xC000A000u);
        assert(beer_BCryptSignHash(pub_only, NULL, hash, 32, sig, sizeof(sig), &got, 0) == 0xC000000Du);  /* no private part */
        assert(beer_BCryptImportKeyPair(alg, 0, priv_blob, &imported, pub, 72, 0) == 0xC000000Du);         /* wrong magic */
        assert(beer_BCryptDestroyKey(pub_only) == 0 && beer_BCryptDestroyKey(key) == 0);
        assert(beer_BCryptCloseAlgorithmProvider(alg, 0) == 0);
        puts("bcrypt ECDSA P-256: PASS");
    }
    {   /* Credential Manager: write / read / enumerate by prefix / overwrite / delete; persisted credentials survive a
         * reload from <prefix>/beer/credentials.bin, session ones do not. */
        char dir[] = "/tmp/beer-cred-test-XXXXXX";
        assert(mkdtemp(dir));
        snprintf(g_prefix_path, sizeof(g_prefix_path), "%s", dir);
        static const u16 t1[] = { 'X','b','l','|','u','s','e','r','1',0 }, t2[] = { 'X','b','l','|','u','s','e','r','2',0 };
        static const u16 other[] = { 'O','t','h','e','r',0 }, filter[] = { 'x','B','L','|','*',0 }, kw[] = { 'k',0 };
        static const u16 user[] = { 'm','e',0 };
        u8 blob1[] = "refresh-token-1", blob2[] = "second";
        u8 attr_value[] = { 9, 8, 7 };
        u8 attr[24] = { 0 }, cred[80];
        u64 v = (u64)(uintptr_t)kw; memcpy(attr, &v, 8);
        u32 three = 3; memcpy(attr + 12, &three, 4);
        v = (u64)(uintptr_t)attr_value; memcpy(attr + 16, &v, 8);
        #define MAKE_CRED(target, blob, persist, attrs) do { memset(cred, 0, 80); u32 x = 1; memcpy(cred + 4, &x, 4);  \
            v = (u64)(uintptr_t)(target); memcpy(cred + 8, &v, 8); x = (u32)sizeof(blob) - 1; memcpy(cred + 32, &x, 4); \
            v = (u64)(uintptr_t)(blob); memcpy(cred + 40, &v, 8); x = (persist); memcpy(cred + 48, &x, 4);              \
            x = (attrs); memcpy(cred + 52, &x, 4); v = (u64)(uintptr_t)attr; memcpy(cred + 56, &v, 8);                   \
            v = (u64)(uintptr_t)user; memcpy(cred + 72, &v, 8); } while (0)
        MAKE_CRED(t1, blob1, 2, 1); assert(beer_CredWriteW(cred, 0));
        MAKE_CRED(t2, blob2, 1, 0); assert(beer_CredWriteW(cred, 0));      /* session only */
        MAKE_CRED(other, blob2, 2, 0); assert(beer_CredWriteW(cred, 0));
        u8 *read = NULL;
        assert(beer_CredReadW(t1, 1, 0, (void **)&read) && read);
        u32 size; u64 p;
        memcpy(&size, read + 32, 4); memcpy(&p, read + 40, 8);
        assert(size == sizeof(blob1) - 1 && !memcmp((void *)(uintptr_t)p, blob1, size));
        memcpy(&size, read + 52, 4); memcpy(&p, read + 56, 8);
        assert(size == 1 && ((u8 *)(uintptr_t)p)[12] == 3);
        memcpy(&p, read + 72, 8); assert(cred_wieq((const u16 *)(uintptr_t)p, user));
        beer_CredFree(read);
        assert(!beer_CredReadW(t1, 2, 0, (void **)&read) && g_last_error == 1168);           /* type is part of the key */
        u32 count = 0; void **list = NULL;
        assert(beer_CredEnumerateW(filter, 0, &count, &list) && count == 2);
        beer_CredFree(list);
        MAKE_CRED(t1, blob2, 2, 0); assert(beer_CredWriteW(cred, 0));      /* overwrite */
        assert(beer_CredEnumerateW(NULL, 0, &count, &list) && count == 3);
        beer_CredFree(list);
        /* reload from disk: the session credential is gone, the overwritten one has the new blob */
        pthread_mutex_lock(&g_cred_lock);
        while (g_creds) { BeerCred *n = g_creds->next; cred_free_one(g_creds); g_creds = n; }
        g_creds_loaded = 0;
        pthread_mutex_unlock(&g_cred_lock);
        assert(beer_CredEnumerateW(filter, 0, &count, &list) && count == 1);
        beer_CredFree(list);
        assert(beer_CredReadW(t1, 1, 0, (void **)&read));
        memcpy(&size, read + 32, 4); assert(size == sizeof(blob2) - 1);
        beer_CredFree(read);
        char path[PATH_MAX]; struct stat st;
        snprintf(path, sizeof(path), "%s/beer/credentials.bin", dir);
        assert(!stat(path, &st) && (st.st_mode & 0777) == 0600);
        assert(beer_CredDeleteW(t1, 1, 0) && !beer_CredDeleteW(t1, 1, 0) && g_last_error == 1168);
        assert(beer_CredDeleteW(other, 1, 0));
        assert(!beer_CredEnumerateW(NULL, 0, &count, &list) && g_last_error == 1168);
        #undef MAKE_CRED
        unlink(path);
        snprintf(path, sizeof(path), "%s/beer", dir); rmdir(path); rmdir(dir);
        g_prefix_path[0] = 0;
        puts("credential manager: PASS");
    }
    {   /* HSTRING buffers and string operations (XAL builds strings with WindowsPreallocateStringBuffer). */
        static const u16 hello[] = { 'h','e','l','l','o',0 }, world[] = { ' ','w','o','r','l','d',0 };
        static const u16 spaces[] = { ' ',0 }, ll[] = { 'l','l',0 }, xy[] = { 'X','Y','Z',0 };
        u16 *chars = NULL; BeerHString *buf = NULL, *s = NULL, *a = NULL, *b = NULL, *r = NULL, *t = NULL;
        u32 len = 0; s32 cmp = 9;
        assert(impl_WindowsPreallocateStringBuffer(5, &chars, &buf) == 0 && chars && buf);
        memcpy(chars, hello, 10);
        assert(impl_WindowsPromoteStringBuffer(buf, &s) == 0 && s == buf);
        assert(!memcmp((const u16 *)(uintptr_t)impl_WindowsGetStringRawBuffer(s, &len), hello, 12) && len == 5);
        assert(impl_WindowsPromoteStringBuffer(s, &r) == 0x80070057u);              /* already promoted */
        assert(impl_WindowsPreallocateStringBuffer(3, &chars, &buf) == 0 && impl_WindowsDeleteStringBuffer(buf) == 0);
        assert(impl_WindowsPreallocateStringBuffer(0, &chars, &buf) == 0 && !buf && chars && !chars[0]);
        assert(impl_WindowsPromoteStringBuffer(NULL, &r) == 0 && !r);
        assert(impl_WindowsCreateString(world, 6, &a) == 0);
        assert(impl_WindowsConcatString(s, a, &b) == 0 && impl_WindowsGetStringLen(b) == 11);
        assert(impl_WindowsCompareStringOrdinal(s, b, &cmp) == 0 && cmp == -1);
        assert(impl_WindowsCompareStringOrdinal(b, s, &cmp) == 0 && cmp == 1);
        assert(impl_WindowsCompareStringOrdinal(NULL, NULL, &cmp) == 0 && cmp == 0);
        assert(impl_WindowsSubstring(b, 6, &r) == 0 && impl_WindowsGetStringLen(r) == 5);
        impl_WindowsDeleteString(r);
        assert(impl_WindowsSubstring(b, 12, &r) == 0x8000000Bu && !r);
        assert(impl_WindowsSubstringWithSpecifiedLength(b, 1, 3, &r) == 0 && impl_WindowsGetStringLen(r) == 3);
        impl_WindowsDeleteString(r);
        assert(impl_WindowsCreateString(spaces, 1, &t) == 0);
        assert(impl_WindowsTrimStringStart(a, t, &r) == 0 && impl_WindowsGetStringLen(r) == 5);
        impl_WindowsDeleteString(r); impl_WindowsDeleteString(t);
        assert(impl_WindowsCreateString(ll, 2, &t) == 0 && impl_WindowsCreateString(xy, 3, &a) == 0);
        assert(impl_WindowsReplaceString(b, t, a, &r) == 0 && impl_WindowsGetStringLen(r) == 12);
        assert(!memcmp((const u16 *)(uintptr_t)impl_WindowsGetStringRawBuffer(r, &len), (const u16[]){ 'h','e','X','Y','Z','o' }, 12));
        impl_WindowsDeleteString(r); impl_WindowsDeleteString(t); impl_WindowsDeleteString(a);
        impl_WindowsDeleteString(b); impl_WindowsDeleteString(s);
        puts("hstring buffers and operations: PASS");
    }
    {   /* CLSID_GlobalOptions: Set/Query round-trip, out-of-range properties refused. */
        static const u8 clsid[16] = { 0x4b,3,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
        static const u8 iid[16] = { 0x5b,1,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
        void *o = NULL; u64 v = 7;
        assert(impl_CoCreateInstance(clsid, 0, 1, iid, &o) == 0 && o);
        typedef u64 (__attribute__((ms_abi)) *SetFn)(void *, u32, u64);
        typedef u64 (__attribute__((ms_abi)) *QueryFn)(void *, u32, u64 *);
        typedef u64 (__attribute__((ms_abi)) *RelFn)(void *);
        const u64 *vt = *(const u64 **)o;
        assert(((QueryFn)(uintptr_t)vt[4])(o, 1, &v) == 0 && v == 0);
        assert(((SetFn)(uintptr_t)vt[3])(o, 1, 2) == 0 && ((QueryFn)(uintptr_t)vt[4])(o, 1, &v) == 0 && v == 2);
        assert(((SetFn)(uintptr_t)vt[3])(o, 9, 2) == 0x80070057u);
        assert(((RelFn)(uintptr_t)vt[2])(o) == 0);
        puts("COM global options: PASS");
    }
    puts("native event / Kernel32 interoperability: PASS");
    return 0;
}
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

int main(void)
{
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
    puts("native event / Kernel32 interoperability: PASS");
    return 0;
}
/* Exercise the real guest ABI wrappers and Kernel32/native interoperability,
 * not a copy of the loader's dispatch logic. Unused loader code is discarded. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>
#include "pe_version_fixture.h"
#include "wow32_dll_contract.inc"
#include "wic_bitmap_contract.inc"
#include "native_fiber_contract.inc"

static int native_veh_calls;
static void crypt_binary_to_string_contract_test(void)
{
    const u8 sample[] = {0, 1, 2, 0xfd};
    const char expected[] = "-----BEGIN CERTIFICATE-----\nAAEC/Q==\n-----END CERTIFICATE-----\n";
    char out[128];
    u32 count = 0;
    assert(impl_CryptBinaryToStringA(sample, sizeof(sample), 0x80000000, NULL, &count));
    assert(count == sizeof(expected));
    --count;
    assert(!impl_CryptBinaryToStringA(sample, sizeof(sample), 0x80000000, out, &count));
    assert(g_last_error == 234 && count == sizeof(expected));
    assert(impl_CryptBinaryToStringA(sample, sizeof(sample), 0x80000000, out, &count));
    assert(count == sizeof(expected) - 1 && !strcmp(out, expected));
    u8 long_sample[49] = {0};
    count = sizeof(out);
    assert(impl_CryptBinaryToStringA(long_sample, sizeof(long_sample), 1, out, &count));
    assert(count == 72 && strspn(out, "A") == 64 && !strcmp(out + 64, "\r\nAA==\r\n"));
    count = sizeof(out);
    assert(impl_CryptBinaryToStringA(sample, sizeof(sample), 0x40000001, out, &count));
    assert(count == 8 && !strcmp(out, "AAEC/Q=="));
}

static void unwind_register_locations_contract_test(void)
{
    u8 image[128] = {0};
    const BeerRuntimeFunction function = {0x10, 0x40, 0x60};
    /* Save XMM6 at RSP+16, save R12 at RSP+8, then undo the allocation
     * and recover RBX from its push slot. */
    const u8 unwind[] = {1, 16, 6, 0, 16, 0x68, 1, 0, 10, 0xc4, 1, 0,
                         5, 0x32, 1, 0x30};
    memcpy(image + function.unwind_data, unwind, sizeof(unwind));
    _Alignas(16) u64 stack[] = {0, 12, 6, 7, 3, 0x1234};
    u64 base = (u64)(uintptr_t)image;
    u64 context[0x4d0 / 8] = {0};
    u64 locations[32] = {0}; /* Windows layout: XMM first, then integer. */
    locations[16 + 5] = (u64)(uintptr_t)&context[0xa0 / 8];
    context[0x98 / 8] = (u64)(uintptr_t)stack;
    impl_RtlVirtualUnwind(0, base, base + 0x21, (u64)(uintptr_t)&function,
                          (u64)(uintptr_t)context, NULL, NULL, (u64)(uintptr_t)locations);
    assert(context[0xf8 / 8] == stack[5]);
    assert(locations[6] == (u64)(uintptr_t)&stack[2]);
    assert(locations[16 + 3] == (u64)(uintptr_t)&stack[4]);
    assert(locations[16 + 12] == (u64)(uintptr_t)&stack[1]);
    assert(locations[16 + 5] == (u64)(uintptr_t)&context[0xa0 / 8]);
}

static void conversion_invalid_parameter_contract_test(void)
{
    assert(!beer_module_may_be_faked("icu.dll"));
    assert(!beer_module_may_be_faked("icuuc.dll"));
    assert(!beer_module_may_be_faked("icuin.dll"));
    char narrow[4] = "abc";
    u16 wide[4] = {'a', 'b', 'c', 0};
    assert(!impl_WideCharToMultiByte(65001, 0, NULL, -1, narrow, 4, NULL, NULL) && g_last_error == 87);
    assert(!impl_MultiByteToWideChar(65001, 0, NULL, -1, wide, 4) && g_last_error == 87);
    const int lengths[] = {0, -2};
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        assert(!impl_WideCharToMultiByte(65001, 0, wide, lengths[i], narrow, 4, NULL, NULL) && g_last_error == 87);
        assert(!impl_MultiByteToWideChar(65001, 0, narrow, lengths[i], wide, 4) && g_last_error == 87);
    }
    assert(!impl_WideCharToMultiByte(65001, 0, wide, -1, NULL, 4, NULL, NULL) && g_last_error == 87);
    assert(!impl_MultiByteToWideChar(65001, 0, narrow, -1, NULL, 4) && g_last_error == 87);
    assert(!impl_WideCharToMultiByte(65001, 0, wide, -1, narrow, -1, NULL, NULL) && g_last_error == 87);
    assert(!impl_MultiByteToWideChar(65001, 0, narrow, -1, wide, -1) && g_last_error == 87);
    assert(!memcmp(narrow, "abc", 4) && wide[0] == 'a' && wide[3] == 0);
    assert(impl_WideCharToMultiByte(65001, 0, wide, -1, NULL, 0, NULL, NULL) == 4);
    assert(impl_MultiByteToWideChar(65001, 0, narrow, -1, NULL, 0) == 4);
}
static void section_commit_contract_test(void)
{
    u64 section = impl_CreateFileMappingA(UINT64_MAX, NULL, 0x40, 0, 0x10000, NULL);
    assert(section);
    u8 *code = (void *)(uintptr_t)impl_MapViewOfFile(section, 0x26, 0, 0, 0x10000);
    u8 *alias = (void *)(uintptr_t)impl_MapViewOfFile(section, 0x06, 0, 0, 0x10000);
    assert(code && alias && code != alias);
    assert(impl_CloseHandle(section)); /* views own their backing after close */
    alias[0x1000] = 0x5a;
    assert(impl_VirtualAlloc(code + 0x1000, 0x1000, 0x1000, 0x20) == (u64)(uintptr_t)(code + 0x1000));
    assert(code[0x1000] == 0x5a);
    alias[0x1000] = 0xa5;
    assert(code[0x1000] == 0xa5); /* committing must not replace the MAP_SHARED view */
    assert(impl_VirtualAlloc(code + 0x1000, 0x1000, 0x1000, 0x04) == (u64)(uintptr_t)(code + 0x1000));
    code[0x1000] = 0x3c;
    assert(alias[0x1000] == 0x3c);
    assert(!impl_VirtualAlloc(alias, 0x1000, 0x1000, 0x40)); /* no executable rights on the RW view */
    assert(!impl_VirtualAlloc(code + 0xf000, 0x2000, 0x1000, 0x04)); /* crosses view end */
    assert(!impl_VirtualAlloc(code, 0x1000, 0x3000, 0x04)); /* cannot reserve over a view */
    assert(impl_UnmapViewOfFile(code) && impl_UnmapViewOfFile(alias));
    assert(!impl_VirtualAlloc(code, 0x1000, 0x1000, 0x04)); /* stale mapping is not owned */
}

static void section_duplicate_contract_test(void)
{
    u64 original = impl_CreateFileMappingA(UINT64_MAX, NULL, 4, 0, 0x10000, NULL);
    assert(original);
    u64 readonly = 0, copy = 0;
    assert(impl_DuplicateHandle(UINT64_MAX, original, UINT64_MAX, &readonly, 4, 0, 0));
    assert(readonly && readonly != original);
    assert(!impl_DuplicateHandle(UINT64_MAX, readonly, UINT64_MAX, &copy, 2, 0, 0) && g_last_error == 5);
    assert(!impl_MapViewOfFile(readonly, 2, 0, 0, 0) && g_last_error == 5);
    assert(impl_DuplicateHandle(UINT64_MAX, readonly, UINT64_MAX, &copy, 2, 0, 3));
    assert(copy && copy != readonly && copy != original);
    assert(!impl_MapViewOfFile(readonly, 4, 0, 0, 0) && g_last_error == 6);
    assert(!impl_MapViewOfFile(copy, 2, 0, 0, 0) && g_last_error == 5);
    u8 *writer = (void *)(uintptr_t)impl_MapViewOfFile(original, 2, 0, 0, 0);
    assert(writer && impl_CloseHandle(original));
    u8 *reader = (void *)(uintptr_t)impl_MapViewOfFile(copy, 4, 0, 0, 0);
    u8 *private_copy = (void *)(uintptr_t)impl_MapViewOfFile(copy, 1, 0, 0, 0);
    assert(reader && private_copy && impl_CloseHandle(copy));
    assert(mprotect(reader, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    writer[0] = 42;
    assert(reader[0] == 42 && private_copy[0] == 42);
    private_copy[0] = 77;
    assert(writer[0] == 42 && reader[0] == 42);
    assert(impl_UnmapViewOfFile(writer) && impl_UnmapViewOfFile(reader) && impl_UnmapViewOfFile(private_copy));
}

static void process_desktop_contract_test(void)
{
    static const u16 alternate[] = {'S','t','a','t','i','o','n','\\','D','e','s','k',0};
    static const u16 default_wide[] = {'D','e','f','a','u','l','t',0};
    static const u16 hostname[] = {'h','o','s','t','n','a','m','e',0};
    assert(!impl_CreateWindowStationA(NULL, 0, 0, NULL) && g_last_error == 50);
    assert(!impl_CreateWindowStationW(alternate, 0, 0, NULL) && g_last_error == 50);
    assert(impl_GetProcessWindowStation() == BEER_WINSTA_HANDLE);

    u8 startup[104] = {0}, info[24], zeros[24] = {0};
    const u32 cb = sizeof(startup);
    memcpy(startup, &cb, sizeof(cb));
    assert(!beer_startup_desktop_error(startup, 0));
    u64 name = (uintptr_t)"winsta0\\DEFAULT";
    memcpy(startup + 16, &name, sizeof(name));
    assert(!beer_startup_desktop_error(startup, 0));
    name = (uintptr_t)default_wide;
    memcpy(startup + 16, &name, sizeof(name));
    assert(!beer_startup_desktop_error(startup, 1));
    name = 1;
    memcpy(startup + 16, &name, sizeof(name));
    assert(beer_startup_desktop_error(startup, 1) == 87);
    name = (uintptr_t)"Station\\Desk";
    memcpy(startup + 16, &name, sizeof(name));
    memset(info, 0xa5, sizeof(info));
    assert(!beer_CreateProcessA("hostname", NULL, NULL, NULL, 0, 0, NULL, NULL, startup, info));
    assert(g_last_error == 50 && !memcmp(info, zeros, sizeof(info)));
    name = (uintptr_t)alternate;
    memcpy(startup + 16, &name, sizeof(name));
    memset(info, 0xa5, sizeof(info));
    assert(!beer_CreateProcessW(hostname, NULL, NULL, NULL, 0, 0, NULL, NULL, startup, info));
    assert(g_last_error == 50 && !memcmp(info, zeros, sizeof(info)));

    u8 *guest = w32_heap_alloc(256, 1);
    assert(guest);
    u32 args[10] = {[0] = (u32)(uintptr_t)(guest + 128), [8] = (u32)(uintptr_t)guest};
    *(u32 *)guest = 68;
    *(u32 *)(guest + 8) = (u32)(uintptr_t)(guest + 160);
    memcpy(guest + 128, "hostname", sizeof("hostname"));
    memcpy(guest + 160, "Station\\Desk", sizeof("Station\\Desk"));
    assert(!w32_CreateProcessA(args) && g_last_error == 50);
    memcpy(guest + 128, hostname, sizeof(hostname));
    memcpy(guest + 160, alternate, sizeof(alternate));
    assert(!w32_CreateProcessW(args) && g_last_error == 50);
    w32_heap_free(guest);
}

static void process_handle_list_child(u64 selected, u64 omitted, int ambient_file, int ambient_socket)
{
    assert(fcntl(ambient_file, F_GETFD) < 0 && errno == EBADF);
    assert(fcntl(ambient_socket, F_GETFD) < 0 && errno == EBADF);
    const char *control = getenv("_BEER_CHILD_CONTROL");
    assert(control);
    int control_fd = atoi(control);
    assert(control_fd == BEER_CHILD_TRANSFER_BASE + 1);
    assert(fcntl(BEER_CHILD_TRANSFER_BASE, F_GETFD) == 0);
    assert(beer_child_capture());
    assert(fcntl(control_fd, F_GETFD) == FD_CLOEXEC);
    assert(fcntl(BEER_CHILD_TRANSFER_BASE, F_GETFD) == FD_CLOEXEC);
    assert(send(control_fd, "X", 1, MSG_NOSIGNAL) == 1);
    beer_inherit_install();
    assert(!impl_MapViewOfFile(omitted, 4, 0, 0, 0) && g_last_error == 6);
    assert(!impl_MapViewOfFile(selected, 2, 0, 0, 0) && g_last_error == 5);
    const u8 *view = (const void *)(uintptr_t)impl_MapViewOfFile(selected, 4, 0, 0, 0);
    assert(view && view[0] == 42 && handle_is_inheritable(selected));
    assert(impl_GetStdHandle((u32)-10) == 0);
    assert(impl_GetStdHandle((u32)-11) == (u64)-11);
    assert(impl_GetStdHandle((u32)-12) == (u64)-1);
    assert(impl_GetFileType((u64)-11) == 1);
    assert(impl_UnmapViewOfFile(view) && impl_CloseHandle(selected));
}

static void current_thread_stack_limits_contract_test(void)
{
    WinTEB teb = {.StackLimit = 0x10000, .StackBase = 0x20000};
    unsigned long old_gs;
    assert(!syscall(SYS_arch_prctl, ARCH_GET_GS, &old_gs));
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, &teb));
    u64 low = 0, high = 0;
    impl_GetCurrentThreadStackLimits(&low, &high);
    assert(low == 0x10000 && high == 0x20000);
    u64 host = g_host_call_stack_base, rsp = g_dispatch_incoming_rsp;
    u64 saved_low = g_teb_guest_stack_limit, saved_high = g_teb_guest_stack_base;
    g_teb_guest_stack_limit = UINT64_C(0x100010000);
    g_teb_guest_stack_base = UINT64_C(0x100020000);
    g_dispatch_incoming_rsp = g_teb_guest_stack_limit + 0x8000;
    g_host_call_stack_base = teb.StackLimit;
    impl_GetCurrentThreadStackLimits(&low, &high);
    assert(low == g_teb_guest_stack_limit && high == g_teb_guest_stack_base);
    g_host_call_stack_base = host;
    g_dispatch_incoming_rsp = rsp;
    g_teb_guest_stack_limit = saved_low;
    g_teb_guest_stack_base = saved_high;
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, old_gs));
}

static __attribute__((ms_abi)) u64 dispatch_stack_bounds_probe(const WinTEB *teb)
{
    u64 rsp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    assert(is_current_host_call_stack_rsp(rsp));
    assert(teb->StackLimit == 0x10000 && teb->StackBase == 0x20000);
    return 0x1234;
}

static void dispatch_stack_bounds_contract_test(void)
{
    WinTEB teb = {.StackLimit = 0x10000, .StackBase = 0x20000};
    unsigned long old_gs;
    assert(!syscall(SYS_arch_prctl, ARCH_GET_GS, &old_gs));
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, &teb));
    const u64 old_host_base = g_host_call_stack_base, old_host_top = g_host_call_stack_top;
    const u64 old_real_top = g_host_call_stack_real_top;
    const u64 old_guest_base = g_teb_guest_stack_base, old_guest_limit = g_teb_guest_stack_limit;
    const u64 old_guest_rsp = g_saved_guest_rsp;
    const unsigned char old_selector = beer_win32_syscall_selector;
    const int slot = MAX_STUBS - 1;
    assert(!g_impl_targets[slot] && !g_impl_real[slot]);
    g_host_call_stack_base = 0;
    host_stack_init_thread();
    emit_impl_thunk(slot, (u64)dispatch_stack_bounds_probe);
    typedef u64 (__attribute__((ms_abi)) *Probe)(const WinTEB *, ...);
    Probe probe = (Probe)(g_tramp + slot * THUNK_SZ);
    assert(probe(&teb, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull,
                 0ull, 0ull, 0ull, 0ull, 0ull) == 0x1234);
    beer_win32_syscall_selector = old_selector;
    assert(teb.StackLimit == 0x10000 && teb.StackBase == 0x20000);
    assert(!munmap((void *)(uintptr_t)g_host_call_stack_base, HOST_CALL_STACK_SIZE));
    g_host_call_stack_base = old_host_base;
    g_host_call_stack_top = old_host_top;
    g_host_call_stack_real_top = old_real_top;
    g_teb_guest_stack_base = old_guest_base;
    g_teb_guest_stack_limit = old_guest_limit;
    g_saved_guest_rsp = old_guest_rsp;
    g_impl_targets[slot] = g_impl_real[slot] = 0;
    memset(g_tramp + slot * THUNK_SZ, 0, THUNK_SZ);
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, old_gs));
}

static void process_token_lifetime_contract_test(void)
{
    u64 first = 0, second = 0, copy = 0;
    u32 value = 17, length = 0;
    assert(!impl_OpenProcessToken(0, 8, &first) && !first && g_last_error == 6);
    assert(impl_OpenProcessToken(UINT64_MAX, 8, &first));
    assert(impl_OpenProcessToken(UINT64_MAX, 8, &second) && first != second);
    assert(impl_DuplicateHandle(UINT64_MAX, first, UINT64_MAX, &copy, 0, 0, 3));
    assert(copy != first && copy != second);
    assert(!impl_CloseHandle(first) && g_last_error == 6);
    assert(!impl_GetTokenInformation(first, 20, &value, sizeof(value), &length) && g_last_error == 6);
    assert(impl_GetTokenInformation(copy, 20, &value, sizeof(value), &length));
    assert(value == 0 && length == sizeof(value));
    assert(impl_CloseHandle(copy) && impl_CloseHandle(second));
}

static void process_handle_list_contract_test(void)
{
    struct { size_t size; u64 guard; } sizing = {0, UINT64_MAX};
    assert(!beer_InitializeProcThreadAttributeList(NULL, 1, 0, &sizing.size) && g_last_error == 122);
    assert(sizing.size == 40 && sizing.guard == UINT64_MAX);
    u64 storage[6] = {[5] = UINT64_MAX};
    BeerProcessAttributeList *list = (void *)storage;
    --sizing.size;
    assert(!beer_InitializeProcThreadAttributeList(list, 1, 0, &sizing.size) && g_last_error == 122);
    assert(!storage[0] && beer_InitializeProcThreadAttributeList(list, 1, 0, &sizing.size));
    assert(storage[5] == UINT64_MAX);

    u64 omitted = impl_CreateFileMappingA(UINT64_MAX, NULL, 4, 0, 0x10000, NULL);
    assert(omitted);
    handle_set_inheritable(omitted, 1);
    u64 value[] = {0, (u64)-11};
    assert(impl_DuplicateHandle(UINT64_MAX, omitted, UINT64_MAX, value, 4, 1, 0));
    u8 *view = (void *)(uintptr_t)impl_MapViewOfFile(omitted, 2, 0, 0, 0);
    assert(view);
    view[0] = 42;
    assert(impl_UnmapViewOfFile(view));
    /* PARENT_PROCESS (0x20000) is not emulated; hardening attributes such as MITIGATION_POLICY (0x20007) are accepted
     * without effect (Chromium sets one on every child it starts) and take no slot in the list. */
    assert(!beer_UpdateProcThreadAttribute(list, 0, 0x20000, value, sizeof(value), NULL, NULL) && g_last_error == 50);
    assert(beer_UpdateProcThreadAttribute(list, 0, 0x20007, value, sizeof(value), NULL, NULL));
    assert(beer_UpdateProcThreadAttribute(list, 0, BEER_ATTR_HANDLE_LIST, value, sizeof(value), NULL, NULL));
    assert(!beer_UpdateProcThreadAttribute(list, 0, BEER_ATTR_HANDLE_LIST, value, sizeof(value), NULL, NULL) && g_last_error == 183);
    u8 startup[112] = {0};
    u32 cb = 104;
    memcpy(startup, &cb, sizeof(cb));
    memcpy(startup + 104, &list, sizeof(list));
    BeerHandleList snapshot;
    const BeerHandleList *selected;
    assert(!beer_startup_handle_list(startup, BEER_EXTENDED_STARTUPINFO, 1, &snapshot, &selected));
    cb = sizeof(startup);
    memcpy(startup, &cb, sizeof(cb));
    assert(!beer_startup_handle_list(startup, BEER_EXTENDED_STARTUPINFO, 0, &snapshot, &selected));
    const u64 section = value[0];
    value[0] = UINT64_MAX;
    assert(!beer_startup_handle_list(startup, BEER_EXTENDED_STARTUPINFO, 1, &snapshot, &selected));
    value[0] = section;
    handle_set_inheritable(section, 0);
    assert(!beer_startup_handle_list(startup, BEER_EXTENDED_STARTUPINFO, 1, &snapshot, &selected));
    handle_set_inheritable(section, 1);

    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    FILE *redirected = tmpfile();
    assert(saved >= 0 && redirected && dup2(fileno(redirected), STDOUT_FILENO) == STDOUT_FILENO);
    assert(beer_startup_handle_list(startup, BEER_EXTENDED_STARTUPINFO, 1, &snapshot, &selected));
    assert(selected == &snapshot && snapshot.count == 2);
    BeerInherit inheritance;
    const u64 standard[] = {omitted, (u64)-11, (u64)-1};
    assert(!beer_inherit_prepare(&inheritance, selected, standard));
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
    fclose(redirected);
    int source = open("/dev/null", O_RDONLY | O_CLOEXEC), pair[2];
    assert(source >= 0 && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    /* Deliberately clear close-on-exec by duplicating outside the retained range. */
    int ambient_file = fcntl(source, F_DUPFD, 20);
    int ambient_socket = fcntl(pair[0], F_DUPFD, 250);
    assert(ambient_file >= 20 && ambient_socket >= 250);
    close(source);
    close(pair[0]);
    close(pair[1]);
    BeerChildLaunch launch;
    assert(!beer_process_prepare_child(&launch, &inheritance.actions, &inheritance));
    char selected_arg[24], omitted_arg[24], file_arg[24], socket_arg[24];
    snprintf(selected_arg, sizeof(selected_arg), "%llx", (unsigned long long)section);
    snprintf(omitted_arg, sizeof(omitted_arg), "%llx", (unsigned long long)omitted);
    snprintf(file_arg, sizeof(file_arg), "%d", ambient_file);
    snprintf(socket_arg, sizeof(socket_arg), "%d", ambient_socket);
    char *args[] = {"native-loader-contract", "--handle-list-child", selected_arg, omitted_arg,
                    file_arg, socket_arg, NULL};
    char *env[] = {inheritance.env, launch.env, NULL};
    pid_t pid;
    assert(posix_spawn(&pid, "/proc/self/exe", &inheritance.actions, NULL, args, env) == 0);
    beer_inherit_release(&inheritance);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char ack;
    assert(recv(launch.parent_fd, &ack, 1, MSG_DONTWAIT) == 1 && ack == 'X');
    beer_child_discard(&launch);
    assert(fcntl(ambient_file, F_GETFD) == 0 && fcntl(ambient_socket, F_GETFD) == 0);
    close(ambient_file);
    close(ambient_socket);
    beer_DeleteProcThreadAttributeList(list);
    assert(!beer_startup_handle_list(startup, BEER_EXTENDED_STARTUPINFO, 1, &snapshot, &selected));
    assert(impl_CloseHandle(section) && impl_CloseHandle(omitted));
}

static void security_descriptor_contract_test(void)
{
    u8 acl[16];
    memset(acl, 0xa5, sizeof(acl));
    assert(!beer_InitializeAcl(acl, 4, 2) && g_last_error == 122 && acl[0] == 0xa5);
    assert(!beer_InitializeAcl(acl, 16, 7) && g_last_error == 87 && acl[0] == 0xa5);
    assert(beer_InitializeAcl(acl, sizeof(acl), 4));
    const u8 want_acl[] = {4, 0, 16, 0, 0, 0, 0, 0};
    assert(!memcmp(acl, want_acl, sizeof(want_acl)) && acl[8] == 0xa5);

    struct { BeerSecurityDescriptor sd; u64 guard; } absolute;
    memset(&absolute, 0xa5, sizeof(absolute));
    uintptr_t address = (uintptr_t)&absolute.sd;
    assert(impl_InitializeSecurityDescriptor(&absolute.sd, 1));
    assert(absolute.guard == 0xa5a5a5a5a5a5a5a5ULL);
    assert(impl_IsValidSecurityDescriptor(address));
    u32 present = 100, defaulted = 100, revision = 100;
    u64 output = 100;
    assert(impl_GetSecurityDescriptorDacl(address, &present, &output, &defaulted));
    assert(present == 0 && output == 100 && defaulted == 100);
    assert(impl_SetSecurityDescriptorDacl(&absolute.sd, 1, (uintptr_t)acl, 1));
    assert(impl_GetSecurityDescriptorDacl(address, &present, &output, &defaulted));
    assert(present == 1 && output == (uintptr_t)acl && defaulted == 1);
    assert(impl_GetSecurityDescriptorOwner(address, &output, &defaulted) && !output && defaulted == 1);
    assert(impl_GetSecurityDescriptorGroup(address, &output, &defaulted) && !output && defaulted == 1);

    struct { u8 rev, reserved; u16 control; u32 offsets[4]; u8 data[8]; } relative = {
        .rev = 1, .control = 0x8014, .offsets = {0, 0, 20, 0}, .data = {2, 0, 8}
    };
    address = (uintptr_t)&relative;
    struct { u16 control, guard; } control = {0, 0x5aa5};
    assert(impl_GetSecurityDescriptorControl(address, &control.control, &revision));
    assert(control.control == 0x8014 && control.guard == 0x5aa5 && revision == 1);
    assert(impl_GetSecurityDescriptorDacl(address, &present, &output, &defaulted));
    assert(present == 1 && !output && !defaulted); /* present NULL, not absent */
    assert(impl_GetSecurityDescriptorSacl(address, &present, &output, &defaulted));
    assert(present == 1 && output == (uintptr_t)relative.data && !defaulted);
    assert(impl_IsValidSecurityDescriptor(address));
    relative.offsets[2] = 8;
    assert(!impl_IsValidSecurityDescriptor(address));
    assert(!impl_IsValidSecurityDescriptor(1));
}

static void static_import_search_contract_test(void)
{
    char base[] = "/tmp/beer-import-search-XXXXXX";
    assert(mkdtemp(base));
    char exe[PATH_MAX], dir[PATH_MAX], file[PATH_MAX], system_file[PATH_MAX];
    snprintf(exe, sizeof(exe), "%s/fixture.exe", base);
    snprintf(dir, sizeof(dir), "%s/deps", base);
    snprintf(file, sizeof(file), "%s/deps/Fixture.DLL", base);
    snprintf(system_file, sizeof(system_file), "%s/deps/version.dll", base);
    assert(mkdir(dir, 0700) == 0);
    int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && close(fd) == 0);
    fd = open(system_file, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && close(fd) == 0);
    /* BEER_* configuration is cached per call site after startup. Each
     * configuration runs in a child before the parent first uses that cache. */
    for (int mode = 0; mode < 4; ++mode) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            g_exe_host_path = exe;
            assert(unsetenv("BEER_APP_LOCAL_IMPORTS") == 0);
            assert(unsetenv("BEER_DLL_BUILTIN") == 0);
            assert(unsetenv("BEER_DLL_PATH") == 0);
            if (mode) assert(setenv("BEER_DLL_PATH", dir, 1) == 0);
            if (mode == 2) assert(setenv("BEER_DLL_BUILTIN", "fixture", 1) == 0);
            if (mode == 3) assert(setenv("BEER_APP_LOCAL_IMPORTS", "0", 1) == 0);
            assert(static_import_file_available("fixture.dll", "fixture.dll") == (mode == 1));
            assert(!static_import_file_available("version.dll", "version.dll"));
            assert(!static_import_file_available("missing.dll", "missing.dll"));
            _exit(0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    assert(unlink(system_file) == 0 && unlink(file) == 0 && rmdir(dir) == 0 && rmdir(base) == 0);
}
static void processor_package_contract_test(void)
{
    u32 length = 0;
    assert(!impl_GetLogicalProcessorInformationEx(3, NULL, &length));
    assert(g_last_error == 122 && length && !(length % sizeof(WIN_SLPI_EX_CORE)));
    struct { WIN_SLPI_EX_CORE entries[64]; u64 guard; } output;
    memset(&output, 0xa5, sizeof(output));
    output.guard = UINT64_C(0x123456789abcdef0);
    assert(length <= sizeof(output.entries));
    u32 short_length = length - 1;
    assert(!impl_GetLogicalProcessorInformationEx(3, output.entries, &short_length));
    assert(g_last_error == 122 && short_length == length);
    assert(((const u8 *)output.entries)[0] == 0xa5);
    assert(impl_GetLogicalProcessorInformationEx(3, output.entries, &length));
    u64 processors = 0;
    u32 count = 0;
    for (u32 offset = 0; offset < length; offset += sizeof(WIN_SLPI_EX_CORE)) {
        const WIN_SLPI_EX_CORE *entry = (const void *)((const u8 *)output.entries + offset);
        assert(entry->relationship == 3 && entry->size == sizeof(*entry));
        assert(!entry->flags && !entry->efficiency_class);
        assert(entry->group_count == 1 && !entry->group_mask[0].group);
        assert(entry->group_mask[0].mask && !(processors & entry->group_mask[0].mask));
        processors |= entry->group_mask[0].mask;
        count += __builtin_popcountll(entry->group_mask[0].mask);
    }
    assert(count == win_processor_count() && processors == win_processor_mask());
    assert(output.guard == UINT64_C(0x123456789abcdef0));
    assert(!impl_GetLogicalProcessorInformationEx(3, output.entries, NULL) && g_last_error == 87);
    length = sizeof(output.entries);
    assert(!impl_GetLogicalProcessorInformationEx(0x1234, output.entries, &length) && g_last_error == 87);
}
static void optional_com_failure_contract_test(void)
{
    const u8 iid[16] = {0};
    struct { u64 object, guard; } output = {UINT64_MAX, UINT64_C(0x123456789abcdef0)};
    typedef u64 (__attribute__((ms_abi)) *FactoryFn)(u32, const void *, u64 *);
    typedef u64 (__attribute__((ms_abi)) *StoreFn)(u64, const void *, u64 *);
    FactoryFn factory = (FactoryFn)find_impl("DWriteCreateFactory");
    StoreFn store = (StoreFn)find_impl("SHGetPropertyStoreForWindow");
    assert(factory && store);
    assert(factory(0, iid, &output.object) == 0x80004002u && !output.object);
    output.object = UINT64_MAX;
    assert(factory(1, iid, &output.object) == 0x80004002u && !output.object);
    assert(factory(0, iid, NULL) == 0x80004003u);
    output.object = UINT64_MAX;
    assert(factory(2, iid, &output.object) == 0x80070057u && !output.object);
    output.object = UINT64_MAX;
    assert(factory(0, NULL, &output.object) == 0x80070057u && !output.object);
    output.object = UINT64_MAX;
    assert(store(0, iid, &output.object) == 0x80004002u && !output.object);
    assert(store(0, iid, NULL) == 0x80004003u);
    output.object = UINT64_MAX;
    assert(store(0, NULL, &output.object) == 0x80070057u && !output.object);
    assert(output.guard == UINT64_C(0x123456789abcdef0));
}
static int steam_auth_callback_calls;
static void __attribute__((ms_abi)) steam_auth_test_callback(void *data)
{
    int32_t availability;
    memcpy(&availability, data, 4);
    assert(availability == 100);
    assert(!strcmp((const char *)data + 4, "OK"));
    ++steam_auth_callback_calls;
}

static void steam_auth_callback_contract_test(void)
{
    struct { u8 location[512]; u64 guard; } ping = { .guard = UINT64_C(0xabcdef0123456789) };
    memset(ping.location, 0xa5, sizeof(ping.location));
    assert(net_utils_local_ping(0, ping.location) == -1.0f);
    for (size_t i = 0; i < sizeof(ping.location); ++i) assert(!ping.location[i]);
    assert(ping.guard == UINT64_C(0xabcdef0123456789));
    assert((s64)net_utils_estimate_ping(0, ping.location, ping.location) == -2);
    assert((s64)net_utils_estimate_local_ping(0, ping.location) == -2);
    assert(!net_utils_ping_fresh(0, 30.0f));
    char text[2] = {'x', 'y'};
    net_utils_ping_string(0, ping.location, text, 1);
    assert(!text[0] && text[1] == 'y');
    assert(!net_utils_parse_ping(0, "invalid", ping.location));
    u32 via = UINT32_MAX;
    assert((s64)net_utils_ping_dc(0, 0, &via) == -2 && !via);
    assert((s64)net_utils_ping_pop(0, 0) == -2);
    u64 fn = (u64)(uintptr_t)steam_auth_test_callback;
    assert(!net_utils_set_config(0, 202, 3, 0, 5, &fn));
    assert(!net_utils_set_config(0, 202, 1, 0, 1, &fn));
    assert(net_utils_set_config(0, 202, 1, 0, 5, &fn));
    struct { u64 value, guard; } result = {0, UINT64_C(0xabcdef0123456789)};
    u64 size = 4;
    s32 type = 0;
    assert((s64)net_utils_get_config(0, 202, 1, 0, &type, &result.value, &size) == -3);
    assert(size == 8 && type == 5 && !result.value && result.guard == UINT64_C(0xabcdef0123456789));
    assert(net_utils_get_config(0, 202, 1, 0, &type, &result.value, &size) == 1 && result.value == fn);
    u8 auth[BEER_STEAM_AUTH_SIZE] = {0};
    const s32 current = 100;
    memcpy(auth, &current, 4);
    memcpy(auth + 4, "OK", 3);
    steam_networking_dispatch_auth(auth);
    assert(steam_auth_callback_calls == 1);
    assert(net_utils_set_config(0, 202, 1, 0, 5, NULL));
    u32 before = g_steam_event_count;
    steam_networking_dispatch_auth(auth);
    assert(g_steam_event_count == before + 1);
    assert(g_steam_events[before].id == 1222 && g_steam_events[before].size == sizeof(auth));
    assert(!memcmp(g_steam_events[before].data, auth, sizeof(auth)));
    g_steam_event_count = before;
}
typedef struct { WIN_CS *cs; pthread_barrier_t tried; } CriticalSectionContender;
static void *critical_section_contender(void *arg)
{
    CriticalSectionContender *state = arg;
    WIN_CS *cs = state->cs;
    assert(!impl_TryEnterCriticalSection(cs));
    pthread_barrier_wait(&state->tried);
    impl_EnterCriticalSection(cs);
    assert(cs->OwningThread == current_windows_thread_id() && cs->RecursionCount == 1);
    impl_LeaveCriticalSection(cs);
    return NULL;
}
static void critical_section_layout_test(void)
{
    struct { WIN_CS cs; u64 guard; } object = { .guard = 0x123456789abcdef0ull };
    WIN_CS *cs = &object.cs;
    assert(impl_InitializeCriticalSectionAndSpinCount(cs, 250));
    assert(cs->LockCount == -1 && !cs->RecursionCount && !cs->OwningThread);
    assert(cs->DebugInfo == UINT64_MAX && !cs->LockSemaphore && cs->SpinCount == 250);   /* (PVOID)-1, as Windows 8+ */
    impl_EnterCriticalSection(cs);
    u64 owner;
    memcpy(&owner, (u8 *)cs + 16, 8);
    assert(owner == current_windows_thread_id() && cs->RecursionCount == 1 && cs->LockCount == 0);
    assert(impl_TryEnterCriticalSection(cs));
    assert(cs->RecursionCount == 2 && cs->LockCount == 1);
    impl_LeaveCriticalSection(cs);
    assert(cs->RecursionCount == 1 && cs->OwningThread == owner);
    CriticalSectionContender state = { .cs = cs };
    pthread_barrier_init(&state.tried, NULL, 2);
    pthread_t contender;
    assert(!pthread_create(&contender, NULL, critical_section_contender, &state));
    pthread_barrier_wait(&state.tried);
    assert(object.guard == 0x123456789abcdef0ull);
    impl_LeaveCriticalSection(cs);
    pthread_join(contender, NULL);
    pthread_barrier_destroy(&state.tried);
    assert(!cs->OwningThread && !cs->RecursionCount && cs->LockCount == -1);
    impl_DeleteCriticalSection(cs);
    assert(impl_InitializeCriticalSection(cs));
    assert(impl_TryEnterCriticalSection(cs));
    impl_LeaveCriticalSection(cs);
    impl_DeleteCriticalSection(cs);
}

static void late_loader_list_test(void)
{
    WinPEB peb = {0};
    WinPebLdrData ldr = { .Length = sizeof(ldr), .Initialized = 1 };
    win_list_init(&ldr.InLoadOrderModuleList);
    win_list_init(&ldr.InMemoryOrderModuleList);
    win_list_init(&ldr.InInitializationOrderModuleList);
    peb.Ldr = (u64)(uintptr_t)&ldr;
    WinPEB *saved_peb = g_process_peb;
    g_process_peb = &peb;
    GuestDll dll = { .image_size = 4096 };
    strcpy(dll.name, "loader-fixture.dll");
    strcpy(dll.path, "C:\\fixtures\\loader-fixture.dll");
    dll.image = mmap(NULL, dll.image_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(dll.image != MAP_FAILED);
    DosHdr *dos = (DosHdr *)dll.image;
    dos->magic = MZ_MAGIC;
    dos->lfanew = sizeof(*dos);
    NtHdrs64 *nt = (NtHdrs64 *)(dll.image + dos->lfanew);
    nt->sig = PE_SIG;
    nt->opt.magic = PE32PLUS;
    nt->file.timestamp = 12345;
    assert(guest_dll_finish(&dll) == &dll);
    /* Finishing, not DllMain, publishes the image: callbacks can find it. */
    assert(!dll.entry_called);
    WinLdrDataTableEntry *entry = (WinLdrDataTableEntry *)(uintptr_t)ldr.InLoadOrderModuleList.Flink;
    assert((void *)entry != (void *)&ldr.InLoadOrderModuleList);
    assert(entry->DllBase == (u64)(uintptr_t)dll.image);
    assert(!entry->EntryPoint && entry->SizeOfImage == 4096 && entry->TimeDateStamp == 12345);
    assert(entry->BaseDllName.Length == strlen(dll.name) * 2);
    assert(entry->FullDllName.Length == strlen(dll.path) * 2);
    const u16 *name = (const u16 *)(uintptr_t)entry->BaseDllName.Buffer;
    for (size_t i = 0; i <= strlen(dll.name); ++i) assert(name[i] == (u8)dll.name[i]);
    assert(ldr.InMemoryOrderModuleList.Flink == (u64)(uintptr_t)&entry->InMemoryOrderLinks);
    assert(ldr.InInitializationOrderModuleList.Flink == (u64)(uintptr_t)&entry->InInitializationOrderLinks);
    assert(entry->InLoadOrderLinks.Flink == (u64)(uintptr_t)&ldr.InLoadOrderModuleList);
    assert(entry->InLoadOrderLinks.Blink == (u64)(uintptr_t)&ldr.InLoadOrderModuleList);
    assert(guest_dll_finish(&dll) == &dll);
    assert(ldr.InLoadOrderModuleList.Flink == (u64)(uintptr_t)entry);
    assert(ldr.InLoadOrderModuleList.Blink == (u64)(uintptr_t)entry);
    /* Static imports use exactly the same facade identity as LoadLibrary. */
    nt->opt.dirs[DIR_IMPORT].rva = 512;
    nt->opt.dirs[DIR_IMPORT].size = 2 * sizeof(ImportDesc);
    ImportDesc *import = (ImportDesc *)(dll.image + 512);
    import->name_rva = 768;
    strcpy((char *)dll.image + 768, "SHELL32.dll");
    publish_static_import_identities(dll.image);
    u64 shell = dll_name_to_handle("shell32.dll", 0);
    assert(shell && *(const u16 *)(uintptr_t)shell == MZ_MAGIC);
    WinLdrDataTableEntry *facade = (WinLdrDataTableEntry *)(uintptr_t)entry->InLoadOrderLinks.Flink;
    assert(facade->DllBase == shell);
    assert(facade->InLoadOrderLinks.Flink == (u64)(uintptr_t)&ldr.InLoadOrderModuleList);
    assert(ldr.InMemoryOrderModuleList.Blink == (u64)(uintptr_t)&facade->InMemoryOrderLinks);
    assert(ldr.InInitializationOrderModuleList.Blink == (u64)(uintptr_t)&facade->InInitializationOrderLinks);
    publish_static_import_identities(dll.image);
    assert(entry->InLoadOrderLinks.Flink == (u64)(uintptr_t)facade);
    assert(facade->InLoadOrderLinks.Flink == (u64)(uintptr_t)&ldr.InLoadOrderModuleList);
    free((void *)(uintptr_t)facade->BaseDllName.Buffer);
    free((void *)(uintptr_t)facade->FullDllName.Buffer);
    free(facade);
    free((void *)(uintptr_t)entry->BaseDllName.Buffer);
    free((void *)(uintptr_t)entry->FullDllName.Buffer);
    free(entry);
    munmap(dll.image, dll.image_size);
    g_process_peb = saved_peb;
}

static int32_t __attribute__((ms_abi)) native_veh_probe(void *p)
{
    assert(p == &native_veh_calls);
    ++native_veh_calls;
    return BEER_EXCEPTION_CONTINUE_EXECUTION;
}

static void guest_module_filename_test(void)
{
    int saved_count = g_guest_dll_count;
    const char *saved_exe = g_exe_path;
    assert(saved_count < MAX_GUEST_DLLS);
    GuestDll *dll = &g_guest_dlls[g_guest_dll_count++];
    GuestDll saved = *dll;
    char image;
    memset(dll, 0, sizeof(*dll));
    dll->image = (u8 *)&image;
    strcpy(dll->name, "filename-fixture.dll");
    strcpy(dll->path, "/tmp/Module Directory/filename-fixture.dll");
    g_exe_path = "Z:\\tmp\\Application\\fixture.exe";
    const char *expected = "Z:\\tmp\\Module Directory\\filename-fixture.dll";
    char ansi[PATH_MAX + 3];
    u16 wide[PATH_MAX + 3];
    u64 handle = (u64)(uintptr_t)dll->image;
    assert(impl_GetModuleFileNameA(handle, ansi, sizeof(ansi)) == strlen(expected));
    assert(!strcmp(ansi, expected));
    assert(impl_GetModuleFileNameW(handle, wide, sizeof(wide) / sizeof(*wide)) == strlen(expected));
    for (size_t i = 0; i <= strlen(expected); ++i) assert(wide[i] == (u8)expected[i]);
    strcpy(dll->path, "C:\\fixtures\\filename-fixture.dll");
    assert(!strcmp(module_file_name(handle), dll->path));
    assert(!strcmp(module_file_name(0), g_exe_path));
    *dll = saved;
    g_guest_dll_count = saved_count;
    g_exe_path = saved_exe;
}

static void winsock_ordinal_contract_test(void)
{
    for (u32 ordinal = 1; ordinal <= UINT16_MAX; ++ordinal) {
        ImplFn implementation = winsock_ordinal_impl((u16)ordinal);
        const char *name = winsock_ordinal_name((u16)ordinal);
        assert((implementation != NULL) == (name != NULL));
        if (name) assert(find_impl(name) == implementation);
    }
}

static void wldap_ordinal_contract_test(void)
{
    for (u32 ordinal = 1; ordinal <= UINT16_MAX; ++ordinal) {
        ImplFn implementation = wldap_ordinal_impl((u16)ordinal);
        const char *name = wldap_ordinal_name((u16)ordinal);
        assert((implementation != NULL) == (name != NULL));
        if (name) assert(find_impl(name) == implementation);
    }
    assert(wldap_ordinal_impl(22) == (ImplFn)impl_ldap_err2string);
    assert(wldap_ordinal_impl(26) == (ImplFn)impl_ldap_first_entry);
    assert(wldap_ordinal_impl(27) == (ImplFn)impl_ldap_next_entry);
    assert(wldap_ordinal_impl(30) == (ImplFn)impl_ldap_get_dn);
    assert(wldap_ordinal_impl(32) == (ImplFn)impl_ldap_first_attribute);
    assert(wldap_ordinal_impl(33) == (ImplFn)impl_ldap_next_attribute);
    assert(wldap_ordinal_impl(35) == (ImplFn)impl_ldap_get_values_len);
    assert(wldap_ordinal_impl(41) == (ImplFn)impl_ldap_msgfree);
    assert(wldap_ordinal_impl(46) == (ImplFn)impl_ldap_unbind_s);
    assert(wldap_ordinal_impl(50) == (ImplFn)impl_ldap_result);
    assert(wldap_ordinal_impl(60) == (ImplFn)impl_ldap_simple_bind_s);
    assert(wldap_ordinal_impl(143) == (ImplFn)impl_ldap_init);
    assert(wldap_ordinal_impl(211) == (ImplFn)impl_ldap_set_option);
    assert(wldap_ordinal_impl(79) == (ImplFn)impl_ldap_value_free_len);
    assert(wldap_ordinal_impl(200) == (ImplFn)impl_ldap_memfree);
    assert(wldap_ordinal_impl(301) == (ImplFn)impl_ber_free);
}

static void native_crt_import_ownership_test(void)
{
    /* A DLL's CRT API-set imports must use the loaded UCRT even when Beer has
     * a same-named fallback (setlocale's fallback only supports C). */
    int saved_count = g_guest_dll_count;
    assert(saved_count < MAX_GUEST_DLLS);
    GuestDll saved = g_guest_dlls[saved_count];
    GuestDll *runtime = &g_guest_dlls[g_guest_dll_count++];
    memset(runtime, 0, sizeof(*runtime));
    strcpy(runtime->name, "ucrtbase.dll");
    runtime->image_size = 4096;
    runtime->image = calloc(1, runtime->image_size);
    GuestDll dependent = { .image_size = 4096 };
    dependent.image = calloc(1, dependent.image_size);
    assert(runtime->image && dependent.image);
    GuestDll *images[] = {runtime, &dependent};
    for (size_t i = 0; i < 2; ++i) {
        DosHdr *dos = (DosHdr *)images[i]->image;
        dos->magic = MZ_MAGIC;
        dos->lfanew = sizeof(*dos);
        NtHdrs64 *nt = (NtHdrs64 *)(images[i]->image + dos->lfanew);
        nt->sig = PE_SIG;
        nt->opt.magic = PE32PLUS;
        nt->opt.sz_image = 4096;
    }
    NtHdrs64 *nt = (NtHdrs64 *)(runtime->image + sizeof(DosHdr));
    nt->opt.dirs[0 /* IMAGE_DIRECTORY_ENTRY_EXPORT */].rva = 512;
    nt->opt.dirs[0].size = 128;
    /* IMAGE_EXPORT_DIRECTORY: counts +20/+24, EAT/name/ordinal RVAs +28/32/36. */
    u32 *exports = (u32 *)(runtime->image + 512);
    exports[5] = exports[6] = 1;
    exports[7] = 640;
    exports[8] = 648;
    exports[9] = 656;
    *(u32 *)(runtime->image + 640) = 1024;
    *(u32 *)(runtime->image + 648) = 700;
    strcpy((char *)runtime->image + 700, "setlocale");
    assert(guest_dll_export(runtime, "setlocale") == (u64)(uintptr_t)(runtime->image + 1024));
    nt = (NtHdrs64 *)(dependent.image + sizeof(DosHdr));
    nt->opt.dirs[DIR_IMPORT].rva = 512;
    nt->opt.dirs[DIR_IMPORT].size = 2 * sizeof(ImportDesc);
    ImportDesc *import = (ImportDesc *)(dependent.image + 512);
    import->name_rva = 640;
    import->orig_ilt = 768;
    import->iat_rva = 800;
    strcpy((char *)dependent.image + 640, "api-ms-win-crt-locale-l1-1-0.dll");
    *(u64 *)(dependent.image + 768) = 704;
    strcpy((char *)dependent.image + 706, "setlocale");
    u8 *saved_tramp = g_tramp;
    u64 saved_trampsz = g_trampsz;
    int saved_stubs = g_nstubs, saved_pending = g_pending_dependency_count;
    const char *saved_name = g_snames[saved_stubs];
    u64 saved_target = g_impl_targets[saved_stubs];
    int saved_ready = g_fake_pe_ready;
    g_fake_pe_ready = 0;
    g_tramp = calloc(1, 4096);
    g_trampsz = 4096;
    assert(g_tramp);
    guest_dll_resolve_imports(&dependent);
    assert(*(u64 *)(dependent.image + 800) == (u64)(uintptr_t)(runtime->image + 1024));
    free((void *)g_snames[saved_stubs]);
    g_snames[saved_stubs] = saved_name;
    g_impl_targets[saved_stubs] = saved_target;
    g_nstubs = saved_stubs;
    g_pending_dependency_count = saved_pending;
    free(g_tramp);
    g_tramp = saved_tramp;
    g_trampsz = saved_trampsz;
    g_fake_pe_ready = saved_ready;
    free(runtime->image);
    free(dependent.image);
    *runtime = saved;
    g_guest_dll_count = saved_count;
}

static void locale_info_contract_test(void)
{
    const u16 english[] = {'e','n','-','U','S',0};
    const u16 japanese[] = {'j','a','-','J','P',0};
    const struct { u32 type, english, japanese; } numbers[] = {
        {0x0001, 0x0409, 0x0411}, /* ILANGUAGE is hexadecimal in text form. */
        {0x0009, 0x0409, 0x0411}, /* IDEFAULTLANGUAGE */
        {0x000b, 437, 932},       /* IDEFAULTCODEPAGE (OEM, not ANSI) */
        {0x1004, 1252, 932},      /* IDEFAULTANSICODEPAGE */
        {0x1008, 10000, 10001},   /* IDEFAULTMACCODEPAGE */
        {0x1009, 1, 1},           /* ICALENDARTYPE */
        {0x0019, 2, 0},           /* ICURRDIGITS */
        {0x0022, 0, 2},           /* ILDATE */
        {0x005b, 244, 122},       /* IGEOID */
    };
    for (size_t i = 0; i < sizeof(numbers) / sizeof(*numbers); ++i) {
        for (int jp = 0; jp < 2; ++jp) {
            u32 expected = jp ? numbers[i].japanese : numbers[i].english;
            u32 type = numbers[i].type | 0x20000000u;
            struct { u32 value, guard; } out = {0xdeadbeef, 0x12345678};
            assert(impl_GetLocaleInfoEx((u64)(uintptr_t)(jp ? japanese : english), type,
                                       (u16 *)&out.value, 2) == 2);
            assert(out.value == expected && out.guard == 0x12345678);
            assert(impl_GetLocaleInfoW(jp ? 0x0411 : 0x0409, type,
                                      (u16 *)&out.value, 2) == 2);
            assert(out.value == expected && out.guard == 0x12345678);
            assert(impl_GetLocaleInfoA(jp ? 0x0411 : 0x0409, type,
                                      (char *)&out.value, 4) == 4);
            assert(out.value == expected && out.guard == 0x12345678);
        }
    }
    u32 value = 0xdeadbeef;
    assert(impl_GetLocaleInfoEx(0, 0xa0001004u, (u16 *)&value, 2) == 2);
    assert(value == 1252); /* NOUSEROVERRIDE must not change the LCTYPE. */
    assert(impl_GetLocaleInfoEx(0, 0x20001004u, NULL, 0) == 2);
    assert(impl_GetLocaleInfoA(0x0409, 0x20001004u, NULL, 0) == 4);
    assert(!impl_GetLocaleInfoEx(0, 0x20001004u, (u16 *)&value, 1));
    assert(g_last_error == 122 && value == 1252);
    assert(!impl_GetLocaleInfoEx(0, 0x2000ffffu, (u16 *)&value, 2));
    assert(g_last_error == 1004 && value == 1252);
    assert(!impl_GetLocaleInfoEx(0, 0x2000000eu, (u16 *)&value, 2));
    assert(g_last_error == 1004 && value == 1252); /* SDECIMAL is not numeric. */
    assert(!impl_GetLocaleInfoEx(0, 0x1004, NULL, 2) && g_last_error == 87);
    assert(!impl_GetLocaleInfoW(0x0409, 0x1004, (u16 *)&value, -1) && g_last_error == 87);
    assert(!impl_GetLocaleInfoA(0x0409, 0x1004, (char *)&value, -1) && g_last_error == 87);
    u16 text[16];
    assert(impl_GetLocaleInfoEx((u64)(uintptr_t)english, 0x1001, text, 16) == 8);
    const char *expected = "English";
    for (size_t i = 0; i <= strlen(expected); ++i) assert(text[i] == (u8)expected[i]);
}

static u64 callback_test_low, callback_test_high, callback_test_import;
static unsigned callback_test_visits;
static u64 __attribute__((ms_abi)) callback_stack_probe(u64 hw, u32 msg, u64 wp, u64 lp,
                                                       u64 id, u64 ref)
{
    u64 local;
    WinTEB *teb;
    __asm__ volatile("mov %%gs:0x30, %0" : "=r"(teb));
    assert((u64)(uintptr_t)&local >= callback_test_low && (u64)(uintptr_t)&local < callback_test_high);
    assert(teb->StackLimit == callback_test_low && teb->StackBase == callback_test_high);
    assert(hw == 0xd0001234 && msg == 0x8123 && wp == 0xfedcba9876543210ull);
    assert(lp == 0x1234567887654321ull && id == 0xabcdef0123456789ull && ref == UINT64_MAX);
    ++callback_test_visits;
    if (callback_test_visits == 1) {
        /* A real import reenters Beer while this callback is still live. */
        u64 result = ((u64 (__attribute__((ms_abi)) *)(void))(uintptr_t)callback_test_import)();
        assert(result == 0x8765432112345678ull);
        assert(teb->StackLimit == callback_test_low && teb->StackBase == callback_test_high);
    }
    return 0x8765432112345678ull;
}
static u64 __attribute__((ms_abi)) callback_host_entry(void)
{
    return call_window_callback6((u64)(uintptr_t)callback_stack_probe, 0xd0001234, 0x8123,
                                 0xfedcba9876543210ull, 0x1234567887654321ull,
                                 0xabcdef0123456789ull, UINT64_MAX);
}
static u64 __attribute__((ms_abi)) init_once_stack_probe(volatile u64 *once, void *arg, u64 *context)
{
    WinTEB *teb;
    __asm__ volatile("mov %%gs:0x30, %0" : "=r"(teb));
    u64 local;
    assert((u64)(uintptr_t)&local >= callback_test_low && (u64)(uintptr_t)&local < callback_test_high);
    assert(teb->StackLimit == callback_test_low && teb->StackBase == callback_test_high);
    assert(*once == 1 && (u64)(uintptr_t)arg == 0x1234567887654321ull);
    *context = 0x8765432112345678ull;
    return 1;
}

static u64 __attribute__((ms_abi)) init_once_host_entry(void)
{
    volatile u64 once = 0;
    u64 context = 0;
    assert(impl_InitOnceExecuteOnce(&once, init_once_stack_probe,
                                   (void *)(uintptr_t)0x1234567887654321ull, &context));
    assert(impl_InitOnceExecuteOnce(&once, init_once_stack_probe, NULL, &context));
    return context;
}

static int32_t __attribute__((ms_abi)) monitor_stack_probe(u64 monitor, u64 hdc, s32 *rect, u64 data)
{
    u64 local;
    WinTEB *teb;
    __asm__ volatile("mov %%gs:0x30, %0" : "=r"(teb));
    assert((u64)(uintptr_t)&local >= callback_test_low && (u64)(uintptr_t)&local < callback_test_high);
    assert(teb->StackLimit == callback_test_low && teb->StackBase == callback_test_high);
    assert(monitor == 0xd0000002u && hdc == (u64)FAKE_HDC && data == 0x1234567887654321ull);
    assert(!rect[0] && !rect[1] && rect[2] > 0 && rect[3] > 0);
    return 17;
}

static u64 __attribute__((ms_abi)) monitor_host_entry(void)
{
    return impl_EnumDisplayMonitors(0, NULL, monitor_stack_probe, 0x1234567887654321ull);
}

static unsigned winhttp_stack_visits;
static u64 winhttp_test_import;
static int winhttp_expect_lowered_top;
static void BEER_MSABI winhttp_stack_probe(void *handle, uint64_t context, uint32_t status,
                                          void *info, uint32_t length)
{
    u64 rsp;
    WinTEB *teb;
    __asm__ volatile("mov %%rsp, %0; mov %%gs:0x30, %1" : "=r"(rsp), "=r"(teb));
    assert(rsp >= teb->StackLimit && rsp < teb->StackBase);
    assert(teb->StackLimit == callback_test_low && teb->StackBase == callback_test_high);
    assert(handle && !context && status == BEER_WINHTTP_STATUS_HANDLE_CREATED);
    assert(length == sizeof(void *) && *(void **)info == handle);
    assert(((u64 (__attribute__((ms_abi)) *)(void))(uintptr_t)callback_test_import)()
           == 0x8765432112345678ull);
    ++winhttp_stack_visits;
}

static u64 __attribute__((ms_abi)) winhttp_host_entry(void)
{
    if (winhttp_expect_lowered_top) {
        u64 rsp;
        __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
        assert(rsp > g_host_call_stack_top && rsp < g_host_call_stack_real_top);
    }
    const uint16_t server[] = { 'l', 'o', 'c', 'a', 'l', 0 };
    void *session = beer_WinHttpOpen(NULL, 0, NULL, NULL, 0);
    assert(session);
    assert(!beer_WinHttpSetStatusCallback(session, winhttp_stack_probe,
                                         BEER_WINHTTP_STATUS_HANDLE_CREATED, 0));
    void *connection = beer_WinHttpConnect(session, server, 80, 0);
    assert(connection);
    assert(beer_WinHttpCloseHandle(connection));
    assert(beer_WinHttpCloseHandle(session));
    return 1;
}

static u64 __attribute__((ms_abi)) winhttp_nested_host_entry(void)
{
    /* Direct guest calls keep their host stack frame above the temporary
     * dispatch cursor. A WinHTTP import entered from there is still on it. */
    return call_guest_nested((GuestNtCall)(uintptr_t)winhttp_test_import,
                             0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

static u64 __attribute__((ms_abi)) gdk_query_stack_probe(const u8 *provider, const u8 *iid, u64 *out)
{
    u64 rsp;
    WinTEB *teb;
    __asm__ volatile("mov %%rsp, %0; mov %%gs:0x30, %1" : "=r"(rsp), "=r"(teb));
    assert(rsp >= teb->StackLimit && rsp < teb->StackBase);
    assert(teb->StackLimit == callback_test_low && teb->StackBase == callback_test_high);
    assert(provider && provider[0] == 17 && iid && iid[0] == 23 && out && *out == 0);
    assert(beer_win32_syscall_selector == 1);
    assert(((u64 (__attribute__((ms_abi)) *)(void))(uintptr_t)callback_test_import)()
           == 0x8765432112345678ull);
    return 0x80004002u; /* E_NOINTERFACE */
}

static unsigned xnet_stack_visits;
static void __attribute__((ms_abi)) xnet_port_stack_probe(u64 context, u16 port)
{
    u64 rsp;
    WinTEB *teb;
    __asm__ volatile("mov %%rsp, %0; mov %%gs:0x30, %1" : "=r"(rsp), "=r"(teb));
    assert(rsp >= teb->StackLimit && rsp < teb->StackBase);
    assert(context == 0x1234567887654321ull && port == XNET_PREFERRED_UDP_PORT);
    assert(beer_win32_syscall_selector == 1);
    ++xnet_stack_visits;
}

static void window_callback_stack_test(void)
{
    u64 old_gs;
    assert(!syscall(SYS_arch_prctl, ARCH_GET_GS, &old_gs));
    WinTEB teb = {0};
    teb.Self = (u64)(uintptr_t)&teb;
    void *guest = mmap(NULL, HOST_CALL_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *host = mmap(NULL, HOST_CALL_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guest != MAP_FAILED && host != MAP_FAILED);
    callback_test_low = (u64)(uintptr_t)guest;
    callback_test_high = callback_test_low + HOST_CALL_STACK_SIZE;
    g_host_call_stack_base = (u64)(uintptr_t)host;
    g_host_call_stack_top = g_host_call_stack_real_top = g_host_call_stack_base + HOST_CALL_STACK_SIZE - 256;
    g_teb_guest_stack_limit = callback_test_low;
    g_teb_guest_stack_base = callback_test_high;
    g_saved_guest_rsp = callback_test_high - 256;
    teb.StackLimit = g_host_call_stack_base;
    teb.StackBase = g_host_call_stack_top + 256;
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, &teb));
    int slot = g_nstubs++;
    g_snames[slot] = strdup("callback-test!nested");
    emit_impl_thunk(slot, (u64)(uintptr_t)callback_host_entry);
    callback_test_import = (u64)(uintptr_t)(g_tramp + slot * THUNK_SZ);
    u64 top = g_host_call_stack_top, saved = g_saved_guest_rsp;
    assert(call_guest_callback_on_stack((u64)(uintptr_t)callback_host_entry,
                                        0, 0, 0, 0, 0, 0, top - 256) == 0x8765432112345678ull);
    assert(callback_test_visits == 2 && g_host_call_stack_top == top && g_saved_guest_rsp == saved);
    assert(call_guest_callback_on_stack((u64)(uintptr_t)init_once_host_entry,
                                       0, 0, 0, 0, 0, 0, top - 256) == 0x8765432112345678ull);
    assert(call_guest_callback_on_stack((u64)(uintptr_t)monitor_host_entry,
                                       0, 0, 0, 0, 0, 0, top - 256) == 1);
    assert(g_host_call_stack_top == top && g_saved_guest_rsp == saved);
    assert(teb.StackLimit == g_host_call_stack_base && teb.StackBase == top + 256);
    int http_slot = g_nstubs++;
    g_snames[http_slot] = strdup("callback-test!winhttp");
    emit_impl_thunk(http_slot, (u64)(uintptr_t)winhttp_host_entry);
    winhttp_test_import = (u64)(uintptr_t)(g_tramp + http_slot * THUNK_SZ);
    assert(!winhttp_stack_visits);
    teb.StackLimit = callback_test_low;
    teb.StackBase = callback_test_high;
    beer_winhttp_set_callback_invoker(winhttp_invoke_status_callback);
    assert(call_guest_callback_on_stack(winhttp_test_import,
                                        0, 0, 0, 0, 0, 0, saved - 256) == 1);
    assert(winhttp_stack_visits == 1);
    int nested_slot = g_nstubs++;
    g_snames[nested_slot] = strdup("callback-test!nested-winhttp");
    emit_impl_thunk(nested_slot, (u64)(uintptr_t)winhttp_nested_host_entry);
    winhttp_expect_lowered_top = 1;
    assert(call_guest_callback_on_stack((u64)(uintptr_t)(g_tramp + nested_slot * THUNK_SZ),
                                        0, 0, 0, 0, 0, 0, saved - 256) == 1);
    winhttp_expect_lowered_top = 0;
    beer_winhttp_set_callback_invoker(NULL);
    assert(winhttp_stack_visits == 2);
    int gdk_slot = g_nstubs++;
    g_snames[gdk_slot] = strdup("callback-test!gdk-query");
    emit_impl_thunk(gdk_slot, (u64)(uintptr_t)gdk_trace_QueryApiImpl);
    const u64 saved_query = g_gdk_query_real;
    g_gdk_query_real = (u64)(uintptr_t)gdk_query_stack_probe;
    const u8 provider[16] = {17}, iid[16] = {23};
    u64 api = 0;
    assert(call_guest_callback_on_stack((u64)(uintptr_t)(g_tramp + gdk_slot * THUNK_SZ),
                                        (u64)(uintptr_t)provider, (u64)(uintptr_t)iid,
                                        (u64)(uintptr_t)&api, 0, 0, 0, saved - 256) == 0x80004002u);
    g_gdk_query_real = saved_query;
    assert(!api);
    int xnet_slot = g_nstubs++;
    g_snames[xnet_slot] = strdup("callback-test!xnet-fire");
    emit_impl_thunk(xnet_slot, (u64)(uintptr_t)xnet_fire);
    XNetFire *fire = malloc(sizeof(*fire));
    assert(fire);
    *fire = (XNetFire){(u64)(uintptr_t)xnet_port_stack_probe, 0x1234567887654321ull, 0};
    call_guest_callback_on_stack((u64)(uintptr_t)(g_tramp + xnet_slot * THUNK_SZ),
                                 (u64)(uintptr_t)fire, 0, 0, 0, 0, 0, saved - 256);
    assert(xnet_stack_visits == 1);
    assert(g_host_call_stack_top == top && !g_saved_guest_rsp);
    assert(teb.StackLimit == callback_test_low && teb.StackBase == callback_test_high);
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, old_gs));
    g_host_call_stack_base = g_host_call_stack_top = g_host_call_stack_real_top = 0;
    g_saved_guest_rsp = g_teb_guest_stack_limit = g_teb_guest_stack_base = 0;
    munmap(guest, HOST_CALL_STACK_SIZE);
    munmap(host, HOST_CALL_STACK_SIZE);
}

static void worker_stack_reservation_test(void)
{
    WinThread t = {0};
    assert(!thread_reserve_stack(&t) && t.stack && t.guest_stack_own);
    u8 *base = t.stack, *top = base + t.stack_size;
    BeerMemoryBasicInformation info;
    assert(beer_virtual_query(base, &info, sizeof(info)) && info.state == BEER_MEM_RESERVE &&
        info.allocation_base == (u64)(uintptr_t)base && info.region_size == 0x10000);
    assert(beer_virtual_query(base + 0x10000, &info, sizeof(info)) && info.state == BEER_MEM_COMMIT &&
        info.protect == BEER_PAGE_NOACCESS && info.region_size == 0x1000 &&
        info.allocation_base == (u64)(uintptr_t)base);
    assert(beer_virtual_query(base + 0x11000, &info, sizeof(info)) && info.state == BEER_MEM_COMMIT &&
        info.allocation_base == (u64)(uintptr_t)base && info.protect == BEER_PAGE_READWRITE &&
        info.base_address + info.region_size == (u64)(uintptr_t)top);
    assert(beer_virtual_query(top, &info, sizeof(info)) && info.allocation_base != (u64)(uintptr_t)base);
    thread_release_stack(&t);
    assert(!t.stack && !t.stack_size && !t.guest_stack_own);
    assert(beer_virtual_query(base, &info, sizeof(info)) && info.state == BEER_MEM_FREE);
}

static unsigned subclass_test_calls;
static u64 __attribute__((ms_abi)) subclass_original(u64 hw, u32 msg, u64 wp, u64 lp)
{
    assert(hw && msg && wp == 3 && lp == 4);
    ++subclass_test_calls;
    return 0xfedcba9876543210ull;
}
static u64 __attribute__((ms_abi)) subclass_probe(u64 hw, u32 msg, u64 wp, u64 lp, u64 id, u64 ref)
{
    assert(id == 0x1234567887654321ull && ref == 0xabcdef0123456789ull);
    ++subclass_test_calls;
    assert(impl_RemoveWindowSubclass(hw, (u64)(uintptr_t)subclass_probe, id));
    return impl_DefSubclassProc(hw, msg, wp, lp);
}
static void subclass_contract_test(void)
{
    BeerWindow *w = beer_window_new();
    assert(w);
    w->owner_tid = (u32)current_windows_thread_id();
    w->proc = (u64)(uintptr_t)subclass_original;
    u64 hw = w->hwnd, ref = 0;
    const u64 proc = (u64)(uintptr_t)subclass_probe, id = 0x1234567887654321ull;
    assert(!impl_SetWindowSubclass(0, proc, id, 0));
    assert(!impl_SetWindowSubclass(hw, 0, id, 0));
    assert(impl_SetWindowSubclass(hw, proc, id, 5));
    assert(impl_SetWindowSubclass(hw, proc, id, 0xabcdef0123456789ull));
    assert(impl_GetWindowSubclass(hw, proc, id, &ref) && ref == 0xabcdef0123456789ull);
    assert(call_window_proc(hw, 0x8001, 3, 4) == 0xfedcba9876543210ull);
    assert(subclass_test_calls == 2 && !impl_GetWindowSubclass(hw, proc, id, &ref));
    assert(w->proc == (u64)(uintptr_t)subclass_original && !g_subclass_windows);
    assert(impl_SetWindowSubclass(hw, proc, id, 0xabcdef0123456789ull));
    assert(call_window_proc(hw, 0x82, 3, 4) == 0xfedcba9876543210ull);
    assert(subclass_test_calls == 4 && !g_subclass_windows);
    beer_window_free(hw);
}

static const u16 property_key[] = {'s', 't', 'a', 't', 'e', 0};

static u64 __attribute__((ms_abi)) property_message_probe(u64 hw, u32 msg, u64 wp, u64 lp)
{
    assert(msg == 0x8043 && !wp && !lp);
    return impl_GetPropW(hw, property_key);
}

static void window_property_contract_test(void)
{
    BeerWindow *first = beer_window_new(), *second = beer_window_new();
    assert(first && second && !g_native_hwnd);
    u64 a = first->hwnd, b = second->hwnd;
    g_native_hwnd = a;
    first->proc = (u64)(uintptr_t)property_message_probe;
    first->owner_tid = (u32)current_windows_thread_id();
    const u64 value = 0x123456789abcdef0ull;
    assert(impl_SetPropW(a, property_key, value));
    g_native_hwnd = b;  /* Another window takes the native surface. */
    assert(!impl_GetPropA(b, "state"));
    assert(impl_SetPropA(b, "state", 17));
    assert(impl_PostMessageW(a, 0x8043, 0, 0));
    WIN_MSG message;
    assert(take_window_message(&message, 0x8043, 0x8043, 1));
    assert(message.hwnd == a && impl_DispatchMessageW(&message) == value);
    assert(impl_SetPropA(a, "state", value + 1));
    assert(impl_RemovePropW(a, property_key) == value + 1);
    assert(!impl_GetPropW(a, property_key) && impl_GetPropW(b, property_key) == 17);

    /* Destroy a window with a full table without individually removing its properties. */
    for (u16 i = 1; i < WINDOW_PROPERTY_CAPACITY; ++i)
        assert(impl_SetPropW(a, (const u16 *)(uintptr_t)i, i));
    assert(!impl_SetPropA(b, "overflow", 1) && g_last_error == 8);
    beer_window_free(a);
    assert(!impl_GetPropW(a, (const u16 *)(uintptr_t)1) && g_last_error == 1400);
    assert(impl_SetPropA(b, "overflow", 1) && impl_GetPropW(b, property_key) == 17);
    beer_window_free(b);
    g_native_hwnd = 0;
}

static unsigned notify_calls;
static u32 notify_expected_tid;
static u64 __attribute__((ms_abi)) notify_probe(u64 hw, u32 msg, u64 wp, u64 lp)
{
    assert(current_windows_thread_id() == notify_expected_tid);
    ++notify_calls;
    return 0; /* Successful notification must still return TRUE. */
}
typedef struct { u64 hwnd; pthread_barrier_t ready, pump; } NotifyWorker;
static void *notify_worker(void *arg)
{
    NotifyWorker *worker = arg;
    BeerWindow *w = beer_window_find(worker->hwnd);
    assert(w);
    w->owner_tid = (u32)current_windows_thread_id();
    notify_expected_tid = w->owner_tid;
    pthread_barrier_wait(&worker->ready);
    pthread_barrier_wait(&worker->pump);
    WIN_MSG msg;
    /* Sent notifications execute despite a nonmatching posted-message filter
     * and do not appear in the posted queue. */
    assert(!impl_PeekMessageW(&msg, 0, 0x9000, 0x9001, 1));
    return NULL;
}
static void notify_message_contract_test(void)
{
    assert(find_impl("SendNotifyMessageW") == (ImplFn)impl_SendNotifyMessageW);
    int exported = 0;
    for (size_t i = 0; i < sizeof(beer_module_exports) / sizeof(*beer_module_exports); ++i)
        if (!strcmp(beer_module_exports[i][0], "user32.dll") &&
            !strcmp(beer_module_exports[i][1], "SendNotifyMessageW")) exported = 1;
    assert(exported);
    BeerWindow *w = beer_window_new();
    assert(w);
    const u64 hw = w->hwnd;
    w->owner_tid = notify_expected_tid = (u32)current_windows_thread_id();
    w->proc = (u64)(uintptr_t)notify_probe;
    assert(impl_SendNotifyMessageW(hw, 0x8042, 3, 4) == 1 && notify_calls == 1);
    assert(!impl_SendNotifyMessageW(0x1234, 0x8042, 3, 4) && g_last_error == 1400);
    assert(!impl_SendNotifyMessageW(hw, 0x000c, 0, 1) && g_last_error == 1159);
    assert(impl_SendNotifyMessageW(0xffff, 0x8042, 3, 4) == 1 && notify_calls == 2);
    w->style = 0x40000000u;
    assert(impl_SendNotifyMessageW(0xffff, 0x8042, 3, 4) == 1 && notify_calls == 2);
    w->style = 0;
    w->parent = (u64)-3;
    assert(impl_SendNotifyMessageW(0xffff, 0x8042, 3, 4) == 1 && notify_calls == 2);
    w->parent = 0;
    NotifyWorker worker = {.hwnd = hw};
    pthread_barrier_init(&worker.ready, NULL, 2);
    pthread_barrier_init(&worker.pump, NULL, 2);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, notify_worker, &worker));
    pthread_barrier_wait(&worker.ready);
    assert(impl_SendNotifyMessageW(hw, 0x8042, 3, 4) == 1);
    assert(notify_calls == 2); /* No wrong-thread fallback, no pumping required. */
    assert(g_sent_head && g_sent_head->notify);
    pthread_barrier_wait(&worker.pump);
    pthread_join(thread, NULL);
    assert(notify_calls == 3 && !g_sent_head);
    pthread_barrier_destroy(&worker.ready);
    pthread_barrier_destroy(&worker.pump);
    beer_window_free(hw);
}

static _Atomic unsigned mm_timer_test_calls;
static u64 mm_timer_test_done;
static void __attribute__((ms_abi)) mm_timer_test_callback(u32 id, u32 message, u64 user, u64 a, u64 b)
{
    assert(beer_win32_syscall_selector == 1);
    beer_win32_syscall_selector = 0; /* Test function is host code, not guest imports. */
    assert(id && !message && user == 0xabcdef0123456789ull && !a && !b);
    WinTEB *teb;
    __asm__ volatile("mov %%gs:0x30, %0" : "=r"(teb));
    u64 local;
    assert(teb && (u64)(uintptr_t)&local >= teb->StackLimit && (u64)(uintptr_t)&local < teb->StackBase);
    atomic_fetch_add(&mm_timer_test_calls, 1);
    assert(!impl_timeKillEvent(id)); /* Synchronous self-cancellation must not deadlock. */
    impl_SetEvent(mm_timer_test_done);
}
static void multimedia_timer_contract_test(void)
{
    /* Prepared workers inspect the loaded executable's TLS directory. */
    static u8 image[sizeof(DosHdr) + sizeof(NtHdrs64)];
    u8 *saved_image = g_img;
    ((DosHdr *)image)->lfanew = sizeof(DosHdr);
    g_img = image;
    assert(!impl_timeSetEvent(0, 0, 1, 0, 0));
    assert(!impl_timeSetEvent(1, 0, 0, 0, 0));
    assert(!impl_timeSetEvent(1, 0, 1, 0, 0x30));
    assert(impl_timeKillEvent(0) == 11);
    mm_timer_test_done = impl_CreateEventW(0, 1, 0, 0);
    assert(mm_timer_test_done);
    u64 id = impl_timeSetEvent(5, 0, (u64)(uintptr_t)mm_timer_test_callback,
                               0xabcdef0123456789ull, 0x101);
    assert(id && impl_WaitForSingleObject(mm_timer_test_done, 2000) == 0);
    /* Self-cancellation is already committed even if the worker has not yet
     * retired the callback's record. No subsequent callback is eligible. */
    assert(impl_timeKillEvent((u32)id) == 11);
    assert(atomic_load(&mm_timer_test_calls) == 1);
    assert(impl_ResetEvent(mm_timer_test_done));
    id = impl_timeSetEvent(5, 0, mm_timer_test_done, 0, 0x111);
    assert(id && impl_WaitForSingleObject(mm_timer_test_done, 2000) == 0);
    assert(!impl_timeKillEvent((u32)id));
    assert(impl_timeKillEvent((u32)id) == 11);
    assert(impl_ResetEvent(mm_timer_test_done));
    assert(impl_WaitForSingleObject(mm_timer_test_done, 25) == 0x102);
    id = impl_timeSetEvent(1000, 0, mm_timer_test_done, 0, 0x10);
    assert(id && !impl_timeKillEvent((u32)id)); /* Cancel before first expiry. */
    assert(impl_WaitForSingleObject(mm_timer_test_done, 25) == 0x102);
    assert(impl_CloseHandle(mm_timer_test_done));
    g_img = saved_image;
}

static void legacy_dns_contract_test(void)
{
        assert(offsetof(WinHostEnt, address_type) == 16 && offsetof(WinHostEnt, address_list) == 24);
        struct sockaddr_in addresses[2] = {{ .sin_family = AF_INET }, { .sin_family = AF_INET }};
        assert(inet_pton(AF_INET, "192.0.2.10", &addresses[0].sin_addr) == 1);
        assert(inet_pton(AF_INET, "192.0.2.11", &addresses[1].sin_addr) == 1);
        struct addrinfo entries[3] = {
                { .ai_family = AF_INET6 },
                { .ai_family = AF_INET, .ai_addrlen = sizeof(addresses[0]),
                    .ai_addr = (struct sockaddr *)&addresses[0], .ai_canonname = "canonical.example.test" },
                { .ai_family = AF_INET, .ai_addrlen = sizeof(addresses[1]),
                    .ai_addr = (struct sockaddr *)&addresses[1] }
        };
        entries[0].ai_next = &entries[1];
        entries[1].ai_next = &entries[2];
        WinHostEnt *host = (WinHostEnt *)(uintptr_t)win_hostent_from_addrinfo("alias.example.test", entries);
        assert(host && host->address_type == 2 && host->address_length == 4 && !host->padding);
        assert(!strcmp((char *)(uintptr_t)host->name, "canonical.example.test"));
        assert(!*(u64 *)(uintptr_t)host->aliases);
        u64 *list = (u64 *)(uintptr_t)host->address_list;
        assert(list[0] && list[1] && !list[2]);
        assert(!memcmp((void *)(uintptr_t)list[0], &addresses[0].sin_addr, 4));
        assert(!memcmp((void *)(uintptr_t)list[1], &addresses[1].sin_addr, 4));
        assert(list[0] != (u64)(uintptr_t)&addresses[0].sin_addr);
        assert(!win_hostent_from_addrinfo("empty.example.test", NULL) && g_wsa_last_error == 11004);
        u8 startup[408];
        assert(!impl_WSAStartup(0x0202, startup));
        host = (WinHostEnt *)(uintptr_t)impl_gethostbyname("LOCALHOST");
        assert(host && host->address_type == 2 && host->address_length == 4);
        assert(impl_gethostbyname("127.0.0.1"));
        assert(!impl_gethostbyname(NULL) && g_wsa_last_error == 10014);
        assert(!impl_WSACleanup());
        free(g_win_hostent_storage);
        g_win_hostent_storage = NULL;
}

static void toolbar_imagelist_contract_test(void)
{
    const u64 hwnd = 0x123456;
    assert(window_system_class_proc((u64)(uintptr_t)u"ToolbarWindow32") ==
           (u64)(uintptr_t)beer_ctl_toolbar_proc);
    assert(find_impl("ImageList_GetIcon") == (ImplFn)beer_ImageList_GetIcon);
    assert(!beer_ctl_toolbar_proc(hwnd, 0x431, 0, 0));
    assert(beer_ctl_toolbar_proc(hwnd, 0x432, 5, (u64)-1) == (u64)-1);
    assert(!beer_ctl_toolbar_proc(hwnd, 0x432, 4, (u64)-1));
    u64 list = beer_ctl_toolbar_proc(hwnd, 0x431, 0, 0);
    assert(list && beer_ImageList_GetImageCount(list) == 13);
    assert(!beer_ctl_toolbar_proc(hwnd, 0x432, 4, (u64)-1));
    assert(beer_ctl_toolbar_proc(hwnd, 0x431, 0, 0) == list);
    assert(!beer_ImageList_GetIcon(list, -1, 1) && !beer_ImageList_GetIcon(list, 13, 1));
    u64 icon = beer_ImageList_GetIcon(list, 12, 1);
    assert(icon && beer_ImageList_Destroy(list));
    assert(!beer_ctl_toolbar_proc(hwnd, 0x431, 0, 0));
    assert(!beer_ImageList_GetIcon(list, 12, 1));
    assert(!beer_ctl_toolbar_proc(hwnd, 0x432, 4, (u64)-1));
    u64 replacement = beer_ctl_toolbar_proc(hwnd, 0x431, 0, 0);
    assert(replacement && replacement != list);
    beer_ctl_destroy(hwnd);
    assert(!beer_ImageList_GetImageCount(replacement));
    assert(beer_DestroyIcon(icon));
}

static void gdi_icon_contract_test(void)
{
    struct IconInfo { u32 icon, x, y, padding; u64 mask, color; } input = {1}, out;
    _Static_assert(sizeof(input) == 32, "ICONINFO64");
    assert(find_impl("GetIconInfo") == (ImplFn)beer_GetIconInfo);
    assert(find_impl("CreateIconIndirect") == (ImplFn)beer_CreateIconIndirect);
    assert(find_impl("DestroyIcon") == (ImplFn)beer_DestroyIcon);
    const u8 mask_pixels[4] = {0x80, 0, 0x40, 0}; /* WORD-aligned 2x2 monochrome rows. */
    const u32 color_pixels[4] = {0x80112233, 0xff445566, 0xff778899, 0xffaabbcc};
    input.mask = beer_CreateBitmap(2, 2, 1, 1, mask_pixels);
    input.color = beer_CreateBitmap(2, 2, 1, 32, color_pixels);
    assert(input.mask && input.color);
    assert(!beer_CreateBitmap(2, 2, 2, 1, mask_pixels));
    u64 icon = beer_CreateIconIndirect(&input);
    assert(icon && !beer_DeleteObject(icon) && !beer_GetObjectType(icon));
    assert(beer_DeleteObject(input.mask) && beer_DeleteObject(input.color));
    struct { struct IconInfo info; u64 guard; } result = {.guard = UINT64_C(0x123456789abcdef0)};
    assert(beer_GetIconInfo(icon, &result.info));
    assert(result.guard == UINT64_C(0x123456789abcdef0));
    out = result.info;
    assert(out.icon == 1 && out.x == 1 && out.y == 1 && out.mask && out.color);
    assert(beer_GetIconInfo(icon, &result.info));
    assert(out.mask != result.info.mask && out.color != result.info.color);
    assert(beer_DeleteObject(result.info.mask) && beer_DeleteObject(result.info.color));
    assert(beer_DestroyIcon(icon)); /* Returned bitmaps survive the icon. */
    assert(!beer_DestroyIcon(icon) && !beer_GetIconInfo(icon, &result.info));
    u64 dc = beer_CreateCompatibleDC(0);
    u32 info[10] = {40, 2, (u32)-2, 1u | (32u << 16)}, pixels[4];
    assert(beer_GetDIBits(dc, out.color, 0, 2, pixels, info, 0) == 2);
    assert(!memcmp(pixels, color_pixels, sizeof(pixels)));
    assert(beer_GetDIBits(dc, out.mask, 0, 2, pixels, info, 0) == 2);
        assert(pixels[0] == 0x00ffffff && pixels[1] == 0 &&
            pixels[2] == 0 && pixels[3] == 0x00ffffff); /* Mask RGB, not fabricated alpha. */
    assert(beer_DeleteObject(out.mask) && beer_DeleteObject(out.color));
    input = (struct IconInfo){0, 7, 9, 0, beer_CreateBitmap(2, 2, 1, 1, mask_pixels), 0};
    icon = beer_CreateIconIndirect(&input); /* Monochrome cursor: stacked AND/XOR rows. */
    assert(icon && beer_GetIconInfo(icon, &out));
    assert(!out.icon && out.x == 7 && out.y == 9 && !out.color);
    assert(beer_DeleteObject(out.mask) && beer_DestroyIcon(icon));
    assert(beer_DeleteObject(input.mask));
    memset(&out, 0xa5, sizeof(out));
    assert(!beer_GetIconInfo(dc, &out) && out.icon == 0xa5a5a5a5);
    assert(!beer_CreateIconIndirect(NULL) && !beer_GetIconInfo(dc, NULL));
    assert(!beer_DestroyIcon(dc) && beer_DeleteDC(dc));
}

static void gdi_readback_contract_test(void)
{
    assert(find_impl("GetDIBits") == (ImplFn)beer_GetDIBits);
    u64 dc = beer_CreateCompatibleDC(0);
    assert(dc);
    for (unsigned mode = 0; mode < 4; ++mode) {
        int source_bpp = mode & 1 ? 24 : 32;
        int source_topdown = mode & 2;
        u32 source[10] = {40, 3, source_topdown ? (u32)-2 : 2,
                          1u | ((u32)source_bpp << 16)};
        void *storage = NULL;
        u64 bitmap = beer_CreateDIBSection(0, source, 0, &storage, 0, 0);
        assert(bitmap && storage);
        u64 previous = beer_SelectObject(dc, bitmap);
        beer_SetPixel(dc, 0, 0, 0x112233);
        beer_SetPixel(dc, 0, 1, 0x445566);
        beer_SelectObject(dc, previous); /* GetDIBits requires a deselected bitmap. */
        u32 query[10] = {40};
        assert(beer_GetDIBits(dc, bitmap, 0, 0, NULL, query, 0) == 2);
        assert(query[1] == 3 && query[2] == 2 && query[3] == (1u | ((u32)source_bpp << 16)));
        assert(query[5] == 24);
        for (unsigned output = 0; output < 4; ++output) {
            int bpp = output & 1 ? 24 : 32, topdown = output & 2;
            u32 info[10] = {40, 3, topdown ? (u32)-2 : 2, 1u | ((u32)bpp << 16)};
            u8 pixels[32];
            memset(pixels, 0xa5, sizeof(pixels));
            assert(beer_GetDIBits(dc, bitmap, 0, 99, pixels, info, 0) == 2);
            assert(pixels[0] == (topdown ? 0x11 : 0x44));
            assert(pixels[1] == (topdown ? 0x22 : 0x55));
            assert(pixels[2] == (topdown ? 0x33 : 0x66));
            assert(pixels[12] == (topdown ? 0x44 : 0x11));
            if (bpp == 24) assert(!pixels[9] && !pixels[10] && !pixels[11]);
            if (bpp == 32) assert(pixels[3] == 255); /* SetPixel writes opaque pixels. */
            for (unsigned i = 24; i < sizeof(pixels); ++i) assert(pixels[i] == 0xa5);
            memset(pixels, 0xa5, sizeof(pixels));
            assert(beer_GetDIBits(dc, bitmap, 1, 2, pixels, info, 0) == 1);
            assert(pixels[0] == (topdown ? 0x44 : 0x11));
            assert(pixels[12] == 0xa5);
            assert(!beer_GetDIBits(dc, bitmap, 2, 1, pixels, info, 0));
            assert(!beer_GetDIBits(dc, bitmap, 0, 1, pixels, info, 1));
            info[1] = 4;
            assert(!beer_GetDIBits(dc, bitmap, 0, 1, pixels, info, 0));
            info[1] = 3; info[4] = 3;
            assert(!beer_GetDIBits(dc, bitmap, 0, 1, pixels, info, 0));
        }
        assert(beer_DeleteObject(bitmap));
        assert(!beer_GetDIBits(dc, bitmap, 0, 1, NULL, query, 0));
    }
    assert(beer_DeleteDC(dc));
}

static void wow32_dib_contract_test(void)
{
    u32 enum_args[] = {UINT32_MAX, 0, 0};
    assert(!w32_EnumThreadWindows(enum_args) && g_last_error == 87);
    enum_args[1] = 0x1234;
    assert(w32_EnumThreadWindows(enum_args)); /* No windows belonging to this thread. */
    struct {
        u32 info[13], bits, guard;
        u32 object[21], object_guard;
    } *b = w32_heap_alloc(sizeof(*b), 1);
    assert(b);
    b->guard = b->object_guard = 0xa1b2c3d4;
    b->info[0] = 40; b->info[1] = 3;
    u32 args[6] = {0, (u32)(uintptr_t)b->info, 0, (u32)(uintptr_t)&b->bits, 0, 0};
    u64 dc = beer_CreateCompatibleDC(0);
    assert(dc);
    for (unsigned mode = 0; mode < 4; ++mode) {
        int topdown = mode & 1, bpp = mode & 2 ? 24 : 32;
        b->info[2] = topdown ? (u32)-2 : 2;
        b->info[3] = 1u | ((u32)bpp << 16);
        u64 bitmap = w32_CreateDIBSection(args);
        assert(bitmap && b->bits && b->guard == 0xa1b2c3d4);
        const size_t stride = 12;
        u8 *pixels = (void *)(uintptr_t)b->bits;
        for (size_t i = 0; i < 24; ++i) assert(!pixels[i]);
        u64 previous = beer_SelectObject(dc, bitmap);
        u32 colors[2] = {0xa1b2c3d4, 0x12345678};
        assert(!beer_GetDIBColorTable(dc, 0, 2, colors));
        assert(colors[0] == 0xa1b2c3d4 && colors[1] == 0x12345678);
        size_t first_row = topdown ? 0 : stride;
        pixels[first_row] = 0x33;
        pixels[first_row + 1] = 0x22;
        pixels[first_row + 2] = 0x11;
        assert(beer_GetPixel(dc, 0, 0) == 0x332211);
        assert(beer_SetPixel(dc, 1, 0, 0x665544) == 0x665544);
        size_t second_pixel = first_row + bpp / 8;
        assert(pixels[second_pixel] == 0x66 && pixels[second_pixel + 1] == 0x55 &&
               pixels[second_pixel + 2] == 0x44);
        u32 object_args[] = {(u32)bitmap, 84, (u32)(uintptr_t)b->object};
        assert(w32_GetObjectW(object_args) == 84);
        assert(b->object[5] == b->bits && b->object[6] == 40);
        assert(b->object[7] == 3 && b->object[8] == b->info[2]);
        assert(b->object_guard == 0xa1b2c3d4);
        beer_SelectObject(dc, previous);
        assert(beer_DeleteObject(bitmap));
        unsigned char resident;
        errno = 0;
        assert(mincore(pixels, 4096, &resident) == -1 && errno == ENOMEM);
    }
    b->info[2] = 0x80000000u;
    b->bits = 123;
    assert(!w32_CreateDIBSection(args) && !b->bits && b->guard == 0xa1b2c3d4);
    b->info[2] = 2;
    args[4] = 1; /* Do not silently ignore section-backed requests. */
    assert(!w32_CreateDIBSection(args) && g_last_error == 50 && !b->bits);
    args[4] = 0;
    args[5] = 123; /* Ignored for anonymous DIBs. */
    u64 offset_bitmap = w32_CreateDIBSection(args);
    assert(offset_bitmap && beer_DeleteObject(offset_bitmap));
    args[5] = 0;
    b->info[4] = 3;
    assert(!w32_CreateDIBSection(args) && g_last_error == 50);
    b->info[10] = 0xff0000; b->info[11] = 0xff00; b->info[12] = 0xff;
    u64 bitmap = w32_CreateDIBSection(args);
    assert(bitmap && beer_DeleteObject(bitmap));
    assert(beer_DeleteDC(dc));
    /* Native allocator path still creates/deletes a normal live DIB. */
    void *native_bits = NULL;
    b->info[4] = 0;
    bitmap = beer_CreateDIBSection(0, b->info, 0, &native_bits, 0, 0);
    assert(bitmap && native_bits && beer_DeleteObject(bitmap));
    w32_heap_free(b);
}

static void wow32_sid_contract_test(void)
{
    u32 *b = w32_heap_alloc(32, 1);
    assert(b);
    const u8 authority[6] = {0, 0, 0, 0, 0, 5};
    memcpy(b, authority, 6);
    b[5] = 0xa1b2c3d4;
    u32 args[11] = {(u32)(uintptr_t)b, 2, 32, 544, 0, 0, 0, 0, 0, 0,
                    (u32)(uintptr_t)(b + 4)};
    assert(w32_AllocateAndInitializeSid(args));
    assert(b[4] && b[5] == 0xa1b2c3d4);
    const u8 *sid = (void *)(uintptr_t)b[4];
    assert(sid[0] == 1 && sid[1] == 2 && !memcmp(sid + 2, authority, 6));
    u32 sub[2];
    memcpy(sub, sid + 8, sizeof(sub));
    assert(sub[0] == 32 && sub[1] == 544);
    u32 member_args[] = {0, b[4], (u32)(uintptr_t)(b + 6)};
    b[7] = 0xa1b2c3d4;
    int saved_token = g_process_elevated;
    for (int token = 0; token <= 1; ++token) {
        g_process_elevated = token;
        assert(w32_call_impl(find_impl("CheckTokenMembership"), member_args, 3) == 1);
        assert(b[6] == (u32)token && b[7] == 0xa1b2c3d4);
    }
    g_process_elevated = saved_token;
    u32 free_args[] = {b[4]};
    assert(!w32_FreeSid(free_args));
    b[4] = 0x12345678;
    args[1] = 9;
    assert(!w32_AllocateAndInitializeSid(args) && g_last_error == 87);
    assert(b[4] == 0x12345678 && b[5] == 0xa1b2c3d4);
    args[1] = 0;
    assert(w32_AllocateAndInitializeSid(args));
    sid = (void *)(uintptr_t)b[4];
    assert(sid[0] == 1 && !sid[1]);
    free_args[0] = b[4];
    assert(!w32_FreeSid(free_args));
    args[10] = 0;
    assert(!w32_AllocateAndInitializeSid(args) && g_last_error == 87);
    w32_heap_free(b);
}

static void wow32_static_tls_contract_test(void)
{
    u8 *image = w32_heap_alloc(512, 1);
    assert(image);
    W32Teb teb = {0};
    DataDir dir = {.rva = 32, .size = sizeof(W32TlsDirectory)};
    W32TlsDirectory *tls = (void *)(image + dir.rva);
    tls->start = (u32)(uintptr_t)(image + 128);
    tls->end = tls->start + 4;
    tls->index = (u32)(uintptr_t)(image + 64);
    tls->zero_fill = 28;
    tls->characteristics = 7u << 20; /* 64-byte alignment */
    memcpy(image + 128, "TLS!", 4);
    *(u32 *)(image + 64) = 0xdeadbeef;
    assert(w32_static_tls_init(&teb, image, 512, &dir));
    assert(*(u32 *)(image + 64) == 0);
    u32 *vector = (void *)(uintptr_t)teb.ThreadLocalStoragePointer;
    u8 *block = (void *)(uintptr_t)vector[0];
    assert(vector[0] && !(vector[0] & 63) && !memcmp(block, "TLS!", 4));
    for (size_t i = 4; i < 32; ++i) assert(!block[i]);
    block[0] = 'x';
    W32Teb second = {0};
    assert(w32_static_tls_init(&second, image, 512, &dir));
    u32 *second_vector = (void *)(uintptr_t)second.ThreadLocalStoragePointer;
    assert(second_vector[0] != vector[0]);
    assert(!memcmp((const void *)(uintptr_t)second_vector[0], "TLS!", 4));
    w32_heap_free(vector);                              /* the vector is a 32-bit heap block (DLL slots follow slot 0) */
    w32_heap_free(second_vector);

    teb.ThreadLocalStoragePointer = 0;
    tls->end = tls->start - 1;
    assert(!w32_static_tls_init(&teb, image, 512, &dir));
    tls->end = tls->start + 4;
    tls->index = (u32)(uintptr_t)(image + 510);
    assert(!w32_static_tls_init(&teb, image, 512, &dir));
    tls->index = (u32)(uintptr_t)(image + 64);
    tls->characteristics = 15u << 20;
    assert(!w32_static_tls_init(&teb, image, 512, &dir));
    tls->characteristics = 0;
    tls->zero_fill = UINT32_MAX;
    assert(!w32_static_tls_init(&teb, image, 512, &dir));
    dir.rva = 510;
    assert(!w32_static_tls_init(&teb, image, 512, &dir));
    dir.size = 0;
    assert(w32_static_tls_init(&teb, image, 512, &dir));
    assert(!teb.ThreadLocalStoragePointer);
    w32_heap_free(image);
}

/* Standard controls keep their state as data: list boxes, check state, progress bars and window text. */
static void wow32_controls_contract_test(void)
{
    const u64 list = 0xD0000F01u, button = 0xD0000F02u, bar = 0xD0000F03u, sorted = 0xD0000F04u;
    const u16 a[] = u"alpha", b[] = u"Beta", c[] = u"gamma", prefix[] = u"be";
    u16 text[16];
    assert(beer_ctl_listbox_proc(list, 0x180, 0, (u64)(uintptr_t)a) == 0);      /* LB_ADDSTRING */
    assert(beer_ctl_listbox_proc(list, 0x180, 0, (u64)(uintptr_t)b) == 1);
    assert(beer_ctl_listbox_proc(list, 0x181, 1, (u64)(uintptr_t)c) == 1);      /* LB_INSERTSTRING before "Beta" */
    assert(beer_ctl_listbox_proc(list, 0x18B, 0, 0) == 3);                      /* LB_GETCOUNT */
    assert(beer_ctl_listbox_proc(list, 0x189, 1, (u64)(uintptr_t)text) == 5);   /* LB_GETTEXT = "gamma" */
    assert(!memcmp(text, c, sizeof(c)));
    assert(beer_ctl_listbox_proc(list, 0x18A, 2, 0) == 4);                      /* LB_GETTEXTLEN("Beta") */
    assert(beer_ctl_listbox_proc(list, 0x18F, (u64)(s64)-1, (u64)(uintptr_t)prefix) == 2);   /* FINDSTRING is case-blind */
    assert(beer_ctl_listbox_proc(list, 0x1A2, (u64)(s64)-1, (u64)(uintptr_t)prefix) == (u64)(s64)-1);  /* exact: none */
    assert(beer_ctl_listbox_proc(list, 0x188, 0, 0) == (u64)(s64)-1);           /* no selection yet */
    assert(beer_ctl_listbox_proc(list, 0x186, 2, 0) == 2 && beer_ctl_listbox_proc(list, 0x188, 0, 0) == 2);
    assert(beer_ctl_listbox_proc(list, 0x19A, 2, 0x1234) == 1);                 /* LB_SETITEMDATA */
    assert(beer_ctl_listbox_proc(list, 0x199, 2, 0) == 0x1234);
    assert(beer_ctl_listbox_proc(list, 0x182, 0, 0) == 2);                      /* LB_DELETESTRING leaves 2 */
    assert(beer_ctl_listbox_proc(list, 0x188, 0, 0) == 1);                      /* the selection moved with its item */
    assert(beer_ctl_listbox_proc(list, 0x189, 7, (u64)(uintptr_t)text) == (u64)(s64)-1);
    assert(beer_ctl_listbox_proc(list, 0x184, 0, 0) == 0 && beer_ctl_listbox_proc(list, 0x18B, 0, 0) == 0);
    beer_ctl_destroy(list);
    assert(beer_ctl_listbox_proc(list, 0x18B, 0, 0) == 0);                      /* a destroyed window starts empty */
    beer_ctl_destroy(list);

    WIN_CREATESTRUCT sort_style = { .style = 0x2 /* LBS_SORT */ };
    beer_ctl_on_create(sorted, &sort_style);
    assert(beer_ctl_listbox_proc(sorted, 0x180, 0, (u64)(uintptr_t)c) == 0);
    assert(beer_ctl_listbox_proc(sorted, 0x180, 0, (u64)(uintptr_t)a) == 0);    /* sorts before "gamma" */
    assert(beer_ctl_listbox_proc(sorted, 0x180, 0, (u64)(uintptr_t)b) == 1);    /* between alpha and gamma */
    beer_ctl_destroy(sorted);

    assert(beer_ctl_button_proc(button, 0xF0, 0, 0) == 0);                      /* BM_GETCHECK */
    beer_ctl_button_proc(button, 0xF1, 1, 0);                                   /* BM_SETCHECK */
    assert(beer_ctl_button_proc(button, 0xF0, 0, 0) == 1);
    beer_ctl_destroy(button);

    beer_ctl_progress_proc(bar, 0x406, 10, 50);                                 /* PBM_SETRANGE32 */
    assert(beer_ctl_progress_proc(bar, 0x402, 30, 0) == 0);                     /* PBM_SETPOS returns the old one */
    assert(beer_ctl_progress_proc(bar, 0x408, 0, 0) == 30);
    beer_ctl_progress_proc(bar, 0x404, 5, 0);
    beer_ctl_progress_proc(bar, 0x405, 0, 0);                                   /* PBM_STEPIT */
    assert(beer_ctl_progress_proc(bar, 0x408, 0, 0) == 35);
    beer_ctl_destroy(bar);

    const u16 title[] = u"Setup - Test";
    beer_ctl_set_text(bar, title);
    assert(beer_ctl_get_text(bar, NULL, 0) == 12);
    assert(beer_ctl_get_text(bar, text, 6) == 5 && text[5] == 0 && !memcmp(text, title, 10));   /* truncated, terminated */
    beer_ctl_destroy(bar);
    assert(beer_ctl_get_text(bar, NULL, 0) == 0);
}

static void wow32_ui_contract_test(void)
{
    const W32Api expected[] = {
        {"GetDC", NULL, 4}, {"GetWindowDC", NULL, 4}, {"ReleaseDC", NULL, 8},
        {"GetDeviceCaps", NULL, 8}, {"CreatePalette", NULL, 4},
        {"GetStockObject", NULL, 4}, {"LoadIconW", NULL, 8}, {"LoadCursorW", NULL, 8},
        {"MulDiv", NULL, 12}, {"SystemParametersInfoW", NULL, 16},
        {"CreateFontIndirectW", NULL, 4}, {"GetKeyboardLayout", NULL, 4},
        {"SetClassLongW", NULL, 12}, {"GetSystemMenu", NULL, 8}, {"DeleteMenu", NULL, 12},
        {"OleInitialize", NULL, 4}, {"OleUninitialize", NULL, 0}, {"CoInitialize", NULL, 4},
        {"GetObjectW", w32_GetObjectW, 12}, {"GetClassInfoW", w32_GetClassInfoW, 12},
        {"CreateDIBSection", w32_CreateDIBSection, 24},
        {"CreateCompatibleDC", NULL, 4}, {"SelectObject", NULL, 8},
        {"GetActiveWindow", NULL, 0}, {"SetActiveWindow", NULL, 4},
        {"IsWindowVisible", NULL, 4},
        {"IsWindow", NULL, 4},
        {"IsWindowEnabled", NULL, 4}, {"EnableWindow", NULL, 8},
        {"EnumThreadWindows", w32_EnumThreadWindows, 12},
        {"DeleteDC", NULL, 4}, {"DeleteObject", NULL, 4}, {"GetDIBColorTable", NULL, 16},
        {"CharLowerW", w32_CharLowerW, 4}, {"GetKeyboardLayoutList", w32_GetKeyboardLayoutList, 8},
        {"ImmIsIME", w32_ImmIsIME, 4}, {"SetWindowTextW", NULL, 8},
        {"RegisterWindowMessageW", NULL, 4}, {"GlobalAddAtomW", NULL, 4},
        {"RegisterClipboardFormatW", NULL, 4},
        {"SendNotifyMessageW", NULL, 16}, {"SendNotifyMessageA", NULL, 16},
        {"AllocateAndInitializeSid", w32_AllocateAndInitializeSid, 44}, {"FreeSid", w32_FreeSid, 4},
        {"CheckTokenMembership", NULL, 12}
    };
    for (size_t i = 0; i < sizeof(expected) / sizeof(*expected); ++i) {
        const W32Api *api = w32_find_api(expected[i].name);
        assert(api && api->arg_bytes == expected[i].arg_bytes && api->fn == expected[i].fn);
        if (!api->fn) assert(find_impl(api->name));
    }

    /* No thunk initialization, GS/TEB access, or entry into guest code. All
     * pointer-valued PE32 arguments and embedded pointers live below 2 GiB. */
    struct Wow32UiBuffers {
        u32 logfont[23];
        u32 font[24];               /* LOGFONTW: 92 bytes, then canary. */
        u32 brush[4];               /* LOGBRUSH32: 12 bytes, then canary. */
        u32 bitmap[7];              /* BITMAP32: 24 bytes, then canary. */
        u32 layouts[2];             /* HKL32: 4 bytes, then canary. */
        u32 parameter[2];
        u32 window_class[10];
        u32 class_info[11];         /* WNDCLASS32: 40 bytes, then canary. */
        u16 class_name[40];
        u16 text[8];
    } *b = w32_heap_alloc(sizeof(*b), 1);
    assert(b && (uintptr_t)b > 0xffffu && (uintptr_t)b + sizeof(*b) <= 0x80000000ull);
    const u32 canary = 0xa1b2c3d4u;
    b->font[23] = b->brush[3] = b->bitmap[6] = b->layouts[1] = canary;
    b->class_info[10] = b->parameter[1] = canary;

    u32 args[4] = {0};
    u64 dc = w32_call_impl(find_impl("GetDC"), args, 1);
    assert(dc && dc <= UINT32_MAX);
    args[0] = (u32)dc;
    args[1] = 88; /* LOGPIXELSX */
    assert(w32_call_impl(find_impl("GetDeviceCaps"), args, 2) == 96);
    args[1] = 90; /* LOGPIXELSY */
    assert(w32_call_impl(find_impl("GetDeviceCaps"), args, 2) == 96);
    args[0] = 0;
    args[1] = (u32)dc;
    assert(w32_call_impl(find_impl("ReleaseDC"), args, 2) == 1);
    args[0] = 0;
    dc = w32_call_impl(find_impl("GetWindowDC"), args, 1);
    assert(dc && dc <= UINT32_MAX);
    args[0] = (u32)dc;
    args[1] = 88;
    assert(w32_call_impl(find_impl("GetDeviceCaps"), args, 2) == 96);
    args[0] = 0;
    args[1] = (u32)dc;
    assert(w32_call_impl(find_impl("ReleaseDC"), args, 2) == 1);

    const struct { s32 number, numerator, denominator, result; } muldiv[] = {
        {21, 10, 3, 70}, {-21, 10, 1, -210}, {21, -10, 1, -210},
        {21, 10, -1, -210}, {-21, -10, 1, 210}
    };
    for (size_t i = 0; i < sizeof(muldiv) / sizeof(*muldiv); ++i) {
        args[0] = (u32)muldiv[i].number;
        args[1] = (u32)muldiv[i].numerator;
        args[2] = (u32)muldiv[i].denominator;
        assert(w32_call_impl(find_impl("MulDiv"), args, 3) == (u32)muldiv[i].result);
    }
    args[0] = 0x000e; /* SPI_GETKEYBOARDSPEED: getter only. */
    args[1] = 0;
    args[2] = (u32)(uintptr_t)b->parameter;
    args[3] = 0;
    assert(w32_call_impl(find_impl("SystemParametersInfoW"), args, 4) == 1);
    assert(b->parameter[0] == 31 && b->parameter[1] == canary);

    b->logfont[0] = (u32)-19;
    b->logfont[4] = 700;
    ((u8 *)b->logfont)[20] = 1; /* italic */
    ((u8 *)b->logfont)[23] = 1; /* DEFAULT_CHARSET */
    const u16 face[] = {'A', 'r', 'i', 'a', 'l', 0};
    memcpy((u8 *)b->logfont + 28, face, sizeof(face));
    u64 font = beer_CreateFontIndirectW((const u8 *)b->logfont);
    assert(font && font <= UINT32_MAX);
    args[0] = (u32)(uintptr_t)b->logfont;
    u64 forwarded_font = w32_call_impl(find_impl("CreateFontIndirectW"), args, 1);
    assert(forwarded_font && forwarded_font <= UINT32_MAX);
    u32 native_font[23];
    assert(beer_GetObjectW(font, sizeof(native_font), native_font) == 92);
    assert((s32)native_font[0] == -19 && native_font[4] == 700);
    u64 fonts[] = {font, forwarded_font};
    for (size_t i = 0; i < sizeof(fonts) / sizeof(*fonts); ++i) {
        args[0] = (u32)fonts[i];
        args[1] = args[2] = 0;
        assert(w32_GetObjectW(args) == 92); /* Null output size query. */
        args[1] = 92;
        args[2] = (u32)(uintptr_t)b->font;
        assert(w32_GetObjectW(args) == 92);
        assert(!memcmp(b->font, native_font, 92) && b->font[23] == canary);
    }
    args[0] = 0; /* WHITE_BRUSH */
    u64 brush = beer_GetStockObject(0);
    assert(brush && brush <= UINT32_MAX);
    assert(w32_call_impl(find_impl("GetStockObject"), args, 1) == brush);
    args[0] = (u32)brush;
    args[1] = args[2] = 0;
    assert(w32_GetObjectW(args) == 12);
    args[1] = 12;
    args[2] = (u32)(uintptr_t)b->brush;
    assert(w32_GetObjectW(args) == 12);
    assert(b->brush[0] == 0 && b->brush[1] == 0xffffff && b->brush[2] == 0);
    assert(b->brush[3] == canary);

    u64 bitmap = beer_CreateCompatibleBitmap(0, 3, 2);
    assert(bitmap && bitmap <= UINT32_MAX);
    args[0] = (u32)bitmap;
    args[1] = args[2] = 0;
    assert(w32_GetObjectW(args) == 24);
    memset(b->bitmap, 0xa5, 24);
    args[1] = 23; /* A partial BITMAP must not be written. */
    args[2] = (u32)(uintptr_t)b->bitmap;
    assert(!w32_GetObjectW(args));
    for (size_t i = 0; i < 6; ++i) assert(b->bitmap[i] == 0xa5a5a5a5u);
    assert(b->bitmap[6] == canary);
    args[1] = 24;
    assert(w32_GetObjectW(args) == 24);
    assert(b->bitmap[0] == 0 && b->bitmap[1] == 3 && b->bitmap[2] == 2);
    assert(b->bitmap[3] == 12 && b->bitmap[4] == (32u << 16 | 1u));
    assert(b->bitmap[5] == 0 && b->bitmap[6] == canary);

    args[0] = 0;
    u64 layout = w32_call_impl(find_impl("GetKeyboardLayout"), args, 1);
    assert(layout);
    args[1] = 0;
    assert(w32_GetKeyboardLayoutList(args) == 1);
    args[0] = 1;
    args[1] = (u32)(uintptr_t)b->layouts;
    assert(w32_GetKeyboardLayoutList(args) == 1);
    assert(b->layouts[0] == layout && b->layouts[1] == canary);
    u32 ime_args[] = {(u32)layout};
    assert(!w32_ImmIsIME(ime_args));
    args[0] = (u32)-1;
    assert(!w32_GetKeyboardLayoutList(args) && g_last_error == 87);
    assert(b->layouts[1] == canary);
    args[0] = 1;
    args[1] = 0;
    assert(!w32_GetKeyboardLayoutList(args) && g_last_error == 87);

    args[0] = 'Q';
    assert(w32_CharLowerW(args) == 'q');
    args[0] = '7';
    assert(w32_CharLowerW(args) == '7');
    const u16 mixed[] = {'A', 'b', 'Z', '9', '!', 0, 0x55aa, 0xaa55};
    memcpy(b->text, mixed, sizeof(mixed));
    args[0] = (u32)(uintptr_t)b->text;
    assert(w32_CharLowerW(args) == args[0]);
    assert(b->text[0] == 'a' && b->text[1] == 'b' && b->text[2] == 'z');
    assert(b->text[3] == '9' && b->text[4] == '!' && !b->text[5]);
    assert(b->text[6] == 0x55aa && b->text[7] == 0xaa55);

    /* Registration builds a host bridge for this opaque guest address, but
     * neither registration nor GetClassInfo executes the callback. Restore
     * only the class slot and registration globals touched by this fixture. */
    const char class_name[] = "BeerWow32UiContractFixture";
    for (size_t i = 0; i < sizeof(class_name); ++i) b->class_name[i] = (u8)class_name[i];
    int saved_count = g_window_class_count;
    assert(saved_count < MAX_WINDOW_CLASSES);
    __typeof__(g_window_classes[0]) saved_slot = g_window_classes[saved_count];
    u64 saved_proc = g_window_proc, saved_last_proc = g_last_class_proc;
    u64 saved_instance = g_window_instance, saved_icon = g_window_icon;
    u64 saved_small_icon = g_window_small_icon;
    u32 saved_registerclass = g_api_registerclass;
    const u32 fields[] = {3, 0x123450, 8, 12, 0x400000, 0x20000001,
        0x20000002, (u32)brush, 101, (u32)(uintptr_t)b->class_name};
    memcpy(b->window_class, fields, sizeof(fields));
    assert(w32_register_class(b->window_class, 0));
    assert(g_window_class_count == saved_count + 1);
    assert(g_window_classes[saved_count].info.lpfnWndProc != fields[1]);
    assert(w32_proc_from_native(g_window_classes[saved_count].info.lpfnWndProc) == fields[1]);
    args[0] = fields[4];
    args[1] = fields[9];
    args[2] = (u32)(uintptr_t)b->class_info;
    assert(w32_GetClassInfoW(args) == 1);
    assert(!memcmp(b->class_info, fields, 40) && b->class_info[10] == canary);
    args[2] = 0;
    assert(!w32_GetClassInfoW(args) && g_last_error == 87);
    pthread_mutex_lock(&g_window_class_lock);
    g_window_classes[saved_count] = saved_slot;
    g_window_class_count = saved_count;
    pthread_mutex_unlock(&g_window_class_lock);
    g_window_proc = saved_proc;
    g_last_class_proc = saved_last_proc;
    g_window_instance = saved_instance;
    g_window_icon = saved_icon;
    g_window_small_icon = saved_small_icon;
    g_api_registerclass = saved_registerclass;
    assert(beer_DeleteObject(bitmap));
    assert(beer_DeleteObject(forwarded_font));
    assert(beer_DeleteObject(font));
    w32_heap_free(b);
}

static void wow32_version_contract_test(void)
{
    u8 *memory = w32_heap_alloc(4096, 1);
    assert(memory);
    char *path = (void *)memory;
    strcpy(path, "/tmp/beer-version-abi-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0);
    u8 fixture[1024];
    version_fixture_build(fixture, 0);
    assert(write(fd, fixture, sizeof(fixture)) == sizeof(fixture));
    close(fd);
    u16 *wide_path = (void *)(memory + 256);
    for (size_t i = 0; i <= strlen(path); ++i) wide_path[i] = (u8)path[i];
    u32 *output = (void *)(memory + 512);
    output[0] = 0x12345678; output[1] = 0xaabbccdd;
    u32 size_args[] = {(u32)(uintptr_t)wide_path, (u32)(uintptr_t)output};
    assert(w32_call_impl(find_impl("GetFileVersionInfoSizeW"), size_args, 2) == 92);
    assert(!output[0] && output[1] == 0xaabbccdd);
    size_args[0] = (u32)(uintptr_t)path;
    assert(w32_call_impl(find_impl("GetFileVersionInfoSizeA"), size_args, 2) == 92);
    u8 *block = memory + 1024;
    u32 info_args[] = {(u32)(uintptr_t)wide_path, 0, 92, (u32)(uintptr_t)block};
    assert(w32_call_impl(find_impl("GetFileVersionInfoW"), info_args, 4));
    assert(!memcmp(block, fixture + 640, 92));
    info_args[0] = (u32)(uintptr_t)path;
    assert(w32_call_impl(find_impl("GetFileVersionInfoA"), info_args, 4));
    const u16 root[] = {'\\', 0};
    u16 *query = (void *)(memory + 768);
    memcpy(query, root, sizeof(root));
    u32 query_args[] = {(u32)(uintptr_t)block, (u32)(uintptr_t)query,
                         (u32)(uintptr_t)output, (u32)(uintptr_t)(output + 2)};
    output[0] = 0; output[1] = 0xaabbccdd;
    output[2] = 0; output[3] = 0x99887766;
    assert(w32_VerQueryValueW(query_args));
    assert(output[0] == (u32)(uintptr_t)(block + 40) && output[1] == 0xaabbccdd);
    assert(output[2] == 52 && output[3] == 0x99887766);
    assert(*(u32 *)(uintptr_t)output[0] == 0xfeef04bd);
    query_args[0] = 0;
    assert(!w32_VerQueryValueW(query_args) && g_last_error == 87);
    assert(output[1] == 0xaabbccdd && output[3] == 0x99887766);
    const char *names[] = {"GetFileVersionInfoSizeW", "GetFileVersionInfoSizeA",
                           "GetFileVersionInfoW", "GetFileVersionInfoA", "VerQueryValueW"};
    const u32 bytes[] = {8, 8, 16, 16, 16};
    for (size_t n = 0; n < sizeof(names) / sizeof(*names); ++n) {
        int found = 0;
        for (size_t i = 0; i < sizeof(g_w32_apis) / sizeof(g_w32_apis[0]); ++i)
            if (!strcmp(g_w32_apis[i].name, names[n])) {
                assert(g_w32_apis[i].arg_bytes == bytes[n]);
                found = 1;
            }
        assert(found);
    }
    assert(!unlink(path));
    w32_heap_free(memory);
}

static void wow32_named_resource_contract_test(void)
{
    u8 *image = w32_heap_alloc(4096, 1);
    assert(image);
    ((DosHdr *)image)->lfanew = 0x80;
    W32NtHdrs *nt = (void *)(image + 0x80);
    nt->opt.dirs[2] = (DataDir){0x400, 0x400};
    u8 *root = image + 0x400;
    ((ResourceDir *)root)->id_count = 1;
    *(ResourceEntry *)(root + 16) = (ResourceEntry){10, 0x80000020};
    ((ResourceDir *)(root + 32))->named_count = 1;
    *(ResourceEntry *)(root + 48) = (ResourceEntry){0x80000080, 0x80000040};
    ((ResourceDir *)(root + 64))->id_count = 1;
    *(ResourceEntry *)(root + 80) = (ResourceEntry){1033, 96};
    *(ResourceData *)(root + 96) = (ResourceData){0x600, 4, 0, 0};
    const u16 resource_name[] = {4, 'T', 'E', 'S', 'T'};
    memcpy(root + 128, resource_name, sizeof(resource_name));
    u16 *guest_name = (void *)(image + 0x900);
    const u16 name[] = {'t', 'e', 's', 't', 0};
    memcpy(guest_name, name, sizeof(name));
    u32 module = (u32)(uintptr_t)image, guest = (u32)(uintptr_t)guest_name;
    u32 args[] = {module, guest, 10};
    assert(w32_FindResourceW(args) == module + 0x460);
    u32 ex[] = {module, 10, guest, 1033};
    assert(w32_FindResourceExW(ex) == module + 0x460);
    char host_name[] = "TEST";
    assert((uintptr_t)host_name > UINT32_MAX);
    assert(w32_find_resource(module, 10, (uintptr_t)host_name, 1033) == module + 0x460);
    u32 free_args[] = {module + 0x600};
    assert(!w32_call_impl(find_impl("FreeResource"), free_args, 1));
    int found = 0;
    for (size_t i = 0; i < sizeof(g_w32_apis) / sizeof(g_w32_apis[0]); ++i)
        if (!strcmp(g_w32_apis[i].name, "FreeResource")) {
            assert(g_w32_apis[i].arg_bytes == 4);
            found = 1;
        }
    assert(found);
    w32_heap_free(image);
}

static void process_security_contract_test(void)
{
    static const char xml[] =
        "<?xml version='1.0'?><assembly xmlns='urn:schemas-microsoft-com:asm.v1'>"
        "<!-- level='asInvoker' -->"
        "<trustInfo xmlns='urn:schemas-microsoft-com:asm.v3'><security><requestedPrivileges>"
        "<requestedExecutionLevel uiAccess='false' level = 'requireAdministrator'/>"
        "</requestedPrivileges></security></trustInfo></assembly>";
    assert(beer_manifest_xml_level((const u8 *)xml, strlen(xml)) == 3);
    const char *comment = "<assembly><!-- <requestedExecutionLevel level='requireAdministrator'/> --></assembly>";
    assert(beer_manifest_xml_level((const u8 *)comment, strlen(comment)) == 0);
    const char *bad = "<assembly><trustInfo>";
    assert(beer_manifest_xml_level((const u8 *)bad, strlen(bad)) == -1);
    const char *dtd = "<!DOCTYPE assembly [<!ENTITY x 'test'>]><assembly/>";
    assert(beer_manifest_xml_level((const u8 *)dtd, strlen(dtd)) == -1);
    /* A UTF-16LE BOM and XML declaration are handled by the real XML parser. */
    u16 utf16[512] = {0xfeff};
    for (size_t i = 0; i < strlen(xml); ++i) utf16[i + 1] = (u8)xml[i];
    /* The declaration has no encoding attribute, so BOM selects UTF-16. */
    assert(beer_manifest_xml_level((const u8 *)utf16, (strlen(xml) + 1) * 2) == 3);
    int saved_token = g_process_elevated;
    const char *prior = getenv("_BEER_PRIMARY_TOKEN");
    char *saved_env = prior ? strdup(prior) : NULL;
    for (int bitness = 0; bitness < 2; ++bitness) {
        u8 image[4096] = {0};
        *(u16 *)image = MZ_MAGIC;
        *(u32 *)(image + 0x3c) = 0x80;
        *(u32 *)(image + 0x80) = PE_SIG;
        *(u16 *)(image + 0x86) = 1;
        size_t opt = 0x98, dirs = bitness ? 112 : 96;
        *(u16 *)(image + 0x94) = dirs + 128;
        *(u16 *)(image + opt) = bitness ? PE32PLUS : 0x10b;
        *(u32 *)(image + opt + dirs - 4) = 16;
        DataDir *resources = (void *)(image + opt + dirs + 16);
        *resources = (DataDir){0x400, 0x800};
        u8 *root = image + 0x400;
        ((ResourceDir *)root)->id_count = 1;
        *(ResourceEntry *)(root + 16) = (ResourceEntry){24, 0x80000020};
        ((ResourceDir *)(root + 32))->id_count = 1;
        *(ResourceEntry *)(root + 48) = (ResourceEntry){1, 0x80000040};
        ((ResourceDir *)(root + 64))->id_count = 1;
        *(ResourceEntry *)(root + 80) = (ResourceEntry){1033, 96};
        *(ResourceData *)(root + 96) = (ResourceData){0x480, sizeof(xml) - 1, 0, 0};
        memcpy(root + 128, xml, sizeof(xml));
        SecHdr *section = (void *)(image + opt + dirs + 128);
        section->vrva = section->raw_off = 0x400;
        section->raw_sz = 0x800;
        assert(beer_security_image_level(image, sizeof(image), 1) == 3);
        assert(beer_security_image_level(image, sizeof(image), 0) == 3);
        unsetenv("_BEER_PRIMARY_TOKEN");
        assert(beer_security_init(image, sizeof(image)) && beer_process_elevated() == 1);
        setenv("_BEER_PRIMARY_TOKEN", "0", 1);
        assert(!beer_security_init(image, sizeof(image)) && g_last_error == 740);
        assert(!getenv("_BEER_PRIMARY_TOKEN"));
        setenv("_BEER_PRIMARY_TOKEN", "1", 1);
        assert(beer_security_init(image, sizeof(image)) && beer_process_elevated() == 1);
        /* Remove the manifest: explicit false must override stale true state;
         * explicit true must survive an asInvoker/no-manifest child. */
        resources->rva = resources->size = 0;
        for (int token = 0; token <= 1; ++token) {
            setenv("_BEER_PRIMARY_TOKEN", token ? "1" : "0", 1);
            assert(beer_security_init(image, sizeof(image)) && beer_process_elevated() == token);
            setenv("_BEER_PRIMARY_TOKEN", "stale", 1);
            /* A stale image name (this process's own) never reaches a child; the one given for the child does, once. */
            setenv("_BEER_IMAGE_NAME", "stale.exe", 1);
            char **env = beer_inherit_environment(NULL, token ? "_BEER_IMAGE_NAME=CLS-srep_x64.exe" : NULL);
            assert(env);
            int seen = 0, images = 0;
            for (size_t i = 0; env[i]; ++i) {
                if (!strncmp(env[i], "_BEER_IMAGE_NAME=", 17)) {
                    assert(token && !strcmp(env[i], "_BEER_IMAGE_NAME=CLS-srep_x64.exe"));
                    ++images;
                }
                if (strncmp(env[i], "_BEER_PRIMARY_TOKEN=", 20)) continue;
                assert(!strcmp(env[i], token ? "_BEER_PRIMARY_TOKEN=1" : "_BEER_PRIMARY_TOKEN=0"));
                ++seen;
            }
            assert(seen == 1);
            assert(images == (token ? 1 : 0));
            unsetenv("_BEER_IMAGE_NAME");
            free(env);
        }
        unsetenv("_BEER_PRIMARY_TOKEN");
        assert(beer_security_init(image, sizeof(image)) && beer_process_elevated() == 0);
        setenv("_BEER_PRIMARY_TOKEN", "invalid", 1);
        assert(!beer_security_init(image, sizeof(image)) && g_last_error == 13);
        resources->rva = sizeof(image) - 1;
        resources->size = 128;
        assert(beer_security_image_level(image, sizeof(image), 1) == -1);
    }
    g_process_elevated = saved_token;
    if (saved_env) { setenv("_BEER_PRIMARY_TOKEN", saved_env, 1); free(saved_env); }
    else unsetenv("_BEER_PRIMARY_TOKEN");
}

/* Asynchronous OVERLAPPED reads (FILE_FLAG_OVERLAPPED regular files): pending or inline completion, data,
 * GetOverlappedResult waiting, end of file, completion-port packets and CancelIoEx. The file is dropped from the
 * page cache first so the reads take the asynchronous path. */
static void evict_file(const char *host)
{
    int fd = open(host, O_RDONLY);
    assert(fd >= 0);
    fdatasync(fd);
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    close(fd);
}
static void read_trace_reused_handle_test(void)
{
    char temp[] = "/tmp/beer-read-trace-XXXXXX";
    int trace = mkstemp(temp);
    assert(trace >= 0 && !unlink(temp));
    const int previous = g_read_trace_fd;
    g_read_trace_fd = trace;
    u64 first = 0;
    const char *const names[] = {"first-test.ini", "second-test.asset"};
    for (unsigned i = 0; i < 2; ++i) {
        int fd = open("/dev/zero", O_RDONLY | O_CLOEXEC);
        assert(fd >= 0);
        const u64 handle = fh_alloc(fd, names[i], names[i]);
        assert(handle != INVALID_HANDLE_VALUE64);
        if (!i) first = handle;
        else assert(handle == first);
        u8 byte = 0xff;
        u32 got = 0;
        assert(impl_ReadFile(handle, &byte, 1, &got, NULL) && got == 1 && !byte);
        assert(impl_CloseHandle(handle));
    }
    g_read_trace_fd = previous;
    char log[1024] = {0};
    ssize_t n = pread(trace, log, sizeof(log) - 1, 0);
    assert(n > 0 && !close(trace));
    const char *first_line = strstr(log, " first-test.ini\n");
    assert(first_line && strstr(first_line, " second-test.asset\n"));
}

static void async_file_read_contract_test(void)
{
    char host[] = "/tmp/beer-async-read-XXXXXX";
    int fd = mkstemp(host);
    assert(fd >= 0);
    enum { SIZE = 1 << 20, CHUNK = 65536 };
    u8 *data = malloc(SIZE);
    assert(data);
    for (u32 i = 0; i < SIZE; ++i) data[i] = (u8)(i * 7 + (i >> 12));
    assert(write(fd, data, SIZE) == SIZE);
    close(fd);
    char guest[PATH_MAX];
    snprintf(guest, sizeof(guest), "Z:%s", host);
    for (char *c = guest; *c; ++c) if (*c == '/') *c = '\\';
    const u64 file = impl_CreateFileA(guest, 0x80000000u, 1, 0, 3, 0x40000080u, 0);   /* FILE_FLAG_OVERLAPPED */
    assert(file != INVALID_HANDLE_VALUE64 && fh_is_async(file));
    u8 *buffer = malloc(CHUNK);
    assert(buffer);

    /* Event-signalled read, waited for with GetOverlappedResult. */
    evict_file(host);
    WIN_OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = 7 * 4096;
    ov.hEvent = event_alloc(1, 1);                       /* initially set: ReadFile must reset it */
    u32 got = 0;
    const u64 ok = impl_ReadFile(file, buffer, CHUNK, NULL, &ov);
    assert(ok || g_last_error == 997);
    assert(impl_GetOverlappedResult(file, &ov, &got, 1) && got == CHUNK);
    assert(!memcmp(buffer, data + 7 * 4096, CHUNK));
    assert(impl_WaitForSingleObject(ov.hEvent, 0) == 0);
    assert(g_async_workers > 0 || ok);

    /* Past the end: no data, end-of-file. */
    memset(&ov, 0, sizeof(ov));
    ov.Offset = SIZE;
    ov.hEvent = event_alloc(1, 0);
    const u64 eof = impl_ReadFile(file, buffer, CHUNK, NULL, &ov);
    got = 1;
    const u64 eof_result = impl_GetOverlappedResult(file, &ov, &got, 1);
    assert(got == 0);
    assert(eof_result || g_last_error == 38);
    (void)eof;

    /* Completion port: the packet carries the key, the OVERLAPPED and the byte count. */
    const u64 port = impl_CreateIoCompletionPort(file, 0, 77, 0);
    assert(port);
    evict_file(host);
    memset(&ov, 0, sizeof(ov));
    ov.Offset = 3 * CHUNK;
    memset(buffer, 0, CHUNK);
    const u64 queued = impl_ReadFile(file, buffer, CHUNK, NULL, &ov);
    assert(queued || g_last_error == 997);
    u32 bytes = 0;
    u64 key = 0, overlapped = 0;
    assert(impl_GetQueuedCompletionStatus(port, &bytes, &key, &overlapped, 5000));
    assert(key == 77 && overlapped == (u64)(uintptr_t)&ov && bytes == CHUNK);
    assert(ov.Internal == 0 && ov.InternalHigh == CHUNK && !memcmp(buffer, data + 3 * CHUNK, CHUNK));

    /* Nothing is queued any more: CancelIoEx finds nothing. */
    assert(!impl_CancelIoEx(file, &ov) && g_last_error == 1168);
    assert(impl_CloseHandle(file));
    impl_CloseHandle(port);
    unlink(host);
    free(buffer);
    free(data);
    puts("asynchronous OVERLAPPED file reads: PASS");
}

static void alpc_attribute_contract_test(void)
{
    assert(impl_GetProcAddress(HMOD_NTDLL, "AlpcGetHeaderSize"));
    assert(impl_GetProcAddress(HMOD_NTDLL, "AlpcInitializeMessageAttribute"));
    assert(impl_GetProcAddress(HMOD_NTDLL, "AlpcGetMessageAttribute"));
    const u32 flags = 0xfe000000u;
    const u32 offsets[] = {8, 32, 64, 96, 120, 144, 152};
    struct { BeerAlpcAttributes header; u8 body[152]; u64 guard; } b;
    memset(&b, 0xa5, sizeof(b));
    struct { u64 needed, guard; } size = {0, 0x12345678};
    assert(impl_AlpcGetHeaderSize(0) == 8);
    assert(impl_AlpcInitializeMessageAttribute(flags, NULL, 0, &size.needed) == 0xc0000023u);
    assert(size.needed == 160 && size.guard == 0x12345678);
    assert(impl_AlpcInitializeMessageAttribute(flags, &b.header, 159, &size.needed) == 0xc0000023u);
    assert(b.header.allocated == 0xa5a5a5a5);
    assert(!impl_AlpcInitializeMessageAttribute(flags, &b.header, 160, &size.needed));
    assert(b.header.allocated == flags && !b.header.valid && b.guard == 0xa5a5a5a5a5a5a5a5ULL);
    for (unsigned i = 0; i < 7; ++i)
        assert(impl_AlpcGetMessageAttribute(&b.header, 0x80000000u >> i) ==
               (u64)(uintptr_t)&b + offsets[i]);
    for (size_t i = 0; i < sizeof(b.body); ++i) assert(b.body[i] == 0xa5);
    assert(!impl_AlpcGetMessageAttribute(&b.header, 0xc0000000u));
    assert(!impl_AlpcGetMessageAttribute(&b.header, 0));
    assert(!impl_AlpcInitializeMessageAttribute(0x92000000u, &b.header, 160, &size.needed));
    assert(size.needed == 64);
    assert(impl_AlpcGetMessageAttribute(&b.header, 0x02000000u) == (u64)(uintptr_t)&b + 56);
    assert(!impl_AlpcGetMessageAttribute(&b.header, 0x40000000u));
}

static void service_manager_contract_test(void)
{
    assert(find_impl("OpenSCManagerW") == (ImplFn)impl_OpenSCManagerW);
    assert(dll_name_to_handle_in("api-ms-win-service-management-l1-1-0.dll", 1, 0) == HMOD_ADVAPI);
    assert(impl_GetProcAddress(HMOD_ADVAPI, "OpenSCManagerW"));
    assert(!impl_OpenSCManagerW(u"remote", NULL, 1) && g_last_error == 1722);
    assert(!impl_OpenSCManagerA(NULL, "bogus", 1) && g_last_error == 1065);
    assert(!impl_OpenSCManagerW(NULL, NULL, 2) && g_last_error == 5);
    u64 connection = impl_OpenSCManagerW(NULL, NULL, 4);
    assert(connection && !impl_OpenServiceW(connection, u"Uninstalled", 1) && g_last_error == 1060);
    u32 needed = 123, returned = 123, resume = 123;
    assert(impl_EnumServicesStatusW(connection, 0x30, 3, NULL, 0, &needed, &returned, &resume));
    assert(!needed && !returned && !resume);
    assert(impl_CloseServiceHandle(connection));
    assert(!impl_CloseServiceHandle(connection) && g_last_error == 6);
    u64 next = impl_OpenSCManagerA(".", "ServicesActive", 0);
    assert(next && next != connection);
    assert(!impl_OpenServiceA(connection, "Uninstalled", 1) && g_last_error == 6);
    assert(!impl_EnumServicesStatusW(next, 0x30, 3, NULL, 0, &needed, &returned, NULL) && g_last_error == 5);
    assert(impl_CloseServiceHandle(next));
}

static void delay_load_contract_test(void)
{
    assert(find_impl("ResolveDelayLoadedAPI") == (ImplFn)impl_ResolveDelayLoadedAPI);
    u8 *image = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(image != MAP_FAILED);
    u8 *saved = g_img;
    u64 saved_size = g_img_size, base = (u64)(uintptr_t)image;
    g_img = image;
    g_img_size = 8192;
    BeerDelayDescriptor *d = (void *)(image + 0x100);
    *d = (BeerDelayDescriptor){.attributes = 1, .name = 0x200, .module = 0x240,
                                .iat = 0x1040, .names = 0x280};
    strcpy((char *)image + 0x200, "kernel32.dll");
    strcpy((char *)image + 0x302, "GetWindowsDirectoryW");
    u64 *names = (void *)(image + d->names), *iat = (void *)(image + d->iat);
    names[0] = 0x300;
    iat[0] = 0x1234;
    assert(!mprotect(image + 4096, 4096, PROT_READ));
    assert(!impl_ResolveDelayLoadedAPI(base, base + 0x100, 0, 0, base + d->iat, 0));
    assert(g_last_error == 87 && iat[0] == 0x1234);
    assert(!mprotect(image + 4096, 4096, PROT_READ | PROT_WRITE));
    assert(!impl_ResolveDelayLoadedAPI(base, base + 0x100, 0, 0, base + d->iat + 8, 0));
    assert(!impl_ResolveDelayLoadedAPI(base, base + 8190, 0, 0, base + d->iat, 0));
    u64 proc = impl_ResolveDelayLoadedAPI(base, base + 0x100, 0, 0, base + d->iat, 0);
    assert(proc && iat[0] == proc && *(u64 *)(image + d->module) == HMOD_K32);
    strcpy((char *)image + 0x302, "BeerAbsentDelayExport");
    assert(!impl_ResolveDelayLoadedAPI(base, base + 0x100, 0, 0, base + d->iat, 0));
    assert(g_last_error == 127 && iat[0] == proc);
    g_img = saved;
    g_img_size = saved_size;
    assert(!munmap(image, 8192));
}

static void well_known_sid_contract_test(void)
{
    assert(find_impl("CreateWellKnownSid") == (ImplFn)impl_CreateWellKnownSid);
    const u8 service[] = {1,1,0,0,0,0,0,5,19,0,0,0};
    const u8 admins[] = {1,2,0,0,0,0,0,5,32,0,0,0,0x20,2,0,0};
    u32 n = 0;
    u8 out[20];
    memset(out, 0xa5, sizeof(out));
    assert(!impl_CreateWellKnownSid(23, NULL, NULL, &n) && n == 12 && g_last_error == 122);
    assert(!impl_CreateWellKnownSid(26, NULL, out, &n) && n == 16 && g_last_error == 122);
    for (size_t i = 0; i < sizeof(out); ++i) assert(out[i] == 0xa5);
    assert(!impl_CreateWellKnownSid(26, NULL, NULL, &n) && n == 16 && g_last_error == 87);
    assert(impl_CreateWellKnownSid(26, NULL, out, &n) && n == 16);
    assert(!memcmp(out, admins, sizeof(admins)) && out[16] == 0xa5);
    assert(impl_CreateWellKnownSid(23, NULL, out, &n) && n == 12);
    assert(!memcmp(out, service, sizeof(service)));
    assert(impl_CreateWellKnownSid(7, NULL, out, &n) && n == 8 && out[1] == 0 && out[7] == 5);
    assert(!impl_CreateWellKnownSid(21, NULL, out, &n) && n == 8 && g_last_error == 87);
    assert(!impl_CreateWellKnownSid(23, out + 1, out, &n) && g_last_error == 87);
}

static void system_windows_directory_contract_test(void)
{
    u64 (__attribute__((ms_abi)) *wide)(u16 *, u32) =
        (void *)find_impl("GetSystemWindowsDirectoryW");
    u64 (__attribute__((ms_abi)) *ansi)(char *, u32) =
        (void *)find_impl("GetSystemWindowsDirectoryA");
    assert(wide && ansi);
    u16 w[32] = {0x1234};
    char a[32] = {'!'};
    const u32 n = strlen(g_windows_dir);
    assert(wide(w, n) == n + 1 && w[0] == 0x1234);
    assert(ansi(a, n) == n + 1 && a[0] == '!');
    assert(wide(NULL, 0) == n + 1 && ansi(NULL, 0) == n + 1);
    assert(wide(w, n + 1) == n && ansi(a, n + 1) == n);
    assert(!strcmp(a, g_windows_dir));
    for (u32 i = 0; i <= n; ++i) assert(w[i] == (u8)a[i]);
}

static u64 veh_guest_region_low, veh_guest_region_high, veh_guest_fault_rsp;
static int veh_guest_calls, veh_guest_boundary_ok;

static int32_t __attribute__((ms_abi)) veh_guest_stack_probe(void *exception_pointers)
{
    const BeerExceptionPointers64 *pointers = exception_pointers;
    volatile u8 here;
    ++veh_guest_calls;
    /* The handler runs on the guest stack below the fault, not on the (host) signal stack. */
    assert((u64)(uintptr_t)&here >= veh_guest_region_low && (u64)(uintptr_t)&here < veh_guest_fault_rsp - 0x1000);
    /* A nested exception raised from here must be able to unwind through this call to the fault context. */
    assert(t_veh_fault_ctx == pointers->context);
    u8 walk[0x4d0] __attribute__((aligned(16)));
    memset(walk, 0, sizeof(walk));
    veh_guest_boundary_ok = beer_veh_boundary_resolver((u64)(uintptr_t)beer_veh_handler_return, walk) &&
                            *(u64 *)(walk + 0xf8) == pointers->record->address &&
                            *(u64 *)(walk + 0x98) == veh_guest_fault_rsp &&
                            !beer_veh_boundary_resolver((u64)(uintptr_t)beer_veh_handler_return + 1, walk);
    *(u64 *)((u8 *)pointers->context + 0xf8) += 3;
    return BEER_EXCEPTION_CONTINUE_EXECUTION;
}

static void veh_guest_stack_contract_test(void)
{
    const size_t size = 1u << 20;
    u8 *region = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(region != MAP_FAILED);
    veh_guest_region_low = (u64)(uintptr_t)region;
    veh_guest_region_high = veh_guest_region_low + size;
    veh_guest_fault_rsp = veh_guest_region_high - 0x100;
    const u64 saved_low = g_guest_stack_low, saved_high = g_guest_stack_high;
    g_guest_stack_low = veh_guest_region_low;
    g_guest_stack_high = veh_guest_region_high;

    beer_veh_reset();
    assert(beer_veh_add(1, veh_guest_stack_probe));
    ucontext_t uc;
    memset(&uc, 0, sizeof(uc));
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    uc.uc_mcontext.gregs[REG_RIP] = 0x1000;
    uc.uc_mcontext.gregs[REG_RSP] = (greg_t)veh_guest_fault_rsp;
    assert(beer_dispatch_signal_to_veh(SIGFPE, &si, &uc));
    assert(veh_guest_calls == 1 && veh_guest_boundary_ok);
    assert(uc.uc_mcontext.gregs[REG_RIP] == 0x1003);
    assert(!t_veh_fault_ctx && !g_delivering_vectored_exception);

    beer_veh_reset();
    g_guest_stack_low = saved_low;
    g_guest_stack_high = saved_high;
    munmap(region, size);
}

static void winrt_apartment_contract_test(void)
{
    assert(find_impl("RoInitialize") == (ImplFn)impl_RoInitialize);
    assert(find_impl("RoUninitialize") == (ImplFn)impl_RoUninitialize);
    assert(impl_RoInitialize(2) == 0x80070057u);
    assert(impl_RoInitialize(1) == 0);
    {   /* TEB.ReservedForOle: Chromium's apartment check reads the flags at +0x14 */
        static u64 teb[0x1800 / 8];
        u64 previous = 0;
        teb[6] = (u64)(uintptr_t)teb;
        assert(!syscall(SYS_arch_prctl, 0x1004, &previous) && !syscall(SYS_arch_prctl, 0x1001, teb));
        impl_RoUninitialize();
        assert(!teb[0x1758 / 8]);
        assert(impl_CoInitializeEx(0, 2) == 0 && (*(u32 *)(uintptr_t)(teb[0x1758 / 8] + 0x14) & 0x1c0u) == 0x80u);
        impl_CoUninitialize();
        assert(impl_RoInitialize(1) == 0 && (*(u32 *)(uintptr_t)(teb[0x1758 / 8] + 0x14) & 0x1c0u) == 0x140u);
        assert(!syscall(SYS_arch_prctl, 0x1001, previous));
    }
    assert(impl_CoInitializeEx(0, 0) == 1);
    assert(impl_CoInitialize(0) == 0x80010106u);
    impl_RoUninitialize();
    assert(impl_RoInitialize(0) == 0x80010106u);
    impl_CoUninitialize();
    assert(impl_RoInitialize(0) == 0);
    impl_RoUninitialize();
}

static void winrt_string_empty_contract_test(void)
{
    const u16 text[] = { 'x', 0 }, embedded_nul[] = { 0, 'x', 0 };
    BeerHString header, *string = NULL;
    assert(find_impl("WindowsIsStringEmpty") == (ImplFn)impl_WindowsIsStringEmpty);
    assert(impl_WindowsIsStringEmpty(NULL) == 1);
    assert(impl_WindowsCreateString(NULL, 0, &string) == 0 && !string);
    assert(impl_WindowsIsStringEmpty(string) == 1);
    assert(impl_WindowsCreateString(text, 1, &string) == 0 && string);
    assert(impl_WindowsIsStringEmpty(string) == 0);
    assert(impl_WindowsDeleteString(string) == 0);
    assert(impl_WindowsCreateStringReference(embedded_nul, 2, &header, &string) == 0);
    assert(string == &header && impl_WindowsIsStringEmpty(string) == 0);
    assert(impl_WindowsDeleteString(string) == 0);
}

static void package_path_contract_test(void)
{
    u16 path[2] = { 0x1234, 0x5678 };
    u32 capacity = 2;
    assert(impl_GetCurrentPackagePath(&capacity, path) == APPMODEL_ERROR_NO_PACKAGE);
    assert(capacity == 2 && path[0] == 0x1234 && path[1] == 0x5678);
    assert(impl_GetCurrentPackagePath2(0, &capacity, path) == APPMODEL_ERROR_NO_PACKAGE);
    assert(capacity == 2 && path[0] == 0x1234 && path[1] == 0x5678);
    assert(impl_GetCurrentPackagePath(NULL, path) == 87);
    assert(impl_GetCurrentPackagePath(&capacity, NULL) == 87 && capacity == 2);
    capacity = 0;
    assert(impl_GetCurrentPackagePath(&capacity, NULL) == APPMODEL_ERROR_NO_PACKAGE && !capacity);
}

static void trace_exception_caller_contract_test(void)
{
    u8 thunk[THUNK_SZ];
    u8 *saved_tramp = g_tramp;
    const int saved_trace = g_api_trace;
    const u64 saved_real = g_impl_real[0], saved_target = g_impl_targets[0];
    g_tramp = thunk;
    g_api_trace = 1;
    emit_impl_thunk(0, (u64)impl_RaiseException_entry);
    assert(g_impl_targets[0] == (u64)impl_RaiseException_entry);
    emit_impl_thunk(0, (u64)impl_RoInitialize);
    assert(g_impl_targets[0] == (u64)beer_trace_wrap);
    g_tramp = saved_tramp;
    g_api_trace = saved_trace;
    g_impl_real[0] = saved_real;
    g_impl_targets[0] = saved_target;
}

static void etw_provider_contract_test(void)
{
    const u8 provider[16] = {1};
    u64 first = 0, second = 0;
    assert(find_impl("EventSetInformation") == (ImplFn)impl_EventSetInformation);
    assert(impl_EventRegister(NULL, NULL, NULL, &first) == 87 && !first);
    assert(!impl_EventRegister(provider, NULL, NULL, &first) && first);
    assert(!impl_EventRegister(provider, NULL, NULL, &second) && second && second != first);
    assert(impl_EventSetInformation(first, 2, NULL, 1) == 87);
    assert(impl_EventSetInformation(first, 2, provider, sizeof(provider)) == 0);
    assert(!impl_EventUnregister(first));
    assert(impl_EventSetInformation(first, 2, provider, sizeof(provider)) == 6);
    assert(impl_EventUnregister(first) == 6);
    assert(!impl_EventUnregister(second));
}

static void *error_mode_worker(void *arg)
{
    (void)arg;
    assert(impl_GetThreadErrorMode() == 1);
    assert(impl_SetThreadErrorMode(0, NULL));
    assert(impl_GetThreadErrorMode() == 0);
    return NULL;
}

static void thread_error_mode_contract_test(void)
{
    assert(find_impl("SetThreadErrorMode") == (ImplFn)impl_SetThreadErrorMode);
    const u32 saved_process = (u32)impl_SetErrorMode(1);
    const u32 saved_thread = t_error_mode;
    const int saved_override = t_error_mode_set;
    u32 old_mode = ~0u;
    assert(impl_GetErrorMode() == 1 && impl_GetThreadErrorMode() == 1);
    assert(impl_SetThreadErrorMode(0x8002, &old_mode) && old_mode == 1);
    assert(!impl_SetThreadErrorMode(4, &old_mode) && g_last_error == 87 && old_mode == 1);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, error_mode_worker, NULL));
    assert(!pthread_join(thread, NULL));
    assert(impl_GetErrorMode() == 1 && impl_GetThreadErrorMode() == 0x8002);
    t_error_mode = saved_thread;
    t_error_mode_set = saved_override;
    impl_SetErrorMode(saved_process);
}

static void ilonly_pe32_contract_test(void)
{
    u8 file[0x400] = {0};
    DosHdr *dos = (DosHdr *)file;
    dos->magic = MZ_MAGIC;
    dos->lfanew = 0x80;
    *(u32 *)(file + 0x80) = PE_SIG;
    FileHdr *coff = (FileHdr *)(file + 0x84);
    coff->machine = 0x14c;
    coff->chars = 0x2000;
    coff->nsections = 1;
    coff->opthdr_sz = 224;
    u8 *opt = file + 0x98;
    *(u16 *)opt = 0x10b;
    *(u32 *)(opt + 56) = 0x2000;
    *(u32 *)(opt + 60) = 0x200;
    *(u32 *)(opt + 92) = 16;
    *(DataDir *)(opt + 96 + 14 * sizeof(DataDir)) = (DataDir){0x1020, 72};
    SecHdr *section = (SecHdr *)(opt + coff->opthdr_sz);
    section->vrva = 0x1000;
    section->vsz = section->raw_sz = 0x200;
    section->raw_off = 0x200;
    u8 *clr = file + 0x220;
    *(u32 *)clr = 72;
    *(DataDir *)(clr + 8) = (DataDir){0x1080, 32};
    *(u32 *)(clr + 16) = 1;
    memcpy(file + 0x280, "BSJB", 4);
    size_t length = 0;
    u8 *view = beer_map_ilonly_pe32(file, sizeof(file), &length);
    assert(view && length == 0x2000 && !memcmp(view + 0x1080, "BSJB", 4));
    assert(!munmap(view, length));
    *(u32 *)(clr + 16) = 3; /* IL-only, but 32BITREQUIRED */
    assert(!beer_map_ilonly_pe32(file, sizeof(file), &length));
    *(u32 *)(clr + 16) = 0x11; /* native entry point */
    assert(!beer_map_ilonly_pe32(file, sizeof(file), &length));
    *(u32 *)(clr + 16) = 1;
    assert(!beer_map_ilonly_pe32(file, sizeof(file) - 1, &length));
}

static void native_cpu_sets_and_create_file2_contract_test(void)
{
    typedef u64 (__attribute__((ms_abi)) *QueryCpuSets)(void *, u32, u32 *, u64, u32);
    QueryCpuSets query = (QueryCpuSets)find_impl("GetSystemCpuSetInformation");
    assert(query);
    u32 needed = 0;
    assert(!query(NULL, 0, &needed, 0, 0) && g_last_error == 122);
    assert(needed == 32 * win_processor_count() && needed <= 32 * 64);
    u8 sets[32 * 64 + 1];
    memset(sets, 0xa5, sizeof(sets));
    assert(!query(sets, needed - 1, &needed, 0, 0) && g_last_error == 122 && sets[0] == 0xa5);
    assert(query(sets, needed, &needed, UINT64_MAX, 0));
    for (u32 off = 0; off < needed; off += 32) {
        u32 header[3];
        memcpy(header, sets + off, sizeof(header));
        assert(header[0] == 32 && !header[1] && header[2] == 0x100 + off / 32);
        assert(!sets[off + 12] && !sets[off + 13] && sets[off + 14] == off / 32);
    }
    assert(sets[needed] == 0xa5);

    typedef u64 (__attribute__((ms_abi)) *CreateFile2Fn)(const u16 *, u32, u32, u32, const BeerCreateFile2Parameters *);
    CreateFile2Fn open_file = (CreateFile2Fn)find_impl("CreateFile2");
    assert(open_file);
    char host[] = "/tmp/beer-createfile2-XXXXXX";
    int fd = mkstemp(host);
    assert(fd >= 0 && !close(fd));
    u16 path[sizeof(host)];
    for (size_t i = 0; i < sizeof(host); ++i) path[i] = (u8)host[i];
    u64 handle = open_file(path, 0x80000000u, 1, 3, NULL);
    assert(handle != INVALID_HANDLE_VALUE64 && fh_close(handle));
    BeerCreateFile2Parameters params = {.size = sizeof(params), .attributes = 0x80u, .flags = 0x40000000u};
    handle = open_file(path, 0x80000000u, 1, 3, &params);
    assert(handle != INVALID_HANDLE_VALUE64 && fh_close(handle));
    --params.size;
    assert(open_file(path, 0x80000000u, 1, 3, &params) == INVALID_HANDLE_VALUE64 && g_last_error == 87);
    assert(!unlink(host));
    assert(open_file(path, 0x80000000u, 1, 3, NULL) == INVALID_HANDLE_VALUE64 && g_last_error == 2);
}

static void native_signal_fp_context_contract_test(void)
{
    ucontext_t signal_context = {0};
    struct _libc_fpstate fp = {0};
    signal_context.uc_mcontext.fpregs = &fp;
    fp.mxcsr = 0x1f80;
    fp.cwd = 0x37f;
    fp._xmm[6].element[0] = 0x12345678;
    _Alignas(16) u8 guest_context[0x4d0];
    beer_context_from_ucontext(guest_context, &signal_context);
    assert(*(u32 *)(guest_context + 0x30) & 8);
    assert(*(u32 *)(guest_context + 0x34) == 0x1f80);
    assert(!memcmp(guest_context + 0x100, &fp, 416));
    struct _libc_fpstate resumed = {0};
    ((u8 *)&resumed)[464] = 0x5a; /* Linux extended-state marker area */
    signal_context.uc_mcontext.fpregs = &resumed;
    assert(!beer_nt_continue_syscall(&signal_context, (uintptr_t)guest_context, 0));
    assert(resumed.mxcsr == 0x1f80 && resumed.cwd == 0x37f);
    assert(resumed._xmm[6].element[0] == 0x12345678);
    assert(((const u8 *)&resumed)[464] == 0x5a);
    signal_context.uc_mcontext.fpregs = NULL;
    beer_context_from_ucontext(guest_context, &signal_context);
    assert(!(*(u32 *)(guest_context + 0x30) & 8));
}

static void native_file_basic_information_contract_test(void)
{
    typedef u64 (__attribute__((ms_abi)) *QueryFile)(u64, void *, u8 *, u32, u32);
    QueryFile query = (QueryFile)find_impl("NtQueryInformationFile");
    assert(query);
    char path[] = "/tmp/beer-native-file-basic-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && !unlink(path));
    const struct timespec times[2] = {{1700000000, 123456700}, {1700000100, 234567800}};
    assert(!futimens(fd, times) && !fchmod(fd, 0444));
    struct stat st;
    assert(!fstat(fd, &st));
    u64 handle = fh_alloc(fd, "fixture", path);
    assert(handle != UINT64_MAX && fh_get(handle) == fd);
    u64 iosb[2] = {UINT64_MAX, UINT64_MAX};
    u64 output[6];
    memset(output, 0xa5, sizeof(output));
    assert(query(handle, iosb, (u8 *)output, 40, 4) == 0);
    assert(iosb[0] == 0 && iosb[1] == 40);
    assert(output[0] != 0);
    assert(output[1] == beer_unix_to_filetime(st.st_atim.tv_sec, st.st_atim.tv_nsec));
    assert(output[2] == beer_unix_to_filetime(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    assert(output[3] == beer_unix_to_filetime(st.st_ctim.tv_sec, st.st_ctim.tv_nsec));
    assert((u32)output[4] == 1 && output[5] == 0xa5a5a5a5a5a5a5a5ull);
    assert(query(handle, iosb, (u8 *)output, 39, 4) == 0xC0000004u);
    assert(output[5] == 0xa5a5a5a5a5a5a5a5ull);
    assert(fh_close(handle));
    assert(query(handle, iosb, (u8 *)output, 40, 4) == 0xC0000008u);
}

static void native_file_create_disposition_contract_test(void)
{
    char dir[] = "/tmp/beer-native-create-XXXXXX";
    assert(mkdtemp(dir));
    char host[sizeof(dir) + 8], path[sizeof(host) + 6];
    snprintf(host, sizeof(host), "%s/file", dir);
    const int len = snprintf(path, sizeof(path), "\\??\\Z:%s", host);
    assert(len > 0 && len < (int)sizeof(path));
    u16 wide[sizeof(path)];
    for (int i = 0; i <= len; ++i) wide[i] = path[i] == '/' ? '\\' : (u8)path[i];
    const struct { u16 length, maximum; u32 padding; const u16 *buffer; } unicode = {
        len * 2, (len + 1) * 2, 0, wide
    };
    const struct { u32 length, padding; u64 root; const void *name; u32 flags; u32 pad; u64 sd, qos; }
        attrs = { 48, 0, 0, &unicode, 0x40, 0, 0, 0 };
    static const struct { u32 disposition, status, action; off_t size; } cases[] = {
        {1, 0xc0000034u, 0, 0}, /* FILE_OPEN: missing */
        {4, 0xc0000034u, 0, 0}, /* FILE_OVERWRITE: missing */
        {3, 0, 2, 0},           /* FILE_OPEN_IF: create */
        {2, 0xc0000035u, 0, 0}, /* FILE_CREATE: collision */
        {3, 0, 1, 7},           /* FILE_OPEN_IF: preserve data */
        {1, 0, 1, 7},           /* FILE_OPEN: preserve data */
        {4, 0, 3, 0},           /* FILE_OVERWRITE: truncate */
        {5, 0, 3, 0},           /* FILE_OVERWRITE_IF: truncate */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        BeerIoStatus iosb = {UINT64_MAX, UINT64_MAX};
        u64 h = UINT64_MAX;
        assert(beer_NtCreateFile(&h, 0xc0000000u, (const u8 *)&attrs, &iosb, NULL, 0, 7,
                                 cases[i].disposition) == cases[i].status);
        if (cases[i].status) {
            assert(h == UINT64_MAX);
            continue;
        }
        assert(!iosb.status && iosb.information == cases[i].action);
        struct stat st;
        const int fd = fh_get(h);
        assert(fd >= 0 && !fstat(fd, &st) && st.st_size == cases[i].size);
        assert(pwrite(fd, "payload", 7, 0) == 7 && fh_close(h));
    }
    assert(!unlink(host));
    BeerIoStatus iosb = {UINT64_MAX, UINT64_MAX};
    u64 h = 0;
    assert(!beer_NtCreateFile(&h, 0xc0000000u, (const u8 *)&attrs, &iosb, NULL, 0, 7, 5));
    assert(!iosb.status && iosb.information == 2 && fh_close(h));
    assert(!unlink(host));

    /* Both the regular and overlapped branches must set the success error. */
    for (u32 creation = 2; creation <= 4; creation += 2) {
        const u32 flags = creation == 4 ? 0x40000000u : 0;
        g_last_error = 123;
        h = impl_CreateFileW(wide + 4, 0xc0000000u, 7, 0, creation, flags, 0);
        assert(h != INVALID_HANDLE_VALUE64 && !g_last_error);
        assert(write(fh_get(h), "payload", 7) == 7 && fh_close(h));
        g_last_error = 123;
        h = impl_CreateFileW(wide + 4, 0xc0000000u, 7, 0, creation, flags, 0);
        assert(h != INVALID_HANDLE_VALUE64 && g_last_error == 183);
        struct stat st;
        assert(!fstat(fh_get(h), &st) && st.st_size == (creation == 4 ? 7 : 0));
        assert(fh_close(h) && !unlink(host));
    }
    assert(!rmdir(dir));
}

static void native_file_standard_information_contract_test(void)
{
    char dir[] = "/tmp/beer-native-file-standard-XXXXXX";
    assert(mkdtemp(dir));
    char path[sizeof(dir) + 8], alias[sizeof(dir) + 8];
    snprintf(path, sizeof(path), "%s/file", dir);
    snprintf(alias, sizeof(alias), "%s/link", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && !link(path, alias));
    assert(write(fd, "payload", 7) == 7);
    assert(!fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, 128 * 1024));
    struct stat st;
    assert(!fstat(fd, &st) && st.st_size == 7 && st.st_blocks * 512 >= 128 * 1024);
    u64 handle = fh_alloc(fd, "fixture", path);
    assert(handle != INVALID_HANDLE_VALUE64);

    BeerIoStatus iosb = {UINT64_MAX, UINT64_MAX};
    struct {
        s64 allocation, eof;
        u32 links;
        u8 delete_pending, directory, padding[2];
        u64 canary;
    } info;
    memset(&info, 0xa5, sizeof(info));
    assert(!beer_NtQueryInformationFile(handle, &iosb, (u8 *)&info, 24, 5));
    assert(info.allocation == st.st_blocks * 512 && info.eof == 7);
    assert(info.links == 2 && !info.delete_pending && !info.directory);
    assert(iosb.status == 0 && iosb.information == 24 && info.canary == 0xa5a5a5a5a5a5a5a5ull);
    assert(beer_NtQueryInformationFile(handle, &iosb, (u8 *)&info, 23, 5) == 0xC0000004u);
    assert(beer_NtQueryInformationFile(handle, &iosb, NULL, 24, 5) == 0xC0000005u);
    assert(fh_close(handle));

    fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fd >= 0);
    handle = fh_alloc(fd, "fixture directory", dir);
    assert(handle != INVALID_HANDLE_VALUE64);
    assert(!beer_NtQueryInformationFile(handle, &iosb, (u8 *)&info, 24, 5));
    assert(!info.allocation && !info.eof && info.links == 1 && info.directory);
    assert(fh_close(handle));
    assert(!unlink(alias) && !unlink(path) && !rmdir(dir));
}

/* The caller supplies a disposable ntfs-3g streams_interface=windows mount
 * containing fixture.bin:sample and a reference payload larger than 64 KiB. */
static void native_ntfs_stream_contract_test(const char *mount, const char *payload, int writable)
{
    char path[1024];
    const int len = snprintf(path, sizeof(path), "\\??\\GLOBALROOT\\Device\\HarddiskVolume2%s/fixture.bin:sample", mount);
    assert(mount[0] == '/' && len > 0 && len < (int)sizeof(path));
    u16 name[1024];
    for (int i = 0; i < len; ++i) name[i] = path[i] == '/' ? '\\' : (u8)path[i];
    const struct { u16 length, maximum; u32 padding; const u16 *buffer; } unicode = {
        len * 2, len * 2, 0, name
    };
    const struct { u32 length, padding; u64 root; const void *name; u32 flags; u32 pad; u64 sd, qos; }
        attrs = { 48, 0, 0, &unicode, 0x40, 0, 0, 0 };

    const int reference = open(payload, O_RDONLY | O_CLOEXEC);
    struct stat st;
    assert(reference >= 0 && !fstat(reference, &st) && st.st_size > 65536);
    const size_t bytes = (size_t)st.st_size;
    void *expected = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, reference, 0);
    assert(expected != MAP_FAILED);
    assert(!close(reference));

    u64 file = 0, section = 0;
    BeerIoStatus iosb = {0};
    const u32 protection = writable ? 4 : 2; /* PAGE_READWRITE / PAGE_READONLY */
    const u32 access = writable ? 0xc0100080u : 0x80100080u;
    /* FILE_OPEN_IF must reopen the named stream, including on a read-only mount. */
    assert(!beer_NtCreateFile(&file, access, (const u8 *)&attrs, &iosb, NULL, 0, 7, 3));
    assert(file && !iosb.status && iosb.information == 1);
    u64 standard[3] = {0};
    assert(!beer_NtQueryInformationFile(file, &iosb, (u8 *)standard, sizeof(standard), 5));
    assert(standard[1] == bytes);
    assert(!impl_NtCreateSection(&section, writable ? 6 : 4, NULL, NULL, protection, 0x08000000u, file));
    assert(fh_close(file));

    void *view = NULL;
    size_t view_size = 0;
    assert(!impl_NtMapViewOfSection(section, UINT64_MAX, &view, 0, 0, NULL, &view_size, 2, 0, protection));
    assert(view_size >= bytes && !memcmp(view, expected, bytes));
    if (writable) {
        u8 *mapped = view;
        const u8 original = mapped[bytes - 1];
        mapped[bytes - 1] ^= 0xff;
        assert(!msync(view, bytes, MS_SYNC));
        assert(!beer_NtCreateFile(&file, 0x80100080u, (const u8 *)&attrs, &iosb, NULL, 0, 7, 1));
        u8 actual = 0;
        assert(pread(fh_get(file), &actual, 1, (off_t)bytes - 1) == 1 && actual == mapped[bytes - 1]);
        assert(fh_close(file));
        mapped[bytes - 1] = original;
        assert(!msync(view, bytes, MS_SYNC));
    }
    assert(!impl_NtUnmapViewOfSection(UINT64_MAX, view));
    assert(beer_nt_section_close(section));
    assert(!munmap(expected, bytes));
}

static void native_volume_enumeration_contract_test(void)
{
    u16 name[50], root[6] = {0, 0, 0, 0, 0, 0xa5a5};
    u32 needed = 0;
    assert(impl_FindFirstVolumeW(name, 49) == INVALID_HANDLE_VALUE64 && g_last_error == 111);
    u64 search = impl_FindFirstVolumeW(name, 50);
    assert(search != INVALID_HANDLE_VALUE64);
    assert(!impl_GetVolumePathNamesForVolumeNameW(name, NULL, 0, &needed) && g_last_error == 234 && needed == 5);
    assert(impl_GetVolumePathNamesForVolumeNameW(name, root, 6, &needed));
    assert(root[0] == 'C' && root[1] == ':' && root[2] == '\\' && !root[3] && !root[4] && root[5] == 0xa5a5);
    assert(!impl_FindNextVolumeW(search, name, 49) && g_last_error == 111);
    assert(impl_FindNextVolumeW(search, name, 50));
    assert(impl_GetVolumePathNamesForVolumeNameW(name, root, 5, &needed) && root[0] == 'Z');
    assert(!impl_FindNextVolumeW(search, name, 50) && g_last_error == 18);
    assert(impl_FindVolumeClose(search));
    assert(!impl_FindVolumeClose(search) && g_last_error == 6);
}

static void native_hw_profile_contract_test(void)
{
    static const char config[] = "hklm\\system\\currentcontrolset\\control\\idconfigdb";
    static const char key[] = "hklm\\system\\currentcontrolset\\control\\idconfigdb\\hardware profiles\\0001";
    struct { BeerHwProfileInfoW profile; u32 canary; } out = { .canary = 0xa5a5a5a5 };
    out.profile.dock_info = 0x1234;
    assert(!impl_GetCurrentHwProfileW(&out.profile) && g_last_error == 2);
    assert(out.profile.dock_info == 0x1234);
    assert(!impl_GetCurrentHwProfileW(NULL) && g_last_error == 87);

    int saved_values = g_reg_value_count;
    reg_add_dword(config, "currentconfig", 1);
    reg_add_sz(key, "hwprofileguid", "{01234567-89ab-cdef-0123-456789abcdef}");
    reg_add_sz(key, "friendlyname", "Test profile");
    assert(impl_GetCurrentHwProfileW(&out.profile) && out.profile.dock_info == 3);
    reg_add_dword(key, "dockstate", 2);
    assert(impl_GetCurrentHwProfileW(&out.profile) && out.profile.dock_info == 2);
    assert(out.profile.guid[1] == '0' && out.profile.guid[37] == '}' && !out.profile.guid[38]);
    assert(out.profile.name[0] == 'T' && !out.profile.name[12] && out.canary == 0xa5a5a5a5);
    g_reg_value_count = saved_values;
}

static void native_object_contract_test(void)
{
    const u16 local_name[] = {'B','e','e','r','T','e','s','t',0};
    const u16 absolute_global[] = {
        '\\','B','a','s','e','N','a','m','e','d','O','b','j','e','c','t','s',0
    };
    u64 local = 0, global = 0, mutex = 0, alias = 0;
    assert(!impl_BaseGetNamedObjectDirectory(&local));
    assert(beer_object_directory_scope(local) == BEER_OBJECT_LOCAL);
    assert(beer_NtClose(local) == 0xC0000235u);
    BeerProcessUnicodeString string = {
        .Length = sizeof(absolute_global) - 2, .MaximumLength = sizeof(absolute_global),
        .Buffer = (u64)(uintptr_t)absolute_global,
    };
    BeerSyncObjectAttributes attrs = {
        .Length = sizeof(attrs), .ObjectName = (u64)(uintptr_t)&string,
    };
    assert(!impl_NtOpenDirectoryObject(&global, 0xF, &attrs));
    assert(beer_object_directory_scope(global) == BEER_OBJECT_GLOBAL);
    string.Length = sizeof(local_name) - 2;
    string.MaximumLength = sizeof(local_name);
    string.Buffer = (u64)(uintptr_t)local_name;
    attrs.RootDirectory = local;
    assert(!impl_NtCreateMutant(&mutex, 0x1f0001u, &attrs, 1));
    assert(impl_NtCreateMutant(&alias, 0x1f0001u, &attrs, 1) == 0xC0000035u && !alias);
    attrs.Attributes = 0x80;
    assert(impl_NtCreateMutant(&alias, 0x1f0001u, &attrs, 1) == 0x40000000u && alias == mutex);
    assert(!beer_NtClose(alias));
    attrs.RootDirectory = global;
    assert(impl_NtOpenMutant(&alias, 0x1f0001u, &attrs) == 0xC0000034u);
    assert(!beer_NtClose(global) && beer_NtClose(global) == NT_STATUS_INVALID_HANDLE);
    assert(impl_NtOpenMutant(&alias, 0x1f0001u, &attrs) == NT_STATUS_INVALID_HANDLE);
    alias = impl_OpenMutexW(0x1f0001u, 0, local_name);
    assert(alias == mutex);
    s64 no_wait = 0;
    assert(!impl_NtWaitForSingleObject(alias, 0, &no_wait));
    s32 previous = 7;
    assert(!impl_NtReleaseMutant(mutex, &previous) && previous == -1);
    assert(!impl_NtReleaseMutant(alias, &previous) && previous == 0);
    assert(impl_NtReleaseMutant(alias, &previous) == 0xC0000046u);
    assert(impl_CloseHandle(alias) && !beer_NtClose(mutex));
    assert(!impl_OpenMutexW(0x1f0001u, 0, local_name) && g_last_error == 2);

    u64 semaphore = 0;
    assert(!impl_NtCreateSemaphore(&semaphore, 0x1f0003, NULL, 0, 1));
    assert(impl_NtWaitForSingleObject(semaphore, 0, &no_wait) == 0x102);
    assert(!impl_NtReleaseSemaphore(semaphore, 1, &previous) && previous == 0);
    assert(impl_NtReleaseSemaphore(semaphore, 1, &previous) == 0xC0000047u);
    assert(!impl_NtWaitForSingleObject(semaphore, 0, &no_wait));
    assert(!beer_NtClose(semaphore));

    struct { DosHdr dos; NtHdrs64 nt; } image = {0};
    image.dos.magic = MZ_MAGIC;
    image.dos.lfanew = (u32)((const u8 *)&image.nt - (const u8 *)&image);
    assert(!impl_ImageNtHeader(&image));
    image.nt.sig = 0x4550;
    assert(impl_ImageNtHeader(&image) == (u64)(uintptr_t)&image.nt);
    assert(!impl_ImageNtHeader((const void *)1));

    u16 path[PATH_MAX + 3], expected[PATH_MAX + 3];
    u64 chars = impl_GetCurrentDirectoryW(PATH_MAX + 3, expected);
    assert(chars && chars < PATH_MAX + 2);
    assert(impl_RtlGetCurrentDirectory_U(0, NULL) == (chars + 1) * 2);
    assert(impl_RtlGetCurrentDirectory_U((u32)chars * 2, path) == (chars + 1) * 2);
    assert(impl_RtlGetCurrentDirectory_U(sizeof(path), path) == chars * 2);
    assert(!memcmp(path, expected, (chars + 1) * 2));
}

static void native_process_snapshot_contract_test(void)
{
    const char *saved_path = g_exe_host_path;
    g_exe_host_path = "/tmp/Test-\xc3\xa9.exe";
    const u16 expected[] = {'T','e','s','t','-',0xe9,'.','e','x','e',0};
    const u32 self = (u32)getpid();
    u32 worker_tid = 0;
    const u64 worker = impl_CreateThread(0, 0, 1, 0, 4, &worker_tid); /* never resumed */
    const u32 unknown_tid = UINT32_MAX;
    const u64 stand_in = impl_OpenThread(0, 0, unknown_tid);
    assert(worker && worker_tid && worker_tid != self && stand_in);

    /* A second live process with a same-loader record forces a linked entry. */
    int alive[2];
    assert(!pipe(alive));
    const pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        char unused;
        close(alive[1]);
        (void)read(alive[0], &unused, 1);
        _exit(0);
    }
    close(alive[0]);
    char record[320];
    snprintf(record, sizeof(record), "%s/%ld.proc", beer_runtime_dir(), (long)child);
    FILE *f = fopen(record, "w");
    assert(f);
    assert(fprintf(f, "%u\nWorker.exe\n", self) > 0);
    assert(!fclose(f));

    u32 required = 0;
    assert(impl_NtQuerySystemInformation(5, NULL, 0, &required) == 0xC0000004u);
    assert(required >= 2 * 0x100 + 2 * 0x50);
    _Alignas(8) u8 short_buffer[64];
    memset(short_buffer, 0xa5, sizeof(short_buffer));
    assert(impl_NtQuerySystemInformation(5, short_buffer, sizeof(short_buffer), &required) == 0xC0000004u);
    for (size_t i = 0; i < sizeof(short_buffer); ++i) assert(short_buffer[i] == 0xa5);
    assert(impl_NtQuerySystemInformation(5, NULL, 0, (u32 *)(uintptr_t)4) == NT_STATUS_ACCESS_VIOLATION);
    assert(impl_NtQuerySystemInformation(5, (void *)(uintptr_t)8, required, NULL) == NT_STATUS_ACCESS_VIOLATION);

    const u32 capacity = 256 * 1024;
    u8 *buffer = malloc(capacity);
    assert(buffer);
    memset(buffer, 0xa5, capacity);
    assert(!impl_NtQuerySystemInformation(5, buffer, capacity, &required));
    assert(required < capacity && buffer[required] == 0xa5);
    u32 offset = 0, seen = 0;
    for (;;) {
        assert(required - offset >= 0x100);
        const BeerSystemProcessInfo *info = (const void *)(buffer + offset);
        const u32 length = info->next ? info->next : required - offset;
        assert(!(length & 7) && length >= 0x100 && length <= required - offset);
        assert(info->thread_count <= (length - 0x100) / 0x50);
        uintptr_t name_floor = (uintptr_t)info + 0x100 + info->thread_count * 0x50;
        if (info->image_name.Length) {
            const uintptr_t name = info->image_name.Buffer, end = (uintptr_t)info + length;
            assert(!(info->image_name.Length & 1) && !(name & 1));
            assert(info->image_name.MaximumLength == info->image_name.Length + 2);
            assert(name >= name_floor && name <= end && info->image_name.MaximumLength <= end - name);
            assert(!*(const u16 *)(name + info->image_name.Length));
        }
        if (info->pid == self) {
            assert(!(seen & 1) && info->thread_count == 2 && info->session_id == 1);
            assert(info->image_name.Length == sizeof(expected) - 2);
            assert(!memcmp((const void *)(uintptr_t)info->image_name.Buffer, expected, sizeof(expected)));
            const BeerSystemThreadInfo *threads = (const void *)((const u8 *)info + 0x100);
            assert(threads[0].pid == self && threads[0].tid == self);
            assert(threads[1].pid == self && threads[1].tid == worker_tid);
            seen |= 1;
        } else if (info->pid == (u32)child) {
            assert(!(seen & 2) && info->parent_pid == self && !info->thread_count);
            seen |= 2;
        }
        if (!info->next) break;
        offset += info->next;
    }
    assert(seen == 3);
    free(buffer);
    assert(impl_TerminateThread(worker, 0) && impl_CloseHandle(worker));
    assert(impl_CloseHandle(stand_in));
    assert(!unlink(record));
    close(alive[1]);
    int child_status;
    assert(waitpid(child, &child_status, 0) == child && WIFEXITED(child_status));
    g_exe_host_path = saved_path;
}

/* GetProcAddress runs on many threads at once: every thunk must have its own slot and be complete when it is returned. */
static u64 thunk_race_result[8][64];
static void *thunk_race_worker(void *arg)
{
    const size_t w = (size_t)(uintptr_t)arg;
    for (size_t i = 0; i < 64; ++i) {
        const u64 entry = impl_thunk_new("ThunkRace", 0x1000 + w * 64 + i);
        const u8 *code = (const u8 *)(uintptr_t)entry;
        assert(entry && code[0] == 0x41 && code[1] == 0xBA && code[16] == 0xFF && code[17] == 0xE0);
        thunk_race_result[w][i] = entry;
    }
    return NULL;
}
static void thunk_allocation_contract_test(void)
{
    u8 *saved = g_tramp;
    const int saved_count = g_nstubs;
    g_tramp = mmap(NULL, (size_t)MAX_STUBS * THUNK_SZ, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(g_tramp != MAP_FAILED);
    pthread_t threads[8];
    for (size_t i = 0; i < 8; ++i) assert(!pthread_create(&threads[i], NULL, thunk_race_worker, (void *)(uintptr_t)i));
    for (size_t i = 0; i < 8; ++i) assert(!pthread_join(threads[i], NULL));
    assert(g_nstubs == saved_count + 8 * 64);
    for (size_t w = 0; w < 8; ++w)
        for (size_t i = 0; i < 64; ++i) {
            const u64 slot = (thunk_race_result[w][i] - (u64)(uintptr_t)g_tramp) / THUNK_SZ;
            assert(g_impl_real[slot] == 0x1000 + w * 64 + i);        /* nobody else wrote to this slot */
        }
    for (int i = saved_count; i < g_nstubs; ++i) { free(g_snames[i]); g_snames[i] = NULL; g_impl_real[i] = g_impl_targets[i] = 0; }
    g_nstubs = saved_count;
    munmap(g_tramp, (size_t)MAX_STUBS * THUNK_SZ);
    g_tramp = saved;
}

static void object_type_is(u64 handle, const char *expected)
{
    _Alignas(8) u8 info[168];
    u32 needed = 0;
    assert(beer_NtQueryObject(handle, 2, NULL, 0, &needed) == 0xC0000004u && needed == 104 + 2 * (strlen(expected) + 1));
    assert(!beer_NtQueryObject(handle, 2, info, sizeof(info), &needed));
    const u16 *name = *(u16 *const *)(info + 8);
    assert(*(u16 *)info == 2 * strlen(expected) && (const u8 *)name == info + 104);
    for (size_t i = 0; i <= strlen(expected); ++i) assert(name[i] == (u8)expected[i]);
}
/* The form a handle takes to reach another process (inheritance, DuplicateHandle across processes), installed here at a
 * new value: both handles must name the same object. */
static u64 handle_round_trip(u64 handle)
{
    char text[BEER_CHILD_TEXT];
    int fd = -1, owned = 0;
    assert(beer_handle_describe(handle, 0, 3, text, sizeof(text), &fd, &owned) == 1);
    const int copy = fd < 0 ? INT_MAX : owned ? fd : fcntl(fd, F_DUPFD_CLOEXEC, 3);
    const u64 other = beer_handle_install(text, copy);
    assert(other && other != handle);
    return other;
}
static void cross_process_handle_contract_test(void)
{
    const u64 event = impl_CreateEventW(0, 0, 0, 0);
    object_type_is(event, "Event");
    const u64 event2 = handle_round_trip(event);
    assert(impl_WaitForSingleObject(event, 0) == 0x102 && impl_SetEvent(event2));
    assert(!impl_WaitForSingleObject(event, 0) && impl_WaitForSingleObject(event2, 0) == 0x102);   /* auto-reset, once */
    assert(impl_CloseHandle(event) && impl_SetEvent(event2) && !impl_WaitForSingleObject(event2, 0) && impl_CloseHandle(event2));

    const u64 section = impl_CreateFileMappingW((u64)-1, 0, 4, 0, 65536, 0);
    object_type_is(section, "Section");
    const u64 section2 = handle_round_trip(section);
    object_type_is(section2, "Section");
    u32 *a = (u32 *)(uintptr_t)impl_MapViewOfFile(section, 2, 0, 0, 0), *b = (u32 *)(uintptr_t)impl_MapViewOfFile(section2, 2, 0, 0, 0);
    assert(a && b && a != b);
    a[100] = 0x5a5a1234;
    assert(b[100] == 0x5a5a1234);
    impl_UnmapViewOfFile(a); impl_UnmapViewOfFile(b);
    assert(impl_CloseHandle(section) && impl_CloseHandle(section2));

    int pair[2];
    assert(!pipe2(pair, O_CLOEXEC));
    const u64 file = fh_alloc(pair[1], "C:\\a:b,c.txt", "");
    object_type_is(file, "File");
    const u64 file2 = handle_round_trip(file);
    char guest[128], host[128], byte = 0;
    assert(fh_paths(file2, guest, sizeof(guest), host, sizeof(host)) && !strcmp(guest, "C:\\a:b,c.txt"));
    assert(impl_CloseHandle(file) && write(fh_get(file2), "x", 1) == 1 && read(pair[0], &byte, 1) == 1 && byte == 'x');
    assert(impl_CloseHandle(file2) && read(pair[0], &byte, 1) == 0);
    close(pair[0]);

    /* ObjectBasicInformation.GrantedAccess: no write bit (0xd0116) on a read-only file, as Chromium requires. */
    u32 basic[14];
    const u64 reader = fh_alloc(open("/dev/null", O_RDONLY | O_CLOEXEC), "NUL", ""), writer = fh_alloc(open("/dev/null", O_RDWR | O_CLOEXEC), "NUL", "");
    assert(!beer_NtQueryObject(reader, 0, basic, 56, NULL) && basic[1] == 0x120089 && !(basic[1] & 0xd0116));
    assert(!beer_NtQueryObject(writer, 0, basic, 56, NULL) && (basic[1] & 0x116) == 0x116);
    assert(beer_NtQueryObject(writer, 0, basic, 48, NULL) == 0xC0000004u);
    assert(impl_CloseHandle(reader) && impl_CloseHandle(writer));

    static const u16 legacy_class[] = u"Chrome_RenderWidgetHostHWND", frame_class[] = u"Chrome_WidgetWin_1";
    assert(window_class_is_chromium_legacy((u64)(uintptr_t)legacy_class));
    assert(!window_class_is_chromium_legacy((u64)(uintptr_t)frame_class) && !window_class_is_chromium_legacy(0));

    /* WSACloseEvent leaves the slot fit for its next event: exhaust the free list until the slot comes round again. */
    const u64 socket_event = event_alloc(1, 0);
    assert(impl_WSACloseEvent(socket_event) == 1 && !impl_WSACloseEvent(socket_event));
    u64 next = 0;
    for (int i = 0; i < MAX_EVENTS && next != socket_event; ++i) {
        if (next) impl_CloseHandle(next);
        next = event_alloc(0, 0);
    }
    assert(next == socket_event && impl_WaitForSingleObject(next, 2) == 0x102);
    assert(impl_SetEvent(next) && impl_WaitForSingleObject(next, 50) == 0 && impl_CloseHandle(next));

    object_type_is((u64)-1, "Process");
    object_type_is((u64)-2, "Thread");
    char text[BEER_CHILD_TEXT];
    int fd, owned;
    assert(!beer_handle_describe(0x1234, 0, 3, text, sizeof(text), &fd, &owned));
    assert(beer_NtQueryObject(0x1234, 2, text, sizeof(text), NULL) == 0xC0000008u);

    static u64 pipes[200];                                          /* one channel per child process, and more */
    for (int i = 0; i < 200; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "\\\\.\\pipe\\contract.%d.%d", (int)getpid(), i);
        pipes[i] = beer_CreateNamedPipeA(name, 3, 0, 1, 4096, 4096, 0, NULL);
        assert(pipes[i] != UINT64_MAX);
    }
    for (int i = 0; i < 200; ++i) assert(impl_CloseHandle(pipes[i]));

    u32 lines = 0, chars = 0;                                       /* one wheel step scrolls three lines */
    assert(impl_SystemParametersInfoW(0x68, 0, &lines, 0) && lines == 3 && impl_SystemParametersInfoW(0x6c, 0, &chars, 0) && chars == 3);

    /* Only a popup owned by the native window, which presents itself, gets its own swap chain surface. */
    {
        const u64 native_before = g_native_hwnd, chain_before = g_swapchain_hwnd;
        BeerWindow *frame = beer_window_new(), *menu = beer_window_new();
        g_native_hwnd = frame->hwnd;
        menu->parent = frame->hwnd; menu->style = 0x86000000u;
        g_swapchain_hwnd = 0;
        const s32 glass[4] = { -1, -1, -1, -1 }, border[4] = { 0, 0, 1, 0 };
        assert(!beer_DwmExtendFrameIntoClientArea(menu->hwnd, glass) && menu->glass);
        assert(!beer_DwmExtendFrameIntoClientArea(menu->hwnd, border) && !menu->glass);
        assert(!beer_popup_swapchain(menu->hwnd));                  /* the native window has no swap chain yet */
        beer_window_note_swapchain(frame->hwnd);
        assert(beer_popup_swapchain(menu->hwnd) && !beer_popup_swapchain(frame->hwnd));
        beer_window_note_swapchain(menu->hwnd);
        assert(g_swapchain_hwnd == frame->hwnd);                    /* the popup does not take the native surface over */
        menu->style = 0x46000000u;
        assert(!beer_popup_swapchain(menu->hwnd));                  /* a child window */
        menu->style = 0x86000000u; menu->parent = 0;
        assert(!beer_popup_swapchain(menu->hwnd));                  /* a game's second top-level window: as before */
        beer_window_free(menu->hwnd); beer_window_free(frame->hwnd);
        g_native_hwnd = native_before; g_swapchain_hwnd = chain_before;
    }

    /* A window seen from another process of the tree: known there, with the owner's values, until it is destroyed. */
    {
        BeerWindow *w = beer_window_new();
        w->x = 10; w->y = 20; w->w = 300; w->h = 200; w->style = 0x86000000u; w->visible = 1; w->owner_tid = 77;
        char *entry = beer_shared_windows_env();
        assert(entry && !strncmp(entry, "_BEER_WINDOWS=/proc/", 20));
        const u64 hwnd = w->hwnd;
        int go[2], done[2];
        assert(!pipe(go) && !pipe(done));
        const pid_t parent = getpid(), child = fork();
        if (!child) {
            alarm(20);
            memset(g_beer_windows, 0, sizeof(g_beer_windows)); memset(g_shared_slot, 0, sizeof(g_shared_slot));
            g_native_hwnd = 0; atomic_store(&g_shared_windows, NULL); g_shared_windows_fd = -1;
            putenv(entry);
            beer_shared_windows_open();
            WIN_RECT r = {0}; u32 pid = 0; char c = 1;
            if (!impl_IsWindow(hwnd) || !impl_IsWindow((u64)(s64)(s32)(u32)hwnd) || impl_IsWindow(hwnd + 5000)) _exit(1);
            if (!impl_GetClientRect(hwnd, &r) || r.right != 300 || r.bottom != 200) _exit(2);
            if (!impl_GetWindowRect(hwnd, &r) || r.left != 10 || r.bottom != 220) _exit(3);
            if (impl_GetWindowThreadProcessId(hwnd, &pid) != 77 || pid != (u32)parent) _exit(4);
            if ((u32)impl_GetWindowLongPtrW(hwnd, -16) != 0x86000000u || !impl_IsWindowVisible(hwnd)) _exit(5);
            BeerWindow *own = beer_window_new();
            if (own->hwnd == hwnd || own->hwnd < 0xD0010000u || getenv("_BEER_WINDOWS")) _exit(6);
            if (write(done[1], &c, 1) != 1 || read(go[0], &c, 1) != 1) _exit(7);
            if (!impl_GetClientRect(hwnd, &r) || r.right != 640) _exit(8);
            if (write(done[1], &c, 1) != 1 || read(go[0], &c, 1) != 1 || impl_IsWindow(hwnd)) _exit(9);
            _exit(0);
        }
        char c = 1; int status = 0;
        assert(child > 0 && !close(done[1]));
        if (read(done[0], &c, 1) == 1) {
            w->w = 640; beer_shared_windows_publish();
            assert(write(go[1], &c, 1) == 1);
            if (read(done[0], &c, 1) == 1) { beer_window_free(hwnd); assert(write(go[1], &c, 1) == 1); }
        }
        assert(waitpid(child, &status, 0) == child);
        if (status) fprintf(stderr, "shared window check failed: 0x%x\n", status);
        assert(!status);
        close(go[0]); close(go[1]); close(done[0]);
    }

    /* Alt+Tab: the window never sees Alt's release, and GetKeyState must not report it held afterwards. */
    {
        beer_win32_apply_input_message(g_win_message_keys, 0x0104, 0x12, 0);
        assert(impl_GetKeyState(0x12) == 0x8000);
        beer_win32_apply_input_message(g_win_message_keys, 0x0008, 0, 0);
        assert(!impl_GetKeyState(0x12));
        g_input.keys[0xa4] = g_input.keys[0x12] = 0x80;                 /* a second window: no WM_KILLFOCUS clears these */
        g_win_message_keys[0x12] = 0x80;
        atomic_store(&g_modifiers_stale, 1);
        beer_sync_modifiers(4);                                         /* Control is held, Alt is not */
        assert(!g_input.keys[0xa4] && !g_input.keys[0x12] && !impl_GetKeyState(0x12) && impl_GetKeyState(0x11) == 0x8000);
        beer_sync_modifiers(0);                                         /* once per focus change */
        assert(impl_GetKeyState(0x11) == 0x8000);
        atomic_store(&g_modifiers_stale, 1);
        beer_sync_modifiers(0);
        assert(!impl_GetKeyState(0x11) && !g_input.keys[0xa2]);
    }

    /* Mouse tracking: one WM_MOUSELEAVE, when the pointer is over another window. Moves of two windows are not merged,
     * nor a move with one from before a click. */
    {
        const u32 me = (u32)current_windows_thread_id();
        BeerWindow *a = beer_window_new(), *b = beer_window_new();
        a->owner_tid = b->owner_tid = me;
        const u64 ha = a->hwnd, hb = b->hwnd;
        u32 track[6] = { 24, 2, (u32)ha, (u32)(ha >> 32), 0, 0 };
        assert(beer_TrackMouseEvent(track) == 1);
        const u32 before = g_win_message_count;
        beer_mouse_over(ha);
        assert(g_win_message_count == before);
        beer_mouse_over(hb);
        beer_mouse_over(0);
        assert(g_win_message_count == before + 1);
        assert(g_win_messages[(g_win_message_head + before) % WIN_MESSAGE_CAPACITY].message == 0x02a3 &&
               g_win_messages[(g_win_message_head + before) % WIN_MESSAGE_CAPACITY].hwnd == ha);
        queue_message_for_thread(me, ha, 0x0200, 0, 1);
        queue_message_for_thread(me, ha, 0x0200, 0, 2);
        assert(g_win_message_count == before + 2);
        queue_message_for_thread(me, hb, 0x0200, 0, 3);
        assert(g_win_message_count == before + 3);
        queue_message_for_thread(me, hb, 0x0201, 1, 3);
        queue_message_for_thread(me, hb, 0x0200, 1, 4);
        assert(g_win_message_count == before + 5);
        g_win_message_count = before;
        beer_window_free(ha); beer_window_free(hb);
    }

    /* The process that presents to a window marks it, so its owner can give it the native surface later. */
    {
        BeerWindow *w = beer_window_new();
        const u64 hwnd = w->hwnd;
        beer_shared_windows_publish();
        assert(!beer_window_has_foreign_swapchain(hwnd) && !beer_foreign_popup(hwnd, 0, 0, NULL));   /* its own: not foreign */
        const pid_t child = fork();
        if (!child) {                                       /* another pid: the parent's windows are foreign to it */
            memset(g_beer_windows, 0, sizeof(g_beer_windows));
            _exit(beer_foreign_popup(hwnd, 0, 0, NULL) == 1 ? 0 : 1);
        }
        int status = 1;
        assert(child > 0 && waitpid(child, &status, 0) == child && !status && beer_window_has_foreign_swapchain(hwnd));
        beer_window_free(hwnd);
        w = beer_window_new();
        beer_shared_windows_publish();
        assert(!beer_window_has_foreign_swapchain(w->hwnd));                         /* a reused slot starts clean */
        beer_window_free(w->hwnd);
    }

    /* GetNamedPipeInfo and the process ids of both ends. */
    {
        u32 flags = 9, out = 0, in = 0, most = 0, pid = 0;
        const u64 end = beer_CreateNamedPipeA("\\\\.\\pipe\\beer-test-info", 3, 0, 1, 4096, 4096, 0, NULL);
        assert(end != INVALID_HANDLE_VALUE64);
        assert(beer_GetNamedPipeInfo(end, NULL, NULL, NULL, NULL));
        assert(beer_GetNamedPipeInfo(end, &flags, &out, &in, &most) && flags == 1 && out && in && most);
        assert(!beer_GetNamedPipeClientProcessId(end, &pid) && g_last_error == 233);     /* nobody connected yet */
        assert(beer_GetNamedPipeServerProcessId(end, &pid) && pid == (u32)getpid());
        assert(impl_CloseHandle(end));
        assert(!beer_GetNamedPipeInfo(end, NULL, NULL, NULL, NULL) && g_last_error == 6);
        assert(!beer_GetNamedPipeInfo((u64)-1, NULL, NULL, NULL, NULL));
    }

    u64 before = 0, after = 0, thread = 0;
    assert(beer_QueryProcessCycleTime((u64)-1, &before) && before && beer_QueryThreadCycleTime((u64)-2, &thread) && thread);
    for (volatile u32 i = 0; i < 2000000; ++i) {}
    assert(beer_QueryProcessCycleTime((u64)-1, &after) && after > before && after >= thread);
    assert(!beer_QueryProcessCycleTime(0x1234, &after) && g_last_error == 6);
    const pid_t gone = fork();
    if (!gone) _exit(0);
    const u64 child = beer_proc_alloc(gone, 1);
    assert(gone > 0 && child && !(child & 3) && beer_proc_handle_pid(child + 1) < 0);
    assert(waitpid(gone, NULL, 0) == gone && beer_QueryProcessCycleTime(child, &after) == 1);   /* exited: still answers */
    assert(impl_CloseHandle(child));

    assert(impl_WindowFromDC(impl_GetDC(0)) == impl_GetDesktopWindow());
    assert(!impl_WindowFromDC(0) && !impl_WindowFromDC(0x1234));
}

/* BEER_SHARE_DLLS: a large image is published sealed and maps back, privately, at the same address. */
static void dll_share_contract_test(void)
{
    static GuestDll parent, child;
    struct stat identity = { .st_dev = 3, .st_ino = 0x77, .st_size = 99 };
    assert(!setenv("BEER_SHARE_DLLS", "1", 1));
    parent.image_size = child.image_size = BEER_DLL_SHARE_MIN + 8192;
    parent.image = beer_mmap_granular(parent.image_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(parent.image != MAP_FAILED);
    u8 *const base = parent.image;
    base[0] = 'M'; base[parent.image_size - 1] = 0x5a;
    dll_share_name(&parent, &identity);
    dll_share_name(&child, &identity);
    assert(parent.share_name[0] && !dll_share_map(&child, getpid()));              /* nothing published yet */
    dll_share_publish(&parent);
    assert(base[0] == 'M' && base[parent.image_size - 1] == 0x5a);
    base[1] = 7;                                                                  /* stays private to this mapping */
    assert(!dll_share_map(&child, getpid()));                                     /* the address is taken */
    assert(!munmap(base, parent.image_size));
    assert(dll_share_map(&child, getpid()) == 1 && child.image == base && child.relocated);
    assert(base[0] == 'M' && base[1] == 0 && base[parent.image_size - 1] == 0x5a);
    base[1] = 9;
    assert(!munmap(base, parent.image_size));
    ++identity.st_size;                                                           /* another file: never matched */
    child = (GuestDll){ .image_size = parent.image_size };
    dll_share_name(&child, &identity);
    assert(!dll_share_map(&child, getpid()));
    child.image_size = 4096;
    dll_share_name(&child, &identity);
    assert(!child.share_name[0]);                                                 /* small images are not shared */
}

/* Overlapped pipe I/O on a completion port: every operation ends with exactly one packet. */
static WIN_OVERLAPPED *port_packet(u64 port, u32 *bytes, u32 *error)
{
    u64 key = 0, overlapped = 0;
    const u64 ok = impl_GetQueuedCompletionStatus(port, bytes, &key, &overlapped, 2000);
    *error = ok ? 0 : g_last_error;
    assert(!overlapped || key == 0x77);
    return (WIN_OVERLAPPED *)(uintptr_t)overlapped;
}
static void pipe_completion_port_contract_test(void)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    const u64 pipe = fh_alloc(pair[0], "\\\\.\\pipe\\contract", "");
    g_pipe_info[fh_index(pipe)] = (BeerPipeInfo){ .is_pipe = 1, .connected = 1 };
    const u64 port = impl_CreateIoCompletionPort(pipe, 0, 0x77, 0);
    assert(port);
    char in[64];
    u32 bytes = 0, error = 0, moved = 9;
    WIN_OVERLAPPED a = {0}, b = {0};

    assert(!impl_ReadFile(pipe, in, sizeof(in), &moved, &a) && g_last_error == 997 && a.Internal == 0x103 && moved == 0);
    assert(!impl_GetOverlappedResult(pipe, &a, &moved, 0) && g_last_error == 996);
    assert(write(pair[1], "hello", 5) == 5);
    assert(port_packet(port, &bytes, &error) == &a && !error && bytes == 5 && !memcmp(in, "hello", 5) && !a.Internal);

    assert(write(pair[1], "xy", 2) == 2);                                        /* data already there */
    assert(!impl_ReadFile(pipe, in, sizeof(in), &moved, &a) && g_last_error == 997);
    assert(port_packet(port, &bytes, &error) == &a && !error && bytes == 2);

    enum { BIG = 3 << 20 };                                                       /* far beyond the socket buffer */
    u8 *out = malloc(BIG), *got = malloc(BIG);
    assert(out && got);
    for (size_t i = 0; i < BIG; ++i) out[i] = (u8)(i * 7 + (i >> 11));
    assert(!impl_WriteFile(pipe, out, BIG, &moved, (u64)(uintptr_t)&a) && g_last_error == 997);
    assert(!impl_WriteFile(pipe, "tail", 4, &moved, (u64)(uintptr_t)&b) && g_last_error == 997);   /* stays behind the first */
    for (size_t n = 0; n < BIG;) { const ssize_t r = read(pair[1], got + n, BIG - n); assert(r > 0); n += (size_t)r; }
    assert(!memcmp(out, got, BIG));
    assert(port_packet(port, &bytes, &error) == &a && !error && bytes == BIG);
    assert(port_packet(port, &bytes, &error) == &b && !error && bytes == 4);
    assert(read(pair[1], got, 16) == 4 && !memcmp(got, "tail", 4));
    free(out); free(got);

    assert(!impl_ReadFile(pipe, in, sizeof(in), &moved, &a) && impl_CancelIoEx(pipe, &a));
    assert(port_packet(port, &bytes, &error) == &a && error == 995);
    assert(!impl_ReadFile(pipe, in, sizeof(in), &moved, &a) && g_last_error == 997);
    close(pair[1]);
    assert(port_packet(port, &bytes, &error) == &a && error == 109 && !bytes);     /* the peer closed */
    assert(!impl_ReadFile(pipe, in, sizeof(in), &moved, &a) && g_last_error == 109);
    u64 key, none;
    assert(!impl_GetQueuedCompletionStatus(port, &bytes, &key, &none, 0) && !none);    /* failed at once: no packet */
    assert(impl_CloseHandle(pipe) && impl_CloseHandle(port));
}

static void native_startup_contract_tests(void)
{
    pipe_completion_port_contract_test();
    dll_share_contract_test();
    thunk_allocation_contract_test();
    cross_process_handle_contract_test();
    native_process_snapshot_contract_test();
    native_object_contract_test();
    u16 computer_name[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0xa5a5};
    u32 name_chars = 0;
    assert(!beer_GetComputerNameExW(7, NULL, &name_chars) && g_last_error == 234 && name_chars == 8);
    assert(!beer_GetComputerNameExW(7, NULL, &name_chars) && g_last_error == 87 && name_chars == 8);
    assert(beer_GetComputerNameExW(7, computer_name, &name_chars) && name_chars == 7);
    assert(computer_name[0] == 'B' && !computer_name[7] && computer_name[8] == 0xa5a5);
    assert(beer_GetComputerNameExW(6, computer_name, &name_chars) && !name_chars && !computer_name[0]);
    u32 product = 0;
    assert(impl_GetProductInfo(6, 0, 0, 0, &product) && product == 0x06);
    assert(impl_GetProductInfo(10, 0, 0, 0, &product) && product == 0x30);
    assert(!impl_GetProductInfo(5, 1, 0, 0, &product));
    assert(!impl_GetProductInfo(6, 0, 0, 0, NULL));
    native_hw_profile_contract_test();
    u64 before, counter = 0, after, win32_frequency, frequency = 0;
    impl_QueryPerformanceCounter(&before);
    assert(!impl_NtQueryPerformanceCounter(&counter, &frequency));
    impl_QueryPerformanceCounter(&after);
    impl_QueryPerformanceFrequency(&win32_frequency);
    assert(before <= counter && counter <= after && frequency == win32_frequency);
    assert(!impl_NtQueryPerformanceCounter(&after, NULL) && after >= counter);
    assert(impl_NtQueryPerformanceCounter(NULL, &frequency) == 0xc0000005u);
    native_volume_enumeration_contract_test();
    assert(find_impl("SendARP") == (ImplFn)impl_SendARP);
    u32 mac_length = 5;
    u8 mac[8];
    memset(mac, 0xa5, sizeof(mac));
    assert(impl_SendARP(0, 0, mac, &mac_length) == 111 && !mac_length);
    assert(mac[0] == 0xa5 && mac[7] == 0xa5);
    assert(find_builtin_ordinal("D3D12.dll", 101) == find_impl("D3D12CreateDevice"));
    assert(find_builtin_ordinal("D3D12.dll", 101));
    assert(!find_builtin_ordinal("fixture.dll", 101));
    native_cpu_sets_and_create_file2_contract_test();
    native_signal_fp_context_contract_test();
    native_file_basic_information_contract_test();
    native_file_create_disposition_contract_test();
    native_file_standard_information_contract_test();
}

static void dll_thread_notification_header_contract_test(void)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    assert(page >= 0x804 && page <= INT32_MAX - 0x800);
    assert(g_guest_dll_count < MAX_GUEST_DLLS);
    u8 *image = mmap(NULL, page * 2, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(image != MAP_FAILED);
    ((DosHdr *)image)->lfanew = 0x80;
    NtHdrs64 *nt = (NtHdrs64 *)(image + 0x80);
    nt->opt.entry_rva = (u32)page;
    /* DllMain stores its notification reason on the second page and returns TRUE. */
    u8 entry[] = {0x89, 0x91, 0, 0, 0, 0, 0xb8, 1, 0, 0, 0, 0xc3};
    const u32 reason_rva = (u32)page + 0x800;
    memcpy(entry + 2, &reason_rva, sizeof(reason_rva));
    memcpy(image + page, entry, sizeof(entry));
    u32 *reason = (u32 *)(image + reason_rva);
    const int index = g_guest_dll_count++;
    GuestDll *dll = &g_guest_dlls[index];
    *dll = (GuestDll){ .name = "notification-fixture.dll", .image = image, .image_size = page * 2 };
    guest_dll_initialize_one(dll);
    assert(*reason == 1);
    assert(mprotect(image, page, PROT_NONE) == 0);
    guest_dll_notify_thread(2);
    assert(*reason == 2);
    guest_dll_notify_thread(3);
    assert(*reason == 3);
    --g_guest_dll_count;
    memset(dll, 0, sizeof(*dll));
    assert(munmap(image, page * 2) == 0);
}

static void lazy_java_registry_contract_test(void)
{
    char base[] = "/tmp/beer-java.XXXXXX";
    assert(mkdtemp(base));
    char home[64], release[128], expected[128];
    snprintf(home, sizeof(home), "%s/jdk-22", base);
    assert(!mkdir(home, 0700));
    snprintf(release, sizeof(release), "%s/release", home);
    FILE *f = fopen(release, "w");
    assert(f && fputs("JAVA_VERSION=\"22.0.2\"\n", f) >= 0);
    assert(!fclose(f));
    assert(!setenv("BEER_WINDOWS_JAVA_HOME", home, 1));

    u64 software, java, kit, version, unrelated;
    assert(!impl_RegOpenKeyExA(0x80000002u, "SOFTWARE", 0, 0, &software));
    assert(impl_RegOpenKeyExA(software, "JavaSoftExtra", 0, 0, &unrelated) == 2);
    for (int i = 0; i < g_reg_value_count; ++i)
        assert(strncmp(g_reg_values[i].path, "hklm\\software\\javasoft\\", 23));

    assert(!impl_RegOpenKeyExA(software, "WOW6432Node/JavaSoft", 0, 0, &java));
    assert(!impl_RegOpenKeyExA(java, "Java Development Kit", 0, 0, &kit));
    char value[160];
    u32 size = sizeof(value), type;
    assert(!impl_RegQueryValueExA(kit, "CurrentVersion", NULL, &type, value, &size));
    assert(type == 1 && size == sizeof("22") && !strcmp(value, "22"));
    assert(!impl_RegOpenKeyExA(kit, "22.0.2", 0, 0, &version));
    size = sizeof(value);
    assert(!impl_RegQueryValueExA(version, "JavaHome", NULL, &type, value, &size));
    snprintf(expected, sizeof(expected), "Z:%s", home);
    for (char *c = expected; *c; ++c) if (*c == '/') *c = '\\';
    assert(type == 1 && size == strlen(expected) + 1 && !strcmp(value, expected));
    assert(!reg_close(version) && !reg_close(kit) && !reg_close(java) && !reg_close(software));
    assert(!unlink(release) && !rmdir(home) && !rmdir(base));
}

static void fault_snapshot_contract_test(void)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    u8 *const memory = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(memory != MAP_FAILED);
    memory[page - 1] = 0x5a;
    assert(!mprotect(memory + page, page, PROT_NONE));
    u8 bytes[2] = {0};
    assert(beer_read_fault_snapshot((u64)(uintptr_t)(memory + page - 1), bytes, 1) && bytes[0] == 0x5a);
    assert(!beer_read_fault_snapshot((u64)(uintptr_t)(memory + page), bytes, 1));
    assert(!beer_read_fault_snapshot((u64)(uintptr_t)(memory + page - 1), bytes, sizeof(bytes)));
    assert(!munmap(memory, page * 2));
}

static void native_ki_exception_frame_test(void)
{
    _Alignas(16) u8 image[4096] = {0}, stack[4096], entry[31] = {0};
    u64 prepare = 0;
    u8 *saved_img = g_img, *saved_stub = g_ki_dispatcher_stub;
    volatile u64 *saved_prepare = g_ki_wow64_prepare;
    const u64 saved_size = g_img_size;
    const u64 saved_low = g_current_guest_stack_low, saved_high = g_current_guest_stack_high;
    ((DosHdr *)image)->lfanew = 0x80;
    NtHdrs64 *nt = (NtHdrs64 *)(image + 0x80);
    nt->file.nsections = 1;
    nt->file.opthdr_sz = sizeof(nt->opt);
    SecHdr *sec = (SecHdr *)((u8 *)&nt->opt + nt->file.opthdr_sz);
    sec->vrva = 0x800;
    sec->vsz = 0x100;
    sec->chars = SCN_EXEC;
    g_img = image;
    g_img_size = sizeof(image);
    g_current_guest_stack_low = (uintptr_t)stack;
    g_current_guest_stack_high = (uintptr_t)stack + sizeof(stack);
    g_ki_dispatcher_stub = entry;
    g_ki_wow64_prepare = &prepare;
    entry[0] = g_ki_dispatcher_original[0] ^ 1u;

    memset(stack, 0xa5, sizeof(stack));
    const u64 ip = (uintptr_t)image + 0x820, sp = (uintptr_t)stack + 0xf08;
    siginfo_t info = {.si_signo = SIGILL, .si_code = ILL_ILLOPN};
    ucontext_t uc = {0};
    uc.uc_mcontext.gregs[REG_RIP] = ip;
    uc.uc_mcontext.gregs[REG_RSP] = sp;
    uc.uc_mcontext.gregs[REG_EFL] = 0x202;
    uc.uc_mcontext.gregs[REG_RCX] = 3;
    assert(beer_dispatch_signal_to_ki_hook(SIGILL, &info, &uc));
    assert(uc.uc_mcontext.gregs[REG_RIP] == (greg_t)(uintptr_t)entry);
    const u8 *frame = (const u8 *)(uintptr_t)uc.uc_mcontext.gregs[REG_RSP];
    assert(!((uintptr_t)frame & 15));
    const BeerExceptionRecord64 *rec = (const void *)(frame + 0x4f0);
    assert(rec->code == 0xc000001d && rec->address == ip);
    assert(!rec->flags && !rec->nested_record && !rec->parameter_count);
    assert(*(const u64 *)(frame + 0x80) == 3);
    assert(*(const u64 *)(frame + 0x98) == sp && *(const u64 *)(frame + 0xf8) == ip);
    const s32 *chunks = (const void *)(frame + 0x4d0);
    assert(chunks[0] == -0x4d0 && chunks[1] == 0x4e8);
    assert(chunks[2] == -0x4d0 && chunks[3] == 0x4d0);
    assert(chunks[4] == 0 && chunks[5] == 25);
    const u64 *machine = (const void *)(frame + 0x590);
    assert(machine[0] == ip && machine[1] == 0x33 && machine[2] == 0x202);
    assert(machine[3] == sp && machine[4] == 0x2b);
    assert(frame[-1] == 0xa5 && frame[0x5c0] == 0xa5);

    g_img = saved_img;
    g_img_size = saved_size;
    g_current_guest_stack_low = saved_low;
    g_current_guest_stack_high = saved_high;
    g_ki_dispatcher_stub = saved_stub;
    g_ki_wow64_prepare = saved_prepare;
}

static void native_continue_context_roundtrip_test(void)
{
    ucontext_t fault = {0}, resumed = {0};
    _Alignas(16) u8 context[0x4d0];
    const int integer[] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RBP, REG_RSI,
                           REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12,
                           REG_R13, REG_R14, REG_R15};
    fault.uc_mcontext.fpregs = &fault.__fpregs_mem;
    resumed.uc_mcontext.fpregs = &resumed.__fpregs_mem;
    for (size_t i = 0; i < sizeof(integer) / sizeof(integer[0]); ++i)
        fault.uc_mcontext.gregs[integer[i]] = 0x1020304050607080ull + i;
    fault.uc_mcontext.gregs[REG_RSP] = 0x9400000;
    fault.uc_mcontext.gregs[REG_RIP] = 0x140001000;
    fault.uc_mcontext.gregs[REG_EFL] = 0x202;
    u8 *const fault_fp = (u8 *)&fault.__fpregs_mem;
    for (size_t i = 0; i < 416; ++i) fault_fp[i] = (u8)(i ^ (i >> 8));
    memset(&resumed.__fpregs_mem, 0xa5, sizeof(resumed.__fpregs_mem));
    beer_context_from_ucontext(context, &fault);

    const u64 redirected_rip = 0x140002000, redirected_rcx = 3;
    memcpy(context + 0xf8, &redirected_rip, sizeof(redirected_rip));
    memcpy(context + 0x80, &redirected_rcx, sizeof(redirected_rcx));
    assert(beer_nt_continue_syscall(&resumed, (uintptr_t)context, 0) == 0);
    assert(resumed.uc_mcontext.gregs[REG_RIP] == (greg_t)redirected_rip);
    assert(resumed.uc_mcontext.gregs[REG_RSP] == fault.uc_mcontext.gregs[REG_RSP]);
    assert(resumed.uc_mcontext.gregs[REG_EFL] == fault.uc_mcontext.gregs[REG_EFL]);
    for (size_t i = 0; i < sizeof(integer) / sizeof(integer[0]); ++i) {
        const int reg = integer[i];
        assert(resumed.uc_mcontext.gregs[reg] == (reg == REG_RCX ?
               (greg_t)redirected_rcx : fault.uc_mcontext.gregs[reg]));
    }
    assert(!memcmp(&fault.__fpregs_mem, &resumed.__fpregs_mem, 416));
    const u8 *const fp = (const u8 *)&resumed.__fpregs_mem;
    for (size_t i = 416; i < sizeof(resumed.__fpregs_mem); ++i) assert(fp[i] == 0xa5);

    const u32 control_only = 0x00100001u;
    memcpy(context + 0x30, &control_only, sizeof(control_only));
    resumed.uc_mcontext.gregs[REG_RCX] = 0x77;
    resumed.uc_mcontext.gregs[REG_RIP] = 0;
    memset(&resumed.__fpregs_mem, 0xa5, sizeof(resumed.__fpregs_mem));
    assert(beer_nt_continue_syscall(&resumed, (uintptr_t)context, 0) == 0);
    assert(resumed.uc_mcontext.gregs[REG_RIP] == (greg_t)redirected_rip);
    assert(resumed.uc_mcontext.gregs[REG_RCX] == 0x77);
    for (size_t i = 0; i < sizeof(resumed.__fpregs_mem); ++i) assert(fp[i] == 0xa5);
}

static void native_mapped_filename_output_test(void)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    u8 *const output = mmap(NULL, page * 2, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(output != MAP_FAILED);
    assert(!mprotect(output + page, page, PROT_NONE));
    static u8 image[4096];
    u8 *const saved_img = g_img;
    const u64 saved_size = g_img_size;
    const char *const saved_path = g_exe_path;
    g_img = image;
    g_img_size = sizeof(image);
    g_exe_path = "C:\\Example\\fixture.exe";

    u64 size = 0;
    assert(impl_NtQueryVirtualMemory(UINT64_MAX, image + 32, 2, NULL, 0, &size) == 0x80000005u);
    assert(size > 16 && size < page);
    memset(output, 0xA5, page);
    assert(impl_NtQueryVirtualMemory(UINT64_MAX, image + 32, 2, output, size - 1, &size) == 0x80000005u);
    assert(output[0] == 0xA5);
    assert(impl_NtQueryVirtualMemory(UINT64_MAX, image + 32, 2, output, size, &size) == 0);
    const u16 *const text = (const u16 *)(output + 16);
    assert(*(const u16 *)output + 18u == size && *(const u16 *)(output + 2) + 16u == size);
    assert(*(const u64 *)(output + 8) == (u64)(uintptr_t)text);
    const char suffix[] = "\\Example\\fixture.exe";
    const size_t chars = (size - 18) / 2;
    assert(chars >= sizeof(suffix) - 1 && text[chars] == 0 && output[size] == 0xA5);
    for (size_t i = 0; i < sizeof(suffix) - 1; ++i)
        assert(text[chars - (sizeof(suffix) - 1) + i] == (u16)suffix[i]);

    /* Reopen exactly the name that the mapped-file query supplied. */
    char drive[] = "/tmp/beer-native-mapped-name-XXXXXX";
    assert(mkdtemp(drive));
    char directory[sizeof(drive) + sizeof("/Example")];
    char file[sizeof(directory) + sizeof("/fixture.exe")];
    snprintf(directory, sizeof(directory), "%s/Example", drive);
    snprintf(file, sizeof(file), "%s/fixture.exe", directory);
    assert(!mkdir(directory, 0700));
    char saved_drive[sizeof(g_drive_c_path)];
    memcpy(saved_drive, g_drive_c_path, sizeof(saved_drive));
    snprintf(g_drive_c_path, sizeof(g_drive_c_path), "%s", drive);
    u16 native_name[128];
    const char prefix[] = "\\??\\GLOBALROOT";
    const size_t prefix_chars = sizeof(prefix) - 1;
    assert(prefix_chars + chars + 1 <= sizeof(native_name) / sizeof(*native_name));
    for (size_t i = 0; i < prefix_chars; ++i) native_name[i] = (u8)prefix[i];
    memcpy(native_name + prefix_chars, text, (chars + 1) * sizeof(*text));
    const struct { u16 length, maximum; u32 padding; const u16 *buffer; } unicode = {
        (prefix_chars + chars) * 2, (prefix_chars + chars + 1) * 2, 0, native_name
    };
    const struct { u32 length, padding; u64 root; const void *name; u32 flags; u32 pad; u64 sd, qos; }
        attrs = { 48, 0, 0, &unicode, 0x40, 0, 0, 0 };
    BeerIoStatus iosb = {0};
    u64 handle = 0;
    assert(beer_NtCreateFile(&handle, 0x80100080u, (const u8 *)&attrs, &iosb, NULL, 0, 7, 1)
           == 0xC0000034u);
    int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, "fixture", 7) == 7 && !close(fd));
    assert(!beer_NtCreateFile(&handle, 0x80100080u, (const u8 *)&attrs, &iosb, NULL, 0, 7, 1));
    char data[7];
    assert(read(fh_get(handle), data, sizeof(data)) == sizeof(data) && !memcmp(data, "fixture", 7));
    assert(fh_close(handle));
    memcpy(g_drive_c_path, saved_drive, sizeof(g_drive_c_path));
    assert(!unlink(file) && !rmdir(directory) && !rmdir(drive));

    assert(impl_NtQueryVirtualMemory(UINT64_MAX, image + 32, 2, output + page - 16, size, &size) == 0xC0000005u);
    assert(output[page - 16] == 0xA5);
    assert(impl_NtQueryVirtualMemory(UINT64_MAX, image + 32, 2, output, size,
                                     (u64 *)(output + page)) == 0xC0000005u);
    assert(!mprotect(output, page, PROT_READ));
    assert(impl_NtQueryVirtualMemory(UINT64_MAX, image + 32, 2, output, size, &size) == 0xC0000005u);
    g_exe_path = saved_path;
    g_img_size = saved_size;
    g_img = saved_img;
    assert(!munmap(output, page * 2));
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--fiber-contract")) {
        native_fiber_contract_test();
        puts("native fiber contract: PASS");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--java-registry-contract")) {
        lazy_java_registry_contract_test();
        puts("lazy Java registry contract: PASS");
        return 0;
    }
    if (argc == 4 && (!strcmp(argv[1], "--ntfs-stream-contract") ||
                      !strcmp(argv[1], "--ntfs-stream-write-contract"))) {
        native_ntfs_stream_contract_test(argv[2], argv[3], !strcmp(argv[1], "--ntfs-stream-write-contract"));
        puts("native NTFS stream mapping contract: PASS");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--dll-notification-contract")) {
        dll_thread_notification_header_contract_test();
        puts("DLL thread notification contract: PASS");
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "--handle-list-child")) {
        process_handle_list_child(strtoull(argv[2], NULL, 16), strtoull(argv[3], NULL, 16),
                                  atoi(argv[4]), atoi(argv[5]));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--package-path-contracts")) {
        package_path_contract_test();
        puts("package path contracts: PASS");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--winrt-string-contracts")) {
        winrt_string_empty_contract_test();
        puts("WinRT string contracts: PASS");
        return 0;
    }
    static_import_search_contract_test();
    fault_snapshot_contract_test();
    native_ki_exception_frame_test();
    native_continue_context_roundtrip_test();
    native_mapped_filename_output_test();
    native_startup_contract_tests();
    dll_thread_notification_header_contract_test();
    if (argc == 2 && !strcmp(argv[1], "--startup-contracts")) {
        g_tramp = mmap(NULL, (size_t)MAX_STUBS * THUNK_SZ, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(g_tramp != MAP_FAILED);
        window_callback_stack_test();
        munmap(g_tramp, (size_t)MAX_STUBS * THUNK_SZ);
        puts("native startup contracts: PASS");
        return 0;
    }
    crypt_binary_to_string_contract_test();
    unwind_register_locations_contract_test();
    ilonly_pe32_contract_test();
    thread_error_mode_contract_test();
    etw_provider_contract_test();
    trace_exception_caller_contract_test();
    winrt_apartment_contract_test();
    winrt_string_empty_contract_test();
    package_path_contract_test();
    veh_guest_stack_contract_test();
    read_trace_reused_handle_test();
    async_file_read_contract_test();
    steam_auth_callback_contract_test();
    typedef u64 (__attribute__((ms_abi)) *SetConsoleAttributes)(u64, u16);
    SetConsoleAttributes set_attributes = (SetConsoleAttributes)find_impl("SetConsoleTextAttribute");
    assert(set_attributes);
    int console_export_owners = 0;
    for (size_t i = 0; i < BEER_MODULE_EXPORT_COUNT; ++i)
        if (!strcmp(beer_module_exports[i][1], "SetConsoleTextAttribute")) {
            if (!strcmp(beer_module_exports[i][0], "kernel32.dll")) console_export_owners |= 1;
            if (!strcmp(beer_module_exports[i][0], "kernelbase.dll")) console_export_owners |= 2;
        }
    assert(console_export_owners == 3);
    const u64 console_handles[] = {0, UINT64_MAX, (u64)(s64)-11, (u64)(s64)-12};
    for (size_t i = 0; i < sizeof(console_handles) / sizeof(*console_handles); ++i) {
        g_last_error = 0;
        assert(!set_attributes(console_handles[i], 14));
        assert(g_last_error == 6);
    }
    multimedia_timer_contract_test();
        legacy_dns_contract_test();
    subclass_contract_test();
    notify_message_contract_test();
    native_crt_import_ownership_test();
    locale_info_contract_test();
    winsock_ordinal_contract_test();
    wldap_ordinal_contract_test();
    guest_module_filename_test();
    critical_section_layout_test();
    u64 event = impl_CreateEventW(0, 1, 0, 0);
    assert(event && event == (u64)(int64_t)(int32_t)event);
    assert(impl_SetEvent(event));
    assert(impl_WaitForSingleObject(event, 0) == 0);
    assert(event_id_from_handle(event | (1ull << 32)) == -1);
    assert(impl_CloseHandle(event));
    int file_fd = open("/dev/null", O_RDWR);
    assert(file_fd >= 0);
    u64 file_handle = fh_alloc(file_fd, "fixture", "/dev/null");
    assert(file_handle != UINT64_MAX && file_handle == (u64)(int64_t)(int32_t)file_handle);
    assert(fh_get(file_handle) == file_fd && fh_close(file_handle));
    u8 process_info[24];
    /* Inheriting redirected standard handles (STARTUPINFO.dwFlags = STARTF_USESTDHANDLES) is accepted now (handles
     * travel to the child); a missing executable still fails cleanly and leaves PROCESS_INFORMATION zeroed. */
    u8 startup[104] = {0};
    *(u32 *)startup = sizeof(startup);
    *(u32 *)(startup + 60) = 0x100u;
    memset(process_info, 0xa5, sizeof(process_info));
    assert(!beer_CreateProcessA("fixture.exe", NULL, NULL, NULL, 1, 0, NULL, NULL, startup, process_info));
    assert(g_last_error != 0 && g_last_error != 50);
    for (size_t i = 0; i < sizeof(process_info); ++i) assert(!process_info[i]);
    const u16 process_name[] = {'f', 'i', 'x', 't', 'u', 'r', 'e', 0};
    memset(process_info, 0xa5, sizeof(process_info));
    assert(!beer_CreateProcessW(process_name, NULL, NULL, NULL, 1, 0, NULL, NULL, startup, process_info));
    assert(g_last_error != 0 && g_last_error != 50);
    for (size_t i = 0; i < sizeof(process_info); ++i) assert(!process_info[i]);
    const u16 command[] = {'p', ' ', '"', 'a', ' ', 'b', '"', 0};
    int command_argc = -1;
    u16 **command_args = (u16 **)(uintptr_t)impl_CommandLineToArgvW(command, &command_argc);
    u16 **other_args = (u16 **)(uintptr_t)impl_CommandLineToArgvW(command, &command_argc);
    assert(command_args && other_args && command_args != other_args && command_argc == 2);
    assert(command_args[0][0] == 'p' && !command_args[0][1]);
    assert(command_args[1][0] == 'a' && command_args[1][1] == ' ' && command_args[1][2] == 'b');
    assert(impl_LocalSize(command_args) >= 2 * sizeof(*command_args) + 12);
    assert(!impl_LocalFree(command_args) && !impl_LocalFree(other_args));
    assert(command[0] == 'p');
    assert(!impl_CommandLineToArgvW(command, NULL) && g_last_error == 87);
    assert(find_impl("RtlAddVectoredExceptionHandler") == (ImplFn)impl_AddVectoredExceptionHandler);
    assert(find_impl("RtlRemoveVectoredExceptionHandler") == (ImplFn)impl_RemoveVectoredExceptionHandler);
    typedef u64 (__attribute__((ms_abi)) *NativeVehAdd)(u32, BeerVectoredExceptionHandler);
    typedef u64 (__attribute__((ms_abi)) *NativeVehRemove)(u64);
    NativeVehAdd native_add = (NativeVehAdd)find_impl("RtlAddVectoredExceptionHandler");
    NativeVehRemove native_remove = (NativeVehRemove)find_impl("RtlRemoveVectoredExceptionHandler");
    beer_veh_reset();
    assert(!native_add(1, NULL));
    u64 native_handle = native_add(1, native_veh_probe);
    assert(native_handle && beer_veh_dispatch(&native_veh_calls));
    assert(native_veh_calls == 1);
    assert(impl_RemoveVectoredExceptionHandler(native_handle));
    assert(!native_remove(native_handle));
    native_handle = impl_AddVectoredExceptionHandler(0, native_veh_probe);
    assert(native_handle && !native_remove(native_handle + 1));
    assert(beer_veh_dispatch(&native_veh_calls) && native_veh_calls == 2);
    assert(native_remove(native_handle));
    assert(!beer_veh_dispatch(&native_veh_calls));
    char instruction_bytes[16] = {0};
    assert(!impl_NtFlushInstructionCache(UINT64_MAX, instruction_bytes, sizeof(instruction_bytes)));
    assert(!impl_NtFlushInstructionCache(UINT64_MAX, NULL, 0));
    assert(impl_NtFlushInstructionCache(1, NULL, 0) == 0xC0000008u);
    assert(impl_NtFlushInstructionCache(UINT64_MAX, (void *)(UINTPTR_MAX - 4), 8) == 0xC000000Du);
    assert(impl_NtIsProcessInJob(UINT64_MAX, 0) == 0x123u);
    assert(impl_NtIsProcessInJob(UINT64_MAX, 1) == 0xC0000008u);
    assert(impl_NtIsProcessInJob(1, 0) == 0xC0000008u);
    assert(find_impl("RtlCreateHeap") == (ImplFn)impl_RtlCreateHeap);
    assert(find_impl("RtlFreeHeap") == (ImplFn)impl_RtlFreeHeap);
    /* Legacy Winsock ordinal identity must stay consistent across direct import
     * binding, GetProcAddress/Ldr lookup, and the synthetic PE export table. */
    assert(find_impl("ldap_next_entry") == (ImplFn)impl_ldap_next_entry);
    assert(wldap_ordinal_impl(27) == (ImplFn)impl_ldap_next_entry);
    assert(!strcmp(wldap_ordinal_name(27), "ldap_next_entry"));
    assert(wldap_ordinal_impl(46) == (ImplFn)impl_ldap_unbind_s);
    assert(!strcmp(wldap_ordinal_name(46), "ldap_unbind_s"));
    assert(wldap_ordinal_impl(200) == (ImplFn)impl_ldap_memfree);
    assert(!strcmp(wldap_ordinal_name(200), "ldap_memfree"));
    assert(wldap_ordinal_impl(301) == (ImplFn)impl_ber_free);
    assert(!strcmp(wldap_ordinal_name(301), "ber_free"));
    assert(wldap_ordinal_impl(26) == (ImplFn)impl_ldap_first_entry);
    assert(!strcmp(wldap_ordinal_name(26), "ldap_first_entry"));
    assert(!wldap_ordinal_impl(25) && !wldap_ordinal_name(25));
    assert(!impl_ldap_next_entry(0, 0));
    assert(impl_ldap_unbind_s(0) == 89);
    u16 station_name[16] = {0};
    u32 station_bytes = 0;
    assert(!impl_GetUserObjectInformationW(impl_GetProcessWindowStation(), 2,
                                           station_name, 0, &station_bytes));
    assert(g_last_error == 122 && station_bytes == 16);
    assert(impl_GetUserObjectInformationW(impl_GetProcessWindowStation(), 2,
                                          station_name, sizeof(station_name),
                                          &station_bytes));
    assert(station_name[0] == 'W' && station_name[6] == '0' && !station_name[7]);
    assert(winsock_ordinal_impl(8) == (ImplFn)impl_htonl);
    assert(winsock_ordinal_impl(10) == (ImplFn)impl_ioctlsocket);
    assert(winsock_ordinal_impl(14) == (ImplFn)impl_ntohl);
    assert(winsock_ordinal_impl(15) == (ImplFn)impl_ntohs);
    assert(winsock_ordinal_impl(18) == (ImplFn)impl_select);
    assert(winsock_ordinal_impl(19) == (ImplFn)impl_send);
    assert(winsock_ordinal_impl(22) == (ImplFn)impl_shutdown);
    assert(winsock_ordinal_impl(51) == (ImplFn)impl_gethostbyaddr);
    assert(winsock_ordinal_impl(52) == (ImplFn)impl_gethostbyname);
    assert(winsock_ordinal_impl(55) == (ImplFn)impl_getservbyname);
    assert(winsock_ordinal_impl(151) == (ImplFn)impl_WSAFDIsSet);
    assert(!strcmp(winsock_ordinal_name(8), "htonl"));
    assert(!strcmp(winsock_ordinal_name(10), "ioctlsocket"));
    assert(!strcmp(winsock_ordinal_name(14), "ntohl"));
    assert(!strcmp(winsock_ordinal_name(15), "ntohs"));
    assert(!strcmp(winsock_ordinal_name(18), "select"));
    assert(!strcmp(winsock_ordinal_name(19), "send"));
    assert(!strcmp(winsock_ordinal_name(22), "shutdown"));
    assert(!strcmp(winsock_ordinal_name(51), "gethostbyaddr"));
    assert(!strcmp(winsock_ordinal_name(52), "gethostbyname"));
    assert(!strcmp(winsock_ordinal_name(55), "getservbyname"));
    assert(!strcmp(winsock_ordinal_name(151), "__WSAFDIsSet"));
    assert(find_impl("select") == (ImplFn)impl_select);
    assert(find_impl("send") == (ImplFn)impl_send);
    assert(find_impl("getservbyname") == (ImplFn)impl_getservbyname);
    assert(find_impl("getaddrinfo") == (ImplFn)impl_getaddrinfo);
    assert(find_impl("freeaddrinfo") == (ImplFn)impl_freeaddrinfo);
    assert(find_impl("__WSAFDIsSet") == (ImplFn)impl_WSAFDIsSet);
    assert(find_impl("WSAIoctl") == (ImplFn)impl_WSAIoctl);
    for (u32 ordinal = 1; ordinal <= UINT16_MAX; ++ordinal) {
        ImplFn implementation = winsock_ordinal_impl((u16)ordinal);
        const char *name = winsock_ordinal_name((u16)ordinal);
        assert((implementation != NULL) == (name != NULL));
        if (name) assert(find_impl(name) == implementation);
    }
    /* The sparse table needs 604 bytes. The old fixed 116-slot allocation had
     * only 464 bytes and ordinal 151 consequently overwrote AddressOfNames. */
    assert(151u * sizeof(u32) == 604u);
    assert(151u * sizeof(u32) > 0x200u);
    assert(find_impl("NtAllocateVirtualMemory") == (ImplFn)impl_NtAllocateVirtualMemory);
    assert(find_impl("ZwAllocateVirtualMemory") == (ImplFn)impl_NtAllocateVirtualMemory);
    assert(find_impl("NtFreeVirtualMemory") == (ImplFn)impl_NtFreeVirtualMemory);
    assert(beer_win32_syscall_register("NtAllocateVirtualMemory", (BeerWin32SyscallFn)impl_NtAllocateVirtualMemory) == 0x18);
    assert(beer_win32_syscall_register("ZwAllocateVirtualMemory", (BeerWin32SyscallFn)impl_NtAllocateVirtualMemory) == 0x18);
    void *mapping = NULL;
    u64 region = 4097;
    assert(!impl_NtAllocateVirtualMemory(UINT64_MAX, &mapping, 0, &region,
                                        BEER_MEM_RESERVE | BEER_MEM_COMMIT, BEER_PAGE_READWRITE));
    assert(mapping && !((uintptr_t)mapping & 65535) && region == 8192);
    for (u64 i = 0; i < region; ++i) assert(!((u8 *)mapping)[i]);
    void *saved = mapping;
    u64 saved_size = region;
    assert(impl_NtAllocateVirtualMemory(1, &mapping, 0, &region, BEER_MEM_COMMIT,
                                       BEER_PAGE_READWRITE) == 0xC0000008u);
    assert(mapping == saved && region == saved_size);
    assert(impl_NtAllocateVirtualMemory(UINT64_MAX, &mapping, 1, &region,
                                       BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == 0xC00000BBu);
    region = UINT64_MAX;
    mapping = NULL;
    assert(impl_NtAllocateVirtualMemory(UINT64_MAX, &mapping, 0, &region,
                                       BEER_MEM_COMMIT, BEER_PAGE_READWRITE) == 0xC0000017u);
    assert(!mapping && region == UINT64_MAX);
    mapping = (u8 *)saved + 1;
    region = 1;
    assert(!impl_NtFreeVirtualMemory(UINT64_MAX, &mapping, &region, BEER_MEM_DECOMMIT));
    assert(mapping == saved && region == 4096);
    assert(!impl_NtAllocateVirtualMemory(UINT64_MAX, &mapping, 0, &region,
                                        BEER_MEM_COMMIT, BEER_PAGE_READWRITE));
    assert(!*(u8 *)mapping);
    assert(impl_NtFreeVirtualMemory(UINT64_MAX, &mapping, &region, BEER_MEM_RELEASE) == 0xC000000Du);
    memset(saved, 0x5a, saved_size);
    mapping = (u8 *)saved + 1;
    region = 0;
    assert(impl_NtFreeVirtualMemory(UINT64_MAX, &mapping, &region, BEER_MEM_DECOMMIT));
    assert(mapping == (u8 *)saved + 1 && !region && *(u8 *)saved == 0x5a);
    mapping = saved;
    assert(!impl_NtFreeVirtualMemory(UINT64_MAX, &mapping, &region, BEER_MEM_DECOMMIT));
    assert(mapping == saved && region == 65536);
    BeerMemoryBasicInformation whole_reservation;
    assert(beer_virtual_query(mapping, &whole_reservation, sizeof(whole_reservation)) == sizeof(whole_reservation));
    assert(whole_reservation.state == BEER_MEM_RESERVE && whole_reservation.region_size == region);
    assert(!impl_NtAllocateVirtualMemory(UINT64_MAX, &mapping, 0, &region,
                                        BEER_MEM_COMMIT, BEER_PAGE_READWRITE));
    for (u64 i = 0; i < saved_size; ++i) assert(!((u8 *)mapping)[i]);
    region = 0;
    assert(!impl_NtFreeVirtualMemory(UINT64_MAX, &mapping, &region, BEER_MEM_RELEASE));
    assert(!mapping && !region);
    mapping = &saved;
    region = 1;
    assert(impl_NtFreeVirtualMemory(UINT64_MAX, &mapping, &region, BEER_MEM_DECOMMIT) == 0xC00000A0u);
    assert(mapping == &saved && region == 1);
    u64 heap = impl_RtlCreateHeap(2, NULL, 0x4000, 0, NULL, NULL);
    u64 other = impl_RtlCreateHeap(2, NULL, 0, 0, NULL, NULL);
    assert(heap && other && heap != other);
    assert(!impl_RtlCreateHeap(2, (void *)1, 0, 0, NULL, NULL));
    assert(!impl_RtlCreateHeap(2, NULL, 0, 0, (void *)1, NULL));
    assert(!impl_RtlCreateHeap(2, NULL, 0, 0, NULL, (void *)1));
    void *p = (void *)(uintptr_t)impl_RtlAllocateHeap(heap, 8, 32);
    assert(p && !((uintptr_t)p & 15));
    for (unsigned i = 0; i < 32; ++i) assert(!((u8 *)p)[i]);
    assert(impl_HeapSize(heap, 0, p) == 32);
    assert(!impl_RtlFreeHeap(other, 0, p));
    memset(p, 0x42, 32);
    p = (void *)(uintptr_t)impl_HeapReAlloc(heap, 8, p, 64);
    assert(p && impl_RtlSizeHeap(heap, 0, p) == 64);
    for (unsigned i = 0; i < 64; ++i) assert(((u8 *)p)[i] == (i < 32 ? 0x42 : 0));
    assert(!impl_RtlReAllocateHeap(heap, 0, p, UINT64_MAX));
    assert(impl_HeapFree(heap, 0, p));
    assert(!impl_RtlFreeHeap(heap, 0, p));
    p = (void *)(uintptr_t)impl_HeapAlloc(heap, 0, 24);
    assert(p && impl_RtlFreeHeap(heap, 0, p));
    assert(!impl_RtlAllocateHeap(1, 0, 24));
    assert(impl_RtlSizeHeap(1, 0, (void *)1) == UINT64_MAX);
    assert(impl_RtlDestroyHeap(1) == 1);
    assert(!impl_RtlDestroyHeap(heap));
    assert(!impl_RtlDestroyHeap(other));
    u64 process = impl_GetProcessHeap();
    p = (void *)(uintptr_t)impl_HeapAlloc(process, 0, 17);
    assert(p && impl_RtlSizeHeap(process, 0, p) == 17);
    assert(impl_RtlFreeHeap(process, 0, p));
    assert(!impl_RtlFreeHeap(process, 0, p));
    assert(!impl_RtlAllocateHeap(process, 0, UINT64_MAX));
    assert(impl_RtlDestroyHeap(process) == process);
    {
        uint32_t next = 0;
        assert(beer_static_tls_next_slot(&next, TLS_SLOTS) == 1);
        assert(beer_static_tls_next_slot(&next, TLS_SLOTS) == 2);
    }
    /* Build the actual synthetic PE images and walk their real export table.
     * Names must remain PE-sorted while addresses follow service ID order. */
    g_tramp = mmap(NULL, (size_t)MAX_STUBS * THUNK_SZ, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(g_tramp != MAP_FAILED);
    conversion_invalid_parameter_contract_test();
    section_commit_contract_test();
    section_duplicate_contract_test();
    process_handle_list_contract_test();
    process_desktop_contract_test();
    process_token_lifetime_contract_test();
    current_thread_stack_limits_contract_test();
    dispatch_stack_bounds_contract_test();
    security_descriptor_contract_test();
    processor_package_contract_test();
    optional_com_failure_contract_test();
    window_callback_stack_test();
    worker_stack_reservation_test();
    /* The real loader constructor already maps these headers before main. */
    for (size_t i = 0; i < sizeof(g_fake_pe_modules) / sizeof(*g_fake_pe_modules); ++i)
        assert(*(const u16 *)(uintptr_t)g_fake_pe_modules[i].base == MZ_MAGIC);
    /* A test-only unknown import must reserve its service slot before layout. */
    g_snames[g_nstubs++] = strdup("ntdll.dll!NtBeerUnsupportedTest");
    g_snames[g_nstubs++] = strdup("shell32.dll!CommandLineToArgvW");
    fake_pe_exports_build();
    assert(g_fake_pe_ready);
    /* A guest DLL export reserves an import label without emitting a thunk.
     * Resolving the builtin with the same name must not return that empty slot. */
    int guest_export_slot = g_nstubs++;
    g_snames[guest_export_slot] = strdup("WINMM.dll!timeGetDevCaps");
    assert(!g_impl_real[guest_export_slot]);
    assert(!g_tramp[guest_export_slot * THUNK_SZ]);
    u64 winmm = dll_name_to_handle_in("winmm.dll", 1, 1);
    assert(winmm);
    u64 timer_caps = impl_GetProcAddress(winmm, "timeGetDevCaps");
    assert(timer_caps && timer_caps != (u64)(g_tramp + guest_export_slot * THUNK_SZ));
    assert(timer_caps >= (u64)g_tramp && timer_caps < (u64)(g_tramp + g_nstubs * THUNK_SZ));
    assert(g_impl_real[(timer_caps - (u64)g_tramp) / THUNK_SZ] == (u64)beer_timeGetDevCaps);
    assert(impl_GetProcAddress(winmm, "timeGetDevCaps") == timer_caps);
    /* Legacy Winsock uses the same standard ordinal ABI as WS2_32. */
    assert(beer_is_winsock_module("WSOCK32.dll"));
    assert(beer_is_winsock_module("ws2_32.dll"));
    assert(!beer_is_winsock_module("other.dll"));
    u64 legacy_winsock = dll_name_to_handle("wsock32.dll", 1);
    assert(legacy_winsock);
    const u16 socket_ordinals[] = {4, 23, 115, 116};
    for (size_t i = 0; i < sizeof(socket_ordinals) / sizeof(*socket_ordinals); ++i) {
        u64 address = impl_GetProcAddress(legacy_winsock, (const char *)(uintptr_t)socket_ordinals[i]);
        assert(address >= (u64)g_tramp && address < (u64)(g_tramp + g_nstubs * THUNK_SZ));
        assert(g_impl_real[(address - (u64)g_tramp) / THUNK_SZ] == (u64)winsock_ordinal_impl(socket_ordinals[i]));
    }
    assert(!impl_GetProcAddress(legacy_winsock, (const char *)(uintptr_t)65535));
    u64 comctl = dll_name_to_handle("comctl32.dll", 1);
    assert(comctl);
    const char *subclass_exports[] = { "SetWindowSubclass", "GetWindowSubclass",
                                       "RemoveWindowSubclass", "DefSubclassProc" };
    for (size_t i = 0; i < 4; ++i) {
        u64 named = impl_GetProcAddress(comctl, subclass_exports[i]);
        assert(named && named == impl_GetProcAddress(comctl, (const char *)(uintptr_t)(410 + i)));
        assert(find_impl(subclass_exports[i]));
    }
    late_loader_list_test();
    int before_missing_lookup = g_nstubs;
    assert(fake_pe_export_address(HMOD_K32, "InitializeProcThreadAttributeList"));
    assert(fake_pe_export_address(HMOD_K32, "UpdateProcThreadAttribute"));
    assert(fake_pe_export_address(HMOD_K32, "DeleteProcThreadAttributeList"));
    assert(!impl_GetProcAddress(HMOD_USER32, "BeerAbsentExportTest") && g_last_error == 127);
    assert(fake_pe_export_address(HMOD_USER32, "CreateWindowStationA"));
    assert(fake_pe_export_address(HMOD_USER32, "CreateWindowStationW"));
    assert(fake_pe_export_address(HMOD_USER32, "MessageBoxA"));
    assert(fake_pe_export_address(HMOD_USER32, "MessageBoxW"));
    assert(fake_pe_export_address(HMOD_USER32, "MessageBoxTimeoutA"));
    assert(fake_pe_export_address(HMOD_USER32, "MessageBoxTimeoutW"));
    assert(g_nstubs == before_missing_lookup);
    FakePeModule *native = fake_pe_module_from_base(HMOD_NTDLL);
    assert(fake_pe_export_address(HMOD_NTDLL, "RtlAddVectoredExceptionHandler"));
    assert(fake_pe_export_address(HMOD_NTDLL, "RtlRemoveVectoredExceptionHandler"));
    for (size_t i = 1; i < native->export_count; ++i)
        assert(strcmp(native->exports[i - 1], native->exports[i]) < 0);
    size_t count = beer_win32_syscall_count();
    for (size_t i = 0; i < count; ++i) {
        u64 nt = fake_pe_export_address(HMOD_NTDLL, beer_win32_syscall_name((u32)i, 0));
        u64 zw = fake_pe_export_address(HMOD_NTDLL, beer_win32_syscall_name((u32)i, 1));
        assert(nt == HMOD_NTDLL + FAKE_PE_TEXT_RVA + i * FAKE_PE_STUB_SLOT);
        assert(zw == nt);
        const u8 *stub = (const u8 *)(uintptr_t)nt;
        u32 encoded;
        memcpy(&encoded, stub + 4, sizeof(encoded));
        assert(stub[0] == 0x4c && stub[1] == 0x8b && stub[2] == 0xd1 && stub[3] == 0xb8);
        assert(encoded == i);
    }
    assert(!beer_win32_syscall_supported(1));
    u64 missing = fake_pe_export_address(HMOD_NTDLL, "NtWorkerFactoryWorkerReady");
    assert(((u64 (__attribute__((ms_abi)) *)(void))(uintptr_t)missing)() == BEER_STATUS_NOT_IMPLEMENTED);
    assert(!fake_pe_export_address(HMOD_NTDLL, "NtNotAnExport"));
    u64 imported = fake_pe_export_address(HMOD_NTDLL, "NtBeerUnsupportedTest");
    assert(imported && ((u64 (__attribute__((ms_abi)) *)(void))(uintptr_t)imported)()
        == BEER_STATUS_NOT_IMPLEMENTED);
    assert(fake_pe_export_address(HMOD_NTDLL, "RtlCreateHeap") >=
        HMOD_NTDLL + FAKE_PE_TEXT_RVA + count * FAKE_PE_STUB_SLOT);
    wow32_ui_contract_test();
    wow32_static_tls_contract_test();
    wow32_controls_contract_test();
    wow32_sid_contract_test();
    alpc_attribute_contract_test();
    service_manager_contract_test();
    delay_load_contract_test();
    well_known_sid_contract_test();
    system_windows_directory_contract_test();
    toolbar_imagelist_contract_test();
    window_property_contract_test();
    gdi_icon_contract_test();
    gdi_readback_contract_test();
    wic_bitmap_contract_test();
    wow32_dib_contract_test();
    process_security_contract_test();
    wow32_named_resource_contract_test();
    wow32_version_contract_test();
    wow32_dll_contract_test();
    puts("native loader ABI/interoperability: PASS");
    return 0;
}
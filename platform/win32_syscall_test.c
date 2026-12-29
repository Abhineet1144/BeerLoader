#include <sys/syscall.h>
#define _GNU_SOURCE
#include "win32_syscall.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static uint64_t seen[6];
static BeerWin32SyscallFrame seen_frame;
static uint64_t seen_stack_arg;
static BeerWin32SyscallFrame observed_frame;
static unsigned observer_count;

static void observe_next(const char *name, const BeerWin32SyscallFrame *frame)
{
    assert(!beer_win32_syscall_next_observer && !seen[0]);
    assert(!strcmp(name, "NtBeerTestService"));
    observed_frame = *frame;
    ++observer_count;
}

static void redirect_guest_fault(int sig, siginfo_t *info, void *ucontext)
{
    (void)sig;
    (void)info;
    /* Model native diagnostics in the signal handler: the host syscall is made
     * on its behalf and guest calls stay blocked, so the next guest syscall is trapped. */
    assert(getpid() > 0);
    assert(beer_win32_syscall_selector == 1);
    ucontext_t *uc = ucontext;
    uc->uc_mcontext.gregs[REG_RIP] += 2;  /* skip fixture UD2 */
    beer_win32_syscall_prepare_guest_resume(uc);
}

static uint64_t __attribute__((ms_abi))
service_six(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f,
            uint64_t g, uint64_t h, uint64_t i, uint64_t j, uint64_t k, uint64_t l)
{
    (void)g; (void)h; (void)i; (void)j; (void)k; (void)l;
    seen[0] = a; seen[1] = b; seen[2] = c; seen[3] = d; seen[4] = e; seen[5] = f;
    assert(beer_win32_syscall_frame);
    seen_frame = *beer_win32_syscall_frame;
    memcpy(&seen_stack_arg, (const void *)(uintptr_t)(seen_frame.rsp + 0x28), sizeof(seen_stack_arg));
    return 0x12345678u;
}

/* NtContinue: the loader's conversion rewrites the signal frame. This one resumes at the stub's
 * trailing ret with RAX set, as a CONTEXT naming that address would. */
static uint8_t *continue_ret;
static uint64_t continue_context, continue_alert;
static unsigned continue_observer_count;

static void observe_continue(const char *name, const BeerWin32SyscallFrame *frame)
{
    assert(!beer_win32_syscall_next_observer);
    assert(frame->rip == (uintptr_t)continue_ret);
    if (continue_observer_count++ == 0) {
        assert(!strcmp(name, "NtContinue") && !continue_context);
    } else {
        assert(!strcmp(name, "NtContinue-resume") && continue_context == 0x7000);
    }
}

static uint32_t continue_to(void *ucontext, uint64_t context, uint64_t test_alert)
{
    ucontext_t *uc = ucontext;
    continue_context = context;
    continue_alert = test_alert;
    if (!context) return 0xC0000005u;
    uc->uc_mcontext.gregs[REG_RAX] = 0x600DF00D;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)continue_ret;
    return 0;
}

typedef uint64_t (__attribute__((ms_abi)) *SixArgs)(uint64_t, uint64_t, uint64_t, uint64_t,
                                                     uint64_t, uint64_t);

/* Guest code runs with guest system calls blocked, as after an import-trampoline return. */
static uint64_t call_as_guest(void *code, uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                              uint64_t e, uint64_t f)
{
    beer_win32_syscall_selector = 1;
    uint64_t status = ((SixArgs)code)(a, b, c, d, e, f);
    /* The resume stub leaves guest calls blocked; this host code's next system
     * call exercises the trapped-host path, which re-allows and re-executes it. */
    assert(beer_win32_syscall_selector == 1);
    return status;
}

int main(void)
{
    assert(beer_win32_syscall_is_service_name("NtQueryInformationProcess"));
    assert(beer_win32_syscall_is_service_name("ZwClose"));
    assert(!beer_win32_syscall_is_service_name("NtdllDefWindowProc_A"));
    assert(!beer_win32_syscall_is_service_name("NtGetTickCount"));
    assert(!beer_win32_syscall_is_service_name("RtlGetVersion"));

    assert(beer_win32_syscall_count() == BEER_WIN32_SYSCALL_EXTRA_BASE);
    for (unsigned i = 0; i < BEER_WIN32_SYSCALL_EXTRA_BASE; ++i) {
        const char *name = beer_win32_syscall_name(i, 0);
        const char *alias = beer_win32_syscall_name(i, 1);
        assert(name && alias && !strncmp(name, "Nt", 2) && !strncmp(alias, "Zw", 2));
        assert(!strcmp(name + 2, alias + 2));
        assert(beer_win32_syscall_register(name, NULL) == (int)i);
        assert(beer_win32_syscall_register(alias, NULL) == (int)i);
        assert(!beer_win32_syscall_supported(i));
    }

    /* Windows 10 19045 numbers for known services, Beer numbers for others. */
    assert(beer_win32_syscall_register("ZwClose", NULL) == 0x0F);
    assert(beer_win32_syscall_register("NtReadVirtualMemory", NULL) == 0x3F);
    assert(beer_win32_syscall_register("NtProtectVirtualMemory", NULL) == 0x50);
    int nt = beer_win32_syscall_register("NtBeerTestService", service_six);
    int zw = beer_win32_syscall_register("ZwBeerTestService", NULL);
    int missing = beer_win32_syscall_register("NtBeerMissingService", NULL);
    assert(nt == (int)BEER_WIN32_SYSCALL_EXTRA_BASE && zw == nt && missing == nt + 1);

    uint8_t bytes[BEER_WIN32_SYSCALL_STUB_SIZE];
    assert(beer_win32_syscall_write_stub(bytes, sizeof(bytes) - 1, 1) == 0);
    assert(beer_win32_syscall_write_stub(bytes, sizeof(bytes), (uint32_t)nt) == sizeof(bytes));
    static const uint8_t prefix[] = { 0x4C, 0x8B, 0xD1, 0xB8 };
    uint32_t encoded;
    memcpy(&encoded, bytes + 4, sizeof(encoded));
    assert(!memcmp(bytes, prefix, sizeof(prefix)) && encoded == (uint32_t)nt);
    assert(bytes[18] == 0x0F && bytes[19] == 0x05 && bytes[20] == 0xC3);

    /* The stub's test reads KUSER_SHARED_DATA.SystemCall at 0x7ffe0308. */
    void *shared = mmap((void *)0x7ffe0000, 0x1000, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(shared == (void *)0x7ffe0000);
    uint8_t *code = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(code != MAP_FAILED);
    beer_win32_syscall_write_stub(code, 0x100, (uint32_t)nt);
    beer_win32_syscall_write_stub(code + 0x40, 0x100, (uint32_t)missing);
    beer_win32_syscall_write_stub(code + 0x80, 0x100, BEER_WIN32_SYSCALL_CAPACITY - 1);
    /* A guest syscall with a number Linux also uses (39 = getpid) must not reach Linux. */
    beer_win32_syscall_write_stub(code + 0xC0, 0x100, 39);

    assert(beer_win32_syscall_install());
    beer_win32_syscall_next_observer = observe_next;
    uint64_t status = call_as_guest(code, 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666);
    assert(status == 0x12345678u);
    assert(seen[0] == 0x1111 && seen[1] == 0x2222 && seen[2] == 0x3333 &&
           seen[3] == 0x4444 && seen[4] == 0x5555 && seen[5] == 0x6666);
    assert(!beer_win32_syscall_frame && seen_stack_arg == 0x5555);
    assert(seen_frame.rip == (uintptr_t)(code + 20));
        assert(observer_count == 1 && observed_frame.rsp == seen_frame.rsp &&
            observed_frame.rbp == seen_frame.rbp && observed_frame.rip == seen_frame.rip);
    assert(call_as_guest(code + 0x40, 0, 0, 0, 0, 0, 0) == BEER_STATUS_NOT_IMPLEMENTED);
    assert(call_as_guest(code + 0x80, 0, 0, 0, 0, 0, 0) == BEER_STATUS_INVALID_SYSTEM_SERVICE);
    assert(call_as_guest(code + 0xC0, 0, 0, 0, 0, 0, 0) == BEER_STATUS_NOT_IMPLEMENTED);

    struct sigaction fault_action = {.sa_sigaction = redirect_guest_fault, .sa_flags = SA_SIGINFO};
    struct sigaction old_fault_action;
    sigemptyset(&fault_action.sa_mask);
    assert(!sigaction(SIGILL, &fault_action, &old_fault_action));
    code[0x1a0] = 0x0F;
    code[0x1a1] = 0x0B;
    /* Guest service 39 overlaps Linux getpid. It must not reach Linux after the fault. */
    beer_win32_syscall_write_stub(code + 0x1a2, 0x100, 39);
    assert(call_as_guest(code + 0x1a0, 0, 0, 0, 0, 0, 0) == BEER_STATUS_NOT_IMPLEMENTED);
    assert(!sigaction(SIGILL, &old_fault_action, NULL));

    /* NtContinue (19045 service 0x43) resumes where the CONTEXT says; a rejected CONTEXT
     * returns the conversion's status to the caller. */
    beer_win32_syscall_write_stub(code + 0x100, 0x100, 0x43);
    continue_ret = code + 0x100 + 20;                   /* the stub's ret after syscall */
    beer_win32_syscall_set_continue(continue_to);
    beer_win32_syscall_next_observer = observe_continue;
    assert(call_as_guest(code + 0x100, 0x7000, 1, 0, 0, 0, 0) == 0x600DF00D);
    assert(continue_observer_count == 2);
    assert(continue_context == 0x7000 && continue_alert == 1);
    assert(call_as_guest(code + 0x100, 0, 0, 0, 0, 0, 0) == 0xC0000005u);

    /* After a serviced call RCX holds the address after the syscall instruction and R11 holds RFLAGS,
     * as the instruction leaves them: mov eax,nt; mov r10,rcx; mov ecx,0xdead; mov r11d,0xbeef;
     * syscall; mov rax,rcx|r11; ret. */
    for (int which = 0; which < 2; ++which) {
        uint8_t *p = code + 0x140 + which * 0x20;
        static const uint8_t body[] = { 0x4C, 0x8B, 0xD1, 0xB9, 0xAD, 0xDE, 0, 0,
                                        0x41, 0xBB, 0xEF, 0xBE, 0, 0, 0x0F, 0x05 };
        p[0] = 0xB8;
        memcpy(p + 1, &nt, 4);
        memcpy(p + 5, body, sizeof(body));
        static const uint8_t from_rcx[] = { 0x48, 0x89, 0xC8, 0xC3 }, from_r11[] = { 0x4C, 0x89, 0xD8, 0xC3 };
        memcpy(p + 21, which ? from_r11 : from_rcx, 4);
    }
    assert(call_as_guest(code + 0x140, 0, 0, 0, 0, 0, 0) == (uint64_t)(uintptr_t)(code + 0x140 + 21));
    uint64_t flags = call_as_guest(code + 0x160, 0, 0, 0, 0, 0, 0);
    assert(flags != 0xbeef && (flags & 0x2) && (flags & 0x200));   /* reserved bit 1 and IF are set */

    /* Host system calls made while blocked are made by the handler; guest calls stay blocked
     * (re-allowing them let a guest SYSCALL run as a Linux system call). */
    beer_win32_syscall_selector = 1;
    assert(getpid() == (pid_t)syscall(SYS_getpid));
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR2);
    assert(sigprocmask(SIG_BLOCK, &blocked, &previous) == 0);       /* applied to the mask restored at sigreturn */
    sigset_t now;
    assert(sigprocmask(SIG_SETMASK, NULL, &now) == 0 && sigismember(&now, SIGUSR2));
    sigset_t all;
    sigfillset(&all);
    assert(sigprocmask(SIG_SETMASK, &all, NULL) == 0);                /* SIGSYS is never blocked: calls still work */
    assert(getpid() > 0);
    assert(sigprocmask(SIG_SETMASK, &previous, NULL) == 0);
    assert(beer_win32_syscall_selector == 1);
    /* A guest resumption armed by a signal handler survives the host calls the handler makes before its
     * sigreturn (they used to overwrite the resume slot: the guest then resumed at a host address). */
    beer_win32_syscall_resume_rip = 0x1234567;
    assert(getpid() > 0 && sigprocmask(SIG_SETMASK, NULL, &now) == 0);
    assert(beer_win32_syscall_resume_rip == 0x1234567);
    beer_win32_syscall_selector = 0;
    puts("win32 syscall tests passed");
    return 0;
}

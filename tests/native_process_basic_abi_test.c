/* CPU-only: actual included loader, not a copied implementation or guest. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main

/* Independent x64 PROCESS_BASIC_INFORMATION oracle: no debug/time fields. */
typedef struct {
    int32_t exit_status;
    uint32_t exit_padding;
    void *peb;
    uint64_t affinity;
    int32_t priority;
    uint32_t priority_padding;
    uint64_t pid, parent;
} BasicOracle;
_Static_assert(sizeof(BasicOracle) == 48, "PBI size");
_Static_assert(offsetof(BasicOracle, peb) == 8, "PEB offset");
_Static_assert(offsetof(BasicOracle, affinity) == 16, "affinity offset");
_Static_assert(offsetof(BasicOracle, priority) == 24, "priority offset");
_Static_assert(offsetof(BasicOracle, pid) == 32, "PID offset");
_Static_assert(offsetof(BasicOracle, parent) == 40, "parent offset");

static unsigned read_calls;
ssize_t __real_process_vm_readv(pid_t, const struct iovec *, unsigned long,
                               const struct iovec *, unsigned long, unsigned long);
/* Legal SysV adversary: delegate the real probe, then destroy Win64 saves. */
__attribute__((noinline, target("sse2")))
ssize_t __wrap_process_vm_readv(pid_t pid, const struct iovec *local,
                              unsigned long local_count, const struct iovec *remote,
                              unsigned long remote_count, unsigned long flags)
{
    ssize_t result = __real_process_vm_readv(pid, local, local_count,
                                           remote, remote_count, flags);
    ++read_calls;
    __asm__ volatile(
        "pxor %%xmm6,%%xmm6; pxor %%xmm7,%%xmm7;"
        "pxor %%xmm8,%%xmm8; pxor %%xmm9,%%xmm9;"
        "pxor %%xmm10,%%xmm10; pxor %%xmm11,%%xmm11;"
        "pxor %%xmm12,%%xmm12; pxor %%xmm13,%%xmm13;"
        "pxor %%xmm14,%%xmm14; pxor %%xmm15,%%xmm15"
        ::: "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
            "xmm12", "xmm13", "xmm14", "xmm15");
    return result;
}

/* Adapt startup_standard_handle_test's SysV -> Win64 sentinel to five args.
 * At CALL: RCX=-1, RDX=0, R8=buffer, R9=length, [RSP+32]=ReturnLength.
 * Five saved GP registers align RSP; 48 bytes provide home/arg/padding space.
 * Capture all XMM registers immediately after CALL; RAX keeps the status. */
typedef void (__attribute__((ms_abi)) *BasicRawFn)(void);
extern u64 basic_sentinel_call(BasicRawFn, void *, u32 *, u32, u8 *, const u8 *);
__asm__(
    ".pushsection .text.basic_sentinel_call,\"ax\",@progbits\n"
    ".type basic_sentinel_call,@function\nbasic_sentinel_call:\n"
    "push %rbx\npush %r12\npush %r13\npush %r14\npush %r15\nsub $48,%rsp\n"
    "mov %rdi,%r12\nmov %rsi,%r13\nmov %rdx,%r14\n"
    "mov %r8,%r15\nmov %r9,%rbx\nmov %ecx,%r9d\n"
    "mov %r14,32(%rsp)\n"
    "movdqu 0(%rbx),%xmm6\nmovdqu 16(%rbx),%xmm7\n"
    "movdqu 32(%rbx),%xmm8\nmovdqu 48(%rbx),%xmm9\n"
    "movdqu 64(%rbx),%xmm10\nmovdqu 80(%rbx),%xmm11\n"
    "movdqu 96(%rbx),%xmm12\nmovdqu 112(%rbx),%xmm13\n"
    "movdqu 128(%rbx),%xmm14\nmovdqu 144(%rbx),%xmm15\n"
    "mov $-1,%rcx\nxor %edx,%edx\nmov %r13,%r8\ncall *%r12\n"
    "movdqu %xmm6,0(%r15)\nmovdqu %xmm7,16(%r15)\n"
    "movdqu %xmm8,32(%r15)\nmovdqu %xmm9,48(%r15)\n"
    "movdqu %xmm10,64(%r15)\nmovdqu %xmm11,80(%r15)\n"
    "movdqu %xmm12,96(%r15)\nmovdqu %xmm13,112(%r15)\n"
    "movdqu %xmm14,128(%r15)\nmovdqu %xmm15,144(%r15)\n"
    "add $48,%rsp\npop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\nret\n"
    ".size basic_sentinel_call,.-basic_sentinel_call\n.popsection\n");

static unsigned failures;
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "%s: FAIL: %s\n", name, #test); ++failures; \
} } while (0)

static void exercise(const char *name, const BasicOracle *expected,
                     u32 length, int with_returned)
{
    struct { u8 before[16]; BasicOracle value; u8 after[16]; } storage;
    struct { u32 before, value, after; } returned = {0x1234abcd, 0xdeadbeef, 0x9876abcd};
    u8 seeds[160], observed[160];
    for (unsigned i = 0; i < sizeof(seeds); ++i) seeds[i] = (u8)(i * 13 + 1);
    memset(&storage, 0xa5, sizeof(storage));
    memset(observed, 0xcc, sizeof(observed));
    unsigned prior = read_calls;
    g_last_error = 0x12345678;
    u64 status = basic_sentinel_call((BasicRawFn)impl_NtQueryInformationProcess,
                                    &storage.value, with_returned ? &returned.value : NULL,
                                    length, observed, seeds);
    u32 last_error = g_last_error;
    unsigned probes = read_calls - prior;
    CHECK(status == (length == 48 ? 0 : UINT64_C(0xc0000004)));
    CHECK(last_error == 0x12345678);
    CHECK(probes >= (with_returned ? 2u : 1u));
    CHECK(returned.before == 0x1234abcd && returned.after == 0x9876abcd);
    CHECK(returned.value == (with_returned ? 48u : 0xdeadbeef));
    for (unsigned i = 0; i < 16; ++i)
        CHECK(storage.before[i] == 0xa5 && storage.after[i] == 0xa5);
    if (length == 48) CHECK(!memcmp(&storage.value, expected, 48));
    else {
        const u8 *bytes = (const u8 *)&storage.value;
        for (unsigned i = 0; i < 48; ++i) CHECK(bytes[i] == 0xa5);
    }
    unsigned xmm_mismatches = 0;
    for (unsigned reg = 0; reg < 10; ++reg) {
        if (memcmp(seeds + reg * 16, observed + reg * 16, 16)) {
            fprintf(stderr, "%s: XMM%u mismatch\n", name, reg + 6);
            ++xmm_mismatches;
        }
    }
    CHECK(xmm_mismatches == 0);
    fprintf(stderr, "%s: status=0x%08llx returned=%u probes=%u XMM-mismatches=%u last_error=0x%08x\n",
            name, (unsigned long long)status, returned.value, probes, xmm_mismatches, last_error);
}

int main(void)
{
    /* Use real host identity and CPU count; never call the implementation's
     * mask helper or install fabricated process IDs. Disable optional traces. */
    unsetenv("BEER_SPOOF_CPU_THREADS");
    unsetenv("BEER_NT_DIAGNOSTICS");
    unsetenv("BEER_PROCESS_QUERY_TRACE");
    WinPEB peb = {0};
    g_process_peb = &peb;
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) cpus = 1;
    BasicOracle expected = {
        .exit_status = 259, .peb = &peb,
        .affinity = cpus >= 64 ? UINT64_MAX : (UINT64_C(1) << cpus) - 1,
        .priority = 8, .pid = (uint64_t)getpid(), .parent = (uint64_t)getppid()
    };
    fprintf(stderr, "oracle: size=48 PEB=%p affinity=0x%llx PID=%llu parent=%llu\n",
            expected.peb, (unsigned long long)expected.affinity,
            (unsigned long long)expected.pid, (unsigned long long)expected.parent);
    exercise("normal", &expected, 48, 1);
    exercise("no-return-pointer", &expected, 48, 0);
    /* Documented STATUS_INFO_LENGTH_MISMATCH, not an accepted success. */
    exercise("short-buffer", &expected, 47, 1);
    g_process_peb = NULL;
    fprintf(stderr, "ProcessBasicInformation actual-loader ABI: %s (%u failed checks)\n",
            failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
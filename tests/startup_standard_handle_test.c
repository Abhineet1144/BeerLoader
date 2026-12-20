/* CPU-only real included-loader APIs; no loader objects or guest execution. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>

static const u32 selectors[] = {(u32)-10, (u32)-11, (u32)-12};
static const u64 defaults[] = {(u64)-10, (u64)-11, (u64)-12};
static unsigned mutex_calls;
int __real_pthread_mutex_lock(pthread_mutex_t *);
int __real_pthread_mutex_unlock(pthread_mutex_t *);

/* SysV callees may legally destroy every Win64 nonvolatile XMM register. */
#define CLOBBER_XMM() __asm__ volatile( \
    "pxor %%xmm6,%%xmm6; pxor %%xmm7,%%xmm7;" \
    "pxor %%xmm8,%%xmm8; pxor %%xmm9,%%xmm9;" \
    "pxor %%xmm10,%%xmm10; pxor %%xmm11,%%xmm11;" \
    "pxor %%xmm12,%%xmm12; pxor %%xmm13,%%xmm13;" \
    "pxor %%xmm14,%%xmm14; pxor %%xmm15,%%xmm15" \
    ::: "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", \
        "xmm11", "xmm12", "xmm13", "xmm14", "xmm15")

__attribute__((noinline, target("sse2")))
int __wrap_pthread_mutex_lock(pthread_mutex_t *lock)
{
    int result = __real_pthread_mutex_lock(lock);
    __atomic_fetch_add(&mutex_calls, 1, __ATOMIC_RELAXED);
    CLOBBER_XMM();
    return result;
}
__attribute__((noinline, target("sse2")))
int __wrap_pthread_mutex_unlock(pthread_mutex_t *lock)
{
    int result = __real_pthread_mutex_unlock(lock);
    __atomic_fetch_add(&mutex_calls, 1, __ATOMIC_RELAXED);
    CLOBBER_XMM();
    return result;
}

/* SysV harness supplies Win64 arguments/home space, captures before libc. */
typedef void (__attribute__((ms_abi)) *RawFn)(void);
extern u64 standard_sentinel_call(RawFn, u32, u64, u8 *, const u8 *);
__asm__(
    ".pushsection .text.standard_sentinel_call,\"ax\",@progbits\n"
    ".type standard_sentinel_call,@function\nstandard_sentinel_call:\n"
    "push %rbx\npush %r12\npush %r13\npush %r14\npush %r15\nsub $32,%rsp\n"
    "mov %rdi,%r12\nmov %esi,%r13d\nmov %rdx,%r14\nmov %rcx,%r15\nmov %r8,%rbx\n"
    "movdqu 0(%rbx),%xmm6\nmovdqu 16(%rbx),%xmm7\n"
    "movdqu 32(%rbx),%xmm8\nmovdqu 48(%rbx),%xmm9\n"
    "movdqu 64(%rbx),%xmm10\nmovdqu 80(%rbx),%xmm11\n"
    "movdqu 96(%rbx),%xmm12\nmovdqu 112(%rbx),%xmm13\n"
    "movdqu 128(%rbx),%xmm14\nmovdqu 144(%rbx),%xmm15\n"
    "mov %r13d,%ecx\nmov %r14,%rdx\ncall *%r12\n"
    "movdqu %xmm6,0(%r15)\nmovdqu %xmm7,16(%r15)\n"
    "movdqu %xmm8,32(%r15)\nmovdqu %xmm9,48(%r15)\n"
    "movdqu %xmm10,64(%r15)\nmovdqu %xmm11,80(%r15)\n"
    "movdqu %xmm12,96(%r15)\nmovdqu %xmm13,112(%r15)\n"
    "movdqu %xmm14,128(%r15)\nmovdqu %xmm15,144(%r15)\n"
    "add $32,%rsp\npop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\nret\n"
    ".size standard_sentinel_call,.-standard_sentinel_call\n.popsection\n");

static void check_slots(const u64 expected[3])
{
    for (unsigned i = 0; i < 3; ++i) {
        g_last_error = 0x12345678;
        assert(impl_GetStdHandle(selectors[i]) == expected[i]);
        assert(g_last_error == 0x12345678);
    }
}

static void exercise_slots(u64 expected[3])
{
    const u64 values[] = {0x123456789abcdef0ULL, 0, UINT64_MAX,
                          1, 0xfedcba9876543210ULL};
    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned j = 0; j < sizeof(values) / sizeof(values[0]); ++j) {
            g_last_error = 0x76543210;
            assert(impl_SetStdHandle(selectors[i], values[j]) == 1);
            assert(g_last_error == 0x76543210);
            expected[i] = values[j];
            check_slots(expected);
        }
    }
    const u32 invalid[] = {0, 1, (u32)-1, (u32)-9, (u32)-13, 0x80000000};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        g_last_error = 321;
        assert(!impl_SetStdHandle(invalid[i], 0x999));
        assert(g_last_error == 87);
        check_slots(expected);
        g_last_error = 654;
        assert(impl_GetStdHandle(invalid[i]) == UINT64_MAX);
        assert(g_last_error == 87);
        check_slots(expected);
    }
}

static void check_startup_snapshot(void)
{
    /* Independent byte-layout oracle, with canaries around all 104 bytes. */
    u8 storage[136], expected[104] = {0};
    u32 size = 104;
    u16 show = 1;
    memcpy(expected, &size, 4);
    memcpy(expected + 64, &show, 2);
    for (unsigned i = 0; i < 3; ++i)
        memcpy(expected + 80 + 8 * i, &defaults[i], 8);
    for (unsigned wide = 0; wide < 2; ++wide) {
        memset(storage, 0xa5, sizeof(storage));
        if (wide) impl_GetStartupInfoW(storage + 16);
        else impl_GetStartupInfoA(storage + 16);
        assert(!memcmp(storage + 16, expected, sizeof(expected)));
        for (unsigned i = 0; i < 16; ++i)
            assert(storage[i] == 0xa5 && storage[120 + i] == 0xa5);
    }
}

static void check_abi(void)
{
    u8 seeds[160], observed[160];
    for (unsigned i = 0; i < sizeof(seeds); ++i) seeds[i] = (u8)(i * 13 + 1);
    unsigned calls = mutex_calls;
    g_last_error = 777;
    assert(standard_sentinel_call((RawFn)impl_SetStdHandle, selectors[1],
                                 0x1122334455667788ULL, observed, seeds) == 1);
    assert(!memcmp(seeds, observed, sizeof(seeds)) && g_last_error == 777);
    assert(standard_sentinel_call((RawFn)impl_GetStdHandle, selectors[1],
                                 0, observed, seeds) == 0x1122334455667788ULL);
    assert(!memcmp(seeds, observed, sizeof(seeds)) && g_last_error == 777);
    assert(mutex_calls == calls + 4);
}

static void *concurrent_slot(void *argument)
{
    unsigned index = *(const unsigned *)argument;
    for (unsigned i = 0; i < 2000; ++i) {
        u64 value = ((u64)(index + 1) << 48) | i;
        g_last_error = 1234 + index;
        assert(impl_SetStdHandle(selectors[index], value));
        assert(impl_GetStdHandle(selectors[index]) == value);
        assert(g_last_error == 1234 + index);
    }
    return NULL;
}

static void check_concurrent_slots(void)
{
    pthread_t threads[3];
    unsigned indices[] = {0, 1, 2};
    for (unsigned i = 0; i < 3; ++i)
        assert(!pthread_create(&threads[i], NULL, concurrent_slot, &indices[i]));
    for (unsigned i = 0; i < 3; ++i) assert(!pthread_join(threads[i], NULL));
    u64 expected[3];
    for (unsigned i = 0; i < 3; ++i) expected[i] = ((u64)(i + 1) << 48) | 1999;
    check_slots(expected);
}

int main(void)
{
    assert(!g_process_peb);
    u64 expected[3];
    memcpy(expected, defaults, sizeof(expected));
    check_slots(expected);
    check_startup_snapshot();
    exercise_slots(expected);
    check_startup_snapshot();
    check_abi();
    expected[1] = 0x1122334455667788ULL;

    WinPEB peb = {0};
    WinProcessParameters params;
    g_process_peb = &peb;
    /* Exactly setup_teb_peb's initialization while ProcessParameters is NULL. */
    beer_process_parameters_initialize(&params, impl_GetStdHandle((u32)-10),
                                       impl_GetStdHandle((u32)-11),
                                       impl_GetStdHandle((u32)-12));
    assert(params.StandardInput == expected[0]);
    assert(params.StandardOutput == expected[1]);
    assert(params.StandardError == expected[2]);
    peb.ProcessParameters = (u64)(uintptr_t)&params;
    check_slots(expected);
    exercise_slots(expected);
    assert(params.StandardInput == expected[0]);
    assert(params.StandardOutput == expected[1]);
    assert(params.StandardError == expected[2]);
    /* Sequential direct guest writes must override any wrapper-side cache. */
    params.StandardInput = expected[0] = 0;
    params.StandardOutput = expected[1] = UINT64_MAX;
    params.StandardError = expected[2] = 0xabcdef0123456789ULL;
    check_slots(expected);
    assert(impl_SetStdHandle(selectors[0], 0x987654321ULL));
    expected[0] = 0x987654321ULL;
    check_slots(expected);
    assert(params.StandardInput == expected[0]);
    /* Replacing the PEB pointer must select the new fields, not cached slots. */
    WinProcessParameters replacement;
    beer_process_parameters_initialize(&replacement, 7, 8, 9);
    peb.ProcessParameters = (u64)(uintptr_t)&replacement;
    const u64 replaced[] = {7, 8, 9};
    check_slots(replaced);
    check_abi();
    assert(replacement.StandardOutput == 0x1122334455667788ULL);
    assert(params.StandardOutput == UINT64_MAX);
    check_concurrent_slots();
    check_startup_snapshot();
    g_process_peb = NULL;
    puts("Standard handles: PASS (pre-PEB, three slots, arbitrary values, errors, PEB fields, startup snapshot, XMM6-15, 6000 concurrent updates)");
    return 0;
}
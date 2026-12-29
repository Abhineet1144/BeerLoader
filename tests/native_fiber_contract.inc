static u64 (__attribute__((ms_abi)) *fiber_test_convert)(u64);
static u64 (__attribute__((ms_abi)) *fiber_test_create)(u64, u64, u64);
static u64 (__attribute__((ms_abi)) *fiber_test_is_fiber)(void);
static u64 (__attribute__((ms_abi)) *fiber_test_convert_back)(void);
static u64 (__attribute__((ms_abi)) *fiber_test_exit)(u32);
static void (__attribute__((ms_abi)) *fiber_test_delete)(u64);
static void (__attribute__((ms_abi)) *fiber_test_switch)(u64);
static u64 fiber_test_root, fiber_test_child, fiber_test_child_low, fiber_test_child_high;
static unsigned fiber_test_phase;
static u32 fiber_test_fls, fiber_test_tls, fiber_test_fls_reused;

typedef struct {
    pthread_barrier_t barrier;
    u32 index;
} FiberTestFlsReuse;

static void *fiber_test_fls_other_thread(void *arg)
{
    FiberTestFlsReuse *test = arg;
    assert(!impl_FlsGetValue(test->index) && g_last_error == 0);
    assert(impl_FlsSetValue(test->index, 0x44));
    pthread_barrier_wait(&test->barrier);
    pthread_barrier_wait(&test->barrier);
    assert(!impl_FlsGetValue(test->index) && g_last_error == 0);
    return NULL;
}

static void native_fls_namespace_contract_test(void)
{
    /* This contract runs before the rest of the suite has allocated slots. */
    const u32 tls_first = (u32)impl_TlsAlloc();
    const u32 tls = (u32)impl_TlsAlloc();
    const u32 fls = (u32)impl_FlsAlloc(0);
    assert(tls != TLS_OUT_OF_INDEXES && fls == tls);
    assert(impl_TlsSetValue(tls, 0x11) && impl_FlsSetValue(fls, 0x22));
    assert(impl_TlsGetValue(tls) == 0x11 && impl_FlsGetValue(fls) == 0x22);
    assert(impl_FlsFree(fls));
    assert(!impl_FlsFree(fls));
    assert(!impl_FlsSetValue(UINT32_MAX, 1) && !impl_FlsGetValue(UINT32_MAX) && g_last_error == 87);
    assert(impl_TlsGetValue(tls) == 0x11);
    assert(impl_FlsAlloc(0) == fls && !impl_FlsGetValue(fls) && g_last_error == 0);
    assert(impl_TlsFree(tls) && impl_TlsFree(tls_first));
    assert(impl_FlsSetValue(fls, 0x33) && impl_FlsGetValue(fls) == 0x33);

    FiberTestFlsReuse test = { .index = fls };
    pthread_t thread;
    assert(!pthread_barrier_init(&test.barrier, NULL, 2));
    assert(!pthread_create(&thread, NULL, fiber_test_fls_other_thread, &test));
    pthread_barrier_wait(&test.barrier);
    assert(impl_FlsGetValue(fls) == 0x33);
    assert(impl_FlsFree(fls) && impl_FlsAlloc(0) == fls);
    pthread_barrier_wait(&test.barrier);
    assert(!pthread_join(thread, NULL));
    assert(!pthread_barrier_destroy(&test.barrier));
    assert(impl_FlsFree(fls));
}

/* Make the same register hold different live values in both suspended fibers. */
extern int __attribute__((ms_abi)) fiber_test_switch_abi(u64, u64, uintptr_t);
__asm__(
    ".pushsection .text.fiber_test_switch_abi,\"ax\",@progbits\n"
    ".globl fiber_test_switch_abi\n"
    "fiber_test_switch_abi:\n"
    "    push %r12\n"
    "    sub $0x40,%rsp\n"
    "    movdqu %xmm6,0x20(%rsp)\n"
    "    mov %rdx,0x30(%rsp)\n"
    "    mov %rdx,%r12\n"
    "    movq %rdx,%xmm6\n"
    "    call *%r8\n"
    "    movq %xmm6,%rdx\n"
    "    xor %r12,%rdx\n"
    "    xor 0x30(%rsp),%r12\n"
    "    or %r12,%rdx\n"
    "    sete %al\n"
    "    movzbl %al,%eax\n"
    "    movdqu 0x20(%rsp),%xmm6\n"
    "    add $0x40,%rsp\n"
    "    pop %r12\n"
    "    ret\n"
    ".popsection\n");

static void __attribute__((ms_abi)) fiber_test_entry(u64 parameter)
{
    WinTEB *teb = beer_fiber_teb();
    const BeerFiber *child = (const BeerFiber *)(uintptr_t)teb->FiberData;
    assert(teb->UniqueThread == 42 && teb->ArbitraryUserPointer == 0xabcdef);
    assert(teb->FiberData == fiber_test_child && parameter == 0x1234 && child->parameter == parameter);
    assert(teb->StackLimit <= (u64)(uintptr_t)&parameter && (u64)(uintptr_t)&parameter < teb->StackBase);
    assert(teb->StackLimit > teb->DeallocationStack && fiber_test_is_fiber());
    fiber_test_child_low = teb->StackLimit;
    fiber_test_child_high = teb->StackBase;
    u8 byte;
    struct iovec local = { &byte, 1 }, remote = { (void *)(uintptr_t)(teb->StackLimit - 1), 1 };
    assert(process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == -1 && errno == EFAULT);
    if (fiber_test_phase == 10) { fiber_test_phase = 11; return; }
    if (fiber_test_phase == 20) { fiber_test_phase = 21; fiber_test_exit(73); assert(0); }
    assert(fiber_test_phase == 0);
    assert(impl_FlsGetValue(fiber_test_fls) == 0 && impl_TlsGetValue(fiber_test_tls) == 0x7717);
    assert(impl_FlsSetValue(fiber_test_fls, 0xc111d) && impl_FlsSetValue(fiber_test_fls_reused, 0xc222d));
    assert(impl_TlsSetValue(fiber_test_tls, 0x7718));
    u32 mode = 0x3f80;
    __asm__ volatile("ldmxcsr %0" :: "m"(mode));
    fiber_test_phase = 1;
    assert(fiber_test_switch_abi(fiber_test_root, 0x119966aa5588, (uintptr_t)fiber_test_switch));
    __asm__ volatile("stmxcsr %0" : "=m"(mode));
    assert(mode == 0x3f80 && fiber_test_phase == 2);
    assert(impl_FlsGetValue(fiber_test_fls) == 0xc111d && impl_FlsGetValue(fiber_test_fls_reused) == 0);
    assert(teb->StackLimit == fiber_test_child_low && teb->StackBase == fiber_test_child_high);
    fiber_test_phase = 3;
    fiber_test_switch(fiber_test_root);
    assert(0 && "deleted fiber must not be resumed");
}

static u64 __attribute__((ms_abi)) fiber_test_thread(u64 returns)
{
    WinTEB *teb = beer_fiber_teb();
    const u64 low = teb->StackLimit, high = teb->StackBase, allocation = teb->DeallocationStack;
    assert(!fiber_test_is_fiber() && !fiber_test_convert_back());
    if (!returns) {
        fiber_test_fls = (u32)impl_FlsAlloc(0);
        assert(impl_FlsSetValue(fiber_test_fls, 0xf001));
    }
    fiber_test_child = fiber_test_create(0x20000, (u64)(uintptr_t)fiber_test_entry, 0x1234);
    assert(fiber_test_child && !teb->FiberData);
    fiber_test_root = fiber_test_convert(0x4321);
    assert(fiber_test_root && teb->FiberData == fiber_test_root);
    assert(*(const u64 *)(uintptr_t)teb->FiberData == 0x4321);
    assert(fiber_test_is_fiber() && !fiber_test_convert(1) && g_last_error == 1280);
    assert(teb->StackBase == high && teb->StackLimit == low);
    if (returns) {
        fiber_test_phase = (unsigned)returns * 10;
        fiber_test_switch(fiber_test_child);
        assert(0 && "returning from a fiber must end the guest thread");
    }
    assert(impl_FlsGetValue(fiber_test_fls) == 0xf001);
    fiber_test_fls_reused = (u32)impl_FlsAlloc(0);
    fiber_test_tls = (u32)impl_TlsAlloc();
    assert(impl_FlsSetValue(fiber_test_fls, 0xf001) && impl_TlsSetValue(fiber_test_tls, 0x7717));
    u32 mode = 0x5f80;
    __asm__ volatile("ldmxcsr %0" :: "m"(mode));
    assert(fiber_test_switch_abi(fiber_test_child, 0x889911775533, (uintptr_t)fiber_test_switch));
    __asm__ volatile("stmxcsr %0" : "=m"(mode));
    assert(mode == 0x5f80 && fiber_test_phase == 1);
    assert(impl_FlsGetValue(fiber_test_fls) == 0xf001 && impl_FlsGetValue(fiber_test_fls_reused) == 0);
    assert(impl_TlsGetValue(fiber_test_tls) == 0x7718);
    assert(impl_FlsFree(fiber_test_fls_reused) && impl_FlsAlloc(0) == fiber_test_fls_reused);
    assert(teb->StackLimit == low && teb->StackBase == high && teb->DeallocationStack == allocation);
    assert(teb->FiberData == fiber_test_root && teb->UniqueThread == 42);
    assert(fiber_test_child_high <= low || fiber_test_child_low >= high);
    fiber_test_phase = 2;
    fiber_test_switch(fiber_test_child);
    assert(fiber_test_phase == 3);
    assert(impl_FlsGetValue(fiber_test_fls) == 0xf001);
    fiber_test_delete(fiber_test_child);
    assert(fiber_test_convert_back() && !fiber_test_is_fiber() && !teb->FiberData);
    assert(impl_FlsGetValue(fiber_test_fls) == 0xf001);
    assert(impl_FlsFree(fiber_test_fls) && impl_FlsFree(fiber_test_fls_reused) && impl_TlsFree(fiber_test_tls));
    return 77;
}

static void native_fiber_contract_test(void)
{
    native_fls_namespace_contract_test();
    const size_t size = 1 << 20;
    void *guest = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guest != MAP_FAILED);
    u8 *saved_tramp = g_tramp;
    g_tramp = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(g_tramp != MAP_FAILED);
    const u64 host_base = g_host_call_stack_base;
    host_stack_init_thread();
    WinTEB teb = {.StackLimit = (u64)(uintptr_t)guest, .UniqueThread = 42,
                  .ArbitraryUserPointer = 0xabcdef, .ExceptionList = ~(u64)0};
    teb.Self = (u64)(uintptr_t)&teb;
    teb.StackBase = teb.StackLimit + size;
    teb.DeallocationStack = teb.StackLimit;
    u64 old_gs;
    u32 host_mxcsr;
    __asm__ volatile("stmxcsr %0" : "=m"(host_mxcsr));
    assert(!syscall(SYS_arch_prctl, ARCH_GET_GS, &old_gs));
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, &teb));
    int slot = 0;
#define FIBER_TEST_BIND(dst, name) do { \
    ImplFn fn = find_impl(name); \
    assert(fn); \
    emit_impl_thunk(slot, (u64)(uintptr_t)fn); \
    (dst) = (void *)(g_tramp + slot++ * THUNK_SZ); \
} while (0)
    FIBER_TEST_BIND(fiber_test_convert, "ConvertThreadToFiber");
    FIBER_TEST_BIND(fiber_test_create, "CreateFiber");
    FIBER_TEST_BIND(fiber_test_switch, "SwitchToFiber");
    FIBER_TEST_BIND(fiber_test_is_fiber, "IsThreadAFiber");
    FIBER_TEST_BIND(fiber_test_convert_back, "ConvertFiberToThread");
    FIBER_TEST_BIND(fiber_test_delete, "DeleteFiber");
    FIBER_TEST_BIND(fiber_test_exit, "ExitThread");
#undef FIBER_TEST_BIND
    fiber_test_phase = 0;
    assert(beer_call_thread_entry((u64)(uintptr_t)fiber_test_thread, 0, teb.StackBase) == 77);
    unsigned char resident = 0;
    assert(mincore((void *)(uintptr_t)fiber_test_child_low, 4096, &resident) == -1 && errno == ENOMEM);
    assert(beer_call_thread_entry((u64)(uintptr_t)fiber_test_thread, 1, teb.StackBase) == 0);
    assert(fiber_test_phase == 11);
    beer_fiber_thread_cleanup();
    assert(!teb.FiberData && teb.StackLimit == (u64)(uintptr_t)guest);
    assert(mincore((void *)(uintptr_t)fiber_test_child_low, 4096, &resident) == -1 && errno == ENOMEM);
    assert(beer_call_thread_entry((u64)(uintptr_t)fiber_test_thread, 2, teb.StackBase) == 73);
    assert(fiber_test_phase == 21);
    beer_fiber_thread_cleanup();
    assert(!teb.FiberData && teb.StackLimit == (u64)(uintptr_t)guest);
    assert(!syscall(SYS_arch_prctl, ARCH_SET_GS, old_gs));
    __asm__ volatile("ldmxcsr %0" :: "m"(host_mxcsr));
    g_current_guest_stack_low = g_current_guest_stack_high = 0;
    g_teb_guest_stack_limit = g_teb_guest_stack_base = 0;
    if (!host_base) {
        munmap((void *)(uintptr_t)g_host_call_stack_base, HOST_CALL_STACK_SIZE);
        g_host_call_stack_base = g_host_call_stack_top = g_host_call_stack_real_top = 0;
    }
    munmap(g_tramp, 4096);
    g_tramp = saved_tramp;
    munmap(guest, size);
}
/* Win64 fibers run on the owning pthread, using only guest stacks. The
 * import bridge finishes its host call before committing a guest switch. */
typedef struct BeerFiber {
    u64 parameter;                 /* GetFiberData dereferences FiberData. */
    struct BeerFiber *next;
    void *mapping;
    size_t mapping_size;
    u64 rsp, low, high, allocation, exception_list;
    u64 gpr[8];                    /* RBX RBP RSI RDI R12 R13 R14 R15 */
    u8 xmm[10 * 16];              /* XMM6..XMM15 */
    u32 mxcsr;
    u16 x87_control;
    BeerFlsSlot fls[BEER_FLS_SLOT_COUNT];
} BeerFiber;

typedef struct {
    u8 home_and_args[0x80];
    u8 xmm[10 * 16];
    u64 gpr[8];
} BeerFiberBridgeFrame;
_Static_assert(offsetof(BeerFiberBridgeFrame, gpr) == 0x120, "bridge GPRs");
_Static_assert(offsetof(BeerFiberBridgeFrame, xmm) == 0x80, "bridge XMMs");
_Static_assert(offsetof(WinTEB, FiberData) == 0x20, "Win64 NT_TIB.FiberData");

static __thread BeerFiber *t_fiber_list, *t_fiber_root, *t_fiber_current, *t_fiber_next;
extern void beer_fiber_entry(void);
extern void beer_fiber_exit_thread(u32 code) __attribute__((ms_abi, noreturn));

__asm__(
    ".pushsection .text.beer_fiber_entry,\"ax\",@progbits\n"
    ".globl beer_fiber_entry, beer_fiber_exit_thread\n"
    "beer_fiber_entry:\n"
    "    sub $0x28, %rsp\n" /* Win64 home space + alignment. */
    "    mov %r13, %rcx\n"
    "    call *%r12\n"
    /* Returning from a fiber entry exits the owning Windows thread. */
    "    xor %ecx, %ecx\n"
    "beer_fiber_exit_thread:\n"
    "    movb $0, %fs:beer_win32_syscall_selector@tpoff\n"
    "    movq $0, %fs:g_saved_guest_rsp@tpoff\n"
    "    mov %ecx, %eax\n"
    "    cmpq $0, %fs:t_thread_entry_host_rsp@tpoff\n"
    "    jne beer_worker_return_to_host\n"
    "    mov %fs:g_host_call_stack_top@tpoff, %rsp\n"
    "    and $-16, %rsp\n"
    "    sub $0x20, %rsp\n"
    "    call impl_ExitThread\n"
    "    ud2\n"
    ".popsection\n");

static WinTEB *beer_fiber_teb(void)
{
    WinTEB *teb;
    __asm__ volatile("mov %%gs:0x30,%0" : "=r"(teb));
    return teb;
}

static void beer_fiber_trace(const char *operation, int ok)
{
    static atomic_uint count;
    if (!getenv("BEER_FIBER_TRACE") ||
        atomic_fetch_add_explicit(&count, 1, memory_order_relaxed) >= 32)
        return;
    const int saved_errno = errno;
    fprintf(stderr, "[FIBER] %s %s tid=%u\n", operation, ok ? "ok" : "rejected",
            (unsigned)beer_fiber_teb()->UniqueThread);
    errno = saved_errno;
}

static void beer_fiber_save_bounds(BeerFiber *fiber, const WinTEB *teb)
{
    fiber->low = teb->StackLimit;
    fiber->high = teb->StackBase;
    fiber->allocation = teb->DeallocationStack;
    fiber->exception_list = teb->ExceptionList;
}

static void beer_fiber_load_bounds(const BeerFiber *fiber, WinTEB *teb)
{
    g_current_guest_stack_low = g_teb_guest_stack_limit = teb->StackLimit = fiber->low;
    g_current_guest_stack_high = g_teb_guest_stack_base = teb->StackBase = fiber->high;
    teb->DeallocationStack = fiber->allocation;
    teb->ExceptionList = fiber->exception_list;
}

static void beer_fiber_dispose(BeerFiber *fiber)
{
    if (fiber->mapping) munmap(fiber->mapping, fiber->mapping_size);
    free(fiber);
}

static void beer_fiber_thread_cleanup(void)
{
    if (t_fiber_root) {
        WinTEB *teb = beer_fiber_teb();
        if (t_fiber_current != t_fiber_root) {
            beer_fiber_load_bounds(t_fiber_root, teb);
            __asm__ volatile("ldmxcsr %0; fldcw %1" ::
                             "m"(t_fiber_root->mxcsr), "m"(t_fiber_root->x87_control));
        }
        teb->FiberData = 0;
    }
    t_fls_child = NULL;
    while (t_fiber_list) {
        BeerFiber *fiber = t_fiber_list;
        t_fiber_list = fiber->next;
        beer_fiber_dispose(fiber);
    }
    t_fiber_root = t_fiber_current = t_fiber_next = NULL;
    t_fiber_switch_pending = 0;
}

static u64 __attribute__((ms_abi)) beer_ConvertThreadToFiberEx(u64 parameter, u32 flags)
{
    if (flags & ~1u) { g_last_error = 87; return 0; }
    if (t_fiber_current) { g_last_error = 1280; return 0; } /* ERROR_ALREADY_FIBER */
    BeerFiber *fiber = calloc(1, sizeof(*fiber));
    if (!fiber) { g_last_error = 8; return 0; }
    WinTEB *teb = beer_fiber_teb();
    beer_fiber_save_bounds(fiber, teb);
    fiber->parameter = parameter;
    fiber->next = t_fiber_list;
    t_fiber_list = t_fiber_root = t_fiber_current = fiber;
    teb->FiberData = (u64)(uintptr_t)fiber;
    beer_fiber_trace("ConvertThreadToFiber", 1);
    return teb->FiberData;
}

static u64 __attribute__((ms_abi)) beer_ConvertThreadToFiber(u64 parameter)
{
    return beer_ConvertThreadToFiberEx(parameter, 0);
}

static u64 __attribute__((ms_abi)) beer_CreateFiberEx(u64 commit, u64 reserve, u32 flags,
                                                     u64 start, u64 parameter)
{
    if (!start || flags & ~1u || commit > (256ull << 20) || reserve > (256ull << 20)) {
        g_last_error = 87;
        return 0;
    }
    if (!reserve) reserve = guest_thread_stack_reserve(0);
    if (reserve < commit) reserve = commit;
    reserve = (reserve + 0xffff) & ~0xffffull;
    const size_t guard = (size_t)sysconf(_SC_PAGESIZE);
    const size_t size = guard + reserve;
    BeerFiber *fiber = calloc(1, sizeof(*fiber));
    if (!fiber) { g_last_error = 8; return 0; }
    void *stack = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    /* Fully writable demand-paged stack above a hard guard. No guard growth. */
    if (stack == MAP_FAILED || mprotect((u8 *)stack + guard, reserve, PROT_READ | PROT_WRITE)) {
        if (stack != MAP_FAILED) munmap(stack, size);
        free(fiber);
        g_last_error = 8;
        return 0;
    }
    fiber->mapping = stack;
    fiber->mapping_size = size;
    fiber->allocation = (u64)(uintptr_t)stack;
    fiber->low = fiber->allocation + guard;
    fiber->high = fiber->allocation + size;
    fiber->exception_list = ~(u64)0;
    fiber->rsp = fiber->high - 0x80;
    *(u64 *)(uintptr_t)fiber->rsp = (u64)(uintptr_t)beer_fiber_entry;
    fiber->parameter = parameter;
    fiber->gpr[4] = start;
    fiber->gpr[5] = parameter;
    fiber->mxcsr = 0x1f80;
    fiber->x87_control = 0x027f;
    fiber->next = t_fiber_list;
    t_fiber_list = fiber;
    beer_fiber_trace("CreateFiber", 1);
    return (u64)(uintptr_t)fiber;
}

static u64 __attribute__((ms_abi)) beer_CreateFiber(u64 commit, u64 start, u64 parameter)
{
    return beer_CreateFiberEx(commit, 0, 0, start, parameter);
}

static u64 __attribute__((ms_abi)) beer_IsThreadAFiber(void)
{
    return t_fiber_current != NULL;
}

static BeerFiber **beer_fiber_find(u64 handle)
{
    BeerFiber **link = &t_fiber_list;
    while (*link && (u64)(uintptr_t)*link != handle) link = &(*link)->next;
    return link;
}

static u64 __attribute__((ms_abi)) beer_ConvertFiberToThread(void)
{
    if (!t_fiber_current) { g_last_error = 1281; return 0; } /* ERROR_ALREADY_THREAD */
    if (t_fiber_current != t_fiber_root) { g_last_error = 50; return 0; }
    BeerFiber **link = beer_fiber_find((u64)(uintptr_t)t_fiber_root);
    *link = t_fiber_root->next;
    beer_fiber_teb()->FiberData = 0;
    beer_fiber_dispose(t_fiber_root);
    t_fiber_root = t_fiber_current = NULL;
    return 1;
}

static void __attribute__((ms_abi)) beer_DeleteFiber(u64 handle)
{
    BeerFiber **link = beer_fiber_find(handle);
    BeerFiber *fiber = *link;
    if (!fiber) { g_last_error = 87; return; }
    if (fiber == t_fiber_current) beer_fiber_exit_thread(0);
    if (fiber == t_fiber_root) { g_last_error = 50; return; }
    *link = fiber->next;
    beer_fiber_dispose(fiber);
}

static void beer_exit_fiber_worker(u32 code)
{
    if (t_fiber_current && t_thread_entry_host_rsp)
        beer_fiber_exit_thread(code);
}

static void __attribute__((ms_abi)) beer_SwitchToFiber(u64 handle)
{
    BeerFiber *next = *beer_fiber_find(handle);
    u64 here;
    __asm__ volatile("mov %%rsp,%0" : "=r"(here));
    if (!t_fiber_current || !next || !can_resume_guest_stack(here, g_saved_guest_rsp) ||
        g_dispatch_incoming_rsp != g_saved_guest_rsp ||
        g_host_call_stack_top != g_host_call_stack_real_top) {
        /* Do not abandon live host frames (e.g. a reentrant API callback). */
        g_last_error = 50;
        beer_fiber_trace("SwitchToFiber", 0);
        return;
    }
    if (next == t_fiber_current) return;
    beer_fiber_trace("SwitchToFiber", 1);
    t_fiber_next = next;
    t_fiber_switch_pending = 1;
}

static void __attribute__((used, noinline)) beer_fiber_commit_switch(BeerFiberBridgeFrame *frame)
{
    BeerFiber *old = t_fiber_current, *next = t_fiber_next;
    WinTEB *teb = beer_fiber_teb();
    t_fiber_switch_pending = 0;
    t_fiber_next = NULL;
    old->rsp = g_saved_guest_rsp;
    beer_fiber_save_bounds(old, teb);
    memcpy(old->xmm, frame->xmm, sizeof(old->xmm));
    memcpy(old->gpr, frame->gpr, sizeof(old->gpr));
    __asm__ volatile("stmxcsr %0; fnstcw %1" : "=m"(old->mxcsr), "=m"(old->x87_control));

    memcpy(frame->xmm, next->xmm, sizeof(next->xmm));
    memcpy(frame->gpr, next->gpr, sizeof(next->gpr));
    g_saved_guest_rsp = next->rsp;
    beer_fiber_load_bounds(next, teb);
    t_fiber_current = next;
    t_fls_child = next == t_fiber_root ? NULL : next->fls;
    teb->FiberData = (u64)(uintptr_t)next;
    __asm__ volatile("ldmxcsr %0; fldcw %1" :: "m"(next->mxcsr), "m"(next->x87_control));
}
/* Offline test of the actual include and GDK_SLOT macro, not the loader or a game.
 * Every call uses the full declared integer/pointer signature. No service probe is invoked.
 * The negative control instantiates the SAME source macro after its SSE scope ends,
 * reproducing the old no-SSE Win64 -> SysV gdk_proxy_forward boundary. */
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef u64 (__attribute__((ms_abi)) *GuestNtCall)(u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64);
typedef u64 (*ImplFn)(void);
typedef struct { const char *name; u8 *image; size_t image_size; } GuestDll;
typedef struct BeerHString BeerHString;

/* Compile-only declarations for unrelated loader/services code, GC-linked away.
 * Missing definitions intentionally prevent accidentally using those paths. */
extern u64 g_dispatch_incoming_return, g_saved_guest_rsp;
extern unsigned g_nstubs;
extern char *g_snames[];
extern u8 *g_tramp;
#define MAX_STUBS 1
#define THUNK_SZ 1
extern void emit_impl_thunk(unsigned, u64);
extern const GuestDll *guest_dll_from_handle(u64);
extern void beer_xbox_signin_provider(const u8 *, u64);
extern int xbox_signin_enabled(void);
extern u64 impl_CreateEventW(u64, u64, u64, u64);
extern u64 impl_WindowsCreateString(const u16 *, u32, BeerHString **);
extern u64 impl_WindowsGetStringRawBuffer(const BeerHString *, u32 *);
extern u64 impl_CoTaskMemAlloc(u64);
static int beer_xnet_provide(const u8 *p, const u8 *i, u64 *a, u64 *h, u64 c, u64 s)
{ (void)p; (void)i; (void)a; (void)h; (void)c; (void)s; abort(); }
static int xnet_enabled(void) { abort(); }

/* A legal SysV callee: all ten XMM registers are caller-saved in this ABI.
 * Explicit clobbers tell GCC the truth; unlike a broken Win64 callee this is
 * a legitimate adversarial host helper. It runs AFTER real vfprintf. */
static unsigned helper_calls, string_reads;
__attribute__((noinline, target("sse2")))
static void sysv_clobber(void)
{
    ++helper_calls;
    __asm__ volatile(
        "pxor %%xmm6, %%xmm6\n\tpxor %%xmm7, %%xmm7\n\t"
        "pxor %%xmm8, %%xmm8\n\tpxor %%xmm9, %%xmm9\n\t"
        "pxor %%xmm10, %%xmm10\n\tpxor %%xmm11, %%xmm11\n\t"
        "pxor %%xmm12, %%xmm12\n\tpxor %%xmm13, %%xmm13\n\t"
        "pxor %%xmm14, %%xmm14\n\tpxor %%xmm15, %%xmm15"
        ::: "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}
__attribute__((noinline, target("sse2"), format(printf, 2, 3)))
static int diagnostic_fprintf(FILE *stream, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    int n = vfprintf(stream, format, ap);
    va_end(ap);
    sysv_clobber();
    return n;
}
static void xbox_read_string(u64 address, char *out, size_t cap)
{
    ++string_reads;
    snprintf(out, cap, "%s", (const char *)(uintptr_t)address);
}
__attribute__((noinline))
static u64 call_guest_nested(GuestNtCall fn, u64 a, u64 b, u64 c, u64 d, u64 e,
                            u64 f, u64 g, u64 h, u64 i, u64 j, u64 k)
{ return fn(a, b, c, d, e, f, g, h, i, j, k); }

/* The fixture varies flags between cases; production's forced beer_env.h
 * caches startup values per call site. Use libc getenv only in this offline TU. */
static unsigned metadata_reads;
static u64 allowed_reads[3];
static size_t allowed_sizes[3];
__attribute__((noinline, target("sse2")))
static ssize_t diagnostic_readv(pid_t pid, const struct iovec *local, unsigned long lc,
                                const struct iovec *remote, unsigned long rc, unsigned long flags)
{
    assert(pid == getpid() && lc == 1 && rc == 1 && !flags);
    int allowed = 0;
    for (unsigned n = 0; n < 3; ++n)
        if ((u64)(uintptr_t)remote->iov_base == allowed_reads[n] && remote->iov_len == allowed_sizes[n]) allowed = 1;
    assert(allowed); /* No request strings or pointed-to credential bytes may ever be copied. */
    ++metadata_reads;
    ssize_t got = process_vm_readv(pid, local, lc, remote, rc, flags);
    sysv_clobber();
    return got;
}
#undef getenv
#define fprintf diagnostic_fprintf
#define process_vm_readv diagnostic_readv
#include "../platform/win32_gdk_trace.inc"
#undef process_vm_readv
#undef fprintf

/* This must stay outside the source's target("sse2") push/pop scope. With the
 * loader no-SSE flags it is the old direct GDK_SLOT -> SysV forward path. */
#define gdk_slot_7 gdk_negative_slot_7
GDK_SLOT(7)
#undef gdk_slot_7

/* SysV fixture caller seeds full 128-bit XMM6-15, makes a genuine Win64 call
 * (32-byte home space + 8 stack args), and captures registers immediately on
 * return. No C/libc code can intervene between the call and the capture. */
extern u64 sentinel_call(GdkFn fn, void *self, const u64 *args, u8 *observed, const u8 *seed);
__asm__(
    ".text\n.type sentinel_call,@function\nsentinel_call:\n"
    "push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
    "mov %rdi,%r12\nmov %rsi,%r13\nmov %rdx,%r14\nmov %rcx,%r15\nmov %r8,%rbp\n"
    "sub $104,%rsp\n"
    "mov 24(%r14),%rax\nmov %rax,32(%rsp)\n"
    "mov 32(%r14),%rax\nmov %rax,40(%rsp)\n"
    "mov 40(%r14),%rax\nmov %rax,48(%rsp)\n"
    "mov 48(%r14),%rax\nmov %rax,56(%rsp)\n"
    "mov 56(%r14),%rax\nmov %rax,64(%rsp)\n"
    "mov 64(%r14),%rax\nmov %rax,72(%rsp)\n"
    "mov 72(%r14),%rax\nmov %rax,80(%rsp)\n"
    "mov 80(%r14),%rax\nmov %rax,88(%rsp)\n"
    "movdqu 0(%rbp),%xmm6\nmovdqu 16(%rbp),%xmm7\n"
    "movdqu 32(%rbp),%xmm8\nmovdqu 48(%rbp),%xmm9\n"
    "movdqu 64(%rbp),%xmm10\nmovdqu 80(%rbp),%xmm11\n"
    "movdqu 96(%rbp),%xmm12\nmovdqu 112(%rbp),%xmm13\n"
    "movdqu 128(%rbp),%xmm14\nmovdqu 144(%rbp),%xmm15\n"
    "mov %r13,%rcx\nmov 0(%r14),%rdx\nmov 8(%r14),%r8\nmov 16(%r14),%r9\ncall *%r12\n"
    "mov %rax,%rbx\n"
    "movdqu %xmm6,0(%r15)\nmovdqu %xmm7,16(%r15)\n"
    "movdqu %xmm8,32(%r15)\nmovdqu %xmm9,48(%r15)\n"
    "movdqu %xmm10,64(%r15)\nmovdqu %xmm11,80(%r15)\n"
    "movdqu %xmm12,96(%r15)\nmovdqu %xmm13,112(%r15)\n"
    "movdqu %xmm14,128(%r15)\nmovdqu %xmm15,144(%r15)\n"
    "mov %rbx,%rax\nadd $104,%rsp\npop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n"
    ".size sentinel_call,.-sentinel_call\n"
);

static u64 expected_args[11], expected_result;
static void *expected_self;
static unsigned method_calls, method_errors;
__attribute__((noinline, ms_abi, target("sse2")))
static u64 real_method(u64 self, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f,
                       u64 g, u64 h, u64 i, u64 j, u64 k)
{
    const u64 actual[] = { a, b, c, d, e, f, g, h, i, j, k };
    ++method_calls;
    if ((void *)(uintptr_t)self != expected_self || memcmp(actual, expected_args, sizeof(actual))) ++method_errors;
    *(u64 *)(uintptr_t)b = UINT64_C(0x1122334455667788);
    sysv_clobber();                  /* real Win64 callee must also preserve the sentinels */
    return expected_result;
}
__attribute__((noinline, ms_abi, target("sse2")))
static u64 real_init(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h, u64 i, u64 j, u64 k)
{
    if (a != expected_args[0] || b != expected_args[1] || c != expected_args[2] || d != expected_args[3]
        || e || f || g || h || i || j || k) ++method_errors;
    *(u64 *)(uintptr_t)b = UINT64_C(0x1122334455667788);
    sysv_clobber();
    return expected_result;
}

static u8 seeds[160], observed[160];
static unsigned changed_mask(void)
{
    unsigned mask = 0;
    for (unsigned r = 0; r < 10; ++r)
        if (memcmp(seeds + 16*r, observed + 16*r, 16)) mask |= 1u << r;
    return mask;
}
static unsigned invoke(GdkFn fn, void *self, u64 *out)
{
    *out = 0;
    memset(observed, 0, sizeof(observed));
    assert(sentinel_call(fn, self, expected_args, observed, seeds) == expected_result);
    assert(*out == UINT64_C(0x1122334455667788));
    assert(!method_errors);
    return changed_mask();
}
static char *capture_end(FILE *capture, int saved)
{
    assert(!fflush(stderr));
    assert(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    close(saved);
    assert(!fseek(capture, 0, SEEK_END));
    long size = ftell(capture);
    assert(size >= 0);
    rewind(capture);
    char *log = calloc((size_t)size + 1, 1);
    assert(log && fread(log, 1, (size_t)size, capture) == (size_t)size);
    fclose(capture);
    return log;
}

static void test_iid_filter(void)
{
    static const char iid[] = "073b7dcb-1fcf-4030-94be-e3c9eb623428";
    static const char other[] = "390f4bd8-3660-409e-8faf-dacdb440a0ee";
    assert(!unsetenv("BEER_GDK_TRACE_IID_FILTER"));
    assert(gdk_trace_iid_matches(iid) && gdk_trace_iid_matches(other));
    assert(!setenv("BEER_GDK_TRACE_IID_FILTER", "", 1));
    assert(!gdk_trace_iid_matches(iid));
    assert(!setenv("BEER_GDK_TRACE_IID_FILTER",
                  ",390F4BD8-3660-409E-8FAF-DACDB440A0EE,073B7DCB-1FCF-4030-94BE-E3C9EB623428,", 1));
    assert(gdk_trace_iid_matches(iid) && gdk_trace_iid_matches(other));
    assert(!gdk_trace_iid_matches("073b7dcb-0000-0000-0000-000000000000"));
    assert(!gdk_trace_iid_matches("073b7dcb") && !gdk_trace_iid_matches(NULL));
    static const char *const nonmatches[] = {
        "073b7dcb", "073b7dcb-1fcf-4030-94be-e3c9eb623428x",
        "x073b7dcb-1fcf-4030-94be-e3c9eb623428", " 073b7dcb-1fcf-4030-94be-e3c9eb623428",
        "073b7dcb-1fcf-4030-94be-e3c9eb623428 ", "073b7dcb-1fcf-4030-94be-e3c9eb623429"
    };
    for (size_t n = 0; n < sizeof(nonmatches) / sizeof(*nonmatches); ++n) {
        assert(!setenv("BEER_GDK_TRACE_IID_FILTER", nonmatches[n], 1));
        assert(!gdk_trace_iid_matches(iid));
    }
    assert(!unsetenv("BEER_GDK_TRACE_IID_FILTER"));
}

static void test_async_names(GdkProxy *proxy, u64 *output, int results)
{
    static const char *const identities[] = {
        "XUserGetTokenAndSignatureAsync", "XUserAddAsync", "ARBITRARY_SECRET_DO_NOT_PRINT",
        "XUserAddAsync_SECRET_SUFFIX", "xuseraddasync", "XUserGetTokenAndSignatureSilentlyAsync", ""
    };
    assert(!setenv("BEER_GDK_TRACE_ASYNC_NAMES", "1", 1));
    for (size_t n = 0; n < sizeof(identities) / sizeof(*identities); ++n) {
        expected_args[3] = (u64)(uintptr_t)identities[n];
        expected_result = n & 1 ? 0x80004005u : 0x12345678u;
        unsigned reads = string_reads;
        FILE *capture = tmpfile();
        assert(capture && !fflush(stderr));
        int saved = dup(STDERR_FILENO);
        assert(saved >= 0 && dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
        assert(invoke((GdkFn)(uintptr_t)proxy->vtbl[7], proxy, output) == 0);
        char *log = capture_end(capture, saved);
        char expected[256];
        snprintf(expected, sizeof(expected), "[GDK] XAsyncBegin(async %llx, %s) -> 0x%x\n",
                 (unsigned long long)expected_args[0], n < 2 ? identities[n] : "other", (u32)expected_result);
        assert(!strcmp(log, expected) && string_reads == reads + 1);
        free(log);                       /* exact entire-line check excludes every other argument/request field */
    }

    /* Explicit opt-in is necessary but not sufficient: wrong slot or even a
     * matching IID prefix must not read a PROT_NONE identity. Also test flag != 1. */
    long page_size = sysconf(_SC_PAGESIZE);
    assert(page_size > 0);
    void *unreadable = mmap(NULL, (size_t)page_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(unreadable != MAP_FAILED);
    expected_args[3] = (u64)(uintptr_t)unreadable;
    unsigned reads = string_reads;
    FILE *capture = tmpfile();
    assert(capture && !fflush(stderr));
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
    assert(invoke((GdkFn)(uintptr_t)proxy->vtbl[6], proxy, output) == 0);
    char iid[40];
    snprintf(iid, sizeof(iid), "%s", proxy->iid);
    snprintf(proxy->iid, sizeof(proxy->iid), "073b7dcb-0000-0000-0000-000000000000");
    assert(invoke((GdkFn)(uintptr_t)proxy->vtbl[7], proxy, output) == 0);
    snprintf(proxy->iid, sizeof(proxy->iid), "%s", iid);
    assert(!setenv("BEER_GDK_TRACE_ASYNC_NAMES", "0", 1));
    assert(invoke((GdkFn)(uintptr_t)proxy->vtbl[7], proxy, output) == 0);
    assert(!setenv("BEER_GDK_TRACE_ASYNC_NAMES", "true", 1));
    assert(invoke((GdkFn)(uintptr_t)proxy->vtbl[7], proxy, output) == 0);
    assert(!unsetenv("BEER_GDK_TRACE_ASYNC_NAMES"));
    assert(invoke((GdkFn)(uintptr_t)proxy->vtbl[7], proxy, output) == 0);
    char *log = capture_end(capture, saved);
    assert(string_reads == reads && !strstr(log, "XAsyncBegin"));
    free(log);
    assert(!munmap(unreadable, (size_t)page_size));
    printf("PASS %s: exact IID filter and opt-in async-name allowlist; secrets excluded; slot/IID/flag read gates verified\n",
           results ? "results" : "legacy");
}

static unsigned token_slot;
static int token_publish;
static GdkTokenMetadata token_published;
static u64 token_published_used;
__attribute__((noinline, ms_abi, target("sse2")))
static u64 real_token_method(u64 self, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f,
                             u64 g, u64 h, u64 i, u64 j, u64 k)
{
    const u64 actual[] = { a, b, c, d, e, f, g, h, i, j, k };
    ++method_calls;
    if ((void *)(uintptr_t)self != expected_self || memcmp(actual, expected_args, sizeof(actual))) ++method_errors;
    if (token_publish && expected_result == 0) {
        if (token_slot == 24) *(u64 *)(uintptr_t)b = 91;
        if (token_slot == 25) {
            memcpy((void *)(uintptr_t)c, &token_published, sizeof(token_published));
            *(u64 *)(uintptr_t)d = c;
            if (e) *(u64 *)(uintptr_t)e = token_published_used;
        }
    }
    sysv_clobber();
    return expected_result; /* Only the mock method may change outputs; diagnostics must not. */
}

static char *token_invoke(GdkProxy *proxy, unsigned expected_reads)
{
    unsigned before = metadata_reads, calls = method_calls, strings = string_reads;
    FILE *capture = tmpfile();
    assert(capture && !fflush(stderr));
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
    memset(observed, 0, sizeof(observed));
    assert(sentinel_call((GdkFn)(uintptr_t)proxy->vtbl[token_slot], proxy, expected_args, observed, seeds) == expected_result);
    assert(!changed_mask() && !method_errors && method_calls == calls + 1);
    assert(metadata_reads == before + expected_reads && string_reads == strings);
    return capture_end(capture, saved);
}

static void test_token_results(void)
{
    const size_t image_size = 0x31c000;
    u8 *image = mmap(NULL, image_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(image != MAP_FAILED);
    const unsigned rvas[] = { 0xefc40, 0xf0020, 0xeffd0 };
    u64 *vtbl = (u64 *)(image + 0x31b780);
    for (unsigned n = 0; n < 3; ++n) {
        /* Real Win64 jump thunks at precisely the verified native method RVAs.
         * The actual proxy gate is used, not mocked or bypassed. */
        const u8 jump[] = { 0x48, 0xb8, 0,0,0,0,0,0,0,0, 0xff, 0xe0 };
        memcpy(image + rvas[n], jump, sizeof(jump));
        u64 target = (u64)(uintptr_t)real_token_method;
        memcpy(image + rvas[n] + 2, &target, sizeof(target));
        vtbl[23 + n] = (u64)(uintptr_t)(image + rvas[n]);
    }
    const long page = sysconf(_SC_PAGESIZE);
    assert(page > 0);
    assert(!mprotect(image + (0xef000 / page) * page, (size_t)page * 2, PROT_READ | PROT_EXEC));
    struct { const u64 *vtbl; } real = { vtbl };
    expected_self = &real;
    g_gdk_token_native_base = (u64)(uintptr_t)image;
    GdkProxy *proxy = (GdkProxy *)(uintptr_t)gdk_proxy_wrap((u64)(uintptr_t)&real,
                                                           "5131d685-4394-4ee6-8c18-bfb5d4aef1ff");
    assert(proxy->real == (u64)(uintptr_t)&real);
    proxy->calls[24] = proxy->calls[25] = 2; /* Exact token-line checks after generic success limit. */
    assert(!setenv("BEER_GDK_TOKEN_RESULT_TRACE", "1", 1));
    u8 *guard = mmap(NULL, (size_t)page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED && !mprotect(guard + page, (size_t)page, PROT_NONE));
    u64 inaccessible = (u64)(uintptr_t)(guard + page);
    /* Async mapping: i, NOT a, is the correlation. All request pointers are guard pages. */
    for (unsigned n = 0; n < 11; ++n) expected_args[n] = inaccessible;
    expected_args[0] = 0x111;
    expected_args[1] = 0xffffffff;
    expected_args[4] = 2;
    expected_args[6] = 17;
    expected_args[8] = 0xabc;
    expected_result = 0;
    token_slot = 23;
    for (unsigned n = 0; n < 4; ++n) { /* independent of generic limit=2, including legacy mode */
        char *log = token_invoke(proxy, 0);
        char expected[512];
        snprintf(expected, sizeof(expected), "[GDK TOKEN] Async(async abc) -> 0x0 user_present=1 method_present=1 url_present=1 "
                 "headerCount=2 headers_present=1 bodySize=17 body_present=1\n");
        if (n < 2) snprintf(expected + strlen(expected), sizeof(expected) - strlen(expected),
                            "[GDK] obj%u(%s) slot 23 -> 0x0\n", proxy->id, proxy->iid);
        assert(!strcmp(log, expected)); /* Generic result lines retained, but no legacy raw arguments. */
        free(log);
    }
    u64 size = 0;
    token_slot = 24;
    expected_args[0] = 0xabc;
    expected_args[1] = (u64)(uintptr_t)&size;
    allowed_reads[0] = expected_args[1]; allowed_sizes[0] = 8;
    token_publish = 1;
    char *log = token_invoke(proxy, 1);
    assert(!strcmp(log, "[GDK TOKEN] ResultSize(async abc) -> 0x0 size_present=1 size_read=1 size=91\n") && size == 91);
    token_publish = 0;
    free(log);
    expected_args[1] = (u64)(uintptr_t)(guard + page - 4);
    allowed_reads[0] = expected_args[1];
    log = token_invoke(proxy, 1);
    assert(strstr(log, "size_read=0 size=0")); free(log); /* Partial scalar copy, not just wholly unreadable. */
    expected_args[1] = inaccessible;
    allowed_reads[0] = inaccessible;
    log = token_invoke(proxy, 1);
    assert(strstr(log, "size_read=0 size=0")); free(log);
    expected_args[1] = 0;
    log = token_invoke(proxy, 0); assert(strstr(log, "size_present=0")); free(log);

    u8 buffer[2571], original[2571];
    memset(buffer, 0xa7, sizeof(buffer)); /* Synthetic secret bytes; never permitted as a read range. */
    GdkTokenMetadata data = { 7, 9, (u64)(uintptr_t)(buffer + 32), (u64)(uintptr_t)(buffer + 48) };
    memcpy(buffer, &data, sizeof(data)); memcpy(original, buffer, sizeof(buffer));
    u64 returned = (u64)(uintptr_t)buffer, used = 57;
    token_slot = 25;
    expected_args[1] = 96; expected_args[2] = returned;
    expected_args[3] = (u64)(uintptr_t)&returned; expected_args[4] = (u64)(uintptr_t)&used;
    allowed_reads[0] = expected_args[3]; allowed_sizes[0] = 8;
    allowed_reads[1] = expected_args[4]; allowed_sizes[1] = 8;
    allowed_reads[2] = expected_args[2]; allowed_sizes[2] = 32;
    token_published = data; token_published_used = used;
    returned = used = 0; memset(buffer, 0, 32); token_publish = 1;
    log = token_invoke(proxy, 3);
    token_publish = 0;
    assert(!strcmp(log, "[GDK TOKEN] Result(async abc) -> 0x0 bufferSize=96 buffer_present=1 data_out_present=1 "
                       "used_out_present=1 used_read=1 bufferUsed=57 bounds_source=bufferUsed availableBytes=57 "
                       "metadata_read=1 metadata_valid=1 tokenSize=7 signatureSize=9 "
                       "token_present=1 signature_present=1\n"));
    assert(!memcmp(buffer, original, sizeof(buffer)) && returned == (u64)(uintptr_t)buffer && used == 57);
    free(log);
    /* Optional used output: successful post-call metadata uses capacity, never fabricated bufferUsed. */
    expected_args[4] = 0;
    const u64 capacities[] = { 2484, 2571 };
    for (unsigned n = 0; n < sizeof(capacities) / sizeof(*capacities); ++n) {
        expected_args[1] = capacities[n];
        returned = 0; memset(buffer, 0, 32); token_publish = 1;
        log = token_invoke(proxy, 2); token_publish = 0;
        char expected[512];
        snprintf(expected, sizeof(expected), "[GDK TOKEN] Result(async abc) -> 0x0 bufferSize=%llu buffer_present=1 "
                 "data_out_present=1 used_out_present=0 used_read=0 bufferUsed=unavailable bounds_source=capacity "
                 "availableBytes=%llu metadata_read=1 metadata_valid=1 tokenSize=7 signatureSize=9 "
                 "token_present=1 signature_present=1\n", (unsigned long long)capacities[n],
                 (unsigned long long)capacities[n]);
        assert(!strcmp(log, expected) && !memcmp(buffer, original, sizeof(buffer))
               && returned == (u64)(uintptr_t)buffer && used == 57);
        free(log);
    }
    expected_args[1] = 96;
    expected_args[4] = (u64)(uintptr_t)&used;
    /* Required null result outputs and inaccessible output-pointer storage never reach the header. */
    for (unsigned n = 2; n <= 3; ++n) {
        u64 saved_arg = expected_args[n]; expected_args[n] = 0;
        log = token_invoke(proxy, 0); assert(strstr(log, "metadata_read=0")); free(log);
        expected_args[n] = saved_arg;
    }
    for (unsigned n = 3; n <= 4; ++n) {
        u64 saved_arg = expected_args[n], saved_read = allowed_reads[n - 3];
        expected_args[n] = allowed_reads[n - 3] = inaccessible;
        log = token_invoke(proxy, n == 3 ? 1 : 2);
        assert(strstr(log, "metadata_read=0") && strstr(log, "bounds_source=none availableBytes=0")); free(log);
        expected_args[n] = saved_arg; allowed_reads[n - 3] = saved_read;
    }
    /* Malformed sizes/pointers are never followed or published as decoded metadata. */
    const GdkTokenMetadata bad[] = {
        { UINT64_MAX, 9, data.token, data.signature }, { 7, 9, inaccessible, data.signature },
        { 7, 9, 0, data.signature }, { 7, 9, data.token, (u64)(uintptr_t)(buffer + 56) },
        { 7, 9, (u64)(uintptr_t)(buffer + 95), data.signature }
    };
    for (unsigned n = 0; n < sizeof(bad) / sizeof(*bad); ++n) {
        memcpy(buffer, &bad[n], 32); memcpy(original, buffer, sizeof(buffer));
        log = token_invoke(proxy, 3);
        assert(strstr(log, "metadata_read=1 metadata_valid=0 tokenSize=0 signatureSize=0"));
        assert(!memcmp(buffer, original, sizeof(buffer))); free(log);
    }
    data = (GdkTokenMetadata){0, 0, 0, 0}; memcpy(buffer, &data, 32);
    log = token_invoke(proxy, 3);
    assert(strstr(log, "metadata_valid=1 tokenSize=0 signatureSize=0 token_present=0 signature_present=0")); free(log);
    strcpy(proxy->iid, "5131D685-4394-4EE6-8C18-BFB5D4AEF1FF");
    log = token_invoke(proxy, 3); assert(strstr(log, "metadata_valid=1")); free(log);
    strcpy(proxy->iid, "5131d685-4394-4ee6-8c18-bfb5d4aef1ff");
    returned++;
    log = token_invoke(proxy, 1); assert(strstr(log, "metadata_read=0")); free(log); returned--;
    used = 97;
    log = token_invoke(proxy, 2); assert(strstr(log, "metadata_read=0")); free(log);
    used = 31;
    log = token_invoke(proxy, 2); assert(strstr(log, "metadata_read=0")); free(log); used = 57;
    expected_args[1] = 31;
    log = token_invoke(proxy, 0); assert(strstr(log, "metadata_read=0")); free(log);
    expected_args[1] = 96;
    expected_args[2] = returned = (u64)(uintptr_t)(guard + page - 16);
    allowed_reads[2] = returned; /* 32-byte header crosses guard: short copy must not be decoded. */
    log = token_invoke(proxy, 3); assert(strstr(log, "metadata_read=0 metadata_valid=0")); free(log);
    expected_args[2] = returned = inaccessible; allowed_reads[2] = returned;
    log = token_invoke(proxy, 3); assert(strstr(log, "metadata_read=0")); free(log);
    expected_args[2] = UINT64_MAX - 8; expected_args[1] = 96;
    log = token_invoke(proxy, 0); assert(strstr(log, "metadata_read=0")); free(log);

    /* The NULL-used path retains all required pointer, capacity and metadata range checks. */
    expected_args[4] = 0;
    expected_args[2] = returned = (u64)(uintptr_t)buffer; allowed_reads[2] = returned;
    memcpy(buffer, &token_published, 32);
    const GdkTokenMetadata bad_capacity[] = {
        { UINT64_MAX, 9, token_published.token, token_published.signature },
        { 7, 9, inaccessible, token_published.signature },
        { 7, 9, 0, token_published.signature },
        { 7, 9, returned - 1, token_published.signature },
        { 7, 9, returned + 90, token_published.signature },
        { 7, 9, token_published.token, returned + 96 },
        { 7, 9, token_published.token, UINT64_MAX - 4 }
    };
    for (unsigned n = 0; n < sizeof(bad_capacity) / sizeof(*bad_capacity); ++n) {
        memcpy(buffer, &bad_capacity[n], 32); memcpy(original, buffer, sizeof(buffer));
        log = token_invoke(proxy, 2);
        assert(strstr(log, "bufferUsed=unavailable bounds_source=capacity availableBytes=96")
               && strstr(log, "metadata_read=1 metadata_valid=0 tokenSize=0 signatureSize=0"));
        assert(!memcmp(buffer, original, sizeof(buffer)) && used == 57); free(log);
    }
    memcpy(buffer, &token_published, 32);
    for (unsigned n = 0; n < 10; ++n) {
        unsigned reads = 0;
        if (n == 0) expected_args[2] = 0;
        if (n == 1) expected_args[3] = 0;
        if (n == 2) expected_args[1] = 31;
        if (n == 3) expected_args[2] = UINT64_MAX - 8;
        if (n == 4) { returned++; reads = 1; }
        if (n == 5 || n == 6) {
            expected_args[3] = allowed_reads[0] = n == 5 ? inaccessible : inaccessible - 4;
            reads = 1; /* Unreadable / partial Data** scalar. */
        }
        if (n == 7) expected_args[3] = UINT64_MAX - 4; /* Scalar address overflow: no syscall. */
        if (n == 8 || n == 9) {
            expected_args[2] = returned = allowed_reads[2] = n == 8 ? inaccessible : inaccessible - 16;
            reads = 2; /* Unreadable / partial metadata header, never token payload. */
        }
        log = token_invoke(proxy, reads);
        assert(strstr(log, "used_out_present=0 used_read=0 bufferUsed=unavailable")
               && strstr(log, "metadata_read=0 metadata_valid=0")); free(log);
        expected_args[1] = 96;
        expected_args[2] = returned = allowed_reads[2] = (u64)(uintptr_t)buffer;
        expected_args[3] = allowed_reads[0] = (u64)(uintptr_t)&returned;
    }

    /* Failures and nonzero / non-HRESULT-looking success never touch any outputs. */
    const u64 statuses[] = { 0x80004005, 1, UINT64_C(0x100000000), UINT64_MAX };
    for (token_slot = 24; token_slot <= 25; ++token_slot) {
        for (unsigned n = 0; n < sizeof(statuses) / sizeof(*statuses); ++n) {
            expected_result = statuses[n];
            expected_args[1] = token_slot == 24 ? inaccessible : 96;
            expected_args[2] = expected_args[3] = inaccessible;
            for (unsigned optional = 0; optional < 2; ++optional) {
                expected_args[4] = optional ? 0 : inaccessible;
                log = token_invoke(proxy, 0); assert(strstr(log, "[GDK TOKEN]")); free(log);
            }
        }
    }
    expected_result = 0; token_slot = 25;
    /* Full IID, all three method addresses, vtable address, module anchor and flag gates.
     * Force generic results-only here so unknown-interface logs cannot expose legacy args. */
    const char *old_results = getenv("BEER_GDK_TRACE_RESULTS_ONLY");
    int legacy = old_results && !strcmp(old_results, "0");
    assert(!setenv("BEER_GDK_TRACE_RESULTS_ONLY", "1", 1));
    const char *const aliases[] = {
        "5131d685-4394-4ee6-8c18-bfb5d4aef1ff", "01acd177-91f9-4763-a38e-ccbb55ce32e0",
        "01ACD177-91F9-4763-A38E-CCBB55CE32E0"
    };
    for (unsigned alias = 0; alias < sizeof(aliases) / sizeof(*aliases); ++alias) {
        strcpy(proxy->iid, aliases[alias]);
        for (unsigned slot = 23; slot <= 25; ++slot) assert(gdk_token_trace_matches(proxy, slot, vtbl));
        assert(!gdk_token_trace_matches(proxy, 22, vtbl) && !gdk_token_trace_matches(proxy, 26, vtbl));
        expected_args[1] = 96;
        expected_args[2] = returned = allowed_reads[2] = (u64)(uintptr_t)buffer;
        expected_args[3] = allowed_reads[0] = (u64)(uintptr_t)&returned;
        expected_args[4] = 0;
        log = token_invoke(proxy, 2);
        assert(strstr(log, "bounds_source=capacity availableBytes=96 metadata_read=1 metadata_valid=1")); free(log);
        for (unsigned n = 0; n < 11; ++n) {
            u64 saved_base = g_gdk_token_native_base, saved_entry = vtbl[23];
            u64 other_vtbl[26]; memcpy(other_vtbl, vtbl, sizeof(other_vtbl));
            if (n == 0) strcpy(proxy->iid, "5131d685-0000-0000-0000-000000000000");
            if (n == 1) vtbl[23]++;
            if (n == 2) vtbl[24]++;
            if (n == 3) vtbl[25] = (u64)(uintptr_t)real_token_method;
            if (n == 4) real.vtbl = other_vtbl;
            if (n == 5) g_gdk_token_native_base = 0;
            if (n == 6) assert(!setenv("BEER_GDK_TOKEN_RESULT_TRACE", "0", 1));
            if (n == 7) assert(!setenv("BEER_GDK_TOKEN_RESULT_TRACE", "true", 1));
            if (n == 8) assert(!unsetenv("BEER_GDK_TOKEN_RESULT_TRACE"));
            if (n == 9) strcpy(proxy->iid, "01acd177-0000-0000-0000-000000000000");
            if (n == 10) strcpy(proxy->iid, "073b7dcb-1fcf-4030-94be-e3c9eb623428");
            log = token_invoke(proxy, 0); assert(!strstr(log, "[GDK TOKEN]")); free(log);
            strcpy(proxy->iid, aliases[alias]);
            vtbl[23] = saved_entry; vtbl[24] = (u64)(uintptr_t)(image + rvas[1]);
            vtbl[25] = (u64)(uintptr_t)(image + rvas[2]); real.vtbl = vtbl;
            g_gdk_token_native_base = saved_base;
            assert(!setenv("BEER_GDK_TOKEN_RESULT_TRACE", "1", 1));
        }
    }
    assert(!setenv("BEER_GDK_TRACE_RESULTS_ONLY", legacy ? "0" : "1", 1));
    assert(!unsetenv("BEER_GDK_TOKEN_RESULT_TRACE")); g_gdk_token_native_base = 0;
    assert(!munmap(guard, (size_t)page * 2) && !munmap(image, image_size));
    puts("PASS token: actual slots 23/24/25 ABI, exact native-layout/IID/flag gates, metadata-only reads, guard pages, outputs unchanged");
}

int main(int argc, char **argv)
{
    assert(argc == 2 && (!strcmp(argv[1], "results") || !strcmp(argv[1], "legacy")));
    const int results = !strcmp(argv[1], "results");
    test_iid_filter();
    assert(!unsetenv("BEER_GDK_TOKEN_RESULT_TRACE"));
    assert(!unsetenv("BEER_GDK_TRACE_ASYNC_NAMES"));
    /* Set before the first lookup: production beer_env caches each call site. */
    assert(!setenv("BEER_GDK_TRACE", "1", 1));
    assert(!setenv("BEER_GDK_TRACE_RESULTS_ONLY", results ? "1" : "0", 1));
    assert(!setenv("BEER_GDK_TRACE_LIMIT", "2", 1));
    for (unsigned n = 0; n < sizeof(seeds); ++n) seeds[n] = (u8)(n + 1);
    u64 output, real_vtbl[GDK_PROXY_SLOTS];
    struct { const u64 *vtbl; } real = { real_vtbl };
    for (unsigned n = 0; n < GDK_PROXY_SLOTS; ++n) real_vtbl[n] = (u64)(uintptr_t)real_method;
    expected_self = &real;
    for (unsigned n = 0; n < 11; ++n) expected_args[n] = UINT64_C(0xfeed123400000001) + n;
    expected_args[1] = (u64)(uintptr_t)&output;
    static const char identity[] = "SYNTHETIC_IDENTITY_MUST_NOT_LEAK";
    expected_args[3] = (u64)(uintptr_t)identity;
    expected_result = UINT64_C(0x12345678);
    gdk_proxy_vtbl_init();
    GdkProxy *proxy = (GdkProxy *)(uintptr_t)gdk_proxy_wrap((u64)(uintptr_t)&real,
                                                          "073b7dcb-1fcf-4030-94be-e3c9eb623428");
    assert(proxy && proxy->real == (u64)(uintptr_t)&real);
    assert(gdk_proxy_wrap(proxy->real, proxy->iid) == (u64)(uintptr_t)proxy);
    /* Excluded interfaces stay native even if this real pointer already has a proxy. */
    u32 proxies_before = atomic_load(&g_gdk_proxy_count);
    assert(!setenv("BEER_GDK_TRACE_IID_FILTER", "390f4bd8-3660-409e-8faf-dacdb440a0ee", 1));
    assert(gdk_proxy_wrap(proxy->real, proxy->iid) == proxy->real);
    assert(atomic_load(&g_gdk_proxy_count) == proxies_before);
    assert(!setenv("BEER_GDK_TRACE_IID_FILTER", "073B7DCB-1FCF-4030-94BE-E3C9EB623428", 1));
    assert(gdk_proxy_wrap(proxy->real, proxy->iid) == (u64)(uintptr_t)proxy);
    assert(!unsetenv("BEER_GDK_TRACE_IID_FILTER"));

    FILE *capture = tmpfile();
    assert(capture && !fflush(stderr));
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
    assert(invoke(real_method, &real, &output) == 0);  /* isolate legitimate real method */
    unsigned negative = invoke((GdkFn)(uintptr_t)gdk_negative_slot_7, proxy, &output);
    assert(negative == 0x3ff);                        /* must actually reproduce all ten clobbers */
    memset(proxy->calls, 0, sizeof(proxy->calls));
    unsigned helpers_before = helper_calls;
    for (unsigned slot = 0; slot < GDK_PROXY_SLOTS; ++slot)
        assert(invoke((GdkFn)(uintptr_t)proxy->vtbl[slot], proxy, &output) == 0);
    assert(helper_calls >= helpers_before + 2 * GDK_PROXY_SLOTS);
    /* Limit suppresses the third success, but never an HRESULT failure. */
    GdkFn slot7 = (GdkFn)(uintptr_t)proxy->vtbl[7];
    assert(invoke(slot7, proxy, &output) == 0);
    assert(invoke(slot7, proxy, &output) == 0);
    expected_result = UINT64_C(0x80004005);
    assert(invoke(slot7, proxy, &output) == 0);
    if (results) {
        /* The synthetic method accepts this opaque pointer without dereferencing
         * it. Any diagnostic attempt to read the identity must fault here. */
        long page_size = sysconf(_SC_PAGESIZE);
        assert(page_size > 0);
        void *unreadable = mmap(NULL, (size_t)page_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(unreadable != MAP_FAILED);
        expected_args[3] = (u64)(uintptr_t)unreadable;
        assert(invoke(slot7, proxy, &output) == 0);
        assert(!munmap(unreadable, (size_t)page_size));
        expected_args[3] = (u64)(uintptr_t)identity;
    }
    for (int which = 0; which < 3; ++which) {
        g_gdk_init_real[which] = (u64)(uintptr_t)real_init;
        output = 0;
        assert(gdk_trace_init(which, expected_args[0], expected_args[1], expected_args[2], expected_args[3]) == expected_result);
        assert(output == UINT64_C(0x1122334455667788) && !method_errors);
    }
    char *log = capture_end(capture, saved);
    if (results) {
        assert(string_reads == 0);
        /* Exact whitelist of every line is stronger than searching only a few secret strings. */
        unsigned lines = 0;
        for (char *line = strtok(log, "\n"); line; line = strtok(NULL, "\n")) {
            unsigned id, slot;
            unsigned long long result;
            char iid[40];
            int used = -1;
            if (sscanf(line, "[GDK] obj%u(%39[^)]) slot %u -> 0x%llx%n", &id, iid, &slot, &result, &used) == 4) {
                assert(used >= 0 && !line[used] && id == proxy->id && !strcmp(iid, proxy->iid));
                assert(slot < GDK_PROXY_SLOTS && (result == 0x12345678 || (slot == 7 && result == 0x80004005)));
            } else {
                char expected[128];
                int matched = 0;
                for (int which = 0; which < 3; ++which) {
                    snprintf(expected, sizeof(expected), "[GDK] %s -> 0x80004005", g_gdk_init_names[which]);
                    if (!strcmp(line, expected)) matched = 1;
                }
                assert(matched);
            }
            ++lines;
        }
        assert(lines == GDK_PROXY_SLOTS + 7); /* negative + 96 + second success + 2 failures + 3 inits */
    } else {
        assert(string_reads == 0 && !strstr(log, identity) && !strstr(log, "XAsyncBegin"));
        assert(strstr(log, "feed123400000001") && strstr(log, "  <-- FAILED"));
        assert(strstr(log, "InitializeApiImpl(feed123400000001,"));
    }
    free(log);
    assert(method_calls == GDK_PROXY_SLOTS + 5 + (unsigned)results);
    printf("PASS %s: negative XMM mask=0x%x; all 96 actual proxy slots preserve XMM6-15; outputs/returns/log policy verified\n",
           argv[1], negative);
    test_async_names(proxy, &output, results);
    test_token_results();
    return 0;
}
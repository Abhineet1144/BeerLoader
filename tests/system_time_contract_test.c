/* CPU-only actual loader wrappers, not a copied implementation. No loader
 * objects, game, provider, threads, or process-global TZ changes in workers. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>

/* Independent Windows ABI layout: eight WORDs, exactly 16 output bytes. */
typedef struct { uint16_t year, month, weekday, day, hour, minute, second, ms; } TestTime;
typedef struct { unsigned char before[16]; TestTime value; unsigned char after[16]; } Guard;
typedef void (__attribute__((ms_abi)) *TimeFn)(TestTime *);
_Static_assert(sizeof(TestTime) == 16 && offsetof(Guard, after) == 32, "SYSTEMTIME bounds");

static int fixed_clock, clock_fail;
static unsigned clock_calls;
static struct timespec injected;
extern int __real_clock_gettime(clockid_t, struct timespec *);

/* Legal SysV adversary, like the existing GDK ABI fixture. The Win64 wrappers
 * must save all ten nonvolatile XMM registers across the host helper. */
__attribute__((noinline, target("sse2")))
int __wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
    ++clock_calls;
    int result;
    if (clock_fail) { errno = EIO; result = -1; }
    else if (fixed_clock) { assert(id == CLOCK_REALTIME); *ts = injected; result = 0; }
    else result = __real_clock_gettime(id, ts);
    __asm__ volatile(
        "pxor %%xmm6,%%xmm6\n\tpxor %%xmm7,%%xmm7\n\t"
        "pxor %%xmm8,%%xmm8\n\tpxor %%xmm9,%%xmm9\n\t"
        "pxor %%xmm10,%%xmm10\n\tpxor %%xmm11,%%xmm11\n\t"
        "pxor %%xmm12,%%xmm12\n\tpxor %%xmm13,%%xmm13\n\t"
        "pxor %%xmm14,%%xmm14\n\tpxor %%xmm15,%%xmm15"
        ::: "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    return result;
}

/* Adapted from gdk_proxy_abi_test.c: SysV caller, Win64 RCX argument and
 * 32-byte home space, capture immediately after CALL, before any libc. */
extern void time_sentinel_call(TimeFn, TestTime *, unsigned char *, const unsigned char *);
__asm__(
    ".pushsection .text.time_sentinel_call,\"ax\",@progbits\n"
    ".type time_sentinel_call,@function\ntime_sentinel_call:\n"
    "push %r12\npush %r13\npush %r14\npush %r15\nsub $40,%rsp\n"
    "mov %rdi,%r12\nmov %rsi,%r13\nmov %rdx,%r14\nmov %rcx,%r15\n"
    "movdqu 0(%r15),%xmm6\nmovdqu 16(%r15),%xmm7\n"
    "movdqu 32(%r15),%xmm8\nmovdqu 48(%r15),%xmm9\n"
    "movdqu 64(%r15),%xmm10\nmovdqu 80(%r15),%xmm11\n"
    "movdqu 96(%r15),%xmm12\nmovdqu 112(%r15),%xmm13\n"
    "movdqu 128(%r15),%xmm14\nmovdqu 144(%r15),%xmm15\n"
    "mov %r13,%rcx\ncall *%r12\n"
    "movdqu %xmm6,0(%r14)\nmovdqu %xmm7,16(%r14)\n"
    "movdqu %xmm8,32(%r14)\nmovdqu %xmm9,48(%r14)\n"
    "movdqu %xmm10,64(%r14)\nmovdqu %xmm11,80(%r14)\n"
    "movdqu %xmm12,96(%r14)\nmovdqu %xmm13,112(%r14)\n"
    "movdqu %xmm14,128(%r14)\nmovdqu %xmm15,144(%r14)\n"
    "add $40,%rsp\npop %r15\npop %r14\npop %r13\npop %r12\nret\n"
    ".size time_sentinel_call,.-time_sentinel_call\n.popsection\n");

/* Independent Gregorian -> Unix millisecond encoding; never uses Beer's
 * SystemTimeToFileTime, timegm, mktime, or libc's shared struct tm buffer. */
static int64_t encode_utc(const TestTime *t)
{
    assert(t->year >= 1970 && t->month >= 1 && t->month <= 12);
    assert(t->day >= 1 && t->day <= 31 && t->weekday <= 6);
    assert(t->hour < 24 && t->minute < 60 && t->second < 60 && t->ms < 1000);
    static const unsigned days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int64_t n = 0;
    for (unsigned y = 1970; y < t->year; ++y)
        n += 365 + (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    for (unsigned m = 1; m < t->month; ++m)
        n += days[m - 1] + (m == 2 && t->year % 4 == 0 &&
                               (t->year % 100 != 0 || t->year % 400 == 0));
    n += t->day - 1;
    assert(t->weekday == (n + 4) % 7);
    return ((n * 24 + t->hour) * 3600 + t->minute * 60 + t->second) * 1000 + t->ms;
}
static int64_t stamp_ms(struct timespec ts) { return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
static void zone(const char *tz) { assert(!setenv("TZ", tz, 1)); tzset(); }
static void invoke(TimeFn fn, Guard *out)
{
    unsigned char seeds[160], observed[160];
    for (unsigned i = 0; i < sizeof(seeds); ++i) seeds[i] = (unsigned char)(i * 13 + 1);
    memset(out, 0xa5, sizeof(*out));
    time_sentinel_call(fn, &out->value, observed, seeds);
    assert(!memcmp(seeds, observed, sizeof(seeds)));
    for (unsigned i = 0; i < 16; ++i) assert(out->before[i] == 0xa5 && out->after[i] == 0xa5);
}
static void deterministic(TimeFn utc, TimeFn local, const char *tz,
                          TestTime expected_utc, TestTime expected_local, long ns)
{
    zone(tz);
    fixed_clock = 1;
    injected.tv_sec = encode_utc(&expected_utc) / 1000;
    injected.tv_nsec = ns;
    expected_utc.ms = expected_local.ms = (uint16_t)(ns / 1000000);
    Guard out;
    unsigned calls = clock_calls;
    invoke(utc, &out);
    assert(!memcmp(&out.value, &expected_utc, sizeof(TestTime)));
    invoke(local, &out);
    assert(!memcmp(&out.value, &expected_local, sizeof(TestTime)));
    assert(clock_calls == calls + 2);
}
static void real_clock(TimeFn utc, TimeFn local, const char *tz)
{
    zone(tz);
    fixed_clock = 0;
    for (unsigned i = 0; i < 32; ++i) {
        struct timespec before, after;
        Guard out;
        assert(!__real_clock_gettime(CLOCK_REALTIME, &before));
        invoke(utc, &out);
        assert(!__real_clock_gettime(CLOCK_REALTIME, &after));
        int64_t got = encode_utc(&out.value);
        assert(got >= stamp_ms(before) && got <= stamp_ms(after));
        assert(!__real_clock_gettime(CLOCK_REALTIME, &before));
        invoke(local, &out);
        assert(!__real_clock_gettime(CLOCK_REALTIME, &after));
        assert(after.tv_sec >= before.tv_sec && after.tv_sec - before.tv_sec <= 10);
        int matched = 0;
        for (time_t sec = before.tv_sec; sec <= after.tv_sec; ++sec) {
            struct tm lt;
            assert(localtime_r(&sec, &lt));
            TestTime expected = {(uint16_t)(lt.tm_year + 1900), (uint16_t)(lt.tm_mon + 1),
                (uint16_t)lt.tm_wday, (uint16_t)lt.tm_mday, (uint16_t)lt.tm_hour,
                (uint16_t)lt.tm_min, (uint16_t)lt.tm_sec, out.value.ms};
            int64_t instant = (int64_t)sec * 1000 + out.value.ms;
            matched |= !memcmp(&out.value, &expected, sizeof(expected)) &&
                       instant >= stamp_ms(before) && instant <= stamp_ms(after);
        }
        assert(out.value.ms < 1000 && matched);
    }
}

/* Exact pre-fix GetSystemTime -> GetLocalTime behavior, fixture only. This
 * isolated single-threaded control intentionally uses old localtime/ms=0. */
static u64 __attribute__((ms_abi)) old_system_time(u64 *systime)
{
    if (!systime) return 0;
    time_t t = time(NULL); struct tm *l = localtime(&t);
    u16 *st = (u16 *)systime;
    st[0]=(u16)(l->tm_year+1900); st[1]=(u16)(l->tm_mon+1);
    st[2]=(u16)l->tm_wday; st[3]=(u16)l->tm_mday;
    st[4]=(u16)l->tm_hour; st[5]=(u16)l->tm_min;
    st[6]=(u16)l->tm_sec; st[7]=0;
    return 0;
}
int main(int argc, char **argv)
{
    if (argc == 2) {
        assert(!strcmp(argv[1], "--negative-control"));
        zone("NST-5:30");
        struct timespec before, after;
        Guard out;
        memset(&out, 0xa5, sizeof(out));
        assert(!__real_clock_gettime(CLOCK_REALTIME, &before));
        old_system_time((u64 *)&out.value);
        assert(!__real_clock_gettime(CLOCK_REALTIME, &after));
        int64_t got = encode_utc(&out.value);
        assert(got < stamp_ms(before) || got > stamp_ms(after));
        puts("System time negative control: old UTC contract rejected in NST-5:30");
        return 0;
    }
    assert(argc == 1);
    TimeFn utc = (TimeFn)impl_GetSystemTime, local = (TimeFn)impl_GetLocalTime;
    const TestTime leap = {2024,2,4,29,23,59,59,0};
    deterministic(utc, local, "UTC", leap, leap, 123456789);
    deterministic(utc, local, "NST-5:30", leap, (TestTime){2024,3,5,1,5,29,59,0}, 999999999);
    const char *dst = "EST5EDT,M3.2.0/2,M11.1.0/2";
    deterministic(utc, local, dst, (TestTime){2024,1,1,1,3,0,0,0},
                  (TestTime){2023,12,0,31,22,0,0,0}, 1);
    deterministic(utc, local, dst, (TestTime){2024,7,1,1,12,34,56,0},
                  (TestTime){2024,7,1,1,8,34,56,0}, 456789123);
    deterministic(utc, local, dst, (TestTime){2024,3,0,10,6,59,59,0},
                  (TestTime){2024,3,0,10,1,59,59,0}, 999999999);
    deterministic(utc, local, dst, (TestTime){2024,3,0,10,7,0,0,0},
                  (TestTime){2024,3,0,10,3,0,0,0}, 1000000);
    deterministic(utc, local, dst, (TestTime){2024,11,0,3,5,59,59,0},
                  (TestTime){2024,11,0,3,1,59,59,0}, 987654321);
    deterministic(utc, local, dst, (TestTime){2024,11,0,3,6,0,0,0},
                  (TestTime){2024,11,0,3,1,0,0,0}, 0);
    for (unsigned i = 0; i < 2; ++i) {
        TimeFn fn = i ? local : utc;
        unsigned char seeds[160] = {0}, observed[160];
        unsigned calls = clock_calls;
        time_sentinel_call(fn, NULL, observed, seeds);
        assert(clock_calls == calls && !memcmp(seeds, observed, sizeof(seeds)));
        clock_fail = 1;
        Guard out, unchanged;
        memset(&unchanged, 0xa5, sizeof(unchanged));
        invoke(fn, &out);
        assert(!memcmp(&out, &unchanged, sizeof(out)));
        clock_fail = 0;
    }
    real_clock(utc, local, "UTC");
    real_clock(utc, local, "NST-5:30");
    real_clock(utc, local, dst);
    puts("System time contracts: PASS (UTC/local, real/fixed ms, DST, bounds, NULL, XMM6-15)");
    return 0;
}
/* CPU-only actual included-loader wrappers/startup helper. No loader objects,
 * guest entry, Steam provider, application-local module or credential access. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>
#include <sys/wait.h>

static FILE *capture;
static int tracing;
static const char *const names[] = {
    "SteamAppId", "SteamGameId", "SteamOverlayGameId", "SteamClientLaunch",
    "SteamEnv", "SteamPath", "SteamAppUser", "SteamUser", "SteamClientLaunchType"
};
/* Deliberately nonnumeric private test data: no portion may reach the trace. */
static const char secret[] = "/private/fixture/DO_NOT_LOG-value\nsecret";

static void expect_log(const char *expected)
{
    assert(!fflush(stderr));
    off_t end = lseek(fileno(capture), 0, SEEK_END);
    assert(end >= 0);
    char actual[4096];
    ssize_t n = pread(fileno(capture), actual, sizeof(actual) - 1, 0);
    assert(n >= 0 && n == end);
    actual[n] = 0;
    /* Whole-record equality also rejects extra names, values, messages/paths,
     * unexpected fields, and nonallowlisted diagnostic lines. */
    assert(!strcmp(actual, tracing ? expected : ""));
    assert(!strstr(actual, secret) && !strstr(actual, "DO_NOT_LOG"));
    assert(!ftruncate(fileno(capture), 0));
    assert(lseek(fileno(capture), 0, SEEK_SET) == 0);
}

static u64 query(int wide, const char *query_name, const char *canonical,
                 void *buffer, u32 capacity, int found, u32 length,
                 u64 expected_return, u32 expected_error)
{
    u16 wname[512];
    assert(strlen(query_name) < sizeof(wname) / sizeof(*wname));
    for (size_t i = 0; i <= strlen(query_name); ++i) wname[i] = (u8)query_name[i];
    g_last_error = 1234;
    errno = EDOM;
    g_dispatch_incoming_return = UINT64_C(0x123456789abcdef0);
    u64 result = wide ? impl_GetEnvironmentVariableW(wname, buffer, capacity)
                      : impl_GetEnvironmentVariableA(query_name, buffer, capacity);
    assert(result == expected_return && g_last_error == expected_error);
    assert(errno == EDOM);
    char expected[512] = "";
    if (canonical)
        snprintf(expected, sizeof(expected),
                 "[STEAM_LAUNCH_TRACE] query wide=%d name=%s found=%d value_length=%u bufferChars=%u return=%llu error=%u caller=0x123456789abcdef0\n",
                 wide, canonical, found, length, capacity,
                 (unsigned long long)expected_return, expected_error);
    expect_log(expected);
    return result;
}

static void wrapper_contracts(void)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *map = mmap(NULL, page * 2, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(map != MAP_FAILED && !mprotect(map + page, page, PROT_NONE));
    for (size_t k = 0; k < sizeof(names) / sizeof(*names); ++k) {
        char mixed[64];
        for (size_t i = 0; i <= strlen(names[k]); ++i)
            mixed[i] = (char)((i & 1) ? toupper((unsigned char)names[k][i])
                                                  : tolower((unsigned char)names[k][i]));
        assert(!unsetenv(names[k]));
        for (int wide = 0; wide < 2; ++wide)
            query(wide, mixed, names[k], map + page, 0, 0, 0, 0, 203);
        assert(!setenv(names[k], "", 1));
        for (int wide = 0; wide < 2; ++wide) {
            query(wide, mixed, names[k], map + page, 0, 1, 0, 1, 1234);
            query(wide, mixed, names[k], NULL, 77, 1, 0, 1, 1234);
            memset(map, 0xa5, page);
            size_t bytes = wide ? 2 : 1;
            query(wide, mixed, names[k], map + page - bytes, 1, 1, 0, 0, 0);
            for (size_t i = 0; i < bytes; ++i) assert(!map[page - bytes + i]);
            assert(map[page - bytes - 1] == 0xa5);
        }
        assert(!setenv(names[k], secret, 1));
        const u32 length = sizeof(secret) - 1;
        for (int wide = 0; wide < 2; ++wide) {
            query(wide, mixed, names[k], NULL, 0, 1, length, length + 1, 1234);
            query(wide, mixed, names[k], map + page, 0, 1, length, length + 1, 1234);
            /* Too small, including exact value length: no read OR write. */
            query(wide, mixed, names[k], map + page, 1, 1, length, length + 1, 1234);
            query(wide, mixed, names[k], map + page, length, 1, length, length + 1, 1234);
            memset(map, 0xa5, page);
            size_t bytes = (length + 1) * (wide ? 2 : 1);
            void *out = map + page - bytes;
            query(wide, mixed, names[k], out, length + 1, 1, length, length, 0);
            assert(map[page - bytes - 1] == 0xa5);
            for (u32 j = 0; j <= length; ++j)
                assert((wide ? ((u16 *)out)[j] : ((u8 *)out)[j]) == (u8)secret[j]);
        }
        assert(!unsetenv(names[k]));
        /* Lookup, not just trace matching, is case-insensitive. */
        assert(!setenv(mixed, secret, 1));
        for (int wide = 0; wide < 2; ++wide)
            query(wide, names[k], names[k], NULL, 0, 1, length, length + 1, 1234);
        assert(!unsetenv(mixed));
    }
    const char *denied[] = {"SteamAppIdSuffix", "PrefixSteamGameId", "SteamPassword",
        "SteamToken", "ARBITRARY_DO_NOT_LOG\nname", "BEER_STEAM_LAUNCH_TRACE"};
    for (size_t i = 0; i < sizeof(denied) / sizeof(*denied); ++i) {
        /* Do not mutate the cached opt-in; its value is checked separately. */
        if (i + 1 == sizeof(denied) / sizeof(*denied)) {
            for (int wide = 0; wide < 2; ++wide) {
                g_last_error = 1234;
                u16 wn[] = {'B','E','E','R','_','S','T','E','A','M','_','L','A','U','N','C','H','_','T','R','A','C','E',0};
                if (wide) impl_GetEnvironmentVariableW(wn, NULL, 0);
                else impl_GetEnvironmentVariableA(denied[i], NULL, 0);
                expect_log("");
            }
            continue;
        }
        assert(!setenv(denied[i], secret, 1));
        for (int wide = 0; wide < 2; ++wide)
            query(wide, denied[i], NULL, NULL, 0, 1, sizeof(secret) - 1, sizeof(secret), 1234);
        assert(!unsetenv(denied[i]));
        for (int wide = 0; wide < 2; ++wide)
            query(wide, denied[i], NULL, map + page, 0, 0, 0, 0, 203);
    }
    /* Invalid names retain the actual wrappers' existing error contracts. */
    g_last_error = 1234;
    assert(!impl_GetEnvironmentVariableA(NULL, (char *)map + page, 0) && g_last_error == 87);
    assert(!impl_GetEnvironmentVariableA("", (char *)map + page, 0) && g_last_error == 87);
    assert(!impl_GetEnvironmentVariableA("SteamAppId=", (char *)map + page, 0) && g_last_error == 87);
    assert(!impl_GetEnvironmentVariableW(NULL, (u16 *)(map + page), 0) && g_last_error == 87);
    u16 invalid[] = {0x100, 0};
    assert(!impl_GetEnvironmentVariableW(invalid, NULL, 0) && g_last_error == 203);
    expect_log("");
    /* Names too can terminate immediately before the inaccessible page. */
    memcpy(map + page - 11, "SteamAppId", 11);
    assert(!impl_GetEnvironmentVariableA((char *)map + page - 11, NULL, 0));
    expect_log("[STEAM_LAUNCH_TRACE] query wide=0 name=SteamAppId found=0 value_length=0 bufferChars=0 return=0 error=203 caller=0x123456789abcdef0\n");
    u16 *wn = (u16 *)(map + page - 22);
    for (size_t i = 0; i < 11; ++i) wn[i] = (u8)"SteamAppId"[i];
    assert(!impl_GetEnvironmentVariableW(wn, NULL, 0));
    expect_log("[STEAM_LAUNCH_TRACE] query wide=1 name=SteamAppId found=0 value_length=0 bufferChars=0 return=0 error=203 caller=0x123456789abcdef0\n");
    assert(!munmap(map, page * 2));
}

static void environment_surfaces(void)
{
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        assert(!setenv(names[i], (i & 1) ? "" : secret, 1));
    }
    assert(!setenv("SteamToken", secret, 1));
    for (int surface = BEER_STEAM_ENV_BLOCK_A; surface <= BEER_STEAM_ENV_PEB; ++surface) {
        g_last_error = 4321;
        errno = ERANGE;
        g_dispatch_incoming_return = UINT64_C(0x123456789abcdef0);
        if (surface == BEER_STEAM_ENV_PEB) {
            /* The actual setup hook is not exercised: only its host helper. */
            beer_steam_launch_trace_environment(BEER_STEAM_ENV_PEB, 1);
        } else {
            u64 block = surface == BEER_STEAM_ENV_BLOCK_A ? impl_GetEnvironmentStringsA()
                                                          : impl_GetEnvironmentStringsW();
            assert(block);
            /* API payloads remain intact even though diagnostics omit values. */
            int found = 0;
            if (surface == BEER_STEAM_ENV_BLOCK_A) {
                for (const char *p = (const char *)block; *p; p += strlen(p) + 1)
                    if (!strncmp(p, "SteamAppId=", 11)) {
                        assert(!strcmp(p + 11, secret)); found = 1;
                    }
            } else {
                for (const u16 *p = (const u16 *)block; *p;) {
                    size_t n = 0; while (p[n]) ++n;
                    const char *key = "SteamAppId=";
                    size_t k = 0; while (k < 11 && p[k] == (u8)key[k]) ++k;
                    if (k == 11) {
                        assert(n == 11 + strlen(secret));
                        for (size_t j = 0; j <= strlen(secret); ++j)
                            assert(p[11 + j] == (u8)secret[j]);
                        found = 1;
                    }
                    p += n + 1;
                }
            }
            assert(found);
            beer_win32_environment_block_free((void *)block);
        }
        assert(g_last_error == 4321 && errno == ERANGE);
        const char *label = surface == BEER_STEAM_ENV_BLOCK_A ? "block-a" :
                            surface == BEER_STEAM_ENV_BLOCK_W ? "block-w" : "peb-initial";
        char expected[512];
        snprintf(expected, sizeof(expected),
                 "[STEAM_LAUNCH_TRACE] environment surface=%s success=1 present_mask=0x1ff nonempty_mask=0x155 caller=0x123456789abcdef0\n", label);
        expect_log(expected);
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) assert(!unsetenv(names[i]));
    assert(!unsetenv("SteamToken"));
    g_last_error = 4321; errno = ERANGE;
    beer_steam_launch_trace_environment((enum BeerSteamEnvironmentSurface)-1, 1);
    assert(g_last_error == 4321 && errno == ERANGE);
    expect_log("");
    beer_steam_launch_trace_environment(BEER_STEAM_ENV_PEB, 0);
    assert(g_last_error == 4321 && errno == ERANGE);
    expect_log("[STEAM_LAUNCH_TRACE] environment surface=peb-initial success=0 present_mask=0x0 nonempty_mask=0x0 caller=0x123456789abcdef0\n");
}

static void setter_trace(void)
{
    u16 wname[] = {'s','t','e','a','m','o','v','e','r','l','a','y','g','a','m','e','i','d',0};
    g_dispatch_incoming_return = UINT64_C(0x123456789abcdef0);
    errno = EDOM;
    assert(impl_SetEnvironmentVariableA("SteamOverlayGameId", secret));
    assert(errno == EDOM && !g_last_error);
    expect_log("[STEAM_LAUNCH_TRACE] set name=SteamOverlayGameId delete=0 peb_updated=0 return=1 error=0 caller=0x123456789abcdef0\n");
    assert(impl_SetEnvironmentVariableW(wname, NULL));
    assert(errno == EDOM && !g_last_error);
    expect_log("[STEAM_LAUNCH_TRACE] set name=SteamOverlayGameId delete=1 peb_updated=0 return=1 error=0 caller=0x123456789abcdef0\n");
    assert(impl_SetEnvironmentVariableA("Arbitrary_DO_NOT_LOG_Name", secret));
    assert(impl_SetEnvironmentVariableA("Arbitrary_DO_NOT_LOG_Name", NULL));
    expect_log("");
}

static void startup(u32 id, int source_launcher, int original_app, size_t app_len, int original_game,
                    size_t game_len)
{
    g_last_error = 4321;
    errno = ERANGE;
    beer_steam_launch_environment_fallback(id, source_launcher);
    assert(g_last_error == 4321 && errno == ERANGE);
    char expected[1024] = "";
    size_t used = 0;
    for (int i = 0; i < 2; ++i) {
        int original = i ? original_game : original_app;
        size_t length = i ? game_len : app_len;
        used += (size_t)snprintf(expected + used, sizeof(expected) - used,
            "[STEAM_LAUNCH_TRACE] startup name=%s original_found=%d original_value_length=%zu found=%d value_length=%zu launcher=%d appmetadata=%d\n",
            names[i], original, length, original || !!id,
            original ? length : id ? 3u : 0u,
            original || (!!id && source_launcher), !original && !!id && !source_launcher);
    }
    expect_log(expected);
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        const char *modes[] = {"absent", "", "0", "true", "01", "1suffix", "1", "inherit"};
        for (size_t i = 0; i < sizeof(modes) / sizeof(*modes); ++i) {
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid) {
                if (!strcmp(modes[i], "absent")) assert(!unsetenv("BEER_STEAM_LAUNCH_TRACE"));
                else assert(!setenv("BEER_STEAM_LAUNCH_TRACE", !strcmp(modes[i], "inherit") ? "1" : modes[i], 1));
                assert(!setenv("BEER_STEAM_INHERIT_LAUNCH_ENV", !strcmp(modes[i], "inherit") ? "1" : "0", 1));
                execl(argv[0], argv[0], "--child", modes[i], (char *)NULL);
                _exit(127);
            }
            int status;
            assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
        puts("Steam launch trace: PASS (exact opt-in, A/W, errors, probes, bounds, secrecy, startup; CPU-only)");
        return 0;
    }
    assert(argc == 3 && !strcmp(argv[1], "--child"));
    const int inherit = !strcmp(argv[2], "inherit");
    tracing = !strcmp(argv[2], "1") || inherit;
    capture = tmpfile();
    assert(capture && dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
    /* Keep fixtures independent of any inherited launcher environment. */
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
        assert(beer_win32_environment_set(names[i], NULL));
    if (inherit) {
        errno = ERANGE;
        g_last_error = 4321;
        beer_steam_launch_environment_fallback(480, 0);
        assert(errno == ERANGE && g_last_error == 4321);
        assert(!getenv("SteamAppId") && !getenv("SteamGameId"));
        expect_log("[STEAM_LAUNCH_TRACE] startup name=SteamAppId original_found=0 original_value_length=0 found=0 value_length=0 launcher=0 appmetadata=0\n"
                   "[STEAM_LAUNCH_TRACE] startup name=SteamGameId original_found=0 original_value_length=0 found=0 value_length=0 launcher=0 appmetadata=0\n");
        assert(!setenv("SteamAppId", secret, 1));
        assert(!setenv("SteamGameId", "", 1));
        startup(0, 0, 1, sizeof(secret) - 1, 1, 0);
        assert(!strcmp(getenv("SteamAppId"), secret) && !*getenv("SteamGameId"));
        return 0;
    }
    wrapper_contracts();
    environment_surfaces();
    setter_trace();
    startup(0, 0, 0, 0, 0, 0);
    assert(!getenv("SteamAppId") && !getenv("SteamGameId"));
    startup(480, 0, 0, 0, 0, 0); /* fixture metadata only */
    assert(!strcmp(getenv("SteamAppId"), "480") && !strcmp(getenv("SteamGameId"), "480"));
    assert(!setenv("SteamAppId", "", 1) && !setenv("SteamGameId", secret, 1));
    startup(480, 0, 1, 0, 1, sizeof(secret) - 1);
    assert(!*getenv("SteamAppId") && !strcmp(getenv("SteamGameId"), secret));
    assert(!unsetenv("SteamGameId"));
    startup(480, 0, 1, 0, 0, 0);
    assert(!*getenv("SteamAppId") && !strcmp(getenv("SteamGameId"), "480"));
    assert(!setenv("SteamAppId", "480", 1) && !unsetenv("SteamGameId"));
    startup(480, 1, 1, 3, 0, 0); /* inherited-ID fallback is NOT appmetadata */
    assert(!strcmp(getenv("SteamGameId"), "480"));
    assert(!setenv("SteamAppId", "", 1));
    /* The BEER_* cache is intentional: changing the host environment must not
     * toggle an already-resolved opt-in at this call site. */
    assert(!setenv("BEER_STEAM_LAUNCH_TRACE", tracing ? "0" : "1", 1));
    query(0, "steamappid", "SteamAppId", NULL, 0, 1, 0, 1, 1234);
    return 0;
}
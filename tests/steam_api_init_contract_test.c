/* CPU-only fixture: actual loader wrappers/factory/resolver, with provider and
 * matchmaking I/O replaced at the source boundary. Never contacts Steam. */
#define beer_steam_session_open steam_init_fixture_open
#define beer_steam_session_steamid steam_init_fixture_id
#define beer_steam_session_persona steam_init_fixture_persona
#define beer_steam_session_games_played steam_init_fixture_games_played
#define beer_mms_init steam_init_fixture_mms_init
#define beer_mms_ready steam_init_fixture_mms_ready
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>

static int provider_ok, provider_calls, identity_calls, mms_calls, played_calls;
int steam_init_fixture_open(uint32_t appid, char *err, size_t cap)
{
    assert(appid == 480);
    ++provider_calls;
    if (!provider_ok && err && cap) snprintf(err, cap, "offline fixture: provider unavailable");
    return provider_ok;
}
uint64_t steam_init_fixture_id(void)
{
    assert(provider_ok);
    ++identity_calls;
    return UINT64_C(76561198000000000); /* test data only, never a runtime identity */
}
const char *steam_init_fixture_persona(void) { assert(provider_ok); return "fixture"; }
int steam_init_fixture_games_played(uint32_t appid, uint32_t pid)
{
    assert(provider_ok && appid == 480 && pid == (uint32_t)getpid());
    ++played_calls;
    return 1;
}
void steam_init_fixture_mms_init(const BeerMmsTransport *io, uint32_t appid,
                                uint64_t self, const char *persona)
{
    assert(provider_ok && io && appid == 480 && self == UINT64_C(76561198000000000));
    assert(!strcmp(persona, "fixture"));
    ++mms_calls;
}
int steam_init_fixture_mms_ready(void) { return mms_calls != 0; }
static void fixture_app_id(void) { g_steam_own_appid = 480; }

/* Deliberately independent SDK ABI types and numeric expectations. */
typedef int32_t (__attribute__((ms_abi)) *InitFn)(const char *, char (*)[1024]);
typedef int32_t (__attribute__((ms_abi)) *FlatFn)(char (*)[1024]);
typedef void (__attribute__((ms_abi)) *CleanupFn)(void);
typedef struct { unsigned char before[16]; char text[1024]; unsigned char after[16]; } ErrorBuffer;
static void error_reset(ErrorBuffer *err) { memset(err, 0xa5, sizeof(*err)); }
static void error_check(const ErrorBuffer *err)
{
    for (size_t i = 0; i < 16; ++i) assert(err->before[i] == 0xa5 && err->after[i] == 0xa5);
    assert(memchr(err->text, 0, sizeof(err->text)));
}

static void export_contract(void)
{
    const char *names[] = {"SteamInternal_SteamAPI_Init", "SteamAPI_InitFlat",
                           "SteamAPI_ReleaseCurrentThreadMemory"};
    g_tramp = mmap(NULL, (size_t)MAX_STUBS * THUNK_SZ, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(g_tramp != MAP_FAILED);
    fake_pe_exports_build(); /* No guest import descriptors: explicit ownership is required. */
    assert(g_fake_pe_ready);
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        u64 exported = fake_pe_export_address(HMOD_STEAM, names[i]);
        assert(exported && impl_GetProcAddress(HMOD_STEAM, names[i]) == exported);
        assert(!fake_pe_export_address(HMOD_K32, names[i]));
        const u8 *stub = (const u8 *)(uintptr_t)exported;
        assert(stub[0] == 0x66 && stub[1] == 0x90 && stub[2] == 0x48 && stub[3] == 0xb8);
        u64 target;
        memcpy(&target, stub + 4, 8);
        assert(target >= (u64)(uintptr_t)g_tramp);
        size_t slot = (target - (u64)(uintptr_t)g_tramp) / THUNK_SZ;
        assert(slot < (size_t)g_nstubs && target == (u64)(uintptr_t)(g_tramp + slot * THUNK_SZ));
        assert(g_impl_real[slot] == (u64)(uintptr_t)find_impl(names[i])); /* no shadow zero stub */
    }
    /* Exercise the other automatic builder with the same ownership manifest. */
    u64 image = fake_pe_header_init(0xef000000, "steam_api64.dll");
    assert(image);
    compat_module_exports_build(image, "steam_api64.dll");
    const u8 *p = (const u8 *)(uintptr_t)image;
    const u8 *directory = p + FAKE_PE_EDATA_RVA;
    u32 count, name_rva;
    memcpy(&count, directory + 24, 4);
    memcpy(&name_rva, directory + 32, 4);
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        int found = 0;
        for (u32 j = 0; j < count; ++j) {
            u32 rva;
            memcpy(&rva, p + name_rva + j * 4, 4);
            found += !strcmp((const char *)p + rva, names[i]);
        }
        assert(found == 1);
    }
    munmap((void *)(uintptr_t)image, FAKE_PE_SIZE);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    int official = strcmp(argv[1], "--offline") != 0;
    assert(!official || !strcmp(argv[1], "--provider-fail") || !strcmp(argv[1], "--provider-ok"));
    provider_ok = !strcmp(argv[1], "--provider-ok");
    g_steam_api_official = official;
    /* Complete only the fixture's app-ID setup; do not read game config files. */
    pthread_once(&g_steam_dlc_once, fixture_app_id);
    export_contract();
    InitFn init = (InitFn)find_impl("SteamInternal_SteamAPI_Init");
    FlatFn flat = (FlatFn)find_impl("SteamAPI_InitFlat");
    CleanupFn cleanup = (CleanupFn)find_impl("SteamAPI_ReleaseCurrentThreadMemory");
    assert(init && flat && cleanup);
    ErrorBuffer err;
    const char missing_second[] = "SteamUtils010\0DefinitelyUnsupportedInterface002\0";
    error_reset(&err);
    assert(init(missing_second, &err.text) == 3);
    error_check(&err);
    assert(strstr(err.text, "DefinitelyUnsupportedInterface002"));
    assert(init(missing_second, NULL) == 3);
    const char missing_first[] = "DefinitelyUnsupportedInterface001\0SteamUtils010\0";
    assert(init(missing_first, NULL) == 3);
    /* Verify the entire 1024-byte error bound, not just a short-message case. */
    char long_version[3074];
    memset(long_version, 'X', sizeof(long_version));
    long_version[sizeof(long_version) - 2] = long_version[sizeof(long_version) - 1] = 0;
    error_reset(&err);
    assert(init(long_version, &err.text) == 3);
    error_check(&err);
    assert(strlen(err.text) == 1023);
    assert(!provider_calls && !identity_calls && !mms_calls && !played_calls);
    assert(!atomic_load(&g_steam_client_connected) && !g_steam_event_count);
    BeerSteamCall empty_call = {0};
    for (size_t i = 0; i < BEER_STEAM_CALL_CAPACITY; ++i)
        assert(!memcmp(&g_steam_calls[i], &empty_call, sizeof(empty_call)));

    int expected = official && !provider_ok ? 2 : 0;
    const char supported[] = "SteamUtils010\0STEAMAPPS_INTERFACE_VERSION008\0";
    error_reset(&err);
    assert(init(supported, &err.text) == expected);
    error_check(&err);
    assert(expected ? err.text[0] != 0 : err.text[0] == 0);
    assert(init(supported, NULL) == expected);
    assert(init(NULL, NULL) == expected);
    error_reset(&err);
    assert(init(NULL, &err.text) == expected);
    error_check(&err);
    assert(init("\0", NULL) == expected);
    error_reset(&err);
    assert(flat(&err.text) == expected);
    error_check(&err);
    assert(expected ? err.text[0] != 0 : err.text[0] == 0);
    assert(flat(NULL) == expected);
    /* Double-NUL terminator sits at a page edge: do not advance beyond it. */
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *guarded = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guarded != MAP_FAILED && !mprotect(guarded + page, page, PROT_NONE));
    memcpy(guarded + page - sizeof(supported), supported, sizeof(supported));
    assert(init(guarded + page - sizeof(supported), NULL) == expected);
    munmap(guarded, page * 2);
    assert(provider_calls == official);
    assert(mms_calls == (official && provider_ok) && played_calls == mms_calls);
    if (expected) assert(!identity_calls && !mms_calls && !played_calls);
    /* No arguments; preserve callback payload/pending state, session and guest TLS. */
    t_steam_callback_source = 2;
    t_steam_event_pending = 1;
    memset(&t_steam_event, 0x5a, sizeof(t_steam_event));
    u8 saved_event[sizeof(t_steam_event)];
    memcpy(saved_event, &t_steam_event, sizeof(saved_event));
    int calls_before = provider_calls;
    cleanup();
    cleanup();
    assert(t_steam_callback_source == 2 && t_steam_event_pending == 1);
    assert(!memcmp(saved_event, &t_steam_event, sizeof(saved_event)));
    assert(provider_calls == calls_before && !atomic_load(&g_steam_client_connected));
    assert(!g_steam_event_count);
    printf("Steam init contracts %s: PASS\n", argv[1]);
    return 0;
}
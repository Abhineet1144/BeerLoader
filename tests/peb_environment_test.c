/* CPU-only actual Win64 wrappers with synthetic process parameters. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>

static const char name[] = "BEER_PEB_ENVIRONMENT_CONTRACT_FIXTURE";
static _Thread_local int fail_allocation;
static _Thread_local int fail_commit;
void *__real_calloc(size_t count, size_t size);
int __real_setenv(const char *key, const char *value, int overwrite);

void *__wrap_calloc(size_t count, size_t size)
{
    if (fail_allocation && !--fail_allocation) { errno = ENOMEM; return NULL; }
    return __real_calloc(count, size);
}

int __wrap_setenv(const char *key, const char *value, int overwrite)
{
    if (fail_commit) { errno = ENOMEM; return -1; }
    return __real_setenv(key, value, overwrite);
}

static void check_wide(const u16 *block, const char *expected)
{
    int found = 0;
    for (const u16 *p = block; p && *p;) {
        size_t length = 0; while (p[length]) ++length;
        size_t k = 0;
        while (k < strlen(name) && p[k] == (u8)name[k]) ++k;
        if (k == strlen(name) && p[k] == '=') {
            assert(expected);
            ++k;
            assert(length - k == strlen(expected));
            for (size_t j = 0; j <= strlen(expected); ++j)
                assert(p[k + j] == (u8)expected[j]);
            ++found;
        }
        p += length + 1;
    }
    assert(found == (expected != NULL));
}

static void check_views(BeerProcessParameters *params, const char *expected)
{
    char value[128];
    u64 length = impl_GetEnvironmentVariableA(name, value, sizeof(value));
    if (expected) assert(length == strlen(expected) && !strcmp(value, expected));
    else assert(!length && g_last_error == 203);
    u64 block = impl_GetEnvironmentStringsW();
    assert(block);
    check_wide((const u16 *)block, expected);
    assert(impl_FreeEnvironmentStrings(block));
    check_wide((const u16 *)(uintptr_t)params->Environment, expected);
}

static void failure_transactions(BeerProcessParameters *params)
{
    assert(impl_SetEnvironmentVariableA(name, "unchanged"));
    /* View vector, replacement entry and UTF-16 block, all before commit. */
    for (int n = 1; n <= 3; ++n) {
        u64 old_block = params->Environment;
        fail_allocation = n;
        assert(!impl_SetEnvironmentVariableA(name, "changed") && g_last_error == 8);
        assert(!fail_allocation && params->Environment == old_block);
        check_views(params, "unchanged");
    }
    for (int n = 1; n <= 2; ++n) {
        u64 old_block = params->Environment;
        fail_allocation = n;
        assert(!impl_SetEnvironmentVariableA(name, NULL) && g_last_error == 8);
        assert(!fail_allocation && params->Environment == old_block);
        check_views(params, "unchanged");
    }
    u64 old_block = params->Environment;
    fail_commit = 1;
    assert(!impl_SetEnvironmentVariableA(name, "changed") && g_last_error == 8);
    fail_commit = 0;
    assert(params->Environment == old_block);
    check_views(params, "unchanged");
}

typedef struct { BeerProcessParameters *params; WIN_CS *lock; unsigned index; } Worker;
static void *concurrent_updates(void *argument)
{
    Worker *worker = argument;
    for (unsigned i = 0; i < 100; ++i) {
        char value[64];
        snprintf(value, sizeof(value), "worker-%u-update-%u", worker->index, i);
        /* Real guest-visible PEB lock: the API must enter it recursively. */
        impl_EnterCriticalSection(worker->lock);
        assert(impl_SetEnvironmentVariableA(name, value));
        check_views(worker->params, value);
        assert(worker->lock->RecursionCount == 1);
        impl_LeaveCriticalSection(worker->lock);
    }
    return NULL;
}

static void *ordinary_wrapper_updates(void *argument)
{
    Worker *worker = argument;
    char key[96];
    snprintf(key, sizeof(key), "%s_%u", name, worker->index);
    for (unsigned i = 0; i < 100; ++i) {
        char value[64], actual[64];
        snprintf(value, sizeof(value), "ordinary-%u-%u", worker->index, i);
        /* No caller lock: different threads enter actual wrappers concurrently. */
        assert(impl_SetEnvironmentVariableA(key, value));
        assert(impl_GetEnvironmentVariableA(key, actual, sizeof(actual)) == strlen(value));
        assert(!strcmp(actual, value));
        u64 snapshot = impl_GetEnvironmentStringsW();
        assert(snapshot && impl_FreeEnvironmentStrings(snapshot));
        /* A lock-only PEB consumer must be synchronized against API setters. */
        impl_EnterCriticalSection(worker->lock);
        const u16 *p = (const u16 *)(uintptr_t)worker->params->Environment;
        int found = 0;
        while (*p) {
            size_t length = 0; while (p[length]) ++length;
            size_t k = 0; while (k < strlen(key) && p[k] == (u8)key[k]) ++k;
            if (k == strlen(key) && p[k] == '=') {
                assert(length == k + 1 + strlen(value));
                for (size_t j = 0; j <= strlen(value); ++j)
                    assert(p[k + 1 + j] == (u8)value[j]);
                ++found;
            }
            p += length + 1;
        }
        assert(found == 1);
        impl_LeaveCriticalSection(worker->lock);
    }
    assert(impl_SetEnvironmentVariableA(key, NULL));
    return NULL;
}

int main(void)
{
    assert(!unsetenv(name));
    WinPEB peb = {0};
    BeerProcessParameters params;
    beer_process_parameters_initialize(&params, 0, 0, 0);
    params.Environment = (u64)(uintptr_t)beer_win32_environment_block_w(environ);
    assert(params.Environment);
    peb.ProcessParameters = (u64)(uintptr_t)&params;
    g_process_peb = &peb;
    WIN_CS lock = {0};
    impl_InitializeCriticalSection(&lock);
    g_ntdll_fast_peb_lock = (u64)(uintptr_t)&lock;
    check_views(&params, NULL);
    assert(impl_SetEnvironmentVariableA(name, "first"));
    check_views(&params, "first");
    /* A caller-owned GetEnvironmentStrings snapshot must remain independent. */
    u64 snapshot = impl_GetEnvironmentStringsW();
    assert(snapshot);
    u16 wname[sizeof(name)];
    for (size_t i = 0; i < sizeof(name); ++i) wname[i] = (u8)name[i];
    const u16 replacement[] = {'s','e','c','o','n','d',0};
    assert(impl_SetEnvironmentVariableW(wname, replacement));
    check_views(&params, "second");
    check_wide((const u16 *)snapshot, "first");
    assert(impl_FreeEnvironmentStrings(snapshot));
    assert(impl_SetEnvironmentVariableA(name, ""));
    check_views(&params, "");
    assert(impl_SetEnvironmentVariableW(wname, NULL));
    check_views(&params, NULL);
    assert(!impl_SetEnvironmentVariableA("bad=name", "bad") && g_last_error == 87);
    check_views(&params, NULL);
    failure_transactions(&params);
    pthread_t threads[4];
    Worker workers[4];
    for (unsigned i = 0; i < 4; ++i) {
        workers[i] = (Worker){&params, &lock, i};
        assert(!pthread_create(&threads[i], NULL, concurrent_updates, &workers[i]));
    }
    for (unsigned i = 0; i < 4; ++i) assert(!pthread_join(threads[i], NULL));
    for (unsigned i = 0; i < 4; ++i)
        assert(!pthread_create(&threads[i], NULL, ordinary_wrapper_updates, &workers[i]));
    for (unsigned i = 0; i < 4; ++i) assert(!pthread_join(threads[i], NULL));
    assert(impl_SetEnvironmentVariableA(name, NULL));
    check_views(&params, NULL);
    g_ntdll_fast_peb_lock = 0;
    impl_DeleteCriticalSection(&lock);
    beer_win32_environment_block_free((void *)(uintptr_t)params.Environment);
    g_process_peb = NULL;
    assert(impl_SetEnvironmentVariableA(name, "before-peb"));
    assert(!strcmp(getenv(name), "before-peb"));
    assert(impl_SetEnvironmentVariableA(name, NULL));
    puts("PEB environment: A/W, snapshots, allocation/commit failure, pre-PEB and 800 concurrent updates PASS");
    return 0;
}
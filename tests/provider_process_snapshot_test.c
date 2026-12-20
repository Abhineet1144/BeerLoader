/* Offline actual-wrapper consistency fixture. Never connects to the real
 * provider: each mode gets a private XDG_RUNTIME_DIR and synthetic Unix socket. */
#define main beer_loader_unused_main
#include "../loader.c"
#undef main
#include <assert.h>
#include <sys/wait.h>

int main(int argc, char **argv)
{
    assert(argc == 2);
    int enabled = !strcmp(argv[1], "enabled");
    int missing = !strcmp(argv[1], "missing");
    assert(enabled || missing || !strcmp(argv[1], "disabled"));
    assert(!setenv("BEER_STEAM_CLIENT_PROCESS", enabled || missing ? "1" : "0", 1));
    char directory[] = "/tmp/beer-provider-snapshot-XXXXXX";
    assert(mkdtemp(directory));
    assert(!setenv("XDG_RUNTIME_DIR", directory, 1));
    char subdir[PATH_MAX], path[108];
    snprintf(subdir, sizeof(subdir), "%s/beer", directory);
    assert(!mkdir(subdir, 0700));
    assert(beer_steam_session_socket_path(path, sizeof(path)));
    pid_t child = 0;
    if (enabled) {
        int ready[2]; assert(!pipe(ready));
        child = fork(); assert(child >= 0);
        if (!child) {
            close(ready[0]);
            int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            assert(listener >= 0);
            struct sockaddr_un address = {0};
            address.sun_family = AF_UNIX;
            snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
            assert(!bind(listener, (struct sockaddr *)&address, sizeof(address)));
            assert(!listen(listener, 4));
            assert(write(ready[1], "1", 1) == 1); close(ready[1]);
            for (int i = 0; i < 2; ++i) {
                int connection = accept(listener, NULL, NULL);
                assert(connection >= 0); close(connection);
            }
            close(listener);
            _exit(0);
        }
        close(ready[1]); char byte;
        assert(read(ready[0], &byte, 1) == 1); close(ready[0]);
    }
    u64 snapshot = beer_CreateToolhelp32Snapshot(2, 0);
    assert(snapshot != UINT64_MAX);
    BeerSnapshot *view = beer_snap_from_handle(snapshot);
    assert(view);
    unsigned toolhelp_count = 0;
    for (int i = 0; i < view->count; ++i) {
        if (!strcmp(view->entries[i].name, "steam.exe")) {
            assert(enabled && view->entries[i].pid == (u32)child);
            ++toolhelp_count;
        }
    }
    /* A large output avoids a second provider connection for a size probe. */
    u32 capacity = 1024 * 1024, required = 0;
    u8 *buffer = malloc(capacity); assert(buffer);
    assert(!impl_NtQuerySystemInformation(5, buffer, capacity, &required));
    unsigned native_count = 0;
    for (u32 offset = 0;;) {
        assert(offset < required);
        const BeerSystemProcessInfo *info = (const void *)(buffer + offset);
        if (enabled && info->pid == (u32)child) {
            const u16 expected[] = {'s','t','e','a','m','.','e','x','e',0};
            assert(info->image_name.Length == sizeof(expected) - sizeof(u16));
            assert(!memcmp((const void *)(uintptr_t)info->image_name.Buffer, expected, sizeof(expected)));
            assert(info->parent_pid == 1);
            ++native_count;
        }
        if (!info->next) break;
        offset += info->next;
    }
    assert(toolhelp_count == (unsigned)enabled && native_count == (unsigned)enabled);
    free(buffer);
    assert(impl_CloseHandle(snapshot));
    if (enabled) {
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        assert(!unlink(path));
    }
    assert(!rmdir(subdir)); assert(!rmdir(directory));
    puts("Provider process snapshot: actual Toolhelp/native consistency PASS (offline)");
    return 0;
}
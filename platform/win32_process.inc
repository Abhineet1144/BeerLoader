/* Child processes, Toolhelp process snapshots and named pipes.
 *
 * Every guest process is its own Linux process running its own loader, so a Win32 process is a host process:
 * pids are host pids, CreateProcess starts another loader on the target exe, and named pipes are unix sockets in
 * the runtime directory.  Each loader publishes <runtime>/<pid>.proc (parent pid, exe name, exe path) so that
 * CreateToolhelp32Snapshot can list the guest processes that are alive.
 *
 * Included from loader.c after the file-handle table; the hooks used by the wait, close, read and open paths
 * are forward-declared near the top of loader.c. */

extern char **environ;

/* ---- Runtime directory and process registry ---- */
static const char *beer_runtime_dir(void)
{
    static char dir[256];
    if (dir[0]) return dir;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && *runtime) snprintf(dir, sizeof(dir), "%s/beer", runtime);
    else snprintf(dir, sizeof(dir), "/tmp/beer-%d", (int)getuid());
    mkdir(dir, 0700);
    return dir;
}

static char g_proc_file[320];
static void beer_proc_unregister(void) { if (g_proc_file[0]) unlink(g_proc_file); }

static const char *beer_path_basename(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; ++p) if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

static void beer_proc_register(void)
{
    snprintf(g_proc_file, sizeof(g_proc_file), "%s/%d.proc", beer_runtime_dir(), (int)getpid());
    FILE *f = fopen(g_proc_file, "w");
    if (!f) { g_proc_file[0] = 0; return; }
    fprintf(f, "%d\n%s\n%s\n%llx\n", (int)getppid(), beer_path_basename(g_exe_host_path ? g_exe_host_path : ""),
            g_exe_path ? g_exe_path : "", (unsigned long long)(uintptr_t)g_img);
    fclose(f);
    atexit(beer_proc_unregister);
    signal(SIGPIPE, SIG_IGN);      /* a vanished pipe peer is an error code, not a signal */
}

/* Is <pid> a live loader process (same executable as this one)? */
static int beer_pid_is_loader(pid_t pid)
{
    char link[64], mine[PATH_MAX], theirs[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/%d/exe", (int)pid);
    ssize_t a = readlink("/proc/self/exe", mine, sizeof(mine) - 1);
    ssize_t b = readlink(link, theirs, sizeof(theirs) - 1);
    if (a <= 0 || b <= 0) return 0;
    mine[a] = 0; theirs[b] = 0;
    return !strcmp(mine, theirs);
}

/* ---- Process handles ---- */
#define BEER_PROC_HANDLE_BASE 0x35000000u   /* below 0x80000000: see SEM_HANDLE_BASE in loader.c */
#define BEER_SNAP_HANDLE_BASE 0x36000000u
#define BEER_MAX_PROCS 4096                 /* handles, not processes: Chromium duplicates a child's handle many times */
#define BEER_PROC_HANDLE(id) (BEER_PROC_HANDLE_BASE + (u32)(id) * 4u)   /* multiples of 4, as NT's */
#define BEER_PROC_ID(handle) (((u32)(handle) - BEER_PROC_HANDLE_BASE) / 4u)
#define BEER_MAX_SNAPS 32
#define BEER_SNAP_MAX_ENTRIES 128

typedef struct { int used; pid_t pid; int child; int exited; u32 exit_code; u64 control, cycles; } BeerProc;
static BeerProc g_procs[BEER_MAX_PROCS];
static pthread_mutex_t g_proc_mtx = PTHREAD_MUTEX_INITIALIZER;

typedef struct { u32 pid, ppid; char name[260]; } BeerProcEntry;
#define BEER_SNAP_MAX_THREADS 512
typedef struct { int used, count, next; BeerProcEntry entries[BEER_SNAP_MAX_ENTRIES]; u32 tids[BEER_SNAP_MAX_THREADS]; int tcount, tnext; } BeerSnapshot;
static BeerSnapshot g_snaps[BEER_MAX_SNAPS];

static BeerProc *beer_proc_from_handle(u64 h)
{
    u32 hv = (u32)h;
    if (h >> 32 || (hv & 0xFF000000u) != BEER_PROC_HANDLE_BASE) return NULL;
    u32 id = BEER_PROC_ID(hv);
    return !(hv & 3u) && id < BEER_MAX_PROCS && g_procs[id].used ? &g_procs[id] : NULL;
}

static BeerSnapshot *beer_snap_from_handle(u64 h)
{
    u32 hv = (u32)h;
    if (h >> 32 || (hv & 0xFF000000u) != BEER_SNAP_HANDLE_BASE) return NULL;
    u32 id = hv - BEER_SNAP_HANDLE_BASE;
    return id < BEER_MAX_SNAPS && g_snaps[id].used ? &g_snaps[id] : NULL;
}

static u64 beer_proc_alloc(pid_t pid, int child)
{
    pthread_mutex_lock(&g_proc_mtx);
    for (u32 id = 0; id < BEER_MAX_PROCS; ++id) {
        if (g_procs[id].used) continue;
        g_procs[id] = (BeerProc){ .used = 1, .pid = pid, .child = child };
        pthread_mutex_unlock(&g_proc_mtx);
        return (u64)BEER_PROC_HANDLE(id);
    }
    pthread_mutex_unlock(&g_proc_mtx);
    g_last_error = 4;   /* ERROR_TOO_MANY_OPEN_FILES */
    return 0;
}

/* A new handle to process `pid`. When it is a Beer child we hold a handle to, the new one shares its control channel, so
 * its exit code, TerminateProcess and remote operations keep working after the first handle is closed. */
static u64 beer_proc_open(pid_t pid)
{
    const u64 handle = beer_proc_alloc(pid, 0);
    if (!handle) return 0;
    BeerProc *p = &g_procs[BEER_PROC_ID(handle)];
    pthread_mutex_lock(&g_proc_mtx);
    for (u32 id = 0; id < BEER_MAX_PROCS; ++id)
        if (g_procs[id].used && g_procs[id].pid == pid && g_procs[id].control && beer_child_retain(g_procs[id].control)) {
            p->child = 1;
            p->control = g_procs[id].control;
            break;
        }
    pthread_mutex_unlock(&g_proc_mtx);
    return handle;
}
static u64 beer_proc_duplicate(u64 handle)
{
    BeerProc *p = beer_proc_from_handle(handle);
    return p ? beer_proc_open(p->pid) : 0;
}

static int beer_proc_handle_pid(u64 handle)
{
    BeerProc *p = beer_proc_from_handle(handle);
    return p ? (int)p->pid : -1;
}

/* Refreshes p->exited / p->exit_code; returns 1 when the process has ended. */
static int beer_proc_exited(BeerProc *p)
{
    pthread_mutex_lock(&g_proc_mtx);
    if (!p->exited) {
        if (p->control) {
            p->exited = beer_child_poll(p->control, &p->exit_code) == 1;
            int exited = p->exited;
            pthread_mutex_unlock(&g_proc_mtx);
            return exited;
        }
        int status = 0;
        pid_t r = p->child ? waitpid(p->pid, &status, WNOHANG) : 0;
        if (r == p->pid) {
            p->exited = 1;
            p->exit_code = WIFEXITED(status) ? (u32)WEXITSTATUS(status) : 0xC0000005u;
        } else if (r < 0 || (!p->child && kill(p->pid, 0) != 0)) {
            p->exited = 1;
            p->exit_code = 0;
        } else if (!p->child) {
            /* A zombie that is not ours still answers kill(0); /proc tells them apart. */
            char path[64], line[256];
            snprintf(path, sizeof(path), "/proc/%d/stat", (int)p->pid);
            FILE *f = fopen(path, "r");
            if (f) {
                if (fgets(line, sizeof(line), f)) {
                    char *close = strrchr(line, ')');
                    if (close && close[1] == ' ' && close[2] == 'Z') p->exited = 1;
                }
                fclose(f);
            }
        }
    }
    int exited = p->exited;
    pthread_mutex_unlock(&g_proc_mtx);
    return exited;
}

/* Wait hooks: (u64)-2 / -2 mean "not a process handle". */
static u64 beer_proc_wait(u64 h, u32 ms)
{
    BeerProc *p = beer_proc_from_handle(h);
    if (!p) return (u64)-2;
    u64 waited = 0;
    while (!beer_proc_exited(p)) {
        if (ms != 0xFFFFFFFFu && waited >= ms) return 0x102u;      /* WAIT_TIMEOUT */
        struct timespec delay = {0, 2000000L};
        nanosleep(&delay, NULL);
        waited += 2;
    }
    return 0;
}

static int beer_proc_poll(u64 h)
{
    BeerProc *p = beer_proc_from_handle(h);
    if (!p) return -2;
    return beer_proc_exited(p);
}

/* Returns 1 when <h> was another process (killed) or a handle this module owns. */
static int beer_proc_terminate(u64 h, u32 code)
{
    BeerProc *p = beer_proc_from_handle(h);
    if (!p) { g_last_error = 6; return 0; }
    beer_pipe_event("terminate child", h, p->pid, 1);
    if (p->control) {
        int error = beer_child_terminate(p->control, code);
        if (error) { g_last_error = error; return 0; }
        return 1;
    }
    if (p->pid == getpid()) _exit((int)code);
    if (kill(p->pid, SIGKILL)) { g_last_error = 5; return 0; }
    return 1;
}

static int beer_proc_close(u64 h)
{
    BeerProc *p = beer_proc_from_handle(h);
    if (p) {
        pthread_mutex_lock(&g_proc_mtx);
        if (p->control) beer_child_release(p->control);
        if (p->child && !p->exited) {
            /* The child keeps running; reap it later through a detached waiter-less zombie at worst. */
        }
        p->used = 0;
        pthread_mutex_unlock(&g_proc_mtx);
        return 1;
    }
    BeerSnapshot *s = beer_snap_from_handle(h);
    if (s) { s->used = 0; return 1; }
    return 0;
}

/* ---- CreateProcess ---- */
static char **g_loader_argv;
static int g_loader_argc;
static void beer_proc_save_args(int argc, char **argv) { g_loader_argc = argc; g_loader_argv = argv; }

static void beer_proc_utf16_to_utf8(const u16 *w, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; w && w[i] && o + 4 < cap; ++i) {
        u32 c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00);
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else { out[o++] = (char)(0xF0 | (c >> 18)); out[o++] = (char)(0x80 | ((c >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = 0;
}

static u64 __attribute__((ms_abi)) impl_WriteFile(u64 h, const void *buf, u32 n, u32 *written, u64 ov);

/* Console utilities games shell out to for machine/user fingerprints (whoami, hostname). There is no Windows system directory
 * to run them from, so they are answered in-process: the text goes to the redirected stdout handle (STARTF_USESTDHANDLES) and
 * the "process" is born exited with code 0. Returns 0 when <name> is not one of them, -1 on failure, 1 when answered. */
static int beer_taskkill(const char *command_line, char *text, size_t size, u32 *exit_code);

static int beer_builtin_console_tool(const char *name, const char *command_line, const u8 *startup, u8 *info)
{
    const char *base = name;
    for (const char *c = name; *c; ++c) if (*c == '\\' || *c == '/') base = c + 1;
    char tool[32];
    size_t n = 0;
    for (; base[n] && n < sizeof(tool) - 1; ++n) tool[n] = (char)((base[n] >= 'A' && base[n] <= 'Z') ? base[n] + 32 : base[n]);
    tool[n] = 0;
    if (n > 4 && !strcmp(tool + n - 4, ".exe")) tool[n - 4] = 0;

    char host[256] = "beer";
    if (gethostname(host, sizeof(host) - 1) != 0) snprintf(host, sizeof(host), "beer");
    host[sizeof(host) - 1] = 0;
    for (char *c = host; *c; ++c) if (*c == '.') { *c = 0; break; }

    char text[2048];
    u32 exit_code = 0;
    if (!strcmp(tool, "hostname")) snprintf(text, sizeof(text), "%s\r\n", host);
    else if (!strcmp(tool, "taskkill")) { if (!beer_taskkill(command_line, text, sizeof(text), &exit_code)) return 0; }
    else if (!strcmp(tool, "whoami")) {
        char lower[256];
        size_t i = 0;
        for (; host[i] && i < sizeof(lower) - 1; ++i) lower[i] = (char)((host[i] >= 'A' && host[i] <= 'Z') ? host[i] + 32 : host[i]);
        lower[i] = 0;
        snprintf(text, sizeof(text), "%s\\player\r\n", lower);
    } else return 0;

    const u32 flags = startup ? *(const u32 *)(startup + 60) : 0;
    if ((flags & 0x100u) && startup) {
        u64 out = *(const u64 *)(startup + 88);
        u32 written = 0;
        if (out && out != (u64)-1) impl_WriteFile(out, text, (u32)strlen(text), &written, 0);
    }
    u64 process = beer_proc_alloc(getpid(), 0);
    u64 thread = event_alloc(1, 1);
    if (!process) return -1;
    g_procs[BEER_PROC_ID(process)].exited = 1;
    g_procs[BEER_PROC_ID(process)].exit_code = exit_code;
    if (info) {
        memcpy(info + 0, &process, 8);
        memcpy(info + 8, &thread, 8);
        u32 id = (u32)getpid() + 1;
        memcpy(info + 16, &id, 4);
        memcpy(info + 20, &id, 4);
    }
    fprintf(stderr, "[PROCESS] %s answered in-process\n", tool);
    g_last_error = 0;
    return 1;
}

/* ---- Named pipes (unix stream sockets) ---- */
/* shared: a child process holds the listening socket too (inherited instance), so the socket path stays when this
 * process lets go of it. */
typedef struct { int used, fd, refs, shared; char name[128]; char path[320]; } BeerPipeListener;
typedef struct { u8 is_pipe, server, connected, nowait; int listener; } BeerPipeInfo;
#define BEER_PIPE_LISTENERS 1024            /* Chromium keeps one or more per child process */
static BeerPipeListener g_pipe_listeners[BEER_PIPE_LISTENERS];
static BeerPipeInfo g_pipe_info[MAX_FHANDLES];
static pthread_mutex_t g_pipe_mtx = PTHREAD_MUTEX_INITIALIZER;

enum { BEER_EXTENDED_STARTUPINFO = 0x80000, BEER_STARTUPINFOEX64_SIZE = 112,
       BEER_ATTR_HANDLE_LIST = 0x20002, BEER_ATTR_MAX = 64 };
#define BEER_ATTR_LIST_MAGIC UINT64_C(0x4250524f43415454)
typedef struct { u64 attribute, value, size; } BeerProcessAttribute;
typedef struct {
    u64 magic;
    u32 capacity, count;
    BeerProcessAttribute entries[];
} BeerProcessAttributeList;
typedef struct { u32 count; u64 handles[BEER_MAX_INHERITABLE]; } BeerHandleList;

static int beer_process_read(const void *source, void *target, size_t size)
{
    struct iovec local = {target, size}, remote = {(void *)source, size};
    return source && process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

/* The loader's built-in redirected standard streams are backed by host fd 0/1/2.
 * Unlike a console pseudo handle, a disk/pipe stream can be inherited. */
static int beer_inheritable_std_fd(u64 handle)
{
    if (handle > (u64)-10 || handle < (u64)-12) return -1;
    int fd = (int)((u64)-10 - handle);
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    return S_ISREG(st.st_mode) || S_ISBLK(st.st_mode) || S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode) ? fd : -1;
}

static u64 __attribute__((ms_abi, target("sse2")))
beer_InitializeProcThreadAttributeList(BeerProcessAttributeList *list, u32 count,
                                       u32 flags, size_t *size)
{
    if (!size || flags || !count || count > BEER_ATTR_MAX) { g_last_error = 87; return 0; }
    const size_t required = sizeof(*list) + count * sizeof(BeerProcessAttribute);
    const size_t capacity = list ? *size : 0;
    *size = required;
    if (!list || capacity < required) { g_last_error = 122; return 0; }
    memset(list, 0, required);
    list->magic = BEER_ATTR_LIST_MAGIC;
    list->capacity = count;
    return 1;
}

static int beer_process_attribute_header(const BeerProcessAttributeList *list)
{
    return list->magic == BEER_ATTR_LIST_MAGIC && list->capacity &&
           list->capacity <= BEER_ATTR_MAX && list->count <= list->capacity;
}

static u64 __attribute__((ms_abi))
beer_UpdateProcThreadAttribute(BeerProcessAttributeList *list, u32 flags, u64 attribute,
                               const void *value, size_t size, void *previous, size_t *returned)
{
    if (!list || !beer_process_attribute_header(list) || flags || previous || returned) {
        g_last_error = 87;
        return 0;
    }
    /* Process hardening attributes (mitigation policy, child-process policy, Win32k filter, desktop-app policy, job list,
     * protection level, preferred node) describe restrictions Beer does not enforce: accepted, with no effect.
     * Chromium sets the mitigation policy on every child process it starts. */
    if (attribute == 0x20007 || attribute == 0x2000E || attribute == 0x2000F || attribute == 0x20010 ||
        attribute == 0x20012 || attribute == 0x2000D || attribute == 0x2000B || attribute == 0x20004)
        return value ? 1 : (g_last_error = 87, 0);
    if (attribute != BEER_ATTR_HANDLE_LIST) { g_last_error = 50; return 0; }
    if (!value || !size || size % sizeof(u64) || size > BEER_MAX_INHERITABLE * sizeof(u64)) {
        g_last_error = 87;
        return 0;
    }
    for (u32 i = 0; i < list->count; ++i)
        if (list->entries[i].attribute == attribute) { g_last_error = 183; return 0; }
    if (list->count == list->capacity) { g_last_error = 122; return 0; }
    /* Windows requires the attribute value to stay alive until list deletion. */
    list->entries[list->count++] = (BeerProcessAttribute){attribute, (uintptr_t)value, size};
    return 1;
}

static void __attribute__((ms_abi)) beer_DeleteProcThreadAttributeList(BeerProcessAttributeList *list)
{
    if (list) list->magic = 0; /* the caller still owns the buffer */
}

/* A successful return with *selected == NULL means regular inheritance. */
static int beer_startup_handle_list(const u8 *startup, u32 flags, int inherit,
                                    BeerHandleList *snapshot, const BeerHandleList **selected)
{
    *selected = NULL;
    if (!(flags & BEER_EXTENDED_STARTUPINFO)) return 1;
    u32 cb;
    const BeerProcessAttributeList *list;
    if (!beer_process_read(startup, &cb, sizeof(cb)) || cb != BEER_STARTUPINFOEX64_SIZE ||
        !beer_process_read(startup + 104, &list, sizeof(list))) return 0;
    if (!list) return 1;
    BeerProcessAttributeList header;
    if (!beer_process_read(list, &header, sizeof(header)) || !beer_process_attribute_header(&header)) return 0;
    if (!header.count) return 1;
    BeerProcessAttribute entry;
    if (header.count != 1 || !inherit || !beer_process_read(list->entries, &entry, sizeof(entry)) ||
        entry.attribute != BEER_ATTR_HANDLE_LIST || !entry.size || entry.size % sizeof(u64) ||
        entry.size > sizeof(snapshot->handles) ||
        !beer_process_read((const void *)(uintptr_t)entry.value, snapshot->handles, entry.size)) return 0;
    snapshot->count = (u32)(entry.size / sizeof(u64));
    for (u32 i = 0; i < snapshot->count; ++i) {
        const u64 h = snapshot->handles[i];
        if (!h || h >= UINT64_MAX - 1 ||
            (!handle_is_inheritable(h) && beer_inheritable_std_fd(h) < 0)) return 0;
        for (u32 j = 0; j < i; ++j) if (snapshot->handles[j] == h) return 0;
    }
    *selected = snapshot;
    return 1;
}

/* ---- Handle inheritance across processes ----
 * CreateProcess(bInheritHandles=TRUE) hands every handle marked inheritable to the child under the same value, as
 * Windows does. Each Win32 process is its own loader, so the objects are carried over host mechanisms:
 *   events          -> the event moves to a shared page (memfd) both processes map; futex waits across processes;
 *   files, pipes    -> the descriptor itself (a named-pipe server instance brings its listening socket);
 *   sections        -> the shared backing descriptor and section access metadata;
 *   process handles -> the process id.
 * The child learns them from BEER_INHERITED_HANDLES ("E:handle:fd:manual", "F:handle:fd:pipe:server:connected:
 * nowait + 2 * overlapped:path", "P:handle:pid", comma separated) and installs them before the program starts (beer_inherit_install).
 * Legacy inheritance uses high child fds. Explicit lists pack fds from 3 so the final spawn action can
 * close all ambient fds above the explicitly placed handles and private control socket. Handle kinds without a host
 * counterpart (threads, mutexes, semaphores) are not carried over and are reported. */
#define BEER_INHERIT_FD_BASE 500
#define BEER_INHERIT_PIN_BASE (BEER_INHERIT_FD_BASE + BEER_MAX_INHERITABLE + 32)
/* The host descriptor a 32-bit program made its standard stream `i` (MSVCRT _dup2 onto 0/1/2 also sets the process's
 * standard handle, which a child started by CreateProcess gets), or -1 for the loader's own (wow32.inc). */
static int w32_child_std_fd(int i);
static int w32_child_std_dup(int i);
typedef struct {
    char *env;
    posix_spawn_file_actions_t actions;
    int actions_ready;
    int pin_base, control_destination;
    int pinned[BEER_MAX_INHERITABLE];
    u32 pinned_count;
} BeerInherit;

static int beer_inherit_add_fd(BeerInherit *inherit, int fd, int destination, int strict)
{
    if (strict) {
        /* Pin the backing until spawn, outside the range of child dup2 targets. */
        fd = fcntl(fd, F_DUPFD_CLOEXEC, inherit->pin_base);
        if (fd < 0) return 0;
        inherit->pinned[inherit->pinned_count++] = fd;
    }
    return posix_spawn_file_actions_adddup2(&inherit->actions, fd, destination) == 0;
}

/* A handle's cross-process form (see above), naming its descriptor `number`: 1 with *fd the descriptor to pass (-1 for
 * none; the caller closes it when *owned), 0 when this kind of handle has none, -1 for an invalid handle. */
static int beer_handle_describe(u64 h, int number, int minimum_fd, char *entry, size_t size, int *fd, int *owned)
{
    *fd = -1;
    *owned = 0;
    const int eid = event_id_from_handle(h);
    if (eid >= 0) {
        *fd = event_make_shared(eid);
        if (*fd < 0) return -1;
        snprintf(entry, size, "E:%llx:%d:%d", (unsigned long long)h, number, g_events[eid].manual_reset);
        return 1;
    }
    const int file = fh_get(h);
    if (file >= 0) {
        const u32 id = fh_index(h);
        const BeerPipeInfo *pipe = &g_pipe_info[id];
        const char *path = "";
        if (pipe->is_pipe && pipe->server) {
            pthread_mutex_lock(&g_pipe_mtx);
            g_pipe_listeners[pipe->listener].shared = 1;
            path = g_pipe_listeners[pipe->listener].path;
            pthread_mutex_unlock(&g_pipe_mtx);
        }
        /* The guest-visible name travels hex encoded (it holds ':' and possibly ','). */
        char guest_hex[2 * 520 + 1] = "";
        pthread_mutex_lock(&g_fh_mtx);
        for (size_t k = 0; g_fh_guest_path[id][k] && k < 520; ++k)
            snprintf(guest_hex + 2 * k, 3, "%02x", (u8)g_fh_guest_path[id][k]);
        pthread_mutex_unlock(&g_fh_mtx);
        *fd = file;
        snprintf(entry, size, "F:%llx:%d:%d:%d:%d:%d:%s:%s", (unsigned long long)h, number, pipe->is_pipe, pipe->server,
                 pipe->connected, pipe->nowait | (fh_is_async(h) ? 2 : 0), guest_hex, path);
        return 1;
    }
    const int pid = h == (u64)-1 ? (int)getpid() : beer_proc_handle_pid(h);
    if (pid > 0) {
        snprintf(entry, size, "P:%llx:%d", (unsigned long long)h, pid);
        return 1;
    }
    BeerSectionTransfer section;
    const int exported = beer_nt_section_export(h, minimum_fd, fd, &section);
    if (exported <= 0) return exported;
    *owned = 1;
    snprintf(entry, size, "S:%llx:%d:%zu:%x:%x:%x:%u", (unsigned long long)h, number, section.size, section.protection,
             section.attributes, section.access, section.restricted);
    return 1;
}

/* Return a Win32 error, or zero when the spawn actions are ready. */
static u32 beer_inherit_prepare(BeerInherit *inherit, const BeerHandleList *selected, const u64 *standard)
{
    memset(inherit, 0, sizeof(*inherit));
    if (posix_spawn_file_actions_init(&inherit->actions) != 0) return 8;
    inherit->actions_ready = 1;
    size_t cap = 65536, used = 0;
    inherit->env = malloc(cap);
    if (!inherit->env) return 8;
    used += (size_t)snprintf(inherit->env, cap, "BEER_INHERITED_HANDLES=");
    u64 handles[BEER_MAX_INHERITABLE];
    u32 count;
    if (selected) {
        count = selected->count;
        memcpy(handles, selected->handles, count * sizeof(*handles));
    } else {
        pthread_mutex_lock(&g_inheritable_mtx);
        count = g_inheritable_count;
        memcpy(handles, g_inheritable, count * sizeof(*handles));
        pthread_mutex_unlock(&g_inheritable_mtx);
    }
    int next_fd = selected ? BEER_CHILD_TRANSFER_BASE : BEER_INHERIT_FD_BASE, entries = 0;
    /* Include the control destination: no dup2 may overwrite a later source. */
    inherit->pin_base = selected ? next_fd + (int)count + 1 : BEER_INHERIT_PIN_BASE;
    for (u32 i = 0; i < count; ++i) {
        if (used + 1600 >= cap) {
            if (selected) return 8;
            break;
        }
        const u64 h = handles[i];
        char entry[1500];
        entry[0] = 0;
        int std_fd = selected ? beer_inheritable_std_fd(h) : -1;
        if (std_fd >= 0) {
            if (!beer_inherit_add_fd(inherit, std_fd, std_fd, 1)) return 8;
            continue;
        }
        int fd, owned;
        const int described = beer_handle_describe(h, next_fd, inherit->pin_base, entry, sizeof(entry), &fd, &owned);
        if (described <= 0) {
            fprintf(stderr, "[PROCESS] inheritable handle 0x%llx has no cross-process form\n", (unsigned long long)h);
            if (selected) return described < 0 ? 6 : 50;
            continue;
        }
        if (fd >= 0) {
            if (owned) inherit->pinned[inherit->pinned_count++] = fd;
            if (!beer_inherit_add_fd(inherit, fd, next_fd, selected != NULL && !owned)) {
                if (selected || owned) return 8;
                continue;
            }
            ++next_fd;
        }
        used += (size_t)snprintf(inherit->env + used, cap - used, "%s%s", entries++ ? "," : "", entry);
    }
    if (standard) {
        u64 slots[3] = {0};
        for (unsigned i = 0; i < 3; ++i) {
            const u64 h = standard[i];
            if (h == (u64)-1) slots[i] = h;
            for (u32 j = 0; j < count; ++j)
                if (handles[j] == h) slots[i] = h;
        }
        snprintf(inherit->env + used, cap - used, "%sT:%llx:%llx:%llx", entries ? "," : "",
                 (unsigned long long)slots[0], (unsigned long long)slots[1], (unsigned long long)slots[2]);
    }
    fprintf(stderr, "[PROCESS] handing %d inherited handle(s) to the child: %s\n", entries,
            inherit->env + strlen("BEER_INHERITED_HANDLES="));
    inherit->control_destination = selected ? next_fd : -1;
    return 0;
}

/* Finalize after all other spawn actions; never enumerate the parent's fd table,
 * which would miss descriptors another thread opens between enumeration and spawn. */
static u32 beer_process_prepare_child(BeerChildLaunch *launch, posix_spawn_file_actions_t *actions,
                                      const BeerInherit *selected)
{
    if (!selected)
        return beer_child_prepare(launch, actions, BEER_INHERIT_FD_BASE + BEER_MAX_INHERITABLE + 16, -1) ? 0 : 8;
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 34)
    const int destination = selected->control_destination;
    if (!beer_child_prepare(launch, actions, selected->pin_base, destination)) return 8;
    if (posix_spawn_file_actions_addclosefrom_np(actions, destination + 1)) {
        beer_child_discard(launch);
        return 8;
    }
    return 0;
#else
    return 50; /* Do not spawn with ambient fds if close-from is unavailable. */
#endif
#else
    return 50;
#endif
}
static void beer_inherit_release(BeerInherit *inherit)
{
    if (inherit->actions_ready) posix_spawn_file_actions_destroy(&inherit->actions);
    for (u32 i = 0; i < inherit->pinned_count; ++i) close(inherit->pinned[i]);
    free(inherit->env);
}
/* The parent's environment, without an inherited-handle list or image name of its own, plus `extra` and `image`
 * (each may be NULL). */
static char **beer_inherit_environment(const char *extra, const char *image)
{
    size_t n = 0;
    while (environ[n]) ++n;
    char **env = calloc(n + 8, sizeof(*env));
    if (!env) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; ++i)
        if (strncmp(environ[i], "BEER_INHERITED_HANDLES=", 23) &&
            strncmp(environ[i], BEER_CHILD_ENV, strlen(BEER_CHILD_ENV)) &&
            strncmp(environ[i], "_BEER_PRIMARY_TOKEN=", 20) &&
            strncmp(environ[i], "_BEER_IMAGE_NAME=", 17) &&
            strncmp(environ[i], "_BEER_GUEST_STDOUT=", 19) &&
            strncmp(environ[i], "_BEER_WINDOWS=", 14) &&
            strncmp(environ[i], "_BEER_INHERIT_CWD=", 18)) env[k++] = environ[i];
    char *windows = beer_shared_windows_env();
    if (windows) env[k++] = windows;
    if (extra) env[k++] = (char *)extra;
    if (image) env[k++] = (char *)image;
    env[k++] = beer_process_elevated() ? "_BEER_PRIMARY_TOKEN=1" : "_BEER_PRIMARY_TOKEN=0";
    if (w32_child_std_fd(1) >= 0) env[k++] = "_BEER_GUEST_STDOUT=1";   /* the child's stdout is a redirected stream */
    env[k++] = "_BEER_INHERIT_CWD=1";   /* keep the directory it is spawned in (lpCurrentDirectory or ours) */
    env[k] = NULL;
    return env;
}

/* Installs one described handle. received < 0: an inherited one, at its original value, with the descriptor number in
 * the description. Otherwise `received` is the descriptor and the handle gets a value of this process's own (process
 * descriptions have no descriptor: pass INT_MAX). Returns the handle, or 0 with a received descriptor still open. */
static u64 beer_handle_install(const char *item, int received)
{
    unsigned long long h = 0;
    int fd = -1, a = 0, b = 0, c = 0, d = 0, pid = 0, consumed = 0;
    const int inherited = received < 0;
    BeerSectionTransfer section;
    if (item[0] == 'E' && sscanf(item, "E:%llx:%d:%d", &h, &fd, &a) == 3)
        return !inherited ? event_adopt_shared(received, a) : event_install_shared(h, fd, a) ? h : 0;
    if (item[0] == 'S' && sscanf(item, "S:%llx:%d:%zu:%x:%x:%x:%u", &h, &fd, &section.size, &section.protection,
                                 &section.attributes, &section.access, &section.restricted) == 7) {
        if (!inherited) return beer_nt_section_adopt(received, &section);
        if (fd < BEER_CHILD_TRANSFER_BASE || fd >= BEER_INHERIT_FD_BASE + BEER_MAX_INHERITABLE) return 0;
        if (!beer_nt_section_install(h, fd, &section)) { close(fd); return 0; }
        handle_set_inheritable(h, 1);
        return h;
    }
    if (item[0] == 'F' && sscanf(item, "F:%llx:%d:%d:%d:%d:%d:%n", &h, &fd, &a, &b, &c, &d, &consumed) == 6) {
        const char *guest_hex = item + consumed, *colon = strchr(guest_hex, ':');
        const size_t hex_len = colon ? (size_t)(colon - guest_hex) : strlen(guest_hex);
        char guest[521];
        size_t k = 0;
        for (; 2 * k + 1 < hex_len && k + 1 < sizeof(guest); ++k) {
            unsigned v = 0;
            sscanf(guest_hex + 2 * k, "%2x", &v);
            guest[k] = (char)v;
        }
        guest[k] = 0;
        if (inherited) {
            if (!fh_handle_in_range(h)) return 0;
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            const u32 id = fh_index(h);
            pthread_mutex_lock(&g_fh_mtx);
            g_fh_used[id] = 1;
            g_fh_fd[id] = fd;
            snprintf(g_fh_guest_path[id], sizeof(g_fh_guest_path[id]), "%s", guest);
            g_fh_host_path[id][0] = 0;
            pthread_mutex_unlock(&g_fh_mtx);
        } else {
            fd = received;
            char link[64], host[PATH_MAX] = "";
            snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
            const ssize_t length = a ? 0 : readlink(link, host, sizeof(host) - 1);
            host[length > 0 ? length : 0] = 0;
            h = fh_alloc(fd, guest, host[0] == '/' ? host : "");
            if (h == INVALID_HANDLE_VALUE64) return 0;
        }
        const u32 id = fh_index(h);
        __atomic_store_n(&g_fh_async[id], (d & 2) != 0, __ATOMIC_RELAXED);
        BeerPipeInfo *pipe = &g_pipe_info[id];
        memset(pipe, 0, sizeof(*pipe));
        pipe->is_pipe = (u8)a; pipe->server = (u8)b; pipe->connected = (u8)c; pipe->nowait = (u8)(d & 1);
        if (a) signal(SIGPIPE, SIG_IGN);
        if (a && b) {                                   /* server instance: adopt the listening socket */
            const char *path = colon ? colon + 1 : "";
            pthread_mutex_lock(&g_pipe_mtx);
            int slot = -1;
            for (int l = 0; l < (int)(sizeof(g_pipe_listeners) / sizeof(*g_pipe_listeners)) && slot < 0; ++l)
                if (!g_pipe_listeners[l].used) slot = l;
            if (slot >= 0) {
                BeerPipeListener *l = &g_pipe_listeners[slot];
                memset(l, 0, sizeof(*l));
                l->used = 1; l->refs = 1; l->shared = 1;
                l->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
                snprintf(l->path, sizeof(l->path), "%s", path);
                /* the pipe's key, so further instances of the same name join this listener */
                const char *key = strrchr(path, '/');
                key = key && !strncmp(key, "/pipe-", 6) ? key + 6 : "";
                snprintf(l->name, sizeof(l->name), "%.*s", (int)(strlen(key) > 5 ? strlen(key) - 5 : 0), key);
                pipe->listener = slot;
            }
            pthread_mutex_unlock(&g_pipe_mtx);
        }
        return h;
    }
    if (item[0] == 'P' && sscanf(item, "P:%llx:%d", &h, &pid) == 2) {
        if (!inherited) return beer_proc_open(pid);
        const u32 id = BEER_PROC_ID(h);
        if (((u32)h & 0xFF000000u) != BEER_PROC_HANDLE_BASE || ((u32)h & 3u) || id >= BEER_MAX_PROCS) return 0;
        pthread_mutex_lock(&g_proc_mtx);
        g_procs[id] = (BeerProc){ .used = 1, .pid = (pid_t)pid, .child = 0 };
        pthread_mutex_unlock(&g_proc_mtx);
        return h;
    }
    return 0;
}

/* Child side: installs the handles the parent passed, at their original values. Runs before the program starts. */
static void beer_inherit_install(void)
{
    const char *list = getenv("BEER_INHERITED_HANDLES");
    if (!list || !*list) return;
    char *copy = strdup(list);
    if (!copy) return;
    int installed = 0;
    for (char *save = NULL, *item = strtok_r(copy, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
        unsigned long long in = 0, out = 0, err = 0;
        if (item[0] == 'T' && sscanf(item, "T:%llx:%llx:%llx", &in, &out, &err) == 3) {
            const u64 standard[] = {in, out, err};
            g_startup_standard_flags = 0x100; /* STARTF_USESTDHANDLES */
            memcpy(g_startup_standard_handles, standard, sizeof(standard));
            for (unsigned i = 0; i < 3; ++i)
                *beer_standard_handle_slot(i) = standard[i];
        } else if (beer_handle_install(item, -1)) installed++;
    }
    free(copy);
    fprintf(stderr, "[PROCESS] installed %d inherited handle(s)\n", installed);
    unsetenv("BEER_INHERITED_HANDLES");
}

#include "beer_cmd.inc"

/* cmd.exe (any directory, any case): Beer's interpreter in platform/beer_cmd.inc. */
static int beer_is_cmd_exe(const char *token)
{
    const char *base = token;
    for (const char *c = token; *c; ++c) if (*c == '\\' || *c == '/') base = c + 1;
    return !strcasecmp(base, "cmd.exe") || !strcasecmp(base, "cmd");
}

/* A Windows command line holds up to 32767 UTF-16 characters, up to 3 UTF-8 bytes each. Minecraft's java line is
 * ~14 KB; the former 8 KB buffers cut it inside the classpath and java printed its usage. Heap buffers (too large for
 * guest thread stacks), freed on every return through the cleanup attribute. */
#define BEER_CMDLINE_UTF8_MAX (32767u * 3u + 1u)
static void beer_free_charp(char **p) { free(*p); }
#define BEER_AUTOFREE __attribute__((cleanup(beer_free_charp)))

/* STARTUPINFO.lpDesktop must not silently fall back to the interactive desktop. */
static u32 beer_startup_desktop_error(const u8 *startup, int wide)
{
    u32 cb;
    u64 desktop;
    if (!beer_process_read(startup, &cb, sizeof(cb)) || cb < 104 ||
        !beer_process_read(startup + 16, &desktop, sizeof(desktop))) return 87;
    if (!desktop) return 0;

    char name[sizeof("WinSta0\\Default")];
    const size_t unit = wide ? sizeof(u16) : sizeof(char);
    if (desktop > UINTPTR_MAX - sizeof(name) * unit) return 87;
    for (size_t i = 0; i < sizeof(name); ++i) {
        u16 c = 0;
        if (!beer_process_read((const void *)(uintptr_t)(desktop + i * unit), &c, unit)) return 87;
        if (c > 127) return 50;
        name[i] = (char)c;
        if (!c) return !i || !strcasecmp(name, "Default") || !strcasecmp(name, "WinSta0\\Default") ? 0 : 50;
    }
    return 50;
}

static u64 beer_create_process_in(const char *application, const char *command_line, u32 flags, u8 *info,
                                  const u8 *startup, int inherit_handles, const char *directory, int wide);
static u64 beer_create_process(const char *application, const char *command_line, u32 flags, u8 *info, const u8 *startup,
                               int inherit_handles, const char *directory, int wide)
{
    const u64 ok = beer_create_process_in(application, command_line, flags, info, startup, inherit_handles, directory, wide);
    if (!ok)
        fprintf(stderr, "[PROCESS] CreateProcess failed (error %u): app=%s cmd=%s\n", g_last_error,
                application ? application : "(null)", command_line ? command_line : "(null)");
    return ok;
}
static u64 beer_create_process_in(const char *application, const char *command_line, u32 flags, u8 *info,
                                  const u8 *startup, int inherit_handles, const char *directory, int wide)
{
    char token[PATH_MAX];
    if (!info) { g_last_error = 87; return 0; }
    memset(info, 0, 24);
    const u32 desktop_error = beer_startup_desktop_error(startup, wide);
    if (desktop_error) { g_last_error = desktop_error; return 0; }
    BeerHandleList handle_snapshot;
    const BeerHandleList *selected;
    if (!beer_startup_handle_list(startup, flags, inherit_handles, &handle_snapshot, &selected)) {
        g_last_error = 87;
        return 0;
    }
    token[0] = 0;
    if (application && *application) {
        snprintf(token, sizeof(token), "%s", application);
    } else if (command_line) {
        const char *p = command_line;
        while (*p == ' ' || *p == '\t') ++p;
        size_t n = 0;
        if (*p == '"') {
            for (++p; *p && *p != '"' && n + 1 < sizeof(token); ++p) token[n++] = *p;
        } else {
            for (; *p && *p != ' ' && *p != '\t' && n + 1 < sizeof(token); ++p) token[n++] = *p;
        }
        token[n] = 0;
    }
    if (!token[0]) { g_last_error = 87; return 0; }
    {
        /* In-process console emulation cannot honour a suspended primary thread. */
        const char *base = beer_path_basename(token);
        if ((selected || (flags & 4u)) && (!strcasecmp(base, "hostname") || !strcasecmp(base, "hostname.exe") ||
                            !strcasecmp(base, "whoami") || !strcasecmp(base, "whoami.exe"))) {
            g_last_error = 50;
            return 0;
        }
        int tool = beer_builtin_console_tool(token, command_line, startup, info);
        if (tool) return tool > 0;
    }

    char host[PATH_MAX];
    struct stat st;
    int found = 0;
    int is_cmd = beer_is_cmd_exe(token);
    if (is_cmd) found = 1;
    for (int attempt = 0; attempt < 2 && !found; ++attempt) {
        char candidate[PATH_MAX];
        snprintf(candidate, sizeof(candidate), attempt ? "%s.exe" : "%s", token);
        if (resolve_windows_host_path(candidate, host, sizeof(host)) && stat(host, &st) == 0 && S_ISREG(st.st_mode))
            found = 1;
    }
    if (!found) { g_last_error = 2; return 0; }        /* ERROR_FILE_NOT_FOUND */
    /* A batch file: Windows CreateProcess runs it as "cmd.exe /c <command line>" (FitGirl's ISDone ISExec starts
     * work\build02.bat that way; ERROR_BAD_EXE_FORMAT there made the installer roll the whole install back). */
    int is_batch = 0;
    if (!is_cmd) {
        const char *dot = strrchr(host, '.');
        if (dot && !strchr(dot, '/') && (!strcasecmp(dot, ".bat") || !strcasecmp(dot, ".cmd"))) is_batch = is_cmd = 1;
    }
    /* A program named relative to this process's directory: the child may start in lpCurrentDirectory instead, so
     * it gets the absolute path (rz-1.03.7-stdio.exe of FitGirl installers, started by bare name). */
    if (!is_cmd && host[0] != '/') {
        char absolute[PATH_MAX];
        if (realpath(host, absolute)) snprintf(host, sizeof(host), "%s", absolute);
    }
    /* The file name as the caller spelled it: Windows reports that spelling (GetModuleFileName) even when the file on
     * disk differs in case, and programs derive names from it (FitGirl's CLS-srep_x64.exe opens the events
     * IOEvent_CLS-srep<n> that CLS-srep.dll created; the file on disk is cls-srep_x64.exe). */
    char image_entry[300] = "";
    {
        const char *base = token;
        for (const char *c = token; *c; ++c) if (*c == '\\' || *c == '/') base = c + 1;
        const char *host_base = strrchr(host, '/');
        host_base = host_base ? host_base + 1 : host;
        char spelled[260];
        snprintf(spelled, sizeof(spelled), "%s%s", base, strlen(base) + 4 == strlen(host_base) ? ".exe" : "");
        if (strcmp(spelled, host_base) && !strcasecmp(spelled, host_base))
            snprintf(image_entry, sizeof(image_entry), "_BEER_IMAGE_NAME=%s", spelled);
    }
    /* CreateProcess inherits the primary token, even without handle inheritance.
     * Unlike an initial host launch it must never auto-elevate a child. */
    int level = is_cmd ? 0 : beer_security_file_level(host);
    if (level < 0) {
        fprintf(stderr, "[PROCESS] %s: the image's manifest could not be read (security level %d)\n", host, level);
        g_last_error = 193; return 0;
    }
    if (level == 3 && !beer_process_elevated()) { g_last_error = 740; return 0; }
    if (!is_cmd) {
        unsigned char magic[2] = {0, 0};
        FILE *f = fopen(host, "rb");
        if (f) { if (fread(magic, 1, 2, f) != 2) magic[0] = 0; fclose(f); }
        if (magic[0] != 'M' || magic[1] != 'Z') {
            fprintf(stderr, "[PROCESS] %s: not an MZ image\n", host);
            g_last_error = 193; return 0;   /* ERROR_BAD_EXE_FORMAT */
        }
    }

    char *command BEER_AUTOFREE = malloc(BEER_CMDLINE_UTF8_MAX);
    char *cmdline_option BEER_AUTOFREE = malloc(BEER_CMDLINE_UTF8_MAX + 16);
    if (!command || !cmdline_option) { g_last_error = 8; return 0; }
    if (command_line && *command_line) {
        if (strlen(command_line) >= BEER_CMDLINE_UTF8_MAX) { g_last_error = 206; return 0; }   /* too long */
        snprintf(command, BEER_CMDLINE_UTF8_MAX, "%s", command_line);
    } else {
        snprintf(command, BEER_CMDLINE_UTF8_MAX, "\"%s\"", token);
    }
    if (is_batch) {
        char *wrapped = malloc(BEER_CMDLINE_UTF8_MAX);
        if (!wrapped) { g_last_error = 8; return 0; }
        if (snprintf(wrapped, BEER_CMDLINE_UTF8_MAX, "C:\\Windows\\System32\\cmd.exe /c \"%s\"", command) >= (int)
            BEER_CMDLINE_UTF8_MAX) { free(wrapped); g_last_error = 206; return 0; }
        snprintf(command, BEER_CMDLINE_UTF8_MAX, "%s", wrapped);
        free(wrapped);
    }

    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) { g_last_error = 5; return 0; }
    self[n] = 0;
    {   /* replaced on disk since this process started */
        const size_t len = strlen(self), tag = sizeof(" (deleted)") - 1;
        if (len > tag && !strcmp(self + len - tag, " (deleted)")) self[len - tag] = 0;
    }

    char *argv[64];
    int argc = 0;
    argv[argc++] = self;
    /* Forward the loader's own options only: they end at the executable, and the arguments after it belong to
     * this program (Where Winds Meet's --commandline-dx12-control=0 made every child loader exit). */
    for (int i = 1; i < g_loader_argc && argc < 56; ++i) {
        const char *a = g_loader_argv[i];
        if (strncmp(a, "--", 2)) break;
        if (strncmp(a, "--cmdline=", 10)) argv[argc++] = g_loader_argv[i];
    }
    snprintf(cmdline_option, BEER_CMDLINE_UTF8_MAX + 16, is_cmd ? "--beer-cmd=%s" : "--cmdline=%s", command);
    argv[argc++] = cmdline_option;
    if (!is_cmd) argv[argc++] = host;
    argv[argc] = NULL;

    pid_t pid = 0;
    BeerInherit inherit;
    int have_inherit = 0;
    if (selected || (inherit_handles && g_inheritable_handles)) {
        u32 startup_flags = 0;
        u64 standard[3];
        if (selected && (!beer_process_read(startup + 60, &startup_flags, sizeof(startup_flags)) ||
            ((startup_flags & 0x100) && !beer_process_read(startup + 80, standard, sizeof(standard))))) {
            g_last_error = 87;
            return 0;
        }
        const u32 error = beer_inherit_prepare(&inherit, selected, (startup_flags & 0x100) ? standard : NULL);
        if (error) {
            beer_inherit_release(&inherit);
            g_last_error = error;
            return 0;
        }
        have_inherit = 1;
    }
    char **env = beer_inherit_environment(have_inherit ? inherit.env : NULL, image_entry[0] ? image_entry : NULL);
    if (!env) {
        if (have_inherit) beer_inherit_release(&inherit);
        g_last_error = 8;
        return 0;
    }
    /* Standard streams a 32-bit program redirected go to the child as its stdin/stdout/stderr (unarc feeds an external
     * decoder such as cls-srep_x64.exe "d - -" through pipes this way). */
    posix_spawn_file_actions_t std_actions;
    posix_spawn_file_actions_t *actions = have_inherit ? &inherit.actions : NULL;
    int std_ready = 0;
    int std_copies[3] = { -1, -1, -1 };                      /* private duplicates, closed after the spawn */
    for (int i = 0; !selected && i < 3; ++i) {
        const int fd = std_copies[i] = w32_child_std_dup(i);
        if (fd < 0) continue;
        if (!actions) {
            if (posix_spawn_file_actions_init(&std_actions) != 0) break;
            std_ready = 1;
            actions = &std_actions;
        }
        posix_spawn_file_actions_adddup2(actions, fd, i);
    }
    /* lpCurrentDirectory: the child starts there (ISDone runs cmd.exe in the game folder). */
    char directory_host[PATH_MAX];
    directory_host[0] = 0;
    if (directory && *directory) {
        const int resolved = resolve_windows_host_path(directory, directory_host, sizeof(directory_host));
        fprintf(stderr, "[PROCESS] working directory \"%s\" -> %s\n", directory, resolved ? directory_host : "(unresolved)");
        if (!resolved) directory_host[0] = 0;
    }
    if (directory_host[0]) {
        if (!actions) {
            if (posix_spawn_file_actions_init(&std_actions) == 0) { std_ready = 1; actions = &std_actions; }
        }
        if (actions) posix_spawn_file_actions_addchdir_np(actions, directory_host);
    }
    BeerChildLaunch launch;
    if (!actions) {
        if (posix_spawn_file_actions_init(&std_actions)) {
            free(env);
            if (have_inherit) beer_inherit_release(&inherit);
            for (int c = 0; c < 3; ++c) if (std_copies[c] >= 0) close(std_copies[c]);
            g_last_error = 8;
            return 0;
        }
        std_ready = 1;
        actions = &std_actions;
    }
    const u32 launch_error = beer_process_prepare_child(&launch, actions, selected ? &inherit : NULL);
    if (launch_error) {
        if (std_ready) posix_spawn_file_actions_destroy(&std_actions);
        free(env);
        if (have_inherit) beer_inherit_release(&inherit);
        for (int c = 0; c < 3; ++c) if (std_copies[c] >= 0) close(std_copies[c]);
        g_last_error = launch_error;
        return 0;
    }
    size_t env_count = 0;
    while (env[env_count]) ++env_count;
    env[env_count++] = launch.env;
    env[env_count] = NULL;
    u64 process = beer_proc_alloc(0, 1);
    /* Through /proc/self/exe rather than the path: a rebuild that replaces the loader file while a program runs
     * ("loader (deleted)") made every later child fail with ENOENT, and the child runs the parent's own build. */
    int rc = process ? posix_spawn(&pid, "/proc/self/exe", actions, NULL, argv, env) : ENOMEM;
    for (int i = 0; i < 3; ++i) if (std_copies[i] >= 0) close(std_copies[i]);
    if (std_ready) posix_spawn_file_actions_destroy(&std_actions);
    free(env);
    if (have_inherit) beer_inherit_release(&inherit);
    if (rc != 0) {
        fprintf(stderr, "[PROCESS] spawning the loader for %s failed: %s\n", host, strerror(rc));
        beer_child_discard(&launch);
        if (process) beer_proc_close(process);
        g_last_error = rc == ENOMEM ? 8 : 5;
        return 0;
    }
    u64 control = 0, thread = 0;
    int adopted = beer_child_adopt(&launch, pid, (flags & 4u) != 0, &control, &thread);
    if (adopted <= 0) {
        beer_child_discard(&launch);
        if (!adopted) {
            kill(pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        }
        beer_proc_close(process);
        g_last_error = 31;
        return 0;
    }
    pthread_mutex_lock(&g_proc_mtx);
    g_procs[BEER_PROC_ID(process)].pid = pid;
    g_procs[BEER_PROC_ID(process)].control = control;
    pthread_mutex_unlock(&g_proc_mtx);
    fprintf(stderr, "[PROCESS] CreateProcess pid=%d: %s\n", (int)pid, command);

    if (info) {
        memcpy(info + 0, &process, 8);
        memcpy(info + 8, &thread, 8);
        u32 id = (u32)pid;
        memcpy(info + 16, &id, 4);
        memcpy(info + 20, &id, 4);
    }
    g_last_error = 0;
    return 1;
}

static u64 __attribute__((ms_abi))
beer_CreateProcessA(const char *application, const char *command_line, void *process_sa, void *thread_sa,
                    u32 inherit, u32 flags, void *environment, const char *directory, void *startup, u8 *info)
{
    if (environment) {
        if (info) memset(info, 0, 24);
        g_last_error = 50; /* custom guest environment blocks are not implemented */
        return 0;
    }
    note_inheritable_sa((u64)(uintptr_t)process_sa); note_inheritable_sa((u64)(uintptr_t)thread_sa);
    /* posix_spawn alone does not copy the guest handle tables or event state.
     * Claiming success here would make inherited numeric handles refer to unrelated
     * objects in the child, so fail while any handle could actually be inherited. */
    if (getenv("BEER_PROCESS_DIAGNOSTICS")) {
        fprintf(stderr, "[PROCESS] CreateProcessA inherit=%u flags=0x%x directory=%s environment=%p\n", inherit, flags, directory ? directory : "(null)", environment);
    }
    if (info) memset(info, 0, 24);                          /* PROCESS_INFORMATION stays zero on failure */
    return beer_create_process(application, command_line, flags, info, startup, inherit != 0, directory, 0);
}

static u64 __attribute__((ms_abi))
beer_CreateProcessW(const u16 *application, const u16 *command_line, void *process_sa, void *thread_sa,
                    u32 inherit, u32 flags, void *environment, const u16 *directory, void *startup, u8 *info)
{
    if (environment) {
        if (info) memset(info, 0, 24);
        g_last_error = 50;
        return 0;
    }
    note_inheritable_sa((u64)(uintptr_t)process_sa); note_inheritable_sa((u64)(uintptr_t)thread_sa);
    char app[PATH_MAX], dir[PATH_MAX];
    char *cmd BEER_AUTOFREE = malloc(BEER_CMDLINE_UTF8_MAX);
    if (!cmd) { if (info) memset(info, 0, 24); g_last_error = 8; return 0; }
    beer_proc_utf16_to_utf8(application, app, sizeof(app));
    beer_proc_utf16_to_utf8(command_line, cmd, BEER_CMDLINE_UTF8_MAX);
    beer_proc_utf16_to_utf8(directory, dir, sizeof(dir));
    if (info) memset(info, 0, 24);                          /* PROCESS_INFORMATION stays zero on failure */
    return beer_create_process(application ? app : NULL, command_line ? cmd : NULL, flags, info, startup, inherit != 0,
                               directory ? dir : NULL, 1);
}

static u64 __attribute__((ms_abi)) beer_GetProcessId(u64 process)
{
    BeerProc *p = beer_proc_from_handle(process);
    if (p) return (u64)(u32)p->pid;
    if (process == 0x7FF0ull || process == (u64)-1) return (u64)(u32)getpid();
    g_last_error = 6;
    return 0;
}

/* ---- Toolhelp snapshots ---- */
static void beer_snapshot_add(BeerSnapshot *s, pid_t pid)
{
    if (s->count >= BEER_SNAP_MAX_ENTRIES) return;
    char path[320];
    snprintf(path, sizeof(path), "%s/%d.proc", beer_runtime_dir(), (int)pid);
    if (!beer_pid_is_loader(pid)) { unlink(path); return; }      /* the process died without cleaning up */
    FILE *f = fopen(path, "r");
    if (!f) return;
    char ppid_line[32], name[260];
    BeerProcEntry *e = &s->entries[s->count];
    memset(e, 0, sizeof(*e));
    if (fgets(ppid_line, sizeof(ppid_line), f) && fgets(name, sizeof(name), f)) {
        name[strcspn(name, "\r\n")] = 0;
        e->pid = (u32)pid;
        e->ppid = (u32)atoi(ppid_line);
        snprintf(e->name, sizeof(e->name), "%s", name);
        s->count++;
    }
    fclose(f);
}

static pid_t beer_steam_client_process_pid(void);

static void beer_snapshot_collect_processes(BeerSnapshot *snapshot)
{
    DIR *dir = opendir(beer_runtime_dir());
    struct dirent *entry;
    while (dir && (entry = readdir(dir)) != NULL) {
        char *suffix;
        long pid = strtol(entry->d_name, &suffix, 10);
        if (pid > 0 && pid <= INT_MAX && !strcmp(suffix, ".proc"))
            beer_snapshot_add(snapshot, (pid_t)pid);
    }
    if (dir) closedir(dir);
    /* The existing optional provider view must be identical for Toolhelp and
     * native SystemProcessInformation; use its actual socket peer PID only. */
    const pid_t steam = beer_steam_client_process_pid();
    if (steam && snapshot->count < BEER_SNAP_MAX_ENTRIES) {
        int present = 0;
        for (int i = 0; i < snapshot->count; ++i)
            if (snapshot->entries[i].pid == (u32)steam) present = 1;
        if (!present) {
            BeerProcEntry *entry = &snapshot->entries[snapshot->count++];
            memset(entry, 0, sizeof(*entry));
            entry->pid = (u32)steam;
            entry->ppid = 1; /* preserve the existing provider-view parent policy */
            snprintf(entry->name, sizeof(entry->name), "steam.exe");
        }
    }
}

/* The Windows image name a loader process runs: its --cmdline's program (32-bit programs register no .proc file),
 * else the PE path argument. */
static int beer_loader_image_name(pid_t pid, char *out, size_t size)
{
    char path[64], buffer[8192];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buffer, 1, sizeof(buffer) - 1, f);
    fclose(f);
    buffer[n] = 0;
    const char *pe = NULL;
    for (size_t i = 0; i < n; i += strlen(buffer + i) + 1) {
        const char *arg = buffer + i;
        if (!strncmp(arg, "--cmdline=", 10)) {
            const char *c = arg + 10;
            char first[PATH_MAX];
            size_t k = 0;
            if (*c == '"') { for (++c; *c && *c != '"' && k + 1 < sizeof(first); ++c) first[k++] = *c; }
            else for (; *c && *c != ' ' && k + 1 < sizeof(first); ++c) first[k++] = *c;
            first[k] = 0;
            snprintf(out, size, "%s", beer_path_basename(first));
            return 1;
        }
        if (strncmp(arg, "--", 2) && i && !pe) pe = arg;               /* the program, before its own arguments */
    }
    if (!pe) return 0;
    snprintf(out, size, "%s", beer_path_basename(pe));
    return 1;
}

/* taskkill [/f] [/t] /im <image, wildcards allowed> | /pid <pid> ...: ends matching Beer processes (every Windows
 * program runs as its own loader). FitGirl's ISDone runs "taskkill /f /im xtool.exe" after unpacking; a missing
 * taskkill made ISExec fail and the installer roll the whole install back. Output and exit codes as Windows:
 * 0 when something was ended, 128 when nothing matched. */
static int beer_taskkill(const char *command_line, char *text, size_t size, u32 *exit_code)
{
    char images[8][260];
    long pids[8];
    int image_count = 0, pid_count = 0, force = 0;
    const char *c = command_line ? command_line : "";
    if (*c == '"') { c = strchr(c + 1, '"'); c = c ? c + 1 : ""; }        /* skip the program name */
    else c += strcspn(c, " \t");
    char word[300], last[300] = "";
    while (*c) {
        while (*c == ' ' || *c == '\t') ++c;
        if (!*c) break;
        size_t k = 0;
        if (*c == '"') { for (++c; *c && *c != '"' && k + 1 < sizeof(word); ++c) word[k++] = *c; if (*c) ++c; }
        else for (; *c && *c != ' ' && *c != '\t' && k + 1 < sizeof(word); ++c) word[k++] = *c;
        word[k] = 0;
        if (!strcasecmp(last, "/im") || !strcasecmp(last, "-im")) {
            if (image_count < 8) snprintf(images[image_count++], sizeof(images[0]), "%s", word);
        } else if (!strcasecmp(last, "/pid") || !strcasecmp(last, "-pid")) {
            if (pid_count < 8) pids[pid_count++] = strtol(word, NULL, 10);
        } else if (!strcasecmp(word, "/f") || !strcasecmp(word, "-f")) force = 1;
        snprintf(last, sizeof(last), "%s", word);
    }
    if (!image_count && !pid_count) {
        snprintf(text, size, "ERROR: Invalid syntax. Neither /FI nor /PID nor /IM were specified.\r\n");
        *exit_code = 1;
        return 1;
    }
    size_t used = 0;
    int ended = 0;
    DIR *proc = opendir("/proc");
    struct dirent *entry;
    while (proc && (entry = readdir(proc)) != NULL) {
        char *end;
        const long pid = strtol(entry->d_name, &end, 10);
        if (*end || pid <= 0 || pid == (long)getpid() || !beer_pid_is_loader((pid_t)pid)) continue;
        char name[260];
        if (!beer_loader_image_name((pid_t)pid, name, sizeof(name))) continue;
        int match = 0;
        for (int i = 0; i < pid_count && !match; ++i) match = pids[i] == pid;
        for (int i = 0; i < image_count && !match; ++i) {
            char with_exe[270];
            snprintf(with_exe, sizeof(with_exe), "%s%s", images[i], strchr(images[i], '.') ? "" : ".exe");
            match = !fnmatch(images[i], name, FNM_CASEFOLD) || !fnmatch(with_exe, name, FNM_CASEFOLD);
        }
        if (!match) continue;
        if (kill((pid_t)pid, force ? SIGKILL : SIGTERM) == 0) {
            ++ended;
            if (used < size)
                used += (size_t)snprintf(text + used, size - used,
                                         "SUCCESS: The process \"%s\" with PID %ld has been terminated.\r\n", name, pid);
            fprintf(stderr, "[PROCESS] taskkill ended pid %ld (%s)%s\n", pid, name, force ? " (forced)" : "");
        }
    }
    if (proc) closedir(proc);
    if (!ended) {
        snprintf(text, size, "ERROR: The process \"%s\" not found.\r\n", image_count ? images[0] : "");
        *exit_code = 128;
    }
    return 1;
}

/* Fixed Win64 layout. The variable thread array starts at offset 0x100;
 * the inline UTF-16 image name follows those records. Untracked NT accounting
 * fields and thread details for other guest processes remain zero. */
typedef struct {
    u32 next, thread_count;
    u8 timing[0x30];
    BeerProcessUnicodeString image_name;
    s32 base_priority;
    u32 padding;
    u64 pid, parent_pid;
    u32 handle_count, session_id;
    u8 counters[0x98];
} BeerSystemProcessInfo;
typedef struct {
    u64 kernel_time, user_time, create_time;
    u32 wait_time, padding;
    u64 start_address, pid, tid;
    s32 priority, base_priority;
    u32 context_switches, state, wait_reason;
} BeerSystemThreadInfo;
_Static_assert(sizeof(BeerSystemProcessInfo) == 0x100 &&
               offsetof(BeerSystemProcessInfo, image_name) == 0x38 &&
               offsetof(BeerSystemProcessInfo, pid) == 0x50, "SYSTEM_PROCESS_INFORMATION Win64 ABI");
_Static_assert(sizeof(BeerSystemThreadInfo) == 0x50 && offsetof(BeerSystemThreadInfo, tid) == 0x30,
               "SYSTEM_THREAD_INFORMATION Win64 ABI");

static size_t beer_utf8_to_utf16(const char *src, u16 *dst, size_t cap);

static u64 beer_system_process_information(void *buffer, u32 size, u32 *returned)
{
    if (returned) {
        u64 status = beer_nt_probe_for_write(returned, sizeof(*returned), _Alignof(u32));
        if (status) return status;
    }
    BeerSnapshot *snapshot = calloc(1, sizeof(*snapshot));
    if (!snapshot) return 0xC000009Au;
    const u32 self = (u32)getpid();
    BeerProcEntry *current = &snapshot->entries[snapshot->count++];
    current->pid = self;
    current->ppid = (u32)getppid();
    const char *path = g_exe_host_path ? g_exe_host_path : g_exe_path;
    if (path) snprintf(current->name, sizeof(current->name), "%s", beer_path_basename(path));
    beer_snapshot_collect_processes(snapshot);
    const u32 thread_count = beer_guest_thread_ids(snapshot->tids, BEER_SNAP_MAX_THREADS);

    u32 required = 0;
    for (int i = 0; i < snapshot->count; ++i) {
        BeerProcEntry *entry = &snapshot->entries[i];
        if (i && entry->pid == self) continue;
        size_t bytes = sizeof(BeerSystemProcessInfo) + (i ? 0 : thread_count * sizeof(BeerSystemThreadInfo)) +
                       (strlen(entry->name) + 1) * sizeof(u16);
        required += (u32)((bytes + 7) & ~(size_t)7);
    }
    if (returned) *returned = required;
    u64 status = 0xC0000004u; /* STATUS_INFO_LENGTH_MISMATCH */
    if (!buffer || size < required) goto done;
    status = beer_nt_probe_for_write(buffer, required, _Alignof(u64));
    if (status) goto done;

    memset(buffer, 0, required);
    u8 *cursor = buffer;
    BeerSystemProcessInfo *last = NULL;
    for (int i = 0; i < snapshot->count; ++i) {
        BeerProcEntry *entry = &snapshot->entries[i];
        if (i && entry->pid == self) continue;
        BeerSystemProcessInfo *process = (BeerSystemProcessInfo *)cursor;
        process->pid = entry->pid;
        process->parent_pid = entry->ppid;
        process->session_id = 1; /* the guest session published in the PEB */
        process->thread_count = i ? 0 : thread_count;
        BeerSystemThreadInfo *threads = (BeerSystemThreadInfo *)(process + 1);
        for (u32 t = 0; t < process->thread_count; ++t) {
            threads[t].pid = process->pid;
            threads[t].tid = snapshot->tids[t];
        }
        u16 *name = (u16 *)(threads + process->thread_count);
        const size_t encoded = strlen(entry->name);
        /* Reserve one UTF-16 unit per UTF-8 byte; the shared decoder requires
         * two units of lookahead capacity, so decode into scratch first. */
        u16 wide[sizeof(entry->name) + 2];
        const size_t chars = beer_utf8_to_utf16(entry->name, wide, sizeof(wide) / sizeof(*wide));
        if (chars) {
            memcpy(name, wide, (chars + 1) * sizeof(*name));
            process->image_name.Length = (u16)(chars * sizeof(*name));
            process->image_name.MaximumLength = process->image_name.Length + sizeof(*name);
            process->image_name.Buffer = (u64)(uintptr_t)name;
        }
        size_t bytes = (u8 *)name - cursor + (encoded + 1) * sizeof(*name);
        process->next = (u32)((bytes + 7) & ~(size_t)7);
        cursor += process->next;
        last = process;
    }
    if (last) last->next = 0;
done:
    free(snapshot);
    return status;
}

/* Opt-in (BEER_STEAM_CLIENT_PROCESS=1, the manager's "Steam client process" setting): games and wrappers that
 * refuse to start unless they see Steam's client process (Unsteam: "Unable to find Steam process") are shown a
 * steam.exe entry for Beer's Steam service, which holds the signed-in session official Steam mode uses. Only while
 * that service answers on its socket, and with its real pid; otherwise there is no Steam process to show. */
static pid_t beer_steam_client_process_pid(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("BEER_STEAM_CLIENT_PROCESS") && strcmp(getenv("BEER_STEAM_CLIENT_PROCESS"), "0");
    if (!enabled) return 0;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!beer_steam_session_socket_path(addr.sun_path, sizeof(addr.sun_path))) return 0;
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    pid_t pid = 0;
    if (!connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        struct ucred cred;
        socklen_t length = sizeof(cred);
        if (!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &length) && cred.pid > 0) pid = cred.pid;
    }
    close(fd);
    return pid;
}

static u64 __attribute__((ms_abi)) beer_CreateToolhelp32Snapshot(u32 flags, u32 pid)
{
    (void)pid;
    for (u32 id = 0; id < BEER_MAX_SNAPS; ++id) {
        if (g_snaps[id].used) continue;
        BeerSnapshot *s = &g_snaps[id];
        memset(s, 0, sizeof(*s));
        s->used = 1;
        if (flags & 0x2u) {                      /* TH32CS_SNAPPROCESS */
            beer_snapshot_collect_processes(s);
        }
        if (flags & 0x4u)                        /* TH32CS_SNAPTHREAD: this process's guest threads */
            s->tcount = (int)beer_guest_thread_ids(s->tids, BEER_SNAP_MAX_THREADS);
        g_last_error = 0;
        return beer_process_query_trace(&g_last_error, BEER_PROCESS_QUERY_SNAPSHOT,
                                        0, pid, 0, (u64)(BEER_SNAP_HANDLE_BASE + id));
    }
    g_last_error = 4;
    return beer_process_query_trace(&g_last_error, BEER_PROCESS_QUERY_SNAPSHOT,
                                    0, pid, 0, INVALID_HANDLE_VALUE64);
}

static u64 beer_process32_fill(u64 snapshot, u8 *out, int wide, int first)
{
    BeerSnapshot *s = beer_snap_from_handle(snapshot);
    if (!s || !out) { g_last_error = s ? 87 : 6; return 0; }
    if (first) s->next = 0;
    if (s->next >= s->count) { g_last_error = 18; return 0; }     /* ERROR_NO_MORE_FILES */
    const BeerProcEntry *e = &s->entries[s->next++];
    u32 size = *(u32 *)out;
    u32 expect = wide ? 568u : 304u;
    if (size < expect) { g_last_error = 24; return 0; }           /* ERROR_BAD_LENGTH */
    memset(out + 4, 0, expect - 4);
    *(u32 *)(out + 8) = e->pid;
    *(u32 *)(out + 28) = 1;                                       /* cntThreads */
    *(u32 *)(out + 32) = e->ppid;
    *(s32 *)(out + 36) = 8;                                       /* NORMAL_PRIORITY_CLASS base */
    for (size_t i = 0; e->name[i] && i < 259; ++i) {
        if (wide) ((u16 *)(out + 44))[i] = (u8)e->name[i];
        else out[44 + i] = (u8)e->name[i];
    }
    g_last_error = 0;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_Process32First(u64 s, u8 *e)  { return beer_process32_fill(s, e, 0, 1); }
static u64 __attribute__((ms_abi)) beer_Process32Next(u64 s, u8 *e)   { return beer_process32_fill(s, e, 0, 0); }
static u64 __attribute__((ms_abi)) beer_Process32FirstW(u64 s, u8 *e) { return beer_process32_fill(s, e, 1, 1); }
static u64 __attribute__((ms_abi)) beer_Process32NextW(u64 s, u8 *e)  { return beer_process32_fill(s, e, 1, 0); }

/* THREADENTRY32: dwSize, cntUsage, th32ThreadID, th32OwnerProcessID, tpBasePri, tpDeltaPri, dwFlags (28 bytes). */
static u64 beer_thread32_fill(u64 snapshot, u8 *out, int first)
{
    BeerSnapshot *s = beer_snap_from_handle(snapshot);
    if (!s || !out) { g_last_error = s ? 87 : 6; return 0; }
    if (*(u32 *)out < 28) { g_last_error = 24; return 0; }
    if (first) s->tnext = 0;
    if (s->tnext >= s->tcount) { g_last_error = 18; return 0; }   /* ERROR_NO_MORE_FILES */
    memset(out + 4, 0, 24);
    *(u32 *)(out + 8) = s->tids[s->tnext++];
    *(u32 *)(out + 12) = (u32)getpid();
    *(s32 *)(out + 16) = 8;
    g_last_error = 0;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_Thread32First(u64 s, u8 *e) { return beer_thread32_fill(s, e, 1); }
static u64 __attribute__((ms_abi)) beer_Thread32Next(u64 s, u8 *e)  { return beer_thread32_fill(s, e, 0); }


/* "\\.\pipe\Some\Name" -> "some_name"; returns 0 when <name> is not in the pipe namespace. */
static int beer_pipe_name(const char *name, char *out, size_t cap)
{
    if (!name || name[0] != '\\' || name[1] != '\\' || (name[2] != '.' && name[2] != '?') || name[3] != '\\' ||
        strncasecmp(name + 4, "pipe\\", 5) != 0)
        return 0;
    size_t o = 0;
    for (const char *p = name + 9; *p && o + 1 < cap; ++p) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        out[o++] = (c == '\\' || c == '/' || c == ' ') ? '_' : c;
    }
    out[o] = 0;
    return o > 0;
}

static int beer_pipe_connect_path(const char *path)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (snprintf(address.sun_path, sizeof(address.sun_path), "%s", path) >= (int)sizeof(address.sun_path)) { errno = ENAMETOOLONG; return -1; }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) { int e = errno; close(fd); errno = e; return -1; }
    return fd;
}

/* Finds or creates the listening socket for <name>; returns its index or -1 (g_last_error set). */
static int beer_pipe_listener_acquire(const char *name)
{
    pthread_mutex_lock(&g_pipe_mtx);
    for (int i = 0; i < BEER_PIPE_LISTENERS; ++i)
        if (g_pipe_listeners[i].used && !strcmp(g_pipe_listeners[i].name, name)) {
            g_pipe_listeners[i].refs++;
            pthread_mutex_unlock(&g_pipe_mtx);
            return i;
        }
    int slot = -1;
    for (int i = 0; i < BEER_PIPE_LISTENERS && slot < 0; ++i) if (!g_pipe_listeners[i].used) slot = i;
    if (slot < 0) { pthread_mutex_unlock(&g_pipe_mtx); g_last_error = 4; return -1; }
    BeerPipeListener *l = &g_pipe_listeners[slot];
    memset(l, 0, sizeof(*l));
    snprintf(l->name, sizeof(l->name), "%s", name);
    snprintf(l->path, sizeof(l->path), "%s/pipe-%s.sock", beer_runtime_dir(), name);

    int probe = beer_pipe_connect_path(l->path);
    if (probe >= 0) {                       /* another process already serves this pipe */
        close(probe);
        pthread_mutex_unlock(&g_pipe_mtx);
        g_last_error = 231;                 /* ERROR_PIPE_BUSY */
        return -1;
    }
    unlink(l->path);
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    int fd = -1;
    if (snprintf(address.sun_path, sizeof(address.sun_path), "%s", l->path) < (int)sizeof(address.sun_path))
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, 16) != 0) {
        if (fd >= 0) close(fd);
        pthread_mutex_unlock(&g_pipe_mtx);
        g_last_error = 5;
        return -1;
    }
    chmod(l->path, 0600);
    l->used = 1; l->fd = fd; l->refs = 1;
    pthread_mutex_unlock(&g_pipe_mtx);
    return slot;
}

/* Called from fh_close for every released file handle. */
static void beer_pipe_released(u32 id)
{
    if (id >= MAX_FHANDLES || !g_pipe_info[id].is_pipe) return;
    int listener = g_pipe_info[id].server ? g_pipe_info[id].listener : -1;
    memset(&g_pipe_info[id], 0, sizeof(g_pipe_info[id]));
    if (listener < 0) return;
    pthread_mutex_lock(&g_pipe_mtx);
    BeerPipeListener *l = &g_pipe_listeners[listener];
    if (l->used && --l->refs <= 0) {
        close(l->fd);
        if (!l->shared) unlink(l->path);
        l->used = 0;
    }
    pthread_mutex_unlock(&g_pipe_mtx);
}

static int beer_pipe_is_pipe(u64 h)
{
    if (!fh_handle_in_range(h)) return 0;
    return g_pipe_info[fh_index(h)].is_pipe;
}

static u64 beer_create_named_pipe(const char *name, u32 open_mode, u32 pipe_mode)
{
    (void)open_mode;
    char key[128];
    if (!beer_pipe_name(name, key, sizeof(key))) { g_last_error = 123; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CREATE, 0, 0, 0, INVALID_HANDLE_VALUE64); }   /* ERROR_INVALID_NAME */
    int listener = beer_pipe_listener_acquire(key);
    if (listener < 0) return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CREATE, 0, 0, 0, INVALID_HANDLE_VALUE64);
    int fd = fcntl(g_pipe_listeners[listener].fd, F_DUPFD_CLOEXEC, 3);
    u64 handle = fd >= 0 ? fh_alloc(fd, name, g_pipe_listeners[listener].path) : INVALID_HANDLE_VALUE64;
    if (handle == INVALID_HANDLE_VALUE64) {
        if (fd >= 0) close(fd);
        pthread_mutex_lock(&g_pipe_mtx);
        g_pipe_listeners[listener].refs--;
        pthread_mutex_unlock(&g_pipe_mtx);
        return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CREATE, 0, 0, 0, handle);
    }
    BeerPipeInfo *info = &g_pipe_info[fh_index(handle)];
    info->is_pipe = 1; info->server = 1; info->connected = 0;
    info->nowait = (pipe_mode & 1u) ? 1 : 0;      /* PIPE_NOWAIT */
    info->listener = listener;
    signal(SIGPIPE, SIG_IGN);
    g_last_error = 0;
    return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CREATE, 0, 0, 0, handle);
}

static u64 __attribute__((ms_abi))
beer_CreateNamedPipeA(const char *name, u32 open_mode, u32 pipe_mode, u32 max_instances, u32 out_buffer,
                      u32 in_buffer, u32 timeout, void *security)
{
    (void)max_instances; (void)out_buffer; (void)in_buffer; (void)timeout;
    return inherit_from_sa(beer_create_named_pipe(name, open_mode, pipe_mode), (u64)(uintptr_t)security);
}
static u64 __attribute__((ms_abi))
beer_CreateNamedPipeW(const u16 *name, u32 open_mode, u32 pipe_mode, u32 max_instances, u32 out_buffer,
                      u32 in_buffer, u32 timeout, void *security)
{
    (void)max_instances; (void)out_buffer; (void)in_buffer; (void)timeout;
    char narrow[512];
    beer_proc_utf16_to_utf8(name, narrow, sizeof(narrow));
    return inherit_from_sa(beer_create_named_pipe(narrow, open_mode, pipe_mode), (u64)(uintptr_t)security);
}

typedef struct { u64 handle; WIN_OVERLAPPED *overlapped; } BeerPipeAccept;

static int beer_pipe_attach_connection(u64 handle, int connection)
{
    u32 id = fh_index(handle);
    pthread_mutex_lock(&g_fh_mtx);
    int old = g_fh_used[id] ? g_fh_fd[id] : -1;
    if (old >= 0) g_fh_fd[id] = connection;
    pthread_mutex_unlock(&g_fh_mtx);
    if (old < 0) return 0;
    close(old);
    g_pipe_info[id].connected = 1;
    return 1;
}

/* A server instance is born in the listening state and a client's CreateFile connects it without any
 * ConnectNamedPipe call, so I/O on an unconnected instance first adopts a pending client. Returns 0 with
 * ERROR_PIPE_LISTENING while nobody has connected yet. */
static int beer_pipe_ensure_connected(u64 handle)
{
    BeerPipeInfo *info = &g_pipe_info[fh_index(handle)];
    if (!info->server || info->connected) return 1;
    int lfd = g_pipe_listeners[info->listener].fd;
    struct pollfd p = { .fd = lfd, .events = POLLIN };
    int c = -1;
    if (poll(&p, 1, 0) > 0) c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (c < 0) { g_last_error = 536; return 0; }       /* ERROR_PIPE_LISTENING */
    if (!beer_pipe_attach_connection(handle, c)) { close(c); g_last_error = 6; return 0; }
    return 1;
}

static void *beer_pipe_accept_thread(void *arg)
{
    BeerPipeAccept job = *(BeerPipeAccept *)arg;
    free(arg);
    BeerPipeInfo *info = &g_pipe_info[fh_index(job.handle)];
    int lfd = g_pipe_listeners[info->listener].fd, c;
    do { c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC); } while (c < 0 && errno == EINTR);
    if (c >= 0 && !beer_pipe_attach_connection(job.handle, c)) { close(c); c = -1; }
    if (job.overlapped) {
        job.overlapped->Internal = c >= 0 ? 0 : (u64)0xC0000120u;     /* STATUS_CANCELLED */
        job.overlapped->InternalHigh = 0;
        const u64 event = job.overlapped->hEvent;
        if (event & ~1ull) impl_SetEvent(event & ~1ull);
        if (!(event & 1u)) iocp_file_post(job.handle, (u64)(uintptr_t)job.overlapped, 0, c >= 0 ? 0 : 995);
    }
    return NULL;
}

static u64 __attribute__((ms_abi)) beer_ConnectNamedPipe(u64 handle, WIN_OVERLAPPED *overlapped)
{
    if (!beer_pipe_is_pipe(handle) || !g_pipe_info[fh_index(handle)].server) { g_last_error = 6; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0); }
    BeerPipeInfo *info = &g_pipe_info[fh_index(handle)];
    if (info->connected) { g_last_error = 535; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0); }            /* ERROR_PIPE_CONNECTED */
    int lfd = g_pipe_listeners[info->listener].fd;
    {   /* A client that connected before this call (CreateFile on the pipe name) makes ConnectNamedPipe fail with
         * ERROR_PIPE_CONNECTED, as on Windows; Chromium's Mojo channel creation checks for exactly that. */
        struct pollfd ready = { .fd = lfd, .events = POLLIN };
        if (poll(&ready, 1, 0) > 0) {
            int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0 && beer_pipe_attach_connection(handle, c)) {
                if (overlapped) { overlapped->Internal = 0; overlapped->InternalHigh = 0; if (overlapped->hEvent) impl_SetEvent(overlapped->hEvent); }
                g_last_error = 535;                                    /* ERROR_PIPE_CONNECTED */
                return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0);
            }
            if (c >= 0) close(c);
        }
    }
    if (info->nowait) {
        g_last_error = 536;                                            /* ERROR_PIPE_LISTENING */
        return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0);
    } else if (overlapped) {
        BeerPipeAccept *job = malloc(sizeof(*job));
        pthread_t thread;
        if (!job) { g_last_error = 8; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0); }
        job->handle = handle; job->overlapped = overlapped;
        overlapped->Internal = 0x103;                                  /* STATUS_PENDING */
        if (pthread_create(&thread, NULL, beer_pipe_accept_thread, job) != 0) { free(job); g_last_error = 8; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0); }
        pthread_detach(thread);
        g_last_error = 997;                                            /* ERROR_IO_PENDING */
        return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0);
    }
    int c;
    do { c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC); } while (c < 0 && errno == EINTR);
    if (c < 0 || !beer_pipe_attach_connection(handle, c)) { if (c >= 0) close(c); g_last_error = 109; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 0); }
    g_last_error = 0;
    return beer_pipe_query_trace(&g_last_error, BEER_PIPE_CONNECT, handle, 0, 0, 1);
}

static u64 __attribute__((ms_abi)) beer_DisconnectNamedPipe(u64 handle)
{
    if (!beer_pipe_is_pipe(handle) || !g_pipe_info[fh_index(handle)].server) { g_last_error = 6; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_DISCONNECT, handle, 0, 0, 0); }
    u32 id = fh_index(handle);
    int fresh = fcntl(g_pipe_listeners[g_pipe_info[id].listener].fd, F_DUPFD_CLOEXEC, 3);
    if (fresh < 0) { g_last_error = 8; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_DISCONNECT, handle, 0, 0, 0); }
    pthread_mutex_lock(&g_fh_mtx);
    int old = g_fh_used[id] ? g_fh_fd[id] : -1;
    if (old >= 0) g_fh_fd[id] = fresh;
    pthread_mutex_unlock(&g_fh_mtx);
    if (old < 0) { close(fresh); g_last_error = 6; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_DISCONNECT, handle, 0, 0, 0); }
    close(old);
    g_pipe_info[id].connected = 0;
    return beer_pipe_query_trace(&g_last_error, BEER_PIPE_DISCONNECT, handle, 0, 0, 1);
}

/* CreateFile("\\.\pipe\name"): connects a client; INVALID_HANDLE_VALUE64 with the Win32 error otherwise. */
static u64 beer_pipe_open_client(const char *name)
{
    char key[128], path[320];
    if (!beer_pipe_name(name, key, sizeof(key))) { g_last_error = 123; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_OPEN, 0, 0, 0, INVALID_HANDLE_VALUE64); }
    snprintf(path, sizeof(path), "%s/pipe-%s.sock", beer_runtime_dir(), key);
    int fd = beer_pipe_connect_path(path);
    if (fd < 0) {
        g_last_error = (errno == ENOENT || errno == ECONNREFUSED) ? 2 : 231;   /* FILE_NOT_FOUND / PIPE_BUSY */
        return beer_pipe_query_trace(&g_last_error, BEER_PIPE_OPEN, 0, 0, 0, INVALID_HANDLE_VALUE64);
    }
    u64 handle = fh_alloc(fd, name, path);
    if (handle == INVALID_HANDLE_VALUE64) { close(fd); return beer_pipe_query_trace(&g_last_error, BEER_PIPE_OPEN, 0, 0, 0, handle); }
    BeerPipeInfo *info = &g_pipe_info[fh_index(handle)];
    memset(info, 0, sizeof(*info));
    info->is_pipe = 1; info->connected = 1;
    signal(SIGPIPE, SIG_IGN);
    g_last_error = 0;
    return beer_pipe_query_trace(&g_last_error, BEER_PIPE_OPEN, 0, 0, 0, handle);
}

static u64 __attribute__((ms_abi)) beer_WaitNamedPipeA(const char *name, u32 timeout)
{
    char key[128], path[320];
    if (!beer_pipe_name(name, key, sizeof(key))) { g_last_error = 123; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_WAIT, 0, timeout, 0, 0); }
    snprintf(path, sizeof(path), "%s/pipe-%s.sock", beer_runtime_dir(), key);
    u32 waited = 0;
    for (;;) {
        if (access(path, F_OK) == 0) return beer_pipe_query_trace(&g_last_error, BEER_PIPE_WAIT, 0, timeout, 0, 1);
        if (timeout == 0 || (timeout != 0xFFFFFFFFu && waited >= timeout)) { g_last_error = 121; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_WAIT, 0, timeout, 0, 0); }  /* ERROR_SEM_TIMEOUT */
        struct timespec delay = {0, 10000000L};
        nanosleep(&delay, NULL);
        waited += 10;
    }
}
static u64 __attribute__((ms_abi)) beer_WaitNamedPipeW(const u16 *name, u32 timeout)
{
    char narrow[512];
    beer_proc_utf16_to_utf8(name, narrow, sizeof(narrow));
    return beer_WaitNamedPipeA(narrow, timeout);
}

static u64 __attribute__((ms_abi))
beer_PeekNamedPipe(u64 handle, void *buffer, u32 size, u32 *read, u32 *available, u32 *left)
{
    if (!beer_pipe_is_pipe(handle)) { g_last_error = 6; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_PEEK, handle, 0, size, 0); }
    if (!beer_pipe_ensure_connected(handle)) return beer_pipe_query_trace(&g_last_error, BEER_PIPE_PEEK, handle, 0, size, 0);
    int fd = fh_get(handle);
    if (fd < 0) { g_last_error = 6; return beer_pipe_query_trace(&g_last_error, BEER_PIPE_PEEK, handle, 0, size, 0); }
    int pending = 0;
    ioctl(fd, FIONREAD, &pending);
    if (buffer && size) {
        ssize_t n = recv(fd, buffer, size, MSG_PEEK | MSG_DONTWAIT);
        if (read) *read = n > 0 ? (u32)n : 0;
    } else if (read) {
        *read = 0;
    }
    if (available) *available = pending > 0 ? (u32)pending : 0;
    if (left) *left = 0;
    return beer_pipe_query_trace(&g_last_error, BEER_PIPE_PEEK, handle, 0, size, 1);
}

static u64 __attribute__((ms_abi))
beer_SetNamedPipeHandleState(u64 handle, u32 *mode, u32 *max_collection, u32 *timeout)
{
    (void)max_collection; (void)timeout;
    if (!beer_pipe_is_pipe(handle)) {
        /* An anonymous pipe (CreatePipe): on Windows it is a named pipe too, so its mode can be set. It is a byte
         * pipe, so message read mode is invalid; PIPE_NOWAIT makes reads on an empty pipe fail with ERROR_NO_DATA
         * instead of blocking. FitGirl's rzw.exe sets the mode on its pipe ends and gave up when this failed. */
        const int fd = fh_get(handle);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode)) { g_last_error = 6; return 0; }
        if (mode) {
            if (*mode & 2u) { g_last_error = 87; return 0; }                  /* PIPE_READMODE_MESSAGE */
            const int flags = fcntl(fd, F_GETFL);
            if (flags >= 0) fcntl(fd, F_SETFL, (*mode & 1u) ? flags | O_NONBLOCK : flags & ~O_NONBLOCK);
        }
        return 1;
    }
    if (mode) g_pipe_info[fh_index(handle)].nowait = (*mode & 1u) ? 1 : 0;
    return 1;
}

/* A pipe end of either kind: CreateNamedPipe/CreateFile (sockets here) or CreatePipe (a FIFO; on Windows a named pipe
 * too). Returns its descriptor, or -1 with ERROR_INVALID_HANDLE. */
static int beer_any_pipe_fd(u64 handle)
{
    const int fd = fh_get(handle);
    struct stat st;
    if (fd >= 0 && (beer_pipe_is_pipe(handle) || (!fstat(fd, &st) && S_ISFIFO(st.st_mode)))) return fd;
    g_last_error = 6;
    return -1;
}
/* GetNamedPipeInfo: every output is optional; Chromium calls it with none to check that a handle a renderer sent it is
 * a pipe, and drops the renderer when it fails. Beer's pipes are byte streams without a fixed buffer or instance limit,
 * so those report the usual 4096 bytes and PIPE_UNLIMITED_INSTANCES. */
static u64 __attribute__((ms_abi))
beer_GetNamedPipeInfo(u64 handle, u32 *flags, u32 *out_buffer, u32 *in_buffer, u32 *max_instances)
{
    const int fd = beer_any_pipe_fd(handle);
    if (fd < 0) return 0;
    const int server = beer_pipe_is_pipe(handle) ? g_pipe_info[fh_index(handle)].server
                                                 : (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY;   /* CreatePipe's read end */
    if (flags) *flags = server ? 1u : 0u;                           /* PIPE_SERVER_END, PIPE_TYPE_BYTE */
    if (out_buffer) *out_buffer = 4096;
    if (in_buffer) *in_buffer = 4096;
    if (max_instances) *max_instances = 255;
    return 1;
}
/* The process at the other end: the kernel records it when the connection is made. */
static u64 beer_pipe_peer_pid(u64 handle, u32 *pid)
{
    if (!pid) { g_last_error = 87; return 0; }
    const int fd = beer_any_pipe_fd(handle);
    if (fd < 0) return 0;
    struct ucred peer;
    socklen_t size = sizeof(peer);
    const BeerPipeInfo *info = beer_pipe_is_pipe(handle) ? &g_pipe_info[fh_index(handle)] : NULL;
    if (!info || (info->server && !info->connected) || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) || peer.pid <= 0) {
        g_last_error = info && info->server && !info->connected ? 233 : 1;   /* PIPE_NOT_CONNECTED, INVALID_FUNCTION */
        return 0;
    }
    *pid = (u32)peer.pid;
    return 1;
}
static u64 beer_pipe_end_pid(u64 handle, u32 *pid, int want_server)
{
    if (!pid) { g_last_error = 87; return 0; }
    if (beer_pipe_is_pipe(handle) && g_pipe_info[fh_index(handle)].server == want_server) { *pid = (u32)getpid(); return 1; }
    return beer_pipe_peer_pid(handle, pid);
}
static u64 __attribute__((ms_abi)) beer_GetNamedPipeClientProcessId(u64 handle, u32 *pid) { return beer_pipe_end_pid(handle, pid, 0); }
static u64 __attribute__((ms_abi)) beer_GetNamedPipeServerProcessId(u64 handle, u32 *pid) { return beer_pipe_end_pid(handle, pid, 1); }

/* TransactNamedPipe: writes one request and reads the reply on a connected pipe instance. Beer's pipes are byte
 * streams; the reply is what arrives in one read (a message-mode peer writes a reply in one piece), up to out_size.
 * An OVERLAPPED call completes synchronously and reports through the structure and its event. */
static u64 __attribute__((ms_abi))
beer_TransactNamedPipe(u64 handle, const void *in, u32 in_size, void *out, u32 out_size, u32 *read, void *overlapped)
{
    if (read) *read = 0;
    if (!beer_pipe_is_pipe(handle)) { g_last_error = 6; return 0; }
    if (!beer_pipe_ensure_connected(handle)) return 0;
    const int fd = fh_get(handle);
    if (fd < 0) { g_last_error = 6; return 0; }
    for (u32 done = 0; done < in_size;) {
        const ssize_t n = send(fd, (const u8 *)in + done, in_size - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { g_last_error = 232; return 0; }               /* ERROR_NO_DATA: the pipe is being closed */
        done += (u32)n;
    }
    ssize_t got;
    do { got = recv(fd, out, out_size, 0); } while (got < 0 && errno == EINTR);
    if (got <= 0) { g_last_error = 109; return 0; }                 /* ERROR_BROKEN_PIPE */
    if (read) *read = (u32)got;
    if (overlapped) {
        WIN_OVERLAPPED *ov = overlapped;
        ov->Internal = 0;
        ov->InternalHigh = (u64)got;
        if (ov->hEvent) impl_SetEvent(ov->hEvent);
    }
    g_last_error = 0;
    return 1;
}

/* ---- Inspecting other guest processes (psapi / kernel32 K32* family) ---- */
typedef struct { char name[260]; char path[600]; u64 base; } BeerProcInfo;

static int beer_proc_info(pid_t pid, BeerProcInfo *out)
{
    memset(out, 0, sizeof(*out));
    if (pid == getpid()) {
        snprintf(out->name, sizeof(out->name), "%s", beer_path_basename(g_exe_host_path ? g_exe_host_path : ""));
        snprintf(out->path, sizeof(out->path), "%s", g_exe_path ? g_exe_path : "");
        out->base = (u64)(uintptr_t)g_img;
        return 1;
    }
    if (!beer_pid_is_loader(pid)) return 0;
    char file[320], line[700];
    snprintf(file, sizeof(file), "%s/%d.proc", beer_runtime_dir(), (int)pid);
    FILE *f = fopen(file, "r");
    if (!f) return 0;
    int ok = 0;
    if (fgets(line, sizeof(line), f)) {                         /* parent pid */
        if (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = 0;
            snprintf(out->name, sizeof(out->name), "%s", line);
            if (fgets(line, sizeof(line), f)) {
                line[strcspn(line, "\r\n")] = 0;
                snprintf(out->path, sizeof(out->path), "%s", line);
                if (fgets(line, sizeof(line), f)) out->base = strtoull(line, NULL, 16);
                ok = 1;
            }
        }
    }
    fclose(f);
    return ok;
}

static pid_t beer_handle_pid(u64 h)
{
    BeerProc *p = beer_proc_from_handle(h);
    if (p) return p->pid;
    if (h == 0x7FF0ull || h == (u64)-1) return getpid();
    return -1;
}

static int beer_handle_info(u64 h, BeerProcInfo *info)
{
    pid_t pid = beer_handle_pid(h);
    if (pid < 0) { g_last_error = 6; return 0; }
    if (!beer_proc_info(pid, info)) { g_last_error = 299; return 0; }     /* ERROR_PARTIAL_COPY: not a guest process */
    return 1;
}

static u64 beer_enum_process_modules(u64 process, u64 *modules, u32 cb, u32 *needed)
{
    BeerProcInfo info;
    if (!beer_handle_info(process, &info)) return 0;
    if (needed) *needed = 8;
    if (modules && cb >= 8) modules[0] = info.base;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_K32EnumProcessModules(u64 process, u64 *modules, u32 cb, u32 *needed)
{ return beer_enum_process_modules(process, modules, cb, needed); }
static u64 __attribute__((ms_abi)) beer_K32EnumProcessModulesEx(u64 process, u64 *modules, u32 cb, u32 *needed, u32 filter)
{ (void)filter; return beer_enum_process_modules(process, modules, cb, needed); }

/* MODULEINFO { lpBaseOfDll, SizeOfImage, EntryPoint }.  Beer can inspect the
 * current guest process directly; remote Beer processes expose only their main
 * image metadata through the process registry and therefore have no entry RVA. */
typedef struct {
    u64 base;
    u32 size;
    u32 padding;
    u64 entry;
} BeerModuleInfo;

static u64 __attribute__((ms_abi))
beer_K32GetModuleInformation(u64 process, u64 module, BeerModuleInfo *output,
                             u32 output_size)
{
    if (!output || output_size < sizeof(*output)) {
        g_last_error = 122; /* ERROR_INSUFFICIENT_BUFFER */
        return 0;
    }
    BeerProcInfo process_info;
    if (!beer_handle_info(process, &process_info)) return 0;

    u64 base = module ? module : process_info.base;
    u64 size = 0, entry = 0;
    if (beer_handle_pid(process) == getpid()) {
        if (base == (u64)(uintptr_t)g_img) {
            const NtHdrs64 *nt = (const NtHdrs64 *)(g_img + ((const DosHdr *)g_img)->lfanew);
            size = nt->opt.sz_image;
            entry = base + nt->opt.entry_rva;
        } else {
            GuestDll *dll = guest_dll_from_handle(base);
            if (dll && dll->image) {
                const NtHdrs64 *nt = (const NtHdrs64 *)(dll->image + ((const DosHdr *)dll->image)->lfanew);
                size = nt->opt.sz_image;
                entry = nt->opt.entry_rva ? base + nt->opt.entry_rva : 0;
            } else if (fake_pe_module_from_base(base)) {
                size = FAKE_PE_SIZE;
            } else {
                for (int index = 0; index < g_fake_dll_count; ++index)
                    if (g_fake_dll_cache[index].handle == base) {
                        size = FAKE_PE_SIZE;
                        break;
                    }
            }
        }
    } else if (base == process_info.base) {
        size = 0; /* Remote image size is not stored in the process registry. */
    }

    if (!base || !size) {
        g_last_error = 126; /* ERROR_MOD_NOT_FOUND */
        return 0;
    }
    *output = (BeerModuleInfo){ base, (u32)size, 0, entry };
    g_last_error = 0;
    return 1;
}

static u32 beer_copy_text_out(const char *text, void *out, u32 size, int wide)
{
    u32 n = (u32)strlen(text);
    if (!out || !size) return 0;
    if (n >= size) n = size - 1;
    for (u32 i = 0; i < n; ++i) {
        if (wide) ((u16 *)out)[i] = (u8)text[i];
        else ((char *)out)[i] = text[i];
    }
    if (wide) ((u16 *)out)[n] = 0; else ((char *)out)[n] = 0;
    return n;
}

static u64 beer_module_file_name_ex(u64 process, u64 module, void *out, u32 size, int wide, int base_name)
{
    BeerProcInfo info;
    u64 result = 0;
    if (beer_handle_info(process, &info))
        result = beer_copy_text_out(base_name ? info.name : info.path, out, size, wide);
    (void)module;                                   /* only the main module of a guest process is known */
    const enum BeerProcessQueryTraceEvent event = base_name
        ? (wide ? BEER_PROCESS_QUERY_BASE_W : BEER_PROCESS_QUERY_BASE_A)
        : (wide ? BEER_PROCESS_QUERY_MODULE_W : BEER_PROCESS_QUERY_MODULE_A);
    return beer_process_query_trace(&g_last_error, event, 0, 0, size, result);
}
static u64 __attribute__((ms_abi)) beer_K32GetModuleFileNameExA(u64 p, u64 m, char *b, u32 n) { return beer_module_file_name_ex(p, m, b, n, 0, 0); }
static u64 __attribute__((ms_abi)) beer_K32GetModuleFileNameExW(u64 p, u64 m, u16 *b, u32 n)  { return beer_module_file_name_ex(p, m, b, n, 1, 0); }
static u64 __attribute__((ms_abi)) beer_K32GetModuleBaseNameA(u64 p, u64 m, char *b, u32 n)   { return beer_module_file_name_ex(p, m, b, n, 0, 1); }
static u64 __attribute__((ms_abi)) beer_K32GetModuleBaseNameW(u64 p, u64 m, u16 *b, u32 n)    { return beer_module_file_name_ex(p, m, b, n, 1, 1); }

static u64 beer_query_full_process_image_name(u64 process, void *out, u32 *size, int wide)
{
    BeerProcInfo info;
    u64 result = 0;
    u32 capacity = 0;
    if (!size || !beer_handle_info(process, &info)) goto trace_return;
    u32 need = (u32)strlen(info.path);
    /* Do not read size on paths where the original API would not read it
     * (including !out). Zero means capacity was not available on that path. */
    if (!out || (capacity = *size) <= need) { *size = need + 1; g_last_error = 122; goto trace_return; }   /* ERROR_INSUFFICIENT_BUFFER */
    *size = beer_copy_text_out(info.path, out, *size, wide);
    result = 1;
trace_return:
    return beer_process_query_trace(&g_last_error,
                                    wide ? BEER_PROCESS_QUERY_IMAGE_W : BEER_PROCESS_QUERY_IMAGE_A,
                                    0, 0, capacity, result);
}
static u64 __attribute__((ms_abi)) beer_QueryFullProcessImageNameA(u64 p, u32 flags, char *b, u32 *n)
{ (void)flags; return beer_query_full_process_image_name(p, b, n, 0); }
static u64 __attribute__((ms_abi)) beer_QueryFullProcessImageNameW(u64 p, u32 flags, u16 *b, u32 *n)
{ (void)flags; return beer_query_full_process_image_name(p, b, n, 1); }
/* The native name: "\\Device\\HarddiskVolumeN\\..." in place of the drive letter (QueryDosDevice gives the same volume). */
static u64 beer_process_image_file_name(u64 process, void *out, u32 size, int wide)
{
    BeerProcInfo info;
    if (!beer_handle_info(process, &info)) return 0;
    char native[sizeof(info.path) + 64];
    const char letter = (char)(info.path[0] | 0x20);
    const char *device = letter >= 'a' && letter <= 'z' && info.path[1] == ':' ? beer_dos_drive_device(letter) : NULL;
    snprintf(native, sizeof(native), "%s%s", device ? device : "", device ? info.path + 2 : info.path);
    if (size <= strlen(native)) { g_last_error = 122; return 0; }   /* ERROR_INSUFFICIENT_BUFFER */
    return beer_copy_text_out(native, out, size, wide);
}
static u64 __attribute__((ms_abi)) beer_K32GetProcessImageFileNameA(u64 p, char *b, u32 n)
{ return beer_process_image_file_name(p, b, n, 0); }
static u64 __attribute__((ms_abi)) beer_K32GetProcessImageFileNameW(u64 p, u16 *b, u32 n)
{ return beer_process_image_file_name(p, b, n, 1); }

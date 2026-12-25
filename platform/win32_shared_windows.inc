/* ---- Windows shared by a tree of Beer processes ----
 * On Windows an HWND means the same window in every process. Beer keeps windows per process, so Chromium's GPU process
 * could not draw into the browser's window. A process that starts a child creates a table in a memfd; the child opens it
 * as /proc/<parent>/fd/<n>, named in _BEER_WINDOWS (nothing to clean up). Every process of the tree publishes its
 * windows there. HWNDs do not collide: the process that made the table numbers from 0xD0000001 as before, every child
 * from its own block of 65536.
 * Another process's window ("foreign") answers IsWindow, the rectangles, styles and owner ids, and takes swap chains:
 * its owner's native window is presented to directly (X11 allows that), popup frames are handed to the owner in a memfd.
 * BEER_SHARED_WINDOWS=0 turns all of it off. */
#define BEER_SHARED_WINDOW_MAX 1024
#define BEER_SHARED_WINDOW_MAGIC 0x31575342u
typedef struct {
    u64 hwnd, xid, parent;
    u32 tid, style, exstyle;
    s32 x, y, w, h, cw, ch;
    u32 visible, popup;         /* popup: a menu or a second top-level window, drawn on a surface of its own */
    u32 native;                 /* xid is this window's own; otherwise it is where the owner takes messages */
} BeerSharedWindowData;
typedef struct {
    _Atomic(u32) pid;           /* 0: free */
    _Atomic(u32) seq;           /* odd while the owner writes */
    _Atomic(u32) swapchain;     /* set by the process that presents to it */
    u32 pad;
    BeerSharedWindowData d;
} BeerSharedWindow;
typedef struct {
    u32 magic, size;
    _Atomic(u32) blocks;
    u32 pad;
    BeerSharedWindow w[BEER_SHARED_WINDOW_MAX];
} BeerSharedWindows;

static BeerSharedWindows *_Atomic g_shared_windows;
static int g_shared_windows_fd = -1;
static pthread_mutex_t g_shared_windows_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_shared_slot[BEER_MAX_WINDOWS];          /* table slot + 1 of each g_beer_windows entry */
static u64 g_foreign_target;                         /* the foreign native window this process presents to */

static int beer_shared_windows_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_SHARED_WINDOWS"); on = !v || strcmp(v, "0"); }
    return on;
}
static int beer_shared_windows_map(int fd, int create)
{
    struct stat st;
    if (create ? ftruncate(fd, sizeof(BeerSharedWindows)) != 0
               : fstat(fd, &st) != 0 || st.st_size != (off_t)sizeof(BeerSharedWindows)) return 0;
    BeerSharedWindows *t = mmap(NULL, sizeof(*t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (t == MAP_FAILED) return 0;
    if (create) { t->magic = BEER_SHARED_WINDOW_MAGIC; t->size = sizeof(*t); }
    else if (t->magic != BEER_SHARED_WINDOW_MAGIC || t->size != sizeof(*t)) { munmap(t, sizeof(*t)); return 0; }
    g_shared_windows_fd = fd;
    atomic_store(&g_shared_windows, t);
    return 1;
}
/* At process start: the table of the process that started this one, and a block of HWNDs. */
static void beer_shared_windows_open(void)
{
    const char *path = getenv("_BEER_WINDOWS");
    if (!path || !beer_shared_windows_enabled()) return;
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd >= 0 && beer_shared_windows_map(fd, 0))
        g_window_serial = ((atomic_fetch_add(&g_shared_windows->blocks, 1) % 4095u) + 1u) << 16;
    else if (fd >= 0) close(fd);
    unsetenv("_BEER_WINDOWS");
}
static void beer_shared_windows_publish(void);
/* The environment entry for a child process, or NULL. Makes the table on first use. */
static char *beer_shared_windows_env(void)
{
    static char entry[64];
    if (!beer_shared_windows_enabled()) return NULL;
    pthread_mutex_lock(&g_shared_windows_mtx);
    if (!atomic_load(&g_shared_windows)) {
        const int fd = (int)syscall(SYS_memfd_create, "beer-windows", 1u /* MFD_CLOEXEC */);
        if (fd >= 0 && !beer_shared_windows_map(fd, 1)) close(fd);
    }
    if (g_shared_windows_fd >= 0)
        snprintf(entry, sizeof(entry), "_BEER_WINDOWS=/proc/%d/fd/%d", (int)getpid(), g_shared_windows_fd);
    pthread_mutex_unlock(&g_shared_windows_mtx);
    beer_shared_windows_publish();
    return entry[0] ? entry : NULL;
}

static int beer_shared_slot_claim(BeerSharedWindows *t)
{
    for (int pass = 0; pass < 2; ++pass)                                 /* then those of processes that are gone */
        for (int i = 0; i < BEER_SHARED_WINDOW_MAX; ++i) {
            u32 pid = atomic_load(&t->w[i].pid);
            if (pid && (!pass || kill((pid_t)pid, 0) == 0 || errno != ESRCH)) continue;
            if (atomic_compare_exchange_strong(&t->w[i].pid, &pid, (u32)getpid())) {
                atomic_store(&t->w[i].swapchain, 0);
                return i + 1;
            }
        }
    return 0;
}
/* Brings the table in line with this process's windows. Called before a window procedure runs (a program tells its
 * other processes about a new size from there), when windows come and go, and while native events are collected. */
static void beer_shared_windows_publish(void)
{
    BeerSharedWindows *t = atomic_load_explicit(&g_shared_windows, memory_order_acquire);
    if (!t) return;
    XwaylandWindowState state = {0};
    void *display = NULL;
    unsigned long native = 0;
    const int have_native = g_native_hwnd && xwayland_window_get_state(&state);
    (void)xwayland_window_native(&display, &native);
    pthread_mutex_lock(&g_shared_windows_mtx);
    pthread_mutex_lock(&g_beer_windows_mtx);
    for (int i = 0; i < BEER_MAX_WINDOWS; ++i) {
        const BeerWindow *w = &g_beer_windows[i];
        if (!w->used) {
            if (g_shared_slot[i]) atomic_store(&t->w[g_shared_slot[i] - 1].pid, 0);
            g_shared_slot[i] = 0;
            continue;
        }
        BeerSharedWindowData d;
        memset(&d, 0, sizeof(d));
        d.hwnd = w->hwnd; d.parent = w->parent; d.xid = native; d.tid = w->owner_tid;
        if (w->hwnd == g_native_hwnd) {
            d.native = have_native && native;
            d.tid = g_window_thread_id;
            d.style = (u32)g_window_style; d.exstyle = (u32)g_window_exstyle;
            d.x = g_window_outer_x; d.y = g_window_outer_y; d.w = g_window_outer_width; d.h = g_window_outer_height;
            d.cw = state.client_width; d.ch = state.client_height; d.visible = state.visible != 0;
        } else {
            d.style = w->style; d.exstyle = w->exstyle;
            d.x = w->x; d.y = w->y; d.w = w->w; d.h = w->h; d.visible = w->visible != 0;
            beer_window_client_size(w, &d.cw, &d.ch);
            d.popup = g_native_hwnd && !beer_window_is_child(w) && w->parent != (u64)-3;   /* not HWND_MESSAGE */
        }
        if (!g_shared_slot[i] && !(g_shared_slot[i] = beer_shared_slot_claim(t))) continue;
        BeerSharedWindow *s = &t->w[g_shared_slot[i] - 1];
        if (!memcmp(&s->d, &d, sizeof(d))) continue;
        atomic_fetch_add(&s->seq, 1);
        atomic_thread_fence(memory_order_seq_cst);
        memcpy(&s->d, &d, sizeof(d));
        atomic_thread_fence(memory_order_seq_cst);
        atomic_fetch_add(&s->seq, 1);
    }
    pthread_mutex_unlock(&g_beer_windows_mtx);
    pthread_mutex_unlock(&g_shared_windows_mtx);
}
/* A window of another live process of the tree. */
static int beer_foreign_lookup(u64 hwnd, BeerSharedWindowData *out, u32 *owner, int swapchain)
{
    BeerSharedWindows *t = atomic_load_explicit(&g_shared_windows, memory_order_acquire);
    hwnd &= 0xffffffffu;                                                 /* HWNDs are 32 bits, passed sign-extended by some */
    if (!t || hwnd <= FAKE_DESKTOP_HWND) return 0;
    for (int i = 0; i < BEER_SHARED_WINDOW_MAX; ++i) {
        BeerSharedWindow *s = &t->w[i];
        const u32 pid = atomic_load(&s->pid);
        if (!pid || pid == (u32)getpid()) continue;
        for (int tries = 0; tries < 1000; ++tries) {
            const u32 seq = atomic_load(&s->seq);
            BeerSharedWindowData d;
            atomic_thread_fence(memory_order_seq_cst);
            memcpy(&d, &s->d, sizeof(d));
            atomic_thread_fence(memory_order_seq_cst);
            if ((seq & 1u) || seq != atomic_load(&s->seq)) continue;
            if (d.hwnd != hwnd || atomic_load(&s->pid) != pid || (kill((pid_t)pid, 0) != 0 && errno == ESRCH)) break;
            if (out) *out = d;
            if (owner) *owner = pid;
            if (swapchain) atomic_store(&s->swapchain, 1);
            return 1;
        }
    }
    return 0;
}

static int beer_foreign_window(u64 hwnd, BeerSharedWindowData *out, u32 *owner)
{
    return beer_foreign_lookup(hwnd, out, owner, 0);
}
/* Another process presents to this window of ours. */
static int beer_window_has_foreign_swapchain(u64 hwnd)
{
    BeerSharedWindows *t = atomic_load_explicit(&g_shared_windows, memory_order_acquire);
    int found = 0;
    if (!t) return 0;
    pthread_mutex_lock(&g_shared_windows_mtx);
    for (int i = 0; i < BEER_MAX_WINDOWS && !found; ++i)
        found = g_beer_windows[i].used && g_beer_windows[i].hwnd == hwnd && g_shared_slot[i] &&
                atomic_load(&t->w[g_shared_slot[i] - 1].swapchain);
    pthread_mutex_unlock(&g_shared_windows_mtx);
    return found;
}

/* Messages to a window's owner, as X11 client messages on its native window. */
enum { BEER_FOREIGN_SWAPCHAIN = 1, BEER_FOREIGN_FRAME = 2 };
typedef struct { u32 magic, width, height, pad; u64 hwnd; } BeerForeignFrame;
#define BEER_FOREIGN_FRAME_MAGIC 0x31465342u
static void beer_foreign_present_popup(const BeerSharedWindowData *d, u32 width, u32 height, const uint32_t *argb)
{
    /* The newest frames stay open here until the owner has read them; the descriptor's content says what it is. */
    static int ring[16] = { [0 ... 15] = -1 };
    static u32 next;
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    const size_t bytes = (size_t)width * height * 4u;
    const int fd = (int)syscall(SYS_memfd_create, "beer-popup-frame", 1u /* MFD_CLOEXEC */);
    if (fd < 0) return;
    const BeerForeignFrame head = { BEER_FOREIGN_FRAME_MAGIC, width, height, 0, d->hwnd };
    int ok = write(fd, &head, sizeof(head)) == (ssize_t)sizeof(head);
    for (size_t done = 0; ok && done < bytes;) {
        const ssize_t n = write(fd, (const u8 *)argb + done, bytes - done);
        if (n > 0) done += (size_t)n; else if (n == 0 || errno != EINTR) ok = 0;
    }
    if (!ok) { close(fd); return; }
    pthread_mutex_lock(&mutex);
    if (ring[next % 16] >= 0) close(ring[next % 16]);
    ring[next++ % 16] = fd;
    pthread_mutex_unlock(&mutex);
    xwayland_send_owner_message((unsigned long)d->xid, BEER_FOREIGN_FRAME, (u32)d->hwnd, (u32)getpid(), (u32)fd);
}
void beer_popup_present(u64 hwnd, u32 width, u32 height, const uint32_t *argb);
static void beer_foreign_message(const XwaylandEvent *event)
{
    const u64 hwnd = event->message[1];
    if (event->message[0] == BEER_FOREIGN_SWAPCHAIN) {
        if (hwnd == g_native_hwnd) beer_window_note_swapchain(hwnd);
        return;
    }
    if (event->message[0] != BEER_FOREIGN_FRAME) return;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%u/fd/%u", event->message[2], event->message[3]);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    BeerForeignFrame head;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && pread(fd, &head, sizeof(head), 0) == (ssize_t)sizeof(head) &&
        head.magic == BEER_FOREIGN_FRAME_MAGIC && head.hwnd == hwnd && head.width && head.height &&
        head.width <= 16384 && head.height <= 16384 &&
        (u64)st.st_size == sizeof(head) + (u64)head.width * head.height * 4u) {
        const void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            beer_popup_present(hwnd, head.width, head.height, (const uint32_t *)((const u8 *)map + sizeof(head)));
            munmap((void *)(uintptr_t)map, (size_t)st.st_size);
        }
    }
    close(fd);
}
/* A swap chain on hwnd. 1: a foreign native window, which presents from here now go to. */
static int beer_foreign_note_swapchain(u64 hwnd)
{
    BeerSharedWindowData d;
    if (beer_window_find(hwnd) || !beer_foreign_window(hwnd, &d, NULL)) return 0;
    if (d.native) {
        g_foreign_target = d.hwnd;
        xwayland_send_owner_message((unsigned long)d.xid, BEER_FOREIGN_SWAPCHAIN, (u32)d.hwnd, (u32)getpid(), 0);
    }
    fprintf(stderr, "[WIN] swap chain on window 0x%llx of another process (%s, %dx%d)\n", (unsigned long long)d.hwnd,
            d.native ? "presented directly" : d.popup ? "popup" : "no surface", d.cw, d.ch);
    return 1;
}
/* Before a present: points the presenter at the foreign window, if there is one. 0: that window is gone. */
static int beer_foreign_prepare_present(void)
{
    if (!g_foreign_target) return 1;
    BeerSharedWindowData d;
    if (!beer_foreign_window(g_foreign_target, &d, NULL) || !d.native || d.cw <= 0 || d.ch <= 0) return 0;
    return xwayland_window_set_foreign((unsigned long)d.xid, d.cw, d.ch);
}
/* A foreign window that is not its owner's native one: 1, and the frame goes to its owner (argb may be NULL to only ask). */
static int beer_foreign_popup(u64 hwnd, u32 width, u32 height, const uint32_t *argb)
{
    BeerSharedWindowData d;
    if (!beer_foreign_lookup(hwnd, &d, NULL, 1)) return 0;
    if (d.native) {                          /* asked before every present: the window may have become the native one */
        if (g_foreign_target != d.hwnd) (void)beer_foreign_note_swapchain(d.hwnd);
        return 0;
    }
    if (argb && d.popup && d.xid) beer_foreign_present_popup(&d, width, height, argb);
    return 1;
}

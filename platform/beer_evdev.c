#include "beer_evdev.h"
#include "beer_gamepad.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVICES 8
#define BITS(n) (((n) + 7) / 8)
#define TEST_BIT(array, bit) (((array)[(bit) / 8] >> ((bit) % 8)) & 1)

typedef struct { int present, min, max, flat; } Axis;

typedef struct {
    int used, fd, source, player;       /* player: -1 automatic (resolved), 0..3 once placed */
    int vendor, product;
    char id[96], name[64], path[48];
    Axis ax[ABS_CNT > 64 ? 64 : ABS_CNT];
    int right_on_zrz;                   /* generic pads: ABS_Z/ABS_RZ are the right stick, not triggers */
    int analog_triggers;                /* ABS_Z/ABS_RZ seen as triggers: the TL2/TR2 buttons are then redundant */
    int sony;                           /* Sony pads label Square/Triangle the other way round */
    int hat_x, hat_y, dpad_buttons;     /* hat direction (-1/0/1) and BTN_DPAD_* bits (up, down, left, right) */
    uint32_t keys;                      /* XINPUT buttons from keys */
    int lt_button, rt_button;
    BeerGamepadState st;
    int ff_id;                          /* uploaded rumble effect, -1 none */
    int ff_ok;
} Device;

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static Device g_dev[MAX_DEVICES];

/* ---- assignment file ---------------------------------------------------------------------------- */

typedef struct { char id[96]; int player; } Assignment;
static Assignment g_assign[64];
static int g_assign_count;
static time_t g_assign_mtime;
static long g_assign_nsec;

static void config_path(char *out, size_t size)
{
    const char *home = getenv("HOME");
    snprintf(out, size, "%s/.beer/pads.txt", home && *home ? home : "");
}

/* Returns 1 when the file changed (or first load). */
static int load_assignments(void)
{
    char path[512];
    config_path(path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) {
        const int changed = g_assign_count != 0;
        g_assign_count = 0;
        g_assign_mtime = 0;
        g_assign_nsec = 0;
        return changed;
    }
    if (st.st_mtime == g_assign_mtime && st.st_mtim.tv_nsec == g_assign_nsec) return 0;
    g_assign_mtime = st.st_mtime;
    g_assign_nsec = st.st_mtim.tv_nsec;
    g_assign_count = 0;
    FILE *f = fopen(path, "r");
    if (!f) return 1;
    char line[256];
    while (fgets(line, sizeof(line), f) && g_assign_count < 64) {
        if (strncmp(line, "dev|", 4)) continue;
        char *last = strrchr(line, '|');
        if (!last || last == line + 3) continue;
        *last = 0;
        Assignment *a = &g_assign[g_assign_count++];
        snprintf(a->id, sizeof(a->id), "%s", line + 4);
        a->player = atoi(last + 1);
    }
    fclose(f);
    return 1;
}

static int wanted_player(const char *id)   /* -1 automatic, 0 ignored, 1..4 */
{
    for (int i = 0; i < g_assign_count; ++i)
        if (!strcmp(g_assign[i].id, id)) return g_assign[i].player < -1 || g_assign[i].player > 4 ? -1 : g_assign[i].player;
    return -1;
}

/* ---- button and axis mapping -------------------------------------------------------------------- */

static int16_t scale_stick(const Axis *a, int value, int invert)
{
    if (!a->present || a->max <= a->min) return 0;
    const int64_t center2 = (int64_t)a->min + a->max;               /* twice the centre */
    if (a->flat > 0 && (int64_t)value * 2 >= center2 - 2 * a->flat && (int64_t)value * 2 <= center2 + 2 * a->flat) value = (int)(center2 / 2);
    int64_t v = ((int64_t)(value - a->min) * 65535) / (a->max - a->min) - 32768;
    if (v < -32768) v = -32768;
    if (v > 32767) v = 32767;
    if (invert) v = v == -32768 ? 32767 : -v;
    return (int16_t)v;
}

static uint8_t scale_trigger(const Axis *a, int value)
{
    if (!a->present || a->max <= a->min) return 0;
    int64_t v = ((int64_t)(value - a->min) * 255) / (a->max - a->min);
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

static uint16_t key_bit(const Device *d, int code)
{
    switch (code) {
    case BTN_SOUTH: return BEER_PAD_A;
    case BTN_EAST: return BEER_PAD_B;
    /* Linux names the face buttons by position for some drivers and by label for others: xpad reports Xbox X as
     * BTN_NORTH(=BTN_X) and Y as BTN_WEST; hid-playstation reports Square (left) as BTN_WEST. */
    case BTN_NORTH: return d->sony ? BEER_PAD_Y : BEER_PAD_X;
    case BTN_WEST: return d->sony ? BEER_PAD_X : BEER_PAD_Y;
    case BTN_TL: return BEER_PAD_LEFT_SHOULDER;
    case BTN_TR: return BEER_PAD_RIGHT_SHOULDER;
    case BTN_SELECT: return BEER_PAD_BACK;
    case BTN_START: return BEER_PAD_START;
    case BTN_THUMBL: return BEER_PAD_LEFT_THUMB;
    case BTN_THUMBR: return BEER_PAD_RIGHT_THUMB;
    default: return 0;
    }
}

static void rebuild_state(Device *d)
{
    BeerGamepadState *s = &d->st;
    uint16_t b = (uint16_t)d->keys;
    if (d->hat_y < 0 || (d->dpad_buttons & 1)) b |= BEER_PAD_DPAD_UP;
    if (d->hat_y > 0 || (d->dpad_buttons & 2)) b |= BEER_PAD_DPAD_DOWN;
    if (d->hat_x < 0 || (d->dpad_buttons & 4)) b |= BEER_PAD_DPAD_LEFT;
    if (d->hat_x > 0 || (d->dpad_buttons & 8)) b |= BEER_PAD_DPAD_RIGHT;
    s->buttons = b;
    if (!d->analog_triggers) {
        s->left_trigger = d->lt_button ? 255 : 0;
        s->right_trigger = d->rt_button ? 255 : 0;
    }
}

static void apply_event(Device *d, int type, int code, int value)
{
    if (type == EV_KEY) {
        const uint16_t bit = key_bit(d, code);
        if (bit) { if (value) d->keys |= bit; else d->keys &= ~(uint32_t)bit; }
        else if (code == BTN_TL2) d->lt_button = value != 0;
        else if (code == BTN_TR2) d->rt_button = value != 0;
        else if (code >= BTN_DPAD_UP && code <= BTN_DPAD_RIGHT) {
            const int mask = 1 << (code - BTN_DPAD_UP);       /* up, down, left, right */
            if (value) d->dpad_buttons |= mask; else d->dpad_buttons &= ~mask;
        } else return;
        rebuild_state(d);
    } else if (type == EV_ABS && code >= 0 && code < (int)(sizeof(d->ax) / sizeof(d->ax[0]))) {
        const Axis *a = &d->ax[code];
        BeerGamepadState *s = &d->st;
        switch (code) {
        case ABS_X: s->lx = scale_stick(a, value, 0); break;
        case ABS_Y: s->ly = scale_stick(a, value, 1); break;      /* evdev +y is down, XInput +y is up */
        case ABS_RX: s->rx = scale_stick(a, value, 0); break;
        case ABS_RY: s->ry = scale_stick(a, value, 1); break;
        case ABS_Z:
            if (d->right_on_zrz) s->rx = scale_stick(a, value, 0);
            else { s->left_trigger = scale_trigger(a, value); d->analog_triggers = 1; }
            break;
        case ABS_RZ:
            if (d->right_on_zrz) s->ry = scale_stick(a, value, 1);
            else { s->right_trigger = scale_trigger(a, value); d->analog_triggers = 1; }
            break;
        case ABS_HAT0X: d->hat_x = value < 0 ? -1 : value > 0; rebuild_state(d); break;
        case ABS_HAT0Y: d->hat_y = value < 0 ? -1 : value > 0; rebuild_state(d); break;
        default: break;
        }
    }
}

/* ---- devices ------------------------------------------------------------------------------------ */

static int is_gamepad_fd(int fd)
{
    uint8_t keys[BITS(KEY_CNT)] = {0}, abs_bits[BITS(ABS_CNT)] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0) return 0;
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0) return 0;
    return TEST_BIT(keys, BTN_SOUTH) && TEST_BIT(abs_bits, ABS_X) && TEST_BIT(abs_bits, ABS_Y);
}

static void sanitize(char *text)
{
    for (; *text; ++text) if (*text == '|' || *text == '\n' || *text == '\r') *text = '_';
}

static void make_id(int fd, Device *d, const char *path)
{
    struct input_id id = {0};
    char phys[96] = "", uniq[96] = "";
    ioctl(fd, EVIOCGID, &id);
    ioctl(fd, EVIOCGPHYS(sizeof(phys) - 1), phys);
    ioctl(fd, EVIOCGUNIQ(sizeof(uniq) - 1), uniq);
    ioctl(fd, EVIOCGNAME(sizeof(d->name) - 1), d->name);
    d->vendor = id.vendor;
    d->product = id.product;
    snprintf(d->id, sizeof(d->id), "%04x:%04x:%.80s", id.vendor, id.product, uniq[0] ? uniq : phys);
    sanitize(d->id);
    snprintf(d->path, sizeof(d->path), "%s", path);
}

static void read_initial_state(Device *d)
{
    uint8_t keys[BITS(KEY_CNT)] = {0};
    if (ioctl(d->fd, EVIOCGKEY(sizeof(keys)), keys) >= 0) {
        d->keys = 0; d->lt_button = d->rt_button = 0; d->dpad_buttons = 0;
        static const int codes[] = { BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_SELECT, BTN_START,
                                     BTN_THUMBL, BTN_THUMBR, BTN_TL2, BTN_TR2, BTN_DPAD_UP, BTN_DPAD_DOWN,
                                     BTN_DPAD_LEFT, BTN_DPAD_RIGHT };
        for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i)
            if (TEST_BIT(keys, codes[i])) apply_event(d, EV_KEY, codes[i], 1);
    }
    for (int code = 0; code < (int)(sizeof(d->ax) / sizeof(d->ax[0])); ++code) {
        if (!d->ax[code].present) continue;
        struct input_absinfo info;
        if (ioctl(d->fd, EVIOCGABS(code), &info) == 0) apply_event(d, EV_ABS, code, info.value);
    }
}

static void close_device(Device *d)
{
    if (!d->used) return;
    fprintf(stderr, "[PAD] controller removed: %s\n", d->name);
    beer_gamepad_release_source(d->source);
    close(d->fd);
    memset(d, 0, sizeof(*d));
}

/* Gives a device its source and publishes its state. Returns 0 when it has nowhere to go (all players taken). */
static int place_device(Device *d, int wanted)
{
    if (d->source > 0) beer_gamepad_release_source(d->source);
    d->source = beer_gamepad_claim_source(wanted > 0 ? wanted - 1 : -1, BEER_PAD_KIND_DEVICE);
    if (d->source < 0) { d->source = 0; return 0; }
    d->player = beer_gamepad_player_of(d->source);
    beer_gamepad_update(d->source, 1, &d->st);
    return 1;
}

static void open_device(const char *path)
{
    for (int i = 0; i < MAX_DEVICES; ++i)
        if (g_dev[i].used && !strcmp(g_dev[i].path, path)) return;
    Device *slot = NULL;
    for (int i = 0; i < MAX_DEVICES && !slot; ++i) if (!g_dev[i].used) slot = &g_dev[i];
    if (!slot) return;
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);          /* write access is for rumble */
    if (fd < 0) fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || !is_gamepad_fd(fd)) { if (fd >= 0) close(fd); return; }

    Device d;
    memset(&d, 0, sizeof(d));
    d.fd = fd;
    d.ff_id = -1;
    make_id(fd, &d, path);
    d.sony = d.vendor == 0x054c;
    /* A repeated id (two identical pads on one phys string) gets a numeric suffix, in scan order. */
    char base[96];
    snprintf(base, sizeof(base), "%s", d.id);
    for (int n = 2;; ++n) {
        int clash = 0;
        for (int i = 0; i < MAX_DEVICES; ++i) clash |= g_dev[i].used && !strcmp(g_dev[i].id, d.id);
        if (!clash) break;
        snprintf(d.id, sizeof(d.id), "%.88s#%d", base, n);
    }
    for (int code = 0; code < (int)(sizeof(d.ax) / sizeof(d.ax[0])); ++code) {
        struct input_absinfo info;
        if (ioctl(fd, EVIOCGABS(code), &info) == 0 && info.maximum > info.minimum)
            d.ax[code] = (Axis){ 1, info.minimum, info.maximum, info.flat };
    }
    d.right_on_zrz = d.ax[ABS_Z].present && d.ax[ABS_RZ].present && !d.ax[ABS_RX].present && !d.ax[ABS_RY].present;
    uint8_t ffbits[BITS(FF_CNT)] = {0};
    d.ff_ok = ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffbits)), ffbits) >= 0 && TEST_BIT(ffbits, FF_RUMBLE);
    read_initial_state(&d);

    const int wanted = wanted_player(d.id);
    if (wanted == 0) { close(fd); return; }                        /* set to "ignore" */
    d.used = 1;
    *slot = d;
    if (!place_device(slot, wanted)) {
        /* every player is taken: keep the device and retry on the next scan */
        slot->player = -1;
    } else {
        fprintf(stderr, "[PAD] controller \"%s\" (%s) is player %d\n", d.name, d.id, slot->player + 1);
    }
}

static void scan_devices(void)
{
    DIR *dir = opendir("/dev/input");
    if (!dir) return;
    struct dirent *entry;
    char names[64][24];
    int count = 0;
    while ((entry = readdir(dir)) && count < 64)
        if (!strncmp(entry->d_name, "event", 5)) snprintf(names[count++], sizeof(names[0]), "%s", entry->d_name);
    closedir(dir);
    /* scan in event-number order so repeated ids get stable suffixes */
    for (int i = 0; i < count; ++i)
        for (int j = i + 1; j < count; ++j)
            if (atoi(names[j] + 5) < atoi(names[i] + 5)) { char t[24]; memcpy(t, names[i], 24); memcpy(names[i], names[j], 24); memcpy(names[j], t, 24); }
    for (int i = 0; i < count; ++i) {
        char path[48];
        snprintf(path, sizeof(path), "/dev/input/%s", names[i]);
        open_device(path);
    }
}

static void reapply_assignments(void)
{
    for (int i = 0; i < MAX_DEVICES; ++i) {
        Device *d = &g_dev[i];
        if (!d->used) continue;
        const int wanted = wanted_player(d->id);
        if (wanted == 0) { close_device(d); continue; }
        if (wanted > 0 && d->player != wanted - 1) {
            beer_gamepad_assign(d->source, wanted - 1);
            d->player = wanted - 1;
            fprintf(stderr, "[PAD] controller \"%s\" moved to player %d\n", d->name, wanted);
        }
    }
}

static void retry_unplaced(void)
{
    for (int i = 0; i < MAX_DEVICES; ++i) {
        Device *d = &g_dev[i];
        if (d->used && d->player < 0 && place_device(d, wanted_player(d->id)))
            fprintf(stderr, "[PAD] controller \"%s\" is player %d\n", d->name, d->player + 1);
    }
}

static void handle_events(Device *d)
{
    struct input_event ev[64];
    int dirty = 0;
    for (;;) {
        const ssize_t got = read(d->fd, ev, sizeof(ev));
        if (got < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN) close_device(d);       /* ENODEV: unplugged */
            break;
        }
        if (got == 0) { close_device(d); break; }
        for (size_t i = 0; i < (size_t)got / sizeof(ev[0]); ++i) {
            if (ev[i].type == EV_SYN) {
                if (ev[i].code == SYN_DROPPED) { read_initial_state(d); dirty = 1; }
                else if (ev[i].code == SYN_REPORT) dirty = 1;
            } else apply_event(d, ev[i].type, ev[i].code, ev[i].value);
        }
        if (d->used && dirty && d->player >= 0) { beer_gamepad_update(d->source, 1, &d->st); dirty = 0; }
    }
    if (d->used && dirty && d->player >= 0) beer_gamepad_update(d->source, 1, &d->st);
}

/* ---- rumble ------------------------------------------------------------------------------------- */

static void rumble_hook(int player, uint16_t left, uint16_t right)
{
    pthread_mutex_lock(&g_mtx);
    for (int i = 0; i < MAX_DEVICES; ++i) {
        Device *d = &g_dev[i];
        if (!d->used || !d->ff_ok || d->player != player) continue;
        if (!left && !right) {
            if (d->ff_id >= 0) {
                struct input_event stop = { .type = EV_FF, .code = (uint16_t)d->ff_id, .value = 0 };
                if (write(d->fd, &stop, sizeof(stop)) < 0) { /* unplugged; the read side notices */ }
            }
            continue;
        }
        struct ff_effect effect;
        memset(&effect, 0, sizeof(effect));
        effect.type = FF_RUMBLE;
        effect.id = (int16_t)d->ff_id;
        effect.replay.length = 0xffff;
        effect.u.rumble.strong_magnitude = left;      /* heavy motor */
        effect.u.rumble.weak_magnitude = right;
        if (ioctl(d->fd, EVIOCSFF, &effect) < 0) { d->ff_ok = 0; continue; }
        d->ff_id = effect.id;
        struct input_event play = { .type = EV_FF, .code = (uint16_t)d->ff_id, .value = 1 };
        if (write(d->fd, &play, sizeof(play)) < 0) { /* see above */ }
    }
    pthread_mutex_unlock(&g_mtx);
}

/* ---- thread ------------------------------------------------------------------------------------- */

static void *evdev_thread(void *unused)
{
    (void)unused;
    struct timespec last_scan = {0};
    for (;;) {
        struct pollfd fds[MAX_DEVICES];
        int map[MAX_DEVICES], n = 0;
        pthread_mutex_lock(&g_mtx);
        for (int i = 0; i < MAX_DEVICES; ++i)
            if (g_dev[i].used) { fds[n] = (struct pollfd){ .fd = g_dev[i].fd, .events = POLLIN }; map[n++] = i; }
        pthread_mutex_unlock(&g_mtx);
        poll(fds, (nfds_t)n, 250);
        pthread_mutex_lock(&g_mtx);
        for (int k = 0; k < n; ++k)
            if ((fds[k].revents & (POLLIN | POLLERR | POLLHUP)) && g_dev[map[k]].used && g_dev[map[k]].fd == fds[k].fd)
                handle_events(&g_dev[map[k]]);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec != last_scan.tv_sec) {              /* once a second: hot-plug and assignment changes */
            last_scan = now;
            if (load_assignments()) reapply_assignments();
            scan_devices();
            retry_unplaced();
        }
        pthread_mutex_unlock(&g_mtx);
    }
    return NULL;
}

void beer_evdev_start(void)
{
    static int started;
    const char *off = getenv("BEER_PAD_EVDEV");
    if (started || (off && !strcmp(off, "0"))) return;
    started = 1;
    beer_gamepad_add_vibration_hook(rumble_hook);
    pthread_t thread;
    if (pthread_create(&thread, NULL, evdev_thread, NULL) == 0) pthread_detach(thread);
}

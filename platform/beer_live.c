#define _GNU_SOURCE
#include "beer_live.h"
#include "beer_control.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Integer math only (the loader is built without SSE). */

extern char **environ;

#define IN_FLIGHT 4                      /* frames recorded and not yet received by the viewer */
#define TIMES 64
#define MAX_PACKET (8u << 20)

enum { P_SIZE = 0, P_KEY = 1, P_DELTA = 2, P_NOTE = 3 };   /* packet types; see the docs */

typedef struct { int slot; const uint8_t *rgba; uint32_t w, h; uint64_t taken; BeerCaptureRelease release; } Frame;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int busy;                            /* a viewer is being served (until its threads are gone) */
    int fd, stopping;
    int fps, height, bitrate;

    uint64_t next_ns;                    /* earliest time of the next frame */
    uint64_t taken[TIMES];               /* when the not yet pushed frames were recorded (oldest first) */
    unsigned taken_head, taken_tail;
    int in_flight;
    uint64_t last_progress;
    int paused;

    Frame frame;                         /* newest frame waiting for the encoder */
    int have_frame;

    uint64_t sent_ns[TIMES];             /* by encoded frame number: when the game showed it */
    uint32_t encoded, shown;
    uint32_t delay_us;                   /* smoothed: game's frame -> on the viewer's screen */
    uint64_t skipped, received;
    uint64_t encode_us;                  /* smoothed: game's frame -> encoded */
} L = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .fd = -1 };

static atomic_int g_live;
static pthread_mutex_t send_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int beer_live_active(void) { return atomic_load_explicit(&g_live, memory_order_relaxed); }

/* ------------------------------------------------------------------ frames from the post pass */

int beer_live_poll(uint32_t src_w, uint32_t src_h, uint32_t *out_w, uint32_t *out_h, uint64_t *due)
{
    if (!beer_live_active() || src_w < 16 || src_h < 16) return 0;
    int want = 0;
    pthread_mutex_lock(&L.lock);
    const uint64_t now = now_ns();
    /* Two seconds without any progress: a frame was lost on the way, count again. */
    if (L.in_flight >= IN_FLIGHT && now - L.last_progress > 2000000000ull) { L.in_flight = 0; L.last_progress = now; }
    if (!L.stopping && now >= L.next_ns && L.taken_tail - L.taken_head < TIMES) {
        if (L.in_flight >= IN_FLIGHT) L.skipped++;
        else {
            const uint32_t h = L.height > 0 && (uint32_t)L.height < src_h ? (uint32_t)L.height : src_h;
            *out_w = (uint32_t)((uint64_t)src_w * h / src_h) & ~1u;
            *out_h = h & ~1u;
            *due = BEER_LIVE_DUE;
            want = 1;
        }
    }
    pthread_mutex_unlock(&L.lock);
    return want;
}

void beer_live_commit(void)
{
    pthread_mutex_lock(&L.lock);
    const uint64_t now = now_ns(), step = 1000000000ull / (uint64_t)L.fps;
    /* Keeps the average rate, and lets a game that runs at the same rate be a little early. */
    L.next_ns = L.next_ns + step > now ? L.next_ns + step : now + step * 7 / 8;
    if (!L.in_flight) L.last_progress = now;
    L.in_flight++;
    L.taken[L.taken_tail++ % TIMES] = now;
    pthread_mutex_unlock(&L.lock);
}

static void forget_locked(void) { if (L.in_flight > 0) L.in_flight--; }

int beer_live_push(int slot, const uint8_t *rgba, uint32_t w, uint32_t h, BeerCaptureRelease release)
{
    Frame old = {0};
    int drop_old = 0;
    pthread_mutex_lock(&L.lock);
    const uint64_t taken = L.taken_head != L.taken_tail ? L.taken[L.taken_head++ % TIMES] : now_ns();
    const int take = beer_live_active() && !L.stopping;
    if (take) {
        if (L.have_frame) { old = L.frame; drop_old = 1; forget_locked(); L.skipped++; }   /* the newer one is better */
        L.frame = (Frame){ slot, rgba, w, h, taken, release };
        L.have_frame = 1;
        pthread_cond_broadcast(&L.cond);
    } else forget_locked();
    pthread_mutex_unlock(&L.lock);
    if (drop_old) old.release(old.slot);
    if (!take) release(slot);
    return take;
}

/* ------------------------------------------------------------------ to the viewer */

static int send_all(int fd, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size) {
        const ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; return 0; }
        p += n;
        size -= (size_t)n;
    }
    return 1;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* size, number, delay (0.1 ms), type; then the data. Everything big endian. */
static int send_packet(int type, uint32_t number, const uint8_t *data, uint32_t size)
{
    uint8_t header[11];
    pthread_mutex_lock(&L.lock);
    const uint32_t delay = L.delay_us / 100u;
    const int fd = L.fd;
    pthread_mutex_unlock(&L.lock);
    put32(header, size);
    put32(header + 4, number);
    header[8] = (uint8_t)((delay > 65535 ? 65535 : delay) >> 8);
    header[9] = (uint8_t)(delay > 65535 ? 65535 : delay);
    header[10] = (uint8_t)type;
    pthread_mutex_lock(&send_lock);
    const int ok = fd >= 0 && send_all(fd, header, sizeof(header)) && send_all(fd, data, size);
    pthread_mutex_unlock(&send_lock);
    return ok;
}

static int note(const char *text) { return send_packet(P_NOTE, 0, (const uint8_t *)text, (uint32_t)strlen(text)); }

void beer_live_paused(int paused)
{
    if (!beer_live_active()) return;
    pthread_mutex_lock(&L.lock);
    L.paused = paused;
    pthread_cond_broadcast(&L.cond);     /* the feeder tells the viewer: never send from the presenting thread */
    pthread_mutex_unlock(&L.lock);
}

/* ------------------------------------------------------------------ the encoder (an ffmpeg child) */

static const char *const encoders[] = { "h264_nvenc", "h264_vaapi", "libx264" };
#define ENCODERS 3

typedef struct { pid_t pid; int in, out; uint32_t w, h; pthread_t reader; int reading; atomic_int packets; } Encoder;

static int read_all(int fd, void *data, size_t size)
{
    uint8_t *p = data;
    while (size) {
        const ssize_t n = read(fd, p, size);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; return 0; }
        p += n;
        size -= (size_t)n;
    }
    return 1;
}

/* AVC configuration record -> Annex B parameter sets, behind the picture size. */
static uint32_t parameter_sets(const uint8_t *in, uint32_t size, uint8_t *out, uint32_t room)
{
    uint32_t at = 5, used = 0;
    for (int set = 0; set < 2; ++set) {
        if (at >= size) return 0;
        const int count = set == 0 ? in[at] & 31 : in[at];
        ++at;
        for (int i = 0; i < count; ++i) {
            if (at + 2 > size) return 0;
            const uint32_t n = (uint32_t)in[at] << 8 | in[at + 1];
            at += 2;
            if (n > size - at || used + n + 4 > room) return 0;
            put32(out + used, 1);
            memcpy(out + used + 4, in + at, n);
            used += n + 4;
            at += n;
        }
    }
    return used;
}

/* ffmpeg writes FLV: every tag carries its size in front, so a frame goes out the moment it is complete. */
static void *reader_main(void *opaque)
{
    Encoder *e = opaque;
    uint8_t head[13], *data = NULL;
    uint32_t room = 0;
    int ok = 1;                                                  /* the viewer takes what it is sent */
    if (!read_all(e->out, head, 13)) ok = -1;                    /* the encoder never started */
    while (ok > 0) {
        if (!read_all(e->out, head, 11)) break;
        const uint32_t size = (uint32_t)head[1] << 16 | (uint32_t)head[2] << 8 | head[3];
        if (size + 4 > room) {
            uint8_t *grown = size < MAX_PACKET ? realloc(data, size + 4) : NULL;
            if (!grown) break;
            data = grown;
            room = size + 4;
        }
        if (!read_all(e->out, data, size + 4)) break;
        if (head[0] != 9 || size < 5) continue;                  /* 9: video */
        if (data[1] == 0) {
            uint8_t sets[1024];
            put32(sets, e->w << 16 | e->h);
            const uint32_t n = parameter_sets(data + 5, size - 5, sets + 4, sizeof(sets) - 4);
            if (n) ok = send_packet(P_SIZE, 0, sets, n + 4);
        } else if (data[1] == 1) {
            uint32_t at = 5;
            while (at + 4 <= size) {                             /* lengths -> start codes */
                const uint32_t n = (uint32_t)data[at] << 24 | (uint32_t)data[at + 1] << 16 | (uint32_t)data[at + 2] << 8 | data[at + 3];
                put32(data + at, 1);
                if (n > size - at - 4) break;
                at += 4 + n;
            }
            pthread_mutex_lock(&L.lock);
            const uint32_t number = L.encoded++;
            const int64_t us = (int64_t)(now_ns() - L.sent_ns[number % TIMES]) / 1000;
            L.encode_us = L.encode_us ? (uint64_t)((int64_t)L.encode_us + (us - (int64_t)L.encode_us) / 16) : (uint64_t)us;
            pthread_mutex_unlock(&L.lock);
            atomic_fetch_add(&e->packets, 1);
            ok = send_packet((data[0] >> 4) == 1 ? P_KEY : P_DELTA, number, data + 5, size - 5);
        }
    }
    free(data);
    if (!ok) {
        pthread_mutex_lock(&L.lock);
        L.stopping = 1;
        pthread_cond_broadcast(&L.cond);
        pthread_mutex_unlock(&L.lock);
    }
    while (read(e->out, head, sizeof(head)) > 0) { }             /* lets ffmpeg finish */
    return NULL;
}

static int start_encoder(Encoder *e, const char *codec, uint32_t w, uint32_t h)
{
    int in[2], out[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in) != 0) return 0;
    if (pipe2(out, O_CLOEXEC) != 0) { close(in[0]); close(in[1]); return 0; }
    int buffer = 8 << 20;
    setsockopt(in[0], SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
    const struct timeval timeout = { 5, 0 };                     /* an encoder that stops reading is replaced */
    setsockopt(in[0], SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    char size[32], fps[16], rate[24], window[24];
    snprintf(size, sizeof(size), "%ux%u", w, h);
    snprintf(fps, sizeof(fps), "%d", L.fps);
    snprintf(rate, sizeof(rate), "%dk", L.bitrate);
    snprintf(window, sizeof(window), "%dk", L.bitrate * 2 / L.fps + 1);   /* no frame much larger than the others */
    const char *ffmpeg = getenv("BEER_FFMPEG");
    const int vaapi = strstr(codec, "_vaapi") != NULL, nvenc = strstr(codec, "_nvenc") != NULL;
    const char *a[64];
    int n = 0;
#define A(...) do { const char *const more[] = { __VA_ARGS__ }; for (size_t i_ = 0; i_ < sizeof(more) / sizeof(more[0]); ++i_) a[n++] = more[i_]; } while (0)
    A(ffmpeg && *ffmpeg ? ffmpeg : "ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "error");
    if (vaapi) A("-vaapi_device", "/dev/dri/renderD128");
    A("-probesize", "32", "-analyzeduration", "0", "-f", "rawvideo", "-pix_fmt", "rgb0", "-video_size", size, "-framerate", fps,
      "-i", "pipe:0", "-fps_mode", "passthrough");
    if (vaapi) A("-vf", "format=nv12,hwupload");
    else if (!nvenc) A("-pix_fmt", "yuv420p");
    A("-c:v", codec);
    if (nvenc) A("-preset", "p2", "-tune", "ull", "-rc", "cbr", "-zerolatency", "1", "-delay", "0");
    else if (vaapi) A("-rc_mode", "CBR", "-async_depth", "1");
    else A("-preset", "ultrafast", "-tune", "zerolatency");
    A("-bf", "0", "-b:v", rate, "-maxrate", rate, "-bufsize", window, "-g", "600", "-flush_packets", "1", "-f", "flv", "pipe:1");
#undef A
    a[n] = NULL;

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[1], 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], 1);
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
    posix_spawn_file_actions_addclosefrom_np(&actions, 3);
#endif
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t none, defaults;
    sigemptyset(&none);
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE); sigaddset(&defaults, SIGINT); sigaddset(&defaults, SIGTERM); sigaddset(&defaults, SIGCHLD);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    size_t count = 0;
    while (environ && environ[count]) ++count;
    char **env = calloc(count + 1, sizeof(char *));              /* the game's preloads have no business in ffmpeg */
    for (size_t i = 0, k = 0; env && i < count; ++i)
        if (strncmp(environ[i], "LD_PRELOAD=", 11)) env[k++] = environ[i];
    const int rc = posix_spawnp(&e->pid, a[0], &actions, &attr, (char *const *)a, env ? env : environ);
    free(env);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(in[1]);
    close(out[1]);
    if (rc != 0) { fprintf(stderr, "[LIVE] cannot start %s: %s\n", a[0], strerror(rc)); close(in[0]); close(out[0]); e->pid = 0; return 0; }
    e->in = in[0];
    e->out = out[0];
    e->w = w;
    e->h = h;
    atomic_store(&e->packets, 0);
    e->reading = pthread_create(&e->reader, NULL, reader_main, e) == 0;
    fprintf(stderr, "[LIVE] %s %ux%u, up to %d fps, %d kbit/s\n", codec, w, h, L.fps, L.bitrate);
    return 1;
}

static void stop_encoder(Encoder *e)
{
    if (e->pid <= 0) return;
    close(e->in);
    int status, gone = 0;
    for (int i = 0; i < 40 && !gone; ++i) {
        gone = waitpid(e->pid, &status, WNOHANG) != 0;
        if (!gone) usleep(25000);
    }
    if (!gone) { kill(e->pid, SIGKILL); waitpid(e->pid, &status, 0); }
    if (e->reading) pthread_join(e->reader, NULL);
    close(e->out);
    e->pid = 0;
}

static void *feeder_main(void *opaque)
{
    (void)opaque;
    Encoder e = {0};
    uint32_t fed = 0;
    int choice = access("/dev/nvidiactl", F_OK) == 0 ? 0 : access("/dev/dri/renderD128", F_OK) == 0 ? 1 : 2, told = 0;
    const char *forced = getenv("BEER_LIVE_ENCODER");
    for (int i = 0; forced && i < ENCODERS; ++i) if (!strcmp(forced, encoders[i])) choice = i;
    for (;;) {
        pthread_mutex_lock(&L.lock);
        while (!L.have_frame && !L.stopping && L.paused == told) pthread_cond_wait(&L.cond, &L.lock);
        const int stopping = L.stopping, paused = L.paused, have = L.have_frame;
        const Frame f = L.frame;
        L.have_frame = 0;
        pthread_mutex_unlock(&L.lock);
        if (stopping) { if (have) f.release(f.slot); break; }
        if (paused != told) { told = paused; note(paused ? "The computer is recording or streaming; the picture returns afterwards." : ""); }
        if (!have) continue;

        if (e.pid && (e.w != f.w || e.h != f.h)) stop_encoder(&e);
        if (!e.pid) {
            pthread_mutex_lock(&L.lock);
            L.in_flight = 1;                                     /* only this frame */
            fed = L.encoded;
            pthread_mutex_unlock(&L.lock);
            if (!start_encoder(&e, encoders[choice], f.w, f.h)) { f.release(f.slot); note("ffmpeg does not start on the computer."); break; }
        }
        pthread_mutex_lock(&L.lock);
        L.sent_ns[fed++ % TIMES] = f.taken;                      /* one packet per frame, in order */
        pthread_mutex_unlock(&L.lock);
        const int ok = send_all(e.in, f.rgba, (size_t)f.w * f.h * 4);
        f.release(f.slot);
        if (!ok) {
            const int worked = atomic_load(&e.packets) > 0;
            stop_encoder(&e);
            if (!worked && ++choice >= ENCODERS) { note("No video encoder works on the computer (ffmpeg with h264_nvenc, h264_vaapi or libx264)."); break; }
            fprintf(stderr, "[LIVE] the encoder stopped; trying %s\n", encoders[choice]);
        }
    }
    stop_encoder(&e);
    pthread_mutex_lock(&L.lock);
    L.stopping = 1;
    if (L.fd >= 0) shutdown(L.fd, SHUT_RDWR);
    pthread_mutex_unlock(&L.lock);
    return NULL;
}

/* ------------------------------------------------------------------ the viewer's connection */

static int option(const char *request, const char *key, int fallback, int lo, int hi)
{
    int32_t v;
    if (!beer_json_milli(request, key, &v)) return fallback;
    v /= 1000;
    return v < lo ? lo : v > hi ? hi : v;
}

void beer_live_serve(int fd, const char *request)
{
    pthread_mutex_lock(&L.lock);
    for (int i = 0; L.busy && i < 100; ++i) {                    /* a newer viewer replaces the one before */
        L.stopping = 1;
        if (L.fd >= 0) shutdown(L.fd, SHUT_RDWR);
        pthread_cond_broadcast(&L.cond);
        pthread_mutex_unlock(&L.lock);
        usleep(30000);
        pthread_mutex_lock(&L.lock);
    }
    if (L.busy) {
        pthread_mutex_unlock(&L.lock);
        static const char busy[] = "{\"ok\":false,\"error\":\"another phone is showing the picture\"}\n";
        send_all(fd, busy, sizeof(busy) - 1);
        return;
    }
    L.busy = 1;
    L.fd = fd;
    L.stopping = 0;
    L.fps = option(request, "fps", 60, 10, 120);
    L.height = option(request, "height", 720, 144, 2160);
    L.bitrate = option(request, "bitrate", 15000, 500, 80000);
    L.next_ns = 0;
    L.taken_head = L.taken_tail = 0;
    L.in_flight = 0;
    L.encoded = L.shown = 0;
    L.delay_us = 0;
    L.encode_us = L.skipped = L.received = 0;
    L.paused = 0;
    pthread_mutex_unlock(&L.lock);

    static const char yes[] = "{\"ok\":true,\"video\":\"h264\"}\n";
    const struct timeval patience = { 5, 0 };                    /* a viewer that takes nothing for this long is gone */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
    pthread_t feeder;
    int started = 0;
    if (send_all(fd, yes, sizeof(yes) - 1) && pthread_create(&feeder, NULL, feeder_main, NULL) == 0) {
        started = 1;
        atomic_store(&g_live, 1);
    }
    uint8_t ack[5];
    while (started && read_all(fd, ack, sizeof(ack))) {          /* 'r'eceived, 's'hown, 'k'eep alive; a number */
        const uint32_t number = (uint32_t)ack[1] << 24 | (uint32_t)ack[2] << 16 | (uint32_t)ack[3] << 8 | ack[4];
        const uint64_t now = now_ns();
        pthread_mutex_lock(&L.lock);
        if (ack[0] == 'r') { forget_locked(); L.received++; L.last_progress = now; }
        else if (ack[0] == 's' && L.encoded - number <= TIMES / 2) {
            const int64_t us = (int64_t)(now - L.sent_ns[number % TIMES]) / 1000;
            L.delay_us = L.delay_us ? (uint32_t)((int64_t)L.delay_us + (us - (int64_t)L.delay_us) / 16) : (uint32_t)us;
            if (++L.shown % 1800 == 0)
                fprintf(stderr, "[LIVE] %u shown, %llu skipped, delay %u.%u ms (encoded after %llu.%llu)\n", L.shown, (unsigned long long)L.skipped,
                        L.delay_us / 1000, L.delay_us / 100 % 10, (unsigned long long)(L.encode_us / 1000), (unsigned long long)(L.encode_us / 100 % 10));
        }
        pthread_mutex_unlock(&L.lock);
    }
    atomic_store(&g_live, 0);
    pthread_mutex_lock(&L.lock);
    L.stopping = 1;
    pthread_cond_broadcast(&L.cond);
    pthread_mutex_unlock(&L.lock);
    shutdown(fd, SHUT_RDWR);
    if (started) pthread_join(feeder, NULL);
    pthread_mutex_lock(&L.lock);
    if (L.have_frame) { L.frame.release(L.frame.slot); L.have_frame = 0; }
    fprintf(stderr, "[LIVE] viewer left: %u encoded, %llu received, %u shown, %llu skipped, delay %u us, encoded after %llu us\n", L.encoded,
            (unsigned long long)L.received, L.shown, (unsigned long long)L.skipped, L.delay_us, (unsigned long long)L.encode_us);
    L.fd = -1;
    L.busy = 0;
    pthread_mutex_unlock(&L.lock);
}

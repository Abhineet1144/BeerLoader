/* Empty command lists between real ones on three queues (direct, compute, copy), ordered by fences. Data must pass
 * through every queue and every fence must be reached, with BEER_BD12_SKIP_EMPTY and BEER_BD12_SIGNAL_CPU on or off. */
#include "bd12_com.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#define V(o, s) (((void **)(*(void ***)(o)))[s])
#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "FAIL: %s (line %d, round %u)\n", m, __LINE__, round); return 1; } } while (0)
typedef HR(MS *MakeFn)(void *, const void *, const uint8_t *, void **);
static void *dev;
static void *buffer(uint32_t heap, uint32_t state)
{
    uint8_t p[20] = { 0 }, d[56] = { 0 }; void *r = NULL;
    const uint32_t one = 1; const uint64_t size = 65536; const uint16_t s = 1;
    memcpy(p, &heap, 4); memcpy(d, &one, 4); memcpy(d + 16, &size, 8); memcpy(d + 24, &one, 4); memcpy(d + 28, &s, 2);
    memcpy(d + 30, &s, 2); memcpy(d + 36, &one, 4); memcpy(d + 44, &one, 4);
    ((HR(MS *)(void *, const void *, uint32_t, const void *, uint32_t, const void *, const uint8_t *, void **))V(dev, 27))(dev, p, 0, d, state, NULL, com_iid_iunknown, &r);
    return r;
}
static void copy(void *l, void *dst, void *src) { ((void(MS *)(void *, void *, uint64_t, void *, uint64_t, uint64_t))V(l, 15))(l, dst, 0, src, 0, 65536); }
static void run(void *q, uint32_t n, void **l) { ((void(MS *)(void *, uint32_t, void **))V(q, 10))(q, n, l); }
static int op(void *q, int slot, void *f, uint64_t v) { return ((HR(MS *)(void *, void *, uint64_t))V(q, slot))(q, f, v) == 0; }
int main(void)
{
    uint32_t round = 0;
    beer_bd12_create_device(com_iid_iunknown, &dev); CHECK(dev, "device");
    void *q[3], *a[3], *l[7], *f[4];
    static const uint32_t type[3] = { 0, 2, 3 }, of[7] = { 0, 1, 1, 1, 2, 0, 0 };   /* list -> queue */
    for (int i = 0; i < 3; ++i) {
        const uint32_t d[4] = { type[i] };
        CHECK(((MakeFn)V(dev, 8))(dev, d, com_iid_iunknown, &q[i]) == 0, "queue");
        CHECK(((HR(MS *)(void *, uint32_t, const uint8_t *, void **))V(dev, 9))(dev, type[i], com_iid_iunknown, &a[i]) == 0, "allocator");
    }
    for (int i = 0; i < 4; ++i) CHECK(((HR(MS *)(void *, uint64_t, uint32_t, const uint8_t *, void **))V(dev, 36))(dev, 0, 0, com_iid_iunknown, &f[i]) == 0, "fence");
    for (int i = 0; i < 7; ++i) {
        CHECK(((HR(MS *)(void *, uint32_t, uint32_t, void *, void *, const uint8_t *, void **))V(dev, 12))(dev, 0, type[of[i]], a[of[i]], NULL, com_iid_iunknown, &l[i]) == 0, "list");
        ((HR(MS *)(void *))V(l[i], 9))(l[i]);
    }
    void *up = buffer(2, 0xAC3), *m1 = buffer(1, 0), *m2 = buffer(1, 0), *rb = buffer(3, 0x400); uint32_t *src = NULL, *dst = NULL;
    CHECK(up && m1 && m2 && rb, "buffers");
    ((HR(MS *)(void *, uint32_t, const void *, void **))V(up, 8))(up, 0, NULL, (void **)&src); ((HR(MS *)(void *, uint32_t, const void *, void **))V(rb, 8))(rb, 0, NULL, (void **)&dst);
    CHECK(src && dst, "map");
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (round = 1; round <= 500; ++round) {
        for (uint32_t i = 0; i < 16384; ++i) src[i] = i * 2654435761u + round;
        memset(dst, 0xcd, 65536);
        for (int i = 0; i < 3; ++i) CHECK(((HR(MS *)(void *))V(a[i], 8))(a[i]) == 0, "allocator reset");
        for (int i = 0; i < 7; ++i) CHECK(((HR(MS *)(void *, void *, void *))V(l[i], 10))(l[i], a[of[i]], NULL) == 0, "list reset");
        copy(l[0], m1, up); copy(l[2], m2, m1); copy(l[5], rb, m2);
        ((void(MS *)(void *, uint32_t))V(l[6], 20))(l[6], 4);            /* state only: topology */
        for (int i = 0; i < 7; ++i) CHECK(((HR(MS *)(void *))V(l[i], 9))(l[i]) == 0, "close");
        void *first[2] = { l[6], l[0] }, *mid[3] = { l[1], l[2], l[3] };
        run(q[0], 2, first); CHECK(op(q[0], 14, f[0], round), "signal 0");
        CHECK(op(q[1], 15, f[0], round), "wait 0"); run(q[1], 3, mid); CHECK(op(q[1], 14, f[1], round), "signal 1");
        if (round & 1) CHECK(op(q[2], 15, f[1], round), "wait 1");
        run(q[2], 1, &l[4]); CHECK(op(q[2], 14, f[2], round), "signal 2");   /* an empty list alone, with and without a Wait */
        CHECK(op(q[0], 15, f[1], round) && op(q[0], 15, f[2], round), "wait 2"); run(q[0], 1, &l[5]); CHECK(op(q[0], 14, f[3], round), "signal 3");
        CHECK(((HR(MS *)(void *, uint64_t, uint64_t))V(f[3], 9))(f[3], round, 0) == 0, "cpu wait");
        for (int i = 0; i < 4; ++i) CHECK(((uint64_t(MS *)(void *))V(f[i], 8))(f[i]) == round, "every fence reached its value");
        for (uint32_t i = 0; i < 16384; ++i) CHECK(dst[i] == i * 2654435761u + round, "data through all queues");
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("PASS empty lists between real ones on three queues, 500 rounds, %.0f us each\n", ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / 5e5);
    return 0;
}

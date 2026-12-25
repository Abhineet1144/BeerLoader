#include "beer_gamepad.h"

#include <pthread.h>
#include <string.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static BeerGamepadState g_sources[BEER_PAD_SOURCES];
static int g_connected[BEER_PAD_SOURCES];
static int g_claimed[BEER_PAD_SOURCES];            /* kind of a claimed pool source, 0 = free */
static int g_player[BEER_PAD_SOURCES];             /* player each source feeds (zero-initialised = player 0) */
static uint32_t g_packet[BEER_PAD_PLAYERS];
static uint32_t g_polls[BEER_PAD_PLAYERS];   /* racy by design: a diagnostic */
static uint16_t g_vib[BEER_PAD_PLAYERS][2];
static void (*g_vib_hooks[4])(int, uint16_t, uint16_t);

static void (*g_device_hook)(void);

static int valid_player(int player) { return player >= 0 && player < BEER_PAD_PLAYERS; }

void beer_gamepad_update(int source, int connected, const BeerGamepadState *state)
{
    if (source < 0 || source >= BEER_PAD_SOURCES) return;
    pthread_mutex_lock(&g_lock);
    BeerGamepadState next;
    if (connected && state) next = *state;
    else memset(&next, 0, sizeof(next));
    const int device_changed = g_connected[source] != (connected != 0);
    void (*hook)(void) = g_device_hook;
    if (device_changed || memcmp(&g_sources[source], &next, sizeof(next)))
        ++g_packet[g_player[source]];
    g_sources[source] = next;
    g_connected[source] = connected != 0;
    pthread_mutex_unlock(&g_lock);
    if (device_changed && hook) hook();
}

void beer_gamepad_set_device_hook(void (*hook)(void))
{
    pthread_mutex_lock(&g_lock);
    g_device_hook = hook;
    pthread_mutex_unlock(&g_lock);
}

void beer_gamepad_assign(int source, int player)
{
    if (source < 0 || source >= BEER_PAD_SOURCES || !valid_player(player)) return;
    pthread_mutex_lock(&g_lock);
    if (g_player[source] != player) {
        ++g_packet[g_player[source]];
        ++g_packet[player];
        g_player[source] = player;
    }
    pthread_mutex_unlock(&g_lock);
}

int beer_gamepad_player_of(int source)
{
    return source >= 0 && source < BEER_PAD_SOURCES ? g_player[source] : 0;
}

int beer_gamepad_kind_of(int source)
{
    return source >= BEER_PAD_SOURCE_POOL0 && source < BEER_PAD_SOURCES ? g_claimed[source] : BEER_PAD_KIND_FIXED;
}

/* g_lock held */
static int player_in_use(int player)
{
    for (int i = 0; i < BEER_PAD_SOURCES; ++i)
        if (g_player[i] == player && (g_connected[i] || g_claimed[i])) return 1;
    return 0;
}

int beer_gamepad_claim_source(int player, int kind)
{
    int found = -1;
    pthread_mutex_lock(&g_lock);
    if (player < 0) {
        for (int p = 0; p < BEER_PAD_PLAYERS && player < 0; ++p)
            if (!player_in_use(p)) player = p;
    }
    if (valid_player(player)) {
        for (int i = BEER_PAD_SOURCE_POOL0; i < BEER_PAD_SOURCES && found < 0; ++i) {
            if (g_claimed[i]) continue;
            g_claimed[i] = kind;
            g_player[i] = player;
            ++g_packet[player];
            found = i;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

void beer_gamepad_release_source(int source)
{
    if (source < BEER_PAD_SOURCE_POOL0 || source >= BEER_PAD_SOURCES) return;
    beer_gamepad_update(source, 0, NULL);
    pthread_mutex_lock(&g_lock);
    g_claimed[source] = 0;
    pthread_mutex_unlock(&g_lock);
}

void beer_gamepad_set_vibration(int player, uint16_t left, uint16_t right)
{
    if (!valid_player(player)) return;
    void (*hooks[4])(int, uint16_t, uint16_t);
    pthread_mutex_lock(&g_lock);
    const int changed = left != g_vib[player][0] || right != g_vib[player][1];
    g_vib[player][0] = left;
    g_vib[player][1] = right;
    memcpy(hooks, g_vib_hooks, sizeof(hooks));
    pthread_mutex_unlock(&g_lock);
    if (changed)
        for (int i = 0; i < 4; ++i)
            if (hooks[i]) hooks[i](player, left, right);
}

void beer_gamepad_get_vibration(int player, uint16_t *left, uint16_t *right)
{
    if (!valid_player(player)) return;
    pthread_mutex_lock(&g_lock);
    if (left) *left = g_vib[player][0];
    if (right) *right = g_vib[player][1];
    pthread_mutex_unlock(&g_lock);
}

void beer_gamepad_add_vibration_hook(void (*hook)(int, uint16_t, uint16_t))
{
    pthread_mutex_lock(&g_lock);
    int slot = -1;
    for (int i = 0; i < 4; ++i) {
        if (g_vib_hooks[i] == hook) { slot = -2; break; }
        if (!g_vib_hooks[i] && slot < 0) slot = i;
    }
    if (slot >= 0) g_vib_hooks[slot] = hook;
    pthread_mutex_unlock(&g_lock);
}

static int16_t stronger(int16_t a, int16_t b)
{
    return (a < 0 ? -(int)a : a) >= (b < 0 ? -(int)b : b) ? a : b;
}

int beer_gamepad_read(int player, BeerGamepadState *state, uint32_t *packet)
{
    BeerGamepadState merged;
    memset(&merged, 0, sizeof(merged));
    int connected = 0;
    if (!valid_player(player)) return 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < BEER_PAD_SOURCES; ++i) {
        if (!g_connected[i] || g_player[i] != player) continue;
        const BeerGamepadState *s = &g_sources[i];
        connected = 1;
        merged.buttons |= s->buttons;
        if (s->left_trigger > merged.left_trigger) merged.left_trigger = s->left_trigger;
        if (s->right_trigger > merged.right_trigger) merged.right_trigger = s->right_trigger;
        merged.lx = stronger(merged.lx, s->lx);
        merged.ly = stronger(merged.ly, s->ly);
        merged.rx = stronger(merged.rx, s->rx);
        merged.ry = stronger(merged.ry, s->ry);
    }
    if (packet) *packet = g_packet[player];
    pthread_mutex_unlock(&g_lock);
    if (state) *state = merged;
    return connected;
}

void beer_gamepad_note_poll(int player) { if (valid_player(player)) ++g_polls[player]; }
uint32_t beer_gamepad_polls(int player) { return valid_player(player) ? g_polls[player] : 0; }

int beer_gamepad_sources(int player, uint32_t *source_mask)
{
    int count = 0;
    uint32_t mask = 0;
    if (valid_player(player)) {
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < BEER_PAD_SOURCES; ++i)
            if (g_connected[i] && g_player[i] == player) { ++count; mask |= 1u << i; }
        pthread_mutex_unlock(&g_lock);
    }
    if (source_mask) *source_mask = mask;
    return count;
}

#ifndef BEER_GAMEPAD_H
#define BEER_GAMEPAD_H

#include <stdint.h>

/* Up to four virtual Xbox controllers (XInput users 0..3). Each is fed by any number of input sources: the Android
 * on-screen pad, a physical gamepad, remote clients of the control socket (a phone)... Sources assigned to the same
 * player are merged (buttons ORed, the stronger trigger and stick deflection wins). A player reads as connected while
 * at least one of its sources is. */

/* XINPUT_GAMEPAD button bits */
enum {
    BEER_PAD_DPAD_UP = 0x0001, BEER_PAD_DPAD_DOWN = 0x0002, BEER_PAD_DPAD_LEFT = 0x0004, BEER_PAD_DPAD_RIGHT = 0x0008,
    BEER_PAD_START = 0x0010, BEER_PAD_BACK = 0x0020, BEER_PAD_LEFT_THUMB = 0x0040, BEER_PAD_RIGHT_THUMB = 0x0080,
    BEER_PAD_LEFT_SHOULDER = 0x0100, BEER_PAD_RIGHT_SHOULDER = 0x0200,
    BEER_PAD_A = 0x1000, BEER_PAD_B = 0x2000, BEER_PAD_X = 0x4000, BEER_PAD_Y = 0x8000,
};

typedef struct {
    uint16_t buttons;
    uint8_t left_trigger, right_trigger;
    int16_t lx, ly, rx, ry;   /* XInput convention: +y is up */
} BeerGamepadState;

/* Sources 0 and 1 are fixed (both start on player 0: the Android on-screen pad and its physical pad); the rest form a
 * pool claimed one per remote client or physical gamepad (platform/beer_evdev.c). */
enum { BEER_PAD_SOURCE_ONSCREEN = 0, BEER_PAD_SOURCE_PHYSICAL = 1, BEER_PAD_SOURCE_POOL0 = 2, BEER_PAD_SOURCES = 16,
       BEER_PAD_PLAYERS = 4 };
enum { BEER_PAD_KIND_FIXED = 0, BEER_PAD_KIND_REMOTE = 1, BEER_PAD_KIND_DEVICE = 2 };

/* A source reports its whole state; `connected` = 0 removes it. */
void beer_gamepad_update(int source, int connected, const BeerGamepadState *state);

/* Moves a source to another player (0..3). */
void beer_gamepad_assign(int source, int player);

/* Claims a free pooled source of the given kind for `player` (0..3), or, with -1, for the first player that has no
 * controller at all. Returns the source index, or -1 when there is no free source / every player is taken. */
int beer_gamepad_claim_source(int player, int kind);
/* Frees a pooled source and disconnects it. */
void beer_gamepad_release_source(int source);
int beer_gamepad_player_of(int source);
int beer_gamepad_kind_of(int source);

/* One player's merged controller. Returns 1 when connected; *packet changes whenever the state changed
 * (XInput dwPacketNumber). state/packet may be NULL. */
int beer_gamepad_read(int player, BeerGamepadState *state, uint32_t *packet);

/* XInputGetState calls the game has made per user (connected or not), for diagnosing games that ignore the pad. */
void beer_gamepad_note_poll(int player);
uint32_t beer_gamepad_polls(int player);

/* How many sources feed a player (connected ones), and a bit per source. */
int beer_gamepad_sources(int player, uint32_t *source_mask);

/* Rumble the game asked for through XInputSetState (0..65535 per motor). Hooks (at most 4) are called from the game's
 * thread whenever a player's rumble changes; they must not block. */
void beer_gamepad_set_vibration(int player, uint16_t left, uint16_t right);
void beer_gamepad_get_vibration(int player, uint16_t *left, uint16_t *right);
/* Called, from the source's thread, after a controller source connected or disconnected. */
void beer_gamepad_set_device_hook(void (*hook)(void));
void beer_gamepad_add_vibration_hook(void (*hook)(int player, uint16_t left, uint16_t right));

#endif

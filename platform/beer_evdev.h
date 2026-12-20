#ifndef BEER_EVDEV_H
#define BEER_EVDEV_H

/* Physical gamepads on Linux. A thread watches /dev/input/event* for gamepads (BTN_SOUTH + ABS_X/ABS_Y), feeds each
 * one to an XInput player (platform/beer_gamepad.c) and sends the game's rumble back through force feedback.
 *
 * Which player a pad drives comes from ~/.beer/pads.txt, written by the manager's Input settings and re-read whenever
 * it changes (so assignments apply to a running game):
 *     dev|<id>|<player>        player: -1 = automatic (first free), 0 = ignore the pad, 1..4
 * <id> is "<vendor>:<product>:<uniq, or phys when there is none>" (4 hex digits each), "#2", "#3"... appended to
 * a repeated id. Pads that are not listed are automatic.  BEER_PAD_EVDEV=0 turns the whole thing off. */
void beer_evdev_start(void);

#endif

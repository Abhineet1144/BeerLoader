#ifndef BEER_LIVE_H
#define BEER_LIVE_H

#include <stddef.h>
#include <stdint.h>
#include "beer_capture.h"

/* The game's picture for a remote controller (docs/remote-controller.md, "Picture"): one viewer, H.264, as little delay as
 * possible. Frames come from the same post pass as recordings (beer_capture.c hands them over); a frame is skipped before
 * it is encoded when the viewer has not received the last few, so nothing queues up on a slow network. */

#define BEER_LIVE_DUE (1ull << 63)       /* marks `due` values that belong here and not to a recording */

int beer_live_active(void);
int beer_live_poll(uint32_t src_w, uint32_t src_h, uint32_t *out_w, uint32_t *out_h, uint64_t *due);
void beer_live_commit(void);
int beer_live_push(int slot, const uint8_t *rgba, uint32_t w, uint32_t h, BeerCaptureRelease release);
/* A recording has the frames for now. */
void beer_live_paused(int paused);

/* Serves the viewer on a connected, authenticated socket until it leaves; the caller closes the socket. */
void beer_live_serve(int fd, const char *request);

#endif

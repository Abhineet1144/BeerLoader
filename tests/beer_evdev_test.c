/* Maps evdev events to XInput state: feeds real input_event records through a pipe into the loader's reader.
 * Build/run: make test-evdev */
#include "../platform/beer_evdev.c"

#include <assert.h>

static void send_ev(int fd, int type, int code, int value)
{
    struct input_event e = { .type = (uint16_t)type, .code = (uint16_t)code, .value = value };
    assert(write(fd, &e, sizeof(e)) == sizeof(e));
}

static Device make_pad(int pipe_read, int sony)
{
    Device d;
    memset(&d, 0, sizeof(d));
    d.used = 1;
    d.fd = pipe_read;
    d.sony = sony;
    d.ff_id = -1;
    d.ax[ABS_X] = d.ax[ABS_Y] = d.ax[ABS_RX] = d.ax[ABS_RY] = (Axis){ 1, -32768, 32767, 0 };
    d.ax[ABS_Z] = d.ax[ABS_RZ] = (Axis){ 1, 0, 255, 0 };
    d.ax[ABS_HAT0X] = d.ax[ABS_HAT0Y] = (Axis){ 1, -1, 1, 0 };
    return d;
}

int main(void)
{
    int p[2];
    assert(pipe2(p, O_NONBLOCK) == 0);
    Device *d = &g_dev[0];
    *d = make_pad(p[0], 0);
    d->source = beer_gamepad_claim_source(1, BEER_PAD_KIND_DEVICE);     /* player 2 */
    d->player = beer_gamepad_player_of(d->source);
    assert(d->source >= BEER_PAD_SOURCE_POOL0 && d->player == 1);

    BeerGamepadState s;
    uint32_t packet0 = 0, packet1 = 0;
    assert(!beer_gamepad_read(1, &s, &packet0));                          /* nothing published yet */

    send_ev(p[1], EV_KEY, BTN_SOUTH, 1);
    send_ev(p[1], EV_KEY, BTN_NORTH, 1);                                  /* Xbox X */
    send_ev(p[1], EV_KEY, BTN_TL, 1);
    send_ev(p[1], EV_ABS, ABS_HAT0X, 1);
    send_ev(p[1], EV_ABS, ABS_Y, -32768);                                 /* stick up */
    send_ev(p[1], EV_ABS, ABS_RZ, 255);                                   /* right trigger */
    send_ev(p[1], EV_SYN, SYN_REPORT, 0);
    handle_events(d);
    assert(beer_gamepad_read(1, &s, &packet1));
    assert(packet1 != packet0);
    assert(s.buttons == (BEER_PAD_A | BEER_PAD_X | BEER_PAD_LEFT_SHOULDER | BEER_PAD_DPAD_RIGHT));
    assert(s.ly == 32767 && s.lx > -300 && s.lx < 300);
    assert(s.right_trigger == 255 && s.left_trigger == 0);
    assert(!beer_gamepad_read(0, NULL, NULL));                            /* player 1 untouched */

    send_ev(p[1], EV_KEY, BTN_SOUTH, 0);
    send_ev(p[1], EV_ABS, ABS_HAT0X, 0);
    send_ev(p[1], EV_SYN, SYN_REPORT, 0);
    handle_events(d);
    beer_gamepad_read(1, &s, NULL);
    assert(s.buttons == (BEER_PAD_X | BEER_PAD_LEFT_SHOULDER));

    /* Sony: Square is BTN_WEST and means X */
    Device sony = make_pad(p[0], 1);
    apply_event(&sony, EV_KEY, BTN_WEST, 1);
    assert(sony.st.buttons == BEER_PAD_X);
    apply_event(&sony, EV_KEY, BTN_NORTH, 1);
    assert(sony.st.buttons == (BEER_PAD_X | BEER_PAD_Y));

    /* Generic pad with the right stick on Z/RZ and triggers as buttons */
    Device generic = make_pad(p[0], 0);
    generic.ax[ABS_RX].present = generic.ax[ABS_RY].present = 0;
    generic.right_on_zrz = 1;
    apply_event(&generic, EV_ABS, ABS_Z, 255);
    apply_event(&generic, EV_KEY, BTN_TL2, 1);
    assert(generic.st.rx == 32767 && generic.st.left_trigger == 255);

    /* Unplugging (EOF on the descriptor) frees the player */
    close(p[1]);
    handle_events(d);
    assert(!d->used && !beer_gamepad_read(1, NULL, NULL));

    /* Assignment file */
    g_assign_count = 2;
    snprintf(g_assign[0].id, sizeof(g_assign[0].id), "045e:02ea:abc"); g_assign[0].player = 3;
    snprintf(g_assign[1].id, sizeof(g_assign[1].id), "054c:0ce6:x"); g_assign[1].player = 0;
    assert(wanted_player("045e:02ea:abc") == 3 && wanted_player("054c:0ce6:x") == 0 && wanted_player("1:2:3") == -1);
    puts("beer_evdev_test: ok");
    return 0;
}

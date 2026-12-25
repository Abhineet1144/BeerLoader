# Controller support and remote controller socket

Games see up to four virtual Xbox controllers (XInput users 0..3, `xinput1_3/1_4`). A player is connected while at least
one source feeds it; sources on the same player are merged (buttons ORed, the stronger stick/trigger wins). The on-screen
and physical pads are player 1; each remote client takes the first free player, or the one it asks for. Code: `platform/beer_gamepad.c`, XInput entry
points in `loader.c` (`impl_XInputGetState/SetState/GetCapabilities`), remote sources in `platform/beer_control.c`.

## Transports

- **Unix control socket** (`$XDG_RUNTIME_DIR/beer/<pid>.sock`, mode 0600): the pad commands work here like any other.
- **TCP, for a phone**: start the game with `BEER_PAD_PORT=<port>` (and optionally `BEER_PAD_TOKEN=<secret>`; otherwise a
  random token is printed as `[PAD] ... token xxxx` in the log). Listens on all interfaces. The first message must be
  `{"cmd":"auth","token":"..."}`; after that only `pad*`, `video`, `ping` and `hello` are accepted. The client must send something
  (state or `{"cmd":"ping"}`) at least every 10 s or it is dropped and its buttons release.

Up to 6 remote clients at once. A closed connection releases its inputs and frees its player.

## Manager

Loader settings has General / Steam / Input tabs. Input turns the listener on (launch-time: `BEER_PAD_PORT` and
`BEER_PAD_TOKEN` are set for games the manager starts), shows the port, pairing code, a QR code
(`beerpad://<ip>:<port>?token=<code>`) and the live state of players 1-4 in the running game (`pad_status`).

## Protocol (one JSON object per line, one reply per request)

| Request | Meaning |
|---|---|
| `{"cmd":"pad","buttons":4096,"lt":0,"rt":255,"lx":0,"ly":-32768,"rx":0,"ry":0}` | whole state; absent fields keep their value. `buttons` is the XINPUT_GAMEPAD mask, triggers 0..255, sticks -32768..32767 (+y up) |
| `{"cmd":"pad","player":2,...}` | the first pad command may choose player 1..4 (default: first free). Replies carry `"player"` |
| `{"cmd":"pad_button","name":"a","down":true}` | one button: `a b x y lb rb ls rs back start up down left right` |
| `{"cmd":"pad_info"}` / `{"cmd":"pad_release"}` | this client's player and rumble / give the controller up |
| `{"cmd":"pad_token","token":"..."}` | a new pairing code for the running game (local socket only; the manager's "New code") |
| `{"cmd":"pad_status"}` | all four players (local socket only; the manager uses it) |

Rumble requested by the game is pushed unprompted: `{"event":"rumble","player":1..4,"left":0..65535,"right":0..65535}` (only to clients on that player).

Button mask: DPAD up/down/left/right 0x1/0x2/0x4/0x8, Start 0x10, Back 0x20, LS 0x40, RS 0x80, LB 0x100, RB 0x200,
A 0x1000, B 0x2000, X 0x4000, Y 0x8000.

## Picture

"Show the game" (the controller screen's settings, off by default) puts the game's picture behind the buttons. It is a second TCP
connection to the same port: `auth`, then `{"cmd":"video","height":720,"fps":60,"bitrate":15000}` (kbit/s). After the reply the
connection carries only the picture. Computer to phone, big endian: `u32 size, u32 number, u16 delay in 0.1 ms, u8 type`, then
the data. Types: 0 `u16 width, u16 height` + H.264 parameter sets, 1 key frame, 2 other frame (Annex B), 3 a text for the user
(empty: it no longer applies). Phone to computer, five bytes each: `r` / `s` + `u32 number` (received / decoded and given to the
screen) and `k` + 0 at least every 10 s. One viewer; a newer one replaces it. Not encrypted. No sound.

`platform/beer_live.c` takes frames from the post pass that recordings use (`beer_capture.c`; a recording has priority and the
picture pauses), scales and reads them back on the GPU, and encodes them with an ffmpeg child: `h264_nvenc`, `h264_vaapi` or `libx264`
(`BEER_LIVE_ENCODER` forces one). `vulkan_post.c` watches a `VkEvent` per buffer, so a frame leaves when the GPU is done and not at
the next present. With four frames not yet received, new ones are skipped *before* encoding: no backlog, and no damaged picture.
Phone: `RemoteVideo.java` (the low-latency decoder when the phone has one). The delay shown ends when the frame is handed to the
phone's screen and includes the message back; the screen's own refresh is not in it.

Measured 2026-12-26 (RTX 4070 Ti SUPER, Adreno 840 phone, Wi-Fi, Sekiro title screen): 720p60 about 17 ms, 1080p60 22-33 ms, of which
encoding is 3 and 6 ms. libx264 works through the loader (also as the fallback); vaapi has not been run on a card that has it.

## Gamepads plugged into this computer

`platform/beer_evdev.c` (started with the control socket; `BEER_PAD_EVDEV=0` disables it) scans `/dev/input/event*` once a
second for gamepads (BTN_SOUTH + ABS_X/ABS_Y), so hot-plugging works. Each pad becomes its own source on a player,
buttons/sticks/triggers/hat map to the XInput layout (Sony pads have Square/Triangle swapped relative to Xbox), and the
game's rumble goes back through force feedback.

Which player a pad drives is `~/.beer/pads.txt`, written by the manager (Loader settings > Input > Gamepads) and re-read
by the loader whenever it changes, so changes apply to a running game: `dev|<vendor>:<product>:<uniq or phys>|<player>`
with player -1 automatic (first free), 0 ignore, 1..4. The manager scans `/proc/bus/input/devices` itself, so it lists pads
with no game running, and highlights a row when a button is pressed on that pad.

Needs read (and, for rumble, write) access to the event node. Most distros grant it to the logged-in user for gamepads;
otherwise add your user to the `input` group. The manager says so when a pad is not readable. Tested without hardware
(`make test-evdev` feeds input_event records through a pipe).

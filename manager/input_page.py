"""Input tab of the loader settings: the remote controller (a phone as a gamepad) and the live controller list.

The loader opens a TCP listener when a game is started with BEER_PAD_PORT/BEER_PAD_TOKEN (set from these settings in
Manager.launch, see pad_environment). Protocol: docs/remote-controller.md.
"""
import os
import secrets
import socket
import struct
import subprocess

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, GLib, Gtk  # noqa: E402

import storage  # noqa: E402
from qr import QrCode  # noqa: E402

DEFAULT_PORT = 47000
TOKEN_ALPHABET = "abcdefghjkmnpqrstuvwxyz23456789"


PADS_FILE = storage.path("pads.txt")          # read by the loader (platform/beer_evdev.c)
BTN_SOUTH, ABS_X, ABS_Y = 0x130, 0x00, 0x01
EV_KEY, EV_ABS = 1, 3
EVENT_SIZE = struct.calcsize("llHHi")
CHOICES = ["Automatic", "Ignore"] + ["Player %d" % n for n in range(1, 5)]     # saved as -1, 0, 1..4


def _bit(words, n):
    """Bit n of a /proc/bus/input/devices bitmap line (64-bit words, most significant first)."""
    try:
        index = len(words) - 1 - n // 64
        return index >= 0 and (int(words[index], 16) >> (n % 64)) & 1
    except ValueError:
        return False


def scan_gamepads():
    """Gamepads the kernel knows: [{id, name, path}]. Same identification as the loader (platform/beer_evdev.c):
    BTN_SOUTH plus ABS_X/ABS_Y, id = vendor:product:uniq-or-phys, repeats get #2, #3."""
    try:
        with open("/proc/bus/input/devices") as f:
            blocks = f.read().split("\n\n")
    except OSError:
        return []
    found, seen = [], {}
    for block in blocks:
        info = {}
        for line in block.splitlines():
            if line[:2] in ("I:", "N:", "P:", "U:", "H:", "B:"):
                info.setdefault(line[:2] + (line[3:line.index("=")] if line[:2] == "B:" else ""), line)
        handlers = [h for h in info.get("H:", "").partition("=")[2].split() if h.startswith("event")]
        key, ab = info.get("B:KEY", ""), info.get("B:ABS", "")
        if not handlers or not key or not ab:
            continue
        if not _bit(key.partition("=")[2].split(), BTN_SOUTH):
            continue
        absw = ab.partition("=")[2].split()
        if not (_bit(absw, ABS_X) and _bit(absw, ABS_Y)):
            continue
        fields = dict(part.split("=", 1) for part in info.get("I:", "")[3:].split() if "=" in part)
        name = info.get("N:", "").partition("=")[2].strip().strip('"') or "Gamepad"
        phys = info.get("P:", "").partition("=")[2].strip()
        uniq = info.get("U:", "").partition("=")[2].strip()
        pad_id = "%04x:%04x:%s" % (int(fields.get("Vendor", "0"), 16), int(fields.get("Product", "0"), 16), uniq or phys)
        pad_id = pad_id.replace("|", "_")
        seen[pad_id] = seen.get(pad_id, 0) + 1
        if seen[pad_id] > 1:
            pad_id += "#%d" % seen[pad_id]
        found.append({"id": pad_id, "name": name, "path": "/dev/input/" + handlers[0]})
    found.sort(key=lambda d: int(d["path"].rpartition("event")[2]))
    return found


def write_pads_file(settings):
    """Flat copy of the assignments for the loader; the loader re-reads it while a game runs."""
    assigned = settings.get("pad_devices") or {}
    lines = ["dev|%s|%d" % (pad_id.replace("|", "_"), player) for pad_id, player in assigned.items() if player != -1]
    try:
        os.makedirs(os.path.dirname(PADS_FILE), exist_ok=True)
        with open(PADS_FILE + ".tmp", "w") as f:
            f.write("\n".join(lines) + ("\n" if lines else ""))
        os.replace(PADS_FILE + ".tmp", PADS_FILE)
    except OSError:
        pass


def new_token():
    return "".join(secrets.choice(TOKEN_ALPHABET) for _ in range(8))


def pad_settings(settings):
    """The saved remote-controller settings, with defaults filled in (and a token generated once)."""
    if not settings.get("pad_token"):
        settings["pad_token"] = new_token()
    return {"enabled": bool(settings.get("pad_enabled", False)),
            "port": int(settings.get("pad_port") or DEFAULT_PORT),
            "token": settings["pad_token"]}


def pad_environment(settings):
    """Environment that makes a launched game listen for remote controllers."""
    pad = pad_settings(settings)
    if not pad["enabled"]:
        return {}
    return {"BEER_PAD_PORT": str(pad["port"]), "BEER_PAD_TOKEN": pad["token"]}


def local_addresses():
    """This machine's IPv4 addresses a phone could reach, the default-route one first."""
    found = []
    try:
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.connect(("10.255.255.255", 9))        # no packet is sent: this only picks the outgoing interface
        found.append(probe.getsockname()[0])
        probe.close()
    except OSError:
        pass
    try:
        out = subprocess.run(["hostname", "-I"], capture_output=True, text=True, timeout=2).stdout.split()
        found += [a for a in out if a.count(".") == 3 and a not in found]
    except (OSError, subprocess.SubprocessError):
        pass
    return [a for a in found if not a.startswith("127.")] or ["127.0.0.1"]


class InputTab(Adw.PreferencesPage):
    def __init__(self, app):
        super().__init__()
        self.app = app
        self.settings = app.lib.settings
        self.pad = pad_settings(self.settings)
        self.addresses = local_addresses()
        self._building = True

        group = Adw.PreferencesGroup(
            title="Remote controller",
            description="Use a phone (or any app that speaks the Beer controller protocol) as a gamepad. Several can "
                        "connect at once, each becoming the next free player. Applies to games started afterwards; "
                        "when two games run together only the first one started can be reached.")
        self.enable = Adw.SwitchRow(title="Accept remote controllers",
                                    subtitle="Opens a network port while a game runs. Anyone with the pairing code on "
                                             "your network can then press buttons, so only use it on a network you trust.")
        self.enable.set_active(self.pad["enabled"])
        self.enable.connect("notify::active", self._changed)
        group.add(self.enable)
        self.port = Adw.SpinRow.new_with_range(1024, 65535, 1)
        self.port.set_title("Port")
        self.port.set_value(self.pad["port"])
        self.port.connect("notify::value", self._changed)
        group.add(self.port)
        self.token_row = Adw.ActionRow(title="Pairing code", subtitle=self.pad["token"])
        self.token_row.set_subtitle_selectable(True)
        regenerate = Gtk.Button(label="New code", valign=Gtk.Align.CENTER)
        regenerate.connect("clicked", self._regenerate)
        self.token_row.add_suffix(regenerate)
        group.add(self.token_row)
        self.address_row = Adw.ActionRow(title="This computer")
        self.address_row.set_subtitle_selectable(True)
        group.add(self.address_row)
        self.add(group)

        self.pads_group = Adw.PreferencesGroup(
            title="Gamepads on this computer",
            description="Controllers plugged in or paired by Bluetooth. Choose which player each one is; changes apply "
                        "to a running game within a second. Press a button on a pad to see which row it is.")
        self.pad_rows = {}          # id -> row
        self.pad_watch = {}         # id -> (fd, source id)
        self.pad_flash = {}         # id -> timeout id
        self.empty_row = Adw.ActionRow(title="No gamepad found", subtitle="Plug one in; it appears here by itself.")
        self.pads_group.add(self.empty_row)
        self.add(self.pads_group)

        self.qr_group = Adw.PreferencesGroup(title="Pair a phone",
                                             description="Scan with the controller app, or type the address and code.")
        self.qr = QrCode("", 220)
        self.qr.set_margin_top(6)
        self.qr.set_margin_bottom(6)
        self.qr_group.add(self.qr)
        self.add(self.qr_group)

        self.players_group = Adw.PreferencesGroup(title="Controllers",
                                                  description="What the running game sees (players 1 to 4).")
        self.player_rows = []
        for number in range(1, 5):
            row = Adw.ActionRow(title="Player %d" % number, subtitle="Not connected")
            row.add_prefix(Gtk.Image.new_from_icon_name("input-gaming-symbolic"))
            self.players_group.add(row)
            self.player_rows.append(row)
        self.add(self.players_group)
        self._building = False
        self._sync()

        self._timer = GLib.timeout_add_seconds(1, self._refresh)
        self.connect("unrealize", self._stop)
        self._scan_pads()
        self._refresh()

    def _stop(self, *_args):
        if self._timer:
            GLib.source_remove(self._timer)
            self._timer = 0
        for pad_id in list(self.pad_watch):
            self._unwatch(pad_id)
        for timeout in self.pad_flash.values():
            GLib.source_remove(timeout)
        self.pad_flash.clear()

    # ------------------------------------------------------------------ gamepads
    def _scan_pads(self):
        pads = scan_gamepads()
        ids = [p["id"] for p in pads]
        for pad_id in [i for i in self.pad_rows if i not in ids]:
            self.pads_group.remove(self.pad_rows.pop(pad_id))
            self._unwatch(pad_id)
        for pad in pads:
            readable = os.access(pad["path"], os.R_OK)
            row = self.pad_rows.get(pad["id"])
            if row is None:
                row = Adw.ComboRow(title=GLib.markup_escape_text(pad["name"]), model=Gtk.StringList.new(CHOICES))
                saved = (self.settings.get("pad_devices") or {}).get(pad["id"], -1)
                row.set_selected(saved + 1 if saved >= 0 else 0)   # automatic, ignore, player 1..4
                row.connect("notify::selected", self._assign, pad["id"])
                self.pads_group.add(row)
                self.pad_rows[pad["id"]] = row
            row.base_subtitle = pad["path"] if readable else \
                "%s: no permission to read it. Add your user to the “input” group (sudo usermod -aG input $USER), then log in again." % pad["path"]
            if pad["id"] not in self.pad_flash:
                row.set_subtitle(GLib.markup_escape_text(row.base_subtitle))
            if readable and pad["id"] not in self.pad_watch:
                self._watch(pad)
        self.empty_row.set_visible(not pads)

    def _watch(self, pad):
        try:
            fd = os.open(pad["path"], os.O_RDONLY | os.O_NONBLOCK)
        except OSError:
            return
        source = GLib.io_add_watch(fd, GLib.PRIORITY_DEFAULT, GLib.IOCondition.IN | GLib.IOCondition.ERR | GLib.IOCondition.HUP,
                                   self._pad_event, pad["id"], fd)
        self.pad_watch[pad["id"]] = (fd, source)

    def _unwatch(self, pad_id):
        entry = self.pad_watch.pop(pad_id, None)
        if entry:
            GLib.source_remove(entry[1])
            try:
                os.close(entry[0])
            except OSError:
                pass
        timeout = self.pad_flash.pop(pad_id, None)
        if timeout:
            GLib.source_remove(timeout)

    def _pad_event(self, _fd, condition, pad_id, fd):
        pressed = False
        try:
            data = os.read(fd, EVENT_SIZE * 64)
        except BlockingIOError:
            return True
        except OSError:
            data = b""
        if not data or condition & (GLib.IOCondition.ERR | GLib.IOCondition.HUP):
            self.pad_watch.pop(pad_id, None)
            return False
        for offset in range(0, len(data) - EVENT_SIZE + 1, EVENT_SIZE):
            _s, _u, kind, code, value = struct.unpack_from("llHHi", data, offset)
            pressed = pressed or (kind == EV_KEY and value == 1 and code >= BTN_SOUTH)
        row = self.pad_rows.get(pad_id)
        if pressed and row:
            row.set_subtitle("Button pressed on this controller")
            row.add_css_class("accent")
            if pad_id in self.pad_flash:
                GLib.source_remove(self.pad_flash[pad_id])
            self.pad_flash[pad_id] = GLib.timeout_add(1500, self._unflash, pad_id)
        return True

    def _unflash(self, pad_id):
        self.pad_flash.pop(pad_id, None)
        row = self.pad_rows.get(pad_id)
        if row:
            row.remove_css_class("accent")
            row.set_subtitle(GLib.markup_escape_text(getattr(row, "base_subtitle", "")))
        return False

    def _assign(self, row, _param, pad_id):
        if self._building:
            return
        choice = row.get_selected() - 2           # -2 automatic, -1 ignore, 0.. player
        player = -1 if choice == -2 else 0 if choice == -1 else choice + 1
        devices = self.settings.setdefault("pad_devices", {})
        if player == -1:
            devices.pop(pad_id, None)
        else:
            devices[pad_id] = player
        write_pads_file(self.settings)
        self.app.lib.save()

    @property
    def link(self):
        return "beerpad://%s:%d?token=%s" % (self.addresses[0], self.pad["port"], self.pad["token"])

    def _sync(self):
        enabled = self.pad["enabled"]
        self.address_row.set_subtitle(", ".join("%s:%d" % (a, self.pad["port"]) for a in self.addresses))
        self.qr.set_text(self.link if enabled else "")
        self.qr_group.set_visible(enabled)
        self.port.set_sensitive(enabled)
        self.token_row.set_sensitive(enabled)

    def _changed(self, *_args):
        if self._building:
            return
        self.pad["enabled"] = self.enable.get_active()
        self.pad["port"] = int(self.port.get_value())
        self._save()

    def _regenerate(self, _button):
        self.pad["token"] = new_token()
        # A running game takes the new code at once; one started by an older loader keeps its code until it is restarted.
        replies = [card.control.request({"cmd": "pad_token", "token": self.pad["token"]}) for card in self.app.cards.values()]
        old = not all(reply and reply.get("ok") for reply in replies)
        self.token_row.set_subtitle(self.pad["token"] + ("\nThe running game keeps its old code. Restart it to use this one." if old else ""))
        self._save()

    def _save(self):
        self.settings["pad_enabled"] = self.pad["enabled"]
        self.settings["pad_port"] = self.pad["port"]
        self.settings["pad_token"] = self.pad["token"]
        self.app.lib.save()
        self._sync()

    def _refresh(self):
        self._scan_pads()
        cards = list(self.app.cards.values())
        status = None
        for card in cards:
            reply = card.control.request({"cmd": "pad_status"})
            if reply and reply.get("ok"):
                status = reply
                break
        if status is None:
            self.players_group.set_description(
                "Start a game to see its controllers." if not cards else "The running game does not report controllers.")
            for number, row in enumerate(self.player_rows, 1):
                row.set_subtitle("Not connected")
            return True
        listening = status.get("tcp_port", 0)
        if self.pad["enabled"] and not listening:
            self.players_group.set_description("This game was started before remote controllers were turned on; "
                                               "restart it to accept them.")
        else:
            self.players_group.set_description("What the running game sees (players 1 to 4).")
        for info, row in zip(status.get("players", []), self.player_rows):
            if not info.get("connected"):
                row.set_subtitle("Not connected")
                continue
            parts = []
            if info.get("remote"):
                parts.append("%d remote" % info["remote"])
            local = info.get("sources", 0) - info.get("remote", 0)
            if local > 0:
                parts.append("%d local" % local)
            if info.get("buttons"):
                parts.append("buttons held")
            if info.get("rumble"):
                parts.append("rumbling")
            row.set_subtitle("Connected: " + ", ".join(parts))
        return True

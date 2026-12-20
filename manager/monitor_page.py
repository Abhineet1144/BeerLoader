"""Monitor page: what every piece of hardware is doing, and what the running game is doing with it.

Top: the chosen game — summary tiles (frame rate, lows, stutters, GPU, VRAM, CPU, RAM), a frame-time graph, and cards
for frame pacing, GPU work per frame, video memory by kind (textures, render targets, buffers, ray tracing…), memory
the GPU uses in system RAM, the process and its busiest threads. Below: the machine — CPU per core (P/E), GPUs,
memory, storage, network, sensors and power.

Data comes from hw_sampler.Sampler. It samples only while this page is on screen (and the window is not
minimized); the game records frame times only while the page asks for them (platform/beer_control.c).
"""
import collections
import math

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
gi.require_version("PangoCairo", "1.0")
from gi.repository import Adw, Gdk, GLib, Gtk, Pango, PangoCairo  # noqa: E402

from hw_sampler import Sampler  # noqa: E402

HISTORY = 120   # samples kept for the plots
FRAMES = 600    # frame times in the frame graph

CSS = b"""
.monitor-tile { padding: 10px 14px; min-width: 120px; }
.monitor-tile .tile-caption { font-size: 0.85em; font-weight: 600; opacity: 0.65; }
.monitor-tile .tile-value { font-size: 1.9em; font-weight: 800; font-feature-settings: "tnum"; }
.monitor-tile .tile-sub { font-size: 0.85em; opacity: 0.65; font-feature-settings: "tnum"; }
.monitor-card { padding: 14px 16px; }
.monitor-card .card-title { font-weight: 700; font-size: 1.05em; }
.monitor-card .card-note { opacity: 0.65; font-feature-settings: "tnum"; }
.monitor-section { font-weight: 700; font-size: 1.25em; }
.monitor-sub { opacity: 0.65; }
.monitor-group { font-size: 0.8em; font-weight: 700; opacity: 0.55; letter-spacing: 0.5px; margin-top: 6px; }
.monitor-row-name { opacity: 0.78; }
.monitor-row-value { font-weight: 600; font-feature-settings: "tnum"; }
.monitor-row-extra { opacity: 0.6; font-size: 0.92em; font-feature-settings: "tnum"; }
.monitor-legend { font-size: 0.85em; opacity: 0.7; }
"""

# Resource-monitor categories (graphics/d3d12v/bd12.h BD12_MON_*): label, colour, where the memory lives.
CATEGORIES = [
    ("textures", "Textures", "#e5a50a", "vram"),
    ("render_targets", "Render targets", "#e01b24", "vram"),
    ("depth", "Depth buffers", "#9141ac", "vram"),
    ("storage_images", "Storage textures (UAV)", "#2190a4", "vram"),
    ("streamed_textures", "Streamed textures", "#3584e4", "vram"),
    ("buffers", "Geometry & buffers", "#c061cb", "vram"),
    ("raytracing", "Ray tracing", "#ff7800", "vram"),
    ("streamed_buffers", "Streamed buffers", "#62a0ea", "vram"),
    ("upload", "Upload buffers", "#33d17a", "shared"),
    ("readback", "Readback buffers", "#26a269", "shared"),
    ("internal", "Beer constant rings", "#9a9996", "shared"),
]
HEAP_FREE, POOL_FREE, OTHER = "#77767b", "#9a9996", "#c0bfbc"

SYSTEM_COLOURS = {"cpu": "#3584e4", "kernel": "#e66100", "gpu": "#2ec27e", "vram": "#26a269", "mem": "#9141ac",
                  "cache": "#c061cb", "swap": "#e01b24", "read": "#3584e4", "write": "#e66100", "rx": "#2ec27e",
                  "tx": "#3584e4", "power": "#f5c211"}
STYLE = {"warn": "warning", "bad": "error", "warning": "warning", "error": "error", "good": "success"}


def rgba(hex_colour, alpha=1.0):
    c = Gdk.RGBA()
    c.parse(hex_colour)
    c.alpha = alpha
    return c


def fmt_bytes(n, digits=1):
    if n is None:
        return "–"
    n = float(n)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if abs(n) < 1024 or unit == "TB":
            if unit == "B":
                return "%d B" % n
            return ("%." + str(digits) + "f %s") % (n, unit) if abs(n) < 100 else "%.0f %s" % (n, unit)
        n /= 1024
    return "–"


def fmt_rate(n):
    return "–" if n is None else fmt_bytes(n) + "/s"


def fmt_count(n):
    if n is None:
        return "–"
    n = float(n)
    if abs(n) >= 1e9:
        return "%.1f G" % (n / 1e9)
    if abs(n) >= 1e6:
        return "%.1f M" % (n / 1e6)
    if abs(n) >= 1e4:
        return "%.1f k" % (n / 1e3)
    return "%d" % round(n) if abs(n) >= 10 or n == int(n) else "%.1f" % n


def fmt_pct(n):
    return "–" if n is None else "%.0f %%" % n


def fps_ms(us):
    if not us:
        return "–", "–"
    return "%.0f fps" % (1e6 / us), "%.1f ms" % (us / 1000)


def set_style(widget, style, attr="_style"):
    """Swaps the widget's severity class (warning / error / success)."""
    style = STYLE.get(style) if style else None
    old = getattr(widget, attr, None)
    if old == style:
        return
    if old:
        widget.remove_css_class(old)
    if style:
        widget.add_css_class(style)
    setattr(widget, attr, style)


# ---------------------------------------------------------------------------------------------------- drawing

class Plot(Gtk.DrawingArea):
    """History of one or more series (0..maximum, or auto-scaled) as filled lines."""

    def __init__(self, colours, height=52, maximum=100.0, stacked=False):
        super().__init__(content_height=height, hexpand=True)
        self.colours = [rgba(c) for c in colours]
        self.series = [collections.deque(maxlen=HISTORY) for _ in colours]
        self.maximum = maximum
        self.stacked = stacked
        self.set_draw_func(self._draw)

    def push(self, *values):
        for series, value in zip(self.series, values):
            series.append(value if value is not None else 0.0)
        self.queue_draw()

    def clear(self):
        for series in self.series:
            series.clear()
        self.queue_draw()

    def _draw(self, _area, cr, w, h):
        fg = self.get_color()
        rounded_rect(cr, 0, 0, w, h, 6)
        cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.05)
        cr.fill_preserve()
        cr.save()
        cr.clip()
        cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.08)
        for i in (1, 2, 3):
            y = round(h * i / 4) + 0.5
            cr.move_to(0, y)
            cr.line_to(w, y)
        cr.set_line_width(1)
        cr.stroke()
        top = self.maximum
        if not top:
            top = max([max(s) for s in self.series if s] + [1.0]) * 1.15
        step = w / (HISTORY - 1)
        base = [0.0] * HISTORY
        for series, colour in zip(self.series, self.colours):
            values = list(series)
            if len(values) < 2:
                continue
            offset = HISTORY - len(values)
            points, lower = [], []
            for i, v in enumerate(values):
                below = base[offset + i] if self.stacked else 0.0
                x = (offset + i) * step
                points.append((x, h - min(1.0, (v + below) / top) * (h - 2) - 1))
                lower.append((x, h - min(1.0, below / top) * (h - 2) - 1 if self.stacked else h))
            cr.move_to(*points[0])
            for p in points[1:]:
                cr.line_to(*p)
            for p in reversed(lower):
                cr.line_to(*p)
            cr.close_path()
            cr.set_source_rgba(colour.red, colour.green, colour.blue, 0.22)
            cr.fill()
            cr.move_to(*points[0])
            for p in points[1:]:
                cr.line_to(*p)
            cr.set_source_rgba(colour.red, colour.green, colour.blue, 1.0)
            cr.set_line_width(1.6)
            cr.stroke()
            if self.stacked:
                for i, v in enumerate(values):
                    base[offset + i] += v
        cr.restore()


def rounded_rect(cr, x, y, w, h, r):
    r = min(r, h / 2, w / 2)
    cr.new_sub_path()
    cr.arc(x + w - r, y + r, r, -math.pi / 2, 0)
    cr.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
    cr.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
    cr.arc(x + r, y + r, r, math.pi, 3 * math.pi / 2)
    cr.close_path()


class FrameGraph(Gtk.DrawingArea):
    """Frame times as bars, newest on the right, with millisecond gridlines labelled on the right edge."""

    NORMAL, SLOW, STUTTER = rgba("#3584e4"), rgba("#e5a50a"), rgba("#e01b24")

    def __init__(self):
        super().__init__(content_height=150, hexpand=True)
        self.frames = collections.deque(maxlen=FRAMES)
        self.median = 0
        self.set_draw_func(self._draw)

    def add(self, frame_times_us, median_us):
        self.frames.extend(frame_times_us)
        self.median = median_us
        self.queue_draw()

    def clear(self):
        self.frames.clear()
        self.queue_draw()

    def _draw(self, _area, cr, w, h):
        fg = self.get_color()
        axis = 92   # room for the labels on the right
        plot_w = max(10, w - axis)
        rounded_rect(cr, 0, 0, plot_w, h, 6)
        cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.05)
        cr.fill()
        frames = list(self.frames)
        typical = sorted(frames)[int(len(frames) * 0.99)] if frames else 0
        top = max(20000.0, typical * 1.6, self.median * 2.5)   # spikes above the scale are clipped, not rescaled
        layout = PangoCairo.create_layout(cr)
        layout.set_font_description(Pango.FontDescription.from_string("sans 8"))
        nice = [200000, 100000, 66667, 50000, 33333, 25000, 16667, 10000, 8333, 5000, 2000, 1000]
        lines, last_y = [], -100.0
        for v in nice:   # from the top down, keep lines at least 22 px apart (60 and 30 fps preferred)
            y = h - v / top * h
            if v < top * 0.95 and y - last_y >= 22 and h - y >= 10:
                lines.append(v)
                last_y = y
        for target in lines:
            y = round(h - target / top * h) + 0.5
            cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.14)
            cr.move_to(0, y)
            cr.line_to(plot_w, y)
            cr.set_line_width(1)
            cr.stroke()
            label = "%g ms" % round(target / 1000, 1)
            fps = round(1e6 / target)
            if fps in (30, 60, 120, 144, 240):
                label += " · %d fps" % fps
            layout.set_text(label, -1)
            _ink, logical = layout.get_pixel_extents()
            cr.move_to(plot_w + 6, y - logical.height / 2)
            cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.6)
            PangoCairo.show_layout(cr, layout)
        if not frames:
            layout.set_text("Waiting for frames…", -1)
            _ink, logical = layout.get_pixel_extents()
            cr.move_to((plot_w - logical.width) / 2, (h - logical.height) / 2)
            cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.5)
            PangoCairo.show_layout(cr, layout)
            return
        bar = plot_w / FRAMES
        x = plot_w - len(frames) * bar
        for us in frames:
            height = min(h, us / top * h)
            colour = self.NORMAL
            if self.median and us > self.median * 2 + 4000:
                colour = self.STUTTER
            elif self.median and us > self.median * 1.5:
                colour = self.SLOW
            cr.set_source_rgba(colour.red, colour.green, colour.blue, 0.9)
            cr.rectangle(x, h - height, max(1.0, bar - 0.3), height)
            cr.fill()
            x += bar


class StackBar(Gtk.DrawingArea):
    """One bar split into coloured parts of a total."""

    def __init__(self, height=12):
        super().__init__(content_height=height, hexpand=True)
        self.parts = []
        self.total = 1
        self.set_draw_func(self._draw)

    def set(self, parts, total, marker=None):
        self.parts = [(v, rgba(c)) for v, c in parts if v and v > 0]
        self.total = max(total or 0, sum(v for v, _ in self.parts), 1)
        self.queue_draw()

    def _draw(self, _area, cr, w, h):
        fg = self.get_color()
        rounded_rect(cr, 0, 0, w, h, h / 2)
        cr.save()
        cr.clip_preserve()
        cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.10)
        cr.fill()
        x = 0.0
        for value, colour in self.parts:
            width = value / self.total * w
            cr.set_source_rgba(colour.red, colour.green, colour.blue, colour.alpha)
            cr.rectangle(x, 0, width + 0.5, h)
            cr.fill()
            x += width
            cr.set_source_rgba(0, 0, 0, 0.25)   # thin divider so neighbouring colours stay apart
            cr.rectangle(x - 0.5, 0, 1, h)
            cr.fill()
        cr.restore()


class Dot(Gtk.DrawingArea):
    def __init__(self, colour):
        super().__init__(content_width=10, content_height=10, valign=Gtk.Align.CENTER)
        self.colour = rgba(colour)
        self.set_draw_func(self._draw)

    def set_colour(self, colour):
        self.colour = rgba(colour)
        self.queue_draw()

    def _draw(self, _area, cr, w, h):
        cr.arc(w / 2, h / 2, min(w, h) / 2, 0, 2 * math.pi)
        cr.set_source_rgba(self.colour.red, self.colour.green, self.colour.blue, 1)
        cr.fill()


class MiniBar(Gtk.DrawingArea):
    """A small 0..1 bar (thread CPU use)."""

    def __init__(self):
        super().__init__(content_width=70, content_height=6, valign=Gtk.Align.CENTER)
        self.value = 0.0
        self.set_draw_func(self._draw)

    def set(self, value):
        self.value = max(0.0, min(1.0, value))
        self.queue_draw()

    def _draw(self, _area, cr, w, h):
        fg = self.get_color()
        rounded_rect(cr, 0, 0, w, h, h / 2)
        cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.12)
        cr.fill()
        if self.value > 0:
            c = rgba("#e66100" if self.value > 0.9 else "#3584e4")
            rounded_rect(cr, 0, 0, max(h, w * self.value), h, h / 2)
            cr.set_source_rgba(c.red, c.green, c.blue, 1)
            cr.fill()


class CoreGrid(Gtk.DrawingArea):
    """One column per logical CPU: usage as height, P/E marks, frequency on hover."""

    def __init__(self):
        super().__init__(content_height=70, hexpand=True, has_tooltip=True)
        self.cores = []
        self.set_draw_func(self._draw)
        self.connect("query-tooltip", self._tooltip)

    def set(self, cores):
        self.cores = cores
        self.queue_draw()

    def _tooltip(self, _w, x, _y, _kb, tooltip):
        if not self.cores:
            return False
        width = self.get_width() / len(self.cores)
        index = min(len(self.cores) - 1, int(x / width))
        c = self.cores[index]
        kind = {"P": " (performance core)", "E": " (efficient core)"}.get(c.get("kind"), "")
        text = "CPU %d%s\n%s busy" % (c["index"], kind, fmt_pct(c.get("usage")))
        if c.get("mhz"):
            text += " at %d MHz" % c["mhz"]
        if c.get("throttles"):
            text += "\nthermal throttling events since boot: %d" % c["throttles"]
        tooltip.set_text(text)
        return True

    def _draw(self, _area, cr, w, h):
        if not self.cores:
            return
        fg = self.get_color()
        n = len(self.cores)
        gap = 3 if n < 32 else 2 if n < 64 else 1
        width = (w - gap * (n - 1)) / n
        label_h = 13
        bar_h = h - label_h
        layout = PangoCairo.create_layout(cr)
        layout.set_font_description(Pango.FontDescription.from_string("sans 7"))
        for i, c in enumerate(self.cores):
            x = i * (width + gap)
            rounded_rect(cr, x, 0, width, bar_h, 3)
            cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.08)
            cr.fill()
            usage = (c.get("usage") or 0) / 100
            colour = rgba("#e66100") if usage > 0.9 else rgba("#2ec27e") if c.get("kind") == "E" else rgba("#3584e4")
            if usage > 0.005:
                cr.save()
                rounded_rect(cr, x, 0, width, bar_h, 3)
                cr.clip()
                cr.set_source_rgba(colour.red, colour.green, colour.blue, 0.95)
                cr.rectangle(x, bar_h * (1 - usage), width, bar_h * usage)
                cr.fill()
                cr.restore()
            if width >= 8:
                layout.set_text(c.get("kind") or str(c["index"]), -1)
                _ink, logical = layout.get_pixel_extents()
                cr.move_to(x + (width - logical.width) / 2, bar_h + 1)
                cr.set_source_rgba(fg.red, fg.green, fg.blue, 0.55)
                PangoCairo.show_layout(cr, layout)


# ---------------------------------------------------------------------------------------------------- rows

class Rows(Gtk.Grid):
    """Label / value / secondary rows created on first use. begin() … set() … end() hides rows not set this time.
    A colour puts a dot before the label (a legend for a bar)."""

    def __init__(self):
        super().__init__(column_spacing=12, row_spacing=5, hexpand=True)
        self.rows = {}
        self.order = 0
        self.touched = set()

    def begin(self):
        self.touched = set()

    def group(self, key, title):
        """A small uppercase heading inside the list."""
        row = self.rows.get(key)
        if row is None:
            label = Gtk.Label(label=title.upper(), xalign=0)
            label.add_css_class("monitor-group")
            self.attach(label, 0, self.order, 4, 1)
            self.order += 1
            row = self.rows[key] = {"widgets": [label]}
        for widget in row["widgets"]:
            widget.set_visible(True)
        self.touched.add(key)

    def set(self, key, title, value, extra=None, colour=None, style=None, tooltip=None):
        row = self.rows.get(key)
        if row is None:
            dot = Dot(colour or "#000000")
            name = Gtk.Label(xalign=0, hexpand=True, ellipsize=Pango.EllipsizeMode.END)
            name.add_css_class("monitor-row-name")
            first = Gtk.Label(xalign=1)
            first.add_css_class("monitor-row-value")
            second = Gtk.Label(xalign=1)
            second.add_css_class("monitor-row-extra")
            self.attach(dot, 0, self.order, 1, 1)
            self.attach(name, 1, self.order, 1, 1)
            self.attach(first, 2, self.order, 1, 1)
            self.attach(second, 3, self.order, 1, 1)
            self.order += 1
            row = self.rows[key] = {"dot": dot, "name": name, "first": first, "second": second,
                                    "widgets": [dot, name, first, second], "colour": None}
        if row["name"].get_text() != title:
            row["name"].set_text(title)
        if colour != row["colour"]:
            row["colour"] = colour
            if colour:
                row["dot"].set_colour(colour)
        row["first"].set_text(value)
        row["second"].set_text(extra or "")
        set_style(row["first"], style)
        if tooltip is not None:
            row["name"].set_tooltip_text(tooltip)
        for widget in row["widgets"]:
            widget.set_visible(True)
        row["dot"].set_visible(bool(colour))
        row["second"].set_visible(bool(extra))
        self.touched.add(key)

    def end(self):
        for key, row in self.rows.items():
            if key not in self.touched:
                for widget in row["widgets"]:
                    widget.set_visible(False)


class ThreadList(Gtk.Grid):
    """Busiest threads: name, a CPU bar, percent, state."""

    def __init__(self, count=10):
        super().__init__(column_spacing=10, row_spacing=5, hexpand=True)
        self.lines = []
        for i in range(count):
            name = Gtk.Label(xalign=0, hexpand=True, ellipsize=Pango.EllipsizeMode.END)
            name.add_css_class("monitor-row-name")
            bar = MiniBar()
            pct = Gtk.Label(xalign=1, width_chars=5)
            pct.add_css_class("monitor-row-value")
            state = Gtk.Label(xalign=1, width_chars=8)
            state.add_css_class("monitor-row-extra")
            for col, w in enumerate((name, bar, pct, state)):
                self.attach(w, col, i, 1, 1)
            self.lines.append((name, bar, pct, state))

    def set(self, threads):
        for i, (name, bar, pct, state) in enumerate(self.lines):
            t = threads[i] if i < len(threads) else None
            for w in (name, bar, pct, state):
                w.set_visible(t is not None)
            if not t:
                continue
            core = "" if t.get("core") is None else "  · CPU %d" % t["core"]
            name.set_text(t["name"] + core)
            name.set_tooltip_text("Thread %d" % t["tid"])
            usage = t.get("cpu") or 0
            bar.set(usage / 100)
            pct.set_text("%.0f %%" % usage)
            set_style(pct, "warn" if usage > 90 else None)
            state.set_text({"R": "running", "S": "waiting", "D": "disk I/O"}.get(t["state"], t["state"]))


def heading(text):
    label = Gtk.Label(label=text, xalign=0)
    label.add_css_class("monitor-section")
    return label


def card(title, icon=None):
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
    box.add_css_class("card")
    box.add_css_class("monitor-card")
    top = Gtk.Box(spacing=8)
    if icon:
        top.append(Gtk.Image(icon_name=icon))
    name = Gtk.Label(label=title, xalign=0, hexpand=True, ellipsize=Pango.EllipsizeMode.END)
    name.add_css_class("card-title")
    top.append(name)
    note = Gtk.Label(xalign=1)
    note.add_css_class("card-note")
    top.append(note)
    box.append(top)
    box.title_label, box.note_label = name, note
    return box


class Tile(Gtk.Box):
    def __init__(self, caption, tooltip=None):
        super().__init__(orientation=Gtk.Orientation.VERTICAL, spacing=1, hexpand=True)
        self.add_css_class("card")
        self.add_css_class("monitor-tile")
        c = Gtk.Label(label=caption, xalign=0)
        c.add_css_class("tile-caption")
        self.value = Gtk.Label(label="–", xalign=0)
        self.value.add_css_class("tile-value")
        self.sub = Gtk.Label(label="", xalign=0, ellipsize=Pango.EllipsizeMode.END)
        self.sub.add_css_class("tile-sub")
        for w in (c, self.value, self.sub):
            self.append(w)
        if tooltip:
            self.set_tooltip_text(tooltip)

    def set(self, value, sub="", style=None):
        self.value.set_text(value)
        self.sub.set_text(sub)
        set_style(self.value, style)


def flow(max_per_line=3, min_per_line=1, homogeneous=False):
    return Gtk.FlowBox(selection_mode=Gtk.SelectionMode.NONE, homogeneous=homogeneous, column_spacing=12,
                       row_spacing=12, min_children_per_line=min_per_line, max_children_per_line=max_per_line,
                       valign=Gtk.Align.START)


def flow_add(box, widget, index=-1):
    child = Gtk.FlowBoxChild(focusable=False)
    child.set_child(widget)
    box.insert(child, index)
    return child


# ---------------------------------------------------------------------------------------------------- the page

class MonitorPage(Gtk.ScrolledWindow):
    def __init__(self, app):
        super().__init__(vexpand=True)
        self.app = app
        provider = Gtk.CssProvider()
        provider.load_from_data(CSS)
        Gtk.StyleContext.add_provider_for_display(Gdk.Display.get_default(), provider,
                                                  Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
        self.sampler = Sampler(self._deliver, GLib.idle_add)
        self.game_pids = []
        self.selected_pid = None
        self.minimized_watch = 0
        self.gpu_cards = {}

        outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=14, margin_top=18, margin_bottom=24,
                        margin_start=18, margin_end=18)
        clamp = Adw.Clamp(maximum_size=1400, tightening_threshold=1100)
        clamp.set_child(outer)
        self.set_child(clamp)

        # toolbar
        bar = Gtk.Box(spacing=8)
        self.game_model = Gtk.StringList()
        self.game_drop = Gtk.DropDown(model=self.game_model, valign=Gtk.Align.CENTER,
                                      tooltip_text="Which running game to show")
        self.game_drop.connect("notify::selected", self._game_chosen)
        bar.append(self.game_drop)
        self.cost = Gtk.Label(hexpand=True, xalign=1)
        self.cost.add_css_class("dim-label")
        self.cost.add_css_class("caption")
        self.cost.set_tooltip_text("Measuring only runs while this page is open; the game records frame times only "
                                   "while it is asked for them. This is how long one round of measuring took "
                                   "(on the manager's own thread).")
        bar.append(self.cost)
        self.intervals = [0.5, 1.0, 2.0, 5.0]
        self.interval_drop = Gtk.DropDown.new_from_strings(["Update every 0.5 s", "Update every 1 s",
                                                            "Update every 2 s", "Update every 5 s"])
        self.interval_drop.set_selected(1)
        self.interval_drop.set_valign(Gtk.Align.CENTER)
        self.interval_drop.connect("notify::selected", self._interval_chosen)
        bar.append(self.interval_drop)
        outer.append(bar)

        # ---- the game
        self.game_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        outer.append(self.game_box)
        self.game_empty = Adw.StatusPage(icon_name="power-profile-performance-symbolic", title="No game running",
                                         description="Start a game, here or from a terminal, to see its frame "
                                                     "times, GPU memory and threads. The computer's hardware "
                                                     "is below.")
        self.game_empty.add_css_class("compact")
        self.game_box.append(self.game_empty)
        self.game_body = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        self.game_box.append(self.game_body)

        title = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2)
        self.game_title = heading("")
        self.game_sub = Gtk.Label(xalign=0, wrap=True)
        self.game_sub.add_css_class("monitor-sub")
        title.append(self.game_title)
        title.append(self.game_sub)
        self.game_body.append(title)
        self.game_note = Adw.Banner(revealed=False)
        self.game_body.append(self.game_note)

        tiles = flow(max_per_line=4, min_per_line=2, homogeneous=True)
        self.tile_fps = Tile("FRAME RATE", "Average over the last 10 seconds")
        self.tile_low1 = Tile("1 % LOW", "Average of the slowest 1 % of frames: what the worst moments feel like")
        self.tile_low01 = Tile("0.1 % LOW", "Average of the slowest 0.1 % of frames: the worst hitches")
        self.tile_stutter = Tile("STUTTERS", "Frames that took more than twice the usual time (plus 4 ms)")
        self.tile_gpu = Tile("GPU", "The game's share of the GPU (NVIDIA), or the whole card's load")
        self.tile_vram = Tile("VIDEO MEMORY", "What the driver counts for the game, against the budget it gets")
        self.tile_cpu = Tile("CPU", "100 % = one core fully busy")
        self.tile_ram = Tile("RAM", "Memory the game process holds")
        for tile in (self.tile_fps, self.tile_low1, self.tile_low01, self.tile_stutter, self.tile_gpu,
                     self.tile_vram, self.tile_cpu, self.tile_ram):
            flow_add(tiles, tile)
        self.game_body.append(tiles)

        frames = card("Frame times", "view-continuous-symbolic")
        self.frame_card = frames
        self.frame_graph = FrameGraph()
        frames.append(self.frame_graph)
        legend = Gtk.Box(spacing=14)
        for colour, text in ((FrameGraph.NORMAL, "normal"), (FrameGraph.SLOW, "1.5× slower than usual"),
                             (FrameGraph.STUTTER, "stutter (2× + 4 ms)")):
            item = Gtk.Box(spacing=5)
            item.append(Dot(colour.to_string()))
            label = Gtk.Label(label=text)
            label.add_css_class("monitor-legend")
            item.append(label)
            legend.append(item)
        frames.append(legend)
        self.game_body.append(frames)

        self.game_cards = flow(max_per_line=3)
        self.game_body.append(self.game_cards)

        c = card("Frame pacing", "preferences-system-time-symbolic")
        self.frame_rows = Rows()
        c.append(self.frame_rows)
        flow_add(self.game_cards, c)

        c = card("GPU work per frame", "video-display-symbolic")
        self.work_rows = Rows()
        c.append(self.work_rows)
        self.work_card = c
        flow_add(self.game_cards, c)

        c = card("Video memory", "drive-multidisk-symbolic")
        self.vram_card = c
        self.vram_none = Gtk.Label(wrap=True, xalign=0, visible=False,
                                   label="Shown once the game creates a D3D12, D3D11 or OpenGL device. Native "
                                         "Vulkan games are not broken down by kind.")
        self.vram_none.add_css_class("dim-label")
        c.append(self.vram_none)
        self.vram_bar = StackBar(height=14)
        c.append(self.vram_bar)
        self.vram_rows = Rows()
        c.append(self.vram_rows)
        flow_add(self.game_cards, c)

        c = card("GPU memory in system RAM", "media-flash-symbolic")
        self.shared_card = c
        self.shared_bar = StackBar(height=10)
        c.append(self.shared_bar)
        self.shared_rows = Rows()
        c.append(self.shared_rows)
        flow_add(self.game_cards, c)

        c = card("Process", "application-x-executable-symbolic")
        self.proc_plot = Plot(["#3584e4", "#2ec27e"], height=48, maximum=0)
        self.proc_plot.set_tooltip_text("Blue: CPU (cores). Green: GPU share (scaled to the same height as 4 cores = 100 %).")
        c.append(self.proc_plot)
        self.ram_bar = StackBar(height=10)
        c.append(self.ram_bar)
        self.proc_rows = Rows()
        c.append(self.proc_rows)
        flow_add(self.game_cards, c)

        c = card("Busiest threads", "system-run-symbolic")
        self.thread_list = ThreadList()
        c.append(self.thread_list)
        self.group_rows = Rows()
        c.append(self.group_rows)
        flow_add(self.game_cards, c)

        # ---- the machine
        outer.append(heading("This computer"))
        self.system = flow(max_per_line=3)
        outer.append(self.system)

        self.cpu_card = card("CPU", "power-profile-performance-symbolic")
        self.cpu_plot = Plot([SYSTEM_COLOURS["kernel"], SYSTEM_COLOURS["cpu"]], stacked=True)
        self.cpu_plot.set_tooltip_text("Blue: programs. Orange: the kernel (system calls, interrupts).")
        self.cpu_card.append(self.cpu_plot)
        self.core_grid = CoreGrid()
        self.cpu_card.append(self.core_grid)
        self.cpu_rows = Rows()
        self.cpu_card.append(self.cpu_rows)
        self._add_system(self.cpu_card)

        self.mem_card = card("Memory", "drive-multidisk-symbolic")
        self.mem_plot = Plot([SYSTEM_COLOURS["mem"], SYSTEM_COLOURS["cache"]], stacked=True)
        self.mem_plot.set_tooltip_text("Purple: used by programs. Pink: file cache (given back when needed).")
        self.mem_card.append(self.mem_plot)
        self.mem_bar = StackBar()
        self.mem_card.append(self.mem_bar)
        self.mem_rows = Rows()
        self.mem_card.append(self.mem_rows)
        self._add_system(self.mem_card)

        self.disk_card = card("Storage", "drive-harddisk-symbolic")
        self.disk_plot = Plot([SYSTEM_COLOURS["read"], SYSTEM_COLOURS["write"]], maximum=0)
        self.disk_plot.set_tooltip_text("Blue: read. Orange: written (all disks).")
        self.disk_card.append(self.disk_plot)
        self.disk_rows = Rows()
        self.disk_card.append(self.disk_rows)
        space = Gtk.Expander(label="Free space on each drive")
        self.mount_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8, margin_top=8)
        space.set_child(self.mount_box)
        self.disk_card.append(space)
        self.mounts = {}
        self._add_system(self.disk_card)

        self.net_card = card("Network", "network-wired-symbolic")
        self.net_plot = Plot([SYSTEM_COLOURS["rx"], SYSTEM_COLOURS["tx"]], maximum=0)
        self.net_plot.set_tooltip_text("Green: received. Blue: sent (all interfaces).")
        self.net_card.append(self.net_plot)
        self.net_rows = Rows()
        self.net_card.append(self.net_rows)
        self._add_system(self.net_card)

        self.sensor_card = card("Sensors & power", "temperature-symbolic")
        self.sensor_rows = Rows()
        self.sensor_card.append(self.sensor_rows)
        self._add_system(self.sensor_card)

        self.connect("map", lambda _w: self._start())
        self.connect("unmap", lambda _w: self._stop())

    def _add_system(self, widget, index=-1):
        return flow_add(self.system, widget, index)

    # ---- lifecycle ------------------------------------------------------------------------------------------
    def _start(self):
        self._refresh_games()
        self.sampler.start()

    def _stop(self):
        self.sampler.stop()

    def _minimized(self):
        window = self.get_root()
        surface = window.get_surface() if window else None
        return bool(surface and isinstance(surface, Gdk.Toplevel) and
                    surface.get_state() & Gdk.ToplevelState.MINIMIZED)

    def _watch_unminimize(self):
        if not self.get_mapped():
            self.minimized_watch = 0
            return False
        if self._minimized():
            return True
        self.minimized_watch = 0
        self.sampler.start()
        return False

    def _interval_chosen(self, drop, _param):
        self.sampler.interval = self.intervals[drop.get_selected()]
        self.sampler.wake.set()

    def _refresh_games(self):
        cards = getattr(self.app, "cards", {})
        pids = list(cards)
        if pids == self.game_pids:
            return
        self.game_pids = pids
        self._updating_games = True
        self.game_model.splice(0, self.game_model.get_n_items(),
                               [cards[p].name for p in pids] or ["No game running"])
        if self.selected_pid in pids:
            self.game_drop.set_selected(pids.index(self.selected_pid))
        else:
            self.game_drop.set_selected(0)
        self._updating_games = False
        self.game_drop.set_sensitive(len(pids) > 1)
        self._game_chosen(self.game_drop, None)

    def select_game(self, pid):
        self.selected_pid = pid
        self.game_pids = None   # rebuild with this choice
        self._refresh_games()

    def _game_chosen(self, drop, _param):
        if getattr(self, "_updating_games", False):
            return
        pids = self.game_pids or []
        index = drop.get_selected()
        pid = pids[index] if 0 <= index < len(pids) else None
        if pid != self.selected_pid or _param is None:
            if pid != self.selected_pid:
                self.frame_graph.clear()
                self.proc_plot.clear()
            self.selected_pid = pid
        card_ = getattr(self.app, "cards", {}).get(pid)
        self.sampler.set_game(pid, card_.path if card_ else None)
        self.game_empty.set_visible(pid is None)
        self.game_body.set_visible(pid is not None)
        if card_:
            self.game_title.set_text(card_.name)

    # ---- one sample -----------------------------------------------------------------------------------------
    def _deliver(self, data):
        if not self.get_mapped():
            return False
        if self._minimized():
            self.sampler.stop()
            if not self.minimized_watch:
                self.minimized_watch = GLib.timeout_add(1000, self._watch_unminimize)
            return False
        self._refresh_games()
        self.cost.set_text("Measured in %.0f ms" % (data.get("took", 0) * 1000))
        gpus = data.get("gpus") or []
        game = data.get("game")
        if game and game.get("pid") == self.selected_pid:
            self._show_game(game, gpus)
        self._show_cpu(data.get("cpu") or {}, data.get("power") or {})
        self._show_gpus(gpus)
        self._show_memory(data.get("memory") or {})
        self._show_disks(data.get("disks") or [], data.get("mounts"))
        self._show_network(data.get("network") or [])
        self._show_sensors(data.get("sensors") or [], data.get("power") or {})
        return False

    # ---- game -----------------------------------------------------------------------------------------------
    def _show_game(self, game, gpus):
        loader = game.get("loader") or {}
        process = game.get("process") or {}
        pid = game["pid"]
        window = loader.get("window") or {}
        if loader.get("old_loader"):
            self._banner("This game runs an older loader. Rebuild Beer (make) and restart the game for frame "
                         "times, lows and GPU memory by kind.")
        elif not loader:
            self._banner("The game is not answering (busy loading, or it stopped).")
        else:
            self.game_note.set_revealed(False)

        # subtitle
        parts = ["PID %d" % pid]
        if loader.get("uptime_s") is not None:
            up = loader["uptime_s"]
            parts.append("running for %d:%02d:%02d" % (up // 3600, up // 60 % 60, up % 60))
        cap = loader.get("fps_limit") or 0
        parts.append("frame cap %d fps" % cap if cap else "no frame cap")
        scale = loader.get("time_scale_milli")
        if scale and scale != 1000:
            parts.append("game speed %.2f×" % (scale / 1000))
        if loader.get("paused"):
            parts.append("game time paused")
        self.game_sub.set_text("  ·  ".join(parts))

        # tiles
        avg = window.get("avg_us")
        if avg:
            self.tile_fps.set("%.0f fps" % (1e6 / avg), "%.1f ms per frame" % (avg / 1000))
        elif loader.get("fps") is not None:
            self.tile_fps.set("%.0f fps" % float(loader["fps"]), "")
        else:
            self.tile_fps.set("–", "")
        for tile, key in ((self.tile_low1, "low1_us"), (self.tile_low01, "low01_us")):
            us = window.get(key)
            if us:
                ratio = avg / us if avg else 1
                tile.set("%.0f fps" % (1e6 / us), "%.1f ms" % (us / 1000),
                         style="bad" if ratio < 0.5 else "warn" if ratio < 0.75 else None)
            else:
                tile.set("–", "")
        if window.get("frames"):
            stutters = window.get("stutters", 0)
            self.tile_stutter.set("%d" % stutters, "in the last %.0f s" % (window.get("us", 0) / 1e6),
                                  style="bad" if stutters > 10 else "warn" if stutters else "good")
        else:
            self.tile_stutter.set("–", "")
        nv = next((g for g in gpus if g.get("kind") == "nvidia" and pid in (g.get("processes") or {})), None) or \
            next((g for g in gpus if g.get("kind") == "nvidia"), None) or (gpus[0] if gpus else {})
        proc_util = next(((g.get("process_util") or {}).get(pid) for g in gpus
                          if (g.get("process_util") or {}).get(pid)), None)
        if proc_util:
            self.tile_gpu.set("%d %%" % proc_util[0], "card %s" % fmt_pct(nv.get("util")))
        else:
            self.tile_gpu.set(fmt_pct(nv.get("util")), "whole card")
        memory = loader.get("gpu_memory") or {}
        budget = memory.get("budget") or {}
        local_used, local_budget = budget.get("local_used") or 0, budget.get("local") or 0
        vram_proc = (nv.get("processes") or {}).get(pid)
        used = local_used or vram_proc
        if used:
            full = local_budget and used > local_budget * 0.95
            self.tile_vram.set(fmt_bytes(used), "of %s budget" % fmt_bytes(local_budget) if local_budget else
                               "of %s" % fmt_bytes(nv.get("vram_total")), style="bad" if full else None)
        else:
            self.tile_vram.set("–", "")
        cpu = process.get("cpu")
        self.tile_cpu.set(fmt_pct(cpu), "%.1f cores" % (cpu / 100) if cpu is not None else "")
        if process.get("VmRSS") is not None:
            self.tile_ram.set(fmt_bytes(process["VmRSS"]), "peak %s" % fmt_bytes(process.get("VmHWM")))

        # frame graph and pacing
        if loader.get("ft") is not None:
            self.frame_graph.add(loader["ft"], window.get("p50_us") or 0)
        self.frame_card.note_label.set_text("%s frames in %.0f s" % (fmt_count(window.get("frames")),
                                                                   window.get("us", 0) / 1e6) if window.get("frames") else "")
        rows = self.frame_rows
        rows.begin()
        if window.get("frames"):
            for key, title, us, tip in (
                    ("median", "Typical frame (median)", window.get("p50_us"), None),
                    ("p99", "99 % of frames faster than", window.get("p99_us"), None),
                    ("p999", "99.9 % of frames faster than", window.get("p999_us"), None),
                    ("worst", "Longest frame", window.get("worst_us"), None),
                    ("best", "Fastest frame", window.get("best_us"), None)):
                fps, ms = fps_ms(us)
                rows.set(key, title, ms, fps, style="bad" if key == "worst" and us and us > 100000 else None,
                         tooltip=tip)
            if avg and window.get("p50_us"):
                spread = window.get("p99_us", 0) / window["p50_us"]
                rows.set("spread", "Consistency (99th / median)", "%.1f×" % spread,
                         "smooth" if spread < 1.5 else "uneven" if spread < 2.5 else "choppy",
                         style="bad" if spread >= 2.5 else "warn" if spread >= 1.5 else "good",
                         tooltip="How much slower the slow frames are than a typical one. Near 1× feels smooth.")
        else:
            rows.set("wait", "Waiting for frames", "")
        rows.end()

        per_frame = loader.get("per_frame") or {}
        per_second = loader.get("rates") or {}
        work = self.work_rows
        work.begin()
        for key, title in (("draws", "Draw calls"), ("dispatches", "Compute dispatches"),
                           ("render_passes", "Render passes"), ("barriers", "Barriers"),
                           ("ray_dispatches", "Ray tracing dispatches"), ("rays", "Rays traced"),
                           ("executes", "Command lists submitted"), ("signals", "Fence signals"),
                           ("waits", "GPU waits")):
            value = per_frame.get(key)
            if value is None or (not value and key in ("ray_dispatches", "rays", "waits")):
                continue
            work.set(key, title, fmt_count(value), fmt_count(per_second.get(key)) + "/s")
        work.end()
        self.work_card.note_label.set_text("per frame · per second" if per_frame else "")

        # video memory
        cats = memory.get("categories") or {}
        heaps = memory.get("heaps") or {}
        heap_bytes = sum(heaps.get("bytes") or [0])
        has_device = bool(heap_bytes or memory.get("pipelines") or sum(c[0] for c in cats.values()))
        self.vram_none.set_visible(not has_device)
        self.vram_bar.set_visible(has_device)
        total = nv.get("vram_total") or local_budget
        self.vram_card.note_label.set_text("%s of %s budget" % (fmt_bytes(local_used), fmt_bytes(local_budget))
                                           if local_used and local_budget else "")
        items = []
        for key, title, colour, where in CATEGORIES:
            size, count = (cats.get(key) or [0, 0])
            if where == "vram" and (size or count):
                items.append((size, key, title, colour, "%s objects" % fmt_count(count)))
        owned, placed = memory.get("owned") or 0, memory.get("placed") or 0
        heap_free = max(0, max(0, heap_bytes - owned) - placed)
        pool = memory.get("pool") or {}
        pool_free = (pool.get("free") or 0) + (pool.get("empty") or 0)
        free_items = []
        if heap_free:
            free_items.append((heap_free, "heap_free", "Reserved by the game, unused", HEAP_FREE,
                               "Memory the game allocated as D3D12 heaps but has not placed resources in (yet)"))
        if pool_free:
            free_items.append((pool_free, "pool_free", "Beer's pool, unused", POOL_FREE,
                               "Memory BD12 keeps for fast allocation that is not in use (%d blocks)" %
                               (pool.get("blocks") or 0)))
        counted = sum(i[0] for i in items) + sum(i[0] for i in free_items)
        other = local_used - counted if local_used else 0
        if other > 0:
            free_items.append((other, "other", "Swapchain, shaders, driver", OTHER,
                               "Device memory the driver counts for the game that BD12 does not track by kind: "
                               "swapchain images, shader and pipeline memory, driver internals"))
        items.sort(key=lambda i: -i[0])
        rows = self.vram_rows
        rows.begin()
        if has_device:
            shown = local_used or counted or 1
            for size, key, title, colour, extra in items:
                rows.set(key, title, fmt_bytes(size), "%.0f %%" % (100 * size / shown), colour=colour, tooltip=extra)
            if free_items:
                rows.group("g_free", "Not holding game data")
            for size, key, title, colour, tip in free_items:
                rows.set(key, title, fmt_bytes(size), "%.0f %%" % (100 * size / shown), colour=colour, tooltip=tip)
            rows.group("g_objects", "Objects")
            rows.set("pipelines", "Pipelines (compiled shaders)", fmt_count(memory.get("pipelines")))
            live = heaps.get("live") or [0, 0, 0]
            rows.set("heaps", "Heaps", fmt_count(sum(live[:3])), fmt_bytes(heap_bytes),
                     tooltip="GPU / upload / readback: %d / %d / %d" % tuple(live[:3]))
            dh = memory.get("descriptor_heaps") or [0, 0, 0]
            rows.set("descriptor_heaps", "Descriptor heaps", fmt_count(max(0, dh[0] - dh[2])))
            rows.set("views", "Buffer views", fmt_count(memory.get("views")))
            rows.set("fences", "Fences", fmt_count(memory.get("fences")))
            reserved = memory.get("reserved") or {}
            if reserved.get("resources"):
                rows.set("reserved", "Streamed resources (tiles in memory)", fmt_count(reserved["resources"]),
                         fmt_bytes(reserved.get("tile_bytes")))
            quarantine = memory.get("as_quarantine") or [0, 0]
            if quarantine[0]:
                rows.set("asq", "Heaps kept for ray tracing", fmt_count(quarantine[1]), fmt_bytes(quarantine[0]))
        rows.end()
        self.vram_bar.set([(i[0], i[3]) for i in items] + [(i[0], i[3]) for i in free_items], local_budget or total)

        # GPU memory in system RAM
        self.shared_card.set_visible(has_device)
        shared = self.shared_rows
        shared.begin()
        shared_parts = []
        driver = memory.get("driver") or {}
        for key, title, colour, where in CATEGORIES:
            size, count = (cats.get(key) or [0, 0])
            if where == "shared" and (size or count):
                shared_parts.append((size, colour))
                shared.set(key, title, fmt_bytes(size), "%s objects" % fmt_count(count), colour=colour)
        if driver.get("rebar"):
            shared.set("rebar", "Upload memory placed in VRAM (ReBAR)", fmt_bytes(driver["rebar"]))
        if budget.get("shared"):
            shared.set("shared", "Shared GPU memory used", fmt_bytes(budget.get("shared_used")),
                       "of %s" % fmt_bytes(budget["shared"]))
        if memory.get("guest_vm"):
            shared.set("commit", "Game's committed memory", fmt_bytes(memory["guest_vm"]),
                       tooltip="Memory the game allocated through VirtualAlloc (what Windows calls 'commit')")
        shared.end()
        self.shared_bar.set(shared_parts, budget.get("shared") or sum(v for v, _ in shared_parts))
        self.shared_bar.set_visible(bool(shared_parts))

        # process
        self.proc_plot.push((cpu or 0) / 100, (proc_util[0] if proc_util else 0) / 25)
        rows = self.proc_rows
        rows.begin()
        if process.get("VmRSS") is not None:
            rss = process["VmRSS"]
            self.ram_bar.set([(process.get("RssAnon") or 0, "#3584e4"), (process.get("RssFile") or 0, "#c061cb"),
                              (process.get("RssShmem") or 0, "#2ec27e")], process.get("cap") or rss)
            rows.set("anon", "Allocated by the game", fmt_bytes(process.get("RssAnon")), colour="#3584e4")
            rows.set("file", "Files and DLLs in memory", fmt_bytes(process.get("RssFile")), colour="#c061cb")
            rows.set("shmem", "Shared with other processes", fmt_bytes(process.get("RssShmem")), colour="#2ec27e")
        if process.get("VmSwap"):
            rows.set("swap", "Swapped out to disk", fmt_bytes(process["VmSwap"]), style="warn")
        if process.get("cap"):
            rows.set("cap", "Memory cap", fmt_bytes(process.get("cap_used")), "of " + fmt_bytes(process["cap"]),
                     style="warn" if (process.get("cap_used") or 0) > process["cap"] * 0.9 else None)
        if vram_proc:
            rows.set("vram", "Video memory (driver count)", fmt_bytes(vram_proc))
        if proc_util:
            rows.set("gpumem", "GPU memory bandwidth share", "%d %%" % proc_util[1])
        rows.set("disk", "Disk read / written", fmt_rate(process.get("disk_read")), fmt_rate(process.get("disk_write")),
                 tooltip="Bytes that reached the disk (not served from the cache)")
        rows.set("io", "File reads / writes (incl. cache)", fmt_rate(process.get("io_read")),
                 fmt_rate(process.get("io_write")))
        rows.set("faults", "Page faults waiting on disk", fmt_count(process.get("major_faults")) + "/s",
                 fmt_count(process.get("minor_faults")) + "/s soft",
                 style="warn" if (process.get("major_faults") or 0) > 50 else None,
                 tooltip="Hard faults wait for the disk; many of them cause stutter")
        rows.set("ctx", "Context switches", fmt_count(process.get("ctx_voluntary")) + "/s",
                 fmt_count(process.get("ctx_forced")) + "/s forced")
        states = process.get("thread_states") or {}
        rows.set("threads", "Threads", "%d" % process.get("threads", 0),
                 "%d running, %d on disk" % (states.get("R", 0), states.get("D", 0)))
        if process.get("fds") is not None:
            rows.set("fds", "Open files and sockets", fmt_count(process["fds"]))
        rows.end()

        top = [t for i, t in enumerate(process.get("top_threads") or []) if i < 4 or (t.get("cpu") or 0) >= 1]
        self.thread_list.set(top[:10])
        groups = self.group_rows
        groups.begin()
        shown = 0
        for name, count, usage in process.get("thread_groups") or []:
            if count < 2:
                continue
            if not shown:
                groups.group("g_title", "Thread groups")
            groups.set("g" + name, "%s  ×%d" % (name, count), fmt_pct(usage))
            shown += 1
            if shown >= 6:
                break
        groups.end()

    def _banner(self, text):
        self.game_note.set_title(text)
        self.game_note.set_revealed(True)

    def _show_cpu(self, cpu, power):
        self.cpu_card.title_label.set_text(cpu.get("model") or "CPU")
        usage, kernel = cpu.get("usage"), cpu.get("kernel")
        self.cpu_card.note_label.set_text(fmt_pct(usage))
        if usage is not None:
            self.cpu_plot.push(kernel or 0, max(0, usage - (kernel or 0)))
        self.core_grid.set(cpu.get("cores") or [])
        rows = self.cpu_rows
        rows.begin()
        cores = cpu.get("cores") or []
        p = [c for c in cores if c.get("kind") == "P"]
        e = [c for c in cores if c.get("kind") == "E"]
        if p and e:
            rows.set("pe", "P / E cores busy", fmt_pct(sum(c["usage"] or 0 for c in p) / len(p)),
                     fmt_pct(sum(c["usage"] or 0 for c in e) / len(e)))
        if cpu.get("mhz_avg"):
            rows.set("mhz", "Clock (average / fastest core)", "%.0f MHz" % cpu["mhz_avg"], "%d MHz" % cpu["mhz_max"])
        busiest = max(cores, key=lambda c: c.get("usage") or 0) if cores else None
        if busiest and busiest.get("usage") is not None:
            rows.set("busiest", "Busiest core", "CPU %d" % busiest["index"], fmt_pct(busiest["usage"]),
                     style="warn" if busiest["usage"] > 95 else None)
        if kernel is not None:
            rows.set("kernel", "Kernel / waiting for disk", fmt_pct(kernel), fmt_pct(cpu.get("iowait")))
        if cpu.get("load"):
            rows.set("load", "Load (1 / 5 / 15 min)", "%.1f / %.1f / %.1f" % cpu["load"],
                     "%d running" % cpu.get("running", 0))
        if cpu.get("blocked"):
            rows.set("blocked", "Processes stuck on I/O", "%d" % cpu["blocked"], style="warn")
        rows.set("ctxt", "Context switches / interrupts", fmt_count(cpu.get("ctxt")) + "/s",
                 fmt_count(cpu.get("intr")) + "/s")
        psi = cpu.get("psi") or {}
        if psi:
            rows.set("psi", "Waiting for a CPU (10 s)", "%.1f %%" % psi.get("some", 0),
                     style="warn" if psi.get("some", 0) > 10 else None,
                     tooltip="Share of time at least one task was ready to run but had no CPU (pressure stall)")
        if power.get("cpu_package_w") is not None:
            rows.set("watts", "Package power", "%.1f W" % power["cpu_package_w"])
        if cpu.get("governor"):
            rows.set("governor", "Frequency policy", cpu["governor"], cpu.get("epp") or "")
        throttled = sum(c.get("throttles") or 0 for c in cores)
        if throttled:
            rows.set("throttle", "Thermal throttling events since boot", fmt_count(throttled))
        rows.end()

    def _show_gpus(self, gpus):
        seen = set()
        for i, g in enumerate(gpus):
            key = "%s:%d" % (g.get("kind"), i)
            seen.add(key)
            entry = self.gpu_cards.get(key)
            if entry is None:
                box = card(g.get("name", "GPU"), "video-display-symbolic")
                plot = Plot([SYSTEM_COLOURS["gpu"], SYSTEM_COLOURS["vram"]])
                plot.set_tooltip_text("Green: GPU busy. Dark green: video memory in use.")
                box.append(plot)
                bar = StackBar()
                box.append(bar)
                rows = Rows()
                box.append(rows)
                child = self._add_system(box, 1 + len(self.gpu_cards))
                entry = self.gpu_cards[key] = {"box": box, "plot": plot, "bar": bar, "rows": rows, "child": child}
            self._show_gpu(entry, g)
        for key in list(self.gpu_cards):
            if key not in seen:
                self.system.remove(self.gpu_cards.pop(key)["child"])

    def _show_gpu(self, entry, g):
        box, rows = entry["box"], entry["rows"]
        box.title_label.set_text(g.get("name") or "GPU")
        rows.begin()
        if g.get("sleeping"):
            box.note_label.set_text("asleep")
            rows.set("sleep", "State", "asleep (not woken to measure)")
            rows.end()
            return
        util = g.get("util")
        box.note_label.set_text(fmt_pct(util))
        vram_pct = 100 * g["vram_used"] / g["vram_total"] if g.get("vram_total") else None
        entry["plot"].push(util, vram_pct)
        if g.get("vram_total"):
            entry["bar"].set([(g["vram_used"], SYSTEM_COLOURS["vram"])], g["vram_total"])
            rows.set("vram", "Video memory", fmt_bytes(g["vram_used"]), "of " + fmt_bytes(g["vram_total"]))
        else:
            entry["bar"].set_visible(False)
        if g.get("gtt_total"):
            rows.set("gtt", "System memory mapped for the GPU", fmt_bytes(g.get("gtt_used")), "of " + fmt_bytes(g["gtt_total"]))
        if g.get("mem_util") is not None:
            rows.set("mem_util", "Memory controller busy", fmt_pct(g["mem_util"]))
        if g.get("gfx_clock") is not None:
            rows.set("clock", "Graphics clock", "%d MHz" % g["gfx_clock"],
                     "max %d" % g["max_gfx"] if g.get("max_gfx") else None)
        if g.get("mem_clock"):
            rows.set("mclock", "Memory clock", "%d MHz" % g["mem_clock"], "max %d" % g["max_mem"] if g.get("max_mem") else None)
        if g.get("video_clock") and g.get("kind") == "nvidia":
            rows.set("vclock", "Video engine clock", "%d MHz" % g["video_clock"])
        temps = []
        if g.get("temp") is not None:
            temps.append("%.0f °C" % g["temp"])
        if g.get("temp_hotspot") is not None:
            temps.append("hotspot %.0f" % g["temp_hotspot"])
        if g.get("temp_mem") is not None:
            temps.append("memory %.0f" % g["temp_mem"])
        if temps:
            rows.set("temp", "Temperature", temps[0], " · ".join(temps[1:]) or None,
                     style="bad" if (g.get("temp") or 0) >= 87 else "warn" if (g.get("temp") or 0) >= 80 else None)
        if g.get("power_w") is not None:
            rows.set("power", "Power", "%.0f W" % g["power_w"],
                     "of %.0f W" % g["power_limit_w"] if g.get("power_limit_w") else None)
        if g.get("fan") is not None:
            rows.set("fan", "Fan", "%d %%" % g["fan"], "stopped" if g["fan"] == 0 else None)
        elif g.get("fan_rpm") is not None:
            rows.set("fan", "Fan", "%d rpm" % g["fan_rpm"])
        if g.get("pstate"):
            rows.set("pstate", "Performance state", g["pstate"],
                     "idle" if g.get("idle") else None, tooltip="P0 is full speed; higher numbers save power")
        if g.get("pcie_gen"):
            maximum = g.get("pcie_max") or (None, None)
            rows.set("pcie", "PCIe link (now / max)", "gen %d x%d" % (g["pcie_gen"], g.get("pcie_width") or 0),
                     "gen %s x%s" % maximum if maximum[0] else None,
                     tooltip="Cards drop to a slower link while idle; it should reach the maximum under load")
        elif g.get("pcie_link"):
            rows.set("pcie", "PCIe link", g["pcie_link"])
        if g.get("pcie_rx") is not None:
            rows.set("pcie_rate", "PCIe to GPU / from GPU", fmt_rate(g["pcie_rx"] * 1024), fmt_rate((g.get("pcie_tx") or 0) * 1024))
        if g.get("enc") or g.get("dec"):
            rows.set("codec", "Video encoder / decoder", fmt_pct(g.get("enc")), fmt_pct(g.get("dec")))
        if g.get("throttle"):
            rows.set("throttle", "Clocks held back by", ", ".join(g["throttle"]), style="warn")
        if g.get("driver"):
            rows.set("driver", "Driver", g["driver"])
        processes = g.get("processes") or {}
        if processes:
            rows.group("g_procs", "Using this GPU")
            names = []
            for pid, used in sorted(processes.items(), key=lambda kv: -kv[1])[:5]:
                name = _comm(pid)
                names.append((pid, name, used))
            for i, (pid, name, used) in enumerate(names):
                util = (g.get("process_util") or {}).get(pid)
                rows.set("p%d" % i, "%s" % name, fmt_bytes(used) if used else "", fmt_pct(util[0]) if util else "",
                         tooltip="PID %d" % pid)
        rows.end()

    def _show_memory(self, m):
        total = m.get("MemTotal") or 0
        if not total:
            return
        available = m.get("MemAvailable") or 0
        cache = (m.get("Cached") or 0) + (m.get("Buffers") or 0) + (m.get("SReclaimable") or 0) - (m.get("Shmem") or 0)
        used = total - available
        self.mem_card.note_label.set_text("%s of %s" % (fmt_bytes(used), fmt_bytes(total)))
        self.mem_plot.push(100 * used / total, 100 * max(0, cache) / total)
        self.mem_bar.set([(used, SYSTEM_COLOURS["mem"]), (max(0, cache), SYSTEM_COLOURS["cache"])], total)
        rows = self.mem_rows
        rows.begin()
        rows.set("used", "In use by programs", fmt_bytes(used), "%.0f %%" % (100 * used / total), colour=SYSTEM_COLOURS["mem"])
        rows.set("cache", "File cache (reclaimable)", fmt_bytes(max(0, cache)), colour=SYSTEM_COLOURS["cache"])
        rows.set("free", "Completely free", fmt_bytes(m.get("MemFree")))
        if m.get("SwapTotal"):
            swap_used = m["SwapTotal"] - (m.get("SwapFree") or 0)
            rows.set("swap", "Swap used", fmt_bytes(swap_used), "of " + fmt_bytes(m["SwapTotal"]),
                     style="warn" if swap_used > m["SwapTotal"] * 0.5 else None)
        for z in m.get("zram") or []:
            ratio = z["data"] / z["compressed"] if z["compressed"] else 0
            rows.set("zram" + z["name"], "%s (compressed swap)" % z["name"], fmt_bytes(z["used"]),
                     "%.1f× smaller" % ratio)
        if m.get("swap_in") or m.get("swap_out"):
            rows.set("swapio", "Swapping in / out", fmt_rate((m.get("swap_in") or 0) * 4096),
                     fmt_rate((m.get("swap_out") or 0) * 4096), style="warn")
        if m.get("Committed_AS") and m.get("CommitLimit"):
            rows.set("commit", "Committed (promised to programs)", fmt_bytes(m["Committed_AS"]),
                     "limit " + fmt_bytes(m["CommitLimit"]))
        if (m.get("Dirty") or 0) + (m.get("Writeback") or 0) > 1 << 20:
            rows.set("dirty", "Waiting to be written to disk", fmt_bytes(m.get("Dirty")),
                     "writing " + fmt_bytes(m.get("Writeback")))
        rows.set("shmem", "Shared memory / tmpfs", fmt_bytes(m.get("Shmem")))
        rows.set("kernel", "Kernel (slab, page tables)", fmt_bytes((m.get("SUnreclaim") or 0) + (m.get("PageTables") or 0) +
                                                               (m.get("KernelStack") or 0)))
        if m.get("AnonHugePages"):
            rows.set("thp", "Transparent huge pages", fmt_bytes(m["AnonHugePages"]))
        if m.get("Zswapped"):
            rows.set("zswap", "Zswap (stored / in RAM)", fmt_bytes(m["Zswapped"]), fmt_bytes(m.get("Zswap")))
        rows.set("faults", "Page faults (hard / soft)", fmt_count(m.get("major_faults")) + "/s",
                 fmt_count(m.get("faults")) + "/s")
        if m.get("reclaim"):
            rows.set("reclaim", "Pages reclaimed", fmt_count(m["reclaim"]) + "/s",
                     tooltip="The kernel is evicting cache or swapping to make room")
        psi = m.get("psi") or {}
        if psi:
            rows.set("psi", "Stalled on memory (some / all, 10 s)", "%.1f %%" % psi.get("some", 0),
                     "%.1f %%" % psi.get("full", 0), style="warn" if psi.get("some", 0) > 5 else None)
        if m.get("oom_kills"):
            rows.set("oom", "Programs killed for lack of memory", fmt_count(m["oom_kills"]), style="bad")
        rows.end()

    def _show_disks(self, disks, mounts):
        rows = self.disk_rows
        rows.begin()
        total_read = sum(d.get("read") or 0 for d in disks)
        total_write = sum(d.get("write") or 0 for d in disks)
        self.disk_plot.push(total_read, total_write)
        self.disk_card.note_label.set_text("%s ↓  %s ↑" % (fmt_rate(total_read), fmt_rate(total_write)))
        for d in disks:
            if d["name"].startswith(("dm-", "zram", "md")) and not (d.get("read") or d.get("write")):
                continue
            kind = "HDD" if d["rotational"] else "SSD" if not d["name"].startswith("nvme") else "NVMe"
            title = "%s  %s %s" % (d["name"], d.get("model") or "", kind)
            rows.set(d["name"], title.strip(), fmt_rate(d.get("read")), fmt_rate(d.get("write")),
                     tooltip="%s, %s. Read / written per second." % (kind, fmt_bytes(d.get("size"))))
            extra = []
            if d.get("riops") is not None:
                extra.append("%s / %s IO/s" % (fmt_count(d["riops"]), fmt_count(d.get("wiops"))))
            if d.get("temp") is not None:
                extra.append("%.0f °C" % d["temp"])
            busy = d.get("busy")
            rows.set(d["name"] + ":busy", "    Busy" + (" · " + " · ".join(extra) if extra else ""), fmt_pct(busy),
                     style="warn" if (busy or 0) > 80 else None,
                     tooltip="Share of time the disk had requests in flight")
        rows.end()
        if mounts is None:
            return
        keep = set()
        for m in mounts:
            key = m["path"]
            keep.add(key)
            entry = self.mounts.get(key)
            if entry is None:
                row = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2)
                line = Gtk.Box(spacing=8)
                name = Gtk.Label(xalign=0, hexpand=True, ellipsize=Pango.EllipsizeMode.MIDDLE)
                name.add_css_class("caption")
                value = Gtk.Label(xalign=1)
                value.add_css_class("caption")
                value.add_css_class("numeric")
                line.append(name)
                line.append(value)
                bar = StackBar(height=5)
                row.append(line)
                row.append(bar)
                self.mount_box.append(row)
                entry = self.mounts[key] = (row, name, value, bar)
            _row, name, value, bar = entry
            used = m["total"] - m["free"]
            name.set_text("%s  (%s, %s)" % (m["path"], m["device"], m["type"]))
            value.set_text("%s free of %s" % (fmt_bytes(m["free"]), fmt_bytes(m["total"])))
            share = used / m["total"]
            bar.set([(used, "#e01b24" if share > 0.95 else "#e5a50a" if share > 0.85 else "#3584e4")], m["total"])
        for key in list(self.mounts):
            if key not in keep:
                self.mount_box.remove(self.mounts.pop(key)[0])

    def _show_network(self, interfaces):
        rows = self.net_rows
        rows.begin()
        rx = sum(i.get("rx") or 0 for i in interfaces if not i.get("virtual"))
        tx = sum(i.get("tx") or 0 for i in interfaces if not i.get("virtual"))
        self.net_plot.push(rx, tx)
        self.net_card.note_label.set_text("%s ↓  %s ↑" % (fmt_rate(rx), fmt_rate(tx)))
        for i in interfaces:
            if i.get("state") == "down" and not (i.get("rx") or i.get("tx")):
                continue
            details = []
            if i.get("speed"):
                details.append("%d Mbit/s" % i["speed"])
            if i.get("signal_dbm") is not None:
                details.append("signal %.0f dBm" % i["signal_dbm"])
            if i.get("virtual"):
                details.append("virtual")
            title = i["name"] + (" (" + ", ".join(details) + ")" if details else "")
            rows.set(i["name"], title, fmt_rate(i.get("rx")) + " ↓", fmt_rate(i.get("tx")) + " ↑",
                     tooltip="Since boot: %s received, %s sent; %d errors, %d dropped" % (
                         fmt_bytes(i["rx_total"]), fmt_bytes(i["tx_total"]), i.get("errors", 0), i.get("drops", 0)))
        rows.end()

    def _show_sensors(self, sensors, power):
        rows = self.sensor_rows
        rows.begin()
        hottest = None
        groups = collections.OrderedDict()
        for s in sensors:
            groups.setdefault(s["chip"], []).append(s)
        for chip, items in groups.items():
            temps = [s for s in items if s["kind"] == "temp"]
            if chip == "coretemp" and len(temps) > 3:   # summarize cores: package plus hottest core
                package = next((s for s in temps if s["label"].startswith("Package")), None)
                cores = [s for s in temps if s["label"].startswith("Core")]
                if package:
                    rows.set("cpu_pkg", "CPU package", "%.0f °C" % package["value"],
                             "crit %.0f" % package["crit"] if package.get("crit") else None,
                             style=_temp_style(package["value"], package.get("crit")))
                if cores:
                    hot = max(cores, key=lambda s: s["value"])
                    avg = sum(s["value"] for s in cores) / len(cores)
                    rows.set("cpu_cores", "CPU cores (hottest / average)", "%.0f °C" % hot["value"], "%.0f °C" % avg,
                             style=_temp_style(hot["value"], hot.get("crit")), tooltip=hot["label"] + " is the hottest")
                items = [s for s in items if s["kind"] != "temp"]
            for s in items:
                unit = {"temp": "°C", "fan": "rpm", "power": "W", "in": "V", "curr": "A"}[s["kind"]]
                if s["kind"] == "in" and len(items) > 6:
                    continue
                value = ("%.0f " if s["kind"] in ("temp", "fan") else "%.2f ") % s["value"] + unit
                rows.set("%s:%s" % (chip, s["label"]), "%s %s" % (_chip_name(chip), s["label"]), value,
                         style=_temp_style(s["value"], s.get("crit")) if s["kind"] == "temp" else None)
                if s["kind"] == "temp" and (hottest is None or s["value"] > hottest):
                    hottest = s["value"]
            for s in temps:
                if hottest is None or s["value"] > hottest:
                    hottest = s["value"]
        for supply in power.get("supplies") or []:
            if supply["kind"] == "Battery":
                rows.set("bat" + supply["name"], "battery", fmt_pct(supply.get("capacity")),
                         "%s%s" % (supply.get("status") or "", " %.1f W" % supply["watts"] if supply.get("watts") else ""))
            else:
                rows.set("ac" + supply["name"], "charger", "connected" if supply.get("online") else "not connected")
        if power.get("profile"):
            rows.set("profile", "Power profile", power["profile"])
        rows.end()
        self.sensor_card.note_label.set_text("hottest %.0f °C" % hottest if hottest is not None else "")


def _temp_style(value, crit):
    limit = crit or 95
    return "error" if value >= limit - 5 else "warning" if value >= limit - 15 else None


def _chip_name(chip):
    name = {"acpitz": "board", "iwlwifi_1": "Wi-Fi", "k10temp": "CPU", "coretemp": "CPU", "nct6775": "board",
            "it87": "board", "asus_wmi_sensors": "board", "spd5118": "RAM", "jc42": "RAM",
            "drivetemp": "disk"}.get(chip, chip)
    return name[:1].upper() + name[1:]


_COMM = {}


def _comm(pid):
    name = _COMM.get(pid)
    if name is None or len(_COMM) > 500:
        try:
            with open("/proc/%d/comm" % pid) as f:
                name = f.read().strip()
        except OSError:
            name = "PID %d" % pid
        if len(_COMM) > 500:
            _COMM.clear()
        _COMM[pid] = name
    return name

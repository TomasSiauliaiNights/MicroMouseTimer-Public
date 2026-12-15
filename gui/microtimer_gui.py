#!/usr/bin/env python3
"""Micromouse timer - PC control panel + big screen timer.

    python microtimer_gui.py            connect to the board over USB
    python microtimer_gui.py --demo     no hardware, simulated board

Needs: pyserial (pip install pyserial). Tkinter ships with Python.
"""
import argparse
import csv
import json
import os
import queue
import random
import threading
import time
import tkinter as tk
from tkinter import filedialog, font as tkfont, messagebox, ttk

try:
    import serial
    import serial.tools.list_ports
except ImportError:  # demo mode still works
    serial = None

BAUD = 115200
TICKER = "ROBOCHALLENGE 2026"  # shown next to the SoBotz logo along the bottom of the big screen
HERE = os.path.dirname(os.path.abspath(__file__))


def load_image(name):
    """PNG next to this script (tools/make_logo.py makes them), or None if it is missing."""
    try:
        return tk.PhotoImage(file=os.path.join(HERE, name))
    except (tk.TclError, OSError):
        return None

# ---- palette ----------------------------------------------------------------------------------
BG = "#0e1014"
PANEL = "#161a21"
PANEL2 = "#1d222b"
LINE = "#2a303c"
TEXT = "#e7eaf0"
MUTED = "#8a93a6"
ACCENT = "#4da3ff"
GREEN = "#36d399"
AMBER = "#ffb020"
RED = "#ff5c6c"
BLUE = "#5b8def"
SEG_OFF = "#171b22"

STATE_COLOR = {"READY": GREEN, "RUNNING": AMBER, "STOPPED": RED, "PAUSED": BLUE, "GATE": MUTED, "OFFLINE": MUTED}


def fmt_time(ms: float) -> str:
    ms = max(0, int(ms))
    m, rem = divmod(ms, 60000)
    s, milli = divmod(rem, 1000)
    return f"{m}:{s:02d}.{milli:03d}"


# ---- device links -----------------------------------------------------------------------------
class SerialDevice:
    """USB serial link to the board. Lines from the board go to on_line() from a reader thread."""

    def __init__(self, on_line):
        self.on_line = on_line
        self.ser = None
        self._stop = threading.Event()
        self._out = queue.Queue()

    def open(self, port):
        ser = serial.Serial()
        ser.port = port
        ser.baudrate = BAUD
        ser.timeout = 0.05
        ser.dtr = False  # toggling DTR/RTS on a native-USB ESP32 can reset it
        ser.rts = False
        ser.open()
        self.ser = ser
        self._stop.clear()
        threading.Thread(target=self._read, daemon=True).start()
        threading.Thread(target=self._write, daemon=True).start()

    def _write(self):
        # One line at a time with a short gap: the board handles a line per loop and some commands
        # (settings saved to flash, sensor commands) take a while, so a burst could overrun it.
        while not self._stop.is_set():
            try:
                line = self._out.get(timeout=0.2)
            except queue.Empty:
                continue
            try:
                self.ser.write((line.strip() + "\n").encode())
                self.ser.flush()
            except Exception:
                pass
            time.sleep(0.03)

    def _read(self):
        buf = b""
        while not self._stop.is_set():
            try:
                data = self.ser.read(256)
            except Exception as e:  # unplugged
                self.on_line(json.dumps({"evt": "disconnected", "why": str(e)}))
                return
            if not data:
                continue
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.decode("utf-8", "replace").strip()
                if line:
                    self.on_line(line)

    def send(self, line):
        if self.ser and self.ser.is_open:
            self._out.put(line)

    def close(self):
        self._stop.set()
        if self.ser:
            try:
                self.ser.close()
            except Exception:
                pass
        self.ser = None


class SimDevice:
    """Pretends to be an end-gate board so the GUI can be tried without hardware."""

    def __init__(self, on_line):
        self.on_line = on_line
        self.state = "READY"
        self.t0 = 0.0
        self.frozen = 0.0
        self.auto_stop = None
        self.cfg = {"net": 1, "chan": 1, "peer": "auto", "sensor": "digital", "active": "high", "thresh": 150,
                    "sbaud": 9600, "sid": 0, "holdoff": 250, "minrun": 500, "single": 0, "melody": 1, "volume": 60,
                    "ledbr": 40, "txpwr": 8, "disp_pause": 1, "disp_pin": 0, "dispnow": 1, "fallback": 1, "trial": 600}
        self.trial_t0 = None
        self._stop = threading.Event()

    def open(self, _port=None):
        self._stop.clear()
        threading.Thread(target=self._run, daemon=True).start()

    def close(self):
        self._stop.set()

    def _us(self):
        if self.state == "RUNNING":
            return int((time.monotonic() - self.t0) * 1e6)
        return int(self.frozen * 1e6) if self.state in ("STOPPED", "PAUSED") else 0

    def _emit(self, obj):
        self.on_line(json.dumps(obj))

    def _status(self):
        t = time.monotonic()
        return {"evt": "status", "fw": "demo", "role": "end", "link": "espnow", "state": self.state,
                "us": self._us(), "vbat_mv": 3950 + int(30 * random.random()), "pct": 78,
                "dip": [0, 1, 1, 0],
                "peer": {"ok": 1, "vbat_mv": 4010, "synced": 1, "offset_us": 184220 + int(t) % 7,
                         "rtt_us": 2400 + int(200 * random.random()), "sync_err_us": 1200, "mac": "34:85:18:00:00:01",
                         "conflict": 0, "trig_rx": 3},
                "espnow": {"up": 1, "err": 0, "tx_ok": int(t * 5), "tx_fail": 0, "rx": int(t * 5), "rx_drop": 0,
                           "foreign": 0, "ch": 1, "mac": "34:85:18:00:00:02"},
                "sensor": {"mode": self.cfg["sensor"], "mm": int(200 + 150 * abs(((t * 37) % 400) / 200 - 1)),
                           "broken": 0, "timeouts": 0, "replies": int(t * 80), "echo": 1},
                "trial": self._trial(),
                "cfg": self.cfg}

    def _trial(self):
        n = self.cfg["trial"] * 1000
        if self.trial_t0 is None:
            return {"state": "idle", "left_ms": n, "len_ms": n}
        left = max(0, int(n - (time.monotonic() - self.trial_t0) * 1000))
        return {"state": "running" if left else "expired", "left_ms": left, "len_ms": n}

    def _run(self):
        last_tick = last_status = 0.0
        while not self._stop.is_set():
            now = time.monotonic()
            if self.auto_stop and now >= self.auto_stop and self.state == "RUNNING":
                self._do("STOP")
            if self.state == "RUNNING" and now - last_tick >= 0.1:
                last_tick = now
                self._emit({"evt": "tick", "us": self._us()})
            if now - last_status >= 1.0:
                last_status = now
                self._emit(self._status())
            time.sleep(0.02)

    def _do(self, cmd):
        now = time.monotonic()
        if cmd == "START" and self.state == "READY":
            self.t0 = now
            self.state = "RUNNING"
            self.auto_stop = now + random.uniform(4, 9)  # the "mouse" finishes by itself
            self._emit({"evt": "start", "synced": 1, "manual": 1, "us": 0})
        elif cmd == "STOP" and self.state == "RUNNING":
            self.frozen = now - self.t0
            self.state = "STOPPED"
            self.auto_stop = None
            self._emit({"evt": "stop", "us": int(self.frozen * 1e6)})
        elif cmd == "RESET":
            self.state = "READY"
            self.auto_stop = None
            self._emit({"evt": "reset"})
        elif cmd == "PAUSE" and self.state in ("RUNNING", "READY"):
            self.frozen = (now - self.t0) if self.state == "RUNNING" else 0
            self.state = "PAUSED"
            self._emit({"evt": "pause", "us": int(self.frozen * 1e6)})
        elif cmd == "RESUME" and self.state == "PAUSED":
            if self.frozen:
                self.t0 = now - self.frozen
                self.state = "RUNNING"
            else:
                self.state = "READY"
            self._emit({"evt": "resume", "us": int(self.frozen * 1e6)})

    def send(self, line):
        parts = line.split()
        if not parts:
            return
        cmd = parts[0].upper()
        if cmd in ("START", "STOP", "RESET", "PAUSE", "RESUME"):
            self._do(cmd)
            self.on_line("OK")
        elif cmd == "SET" and len(parts) >= 3:
            self.cfg[parts[1].lower()] = int(parts[2]) if parts[2].lstrip("-").isdigit() else parts[2].lower()
            self.on_line("OK")
        elif cmd == "STATUS":
            self._emit(self._status())
        elif cmd == "GET":
            self._emit({"evt": "cfg", "cfg": self.cfg})
        elif cmd == "TRIAL" and len(parts) > 1:
            self.trial_t0 = (self.trial_t0 or time.monotonic()) if parts[1].upper() == "START" else None
            self._emit(dict(evt="trial", **self._trial()))
            self.on_line("OK")
        elif cmd == "SENS":
            self.on_line("ERR the sensor did not answer (demo board has no sensor)")
        else:
            self.on_line("OK")


# ---- 7-segment readout --------------------------------------------------------------------------
SEGMENTS = {"0": "abcdef", "1": "bc", "2": "abdeg", "3": "abcdg", "4": "bcfg", "5": "acdfg", "6": "acdefg",
            "7": "abc", "8": "abcdefg", "9": "abcdfg", " ": ""}


class SevenSegDisplay:
    """Draws 'M:SS.mmm' in 7-segment digits on a canvas. Items are created once per resize."""

    LAYOUT = "d:dd.ddd"

    def __init__(self, canvas):
        self.c = canvas
        self.items = []  # per char: dict seg -> item id, or list of dot ids
        self.last = None

    @staticmethod
    def _hseg(x0, x1, y, t):
        return [x0, y, x0 + t / 2, y - t / 2, x1 - t / 2, y - t / 2, x1, y, x1 - t / 2, y + t / 2, x0 + t / 2, y + t / 2]

    @staticmethod
    def _vseg(x, y0, y1, t):
        return [x, y0, x + t / 2, y0 + t / 2, x + t / 2, y1 - t / 2, x, y1, x - t / 2, y1 - t / 2, x - t / 2, y0 + t / 2]

    def build(self, cx, cy, avail_w, max_h):
        """Lay the digits out centred on (cx, cy), as large as fits."""
        self.c.delete("seg")
        self.items = []
        self.last = None
        # width units in multiples of digit height H
        dw, colon_w, dot_w, gap = 0.56, 0.22, 0.2, 0.14
        widths = []
        for ch in self.LAYOUT:
            widths.append(dw if ch == "d" else (colon_w if ch == ":" else dot_w))
        total_units = sum(widths) + gap * (len(widths) - 1)
        H = min(max_h, avail_w / total_units)
        t = H * 0.13
        top = cy - H / 2
        x = cx - total_units * H / 2
        for ch, wu in zip(self.LAYOUT, widths):
            w = wu * H
            if ch == "d":
                g = t * 0.12
                y0, y1, ym = top + t / 2, top + H - t / 2, top + H / 2
                x0, x1 = x + t / 2, x + w - t / 2
                shapes = {
                    "a": self._hseg(x0 + g, x1 - g, y0, t),
                    "g": self._hseg(x0 + g, x1 - g, ym, t),
                    "d": self._hseg(x0 + g, x1 - g, y1, t),
                    "f": self._vseg(x0, y0 + g, ym - g, t),
                    "b": self._vseg(x1, y0 + g, ym - g, t),
                    "e": self._vseg(x0, ym + g, y1 - g, t),
                    "c": self._vseg(x1, ym + g, y1 - g, t),
                }
                self.items.append({k: self.c.create_polygon(v, fill=SEG_OFF, outline="", tags="seg") for k, v in shapes.items()})
            elif ch == ":":
                r = t * 0.55
                mx = x + w / 2
                self.items.append([self.c.create_oval(mx - r, top + H * 0.32 - r, mx + r, top + H * 0.32 + r, fill=SEG_OFF, outline="", tags="seg"),
                                   self.c.create_oval(mx - r, top + H * 0.68 - r, mx + r, top + H * 0.68 + r, fill=SEG_OFF, outline="", tags="seg")])
            else:
                r = t * 0.6
                mx = x + w / 2
                self.items.append([self.c.create_oval(mx - r, top + H - r * 1.6, mx + r, top + H + r * 0.4, fill=SEG_OFF, outline="", tags="seg")])
            x += w + gap * H
        return H

    def set(self, ms, color):
        text = fmt_time(ms)
        if (text, color) == self.last or not self.items:
            return
        self.last = (text, color)
        for ch, it in zip(text.ljust(len(self.LAYOUT)), self.items):
            if isinstance(it, list):
                for i in it:
                    self.c.itemconfigure(i, fill=color)
            else:
                on = SEGMENTS.get(ch, "")
                for seg, i in it.items():
                    self.c.itemconfigure(i, fill=color if seg in on else SEG_OFF)


class TimerWindow(tk.Toplevel):
    """The big screen. Drag it to the projector / second monitor and press F11."""

    def __init__(self, app):
        super().__init__(app.root)
        self.app = app
        self.title("Micromouse Timer - Display")
        self.configure(bg="#000000")
        self.geometry("1100x560")
        self.minsize(480, 280)
        self.c = tk.Canvas(self, bg="#000000", highlightthickness=0)
        self.c.pack(fill="both", expand=True)
        self.seg = SevenSegDisplay(self.c)
        self.logo_big = load_image("sobotz_logo_big.png")
        self.logo_small = self.logo_big.subsample(2) if self.logo_big else None
        self.H = 100
        self.f_status = tkfont.Font(family="Segoe UI Semibold", size=28)
        self.f_info = tkfont.Font(family="Segoe UI", size=16)
        self.c.bind("<Configure>", lambda e: self.relayout())
        self.bind("<F11>", lambda e: self.toggle_fullscreen())
        self.bind("<Double-Button-1>", lambda e: self.toggle_fullscreen())
        self.bind("<Escape>", lambda e: self.attributes("-fullscreen", False))
        self.protocol("WM_DELETE_WINDOW", self.withdraw)
        self.withdraw()  # opened from the main window's "Open display" button

    def toggle_fullscreen(self):
        self.attributes("-fullscreen", not self.attributes("-fullscreen"))

    def relayout(self):
        w, h = self.c.winfo_width(), self.c.winfo_height()
        if w < 50 or h < 50:
            return
        self.H = self.seg.build(w / 2, h * 0.5, w * 0.94, h * 0.55)
        self.f_status.configure(size=-max(14, int(h * 0.085)))
        self.f_info.configure(size=-max(10, int(h * 0.04)))
        self.c.delete("txt")
        self.c.create_text(w / 2, h * 0.1, text="", fill=GREEN, font=self.f_status, tags=("txt", "status"))
        self.c.create_text(w * 0.97, h * 0.05, text="", fill=TEXT, font=self.f_info, anchor="ne", tags=("txt", "trial"))
        # bottom, centred: [SoBotz logo]  X  ROBOCHALLENGE 2026
        logo = self.logo_big if w >= 1300 else self.logo_small
        gap = max(14, int(w * 0.025))
        y = h - max(10, int(h * 0.02)) - (logo.height() if logo else self.f_info.metrics("linespace")) / 2
        parts = ([("img", logo.width())] if logo else []) + [("txt", "X"), ("txt", TICKER)]
        widths = [p[1] if p[0] == "img" else self.f_info.measure(p[1]) for p in parts]
        x = (w - sum(widths) - gap * (len(parts) - 1)) / 2
        for (kind, val), pw in zip(parts, widths):
            if kind == "img":
                self.c.create_image(x, y, image=logo, anchor="w", tags="txt")
            else:
                self.c.create_text(x, y, text=val, anchor="w", font=self.f_info, tags="txt",
                                   fill=MUTED if val == "X" else TEXT)
            x += pw + gap

    def refresh(self, state, ms, trial_text="", trial_color=TEXT):
        self.c.itemconfigure("trial", text=trial_text, fill=trial_color)
        color = STATE_COLOR.get(state, MUTED)
        digit_color = {"READY": "#1f8f63", "RUNNING": AMBER, "STOPPED": GREEN, "PAUSED": BLUE}.get(state, "#444b5a")
        self.seg.set(ms, digit_color)
        self.c.itemconfigure("status", text={"GATE": "NO TIMER DATA"}.get(state, state), fill=color)


# ---- main application ------------------------------------------------------------------------------
CFG_FIELDS = [
    # key, label, kind, options
    ("sensor", "Sensor mode", "choice", ["digital", "serial"]),
    ("active", "Digital active level", "choice", ["high", "low"]),
    ("thresh", "Serial trigger distance (mm)", "int", (10, 4000)),
    ("holdoff", "Trigger hold-off (ms)", "int", (0, 10000)),
    ("minrun", "Minimum run time (ms)", "int", (0, 10000)),
    ("trial", "Trial countdown (s, micromouse 600)", "int", (10, 3600)),
    ("single", "Single gate (this board starts and stops)", "bool", None),
    ("net", "Network id", "int", (0, 255)),
    ("chan", "WiFi channel (both gates equal)", "int", (1, 13)),
    ("peer", "Wireless peer MAC (auto = first heard)", "text", None),
    ("sbaud", "Sensor serial baud", "int", (1200, 921600)),
    ("sid", "Sensor serial id", "int", (0, 255)),
    ("txpwr", "WiFi TX power (dBm, 2-20, SuperMini: 8)", "int", (2, 20)),
    ("melody", "Melody (0-3)", "int", (0, 3)),
    ("volume", "Buzzer volume (0-100)", "int", (0, 100)),
    ("ledbr", "LED brightness (1-255)", "int", (1, 255)),
    ("disp_pause", "Display understands PAUSE / TRIAL (new display)", "bool", None),
    ("dispnow", "Send display state over ESP-NOW", "bool", None),
    ("disp_pin", "Display UART pins (0 both, 1 GPIO21, 2 GPIO20)", "int", (0, 2)),
    ("fallback", "Wired mode: ESP-NOW fallback", "bool", None),
]


class App:
    def __init__(self, root, demo):
        self.root = root
        self.demo = demo
        self.q = queue.Queue()
        self.last_trig = {}
        self.trial = None  # {"state", "left_ms"} plus "at": perf_counter() when left_ms was valid
        self.sens_wait = 0
        self.dev = None
        self.state = "OFFLINE"
        self.role = "end"
        self.anchor = 0.0
        self.frozen_ms = 0.0
        self.runs = []  # ms
        self.cfg = {}
        self.status = {}
        self.cfg_vars = {}

        root.title("Micromouse Timer")
        root.geometry("1180x760")
        root.minsize(980, 640)
        root.configure(bg=BG)
        self._style()
        self._build()
        self.timer_win = TimerWindow(self)
        self.refresh_ports()
        root.protocol("WM_DELETE_WINDOW", self.on_close)
        root.after(20, self.tick)
        if demo:
            self.connect()

    # ---- styling -------------------------------------------------------------------------------
    def _style(self):
        s = ttk.Style()
        s.theme_use("clam")
        s.configure(".", background=BG, foreground=TEXT, fieldbackground=PANEL2, bordercolor=LINE,
                    lightcolor=LINE, darkcolor=LINE, font=("Segoe UI", 10))
        s.configure("Card.TFrame", background=PANEL)
        s.configure("Card.TLabel", background=PANEL, foreground=TEXT)
        s.configure("Muted.TLabel", background=PANEL, foreground=MUTED, font=("Segoe UI", 9))
        s.configure("Big.TLabel", background=PANEL, foreground=TEXT, font=("Segoe UI Semibold", 15))
        s.configure("TButton", background=PANEL2, foreground=TEXT, padding=(12, 7), borderwidth=0)
        s.map("TButton", background=[("active", LINE), ("disabled", PANEL)], foreground=[("disabled", MUTED)])
        s.configure("Accent.TButton", background=ACCENT, foreground="#05121f", font=("Segoe UI Semibold", 10))
        s.map("Accent.TButton", background=[("active", "#7bbcff"), ("disabled", PANEL)])
        s.configure("Danger.TButton", background="#3a1d24", foreground=RED)
        s.map("Danger.TButton", background=[("active", "#56272f")])
        s.configure("TNotebook", background=BG, borderwidth=0)
        s.configure("TNotebook.Tab", background=BG, foreground=MUTED, padding=(14, 8), borderwidth=0)
        s.map("TNotebook.Tab", foreground=[("selected", TEXT)], background=[("selected", PANEL)])
        s.configure("Treeview", background=PANEL, fieldbackground=PANEL, foreground=TEXT, rowheight=26, borderwidth=0)
        s.configure("Treeview.Heading", background=PANEL2, foreground=MUTED, borderwidth=0)
        s.map("Treeview", background=[("selected", LINE)])
        s.configure("TCheckbutton", background=PANEL, foreground=TEXT)
        s.configure("TCombobox", arrowcolor=TEXT, foreground=TEXT, fieldbackground=PANEL2, background=PANEL2)
        s.map("TCombobox", fieldbackground=[("readonly", PANEL2)], foreground=[("readonly", TEXT)],
              selectbackground=[("readonly", PANEL2)], selectforeground=[("readonly", TEXT)])
        self.root.option_add("*TCombobox*Listbox.background", PANEL2)
        self.root.option_add("*TCombobox*Listbox.foreground", TEXT)
        for name, col in (("G", GREEN), ("A", AMBER), ("R", RED)):
            s.configure(f"{name}.Horizontal.TProgressbar", background=col, troughcolor=PANEL2, borderwidth=0)

    # ---- layout --------------------------------------------------------------------------------
    def _build(self):
        r = self.root
        top = ttk.Frame(r)
        top.pack(fill="x", padx=16, pady=(14, 8))
        self.logo = load_image("sobotz_logo.png")
        if self.logo:
            ttk.Label(top, image=self.logo).pack(side="left", padx=(0, 12))
        ttk.Label(top, text="Micromouse Timer", font=("Segoe UI Semibold", 17)).pack(side="left")
        self.conn_btn = ttk.Button(top, text="Connect", style="Accent.TButton", command=self.toggle_connect)
        self.conn_btn.pack(side="right")
        ttk.Button(top, text="Open display", command=self.show_display).pack(side="right", padx=8)
        ttk.Button(top, text="Refresh", command=self.refresh_ports).pack(side="right")
        self.port_var = tk.StringVar()
        self.port_box = ttk.Combobox(top, textvariable=self.port_var, width=34, state="readonly")
        self.port_box.pack(side="right", padx=8)

        body = ttk.Frame(r)
        body.pack(fill="both", expand=True, padx=16, pady=(0, 14))
        body.columnconfigure(0, weight=3, uniform="c")
        body.columnconfigure(1, weight=2, uniform="c")
        body.rowconfigure(0, weight=1)

        left = ttk.Frame(body)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, 10))
        right = ttk.Frame(body)
        right.grid(row=0, column=1, sticky="nsew")

        # timer card
        card = ttk.Frame(left, style="Card.TFrame")
        card.pack(fill="x")
        self.state_lbl = tk.Label(card, text="OFFLINE", bg=PANEL, fg=MUTED, font=("Segoe UI Semibold", 13), anchor="w")
        self.state_lbl.pack(fill="x", padx=18, pady=(14, 0))
        self.canvas = tk.Canvas(card, bg=PANEL, height=170, highlightthickness=0)
        self.canvas.pack(fill="x", padx=10)
        self.seg = SevenSegDisplay(self.canvas)
        self.canvas.bind("<Configure>", lambda e: self.seg.build(e.width / 2, e.height / 2, e.width * 0.96, e.height - 28))
        btns = ttk.Frame(card, style="Card.TFrame")
        btns.pack(fill="x", padx=18, pady=(0, 16))
        self.btn_reset = ttk.Button(btns, text="Reset", command=lambda: self.send("RESET"))
        self.btn_start = ttk.Button(btns, text="Start", style="Accent.TButton", command=lambda: self.send("START"))
        self.btn_stop = ttk.Button(btns, text="Stop", style="Danger.TButton", command=lambda: self.send("STOP"))
        self.btn_pause = ttk.Button(btns, text="Pause", command=self.toggle_pause)
        for b in (self.btn_reset, self.btn_start, self.btn_stop, self.btn_pause):
            b.pack(side="left", padx=(0, 8))
        trow = ttk.Frame(card, style="Card.TFrame")
        trow.pack(fill="x", padx=18, pady=(0, 14))
        ttk.Label(trow, text="TRIAL", style="Muted.TLabel").pack(side="left")
        self.trial_lbl = tk.Label(trow, text="--:--", bg=PANEL, fg=MUTED, font=("Consolas", 16, "bold"))
        self.trial_lbl.pack(side="left", padx=(8, 14))
        ttk.Button(trow, text="Start trial", command=lambda: self.send("TRIAL START")).pack(side="left", padx=(0, 8))
        ttk.Button(trow, text="Reset trial", command=lambda: self.send("TRIAL RESET")).pack(side="left")

        # status cards
        grid = ttk.Frame(left)
        grid.pack(fill="x", pady=10)
        for i in range(2):
            grid.columnconfigure(i, weight=1, uniform="g")
        self.card_vals = {}
        for i, (key, title) in enumerate([("batt", "This board"), ("peer", "Other gate"), ("link", "Link"), ("sensor", "Sensor")]):
            f = ttk.Frame(grid, style="Card.TFrame")
            f.grid(row=i // 2, column=i % 2, sticky="nsew", padx=(0 if i % 2 == 0 else 5, 5 if i % 2 == 0 else 0), pady=(0 if i < 2 else 10, 0))
            ttk.Label(f, text=title.upper(), style="Muted.TLabel").pack(anchor="w", padx=14, pady=(10, 0))
            v = ttk.Label(f, text="-", style="Big.TLabel")
            v.pack(anchor="w", padx=14)
            sub = ttk.Label(f, text="", style="Muted.TLabel")
            sub.pack(anchor="w", padx=14, pady=(0, 4))
            bar = None
            if key in ("batt", "peer"):
                bar = ttk.Progressbar(f, maximum=100, style="G.Horizontal.TProgressbar")
                bar.pack(fill="x", padx=14, pady=(0, 12))
            else:
                ttk.Frame(f, style="Card.TFrame", height=8).pack()
            self.card_vals[key] = (v, sub, bar)

        # right: tabs
        nb = ttk.Notebook(right)
        nb.pack(fill="both", expand=True)
        self._tab_runs(nb)
        self._tab_settings(nb)
        self._tab_sensor(nb)
        self._tab_console(nb)

    def _tab_runs(self, nb):
        f = ttk.Frame(nb, style="Card.TFrame")
        nb.add(f, text="Runs")
        cols = ("n", "time")
        self.tree = ttk.Treeview(f, columns=cols, show="headings", selectmode="browse")
        for c, t, w in (("n", "#", 60), ("time", "Time", 160)):
            self.tree.heading(c, text=t)
            self.tree.column(c, width=w, anchor="center")
        self.tree.pack(fill="both", expand=True, padx=10, pady=(10, 6))
        row = ttk.Frame(f, style="Card.TFrame")
        row.pack(fill="x", padx=10, pady=(0, 10))
        ttk.Button(row, text="Export CSV", command=self.export_csv).pack(side="left")
        ttk.Button(row, text="Clear list", command=self.clear_runs).pack(side="left", padx=8)

    def _tab_settings(self, nb):
        f = ttk.Frame(nb, style="Card.TFrame")
        nb.add(f, text="Settings")
        inner = ttk.Frame(f, style="Card.TFrame")
        inner.pack(fill="both", expand=True, padx=14, pady=12)
        for i, (key, label, kind, opt) in enumerate(CFG_FIELDS):
            ttk.Label(inner, text=label, style="Card.TLabel").grid(row=i, column=0, sticky="w", pady=3)
            if kind == "choice":
                var = tk.StringVar()
                w = ttk.Combobox(inner, textvariable=var, values=opt, width=9, state="readonly")
            elif kind == "bool":
                var = tk.IntVar()
                w = ttk.Checkbutton(inner, variable=var)
            elif kind == "text":
                var = tk.StringVar()
                w = ttk.Entry(inner, textvariable=var, width=18)
            else:
                var = tk.StringVar()
                w = ttk.Spinbox(inner, textvariable=var, from_=opt[0], to=opt[1], width=9)
            w.grid(row=i, column=1, sticky="e", pady=3)
            self.cfg_vars[key] = (var, kind)
        inner.columnconfigure(0, weight=1)
        row = ttk.Frame(f, style="Card.TFrame")
        row.pack(fill="x", padx=14, pady=(0, 6))
        ttk.Button(row, text="Apply", style="Accent.TButton", command=self.apply_cfg).pack(side="left")
        ttk.Button(row, text="Reload", command=lambda: self.send("GET")).pack(side="left", padx=8)
        snd = ttk.Frame(f, style="Card.TFrame")
        snd.pack(fill="x", padx=14, pady=(0, 12))
        ttk.Label(snd, text="Test sounds", style="Muted.TLabel").pack(anchor="w")
        for name in ("START", "STOP", "PAUSE", "BATT"):
            ttk.Button(snd, text=name.title(), command=lambda n=name: self.send("PLAY " + n)).pack(side="left", padx=(0, 6), pady=4)

    def _tab_sensor(self, nb):
        f = ttk.Frame(nb, style="Card.TFrame")
        nb.add(f, text="Sensor")
        pad = dict(padx=14)

        def step(title, text):
            ttk.Label(f, text=title, style="Card.TLabel").pack(anchor="w", pady=(12, 0), **pad)
            ttk.Label(f, text=text, style="Muted.TLabel", wraplength=380, justify="left").pack(anchor="w", **pad)

        step("1  Put the sensor in setup mode",
             "Press Catch sensor, then unplug the sensor and plug it back in within 20 s. The board holds SIG low "
             "while it powers up, which puts it in setup (serial) mode until it restarts.")
        row = ttk.Frame(f, style="Card.TFrame")
        row.pack(fill="x", pady=(6, 0), **pad)
        ttk.Button(row, text="Catch sensor", command=lambda: self.send("SENS CATCH 20")).pack(side="left")
        ttk.Button(row, text="Read sensor settings", command=lambda: self.send("SENS INFO")).pack(side="left", padx=6)

        step("2  Settings",
             "The gate triggers while something is between From and To (distance from the sensor). "
             "Sampling time: lower is more exact, 10 ms is the lowest the sensor guarantees.")
        g = ttk.Frame(f, style="Card.TFrame")
        g.pack(fill="x", pady=(6, 0), **pad)
        self.win_vars = {}
        for i, (k, label, default) in enumerate((("ms", "Sampling time (ms, 5-50)", "10"), ("lo", "From (mm)", "20"), ("hi", "To (mm)", "150"))):
            ttk.Label(g, text=label, style="Card.TLabel").grid(row=i, column=0, sticky="w", pady=3)
            v = tk.StringVar(value=default)
            ttk.Spinbox(g, textvariable=v, from_=0, to=4000, width=8).grid(row=i, column=1, sticky="e")
            self.win_vars[k] = v
        g.columnconfigure(0, weight=1)
        row = ttk.Frame(f, style="Card.TFrame")
        row.pack(fill="x", pady=8, **pad)
        ttk.Button(row, text="Save to sensor (digital mode)", style="Accent.TButton", command=self.sensor_setup).pack(side="left")

        step("3  Check", "The sensor restarts in digital mode. Put a hand in the gate: this should change.")
        self.dist_lbl = ttk.Label(f, text="-", style="Big.TLabel")
        self.dist_lbl.pack(anchor="w", **pad)
        self.sens_lbl = ttk.Label(f, text="", style="Card.TLabel", wraplength=380, justify="left")
        self.sens_lbl.pack(anchor="w", pady=(6, 12), **pad)

    def _tab_console(self, nb):
        f = ttk.Frame(nb, style="Card.TFrame")
        nb.add(f, text="Console")
        self.log = tk.Text(f, bg=PANEL, fg=MUTED, insertbackground=TEXT, relief="flat", wrap="word",
                           font=("Consolas", 9), state="disabled", height=10)
        self.log.pack(fill="both", expand=True, padx=10, pady=(10, 4))
        self.cmd_var = tk.StringVar()
        e = ttk.Entry(f, textvariable=self.cmd_var)
        e.pack(fill="x", padx=10, pady=(0, 10))
        e.bind("<Return>", lambda ev: (self.send(self.cmd_var.get()), self.cmd_var.set("")))

    # ---- connection ----------------------------------------------------------------------------
    def refresh_ports(self):
        ports = []
        if serial:
            for p in serial.tools.list_ports.comports():
                tag = " (ESP32)" if p.vid == 0x303A else ""
                ports.append((f"{p.device} - {p.description}{tag}", p.device, p.vid == 0x303A))
        if self.demo:
            ports.insert(0, ("Demo board (simulated)", "demo", False))
        self.ports = {label: dev for label, dev, _ in ports}
        self.port_box["values"] = list(self.ports)
        # --demo always starts on the simulated board, never on a real one that happens to be plugged in
        pick = ports[0][0] if self.demo else (next((l for l, _, esp in ports if esp), None) or (ports[0][0] if ports else ""))
        if not self.port_var.get() or self.port_var.get() not in self.ports:
            self.port_var.set(pick)

    def toggle_connect(self):
        if self.dev:
            self.disconnect()
        else:
            self.connect()

    def connect(self):
        label = self.port_var.get()
        if not label:
            messagebox.showinfo("No port", "No serial port selected.")
            return
        dev_name = self.ports.get(label)
        try:
            if dev_name == "demo":
                self.dev = SimDevice(self.q.put)
                self.dev.open()
            else:
                self.dev = SerialDevice(self.q.put)
                self.dev.open(dev_name)
        except Exception as e:
            self.dev = None
            messagebox.showerror("Cannot open port", str(e))
            return
        self.conn_btn.configure(text="Disconnect")
        self.state = "READY"
        self.send("STATUS")
        self.send("GET")

    def disconnect(self):
        if self.dev:
            self.dev.close()
        self.dev = None
        self.conn_btn.configure(text="Connect")
        self.state = "OFFLINE"
        self.frozen_ms = 0

    def send(self, line):
        if not line.strip():
            return
        if line.strip().upper().startswith("SENS"):
            self.sens_wait += 1
            if hasattr(self, "sens_lbl"):
                self.sens_lbl.configure(text="> " + line.strip() + " ...", foreground=MUTED)
        self.log_line("> " + line, "tx")
        if self.dev:
            try:
                self.dev.send(line)
            except Exception as e:
                self.log_line(f"send failed: {e}")

    def toggle_pause(self):
        self.send("RESUME" if self.state == "PAUSED" else "PAUSE")

    def show_display(self):
        self.timer_win.deiconify()
        self.timer_win.lift()
        self.timer_win.after(50, self.timer_win.relayout)

    # ---- incoming data -------------------------------------------------------------------------
    def log_line(self, text, kind="rx"):
        self.log.configure(state="normal")
        self.log.insert("end", text + "\n")
        if int(self.log.index("end-1c").split(".")[0]) > 400:
            self.log.delete("1.0", "50.0")
        self.log.see("end")
        self.log.configure(state="disabled")

    def set_running_anchor(self, us):
        self.anchor = time.perf_counter() - us / 1e6

    def handle(self, line):
        try:
            m = json.loads(line)
        except ValueError:
            self.log_line(line)
            if self.sens_wait and (line.startswith("OK") or line.startswith("ERR")):
                self.sens_lbl.configure(text=line, foreground=GREEN if line.startswith("OK") else RED)
                if not line.startswith("OK unplug"):  # CATCH sends a second line when it is done
                    self.sens_wait -= 1
            return
        evt = m.get("evt")
        if evt != "tick" and evt != "status":
            self.log_line(line)
        if evt == "tick":
            us = m["us"]
            if self.state != "RUNNING":
                self.state = "RUNNING"
            if abs((time.perf_counter() - self.anchor) * 1e6 - us) > 25000:
                self.set_running_anchor(us)
        elif evt == "start":
            self.state = "RUNNING"
            self.set_running_anchor(m.get("us", 0))
            if not m.get("synced", 1):
                self.log_line("note: the wireless clock could not be synced for this start, start time is approximate")
        elif evt == "trig":
            # Link self-test: one button wired to both gates gives a local trigger and the start gate's
            # (over the wire and / or the radio) at the same instant; the difference is the link error.
            src, t = m.get("src"), m.get("t_us", 0)
            now = time.monotonic()
            self.last_trig = {k: v for k, v in self.last_trig.items() if now - v[1] < 2}
            self.last_trig[src] = (t, now)
            local = self.last_trig.get("local")
            if local:
                for k in ("wire", "radio", "remote"):
                    if k in self.last_trig and abs(self.last_trig[k][0] - local[0]) < 2_000_000:
                        d = (local[0] - self.last_trig[k][0]) / 1000
                        self.log_line(f"local - {k} trigger = {d:+.3f} ms" + ("" if m.get("synced", 1) else "  (not synced)"))
                        del self.last_trig[k]
        elif evt == "trial":
            self.set_trial(m)
        elif evt == "start_adj":
            self.set_running_anchor(m.get("us", 0))
            if m.get("why") != "wire":  # "wire": the exact wired timestamp replaced the radio copy, routine
                self.log_line("note: an earlier start trigger arrived late, start time corrected")
        elif evt == "stop":
            self.state = "STOPPED"
            self.frozen_ms = m["us"] / 1000
            self.runs.append(self.frozen_ms)
            self.refresh_runs()
        elif evt == "reset":
            self.state = "READY"
            self.frozen_ms = 0
        elif evt == "pause":
            self.state = "PAUSED"
            self.frozen_ms = m["us"] / 1000
        elif evt == "resume":
            if m["us"] > 0:
                self.state = "RUNNING"
                self.set_running_anchor(m["us"])
            else:
                self.state = "READY"
        elif evt == "status":
            self.on_status(m)
        elif evt == "sensinfo":
            self.sens_wait = max(0, self.sens_wait - 1)
            mode = {0: "serial", 1: "digital", 2: "pwm"}.get(m.get("r80"), "?")
            self.sens_lbl.configure(foreground=TEXT, text=(
                f"IO mode {mode}, sampling {m.get('rB0')} ms, distance {m.get('r01')} mm, "
                f"window {m.get('rBC')}-{m.get('rBD')} mm (detection mode {m.get('rBA')}), "
                f"signal {m.get('r02')}, ambient {m.get('r03')}"))
        elif evt == "cfg":
            self.set_cfg(m["cfg"])
        elif evt == "disconnected":
            self.disconnect()
            messagebox.showwarning("Disconnected", "The board was unplugged.")

    def set_trial(self, t):
        if t:
            self.trial = dict(t, at=time.perf_counter())

    def trial_view(self):
        """Text and colour of the trial countdown, counted down locally between updates."""
        t = self.trial
        if not t or not self.dev:
            return "", MUTED
        left = t["left_ms"]
        if t["state"] == "running":
            left = max(0, left - (time.perf_counter() - t["at"]) * 1000)
        sec = int((left + 999) // 1000)
        text = f"{sec // 60}:{sec % 60:02d}"
        if t["state"] == "idle":
            return text, MUTED
        if left <= 0:
            return ("TIME UP" if int(time.perf_counter() * 2.5) % 2 else ""), RED
        return text, AMBER if left <= 60000 else TEXT

    def on_status(self, m):
        self.status = m
        self.set_trial(m.get("trial"))
        self.role = m.get("role", "end")
        st = m.get("state", "READY")
        if st == "GATE":
            self.state = "GATE"
        elif st != self.state:  # (re)connected mid-run, or something else changed it
            self.state = st
            if st == "RUNNING":
                self.set_running_anchor(m["us"])
            else:
                self.frozen_ms = m["us"] / 1000
        if not self.cfg or m.get("cfg") != self.cfg:
            self.set_cfg(m.get("cfg", {}))
        self.update_cards(m)

    def update_cards(self, m):
        def set_bar(key, mv, pct=None):
            v, sub, bar = self.card_vals[key]
            if not mv:
                v.configure(text="-")
                sub.configure(text="not connected")
                if bar:
                    bar["value"] = 0
                return
            pct = pct if pct is not None else self.mv_to_pct(mv)
            v.configure(text=f"{mv / 1000:.2f} V  -  {pct}%")
            sub.configure(text="battery")
            bar["value"] = pct
            bar.configure(style=("G" if pct > 60 else "A" if pct > 30 else "R") + ".Horizontal.TProgressbar")

        set_bar("batt", m.get("vbat_mv", 0), m.get("pct"))
        p = m.get("peer", {})
        set_bar("peer", p.get("vbat_mv", 0))
        v, sub, _ = self.card_vals["link"]
        hub = self.is_hub(m)
        role = ("START gate" if m.get("role") == "start" else "END gate") + (" (hub)" if hub else " (remote)")
        v.configure(text=m.get("link", "-").upper())
        if m.get("link") in ("espnow", "wired+espnow"):
            e = m.get("espnow", {})
            diag = (f"tx {e.get('tx_ok', 0)} ok / {e.get('tx_fail', 0)} fail  -  rx {e.get('rx', 0)} (+{e.get('rx_drop', 0)} dropped)"
                    f"  -  ch {e.get('ch', 0)}  -  {e.get('mac', '')}") if e else ""
            if e and not e.get("up", 1):
                head = f"ESP-NOW failed to start (error {e.get('err')})"
            elif p.get("conflict"):
                head = f"{role}  -  ANOTHER {'HUB' if hub else 'REMOTE GATE'} ON THIS NET ID (set DIP4 the same on both gates)"
            elif p.get("ok"):
                sync = (f"synced +-{p.get('sync_err_us', 0) / 1000:.1f} ms" if p.get('synced') else "syncing") \
                    if hub else "linked"
                head = f"{role}  -  {sync}  -  peer {p.get('mac', '?')}"
            else:
                head = f"{role}  -  no peer heard"
            if not hub:
                diag += f"  -  triggers sent {p.get('trig_tx', 0)}, acked {p.get('trig_ack', 0)}, lost {p.get('trig_lost', 0)}"
            head = self.wire_text(p) + head
            sub.configure(text=head + chr(10) + diag)
        else:
            sub.configure(text=self.wire_text(p) + role)
        if p.get("role_clash"):
            both = "START" if m.get("role") == "start" else "END"
            sub.configure(text=sub.cget("text") + f"{chr(10)}BOTH GATES ARE {both} GATES: check DIP1")
        if m.get("reset", "").split(" ")[0] in ("crash", "brownout", "watchdog", "interrupt", "task"):
            sub.configure(text=sub.cget("text") + f"{chr(10)}LAST RESET: {m['reset']}")
        s = m.get("sensor", {})
        v, sub, _ = self.card_vals["sensor"]
        if s.get("mode") == "serial":
            mm = s.get("mm", -1)
            v.configure(text=f"{mm} mm" if mm >= 0 else "no target")
            if not s.get("echo", 1):
                hint = "no echo: TX not reaching SIG"
            elif not s.get("replies", 1):
                hint = "no replies: PROBE / serial mode?"
            else:
                hint = f"{s.get('replies', 0)} replies"
            sub.configure(text=f"serial  -  {hint}  -  {s.get('timeouts', 0)} timeouts")
            self.dist_lbl.configure(text=f"{mm} mm" if mm >= 0 else "no target")
        else:
            v.configure(text="BLOCKED" if s.get("broken") else "clear")
            sub.configure(text="digital output")
            self.dist_lbl.configure(text="BLOCKED" if s.get("broken") else "clear",
                                    foreground=AMBER if s.get("broken") else GREEN)

    @staticmethod
    def is_hub(m):
        """The board owns the timer (older firmware without "hub": the end gate)."""
        return bool(m.get("hub", m.get("role") != "start"))

    @staticmethod
    def wire_text(p):
        """One line about the wire, for the link card ('' when the wire is not in use)."""
        w = p.get("wire") or {}
        if not w.get("on"):
            return ""
        if w.get("ok"):
            txt = "WIRE OK" + ("  (crossed cable)" if w.get("crossed") else "")
        else:
            txt = "WIRE: no signal from the other gate" + ("  -  using ESP-NOW" if (p.get("radio") or {}).get("ok") else "")
        return txt + chr(10)

    @staticmethod
    def mv_to_pct(mv):
        pts = [(3270, 0), (3700, 10), (3750, 25), (3800, 40), (3850, 55), (3950, 70), (4020, 80), (4110, 90), (4200, 100)]
        if mv <= pts[0][0]:
            return 0
        for (a, pa), (b, pb) in zip(pts, pts[1:]):
            if mv <= b:
                return round(pa + (mv - a) / (b - a) * (pb - pa))
        return 100

    # ---- settings -------------------------------------------------------------------------------
    def set_cfg(self, cfg):
        self.cfg = dict(cfg)
        for key, (var, kind) in self.cfg_vars.items():
            if key in cfg:
                var.set(int(cfg[key]) if kind == "bool" else cfg[key])

    def apply_cfg(self):
        for key, (var, kind) in self.cfg_vars.items():
            val = str(var.get())
            if str(self.cfg.get(key)) != val:
                self.send(f"SET {key} {val}")
        self.send("GET")

    def sensor_setup(self):
        try:
            ms, lo, hi = (int(self.win_vars[k].get()) for k in ("ms", "lo", "hi"))
        except ValueError:
            return
        self.send(f"SENS APPLY {ms} {lo} {hi}")

    # ---- runs -----------------------------------------------------------------------------------
    def refresh_runs(self):
        self.tree.delete(*self.tree.get_children())
        for i, ms in enumerate(self.runs, 1):
            self.tree.insert("", 0, values=(i, fmt_time(ms)))

    def clear_runs(self):
        self.runs.clear()
        self.refresh_runs()

    def export_csv(self):
        if not self.runs:
            return
        path = filedialog.asksaveasfilename(defaultextension=".csv", filetypes=[("CSV", "*.csv")], initialfile="runs.csv")
        if path:
            with open(path, "w", newline="") as f:
                w = csv.writer(f)
                w.writerow(["run", "time_ms", "time"])
                for i, ms in enumerate(self.runs, 1):
                    w.writerow([i, round(ms, 3), fmt_time(ms)])

    # ---- frame loop -----------------------------------------------------------------------------
    def elapsed_ms(self):
        if self.state == "RUNNING":
            return (time.perf_counter() - self.anchor) * 1000
        return self.frozen_ms if self.state in ("STOPPED", "PAUSED") else 0

    def tick(self):
        try:
            while True:
                self.handle(self.q.get_nowait())
        except queue.Empty:
            pass
        ms = self.elapsed_ms()
        st = self.state
        color = {"READY": "#1f8f63", "RUNNING": AMBER, "STOPPED": GREEN, "PAUSED": BLUE}.get(st, "#444b5a")
        self.seg.set(ms, color)
        relay = self.status.get("relay") and not self.is_hub(self.status)
        text = {"GATE": "REMOTE GATE - no timer data from the hub (needs ESP-NOW)"}.get(st, st)
        if relay:
            text += "   (via the remote gate)"
        self.state_lbl.configure(text=text, fg=STATE_COLOR.get(st, MUTED))
        connected = self.dev is not None and st != "GATE"
        self.btn_start.configure(state="normal" if connected and st == "READY" else "disabled")
        self.btn_stop.configure(state="normal" if connected and st == "RUNNING" else "disabled")
        self.btn_reset.configure(state="normal" if connected else "disabled")
        self.btn_pause.configure(text="Resume" if st == "PAUSED" else "Pause",
                                 state="normal" if connected and st in ("RUNNING", "READY", "PAUSED") else "disabled")
        ttext, tcolor = self.trial_view()
        self.trial_lbl.configure(text=ttext or ("0:00" if self.trial else "--:--"), fg=tcolor)
        if self.timer_win.winfo_viewable():
            idle = not self.trial or self.trial["state"] == "idle"
            self.timer_win.refresh(st, ms, "" if idle else ttext, tcolor)
        self.root.after(25, self.tick)

    def on_close(self):
        self.disconnect()
        self.root.destroy()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--demo", action="store_true", help="simulated board, no hardware needed")
    args = ap.parse_args()
    if serial is None and not args.demo:
        print("pyserial is missing: pip install pyserial   (or run with --demo)")
        return
    root = tk.Tk()
    App(root, args.demo)
    root.mainloop()


if __name__ == "__main__":
    main()

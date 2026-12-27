"""Performs a live demo of Desk with the real mouse and keyboard, for screen recording.

    python scripts/demo_director.py --stage                   open a blank Desk, so the recorder can be pointed at it
    python scripts/demo_director.py --countdown 3             perform in that window (or in a new one)
    python scripts/demo_director.py --reset --countdown 3     close the last take's window and start fresh

The notes are typed at a person's pace. With --dictate, Desk listens to the recordings in scripts/demo_voice instead, or to
your own: --dictate FOLDER, with the same file names and a second of silence between sentences.

To fit a voiceover that already exists, --cues FILE says when each step starts: {"focus": 25.2, "keep 2": 32.4, ...} in
seconds from the start, with the names used in Show.perform. "notes" in it replaces what is typed. A step whose time has
passed starts at once.

Stop it at any time with Esc, or by moving the mouse. Nothing is faked: the model from .env writes every card
while you watch, so titles and layout differ a little between takes. Desk's --inspect file says where each
control is and when an evolution has landed. Windows only, standard library only.
"""
import argparse
import ctypes
import json
import math
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DESK = ROOT / "build/examples/desk/desk.exe"
SHEET = Path(__file__).resolve().parent / "demo_beats.md"
STAGE = Path(tempfile.gettempdir()) / "molt-director"  # this script's own notes, never the user's

VOICE = Path(__file__).resolve().parent / "demo_voice"  # one recording for each beat, played in this order

# What is typed, or said, the way Desk writes it down.
BEATS = {
    "1-expenses": "Uber $28\nCoffee $14.50\nFlight Wi-Fi $19\nSushi $64\n",
    "2-focus": "Deep work 25 min\n",
    "3-rate": "Client rate $120/hr\n",
    "4-gym": "Bench press 80kg 3x8\nPull ups 3x10\nRest 90 sec\n",
}

# ---- Win32 ---------------------------------------------------------------------------------------------

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
winmm = ctypes.WinDLL("winmm")

MOUSE_MOVE, MOUSE_DOWN, MOUSE_UP, MOUSE_VIRTUAL, MOUSE_ABSOLUTE = 0x1, 0x2, 0x4, 0x4000, 0x8000
KEY_UP, KEY_UNICODE = 0x2, 0x4
VK_RETURN, VK_CONTROL, VK_ESCAPE, VK_SPACE = 0x0D, 0x11, 0x1B, 0x20
WM_CLOSE = 0x10


class MouseInput(ctypes.Structure):
    _fields_ = [("dx", wintypes.LONG), ("dy", wintypes.LONG), ("data", wintypes.DWORD), ("flags", wintypes.DWORD),
                ("time", wintypes.DWORD), ("extra", ctypes.c_size_t)]


class KeyInput(ctypes.Structure):
    _fields_ = [("vk", wintypes.WORD), ("scan", wintypes.WORD), ("flags", wintypes.DWORD), ("time", wintypes.DWORD),
                ("extra", ctypes.c_size_t)]


class Input(ctypes.Structure):
    class Either(ctypes.Union):
        _fields_ = [("mouse", MouseInput), ("key", KeyInput)]
    _fields_ = [("type", wintypes.DWORD), ("either", Either)]


class MonitorInfo(ctypes.Structure):
    _fields_ = [("size", wintypes.DWORD), ("monitor", wintypes.RECT), ("work", wintypes.RECT), ("flags", wintypes.DWORD)]


user32.SendInput.argtypes = [wintypes.UINT, ctypes.POINTER(Input), ctypes.c_int]
user32.WindowFromPoint.argtypes, user32.WindowFromPoint.restype = [wintypes.POINT], wintypes.HWND
user32.GetAncestor.argtypes, user32.GetAncestor.restype = [wintypes.HWND, wintypes.UINT], wintypes.HWND
user32.GetForegroundWindow.restype = wintypes.HWND
user32.MonitorFromPoint.argtypes, user32.MonitorFromPoint.restype = [wintypes.POINT, wintypes.DWORD], wintypes.HANDLE
user32.GetMonitorInfoW.argtypes = [wintypes.HANDLE, ctypes.POINTER(MonitorInfo)]
user32.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND] + [ctypes.c_int] * 4 + [wintypes.UINT]
user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.SetProcessDpiAwarenessContext.argtypes = [wintypes.HANDLE]
for name in ("SetForegroundWindow", "IsWindow", "IsIconic", "GetDpiForWindow"):
    getattr(user32, name).argtypes = [wintypes.HWND]
for name in ("GetClientRect", "GetWindowRect"):
    getattr(user32, name).argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
user32.ClientToScreen.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]
EnumProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
MonitorProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HANDLE, wintypes.HDC, ctypes.POINTER(wintypes.RECT), wintypes.LPARAM)
user32.EnumDisplayMonitors.argtypes = [wintypes.HDC, ctypes.POINTER(wintypes.RECT), MonitorProc, wintypes.LPARAM]


class Stop(Exception):
    """The take is over; the message says why."""


def send(item: Input) -> None:
    if user32.SendInput(1, ctypes.byref(item), ctypes.sizeof(Input)) != 1:
        raise Stop("Windows refused the input. Is a window running as administrator in front?")


def mouse(flags: int, dx: int = 0, dy: int = 0) -> None:
    item = Input(type=0)
    item.either.mouse = MouseInput(dx, dy, 0, flags, 0, 0)
    send(item)


def key(vk: int = 0, scan: int = 0, flags: int = 0) -> None:
    item = Input(type=1)
    item.either.key = KeyInput(vk, scan, flags, 0, 0)
    send(item)


def cursor() -> tuple[int, int]:
    p = wintypes.POINT()
    user32.GetCursorPos(ctypes.byref(p))
    return p.x, p.y


# ---- The window ----------------------------------------------------------------------------------------

def settings() -> dict[str, str]:
    """The environment for Desk, with the MOLT_ lines of .env added. Its values are never printed or saved."""
    env = dict(os.environ)
    file = ROOT / ".env"
    if file.exists():
        for line in file.read_text(encoding="utf-8").splitlines():
            name, equals, value = line.partition("=")
            if equals and name.strip().startswith("MOLT_"):
                env[name.strip()] = value.strip().strip("\"'")
    return env


def largest_monitor() -> MonitorInfo:
    """The one with the most pixels, for the sharpest recording."""
    found = []

    def visit(monitor, *_):
        info = MonitorInfo(ctypes.sizeof(MonitorInfo))
        user32.GetMonitorInfoW(monitor, ctypes.byref(info))
        found.append(info)
        return True

    user32.EnumDisplayMonitors(None, None, MonitorProc(visit), 0)
    return max(found, key=lambda m: (m.monitor.right - m.monitor.left) * (m.monitor.bottom - m.monitor.top))


def window_of(pid: int):
    found = []

    def visit(window, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(window, ctypes.byref(owner))
        name = ctypes.create_unicode_buffer(32)
        user32.GetClassNameW(wintypes.HWND(window), name, 32)
        if owner.value == pid and name.value == "MoltDesk" and user32.IsWindowVisible(wintypes.HWND(window)):
            found.append(window)
        return True

    user32.EnumWindows(EnumProc(visit), 0)
    return found[0] if found else None


class Desk:
    """One Desk window on a throwaway notepad."""

    def __init__(self, window: int, folder: Path, process: subprocess.Popen | None = None):
        self.window, self.folder, self.process = window, folder, process
        self.last: dict = {}

    @staticmethod
    def previous() -> "Desk | None":
        try:
            saved = json.loads((STAGE / "window.json").read_text())
        except (OSError, ValueError):
            return None
        window = window_of(saved["pid"])
        return Desk(window, Path(saved["folder"])) if window else None

    @staticmethod
    def launch(extra: list[str]) -> "Desk":
        if not DESK.exists():
            raise Stop(f"{DESK} isn't built yet. Run tools\\build.ps1 first.")
        folder = STAGE / time.strftime("take-%Y%m%d-%H%M%S")
        folder.mkdir(parents=True)
        process = subprocess.Popen([str(DESK), "--data", str(folder), "--inspect", str(folder / "screen.json"), *extra], env=settings())
        (STAGE / "window.json").write_text(json.dumps({"pid": process.pid, "folder": str(folder)}))
        end = time.monotonic() + 15
        while time.monotonic() < end:
            if window := window_of(process.pid):
                return Desk(window, folder, process)
            if process.poll() is not None:
                break
            time.sleep(0.05)
        raise Stop("Desk didn't open a window.")

    def close(self) -> None:
        user32.PostMessageW(self.window, WM_CLOSE, 0, 0)
        end = time.monotonic() + 5
        while user32.IsWindow(self.window) and time.monotonic() < end:
            time.sleep(0.05)

    def place(self, width: int, height: int) -> None:
        """Centres the window on the largest monitor. The size is in real pixels."""
        work = largest_monitor().work
        user32.SetWindowPos(self.window, None, work.left + 50, work.top + 50, 0, 0, 0x0001 | 0x0004)  # there first, for its scaling
        time.sleep(0.2)
        w, h = width, height
        outer, client = wintypes.RECT(), self.client()
        user32.GetWindowRect(self.window, ctypes.byref(outer))
        side, below = client[0] - outer.left, outer.bottom - client[1] - client[3]  # invisible resize borders
        x, y = (work.left + work.right - w) // 2, (work.top + work.bottom - h) // 2
        user32.SetWindowPos(self.window, None, x - side, y, w + 2 * side, h + below, 0x0004)
        time.sleep(0.3)

    def focus(self) -> None:
        for above in (-1, -2):  # topmost, then not: lifts it over everything else
            user32.SetWindowPos(self.window, above, 0, 0, 0, 0, 0x0001 | 0x0002)
        user32.SetForegroundWindow(self.window)
        time.sleep(0.15)

    def focused(self) -> bool:
        return user32.GetForegroundWindow() == self.window

    def client(self) -> tuple[int, int, int, int]:
        rect, origin = wintypes.RECT(), wintypes.POINT(0, 0)
        user32.GetClientRect(self.window, ctypes.byref(rect))
        user32.ClientToScreen(self.window, ctypes.byref(origin))
        return origin.x, origin.y, rect.right, rect.bottom

    def screen(self) -> dict:
        try:
            self.last = json.loads((self.folder / "screen.json").read_text(encoding="utf-8"))
        except (OSError, ValueError):
            pass  # being replaced this instant; the last one will do
        return self.last

    def controls(self, kind: str = "", id: str = "") -> list[dict]:
        found = [c for c in self.screen().get("controls", []) if (not kind or c["kind"] == kind) and (not id or c["id"] == id)]
        return sorted(found, key=lambda c: (c["rect"][1], c["rect"][0]))

    def figures(self, id: str) -> dict[str, str]:
        """What the card with this control works out: {label: figure}."""
        for card in self.screen().get("cards", []):
            if any(shown[1] == id for shown in card["shows"]):
                return {label: value for kind, _, label, value in card["shows"] if kind == "stat"}
        return {}

    def notes(self) -> str:
        try:
            return (self.folder / "notes.txt").read_text(encoding="utf-8").replace("\r\n", "\n")
        except OSError:
            return ""


# ---- The hand ------------------------------------------------------------------------------------------

class Hand:
    def __init__(self, desk: Desk, seed: int | None):
        self.desk = desk
        self.random = random.Random(seed)
        self.at: tuple[int, int] | None = None  # where we last put the pointer
        self.held = False
        self.last_key = 0.0
        self.left_corner = False  # it may still be there from the last time
        self.clicks: list[tuple[str, float]] = []  # what was clicked, and how far off centre in pixels

    def check(self) -> None:
        if user32.GetAsyncKeyState(VK_ESCAPE) & 0x8001:
            raise Stop("Stopped with Esc.")
        x, y = cursor()
        corner = x <= 4 and y <= 4
        if corner and self.left_corner:
            raise Stop("Stopped: the mouse went to the top left corner.")
        self.left_corner = self.left_corner or not corner
        if self.at and math.dist((x, y), self.at) > 60:
            raise Stop("Stopped: someone moved the mouse.")
        if not user32.IsWindow(self.desk.window):
            code = None
            if self.desk.process:
                try:
                    code = self.desk.process.wait(3)
                except subprocess.TimeoutExpired:
                    pass
            raise Stop("Desk was closed." if not code else f"Desk stopped unexpectedly (exit code {code:#x}).")
        if user32.IsIconic(self.desk.window):
            raise Stop("Desk was minimised.")

    def wait(self, seconds: float, each=lambda: None) -> None:
        end = time.perf_counter() + seconds
        while (left := end - time.perf_counter()) > 0:
            self.check()
            each()
            time.sleep(min(left, 0.02))

    def until(self, ready, at_most: float, problem: str):
        end = time.perf_counter() + at_most
        while time.perf_counter() < end:
            self.check()
            if value := ready():
                return value
            if notice := self.desk.last.get("notice"):
                raise Stop(f"Desk says: {notice}")
            time.sleep(0.02)
        raise Stop(problem)

    def put(self, x: float, y: float) -> None:
        left, top, width, height = (user32.GetSystemMetrics(i) for i in (76, 77, 78, 79))  # the virtual screen
        px, py = round(x), round(y)
        mouse(MOUSE_MOVE | MOUSE_ABSOLUTE | MOUSE_VIRTUAL,
              math.ceil((px - left) * 65536 / width), math.ceil((py - top) * 65536 / height))
        self.at = (px, py)

    def glide(self, x: float, y: float, seconds: float | None = None) -> None:
        """Along a slightly bowed cubic Bezier at 120 Hz, easing in and out."""
        x0, y0 = cursor()
        distance = math.dist((x0, y0), (x, y))
        if distance < 1:
            return
        if seconds is None:
            seconds = min(0.95, 0.38 + distance / 2200)
        bow = self.random.uniform(0.04, 0.09) * self.random.choice((-1, 1)) * (0 if self.held else 1)
        nx, ny = -(y - y0) * bow, (x - x0) * bow
        x1, y1 = x0 + (x - x0) * 0.3 + nx, y0 + (y - y0) * 0.3 + ny
        x2, y2 = x0 + (x - x0) * 0.7 + nx, y0 + (y - y0) * 0.7 + ny
        start, frames = time.perf_counter(), max(2, round(seconds * 120))
        for i in range(1, frames + 1):
            self.check()
            t = i / frames
            t = 4 * t ** 3 if t < 0.5 else 1 - (2 - 2 * t) ** 3 / 2
            u = 1 - t
            self.put(u ** 3 * x0 + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t ** 3 * x,
                     u ** 3 * y0 + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t ** 3 * y)
            if (left := start + i / 120 - time.perf_counter()) > 0:
                time.sleep(left)

    def settled(self, kind: str = "", id: str = "", index: int = 0) -> tuple[float, float]:
        """The middle of a control on screen, once it has stopped moving."""
        seen: list = []

        def still():
            found = self.desk.controls(kind, id)
            seen.append(found[index]["rect"] if len(found) > index else None)
            return seen[-1] if len(seen) > 6 and seen[-1] and all(r == seen[-1] for r in seen[-6:]) else None

        x, y, w, h = self.until(still, 4, f"Couldn't find {id or kind} on screen.")
        left, top, _, _ = self.desk.client()
        return left + x + w / 2, top + y + h / 2

    def press(self) -> None:
        self.check()
        if user32.GetAncestor(user32.WindowFromPoint(wintypes.POINT(*cursor())), 2) != self.desk.window:
            raise Stop("Another window is covering Desk.")
        mouse(MOUSE_DOWN)
        self.held = True

    def release(self) -> None:
        if self.held:
            mouse(MOUSE_UP)
            self.held = False

    def click(self, kind: str = "", id: str = "", index: int = 0, seconds: float | None = None, after: float = 0.25) -> None:
        self.glide(*self.settled(kind, id, index), seconds)
        x, y = self.settled(kind, id, index)  # it may have moved meanwhile
        if math.dist(cursor(), (x, y)) > 2:
            self.glide(x, y, 0.2)
        self.wait(0.12)
        self.clicks.append((id or f"{kind} {index + 1}", math.dist(cursor(), (x, y))))
        self.press()
        self.wait(0.065)
        self.release()
        self.wait(after)

    def aside(self) -> None:
        """Out of the way of the cards, to the empty part of the page."""
        left, top, width, height = self.desk.client()
        self.glide(left + width * 0.24, top + height * 0.72)

    def shortcut(self, *keys: int) -> None:
        self.check()
        if not self.desk.focused():
            raise Stop("Desk lost the keyboard.")
        for vk in keys:
            key(vk)
        self.wait(0.04)
        for vk in reversed(keys):
            key(vk, flags=KEY_UP)

    def type(self, text: str, each=lambda: None) -> None:
        """At about 80 words a minute: quicker inside a word, slower between words and lines, with a pause for thought
        now and then. Calls `each` all the while."""
        pace = 1.0  # drifts, like anyone's
        for before, c in zip(" " + text, text):
            self.check()
            if not self.desk.focused():
                raise Stop("Desk lost the keyboard, so typing stopped.")
            down = {"vk": VK_RETURN} if c == "\n" else {"scan": ord(c), "flags": KEY_UNICODE}
            key(**down)
            key(**{**down, "flags": down.get("flags", 0) | KEY_UP})
            self.last_key = time.perf_counter()
            pace = min(1.2, max(0.85, pace + self.random.uniform(-0.06, 0.06)))
            pause = self.random.lognormvariate(math.log(0.118), 0.28)
            if c == before:
                pause *= 0.8  # the same key again
            elif c == " ":
                pause += self.random.uniform(0.02, 0.09)
            elif c == "\n":
                pause += self.random.uniform(0.3, 0.55)
            elif not c.isalpha():
                pause += self.random.uniform(0.03, 0.1)  # digits and signs take a reach
            if c == " " and self.random.random() < 0.08:
                pause += self.random.uniform(0.15, 0.3)
            self.wait(min(pause, 0.95) * pace, each)


# ---- The show ------------------------------------------------------------------------------------------

class Show:
    reading = 2.6  # seconds the code stays open

    def __init__(self, desk: Desk, hand: Hand, typed: bool = True, cues: dict | None = None):
        self.desk, self.hand, self.typed, self.cues = desk, hand, typed, cues or {}
        self.notes = BEATS | self.cues.get("notes", {})
        self.start = 0.0
        self.beats: list[tuple[float, str]] = []
        self.waits: list[tuple[str, float, str]] = []

    def beat(self, what: str) -> None:
        at = time.perf_counter() - self.start
        self.beats.append((at, what))
        print(f"  {at:5.1f} s  {what}", flush=True)

    def left(self, cue: str, otherwise: float) -> float:
        """Seconds until this step's cue, or the usual pause without one."""
        return max(0.0, self.start + self.cues[cue] - time.perf_counter()) if cue in self.cues else otherwise

    def pause(self, cue: str, otherwise: float) -> None:
        self.hand.wait(self.left(cue, otherwise))

    def evolve(self, beat: str, needs: str = "", grows: bool = False) -> None:
        """Types (or says) a habit and waits for its card to really be there. It may well land before the last word."""
        before = self.desk.screen().get("active", 0)
        cards = len(self.desk.screen().get("cards", []))
        self.beat(f"{'Types' if self.typed else 'Says'}: {' / '.join(self.notes[beat].splitlines())}")
        card: dict = {}
        when = finished = 0.0

        def landed():
            nonlocal card, when
            s = self.desk.screen()
            if not card and s.get("active", 0) > before and s["pill"]["kind"] == "evolved" and s["pill"]["version"] == s["active"]:
                card, when = s, time.perf_counter()
                self.beat(f'{"A card grew" if grows else "New card"} "{s["pill"]["detail"]}", chime, pill says "{s["pill"]["text"]}"')
            return card

        if self.typed:
            self.hand.type(self.notes[beat], landed)
        else:
            if self.waits:
                self.hand.shortcut(VK_CONTROL, VK_SPACE)
            else:
                self.hand.click(id="voice", after=0)  # with the mouse once, so it is clear where the words come from
            self.hand.until(lambda: self.desk.screen().get("listening"), 3, "Desk didn't start listening.")
            self.hand.until(lambda: (landed(), not self.desk.screen().get("listening"))[1], 60, "The dictation didn't end.")
        finished = time.perf_counter()
        self.hand.until(landed, 25, f"No card for {beat} within 25 s. The model may have passed; try another take.")
        self.waits.append((card["pill"]["detail"], when - finished, card["pill"]["text"]))
        if grows and len(self.desk.screen()["cards"]) != cards:
            raise Stop(f"{beat} made a card of its own instead of extending the one that is there; try another take.")
        if needs:
            self.hand.until(lambda: self.desk.controls(needs), 2, f"The card for {beat} came without a {needs} this time; try another take.")

    def keep(self) -> None:
        self.beat("Clicks Keep")
        self.hand.click(id="pill/keep", after=0.2)

    def watch_it_tick(self, id: str, seconds: float) -> None:
        """Rests on a card whose figures follow a running timer, and makes sure that they do."""
        seen: dict[str, list[str]] = {}

        def look():
            for label, figure in self.desk.figures(id).items():
                if figure not in seen.setdefault(label, []):
                    seen[label].append(figure)

        self.hand.wait(seconds, look)
        moving = [f"{label} {' > '.join(figures)}" for label, figures in seen.items() if len(figures) > 1]
        if not moving:
            raise Stop(f"Nothing on the timer's card moves with it: {seen}. Try another take.")
        self.beat("On screen: " + "; ".join(moving))

    def perform(self) -> None:
        hand, desk = self.hand, self.desk
        self.start = time.perf_counter()
        self.beat("Blank page")
        self.pause("expenses", 1.2)

        self.evolve("1-expenses")
        self.pause("keep 1", 1.6)
        self.keep()

        self.pause("focus", 0)
        self.evolve("2-focus", needs="timer")
        self.pause("keep 2", 1.1)
        self.keep()
        self.pause("timer", 0)
        self.beat("Starts the timer")
        ticking = desk.controls("timer")[0]["id"].removesuffix("/toggle")
        hand.click("timer", after=0.4)
        hand.aside()
        self.pause("rate", 0.8)

        self.evolve("3-rate", grows=True)
        self.beat("Watches the earnings tick up with the running timer")
        self.watch_it_tick(ticking, max(1.5, self.left("keep 3", 4.5)))  # the longest look: two habits in one card
        self.keep()
        hand.aside()
        self.pause("gym", 1.4)

        self.evolve("4-gym", needs="step")
        self.pause("keep 4", 1.4)
        self.keep()
        self.beat("Taps off three sets")
        for i in range(3):
            hand.click("step", index=i, seconds=0.4, after=0.3)
        self.pause("scrub", 1.5)

        versions = desk.controls("version")
        self.beat("Drags the timeline back to the blank page")
        brisk = "scrub" in self.cues
        hand.glide(*hand.settled(id=versions[-1]["id"]))
        hand.wait(0.12)
        hand.press()
        for v in versions[-2::-1]:
            hand.glide(*hand.settled(id=v["id"]), 0.25 if brisk else 0.4)
            hand.wait(0.06 if brisk else 0.25)
        hand.wait(0.3)
        self.beat("Drags it forward again")
        for v in versions[1:]:
            hand.glide(*hand.settled(id=v["id"]), 0.25 if brisk else 0.4)
            hand.wait(0.06 if brisk else 0.2)
        hand.release()
        newest = int(versions[-1]["id"][1:])
        hand.until(lambda: desk.screen().get("active") == newest, 3, "The timeline didn't come back to the newest version.")
        self.pause("code", 0.5)

        self.beat("Opens the code: the C++ the model just wrote")
        hand.click(id="code")
        self.pause("close", self.reading)
        hand.click(id="code")
        self.beat("Closes it and rests")
        hand.wait(2.5)
        self.beat("End")

    def verify(self) -> list[str]:
        """What a viewer couldn't tell from the picture: did every word and click arrive?"""
        problems = []
        figures = re.compile(r"[$\d][\d.x]*")
        notes, wanted = self.desk.notes(), "".join(self.notes.values())
        if figures.findall(notes) != figures.findall(wanted):
            problems.append(f"the figures in the notepad aren't the ones entered: {notes!r}")
        try:
            running = any(t["ends"] for t in json.loads((self.desk.folder / "state.json").read_text(encoding="utf-8"))["timers"].values())
        except (OSError, ValueError, KeyError):
            running = False
        if not running:
            problems.append("no timer is running")
        tapped = sum(c["value"] == "on" for c in self.desk.controls("step"))
        if tapped != 3:
            problems.append(f"{tapped} sets are tapped off, not 3")
        if (worst := max(off for _, off in self.hand.clicks)) > 2:
            problems.append(f"a click landed {worst:.0f} pixels off centre")
        return problems

    def sheet(self, model: str, zero: str = "the end of the countdown") -> None:
        lines = ["# Voiceover sheet", "", f"Take of {time.strftime('%Y-%m-%d %H:%M')}, {self.beats[-1][0]:.1f} s, model `{model}`. 0.0 is {zero}.", "",
                 "| At | Lasts | On screen |", "|---:|---:|---|"]
        for (at, what), after in zip(self.beats, [b[0] for b in self.beats[1:]] + [self.beats[-1][0]]):
            lines.append(f"| {at:.1f} s | {after - at:.1f} s | {what} |")
        lines += ["", "## When each card really appeared", "", "| Card | Compared with the end of the last line | Compiling took |", "|---|---:|---:|"]
        for name, waited, pill in self.waits:
            lines.append(f"| {name} | {abs(waited):.2f} s {'before' if waited < 0 else 'after'} | {pill.removeprefix('Evolved in ')} |")
        lines += ["", "The pill counts compiling only. The model spends a few seconds writing the code in the background, so don't",
                  "say the whole thing takes milliseconds. If you speed up or cut any of it in the edit, say so on screen.", ""]
        SHEET.write_text("\n".join(lines), encoding="utf-8")


# ---- Running it ----------------------------------------------------------------------------------------

def size(text: str) -> tuple[int, int]:
    try:
        width, height = map(int, text.lower().split("x"))
        return width, height
    except ValueError:
        raise argparse.ArgumentTypeError("looks like 1920x1080") from None


def blank_desk(options, fresh: bool) -> Desk:
    """A blank, centred Desk: the one already waiting, unless it was used or a fresh one is wanted."""
    desk = Desk.previous()
    if desk and (fresh or desk.notes().strip() or desk.screen().get("active") != 1):
        desk.close()
        desk = None
    if not desk:
        for old in STAGE.glob("take-*"):
            shutil.rmtree(old, ignore_errors=True)
        # A 16:9 window with a margin around it, showing as much as a 1200 x 675 one would, however fine the pixels are.
        info = largest_monitor()
        whole, work = info.monitor, info.work
        width, height = options.size or (round((whole.right - whole.left) * 0.9375), round((whole.right - whole.left) * 0.9375 * 9 / 16))
        width, height = min(width, work.right - work.left), min(height, work.bottom - work.top)
        dpi = wintypes.UINT()
        ctypes.WinDLL("shcore").GetDpiForMonitor(wintypes.HANDLE(user32.MonitorFromPoint(wintypes.POINT(whole.left, whole.top), 2)), 0, ctypes.byref(dpi), ctypes.byref(dpi))
        extra = ["--zoom", f"{width / options.span * 96 / dpi.value:.3f}"] + ([f"--{options.theme}"] if options.theme else [])
        if options.dictate:
            extra += ["--voice", str(options.dictate.resolve())]
        desk = Desk.launch(extra)
        desk.place(width, height)
    return desk


def take_place(desk: Desk, hand: Hand) -> None:
    """Brings Desk to the front and puts the pointer where the show starts."""
    desk.focus()
    left, top, w, h = desk.client()
    hand.put(left + w * 0.45, top + h * 0.55)
    hand.wait(0.1)
    if not desk.focused():  # Windows doesn't always let one program raise another; a click always works
        hand.press()
        hand.release()
        hand.wait(0.2)


def arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--dictate", type=Path, nargs="?", const=VOICE, metavar="DIR", help="dictate the notes from recordings (default scripts/demo_voice) instead of typing them")
    parser.add_argument("--size", type=size, metavar="WxH", help="window size in pixels (default: 16:9, most of the largest monitor)")
    parser.add_argument("--span", type=int, default=1200, metavar="N", help="how much of the app fits across the window; fewer makes everything larger (default 1200)")
    parser.add_argument("--cues", type=lambda f: json.loads(Path(f).read_text(encoding="utf-8")), metavar="FILE", help="when each step starts, to fit a voiceover")
    parser.add_argument("--theme", choices=("light", "dark"), help="instead of the Windows setting")
    parser.add_argument("--seed", type=int, help="the same hand movements every time")


def main() -> int:
    parser = argparse.ArgumentParser(description="Performs a live demo of Desk for screen recording. Stop it with Esc or by moving the mouse.")
    parser.add_argument("--reset", action="store_true", help="close the last take's window and start in a new one")
    parser.add_argument("--stage", action="store_true", help="only open a blank window, ready to be picked in the recorder")
    parser.add_argument("--countdown", type=int, default=3, metavar="N", help="seconds before it starts (default 3)")
    arguments(parser)
    parser.add_argument("--close", action="store_true", help="close the window after the take")
    options = parser.parse_args()

    user32.SetProcessDpiAwarenessContext(-4)  # per monitor, v2: every coordinate below is a real pixel
    winmm.timeBeginPeriod(1)
    hand = None
    try:
        desk = blank_desk(options, options.reset or options.stage)
        hand = Hand(desk, options.seed)
        hand.until(lambda: desk.screen().get("ready") and (not options.dictate or desk.screen().get("voice_ready")), 30, "Desk didn't get ready." + (" Has tools\\setup-voice.ps1 been run?" if options.dictate else ""))
        if options.stage:
            desk.focus()
            print("Desk is ready. Pick its window in your recorder, then run this again without --stage.")
            return 0

        user32.GetAsyncKeyState(VK_ESCAPE)  # forget any earlier press
        for n in range(options.countdown, 0, -1):
            print(f"  {n}...", flush=True)
            hand.wait(1)
        take_place(desk, hand)
        show = Show(desk, hand, typed=not options.dictate, cues=options.cues)
        show.perform()
        problems = show.verify()
        show.sheet(settings().get("MOLT_MODEL", "unknown"))
        print(f"\nClicks landed within {max(off for _, off in hand.clicks):.1f} px of centre. Voiceover sheet: {SHEET}")
        if problems:
            print("Check this take: " + "; ".join(problems) + ".")
            return 1
        print("Good take.")
        if options.close:
            desk.close()
        return 0
    except (Stop, KeyboardInterrupt) as e:
        print(f"\n{e or 'Stopped.'}", file=sys.stderr)
        return 1
    finally:
        if hand:
            hand.release()  # never leave the button down
        winmm.timeEndPeriod(1)


if __name__ == "__main__":
    sys.exit(main())

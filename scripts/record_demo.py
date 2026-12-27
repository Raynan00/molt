"""Records demo_director.py's performance with OpenScreen and makes a finished video, pixel for pixel.

    python scripts/record_demo.py                              perform, record, make demo_final.mp4
    python scripts/record_demo.py --reuse --audio voice.wav    make the video of the last take again, with a voiceover

The window is recorded on the largest monitor and laid on a background without any scaling, so a 3840 x 2160 monitor
gives a true 4K video. The take is also saved as demo.openscreen, to edit or export in OpenScreen instead. Beat times for
the voiceover go to scripts/demo_beats.md, counted from the start of the video. Everything runs at real speed. Esc or
moving the mouse stops a take. System audio is recorded, so pause your music first.

Needs OpenScreen 2.5 or newer (winget install OpenScreen.OpenScreen) and ffmpeg (winget install Gyan.FFmpeg).
"""
import argparse
import ctypes
import json
import os
import queue
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

import demo_director as director
from demo_director import ROOT, STAGE, Hand, Show, Stop

PROJECT = ROOT / "demo.openscreen"
VIDEO = ROOT / "demo_final.mp4"
TITLE = "Desk demo take"  # OpenScreen picks windows by title, and you may have a Desk of your own open
TAKE = STAGE / "take.json"
LONGEST = 240  # seconds; the recorder stops by itself then, even if this script is gone

EDGE = 3  # pixels of Windows' own thin window border to leave out
COLORS = (0x3A, 0x33, 0x50), (0x1D, 0x20, 0x30), (0x15, 0x30, 0x3A)  # the background, corner to corner
LOOK = {  # the same for whoever opens the take in OpenScreen
    "wallpaper": "linear-gradient(135deg, #3a3350 0%, #1d2030 50%, #15303a 100%)",
    "aspectRatio": "16:9",
    "padding": 8,
    "borderRadius": 24,
    "shadowIntensity": 0.7,
    "motionBlurAmount": 0.15,
    "autoZoomEnabled": False,
    "zoomRegions": [],  # the picture stays still; the window is large enough to read
    "exportQuality": "source",
}


# ---- OpenScreen ----------------------------------------------------------------------------------------

def openscreen() -> str:
    for folder in (os.environ.get("LOCALAPPDATA", "") + r"\Programs", os.environ.get("ProgramFiles", "")):
        exe = Path(folder) / "Openscreen/Openscreen.exe"
        if exe.exists():
            return str(exe)
    raise Stop("OpenScreen isn't installed. Run: winget install OpenScreen.OpenScreen")


class Cli:
    """One OpenScreen command and the events it prints."""

    def __init__(self, *args: str):
        # Terminals inside Electron apps set the first two, and they stop OpenScreen from starting as an app.
        env = {k: v for k, v in os.environ.items() if k not in ("ELECTRON_RUN_AS_NODE", "NODE_OPTIONS") and not k.startswith("MOLT_")}
        self.process = subprocess.Popen([openscreen(), *args, "--json"], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.DEVNULL, text=True, encoding="utf-8", errors="replace")
        self.events: queue.Queue = queue.Queue()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self) -> None:
        for line in self.process.stdout:
            try:
                event = json.loads(line)
            except ValueError:
                continue
            if isinstance(event, dict):
                self.events.put(event | {"at": time.perf_counter()})
        self.events.put(None)

    def until(self, wanted, seconds: float, each=lambda event: None) -> dict:
        """The first event that `wanted` accepts."""
        end = time.perf_counter() + seconds
        while True:
            try:
                event = self.events.get(timeout=max(0.01, end - time.perf_counter()))
            except queue.Empty:
                raise Stop("OpenScreen stopped answering.") from None
            if event is None:
                raise Stop("OpenScreen quit unexpectedly.")
            if event.get("event") == "error" or event.get("success") is False:
                raise Stop(f"OpenScreen says: {event.get('message') or event.get('error')}")
            if event.get("event") == "warning":
                print(f"  OpenScreen warns: {event.get('message')}")
            each(event)
            if wanted(event):
                return event

    def finish(self) -> dict:
        """Ends a recording and waits for its files."""
        self.process.stdin.write("stop\n")
        self.process.stdin.flush()
        return self.until(lambda e: e.get("event") == "done", 60)


# ---- The take ------------------------------------------------------------------------------------------

def record(options) -> None:
    ctypes.WinDLL("user32").SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))  # every coordinate is a real pixel
    director.winmm.timeBeginPeriod(1)
    STAGE.mkdir(parents=True, exist_ok=True)
    desk = hand = cli = done = None
    good = False
    try:
        desk = director.blank_desk(options, fresh=True)
        director.user32.SetWindowTextW(director.wintypes.HWND(desk.window), TITLE)
        hand = Hand(desk, options.seed)
        hand.until(lambda: desk.screen().get("ready") and (not options.dictate or desk.screen().get("voice_ready")), 30,
                   "Desk didn't get ready." + (" Has tools\\setup-voice.ps1 been run?" if options.dictate else ""))
        director.user32.GetAsyncKeyState(director.VK_ESCAPE)  # forget any earlier press

        print("Recording. Hands off the mouse; Esc stops.")
        cli = Cli("record", "--window", TITLE, "--system-audio", "--cursor", "system", "--duration", str(LONGEST), "--project", str(STAGE / "raw.openscreen"))
        started = cli.until(lambda e: e.get("message") == "Recording started", 45)["at"]
        director.take_place(desk, hand)
        show = Show(desk, hand, typed=not options.dictate, cues=options.cues)
        show.perform()
        problems = show.verify()
        done = cli.finish()
        if problems:
            raise Stop("This take isn't usable: " + "; ".join(problems) + ". Run it again.")

        begin = max(0.0, show.start - started - 0.5)  # the pointer has just come to rest
        end = show.start - started + show.beats[-1][0]
        show.beats = [(at + show.start - started - begin, what) for at, what in show.beats]
        TAKE.write_text(json.dumps({"video": done["screenVideoPath"], "begin": begin, "end": end}), encoding="utf-8")
        project = done["projectData"]
        edge = {"x": 0.0015, "y": 0.0025, "width": 0.997, "height": 0.995}  # Windows' own thin window border
        project["editor"] |= LOOK | {"cropRegion": edge}
        PROJECT.write_text(json.dumps(project, indent=2), encoding="utf-8")
        show.sheet(director.settings().get("MOLT_MODEL", "unknown"), "the start of the video")
        good = True
    finally:
        if hand:
            hand.release()
        if cli and not good:
            try:
                done = done or cli.finish()
                for path in (done["screenVideoPath"], done.get("cursorDataPath"), done["screenVideoPath"].removesuffix(".mp4") + ".session.json"):
                    if path:  # nobody wants half a take
                        Path(path).unlink(missing_ok=True)
            except (Stop, OSError, KeyError, TypeError):
                pass  # it stops by itself after LONGEST
        if desk:
            desk.close()
        director.winmm.timeEndPeriod(1)


# ---- The video -----------------------------------------------------------------------------------------

def ffmpeg(*args: str) -> None:
    program = shutil.which("ffmpeg")
    if not program:
        raise Stop("ffmpeg isn't installed. Run: winget install Gyan.FFmpeg")
    if subprocess.run([program, "-hide_banner", "-loglevel", "error", "-stats", "-y", *args]).returncode:
        raise Stop("ffmpeg failed; its message is above.")


def picture_size(video: str) -> tuple[int, int]:
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=width,height", "-of", "csv=p=0", video],
                         capture_output=True, text=True).stdout
    width, height = map(int, out.strip().strip(",").split(","))
    return width, height


def export(options) -> None:
    """Lays the recording on a background, one recorded pixel to one pixel of video."""
    if not TAKE.exists():
        raise Stop("There is no take yet. Run this without --reuse first.")
    take = json.loads(TAKE.read_text(encoding="utf-8"))
    width, height = picture_size(take["video"])
    w, h = (width - 2 * EDGE) // 2 * 2, (height - 2 * EDGE) // 2 * 2
    wide = 3840 if 3500 < width <= 3840 else round(width / 0.9375 / 32) * 32
    tall = wide * 9 // 16
    x, y = (wide - w) // 4 * 2, (tall - h) // 4 * 2

    def rounded(cx: float, cy: float, radius: float) -> str:  # 255 inside the window's shape, 0 outside
        return f"255*clip(0.5+{radius}-hypot(max(abs(X-{cx})-{w / 2 - radius},0),max(abs(Y-{cy})-{h / 2 - radius},0)),0,1)"

    def gradient(a: int, b: int, c: int) -> str:
        t = "((X+Y)/(W+H))"
        return f"if(lt({t},0.5),{a}+({b}-{a})*2*{t},{b}+({c}-{b})*(2*{t}-1))+random(1)-0.5"  # the noise hides banding

    radius, soft, drop = wide / 160, round(wide / 110), wide / 160
    back, shape = STAGE / "background.png", STAGE / "shape.png"
    channels = ":".join(f"{name}='{gradient(*(color[i] for color in COLORS))}'" for i, name in enumerate("rgb"))
    ffmpeg("-f", "lavfi", "-i", f"color=black:s={wide}x{tall},format=gbrp,geq={channels}",
           "-f", "lavfi", "-i", f"color=black:s={wide}x{tall},format=gray,geq=lum='0.6*{rounded(x + w / 2, y + h / 2 + drop, radius)}',boxblur={soft}:2",
           "-f", "lavfi", "-i", f"color=black:s={wide}x{tall},format=gbrp",
           "-filter_complex", "[2][1]alphamerge[shadow];[0][shadow]overlay=format=gbrp", "-frames:v", "1", str(back))
    ffmpeg("-f", "lavfi", "-i", f"color=black:s={w}x{h},format=gray,geq=lum='{rounded(w / 2 - 0.5, h / 2 - 0.5, radius)}'", "-frames:v", "1", str(shape))

    length = take["end"] - take["begin"]
    inputs = ["-ss", f"{take['begin']:.3f}", "-t", f"{length:.3f}", "-i", take["video"], "-loop", "1", "-framerate", "60", "-i", str(back),
              "-loop", "1", "-framerate", "60", "-i", str(shape)]
    graph = (f"[0:v]fps=60,crop={w}:{h}:{EDGE}:{EDGE},format=gbrp[window];[2:v]format=gray[shape];[window][shape]alphamerge[cut];"
             f"[1:v]format=gbrp[back];[back][cut]overlay={x}:{y}:format=gbrp:shortest=1,scale=out_color_matrix=bt709:out_range=tv,format=yuv420p[v]")
    sound = "0:a"
    if options.audio:
        inputs += ["-i", str(options.audio)]
        graph += f";[3:a]adelay={round(options.audio_offset * 1000)}:all=1[voice]"
        if options.audio_mode == "mix":
            graph += ";[0:a][voice]amix=duration=first:normalize=0[sound]"
        else:
            graph += ";[voice]apad[sound]"
        sound = "[sound]"
    print(f"Making a {wide} x {tall} video.", flush=True)
    ffmpeg(*inputs, "-filter_complex", graph, "-map", "[v]", "-map", sound, "-t", f"{length:.3f}", "-c:v", "libx264", "-preset", "medium", "-crf", "16",
           "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv",
           "-c:a", "aac", "-b:a", "256k", "-movflags", "+faststart", str(options.output))


def main() -> int:
    parser = argparse.ArgumentParser(description="Records the Desk demo with OpenScreen and makes a finished video.")
    parser.add_argument("--reuse", action="store_true", help="don't perform; make the video of the last take again")
    parser.add_argument("--audio", type=Path, metavar="FILE", help="a voiceover to add (mp3, wav or m4a)")
    parser.add_argument("--audio-mode", choices=("mix", "replace"), default="mix", help="mix it over Desk's sounds, or replace them (default mix)")
    parser.add_argument("--audio-offset", type=float, default=0, metavar="S", help="start the voiceover this many seconds in")
    parser.add_argument("-o", "--output", type=Path, default=VIDEO, help="default demo_final.mp4")
    director.arguments(parser)
    parser.set_defaults(theme="dark")
    options = parser.parse_args()
    options.output = options.output.resolve()
    if options.audio:
        options.audio = options.audio.resolve()
        if not options.audio.is_file():
            parser.error(f"there is no {options.audio}")
    try:
        openscreen()
        if not options.reuse:
            record(options)
        export(options)
    except (Stop, KeyboardInterrupt) as e:
        print(f"\n{e or 'Stopped.'}", file=sys.stderr)
        return 1
    print(f"\nVideo: {options.output}\nVoiceover beats: {director.SHEET}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

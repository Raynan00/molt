# molt

Native apps that rewrite themselves while you use them.

molt is a C++23 library. It compiles a new version of your app's logic in about 30 ms with
[FTLC](https://github.com/rysana-os/ftlc), checks that it runs, swaps it in without dropping a keystroke, and puts
the old one back if anything goes wrong.

![Desk: a notepad that has grown an expense tracker and a focus timer](docs/desk.png)

**Desk**, in `examples/desk`, is a blank notepad. Type a few expenses and an expense tracker appears next to them.
Type `25m deep work` and you get a timer. Those are examples, not a list: log guitar practice or fuel and it writes a
card for that. Add `client rate $120/hr` while the timer runs and that same card starts counting what you have earned.
Keep it, undo it, or drag the timeline back to any earlier version.

## Quickstart

You need Windows 11 and WSL2.

```powershell
# 1. FTLC, inside WSL
wsl -e bash -c "curl -fsSL https://ftlc.sh | bash"

# 2. A portable clang-cl, CMake and Windows SDK in %LOCALAPPDATA%\molt-toolchain. No admin rights needed.
#    The switch accepts Microsoft's licence for the CRT and SDK; the script links to it.
.\tools\setup-toolchain.ps1 -AcceptMicrosoftLicense

# 3. Build, test, watch the tour
.\tools\build.ps1 -Test
.\build\examples\desk\desk.exe --demo
```

`--demo` is scripted: it types by itself and its cards are written in advance, though they are compiled and swapped in
for real. `desk.exe` without `--demo` is the real notepad. With no API key it uses a small scripted model that knows expenses,
timers, hourly rates and to-dos, so everything works offline. To let a language model write the changes:

| Variable | |
|---|---|
| `MOLT_API_KEY` | An Anthropic, OpenAI or OpenRouter key |
| `MOLT_MODEL` | The model to use. With an Anthropic key it defaults to `claude-opus-5-5`; otherwise you must set it |
| `MOLT_BASE_URL` | Any OpenAI-compatible server, such as `http://localhost:11434/v1`. A URL ending in `/messages` is treated as Anthropic's API |

Only OpenRouter has been tested, mostly with Claude Sonnet 5.5.

Put them in a file called `.env` next to this README (git ignores it) and start Desk with `.\tools\desk.ps1`. For OpenRouter:

```ini
MOLT_API_KEY=sk-or-...
MOLT_BASE_URL=https://openrouter.ai/api/v1
MOLT_MODEL=anthropic/claude-sonnet-5.5
```

**With a model configured, your notes are sent to it while you type** and when you pause, along with the current
brain and your recent actions. That includes half-finished lines and things you go on to delete.

Shortcuts: `Alt+Enter` keep, `Alt+Backspace` undo, `Alt+←/→` step through versions, `Ctrl+D` code, `Ctrl+M` mute,
`Ctrl` with `+`, `-` or `0` zoom, `Ctrl+Space` dictate, `Ctrl+Shift+D` tour.

### Dictation

Run `.\tools\setup-voice.ps1` once, then press `Ctrl+Space` in Desk (or click the microphone) and talk. Words appear as you
say them, "fourteen dollars fifty" becomes $14.50, and the cards follow along. The recogniser is
[sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx) running on your processor: the sound is never saved and never leaves
the computer, though the words become notes and go to your model like the rest. It is a separate download because the
speech model is NVIDIA's, under [its own licence](https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/).

### Recording a demo

`python scripts/demo_director.py --reset` performs one with the real mouse and keyboard; `Esc` stops it.
`python scripts/record_demo.py` also films it and makes `demo_final.mp4`, in true 4K if you have a 4K monitor. It needs
[OpenScreen](https://getopenscreen.com) (`winget install OpenScreen.OpenScreen`) and ffmpeg (`winget install Gyan.FFmpeg`).
The model writes every card live. The notes are typed at a person's pace; `--dictate` speaks them instead, from the
recordings in `scripts/demo_voice`. That voice is synthetic, made with [Kokoro](https://huggingface.co/hexgrad/Kokoro-82M);
replace it with your own.
It finds the controls through `desk --inspect FILE`, which keeps a JSON list of what's on screen: controls, cards and their figures.

## How it works

```
 desk.exe (clang-cl, built once)                  WSL2
┌────────────────────────────────┐              ┌──────────────────────────────┐
│ window, text, animation, sound │              │ molt-agent                   │
│                                │   source     │   ftlc -O3 brain.cpp         │
│ Observer ── what is this?      ├─────────────►│        │ ~30 ms              │
│    │                           │              │        ▼                     │
│ Supervisor ── check, swap,     │ notes, clicks│ ┌──────────────────────────┐ │
│    │          roll back        ├─────────────►│ │ brain: one static binary │ │
│ Timeline ── v1 v2 v3 …         │◄─────────────┤ │ render(ctx, ui), sandbox │ │
└────────────────────────────────┘ widget tree  │ └──────────────────────────┘ │
                                                └──────────────────────────────┘
```

It starts early. While you are still typing, the observer sends the model what you have so far and compiles the
answer, which then waits off screen. Press `Enter` or stop for 250 ms and it appears. The card reads your notes each
time it draws, so what you typed in the meantime is already in it. If you delete the line or turn it into something
else, the waiting version is dropped and you never see it.

A later line can also belong to a card that is already there. Then the model sends that card again with more in it, and it
grows in place: a running timer runs on.

The **host** never changes. It owns the window, your notes and all saved state. The **brain** is a small program
that turns those into a list of widgets. Because the brain holds nothing, replacing it loses nothing.

A new brain goes live only if it:

1. compiles. If it doesn't, the model gets the compiler's errors and one more try;
2. answers a ping and renders your actual notes within 200 ms;
3. draws something different from the version before it. A card that draws nothing for what you typed is refused.

The old brain runs until then. If a live brain later crashes or stops answering for a second, molt marks it
unhealthy and returns to the last version that worked. Failed attempts are never shown.

Brains run under seccomp with no file or network access and capped memory. The compiler is confined too, because it
reads code a model wrote: Landlock lets it open only itself, the SDK and that brain's own folder. Before that, a small
filter turns away inline assembly and any directive but an `#include` of `molt/sdk.hpp` or a standard header.

This is a young project and nobody has audited it. Don't rely on it to contain code from someone who means you harm.

## What the model is told

All of it is in [`prompts/evolve.md`](prompts/evolve.md), plus the SDK header. It describes what makes a card useful
and has one worked example, a sleep log. It mentions money, sets and hourly rates in passing, to explain general rules,
but has no recipe for an expense card, a workout card or any other.

To check that this holds up, we wrote 12 habits before tuning the first prompt and ran them only once it was finished:
baby feeds, fuel, card scores, seedlings and so on. With Claude Sonnet 5.5, all 39 times a card was due it got a working
one on the first try, and the 9 pages of ordinary writing were left alone. The prompt has since been reworked for looking
while you type. It still gets every card, but one line was changed because of what we saw in those habits, so they are
no longer a blind test. Not every card is a good one: [`eval`](eval/README.md) has every card from
those runs, the wrong ones included, and a summary comparing 13 models.

## Writing a brain

A brain is one file. This is a complete one:

```cpp
#include "molt/sdk.hpp"

void molt::render(const Context& ctx, Ui& ui) {
    ui.card("Water", [&] {
        double glasses = ctx.number("glasses");
        if (ui.button("drink", "Add a glass")) ui.set_state("glasses", std::to_string(++glasses));
        ui.stat("Today", format_number(glasses), "of 8");
        ui.progress("Goal", glasses / 8);
    });
}
```

Widgets: `card`, `stat`, `badge`, `progress`, `sparkline`, `table`, `button`, `timer`, `checklist_item`, `steps`.
A card can also follow another card's timer with `ctx.elapsed(id)`.
The whole SDK is [one short header](include/molt/sdk.hpp), and it is also what the model reads.

## Using the library

```cpp
#include "molt/observer.hpp"

auto toolchain = molt::Toolchain::detect();
molt::Timeline timeline("my-app/timeline");
molt::Supervisor app(*toolchain, timeline, {
    .on_tree     = [](int version, molt::Tree tree) { /* draw it */ },
    .on_state    = [](std::string key, std::string value) { /* save it */ },
    .on_rollback = [](int from, int to, std::string why) { /* tell the user */ },
});

app.start(seed_source, {.notes = "hello"});
auto result = app.evolve(new_source, "Water Tracker");   // result.compile_ms, result.error
app.undo();

// Or in two halves, so the slow one is over before anyone is waiting:
app.stage(next_source, "Water Tracker", timeline.active());    // compiled, checked, running off screen
app.commit();                                                  // on screen in a few ms; or app.discard()
```

`molt::Observer` adds the loop that watches the typing, asks a model, and stages, commits or discards what comes back.
A model is any function from `Habit` to text. Link the `molt` CMake target. Callbacks arrive on background threads.

## Speed

Measured on one laptop with `molt_tests` and Desk:

| | |
|---|---|
| Cold `-O3` compile of the seed brain | about 26–30 ms median, 20 ms best, 62 ms worst |
| Compiles seen in Desk | 25–65 ms; 46–57 ms while recording the screen in 4K |
| Health check and swap | 2 ms |
| `Enter` to a waiting card on screen | 2–4 ms |
| Switching to an earlier version | 1 ms |

The language model takes about 4 s with Claude Sonnet 5.5, in the background. Because it starts while you type, much of
that is over by the time you stop. Typing the test pages at a person's pace, cards appeared a median of 0.2 s after
the last key on one set of pages and 1.2 s on the other, and 3.2 s after it at worst. A page with a single short line
still waits, because there is nothing to go on until it is nearly finished.

Looking early costs more model calls: about three a page in that test, instead of about one. Some are cancelled
halfway.

## Limits

- **Native `ftlc.exe` is untested.** molt uses it if WSL isn't available, but brains then have no sandbox, so model-written
  code stays off unless you set `MOLT_ALLOW_UNSANDBOXED=1`.
- Desk draws its own controls and doesn't yet expose them to screen readers.
- The host is Windows only.

## Licence

MIT. Bundled: [Clay](third_party/clay/LICENSE.md) (zlib), [miniaudio](third_party/miniaudio/LICENSE)
(public domain or MIT-0) and the C header of [sherpa-onnx](third_party/sherpa-onnx) (Apache 2.0).

# Does it work on habits it wasn't told about?

`prompts/evolve.md` is everything the model is told. It has one worked example, a sleep log, and no instructions for
particular topics. These files check whether that is enough.

- `known.txt`: 8 habits and 2 pages that should be left alone. The prompt was tuned while looking at these, so
  treat good results here with suspicion.
- `unseen.txt`: 12 habits and 3 pages that should be left alone. Written before the tuning and first run after the
  first prompt was finished. The prompt was then reworked for looking while someone types, and one line of it, about
  things measured again, was changed because of the seedlings here. So this file is **no longer strictly unseen**.
- `extend.txt`: 5 pages where a later line should make an existing card grow (`=> extends`), such as an hourly rate for a
  running timer, or shouldn't. It fails if a card is added, or a timer changes its id or length. Used for tuning.
- `partial.txt`: 3 habits seen after their first line only, then again with lines that lack a figure. Used for tuning.

```powershell
.\tools\eval.ps1 eval\unseen.txt -Runs 3           # whole pages, one look each
.\tools\eval.ps1 eval\unseen.txt -Runs 3 -Typing   # typed at a person's pace, as in Desk
```

This calls the model in your `.env` and costs money. If you change the prompt because of something in `unseen.txt`,
it is no longer unseen: write new cases.

## Current prompt, 27 December 2026

Claude Sonnet 5.5. Typed, the wait is from the last key of what was typed until the card is on screen:

| Pages | Runs | Cards that appeared | By the time typing stopped | Unwanted cards | Looks | Median wait | Longest |
|---|---|---|---|---|---|---|---|
| `unseen.txt` | 1 | 13 of 13 | 8 | 0 | 40 | 0.2 s | 1.9 s |
| `known.txt` | 2 | 18 of 18 | 7 | 0 | 50 | 1.2 s | 3.2 s |

Given all at once, the wait is the whole time the model and compiler take:

| Pages | Runs | As expected | Second tries | Median wait | Longest |
|---|---|---|---|---|---|
| `unseen.txt` | 3 | 48 of 48 | 0 | 3.8 s | 5.6 s |
| `known.txt` | 3 | 36 of 36 | 1 | 4.1 s | 13.3 s |
| `extend.txt` | 4 | 44 of 44 | 1 | 4.4 s | 12.3 s |
| `partial.txt` | 8 | 44 of 48 | 1 | 5.0 s | 9.6 s |

These are few runs, so expect some spread. The longest waits are the second tries. An earlier wording got 47 of 48 on
`partial.txt`, and an almost identical one 20 of 22 on `extend.txt`. Looking early means judging from less, and it shows:

- Lifts: in three of the four misses in `partial.txt`, "Rest 90 sec" got a timer card of its own, because the lifting card
  had none. In the fourth the lifting card grew a "Resting" figure nobody needs.
- Fuel: the typed card said 7.31 l/100 km. The right figure is 7.13, which the whole-page cards had.
- Freelance hours: asked after one line, it offered timers for hours already worked and never added up each client.
- Coffee: the typed card has a timer for each brew already made, all with muddled names.
- Oven: labels such as "bread at".
- With earlier wordings, a line without a price or a time was sometimes counted into an average it should be left out of.
- While a rate is half typed (`$12` on the way to `$120/hr`), a spending card counts it as an expense for a moment.

## First prompt, unseen habits, 3 runs, 26 December 2026

From here on, everything was measured with the first prompt on whole pages. Its cards are in the `first-prompt-*` files.

| Model | As expected | Second tries | Median wait | Longest |
|---|---|---|---|---|
| Claude Sonnet 5.5 | 48 of 48 | 0 | 3.8 s | 5.0 s |
| Kimi K3.2 Flash | 48 of 48 | 0 | 2.9 s | 4.3 s |

"As expected" only means that a card appeared, or didn't, when it should. It says nothing about whether the card is
any good, so every card is in [`results`](results) to read. What we found reading them:

**Sonnet 5.5.** The totals, averages, paces and fuel figures we worked out by hand all matched. Weak spots:

- Baby feeds: the notes show 3 h 15 min between feeds, twice, yet the timer it offers is a round 3 h.
- Exam dates: the bars beside the days left have no meaningful scale. The same exam got 29%, 32% and 36%.
- Seedlings: one run drew a full bar for each plant, and another repeated a caption.
- Coffee: it tracks the ratio but ignores which cup the notes call "great".
- Some averages are shown too precisely, such as 116.67 ml.

**Kimi K3.2 Flash.** Quicker, but it made real mistakes:

- Seedlings: it added a plant's successive heights together (4 cm, then 7 cm, became 11 cm) in two runs of three.
- Freelance hours: it never combined the two entries for one client, and once offered timers for hours already worked.
- Oven: labels such as "bread at at 220 C".

## Choosing a model (first prompt)

Known habits, 2 runs each, through OpenRouter. One afternoon and one connection, so read the waits as rough.
Only the Sonnet 5.5 cards from this comparison were kept.
"Timers" counts the timers drawn; these pages call for at least 12.

| Model | As expected | Second tries | Timers | Median wait | Longest |
|---|---|---|---|---|---|
| GPT-6 Luna | 22 of 24 | 0 | 12 | 2.0 s | 2.9 s |
| Claude Haiku 5.5 | 23 of 24 | 0 | 1 | 2.4 s | 3.4 s |
| DeepSeek V4.1 Flash | 24 of 24 | 1 | 11 | 2.6 s | 3.8 s |
| Kimi K3.2 Flash | 24 of 24 | 1 | 17 | 2.6 s | 8.0 s |
| MiniMax M3.1 Flash | 24 of 24 | 1 | 12 | 2.9 s | 13.1 s |
| GLM 5.3 FlashX | 24 of 24 | 1 | 13 | 3.0 s | 6.8 s |
| **Claude Sonnet 5.5** | 24 of 24 | 0 | 18 | 3.3 s | 4.3 s |
| GPT-6.1 Terra | 24 of 24 | 0 | 14 | 5.0 s | 8.8 s |
| Gemini 3.8 Flash | 24 of 24 | 0 | 18 | 5.4 s | 8.6 s |
| Qwen 3.8 Flash | 23 of 24 | 1 | 11 | 5.6 s | 9.2 s |
| Claude Sonnet 5.6 | 24 of 24 | 0 | 18 | 7.8 s | 11.0 s |
| Mistral 5 Flash | 24 of 24 | 0 | 13 | 9.2 s | 29.8 s |
| Grok 4.7 | 24 of 24 | 0 | 15 | 19.4 s | 38.4 s |

Reasoning was switched off where the model allows it and set to low where it doesn't. Two more Sonnet 5.5 runs on the
same pages gave medians of 3.4 s and 3.7 s, one of them with a second try. Gemini's row is a rerun, because its first
run didn't finish. One sentence about singular captions was added to the prompt after the other rows were measured.

Claude Haiku 5.5 typed through `known.txt` once with a draft of the current prompt: 9 of 9 cards and a median wait of
0.1 s, but one unwanted duplicate and plainer cards.

With prompt caching, a look with the first prompt cost about $0.007 on Sonnet 5.5, averaged over looks that made a card and looks that didn't.

# The game's start (`[Startup]`, `src/game/startup.cpp`)

The user, 2026-12-18: "remove all intro logos, movie, arbitrary loading screen animation at the start of the game.
And remove the massive hitch when the game start screen first appears".

## Numbers

Seconds after the game's process started, from the mod's own log (the `Start-up` lines), on the user's machine: a
4K display at 119.88 Hz, the game borderless (`WindowMode=2`) at 5120x2880. No key was pressed by the test (the
user may have pressed one in the run with the mod off: its movie ended after 83 s and the game closed 6 s after the
title scene began).

| | the game alone (mod off) | the mod, the three switches off | the mod (defaults) |
|---|---|---|---|
| The game's first tick, at | 1.14 | 1.22 | 1.16 |
| Loading ("NOW LOADING"), for | 8.56 | 8.62 | 1.85, not shown |
| The two logos, for | 13.32 | 13.41 | none |
| The movie's scene, for | 92.24 (4.36 wait, 82.96 movie, 4.18 wait) | 111.65 (4.53 wait, 102.14 movie, 4.20 wait) | 0.51 |
| The title scene begins, at | 115.62 | 135.34 | 3.93 |
| The title's menu can be used, at | 118.38 | 138.22 | 6.84 |
| The game stood still (100 ms or more) from the title scene on | never (6 s watched) | never (20 s) | never (20 s) |

The longest single tick from the title scene on is not in these runs: the last `Start-up` line gives it from build
77D20A50 on. Runs of 2026-12-18 10:45 to 10:50, build 8EDF728C; their logs were kept only for the session.

Before this work (build 0133CDDE, the user's own start of 2026-12-18 09:07 with the skip keys pressed): the first
frame 7.7 s after the mod was loaded, the title's menu after about 35 s, and the game stood still for 2.3 s as the
title screen first drew (its 192 deferred contexts took 3.9 s to make; that 10 s held 455 ticks in place of 600).

## What the start is made of

Read from `disgaea5.exe` (Steam build, PE timestamp 0x5C4E7571; `task\others\gamestartup.cpp` in the game's own
names). The scene manager is at `[exe+0xbdfd08]` (`+0` the scene asked for, `+4` the scene that runs).

- **Scene 1, the start-up** (init `exe+0x709fb0`, update `exe+0x70c2b0`). The init queues every data file on the
  loader (`[exe+0xbd7bb0]`: busy byte `+0x702a`, three queues from `+0x3010`); the update does nothing while the
  loader is busy. Then a state machine (the dword at `exe+0x7b58f04`): 0 screen to black, 1 fade in, 2 first logo
  (390 frames; a button ends it), 3 to 5 second logo (410 frames), 6 asks for the movie scene. With no save yet a
  first-start window comes before the logos (`exe+0x7b58f00`); not seen here, the user has a save.
- **The loading takes 8.6 s for 1.9 s of files.** The loader's step (`exe+0x401100`, once a tick, up to 8.3 ms)
  starts a file, asks at once whether it has been read and, when it has not yet, leaves everything for the next
  tick. So a file takes a tick at best, on any disk.
- **Scene 18, the opening movie** (task at `[exe+0x7b59720]`; its states' functions are set at `exe+0x75f990`).
  State 0 (`exe+0x75f410`) asks for the movie's render size and waits 240 frames, then starts the player; 1 plays;
  2 fades out; 3 (`exe+0x75ed40`) frees the player, asks for the game's own render size and waits 240 frames; 4
  fades and ends. The scene after it is in `exe+0x7b59728` (3, the title).
- **The render size.** While the byte at `exe+0x7b55c25` is 0 and the game is not in a window (`WindowMode` 1 or 2,
  the settings' `+0x24`), the game runs borderless at the display's largest mode (7680x4320 here): from its first
  frame, not from the movie on. Only the movie's state 3 sets the byte and asks for the chosen mode and resolution.
  That is why the game's own `SkipMovie=1` (`config.ini`) is no use: it ends the movie's task in state 0, so the
  game stays at the largest mode for the session, with the player not freed.
- **Scene 3, the title** (task at `[exe+0x7b59830]`). Its state 0 is the title's own opening (the logo flies in,
  2.7 s, a button ends it); the menu is state 1. The game makes its 192 deferred contexts as state 0 ends.

## The three switches

All in `[Startup]`, on by default, read at the start only. Each checks the bytes of the game's code it relies on
and leaves the game as it is when they differ; on a game build the mod does not know, none of them does anything.

- **`SkipLogos`**. State 0 of the logo state machine goes to 6 instead of 1: one byte of the game's code
  (`exe+0x70c4d1`). The next tick asks for the movie scene, as the second logo's end does.
- **`SkipMovie`**. The first time the movie's state 0 runs for the play the start-up asked for (`task+0x18c`), it
  hands over to state 3 at once: the game's own "the movie is over", which frees the player and asks for the
  chosen render size. State 3's 240-frame wait ends as soon as that change has been applied (0.26 s here). Once a
  session; a play asked for by the game's scripts is left alone.
- **`FastLoading`**. While the start-up scene loads, the game's ticks are not paced (neither by its 60 Hz timer nor
  by the mod's clock) and their frames are not presented: 1,417 ticks in 1.9 s, as long as the files take. The
  window shows black. Two things are kept as the game has them: the window gets one black frame at the tick it
  always got its first one (with none until the loading was over, the game changed its render size once more
  afterwards), and the ticks keep their pace while the game changes its window or render size, since that code
  counts ticks for time (30 after a resize, 10 between tries). Only the start-up's loading: later loading runs with
  the game.

The players' setup (`tools/setup/Disgaea5ReforgedSetup.cs`) shows them as two boxes under "Game Start", both ticked:
"Skip the logos and loading screen" writes `SkipLogos` and `FastLoading` together, "Skip the opening movie" writes
`SkipMovie`. With the movie kept, the mod draws it (the base game's shows black with sound where Windows'
"Optimizations for windowed games" is on).

## The hitch when the title screen first appeared

It was the mod's own. MinHook's `MH_EnableHook` stops every thread of the process for each hook: 25 to 40 ms a hook
here. The game makes its first deferred context only as the title screen first draws; its 73 function bodies are not
the immediate context's, and the mod hooked each on the spot: 2.3 s in one tick. The same cost at the start: about
100 context functions at device creation (2.6 s), 22 more at the first frame (0.9 s).

- `hooks::Batch` (`src/core/hooks.cpp`): while one lives, `Install` only queues the hook (`MH_QueueEnableHook`); the
  outermost batch's end switches them all on in one stop (`MH_ApplyQueued`). There is one around the DLL's start,
  device creation, the first-frame scan and the scan of each new context.
- `ScanDeferredBodies` (`src/render/d3d11_hooks.cpp`): at device creation the mod makes a deferred context of its
  own, hooks its function bodies in the same batch and lets it go. The game's first one then needs no hook.

Now: 276 hooks in 6 stops, 0.19 s in all (the log's last `Start-up` line); the 192 contexts and their twins are made
in 0.12 s over several ticks, and the game never stands still for 100 ms from the title scene on.

The game alone does not have this hitch: with the mod off (`[Mod] Enable=0`, `[Debug] StartupLog=2`) it never stood
still for 100 ms as its title screen first drew. Without the mod its opening movie is black with sound on this
machine (`docs/FRAMEGEN.md`; the mod is what draws it).

## Measuring it

- **The watch** (`[Debug] StartupLog`, 1 by default; 2 = with `[Mod] Enable=0` too; 0 = off). A thread that reads
  the game's state every millisecond until the title scene has run for 20 s, and hooks nothing. It writes a line for
  every change (`Start-up +3.52 s: logos over  (the phase before: 1.93 s, the loader busy for 1.92 s of it)`), a
  line whenever the game's own clock (`exe+0xbe41d8`, read every tick) stood still for 100 ms or more, and a last
  line with the totals.
- **Pictures** (`[Debug] StartupShots=1`). One small picture a second and one at every change, of what the game is
  about to present, in `Disgaea5-Reforged\startup\`. A picture of a frame that was not presented has "not shown" in
  its name.

## What is left, and what was not tried

- 1.2 s before the game's first tick and 0.4 s more before the start-up scene: the game's own start. 0.5 s in the
  movie's scene: the change to the chosen render size and a 10-frame fade. 2.7 s of the title's own opening, which a
  button ends. None of these is touched.
- Not tried: a first start without a save (the first-start window; the loading before it is hidden, the window
  itself is not), `WindowMode=0` and `1`, a language other than English, `MovieType=0` (Media Foundation; the skip
  acts before the game chooses a player).

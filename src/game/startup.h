#pragma once
// [Startup]: the game's start goes to the title screen without its logos, its opening movie and its loading screen.
//
// How the game starts (disgaea5.exe, Steam build of 2019-01-28; task\others\gamestartup.cpp in its own names):
//   scene 1  queues every data file on the loader and waits for it, then runs a small state machine (the dword at
//            exe+0x7b58f04): 0 screen to black, 1 fade in, 2 first logo (up to 6.5 s; a button ends it), 3-5 second
//            logo (6.8 s), 6 asks for the movie scene;
//   scene 18 the opening movie (task at exe+0x7b59720): state 0 switches the render size for the movie and waits 240
//            frames, then plays; 1 plays; 2 fades out; 3 frees the player, puts the game's render size back and waits
//            another 240 frames; 4 fades and ends;
//   scene 3  the title screen.
// The two 240-frame waits are 4 s each and run only in full screen or borderless (config.ini WindowMode 1 or 2):
// there the game runs borderless at the display's largest mode from its start until the movie is over, and only
// then at the chosen mode and resolution; each wait follows such a change.
//
// SkipLogos  the state machine goes from 0 straight to 6 (one byte of the game's code, checked first).
// SkipMovie  the movie's state 0 hands over to state 3 at once, and state 3's wait ends as soon as the render size
//            is back. Only the play the start-up asks for: a play asked for by the game's scripts is left alone.
//            The game's own SkipMovie key (config.ini) is not used: it ends the task in state 0, which leaves the
//            game at the movie's render size (the display's largest mode instead of the chosen resolution) for the
//            session.
//
// FastLoading  the start-up scene's loading (the "NOW LOADING" screen, 8.9 s) is as long as it is because the loader
//            (exe+0x401100, once a tick) starts a file, asks at once whether it is read and, when it is not yet,
//            leaves everything for the next tick: a file a tick at best, 16.7 ms each on any disk. While that
//            loading runs, the game's ticks are not paced and not presented: it takes as long as the files take,
//            and the loading screen is not shown. Only in the start-up scene: later loading runs with the game.
//            Two things are kept as the game has them. The window gets one frame (black) at the tick it always
//            got its first one: with none until the loading was over, the game changed its render size once more
//            after it (the largest mode again, then the player's; seen 2026-12-18). And while the game changes
//            its window or render size the ticks keep their pace: that code counts ticks for time (30 after each
//            resize, 10 between tries).
//
// The start-up watch: a thread that reads the game's state a thousand times a second until the title screen has
// been up for a while, and writes what happened when to the log ("Start-up +12.3 s: ..."), with every time the game
// stood still and how long. It hooks and changes nothing, so it measures the game with the mod off too
// ([Debug] StartupLog=2 with [Mod] Enable=0).

#include <dxgi.h>

namespace nr::startup {

// At DLL load: starts the watch (the known game build only).
void Init(bool mod_on);
// At device creation: the skips (the known game build only; every site's bytes are checked first).
void Install();
// Once per game frame, before the real Present: [Debug] StartupShots.
void OnGamePresent(IDXGISwapChain* sc);
// Once per game tick, on the game's main thread, as its present function begins ([Startup] FastLoading): what this
// tick is, while the start-up's loading runs.
enum : int {
  kHidden = 1,  // its frame is not presented (HiddenPresent below)
  kFast = 2,    // and it is not paced: the next tick begins at once
};
int Tick();
// A hidden tick's Present: true = the back buffer has been cleared to black and is to be presented (once, so the
// window shows black and not what it happened to hold), false = nothing is presented.
bool HiddenPresent(IDXGISwapChain* sc);

}  // namespace nr::startup

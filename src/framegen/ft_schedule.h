#pragma once

// A copy of Reforged-FrameTech lib/framegen/ft_schedule.h (63a817e, 2026-12-17), unchanged below this note: the
// ports' shared frame schedule. Change it there, not here.

// The frame schedule the ports share: how many frames one game tick gets on a given display, when each goes out and
// which point between two ticks each one shows. Pure arithmetic (no Windows, no D3D), so tests/schedule_test.cpp can
// run it against plain numbers: a pacing rule is judged that way before it goes into a game (docs/PACING.md,
// "Simulate first").
//
// Words. A TICK is one step of the game's logic: 60 a second in most of the ports, 30 or 120 in other games. A FRAME
// is one picture presented. The game's own frame shows the state of its tick (phase 1). An IN-BETWEEN frame shows a
// state between the tick before (phase 0) and this tick (phase 1); it is drawn by the GPU from the tick's own draws.
// The tick rate is never changed: the game's logic, physics and inputs run exactly as before.
//
// Two ways to pace, both served here:
//   TickClock     the "locked" way of UNI2, BBCF, NieR and Disgaea 5: every tick owns a fixed number of frames, sent
//                 out on a clock schedule the mod keeps in place of the game's own timer.
//   Accumulator   the "frame is the unit" way of TEKKEN 8 (and of any engine whose update can be told apart from its
//                 render): the frame rate is free, the tick is stepped from real time, and each frame is drawn at the
//                 phase of its own moment.

#include <algorithm>
#include <cmath>

namespace nr::ft {

struct PlanOptions {
  // Ticks are paced this much slower than the display could take them, so frames never pile up in front of the
  // display (Disgaea 5 and NieR: 0.15 %, i.e. 59.85 ticks a second at 119.88 Hz).
  double slack = 0.0015;
  // The game may run at most this much slower than real time for the sake of one more frame per tick. 119.88 Hz with
  // a 60 Hz tick costs 0.1 % and passes; 100 Hz would cost 17 % and gets no in-between frame.
  double slow_limit = 0.005;
  // 0: as many frames per tick as the display allows. 1: pacing only (the game's frames, evenly spaced, no
  // in-between frame). n: at most n.
  int want_frames_per_tick = 0;
  int max_frames_per_tick = 8;
};

struct Plan {
  double tick_hz = 0;       // the game's logic rate
  double display_hz = 0;    // the display's top refresh rate (exact: 119.88, not 120)
  int frames_per_tick = 1;  // 1: only the game's frame; 2: one in-between frame; 4: three ...
  double tick_s = 0;        // seconds from one tick to the next as the mod paces them
  double frame_s = 0;       // seconds from one frame to the next (tick_s / frames_per_tick)
  double speed = 1;         // the game's speed against real time (1 = exact; 0.9985 = 0.15 % slow)
  // How many refreshes of the display one frame stays up (display_hz * frame_s): 1.0015 at 119.88 Hz with a 60 Hz
  // tick, 1.2 at 144 Hz. lands_on_refreshes: that is a whole number, near enough. When it is not, the frames are
  // evenly spaced by the clock but do not fall on a fixed-refresh display's refreshes: only a variable-refresh
  // display (G-SYNC, FreeSync) shows them evenly. On a fixed-refresh display that does land, the vblank-locked
  // pacing of UNI2 / BBCF / Ginga Force is the tighter reference (docs/PACING.md).
  double refreshes_per_frame = 0;
  bool lands_on_refreshes = false;
  const char* why = "";     // one phrase for the log: why frames_per_tick is what it is
};

// The locked schedule's room for the game's own work. The tick's last frame is the game's own Present; the game
// starts its next tick when that returns, and the next tick's first frame is due one frame later. So the game's tick
// (its CPU work, the recording, and the GPU drawing every frame of the tick) has ONE FRAME's time, not one tick's:
// 8.3 ms of a 16.7 ms tick with two frames per tick, 8.3 ms of a 33.3 ms tick with four. A game whose tick takes
// longer comes late every tick and slows down. Its cure is not a pacing tweak: make the in-between frame cheaper
// (reuse the game frame's shadow maps and other pose-independent passes), ask for fewer frames per tick, or present
// the tick's frames while the next tick's CPU work runs (NieR's "frames in order"; docs/PACING.md).
inline double WorkBudget(const Plan& p) { return p.frame_s; }

inline Plan MakePlan(double tick_hz, double display_hz, const PlanOptions& opt = {}) {
  Plan p;
  p.tick_hz = tick_hz;
  p.display_hz = display_hz;
  if (!(tick_hz > 0)) {
    p.why = "the game's tick rate is not known";
    return p;
  }
  p.tick_s = 1.0 / tick_hz;
  p.frame_s = p.tick_s;
  if (!(display_hz > 0)) {
    p.why = "the display's refresh rate is not known";
    return p;
  }

  // The most frames a tick can have without slowing the game more than slow_limit.
  int fit = static_cast<int>(std::floor(display_hz * (1.0 + opt.slow_limit) / tick_hz));
  if (fit < 1) {
    p.why = "the display refreshes slower than the game ticks";
    p.refreshes_per_frame = display_hz * p.frame_s;
    return p;  // (nothing to pace to: the game's own timing stays)
  }
  // (std::min)(...), in brackets: <windows.h> without NOMINMAX has macros named min and max (a plain D3D9 build).
  int n = (std::min)(fit, (std::max)(1, opt.max_frames_per_tick));
  if (opt.want_frames_per_tick > 0 && opt.want_frames_per_tick < n) {
    n = opt.want_frames_per_tick;
    p.why = n == 1 ? "pacing only" : "as asked";
  } else if (n == 1) {
    p.why = "the display has no room for a frame between two ticks";
  } else {
    p.why = "as many as the display takes";
  }

  p.frames_per_tick = n;
  p.tick_s = (std::max)(1.0 / tick_hz, n / display_hz * (1.0 + opt.slack));
  p.frame_s = p.tick_s / n;
  p.speed = (1.0 / tick_hz) / p.tick_s;
  p.refreshes_per_frame = display_hz * p.frame_s;
  const double whole = std::round(p.refreshes_per_frame);
  p.lands_on_refreshes = whole >= 1.0 && std::fabs(p.refreshes_per_frame - whole) <= opt.slow_limit + opt.slack;
  return p;
}

// Frame k of a tick's n frames (k = 0 goes out first; k = n - 1 is the game's own frame).
// Phase: where between the tick before (0) and this tick (1) frame k is drawn. With n = 2: 0.5, 1. With n = 4:
// 0.25, 0.5, 0.75, 1. Everything in one frame uses the one phase (camera, objects, sprites, effects, the motion
// vectors handed to DLAA): a second phase anywhere shows as shake between the parts.
inline double Phase(int k, int n) { return static_cast<double>(k + 1) / static_cast<double>(n); }
inline bool IsGameFrame(int k, int n) { return k == n - 1; }
// When frame k goes out, counted from the tick's moment (TickClock::due).
inline double Offset(const Plan& p, int k) { return p.frame_s * k; }

// ---- the locked schedule ------------------------------------------------------------------------------------------
// One instance on the render thread. All times in seconds on one monotonic clock (ft::Now()).
//
//   at the game's Present, the tick's frames ready to be drawn or already drawn:
//     double t0 = clock.Begin(Now());
//     for k in 0 .. n-1: WaitUntil(t0 + Offset(plan, k)), present frame k (the last one is the game's own Present)
//     clock.End(plan);
//
// Present is never trusted to wait for the display: under G-SYNC it can return at once (Disgaea 5 ran at nine times
// its speed that way). The clock alone decides when a tick may go on.
struct TickClock {
  double due = 0;         // when this tick's first frame goes out; 0: no schedule yet
  unsigned late = 0;      // ticks that reached their moment too late (the schedule started over)
  unsigned bare = 0;      // ticks paced without a Present (PaceBare)
  double late_s = 0.00025;  // a tick later than this past its moment starts the schedule over

  // Returns the moment of the tick's first frame. A tick that comes too late restarts the schedule at `now`
  // (catching up would bunch frames; the game has slowed down already).
  double Begin(double now) {
    if (due == 0) {
      due = now;
    } else if (now > due + late_s) {
      ++late;
      due = now;
    }
    return due;
  }
  void End(const Plan& p) { due += p.tick_s; }

  // A tick in which the game presents nothing (a movie the OS draws, a loading screen that skips Present): the
  // game's own timer is switched off while the mod paces, so the clock has to hold these ticks too, or the game
  // runs as fast as the CPU allows. Returns the moment to wait for (<= now: do not wait).
  double BeginBare(double now, const Plan& p) {
    if (due == 0 || now > due + p.tick_s) due = now;
    const double wait_for = due;
    due += p.tick_s;
    ++bare;
    return wait_for;
  }

  void Reset() { due = 0; }  // 120 FPS switched off or on, the display changed, a resize
};

// ---- the free schedule --------------------------------------------------------------------------------------------
// The engine renders at any rate; the game's step is called from here, tick_hz times a second of real time.
//
//   every engine frame:   int steps = acc.Advance(dt, 1.0 / tick_hz);
//                         for (i < steps) { game_step(); shift every blended item: prev = cur, cur = new; }
//                         alpha = acc.Alpha(1.0 / tick_hz);      // once per frame, for every hook
//
// The phase is the accumulator's leftover: the time this frame is past the last tick's BOUNDARY, not past when the
// step happened to run. Measured from when the step ran, motion goes uneven at every rate that is not a multiple
// of the tick rate (at 90 FPS the shown state moves 11.1, 5.6, 16.7 ms a frame). The screen shows the state between
// the last two steps: one tick behind on purpose, which is what buys even spacing.
struct Accumulator {
  double accum = 0;
  int max_steps = 1;  // steps one frame may run. 1: below tick_hz the game slows down, as it does on its own

  int Advance(double dt, double step) {
    if (!(dt > 0)) dt = 0;
    if (dt > 10.0) dt = 10.0;  // (a debugger stop, a long load)
    accum += dt;
    int steps = 0;
    while (accum >= step && steps < max_steps) {
      accum -= step;
      ++steps;
    }
    if (accum > step) accum = step;  // could not keep up: slow down instead of saving the time up
    return steps;
  }
  double Alpha(double step) const { return std::clamp(accum / step, 0.0, 1.0); }
  void Reset(double step) { accum = step; }  // a fight starts, the feature is switched on: step right away
};

// ---- small helpers the ports all needed ---------------------------------------------------------------------------
// A move farther than this in one tick is a cut, a teleport or another object: shown where the game has it.
// In GAME PIXELS of a nominal 1280x720 screen, both axes scaled alike (an unscaled NDC limit was 19 px across but
// only 11 px down, and fast jumps ran at 60: docs/PAIRING.md).
constexpr double kMaxJumpPx = 64.0;
// A sprite that stood still this many ticks and then moves is a step (a cursor to the next row), not a slide.
constexpr int kRestTicks = 4;

}  // namespace nr::ft

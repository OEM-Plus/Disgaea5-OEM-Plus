// Presentation of the in-between frame, the F9 switch, the display check and the game's own 60 Hz timer.
//
// At the game's Present the tick's frame is in the back buffer. It is copied aside and the tick's work on the
// immediate context is done again, with this tick's twins in place of the lists recorded this tick (into the game's
// own targets, which the next tick draws over from scratch): that is the in-between frame. It is presented at the
// tick's moment, the game's frame is copied back, and the game's own Present follows half a tick later.
//
// Pacing is the mod's own while 120 FPS is on, by the clock: Present is not trusted to wait for the display (in
// Disgaea 5 on the user's PC it returned at once, and the game ran at nine times its speed). The schedule is the
// ports' shared one (ft_schedule.h, PlanFor below): a tick every 1/60 s, the game's own speed, on every display; only
// where the display's refreshes are the limit (two frames a tick at 119.88 or 120 Hz, one at 60) a hair slower
// (kSlack), so frames never come faster than the display shows them. A display of 120 Hz or more has room for the
// in-between frame; below that the game's frames go out alone. The game's own timer wait is skipped meanwhile; a
// tick in which the game presents nothing (its present function skips Present while the opening movie plays: Media
// Foundation draws the movie into the window) is held to the same schedule by the clock instead. A tick whose
// immediate context did something that cannot be done again shows its own frame twice.
//
// With 120 FPS off the clock goes on pacing the game ([Fixes] FramePacing): the game's frame goes out at the tick's
// moment, on the same schedule, and the game's timer wait stays skipped. The game's own wait (a waitable timer whose
// period it adapts) spaced its frames unevenly, and a variable-refresh display shows each frame the moment it is
// presented: the camera hitched at 60 and was smooth at 120 (the user, 2026-12-17). Caladrius's mod replaced its
// game's 60 FPS limiter the same way (Reforged-FrameTech PLAYBOOK P-9).

#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/hooks.h"
#include "core/hotkey.h"
#include "core/log.h"
#include "framegen/fg_internal.h"
#include "framegen/ft_schedule.h"
#include "game/startup.h"
#include "main.h"
#include "render/d3d11_hooks.h"
#include "render/movie_play.h"

namespace nr::fg {

LONGLONG Qpc() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
double Ms(LONGLONG d) {
  static const LONGLONG f = [] {
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    return q.QuadPart;
  }();
  return static_cast<double>(d) * 1000.0 / static_cast<double>(f);
}

namespace {

using render::ModScope;

bool g_switch_on = true;     // F9 (starts on; [FrameGen] Enable=0 keeps it all off)
std::atomic<bool> g_pace{false};  // the game's timer wait is skipped: the mod's clock paces it (at 120 or at 60)
bool g_hooked = false;            // the game's present function is hooked (without it the game's wait stays)
int g_hz = 0;                // the display's refresh rate (whole Hz), 0: not known
double g_exact_hz = 0;       // the same, exactly (119.88...)
ULONGLONG g_hz_checked = 0;
const char* g_off_reason = "starting";

constexpr double kSlack = 0.0015;  // where the display is the limit, ticks come this much slower than it shows them
constexpr double kLateMs = 0.25;   // a tick later than this past its moment starts the schedule over
ft::Plan g_plan = ft::MakePlan(60.0, 0.0);  // how the ticks are paced now (PlanFor; 1/60 s until the display is known)
double g_due = 0;                  // QPC: when this tick's in-between frame goes out (0: no schedule)
LONGLONG g_game_call = 0;          // QPC: the game's own Present was called
bool g_paced = false;              // the mod paced the tick during the game's present function
bool g_hide_tick = false;          // [Startup] FastLoading: this tick's frame is not presented
bool g_fast_tick = false;          // and it is not paced

ID3D11Texture2D* g_hold = nullptr;  // the game's frame while the in-between frame is presented
D3D11_TEXTURE2D_DESC g_hold_desc{};

IDXGIDevice1* g_dxgi = nullptr;
UINT g_saved_latency = 0;

struct {
  uint32_t ticks = 0, shown = 0, doubled = 0, late = 0, bare = 0;
  const char* doubled_why = "";
  double wait_ms = 0, between_ms = 0, game_ms = 0;  // summed: the clock's waits, the two Presents
  // The GPU done with the in-between frame, against its moment (a variable-refresh display shows a frame when both
  // have come): ticks measured, of them done after the moment, how far after (summed, worst), how far before
  // (summed), and the change from one tick to the next (summed: uneven spacing on the display).
  uint32_t gpu_n = 0, gpu_late = 0;
  double gpu_late_ms = 0, gpu_worst_ms = 0, gpu_early_ms = 0, gpu_change_ms = 0;
  HRESULT odd_hr = S_OK;                            // a Present that did not return S_OK
  uint32_t odd_n = 0;
  ULONGLONG since = 0;
} g_stats;

// 120 FPS off: the game's frames, one a tick: how far apart their Presents were called.
struct {
  LONGLONG last = 0;
  uint32_t n = 0, over20 = 0, under13 = 0;
  double sum = 0, sumsq = 0, lo = 1e9, hi = 0;
} g_sixty;

double Qpf() {
  static const double f = [] {
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    return static_cast<double>(q.QuadPart);
  }();
  return f;
}

// Sleeps (not spins) until shortly before t, then spins: the CPU stays free for the game's own threads.
void WaitUntil(double t) {
  static const HANDLE timer =
      CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  for (;;) {
    const double left_ms = (t - static_cast<double>(Qpc())) * 1000.0 / Qpf();
    if (left_ms <= 0) return;
    if (left_ms > 1.5) {
      if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>((left_ms - 1.0) * 10000.0);
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, 100);
      } else {
        Sleep(1);
      }
    } else {
      YieldProcessor();
    }
  }
}

// The refresh rate of the display the game is on: exact (QueryDisplayConfig), else whole Hz; 0 if not known.
double RefreshOf(IDXGISwapChain* sc) {
  IDXGIOutput* out = nullptr;
  if (FAILED(sc->GetContainingOutput(&out)) || !out) return 0;
  DXGI_OUTPUT_DESC d{};
  out->GetDesc(&d);
  out->Release();
  UINT32 np = 0, nm = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) == ERROR_SUCCESS && np > 0) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) == ERROR_SUCCESS) {
      for (UINT32 i = 0; i < np; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        const DISPLAYCONFIG_RATIONAL& r = paths[i].targetInfo.refreshRate;
        if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS && wcscmp(src.viewGdiDeviceName, d.DeviceName) == 0 &&
            r.Denominator != 0 && r.Numerator != 0) {
          return static_cast<double>(r.Numerator) / static_cast<double>(r.Denominator);
        }
      }
    }
  }
  DEVMODEW dm{};
  dm.dmSize = sizeof(dm);
  if (!EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) return 0;
  return static_cast<double>(dm.dmDisplayFrequency);
}

// The schedule on a display of `hz` (0: not known): two frames a tick, the in-between frame and the game's, where
// 120 FPS is wanted and the display has room for both; else the game's frame alone. A tick lasts 1/60 s, and only
// longer where the display could not show the tick's frames sooner (119.88 Hz with two frames: 16.708 ms).
// The schedule before this counted a tick as a whole number of refreshes: three at 165 Hz, two at 100 and at 90 Hz,
// and the game ran at 92, 83 and 75 % of its speed on those displays, at 60 FPS too (found 2026-12-18 from the
// numbers, then in fgtest with [FrameGen] TestDisplayHz: 549, 499 and 449 ticks in 10 s).
ft::Plan PlanFor(double hz, bool between) {
  ft::PlanOptions o;
  o.slack = kSlack;
  o.max_frames_per_tick = 2;  // (the mirror records one in-between frame a tick, halfway)
  o.want_frames_per_tick = between ? 2 : 1;
  return ft::MakePlan(60.0, hz, o);
}

// QPC ticks from one tick to the next while paced.
double TickPeriod() { return g_plan.tick_s * Qpf(); }

// A game frame going out with 120 FPS off (its Present about to be called).
void NoteSixty() {
  const LONGLONG now = Qpc();
  if (g_sixty.last) {
    const double ms = Ms(now - g_sixty.last);
    if (ms < 250) {  // (not a pause: a load, the window in the background)
      ++g_sixty.n;
      g_sixty.sum += ms;
      g_sixty.sumsq += ms * ms;
      g_sixty.lo = std::min(g_sixty.lo, ms);
      g_sixty.hi = std::max(g_sixty.hi, ms);
      if (ms > 20) ++g_sixty.over20;
      if (ms < 13) ++g_sixty.under13;
    }
  }
  g_sixty.last = now;
}

void NotePresent(HRESULT hr) {
  if (hr == S_OK) return;
  g_stats.odd_hr = hr;
  ++g_stats.odd_n;
}

void SetLatency(bool ours) {
  if (!g_dxgi) return;
  if (ours) {
    const int want = Settings().fg_frame_latency;
    if (want <= 0) return;
    if (!g_saved_latency && FAILED(g_dxgi->GetMaximumFrameLatency(&g_saved_latency))) g_saved_latency = 3;
    g_dxgi->SetMaximumFrameLatency(static_cast<UINT>(want));
  } else if (g_saved_latency) {
    g_dxgi->SetMaximumFrameLatency(g_saved_latency);
    g_saved_latency = 0;
  }
}

// Decides at the tick's end whether the next tick is followed; logs every change.
void Decide(IDXGISwapChain* sc) {
  const Config& cfg = Settings();
  static bool f9_down = false;
  if (HotkeyPressed(cfg.hk_framegen, f9_down) && cfg.framegen) {
    g_switch_on = !g_switch_on;
    NR_INFO("120 FPS: switched %s (%s)", g_switch_on ? "on" : "off", HotkeyName(cfg.hk_framegen).c_str());
  }
  static bool dump_down = false;
  if (HotkeyPressed(cfg.hk_framegen_dump, dump_down) ||
      (cfg.fg_dump_at_tick > 0 && g.tick.load() == static_cast<uint32_t>(cfg.fg_dump_at_tick))) {
    if (Live()) RequestDump();
  }
  const ULONGLONG now = GetTickCount64();
  if (now - g_hz_checked > 2000) {
    g_hz_checked = now;
    const bool test = cfg.fg_test_hz > 0;
    const double hz = test ? cfg.fg_test_hz : RefreshOf(sc);
    if (static_cast<int>(hz * 100.0 + 0.5) != static_cast<int>(g_exact_hz * 100.0 + 0.5)) {
      const ft::Plan p = PlanFor(hz, true);
      NR_INFO("120 FPS: the display runs at %.3f Hz%s: %s", hz,
              test ? " ([FrameGen] TestDisplayHz: not the display's own rate)" : "",
              p.frames_per_tick >= 2 ? "room for the in-between frame" : p.why);
    }
    g_exact_hz = hz;
    g_hz = static_cast<int>(hz + 0.5);
  }
  const char* reason = nullptr;
  if (!cfg.framegen) reason = "[FrameGen] Enable=0";
  else if (!g_switch_on) reason = "switched off";
  else if (!(g_exact_hz > 0)) reason = "the display's refresh rate is not known";
  else if (PlanFor(g_exact_hz, true).frames_per_tick < 2) reason = "the display runs below 120 Hz";
  else if (!g.imm) reason = "no device";
  const bool live = reason == nullptr;
  g_plan = PlanFor(g_exact_hz, live);  // (for the ticks from here on, like `live` itself)
  // (at 120 as it always was; with a test display rate the clock paces without the game's limiter, in fgtest)
  const bool pace = live || ((g_hooked || cfg.fg_test_hz > 0) && g.imm && cfg.fix_frame_pacing);
  if (pace != g_pace.load()) {
    SetLatency(pace);
    g_due = 0;
    if (!live) {
      NR_INFO(pace ? "60 FPS: the mod's clock paces the game, a tick every %.3f ms ([Fixes] FramePacing)"
                   : "60 FPS: the game's own timer paces it ([Fixes] FramePacing=0)",
              TickPeriod() * 1000.0 / Qpf());
    }
    g_sixty = {};
    g_stats = {};
    g_stats.since = now;
  }
  if (live != Live()) {
    g_epoch.fetch_add(1);
    g_live.store(live);
    g_due = 0;
    g_sixty = {};
    if (live) {
      NR_INFO("120 FPS on: an in-between frame every tick, the display at %.3f Hz, a tick every %.3f ms (the mod "
              "paces the game in place of its 60 Hz timer); F9 switches it off",
              g_exact_hz, TickPeriod() * 1000.0 / Qpf());
    } else {
      NR_INFO("120 FPS off: %s%s", reason, pace ? "; the mod's clock still paces the game at 60 ([Fixes] FramePacing)" : "");
    }
    g_stats = {};
    g_stats.since = now;
  }
  g_off_reason = reason ? reason : "";
  g_pace.store(pace);
}

bool EnsureHold(ID3D11Texture2D* bb) {
  D3D11_TEXTURE2D_DESC d;
  bb->GetDesc(&d);
  if (g_hold && g_hold_desc.Width == d.Width && g_hold_desc.Height == d.Height && g_hold_desc.Format == d.Format &&
      g_hold_desc.SampleDesc.Count == d.SampleDesc.Count && g_hold_desc.ArraySize == d.ArraySize) {
    return true;
  }
  if (g_hold) g_hold->Release();
  g_hold = nullptr;
  D3D11_TEXTURE2D_DESC h = d;
  h.Usage = D3D11_USAGE_DEFAULT;
  h.BindFlags = 0;
  h.CPUAccessFlags = 0;
  h.MiscFlags = 0;
  if (FAILED(g.device->CreateTexture2D(&h, nullptr, &g_hold)) || !g_hold) {
    NR_WARN("120 FPS: cannot make the %ux%u hold texture", d.Width, d.Height);
    g_hold = nullptr;
    return false;
  }
  g_hold_desc = h;
  return true;
}

// ---- the GPU's clock (NieR-Reforged fg_pacing.cpp): when the GPU got past a point of the command stream, to the
// microsecond. A fence value is signaled there (render thread) and a thread of ours notes when each completes.
constexpr uint32_t kClockRing = 1024;
struct GpuClock {
  ID3D11Fence* fence = nullptr;
  ID3D11DeviceContext4* ctx = nullptr;
  HANDLE done_event = nullptr, wake = nullptr;
  uint64_t next = 0;
  std::atomic<uint64_t> issued{0}, seen{0};
  std::atomic<LONGLONG> at[kClockRing];
  bool tried = false, ok = false;
} g_clock;

DWORD WINAPI ClockThread(void*) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  for (;;) {
    const uint64_t want = g_clock.seen.load(std::memory_order_relaxed) + 1;
    if (want > g_clock.issued.load(std::memory_order_acquire)) {
      WaitForSingleObject(g_clock.wake, 100);
      continue;
    }
    uint64_t done = g_clock.fence->GetCompletedValue();
    if (done < want) {
      if (FAILED(g_clock.fence->SetEventOnCompletion(want, g_clock.done_event))) {
        Sleep(1);
        continue;
      }
      WaitForSingleObject(g_clock.done_event, 100);
      done = g_clock.fence->GetCompletedValue();
      if (done < want) continue;
    }
    const LONGLONG now = Qpc();
    const uint64_t last = std::min(done, g_clock.issued.load(std::memory_order_acquire));
    for (uint64_t v = want; v <= last; ++v) g_clock.at[v % kClockRing].store(now, std::memory_order_relaxed);
    g_clock.seen.store(last, std::memory_order_release);
  }
}

bool ClockReady() {
  if (g_clock.tried) return g_clock.ok;
  g_clock.tried = true;
  ID3D11Device5* dev5 = nullptr;
  if (SUCCEEDED(g.device->QueryInterface(IID_PPV_ARGS(&dev5))) && dev5) {
    if (FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_clock.fence)))) g_clock.fence = nullptr;
    dev5->Release();
  }
  if (g_clock.fence && FAILED(g.imm->QueryInterface(IID_PPV_ARGS(&g_clock.ctx)))) g_clock.ctx = nullptr;
  g_clock.done_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_clock.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_clock.ok = g_clock.fence && g_clock.ctx && g_clock.done_event && g_clock.wake;
  if (g_clock.ok) {
    HANDLE thread = CreateThread(nullptr, 0, ClockThread, nullptr, 0, nullptr);
    g_clock.ok = thread != nullptr;
    if (thread) CloseHandle(thread);
  }
  if (!g_clock.ok) NR_WARN("120 FPS: no fence to time the GPU with (D3D11.4): the GPU's timing is not measured");
  return g_clock.ok;
}

// A point in the game's command stream (render thread; the next Flush or Present sends it). 0: no clock.
uint64_t ClockMark() {
  if (!ClockReady()) return 0;
  const uint64_t v = g_clock.next + 1;
  if (FAILED(g_clock.ctx->Signal(g_clock.fence, v))) return 0;
  g_clock.next = v;
  g_clock.issued.store(v, std::memory_order_release);
  SetEvent(g_clock.wake);
  return v;
}

// When the GPU got past the mark (0: not yet, or not known).
LONGLONG ClockAt(uint64_t mark) {
  if (!mark || g_clock.seen.load(std::memory_order_acquire) < mark || g_clock.next - mark >= kClockRing - 1) return 0;
  return g_clock.at[mark % kClockRing].load(std::memory_order_relaxed);
}

// In-between frames waiting for the GPU's word: their mark and moment.
struct Pending {
  uint64_t mark;
  double due;
};
Pending g_gpu_wait[64];
uint32_t g_gpu_head = 0, g_gpu_tail = 0;
double g_gpu_prev = 0;
bool g_gpu_have_prev = false;

void NoteGpu() {
  while (g_gpu_tail != g_gpu_head) {
    const Pending& p = g_gpu_wait[g_gpu_tail % 64];
    const LONGLONG at = ClockAt(p.mark);
    if (!at) break;
    ++g_gpu_tail;
    const double x = (static_cast<double>(at) - p.due) * 1000.0 / Qpf();  // + : done after the moment
    if (x < -100 || x > 100) continue;
    ++g_stats.gpu_n;
    if (x > 0) {
      ++g_stats.gpu_late;
      g_stats.gpu_late_ms += x;
      g_stats.gpu_worst_ms = std::max(g_stats.gpu_worst_ms, x);
    } else {
      g_stats.gpu_early_ms -= x;
    }
    const double shown = std::max(0.0, x);  // (how late it reaches the display)
    if (g_gpu_have_prev) g_stats.gpu_change_ms += std::fabs(shown - g_gpu_prev);
    g_gpu_prev = shown;
    g_gpu_have_prev = true;
  }
}

// 120 FPS off: how evenly the game's frames went out, and what paced them.
void LogSixty(ULONGLONG now) {
  if (g_sixty.n >= 2) {
    const double n = g_sixty.n, mean = g_sixty.sum / n;
    const double sd = std::sqrt(std::max(0.0, g_sixty.sumsq / n - mean * mean));
    char paced[160] = "";
    if (g_pace.load()) {
      snprintf(paced, sizeof(paced), "; a tick waited %.2f ms for its moment, %u late ticks, %u ticks without a Present",
               g_stats.ticks ? g_stats.wait_ms / g_stats.ticks : 0.0, g_stats.late, g_stats.bare);
    }
    NR_INFO("60 FPS (%s): %u frames in %.1f s, %.2f ms apart on average (spread %.2f ms, %.2f to %.2f ms; %u over "
            "20 ms, %u under 13 ms)%s",
            g_pace.load() ? "paced by the mod's clock" : "paced by the game's timer", g_sixty.n,
            (now - g_stats.since) / 1000.0, mean, sd, g_sixty.lo, g_sixty.hi, g_sixty.over20, g_sixty.under13, paced);
  }
  const LONGLONG last = g_sixty.last;
  g_sixty = {};
  g_sixty.last = last;
  g_stats = {};
  g_stats.since = now;
}

void LogStats() {
  const ULONGLONG now = GetTickCount64();
  if (now - g_stats.since < 10000) return;
  if (!Live()) {
    LogSixty(now);
    return;
  }
  const MirrorStats m = TakeStats();
  const double n = g_stats.ticks ? g_stats.ticks : 1;
  NR_INFO("120 FPS: %u ticks in %.1f s: %u in-between frames, %u doubled%s%s; lists %u (twins %u, given up %u%s%s); "
          "draws %u (interpolated %u, new %u, cut %u), sprites %u (interpolated %u, unpaired %u of which moved with their "
          "neighbours %u; steps from rest %u)",
          g_stats.ticks, (now - g_stats.since) / 1000.0, g_stats.shown, g_stats.doubled,
          g_stats.doubled ? ": " : "", g_stats.doubled ? g_stats.doubled_why : "", m.lists, m.twins, m.abandoned,
          *m.last_abandon ? ": " : "", m.last_abandon, m.draws, m.lerped, m.draws_new, m.jumps, m.sprites, m.sprites_lerped, m.unpaired,
          m.shifted, m.steps);
  NR_INFO("120 FPS timing of the game's work: 3D draws paired with a record 2 ticks old %u, older %u; lists begun "
          "against the tick before's records %u, against older ones (begun before that tick was filed) %u, other %u; "
          "lists run a tick after they were finished %u; shared transforms paired again for a later draw %u; figure "
          "pieces placed at the Present %u, of them moved with this tick's movement %u (paired there %u); 3D parts "
          "with no record of the tick before placed at the Present %u, transforms placed there by the camera %u, "
          "moving on their own %u",
          m.gap2, m.gap3, m.span1, m.span2, m.span_other, m.lists_next + m.lists_later, m.repaired, m.late,
          m.late_settled, m.late_paired, m.late3d, m.late3d_placed, m.late3d_moving);
  char odd[64] = "";
  if (g_stats.odd_n) {
    snprintf(odd, sizeof(odd), "; %u Presents returned 0x%08X", g_stats.odd_n, static_cast<unsigned>(g_stats.odd_hr));
  }
  NR_INFO("120 FPS pacing: %u late ticks, %u ticks without a Present; a tick waited %.2f ms for its moment; Present "
          "took %.2f ms (in-between) and %.2f ms (game's)%s",
          g_stats.late, g_stats.bare, g_stats.wait_ms / n, g_stats.between_ms / n, g_stats.game_ms / n, odd);
  if (g_stats.gpu_n) {
    const double gn = g_stats.gpu_n, early_n = g_stats.gpu_n - g_stats.gpu_late;
    NR_INFO("120 FPS GPU: of %u in-between frames, %u done after their moment (by %.2f ms on average, %.2f ms at "
            "worst), the rest %.2f ms before it on average; their lateness changed by %.2f ms a tick on average",
            g_stats.gpu_n, g_stats.gpu_late, g_stats.gpu_late ? g_stats.gpu_late_ms / g_stats.gpu_late : 0.0,
            g_stats.gpu_worst_ms, early_n ? g_stats.gpu_early_ms / early_n : 0.0,
            g_stats.gpu_n > 1 ? g_stats.gpu_change_ms / (gn - 1) : 0.0);
  }
  g_stats = {};
  g_stats.since = now;
}

// ---- the game's present + frame limiter (disgaea5.exe 0x1408867d0) --------------------------------------------------
// rcx = the renderer; byte +0x17c = wait on its timer after Present (= !NoUseFrameRateWaitTimer), +0x17d = VSync.
using Limiter_t = uint64_t(__fastcall*)(void*, void*, void*, void*);
Limiter_t o_Limiter = nullptr;
constexpr uintptr_t kLimiterRva = 0x8867d0;
constexpr ptrdiff_t kTimerWaitFlag = 0x17c;

// A tick the game did not present: held to the schedule by the clock (one tick period from the last).
void PaceBare() {
  const double period = TickPeriod();
  const double now = static_cast<double>(Qpc());
  if (g_due == 0 || now > g_due + period) {
    g_due = now;
  } else {
    WaitUntil(g_due);
  }
  g_due += period;
  ++g_stats.bare;
}

uint64_t __fastcall Limiter_Hook(void* self, void* a, void* b, void* c) {
  const uint32_t presents = movie::GamePresents();
  const int loading = self ? startup::Tick() : 0;
  g_hide_tick = (loading & startup::kHidden) != 0;
  g_fast_tick = (loading & startup::kFast) != 0;
  if (g_fast_tick) {
    // The start-up's loading: neither the game's timer nor the mod's clock holds the tick (and Present_Hook does
    // not present it). The loader takes up a file a tick at best, so a tick's length is the loading's speed.
    uint8_t* wait = static_cast<uint8_t*>(self) + kTimerWaitFlag;
    const uint8_t saved = *wait;
    *wait = 0;
    const uint64_t r = o_Limiter(self, a, b, c);
    *wait = saved;
    return r;
  }
  if (!self || !g_pace.load(std::memory_order_relaxed)) {
    const uint64_t r = o_Limiter(self, a, b, c);
    if (movie::GamePresents() == presents) movie::OnTickWithoutPresent();
    return r;
  }
  uint8_t* wait = static_cast<uint8_t*>(self) + kTimerWaitFlag;
  const uint8_t saved = *wait;
  *wait = 0;
  g_paced = false;
  const uint64_t r = o_Limiter(self, a, b, c);
  *wait = saved;
  if (!g_paced && g_pace.load(std::memory_order_relaxed)) PaceBare();
  if (movie::GamePresents() == presents) movie::OnTickWithoutPresent();  // (a movie: the mod draws it)
  return r;
}

}  // namespace

void OnDevice(ID3D11Device* device, ID3D11DeviceContext* immediate) {
  if (g.device == device) return;
  g.device = device;
  g.imm = immediate;
  if (g_dxgi) g_dxgi->Release();
  g_dxgi = nullptr;
  device->QueryInterface(IID_PPV_ARGS(&g_dxgi));
}

void InstallLimiterHook() {
  static bool done = false;
  if (done) return;
  done = true;
  if (!Game().known_build) {
    NR_WARN("120 FPS: unknown game build; the game's 60 Hz timer stays on (ticks may run slow)");
    return;
  }
  auto* fn = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + kLimiterRva;
  static const uint8_t kExpect[] = {0x48, 0x8b, 0xc4, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
                                    0x41, 0x57, 0x48, 0x81, 0xec, 0x80, 0x01, 0x00, 0x00};
  if (memcmp(fn, kExpect, sizeof(kExpect)) != 0) {
    NR_WARN("120 FPS: the game's present function is not where it was; its 60 Hz timer stays on");
    return;
  }
  if (hooks::Install(fn, &Limiter_Hook, &o_Limiter, "present + frame limiter (exe+0x8867d0)")) {
    g_hooked = true;
    NR_INFO("120 FPS: the game's frame limiter is hooked");
  }
}

void BeforeGamePresent(IDXGISwapChain* sc, UINT* sync_interval, UINT flags) {
  if (flags & DXGI_PRESENT_TEST) return;
  const uint32_t tick = g.tick.load(std::memory_order_relaxed);
  SettleLate(tick);
  EndTickHistory(tick);
  const bool live = Live();  // as it was for this tick's recordings
  g_game_call = 0;
  if (g_fast_tick) {
    // [Startup] FastLoading: no wait, no in-between frame; what the tick drew goes to the GPU and is not shown.
    g_due = 0;
    if (g.imm) {
      const ModScope mod;
      g.imm->Flush();
    }
  } else if (live && !g_hide_tick && g.imm && g.device) {
    const ModScope mod;
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb && EnsureHold(bb)) {
      g.imm->CopyResource(g_hold, bb);
      const char* blocker = ReplayBlocker();
      const bool between = !blocker && ReplayLists() > 0;
      if (between) {
        Replay();
        ++g_stats.shown;
      } else {
        ++g_stats.doubled;
        g_stats.doubled_why = blocker ? blocker : "no lists";
      }
      DumpBetween(bb);
      const uint64_t mark = between ? ClockMark() : 0;  // (the in-between frame drawn)
      g.imm->Flush();  // (the GPU draws it while the clock waits)

      // The in-between frame at the tick's moment, the game's frame half a tick later.
      const double period = TickPeriod();
      const double now = static_cast<double>(Qpc());
      if (g_due == 0 || now > g_due + kLateMs * Qpf() / 1000.0) {
        if (g_due != 0) ++g_stats.late;
        g_due = now;
      } else if (now < g_due) {
        g_stats.wait_ms += (g_due - now) * 1000.0 / Qpf();
        WaitUntil(g_due);
      }
      if (mark && g_gpu_head - g_gpu_tail < 64) g_gpu_wait[g_gpu_head++ % 64] = {mark, g_due};
      NoteGpu();
      const UINT sync = static_cast<UINT>(Settings().fg_vsync);
      const LONGLONG t0 = Qpc();
      NotePresent(sc->Present(sync, 0));
      g_stats.between_ms += Ms(Qpc() - t0);
      g.imm->CopyResource(bb, g_hold);
      DumpGameFrame(g_hold, between);
      WaitUntil(g_due + period / 2);
      g_due += period;
      *sync_interval = sync;
      ++g_stats.ticks;
      g_game_call = Qpc();
      g_paced = true;
    }
    if (bb) bb->Release();
  } else if (g_pace.load(std::memory_order_relaxed) && g.imm) {
    // 120 FPS off, paced by the clock ([Fixes] FramePacing): the game's frame at the tick's moment.
    {
      const ModScope mod;
      g.imm->Flush();  // (the GPU draws it while the clock waits)
    }
    const double period = TickPeriod();
    const double now = static_cast<double>(Qpc());
    if (g_due == 0 || now > g_due + kLateMs * Qpf() / 1000.0) {
      if (g_due != 0) ++g_stats.late;
      g_due = now;
    } else if (now < g_due) {
      g_stats.wait_ms += (g_due - now) * 1000.0 / Qpf();
      WaitUntil(g_due);
    }
    g_due += period;
    *sync_interval = static_cast<UINT>(Settings().fg_vsync);
    ++g_stats.ticks;
    g_paced = true;
    NoteSixty();
  } else {
    g_due = 0;
    NoteSixty();
  }
  ReleaseRuns();
  g.tick.fetch_add(1, std::memory_order_relaxed);
  Decide(sc);
  LogStats();
}

bool SkipsPresent() { return g_hide_tick; }

void AfterGamePresent(HRESULT hr) {
  if (!g_game_call) return;
  g_stats.game_ms += Ms(Qpc() - g_game_call);
  NotePresent(hr);
  g_game_call = 0;
}

// ResizeBuffers fails while anything holds the back buffers: the tick's kept work (lists, views) is let go first.
void OnResizeBegin() {
  ReleaseRuns();
  ImmediateWork("the back buffers were resized");
  if (g_hold) g_hold->Release();
  g_hold = nullptr;
  g_hold_desc = {};
}

void Status(char* out, size_t size) {
  if (Live()) {
    snprintf(out, size, "120 FPS on (%d Hz)", g_hz);
  } else {
    snprintf(out, size, "120 FPS off: %s", g_off_reason);
  }
}

}  // namespace nr::fg

#include "game/startup.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>
#include <vector>

#include "core/hooks.h"
#include "core/log.h"
#include "main.h"
#include "render/burst.h"
#include "render/d3d11_hooks.h"

namespace nr::startup {
namespace {

// ---- the game's own state (RVAs in disgaea5.exe, the Steam build with PE timestamp 0x5C4E7571) -------------------
constexpr uintptr_t kSceneManager = 0xbdfd08;  // -> { int asked for (-1 = none); int current; ... }
constexpr uintptr_t kLoader = 0xbd7bb0;        // -> the file loader: +0x702a busy, three queues from +0x3010
constexpr uintptr_t kRequests = 0xb828c0;      // -> 64 requests in flight: +0x200 first, +0x204 last
constexpr uintptr_t kClock = 0xbe41d8;         // the QueryPerformanceCounter value the present function read last
constexpr uintptr_t kStartObject = 0x7b58f00;  // scene 1: the state of its first-start window (0 = none)
constexpr uintptr_t kStartNotice = 0x7b58f0c;  // scene 1: not 0 = the save check has something to say
constexpr uintptr_t kLogoState = 0x7b58f04;    // scene 1: 0 to black, 1 fade in, 2 logo, 3-5 second logo, 6 done
constexpr uintptr_t kMovieTask = 0x7b59720;    // -> scene 18's task: +0x14 state, +0x18c asked for by the start-up
constexpr uintptr_t kMovieSkipFlag = 0x7b58e56;  // the game's own "no movie" (config.ini SkipMovie, or no player)
constexpr uintptr_t kMovieSized = 0x7b58e8f;   // 1 = the render size is the movie's; state 3 puts the game's back
constexpr uintptr_t kMovieWait = 0xa5a098;     // frames waited of 240 after a change of render size, -1 = none
constexpr uintptr_t kResizeAsked = 0x6a08ab4;  // two bytes: a change of render size asked for / to be applied
constexpr uintptr_t kResizeBusy = 0x6a089ac;   // int: resizes not yet settled (+2 each; its message, then 30 ticks)
constexpr uintptr_t kResizeFlag = 0x6a08a69;   // byte: a resize has been posted (the game's own test, exe+0x3d8a00)
constexpr uintptr_t kSettings = 0xbd7b30;      // -> the game's settings: +0x24 WindowMode (0 = in a window)
constexpr uintptr_t kTitleTask = 0x7b59830;    // -> scene 3's task: +0x14 state
constexpr uintptr_t kFade = 0x7b58d50;         // float: how far the screen is faded out (0 = not at all)

constexpr int kSceneStart = 1, kSceneTitle = 3, kSceneMovie = 0x12;
constexpr ptrdiff_t kTaskNext = 0x8, kTaskHow = 0xc, kTaskState = 0x14, kTaskPhase = 0x2c, kMovieFromStart = 0x18c;

uint8_t* Exe() {
  static uint8_t* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  return exe;
}
template <class T>
T* At(uintptr_t rva) {
  return reinterpret_cast<T*>(Exe() + rva);
}

// A read that may be of freed memory (the watch runs beside the game).
template <class T>
bool Peek(const void* p, T* out) {
  __try {
    *out = *static_cast<const T*>(p);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
template <class T>
T PeekAt(uintptr_t pointer_rva, ptrdiff_t offset, T fallback) {
  const uint8_t* p = *At<const uint8_t*>(pointer_rva);
  T v;
  return p && Peek(p + offset, &v) ? v : fallback;
}

// ---- time: seconds since the game's process was created ----------------------------------------------------------
double g_qpc_freq = 1;
int64_t g_qpc_zero = 0;  // the counter's value when the process was created

int64_t Qpc() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
void InitClock() {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  g_qpc_freq = static_cast<double>(f.QuadPart);
  FILETIME created{}, e, k, u, now{};
  GetProcessTimes(GetCurrentProcess(), &created, &e, &k, &u);
  GetSystemTimePreciseAsFileTime(&now);
  const int64_t q = Qpc();
  const auto ticks = [](const FILETIME& t) { return (static_cast<int64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
  g_qpc_zero = q - static_cast<int64_t>((ticks(now) - ticks(created)) * 1e-7 * g_qpc_freq);
}
double Seconds(int64_t qpc) { return (qpc - g_qpc_zero) / g_qpc_freq; }

// ---- the watch ----------------------------------------------------------------------------------------------------
std::atomic<bool> g_watching{false};
std::atomic<bool> g_shot_now{false};  // something changed: a picture of it ([Debug] StartupShots)
bool g_shots = false;

struct Ends {
  int32_t first, last;
};
bool LoaderBusy() {
  const uint8_t* loader = *At<const uint8_t*>(kLoader);
  if (loader) {
    uint8_t busy = 0;
    if (Peek(loader + 0x702a, &busy) && busy) return true;
    for (int i = 0; i < 3; ++i) {
      Ends q;
      if (Peek(loader + 0x3010 + i * 0x2008, &q) && q.first != q.last) return true;
    }
  }
  const uint8_t* requests = *At<const uint8_t*>(kRequests);
  Ends r;
  return requests && Peek(requests + 0x200, &r) && r.first != r.last;
}

const char* SceneName(int scene, char* buf, size_t size) {
  switch (scene) {
    case kSceneStart: return "the start-up scene (loading, then the logos)";
    case kSceneMovie: return "the opening movie's scene";
    case kSceneTitle: return "the title scene";
    case -1: return "no scene yet";
  }
  snprintf(buf, size, "scene %d", scene);
  return buf;
}
const char* LogoName(int s) {
  static const char* const k[] = {"loading", "logos: fade in", "first logo", "between the logos", "second logo",
                                  "second logo", "logos over"};
  return s >= 0 && s <= 6 ? k[s] : "?";
}
const char* MovieName(int s) {
  static const char* const k[] = {"waits to play", "plays", "fades out", "the game's render size goes back", "fades"};
  return s >= 0 && s <= 4 ? k[s] : "?";
}

void Watch(bool mod_on) {
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/,
                                        TIMER_ALL_ACCESS);
  if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);

  // What was seen last.
  int scene = -2, logo = -1, start_object = 0, movie = -1, title = -1;
  bool faded_in = false;
  int64_t stamp = 0;         // the game's clock reading
  int64_t last_sample = Qpc();
  // The phase that runs now: since when, and how long the loader was busy in it.
  double phase_since = Seconds(last_sample), phase_busy = 0;
  // Totals.
  double first_tick = 0, title_at = 0, title_shown = 0;
  int stills_before = 0, stills_after = 0;
  double still_ms_before = 0, still_ms_after = 0, longest_after = 0, longest_after_at = 0;
  double longest_tick = 0, longest_tick_at = 0;  // the longest time between two clock readings, the title scene on
  const double kStill = 0.100;       // the game "stood still": no tick for this long
  const double kAfterTitle = 20.0;   // watched for this long after the title scene began
  const double kGiveUp = 900.0;

  const auto phase = [&](double at, const char* what) {
    NR_INFO("Start-up +%.2f s: %s  (the phase before: %.2f s, the loader busy for %.2f s of it)", at, what,
            at - phase_since, phase_busy);
    phase_since = at;
    phase_busy = 0;
    g_shot_now.store(true, std::memory_order_relaxed);
  };

  for (;;) {
    LARGE_INTEGER due;
    due.QuadPart = -10000;  // 1 ms
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 50);
    else Sleep(1);

    const int64_t now_q = Qpc();
    const double now = Seconds(now_q);
    if (LoaderBusy()) phase_busy += (now_q - last_sample) / g_qpc_freq;
    last_sample = now_q;

    // The game's ticks, by its own clock readings (each is exact; a sample only notices that there is a new one).
    const int64_t s = *At<int64_t>(kClock);
    if (s != stamp) {
      if (stamp && title_at > 0 && (s - stamp) / g_qpc_freq * 1000.0 > longest_tick) {
        longest_tick = (s - stamp) / g_qpc_freq * 1000.0;
        longest_tick_at = Seconds(stamp);
      }
      if (!stamp) {
        first_tick = Seconds(s);
        NR_INFO("Start-up +%.2f s: the game's first tick", first_tick);
      } else if ((s - stamp) / g_qpc_freq >= kStill) {
        const double ms = (s - stamp) / g_qpc_freq * 1000.0;
        NR_INFO("Start-up +%.2f s: the game stood still for %.0f ms", Seconds(stamp), ms);
        if (title_at > 0) {
          ++stills_after, still_ms_after += ms;
          if (ms > longest_after) longest_after = ms, longest_after_at = Seconds(stamp);
        } else {
          ++stills_before, still_ms_before += ms;
        }
      }
      stamp = s;
    }

    const int32_t now_scene = PeekAt<int32_t>(kSceneManager, 4, -1);
    if (now_scene != scene) {
      scene = now_scene;
      char buf[32];
      phase(now, SceneName(scene, buf, sizeof(buf)));
      logo = scene == kSceneStart ? 0 : -1;
      movie = title = -1;
      if (scene == kSceneTitle && title_at == 0) title_at = now;
    }
    if (scene == kSceneStart) {
      const int32_t so = *At<int32_t>(kStartObject);
      if (so != start_object) {
        start_object = so;
        char buf[64];
        snprintf(buf, sizeof(buf), "the start-up scene's own window, state %d", so);
        phase(now, buf);
      }
      const int32_t l = *At<int32_t>(kLogoState);
      if (l != logo) {
        logo = l;
        phase(now, LogoName(l));
      }
    } else if (scene == kSceneMovie) {
      const int32_t m = PeekAt<int32_t>(kMovieTask, kTaskState, -1);
      if (m != movie && m >= 0) {
        movie = m;
        char buf[80];
        snprintf(buf, sizeof(buf), "the movie's scene: %s", MovieName(m));
        phase(now, buf);
      }
    } else if (scene == kSceneTitle) {
      const int32_t t = PeekAt<int32_t>(kTitleTask, kTaskState, -1);
      if (t != title && t >= 0) {
        title = t;
        char buf[48];
        snprintf(buf, sizeof(buf), "the title scene: state %d", t);
        phase(now, buf);
      }
      if (!faded_in && title >= 0 && *At<float>(kFade) <= 0.0f) {
        faded_in = true;
        title_shown = now;
        phase(now, "the title screen is up (nothing faded out)");
      }
    }

    if ((title_at > 0 && now - title_at >= kAfterTitle) || now >= kGiveUp) break;
  }
  if (timer) CloseHandle(timer);

  if (title_at > 0) {
    NR_INFO("Start-up: the title scene began %.2f s after the game's process started and its screen was up at %.2f s "
            "(first tick at %.2f s). Before the title scene the game stood still %d times, %.0f ms in all; in the "
            "%.0f s from it on, %d times, %.0f ms in all, the longest %.0f ms (at +%.2f s). The longest tick in those "
            "%.0f s: %.1f ms (at +%.2f s).",
            title_at, title_shown, first_tick, stills_before, still_ms_before, kAfterTitle, stills_after,
            still_ms_after, longest_after, longest_after_at, kAfterTitle, longest_tick, longest_tick_at);
  } else {
    NR_INFO("Start-up: no title scene in %.0f s; the watch ends", kGiveUp);
  }
  if (mod_on) {
    const hooks::Cost c = hooks::Total();
    NR_INFO("Start-up: the mod switched %d hooks on in %d stops of the game's threads, %.0f ms in all", c.hooks,
            c.stops, c.ms);
  }
  g_watching.store(false, std::memory_order_relaxed);
}

// ---- [Startup] FastLoading ------------------------------------------------------------------------------------------
// Scene 1's update (exe+0x70c2b0) does nothing while the loader is busy; its first bytes are checked at Install.
constexpr uintptr_t kStartUpdate = 0x70c2b0;
const uint8_t kStartUpdateBytes[] = {0x40, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0x15, 0xf3,
                                     0xb8, 0x4c, 0x00, 0x80, 0xba, 0x2a, 0x70, 0x00, 0x00, 0x00};
bool g_fast_loading = false;  // the switch is on and the game's code is the known one
int g_tick = 0;               // this tick (kHidden, kFast); the game's main thread only

// ---- [Startup] SkipLogos -------------------------------------------------------------------------------------------
// exe+0x70c4cb, state 0 of the logo state machine: `mov dword [state], 1` (c7 05 <rel32> 01 00 00 00). The 1 becomes
// 6: the next tick asks for the movie scene, as the last logo's end does.
constexpr uintptr_t kLogoNext = 0x70c4cb;
const uint8_t kLogoNextBytes[] = {0xc7, 0x05, 0x2f, 0xca, 0x44, 0x07, 0x01, 0x00, 0x00, 0x00};
// The state the 6 leads to (exe+0x70c784): scene 3 after the movie, the movie's file, "the start-up asks", scene 18.
constexpr uintptr_t kLogoLast = 0x70c784;
const uint8_t kLogoLastBytes[] = {0xc7, 0x05, 0x9a, 0xcf, 0x44, 0x07, 0x03, 0x00, 0x00, 0x00, 0xe8, 0xdd, 0x37, 0x05, 0x00};

bool WriteByte(uint8_t* at, uint8_t value) {
  DWORD old = 0;
  if (!VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
  *at = value;
  VirtualProtect(at, 1, old, &old);
  FlushInstructionCache(GetCurrentProcess(), at, 1);
  return true;
}

void InstallSkipLogos() {
  uint8_t* next = At<uint8_t>(kLogoNext);
  if (memcmp(next, kLogoNextBytes, sizeof(kLogoNextBytes)) != 0 ||
      memcmp(At<uint8_t>(kLogoLast), kLogoLastBytes, sizeof(kLogoLastBytes)) != 0) {
    NR_WARN("Start-up: the game's logo code at exe+0x%llX is not what it was; the logos stay",
            static_cast<unsigned long long>(kLogoNext));
    return;
  }
  if (WriteByte(next + 6, 6)) NR_INFO("Start-up: the logos are skipped");
  else NR_WARN("Start-up: the game's logo code could not be written; the logos stay");
}

// ---- [Startup] SkipMovie -------------------------------------------------------------------------------------------
// The movie task's state functions (its table is built at exe+0x75f990): state 0's update (exe+0x75f410) and state
// 3's (exe+0x75ed40). A state hands over by writing the next state to +8, 3 to +0xc and 2 to +0x2c.
constexpr uintptr_t kMovieWaits = 0x75f410, kMovieOver = 0x75ed40;
const uint8_t kMovieWaitsBytes[] = {0x40, 0x55, 0x56, 0xb8, 0x68, 0x20, 0x00, 0x00, 0xe8, 0xc3, 0x64, 0x9d, 0xff};
const uint8_t kMovieOverBytes[] = {0x40, 0x56, 0x48, 0x83, 0xec, 0x20, 0x80, 0x3d, 0x09, 0xa1, 0x3f, 0x07, 0x00};

using TaskFn = void(__fastcall*)(uint8_t*, void*, void*, void*);
TaskFn o_MovieWaits = nullptr, o_MovieOver = nullptr;
// The game's main thread only.
bool g_movie_skipped = false;   // the start-up's play has been skipped (once a session)
uint8_t* g_skipping = nullptr;  // the task being skipped: its state 3's wait is cut

void __fastcall MovieWaits_Hook(uint8_t* task, void* b, void* c, void* d) {
  if (task && !g_movie_skipped && task[kMovieFromStart] && !*At<uint8_t>(kMovieSkipFlag)) {
    g_movie_skipped = true;
    g_skipping = task;
    // State 3 is the game's own "the movie is over": it frees the player and, when the render size is the movie's,
    // puts the game's own back. The start-up runs at the movie's size already whenever the game is not in a window
    // (state 0 would only ask for it again), so that is what state 3 is told.
    const uint8_t* settings = *At<const uint8_t*>(kSettings);
    if (settings && settings[0x24]) *At<uint8_t>(kMovieSized) = 1;
    *At<int32_t>(kMovieWait) = -1;
    *reinterpret_cast<int32_t*>(task + kTaskNext) = 3;
    *reinterpret_cast<int32_t*>(task + kTaskHow) = 3;
    *reinterpret_cast<int32_t*>(task + kTaskPhase) = 2;
    NR_INFO("Start-up: the opening movie is skipped");
    return;
  }
  o_MovieWaits(task, b, c, d);
}

void __fastcall MovieOver_Hook(uint8_t* task, void* b, void* c, void* d) {
  o_MovieOver(task, b, c, d);
  if (task != g_skipping) return;
  // The 240 frames the game waits after asking for its render size: over once the size has been applied.
  int32_t* wait = At<int32_t>(kMovieWait);
  const uint8_t* asked = At<uint8_t>(kResizeAsked);
  if (*wait >= 1 && *wait < 239 && !asked[0] && !asked[1]) *wait = 239;
  if (*reinterpret_cast<int32_t*>(task + kTaskPhase) == 2) g_skipping = nullptr;  // (state 3 has handed over)
}

void InstallSkipMovie() {
  uint8_t* waits = At<uint8_t>(kMovieWaits);
  uint8_t* over = At<uint8_t>(kMovieOver);
  if (memcmp(waits, kMovieWaitsBytes, sizeof(kMovieWaitsBytes)) != 0 ||
      memcmp(over, kMovieOverBytes, sizeof(kMovieOverBytes)) != 0) {
    NR_WARN("Start-up: the game's movie code at exe+0x%llX is not what it was; the opening movie stays",
            static_cast<unsigned long long>(kMovieWaits));
    return;
  }
  if (!hooks::Install(waits, &MovieWaits_Hook, &o_MovieWaits, "movie task, state 0 (exe+0x75f410)") ||
      !hooks::Install(over, &MovieOver_Hook, &o_MovieOver, "movie task, state 3 (exe+0x75ed40)")) {
    NR_WARN("Start-up: the game's movie code could not be hooked; the opening movie stays");
  }
}

// ---- [Debug] StartupShots -------------------------------------------------------------------------------------------
// A small picture of what the game presents, each second of the start and at every change the watch logs, to
// Disgaea5-OEM-Plus\startup\+SSS.SS.png: what was on screen in each phase, without anyone having to look.
void Shot(IDXGISwapChain* sc, double at) {
  ID3D11Texture2D* bb = nullptr;
  if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return;
  D3D11_TEXTURE2D_DESC d;
  bb->GetDesc(&d);
  const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  static ID3D11Texture2D* staging = nullptr;
  static D3D11_TEXTURE2D_DESC sd{};
  ID3D11Device* device = render::GameDevice();
  ID3D11DeviceContext* ctx = render::GameContext();
  if ((!bgra && !rgba) || d.SampleDesc.Count != 1 || !device || !ctx) {
    bb->Release();
    return;
  }
  const render::ModScope mod;
  if (!staging || sd.Width != d.Width || sd.Height != d.Height || sd.Format != d.Format) {
    if (staging) staging->Release();
    staging = nullptr;
    sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) staging = nullptr;
  }
  if (!staging) {
    bb->Release();
    return;
  }
  ctx->CopyResource(staging, bb);
  bb->Release();
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return;
  const UINT step = (d.Width + 959) / 960;  // (at most 960 wide)
  const UINT w = d.Width / step, h = d.Height / step;
  std::vector<uint8_t> px(size_t(w) * h * 4);
  for (UINT y = 0; y < h; ++y) {
    const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y * step + step / 2) * m.RowPitch;
    uint8_t* dst = px.data() + size_t(y) * w * 4;
    for (UINT x = 0; x < w; ++x) {
      const uint8_t* s = src + size_t(x * step + step / 2) * 4;
      dst[4 * x] = bgra ? s[0] : s[2];
      dst[4 * x + 1] = s[1];
      dst[4 * x + 2] = bgra ? s[2] : s[0];
      dst[4 * x + 3] = 255;
    }
  }
  ctx->Unmap(staging, 0);
  const std::filesystem::path dir = GetPaths().data_dir / L"startup";
  wchar_t name[40];
  swprintf(name, 40, g_tick & kHidden ? L"+%06.2f not shown.png" : L"+%06.2f.png", at);
  std::thread([px = std::move(px), w, h, path = dir / name, dir] {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    burst::SavePng(path, px.data(), w, h, w * 4);
    if (SUCCEEDED(co)) CoUninitialize();
  }).detach();
}

}  // namespace

void Init(bool mod_on) {
  const Config& cfg = Settings();
  if (!Game().known_build) return;
  InitClock();
  if (cfg.startup_log < (mod_on ? 1 : 2)) return;
  g_shots = mod_on && cfg.startup_shots;
  if (g_shots) {  // (the last start's pictures go)
    std::error_code ec;
    std::filesystem::remove_all(GetPaths().data_dir / L"startup", ec);
  }
  g_watching.store(true, std::memory_order_relaxed);
  std::thread(Watch, mod_on).detach();
}

void Install() {
  static bool done = false;
  if (done) return;
  done = true;
  const Config& cfg = Settings();
  if (!cfg.skip_logos && !cfg.skip_movie && !cfg.fast_loading) return;
  if (!Game().known_build) {
    NR_WARN("Start-up: unknown game build; the game starts as it always did");
    return;
  }
  if (cfg.fast_loading) {
    if (memcmp(At<uint8_t>(kStartUpdate), kStartUpdateBytes, sizeof(kStartUpdateBytes)) == 0) {
      g_fast_loading = true;
    } else {
      NR_WARN("Start-up: the game's start-up code at exe+0x%llX is not what it was; its loading stays as it is",
              static_cast<unsigned long long>(kStartUpdate));
    }
  }
  if (cfg.skip_logos) InstallSkipLogos();
  if (cfg.skip_movie) InstallSkipMovie();
}

int Tick() {
  if (!g_fast_loading) return 0;
  // The game's main thread only.
  static int64_t busy_until = 0, since = 0;
  static int ticks = 0, paced = 0;
  bool hidden = false;
  // The loading before the logos, and nothing else of the start-up scene: its first-start window and the save
  // check's notices wait for the player and are shown as ever.
  if (PeekAt<int32_t>(kSceneManager, 4, -1) == kSceneStart && *At<int32_t>(kLogoState) == 0 &&
      *At<int32_t>(kStartObject) == 0 && *At<int32_t>(kStartNotice) == 0) {
    const int64_t now = Qpc();
    // (A quarter of a second on after the loader was last busy: no single frame of the loading screen between
    // two files. The scene moves on at the first tick the loader is idle, which ends this at once.)
    if (LoaderBusy()) busy_until = now + static_cast<int64_t>(0.25 * g_qpc_freq);
    hidden = now < busy_until;
  }
  int tick = 0;
  if (hidden) {
    // The game's changes of window and render size count ticks for time: they keep their pace.
    const uint8_t* asked = At<uint8_t>(kResizeAsked);
    const bool resizing = asked[0] || asked[1] || *At<int32_t>(kResizeBusy) != 0 || *At<uint8_t>(kResizeFlag);
    tick = resizing ? kHidden : kHidden | kFast;
    if (!g_tick) since = Qpc(), ticks = paced = 0;
    ++ticks;
    if (resizing) ++paced;
  } else if (g_tick) {
    NR_INFO("Start-up: the loading took %.2f s and was not shown (%d ticks: %d at the game's pace while it set its "
            "window and render size, the rest as fast as the files came)",
            (Qpc() - since) / g_qpc_freq, ticks, paced);
  }
  g_tick = tick;
  return tick;
}

bool HiddenPresent(IDXGISwapChain* sc) {
  // Black once for each size of the back buffer: what the window shows until the loading is over.
  static UINT shown_w = 0, shown_h = 0;
  ID3D11Texture2D* bb = nullptr;
  if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return false;
  D3D11_TEXTURE2D_DESC d;
  bb->GetDesc(&d);
  bool cleared = false;
  ID3D11Device* device = render::GameDevice();
  ID3D11DeviceContext* ctx = render::GameContext();
  if ((d.Width != shown_w || d.Height != shown_h) && device && ctx) {
    const render::ModScope mod;
    ID3D11RenderTargetView* view = nullptr;
    if (SUCCEEDED(device->CreateRenderTargetView(bb, nullptr, &view)) && view) {
      const float black[4] = {0, 0, 0, 1};
      ctx->ClearRenderTargetView(view, black);
      view->Release();
      shown_w = d.Width, shown_h = d.Height;
      cleared = true;
    }
  }
  bb->Release();
  return cleared;
}

void OnGamePresent(IDXGISwapChain* sc) {
  if (!g_shots || !g_watching.load(std::memory_order_relaxed)) return;
  static double last = -10;
  const double now = Seconds(Qpc());
  if (!g_shot_now.exchange(false, std::memory_order_relaxed) && now - last < 1.0) return;
  last = now;
  Shot(sc, now);
}

}  // namespace nr::startup

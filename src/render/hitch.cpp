#include "render/hitch.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <unordered_set>

#include "core/hooks.h"
#include "core/log.h"
#include "main.h"
#include "render/d3d11_hooks.h"
#include "render/frame_stats.h"
#include "render/profiler.h"
#include "render/shader_catalog.h"

namespace nr::hitch {
namespace {

constexpr double kHitchMs = 25.0;     // a tick this long (1.5 of the game's 16.7 ms) is logged
constexpr double kSlowCallMs = 1.0;   // a single draw this long inside the driver counts as a stall
constexpr int kWindow = 600;          // ticks per summary
constexpr int kLinesPerWindow = 12;   // hitch lines written per window at most

// ---- clock --------------------------------------------------------------------------------------
LARGE_INTEGER g_qpc0{};
uint64_t g_tsc0 = 0;
bool g_calibrated = false;
double g_ms_per_tsc = 1.0 / 3.2e6;  // until calibrated: a 3.2 GHz counter
uint64_t g_slow_tsc = 3200000;

void Calibrate() {
  if (g_calibrated || g_tsc0 == 0) return;
  LARGE_INTEGER now, freq;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&freq);
  const double seconds = static_cast<double>(now.QuadPart - g_qpc0.QuadPart) / static_cast<double>(freq.QuadPart);
  if (seconds < 0.5) return;
  const uint64_t tsc = Now() - g_tsc0;
  if (tsc == 0) return;
  g_ms_per_tsc = seconds * 1000.0 / static_cast<double>(tsc);
  g_slow_tsc = static_cast<uint64_t>(kSlowCallMs / g_ms_per_tsc);
  g_calibrated = true;
}
inline double Ms(uint64_t tsc) { return static_cast<double>(tsc) * g_ms_per_tsc; }

// ---- per-tick sums ------------------------------------------------------------------------------
// [kind][0] on the frame's threads (the game's render thread and the one that calls Present), [kind][1] elsewhere.
std::atomic<uint64_t> g_time[kKinds][2];
std::atomic<uint32_t> g_count[kKinds][2];
std::atomic<DWORD> g_draw_thread{0};
std::atomic<DWORD> g_present_thread{0};

std::atomic<uint32_t> g_new_vs{0}, g_new_ps{0}, g_new_pairs{0}, g_slow_draws{0};
std::atomic<uint64_t> g_present_tsc{0};  // the game's last Present call, start to return
uint64_t g_present_begin = 0;

std::mutex g_mutex;  // the slowest calls (rare)
struct Slowest {
  uint64_t tsc = 0;
  uint64_t vs = 0, ps = 0;
  bool first = false, dispatch = false;
} g_slowest_draw;
uint64_t g_slowest_compile = 0;
char g_compile_name[96] = {};

// ---- first use (the game's immediate context: its calls come one at a time) ----------------------
ID3D11DeviceChild* g_vs = nullptr;
ID3D11DeviceChild* g_ps = nullptr;
bool g_dirty = true;
std::unordered_set<const void*> g_seen_vs, g_seen_ps;
std::unordered_set<uint64_t> g_seen_pairs;

int Where() {
  const DWORD t = GetCurrentThreadId();
  return t == g_draw_thread.load(std::memory_order_relaxed) || t == g_present_thread.load(std::memory_order_relaxed)
             ? 0
             : 1;
}

// ---- D3DCompile -----------------------------------------------------------------------------------
using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT,
                                        void**, void**);
PFN_D3DCompile o_D3DCompile = nullptr;

HRESULT WINAPI D3DCompile_Hook(LPCVOID source, SIZE_T size, LPCSTR name, const void* defines, void* include,
                               LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2, void** code, void** errors) {
  const uint64_t t0 = Now();
  const HRESULT hr = o_D3DCompile(source, size, name, defines, include, entry, target, flags1, flags2, code, errors);
  const uint64_t dt = Now() - t0;
  Add(kCompile, dt);
  std::lock_guard lock(g_mutex);
  if (dt > g_slowest_compile) {
    g_slowest_compile = dt;
    snprintf(g_compile_name, sizeof(g_compile_name), "%s %s %s", name ? name : "?", entry ? entry : "?",
             target ? target : "?");
  }
  return hr;
}

// ---- the window -----------------------------------------------------------------------------------
struct Window {
  int ticks = 0;
  int hitches = 0;
  int lines = 0;
  double worst = 0.0;
  uint32_t first_draws = 0;
  double first_ms = 0.0;
  uint32_t compiles = 0;
  double compile_ms = 0.0;
  uint32_t shaders = 0;
  double shader_ms = 0.0;
} g_window;

}  // namespace

void Init() {
  static std::once_flag once;
  std::call_once(once, [] {
    QueryPerformanceCounter(&g_qpc0);
    g_tsc0 = Now();
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    void* compile = compiler ? reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (!compile || !hooks::Install(compile, &D3DCompile_Hook, &o_D3DCompile, "D3DCompile")) {
      NR_WARN("hitch: D3DCompile not hooked: the mod's own shader compiles are not timed");
    }
  });
}

void Add(Kind kind, uint64_t ticks) {
  const int w = Where();
  g_time[kind][w].fetch_add(ticks, std::memory_order_relaxed);
  g_count[kind][w].fetch_add(1, std::memory_order_relaxed);
}

void OnSetShader(ID3D11DeviceContext* c, int stage, ID3D11DeviceChild* shader) {
  if (c != render::GameContext()) return;
  prof::OnSetShader(stage, shader);  // (vertex, pixel and compute shaders open the game's passes)
  if (stage == static_cast<int>(shaders::Stage::Vertex)) {
    if (shader != g_vs) g_vs = shader, g_dirty = true;
  } else if (stage == static_cast<int>(shaders::Stage::Pixel)) {
    if (shader != g_ps) g_ps = shader, g_dirty = true;
  }
}

Kind BeforeDraw(bool dispatch) {
  if (g_draw_thread.load(std::memory_order_relaxed) == 0) g_draw_thread = GetCurrentThreadId();
  if (dispatch || !g_dirty) return kDraw;
  g_dirty = false;
  bool fresh = false;
  if (g_vs && g_seen_vs.insert(g_vs).second) fresh = true, g_new_vs.fetch_add(1, std::memory_order_relaxed);
  if (g_ps && g_seen_ps.insert(g_ps).second) fresh = true, g_new_ps.fetch_add(1, std::memory_order_relaxed);
  const uint64_t pair = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_vs)) * 0x9E3779B97F4A7C15ull ^
                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_ps));
  if (g_seen_pairs.insert(pair).second) fresh = true, g_new_pairs.fetch_add(1, std::memory_order_relaxed);
  return fresh ? kFirstDraw : kDraw;
}

// The draw thread is the only writer of these sums: a plain add (no locked instruction on every draw). The
// Present thread's exchange may lose one draw's time now and then.
inline void AddOnDrawThread(Kind kind, uint64_t ticks) {
  g_time[kind][0].store(g_time[kind][0].load(std::memory_order_relaxed) + ticks, std::memory_order_relaxed);
  g_count[kind][0].store(g_count[kind][0].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void AddHook(uint64_t ticks) { AddOnDrawThread(kHook, ticks); }

void AfterDraw(Kind kind, uint64_t ticks, bool dispatch) {
  AddOnDrawThread(kind, ticks);
  if (ticks < g_slow_tsc) return;
  g_slow_draws.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard lock(g_mutex);
  if (ticks <= g_slowest_draw.tsc) return;
  g_slowest_draw = {ticks, shaders::HashOf(g_vs), shaders::HashOf(g_ps), kind == kFirstDraw, dispatch};
}

void OnGamePresentReturned() {
  if (g_present_begin) g_present_tsc.store(Now() - g_present_begin, std::memory_order_relaxed);
}

void OnGamePresent() {
  const uint64_t now = Now();
  g_present_thread = GetCurrentThreadId();
  Calibrate();
  const uint64_t begin = g_present_begin;
  g_present_begin = now;

  uint64_t t[kKinds][2];
  uint32_t n[kKinds][2];
  for (int k = 0; k < kKinds; ++k) {
    for (int w = 0; w < 2; ++w) {
      t[k][w] = g_time[k][w].exchange(0, std::memory_order_relaxed);
      n[k][w] = g_count[k][w].exchange(0, std::memory_order_relaxed);
    }
  }
  const uint32_t new_vs = g_new_vs.exchange(0), new_ps = g_new_ps.exchange(0), new_pairs = g_new_pairs.exchange(0);
  const uint32_t slow_draws = g_slow_draws.exchange(0);
  const uint64_t present = g_present_tsc.exchange(0);
  Slowest slowest;
  uint64_t compile_max = 0;
  char compile_name[sizeof(g_compile_name)];
  {
    std::lock_guard lock(g_mutex);
    slowest = g_slowest_draw;
    g_slowest_draw = {};
    compile_max = g_slowest_compile;
    g_slowest_compile = 0;
    memcpy(compile_name, g_compile_name, sizeof(compile_name));
  }

  if (prof::On()) {  // the profiler's CPU line
    const uint64_t draws = t[kFirstDraw][0] + t[kDraw][0];
    prof::CpuTick tick;
    tick.draws = Ms(draws);
    tick.mod = Ms(t[kHook][0] > draws ? t[kHook][0] - draws : 0);
    tick.twin = Ms(t[kExecute][0] + t[kExecute][1]);
    tick.map = Ms(t[kMap][0]);
    tick.present = Ms(present);
    tick.draw_thread = g_draw_thread.load(std::memory_order_relaxed);
    prof::OnCpuTick(tick);
  }

  if (begin == 0) {
    NR_INFO("hitch: recorder on: a game tick over %.0f ms is logged with where its time went (first draws of a "
            "shader, driver stalls, creation, the mod's compiles)",
            kHitchMs);
    return;
  }
  const double ms = Ms(now - begin);

  Window& win = g_window;
  ++win.ticks;
  win.first_draws += n[kFirstDraw][0];
  win.first_ms += Ms(t[kFirstDraw][0]);
  win.compiles += n[kCompile][0] + n[kCompile][1];
  win.compile_ms += Ms(t[kCompile][0] + t[kCompile][1]);
  win.shaders += n[kShaderCreate][0] + n[kShaderCreate][1];
  win.shader_ms += Ms(t[kShaderCreate][0] + t[kShaderCreate][1]);

  const bool lines = Settings().hitch_log;
  if (ms > kHitchMs && lines) {
    ++win.hitches;
    if (ms > win.worst) win.worst = ms;
    if (win.lines < kLinesPerWindow) {
      ++win.lines;
      char slow[160] = "";
      if (slowest.tsc) {
        if (slowest.dispatch) {
          snprintf(slow, sizeof(slow), " | slowest draw %.1f ms (a dispatch)", Ms(slowest.tsc));
        } else {
          snprintf(slow, sizeof(slow), " | slowest draw %.1f ms (vs_%016llx ps_%016llx%s)", Ms(slowest.tsc),
                   static_cast<unsigned long long>(slowest.vs), static_cast<unsigned long long>(slowest.ps),
                   slowest.first ? ", first time" : "");
        }
      }
      char compile[160] = "";
      if (compile_max) snprintf(compile, sizeof(compile), " | slowest compile %.1f ms (%s)", Ms(compile_max), compile_name);
      NR_INFO("hitch: %.1f ms tick (%u draws, 120 FPS %s) | first-time shaders: %u draws %.1f ms (new %u VS, %u PS, "
              "%u pairs) | other draws %.1f ms (%u over %.0f ms) | the mod around the game's draws %.1f ms | twin lists %.1f "
              "ms | Map %.1f ms | Present %.1f ms"
              " | frame threads: %u shaders %.1f ms, %u compiles %.1f ms, %u textures %.1f ms, %u buffers %.1f ms, "
              "%u mod resources %.1f ms | other threads: %u shaders %.1f ms, %u compiles %.1f ms, %u textures %.1f "
              "ms, %u buffers %.1f ms, %u mod resources %.1f ms%s%s",
              ms, stats::Get().draws, "off", n[kFirstDraw][0], Ms(t[kFirstDraw][0]), new_vs,
              new_ps, new_pairs, Ms(t[kDraw][0]), slow_draws, kSlowCallMs,
              Ms(t[kHook][0] > t[kFirstDraw][0] + t[kDraw][0] ? t[kHook][0] - t[kFirstDraw][0] - t[kDraw][0] : 0),
              Ms(t[kExecute][0] + t[kExecute][1]),
              Ms(t[kMap][0]), Ms(present), n[kShaderCreate][0], Ms(t[kShaderCreate][0]), n[kCompile][0],
              Ms(t[kCompile][0]), n[kTexture][0], Ms(t[kTexture][0]), n[kBuffer][0], Ms(t[kBuffer][0]),
              n[kModResource][0], Ms(t[kModResource][0]), n[kShaderCreate][1], Ms(t[kShaderCreate][1]),
              n[kCompile][1], Ms(t[kCompile][1]), n[kTexture][1], Ms(t[kTexture][1]), n[kBuffer][1],
              Ms(t[kBuffer][1]), n[kModResource][1], Ms(t[kModResource][1]), slow, compile);
    }
  }

  if (win.ticks >= kWindow) {
    if (lines && (win.hitches || win.first_draws || win.compiles || win.shaders)) {
      NR_INFO("hitch: %d of the last %d ticks over %.0f ms (worst %.1f ms, %d not written) | in all of them: %u "
              "first-time shader draws %.1f ms, %u shaders created %.1f ms, %u mod compiles %.1f ms",
              win.hitches, win.ticks, kHitchMs, win.worst, win.hitches - win.lines, win.first_draws, win.first_ms,
              win.shaders, win.shader_ms, win.compiles, win.compile_ms);
    }
    win = {};
  }
}

}  // namespace nr::hitch

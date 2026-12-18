#include "render/profiler.h"

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <dxgi1_4.h>
#include <intrin.h>

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "main.h"
#include "render/shader_catalog.h"

namespace nr::prof {

bool g_on = false;

namespace {

constexpr int kRing = 6;                 // ticks in flight before their results are read
constexpr uint32_t kMaxMarks = 4096;     // marks a tick at most (a tick with more is left out of the table)
constexpr uint32_t kDetailEvery = 8;     // one tick in 8 labels the work slipped in between the game's draws
constexpr double kWindowSeconds = 10.0;  // one table per window
constexpr double kPacedMs = 0.5;         // a mark the GPU reached this close to the quickest: it had caught up
constexpr uint8_t kInherit = 0xFE;       // a scope entry: its work counts in the game's current pass
constexpr uint8_t kNoKey = 0xFF;
constexpr uint8_t kClsNone = 0xFF;       // a shader that opens no pass
constexpr uint8_t kSideBit = 0x40;       // in a class: a side pass (labels only its own shaders' work)
static_assert(kLabels < kSideBit, "a label must fit below the side bit");
constexpr uint8_t Side(Label l) { return static_cast<uint8_t>(l | kSideBit); }
constexpr int kKeys = 2 * kLabels;       // label, and the mod's labels once more for the in-between frame
constexpr int kDepth = 32;

constexpr bool IsGame(uint8_t l) { return l <= kOutput; }
constexpr bool IsMod(uint8_t l) { return l >= kDlaa && l <= kOverlay; }
constexpr bool IsExtra(uint8_t l) { return l == kDlaaVectors || l == kDlaaWater || l == kClose || l == kModTick; }
constexpr uint8_t Key(uint8_t label, uint8_t stream) {
  return static_cast<uint8_t>(stream && IsMod(label) && label != kTwin ? label + kLabels : label);
}
constexpr uint8_t LabelOf(int key) { return static_cast<uint8_t>(key % kLabels); }

const char* Name(uint8_t label) {
  switch (label) {
    case kFrameStart: return "Frame start: shadow volume, clears (menus: up to the first pass)";
    case kPrepass: return "Depth prepass";
    case kGbuffer: return "Linear depth, sky, G-buffer, decals";
    case kGameAo: return "Game's SSAO (CS, blurs, apply)";
    case kShadows: return "Shadow maps: local lights, sun cascades";
    case kShadowMask: return "Sun shadow mask";
    case kSsr: return "Game's screen-space reflections";
    case kLighting: return "Lighting: tiled lights, light volumes, ambient";
    case kFog: return "Fog";
    case kVolumeFog: return "Volume fog";
    case kDof: return "Depth of field (cutscenes)";
    case kTransparent: return "Transparents, effects";
    case kVelocity: return "Game's motion vectors (camera)";
    case kGameMotionBlur: return "Game's motion blur";
    case kTaa: return "Game's TAA";
    case kEyeAdapt: return "Eye adaptation";
    case kBloom: return "Bloom, lens ghost, streaks";
    case kGrading: return "Colour correction, grading";
    case kFxaa: return "Game's FXAA";
    case kTonemap: return "Tonemap, output encode";
    case kHud: return "UI";
    case kOutput: return "Output copy (and the GPU idle until Present)";
    case kDlaa: return "MOD DLAA (depth, vectors, DLSS, write-back)";
    case kDlaaVectors: return "MOD DLAA object vectors (1 tick in 8)";
    case kDlaaWater: return "MOD DLAA water mask (1 tick in 8)";
    case kMotionBlur: return "MOD object motion blur";
    case kVbao: return "MOD VBAO";
    case kClose: return "MOD close shadows: casters again (1 tick in 8)";
    case kTwin: return "MOD 120 FPS: in-between frame, game's passes replayed";
    case kModTick: return "MOD 120 FPS uploads, copies in the tick (1 tick in 8)";
    case kModOther: return "MOD 120 FPS copies at the limiter and between ticks, held frames";
    case kOverlay: return "MOD developer overlay";
    case kLimiter: return "At the limiter: frames' moments, Presents, GPU waiting";
    case kBetween: return "Between ticks: Present, GPU waiting";
    default: return "?";
  }
}

// ---- the game's passes: the shaders that open them ----------------------------------------------------------------
struct Anchor {
  uint64_t hash;
  uint8_t cls;
};
// Disgaea 5's pass shaders come with its renderer map (docs/RENDERER.md, once traced). Until then every draw
// counts in the pass the frame starts in. (The table must not be empty: one entry no shader has.)
// A draw takes its pixel shader's class, else its vertex shader's; a dispatch its compute shader's.
constexpr Anchor kAnchors[] = {
    {0, kFrameStart},
};

uint8_t ClassOfHash(uint64_t hash) {
  for (const Anchor& a : kAnchors) {
    if (a.hash == hash) return a.cls;
  }
  return kClsNone;
}

// Class per shader object: a direct-mapped cache in front of a map (pointer << 8 | class in one word).
std::atomic<uint64_t> g_cls_cache[1024];
std::mutex g_cls_mutex;
std::unordered_map<const void*, uint8_t> g_cls_map;

uint8_t Classify(ID3D11DeviceChild* shader) {
  if (!shader) return kClsNone;
  const auto p = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shader));
  std::atomic<uint64_t>& slot = g_cls_cache[(p >> 4) & 1023];
  const uint64_t e = slot.load(std::memory_order_relaxed);
  if ((e >> 8) == p) return static_cast<uint8_t>(e & 0xFF);
  uint8_t cls;
  {
    std::lock_guard lock(g_cls_mutex);
    const auto it = g_cls_map.find(shader);
    if (it != g_cls_map.end()) {
      cls = it->second;
    } else {
      cls = ClassOfHash(shaders::HashOf(shader));
      g_cls_map.emplace(shader, cls);
    }
  }
  slot.store((p << 8) | cls, std::memory_order_relaxed);
  return cls;
}

// The game's render thread (its calls come one at a time).
uint8_t g_vs_cls = kClsNone, g_ps_cls = kClsNone, g_cs_cls = kClsNone;
uint8_t g_state = kFrameStart;          // the furthest pass reached this tick (never a side pass)
bool g_depth_checked = false;           // the prepass's depth buffer looked up this tick
ID3D11Resource* g_prepass_depth = nullptr;  // (compared only, no reference held)
std::atomic<uint8_t> g_game_label{kBetween};  // the pass the game's next work belongs to
uint8_t g_limiter_prev = kBetween;  // the game's pass when it entered its limiter (its work there, if any, stays in it)

// ---- the mod's scopes (per thread) -----------------------------------------------------------------------------------
thread_local uint8_t t_stack[kDepth];
thread_local int t_depth = 0;
thread_local uint8_t t_stream = 0;
thread_local uint8_t t_streams[kDepth];
thread_local int t_stream_depth = 0;

inline uint8_t ScopeLabel() {
  const uint8_t top = t_stack[(t_depth < kDepth ? t_depth : kDepth) - 1];
  return top == kInherit ? g_game_label.load(std::memory_order_relaxed) : top;
}

std::atomic<bool> g_detail{false};

// The mod's work outside its passes: between ticks (and from the game's limiter on) its own row; during the tick
// sampled like the work slipped in between the game's draws (else it counts in the game's pass).
inline uint8_t ModLabel() {
  const uint8_t game = g_game_label.load(std::memory_order_relaxed);
  if (game == kBetween || game == kLimiter) return kModOther;
  return g_detail.load(std::memory_order_relaxed) ? kModTick : game;
}

// ---- marks ---------------------------------------------------------------------------------------------------------
struct Mark {
  uint8_t key;
  uint8_t enclosing;  // the game's pass at the time (for the sampled rows)
  int64_t qpc;
};
struct Record {
  ID3D11Query* disjoint = nullptr;
  std::vector<ID3D11Query*> ts;
  std::vector<Mark> marks;
  uint32_t n = 0;
  bool overflow = false;
  bool detail = false;
};

SRWLOCK g_lock = SRWLOCK_INIT;  // the records
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_imm = nullptr;
Record g_ring[kRing];
uint64_t g_write_seq = 0, g_read_seq = 0;
Record* g_cur = nullptr;
uint32_t g_tick = 0;
std::atomic<bool> g_recording{false};
std::atomic<uint8_t> g_last_key{kNoKey};
std::vector<uint64_t> g_ts_read;

double g_qpc_ms = 0.0;  // milliseconds per QPC count
std::atomic<uint64_t> g_self_marks{0};  // the profiler's own CPU time (TSC): writing marks
uint64_t g_self_read = 0;               // reading them back and the table (main thread)

void EmitLocked(ID3D11DeviceContext* c, uint8_t key) {
  Record* r = g_cur;
  if (!r || r->overflow) return;
  if (r->n >= kMaxMarks) {
    r->overflow = true;
    g_recording.store(false, std::memory_order_relaxed);
    return;
  }
  if (r->n == r->ts.size()) {
    ID3D11Query* q = nullptr;
    const D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP, 0};
    if (FAILED(g_device->CreateQuery(&d, &q)) || !q) {
      r->overflow = true;
      g_recording.store(false, std::memory_order_relaxed);
      return;
    }
    r->ts.push_back(q);
  }
  if (r->n == r->marks.size()) r->marks.resize(r->marks.size() + 256);
  c->End(r->ts[r->n]);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  r->marks[r->n] = {key, g_game_label.load(std::memory_order_relaxed), now.QuadPart};
  ++r->n;
  g_last_key.store(key, std::memory_order_relaxed);
}

void Emit(ID3D11DeviceContext* c, uint8_t key) {
  const uint64_t t0 = __rdtsc();
  AcquireSRWLockExclusive(&g_lock);
  if (g_recording.load(std::memory_order_relaxed) && g_last_key.load(std::memory_order_relaxed) != key) {
    EmitLocked(c, key);
  }
  ReleaseSRWLockExclusive(&g_lock);
  g_self_marks.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
}

// The work just labelled `inside` has been sent: the GPU's next work is the enclosing owner's (`after`). Without
// this mark the GPU's wait until that owner's next work would count in the mod's row.
void CloseTo(uint8_t inside, uint8_t after) {
  if (inside == after) return;
  const uint64_t t0 = __rdtsc();
  AcquireSRWLockExclusive(&g_lock);
  if (g_recording.load(std::memory_order_relaxed) && g_last_key.load(std::memory_order_relaxed) == inside) {
    EmitLocked(g_imm, after);
  }
  ReleaseSRWLockExclusive(&g_lock);
  g_self_marks.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
}

// ---- the window (main thread) ----------------------------------------------------------------------------------------
struct Sums {
  uint32_t ticks = 0;
  double gpu[kKeys] = {};
  double cpu[kKeys] = {};
  uint32_t marks[kKeys] = {};
};
struct Lag {
  uint8_t key;
  float ms;
};
struct Window {
  int64_t qpc0 = 0;
  uint64_t tsc0 = 0;
  uint32_t presents = 0;     // game Presents (ticks)
  uint32_t shown = 0;        // Presents that reached the display
  uint32_t skipped = 0;      // ticks not recorded (the ring was full)
  uint32_t dropped = 0;      // ticks recorded but left out (too many marks, or the GPU clock was disjoint)
  uint32_t in_between = 0;   // recorded ticks with in-between frame work
  uint64_t marks = 0, detail_marks = 0;
  double span = 0.0;         // the recorded ticks' length on the GPU's timeline
  Sums normal, detail;
  double extra_in[kKeys][kLabels] = {};  // sampled ticks: the sampled rows' time, by the game's pass they sat in
  std::vector<Lag> lags;
  // CPU (the hitch recorder's sums)
  uint32_t cpu_ticks = 0;
  double draws = 0, mod = 0, twin = 0, map = 0, present = 0;
} g_win;
std::atomic<uint32_t> g_shown{0};

int64_t g_ts_base = 0;  // the first timestamp read, and the CPU's time of that mark (GPU / CPU clock offset)
int64_t g_qpc_base = 0;
bool g_have_base = false;

// ---- GPU busy (the OS's count) ---------------------------------------------------------------------------------------
using PFN_QueryStatistics = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
struct Kmt {
  PFN_QueryStatistics fn = nullptr;
  LUID luid{};
  uint32_t nodes = 0;
  std::vector<int64_t> proc0, all0;
  bool unit_known = false;
  double unit_ms = 1e-4;  // RunningTime: 100 ns (the header says microseconds; checked against the clock)
} g_kmt;
IDXGIAdapter3* g_adapter3 = nullptr;

bool KmtRead(uint32_t node, bool process, int64_t* out) {
  D3DKMT_QUERYSTATISTICS q{};
  q.Type = process ? D3DKMT_QUERYSTATISTICS_PROCESS_NODE : D3DKMT_QUERYSTATISTICS_NODE;
  q.AdapterLuid = g_kmt.luid;
  if (process) {
    q.hProcess = GetCurrentProcess();
    q.QueryProcessNode.NodeId = node;
  } else {
    q.QueryNode.NodeId = node;
  }
  if (g_kmt.fn(&q) != 0) return false;
  *out = process ? q.QueryResult.ProcessNodeInformation.RunningTime.QuadPart
                 : q.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;
  return true;
}

void KmtSnapshot(std::vector<int64_t>* proc, std::vector<int64_t>* all) {
  proc->assign(g_kmt.nodes, -1);
  all->assign(g_kmt.nodes, -1);
  if (!g_kmt.fn) return;
  for (uint32_t i = 0; i < g_kmt.nodes; ++i) {
    KmtRead(i, true, &(*proc)[i]);
    KmtRead(i, false, &(*all)[i]);
  }
}

void KmtInit(ID3D11Device* device) {
  g_kmt = {};
  if (g_adapter3) g_adapter3->Release(), g_adapter3 = nullptr;
  IDXGIDevice* dxgi = nullptr;
  IDXGIAdapter* adapter = nullptr;
  if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))) && dxgi &&
      SUCCEEDED(dxgi->GetAdapter(&adapter)) && adapter) {
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(adapter->GetDesc(&desc))) g_kmt.luid = desc.AdapterLuid;
    adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&g_adapter3));
  }
  if (adapter) adapter->Release();
  if (dxgi) dxgi->Release();
  HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
  if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
  g_kmt.fn = gdi ? reinterpret_cast<PFN_QueryStatistics>(GetProcAddress(gdi, "D3DKMTQueryStatistics")) : nullptr;
  if (g_kmt.fn) {
    D3DKMT_QUERYSTATISTICS q{};
    q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
    q.AdapterLuid = g_kmt.luid;
    if (g_kmt.fn(&q) == 0) g_kmt.nodes = std::min<uint32_t>(q.QueryResult.AdapterInformation.NodeCount, 64);
  }
  if (!g_kmt.nodes) NR_WARN("profiler: the OS's GPU statistics (D3DKMTQueryStatistics) are not available");
}

// ---- CPU time per thread ---------------------------------------------------------------------------------------------
struct Thread {
  DWORD id = 0;
  HANDLE handle = nullptr;
  uint64_t cycles0 = 0;
  bool draws = false, presents = false;
};
std::mutex g_thread_mutex;
std::vector<Thread> g_threads;

void NoteThread(DWORD id, bool draws, bool presents) {
  std::lock_guard lock(g_thread_mutex);
  for (Thread& t : g_threads) {
    if (t.id == id) {
      t.draws |= draws;
      t.presents |= presents;
      return;
    }
  }
  if (g_threads.size() >= 16) return;
  Thread t;
  t.id = id;
  t.handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
  if (t.handle) QueryThreadCycleTime(t.handle, &t.cycles0);
  t.draws = draws;
  t.presents = presents;
  g_threads.push_back(t);
}

// ---- the table -------------------------------------------------------------------------------------------------------
struct OutRow {
  std::string name;
  double ms = 0, share = 0, cpu = 0, marks = 0;
  int paced = -1;  // % of the row's ends at which the GPU had caught up with the CPU
  bool mod = false;
};
struct Snapshot {
  bool valid = false;
  std::string head, totals, cpu;
  std::vector<OutRow> rows;
};
std::mutex g_snap_mutex;
Snapshot g_snap;

void StartWindow() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  g_win = {};
  g_win.qpc0 = now.QuadPart;
  g_win.tsc0 = __rdtsc();
  g_win.lags.reserve(1 << 16);
  KmtSnapshot(&g_kmt.proc0, &g_kmt.all0);
  std::lock_guard lock(g_thread_mutex);
  for (Thread& t : g_threads) {
    if (t.handle) QueryThreadCycleTime(t.handle, &t.cycles0);
  }
}

void CloseWindow() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const double secs = static_cast<double>(now.QuadPart - g_win.qpc0) * g_qpc_ms / 1000.0;
  const double wall_ms = secs * 1000.0;
  const uint64_t tsc = __rdtsc() - g_win.tsc0;
  const double ms_per_cycle = tsc ? wall_ms / static_cast<double>(tsc) : 0.0;
  Window& w = g_win;
  const uint32_t nn = w.normal.ticks, nd = w.detail.ticks, n = nn + nd;

  char head[640], totals[400], cpu[640];
  std::vector<OutRow> rows;
  if (n) {
    // The rows: ms a tick, from the ticks that were not sampled (their marks are few). On those the sampled rows'
    // work sat in a game pass: the sampled ticks say which share of that pass it was.
    const Sums& base = nn ? w.normal : w.detail;
    const double nb = nn ? nn : nd;
    double ms[kKeys] = {}, cpu_ms[kKeys] = {};
    for (int k = 0; k < kKeys; ++k) {
      const uint8_t l = LabelOf(k);
      if (IsExtra(l)) {
        cpu_ms[k] = nd ? w.detail.cpu[k] / nd : 0.0;
        if (!nn) ms[k] = nd ? w.detail.gpu[k] / nd : 0.0;
      } else {
        cpu_ms[k] = base.cpu[k] / nb;
        ms[k] = base.gpu[k] / nb;
      }
    }
    if (nn && nd) {
      for (int L = 0; L < kLabels; ++L) {
        double sampled = w.detail.gpu[L];  // the pass on the sampled ticks, the mod's work in it included
        for (int k = 0; k < kKeys; ++k) sampled += w.extra_in[k][L];
        if (sampled <= 0.0) continue;
        const double pass = ms[L];  // the same, on the other ticks
        for (int k = 0; k < kKeys; ++k) {
          if (w.extra_in[k][L] <= 0.0) continue;
          const double share = pass * w.extra_in[k][L] / sampled;
          ms[k] += share;
          ms[L] -= share;
        }
      }
    }
    // How often the GPU had caught up with the CPU at a row's end: its mark reached within kPacedMs of the quickest
    // the GPU ever reached a mark in this window.
    int paced[kKeys] = {}, ends[kKeys] = {};
    float floor = 1e30f;
    for (const Lag& l : w.lags) floor = std::min(floor, l.ms);
    for (const Lag& l : w.lags) {
      ++ends[l.key];
      if (l.ms - floor < kPacedMs) ++paced[l.key];
    }
    const double span = w.span / n;  // (all ticks: the marks of the sampled ones do not lengthen the tick)
    double game = 0, mod = 0, between = 0;
    for (int k = 0; k < kKeys; ++k) {
      const uint8_t l = LabelOf(k);
      if (ms[k] < 0.0005 && cpu_ms[k] < 0.0005) continue;
      if (IsGame(l)) game += ms[k];
      else if (IsMod(l)) mod += ms[k];
      else between += ms[k];
      OutRow r;
      r.name = Name(l);
      if (k >= kLabels) r.name += " [in-between]";
      r.ms = ms[k];
      r.share = span > 0 ? 100.0 * ms[k] / span : 0.0;
      r.cpu = cpu_ms[k];
      r.marks = IsExtra(l) ? (nd ? static_cast<double>(w.detail.marks[k]) / nd : 0.0)
                           : static_cast<double>(base.marks[k]) / nb;
      r.paced = ends[k] ? static_cast<int>(100.0 * paced[k] / ends[k] + 0.5) : -1;
      r.mod = IsMod(l);
      rows.push_back(std::move(r));
    }
    std::sort(rows.begin(), rows.end(), [](const OutRow& a, const OutRow& b) { return a.ms > b.ms; });

    // The OS's count of the GPU's busy time: the engine this process used most (the 3D engine).
    std::vector<int64_t> proc1, all1;
    KmtSnapshot(&proc1, &all1);
    int node = -1;
    int64_t best = 0;
    for (uint32_t i = 0; i < g_kmt.nodes; ++i) {
      if (proc1[i] < 0 || g_kmt.proc0[i] < 0) continue;
      const int64_t d = proc1[i] - g_kmt.proc0[i];
      if (d > best) best = d, node = static_cast<int>(i);
    }
    char busy[200] = "GPU busy: not available";
    if (node >= 0 && w.presents) {
      const int64_t all = all1[node] >= 0 && g_kmt.all0[node] >= 0 ? all1[node] - g_kmt.all0[node] : -1;
      // The unit: 100 ns unless that leaves the engine busier than the clock allows... in microseconds it would be
      // 10x more, so a reading above 100% in microseconds settles it as 100 ns.
      if (!g_kmt.unit_known && all > 0 && static_cast<double>(all) * 1e-3 > wall_ms * 1.05) g_kmt.unit_known = true;
      const double busy_ms = static_cast<double>(best) * g_kmt.unit_ms;
      const double per_tick = busy_ms / w.presents;
      const double tick_ms = wall_ms / w.presents;
      snprintf(busy, sizeof(busy),
               "GPU busy %.2f ms a tick (%.0f%%), idle %.2f ms (%.0f%%) [OS count, engine %d%s; all programs %.0f%%]",
               per_tick, 100.0 * busy_ms / wall_ms, std::max(0.0, tick_ms - per_tick),
               std::max(0.0, 100.0 - 100.0 * busy_ms / wall_ms), node, g_kmt.unit_known ? "" : ", unit unconfirmed",
               all >= 0 ? 100.0 * static_cast<double>(all) * g_kmt.unit_ms / wall_ms : -1.0);
    }
    snprintf(head, sizeof(head),
             "profiler: %.1f s | %.1f ticks a second (%.2f ms), %.1f frames shown a second, in-between frame work on "
             "%.0f%% of ticks | %s | %u ticks read (%u sampled, %u skipped, %u left out) | marks %.0f a tick, %.0f "
             "on sampled ticks",
             secs, w.presents / secs, w.presents ? wall_ms / w.presents : 0.0, w.shown / secs,
             100.0 * w.in_between / n, busy, n, nd, w.skipped, w.dropped,
             nn ? static_cast<double>(w.marks - w.detail_marks) / nn : 0.0,
             nd ? static_cast<double>(w.detail_marks) / nd : 0.0);
    snprintf(totals, sizeof(totals),
             "profiler: the GPU's timeline %.2f ms a tick = game %.2f + mod %.2f + at the limiter and between ticks "
             "%.2f (rows count the GPU's waits for the CPU inside them)",
             span, game, mod, between);
  } else {
    snprintf(head, sizeof(head), "profiler: %.1f s | no tick read (%u presents, %u skipped, %u left out)", secs,
             w.presents, w.skipped, w.dropped);
    totals[0] = 0;
  }

  // CPU: the threads that drew the game's frames and called Present.
  double draw_ms = 0, present_ms = 0;
  int draw_threads = 0;
  bool same = false;
  {
    std::lock_guard lock(g_thread_mutex);
    for (Thread& t : g_threads) {
      uint64_t c = 0;
      if (!t.handle || !QueryThreadCycleTime(t.handle, &c)) continue;
      const double m = static_cast<double>(c - t.cycles0) * ms_per_cycle;
      if (t.draws) draw_ms += m, ++draw_threads;
      if (t.presents && !t.draws) present_ms += m;
      if (t.presents && t.draws) same = true;
    }
  }
  const double ticks = w.presents ? static_cast<double>(w.presents) : 1.0;
  const double ct = w.cpu_ticks ? static_cast<double>(w.cpu_ticks) : 1.0;
  char vram[120] = "";
  if (g_adapter3) {
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (SUCCEEDED(g_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
      snprintf(vram, sizeof(vram), " | video memory %.2f GB in use, budget %.2f GB",
               static_cast<double>(info.CurrentUsage) / 1073741824.0, static_cast<double>(info.Budget) / 1073741824.0);
    }
  }
  const double self_marks = static_cast<double>(g_self_marks.exchange(0, std::memory_order_relaxed)) * ms_per_cycle;
  const double self_read = static_cast<double>(g_self_read) * ms_per_cycle;
  g_self_read = 0;
  snprintf(cpu, sizeof(cpu),
           "profiler: CPU: draw thread%s %.0f%% busy (%.2f ms a tick, waits that spin included: the game's draws "
           "inside the driver %.2f, the mod around them %.2f, twin lists %.2f, Map %.2f)%s | Present thread %.0f%% "
           "busy (Present %.2f ms a tick) | the profiler itself %.3f ms a tick (marks %.3f, reading back %.3f)%s",
           draw_threads > 1 ? "s" : "", 100.0 * draw_ms / wall_ms, draw_ms / ticks, w.draws / ct, w.mod / ct,
           w.twin / ct, w.map / ct, same ? " (also calls Present)" : "", 100.0 * present_ms / wall_ms,
           w.present / ct, (self_marks + self_read) / ticks, self_marks / ticks, self_read / ticks, vram);

  NR_INFO("%s", head);
  if (!rows.empty()) {
    NR_INFO("profiler:   ms/tick  share  cpu ms  cpu-paced  marks  pass");
    for (const OutRow& r : rows) {
      char paced[16] = "     -";
      if (r.paced >= 0) snprintf(paced, sizeof(paced), "%5d%%", r.paced);
      NR_INFO("profiler: %8.3f %5.1f%% %7.3f     %s %6.1f  %s", r.ms, r.share, r.cpu, paced, r.marks, r.name.c_str());
    }
    NR_INFO("%s", totals);
  }
  NR_INFO("%s", cpu);

  {
    std::lock_guard lock(g_snap_mutex);
    g_snap.valid = true;
    g_snap.head = head + 10;  // (without "profiler: ")
    g_snap.totals = totals[0] ? totals + 10 : "";
    g_snap.cpu = cpu + 10;
    g_snap.rows = std::move(rows);
  }
  StartWindow();
}

// ---- reading the ring back (main thread, the records' lock held) -----------------------------------------------------
void Accumulate(const Record& r, uint64_t frequency) {
  Window& w = g_win;
  Sums& s = r.detail ? w.detail : w.normal;
  const double to_ms = 1000.0 / static_cast<double>(frequency);
  const std::vector<uint64_t>& ts = g_ts_read;
  if (!g_have_base) {
    g_have_base = true;
    g_ts_base = static_cast<int64_t>(ts[0]);
    g_qpc_base = r.marks[0].qpc;
  }
  ++s.ticks;
  w.marks += r.n;
  if (r.detail) w.detail_marks += r.n;
  w.span += ts[r.n - 1] > ts[0] ? static_cast<double>(ts[r.n - 1] - ts[0]) * to_ms : 0.0;
  bool in_between = false;
  for (uint32_t i = 0; i + 1 < r.n; ++i) {
    const uint8_t key = r.marks[i].key;
    const double g = ts[i + 1] > ts[i] ? static_cast<double>(ts[i + 1] - ts[i]) * to_ms : 0.0;
    s.gpu[key] += g;
    s.cpu[key] += static_cast<double>(r.marks[i + 1].qpc - r.marks[i].qpc) * g_qpc_ms;
    ++s.marks[key];
    const uint8_t l = LabelOf(key);
    if (r.detail && IsExtra(l) && r.marks[i].enclosing < kLabels) w.extra_in[key][r.marks[i].enclosing] += g;
    if (key >= kLabels || l == kTwin) in_between = true;
    const double lag = static_cast<double>(static_cast<int64_t>(ts[i + 1]) - g_ts_base) * to_ms -
                       static_cast<double>(r.marks[i + 1].qpc - g_qpc_base) * g_qpc_ms;
    if (!r.detail && w.lags.size() < (1u << 20)) w.lags.push_back({key, static_cast<float>(lag)});
  }
  if (in_between) ++w.in_between;
}

void ReadBackLocked(ID3D11DeviceContext* c) {
  while (g_read_seq < g_write_seq) {
    Record& r = g_ring[g_read_seq % kRing];
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    HRESULT hr = c->GetData(r.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr == S_FALSE) return;
    bool ok = hr == S_OK && !dj.Disjoint && dj.Frequency && !r.overflow && r.n >= 2;
    if (ok) {
      g_ts_read.resize(r.n);
      for (uint32_t i = 0; i < r.n; ++i) {
        hr = c->GetData(r.ts[i], &g_ts_read[i], sizeof(uint64_t), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE) return;  // (not yet: again at the next Present)
        if (hr != S_OK) {
          ok = false;
          break;
        }
      }
    }
    if (ok) Accumulate(r, dj.Frequency);
    else ++g_win.dropped;
    ++g_read_seq;
  }
}

void ReleaseRing() {
  for (Record& r : g_ring) {
    if (r.disjoint) r.disjoint->Release();
    for (ID3D11Query* q : r.ts) q->Release();
    r = Record{};
  }
  g_cur = nullptr;
  g_write_seq = g_read_seq = 0;
}

void Stop() {
  g_on = false;
  AcquireSRWLockExclusive(&g_lock);
  g_recording.store(false);
  ReleaseRing();
  ReleaseSRWLockExclusive(&g_lock);
  if (g_adapter3) g_adapter3->Release(), g_adapter3 = nullptr;
  {
    std::lock_guard lock(g_snap_mutex);
    g_snap = Snapshot{};
  }
  NR_INFO("profiler: off");
}

void Start(ID3D11Device* device, ID3D11DeviceContext* c) {
  if (g_on) Stop();
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  g_qpc_ms = 1000.0 / static_cast<double>(freq.QuadPart);
  AcquireSRWLockExclusive(&g_lock);
  g_device = device;
  g_imm = c;
  bool ok = true;
  for (Record& r : g_ring) {
    const D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    if (FAILED(device->CreateQuery(&d, &r.disjoint))) ok = false;
    r.marks.resize(512);
  }
  if (!ok) ReleaseRing();
  ReleaseSRWLockExclusive(&g_lock);
  if (!ok) {
    NR_WARN("profiler: no timestamp queries: not started");
    return;
  }
  {
    std::lock_guard lock(g_cls_mutex);
    g_cls_map.clear();
    for (auto& e : g_cls_cache) e.store(0, std::memory_order_relaxed);
  }
  g_vs_cls = g_ps_cls = g_cs_cls = kClsNone;
  g_have_base = false;
  KmtInit(device);
  StartWindow();
  g_on = true;
  NR_INFO("profiler: on: the GPU's time pass by pass, a table every %.0f s (the rows marked 1 tick in 8 are "
          "measured on those ticks only); the classes of the game's shaders follow from their next bind",
          kWindowSeconds);
}

}  // namespace

namespace {
LUID g_count_luid{};
bool g_count_adapter = false;
}  // namespace

void GpuCountAdapter(ID3D11Device* device) {
  if (!device || g_count_adapter) return;
  IDXGIDevice* dxgi = nullptr;
  IDXGIAdapter* adapter = nullptr;
  if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))) && dxgi &&
      SUCCEEDED(dxgi->GetAdapter(&adapter)) && adapter) {
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(adapter->GetDesc(&desc))) {
      g_count_luid = desc.AdapterLuid;
      g_count_adapter = true;
    }
  }
  if (adapter) adapter->Release();
  if (dxgi) dxgi->Release();
}

double GpuRunningMs() {
  static PFN_QueryStatistics fn = nullptr;
  static int node = -1;
  static uint32_t calls = 0;
  if (!g_count_adapter) return -1.0;
  // (The engine is looked for at the first call, and again every 40 calls while there is none: the process has to
  // have run work on it first.)
  if (node < 0 && calls++ % 40 == 0) {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    fn = gdi ? reinterpret_cast<PFN_QueryStatistics>(GetProcAddress(gdi, "D3DKMTQueryStatistics")) : nullptr;
    uint32_t nodes = 0;
    if (fn) {
      D3DKMT_QUERYSTATISTICS q{};
      q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
      q.AdapterLuid = g_count_luid;
      if (fn(&q) == 0) nodes = std::min<uint32_t>(q.QueryResult.AdapterInformation.NodeCount, 64);
    }
    int64_t best = 0;
    for (uint32_t i = 0; i < nodes; ++i) {
      D3DKMT_QUERYSTATISTICS q{};
      q.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
      q.AdapterLuid = g_count_luid;
      q.hProcess = GetCurrentProcess();
      q.QueryProcessNode.NodeId = i;
      if (fn(&q) != 0) continue;
      const int64_t ran = q.QueryResult.ProcessNodeInformation.RunningTime.QuadPart;
      if (ran > best) best = ran, node = static_cast<int>(i);
    }
  }
  if (node < 0 || !fn) return -1.0;
  D3DKMT_QUERYSTATISTICS q{};
  q.Type = D3DKMT_QUERYSTATISTICS_NODE;
  q.AdapterLuid = g_count_luid;
  q.QueryNode.NodeId = static_cast<uint32_t>(node);
  if (fn(&q) != 0) return -1.0;
  // (RunningTime: 100 ns, as the profiler's table found it.)
  return static_cast<double>(q.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart) * 1e-4;
}

// ---- the game's calls --------------------------------------------------------------------------------------------------
void OnSetShaderImpl(int stage, ID3D11DeviceChild* shader) {
  if (t_depth > 0) return;  // (a bind of the mod's, made as a game call)
  if (stage == 0) {
    g_vs_cls = Classify(shader);
  } else if (stage == 4) {
    g_ps_cls = Classify(shader);
  } else if (stage == 5) {
    g_cs_cls = Classify(shader);
  }
}

namespace {
// A draw whose shaders open nothing, at the two places where the targets tell the pass: the frame's first draws into
// a depth buffer alone open the prepass (and name its depth buffer); after the fog (or DOF, in cutscenes) a draw into
// that depth buffer opens the transparents. Returns the draw's label.
uint8_t ByTargets(ID3D11DeviceContext* c) {
  const bool first = g_state == kFrameStart;
  if (!first && !((g_state == kFog || g_state == kDof) && g_depth_checked)) return g_state;
  ID3D11RenderTargetView* rtv = nullptr;
  ID3D11DepthStencilView* dsv = nullptr;
  c->OMGetRenderTargets(1, &rtv, &dsv);
  ID3D11Resource* depth = nullptr;
  if (dsv) dsv->GetResource(&depth);
  if (first) {
    if (depth && !rtv) {
      g_state = kPrepass;
      g_prepass_depth = depth;
      g_depth_checked = true;
    }
  } else if (depth && depth == g_prepass_depth) {
    g_state = kTransparent;
  }
  if (depth) depth->Release();
  if (dsv) dsv->Release();
  if (rtv) rtv->Release();
  return g_state;
}
}  // namespace

void GameDrawImpl(ID3D11DeviceContext* c, DrawKind kind) {
  if (t_depth > 0) return;  // (the mod's draws made as game calls)
  if (g_game_label.load(std::memory_order_relaxed) == kBetween) NoteThread(GetCurrentThreadId(), true, false);
  uint8_t cls = kind == kDispatch ? g_cs_cls : g_ps_cls;
  if (kind != kDispatch && cls == kClsNone) cls = g_vs_cls;
  uint8_t label;
  if (cls != kClsNone && (cls & kSideBit)) {
    label = static_cast<uint8_t>(cls & ~kSideBit);  // a side pass: this work only
  } else if (cls < kLabels && cls >= g_state) {
    label = g_state = cls;  // a pass opens
  } else if (cls == kClsNone && kind != kDispatch) {
    label = ByTargets(c);
  } else {
    label = g_state;  // (an anchor of a pass the frame has gone past: the shader is shared, e.g. alpha test)
  }
  g_game_label.store(label, std::memory_order_relaxed);
}

void GameCopyImpl() {
  if (t_depth > 0) return;
  uint8_t label = g_game_label.load(std::memory_order_relaxed);
  if (label == kLimiter) label = g_limiter_prev;
  if (label == kBetween) label = kFrameStart;
  g_game_label.store(label, std::memory_order_relaxed);
}

void WorkImpl(ID3D11DeviceContext* c, bool game) {
  if (c != g_imm || !g_recording.load(std::memory_order_relaxed)) return;
  uint8_t label;
  if (t_depth > 0) {
    label = ScopeLabel();
  } else if (game) {
    label = g_game_label.load(std::memory_order_relaxed);
    if (label == kLimiter) label = g_limiter_prev;
    if (label == kBetween) {
      label = kFrameStart;
      g_game_label.store(label, std::memory_order_relaxed);
    }
  } else {
    label = ModLabel();
  }
  const uint8_t key = Key(label, t_stream);
  if (g_last_key.load(std::memory_order_relaxed) == key) return;
  Emit(c, key);
}

void AfterModWorkImpl(ID3D11DeviceContext* c) {
  if (c != g_imm || t_depth > 0 || !g_recording.load(std::memory_order_relaxed)) return;
  const uint8_t label = ModLabel();
  if (label != kModOther && label != kModTick) return;  // (counted in the game's pass)
  const uint8_t inside = Key(label, t_stream);
  if (g_last_key.load(std::memory_order_relaxed) != inside) return;
  CloseTo(inside, g_game_label.load(std::memory_order_relaxed));
}

void PushImpl(uint8_t label) {
  uint8_t v = label;
  const uint8_t game = g_game_label.load(std::memory_order_relaxed);
  if (label == kDlaaBefore) v = game == kVelocity ? kDlaaVectors : kDlaa;
  else if (label == kDlaaAfter) v = kDlaaVectors;  // (no water pass here)
  if (IsExtra(v) && !g_detail.load(std::memory_order_relaxed)) v = kInherit;
  if (t_depth < kDepth) t_stack[t_depth] = v;
  ++t_depth;
}

void PopImpl() {
  if (t_depth <= 0) return;
  const uint8_t inside_label = ScopeLabel();
  --t_depth;
  if (!g_recording.load(std::memory_order_relaxed)) return;
  const uint8_t inside = Key(inside_label, t_stream);
  if (g_last_key.load(std::memory_order_relaxed) != inside) return;
  const uint8_t after_label = t_depth > 0 ? ScopeLabel() : g_game_label.load(std::memory_order_relaxed);
  CloseTo(inside, Key(after_label, t_stream));
}

void PushStreamImpl(bool in_between) {
  if (t_stream_depth < kDepth) t_streams[t_stream_depth] = t_stream;
  ++t_stream_depth;
  t_stream = in_between ? 1 : 0;
}

void PopStreamImpl() {
  if (t_stream_depth <= 0) return;
  const uint8_t before = t_stream;
  --t_stream_depth;
  t_stream = t_stream_depth < kDepth ? t_streams[t_stream_depth] : 0;
  if (t_depth <= 0 || before == t_stream || !g_recording.load(std::memory_order_relaxed)) return;
  const uint8_t label = ScopeLabel();
  const uint8_t inside = Key(label, before);
  if (g_last_key.load(std::memory_order_relaxed) != inside) return;
  CloseTo(inside, Key(label, t_stream));
}

// ---- the tick ----------------------------------------------------------------------------------------------------------
void OnLimiterImpl() {
  const uint8_t game = g_game_label.load(std::memory_order_relaxed);
  if (game == kLimiter) return;
  g_limiter_prev = game;
  g_game_label.store(kLimiter, std::memory_order_relaxed);
  if (!g_imm || t_depth > 0 || !g_recording.load(std::memory_order_relaxed)) return;
  Emit(g_imm, kLimiter);
  // The mark goes to the GPU now. With the 120 FPS code off the game's limiter sleeps before its Present and nothing
  // sends the frame meanwhile: the GPU got the frame after the sleep and its wait showed in "Frame start" (8-10 ms
  // at 60 FPS, 2026-12-05 20:55). (With the 120 FPS code on it flushes here itself; then this one costs nothing.)
  // A side effect with the profiler on and the 120 FPS code off: the frame is drawn during the sleep, not after it.
  const uint64_t t0 = __rdtsc();
  g_imm->Flush();
  g_self_marks.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
}

void OnGamePresent(ID3D11Device* device, ID3D11DeviceContext* c) {
  const bool want = Settings().profiler && device && c;
  if (want && (!g_on || device != g_device || c != g_imm)) Start(device, c);
  else if (!want && g_on) Stop();
  if (!g_on) return;
  NoteThread(GetCurrentThreadId(), false, true);
  ++g_win.presents;

  const uint64_t self0 = __rdtsc();
  AcquireSRWLockExclusive(&g_lock);
  if (g_cur) {  // the tick's last mark: its rows end here
    if (!g_cur->overflow) EmitLocked(c, kBetween);
    c->End(g_cur->disjoint);
    ++g_write_seq;
    g_cur = nullptr;
  }
  ReadBackLocked(c);
  // A new tick: the game's passes start over.
  g_state = kFrameStart;
  g_depth_checked = false;
  g_game_label.store(kBetween, std::memory_order_relaxed);
  ++g_tick;
  if (g_write_seq - g_read_seq < kRing) {
    Record& r = g_ring[g_write_seq % kRing];
    r.n = 0;
    r.overflow = false;
    r.detail = g_tick % kDetailEvery == 0;
    g_detail.store(r.detail, std::memory_order_relaxed);
    c->Begin(r.disjoint);
    g_cur = &r;
    g_recording.store(true, std::memory_order_relaxed);
    g_last_key.store(kNoKey, std::memory_order_relaxed);
    EmitLocked(c, kBetween);
  } else {
    g_recording.store(false, std::memory_order_relaxed);
    ++g_win.skipped;
  }
  ReleaseSRWLockExclusive(&g_lock);
  // The marks go to the GPU now: the 120 FPS code's free rate drops the game's Present, and without a flush they
  // would wait in the driver for the next tick's draws, so the GPU's idle time between ticks would land in the
  // tick's last row (the output copy) instead of "Between ticks".
  c->Flush();
  g_self_read += __rdtsc() - self0;

  g_win.shown += g_shown.exchange(0, std::memory_order_relaxed);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (static_cast<double>(now.QuadPart - g_win.qpc0) * g_qpc_ms >= kWindowSeconds * 1000.0) CloseWindow();
}

void CountPresent() {
  if (g_on) g_shown.fetch_add(1, std::memory_order_relaxed);
}

void OnCpuTick(const CpuTick& t) {
  if (!g_on) return;
  Window& w = g_win;
  ++w.cpu_ticks;
  w.draws += t.draws;
  w.mod += t.mod;
  w.twin += t.twin;
  w.map += t.map;
  w.present += t.present;
  if (t.draw_thread) NoteThread(t.draw_thread, true, false);
}

// ---- the developer overlay ---------------------------------------------------------------------------------------------
void DrawOverlayPanel() {
  if (!g_on) return;
  if (!ImGui::CollapsingHeader("Profiler", ImGuiTreeNodeFlags_DefaultOpen)) return;
  std::lock_guard lock(g_snap_mutex);
  if (!g_snap.valid) {
    ImGui::TextDisabled("Measuring: the first table comes after %.0f s", kWindowSeconds);
    return;
  }
  ImGui::TextWrapped("%s", g_snap.head.c_str());
  if (ImGui::BeginTable("profiler", 6, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
    ImGui::TableSetupColumn("ms/tick");
    ImGui::TableSetupColumn("share");
    ImGui::TableSetupColumn("cpu ms");
    ImGui::TableSetupColumn("cpu-paced");
    ImGui::TableSetupColumn("marks");
    ImGui::TableSetupColumn("pass");
    ImGui::TableHeadersRow();
    for (const OutRow& r : g_snap.rows) {
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::Text("%.3f", r.ms);
      ImGui::TableNextColumn();
      ImGui::Text("%.1f%%", r.share);
      ImGui::TableNextColumn();
      ImGui::Text("%.3f", r.cpu);
      ImGui::TableNextColumn();
      if (r.paced >= 0) ImGui::Text("%d%%", r.paced);
      else ImGui::TextUnformatted("-");
      ImGui::TableNextColumn();
      ImGui::Text("%.1f", r.marks);
      ImGui::TableNextColumn();
      if (r.mod) ImGui::TextColored(ImVec4(0.55f, 0.8f, 1.0f, 1.0f), "%s", r.name.c_str());
      else ImGui::TextUnformatted(r.name.c_str());
    }
    ImGui::EndTable();
  }
  if (!g_snap.totals.empty()) ImGui::TextWrapped("%s", g_snap.totals.c_str());
  ImGui::TextWrapped("%s", g_snap.cpu.c_str());
}

}  // namespace nr::prof

#include "render/frame_stats.h"

#include <windows.h>

#include <atomic>

namespace nr::stats {
namespace {

std::atomic<uint32_t> g_draws{0};
std::atomic<uint32_t> g_dispatches{0};
bool g_paused = false;
Snapshot g_snapshot;
LARGE_INTEGER g_last{};
LARGE_INTEGER g_freq{};

}  // namespace

void CountDraw() {
  if (!g_paused) g_draws.fetch_add(1, std::memory_order_relaxed);
}

void CountDispatch() {
  if (!g_paused) g_dispatches.fetch_add(1, std::memory_order_relaxed);
}

void SetPaused(bool paused) { g_paused = paused; }

void OnPresent() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (g_freq.QuadPart == 0) QueryPerformanceFrequency(&g_freq);

  Snapshot& s = g_snapshot;
  if (g_last.QuadPart != 0) {
    const float ms = static_cast<float>(static_cast<double>(now.QuadPart - g_last.QuadPart) * 1000.0 /
                                        static_cast<double>(g_freq.QuadPart));
    s.frame_ms[s.head] = ms;
    s.head = (s.head + 1) % kHistory;

    float sum = 0.0f, max = 0.0f;
    int n = 0;
    for (float v : s.frame_ms) {
      if (v <= 0.0f) continue;
      sum += v;
      max = v > max ? v : max;
      ++n;
    }
    s.avg_ms = n ? sum / static_cast<float>(n) : 0.0f;
    s.max_ms = max;
  }
  g_last = now;

  s.draws = g_draws.exchange(0, std::memory_order_relaxed);
  s.dispatches = g_dispatches.exchange(0, std::memory_order_relaxed);
  ++s.frame_index;
}

const Snapshot& Get() { return g_snapshot; }

}  // namespace nr::stats

#include "core/hooks.h"

#include <MinHook.h>

#include <windows.h>

#include <atomic>
#include <mutex>
#include <unordered_set>

#include "core/log.h"

namespace nr::hooks {
namespace {

std::mutex g_mutex;
std::unordered_set<void*> g_installed;

thread_local int t_batch_depth = 0;
thread_local int t_batch_queued = 0;  // hooks this thread's batch has waiting to be switched on

std::atomic<int> g_hooks{0}, g_stops{0};
std::atomic<long long> g_stop_us{0};

long long NowUs() {
  static LARGE_INTEGER freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f;
  }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart * 1000000 / freq.QuadPart;
}

void CountStop(int hooks, long long t0) {
  g_hooks.fetch_add(hooks, std::memory_order_relaxed);
  g_stops.fetch_add(1, std::memory_order_relaxed);
  g_stop_us.fetch_add(NowUs() - t0, std::memory_order_relaxed);
}

}  // namespace

Batch::Batch() { ++t_batch_depth; }

Batch::~Batch() {
  if (--t_batch_depth != 0 || t_batch_queued == 0) return;
  const int n = t_batch_queued;
  t_batch_queued = 0;
  MH_STATUS s;
  long long t0;
  {
    std::lock_guard lock(g_mutex);
    t0 = NowUs();
    s = MH_ApplyQueued();
    CountStop(n, t0);
  }
  if (s != MH_OK) {
    NR_ERROR("Switching %d hooks on together failed: %s", n, MH_StatusToString(s));
  } else {
    NR_DEBUG("%d hooks switched on together in %.1f ms", n, (NowUs() - t0) / 1000.0);
  }
}

Cost Total() {
  Cost c;
  c.hooks = g_hooks.load(std::memory_order_relaxed);
  c.stops = g_stops.load(std::memory_order_relaxed);
  c.ms = g_stop_us.load(std::memory_order_relaxed) / 1000.0;
  return c;
}

bool Init() {
  const MH_STATUS s = MH_Initialize();
  if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
    NR_ERROR("MinHook init failed: %s", MH_StatusToString(s));
    return false;
  }
  return true;
}

bool Install(void* target, void* detour, void** original, const char* name) {
  if (!target) {
    NR_ERROR("Hook %s: null target", name);
    return false;
  }
  std::lock_guard lock(g_mutex);
  if (g_installed.contains(target)) return true;

  MH_STATUS s = MH_CreateHook(target, detour, original);
  if (s == MH_OK) {
    if (t_batch_depth > 0) {
      s = MH_QueueEnableHook(target);
      if (s == MH_OK) ++t_batch_queued;
    } else {
      const long long t0 = NowUs();
      s = MH_EnableHook(target);
      CountStop(1, t0);
    }
  }
  if (s != MH_OK) {
    NR_ERROR("Hook %s at %p failed: %s", name, target, MH_StatusToString(s));
    return false;
  }
  g_installed.insert(target);
  NR_DEBUG("Hooked %s at %p", name, target);
  return true;
}

}  // namespace nr::hooks

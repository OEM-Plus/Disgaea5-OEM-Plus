#include "core/hooks.h"

#include <MinHook.h>

#include <mutex>
#include <unordered_set>

#include "core/log.h"

namespace nr::hooks {
namespace {

std::mutex g_mutex;
std::unordered_set<void*> g_installed;

}  // namespace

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
  if (s == MH_OK) s = MH_EnableHook(target);
  if (s != MH_OK) {
    NR_ERROR("Hook %s at %p failed: %s", name, target, MH_StatusToString(s));
    return false;
  }
  g_installed.insert(target);
  NR_DEBUG("Hooked %s at %p", name, target);
  return true;
}

}  // namespace nr::hooks

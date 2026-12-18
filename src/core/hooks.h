#pragma once

#include <cstddef>

namespace nr::hooks {

bool Init();

// Inline-hooks `target` (MinHook) and enables the hook immediately.
// Hooking an already-hooked target is a no-op that returns true.
bool Install(void* target, void* detour, void** original, const char* name);

template <class Fn>
bool Install(void* target, Fn detour, Fn* original, const char* name) {
  return Install(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(original), name);
}

// Hooks the function behind slot `index` of a COM object's vtable. This patches
// the implementation itself, so every object of that class is affected.
template <class Fn>
bool InstallVtable(void* com_object, size_t index, Fn detour, Fn* original, const char* name) {
  void** vtable = *reinterpret_cast<void***>(com_object);
  return Install(vtable[index], detour, original, name);
}

}  // namespace nr::hooks

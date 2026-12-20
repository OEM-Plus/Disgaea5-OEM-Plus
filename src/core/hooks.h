#pragma once

#include <cstddef>

namespace nr::hooks {

bool Init();

// Inline-hooks `target` (MinHook) and enables the hook: at once, or with the rest of the Batch this thread is in.
// Hooking an already-hooked target is a no-op that returns true.
bool Install(void* target, void* detour, void** original, const char* name);

// Hooks installed while a Batch lives on this thread are switched on together, when the outermost Batch ends.
// MinHook stops every thread of the game each time it switches hooks on, and finding them (a list of every thread
// in Windows) took 25 to 40 ms in Disgaea 5, however many hooks were switched: the ~100 hooks of device creation
// one by one held the start for 2.6 s, and the ~90 of the game's first deferred context froze the title screen for
// 2.3 s as it appeared (2026-12-18). A batch is one stop. Any place that installs more than one hook opens one.
class Batch {
 public:
  Batch();
  ~Batch();
  Batch(const Batch&) = delete;
  Batch& operator=(const Batch&) = delete;
};

// What switching hooks on has cost since the game started.
struct Cost {
  int hooks = 0;  // hooks switched on
  int stops = 0;  // times the game's threads were stopped for it
  double ms = 0;  // time those stops took
};
Cost Total();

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

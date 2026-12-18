#pragma once

#include <cstdint>

// Hooks the game exe's own imports of the Windows timing and wait functions
// (Sleep, QueryPerformanceCounter, WaitForSingleObject, ...) by patching its
// import table, so calls from other modules are not affected. While a frame
// trace records, every call is reported to the trace with the game's call site;
// this is how the frame limiter is located.
namespace nr::timing {

enum class Func : uint8_t {
  Sleep,
  SleepEx,
  QueryPerformanceCounter,
  WaitForSingleObject,
  WaitForSingleObjectEx,
  WaitForMultipleObjects,
  SwitchToThread,
  GetTickCount,
  GetTickCount64,
  timeGetTime,
  timeBeginPeriod,
  Count
};

const char* FuncName(Func f);

// Patches the import table once. Called on the first game frame, after any
// launcher stub has finished resolving the imports.
void InstallOnce();

// Number of import slots patched (0 before InstallOnce).
int PatchedCount();

}  // namespace nr::timing

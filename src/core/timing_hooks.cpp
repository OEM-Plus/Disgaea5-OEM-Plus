#include "core/timing_hooks.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <mutex>

#include "core/log.h"
#include "render/frame_trace.h"

#pragma intrinsic(_ReturnAddress)

namespace nr::timing {
namespace {

std::once_flag g_once;
int g_patched = 0;

int64_t Qpc() {
  LARGE_INTEGER t;
  ::QueryPerformanceCounter(&t);  // our own call goes through our import table, not the game's
  return t.QuadPart;
}

using Sleep_t = void(WINAPI*)(DWORD);
using SleepEx_t = DWORD(WINAPI*)(DWORD, BOOL);
using Qpc_t = BOOL(WINAPI*)(LARGE_INTEGER*);
using Wait_t = DWORD(WINAPI*)(HANDLE, DWORD);
using WaitEx_t = DWORD(WINAPI*)(HANDLE, DWORD, BOOL);
using WaitMultiple_t = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD);
using SwitchToThread_t = BOOL(WINAPI*)();
using GetTickCount_t = DWORD(WINAPI*)();
using GetTickCount64_t = ULONGLONG(WINAPI*)();
using TimeGetTime_t = DWORD(WINAPI*)();
using TimeBeginPeriod_t = UINT(WINAPI*)(UINT);

Sleep_t o_Sleep;
SleepEx_t o_SleepEx;
Qpc_t o_Qpc;
Wait_t o_Wait;
WaitEx_t o_WaitEx;
WaitMultiple_t o_WaitMultiple;
SwitchToThread_t o_SwitchToThread;
GetTickCount_t o_GetTickCount;
GetTickCount64_t o_GetTickCount64;
TimeGetTime_t o_TimeGetTime;
TimeBeginPeriod_t o_TimeBeginPeriod;

inline bool Active() { return trace::TimingActive(); }

void WINAPI Sleep_Detour(DWORD ms) {
  if (!Active()) return o_Sleep(ms);
  void* caller = _ReturnAddress();
  const int64_t t0 = Qpc();
  o_Sleep(ms);
  trace::OnTimingCall(Func::Sleep, caller, ms, t0, Qpc());
}

DWORD WINAPI SleepEx_Detour(DWORD ms, BOOL alertable) {
  if (!Active()) return o_SleepEx(ms, alertable);
  void* caller = _ReturnAddress();
  const int64_t t0 = Qpc();
  const DWORD r = o_SleepEx(ms, alertable);
  trace::OnTimingCall(Func::SleepEx, caller, ms, t0, Qpc());
  return r;
}

BOOL WINAPI Qpc_Detour(LARGE_INTEGER* out) {
  const BOOL r = o_Qpc(out);
  if (Active() && r && out) trace::OnTimingCall(Func::QueryPerformanceCounter, _ReturnAddress(), 0, out->QuadPart,
                                                out->QuadPart);
  return r;
}

DWORD WINAPI Wait_Detour(HANDLE h, DWORD ms) {
  if (!Active()) return o_Wait(h, ms);
  void* caller = _ReturnAddress();
  const int64_t t0 = Qpc();
  const DWORD r = o_Wait(h, ms);
  trace::OnTimingCall(Func::WaitForSingleObject, caller, ms, t0, Qpc());
  return r;
}

DWORD WINAPI WaitEx_Detour(HANDLE h, DWORD ms, BOOL alertable) {
  if (!Active()) return o_WaitEx(h, ms, alertable);
  void* caller = _ReturnAddress();
  const int64_t t0 = Qpc();
  const DWORD r = o_WaitEx(h, ms, alertable);
  trace::OnTimingCall(Func::WaitForSingleObjectEx, caller, ms, t0, Qpc());
  return r;
}

DWORD WINAPI WaitMultiple_Detour(DWORD count, const HANDLE* handles, BOOL all, DWORD ms) {
  if (!Active()) return o_WaitMultiple(count, handles, all, ms);
  void* caller = _ReturnAddress();
  const int64_t t0 = Qpc();
  const DWORD r = o_WaitMultiple(count, handles, all, ms);
  trace::OnTimingCall(Func::WaitForMultipleObjects, caller, ms, t0, Qpc());
  return r;
}

BOOL WINAPI SwitchToThread_Detour() {
  if (!Active()) return o_SwitchToThread();
  void* caller = _ReturnAddress();
  const int64_t t0 = Qpc();
  const BOOL r = o_SwitchToThread();
  trace::OnTimingCall(Func::SwitchToThread, caller, 0, t0, Qpc());
  return r;
}

DWORD WINAPI GetTickCount_Detour() {
  if (Active()) {
    const int64_t t = Qpc();
    trace::OnTimingCall(Func::GetTickCount, _ReturnAddress(), 0, t, t);
  }
  return o_GetTickCount();
}

ULONGLONG WINAPI GetTickCount64_Detour() {
  if (Active()) {
    const int64_t t = Qpc();
    trace::OnTimingCall(Func::GetTickCount64, _ReturnAddress(), 0, t, t);
  }
  return o_GetTickCount64();
}

DWORD WINAPI TimeGetTime_Detour() {
  if (Active()) {
    const int64_t t = Qpc();
    trace::OnTimingCall(Func::timeGetTime, _ReturnAddress(), 0, t, t);
  }
  return o_TimeGetTime();
}

UINT WINAPI TimeBeginPeriod_Detour(UINT period) {
  NR_INFO("Game called timeBeginPeriod(%u) from exe+0x%llX", period,
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress()) -
                                          reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
  return o_TimeBeginPeriod(period);
}

struct Target {
  Func func;
  const char* name;
  void* detour;
  void** original;
  void* addresses[2];  // the export as resolved through kernel32 and kernelbase (or winmm)
};

void Resolve(Target& t, const wchar_t* module_a, const wchar_t* module_b) {
  HMODULE a = GetModuleHandleW(module_a);
  HMODULE b = module_b ? GetModuleHandleW(module_b) : nullptr;
  t.addresses[0] = a ? reinterpret_cast<void*>(GetProcAddress(a, t.name)) : nullptr;
  t.addresses[1] = b ? reinterpret_cast<void*>(GetProcAddress(b, t.name)) : nullptr;
}

void Patch() {
  Target targets[] = {
      {Func::Sleep, "Sleep", reinterpret_cast<void*>(&Sleep_Detour), reinterpret_cast<void**>(&o_Sleep), {}},
      {Func::SleepEx, "SleepEx", reinterpret_cast<void*>(&SleepEx_Detour), reinterpret_cast<void**>(&o_SleepEx), {}},
      {Func::QueryPerformanceCounter, "QueryPerformanceCounter", reinterpret_cast<void*>(&Qpc_Detour),
       reinterpret_cast<void**>(&o_Qpc), {}},
      {Func::WaitForSingleObject, "WaitForSingleObject", reinterpret_cast<void*>(&Wait_Detour),
       reinterpret_cast<void**>(&o_Wait), {}},
      {Func::WaitForSingleObjectEx, "WaitForSingleObjectEx", reinterpret_cast<void*>(&WaitEx_Detour),
       reinterpret_cast<void**>(&o_WaitEx), {}},
      {Func::WaitForMultipleObjects, "WaitForMultipleObjects", reinterpret_cast<void*>(&WaitMultiple_Detour),
       reinterpret_cast<void**>(&o_WaitMultiple), {}},
      {Func::SwitchToThread, "SwitchToThread", reinterpret_cast<void*>(&SwitchToThread_Detour),
       reinterpret_cast<void**>(&o_SwitchToThread), {}},
      {Func::GetTickCount, "GetTickCount", reinterpret_cast<void*>(&GetTickCount_Detour),
       reinterpret_cast<void**>(&o_GetTickCount), {}},
      {Func::GetTickCount64, "GetTickCount64", reinterpret_cast<void*>(&GetTickCount64_Detour),
       reinterpret_cast<void**>(&o_GetTickCount64), {}},
      {Func::timeGetTime, "timeGetTime", reinterpret_cast<void*>(&TimeGetTime_Detour),
       reinterpret_cast<void**>(&o_TimeGetTime), {}},
      {Func::timeBeginPeriod, "timeBeginPeriod", reinterpret_cast<void*>(&TimeBeginPeriod_Detour),
       reinterpret_cast<void**>(&o_TimeBeginPeriod), {}},
  };
  for (auto& t : targets) {
    if (t.func == Func::timeGetTime || t.func == Func::timeBeginPeriod) {
      Resolve(t, L"winmm.dll", L"winmmbase.dll");
    } else {
      Resolve(t, L"kernel32.dll", L"kernelbase.dll");
    }
  }

  auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) {
    NR_WARN("Timing hooks: the game exe has no import table");
    return;
  }

  // Imports are matched by resolved address, which works whether or not the
  // name table survived binding, and for api-set imports that land in kernelbase.
  for (auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); desc->Name;
       ++desc) {
    auto* slot = reinterpret_cast<void**>(base + desc->FirstThunk);
    for (; *slot; ++slot) {
      for (auto& t : targets) {
        if (*slot != t.addresses[0] && *slot != t.addresses[1]) continue;
        if (!*t.original) *t.original = *slot;
        DWORD old = 0;
        if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
          // Callers that already loaded the old pointer keep calling the original; that is harmless.
          InterlockedExchangePointer(slot, t.detour);
          VirtualProtect(slot, sizeof(void*), old, &old);
          ++g_patched;
          NR_DEBUG("Timing hook: %s import (%s) patched", t.name, reinterpret_cast<const char*>(base + desc->Name));
        }
        break;
      }
    }
  }
  NR_INFO("Timing hooks: %d import slots of the game exe patched", g_patched);
}

}  // namespace

const char* FuncName(Func f) {
  static constexpr const char* kNames[] = {"Sleep",          "SleepEx",        "QueryPerformanceCounter",
                                           "WaitForSingleObject", "WaitForSingleObjectEx",
                                           "WaitForMultipleObjects", "SwitchToThread", "GetTickCount",
                                           "GetTickCount64", "timeGetTime",    "timeBeginPeriod"};
  const auto i = static_cast<size_t>(f);
  return i < sizeof(kNames) / sizeof(kNames[0]) ? kNames[i] : "?";
}

void InstallOnce() { std::call_once(g_once, Patch); }

int PatchedCount() { return g_patched; }

}  // namespace nr::timing

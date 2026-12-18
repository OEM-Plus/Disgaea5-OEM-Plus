#include "proxy/dxgi_proxy.h"

#include <windows.h>
#include <dxgi1_2.h>

#include "core/log.h"
#include "main.h"
#include "render/dxgi_hooks.h"

// Targets of the asm stubs in dxgi_forward.asm.
#define NR_FORWARDED_EXPORTS(X)          \
  X(ApplyCompatResolutionQuirking)       \
  X(CompatString)                        \
  X(CompatValue)                         \
  X(DXGIDumpJournal)                     \
  X(PIXBeginCapture)                     \
  X(PIXEndCapture)                       \
  X(PIXGetCaptureState)                  \
  X(SetAppCompatStringPointer)           \
  X(UpdateHMDEmulationStatus)            \
  X(DXGID3D10CreateDevice)               \
  X(DXGID3D10CreateLayeredDevice)        \
  X(DXGID3D10GetLayeredDeviceSize)       \
  X(DXGID3D10RegisterLayers)             \
  X(DXGIDeclareAdapterRemovalSupport)    \
  X(DXGIDisableVBlankVirtualization)     \
  X(DXGIGetDebugInterface1)              \
  X(DXGIReportAdapterConfiguration)

extern "C" {
#define NR_DECLARE_REAL(name) void* g_real_##name = nullptr;
NR_FORWARDED_EXPORTS(NR_DECLARE_REAL)
#undef NR_DECLARE_REAL
}

namespace nr::proxy {
namespace {

using PFN_CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
using PFN_CreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);

HMODULE g_real_dxgi = nullptr;
PFN_CreateFactory g_create_factory = nullptr;
PFN_CreateFactory g_create_factory1 = nullptr;
PFN_CreateFactory2 g_create_factory2 = nullptr;

// Used for any export missing from the installed dxgi.dll so a stub never jumps to null.
HRESULT WINAPI MissingExport() { return E_NOTIMPL; }

}  // namespace

bool LoadRealDxgi() {
  wchar_t path[MAX_PATH];
  const UINT len = GetSystemDirectoryW(path, MAX_PATH);
  if (len == 0 || len > MAX_PATH - 12) return false;
  wcscat_s(path, L"\\dxgi.dll");

  g_real_dxgi = LoadLibraryW(path);
  if (!g_real_dxgi) return false;

  auto resolve = [](const char* name) -> void* {
    FARPROC p = GetProcAddress(g_real_dxgi, name);
    return p ? reinterpret_cast<void*>(p) : reinterpret_cast<void*>(&MissingExport);
  };

#define NR_RESOLVE_REAL(name) g_real_##name = resolve(#name);
  NR_FORWARDED_EXPORTS(NR_RESOLVE_REAL)
#undef NR_RESOLVE_REAL

  g_create_factory = reinterpret_cast<PFN_CreateFactory>(GetProcAddress(g_real_dxgi, "CreateDXGIFactory"));
  g_create_factory1 = reinterpret_cast<PFN_CreateFactory>(GetProcAddress(g_real_dxgi, "CreateDXGIFactory1"));
  g_create_factory2 = reinterpret_cast<PFN_CreateFactory2>(GetProcAddress(g_real_dxgi, "CreateDXGIFactory2"));
  return g_create_factory && g_create_factory1 && g_create_factory2;
}

}  // namespace nr::proxy

// ---- exports we implement ---------------------------------------------------

extern "C" HRESULT WINAPI NR_CreateDXGIFactory(REFIID riid, void** factory) {
  nr::EnsureLateInit();
  const HRESULT hr = nr::proxy::g_create_factory(riid, factory);
  if (SUCCEEDED(hr) && factory && *factory && nr::Active()) nr::render::OnFactoryCreated(static_cast<IUnknown*>(*factory));
  return hr;
}

extern "C" HRESULT WINAPI NR_CreateDXGIFactory1(REFIID riid, void** factory) {
  nr::EnsureLateInit();
  const HRESULT hr = nr::proxy::g_create_factory1(riid, factory);
  if (SUCCEEDED(hr) && factory && *factory && nr::Active()) nr::render::OnFactoryCreated(static_cast<IUnknown*>(*factory));
  return hr;
}

extern "C" HRESULT WINAPI NR_CreateDXGIFactory2(UINT flags, REFIID riid, void** factory) {
  nr::EnsureLateInit();
  const HRESULT hr = nr::proxy::g_create_factory2(flags, riid, factory);
  if (SUCCEEDED(hr) && factory && *factory && nr::Active()) nr::render::OnFactoryCreated(static_cast<IUnknown*>(*factory));
  return hr;
}

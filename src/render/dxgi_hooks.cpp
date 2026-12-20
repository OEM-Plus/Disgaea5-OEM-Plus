#include "render/dxgi_hooks.h"

#include <windows.h>
#include <d3d11.h>

#include <cstring>

#include "core/hooks.h"
#include "core/log.h"
#include "core/timing_hooks.h"
#include "framegen/framegen.h"
#include "game/startup.h"
#include "main.h"
#include "render/burst.h"
#include "render/d3d11_hooks.h"
#include "render/dxgi_format.h"
#include "render/frame_stats.h"
#include "render/frame_trace.h"
#include "render/hitch.h"
#include "render/movie_play.h"
#include "render/profiler.h"
#include "render/sort_fix.h"
#include "render/stale_fix.h"
#include "render/vtables.h"
#include "ui/overlay.h"

// The game's swap chain: creation, Present and ResizeBuffers. Copied from NieR:Automata's NieR-Reforged (commit
// 8e9b89f, via NieR-Replicant-Reforged) without its modules; a module ported to Disgaea 5 adds its per-frame and resize calls here again.

namespace nr::render {
namespace {

// The game window's class (a wide string in the exe, checked 2026-12-07). A swap chain on another window is
// only followed when none on the game's window has been seen.
constexpr char kGameWindowClass[] = "WindowClass1";

SwapChainState g_state;

using CreateSwapChain_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*,
                                                      IDXGISwapChain**);
using CreateSwapChainForHwnd_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
                                                             const DXGI_SWAP_CHAIN_DESC1*,
                                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                                             IDXGISwapChain1**);
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffers_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

CreateSwapChain_t o_CreateSwapChain = nullptr;
CreateSwapChainForHwnd_t o_CreateSwapChainForHwnd = nullptr;
Present_t o_Present = nullptr;
Present1_t o_Present1 = nullptr;
ResizeBuffers_t o_ResizeBuffers = nullptr;

bool IsGameWindow(HWND hwnd) {
  char cls[128] = {};
  GetClassNameA(hwnd, cls, sizeof(cls));
  return std::strcmp(cls, kGameWindowClass) == 0;
}

void RefreshState(IDXGISwapChain* sc) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (FAILED(sc->GetDesc(&d))) return;
  g_state.swapchain = sc;
  g_state.hwnd = d.OutputWindow;
  g_state.width = d.BufferDesc.Width;
  g_state.height = d.BufferDesc.Height;
  g_state.format = d.BufferDesc.Format;
  g_state.buffer_count = d.BufferCount;
  g_state.swap_effect = d.SwapEffect;
  g_state.flags = d.Flags;
}

// Runs once per game frame, right before the real Present.
void OnGamePresent(IDXGISwapChain* sc, UINT sync_interval, UINT flags) {
  g_state.last_sync_interval = sync_interval;
  g_state.last_present_flags = flags;

  prof::OnGamePresent(GameDevice(), GameContext());  // (closes the tick's GPU timestamps; [Debug] Profiler)
  trace::OnPresentBegin();  // finishes a recording of the frame that was just rendered
  stats::OnPresent();
  hitch::OnGamePresent();  // (closes the tick: a long one is logged with [Debug] HitchLog)
  ScanGameContexts();      // (hooks the context functions d3d11 switched to, e.g. with multithread protection)
  fix::OnGamePresent();    // (the next tick's lists start; [Fixes] StaleTransforms)
  burst::OnGamePresent(sc);  // ([Hotkeys] FrameBurst: this frame is one of a burst being saved)
  sortfix::OnGamePresent();  // ([Fixes] TranslucentSort)
  startup::OnGamePresent(sc);  // ([Debug] StartupShots)

  const auto& st = stats::Get();
  if (st.frame_index == 1) {
    NR_INFO("First game frame presented (%ux%u %s, sync interval %u, flags 0x%X)", g_state.width, g_state.height,
            FormatName(g_state.format), sync_interval, flags);
    timing::InstallOnce();  // the exe's imports are final by now
  } else if (st.frame_index % 600 == 0) {
    NR_DEBUG("Frame %llu: %.2f ms avg, %.2f ms max, %u draws, %u dispatches",
             static_cast<unsigned long long>(st.frame_index), st.avg_ms, st.max_ms, st.draws, st.dispatches);
  }

  ReloadSettingsIfChanged();
  const Config& cfg = Settings();
  static bool overlay_down = false, trace_down = false;
  const bool overlay_key = HotkeyPressed(cfg.hk_developer_overlay, overlay_down);
  if (!cfg.developer_overlay) overlay::Hide();
  else if (overlay_key) overlay::Toggle();
  if (HotkeyPressed(cfg.hk_frame_trace, trace_down)) trace::Request();
  if (cfg.auto_trace_frame > 0 && st.frame_index + 1 == static_cast<uint64_t>(cfg.auto_trace_frame)) trace::Request();

  {
    ModScope mod;  // the overlay's draws are not part of the game's frame
    const prof::Scope labelled(prof::kOverlay);
    overlay::OnPresent(sc);
  }
  trace::OnPresentEnd();  // starts recording the next frame if one was requested
}

HRESULT STDMETHODCALLTYPE Present_Hook(IDXGISwapChain* sc, UINT sync_interval, UINT flags) {
  const bool game = sc == g_state.swapchain && !(flags & DXGI_PRESENT_TEST) && !ModCall();
  if (game) {
    OnGamePresent(sc, sync_interval, flags);
    movie::OnGamePresent(sc);
    fg::BeforeGamePresent(sc, &sync_interval, flags);  // 120 FPS: the in-between frame goes first
  }
  const bool hidden = game && fg::SkipsPresent();  // ([Startup] FastLoading: black once, then nothing)
  const HRESULT hr = hidden && !startup::HiddenPresent(sc) ? S_OK : o_Present(sc, hidden ? 0 : sync_interval, flags);
  if (game) {
    fg::AfterGamePresent(hr);
    prof::CountPresent();
    trace::OnPresentReturned();
    hitch::OnGamePresentReturned();
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE Present1_Hook(IDXGISwapChain1* sc, UINT sync_interval, UINT flags,
                                        const DXGI_PRESENT_PARAMETERS* params) {
  const bool game = sc == g_state.swapchain && !(flags & DXGI_PRESENT_TEST) && !ModCall();
  if (game) {
    OnGamePresent(sc, sync_interval, flags);
    movie::OnGamePresent(sc);
    fg::BeforeGamePresent(sc, &sync_interval, flags);
  }
  const bool hidden = game && fg::SkipsPresent();
  const HRESULT hr = hidden && !startup::HiddenPresent(sc)
                         ? S_OK
                         : o_Present1(sc, hidden ? 0 : sync_interval, flags, params);
  if (game) {
    fg::AfterGamePresent(hr);
    prof::CountPresent();
    trace::OnPresentReturned();
    hitch::OnGamePresentReturned();
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE ResizeBuffers_Hook(IDXGISwapChain* sc, UINT count, UINT width, UINT height,
                                             DXGI_FORMAT format, UINT flags) {
  const bool game = sc == g_state.swapchain;
  if (game) {
    overlay::OnResizeBegin();  // our back-buffer view must be released first
    fg::OnResizeBegin();
  }
  const HRESULT hr = o_ResizeBuffers(sc, count, width, height, format, flags);
  if (game) {
    RefreshState(sc);
    NR_INFO("ResizeBuffers(%u, %ux%u, %s, 0x%X) -> 0x%08X; now %ux%u", count, width, height, FormatName(format),
            flags, static_cast<unsigned>(hr), g_state.width, g_state.height);
    overlay::OnResizeEnd(sc);
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE CreateSwapChain_Hook(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                               IDXGISwapChain** out) {
  const HRESULT hr = o_CreateSwapChain(self, device, desc, out);
  if (SUCCEEDED(hr) && out && *out) OnSwapChainCreated(*out, device);
  return hr;
}

HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd_Hook(IDXGIFactory2* self, IUnknown* device, HWND hwnd,
                                                      const DXGI_SWAP_CHAIN_DESC1* desc,
                                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                                      IDXGIOutput* output, IDXGISwapChain1** out) {
  const HRESULT hr = o_CreateSwapChainForHwnd(self, device, hwnd, desc, fs, output, out);
  if (SUCCEEDED(hr) && out && *out) OnSwapChainCreated(*out, device);
  return hr;
}

}  // namespace

void OnFactoryCreated(IUnknown* factory) {
  const hooks::Batch batch;
  IDXGIFactory* f = nullptr;
  if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&f)))) {
    hooks::InstallVtable(f, vt::IDXGIFactory::CreateSwapChain, &CreateSwapChain_Hook, &o_CreateSwapChain,
                         "IDXGIFactory::CreateSwapChain");
    f->Release();
  }
  IDXGIFactory2* f2 = nullptr;
  if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&f2)))) {
    hooks::InstallVtable(f2, vt::IDXGIFactory2::CreateSwapChainForHwnd, &CreateSwapChainForHwnd_Hook,
                         &o_CreateSwapChainForHwnd, "IDXGIFactory2::CreateSwapChainForHwnd");
    f2->Release();
  }
}

void OnSwapChainCreated(IDXGISwapChain* sc, IUnknown* device) {
  const hooks::Batch batch;
  hooks::InstallVtable(sc, vt::IDXGISwapChain::Present, &Present_Hook, &o_Present, "IDXGISwapChain::Present");
  hooks::InstallVtable(sc, vt::IDXGISwapChain::ResizeBuffers, &ResizeBuffers_Hook, &o_ResizeBuffers,
                       "IDXGISwapChain::ResizeBuffers");
  IDXGISwapChain1* sc1 = nullptr;
  if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))) {
    hooks::InstallVtable(sc1, vt::IDXGISwapChain1::Present1, &Present1_Hook, &o_Present1,
                         "IDXGISwapChain1::Present1");
    sc1->Release();
  }

  DXGI_SWAP_CHAIN_DESC d{};
  sc->GetDesc(&d);
  const bool game_window = IsGameWindow(d.OutputWindow);
  char cls[128] = {};
  GetClassNameA(d.OutputWindow, cls, sizeof(cls));
  NR_INFO("Swap chain %p: %ux%u %s, %u buffers, swap effect %d, flags 0x%X, windowed %d, refresh %u/%u, hwnd %p "
          "class \"%s\"%s",
          static_cast<void*>(sc), d.BufferDesc.Width, d.BufferDesc.Height, FormatName(d.BufferDesc.Format),
          d.BufferCount, d.SwapEffect, d.Flags, d.Windowed, d.BufferDesc.RefreshRate.Numerator,
          d.BufferDesc.RefreshRate.Denominator, static_cast<void*>(d.OutputWindow), cls,
          game_window ? " (game window)" : "");

  // Follow the game window's swap chain; fall back to the first one if the class name ever changes.
  if (!game_window && g_state.swapchain) return;
  RefreshState(sc);

  ID3D11Device* d3d = nullptr;
  if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d3d)))) {
    OnDeviceCreated(d3d);
    SetGameDevice(d3d);
    d3d->Release();
  }
}

const SwapChainState& GameSwapChain() { return g_state; }

}  // namespace nr::render

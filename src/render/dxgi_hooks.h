#pragma once

#include <dxgi1_2.h>

namespace nr::render {

struct SwapChainState {
  IDXGISwapChain* swapchain = nullptr;  // weak
  HWND hwnd = nullptr;
  UINT width = 0;
  UINT height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  UINT buffer_count = 0;
  DXGI_SWAP_EFFECT swap_effect = DXGI_SWAP_EFFECT_DISCARD;
  UINT flags = 0;
  UINT last_sync_interval = 0;
  UINT last_present_flags = 0;
};

// Hooks IDXGIFactory::CreateSwapChain / IDXGIFactory2::CreateSwapChainForHwnd.
void OnFactoryCreated(IUnknown* factory);

// Hooks Present/ResizeBuffers and, for the game window, makes this the swap chain
// the overlay, stats and frame trace follow.
void OnSwapChainCreated(IDXGISwapChain* swapchain, IUnknown* device);

const SwapChainState& GameSwapChain();

}  // namespace nr::render

#pragma once

#include <dxgi.h>

#include <string>

// Developer overlay (Dear ImGui), drawn into the game's back buffer right before
// Present. Diagnostics only: end-user settings live in the settings app (tools/config).
// Available only with [Debug] DeveloperOverlay=1.
namespace nr::overlay {

void Toggle();
void Hide();
// A short line in the top-left corner for `ms` (e.g. which texture set a test hotkey chose), drawn whether or not
// the overlay is on, without its window or input.
void Notify(const std::string& text, int ms);
void OnPresent(IDXGISwapChain* swapchain);
void OnResizeBegin();
void OnResizeEnd(IDXGISwapChain* swapchain);

}  // namespace nr::overlay

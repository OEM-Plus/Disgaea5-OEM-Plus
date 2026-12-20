#pragma once
// Frame burst (hotkey [Hotkeys] FrameBurst; [Debug] BurstFrames=N): the game's next N frames as it presents them,
// saved as PNG files to Disgaea5-OEM-Plus\burst\<time>_NN.png. For faults that show only in motion and that a single
// capture misses (the flicker of glasses and holograms, 2026-12-17): the frames are consecutive ticks. Each frame is
// copied on the GPU as it is presented; after the last one the game stalls for a moment while they are read back,
// and the files are written on another thread. Game frames only (with 120 FPS on, not the in-between frames).

#include <dxgi.h>

#include <cstdint>
#include <filesystem>

namespace nr::burst {

// A PNG file of 32-bit BGRA pixels (the calling thread has COM initialised).
bool SavePng(const std::filesystem::path& path, const uint8_t* bgra, UINT w, UINT h, UINT pitch);

// Once per game frame, before the real Present (the back buffer holds the frame).
void OnGamePresent(IDXGISwapChain* sc);

}  // namespace nr::burst

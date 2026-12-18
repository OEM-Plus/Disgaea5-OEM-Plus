#pragma once
// The game's movies (Data\Movie\*.wmv), drawn by the mod into the game's own swap chain (see movie_play.cpp).
#include <cstdint>

struct IDXGISwapChain;

namespace nr::movie {

void Init();                               // wraps the game's MFCreateFile and MFCreateMediaSession (once, at load)
void OnGamePresent(IDXGISwapChain* sc);    // the game presents (its swap chain): a movie playing is drawn over its frame
uint32_t GamePresents();                   // the game's Presents so far
bool Playing();                            // a movie is drawn this tick (render thread)
void OnTickWithoutPresent();               // the game's present function ran and did not present (render thread)

}  // namespace nr::movie

#pragma once

#include <filesystem>

#include "core/config.h"
#include "core/game_info.h"

namespace nr {

struct Paths {
  std::filesystem::path ini;       // <game>\Disgaea5-OEM-Plus.ini
  std::filesystem::path data_dir;  // <game>\Disgaea5-OEM-Plus\ (log, shader dumps, traces)
};

const GameInfo& Game();
const Paths& GetPaths();
const Config& Settings();

// False when [Mod] Enable=0: the DLL only forwards dxgi and hooks nothing.
bool Active();

// Re-reads the live settings now (developer overlay button).
void ReloadSettings();

// Re-reads the live settings if the ini changed (checked at most twice a second).
// Called once per game frame.
void ReloadSettingsIfChanged();

// Installs the D3D11 creation hooks if DllMain could not (d3d11.dll not mapped yet).
// Cheap after the first call; called from every exported entry point.
void EnsureLateInit();

}  // namespace nr

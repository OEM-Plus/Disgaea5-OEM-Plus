# Disgaea 5 Reforged

By OEM+ (made with AI assistance)

For Disgaea 5 Complete on PC (Steam).

- Fixes the base game's frame pacing.
- Fixes the base game's graphical glitches: objects flickering or breaking apart while the camera moves.
- Fixes the opening movie playing as a black screen with sound, which happens on some PCs.
- Adds an optional 120 FPS mode (needs a 120 Hz display or higher).
- Starts the game straight at the title screen: no logos, no opening movie, no loading screen.

## Download

Get the zip from [Releases](../../releases/latest).

## Install

1. Extract the zip. The Disgaea 5 folder is the best place, so it's easy to find later, but any folder works.
2. Run `Disgaea5-Reforged-Setup.exe`. If the game isn't found, click Browse and select `disgaea5.exe`.
3. Choose 60 or 120 FPS and click Install.

Press F9 in game to swap between 60 FPS and 120 FPS.

To keep the logos and loading screen, or the opening movie, untick them in the setup.

To play without the mod, run the setup and click Disable. Enable switches it back on.

## Uninstall

Run the setup and click Uninstall, or delete `dxgi.dll`, `Disgaea5-Reforged.ini` and the `Disgaea5-Reforged` folder
from the game folder. Then delete the extracted folder.

## Notes

- Only the Steam version is supported.
- The mod uses `dxgi.dll`, the same file name as ReShade. The setup sets an existing `dxgi.dll` aside and restores it
  when you uninstall. Using both together hasn't been tested.
- For bug reports, include `Disgaea5-Reforged\Disgaea5-Reforged.log` from the game folder.

## Building

Visual Studio 2026 with the C++ workload and its CMake.

```
git clone --recurse-submodules https://github.com/OEM-Plus/Disgaea5-Reforged.git
cmake --preset vs2026
cmake --build --preset release
powershell -File tools\release\package.ps1 -SkipDllBuild
```

## Licence

MIT, see [LICENSE](LICENSE). The mod includes MinHook and Dear ImGui; their notices are in the zip.

Not affiliated with Nippon Ichi Software or NIS America.

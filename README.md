# Disgaea 5 OEM+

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
2. Run `Disgaea5-OEM-Plus-Setup.exe`. If the game isn't found, click Browse and select `disgaea5.exe`.
3. Choose 60 or 120 FPS and click Install.

Press F9 in game to swap between 60 FPS and 120 FPS.

To keep the logos and loading screen, or the opening movie, untick them in the setup.

To play without the mod, run the setup and click Disable. Enable switches it back on.

## Updating from 0.1.0

Version 0.1.0 was named Disgaea 5 Reforged. Run the new setup and click Update. Your settings are kept; the settings
file and the log folder in the game folder get the new name. The old extracted folder can be deleted.

## Uninstall

Run the setup and click Uninstall, or delete `dxgi.dll`, `Disgaea5-OEM-Plus.ini` and the `Disgaea5-OEM-Plus` folder
from the game folder. Then delete the extracted folder.

## Notes

- Only the Steam version is supported.
- The mod uses `dxgi.dll`, the same file name as ReShade. The setup sets an existing `dxgi.dll` aside and restores it
  when you uninstall. Using both together hasn't been tested.
- For bug reports, include `Disgaea5-OEM-Plus\Disgaea5-OEM-Plus.log` from the game folder.

## Building

Visual Studio 2026 with the C++ workload and its CMake.

```
git clone --recurse-submodules https://github.com/OEM-Plus/Disgaea5-OEM-Plus.git
cmake --preset vs2026
cmake --build --preset release
powershell -File tools\release\package.ps1 -SkipDllBuild
```

## Licence

MIT, see [LICENSE](LICENSE). The mod includes MinHook and Dear ImGui; their notices are in the zip.

Not affiliated with Nippon Ichi Software or NIS America.

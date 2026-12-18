Disgaea 5 Reforged {VERSION}
===========================

For Disgaea 5 Complete on PC (Steam).


What it does
------------
- Fixes the game's own flicker while the camera moves, which has been there since release and happens at 60 FPS
  too: holographic screens cutting apart, glasses changing colour, floors and railings flickering. The game's
  renderer could draw a 3D object with stale position or colour data for one frame; the mod corrects the two places
  in its code where that happened.
- Steadier frame pacing at 60 FPS.
- Optional 120 FPS: a real in-between frame is rendered for every game tick, so motion is twice as smooth while the
  game keeps its own speed. These are frames the game's renderer draws, not AI or motion-estimated ones. Needs a
  display running at 100 Hz or more.


Install
-------
1. Extract the whole zip somewhere (anywhere is fine).
2. Run Disgaea5-Reforged-Setup.exe. It finds the game through Steam; if it does not, press Browse and choose
   disgaea5.exe in the game folder.
3. Choose 60 FPS or 120 FPS and press Install.
4. Start the game from Steam as usual.


Switching between 60 and 120 FPS
--------------------------------
- In game: press F9.
- Or run the setup again, choose, and press Save. This works while the game is running.


Uninstall
---------
Run the setup and press Uninstall. Or delete these from the game folder: dxgi.dll, Disgaea5-Reforged.ini and the
Disgaea5-Reforged folder. The game's own files are never changed.


Good to know
------------
- Made for the Steam version of Disgaea 5 Complete (disgaea5.exe of 2019-01-28). On any other version the mod
  leaves the game's code alone.
- The mod is a file named dxgi.dll in the game folder, so it cannot share that name with another mod such as
  ReShade. The setup sets aside any other dxgi.dll it finds and puts it back when you uninstall. Running ReShade
  together with this mod has not been tested.
- Settings are in Disgaea5-Reforged.ini in the game folder.
- The mod writes a log to Disgaea5-Reforged\Disgaea5-Reforged.log in the game folder. Please include it with any
  bug report.


Files
-----
  Disgaea5-Reforged-Setup.exe   the setup
  mod\dxgi.dll                  the mod
                                SHA256 {DLL_SHA256}
  THIRD-PARTY-NOTICES.txt       licences of MinHook and Dear ImGui, which the mod uses

Built from commit {COMMIT}.

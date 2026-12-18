#pragma once
// [Fixes] TranslucentSort: the game's own flicker of glasses, holograms and every other see-through model while the
// camera moves (60 FPS too, since the game's release; found 2026-12-17 in a frame burst: the walls of a glass go
// over the drink in one frame and under it in the next).
//
// The game draws see-through models one triangle at a time, far ones first. Each tick it gives every triangle a key
// (exe+0x30b000) and sorts by it (a quicksort at exe+0x30ae60, ties by the triangle's place in the list). For
// triangles given in world space the key is the mean DISTANCE of the triangle's corners from the camera's position.
// Two triangles that lie over each other at nearly one distance (a glass's wall and the drink behind it) swap places
// whenever the camera's move changes one distance a little more than the other: every tick of a jump or a pan.
//
// The fix gives those triangles the mean DEPTH of their corners along the camera's view direction instead, as the
// game's other triangles already have (clip w). The difference in depth between two triangles does not change while
// the camera only shifts, so their order stands. docs/FIXES.md has the evidence.

namespace nr::sortfix {

// Hooks the game's key function (the known game build only). Any number of calls.
void Install();
// Once per game frame: the setting, and a log line every 600 ticks.
void OnGamePresent();

// The game's next `sorts` see-through sorts written to `file` as they are (with a frame burst, render/burst.h): a
// "# sort" line (count, the camera's position, the manager's matrices), then per record its 0xd8 bytes, its key, the
// matrix it points to and its corners, in hex; a "# present" line at each game Present in between.
void BeginDump(const wchar_t* file, int sorts);

}  // namespace nr::sortfix

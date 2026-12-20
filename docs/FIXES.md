# The game's own glitches (60 FPS and 120 FPS alike)

Two glitches the user reported on 2026-12-17, both in the plain game (120 FPS switched off with F9).

## Holographic screens break apart while the camera moves: fixed (`[Fixes] StaleTransforms=1`)

**What the game does.** A hologram (the lounge's screens) is about 584 triangles of one texture, each drawn by its own
`DrawIndexed` (3 indices, its own base vertex) from one static vertex buffer, with vertex shader `fddcd6db...` and its
208-byte constant buffer mapped before every draw. All of a hologram's triangles get one transform (2 or 3 byte-exact
blocks: its UV groups).

**The glitch.** In 9 of the user's 2-frame traces, 1 to 3 of those triangles carried a whole block 1.6 to 3.8 ticks
old: the group's 3x3 part, but its translation behind the group's along the camera's recent path (cos 0.88 to 1.0),
its texture scroll (`uv_z.y`, +0.01 a tick) 1 or 2 ticks old, its ViewVector a little off. The same triangle was right
in the frame before and after; a triangle new in the frame was never one of them. While the camera stands still the
old block is the same as the new one, so the glitch shows only while it moves: the player jumping cuts the screen
diagonally (`Disgaea5-OEM-Plus\framegen\20261217_084847_1_game.png`). The block is built at `0x1403d3de9` /
`0x1403d6acd` from a record's matrix pointer (`[rec+0x70]`); presumably a few records still point at an older
matrix (not traced to its source: the fix works on the draws).

**The fix** (`src/render/stale_fix.cpp`, before each game `DrawIndexed` on a deferred context, with 120 FPS on or
off). A 3D draw whose key (buffers, ranges) was drawn once in the tick before with block R, and whose block now is not
R: among the earlier draws of its list whose block in the tick before was also R, the block most of them draw now is
the group's. If this draw's block is not that one, has its 3x3 part, and its translation lies behind it along the way
the group moved since R (cos >= 0.7, 0.3 to 8 times as far), the draw gets the group's block (mapped again through the
context, so traces and 120 FPS see it as the game's write). A block whose own move turned back on its move of the tick
before is never taken as the group's: a left-behind triangle drawn first must not pull the rest back. Run over all 39
trace pairs (12,486 3D draws), the rule replaced exactly the 5 blocks that had a tick before in their trace, and
nothing else.

**The hub's displays (found by the watch, 2026-12-17 11:19).** There a display is 24 to 42 triangles spread over 4 to
9 lists (the lounge's: about 470 over 23), and every 518 ticks 8 of its triangles keep the whole block of the tick
before for one tick: both displays in the same ticks (5081, 5599, 6117 ... 15441, 15959), so a clock of the game's
restarts something of theirs. The rule above did nothing there: it skipped a block equal to the tick before's, and
some of the 8 are the first of their group in their list (or the group's only draws in it).

**The second rule: the camera's move.** While the camera only shifts, the translation of every draw that stands still
in the world changes by the same amount each tick (all 45 trace pairs: within 0.11 of 4 to 100 units; the only draws
off it were the left-behind triangles). Every 3D draw of a tick, on every list, votes on that amount; it counts once 3
draws of more than one translation agree, no other such move has a third of their votes, and no more draws stood
still than moved. A one-triangle draw that made the camera's move in its tick before, and now lies behind where the
camera's move puts it (cos >= 0.7, 0.3 to 8 times the move), is drawn there: with its group's block if a draw before it
in its list has it, else with its own block and that translation (its texture scroll stays a tick old).

**Limits, both rules.** Only one-triangle draws are ever written (no trace shows another kind left behind; the first
build wrote any 3D draw, and 5 such writes outside the holograms came in the 30 s in which the user saw the hub's
terrain flicker once). Never the same draw two ticks running: a draw wrongly taken for left behind is off by one
tick's move for one tick. No camera rule while the camera turns or zooms (no draw keeps its 3x3 then), in the first
tick of a camera move, or for a draw among the tick's first three.

**A mesh drawn in several places** (2026-12-17 11:40). Two of the hub's displays are one model: the same 30 triangles
drawn twice a tick with two transforms, so their draws share a key. The first builds followed only keys drawn once a
tick, and neither the fix nor the watch saw these displays (the watch logged nothing while the user saw them break
apart). Now a key has a record per place, and a draw continues the one place where it stands as that one stood, or
where the camera's move puts that one, or to which it is four times nearer than to any other; a draw with no such
place is left alone (the watch counts them).

**The group over all lists, kept blocks, turning displays** (2026-12-17 12:00). With the two rules above the hub's 8
triangles were still seen and not put right, at 120 and at 60 FPS, and one display was not seen at all: it slowly
turns (its 3x3 changes 7e-3 a tick; its translation still makes the camera's move), and both rules and the watch
asked for an unchanged 3x3. The camera rule also asked that the draw had made the camera's move in its tick before,
which a triangle first drawn the tick before cannot show. Now: the first one-triangle draw of a group whose
translation makes the camera's move files its block for the group's draws on every list; a draw that kept the very
block of its tick before while the camera moved (byte for byte, so whatever the display's turn) is drawn with that
block, or a list-mate's, with no history asked; a draw behind the group's block is too. Only with no such block yet is
a draw's own block moved by the camera's move (a turning display's kept block then stays a tick's turn off). The watch
prints why a triangle was not put right (`why 0x..`: kWhy... in stale_fix.cpp).

**Several ticks running, and displays of two triangles** (2026-12-17 17:00). The user's screenshot of the small
display by the lounge's speaker (two triangles), split along its diagonal: one triangle a tick or more behind, with
the fix on. Two faults of the fix, not of the idea. It never put the same draw right two ticks running (a limit
against wrong guesses), so a display left behind for several ticks was right in one and wrong in the next, or cut in
two when only one of its triangles was taken. And the watch did not report groups of fewer than three triangles
unless it had put one right, so this display's misses were not seen. Now: a draw is put right in each tick it is
left behind, with its group's block for up to 12 ticks running and with its own block moved for up to 4; a draw put
right counts as having made the camera's move; where a draw of the group has made the camera's move, its block is
taken wherever the left-behind one lies (triangles of one model share a transform; the "behind" test stays only for
a draw with no such mate, against this tick's camera move or the one before, for the top of a jump). The watch
writes every group of up to 4 triangles, tick by tick while the camera moves, to `Disgaea5-OEM-Plus\stale_small.tsv`
(blocks, who made the camera's move, who kept the old block, what was put right, why not).

**The watch** (`[Debug] StaleTransformsLog=1`, fix on or off): at each tick's end, every group of one-triangle draws
over all its lists; each block left behind the group's is logged with its age, its lists and whether the fix put it
right, with a summary every 600 ticks.

**Test.** fgtest draws a hologram of 24 one-triangle draws seen by its jumping camera, after a pillar, a small
display drawn in two places (one mesh, two transforms; the second place slowly turns) and a display that bobs by
itself. While the camera moves, a triangle of the hologram gets the block of 3 ticks before every fifth tick, its
first triangle the block of 2 ticks before every seventh, two triangles (in turn the first two) keep the block of the
tick before every eleventh, as does a triangle of each place of the small display, and the hologram's last two
triangles, away 6 ticks of every 22, keep the block of their first tick back. In 600 ticks the watch sees 212 left
behind with the fix off; with it on all 212 are put right, at 60 and at 120 FPS, and no draw of the bobbing display
is written. The 120 FPS counters are unchanged. `run.ps1 -Fixes "StaleTransforms=0"` shows the cut.

## The fault itself: `[Fixes] OwnConstants=1` (2026-12-17; confirmed by the user in the hub at 18:1x, build 062C7634)

**What the user saw that settled it.** The glitches happen only with the game at full speed (never while a capture
slows it), at 60 FPS, more at 120 FPS; a screenshot of the lounge's small display (two triangles) cut along its
diagonal with every fix on; the watch and the per-tick record of that display (761 ticks) showing both its triangles
with the same block every time. So the draw the user sees wrong is one the hooks could not see: a draw with no
constants written in its own command list. One is in the trace of 11:08:31 (D40: its list begins with a DrawIndexed,
no Map before it), 1 of 625 hub draws.

**The game's code.** Each 3D draw's 208 bytes of constants are built in an object of its own and flagged "to upload"
(`mov byte [obj+idx+0x38], 1`; exe+0x3d3d60, +0x3d4000, +0x3d6a10, which fill it from the record: transform from
`[rec+0x70]`, colour bytes `[rec+0x90..]`, scroll `[rec+0xa4]`, `[rec+0xa8]`, `[rec+0xc]`, lights from the table at
`[exe+0x6a06d18]`, view vector `[rec+0x68]`, `[rec+0x94..0xa0]`). Then each of the three compares the bytes with the
last draw's object (one global, exe+0x6a089c8: same buffer `[obj+0x40]`, `memcmp` at exe+0x135a20) and, if equal,
flags that one and takes it in place of its own. The draws are built in order on one thread and recorded by worker
threads into command lists; at each draw a worker uploads the object's bytes if it is flagged and clears the flag
(exe+0x88d08e..0x88d0b3). Two draws sharing an object are right in one list. In two lists the first worker uploads and
clears, and the second draws with no upload: its list still holds its previous draw's constants (another model's
transform: a triangle out of place; another material's colour on the same transform: the glass's wall drawn as its
drink), or, first in its list, whatever the buffer held when the list runs (the tick before's). It needs two equal
draws built before the first is recorded: workers behind the builder. Slowed down, each draw is recorded before the
next is built, the next build flags the object again, and all is well.

**The fix** (`src/render/sort_fix.cpp` `SetOwnConstants`): the first branch of each compare block (`je` past it when
there is no last object: exe+0x3d3f44, +0x3d410b, +0x3d6b7c, each `74 xx`) becomes `jmp` (`EB xx`): no draw takes
another's object, every draw's own flagged object is uploaded in its own list. Three bytes, checked against the
known build's code first, live with the ini key. The log counts 3D draws without constants of their own in their
list every 600 ticks ("3D draws without constants of their own ..."): the measure of the fault, free of cost.

**Tried before it and wrong:** `WaitForTransforms` (the game's thread held up to 2 ms for "late" transforms): every
wait ran out (53 of 53) and the stage flickered; off by default. `TranslucentSort` (keys by view depth): the hub's
triangles are not of the kind it changes; off.

## What OwnConstants left: `[Fixes] ConstantsFlag=1` (2026-12-17, build 74E3B081; confirmed by the user in the hub at 22:23)

After OwnConstants the user saw the floor and the guard railing flicker (60 FPS too), in some sessions. The log of
the session of 22:04 (OwnConstants on the whole time; the F7 key was not set in the ini, so it switched nothing)
still counts 1 to 12 draws per 600 ticks under the 3D shader with no constants written in their list: the sharing
of equal transforms was not the only way there.

The recorder itself has the hole. Its two loops over a draw's constant-buffer slots (exe+0x88d040, exe+0x88d5c0):

    88d091  cmp byte [obj + idx + 0x38], 0     ; "to upload"?
    88d096  je  skip
    88d0b3  mov byte [obj + idx + 0x38], 0     ; cleared ...
    ...     (two locked counts, a virtual call)
    88d146  mov byte [obj + idx + 0x38], 1     ; ... and set again by the accessor that returns the bytes
    88d17e  call [ctx + 0x180]                 ; UpdateSubresource (or Map / copy / Unmap at 88c890)

The flag is 1 again after every upload, so every draw uploads its constants, except when another worker tests the
flag of the same object between the clear and the set. Any object two lists draw with can be hit: every shader,
vertex and pixel stage. The fix stores 1 at both clears (exe+0x88d0b7 and exe+0x88d608, one byte each; the four set
sites are checked too). Outside the race nothing changes; within it no thread sees 0.

The measure for it: `Constants watch` in the log, every 600 ticks: of all draws of all shaders, those with a bound
constant buffer their list did not write while another list wrote it (plus up to 8 `Constants not uploaded` lines
with the slot, size and place in the list). `[Hotkeys] EngineFixes=<key>` switches both patches off and back in a
session, so one session gives both counts.

**Result (hub, 2026-12-17 22:19 to 22:23, build 74E3B081).** Both patches on: 0 draws without their constants in
every 600-tick line (about 4 million draws). Both off with the key for 17 s (22:20:51 to 22:21:08): 77 such draws
(10, 40 and 27 in the three lines), all vertex slot 0 (208 bytes) under the 3D shader. They are mostly the FIRST
draw of a list and mostly whole stage models (37,713, 21,000 and 1,290 indices), besides hologram triangles (3
indices): the floor and railing flicker is this fault on the level's meshes, whose parts share one constants
object and open several lists at the same instant. With OwnConstants alone (22:04 session) 1 to 12 remained per
600 ticks. The user: "the glitchiness stopped. Pressed F7 too to make sure".

Still acting with both patches on: `[Fixes] StaleTransforms` replaces a handful of one-triangle transforms (1 to 22
per 600 ticks) although every draw has its own constants; those are the game's own late transforms (or the rule's
guesses), not missing uploads. Left on, as in the build the user confirmed.

Not looked at: about two thirds of all draws have a bound constant buffer that no deferred list writes (the watch's
"no list uploads" count); nothing wrong has been seen from it.

**Battle map (2026-12-17 22:43 to 22:54, build 74E3B081), with `StaleTransforms` switched off** (22:45:43 to 22:53:53;
only the two engine patches): 0 draws without their constants in 13 million, 120 FPS switched off and on with F9
throughout. The user: "No flicker". So the engine patches alone carry the fix on a battle map too; the per-draw repair
is not needed there. It stays on by default (as in the hub session the user confirmed); the hub has not been checked
with it off.

## The race behind both: `[Fixes] WaitForTransforms=1` (2026-12-17 17:25, not yet tried in the game)

The user: the glitch happens only while the game runs at full speed (never while a capture slows it down), at 60 FPS,
worse at 120 FPS: "something going on with how the base game handles these assets ... It needs to be fixed at the
engine level". A sort dump (burst\auto_171431_sort.tsv) then showed how the game holds these: about 1290 see-through
records a tick, each with a pointer (`[rec+0x70]`) to its object's transform, 47 such matrices in all, one an object,
written anew every tick. The sort keys are the clip w of each triangle's centroid by that matrix as it is when the
game sorts (1272 of 1272 keys match), and each draw's constants are copied from it again when its list is recorded.
With the game slowed by the dump every matrix was written before the sort. At full speed some are not: the watch's
"8 of a display's 42 triangles had the block of the tick before, mostly the first of their lists" is one object's
matrix written after the recording of its triangles had begun. A matrix a tick old at the sort also gives keys a tick
old for that object only: its triangles change places with their neighbours' (the glass's walls and its drink).

The fix (`src/render/sort_fix.cpp`, in the hook before the game's key function `exe+0x30b000`, on the game's own
thread): each object's matrix is compared with what it was at the last sort. While the camera moves (the manager's
matrices or camera position changed, or half the objects' transforms did), an object whose matrix changed in each of
its last two sorts and has not changed now is late: the thread waits until it is written (and has stood still for a
moment), at most 2 ms, three times running at most for an object that stays as it was. The log says how often and
how long ("Late transforms, last 600 frames: ..."). The per-draw fix above stays as it is, behind it.

Not done by a dump or a capture any more: those slowed the game to a few frames a second (the dumps wrote 50 MB a
time on the game's thread) and the glitch does not happen then. `stale_small.tsv` and the log lines cost nothing.

## Glasses, holograms and other see-through models flicker while the camera moves: `[Fixes] TranslucentSort=1`

The flicker the user saw all along ("spazzing out", at 60 FPS, since the game's release, on battle maps too). The
stalled transforms above are real but rare; with them fixed and the watch silent for five minutes the flicker was
still there.

**Seen** in a frame burst (`[Hotkeys] FrameBurst`, 20 consecutive game frames; 2026-12-17 12:45, the lounge's table
while jumping): the two drinking glasses look different in every frame. Each face of a glass is saturated pink (the
drink over the glass's wall) in one frame and washed-out lavender (the wall over the drink) in the next, another mix
of faces each frame. In the traces the order of the one-triangle draws changes between two consecutive frames (up to
23 swapped pairs).

**Cause** (the game's code). See-through models are drawn one triangle a draw, far ones first. Each tick
`exe+0x30b000` gives every record of the see-through list (manager `[exe+0x6a06d48]`: count `+0x150`, records
`[+0x90]`, 0xd8 bytes each) a 64-bit key: its depth as sortable float bits in the high half, its place in the list
(counting down) in the low half; `exe+0x30ae60` quicksorts indices by key, and `exe+0x30a9b0` copies the records in
that order (joining neighbours of one mesh) for the pass that draws them (`exe+0x30c700`, pass 6). For records given
in world space (`[rec+0x60] == -1`, corners at `[rec+0x30]`, 0x1c bytes each, count `[rec+0x48]`) the depth is the
mean DISTANCE of the corners from the camera's position (`manager+0x364`) plus `[rec+0x58]`; for the others it is
clip w. Two triangles lying over each other at nearly one distance (a glass's wall and the drink right behind it)
change places whenever the camera's move changes one distance a little more than the other: all the time while it
jumps or pans. At rest nothing changes, so the picture holds.

**Fix** (`src/render/sort_fix.cpp`, a hook after the game's key function). Those records get the mean DEPTH of their
corners along the camera's view direction instead (plus the same `[rec+0x58]`, same encoding, same low half): what
the game's other records already have. The difference in depth between two triangles does not depend on where the
camera is, so their order stands while it only shifts. The view direction: an axis of the camera's matrices
(`manager+0x1a4` on) that agrees with the w row of the level's transform in the game's own draws of the tick before
(`fix::ViewDirection`), else that w row itself; with neither, the game's keys stay. Known game build only; a read
fault switches it off for the session.

**Not tested in the game yet** (build 0AFE4D66): the first log line gives the view direction found and the mean depth
against the mean distance; a frame burst at the same table shows the result.

**Also there, and left**: single dark pixels along the seam where a glass's band meets its drink (a crack of about a
tenth of a pixel in the model), far fainter than the flicker above.

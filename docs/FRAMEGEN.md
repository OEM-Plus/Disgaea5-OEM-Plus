# 120 FPS in Disgaea 5 (src/framegen)

The user's method, as in their other ports: the game keeps its 60 Hz tick, and every tick gets one **real**
in-between frame, drawn by the GPU from the tick's own draws with each transform halfway between the tick before and
this one. No image is guessed (no optical flow, no AI). The in-between frame is presented one refresh before the
game's frame, so the picture moves at 120 Hz while the game logic runs exactly as before.

## What Disgaea 5 does each tick

- Worker threads record the scene on deferred contexts taken from a pool of about 200 (192 on the first run); the
  render thread finishes the lists and runs about 35 of them with `ExecuteCommandList`. Post passes and the copy into
  the back buffer live inside lists too. Besides running lists, the immediate context only clears (on the title
  screen, every tick).
- A list that has not changed is kept and run again on later ticks (a still scene re-records only every few ticks).
- 3D draws: vertex shader `fddcd6db...` with a 208-byte constant buffer whose `mat0` is the full world-view-projection
  matrix, mapped (`WRITE_DISCARD`) right before each draw.
- Sprites, text and 2D: vertex shader `55ca0a07...` with no constant buffer; the CPU builds each quad's four vertices
  in clip space and writes them with `UpdateSubresource` into a small vertex buffer just before its draw. The 128-byte
  buffers come from a pool: the same buffer holds another sprite or glyph from one tick to the next. A menu draws tens
  of thousands of these a tick.
- The opening movie (`Data\Movie\dis5_<language>.wmv`) is played with DirectShow (the 2026-12-16 21:40 run, config
  `MovieType=1`: `quartz.dll`, `qasf.dll`, WMVCore and the user's LAV decoder loaded; `0x14075fcc0` makes the graph,
  `0x14075f548` calls `RenderFile`, makes the video window a child of the game's, `IMediaControl::Run`; `0x14075f0e5`
  ends it by releasing its `IMediaControl` first, then the rest, never `Stop`). The mod hooks `CoCreateInstance` at
  load; on the first filter graph it wraps `RenderFile` (the file), `Run` (the graph: its `IMediaSeeking` gives the
  movie's position) and the game's release of its `IMediaControl` (the end). The game also loads Media Foundation and
  its code can play the movie with an EVR straight into the window (covered the same way, below). With Windows'
  "Optimizations for windowed games" on, the game's blt swap chain becomes a flip-model one whose frames cover the
  EVR's output: only the sound plays. (The game's present function can skip `Present` - flags at
  `renderer+0x1408/0x1418/0x1428` and the byte at `[0x140bec070]` - but in the 2026-12-16 run it presented its own
  frames through the movie: only about a second of the load had no `Present`.) The mod leaves the game's playback
  alone (the game asks the EVR for its display control and drops the movie if that fails) and draws the movie
  itself: `render/movie_play.cpp` hooks `MFCreateFile` (which file) and `MFCreateMediaSession` (whose clock), reads
  the same file with a source reader on a thread of its own, and while that clock runs draws the frame due at the
  clock's time into the swap chain's back buffer (letterboxed): over the game's frame at its `Present`, and presented
  by the mod on a tick without one. While a movie plays the in-between frame repeats it (no replay). No window of its
  own. The game loads Media Foundation itself (`LoadLibrary`/`GetProcAddress` at `0x140895958`, at its start) and
  makes a session and opens the file for each movie (`0x140894d67`, `0x140894d8c`). So the mod wraps the two
  functions where the game gets them: it hooks `GetProcAddress` when the DLL loads and hands the game's own calls
  (return address in the exe) its wrappers. Hooking the functions' code once the device was made was too late: the
  game had already made the opening movie's session (2026-12-16 21:12 run: a black screen, no "Movie:" line).
- Present + frame limiter: `disgaea5.exe+0x8867d0`. After `Present` it waits on a timer to fill 16.7 ms when
  byte `renderer+0x17c` is set (`NoUseFrameRateWaitTimer=0` in the game's config.ini).

## How the in-between frame is made

1. **Twin contexts** (`fg_mirror.cpp`). Each game deferred context gets a twin deferred context, made with it and
   released with it (any number; looked up through a lock-free table on every call). Every call the game makes on its
   context is made again on the twin with the same arguments and resources. Only the data the game
   writes differs:
   - constant buffers: the floats that the vertex shader's reflection data (`RDEF`, `fg_reflect.cpp`) marks as
     float4x4/float4x3 variables are set halfway to the same draw's values in the tick before;
   - sprite vertices: the clip-space positions are set halfway when the sprite is paired (below), all the vertices
     the draw uses (`Draw`: from its start vertex, `count` of them; indexed: at most one per index), never fewer.
     The guides' vortex icon is one draw of many triangles around its centre; while only its first 8 vertices were
     moved, its other triangles stayed where the game put them and the in-between frame showed a crack from the
     centre (fgtest's turning icon checks it).
   A sprite's pair also costs the difference in its size: the guides' marker word is drawn twice at one place (the
   word, then its outline 1.2x larger), the game snapping them a pixel apart in turns; on a jump the word took the
   outline's record "by place" and showed for one frame at a size between the two (2026-12-16 21:13:49 capture).
   Everything else (colours, lights, UVs, animation frames) is the current tick's.
2. **Pairing.** A 3D draw is keyed by what it draws (vertex shader, buffers, index range); among the tick before's
   draws with that key, the one with the nearest transform is its pair. A transform that changed by more than 30 % is
   a cut or a teleport and is not interpolated. A sprite is keyed by what it shows (texture and exact texture
   coordinates: a glyph, an animation frame), never by its pooled buffer (that paired letters with the same letter
   elsewhere: "Make a selection" showed as "Make æs lection" in the first in-game test), and only the tick before's
   own sprites count (pairing with an older tick's record pulled a character whose animation frame changed back to
   where that frame was shown 15 ticks earlier). It pairs the way Under Night's 2D pairs (uni2mod `Fg2DCall` /
   `Fg2DEndFrame`), in a nominal 1280x720 screen's pixels: a sprite of the tick before with the same image pairs only
   if this one is where it was (2 px) or where its own movement leads (4 px, or 1.5x the movement); the one at the
   same place in the draw order first (identical rows of a list starting to scroll); a sprite that rested 4 ticks and
   then moves is a step (a cursor going to the next row) and is shown where the game puts it; past 64 px it is
   another sprite. A sprite with no pair gets a guess at the tick's end (the one left over at the same place in the
   order, or the nearest), so it is in between from its second moving tick on. Disgaea's own addition, after BBCF's
   anchoring of a new animation cell to the same character's old one: a sprite with no pair that is not a step (a
   piece of a figure showing a new frame, an icon's animated bar) moves with its figure: the last sprite paired in its
   list with the same texture whose quad overlaps it; else, because the game draws a figure's pieces in several lists
   on several threads, the tick before's paired sprite of the same texture it overlaps (by that one's movement this
   tick once its list was paired, else by its movement in the tick before, none if it rested); else half as far as the
   tick before's sprite of the same texture that nobody took (its old frame) moved; else half as far as the nearest
   paired sprite in its list within 64 px. (Taking the old frame first gave an icon's 11 px bar pieces and a
   character's 10 px pieces each another movement, some the opposite way: the figure came apart in the in-between
   frame.) A draw or sprite recorded more than 4 ticks before (120 FPS switched off and on with F9) is not
   interpolated. Movements are per tick: when the game ran its lists
   again without recording them, the movement since the screen's sprites were recorded is scaled by the ticks between.
   F10 also writes `*_sprites.tsv`: every sprite of both ticks and how each was paired. The tick before is
   whatever the screen showed: when nothing was recorded for a while, the last recording counts.
3. **Twin lists.** When the game finishes a list, the twin finishes its own, which is attached to the game's list
   (`SetPrivateDataInterface`) and lives as long as it.
4. **Presenting** (`fg_pacing.cpp`). At the game's `Present` its frame is in the back buffer. It is copied aside;
   the tick's work on the immediate context (lists, clears, copies, in order) is done again, with each list run for
   the first time this tick swapped for its twin (lists run again unchanged stay the game's own); the result, the
   in-between frame, is presented; the game's frame is copied back and the game's own `Present` follows half a tick
   later. The replay draws into the game's own targets, which the next tick draws over from scratch, so no extra
   render targets are needed.
5. **Pacing**, by the clock. `Present` is not trusted to wait for the display: on the user's PC it returned at
   once in Disgaea 5 (G-SYNC), and the first build ran the game at nine times its speed. The schedule is the ports'
   shared one (`src/framegen/ft_schedule.h`, a copy of Reforged-FrameTech's; `PlanFor` in `fg_pacing.cpp`): a tick
   every 1/60 s, the game's own speed, on every display, and longer only where the display could not show the tick's
   frames sooner (two frames at 119.88 Hz: 16.708 ms, 59.85 ticks a second; at 120.00 Hz 16.692 ms; that 0.15 % keeps
   frames from coming faster than the display shows them). The in-between frame goes out at the tick's moment and the
   game's frame half a tick later. A tick that reaches its moment more than 0.25 ms late starts the schedule over.
   The game's timer wait is skipped meanwhile (the byte at `renderer+0x17c` is cleared around the limiter call); a
   call of the game's present function that presents nothing (the opening movie) is held to the same schedule by the
   clock. DXGI may queue one frame (`[FrameGen] MaxFrameLatency=1`). A display has room for the in-between frame
   from 120 Hz (119.88 counts); below that 120 FPS stays off and the game's frames are paced alone.
6. **Pacing at 60**, by the same clock (`[Fixes] FramePacing=1`). With 120 FPS off (F9, `[FrameGen] Enable=0`, a
   display under 120 Hz) the game's timer wait stays skipped and its frame goes out at the tick's moment, 1/60 s
   apart (16.692 ms on a 60.00 Hz display, 16.708 ms at 59.94 Hz). The game's own wait, a waitable timer whose period
   it adapts, spaced its frames unevenly, and a G-SYNC display shows each frame the moment it is presented: the camera
   hitched at 60 and was smooth at 120 (the user, 2026-12-17). Caladrius's mod replaced its game's limiter at 60 the
   same way. With 120 off the log gets a line every 10 s: frames, how far apart on average, their spread, the
   shortest and longest, how many over 20 ms, and what paced them (switch the key live to compare).

   **Every display rate (2026-12-18).** Until build 74E3B081 a tick was counted as a whole number of the display's
   refreshes (`round(hz / 60)`), which is right only where the rate is a multiple of 60: three refreshes at 165 Hz
   (18.2 ms), two at 100 Hz (20.0 ms) and at 90 Hz (22.3 ms). The game ran at 92, 83 and 75 % of its speed on those
   displays, with 120 FPS on or off; the user's 119.88 Hz display never showed it. Seen first in the numbers, then
   in fgtest with a pretended display rate (`[FrameGen] TestDisplayHz`, VSync=0): 549, 499 and 449 ticks in 10 s.
   With the shared schedule: 600 ticks in 10 s at 72, 90, 100, 144, 165, 180 and 240 Hz (599 at 60 and at 119.88 Hz,
   by design), 120 FPS on from 119.88 Hz up, off below. What the schedule does not do: lock to a display without
   variable refresh (PLAYBOOK P-4; the frames slide against its refreshes), and more than two frames a tick (the
   mirror records one in-between frame, halfway; 240 FPS would need three, each at its own point).

Anything the twin cannot repeat exactly (a texture mapped on a deferred context, a device without
`ID3D11DeviceContext1` for those calls) makes that list fall back to the game's own list: never wrong, only not interpolated. A tick whose immediate context
draws, dispatches or writes data after its first list shows its own frame twice.

## Settings

| Key | Default | |
|---|---|---|
| `[FrameGen] Enable` | 1 | 120 FPS on |
| `[Hotkeys] FrameGen` | F9 | switch off and on while playing |
| `[Hotkeys] FrameGenDump` | None | save game frame, in-between frame, next game frame as PNG to `Disgaea5-Reforged\framegen` |
| `[FrameGen] MaxFrameLatency` | 1 | frames DXGI may queue while on (0 = the game's) |
| `[FrameGen] VSync` | 1 | both frames presented with VSync (the clock paces them either way; 0 for tests) |
| `[FrameGen] DumpAtTick` | 0 | the dump at a given tick, for tests |
| `[Fixes] FramePacing` | 1 | with 120 FPS off, the mod's clock still paces the game at 60 (0 = the game's own timer) |

While on, the log gets two lines every 10 seconds: ticks, in-between frames, lists and twins, draws and sprites
interpolated, unpaired, jumps; and the pacing: late ticks, the clock's wait, the time each `Present` took.

## Testing without the game

`tools/fgtest` drives the code with a real D3D11 device the way the game does (a pool of 192 deferred contexts, half
of it released and made again at tick 200, a mapped matrix per draw, a CPU-built sprite, cached lists, the copy into
the back buffer inside a list, a clear on the immediate context):

```
tools\fgtest\build.bat
powershell -File tools\fgtest\run.ps1 -Dll build\RelWithDebInfo\dxgi.dll -Seconds 8 -Extra "DumpAtTick=300"
```

It prints the tick rate and the Direct3D debug layer's errors, and the dump shows the in-between frame halfway
between the two game frames. `-Extra "VSync=0"` makes `Present` return at once, as it did in the game.

**Transforms shared by several draws.** The game writes one constant buffer and draws several parts of an object
with it (the lounge speaker and the light at its base), and transparent parts are sorted again as the camera moves,
so the part drawn first changes from tick to tick. Pairing only at the first draw after the write recorded only that
part: the others' newest record was two ticks old, and the next time one of them came first the object was put
halfway between two ticks back and now (the speaker at 25% of the way while the camera sped up; at 0%, a 30 Hz step,
with a steady camera). A clear or copy between the write and the draws wrote it unpaired. Now every draw that uses a
transform written in its list pairs it for itself and records it (`PairWritten`); the twin's buffer is written again
only when that changes it, only for whole writes (discard or update), and a part new here keeps the transforms it
shares. The 10 s log counts "3D draws paired with a record 2 ticks old" and "shared transforms paired again"; fgtest
draws such an object (two triangles of one write, order swapped every tick, a copy every third tick).


**Records more than a tick old.** Some 3D parts are a different mesh each tick, the same one again a few ticks later
(the flames under the cauldron: a flipbook of meshes). Their record is 2 to 5 ticks old, and halfway to it drew them up
to one and a half ticks behind the cauldron they burn under. LerpConstants now moves a draw 1/(2 * ticks) of the way back
to its record (ticks counted as ticks that recorded anything), and pairs records up to 16 ticks old (kMaxGap3D); the cut
test compares the change per tick.

**Figure pieces settled at the Present.** A piece of a character showing a new animation frame moves with a piece of
its figure that the game drew in another list. Lists are recorded on many threads, so that piece's movement this tick
is often not known yet, and its movement in the tick before stood in: wrong by half the change of speed (a camera
starting a pan left such pieces a quarter tick behind, and the figure shook against the scene). Such a piece is now
queued (QueueLate), as is one placed by its old frame: the twin copies a patch over its vertices, and at the game's
Present, every list of the tick recorded, SettleLate moves it as the piece of its figure paired in this tick that
covers most of it. Not its own old frame: that record covers it best but no sprite pairs it again (the first build
picked it, and no piece was ever settled). A candidate must have moved as the piece did in the tick before (another
figure of the same texture passing is not its figure). A piece is filed under the tick of its list (list_hist0 + 1):
the game records most of the next tick's lists while the Present of this one is still under way. fgtest's two-list
figure checks it (the piece in D1 shows a new frame every second tick and moves at a changing speed).

**A figure with no piece paired.** Desco animating shows a new frame in every piece every tick, so no piece of her
figure is paired and the search above finds nothing: her pieces stayed where their group's motion of the tick before
put them, and her lower half flickered while she followed Killia. Every character has a shadow at its feet, the same
image every tick, paired in another list. SettleLate now also moves a piece as the paired sprite whose box holds the
piece's foot (the middle of its lower edge; the nearest such middle; not much bigger than the piece), and then a piece
still unmoved as a settled piece of its texture that it overlaps most. A shadow starting to walk at a new speed is no
longer where its movement leads, so no record fits it in its list; at the Present it is paired with its image's only
record left near it, when it is the only one of its image left unpaired (pass 0). fgtest's walker checks it: a figure
of two pieces showing a new frame every tick over a shadow drawn in the other list, at a speed changing every tick.

**3D parts placed at the Present, by the camera.** Parts of the lounge's hologram screens are drawn only on some ticks
(they flicker in and out at 60 FPS too). With no record of the tick before, such a part was placed by its average
speed since its last record, or, with none, where the game put it: near enough while the camera keeps still, but the
camera follows Killia's jumps (full speed at once, a turn at the top, a stop on landing) and the pieces broke away
from their screen by up to half a tick of its motion. Such a draw now takes its constant buffer from a ring
(QueueLate3D; the twin binds its slot with VSSetConstantBuffers1 for that draw and binds the game's buffer back after
it), and at the Present (Settle3D, from SettleLate) the transforms are placed by the camera's change in this tick:
the 3D draws paired with their record of the tick before give A_prev A_cur^-1 = PV_prev PV_cur^-1 for every still
object (clip = M v, M[i][j] = f[4i + j], as Disgaea 5's shaders take mat0), and the one most of them agree on is the
camera's (once per distinct transform; at least 2 and a third of them). A part drawn with the very transform of one
paired this tick moves as that one. A part with a record moves by the camera only if the camera's changes since lead
from it to where it is (still in the world); one moving on its own keeps its average speed (fgtest's flipbook). Menus
(no perspective: w independent of the vertex) are left as they are. The ring is written with UpdateSubresource1
(NO_OVERWRITE: a constant buffer takes part-writes only so). fgtest's jumping-camera scene checks it: two pillars and
a screen every tick, a piece every third tick and a piece back after 22 ticks away; the installed build put them 3 to
4 px off during the jump, now 0.


**A sprite halfway keeps this tick's depth.** The pieces of a figure or an icon share one depth and the game draws
them with a depth test (LEQUAL, some writing depth), so its draw order sorts them. A piece with no pair keeps this
tick's depth; a halfway piece averaged its depth with the tick before's, so a figure walking away (depth rising)
showed its earlier pieces through its later ones: Metallia's hair through her hat, an icon's platform through its
label. A halfway sprite now moves x, y and w halfway and keeps z/w of this tick.

**A piece with no pair takes the movement of its figure in its list.** Unpaired pieces that were moved (with their
group, as their old frame, as a neighbour) are remembered in the list like paired ones (flagged when their movement is
settled at the Present), so the pieces after them move with them; at the Present, a queued piece that nothing else
settles takes the movement of a settled piece of its list it overlaps, of any texture (Desco's tail, the only piece of
its texture, stayed at the tick's place while her body moved).

**Every group of one image is searched, however large.** Under Night paired a group of over 256 sprites of one image by
draw order only (one stream, so the order held). Disgaea records its lists on many threads and deals one image's
sprites out to them in another order each tick (the 271 squares of a special's range grid, in nine lists), while a
sprite's place in the order counts only its own list: each square was paired with another, and the in-between drew
the grid as a block of squares moved toward their neighbours, holes and all. Every sprite now gets the search by
place and movement, with records farther than kMaxJump on either axis passed over before the fit is worked out; the
tick's-end guess pairs a large group nearest first as well. fgtest's range grid (271 squares at rest, dealt to both
lists in another order every tick): 1012 pixels off in the installed build's in-between, 0 now.

**Copies of one picture around one point** (the Item World's backdrop, 2026-12-18). The sky behind an Item World
floor is two pictures of scattered items, each drawn four times around one point; every copy has its own size and
turn, and all shrink and turn a little each tick (a corner goes about 4 pixels of a 1280-wide screen). Same image,
same centre: every record of the tick before "fitted" every copy by place, and the cost was the change of the box
around the sprite, which two copies turned differently can share. The place in the draw order then decided, and it is
counted in one list: the game deals the eight copies out to two lists, after another copy each tick, and the list with
the later copies is often recorded first. One copy took another's record and the rest followed: six of the eight were
drawn halfway to another copy's size and turn (the user: "Actually entire background is flickering", only at 120).
Three rules now: a sprite's shape is its size and the way its first corner lies from its centre, and the fit costs the
larger change (own record 4 off, any other copy's 280 or more); among several records of one image, one whose corner
is `kMaxJump` off is another sprite (a copy that starts again at full size is drawn where the game has it); the place
in the order never beats a record nearer in shape. The evening's captures replayed through both rules
(`tools/fgtest/checks/pairsim.py`, which reproduces the build's own picks): 6 and 6 wrong pairs before, none after, no
other pick changed. fgtest: four turning squares of one image around (604, 266), the later ones in the list recorded
first (`tools/fgtest/checks/backdrop.py`: about 1550 pixels wrong on build 77D20A50, at most 16 after).
The user on build 7DA26D14: "Background is fixed, no more flickering".


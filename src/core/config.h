#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>

#include "core/hotkey.h"
#include "core/log.h"

namespace nr {

// Settings from Disgaea5-Reforged.ini (next to the game exe), edited by the settings app (tools/config). Every
// player-facing key here must also be in tools/config/Settings.cs. Live settings are re-read while the game runs;
// the rest at game start.
// The core holds only the mod's own switches and the developer tools. Each module ported to Disgaea 5 (120 FPS,
// DLSS, AO, shadows, post) adds its keys here, in its own block, and to the settings app.
struct Config {
  // [Mod]
  bool enabled = true;  // master switch (restart): off = plain dxgi forwarding, nothing hooked

  // [Hotkeys] (live)
  Hotkey hk_frame_trace{VK_F11, 0};         // FrameTrace: record one frame of draw calls
  Hotkey hk_developer_overlay{VK_HOME, 0};  // DeveloperOverlay: show/hide the overlay
  Hotkey hk_framegen{VK_F9, 0};            // FrameGen: switch 120 FPS on/off for this session
  Hotkey hk_framegen_dump{0, 0};           // FrameGenDump: save a game frame, the in-between frame, the next game frame
  Hotkey hk_frame_burst{0, 0};             // FrameBurst: save the game's next [Debug] BurstFrames frames (render/burst.h)
  Hotkey hk_engine_fixes{0, 0};            // EngineFixes: [Fixes] OwnConstants and ConstantsFlag both off, and back, for this session

  // [FrameGen] (live): 120 FPS, one real in-between frame per 60 Hz tick (src/framegen/framegen.h)
  bool framegen = true;    // Enable
  int fg_frame_latency = 1;  // MaxFrameLatency (ini only, 0-3): frames DXGI may queue while on; 0 = the game's
  int fg_vsync = 1;          // VSync (ini only, 0/1): both frames of a tick presented with VSync (paced by the clock either way)
  int fg_dump_at_tick = 0;   // DumpAtTick (ini only): FrameGenDump at this tick by itself (tests); 0 = off
  float fg_test_hz = 0;      // TestDisplayHz (ini only): pace as if the display ran at this rate (tests); 0 = the display's own

  // [Fixes] (live): the game's own glitches, at 60 FPS too (src/render/stale_fix.h)
  bool fix_stale_transforms = true;  // StaleTransforms: holograms no longer break apart while the camera moves
  bool fix_constants_flag = true;    // ConstantsFlag (live): the recorder never clears a constants object's "to upload"
                                     // flag, so no draw is recorded without its constants (render/sort_fix.cpp)
  bool fix_own_constants = true;     // OwnConstants (live): every 3D draw keeps and uploads its own constants; the
                                     // game's sharing of the last draw's goes wrong across its worker threads
                                     // (displays cut in two, glasses changing colour; src/render/sort_fix.cpp)
  bool fix_frame_pacing = true;      // FramePacing (live): with 120 FPS off the mod's clock still paces the game, as
                                     // at 120; the game's own timer wait spaces its frames unevenly (a hitchy camera
                                     // at 60 on a G-SYNC display, 2026-12-17)
  bool fix_wait_transforms = false;  // WaitForTransforms (live): a 2 ms wait for late object transforms. Off: tried
                                     // 2026-12-17, every wait ran out and the stage flickered
  bool fix_translucent_sort = false;  // TranslucentSort: see-through triangles keyed by view depth, not distance
                                      // (src/render/sort_fix.h). Off: the hub's triangles are not of the kind it
                                      // changes (2026-12-17), and it is untested where they are.
  uint64_t fix_stale_vs = 0xfddcd6db78872080ULL;  // StaleTransformsShader (ini only, restart, hex): the 3D vertex
                                                  // shader it watches; 0 = any (fgtest's own)

  // [Startup] (restart): the game's start goes straight to the title screen (src/game/startup.h)
  bool skip_logos = true;  // SkipLogos: the two company logos are not shown
  bool skip_movie = true;  // SkipMovie: the opening movie does not play at the start (a play asked for by the game's
                           // scripts is left alone), nor do the two 4 s waits around it
  bool fast_loading = true;  // FastLoading: the loading before the logos runs as fast as the files load (the game
                             // takes up a file a tick at best) and its loading screen is not shown

  // [Debug]. Diagnostics default to off: the user wants nothing running for nothing (Automata, 2026-12-06).
  bool developer_overlay = false;           // DeveloperOverlay (live): the overlay hotkey works only with this on
  log::Level log_level = log::Level::Info;  // LogLevel (live)
  bool dump_shaders = false;                // DumpShaders (restart): Disgaea5-Reforged\shaders\<stage>_<hash>.cso
  bool disassemble_shaders = true;          // DisassembleShaders (live): also a .asm listing per dumped shader
  int auto_trace_frame = 0;                 // AutoTraceFrame (restart): also trace this frame number on its own (0 = off)
  int trace_frames = 2;                     // TraceFrames (live): consecutive frames per trace, 1-8
  bool trace_camera_search = false;         // TraceCameraSearch (live): search memory for the camera (~45 s freeze)
  bool profiler = false;                    // Profiler (live): the GPU's time pass by pass, a table in the log every
                                            // 10 s and in the developer overlay; src/render/profiler.h
  bool hitch_log = false;                   // HitchLog (live): a log line for every tick over 25 ms, saying where the
                                            // time went; src/render/hitch.h
  bool render_target_log = false;           // RenderTargetLog (live): Disgaea5-Reforged\rendertargets.tsv, every
                                            // render target and large UAV the game creates, with its call site
  int burst_frames = 16;                    // BurstFrames (live): frames saved by one frame burst, 2-64
  int burst_at_frame = 0;                   // BurstAtFrame (ini only): a frame burst at this game frame by itself (tests)
  bool stale_transforms_log = false;        // StaleTransformsLog (live): every hologram triangle left behind, logged
                                            // with why the fix did or did not put it right; src/render/stale_fix.h
  bool d3d_debug_layer = false;             // D3DDebugLayer (restart): Direct3D's debug layer
  int startup_log = 1;                      // StartupLog (restart): the start's times in the log, to the title screen
                                            // and 20 s on (a thread that only reads; it ends itself). 2 = with
                                            // [Mod] Enable=0 too: the game alone, measured the same way
  bool startup_shots = false;               // StartupShots (restart): a small picture of the screen each second of
                                            // the start, to Disgaea5-Reforged\startup (a test's tool: each costs time)
};

// Loads the ini, writing a commented default file first if it does not exist.
Config LoadConfig(const std::filesystem::path& ini_path);

}  // namespace nr

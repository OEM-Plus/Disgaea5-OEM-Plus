#include "core/config.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>

namespace nr {
namespace {

constexpr const char* kDefaultIni =
    "; Disgaea5-Reforged settings. Use Disgaea5-Reforged_config.exe to change them, or edit by hand.\n"
    "; Delete this file to get the defaults back.\n"
    "\n"
    "[Mod]\n"
    "; 0 = the game runs unmodified from its next start\n"
    "Enable=1\n"
    "\n"
    "[Hotkeys]\n"
    "; Key names: F1-F24, A-Z, 0-9, Num0-Num9, Home, End, Insert, PageUp, ... with optional Ctrl+ / Alt+ / Shift+; None = no key\n"
    "FrameTrace=F11\n"
    "DeveloperOverlay=Home\n"
    "; Switches 120 FPS off and on again while playing\n"
    "FrameGen=F9\n"
    "; Saves a game frame, the in-between frame after it and the next game frame to Disgaea5-Reforged\\framegen\n"
    "FrameGenDump=None\n"
    "; Saves the game's next frames (as many as [Debug] BurstFrames) to Disgaea5-Reforged\\burst\n"
    "FrameBurst=None\n"
    "\n"
    "[FrameGen]\n"
    "; 120 FPS: a real in-between frame every game tick (needs a display at 120 Hz or more; the game still runs at its own speed)\n"
    "Enable=1\n"
    "\n"
    "[Fixes]\n"
    "; Holographic screens no longer break apart while the camera moves (the game's own glitch, at 60 FPS too)\n"
    "StaleTransforms=1\n"
    "; Glasses, holograms and other see-through models no longer flicker while the camera moves (the game's own glitch)\n"
    "TranslucentSort=0\n"
    "; Every 3D draw uploads its own position and colour data (the game's shortcut of reusing the last draw's goes\n"
    "; wrong across its threads: displays cut in two, glasses changing colour while the camera moves)\n"
    "OwnConstants=1\n"
    "\n"
    "[Startup]\n"
    "; The game starts without its two company logos\n"
    "SkipLogos=1\n"
    "; The game starts without its opening movie\n"
    "SkipMovie=1\n"
    "; The loading at the game's start takes as long as the files take, without its loading screen\n"
    "FastLoading=1\n"
    "\n"
    "[Debug]\n"
    "; The developer overlay (its hotkey does nothing while this is 0)\n"
    "DeveloperOverlay=0\n"
    "; error, warn, info or debug\n"
    "LogLevel=info\n"
    "; Save each shader the game creates to Disgaea5-Reforged\\shaders (and a disassembly with DisassembleShaders=1)\n"
    "DumpShaders=0\n"
    "DisassembleShaders=1\n"
    "; Record frame number N automatically (0 = off)\n"
    "AutoTraceFrame=0\n"
    "; Consecutive frames recorded by one frame trace (1-8)\n"
    "TraceFrames=2\n"
    "; Also search the game's memory for its camera during a frame trace (freezes the game ~45 s)\n"
    "TraceCameraSearch=0\n"
    "; The GPU's time pass by pass: a table in the log every 10 seconds (and in the developer overlay)\n"
    "Profiler=0\n"
    "; A log line for every tick over 25 ms, saying where the time went\n"
    "HitchLog=0\n"
    "; Disgaea5-Reforged\\rendertargets.tsv: every render target the game creates, with its call site\n"
    "RenderTargetLog=0\n";

std::string ReadString(const std::filesystem::path& ini, const char* section, const char* key, const char* fallback) {
  char buffer[256];
  GetPrivateProfileStringA(section, key, fallback, buffer, sizeof(buffer), ini.string().c_str());
  return buffer;
}

int ReadInt(const std::filesystem::path& ini, const char* section, const char* key, int fallback) {
  const std::string s = ReadString(ini, section, key, "");
  if (s.empty()) return fallback;
  try {
    return std::stoi(s, nullptr, 0);
  } catch (...) {
    return fallback;
  }
}

bool ReadBool(const std::filesystem::path& ini, const char* section, const char* key, bool fallback) {
  return ReadInt(ini, section, key, fallback ? 1 : 0) != 0;
}

[[maybe_unused]] float ReadFloat(const std::filesystem::path& ini, const char* section, const char* key,
                                 float fallback, float min, float max) {
  const std::string s = ReadString(ini, section, key, "");
  if (s.empty()) return fallback;
  try {
    const float v = std::stof(s);
    return v < min ? min : v > max ? max : v;
  } catch (...) {
    return fallback;
  }
}

log::Level ParseLevel(const std::string& s, log::Level fallback) {
  if (_stricmp(s.c_str(), "debug") == 0) return log::Level::Debug;
  if (_stricmp(s.c_str(), "info") == 0) return log::Level::Info;
  if (_stricmp(s.c_str(), "warn") == 0) return log::Level::Warn;
  if (_stricmp(s.c_str(), "error") == 0) return log::Level::Error;
  return fallback;
}

// An unreadable hotkey is reported once per distinct text, not at every reload.
Hotkey ReadHotkey(const std::filesystem::path& ini, const char* action, Hotkey fallback) {
  static std::map<std::string, std::string> reported;
  const std::string text = ReadString(ini, "Hotkeys", action, "\x01");
  if (text == "\x01") return fallback;
  bool ok = true;
  const Hotkey key = ParseHotkey(text, fallback, &ok);
  if (!ok && reported[action] != text) {
    reported[action] = text;
    NR_WARN("[Hotkeys] %s=%s cannot be read; keeping %s", action, text.c_str(), HotkeyName(fallback).c_str());
  }
  return key;
}

}  // namespace

Config LoadConfig(const std::filesystem::path& ini) {
  std::error_code ec;
  if (!std::filesystem::exists(ini, ec)) {
    std::ofstream(ini, std::ios::binary) << kDefaultIni;
  }

  const Config d;
  Config c;
  c.enabled = ReadBool(ini, "Mod", "Enable", d.enabled);
  c.hk_frame_trace = ReadHotkey(ini, "FrameTrace", d.hk_frame_trace);
  c.hk_developer_overlay = ReadHotkey(ini, "DeveloperOverlay", d.hk_developer_overlay);
  c.hk_framegen = ReadHotkey(ini, "FrameGen", d.hk_framegen);
  c.hk_framegen_dump = ReadHotkey(ini, "FrameGenDump", d.hk_framegen_dump);
  c.hk_frame_burst = ReadHotkey(ini, "FrameBurst", d.hk_frame_burst);
  c.hk_engine_fixes = ReadHotkey(ini, "EngineFixes", d.hk_engine_fixes);
  c.framegen = ReadBool(ini, "FrameGen", "Enable", d.framegen);
  c.fg_frame_latency = ReadInt(ini, "FrameGen", "MaxFrameLatency", d.fg_frame_latency);
  if (c.fg_frame_latency < 0 || c.fg_frame_latency > 3) c.fg_frame_latency = d.fg_frame_latency;
  c.fg_vsync = ReadInt(ini, "FrameGen", "VSync", d.fg_vsync) != 0 ? 1 : 0;
  c.fg_dump_at_tick = ReadInt(ini, "FrameGen", "DumpAtTick", d.fg_dump_at_tick);
  c.fg_test_hz = ReadFloat(ini, "FrameGen", "TestDisplayHz", d.fg_test_hz, 0.0f, 1000.0f);
  c.fix_stale_transforms = ReadBool(ini, "Fixes", "StaleTransforms", d.fix_stale_transforms);
  c.fix_translucent_sort = ReadBool(ini, "Fixes", "TranslucentSort", d.fix_translucent_sort);
  c.fix_frame_pacing = ReadBool(ini, "Fixes", "FramePacing", d.fix_frame_pacing);
  c.fix_wait_transforms = ReadBool(ini, "Fixes", "WaitForTransforms", d.fix_wait_transforms);
  c.fix_own_constants = ReadBool(ini, "Fixes", "OwnConstants", d.fix_own_constants);
  c.fix_constants_flag = ReadBool(ini, "Fixes", "ConstantsFlag", d.fix_constants_flag);
  {
    const std::string vs = ReadString(ini, "Fixes", "StaleTransformsShader", "");
    if (!vs.empty()) c.fix_stale_vs = strtoull(vs.c_str(), nullptr, 16);
  }
  c.developer_overlay = ReadBool(ini, "Debug", "DeveloperOverlay", d.developer_overlay);
  c.log_level = ParseLevel(ReadString(ini, "Debug", "LogLevel", "info"), d.log_level);
  c.dump_shaders = ReadBool(ini, "Debug", "DumpShaders", d.dump_shaders);
  c.disassemble_shaders = ReadBool(ini, "Debug", "DisassembleShaders", d.disassemble_shaders);
  c.auto_trace_frame = ReadInt(ini, "Debug", "AutoTraceFrame", d.auto_trace_frame);
  c.trace_frames = ReadInt(ini, "Debug", "TraceFrames", d.trace_frames);
  if (c.trace_frames < 1) c.trace_frames = 1;
  if (c.trace_frames > 8) c.trace_frames = 8;
  c.trace_camera_search = ReadBool(ini, "Debug", "TraceCameraSearch", d.trace_camera_search);
  c.profiler = ReadBool(ini, "Debug", "Profiler", d.profiler);
  c.hitch_log = ReadBool(ini, "Debug", "HitchLog", d.hitch_log);
  c.render_target_log = ReadBool(ini, "Debug", "RenderTargetLog", d.render_target_log);
  c.burst_frames = ReadInt(ini, "Debug", "BurstFrames", d.burst_frames);
  c.burst_at_frame = ReadInt(ini, "Debug", "BurstAtFrame", d.burst_at_frame);
  c.stale_transforms_log = ReadBool(ini, "Debug", "StaleTransformsLog", d.stale_transforms_log);
  c.d3d_debug_layer = ReadBool(ini, "Debug", "D3DDebugLayer", d.d3d_debug_layer);
  c.skip_logos = ReadBool(ini, "Startup", "SkipLogos", d.skip_logos);
  c.skip_movie = ReadBool(ini, "Startup", "SkipMovie", d.skip_movie);
  c.fast_loading = ReadBool(ini, "Startup", "FastLoading", d.fast_loading);
  c.startup_log = ReadInt(ini, "Debug", "StartupLog", d.startup_log);
  c.startup_shots = ReadBool(ini, "Debug", "StartupShots", d.startup_shots);
  return c;
}

}  // namespace nr

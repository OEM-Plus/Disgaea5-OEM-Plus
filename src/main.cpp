#include "main.h"

#include <windows.h>

#include <atomic>

#include "core/hooks.h"
#include "core/log.h"
#include "game/startup.h"
#include "proxy/dxgi_proxy.h"
#include "render/d3d11_hooks.h"
#include "render/movie_play.h"
#include "version.h"

namespace nr {
namespace {

GameInfo g_game;
Paths g_paths;
Config g_config;
bool g_active = false;
FILETIME g_ini_time{};
std::atomic<bool> g_d3d11_hooked{false};

FILETIME IniWriteTime() {
  WIN32_FILE_ATTRIBUTE_DATA a{};
  if (!GetFileAttributesExW(g_paths.ini.c_str(), GetFileExInfoStandard, &a)) return {};
  return a.ftLastWriteTime;
}

void InitCore() {
  g_game = DetectGame();
  g_paths.ini = g_game.game_dir / L"Disgaea5-Reforged.ini";
  g_paths.data_dir = g_game.game_dir / L"Disgaea5-Reforged";

  // The log opens first so anything the ini has wrong is in it.
  log::Init(g_paths.data_dir / L"Disgaea5-Reforged.log", log::Level::Info);
  g_config = LoadConfig(g_paths.ini);
  g_ini_time = IniWriteTime();
  log::SetLevel(g_config.log_level);

  NR_INFO("%s %s loaded into %s", NR_NAME, NR_VERSION_STRING, log::Narrow(g_game.exe_path.wstring()).c_str());
  NR_INFO("Game build: %s (PE timestamp 0x%08X, image size 0x%X)", g_game.build_name, g_game.pe_timestamp,
          g_game.image_size);
  if (!g_game.known_build) NR_WARN("Unrecognised game build; game-specific patches may not apply.");

  if (!g_config.enabled) {
    NR_INFO("Mod switched off ([Mod] Enable=0): forwarding dxgi only, nothing hooked.");
    startup::Init(false);  // ([Debug] StartupLog=2: the game alone is timed; reads only)
    return;
  }
  g_active = hooks::Init();
  if (g_active) startup::Init(true);
  // The game asks for Media Foundation's functions early in its start: wrapped from the start (no LoadLibrary here).
  if (g_active) movie::Init();
}

void ApplyReload() {
  Config fresh = LoadConfig(g_paths.ini);
  // Settings read only at game start keep their start values until the next launch.
  fresh.enabled = g_config.enabled;
  fresh.dump_shaders = g_config.dump_shaders;
  fresh.auto_trace_frame = g_config.auto_trace_frame;
  fresh.d3d_debug_layer = g_config.d3d_debug_layer;
  fresh.fix_stale_vs = g_config.fix_stale_vs;
  fresh.skip_logos = g_config.skip_logos;
  fresh.skip_movie = g_config.skip_movie;
  fresh.fast_loading = g_config.fast_loading;
  fresh.startup_log = g_config.startup_log;
  fresh.startup_shots = g_config.startup_shots;
  g_config = fresh;
  log::SetLevel(g_config.log_level);
}

}  // namespace

const GameInfo& Game() { return g_game; }
const Paths& GetPaths() { return g_paths; }
const Config& Settings() { return g_config; }
bool Active() { return g_active; }

void ReloadSettings() {
  ApplyReload();
  g_ini_time = IniWriteTime();
  NR_INFO("Settings reloaded from %s", log::Narrow(g_paths.ini.wstring()).c_str());
}

void ReloadSettingsIfChanged() {
  static ULONGLONG last_check = 0;
  const ULONGLONG now = GetTickCount64();
  if (now - last_check < 500) return;
  last_check = now;
  const FILETIME t = IniWriteTime();
  if (CompareFileTime(&t, &g_ini_time) == 0) return;
  g_ini_time = t;
  ApplyReload();
  NR_INFO("Settings changed in Disgaea5-Reforged.ini, applied");
}

void EnsureLateInit() {
  if (!g_active || g_d3d11_hooked.load(std::memory_order_acquire)) return;
  if (render::InstallD3D11CreateHooks()) g_d3d11_hooked.store(true, std::memory_order_release);
}

}  // namespace nr

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(module);
    // Forwarders must work before anything else can call into this DLL.
    if (!nr::proxy::LoadRealDxgi()) return FALSE;
    const nr::hooks::Batch batch;  // (the hooks of the mod's start: switched on together, core/hooks.h)
    nr::InitCore();
    // d3d11.dll is a static import of the game, so it is normally mapped by now.
    nr::EnsureLateInit();
  }
  return TRUE;
}

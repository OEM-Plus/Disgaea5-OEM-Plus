#include "core/game_info.h"

#include <windows.h>

namespace nr {
namespace {

struct KnownBuild {
  uint32_t timestamp;
  const char* name;
};

// Builds seen so far. Offsets/patterns used by later phases are validated
// against these; an unknown build still loads but logs a warning.
constexpr KnownBuild kKnownBuilds[] = {
    {0x5C4E7571, "Steam 2019-01-28 (disgaea5.exe)"},
};

}  // namespace

GameInfo DetectGame() {
  GameInfo info;

  wchar_t path[MAX_PATH];
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  info.exe_path = path;
  info.game_dir = info.exe_path.parent_path();

  const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  info.pe_timestamp = nt->FileHeader.TimeDateStamp;
  info.image_size = nt->OptionalHeader.SizeOfImage;

  for (const auto& b : kKnownBuilds) {
    if (b.timestamp == info.pe_timestamp) {
      info.build_name = b.name;
      info.known_build = true;
    }
  }
  return info;
}

}  // namespace nr

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace nr {

struct GameInfo {
  std::filesystem::path exe_path;
  std::filesystem::path game_dir;
  uint32_t pe_timestamp = 0;  // IMAGE_FILE_HEADER::TimeDateStamp, identifies the build
  uint32_t image_size = 0;
  const char* build_name = "unknown build";
  bool known_build = false;
};

GameInfo DetectGame();

}  // namespace nr

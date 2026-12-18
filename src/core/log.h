#pragma once

#include <filesystem>
#include <string>

namespace nr::log {

enum class Level { Debug, Info, Warn, Error };

void Init(const std::filesystem::path& file, Level min_level);
void SetLevel(Level min_level);
void Write(Level level, const char* fmt, ...);

// UTF-16 -> UTF-8 for logging paths and window titles.
std::string Narrow(const std::wstring& s);

}  // namespace nr::log

#define NR_DEBUG(...) ::nr::log::Write(::nr::log::Level::Debug, __VA_ARGS__)
#define NR_INFO(...) ::nr::log::Write(::nr::log::Level::Info, __VA_ARGS__)
#define NR_WARN(...) ::nr::log::Write(::nr::log::Level::Warn, __VA_ARGS__)
#define NR_ERROR(...) ::nr::log::Write(::nr::log::Level::Error, __VA_ARGS__)

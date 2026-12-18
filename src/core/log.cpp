#include "core/log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace nr::log {
namespace {

std::mutex g_mutex;
HANDLE g_file = INVALID_HANDLE_VALUE;
Level g_min_level = Level::Info;

const char* LevelTag(Level level) {
  switch (level) {
    case Level::Debug: return "DEBUG";
    case Level::Info: return "INFO ";
    case Level::Warn: return "WARN ";
    case Level::Error: return "ERROR";
  }
  return "?????";
}

}  // namespace

void Init(const std::filesystem::path& file, Level min_level) {
  std::lock_guard lock(g_mutex);
  g_min_level = min_level;
  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  g_file = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

void SetLevel(Level min_level) { g_min_level = min_level; }

void Write(Level level, const char* fmt, ...) {
  if (level < g_min_level || g_file == INVALID_HANDLE_VALUE) return;

  char message[2048];
  va_list args;
  va_start(args, fmt);
  vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);

  SYSTEMTIME t;
  GetLocalTime(&t);
  char line[2200];
  const int n = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u [%5lu] %s %s\r\n", t.wHour, t.wMinute,
                         t.wSecond, t.wMilliseconds, GetCurrentThreadId(), LevelTag(level), message);
  if (n <= 0) return;

  std::lock_guard lock(g_mutex);
  DWORD written = 0;
  // Unbuffered on purpose: the last lines before a crash are the useful ones.
  WriteFile(g_file, line, static_cast<DWORD>(n < static_cast<int>(sizeof(line)) ? n : sizeof(line) - 1),
            &written, nullptr);
}

std::string Narrow(const std::wstring& s) {
  if (s.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
  return out;
}

}  // namespace nr::log

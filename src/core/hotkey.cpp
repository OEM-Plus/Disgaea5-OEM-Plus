#include "core/hotkey.h"

#include <windows.h>

#include <cstdio>

namespace nr {
namespace {

// F1..F24, A..Z, 0..9 and Num0..Num9 are generated; the rest by table. Esc, Backspace and Delete are not offered.
constexpr struct {
  const char* name;
  int vk;
} kKeyNames[] = {
    {"NumMultiply", 0x6A}, {"NumPlus", 0x6B},     {"NumMinus", 0x6D},       {"NumDecimal", 0x6E}, {"NumDivide", 0x6F},
    {"Insert", VK_INSERT}, {"Home", VK_HOME},     {"End", VK_END},          {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT},
    {"Up", VK_UP},         {"Down", VK_DOWN},     {"Left", VK_LEFT},        {"Right", VK_RIGHT},  {"Pause", VK_PAUSE},
    {"ScrollLock", VK_SCROLL}, {"Tab", VK_TAB},   {"Space", VK_SPACE},      {"Enter", VK_RETURN}, {"Semicolon", 0xBA},
    {"Equals", 0xBB},      {"Comma", 0xBC},       {"Minus", 0xBD},          {"Period", 0xBE},     {"Slash", 0xBF},
    {"Backtick", 0xC0},    {"LeftBracket", 0xDB}, {"Backslash", 0xDC},      {"RightBracket", 0xDD}, {"Quote", 0xDE},
};

std::string KeyName(int vk) {
  char b[16];
  if (vk >= VK_F1 && vk <= VK_F24) {
    sprintf_s(b, "F%d", vk - VK_F1 + 1);
    return b;
  }
  if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, static_cast<char>(vk));
  if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
    sprintf_s(b, "Num%d", vk - VK_NUMPAD0);
    return b;
  }
  for (const auto& k : kKeyNames) {
    if (k.vk == vk) return k.name;
  }
  return {};
}

int KeyFromName(const std::string& name) {
  for (int vk = 1; vk < 256; ++vk) {
    const std::string k = KeyName(vk);
    if (!k.empty() && _stricmp(k.c_str(), name.c_str()) == 0) return vk;
  }
  return 0;
}

std::string Trim(const std::string& s) {
  const size_t a = s.find_first_not_of(" \t");
  if (a == std::string::npos) return {};
  const size_t b = s.find_last_not_of(" \t");
  return s.substr(a, b - a + 1);
}

bool Held(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

}  // namespace

std::string HotkeyName(const Hotkey& key) {
  if (!key.vk) return "None";
  return std::string(key.mods & 1 ? "Ctrl+" : "") + (key.mods & 2 ? "Alt+" : "") + (key.mods & 4 ? "Shift+" : "") +
         KeyName(key.vk);
}

Hotkey ParseHotkey(const std::string& text, Hotkey fallback, bool* ok) {
  *ok = true;
  std::string s = Trim(text);
  if (s.empty() || _stricmp(s.c_str(), "None") == 0) return {};
  Hotkey k;
  size_t p;
  while ((p = s.find('+')) != std::string::npos && p + 1 < s.size()) {
    const std::string m = Trim(s.substr(0, p));
    s = s.substr(p + 1);
    if (_stricmp(m.c_str(), "Ctrl") == 0 || _stricmp(m.c_str(), "Control") == 0) k.mods |= 1;
    else if (_stricmp(m.c_str(), "Alt") == 0) k.mods |= 2;
    else if (_stricmp(m.c_str(), "Shift") == 0) k.mods |= 4;
    else {
      *ok = false;
      return fallback;
    }
  }
  k.vk = KeyFromName(Trim(s));
  if (!k.vk) {
    *ok = false;
    return fallback;
  }
  return k;
}

bool HotkeyHeld(const Hotkey& key) {
  if (!key.vk || !Held(key.vk)) return false;
  const int mods = (Held(VK_CONTROL) ? 1 : 0) | (Held(VK_MENU) ? 2 : 0) | (Held(VK_SHIFT) ? 4 : 0);
  if (mods != key.mods || Held(VK_LWIN) || Held(VK_RWIN)) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}

bool HotkeyPressed(const Hotkey& key, bool& down) {
  if (!key.vk) return false;
  const bool raw = Held(key.vk);
  const bool edge = raw && !down;
  down = raw;  // followed even when another program is in front, so a held key doesn't fire on return
  const int mods = (Held(VK_CONTROL) ? 1 : 0) | (Held(VK_MENU) ? 2 : 0) | (Held(VK_SHIFT) ? 4 : 0);
  if (!edge || mods != key.mods || Held(VK_LWIN) || Held(VK_RWIN)) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}

}  // namespace nr

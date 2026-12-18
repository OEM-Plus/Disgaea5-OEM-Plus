#pragma once

#include <string>

namespace nr {

// A hotkey from the ini: "F11", "Ctrl+Shift+K", "None". Names are the same as the
// settings app's (tools/config/Settings.cs HotkeyNames) and uni2mod's.
struct Hotkey {
  int vk = 0;    // 0 = no key
  int mods = 0;  // 1 Ctrl, 2 Alt, 4 Shift

  bool operator==(const Hotkey&) const = default;
};

std::string HotkeyName(const Hotkey& key);

// Parses an ini value. An empty value or "None" is no key; text that cannot be read
// returns `fallback` and sets *ok to false.
Hotkey ParseHotkey(const std::string& text, Hotkey fallback, bool* ok);

// True on the key's press edge, with exactly its own modifiers held (no Win key), while
// a window of this process is in front. `down` is the caller's per-hotkey state.
bool HotkeyPressed(const Hotkey& key, bool& down);

// True for as long as the key is held with exactly its own modifiers, while a window of this process
// is in front.
bool HotkeyHeld(const Hotkey& key);

}  // namespace nr

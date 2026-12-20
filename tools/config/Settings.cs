// Disgaea5-OEM-Plus settings app: the settings it shows (tab, group, section, key, label, kind, range, live or restart,
// description). Copied from NieR:Automata's NieR-Reforged (8e9b89f) with the core's settings only; each module ported
// to Disgaea 5 adds its own here (and in src\core\config.*), under its tab.
// Live = the mod re-reads it from Disgaea5-OEM-Plus.ini while the game runs (within a second of saving); restart = read
// at game start. "Recommended" values are the ones the mod ships with; "missing" values are what the mod itself assumes
// when a key is absent (they differ only where noted). The simple app (Disgaea5-OEM-Plus_config_simple.exe) hides the
// Advanced tab and the settings marked FullOnly; it still loads, restores and saves them in profiles.
// Wording: labels and tab names are title-cased. A description is one or two short, plain sentences - what the option
// does and what it costs, the way a game's own options menu would say it. Details a player cannot act on stay out.
// A setting that only matters with another setting's value names it with When() (the window greys it out otherwise:
// "a|b" = any of those values) and ends its description with "Requires ...". Hot() names the hotkey that switches the
// setting in game: the window adds the key now set for it to the description.
// Every tab lists its settings under group headings (In()), in the order they are added here. A tab with nothing to
// show is left out of the window.
// Tabs: Graphics (the picture: anti-aliasing, DLSS, post) | World (distance and shadows) | Lighting (AO) | 120 FPS |
// Hotkeys | Advanced (diagnostics and developer tools; ini-only debug keys beyond these stay out of the app).
// Keep the player-facing keys in sync with the DLL: src\core\config.h / config.cpp (keys, defaults, live or restart).
using System.Collections.Generic;

enum Kind { Bool, Choice, Number, Hotkey, Slider }   // (Slider: a whole-number percentage, Min..Max, ticks every Step)

class Setting {
    public string Tab, Group, Section, Key, Label, Desc, Recommended, Missing;
    public Kind Kind;
    public bool Live;
    public bool FullOnly;                                 // shown only in the full app
    public string[] Values, Labels;                       // Choice
    public string Fallback;                               // Choice: a value from the file that the list doesn't have shows as this
    public decimal Min, Max, Step; public int Decimals;   // Number
    public string EnabledKey, EnabledValue;               // only enabled while another setting has this value ("a|b": any of them)
    public string Hotkey;                                 // the [Hotkeys] key that switches this setting in game, if any
    public System.Windows.Forms.Control Ctl;
    public System.Windows.Forms.Label DescLabel;          // its description in the window (null for the master switch)
    public string Id { get { return Section + "." + Key; } }
}

static class Catalog {
    static Setting B(string tab, string sec, string key, string label, bool live, string rec, string desc) {
        return new Setting { Tab = tab, Section = sec, Key = key, Label = label, Kind = Kind.Bool, Live = live, Recommended = rec, Missing = rec, Desc = desc };
    }
    static Setting C(string tab, string sec, string key, string label, bool live, string rec, string[] values, string[] labels, string desc) {
        return new Setting { Tab = tab, Section = sec, Key = key, Label = label, Kind = Kind.Choice, Live = live, Recommended = rec, Missing = rec, Values = values, Labels = labels, Desc = desc };
    }
    static Setting N(string tab, string sec, string key, string label, bool live, string rec, decimal min, decimal max, decimal step, int dec, string desc) {
        return new Setting { Tab = tab, Section = sec, Key = key, Label = label, Kind = Kind.Number, Live = live, Recommended = rec, Missing = rec, Min = min, Max = max, Step = step, Decimals = dec, Desc = desc };
    }
    static Setting S(string tab, string sec, string key, string label, bool live, string rec, int min, int max, int step, string desc) {
        return new Setting { Tab = tab, Section = sec, Key = key, Label = label, Kind = Kind.Slider, Live = live, Recommended = rec, Missing = rec, Min = min, Max = max, Step = step, Desc = desc };
    }
    static Setting H(string key, string label, string rec, string desc) {
        return new Setting { Tab = Hotkeys, Section = "Hotkeys", Key = key, Label = label, Kind = Kind.Hotkey, Live = true, Recommended = rec, Missing = rec, Desc = desc };
    }
    static Setting When(Setting s, string id, string value) { s.EnabledKey = id; s.EnabledValue = value; return s; }
    static Setting In(string group, Setting s) { s.Group = group; return s; }
    static Setting Full(Setting s) { s.FullOnly = true; return s; }
    static Setting Hot(Setting s, string hotkey) { s.Hotkey = hotkey; return s; }

    public const string Master = "Master", Graphics = "Graphics", World = "World", Lighting = "Lighting",
                        Fps = "120 FPS", Hotkeys = "Hotkeys", Advanced = "Advanced";
    public static readonly string[] Tabs = { Graphics, World, Lighting, Fps, Hotkeys, Advanced };

    public static List<Setting> All() {
        var l = new List<Setting>();
        // ---------- master switch (shown above the tabs) ----------
        l.Add(B(Master, "Mod", "Enable", "Mod Enabled", false, "1",
            "Turns the whole mod on or off. Off: the game runs exactly as it shipped."));

        // ---------- Graphics ----------
        l.Add(In("Game Fixes", B(Graphics, "Fixes", "StaleTransforms", "Steady Holograms", true, "1",
            "Stops holographic screens from breaking apart while the camera moves (a glitch of the game itself). Costs almost nothing.")));
        l.Add(In("Game Start", B(Graphics, "Startup", "SkipLogos", "Skip the Logos", false, "1",
            "Starts the game without its two company logos.")));
        l.Add(In("Game Start", B(Graphics, "Startup", "SkipMovie", "Skip the Opening Movie", false, "1",
            "Starts the game without its opening movie.")));
        l.Add(In("Game Start", B(Graphics, "Startup", "FastLoading", "Fast Loading at Start", false, "1",
            "Loads the game's start as fast as your disk allows, without its loading screen.")));

        // ---------- 120 FPS ----------
        l.Add(Hot(B(Fps, "FrameGen", "Enable", "120 FPS", true, "1",
            "Shows a real in-between frame for every game tick: 120 frames a second while the game keeps its own speed. Needs a display running at 100 Hz or more."), "FrameGen"));

        // ---------- Hotkeys ----------
        const string Capture = "Capture", Dev = "Developer";
        l.Add(In(Capture, Full(H("FrameTrace", "Frame Trace (Diagnostics)", "F11",
            "Saves a detailed record of one frame to the Disgaea5-OEM-Plus\\traces folder."))));
        l.Add(In(Capture, Full(H("FrameBurst", "Frame Burst (Diagnostics)", "None",
            "Saves the game's next frames, one after another, to the Disgaea5-OEM-Plus\\burst folder: for faults that only show in motion."))));
        l.Add(In("120 FPS", H("FrameGen", "120 FPS On/Off", "F9",
            "Switches 120 FPS off and on again while playing, to compare.")));
        l.Add(In(Dev, Full(When(H("DeveloperOverlay", "Developer Overlay", "Home",
            "Shows or hides the developer overlay in game. Requires Developer Overlay in the Advanced tab."),
            "Debug.DeveloperOverlay", "1"))));

        // ---------- Advanced ----------
        const string DG = "Diagnostics", DV = "Developer";
        l.Add(In(DG, C(Advanced, "Debug", "LogLevel", "Log Detail", true, "info",
            new[] { "error", "warn", "info", "debug" },
            new[] { "Errors Only", "Warnings and Errors", "Normal", "Detailed (Troubleshooting)" },
            "How much the mod writes to its log in the Disgaea5-OEM-Plus folder.")));
        l.Add(In(DG, B(Advanced, "Debug", "Profiler", "Graphics Card Time per Pass", true, "0",
            "Measures the graphics card's time pass by pass and writes a table to the log every ten seconds. Costs a little while on.")));
        l.Add(In(DG, B(Advanced, "Debug", "HitchLog", "Log Long Frames", true, "0",
            "Writes a line to the log for every frame that takes much longer than it should, saying where the time went.")));
        l.Add(In(DV, B(Advanced, "Debug", "DeveloperOverlay", "Developer Overlay", true, "0",
            "Allows the developer overlay in game: frame timing, draw counts, traces. Not needed for playing.")));
        l.Add(In(DV, B(Advanced, "Debug", "DumpShaders", "Save the Game's Shaders", false, "0",
            "Saves every shader the game uses to the Disgaea5-OEM-Plus\\shaders folder, for modding work.")));
        l.Add(In(DV, When(B(Advanced, "Debug", "DisassembleShaders", "Readable Shader Listings", true, "1",
            "Also saves a readable listing next to each saved shader. Requires Save the Game's Shaders."),
            "Debug.DumpShaders", "1")));
        l.Add(In(DV, N(Advanced, "Debug", "AutoTraceFrame", "Automatic Frame Trace (Frame Number)", false, "0", 0, 1000000, 600, 0,
            "Saves a frame trace on its own when the game reaches this frame. 0 is off.")));
        l.Add(In(DV, N(Advanced, "Debug", "TraceFrames", "Frames per Frame Trace", true, "2", 1, 8, 1, 0,
            "How many consecutive frames one frame trace records.")));
        l.Add(In(DV, B(Advanced, "Debug", "TraceCameraSearch", "Camera Search in Frame Traces", true, "0",
            "Frame traces also search the game's memory for its camera. The game freezes for about 45 seconds each time.")));
        l.Add(In(DV, B(Advanced, "Debug", "RenderTargetLog", "Log the Game's Render Targets", true, "0",
            "Writes every render target the game creates to rendertargets.tsv in the Disgaea5-OEM-Plus folder.")));
        return l;
    }

    // Built-in presets: only the keys they list change.
    public static Dictionary<string, Dictionary<string, string>> Presets(List<Setting> all) {
        var p = new Dictionary<string, Dictionary<string, string>>();
        var rec = new Dictionary<string, string>();
        foreach (var s in all) rec[s.Id] = s.Recommended;
        p["Recommended"] = rec;
        return p;
    }
}

// Hotkey names, the same as the mod's (src\core\hotkey.cpp) and uni2mod's: F1..F24, A..Z, 0..9, Num0..Num9 and the keys
// in the table, optionally after Ctrl+ / Alt+ / Shift+; "None" = no key.
static class HotkeyNames {
    static readonly Dictionary<int, string> extra = new Dictionary<int, string> {
        { 0x6A, "NumMultiply" }, { 0x6B, "NumPlus" }, { 0x6D, "NumMinus" }, { 0x6E, "NumDecimal" }, { 0x6F, "NumDivide" },
        { 0x2D, "Insert" }, { 0x24, "Home" }, { 0x23, "End" }, { 0x21, "PageUp" }, { 0x22, "PageDown" },
        { 0x26, "Up" }, { 0x28, "Down" }, { 0x25, "Left" }, { 0x27, "Right" }, { 0x13, "Pause" }, { 0x91, "ScrollLock" },
        { 0x09, "Tab" }, { 0x20, "Space" }, { 0x0D, "Enter" },
        { 0xBA, "Semicolon" }, { 0xBB, "Equals" }, { 0xBC, "Comma" }, { 0xBD, "Minus" }, { 0xBE, "Period" }, { 0xBF, "Slash" },
        { 0xC0, "Backtick" }, { 0xDB, "LeftBracket" }, { 0xDC, "Backslash" }, { 0xDD, "RightBracket" }, { 0xDE, "Quote" } };
    public static string Key(int vk) {
        if (vk >= 0x70 && vk <= 0x87) return "F" + (vk - 0x6F);
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return ((char)vk).ToString();
        if (vk >= 0x60 && vk <= 0x69) return "Num" + (vk - 0x60);
        string n; return extra.TryGetValue(vk, out n) ? n : null;
    }
    public static string Format(int vk, int mods) {
        return ((mods & 1) != 0 ? "Ctrl+" : "") + ((mods & 2) != 0 ? "Alt+" : "") + ((mods & 4) != 0 ? "Shift+" : "") + Key(vk);
    }
    // The canonical form of a hotkey text ("ctrl + f7" -> "Ctrl+F7"), or null when the mod could not read it.
    public static string Normalize(string s) {
        s = (s ?? "").Trim();
        if (s.Length == 0 || string.Equals(s, "None", System.StringComparison.OrdinalIgnoreCase)) return "None";
        var parts = s.Split('+'); int mods = 0;
        for (int i = 0; i < parts.Length - 1; i++) {
            string m = parts[i].Trim().ToLowerInvariant();
            if (m == "ctrl" || m == "control") mods |= 1; else if (m == "alt") mods |= 2; else if (m == "shift") mods |= 4; else return null;
        }
        string key = parts[parts.Length - 1].Trim();
        for (int vk = 1; vk < 256; vk++) { string n = Key(vk); if (n != null && string.Equals(n, key, System.StringComparison.OrdinalIgnoreCase)) return Format(vk, mods); }
        return null;
    }
}

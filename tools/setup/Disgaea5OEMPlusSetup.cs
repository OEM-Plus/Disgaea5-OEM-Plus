// Disgaea5-OEM-Plus setup: the front end a release ships with (tools\release\package.ps1 puts it in the zip next to
// mod\dxgi.dll). It finds the game (the folder it was extracted into, else through Steam), installs or updates the
// mod, lets the player choose 60 or 120 FPS and what the game's start skips (the logos with the loading screen, and
// the opening movie: [Startup] SkipLogos + FastLoading, and SkipMovie), switches the mod off and on again (Disable /
// Enable: [Mod] Enable in the settings; switched off, the mod's dxgi.dll only passes the game's calls on, so the game
// runs as it does without the mod) and uninstalls. The game's own files are never touched: the mod is dxgi.dll,
// Disgaea5-OEM-Plus.ini and the Disgaea5-OEM-Plus folder (its log) in the game folder.
//   Disgaea5-OEM-Plus-Setup.exe [--game <folder>] [--snapshot <png>] [--refresh <Hz>]
//   Disgaea5-OEM-Plus-Setup.exe [--game <folder>] (--install [--fps 60|120] [--replace] | --fps 60|120 | --uninstall [--keep-settings])
//   Disgaea5-OEM-Plus-Setup.exe [--game <folder>] (--disable | --enable)      (also after --install or --fps)
//   Disgaea5-OEM-Plus-Setup.exe [--game <folder>] [--skip-logos 0|1] [--skip-movie 0|1]      (also with the above)
// With an action it works without a window and returns 0 done, 1 failed, 2 the game is running from that folder,
// 3 another dxgi.dll is there (--replace sets it aside), 4 no game folder or no mod files next to the setup.
// --snapshot draws the window to a PNG and exits without showing it; --refresh pretends the main display runs at that
// rate. Both are for checking the layout.
// Built with the C# compiler that ships with Windows (C# 5, .NET Framework 4), like tools\config: tools\setup\build.bat.
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;
using Microsoft.Win32;

static class Native {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    static extern int GetPrivateProfileString(string section, string key, string def, StringBuilder ret, int size, string file);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool WritePrivateProfileString(string section, string key, string value, string file);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool QueryFullProcessImageName(IntPtr h, int flags, StringBuilder name, ref int size);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct DEVMODE {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
        public short dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
        public int dmFields, dmPositionX, dmPositionY, dmDisplayOrientation, dmDisplayFixedOutput;
        public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
        public int dmICMMethod, dmICMIntent, dmMediaType, dmDitherType, dmReserved1, dmReserved2, dmPanningWidth, dmPanningHeight;
    }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern bool EnumDisplaySettings(string device, int mode, ref DEVMODE dm);

    public static string ReadIni(string file, string section, string key, string def) {
        var sb = new StringBuilder(256);
        GetPrivateProfileString(section, key, def, sb, sb.Capacity, file);
        return sb.ToString().Trim();
    }
    public static void WriteIni(string file, string section, string key, string value) {
        if (!WritePrivateProfileString(section, key, value, file)) {
            int e = Marshal.GetLastWin32Error();
            if (e == 5) throw new UnauthorizedAccessException("Access to " + file + " was denied.");
            throw new IOException("Could not write " + file + " (error " + e + ").");
        }
    }
    // The full path of a running program, asking for no more than its name (no reading of its memory).
    public static string ProcessPath(int pid) {
        IntPtr h = OpenProcess(0x1000, false, pid);   // PROCESS_QUERY_LIMITED_INFORMATION
        if (h == IntPtr.Zero) return null;
        try {
            var sb = new StringBuilder(1024); int n = sb.Capacity;
            return QueryFullProcessImageName(h, 0, sb, ref n) ? sb.ToString(0, n) : null;
        } finally { CloseHandle(h); }
    }
    // The refresh rate of a display in Hz (0 = unknown).
    public static int Refresh(string device) {
        var dm = new DEVMODE(); dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
        return EnumDisplaySettings(device, -1, ref dm) ? dm.dmDisplayFrequency : 0;   // ENUM_CURRENT_SETTINGS
    }
}

static class Displays {
    public const int Min120 = 119;   // whole Hz as Windows reports it: 119 is 119.88 Hz, the least the mod makes 120 FPS on
    public static int Primary() {
        if (Program.FakeRefresh > 0) return Program.FakeRefresh;
        try { return Native.Refresh(Screen.PrimaryScreen.DeviceName); } catch { return 0; }
    }
    public static int Best() {
        if (Program.FakeRefresh > 0) return Program.FakeRefresh;
        int best = 0;
        try { foreach (var s in Screen.AllScreens) best = Math.Max(best, Native.Refresh(s.DeviceName)); } catch { }
        return best;
    }
}

static class GameFolder {
    public const string Exe = "disgaea5.exe", Process = "disgaea5";
    public const uint SteamBuild = 0x5C4E7571;   // disgaea5.exe of the Steam version the mod was made for (2019-01-28)

    public static bool IsGame(string d) {
        try { return !string.IsNullOrEmpty(d) && File.Exists(Path.Combine(d, Exe)); } catch { return false; }
    }

    // The game's folder: the one this setup was extracted into (its own folder or one of the three above it), else
    // through Steam: its uninstall entry, then every Steam library's manifest of app 803600.
    public static string Find() {
        try {
            var d = new DirectoryInfo(AppDomain.CurrentDomain.BaseDirectory);
            for (int i = 0; i < 4 && d != null; i++, d = d.Parent) if (IsGame(d.FullName)) return Clean(d.FullName);
        } catch { }
        foreach (var key in new[] { @"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Steam App 803600",
                                    @"HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\Steam App 803600" }) {
            string d = Reg(key, "InstallLocation");
            if (IsGame(d)) return Clean(d);
        }
        foreach (var lib in SteamLibraries()) {
            string apps = Path.Combine(lib, "steamapps"), dir = "Disgaea 5 Complete";
            try {
                string acf = Path.Combine(apps, "appmanifest_803600.acf");
                if (File.Exists(acf)) {
                    var m = Regex.Match(File.ReadAllText(acf), "\"installdir\"\\s+\"([^\"]+)\"");
                    if (m.Success) dir = m.Groups[1].Value;
                }
            } catch { }
            string g = Path.Combine(apps, "common", dir);
            if (IsGame(g)) return Clean(g);
        }
        return null;
    }
    static string Reg(string key, string name) { try { return Registry.GetValue(key, name, null) as string; } catch { return null; } }
    static List<string> SteamLibraries() {
        var libs = new List<string>();
        foreach (var root in new[] { Reg(@"HKEY_CURRENT_USER\Software\Valve\Steam", "SteamPath"),
                                     Reg(@"HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Valve\Steam", "InstallPath"),
                                     Reg(@"HKEY_LOCAL_MACHINE\SOFTWARE\Valve\Steam", "InstallPath") }) {
            if (string.IsNullOrEmpty(root)) continue;
            Add(libs, root);
            try {
                string vdf = Path.Combine(root, "steamapps", "libraryfolders.vdf");
                if (!File.Exists(vdf)) continue;
                string text = File.ReadAllText(vdf);
                foreach (Match m in Regex.Matches(text, "\"path\"\\s+\"([^\"]+)\"")) Add(libs, m.Groups[1].Value.Replace("\\\\", "\\"));
                foreach (Match m in Regex.Matches(text, "\"\\d+\"\\s+\"([A-Za-z]:[^\"]+)\"")) Add(libs, m.Groups[1].Value.Replace("\\\\", "\\"));   // (the older file)
            } catch { }
        }
        return libs;
    }
    static void Add(List<string> l, string p) {
        try {
            p = Clean(p);
            if (!l.Any(x => string.Equals(x, p, StringComparison.OrdinalIgnoreCase))) l.Add(p);
        } catch { }
    }
    public static string Clean(string p) { return Path.GetFullPath(p.Replace('/', '\\')).TrimEnd('\\'); }

    // The build stamp of the folder's disgaea5.exe (0 = unreadable).
    public static uint Stamp(string d) {
        try {
            using (var f = File.OpenRead(Path.Combine(d, Exe))) using (var r = new BinaryReader(f)) {
                f.Position = 0x3c; int pe = r.ReadInt32();
                f.Position = pe; if (r.ReadUInt32() != 0x00004550) return 0;   // "PE\0\0"
                f.Position = pe + 8; return r.ReadUInt32();
            }
        } catch { return 0; }
    }

    // Whether the game runs from this folder (a game started from another copy does not count; one whose path
    // cannot be read does).
    public static bool Running(string d) {
        if (string.IsNullOrEmpty(d)) return false;
        string mine;
        try { mine = Clean(d); } catch { return false; }
        Process[] ps;
        try { ps = System.Diagnostics.Process.GetProcessesByName(Process); } catch { return false; }
        foreach (var p in ps) {
            string path = Native.ProcessPath(p.Id);
            if (path == null) return true;
            if (string.Equals(Path.GetDirectoryName(path), mine, StringComparison.OrdinalIgnoreCase)) return true;
        }
        return false;
    }
}

class ForeignDllException : Exception { }

static class Mod {
    public const string ProductName = "Disgaea5-OEM-Plus", Dll = "dxgi.dll", Ini = "Disgaea5-OEM-Plus.ini",
                        Data = "Disgaea5-OEM-Plus", Profiles = "Disgaea5-OEM-Plus_profiles",
                        Aside = "dxgi.dll.before-Disgaea5-OEM-Plus";
    // Up to 0.1.0 the mod was named Disgaea5-Reforged. A dxgi.dll of that name is this mod (an update, not another
    // mod's file). What it left in the game folder is read and written under its old name for as long as only that
    // one exists; an install gives it the new names (TakeOver; the mod does the same at its start), and an uninstall
    // removes both.
    public const string OldProductName = "Disgaea5-Reforged", OldIni = OldProductName + ".ini", OldData = OldProductName,
                        OldProfiles = OldProductName + "_profiles", OldAside = "dxgi.dll.before-" + OldProductName;

    static string IniPath(string game) { return Current(game, Ini, OldIni); }
    public static string AsidePath(string game) { return Current(game, Aside, OldAside); }
    static string Current(string game, string now, string old) {
        string a = Path.Combine(game, now), b = Path.Combine(game, old);
        return !File.Exists(a) && File.Exists(b) ? b : a;
    }
    static void TakeOver(string game) {
        Rename(game, OldIni, Ini); Rename(game, OldData, Data); Rename(game, OldProfiles, Profiles); Rename(game, OldAside, Aside);
        try { File.Delete(Path.Combine(Path.Combine(game, Data), OldProductName + ".log")); } catch { }   // (the mod writes a new log)
    }
    static void Rename(string game, string old, string now) {
        string a = Path.Combine(game, old), b = Path.Combine(game, now);
        try {
            if (File.Exists(b) || Directory.Exists(b)) return;
            if (File.Exists(a)) File.Move(a, b); else if (Directory.Exists(a)) Directory.Move(a, b);
        } catch { }   // (in use: the mod tries again at its start)
    }

    // The settings file a player gets (when the game folder has none): 60 or 120 FPS, F9 to switch, and none of the
    // developer keys the mod's own default file binds.
    const string PlayerIni =
        "; Disgaea 5 OEM+ settings\n" +
        "\n" +
        "[Mod]\n" +
        "; 0 = off (from the next launch)\n" +
        "Enable=1\n" +
        "\n" +
        "[FrameGen]\n" +
        "; 1 = 120 FPS, 0 = 60 FPS\n" +
        "Enable=1\n" +
        "\n" +
        "[Startup]\n" +
        "; 1 = skipped at the game's start, 0 = shown\n" +
        "; The company logos\n" +
        "SkipLogos=1\n" +
        "; The loading screen\n" +
        "FastLoading=1\n" +
        "; The opening movie\n" +
        "SkipMovie=1\n" +
        "\n" +
        "[Hotkeys]\n" +
        "; F1-F24, A-Z, 0-9, Num0-Num9, Home, End, Insert, PageUp..., optionally with Ctrl+, Alt+ or Shift+. None = no key.\n" +
        "; Switch between 60 and 120 FPS\n" +
        "FrameGen=F9\n" +
        "; Developer tools\n" +
        "FrameTrace=None\n" +
        "DeveloperOverlay=None\n" +
        "FrameGenDump=None\n" +
        "FrameBurst=None\n" +
        "EngineFixes=None\n";

    public static string Payload { get { return Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "mod", Dll); } }
    public static bool HavePayload { get { return File.Exists(Payload); } }

    public static bool IsOurs(string dll) {
        try { string p = FileVersionInfo.GetVersionInfo(dll).ProductName; return p == ProductName || p == OldProductName; } catch { return false; }
    }
    public static string Version(string dll) {
        try { var v = FileVersionInfo.GetVersionInfo(dll).ProductVersion; return string.IsNullOrEmpty(v) ? "?" : v; } catch { return "?"; }
    }
    public static string Hash(string file) {
        using (var s = SHA256.Create()) using (var f = File.OpenRead(file)) return BitConverter.ToString(s.ComputeHash(f)).Replace("-", "");
    }

    // None: no dxgi.dll. Ours: this mod, the same file as this download's (or there is none to compare with).
    // OursOther: this mod, another build. Foreign: a dxgi.dll of something else.
    public enum State { None, Ours, OursOther, Foreign }
    public static State Check(string game) {
        string dll = Path.Combine(game, Dll);
        if (!File.Exists(dll)) return State.None;
        if (!IsOurs(dll)) return State.Foreign;
        try { return !HavePayload || Hash(dll) == Hash(Payload) ? State.Ours : State.OursOther; } catch { return State.Ours; }
    }
    public static bool Installed(State s) { return s == State.Ours || s == State.OursOther; }

    // The frame rate the settings ask for (the mod's own default, 120, when there is no settings file).
    public static bool Fps120(string game) { return On(game, "FrameGen", "Enable"); }
    // Whether the mod is switched on ([Mod] Enable; on when there is no settings file).
    public static bool Enabled(string game) { return On(game, "Mod", "Enable"); }
    // What the game's start skips (the mod's own defaults: everything). The logos and the loading screen are one
    // choice to a player and two keys to the mod: skipped only when both are.
    public static bool SkipIntro(string game) { return On(game, "Startup", "SkipLogos") && On(game, "Startup", "FastLoading"); }
    public static bool SkipMovie(string game) { return On(game, "Startup", "SkipMovie"); }
    static bool On(string game, string section, string key) {
        string ini = IniPath(game);
        if (!File.Exists(ini)) return true;
        string v = Native.ReadIni(ini, section, key, "1").ToLowerInvariant();
        return !(v == "0" || v == "false" || v == "off" || v == "no");
    }
    // Switched off, the mod stays installed and does nothing from the game's next start on.
    public static void SetEnabled(string game, bool on) {
        string ini = IniPath(game);
        if (!File.Exists(ini)) File.WriteAllText(ini, PlayerIni.Replace("\n", "\r\n"), Encoding.ASCII);
        Native.WriteIni(ini, "Mod", "Enable", on ? "1" : "0");
    }

    public static void Install(string game, bool fps120, bool? skipIntro, bool? skipMovie, bool setAsideForeign) {
        string dll = Path.Combine(game, Dll), aside = Path.Combine(game, Aside), fresh = dll + ".new";
        if (File.Exists(dll) && !IsOurs(dll)) {
            if (!setAsideForeign) throw new ForeignDllException();
            string there = Path.GetFileName(AsidePath(game));
            if (File.Exists(AsidePath(game))) throw new IOException(there + " already exists in the game folder. Move it out and try again.");
            File.Move(dll, aside);
        }
        File.Copy(Payload, fresh, true);
        if (Hash(fresh) != Hash(Payload)) {
            File.Delete(fresh);
            throw new IOException("The copied dxgi.dll didn't match the original. Nothing was changed.");
        }
        if (File.Exists(dll)) File.Delete(dll);
        File.Move(fresh, dll);
        TakeOver(game);
        WriteSettings(game, fps120, skipIntro, skipMovie, true);
    }

    // A value that is null is left as the settings file has it.
    public static void WriteSettings(string game, bool? fps120, bool? skipIntro, bool? skipMovie, bool switchModOn) {
        string ini = IniPath(game);
        if (!File.Exists(ini)) File.WriteAllText(ini, PlayerIni.Replace("\n", "\r\n"), Encoding.ASCII);
        if (fps120.HasValue) Native.WriteIni(ini, "FrameGen", "Enable", fps120.Value ? "1" : "0");
        if (skipIntro.HasValue) {
            Native.WriteIni(ini, "Startup", "SkipLogos", skipIntro.Value ? "1" : "0");
            Native.WriteIni(ini, "Startup", "FastLoading", skipIntro.Value ? "1" : "0");
        }
        if (skipMovie.HasValue) Native.WriteIni(ini, "Startup", "SkipMovie", skipMovie.Value ? "1" : "0");
        if (switchModOn) Native.WriteIni(ini, "Mod", "Enable", "1");
    }

    public static void Uninstall(string game, bool settingsToo) {
        string dll = Path.Combine(game, Dll), aside = AsidePath(game);
        if (File.Exists(dll) && IsOurs(dll)) File.Delete(dll);
        if (File.Exists(aside) && !File.Exists(dll)) File.Move(aside, dll);
        if (!settingsToo) return;
        foreach (string name in new[] { Ini, OldIni }) {
            string ini = Path.Combine(game, name);
            if (File.Exists(ini)) File.Delete(ini);
        }
        // (a setup extracted into a folder of the log folder's own name is running from it: that folder stays)
        string me = GameFolder.Clean(AppDomain.CurrentDomain.BaseDirectory) + "\\";
        foreach (string name in new[] { Data, OldData }) {
            string data = Path.Combine(game, name);
            if (Directory.Exists(data) && !me.StartsWith(data + "\\", StringComparison.OrdinalIgnoreCase)) Directory.Delete(data, true);
        }
        foreach (string name in new[] { Profiles, OldProfiles }) {
            string prof = Path.Combine(game, name);
            if (Directory.Exists(prof)) Directory.Delete(prof, true);
        }
    }
}

static class Program {
    public const string AppName = "Disgaea 5 OEM+ Setup";
    public static int FakeRefresh;

    [STAThread]
    static int Main(string[] args) {
        string game = null, shot = null, fps = null;
        bool install = false, uninstall = false, replace = false, keep = false;
        bool? modOn = null, intro = null, movie = null;
        bool bad = false;
        for (int i = 0; i < args.Length; i++) {
            string a = args[i];
            if (a == "--game" && i + 1 < args.Length) game = args[++i];
            else if (a == "--snapshot" && i + 1 < args.Length) shot = args[++i];
            else if (a == "--refresh" && i + 1 < args.Length) int.TryParse(args[++i], out FakeRefresh);
            else if (a == "--fps" && i + 1 < args.Length) fps = args[++i];
            else if (a == "--install") install = true;
            else if (a == "--uninstall") uninstall = true;
            else if (a == "--replace") replace = true;
            else if (a == "--keep-settings") keep = true;
            else if (a == "--enable") modOn = true;
            else if (a == "--disable") modOn = false;
            else if (a == "--skip-logos" && i + 1 < args.Length) { string v = args[++i]; intro = v == "1"; bad |= v != "0" && v != "1"; }
            else if (a == "--skip-movie" && i + 1 < args.Length) { string v = args[++i]; movie = v == "1"; bad |= v != "0" && v != "1"; }
        }
        if (bad) return 1;
        if (game != null) { try { game = GameFolder.Clean(game); } catch { } }
        else game = GameFolder.Find();
        if (install || uninstall || fps != null || modOn.HasValue || intro.HasValue || movie.HasValue)
            return Headless(game, install, uninstall, fps, replace, keep, modOn, intro, movie);

        try { Native.SetProcessDPIAware(); } catch { }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        var form = new MainForm(game);
        if (shot != null) { form.Snapshot(shot); return 0; }
        Application.Run(form);
        return 0;
    }

    static int Headless(string game, bool install, bool uninstall, string fps, bool replace, bool keep, bool? modOn,
                        bool? intro, bool? movie) {
        if (fps != null && fps != "60" && fps != "120") return 1;
        if (!GameFolder.IsGame(game)) return 4;
        try {
            if (install) {
                if (!Mod.HavePayload) return 4;
                if (GameFolder.Running(game)) return 2;
                Mod.Install(game, fps == null ? Mod.Fps120(game) : fps == "120", intro, movie, replace);
            } else if (uninstall) {
                if (GameFolder.Running(game)) return 2;
                Mod.Uninstall(game, !keep);
                return 0;
            } else if (fps != null || intro.HasValue || movie.HasValue) {
                Mod.WriteSettings(game, fps == null ? (bool?)null : fps == "120", intro, movie, false);
            }
            if (modOn.HasValue) {
                if (!Mod.Installed(Mod.Check(game))) return 1;
                Mod.SetEnabled(game, modOn.Value);
            }
            return 0;
        } catch (ForeignDllException) { return 3; }
        catch (Exception) { return 1; }
    }
}

class MainForm : Form {
    string game;
    readonly float k;   // DPI scale
    TextBox folderBox;
    Label folderNote, displayNote, status, versionLabel;
    RadioButton r60, r120;
    CheckBox cIntro, cMovie;
    Button primary, toggle, remove;
    readonly Timer timer = new Timer { Interval = 1500 };
    bool running, savedFps120, savedIntro, savedMovie, enabled;
    Mod.State state;
    static readonly Color Good = Color.FromArgb(30, 130, 60), Warn = Color.FromArgb(190, 110, 0), Bad = Color.Firebrick;

    int S(int px) { return (int)Math.Round(px * k); }

    public MainForm(string gameDir) {
        game = gameDir;
        using (var g = CreateGraphics()) k = g.DpiX / 96f;
        Text = Program.AppName;
        Font = new Font("Segoe UI", 9f);
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        AutoSize = true;
        AutoSizeMode = AutoSizeMode.GrowAndShrink;
        Build();
        Reload(true);
        timer.Tick += delegate { if (GameFolder.Running(game) != running) Reload(false); };
        timer.Start();
    }

    // ---------- layout ----------
    void Build() {
        int W = S(500), CW = W - S(24);   // the window's text width; inside a group
        SuspendLayout();
        var root = new TableLayoutPanel { AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, ColumnCount = 1,
                                          Padding = new Padding(S(16), S(12), S(16), S(10)) };
        root.Controls.Add(new Label { Text = "Disgaea 5 OEM+", AutoSize = true, Font = new Font("Segoe UI", 15f, FontStyle.Bold),
                                      Margin = new Padding(0, 0, 0, S(2)) });
        root.Controls.Add(Wrap("Fixes the base game's frame pacing and graphical glitches, and its opening movie playing black on some PCs. " +
                               "Adds a 120 FPS mode.", W, SystemColors.GrayText));

        var gt = Group(root, "Game Folder", W);
        var row = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Margin = new Padding(0) };
        folderBox = new TextBox { ReadOnly = true, Width = CW - S(96), Margin = new Padding(0, S(3), S(6), 0), BackColor = SystemColors.Window };
        row.Controls.Add(folderBox);
        row.Controls.Add(Btn("Browse...", delegate { Browse(); }));
        gt.Controls.Add(row);
        folderNote = Wrap("", CW, SystemColors.GrayText);
        gt.Controls.Add(folderNote);

        var ft = Group(root, "Frame Rate", W);
        r60 = Radio("60 FPS");
        r120 = Radio("120 FPS");
        ft.Controls.Add(r60);
        ft.Controls.Add(r120);
        ft.Controls.Add(Indent(Wrap("Needs a 120 Hz display or higher.", CW - S(18), SystemColors.GrayText)));
        displayNote = Wrap("", CW, SystemColors.GrayText);
        displayNote.Margin = new Padding(0, S(8), 0, 0);
        ft.Controls.Add(displayNote);
        ft.Controls.Add(Wrap("Press F9 in game to swap between 60 FPS and 120 FPS.", CW, SystemColors.GrayText));
        r60.CheckedChanged += delegate { UpdateButtons(); };
        r120.CheckedChanged += delegate { UpdateButtons(); };

        var st = Group(root, "Game Start", W);
        cIntro = Check("Skip the logos and loading screen");
        cMovie = Check("Skip the opening movie");
        st.Controls.Add(cIntro);
        st.Controls.Add(cMovie);
        cIntro.CheckedChanged += delegate { UpdateButtons(); };
        cMovie.CheckedChanged += delegate { UpdateButtons(); };

        status = Wrap("", W, SystemColors.ControlText);
        status.Margin = new Padding(0, S(12), 0, S(8));
        status.MinimumSize = new Size(0, S(34));
        root.Controls.Add(status);

        var bar = new TableLayoutPanel { AutoSize = true, ColumnCount = 2, Margin = new Padding(0), MinimumSize = new Size(W, 0) };
        bar.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        bar.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        versionLabel = new Label { AutoSize = true, ForeColor = SystemColors.GrayText, Anchor = AnchorStyles.Left, Margin = new Padding(0, S(6), 0, 0) };
        var buttons = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Margin = new Padding(0), Anchor = AnchorStyles.Right };
        primary = Btn("Install", delegate { Primary(); });
        primary.Font = new Font(Font, FontStyle.Bold);
        toggle = Btn("Disable", delegate { Toggle(); });
        remove = Btn("Uninstall", delegate { Remove(); });
        buttons.Controls.Add(primary);
        buttons.Controls.Add(toggle);
        buttons.Controls.Add(remove);
        buttons.Controls.Add(Btn("Close", delegate { Close(); }));
        bar.Controls.Add(versionLabel, 0, 0);
        bar.Controls.Add(buttons, 1, 0);
        root.Controls.Add(bar);

        Controls.Add(root);
        AcceptButton = primary;
        ResumeLayout(true);
    }

    TableLayoutPanel Group(TableLayoutPanel root, string text, int w) {
        var g = new GroupBox { Text = text, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, MinimumSize = new Size(w, 0),
                               Padding = new Padding(S(10), S(6), S(10), S(8)), Margin = new Padding(0, S(12), 0, 0) };
        var t = new TableLayoutPanel { AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, ColumnCount = 1, Dock = DockStyle.Fill, Margin = new Padding(0) };
        g.Controls.Add(t);
        root.Controls.Add(g);
        return t;
    }
    Label Wrap(string text, int w, Color color) {
        return new Label { Text = text, AutoSize = true, MaximumSize = new Size(w, 0), ForeColor = color, Margin = new Padding(0, S(3), 0, 0) };
    }
    Label Indent(Label l) { l.Margin = new Padding(S(18), 0, 0, S(4)); return l; }
    RadioButton Radio(string text) {
        return new RadioButton { Text = text, AutoSize = true, Font = new Font(Font, FontStyle.Bold), Margin = new Padding(0, S(6), 0, 0) };
    }
    CheckBox Check(string text) {
        return new CheckBox { Text = text, AutoSize = true, Margin = new Padding(0, S(6), 0, 0) };
    }
    Button Btn(string text, EventHandler click) {
        var b = new Button { Text = text, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, MinimumSize = new Size(S(84), 0),
                             Padding = new Padding(S(6), S(2), S(6), S(2)), Margin = new Padding(S(4), S(2), 0, S(2)) };
        b.Click += click;
        return b;
    }

    // ---------- state ----------
    void Reload(bool pick) {
        bool found = GameFolder.IsGame(game);
        running = found && GameFolder.Running(game);
        folderBox.Text = game ?? "";
        if (!found) {
            Note(folderNote, game == null ? "Game not found. Click Browse to select disgaea5.exe."
                                          : "No disgaea5.exe in this folder. Click Browse to select it.", Bad);
        } else if (GameFolder.Stamp(game) == GameFolder.SteamBuild) {
            Note(folderNote, "Supported version (Steam).", Good);
        } else {
            Note(folderNote, "Unsupported game version. The glitch fixes need the Steam version, and 120 FPS may not work.", Warn);
        }
        state = found ? Mod.Check(game) : Mod.State.None;
        savedFps120 = found && Mod.Installed(state) && Mod.Fps120(game);
        enabled = !(found && Mod.Installed(state)) || Mod.Enabled(game);
        savedIntro = !found || Mod.SkipIntro(game);
        savedMovie = !found || Mod.SkipMovie(game);

        int main = Displays.Primary(), best = Displays.Best();
        if (main <= 0) Note(displayNote, "", SystemColors.GrayText);
        else if (main >= Displays.Min120) Note(displayNote, "Main display: " + main + " Hz", Good);
        else Note(displayNote, "Main display: " + main + " Hz. Raise its refresh rate in Windows to use 120 FPS.", Warn);
        if (pick) {
            bool want120 = Mod.Installed(state) ? savedFps120 : (best >= Displays.Min120 || best <= 0);
            r120.Checked = want120;
            r60.Checked = !want120;
            cIntro.Checked = savedIntro;
            cMovie.Checked = savedMovie;
        }
        versionLabel.Text = Mod.HavePayload ? "Version " + Mod.Version(Mod.Payload) : "";
        UpdateButtons();
    }

    void UpdateButtons() {
        bool found = GameFolder.IsGame(game), want120 = r120.Checked;
        string fpsNow = savedFps120 ? "120 FPS" : "60 FPS", fpsWant = want120 ? "120 FPS" : "60 FPS";
        string closeFirst = " Close the game first.";
        string msg;
        primary.Text = "Install";
        primary.Enabled = false;
        remove.Enabled = found && Mod.Installed(state) && !running;
        toggle.Text = enabled ? "Disable" : "Enable";
        toggle.Enabled = found && Mod.Installed(state);
        r60.Enabled = r120.Enabled = cIntro.Enabled = cMovie.Enabled = enabled;   // (the mod's: nothing to choose while it is off)
        bool startChanged = cIntro.Checked != savedIntro || cMovie.Checked != savedMovie;
        bool changed = want120 != savedFps120 || startChanged;
        string save = startChanged ? " Click Save to apply." : " Click Save to switch to " + fpsWant + ".";
        if (!found) {
            msg = "Select the game folder.";
        } else if (state == Mod.State.Ours) {
            primary.Text = "Save";
            primary.Enabled = enabled && changed;
            msg = !enabled ? Disabled
                           : "Installed (" + fpsNow + ")." + (primary.Enabled ? save : running ? " Close the game to uninstall." : "");
        } else if (!Mod.HavePayload) {
            msg = "mod\\dxgi.dll is missing. Extract the whole zip and run the setup from there.";
            if (state == Mod.State.OursOther) {
                primary.Text = "Save";
                primary.Enabled = enabled && changed;
            }
        } else if (state == Mod.State.OursOther) {
            primary.Text = "Update";
            primary.Enabled = !running;
            string have = Mod.Version(Path.Combine(game, Mod.Dll)), mine = Mod.Version(Mod.Payload);
            msg = (have == mine ? "A different build is installed. Click Update to replace it."
                                : "Version " + have + " is installed. Click Update to install version " + mine + ".") + (running ? closeFirst : "");
        } else if (state == Mod.State.Foreign) {
            primary.Enabled = !running;
            msg = "Another dxgi.dll is in the game folder (ReShade or another mod). Installing sets it aside; uninstalling restores it." +
                  (running ? closeFirst : "");
        } else {
            primary.Enabled = !running;
            msg = "Not installed." + (running ? closeFirst : "");
        }
        status.ForeColor = SystemColors.ControlText;
        status.Text = msg;
    }

    const string Disabled = "Disabled. The game runs without the mod.";
    void Note(Label l, string text, Color c) { l.Text = text; l.ForeColor = c; l.Visible = text.Length > 0; }
    void Say(string text, Color c) { status.Text = text; status.ForeColor = c; }

    // ---------- actions ----------
    void Browse() {
        using (var d = new OpenFileDialog { Title = "Select disgaea5.exe", Filter = "Disgaea 5|disgaea5.exe", CheckFileExists = true }) {
            if (GameFolder.IsGame(game)) d.InitialDirectory = game;
            if (d.ShowDialog(this) != DialogResult.OK) return;
            game = GameFolder.Clean(Path.GetDirectoryName(d.FileName));
            Reload(true);
        }
    }

    void Primary() {
        bool want120 = r120.Checked;
        string fps = want120 ? "120 FPS" : "60 FPS";
        // (a start choice the player did not touch is not written: a settings file edited by hand keeps its values)
        bool? intro = cIntro.Checked != savedIntro ? cIntro.Checked : (bool?)null;
        bool? movie = cMovie.Checked != savedMovie ? cMovie.Checked : (bool?)null;
        try {
            if (Mod.Installed(state) && (state == Mod.State.Ours || !Mod.HavePayload)) {   // only the settings
                Mod.WriteSettings(game, want120, intro, movie, false);
                Reload(false);
                Say("Saved (" + fps + ").", Good);
                return;
            }
            if (GameFolder.Running(game)) { Reload(false); return; }
            bool aside = false;
            if (state == Mod.State.Foreign) {
                string text = "Another dxgi.dll is in the game folder, likely from ReShade or another mod.\n\nIt will be renamed to " + Mod.Aside +
                              " and restored when you uninstall. Using both together hasn't been tested.\n\nContinue?";
                if (MessageBox.Show(this, text, Program.AppName, MessageBoxButtons.OKCancel, MessageBoxIcon.Warning) != DialogResult.OK) return;
                aside = true;
            }
            bool update = state == Mod.State.OursOther;
            Mod.Install(game, want120, intro, movie, aside);
            Reload(false);
            Say((update ? "Updated" : "Installed") + " (" + fps + "). Launch the game from Steam.", Good);
        } catch (UnauthorizedAccessException) {
            AskElevated();
        } catch (Exception ex) {
            MessageBox.Show(this, ex.Message, Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            Reload(false);
        }
    }

    // Disable / Enable: the mod stays installed; only its switch in the settings changes.
    void Toggle() {
        bool on = !enabled;
        try {
            Mod.SetEnabled(game, on);
            Reload(true);
            string next = running ? " Restart the game to apply." : "";
            Say((on ? "Enabled (" + (savedFps120 ? "120 FPS" : "60 FPS") + ")." : Disabled) + next, Good);
        } catch (UnauthorizedAccessException) {
            AskElevated();
        } catch (Exception ex) {
            MessageBox.Show(this, ex.Message, Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            Reload(false);
        }
    }

    void Remove() {
        if (GameFolder.Running(game)) { Reload(false); return; }
        bool putBack = File.Exists(Mod.AsidePath(game));
        string text = "Uninstall Disgaea 5 OEM+?\n\nThis removes dxgi.dll, " + Mod.Ini + " and the " + Mod.Data + " folder from the game folder." +
                      (putBack ? "\n\nThe previous dxgi.dll will be restored." : "");
        if (MessageBox.Show(this, text, Program.AppName, MessageBoxButtons.OKCancel, MessageBoxIcon.Question) != DialogResult.OK) return;
        try {
            Mod.Uninstall(game, true);
            Reload(true);
            Say("Uninstalled.", Good);
        } catch (UnauthorizedAccessException) {
            AskElevated();
        } catch (Exception ex) {
            MessageBox.Show(this, ex.Message, Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            Reload(false);
        }
    }

    void AskElevated() {
        if (MessageBox.Show(this, "Windows blocked changes to the game folder. Restart the setup as administrator?",
                            Program.AppName, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
        try {
            Process.Start(new ProcessStartInfo(Application.ExecutablePath, "--game \"" + game + "\"") { Verb = "runas", UseShellExecute = true });
            Close();
        } catch (Win32Exception) { }   // (the administrator prompt was declined)
    }

    // ---------- layout checks ----------
    // The window drawn to a PNG without ever being shown (no window appears, no focus is taken from a game being played):
    // every control gets its window, the form lays itself out, and it prints itself into a bitmap.
    public void Snapshot(string png) {
        timer.Stop();
        MakeHandles(this);
        PerformLayout();
        using (var bmp = new Bitmap(Width, Height)) {
            DrawToBitmap(bmp, new Rectangle(0, 0, Width, Height));
            bmp.Save(png);
        }
        Dispose();
    }
    static void MakeHandles(Control c) {
        var h = c.Handle;
        foreach (Control x in c.Controls) MakeHandles(x);
    }
}

// Disgaea5-Reforged setup: the front end a release ships with (tools\release\package.ps1 puts it in the zip next to
// mod\dxgi.dll). It finds the game through Steam, installs or updates the mod, lets the player choose 60 or 120 FPS
// and uninstalls. The game's own files are never touched: the mod is dxgi.dll, Disgaea5-Reforged.ini and the
// Disgaea5-Reforged folder (its log) in the game folder.
//   Disgaea5-Reforged-Setup.exe [--game <folder>] [--snapshot <png>] [--refresh <Hz>]
//   Disgaea5-Reforged-Setup.exe [--game <folder>] (--install [--fps 60|120] [--replace] | --fps 60|120 | --uninstall [--keep-settings])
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

    // The game's folder through Steam: its uninstall entry, then every Steam library's manifest of app 803600.
    public static string Find() {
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
    public const string ProductName = "Disgaea5-Reforged", Dll = "dxgi.dll", Ini = "Disgaea5-Reforged.ini",
                        Data = "Disgaea5-Reforged", Profiles = "Disgaea5-Reforged_profiles",
                        Aside = "dxgi.dll.before-Disgaea5-Reforged";

    // The settings file a player gets (when the game folder has none): 60 or 120 FPS, F9 to switch, and none of the
    // developer keys the mod's own default file binds.
    const string PlayerIni =
        "; Disgaea5-Reforged settings, written by Disgaea5-Reforged-Setup.exe. Run the setup again to switch between 60\n" +
        "; and 120 FPS, or edit this file by hand: the mod reads changes while the game runs.\n" +
        "\n" +
        "[Mod]\n" +
        "; 0 = the game runs unmodified from its next start\n" +
        "Enable=1\n" +
        "\n" +
        "[FrameGen]\n" +
        "; 1 = 120 FPS: a real in-between frame for every game tick (needs a display at 100 Hz or more; the game keeps its\n" +
        "; own speed). 0 = the game's own 60 FPS.\n" +
        "Enable=1\n" +
        "\n" +
        "[Hotkeys]\n" +
        "; Key names: F1-F24, A-Z, 0-9, Num0-Num9, Home, End, Insert, PageUp, ... with optional Ctrl+ / Alt+ / Shift+; None = no key\n" +
        "; Switches between 60 and 120 FPS while playing\n" +
        "FrameGen=F9\n" +
        "; Developer tools: no key\n" +
        "FrameTrace=None\n" +
        "DeveloperOverlay=None\n" +
        "FrameGenDump=None\n" +
        "FrameBurst=None\n" +
        "EngineFixes=None\n";

    public static string Payload { get { return Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "mod", Dll); } }
    public static bool HavePayload { get { return File.Exists(Payload); } }

    public static bool IsOurs(string dll) {
        try { return FileVersionInfo.GetVersionInfo(dll).ProductName == ProductName; } catch { return false; }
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
    public static bool Fps120(string game) {
        string ini = Path.Combine(game, Ini);
        if (!File.Exists(ini)) return true;
        string v = Native.ReadIni(ini, "FrameGen", "Enable", "1").ToLowerInvariant();
        return !(v == "0" || v == "false" || v == "off" || v == "no");
    }

    public static void Install(string game, bool fps120, bool setAsideForeign) {
        string dll = Path.Combine(game, Dll), aside = Path.Combine(game, Aside), fresh = dll + ".new";
        if (File.Exists(dll) && !IsOurs(dll)) {
            if (!setAsideForeign) throw new ForeignDllException();
            if (File.Exists(aside)) throw new IOException("The game folder already holds " + Aside + " from an earlier install; move it or the other dxgi.dll away first.");
            File.Move(dll, aside);
        }
        File.Copy(Payload, fresh, true);
        if (Hash(fresh) != Hash(Payload)) {
            File.Delete(fresh);
            throw new IOException("The copy of dxgi.dll in the game folder did not come out the same as the one in this download. Nothing was changed.");
        }
        if (File.Exists(dll)) File.Delete(dll);
        File.Move(fresh, dll);
        WriteSettings(game, fps120, true);
    }

    public static void WriteSettings(string game, bool fps120, bool switchModOn) {
        string ini = Path.Combine(game, Ini);
        if (!File.Exists(ini)) File.WriteAllText(ini, PlayerIni.Replace("\n", "\r\n"), Encoding.ASCII);
        Native.WriteIni(ini, "FrameGen", "Enable", fps120 ? "1" : "0");
        if (switchModOn) Native.WriteIni(ini, "Mod", "Enable", "1");
    }

    public static void Uninstall(string game, bool settingsToo) {
        string dll = Path.Combine(game, Dll), aside = Path.Combine(game, Aside);
        if (File.Exists(dll) && IsOurs(dll)) File.Delete(dll);
        if (File.Exists(aside) && !File.Exists(dll)) File.Move(aside, dll);
        if (!settingsToo) return;
        string ini = Path.Combine(game, Ini), data = Path.Combine(game, Data), prof = Path.Combine(game, Profiles);
        if (File.Exists(ini)) File.Delete(ini);
        if (Directory.Exists(data)) Directory.Delete(data, true);
        if (Directory.Exists(prof)) Directory.Delete(prof, true);
    }
}

static class Program {
    public const string AppName = "Disgaea 5 Reforged Setup";
    public static int FakeRefresh;

    [STAThread]
    static int Main(string[] args) {
        string game = null, shot = null, fps = null;
        bool install = false, uninstall = false, replace = false, keep = false;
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
        }
        if (game != null) { try { game = GameFolder.Clean(game); } catch { } }
        else game = GameFolder.Find();
        if (install || uninstall || fps != null) return Headless(game, install, uninstall, fps, replace, keep);

        try { Native.SetProcessDPIAware(); } catch { }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        var form = new MainForm(game);
        if (shot != null) { form.Snapshot(shot); return 0; }
        Application.Run(form);
        return 0;
    }

    static int Headless(string game, bool install, bool uninstall, string fps, bool replace, bool keep) {
        if (fps != null && fps != "60" && fps != "120") return 1;
        if (!GameFolder.IsGame(game)) return 4;
        try {
            if (install) {
                if (!Mod.HavePayload) return 4;
                if (GameFolder.Running(game)) return 2;
                Mod.Install(game, fps == null ? Mod.Fps120(game) : fps == "120", replace);
            } else if (uninstall) {
                if (GameFolder.Running(game)) return 2;
                Mod.Uninstall(game, !keep);
            } else {
                Mod.WriteSettings(game, fps == "120", false);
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
    Button primary, remove;
    readonly Timer timer = new Timer { Interval = 1500 };
    bool running, savedFps120;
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
        root.Controls.Add(new Label { Text = "Disgaea 5 Reforged", AutoSize = true, Font = new Font("Segoe UI", 15f, FontStyle.Bold),
                                      Margin = new Padding(0, 0, 0, S(2)) });
        root.Controls.Add(Wrap("Fixes the game's own flicker while the camera moves (holographic screens cutting apart, glasses " +
                               "changing colour, floors and railings flickering) and adds an optional 120 FPS mode.", W, SystemColors.GrayText));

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
        ft.Controls.Add(Indent(Wrap("The game's own frame rate, with the flicker fixes and steadier frame pacing.", CW - S(18), SystemColors.GrayText)));
        ft.Controls.Add(r120);
        ft.Controls.Add(Indent(Wrap("Twice the frames: a real in-between frame is rendered for every game tick, while the game keeps " +
                                    "its own speed. Needs a display running at 100 Hz or more.", CW - S(18), SystemColors.GrayText)));
        displayNote = Wrap("", CW, SystemColors.GrayText);
        displayNote.Margin = new Padding(0, S(8), 0, 0);
        ft.Controls.Add(displayNote);
        ft.Controls.Add(Wrap("While playing, F9 switches between the two.", CW, SystemColors.GrayText));
        r60.CheckedChanged += delegate { UpdateButtons(); };
        r120.CheckedChanged += delegate { UpdateButtons(); };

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
        remove = Btn("Uninstall", delegate { Remove(); });
        buttons.Controls.Add(primary);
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
            Note(folderNote, game == null ? "Disgaea 5 Complete was not found through Steam. Press Browse and choose disgaea5.exe in the game folder."
                                          : "There is no disgaea5.exe in this folder. Press Browse and choose it in the game folder.", Bad);
        } else if (GameFolder.Stamp(game) == GameFolder.SteamBuild) {
            Note(folderNote, "Disgaea 5 Complete, Steam version: supported.", Good);
        } else {
            Note(folderNote, "This disgaea5.exe is not the Steam version the mod was made for (2019-01-28). The mod will run, but it " +
                             "leaves the game's code alone: no flicker fixes, and 120 FPS may not work.", Warn);
        }
        state = found ? Mod.Check(game) : Mod.State.None;
        savedFps120 = found && Mod.Installed(state) && Mod.Fps120(game);

        int main = Displays.Primary(), best = Displays.Best();
        if (main <= 0) Note(displayNote, "", SystemColors.GrayText);
        else if (main >= 100) Note(displayNote, "Your main display runs at " + main + " Hz.", Good);
        else Note(displayNote, "Your main display runs at " + main + " Hz. 120 FPS needs 100 Hz or more" +
                               (best >= 100 ? ": another of your displays runs at " + best + " Hz." : ": raise the display's refresh rate in Windows first, or choose 60 FPS."), Warn);
        if (pick) {
            bool want120 = Mod.Installed(state) ? savedFps120 : (best >= 100 || best <= 0);
            r120.Checked = want120;
            r60.Checked = !want120;
        }
        versionLabel.Text = Mod.HavePayload ? "Version " + Mod.Version(Mod.Payload) : "";
        UpdateButtons();
    }

    void UpdateButtons() {
        bool found = GameFolder.IsGame(game), want120 = r120.Checked;
        string fpsNow = savedFps120 ? "120 FPS" : "60 FPS", fpsWant = want120 ? "120 FPS" : "60 FPS";
        string closeFirst = "Close the game to install, update or uninstall the mod.";
        string msg;
        primary.Text = "Install";
        primary.Enabled = false;
        remove.Enabled = found && Mod.Installed(state) && !running;
        if (!found) {
            msg = "Choose the game folder first.";
        } else if (state == Mod.State.Ours) {
            primary.Text = "Save";
            primary.Enabled = want120 != savedFps120;
            msg = "Installed and up to date, set to " + fpsNow + "." +
                  (primary.Enabled ? " Press Save to switch to " + fpsWant + (running ? ": it takes effect in game within a second." : ".")
                                   : running ? " The game is running: a change of frame rate takes effect within a second of saving." : "");
        } else if (!Mod.HavePayload) {
            msg = "The mod's files are missing next to this program (mod\\dxgi.dll). Extract the whole download first, then run the setup from there.";
            if (state == Mod.State.OursOther) {
                primary.Text = "Save";
                primary.Enabled = want120 != savedFps120;
            }
        } else if (state == Mod.State.OursOther) {
            primary.Text = "Update";
            primary.Enabled = !running;
            string have = Mod.Version(Path.Combine(game, Mod.Dll)), mine = Mod.Version(Mod.Payload);
            msg = (have == mine ? "Another build of version " + have + " is installed" : "Version " + have + " is installed; this download has version " + mine) +
                  ". Press Update to install this one." + (running ? " " + closeFirst : "");
        } else if (state == Mod.State.Foreign) {
            primary.Enabled = !running;
            msg = "The game folder has a dxgi.dll from something else (often ReShade or another mod). Install sets it aside and puts it back " +
                  "if you uninstall." + (running ? " " + closeFirst : "");
        } else {
            primary.Enabled = !running;
            msg = running ? "Not installed. " + closeFirst : "Not installed. Choose the frame rate and press Install.";
        }
        status.ForeColor = SystemColors.ControlText;
        status.Text = msg;
    }

    void Note(Label l, string text, Color c) { l.Text = text; l.ForeColor = c; l.Visible = text.Length > 0; }
    void Say(string text, Color c) { status.Text = text; status.ForeColor = c; }

    // ---------- actions ----------
    void Browse() {
        using (var d = new OpenFileDialog { Title = "Choose disgaea5.exe in the game folder", Filter = "Disgaea 5|disgaea5.exe", CheckFileExists = true }) {
            if (GameFolder.IsGame(game)) d.InitialDirectory = game;
            if (d.ShowDialog(this) != DialogResult.OK) return;
            game = GameFolder.Clean(Path.GetDirectoryName(d.FileName));
            Reload(true);
        }
    }

    void Primary() {
        bool want120 = r120.Checked;
        string fps = want120 ? "120 FPS" : "60 FPS";
        try {
            if (Mod.Installed(state) && (state == Mod.State.Ours || !Mod.HavePayload)) {   // only the frame rate
                Mod.WriteSettings(game, want120, false);
                Reload(false);
                Say("Saved: " + fps + (running ? ". It takes effect in game within a second." : ". Start the game from Steam as usual."), Good);
                return;
            }
            if (GameFolder.Running(game)) { Reload(false); return; }
            bool aside = false;
            if (state == Mod.State.Foreign) {
                string text = "The game folder already has a dxgi.dll from something else, often ReShade or another mod:\n\n" +
                              Path.Combine(game, Mod.Dll) + "\n\nThis mod needs that name. The other file is renamed to " + Mod.Aside +
                              " and put back if you uninstall. Running the two together has not been tested.\n\nSet it aside and install?";
                if (MessageBox.Show(this, text, Program.AppName, MessageBoxButtons.OKCancel, MessageBoxIcon.Warning) != DialogResult.OK) return;
                aside = true;
            }
            bool update = state == Mod.State.OursOther;
            Mod.Install(game, want120, aside);
            Reload(false);
            Say((update ? "Updated" : "Installed") + ", set to " + fps + ". Start the game from Steam as usual.", Good);
        } catch (UnauthorizedAccessException) {
            AskElevated();
        } catch (Exception ex) {
            MessageBox.Show(this, "That did not work:\n\n" + ex.Message, Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            Reload(false);
        }
    }

    void Remove() {
        if (GameFolder.Running(game)) { Reload(false); return; }
        bool putBack = File.Exists(Path.Combine(game, Mod.Aside));
        string text = "Remove Disgaea 5 Reforged from this game folder?\n\n" + game + "\n\nThis deletes dxgi.dll, " + Mod.Ini + " and the " + Mod.Data +
                      " folder (the mod's log). The game's own files were never changed." +
                      (putBack ? "\n\nThe dxgi.dll that was there before is put back." : "");
        if (MessageBox.Show(this, text, Program.AppName, MessageBoxButtons.OKCancel, MessageBoxIcon.Question) != DialogResult.OK) return;
        try {
            Mod.Uninstall(game, true);
            Reload(true);
            Say("Uninstalled. The game runs as it shipped.", Good);
        } catch (UnauthorizedAccessException) {
            AskElevated();
        } catch (Exception ex) {
            MessageBox.Show(this, "That did not work:\n\n" + ex.Message, Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            Reload(false);
        }
    }

    void AskElevated() {
        if (MessageBox.Show(this, "Windows did not allow changes in the game folder. Start the setup again as administrator?",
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

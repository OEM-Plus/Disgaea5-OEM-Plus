// Disgaea5-OEM-Plus settings app, next to disgaea5.exe: edits Disgaea5-OEM-Plus.ini with
// descriptions, editable hotkeys and named profiles. Copied from NieR:Automata's NieR-Reforged (8e9b89f) without its
// outfits; that one was a port of uni2mod's settings app (tools\config there).
// Two builds of this source (tools\config\build.bat): Disgaea5-OEM-Plus_config.exe shows everything;
// Disgaea5-OEM-Plus_config_simple.exe (compiled with SIMPLE) hides the Advanced tab and the settings marked FullOnly
// (it still loads, restores and saves them).
// Writes only the keys that changed, in place (comments and everything else in the file stay as they are). The mod
// re-reads its live settings while the game runs, so those changes show in game within a second.
// Every tab scrolls: the mouse wheel scrolls the page under the pointer whatever has the keyboard focus (and never
// changes a value by accident), Page Up / Page Down and Ctrl+Home / Ctrl+End scroll it from the keyboard.
//   Disgaea5-OEM-Plus_config[_simple].exe [--ini <path>] [--snapshot <png> <tab index> [--size <w>x<h>] [--wheel <notches>]]
//   (snapshot: render the window to a PNG and exit; --size = the window's size in pixels, --wheel = turn the mouse wheel
//   that many notches over the page first, negative = down - both for checking the layout and the scrolling)
// Built with the C# compiler that ships with Windows (C# 5); needs only .NET Framework 4.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Windows.Forms;

static class Ini {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    static extern int GetPrivateProfileString(string section, string key, string def, StringBuilder ret, int size, string file);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool WritePrivateProfileString(string section, string key, string value, string file);
    public static string Read(string file, string section, string key, string def) {
        var sb = new StringBuilder(256);
        GetPrivateProfileString(section, key, def, sb, sb.Capacity, file);
        return sb.ToString().Trim();
    }
    public static bool Has(string file, string section, string key) { return Read(file, section, key, "\u0001") != "\u0001"; }
    public static void Write(string file, string section, string key, string value) {
        if (!WritePrivateProfileString(section, key, value, file))
            throw new IOException("Could not write " + file + " (error " + Marshal.GetLastWin32Error() + ")");
    }
}

static class Program {
#if SIMPLE
    public static readonly bool Simple = true;
#else
    public static readonly bool Simple = false;
#endif
    public const string AppName = "Disgaea5-OEM-Plus Settings", IniName = "Disgaea5-OEM-Plus.ini";
    public static readonly string[] GameProcesses = { "disgaea5" };
    public static Size ShotSize = Size.Empty;   // snapshot checks only: the window's size, and wheel notches to turn first
    public static int ShotWheel;
    [DllImport("user32.dll")] static extern bool SetProcessDPIAware();
    [STAThread]
    static void Main(string[] args) {
        try { SetProcessDPIAware(); } catch { }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        string ini = null, shot = null; int shotTab = 0;
        for (int i = 0; i < args.Length; i++) {
            if (args[i] == "--ini" && i + 1 < args.Length) ini = args[++i];
            else if (args[i] == "--snapshot" && i + 2 < args.Length) { shot = args[++i]; shotTab = int.Parse(args[++i]); }
            else if (args[i] == "--size" && i + 1 < args.Length) { var p = args[++i].Split('x'); ShotSize = new Size(int.Parse(p[0]), int.Parse(p[1])); }
            else if (args[i] == "--wheel" && i + 1 < args.Length) ShotWheel = int.Parse(args[++i]);
        }
        if (ini == null) ini = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, IniName);
        if (!File.Exists(ini)) {
            if (shot != null) return;
            MessageBox.Show(IniName + " was not found next to this program.\n\nPut this program in the game folder (next to disgaea5.exe) and start the game once with the mod installed, or choose the file now.",
                            AppName, MessageBoxButtons.OK, MessageBoxIcon.Information);
            using (var d = new OpenFileDialog { Filter = IniName + "|" + IniName + "|Settings files (*.ini)|*.ini", Title = "Find " + IniName }) {
                if (d.ShowDialog() != DialogResult.OK) return;
                ini = d.FileName;
            }
        }
        Application.Run(new MainForm(Path.GetFullPath(ini), shot, shotTab));
    }
}

class MainForm : Form {
    readonly string ini, gameDir, profDir, shot; readonly int shotTab;   // gameDir: the folder Disgaea5-OEM-Plus.ini is in
    readonly List<Setting> all = Catalog.All();
    readonly Dictionary<string, Setting> byId = new Dictionary<string, Setting>();
    readonly Dictionary<string, string> saved = new Dictionary<string, string>();   // what Disgaea5-OEM-Plus.ini holds
    readonly Dictionary<string, Dictionary<string, string>> presets;
    readonly ToolTip tip = new ToolTip { AutoPopDelay = 20000, InitialDelay = 300 };
    readonly float k;                     // DPI scale
    readonly string title = Program.Simple ? Program.AppName : Program.AppName + " (All Options)";
    Label hotkeyWarn;                      // two actions on the same key
    bool loading, gameRunning;
    TabControl tabs; ComboBox profiles; Label status; CheckBox autoApply; Button applyBtn;
    readonly Timer timer = new Timer { Interval = 2000 };
    static readonly Color LiveColor = Color.FromArgb(30, 130, 60), RestartColor = Color.FromArgb(190, 110, 0);
    const string LiveTag = "Applies in Game", RestartTag = "Needs Restart";


    int S(int px) { return (int)Math.Round(px * k); }

    // ---------- scrolling ----------
    // The page shown now: the scrolling panel of the selected tab (its first child is the list of settings).
    Panel CurrentPage() {
        var pg = tabs != null ? tabs.SelectedTab : null;
        return pg != null && pg.Controls.Count > 0 ? pg.Controls[0] as Panel : null;
    }
    // Moves the page by dy pixels (down = positive); false when it has nothing to scroll.
    bool ScrollPage(Panel page, int dy) {
        if (page == null || !page.VerticalScroll.Visible) return false;
        var at = page.AutoScrollPosition;                        // (reads as negative offsets, is set with positive ones)
        page.AutoScrollPosition = new Point(-at.X, Math.Max(0, -at.Y + dy));
        return true;
    }
    // The mouse wheel, from the application's message filter: over the page it scrolls the page - and is used up either
    // way, so it never turns a list, a number box or a slider that happens to have the focus. Elsewhere, and while a
    // list is dropped down or another window of the app is in front, it is left to Windows.
    public bool Wheel(Point screen, int delta) {
        if (shot == null && Form.ActiveForm != this) return false;
        var page = CurrentPage(); if (page == null) return false;
        if (!page.RectangleToScreen(page.ClientRectangle).Contains(screen)) return false;
        if (profiles != null && profiles.DroppedDown) return false;
        foreach (var s in all) { var cb = s.Ctl as ComboBox; if (cb != null && cb.DroppedDown) return false; }
        int lines = SystemInformation.MouseWheelScrollLines; if (lines <= 0 || lines > 20) lines = 3;
        ScrollPage(page, -delta * lines * S(32) / 120);
        return true;
    }
    protected override bool ProcessCmdKey(ref Message msg, Keys keyData) {
        var page = CurrentPage(); var cb = ActiveControl as ComboBox;
        if (page != null && !(cb != null && cb.DroppedDown)) {
            int step = Math.Max(S(64), page.ClientSize.Height - S(48));
            if (keyData == Keys.PageDown) { if (ScrollPage(page, step)) return true; }
            else if (keyData == Keys.PageUp) { if (ScrollPage(page, -step)) return true; }
            else if (keyData == (Keys.Control | Keys.Home)) { if (ScrollPage(page, -1000000)) return true; }
            else if (keyData == (Keys.Control | Keys.End)) { if (ScrollPage(page, 1000000)) return true; }
        }
        return base.ProcessCmdKey(ref msg, keyData);
    }
    sealed class WheelFilter : IMessageFilter {
        readonly MainForm form;
        public WheelFilter(MainForm f) { form = f; }
        public bool PreFilterMessage(ref Message m) {
            if (m.Msg != 0x020A) return false;                       // WM_MOUSEWHEEL: wParam high word = the turn, lParam = screen x, y
            long l = m.LParam.ToInt64(), w = m.WParam.ToInt64();
            return form.Wheel(new Point((short)(l & 0xFFFF), (short)((l >> 16) & 0xFFFF)), (short)((w >> 16) & 0xFFFF));
        }
    }
    [DllImport("user32.dll")] static extern bool PostMessage(IntPtr hWnd, int msg, IntPtr wParam, IntPtr lParam);

    public MainForm(string iniPath, string shotPath, int shotTabIndex) {
        ini = iniPath; shot = shotPath; shotTab = shotTabIndex;
        gameDir = Path.GetDirectoryName(ini);
        profDir = Path.Combine(gameDir, "Disgaea5-OEM-Plus_profiles");
        using (var g = CreateGraphics()) k = g.DpiX / 96f;
        foreach (var s in all) byId[s.Id] = s;
        presets = Catalog.Presets(all);
        Text = title;
        Font = new Font("Segoe UI", 9f);
        StartPosition = FormStartPosition.CenterScreen;
        var wa = Screen.PrimaryScreen.WorkingArea;
        Size = new Size(Math.Min(S(940), wa.Width), Math.Min(S(760), wa.Height));
        MinimumSize = new Size(S(640), S(480));
        if (shot != null && !Program.ShotSize.IsEmpty) Size = Program.ShotSize;
        BuildUi();
        LoadFromIni();
        RefreshProfiles(null);
        UpdateState();
        timer.Tick += delegate { CheckGame(); };
        timer.Start(); CheckGame();
        FormClosing += OnClosing;
        var wheel = new WheelFilter(this);
        Application.AddMessageFilter(wheel);
        FormClosed += delegate { Application.RemoveMessageFilter(wheel); };
        if (shot != null) Shown += delegate {
            if (tabs.TabCount > 0) tabs.SelectedIndex = Math.Min(shotTab, tabs.TabCount - 1);
            Application.DoEvents();
            if (Program.ShotWheel != 0) {                            // the wheel, through the same message path as a real one
                var page = CurrentPage();
                if (page != null) {
                    var c = page.PointToScreen(new Point(page.ClientSize.Width / 2, page.ClientSize.Height / 2));
                    PostMessage(Handle, 0x020A, (IntPtr)((120 * Program.ShotWheel) << 16), (IntPtr)(((c.Y & 0xFFFF) << 16) | (c.X & 0xFFFF)));
                    Application.DoEvents();
                }
            }
            using (var bmp = new Bitmap(Width, Height)) { DrawToBitmap(bmp, new Rectangle(0, 0, Width, Height)); bmp.Save(shot); }
            Close();
        };
    }

    // ---------- layout ----------
    bool ShownInApp(Setting s) { return !(Program.Simple && (s.FullOnly || s.Tab == Catalog.Advanced)); }

    void BuildUi() {
        SuspendLayout();
        var top = new FlowLayoutPanel { Dock = DockStyle.Top, AutoSize = true, Padding = new Padding(S(8), S(8), S(8), S(2)), WrapContents = true };   // (a narrow window: the profile buttons go to a second line)
        var master = byId["Mod.Enable"];
        var mc = new CheckBox { Text = master.Label, AutoSize = true, Font = new Font(Font, FontStyle.Bold), Margin = new Padding(0, S(6), S(4), 0) };
        mc.CheckedChanged += Changed; master.Ctl = mc; tip.SetToolTip(mc, master.Desc);
        var mtag = new Label { Text = RestartTag, AutoSize = true, ForeColor = RestartColor, Margin = new Padding(0, S(7), S(24), 0) };
        tip.SetToolTip(mtag, "Takes effect the next time the game starts.");
        top.Controls.Add(mc); top.Controls.Add(mtag);
        top.Controls.Add(new Label { Text = "Profile:", AutoSize = true, Margin = new Padding(0, S(7), S(4), 0) });
        profiles = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = S(260) };
        top.Controls.Add(profiles);
        var load = Btn("Load", delegate { LoadProfile(); }); tip.SetToolTip(load, "Put the profile's settings into the window (press Apply to save them to " + Program.IniName + ").");
        var saveAs = Btn("Save As...", delegate { SaveProfile(); }); tip.SetToolTip(saveAs, "Save the settings shown now as a named profile.");
        var del = Btn("Delete", delegate { DeleteProfile(); });
        top.Controls.Add(load); top.Controls.Add(saveAs); top.Controls.Add(del);
        profiles.SelectedIndexChanged += delegate { del.Enabled = profiles.SelectedItem is string && !((string)profiles.SelectedItem).StartsWith("(built-in)"); };

        tabs = new TabControl { Dock = DockStyle.Fill, Padding = new Point(S(10), S(4)) };
        foreach (var name in Catalog.Tabs) {
            var page = SettingsPage(name);                       // built either way: its settings still load, restore and save
            if (all.Any(s => s.Tab == name && ShownInApp(s))) tabs.TabPages.Add(page);   // (a tab with nothing to show is left out)
        }
        Control middle = tabs;
        if (tabs.TabCount == 0) {                                // (nothing but the master switch yet)
            middle = new Label { Dock = DockStyle.Fill, TextAlign = ContentAlignment.MiddleCenter, ForeColor = SystemColors.GrayText,
                Text = "The mod's settings appear here as its features are added." };
        }

        var bottom = new TableLayoutPanel { Dock = DockStyle.Bottom, AutoSize = true, ColumnCount = 2, Padding = new Padding(S(8), S(4), S(8), S(4)) };
        bottom.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100)); bottom.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        var left = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Dock = DockStyle.Fill };
        autoApply = new CheckBox { Text = "Apply Changes Right Away", AutoSize = true, Margin = new Padding(0, S(7), S(12), 0) };
        tip.SetToolTip(autoApply, "Save every change to " + Program.IniName + " as you make it. With the game running, live settings update in game within a second.");
        autoApply.CheckedChanged += delegate { if (autoApply.Checked) Apply(); };
        left.Controls.Add(autoApply);
        left.Controls.Add(Btn("Restore Recommended", delegate { SetValues(presets["Recommended"]); }));
        left.Controls.Add(Btn("Open " + Program.IniName, delegate { try { Process.Start("notepad.exe", "\"" + ini + "\""); } catch { } }));
        var right = new FlowLayoutPanel { AutoSize = true, WrapContents = false };
        applyBtn = Btn("Apply", delegate { Apply(); });
        right.Controls.Add(applyBtn); right.Controls.Add(Btn("Close", delegate { Close(); }));
        bottom.Controls.Add(left, 0, 0); bottom.Controls.Add(right, 1, 0);

        status = new Label { Dock = DockStyle.Bottom, AutoSize = false, Height = S(26), Padding = new Padding(S(10), S(4), S(10), 0), BackColor = SystemColors.ControlLight };

        Controls.Add(middle); Controls.Add(top); Controls.Add(bottom); Controls.Add(status);
        ResumeLayout(true);
    }

    Button Btn(string text, EventHandler click) {
        var b = new Button { Text = text, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, Padding = new Padding(S(6), S(1), S(6), S(1)), Margin = new Padding(S(3)) };
        b.Click += click; return b;
    }

    TabPage SettingsPage(string tab) {
        var page = new TabPage(tab) { UseVisualStyleBackColor = true };
        // The page scrolls both ways: the list of settings is as tall as its rows and never narrower than its three
        // columns, so a window too small for it gets scroll bars instead of cut-off controls.
        var scroll = new Panel { Dock = DockStyle.Fill, AutoScroll = true, AutoScrollMargin = new Size(S(12), S(10)) };
        var list = SettingsList();
        var descs = new List<Label>();
        if (tab == Catalog.Advanced) {
            var warn = new Label { AutoSize = true, ForeColor = RestartColor, Margin = new Padding(0, 0, 0, S(2)),
                Text = "Troubleshooting and modding tools. None of these are needed for playing." };
            list.Controls.Add(warn, 0, list.RowCount); list.SetColumnSpan(warn, 3); list.RowCount++; descs.Add(warn);
        }
        if (tab == Catalog.Hotkeys) {
            var note = new Label { AutoSize = true, ForeColor = SystemColors.GrayText, Margin = new Padding(0, 0, 0, S(2)),
                Text = "To change a key, click its box and press the new key. Ctrl, Alt and Shift combinations work. Delete clears the key; Esc cancels." };
            list.Controls.Add(note, 0, list.RowCount); list.SetColumnSpan(note, 3); list.RowCount++; descs.Add(note);
            hotkeyWarn = new Label { AutoSize = true, ForeColor = Color.Firebrick, Margin = new Padding(0, S(4), 0, 0), Visible = false };
            list.Controls.Add(hotkeyWarn, 0, list.RowCount); list.SetColumnSpan(hotkeyWarn, 3); list.RowCount++; descs.Add(hotkeyWarn);
        }
        string group = null;
        foreach (var s in all.Where(x => x.Tab == tab)) {
            s.Ctl = MakeControl(s);
            if (Program.Simple && s.FullOnly) continue;          // its control exists (loads and saves), not shown
            if (s.Group != null && s.Group != group) {               // a group heading with a rule under it
                bool first = group == null && list.RowCount == 0;
                group = s.Group;
                Heading(list, group, first);
            }
            int r = list.RowCount;
            var name = new Label { Text = s.Label, AutoSize = true, Font = new Font(Font, FontStyle.Bold), Margin = new Padding(0, S(6), S(8), 0) };
            var tag = new Label { Text = s.Live ? LiveTag : RestartTag, AutoSize = true, ForeColor = s.Live ? LiveColor : RestartColor, Margin = new Padding(S(8), S(6), 0, 0) };
            tip.SetToolTip(tag, s.Live ? "Takes effect while the game is running, within a second of saving." : "Takes effect the next time the game starts.");
            list.Controls.Add(name, 0, r); list.Controls.Add(s.Ctl, 1, r); list.Controls.Add(tag, 2, r);
            var d = new Label { Text = s.Desc, AutoSize = true, ForeColor = SystemColors.GrayText, Margin = new Padding(0, S(2), 0, S(12)) };
            list.Controls.Add(d, 0, r + 1); list.SetColumnSpan(d, 3);
            list.RowCount = r + 2; descs.Add(d); s.DescLabel = d;
        }
        // (the descriptions wrap at the page's width; the width comes from the panel's outer size, so a scroll bar
        // appearing or going does not change it)
        EventHandler wrap = delegate {
            int w = Math.Max(S(790), scroll.Width - SystemInformation.VerticalScrollBarWidth - S(30));
            list.MinimumSize = new Size(w, 0);
            foreach (var d in descs) d.MaximumSize = new Size(w, 0);
        };
        scroll.Resize += wrap; wrap(null, null);
        scroll.Controls.Add(list);
        page.Controls.Add(scroll);
        return page;
    }

    // A list of settings: label, control, live-or-restart tag; headings and descriptions span the three columns.
    TableLayoutPanel SettingsList() {
        var list = new TableLayoutPanel { Location = new Point(S(12), S(10)), AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, ColumnCount = 3, GrowStyle = TableLayoutPanelGrowStyle.AddRows };
        list.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, S(300)));
        list.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, S(340)));
        list.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        return list;
    }

    // A group heading with a rule under it.
    void Heading(TableLayoutPanel list, string text, bool first) {
        var head = new Label { Text = text, AutoSize = true, Font = new Font(Font.FontFamily, Font.Size * 1.25f, FontStyle.Bold), Margin = new Padding(0, first ? 0 : S(14), 0, S(2)) };
        list.Controls.Add(head, 0, list.RowCount); list.SetColumnSpan(head, 3); list.RowCount++;
        var rule = new Label { AutoSize = false, Height = 1, BackColor = SystemColors.ControlDark, Anchor = AnchorStyles.Left | AnchorStyles.Right, Margin = new Padding(0, 0, 0, S(6)) };
        list.Controls.Add(rule, 0, list.RowCount); list.SetColumnSpan(rule, 3); list.RowCount++;
    }

    // the themed tab page's colour (a track bar can't be transparent and would otherwise sit on a grey box)
    static Color pageColor = Color.Empty;
    static Color PageColor() {
        if (!pageColor.IsEmpty) return pageColor;
        pageColor = SystemColors.Control;
        try {
            if (Application.RenderWithVisualStyles) {
                var r = new System.Windows.Forms.VisualStyles.VisualStyleRenderer(System.Windows.Forms.VisualStyles.VisualStyleElement.Tab.Body.Normal);
                using (var b = new Bitmap(64, 64)) using (var g = Graphics.FromImage(b)) { r.DrawBackground(g, new Rectangle(0, 0, 64, 64)); pageColor = b.GetPixel(32, 32); }
            }
        } catch (Exception) { }
        return pageColor;
    }

    Control MakeControl(Setting s) {
        Control c;
        switch (s.Kind) {
            case Kind.Bool: { var cb = new CheckBox { Text = "On", AutoSize = true, Margin = new Padding(0, S(5), 0, 0) }; cb.CheckedChanged += Changed; c = cb; break; }
            case Kind.Hotkey: {
                var h = new HotkeyBox { Width = S(200), Margin = new Padding(0, S(3), 0, 0) }; h.ValueChanged += Changed; c = h; break; }
            case Kind.Number: {
                var n = new NumericUpDown { Minimum = s.Min, Maximum = s.Max, Increment = s.Step, DecimalPlaces = s.Decimals, Width = S(120), Margin = new Padding(0, S(3), 0, 0), TextAlign = HorizontalAlignment.Right };
                n.ValueChanged += Changed; c = n; break; }
            case Kind.Slider: {                                   // a track bar and its value as a percentage
                var p = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Margin = new Padding(0) };
                var tb = new TrackBar { Minimum = (int)s.Min, Maximum = (int)s.Max, TickFrequency = (int)s.Step, SmallChange = 5, LargeChange = (int)s.Step, Width = S(260), Margin = new Padding(0), BackColor = PageColor() };
                var pct = new Label { AutoSize = true, Text = tb.Value + "%", Margin = new Padding(S(4), S(8), 0, 0) };
                tb.ValueChanged += delegate { pct.Text = tb.Value + "%"; };
                tb.ValueChanged += Changed;
                tip.SetToolTip(tb, s.Desc);
                p.Controls.Add(tb); p.Controls.Add(pct); p.Tag = tb; c = p; break; }
            default: {
                var cb = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = S(330), Margin = new Padding(0, S(3), 0, 0) };
                cb.Items.AddRange(s.Labels); cb.Tag = new List<string>(s.Values); cb.SelectedIndexChanged += Changed; c = cb; break; }
        }
        tip.SetToolTip(c, s.Desc);
        return c;
    }

    // ---------- values ----------
    static bool SameValue(string a, string b) {
        decimal x, y;
        if (decimal.TryParse(a, NumberStyles.Float, CultureInfo.InvariantCulture, out x) && decimal.TryParse(b, NumberStyles.Float, CultureInfo.InvariantCulture, out y)) return x == y;
        return string.Equals(a.Trim(), b.Trim(), StringComparison.OrdinalIgnoreCase);
    }

    string Get(Setting s) {
        switch (s.Kind) {
            case Kind.Bool: return ((CheckBox)s.Ctl).Checked ? "1" : "0";
            case Kind.Hotkey: return ((HotkeyBox)s.Ctl).Value;
            case Kind.Number: {
                var n = (NumericUpDown)s.Ctl;
                return n.Value.ToString(s.Decimals > 0 ? "0." + new string('0', s.Decimals) : "0", CultureInfo.InvariantCulture); }
            case Kind.Slider: return ((TrackBar)s.Ctl.Tag).Value.ToString(CultureInfo.InvariantCulture);
            default: {
                var cb = (ComboBox)s.Ctl; var vals = (List<string>)cb.Tag;
                return cb.SelectedIndex >= 0 ? vals[cb.SelectedIndex] : s.Recommended; }
        }
    }

    void Set(Setting s, string v) {
        switch (s.Kind) {
            case Kind.Bool: { int i; ((CheckBox)s.Ctl).Checked = !(int.TryParse(v, out i) && i == 0) && v != ""; break; }
            case Kind.Hotkey: ((HotkeyBox)s.Ctl).Value = HotkeyNames.Normalize(v) ?? v; break;   // unreadable text stays (the mod keeps its default)
            case Kind.Number: {
                var n = (NumericUpDown)s.Ctl; decimal d;
                if (!decimal.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out d))
                    decimal.TryParse(s.Missing, NumberStyles.Float, CultureInfo.InvariantCulture, out d);   // (unreadable: what the mod uses)
                n.Value = Math.Max(n.Minimum, Math.Min(n.Maximum, d)); break; }
            case Kind.Slider: {
                var tb = (TrackBar)s.Ctl.Tag; decimal d;
                if (!decimal.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out d)) decimal.TryParse(s.Missing, NumberStyles.Float, CultureInfo.InvariantCulture, out d);
                tb.Value = (int)Math.Max(tb.Minimum, Math.Min(tb.Maximum, Math.Round(d))); break; }
            default: {
                var cb = (ComboBox)s.Ctl; var vals = (List<string>)cb.Tag;
                int idx = vals.FindIndex(x => SameValue(x, v));
                if (idx < 0 && s.Fallback != null) idx = vals.IndexOf(s.Fallback);
                if (idx < 0) {                                       // a value from the file that the list doesn't have
                    vals.Add(v); cb.Items.Add("Custom: " + v); idx = vals.Count - 1;
                }
                cb.SelectedIndex = idx; break; }
        }
    }

    string ReadIni(Setting s) { return Ini.Read(ini, s.Section, s.Key, s.Missing); }
    void WriteTo(string file, Setting s, string v) { Ini.Write(file, s.Section, s.Key, v); }

    void LoadFromIni() {
        loading = true;
        foreach (var s in all) { string v = ReadIni(s); Set(s, v); saved[s.Id] = Get(s); }
        loading = false;
    }

    void SetValues(Dictionary<string, string> vals) {
        loading = true;
        foreach (var kv in vals) { Setting s; if (byId.TryGetValue(kv.Key, out s)) Set(s, kv.Value); }
        loading = false;
        Changed(null, null);
    }

    List<Setting> Dirty() { return all.Where(s => !SameValue(Get(s), saved[s.Id])).ToList(); }

    void Changed(object sender, EventArgs e) {
        if (loading) return;
        if (autoApply != null && autoApply.Checked) Apply(); else UpdateState();
    }

    void Apply() {
        var d = Dirty();
        try { foreach (var s in d) { string v = Get(s); WriteTo(ini, s, v); saved[s.Id] = v; } }
        catch (Exception ex) { MessageBox.Show(this, ex.Message, Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Warning); }
        int n = d.Count;
        UpdateState(n == 0 ? null : (n == 1 ? "1 change saved" : n + " changes saved") + (gameRunning && d.Any(s => !s.Live) ? " - settings marked 'restart' take effect the next time the game starts." : "."));
    }

    // the setting it depends on has one of the values it needs ("a|b"), and so on up the chain
    bool DependsOk(Setting s) {
        Setting o;
        if (s.EnabledKey == null || !byId.TryGetValue(s.EnabledKey, out o)) return true;
        string v = Get(o);
        return s.EnabledValue.Split('|').Any(x => SameValue(v, x)) && DependsOk(o);
    }

    void UpdateState(string message = null) {
        foreach (var s in all) if (s.EnabledKey != null) s.Ctl.Enabled = DependsOk(s);
        foreach (var s in all) {                                 // the key now set for a setting's hotkey, after its description
            Setting h;
            if (s.Hotkey == null || s.DescLabel == null || !byId.TryGetValue("Hotkeys." + s.Hotkey, out h)) continue;
            string key = Get(h), text = s.Desc + (key != "None" ? " Hotkey: " + key + "." : "");
            if (s.DescLabel.Text != text) s.DescLabel.Text = text;
        }
        bool on = ((CheckBox)byId["Mod.Enable"].Ctl).Checked;
        // (the list of settings is greyed, not the page that holds it: a switched-off mod's page still scrolls)
        foreach (TabPage pg in tabs.TabPages)
            if (pg.Text != Catalog.Hotkeys && pg.Controls.Count > 0 && pg.Controls[0].Controls.Count > 0) pg.Controls[0].Controls[0].Enabled = on;
        if (hotkeyWarn != null) {                                // the same key for two actions: both fire
            var clash = all.Where(s => s.Kind == Kind.Hotkey && Get(s) != "None").GroupBy(s => Get(s).ToLowerInvariant()).Where(g => g.Count() > 1)
                           .Select(g => Get(g.First()) + " is set for " + string.Join(" and ", g.Select(s => s.Label))).ToList();
            hotkeyWarn.Text = clash.Count > 0 ? string.Join("\n", clash) + " - pressing it does both." : "";
            hotkeyWarn.Visible = clash.Count > 0;
        }
        int n = Dirty().Count;
        if (applyBtn != null) applyBtn.Enabled = n > 0;
        string game = gameRunning ? "Game running: live settings update in game within a second of saving." : "Game not running.";
        string pending = n == 0 ? "" : (n == 1 ? "1 unsaved change. " : n + " unsaved changes. ");
        string off = "Mod switched off: from the next start the game runs unmodified (the settings below are kept for when you switch it back on).";
        status.Text = (message != null ? message + "  " : pending) + (on ? game : off);
        Text = title + (n > 0 ? " *" : "");
    }

    void CheckGame() {
        bool r = false;
        try { r = Program.GameProcesses.Any(p => Process.GetProcessesByName(p).Length > 0); } catch { }
        if (r != gameRunning) { gameRunning = r; UpdateState(); }
    }

    // ---------- profiles ----------
    void RefreshProfiles(string select) {
        profiles.Items.Clear();
        foreach (var p in presets.Keys) profiles.Items.Add("(built-in) " + p);
        if (Directory.Exists(profDir))
            foreach (var f in Directory.GetFiles(profDir, "*.ini").OrderBy(x => x)) profiles.Items.Add(Path.GetFileNameWithoutExtension(f));
        int i = select != null ? profiles.Items.IndexOf(select) : -1;
        profiles.SelectedIndex = i >= 0 ? i : 0;
    }

    void LoadProfile() {
        var name = profiles.SelectedItem as string; if (name == null) return;
        Dictionary<string, string> vals;
        if (name.StartsWith("(built-in) ")) vals = presets[name.Substring(11)];
        else {
            string file = Path.Combine(profDir, name + ".ini"); vals = new Dictionary<string, string>();
            foreach (var s in all) if (Ini.Has(file, s.Section, s.Key)) vals[s.Id] = Ini.Read(file, s.Section, s.Key, s.Missing);
        }
        SetValues(vals);
        if (!autoApply.Checked) UpdateState("Profile '" + name.Replace("(built-in) ", "") + "' loaded: press Apply to save it to " + Program.IniName + ".");
    }

    void SaveProfile() {
        string name = Prompt("Save profile", "Name for this profile:");
        if (string.IsNullOrWhiteSpace(name)) return;
        name = name.Trim();
        if (name.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0 || name.StartsWith("(built-in)")) { MessageBox.Show(this, "That name can't be used for a file.", Program.AppName); return; }
        string file = Path.Combine(profDir, name + ".ini");
        if (File.Exists(file) && MessageBox.Show(this, "Replace the profile '" + name + "'?", Program.AppName, MessageBoxButtons.YesNo) != DialogResult.Yes) return;
        try {
            Directory.CreateDirectory(profDir);
            File.WriteAllText(file, "; Disgaea5-OEM-Plus settings profile (load it in the Disgaea5-OEM-Plus settings app)\r\n", Encoding.ASCII);
            foreach (var s in all) WriteTo(file, s, Get(s));
        } catch (Exception ex) { MessageBox.Show(this, ex.Message, Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Warning); return; }
        RefreshProfiles(name);
        UpdateState("Profile '" + name + "' saved.");
    }

    void DeleteProfile() {
        var name = profiles.SelectedItem as string; if (name == null || name.StartsWith("(built-in)")) return;
        if (MessageBox.Show(this, "Delete the profile '" + name + "'?", Program.AppName, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
        try { File.Delete(Path.Combine(profDir, name + ".ini")); } catch (Exception ex) { MessageBox.Show(this, ex.Message, Program.AppName); }
        RefreshProfiles(null);
    }

    string Prompt(string title, string text) {
        using (var f = new Form { Text = title, FormBorderStyle = FormBorderStyle.FixedDialog, MinimizeBox = false, MaximizeBox = false, StartPosition = FormStartPosition.CenterParent,
                                  Font = Font, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, Padding = new Padding(S(10)) }) {
            var t = new TableLayoutPanel { AutoSize = true, ColumnCount = 2, Dock = DockStyle.Fill };
            var box = new TextBox { Width = S(300) };
            var ok = new Button { Text = "Save", DialogResult = DialogResult.OK, AutoSize = true };
            var cancel = new Button { Text = "Cancel", DialogResult = DialogResult.Cancel, AutoSize = true };
            t.Controls.Add(new Label { Text = text, AutoSize = true }, 0, 0); t.SetColumnSpan(t.GetControlFromPosition(0, 0), 2);
            t.Controls.Add(box, 0, 1); t.SetColumnSpan(box, 2);
            var b = new FlowLayoutPanel { AutoSize = true, FlowDirection = FlowDirection.RightToLeft, Dock = DockStyle.Fill };
            b.Controls.Add(cancel); b.Controls.Add(ok);
            t.Controls.Add(b, 0, 2); t.SetColumnSpan(b, 2);
            f.Controls.Add(t); f.AcceptButton = ok; f.CancelButton = cancel;
            return f.ShowDialog(this) == DialogResult.OK ? box.Text : null;
        }
    }

    void OnClosing(object sender, FormClosingEventArgs e) {
        int n = Dirty().Count;
        if (shot != null || n == 0) return;
        string ask = "Save your changes to " + Program.IniName + "?";
        var r = MessageBox.Show(this, ask, Program.AppName, MessageBoxButtons.YesNoCancel, MessageBoxIcon.Question);
        if (r == DialogResult.Cancel) e.Cancel = true;
        else if (r == DialogResult.Yes) Apply();
    }
}

// A box that takes a key press as a hotkey: click it (or press Enter or Space while it has focus), then press the key
// with any Ctrl / Alt / Shift. Delete or Backspace = no key, Esc = keep the old one. Tabbing through it does nothing.
class HotkeyBox : TextBox {
    string value = "None"; bool capturing;
    public event EventHandler ValueChanged;
    public string Value { get { return value; } set { this.value = value; if (!capturing) Text = value; } }
    public HotkeyBox() { ReadOnly = true; ShortcutsEnabled = false; TextAlign = HorizontalAlignment.Center; Cursor = Cursors.Hand; BackColor = SystemColors.Window; Text = value; }
    void Begin() { capturing = true; Text = "Press a key..."; BackColor = Color.LightYellow; }
    void End() { capturing = false; Text = value; BackColor = SystemColors.Window; }
    protected override void OnMouseDown(MouseEventArgs e) { base.OnMouseDown(e); if (!capturing) Begin(); }
    protected override void OnLeave(EventArgs e) { if (capturing) End(); base.OnLeave(e); }
    protected override bool IsInputKey(Keys keyData) { return capturing || base.IsInputKey(keyData); }
    protected override bool ProcessCmdKey(ref Message msg, Keys keyData) {
        Keys code = keyData & Keys.KeyCode;
        if (!capturing) {
            if (keyData == Keys.Enter || keyData == Keys.Space) { Begin(); return true; }
            return base.ProcessCmdKey(ref msg, keyData);
        }
        if (code == Keys.ControlKey || code == Keys.ShiftKey || code == Keys.Menu || code == Keys.LWin || code == Keys.RWin) return true;   // wait for the key itself
        if (code == Keys.Escape) { End(); return true; }
        if (code == Keys.Delete || code == Keys.Back) { Take("None"); return true; }
        if (HotkeyNames.Key((int)code) == null) { Text = "That key can't be used - press another"; return true; }
        int mods = ((keyData & Keys.Control) != 0 ? 1 : 0) | ((keyData & Keys.Alt) != 0 ? 2 : 0) | ((keyData & Keys.Shift) != 0 ? 4 : 0);
        Take(HotkeyNames.Format((int)code, mods));
        return true;
    }
    void Take(string v) { value = v; End(); if (ValueChanged != null) ValueChanged(this, EventArgs.Empty); }
}

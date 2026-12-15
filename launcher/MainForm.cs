using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace WastelandParty.Launcher
{
    public class MainForm : Form
    {
        readonly Settings settings;
        Game game;

        readonly TextBox gameBox = new TextBox { ReadOnly = true, Dock = DockStyle.Fill };
        readonly Label runtimeLbl = new Label(), modLbl = new Label();
        readonly Dictionary<Requirement, Label> reqLabels = new Dictionary<Requirement, Label>();
        readonly Dictionary<Requirement, Button> reqButtons = new Dictionary<Requirement, Button>();
        readonly Button modBtn = new Button { Text = "Reinstall", AutoSize = true };
        readonly Button playBtn = new Button { Text = "Play", AutoSize = true, Font = new Font(SystemFonts.MessageBoxFont.FontFamily, 11f, FontStyle.Bold) };
        readonly Label statusLbl = new Label { Dock = DockStyle.Fill, AutoSize = false, Height = 36, ForeColor = Color.DarkBlue };
        readonly TextBox logBox = new TextBox { Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, Dock = DockStyle.Fill, Font = new Font(FontFamily.GenericMonospace, 8.5f) };

        public MainForm(Settings settings)
        {
            this.settings = settings;
            Text = "WastelandParty - Fallout 4 Co-op";
            Font = SystemFonts.MessageBoxFont;
            ClientSize = new Size(660, 500);
            MinimumSize = new Size(580, 440);
            StartPosition = FormStartPosition.CenterScreen;
            try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch { }

            var grid = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 3, Padding = new Padding(10) };
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));

            var change = new Button { Text = "Change...", AutoSize = true };
            change.Click += (s, e) => ChooseGame();
            AddRow(grid, "Fallout 4 folder", gameBox, change);
            AddRow(grid, "Game version", runtimeLbl, null);
            foreach (var r in Requirement.All)
            {
                var lbl = new Label();
                var btn = new Button { Text = "Get it", AutoSize = true };
                var req = r;
                btn.Click += (s, e) => ShowDirections(req, true);
                reqLabels[r] = lbl;
                reqButtons[r] = btn;
                AddRow(grid, r.Name, lbl, btn);
            }
            modBtn.Click += (s, e) => InstallMod(force: true);
            AddRow(grid, "WastelandParty", modLbl, modBtn);

            var buttons = new FlowLayoutPanel { Dock = DockStyle.Fill, AutoSize = true, FlowDirection = FlowDirection.RightToLeft };
            buttons.Controls.Add(playBtn);
            AddSpanning(grid, buttons);
            AddSpanning(grid, statusLbl);
            while (grid.RowStyles.Count < grid.RowCount) grid.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            grid.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            AddSpanning(grid, logBox);
            var links = new FlowLayoutPanel { Dock = DockStyle.Fill, AutoSize = true };
            var logLink = new LinkLabel { Text = "Open the launcher log", AutoSize = true, Margin = new Padding(3, 6, 12, 3) };
            logLink.LinkClicked += (s, e) => Open(Log.FilePath);
            links.Controls.Add(logLink);
            AddSpanning(grid, links);
            grid.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            Controls.Add(grid);

            Log.Line += line => BeginInvokeSafe(() => logBox.AppendText(line + Environment.NewLine));
            playBtn.Click += (s, e) => Play();
            Activated += (s, e) => { if (game != null) Refresh(); }; // back from the browser or Explorer: check again

            Shown += async (s, e) =>
            {
                // The installer puts the launcher next to Fallout4.exe; that folder wins.
                string here = Path.GetDirectoryName(Application.ExecutablePath);
                SetGame(Game.IsGameDir(here) ? here : Game.IsGameDir(settings.GameDir) ? settings.GameDir : Game.Find());
                if (game != null)
                {
                    InstallMod(force: false);
                    await CheckGitHubUpdate();
                }
                Refresh();
            };
        }

        // ---------- layout helpers ----------

        static void AddRow(TableLayoutPanel g, string caption, Control value, Control action)
        {
            int r = g.RowCount++;
            g.Controls.Add(new Label { Text = caption, AutoSize = true, Anchor = AnchorStyles.Left, Margin = new Padding(3, 8, 12, 3) }, 0, r);
            value.Dock = DockStyle.Fill;
            if (value is Label l) { l.AutoSize = false; l.TextAlign = ContentAlignment.MiddleLeft; l.Height = 28; }
            g.Controls.Add(value, 1, r);
            if (action != null) g.Controls.Add(action, 2, r);
        }

        static void AddSpanning(TableLayoutPanel g, Control c)
        {
            int r = g.RowCount++;
            g.Controls.Add(c, 0, r);
            g.SetColumnSpan(c, 3);
        }

        static void Open(string target)
        {
            try { Process.Start(new ProcessStartInfo(target) { UseShellExecute = true }); }
            catch (Exception e) { Log.Write("Could not open " + target + ": " + e.Message); }
        }

        void BeginInvokeSafe(Action a)
        {
            if (IsDisposed || !IsHandleCreated) return;
            try { BeginInvoke(a); } catch (ObjectDisposedException) { } catch (InvalidOperationException) { }
        }

        static void Show(Label l, string text, bool ok)
        {
            l.Text = text;
            l.ForeColor = ok ? Color.DarkGreen : Color.Firebrick;
        }

        // ---------- state ----------

        void SetGame(string dir)
        {
            if (!Game.IsGameDir(dir))
            {
                game = null;
                gameBox.Text = "Not found. Click Change... and pick the folder with Fallout4.exe.";
                return;
            }
            game = new Game(dir);
            gameBox.Text = dir;
            if (settings.GameDir != dir) { settings.GameDir = dir; settings.Save(); }
            Log.Write("Fallout 4: " + dir + " (game version " + (game.RuntimeVersion?.ToString() ?? "unknown") + ")");
        }

        void ChooseGame()
        {
            using (var d = new FolderBrowserDialog { Description = "Choose your Fallout 4 folder (the one with Fallout4.exe)" })
            {
                if (game != null) d.SelectedPath = game.Dir;
                if (d.ShowDialog(this) != DialogResult.OK) return;
                if (!Game.IsGameDir(d.SelectedPath))
                {
                    MessageBox.Show(this, "Fallout4.exe is not in that folder.", Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                    return;
                }
                SetGame(d.SelectedPath);
                InstallMod(force: false);
                Refresh();
            }
        }

        List<Requirement> Missing => game == null ? Requirement.All.ToList() : Requirement.All.Where(r => !r.Installed(game)).ToList();

        public override void Refresh()
        {
            base.Refresh();
            if (game == null)
            {
                Show(runtimeLbl, "-", false);
                Show(modLbl, "-", false);
                foreach (var r in Requirement.All) { Show(reqLabels[r], "-", false); reqButtons[r].Visible = false; }
                statusLbl.Text = "Choose your Fallout 4 folder first.";
                return;
            }
            Show(runtimeLbl, game.RuntimeVersion?.ToString() ?? "unknown", game.RuntimeVersion != null);
            foreach (var r in Requirement.All)
            {
                bool ok = r.Installed(game);
                Show(reqLabels[r], r.Status(game), ok);
                reqButtons[r].Visible = !ok;
                reqButtons[r].Text = r.Status(game) == "Missing" ? "Get it" : "Update";
            }
            Show(modLbl, game.HasMod ? "Installed " + (game.ModVersion ?? "") : "Not installed", game.HasMod);
            modBtn.Visible = Payload.Present;

            var missing = Missing;
            statusLbl.Text = missing.Count == 0 && game.HasMod
                ? "Everything is installed. Press Play."
                : missing.Count > 0
                    ? "Still needed: " + string.Join(", ", missing.Select(r => r.Name)) + ". Click Get it next to each one."
                    : "WastelandParty is not installed. Click Reinstall.";
        }

        // ---------- WastelandParty itself ----------

        bool EnsureWritable()
        {
            if (game.CanWrite()) return true;
            if (MessageBox.Show(this, "Windows does not let the launcher change files in\r\n" + game.Dir +
                "\r\n\r\nRestart the launcher as administrator?", Text, MessageBoxButtons.YesNo, MessageBoxIcon.Question) == DialogResult.Yes)
            {
                try
                {
                    Process.Start(new ProcessStartInfo(Application.ExecutablePath) { UseShellExecute = true, Verb = "runas" });
                    Close();
                }
                catch { }
            }
            return false;
        }

        static bool GameRunning => Process.GetProcessesByName("Fallout4").Length > 0;

        /// <summary>Installs the copy of WastelandParty inside the launcher when it differs from the game's.</summary>
        void InstallMod(bool force)
        {
            if (game == null || !Payload.Present) return;
            string have = game.ModVersion, ship = Payload.Version;
            if (!force && game.HasMod && string.Equals(have, ship, StringComparison.OrdinalIgnoreCase)) return;
            if (GameRunning)
            {
                Log.Write("Fallout 4 is running, so WastelandParty " + ship + " will be installed next time.");
                return;
            }
            if (!EnsureWritable()) return;
            try
            {
                Log.Write(game.HasMod ? "Updating WastelandParty " + (have ?? "(unknown)") + " to " + ship + "." : "Installing WastelandParty " + ship + ".");
                Payload.InstallInto(game);
            }
            catch (Exception e) { Log.Write("Could not install WastelandParty: " + e.Message); }
            Refresh();
        }

        async Task CheckGitHubUpdate()
        {
            try
            {
                var upd = await ModUpdate.Check(settings, game.ModVersion);
                if (upd == null || GameRunning || !game.CanWrite()) return;
                Log.Write("Downloading WastelandParty " + upd.Version + "...");
                string zip = await upd.Download();
                await Task.Run(() => Install.Mod(zip, game, upd.Version));
            }
            catch (Exception e) { Log.Write("Update check failed: " + e.Message); }
        }

        // ---------- requirements ----------

        void ShowDirections(Requirement r, bool openPage)
        {
            if (game == null) { ChooseGame(); if (game == null) return; }
            if (openPage)
            {
                Log.Write("Opened the Nexus page for " + r.Name + ".");
                Open(r.Page);
            }
            using (var f = new Form
            {
                Text = "Install " + r.Name,
                StartPosition = FormStartPosition.CenterParent,
                ClientSize = new Size(620, 430),
                MinimumSize = new Size(480, 360),
                Font = Font,
                MinimizeBox = false,
            })
            {
                var head = new Label
                {
                    Text = r.Name + " may only be downloaded from Nexus Mods, so the launcher opened its page in your browser. Then:",
                    Dock = DockStyle.Top, Height = 40, Padding = new Padding(10, 10, 10, 0)
                };
                var body = new TextBox
                {
                    Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, Dock = DockStyle.Fill, BackColor = SystemColors.Window,
                    Text = r.Directions(game) + "\r\n\r\n" +
                           "Using Vortex? Its \"Mod manager download\" button installs it too, and the launcher will see it. " +
                           "Using Mod Organizer 2? Install it there and start the game from MO2 instead of this launcher (F4SE still goes in the game folder)."
                };
                var state = new Label { Dock = DockStyle.Fill, AutoSize = false, TextAlign = ContentAlignment.MiddleLeft };
                Action check = () =>
                {
                    bool ok = r.Installed(game);
                    state.Text = ok ? r.Name + " is installed." : r.Status(game);
                    state.ForeColor = ok ? Color.DarkGreen : Color.Firebrick;
                };
                var page = new Button { Text = "Open the Nexus page", AutoSize = true };
                page.Click += (s, e) => Open(r.Page);
                var fromDownloads = new Button { Text = "Install from my Downloads", AutoSize = true };
                fromDownloads.Click += (s, e) =>
                {
                    string a = r.NewestDownload();
                    if (a == null)
                    {
                        MessageBox.Show(f, "No " + r.Name + " download in your Downloads folder yet. Download it on the Nexus page first.", f.Text, MessageBoxButtons.OK, MessageBoxIcon.Information);
                        return;
                    }
                    if (!EnsureWritable()) return;
                    try { r.InstallFromArchive(a, game); }
                    catch (Exception ex) { MessageBox.Show(f, ex.Message, f.Text, MessageBoxButtons.OK, MessageBoxIcon.Warning); }
                    check();
                    if (r.Installed(game)) f.Close();
                    else Log.Write(Path.GetFileName(a) + " is installed but " + r.Name + " still doesn't match game " + game.RuntimeText + ". Is it the right file?");
                };
                var again = new Button { Text = "Check again", AutoSize = true };
                again.Click += (s, e) => { check(); if (r.Installed(game)) f.Close(); };
                var close = new Button { Text = "Close", AutoSize = true, DialogResult = DialogResult.Cancel };
                f.CancelButton = close;

                var bar = new FlowLayoutPanel { Dock = DockStyle.Bottom, AutoSize = true, FlowDirection = FlowDirection.RightToLeft, Padding = new Padding(6) };
                bar.Controls.AddRange(new Control[] { close, again, fromDownloads, page });
                var statePanel = new Panel { Dock = DockStyle.Bottom, Height = 28, Padding = new Padding(10, 0, 10, 0) };
                statePanel.Controls.Add(state);
                var bodyPanel = new Panel { Dock = DockStyle.Fill, Padding = new Padding(10, 4, 10, 4) };
                bodyPanel.Controls.Add(body);
                f.Controls.Add(bodyPanel);
                f.Controls.Add(statePanel);
                f.Controls.Add(bar);
                f.Controls.Add(head);
                f.Activated += (s, e) => check();
                check();
                f.ShowDialog(this);
            }
            Refresh();
        }

        // ---------- play ----------

        void Play()
        {
            if (game == null) { ChooseGame(); if (game == null) return; }
            InstallMod(force: false);
            var missing = Missing;
            if (missing.Count > 0)
            {
                var answer = MessageBox.Show(this,
                    "Co-op needs " + string.Join(", ", missing.Select(r => r.Name)) + ", which " + (missing.Count == 1 ? "is" : "are") + " not installed yet.\r\n\r\n" +
                    "Yes: show me how to install " + missing[0].Name + ".\r\nNo: start the game anyway (co-op won't work).",
                    Text, MessageBoxButtons.YesNoCancel, MessageBoxIcon.Information);
                if (answer == DialogResult.Yes) ShowDirections(missing[0], true);
                if (answer != DialogResult.No) return;
                if (!game.HasF4se) { MessageBox.Show(this, "The game can't start through F4SE until F4SE is installed.", Text); return; }
            }
            try { Game.EnablePlugin(); } catch (Exception e) { Log.Write("Could not update plugins.txt: " + e.Message); }
            Log.Write("Starting Fallout 4 through F4SE.");
            Process.Start(new ProcessStartInfo(game.F4seLoader) { WorkingDirectory = game.Dir, UseShellExecute = false });
            if (settings.CloseAfterLaunch) Close();
        }
    }
}

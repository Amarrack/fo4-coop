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
    public class MainForm : TerminalForm
    {
        readonly Settings settings;
        Game game;

        class Row
        {
            public Badge Badge = new Badge();
            public Label Detail = Theme.Text("", Theme.Body);
            public Button Action;
        }

        readonly Row folderRow = new Row(), versionRow = new Row(), modRow = new Row(), shipRow = new Row();
        readonly Dictionary<Requirement, Row> reqRows = new Dictionary<Requirement, Row>();
        readonly Button playBtn = Theme.Button("[ PLAY ]", big: true);
        readonly Label statusLbl = Theme.Text("", Theme.Body);
        readonly TextBox logBox = new TextBox
        {
            Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.None, Dock = DockStyle.Fill,
            BackColor = Theme.Panel, ForeColor = Theme.Dim, BorderStyle = BorderStyle.FixedSingle, Font = Theme.Small,
        };

        public MainForm(Settings settings)
        {
            this.settings = settings;
            Text = "WastelandParty - Fallout 4 Co-op";
            ClientSize = new Size(760, 640);
            MinimumSize = new Size(680, 600);
            StartPosition = FormStartPosition.CenterScreen;
            try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch { }

            var grid = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 4, Padding = new Padding(18, 14, 18, 10), BackColor = Color.Transparent };
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));

            var title = Theme.Text("WASTELANDPARTY", Theme.Title);
            title.Margin = new Padding(0, 0, 0, 0);
            AddSpanning(grid, title);
            var sub = Theme.Text("> FALLOUT 4 CO-OP  //  SYSTEM CHECK", Theme.Body, Theme.Dim);
            sub.Margin = new Padding(4, 0, 0, 4);
            AddSpanning(grid, sub);

            AddSpanning(grid, new Rule("GAME"));
            folderRow.Action = Theme.Button("CHANGE");
            folderRow.Action.Click += (s, e) => ChooseGame();
            AddRow(grid, "FOLDER", folderRow);
            AddRow(grid, "VERSION", versionRow);

            AddSpanning(grid, new Rule("REQUIREMENTS  (from Nexus Mods)"));
            foreach (var r in Requirement.All)
            {
                var row = new Row { Action = Theme.Button("> GET IT") };
                var req = r;
                row.Action.Click += (s, e) => ShowDirections(req, true);
                reqRows[r] = row;
                AddRow(grid, r.Name.ToUpperInvariant().Replace(" (SCRIPT EXTENDER)", ""), row);
            }

            AddSpanning(grid, new Rule("CO-OP MOD"));
            modRow.Action = Theme.Button("REINSTALL");
            modRow.Action.Click += (s, e) => InstallMod(force: true);
            AddRow(grid, "INSTALLED", modRow);
            AddRow(grid, "IN LAUNCHER", shipRow);

            var statusLine = new FlowLayoutPanel { AutoSize = true, Dock = DockStyle.Fill, BackColor = Color.Transparent, Margin = new Padding(0, 14, 0, 0), WrapContents = false };
            statusLbl.Margin = new Padding(0, 10, 0, 0);
            statusLine.Controls.Add(statusLbl);
            int sr = grid.RowCount++;
            grid.Controls.Add(statusLine, 0, sr);
            grid.SetColumnSpan(statusLine, 3);
            playBtn.Anchor = AnchorStyles.Right;
            playBtn.Margin = new Padding(3, 12, 3, 3);
            grid.Controls.Add(playBtn, 3, sr);

            while (grid.RowStyles.Count < grid.RowCount) grid.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            grid.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            var logPanel = new Panel { Dock = DockStyle.Fill, Padding = new Padding(0, 10, 0, 0), BackColor = Color.Transparent, MinimumSize = new Size(0, 90) };
            logPanel.Controls.Add(logBox);
            AddSpanning(grid, logPanel);
            var logLink = new LinkLabel { Text = "OPEN LAUNCHER LOG", AutoSize = true, Margin = new Padding(0, 6, 0, 0) };
            logLink.LinkClicked += (s, e) => Open(Log.FilePath);
            AddSpanning(grid, logLink);
            grid.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            Controls.Add(grid);
            logLink.LinkColor = Theme.Dim; logLink.ActiveLinkColor = Theme.Green; logLink.Font = Theme.Small; logLink.BackColor = Color.Transparent;

            Log.Line += line => BeginInvokeSafe(() => logBox.AppendText(line + Environment.NewLine));
            playBtn.Click += (s, e) => Play();
            Activated += (s, e) => { if (game != null) UpdateStatus(); }; // back from the browser or Explorer: check again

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
                UpdateStatus();
            };
        }

        // ---------- layout helpers ----------

        static void AddRow(TableLayoutPanel g, string caption, Row row)
        {
            int r = g.RowCount++;
            var name = Theme.Text(caption, Theme.Section);
            name.Margin = new Padding(12, 9, 14, 3);
            g.Controls.Add(name, 0, r);
            g.Controls.Add(row.Badge, 1, r);
            row.Detail.AutoSize = false;
            row.Detail.Dock = DockStyle.Fill;
            row.Detail.TextAlign = ContentAlignment.MiddleLeft;
            row.Detail.AutoEllipsis = true;
            row.Detail.Height = 30;
            g.Controls.Add(row.Detail, 2, r);
            if (row.Action != null) { row.Action.Margin = new Padding(6, 3, 0, 3); g.Controls.Add(row.Action, 3, r); }
        }

        static void AddSpanning(TableLayoutPanel g, Control c)
        {
            int r = g.RowCount++;
            g.Controls.Add(c, 0, r);
            g.SetColumnSpan(c, 4);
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

        enum St { Ok, Missing, Update, None }

        static readonly ToolTip Tips = new ToolTip();

        static void Set(Row row, St st, string detail, string badge = null)
        {
            if (badge != null)
            {
                row.Badge.Set(badge, st == St.Update ? Theme.Amber : st == St.Missing ? Theme.Red : Theme.Green);
                SetText(row.Detail, detail, st == St.Ok ? Theme.Dim : st == St.Update ? Theme.Amber : Theme.Red);
                Tips.SetToolTip(row.Detail, detail);
                return;
            }
            Tips.SetToolTip(row.Detail, detail);
            switch (st)
            {
                case St.Ok: row.Badge.Set("OK", Theme.Green); break;
                case St.Missing: row.Badge.Set("MISSING", Theme.Red); break;
                case St.Update: row.Badge.Set("UPDATE", Theme.Amber); break;
                default: row.Badge.Set("--", Theme.Faint); break;
            }
            SetText(row.Detail, detail, st == St.Ok ? Theme.Dim : st == St.None ? Theme.Faint : st == St.Update ? Theme.Amber : Theme.Red);
        }

        static void SetText(Control c, string text, Color color)
        {
            if (c.Text != text) c.Text = text;
            if (c.ForeColor != color) c.ForeColor = color;
        }

        static void SetVisible(Control c, bool v)
        {
            if (c.Visible != v) c.Visible = v;
        }

        // ---------- state ----------

        void SetGame(string dir)
        {
            if (!Game.IsGameDir(dir))
            {
                game = null;
                return;
            }
            game = new Game(dir);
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
                UpdateStatus();
            }
        }

        List<Requirement> Missing => game == null ? Requirement.All.ToList() : Requirement.All.Where(r => !r.Installed(game)).ToList();

        /// <summary>Re-reads the game folder. Only controls whose text changed repaint.</summary>
        void UpdateStatus()
        {
            if (IsDisposed || Disposing) return;
            if (game == null)
            {
                Set(folderRow, St.Missing, "Not found. Click CHANGE and pick the folder with Fallout4.exe.");
                Set(versionRow, St.None, "");
                Set(modRow, St.None, "");
                SetVisible(modRow.Action, false);
                foreach (var r in Requirement.All) { Set(reqRows[r], St.None, ""); SetVisible(reqRows[r].Action, false); }
                SetText(statusLbl, "> Choose your Fallout 4 folder first.", Theme.Amber);
                return;
            }
            Set(folderRow, St.Ok, game.Dir);
            Set(versionRow, game.RuntimeVersion != null ? St.Ok : St.Missing, game.RuntimeVersion?.ToString() ?? "Could not read Fallout4.exe");
            foreach (var r in Requirement.All)
            {
                bool ok = r.Installed(game);
                string status = r.Status(game);
                bool missing = status == "Missing";
                Set(reqRows[r], ok ? St.Ok : missing ? St.Missing : St.Update, missing ? "Not found in the game folder" : status);
                SetVisible(reqRows[r].Action, !ok);
                SetText(reqRows[r].Action, missing ? "> GET IT" : "> UPDATE", Theme.Green);
            }
            ShowModStatus();

            var missingReqs = Missing;
            bool ready = missingReqs.Count == 0 && game.HasMod;
            SetText(statusLbl, ready
                ? "> ALL SYSTEMS GO. Press PLAY._"
                : missingReqs.Count > 0
                    ? "> " + missingReqs.Count + " requirement" + (missingReqs.Count == 1 ? "" : "s") + " still needed. Click GET IT next to each._"
                    : "> The co-op mod is not installed. Click INSTALL._",
                ready ? Theme.Green : Theme.Amber);
        }

        // ---------- WastelandParty itself ----------

        bool EnsureWritable()
        {
            if (game.CanWrite()) return true;
            if (MessageBox.Show(this, "Your game is in a protected folder:\r\n" + game.Dir +
                "\r\n\r\nThe launcher needs administrator rights to install the mod there. Restart it as administrator now?", Text, MessageBoxButtons.YesNo, MessageBoxIcon.Question) == DialogResult.Yes)
            {
                try
                {
                    // The new copy waits for this one to exit (see Program.Main).
                    Process.Start(new ProcessStartInfo(Application.ExecutablePath, Program.ElevatedArg) { UseShellExecute = true, Verb = "runas" });
                    Close();
                }
                catch { }
            }
            return false;
        }

        static bool GameRunning => Process.GetProcessesByName("Fallout4").Length > 0;

        /// <summary>
        /// Installs the copy of WastelandParty inside the launcher when it is newer than the
        /// game's. REINSTALL (force) asks before putting an older build over a newer one.
        /// </summary>
        string justInstalled;

        /// <summary>
        /// The mod row: which build the game has, which the launcher carries, and whether
        /// that means up to date, an update, or that the game already has a newer one.
        /// </summary>
        void ShowModStatus()
        {
            string have = game.ModVersion;
            string haveText = Payload.Describe(have, game.ModBuiltKnown ? game.ModBuilt : null);
            string shipText = Payload.Describe(Payload.Version, Payload.Built);
            Set(shipRow, Payload.Present ? St.Ok : St.None, Payload.Present ? shipText : "This launcher was built without the mod", Payload.Present ? "BUILD" : "--");
            SetVisible(modRow.Action, Payload.Present);
            if (!game.HasMod)
            {
                Set(modRow, St.Missing, Payload.Present ? "Not installed" : "Not installed. Run WastelandParty-Setup.exe");
                SetText(modRow.Action, "> INSTALL", Theme.Green);
                return;
            }
            if (!Payload.Present) { Set(modRow, St.Ok, haveText, "INSTALLED"); return; }
            bool newer = Payload.IsNewerThan(game, out string why);
            if (why == "same build")
            {
                Set(modRow, St.Ok, shipText + (justInstalled != null ? "  (just installed)" : ""), justInstalled != null ? "UPDATED" : "UP TO DATE");
                SetText(modRow.Action, "REINSTALL", Theme.Green);
            }
            else if (newer)
            {
                Set(modRow, St.Update, haveText + (blocked != null ? "  (" + blocked + ")" : ""), "OLD BUILD");
                SetText(modRow.Action, "> UPDATE", Theme.Green);
            }
            else if (have == null)
            {
                Set(modRow, St.Update, "No version info on the installed copy", "UNKNOWN");
                SetText(modRow.Action, "REINSTALL", Theme.Green);
            }
            else
            {
                Set(modRow, St.Ok, haveText + "  (newer than this launcher)", "NEWER");
                SetText(modRow.Action, "REINSTALL", Theme.Green);
            }
        }

        string blocked; // why the last automatic install did not happen

        void InstallMod(bool force)
        {
            if (game == null || !Payload.Present) return;
            // A build copied in without its version file but identical to ours: record it.
            if (game.HasMod && !game.ModBuiltKnown && Payload.SameDll(game))
                try { game.WriteModVersion(Payload.Version, Payload.Built); } catch { }
            string have = game.ModVersion, ship = Payload.Version;
            bool newer = Payload.IsNewerThan(game, out string why);
            if (!newer && !force)
            {
                if (why != "same build") Log.Write("Kept the installed WastelandParty: " + why + ".");
                return;
            }
            if (!newer && why != "same build" && MessageBox.Show(this,
                    "The installed WastelandParty build is newer than the one in this launcher:\r\n" + why +
                    ".\r\n\r\nPut the launcher's older build in anyway? Players on different builds can't join each other.",
                    Text, MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) != DialogResult.Yes)
                return;
            if (GameRunning)
            {
                blocked = "close Fallout 4 first";
                Log.Write("Fallout 4 is running, so WastelandParty " + ship + " can't be installed now. Close the game and click UPDATE.");
                UpdateStatus();
                return;
            }
            if (!EnsureWritable()) { blocked = "needs administrator: click UPDATE"; UpdateStatus(); return; }
            try
            {
                Log.Write(game.HasMod ? "Updating WastelandParty " + (have ?? "(unknown)") + " to " + ship + "." : "Installing WastelandParty " + ship + ".");
                Payload.InstallInto(game);
                if (!Payload.SameDll(game)) throw new IOException("the DLL in the game folder still differs from the launcher's after copying");
                justInstalled = ship;
                blocked = null;
                Log.Write("Installed and checked WastelandParty " + ship + " in " + game.PluginsDir + ".");
            }
            catch (Exception e)
            {
                blocked = "install failed, see the log";
                Log.Write("Could not install WastelandParty: " + e.Message);
                MessageBox.Show(this, "Could not install WastelandParty " + ship + ":\r\n" + e.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            }
            UpdateStatus();
        }

        async Task CheckGitHubUpdate()
        {
            try
            {
                var upd = await ModUpdate.Check(settings, game.ModVersion, game.ModBuilt);
                if (upd == null || GameRunning || !game.CanWrite()) return;
                Log.Write("Downloading WastelandParty " + upd.Version + "...");
                string zip = await upd.Download();
                await Task.Run(() => Install.Mod(zip, game, upd.Version, upd.Published));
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
            using (var f = new TerminalForm
            {
                Text = "Install " + r.Name,
                StartPosition = FormStartPosition.CenterParent,
                ClientSize = new Size(620, 430),
                MinimumSize = new Size(480, 360),
                MinimizeBox = false,
            })
            {
                var head = new Label
                {
                    Text = r.Name + " may only be downloaded from Nexus Mods, so the launcher opened its page in your browser. Then:",
                    Dock = DockStyle.Top, Height = 48, Padding = new Padding(10, 10, 10, 0)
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
                    string st = r.Status(game);
                    state.Text = ok ? "> " + r.Name + " is installed." : "> STATUS: " + (st == "Missing" ? "not installed yet" : st);
                    state.ForeColor = ok ? Theme.Green : Theme.Amber;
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
                Theme.Apply(f);
                body.ScrollBars = ScrollBars.None;
                body.Font = Theme.Body;
                f.Shown += (s, e) => { body.SelectionLength = 0; page.Focus(); };
                f.ClientSize = new Size(700, 480);
                f.Activated += (s, e) => check();
                check();
                f.ShowDialog(this);
            }
            UpdateStatus();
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

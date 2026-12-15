using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace WastelandParty.Launcher
{
    public class MainForm : Form
    {
        const string ApiKeyPage = "https://www.nexusmods.com/users/myaccount?tab=api";

        readonly Settings settings;
        readonly CancellationTokenSource closing = new CancellationTokenSource();
        CancellationTokenSource busy;
        Game game;

        readonly TextBox gameBox = new TextBox { ReadOnly = true, Dock = DockStyle.Fill };
        readonly Label runtimeLbl = new Label(), f4seLbl = new Label(), addrLbl = new Label(), physLbl = new Label(), modLbl = new Label(), nexusLbl = new Label();
        readonly Button installBtn = new Button { Text = "Install / update", AutoSize = true };
        readonly Button playBtn = new Button { Text = "Play", AutoSize = true, Font = new Font(SystemFonts.MessageBoxFont.FontFamily, 11f, FontStyle.Bold) };
        readonly Button linkBtn = new Button { Text = "Log in with Nexus", AutoSize = true };
        readonly Button cancelBtn = new Button { Text = "Cancel", AutoSize = true, Enabled = false };
        readonly ProgressBar bar = new ProgressBar { Dock = DockStyle.Fill, Maximum = 1000 };
        readonly Label statusLbl = new Label { Dock = DockStyle.Fill, AutoSize = false, Height = 36, ForeColor = Color.DarkBlue };
        readonly TextBox logBox = new TextBox { Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, Dock = DockStyle.Fill, Font = new Font(FontFamily.GenericMonospace, 8.5f) };

        public MainForm(Settings settings, string startupNxm)
        {
            this.settings = settings;
            Text = "WastelandParty - Fallout 4 Co-op";
            Font = SystemFonts.MessageBoxFont;
            ClientSize = new Size(640, 520);
            MinimumSize = new Size(560, 460);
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
            AddRow(grid, "F4SE", f4seLbl, null);
            AddRow(grid, "Address Library", addrLbl, null);
            AddRow(grid, "High FPS Physics Fix", physLbl, null);
            AddRow(grid, "WastelandParty", modLbl, null);
            AddRow(grid, "Nexus account", nexusLbl, linkBtn);

            var buttons = new FlowLayoutPanel { Dock = DockStyle.Fill, AutoSize = true, FlowDirection = FlowDirection.RightToLeft };
            buttons.Controls.AddRange(new Control[] { playBtn, installBtn, cancelBtn });
            grid.Controls.Add(buttons, 0, grid.RowCount);
            grid.SetColumnSpan(buttons, 3);
            grid.RowCount++;

            grid.Controls.Add(bar, 0, grid.RowCount); grid.SetColumnSpan(bar, 3); grid.RowCount++;
            grid.Controls.Add(statusLbl, 0, grid.RowCount); grid.SetColumnSpan(statusLbl, 3); grid.RowCount++;
            grid.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            while (grid.RowStyles.Count < grid.RowCount) grid.RowStyles.Insert(0, new RowStyle(SizeType.AutoSize));
            grid.Controls.Add(logBox, 0, grid.RowCount); grid.SetColumnSpan(logBox, 3); grid.RowCount++;

            var links = new FlowLayoutPanel { Dock = DockStyle.Fill, AutoSize = true };
            links.Controls.Add(Link("Open the launcher log", () => Open(Log.FilePath)));
            links.Controls.Add(Link("Use a Nexus API key instead", () => { if (PasteKey()) { _ = CheckAccount(); Refresh(); } }));
            links.Controls.Add(Link("Install from my Downloads folder", InstallFromDownloads));
            links.Controls.Add(Link("F4SE on Nexus", () => Open(NexusClient.FilesPage(NexusClient.F4seModId))));
            links.Controls.Add(Link("Address Library on Nexus", () => Open(NexusClient.FilesPage(NexusClient.AddressLibraryModId))));
            links.Controls.Add(Link("High FPS Physics Fix on Nexus", () => Open(NexusClient.FilesPage(NexusClient.PhysicsFixModId))));
            grid.Controls.Add(links, 0, grid.RowCount); grid.SetColumnSpan(links, 3); grid.RowCount++;
            grid.RowStyles.Add(new RowStyle(SizeType.AutoSize));

            Controls.Add(grid);

            Log.Line += line => BeginInvokeSafe(() => logBox.AppendText(line + Environment.NewLine));
            installBtn.Click += async (s, e) => await RunBusy(ct => InstallAll(ct));
            playBtn.Click += async (s, e) => await Play();
            linkBtn.Click += async (s, e) => await RunBusy(async ct => { await LinkNexus(ct); });
            cancelBtn.Click += (s, e) => busy?.Cancel();

            Nxm.StartServer(closing.Token);
            if (settings.NxmBorrowed) Nxm.Restore(settings); // left over from a launcher that was closed mid-download

            Shown += (s, e) =>
            {
                // The installer puts the launcher next to Fallout4.exe; that folder wins.
                string here = Path.GetDirectoryName(Application.ExecutablePath);
                string dir = Game.IsGameDir(here) ? here : Game.IsGameDir(settings.GameDir) ? settings.GameDir : Game.Find();
                SetGame(dir);
                if (startupNxm != null)
                    Log.Write("Started from a Nexus link, but no download was waiting. Press Install / update to fetch what's missing.");
                Refresh();
            };
            FormClosing += (s, e) =>
            {
                busy?.Cancel();
                closing.Cancel();
                Nxm.Restore(settings);
            };
        }

        // ---------- layout helpers ----------

        static void AddRow(TableLayoutPanel g, string caption, Control value, Control action)
        {
            int r = g.RowCount++;
            g.Controls.Add(new Label { Text = caption, AutoSize = true, Anchor = AnchorStyles.Left, Margin = new Padding(3, 8, 12, 3) }, 0, r);
            value.Dock = DockStyle.Fill;
            if (value is Label l) { l.AutoSize = false; l.TextAlign = ContentAlignment.MiddleLeft; l.Height = 26; }
            g.Controls.Add(value, 1, r);
            if (action != null) g.Controls.Add(action, 2, r);
        }

        static LinkLabel Link(string text, Action click)
        {
            var l = new LinkLabel { Text = text, AutoSize = true, Margin = new Padding(3, 6, 12, 3) };
            l.LinkClicked += (s, e) => click();
            return l;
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

        void Status(string s) => BeginInvokeSafe(() => statusLbl.Text = s);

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
            Log.Write("Fallout 4: " + dir + " (runtime " + (game.RuntimeVersion?.ToString() ?? "unknown") + ")");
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
                Refresh();
            }
        }

        bool Ready => game != null && game.HasF4se && game.HasAddressLibrary && game.HasPhysicsFix && game.HasMod;

        public override void Refresh()
        {
            base.Refresh();
            if (game == null)
            {
                foreach (var l in new[] { runtimeLbl, f4seLbl, addrLbl, physLbl, modLbl }) Show(l, "-", false);
            }
            else
            {
                Show(runtimeLbl, game.RuntimeVersion?.ToString() ?? "unknown", game.RuntimeVersion != null);
                Show(f4seLbl,
                    game.HasF4se ? "Installed (" + game.F4seVersion + ")"
                    : game.HasOlderF4se ? "Installed, but not for this game version. Needs an update."
                    : "Missing", game.HasF4se);
                Show(addrLbl,
                    game.HasAddressLibrary ? "Installed"
                    : game.HasOlderAddressLibrary ? "Installed, but not for this game version. Needs an update."
                    : "Missing", game.HasAddressLibrary);
                Show(physLbl,
                    game.HasPhysicsFix ? "Installed (" + game.PhysicsFixVersion + ")"
                    : game.HasOlderPhysicsFix ? "Installed (" + game.PhysicsFixVersion + "), too old for this game version. Needs an update."
                    : "Missing", game.HasPhysicsFix);
                Show(modLbl, game.HasMod ? "Installed " + (game.ModVersion ?? "") : "Missing. Run WastelandParty-Setup.exe.", game.HasMod);
            }
            string key = settings.NexusKey;
            Show(nexusLbl, key == null ? "Not logged in (needed to download the requirements)" : "Linked", key != null);
            linkBtn.Text = key == null ? "Log in with Nexus" : "Log in again";
            playBtn.Text = Ready ? "Play" : "Install and play";
            if (busy == null) statusLbl.Text = Ready ? "Everything is installed. Press Play." : "Something is missing. Press Install and play.";
        }

        // ---------- Nexus account ----------

        /// <summary>
        /// Vortex-style login when Nexus has issued our SSO slug; until then, the
        /// personal API key. Returns true once a key is stored.
        /// </summary>
        async Task<bool> LinkNexus(CancellationToken ct)
        {
            string slug = Sso.Slug(settings);
            if (slug == "")
            {
                if (!PasteKey()) return false;
            }
            else
            {
                Status("Log in on the Nexus page that just opened and click Authorise.");
                string key = await Sso.Login(slug, ct);
                settings.NexusKey = key;
                settings.Save();
            }
            Refresh();
            return await CheckAccount() != null;
        }

        bool PasteKey()
        {
            using (var f = new Form { Text = "Link your Nexus Mods account", FormBorderStyle = FormBorderStyle.FixedDialog, MinimizeBox = false, MaximizeBox = false, StartPosition = FormStartPosition.CenterParent, ClientSize = new Size(520, 230), Font = Font })
            {
                var text = new Label
                {
                    Text = "F4SE, Address Library and High FPS Physics Fix may only be downloaded from Nexus Mods, by your own account.\r\n\r\n" +
                           "1. Click the link below and log in to Nexus.\r\n" +
                           "2. Under API Keys, copy your Personal API Key (create it if there is none).\r\n" +
                           "3. Paste it here. It is stored encrypted on this PC only.\r\n" +
                           (Sso.Slug(settings) == "" ? "(\"Log in with Nexus\" replaces this once Nexus approves the launcher.)\r\n\r\n" : "\r\n") +
                           "Premium accounts download with no clicks. Free accounts click \"Slow download\" once per file.",
                    Location = new Point(12, 10), Size = new Size(496, 110)
                };
                var link = new LinkLabel { Text = "Open my Nexus API key page", Location = new Point(12, 124), AutoSize = true };
                link.LinkClicked += (s, e) => Open(ApiKeyPage);
                var box = new TextBox { Location = new Point(12, 150), Width = 496, UseSystemPasswordChar = true };
                var ok = new Button { Text = "Link", DialogResult = DialogResult.OK, Location = new Point(352, 190), AutoSize = true };
                var cancel = new Button { Text = "Cancel", DialogResult = DialogResult.Cancel, Location = new Point(434, 190), AutoSize = true };
                f.Controls.AddRange(new Control[] { text, link, box, ok, cancel });
                f.AcceptButton = ok; f.CancelButton = cancel;
                if (f.ShowDialog(this) != DialogResult.OK || string.IsNullOrWhiteSpace(box.Text)) return false;
                settings.NexusKey = box.Text.Trim();
                settings.Save();
            }
            return true;
        }

        async Task<NexusUser> CheckAccount()
        {
            string key = settings.NexusKey;
            if (key == null) return null;
            try
            {
                using (var nexus = new NexusClient(key))
                {
                    var u = await nexus.Validate();
                    Show(nexusLbl, u.Name + (u.IsPremium ? " (Premium: automatic downloads)" : " (free: one click per file)"), true);
                    Log.Write("Nexus account " + u.Name + (u.IsPremium ? ", Premium." : ", free."));
                    return u;
                }
            }
            catch (NexusException e) when (e.Status == 401)
            {
                Show(nexusLbl, "Nexus refused the login (revoked or wrong key). Log in again.", false);
                settings.NexusKey = null;
                settings.Save();
                Log.Write(e.Message);
                return null;
            }
        }

        // ---------- the work ----------

        async Task RunBusy(Func<CancellationToken, Task> work)
        {
            if (busy != null) return;
            busy = CancellationTokenSource.CreateLinkedTokenSource(closing.Token);
            installBtn.Enabled = playBtn.Enabled = linkBtn.Enabled = false;
            cancelBtn.Enabled = true;
            bar.Value = 0;
            try { await work(busy.Token); }
            catch (OperationCanceledException) { Log.Write("Cancelled."); }
            catch (Exception e)
            {
                Log.Write("Error: " + e.Message);
                if (!closing.IsCancellationRequested)
                    MessageBox.Show(this, e.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            }
            finally
            {
                busy.Dispose();
                busy = null;
                if (!IsDisposed)
                {
                    installBtn.Enabled = playBtn.Enabled = linkBtn.Enabled = true;
                    cancelBtn.Enabled = false;
                    bar.Value = 0;
                    Refresh();
                }
            }
        }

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

        async Task InstallAll(CancellationToken ct)
        {
            if (game == null) { ChooseGame(); if (game == null) return; }
            if (game.RuntimeVersion == null) throw new IOException("Could not read the version of Fallout4.exe.");
            bool needF4se = !game.HasF4se, needAddr = !game.HasAddressLibrary, needPhys = !game.HasPhysicsFix;
            bool needAny = needF4se || needAddr || needPhys;
            if (!game.HasMod) Log.Write("WastelandParty itself is missing. Run WastelandParty-Setup.exe to install it.");

            NexusClient nexus = null;
            NexusUser user = null;
            if (settings.NexusKey == null && (needAny || settings.NexusModId > 0))
            {
                if (!await LinkNexus(ct)) { Status("Log in with Nexus first, or use \"Install from my Downloads folder\"."); return; }
            }
            if (settings.NexusKey != null && (needAny || settings.NexusModId > 0))
            {
                user = await CheckAccount();
                if (user == null) return;
                nexus = new NexusClient(settings.NexusKey);
            }
            if ((needAny || nexus != null) && !EnsureWritable()) return;

            var progress = new Progress<double>(p => bar.Value = Math.Max(0, Math.Min(1000, (int)(p * 1000))));
            try
            {
                string runtime = game.RuntimeText;
                var fetch = nexus == null ? null : new Fetch(nexus, user, settings, progress);

                if (needF4se)
                {
                    var file = NexusClient.Choose(await nexus.Files(NexusClient.F4seModId), runtime, settings.F4seFileId, new[] { ".7z", ".zip" });
                    if (file == null) throw new IOException("Found no F4SE file on Nexus. Get it by hand from the F4SE link below.");
                    Log.Write("F4SE for " + runtime + ": " + file);
                    string archive = await fetch.Download(file, "F4SE", Status, ct);
                    Status("Installing F4SE...");
                    await Task.Run(() => Install.F4se(archive, game), ct);
                    if (!game.HasF4se)
                        throw new IOException("F4SE " + file.Version + " has no f4se dll for game " + runtime + ". F4SE may not support this game version yet.");
                }
                if (needAddr)
                {
                    var file = NexusClient.Choose(await nexus.Files(NexusClient.AddressLibraryModId), runtime, settings.AddressLibraryFileId, new[] { ".zip", ".7z" });
                    if (file == null) throw new IOException("Found no Address Library file on Nexus. Get it by hand from the Address Library link below.");
                    Log.Write("Address Library for " + runtime + ": " + file);
                    string archive = await fetch.Download(file, "Address Library", Status, ct);
                    Status("Installing Address Library...");
                    await Task.Run(() => Install.AddressLibrary(archive, game), ct);
                    if (!game.HasAddressLibrary)
                        throw new IOException("\"" + file.Name + "\" has no version-" + runtime.Replace('.', '-') + "-*.bin. Pick the right file on the Address Library page and use Install from my Downloads folder.");
                }
                if (needPhys)
                {
                    var file = NexusClient.Choose(await nexus.Files(NexusClient.PhysicsFixModId), runtime, settings.PhysicsFixFileId, new[] { ".7z", ".zip", ".rar" });
                    if (file == null) throw new IOException("Found no High FPS Physics Fix file on Nexus. Get it by hand from the link below.");
                    Log.Write("High FPS Physics Fix: " + file);
                    string archive = await fetch.Download(file, "High FPS Physics Fix", Status, ct);
                    Status("Installing High FPS Physics Fix...");
                    await Task.Run(() => Install.F4sePlugin(archive, game, "HighFPSPhysicsFix.dll", "High FPS Physics Fix"), ct);
                    if (!game.HasPhysicsFix)
                        throw new IOException("High FPS Physics Fix " + file.Version + " did not install a version that supports game " + runtime + " (needs 0.8.20 or newer for 1.11.240).");
                }

                if (game.HasMod)
                {
                    Status("Checking for a WastelandParty update...");
                    var upd = await ModUpdate.Check(settings, nexus, game.ModVersion);
                    if (upd != null)
                    {
                        Log.Write("WastelandParty " + upd.Version + " is available (installed: " + (game.ModVersion ?? "unknown") + ").");
                        if (!EnsureWritable()) return;
                        string archive = upd.NexusFile != null
                            ? await fetch.Download(upd.NexusFile, "WastelandParty", Status, ct)
                            : await NexusClient.DownloadTo(upd.DownloadUrl, "WastelandParty-" + upd.Version + ".zip", progress, ct);
                        Status("Installing WastelandParty " + upd.Version + "...");
                        await Task.Run(() => Install.Mod(archive, game, upd.Version), ct);
                    }
                    else if (settings.NexusModId == 0 && string.IsNullOrWhiteSpace(settings.GitHubRepo))
                        Log.Write("WastelandParty updates come from the installer for now.");
                    else
                        Log.Write("WastelandParty is up to date.");
                }
                Status(Ready ? "All set." : "Some parts are still missing; see the log.");
            }
            finally { nexus?.Dispose(); }
        }

        async Task Play()
        {
            if (!Ready) await RunBusy(ct => InstallAll(ct));
            if (!Ready)
            {
                if (game != null && game.HasF4se && MessageBox.Show(this, "Not everything is installed, so co-op may not load. Start the game anyway?",
                        Text, MessageBoxButtons.YesNo, MessageBoxIcon.Question) == DialogResult.Yes)
                    Launch();
                return;
            }
            Launch();
        }

        void Launch()
        {
            try { Game.EnablePlugin(); } catch (Exception e) { Log.Write("Could not update plugins.txt: " + e.Message); }
            Log.Write("Starting Fallout 4 through F4SE.");
            Process.Start(new ProcessStartInfo(game.F4seLoader) { WorkingDirectory = game.Dir, UseShellExecute = false });
            if (settings.CloseAfterLaunch) Close();
        }

        // ---------- manual fallback ----------

        void InstallFromDownloads()
        {
            if (game == null) { ChooseGame(); if (game == null) return; }
            if (!EnsureWritable()) return;
            string downloads = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Downloads");
            string Newest(params string[] patterns) => patterns
                .SelectMany(p => Directory.Exists(downloads) ? Directory.GetFiles(downloads, p) : new string[0])
                .OrderByDescending(File.GetLastWriteTimeUtc).FirstOrDefault();
            try
            {
                if (!game.HasF4se)
                {
                    string a = Newest("f4se_0_07_*.7z", "*f4se*.7z", "*42147*.7z");
                    if (a == null) Log.Write("No F4SE download (f4se_0_07_*.7z) in " + downloads + ".");
                    else Install.F4se(a, game);
                }
                if (!game.HasAddressLibrary)
                {
                    string a = Newest("Address Library*.zip", "*Address*Library*.zip", "*47327*.zip");
                    if (a == null) Log.Write("No Address Library download (a .zip with \"Address Library\" in its name) in " + downloads + ".");
                    else Install.AddressLibrary(a, game);
                }
                if (!game.HasPhysicsFix)
                {
                    string a = Newest("High FPS Physics Fix*.7z", "High FPS Physics Fix*.zip", "*HighFPSPhysicsFix*", "*44798*");
                    if (a == null) Log.Write("No High FPS Physics Fix download in " + downloads + ".");
                    else Install.F4sePlugin(a, game, "HighFPSPhysicsFix.dll", "High FPS Physics Fix");
                }
            }
            catch (Exception e) { Log.Write("Error: " + e.Message); }
            Refresh();
        }
    }
}

using System;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using Microsoft.Win32;

namespace WastelandParty.Launcher
{
    /// <summary>Unpacks downloaded archives into the game folder.</summary>
    public static class Install
    {
        public static string Extract(string archive)
        {
            string into = Path.Combine(Path.GetTempPath(), "WastelandParty-" + Path.GetFileNameWithoutExtension(archive) + "-" + Guid.NewGuid().ToString("N").Substring(0, 8));
            Directory.CreateDirectory(into);
            if (archive.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
            {
                ZipFile.ExtractToDirectory(archive, into);
                return into;
            }
            // .7z (F4SE): Windows' own tar.exe reads 7z; fall back to an installed 7-Zip.
            string tar = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System), "tar.exe");
            if (File.Exists(tar) && Run(tar, "-xf \"" + archive + "\" -C \"" + into + "\"") == 0) return into;
            string sevenZip = SevenZipExe();
            if (sevenZip != null && Run(sevenZip, "x -y \"-o" + into + "\" \"" + archive + "\"") == 0) return into;
            throw new IOException("Could not unpack " + Path.GetFileName(archive) + ". Windows' tar.exe failed and 7-Zip is not installed.");
        }

        static string SevenZipExe()
        {
            foreach (var view in new[] { RegistryView.Registry64, RegistryView.Registry32 })
            {
                try
                {
                    using (var root = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, view))
                    using (var k = root.OpenSubKey(@"SOFTWARE\7-Zip"))
                    {
                        string p = k?.GetValue("Path") as string;
                        if (p != null && File.Exists(Path.Combine(p, "7z.exe"))) return Path.Combine(p, "7z.exe");
                    }
                }
                catch { }
            }
            string pf = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "7-Zip", "7z.exe");
            return File.Exists(pf) ? pf : null;
        }

        static int Run(string exe, string args)
        {
            var psi = new ProcessStartInfo(exe, args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardError = true, RedirectStandardOutput = true };
            using (var p = Process.Start(psi))
            {
                string err = p.StandardError.ReadToEnd();
                p.StandardOutput.ReadToEnd();
                p.WaitForExit();
                if (p.ExitCode != 0) Log.Write(Path.GetFileName(exe) + " failed (" + p.ExitCode + "): " + err.Trim());
                return p.ExitCode;
            }
        }

        /// <summary>
        /// Like the installer: the shipped WastelandParty.ini replaces the old one, which is
        /// kept as .ini.bak. Player choices made in F6 live in user.ini and survive.
        /// </summary>
        public static void BackupIni(Game game)
        {
            string ini = Path.Combine(game.PluginsDir, "WastelandParty.ini");
            if (File.Exists(ini)) File.Copy(ini, ini + ".bak", true);
        }

        static void CopyTree(string src, string dst, Func<string, bool> skip = null)
        {
            foreach (string dir in Directory.GetDirectories(src, "*", SearchOption.AllDirectories))
                Directory.CreateDirectory(Path.Combine(dst, dir.Substring(src.Length).TrimStart('\\', '/')));
            foreach (string file in Directory.GetFiles(src, "*", SearchOption.AllDirectories))
            {
                string rel = file.Substring(src.Length).TrimStart('\\', '/');
                if (skip != null && skip(rel)) continue;
                string to = Path.Combine(dst, rel);
                Directory.CreateDirectory(Path.GetDirectoryName(to));
                File.Copy(file, to, true);
            }
        }

        /// <summary>F4SE: f4se_0_07_09.7z holds one folder with the loader, the dlls and Data\.</summary>
        public static void F4se(string archive, Game game)
        {
            string tmp = Extract(archive);
            try
            {
                string inner = Directory.GetFiles(tmp, "f4se_loader.exe", SearchOption.AllDirectories).Select(Path.GetDirectoryName).FirstOrDefault();
                if (inner == null) throw new IOException(Path.GetFileName(archive) + " has no f4se_loader.exe in it. Is it the right download?");
                foreach (string f in Directory.GetFiles(inner, "f4se_*"))
                    File.Copy(f, Path.Combine(game.Dir, Path.GetFileName(f)), true);
                if (Directory.Exists(Path.Combine(inner, "Data")))
                    CopyTree(Path.Combine(inner, "Data"), game.DataDir);
                Log.Write("Installed F4SE from " + Path.GetFileName(archive) + ".");
            }
            finally { TryDelete(tmp); }
        }

        /// <summary>Address Library: a zip with F4SE\Plugins\version-*.bin, sometimes under Data\.</summary>
        public static void AddressLibrary(string archive, Game game)
        {
            string tmp = Extract(archive);
            try
            {
                string data = Path.Combine(tmp, "Data");
                if (Directory.Exists(data)) CopyTree(data, game.DataDir);
                else if (Directory.Exists(Path.Combine(tmp, "F4SE"))) CopyTree(tmp, game.DataDir);
                else
                {
                    var bins = Directory.GetFiles(tmp, "version-*.bin", SearchOption.AllDirectories);
                    if (bins.Length == 0) throw new IOException(Path.GetFileName(archive) + " has no version-*.bin in it. Is it the right download?");
                    Directory.CreateDirectory(game.PluginsDir);
                    foreach (string b in bins) File.Copy(b, Path.Combine(game.PluginsDir, Path.GetFileName(b)), true);
                }
                Log.Write("Installed Address Library from " + Path.GetFileName(archive) + ".");
            }
            finally { TryDelete(tmp); }
        }

        /// <summary>
        /// An F4SE plugin archive (High FPS Physics Fix): copies its Data\ or F4SE\ tree,
        /// or, for a flat archive, the files next to the dll into Data\F4SE\Plugins.
        /// Keeps the player's own ini settings: an existing .ini is not overwritten.
        /// </summary>
        public static void F4sePlugin(string archive, Game game, string dllName, string what)
        {
            string tmp = Extract(archive);
            try
            {
                Func<string, bool> keepIni = rel => rel.EndsWith(".ini", StringComparison.OrdinalIgnoreCase)
                                                    && File.Exists(Path.Combine(game.DataDir, rel));
                string data = Directory.GetDirectories(tmp, "Data", SearchOption.AllDirectories).FirstOrDefault();
                string f4se = Directory.GetDirectories(tmp, "F4SE", SearchOption.AllDirectories).FirstOrDefault();
                if (data != null) CopyTree(data, game.DataDir, keepIni);
                else if (f4se != null) CopyTree(Path.GetDirectoryName(f4se), game.DataDir, keepIni);
                else
                {
                    string dll = Directory.GetFiles(tmp, dllName, SearchOption.AllDirectories).FirstOrDefault();
                    if (dll == null) throw new IOException(Path.GetFileName(archive) + " has no " + dllName + " in it. Is it the right download?");
                    Directory.CreateDirectory(game.PluginsDir);
                    foreach (string f in Directory.GetFiles(Path.GetDirectoryName(dll)))
                    {
                        string to = Path.Combine(game.PluginsDir, Path.GetFileName(f));
                        if (f.EndsWith(".ini", StringComparison.OrdinalIgnoreCase) && File.Exists(to)) continue;
                        File.Copy(f, to, true);
                    }
                }
                Log.Write("Installed " + what + " from " + Path.GetFileName(archive) + ".");
            }
            finally { TryDelete(tmp); }
        }

        /// <summary>
        /// WastelandParty's mod-manager zip (Data-root layout + fomod\). Keeps the
        /// player's old WastelandParty.ini as .ini.bak, like the installer does.
        /// </summary>
        public static void Mod(string archive, Game game, string version, DateTime? built)
        {
            string tmp = Extract(archive);
            try
            {
                string root = Directory.Exists(Path.Combine(tmp, "Data")) ? Path.Combine(tmp, "Data") : tmp;
                BackupIni(game);
                CopyTree(root, game.DataDir, rel => rel.StartsWith("fomod", StringComparison.OrdinalIgnoreCase));
                game.WriteModVersion(version, built);
                Game.EnablePlugin();
                Log.Write("Installed WastelandParty " + version + ".");
            }
            finally { TryDelete(tmp); }
        }

        static void TryDelete(string dir)
        {
            try { Directory.Delete(dir, true); } catch { }
        }
    }
}

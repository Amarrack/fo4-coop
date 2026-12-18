using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text.RegularExpressions;
using Microsoft.Win32;

namespace WastelandParty.Launcher
{
    /// <summary>What is installed in one Fallout 4 folder.</summary>
    public class Game
    {
        public string Dir { get; }

        public Game(string dir) { Dir = dir; }

        public static bool IsGameDir(string dir) =>
            !string.IsNullOrEmpty(dir) && File.Exists(Path.Combine(dir, "Fallout4.exe"));

        public string Exe => Path.Combine(Dir, "Fallout4.exe");
        public string DataDir => Path.Combine(Dir, "Data");
        public string PluginsDir => Path.Combine(Dir, "Data", "F4SE", "Plugins");
        public string F4seLoader => Path.Combine(Dir, "f4se_loader.exe");

        /// <summary>Fallout4.exe's version, e.g. 1.11.240.0. Null if it can't be read.</summary>
        public Version RuntimeVersion
        {
            get
            {
                try
                {
                    var fv = FileVersionInfo.GetVersionInfo(Exe);
                    return new Version(fv.FileMajorPart, fv.FileMinorPart, fv.FileBuildPart, fv.FilePrivatePart);
                }
                catch { return null; }
            }
        }

        /// <summary>The runtime as Nexus file names and descriptions write it: "1.11.240".</summary>
        public string RuntimeText
        {
            get
            {
                var v = RuntimeVersion;
                return v == null ? null : v.Major + "." + v.Minor + "." + v.Build;
            }
        }

        /// <summary>F4SE ships one f4se_1_11_240.dll per game runtime it supports.</summary>
        public string F4seDllForRuntime
        {
            get
            {
                var v = RuntimeVersion;
                return v == null ? null : Path.Combine(Dir, "f4se_" + v.Major + "_" + v.Minor + "_" + v.Build + ".dll");
            }
        }

        public bool HasF4se => File.Exists(F4seLoader) && F4seDllForRuntime != null && File.Exists(F4seDllForRuntime);
        public bool HasOlderF4se => File.Exists(F4seLoader) && !HasF4se;

        public string F4seVersion
        {
            get
            {
                try { return File.Exists(F4seLoader) ? FileVersionInfo.GetVersionInfo(F4seLoader).FileVersion : null; }
                catch { return null; }
            }
        }

        /// <summary>Address Library's database for this runtime: version-1-11-240-0.bin.</summary>
        public string AddressLibraryBin
        {
            get
            {
                var v = RuntimeVersion;
                return v == null ? null : Path.Combine(PluginsDir, "version-" + v.Major + "-" + v.Minor + "-" + v.Build + "-" + Math.Max(0, v.Revision) + ".bin");
            }
        }

        public bool HasAddressLibrary
        {
            get
            {
                var v = RuntimeVersion;
                if (v == null || !Directory.Exists(PluginsDir)) return false;
                return Directory.GetFiles(PluginsDir, "version-" + v.Major + "-" + v.Minor + "-" + v.Build + "-*.bin").Length > 0;
            }
        }

        public bool HasOlderAddressLibrary =>
            !HasAddressLibrary && Directory.Exists(PluginsDir) && Directory.GetFiles(PluginsDir, "version-*.bin").Length > 0;

        /// <summary>High FPS Physics Fix: one dll for every runtime; 1.11.240 support came in 0.8.20.</summary>
        public string PhysicsFixDll => Path.Combine(PluginsDir, "HighFPSPhysicsFix.dll");

        public Version PhysicsFixVersion
        {
            get
            {
                try
                {
                    if (!File.Exists(PhysicsFixDll)) return null;
                    var fv = FileVersionInfo.GetVersionInfo(PhysicsFixDll);
                    return new Version(fv.FileMajorPart, fv.FileMinorPart, fv.FileBuildPart, Math.Max(0, fv.FilePrivatePart));
                }
                catch { return null; }
            }
        }

        public static readonly Version PhysicsFixMinFor11240 = new Version(0, 8, 20, 0);

        public bool HasPhysicsFix
        {
            get
            {
                if (!File.Exists(PhysicsFixDll)) return false;
                var rt = RuntimeVersion;
                var v = PhysicsFixVersion;
                if (rt == null || v == null || v == new Version(0, 0, 0, 0)) return true; // can't tell; trust it
                return rt < new Version(1, 11, 240) || v >= PhysicsFixMinFor11240;
            }
        }

        public bool HasOlderPhysicsFix => File.Exists(PhysicsFixDll) && !HasPhysicsFix;

        public bool HasMod => File.Exists(Path.Combine(PluginsDir, "WastelandParty.dll")) && File.Exists(Path.Combine(DataDir, "WastelandParty.esl"));

        /// <summary>Written by the installer and by the launcher's own updates.</summary>
        public string ModVersionFile => Path.Combine(PluginsDir, "WastelandParty.version");

        string[] VersionLines
        {
            get
            {
                try { return File.Exists(ModVersionFile) ? File.ReadAllLines(ModVersionFile) : new string[0]; }
                catch { return new string[0]; }
            }
        }

        /// <summary>Line 1 of WastelandParty.version, e.g. 0.1.0-52d353f.</summary>
        public string ModVersion
        {
            get
            {
                var l = VersionLines;
                return l.Length > 0 && l[0].Trim() != "" ? l[0].Trim() : null;
            }
        }

        /// <summary>
        /// When the installed build was made: line 2 of WastelandParty.version (its commit
        /// time, UTC). Older installs and hand-copied builds have no line 2; then the DLL's
        /// file time stands in, which is when it was copied, so never earlier than its build.
        /// </summary>
        public DateTime? ModBuilt
        {
            get
            {
                var l = VersionLines;
                if (l.Length > 1 && Payload.TryParseTime(l[1], out DateTime t)) return t;
                string dll = Path.Combine(PluginsDir, "WastelandParty.dll");
                return File.Exists(dll) ? File.GetLastWriteTimeUtc(dll) : (DateTime?)null;
            }
        }

        /// <summary>SHA-256 of the installed WastelandParty.dll, or null.</summary>
        public string ModDllHash
        {
            get
            {
                string dll = Path.Combine(PluginsDir, "WastelandParty.dll");
                try
                {
                    if (!File.Exists(dll)) return null;
                    using (var f = File.OpenRead(dll))
                    using (var sha = System.Security.Cryptography.SHA256.Create())
                        return BitConverter.ToString(sha.ComputeHash(f));
                }
                catch { return null; }
            }
        }

        /// <summary>Whether WastelandParty.version has the build's commit time (line 2).</summary>
        public bool ModBuiltKnown
        {
            get
            {
                var l = VersionLines;
                return l.Length > 1 && Payload.TryParseTime(l[1], out DateTime _);
            }
        }

        public void WriteModVersion(string version, DateTime? built)
        {
            File.WriteAllText(ModVersionFile, (version ?? "") + (built.HasValue ? "\r\n" + built.Value.ToString("yyyy-MM-ddTHH:mm:ssZ") : ""));
        }

        public bool CanWrite()
        {
            try
            {
                string probe = Path.Combine(Dir, ".wp-launcher-write-test");
                File.WriteAllText(probe, "x");
                File.Delete(probe);
                return true;
            }
            catch { return false; }
        }

        // ---------- finding the game ----------

        public static string Find()
        {
            foreach (string dir in Candidates())
                if (IsGameDir(dir)) return Path.GetFullPath(dir);
            return null;
        }

        static IEnumerable<string> Candidates()
        {
            string bethesda = ReadReg(RegistryHive.LocalMachine, RegistryView.Registry32, @"SOFTWARE\Bethesda Softworks\Fallout4", "Installed Path");
            if (bethesda != null) yield return bethesda;

            string steam = ReadReg(RegistryHive.CurrentUser, RegistryView.Default, @"Software\Valve\Steam", "SteamPath")
                        ?? ReadReg(RegistryHive.LocalMachine, RegistryView.Registry32, @"SOFTWARE\Valve\Steam", "InstallPath")
                        ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86), "Steam");
            steam = steam.Replace('/', '\\');
            yield return Path.Combine(steam, "steamapps", "common", "Fallout 4");

            string vdf = Path.Combine(steam, "steamapps", "libraryfolders.vdf");
            if (File.Exists(vdf))
            {
                foreach (Match m in Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s*\"([^\"]+)\"", RegexOptions.IgnoreCase))
                    yield return Path.Combine(m.Groups[1].Value.Replace("\\\\", "\\"), "steamapps", "common", "Fallout 4");
            }

            string gog = ReadReg(RegistryHive.LocalMachine, RegistryView.Registry32, @"SOFTWARE\GOG.com\Games\1998527297", "path");
            if (gog != null) yield return gog;
        }

        static string ReadReg(RegistryHive hive, RegistryView view, string key, string value)
        {
            try
            {
                using (var root = RegistryKey.OpenBaseKey(hive, view))
                using (var k = root.OpenSubKey(key))
                    return k?.GetValue(value) as string;
            }
            catch { return null; }
        }

        // ---------- plugins.txt ----------

        /// <summary>Turns *WastelandParty.esl on for players who don't use a mod manager.</summary>
        public static void EnablePlugin()
        {
            string path = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Fallout4", "plugins.txt");
            var lines = File.Exists(path) ? File.ReadAllLines(path).ToList() : new List<string>();
            int i = lines.FindIndex(l => { string t = l.Trim().ToLowerInvariant(); return t == "wastelandparty.esl" || t == "*wastelandparty.esl"; });
            if (i >= 0)
            {
                if (lines[i] == "*WastelandParty.esl") return;
                lines[i] = "*WastelandParty.esl";
            }
            else lines.Add("*WastelandParty.esl");
            Directory.CreateDirectory(Path.GetDirectoryName(path));
            File.WriteAllLines(path, lines);
        }
    }
}

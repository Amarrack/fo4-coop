using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;

namespace WastelandParty.Launcher
{
    /// <summary>
    /// The three mods WastelandParty needs. Their authors only allow downloading them
    /// from Nexus, so the launcher never downloads or bundles them: it checks for them,
    /// opens their Nexus page and explains how to install each one.
    /// </summary>
    public class Requirement
    {
        public string Name;
        public int NexusModId;
        public Func<Game, bool> Installed;
        public Func<Game, string> Status;
        public Func<Game, string> Directions;
        public string[] DownloadPatterns;
        public Action<string, Game> InstallFromArchive;

        public string Page => "https://www.nexusmods.com/fallout4/mods/" + NexusModId + "?tab=files";

        public string NewestDownload()
        {
            string downloads = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Downloads");
            if (!Directory.Exists(downloads)) return null;
            return DownloadPatterns.SelectMany(p => Directory.GetFiles(downloads, p))
                                   .OrderByDescending(File.GetLastWriteTimeUtc).FirstOrDefault();
        }

        const string Login = "You need a free Nexus Mods account. Log in at the top right of the page if you haven't.";

        public static readonly List<Requirement> All = new List<Requirement>
        {
            new Requirement
            {
                Name = "F4SE (Script Extender)",
                NexusModId = 42147,
                Installed = g => g.HasF4se,
                Status = g => g.HasF4se ? "Installed (" + g.F4seVersion + ")"
                            : g.HasOlderF4se ? "Too old for game " + g.RuntimeText + ". Needs an update."
                            : "Missing",
                DownloadPatterns = new[] { "f4se_0_07_*.7z", "*f4se*.7z", "*42147*.7z" },
                InstallFromArchive = Install.F4se,
                Directions = g =>
                    Login + "\r\n\r\n" +
                    "1. On the Files tab, find the main file for game version " + g.RuntimeText + " (F4SE 0.7.x).\r\n" +
                    "2. Click Manual download, then Slow download (or Fast download with Premium). It goes to your Downloads folder as a .7z file.\r\n" +
                    "3. Open the .7z (Windows 11 opens it in File Explorer; on Windows 10 use 7-Zip). Inside is one folder named like f4se_0_07_xx.\r\n" +
                    "4. Open that folder and copy everything inside it (f4se_loader.exe, the f4se_" + g.RuntimeText.Replace('.', '_') + ".dll and the other files, and the Data folder) into your Fallout 4 folder:\r\n" +
                    "     " + g.Dir + "\r\n" +
                    "   If Windows asks about the Data folder, choose to merge it, and replace any files it asks about.\r\n\r\n" +
                    "Shortcut: after step 2, click \"Install from my Downloads\" below and the launcher does steps 3 and 4 for you."
            },
            new Requirement
            {
                Name = "Address Library",
                NexusModId = 47327,
                Installed = g => g.HasAddressLibrary,
                Status = g => g.HasAddressLibrary ? "Installed"
                            : g.HasOlderAddressLibrary ? "Not for game " + g.RuntimeText + ". Needs an update."
                            : "Missing",
                DownloadPatterns = new[] { "Address Library*.zip", "*Address*Library*.zip", "*47327*.zip", "*47327*.7z" },
                InstallFromArchive = Install.AddressLibrary,
                Directions = g =>
                    Login + "\r\n\r\n" +
                    "1. On the Files tab, find the main file that covers game version " + g.RuntimeText + ".\r\n" +
                    "2. Click Manual download, then Slow download. It goes to your Downloads folder as a .zip file.\r\n" +
                    "3. Open the .zip. Inside is an F4SE folder (sometimes inside a Data folder).\r\n" +
                    "4. Copy that F4SE folder into your game's Data folder:\r\n" +
                    "     " + g.DataDir + "\r\n" +
                    "   Afterwards this file must exist: Data\\F4SE\\Plugins\\version-" + g.RuntimeText.Replace('.', '-') + "-0.bin\r\n\r\n" +
                    "Shortcut: after step 2, click \"Install from my Downloads\" below and the launcher does steps 3 and 4 for you."
            },
            new Requirement
            {
                Name = "High FPS Physics Fix",
                NexusModId = 44798,
                Installed = g => g.HasPhysicsFix,
                Status = g => g.HasPhysicsFix ? "Installed (" + g.PhysicsFixVersion + ")"
                            : g.HasOlderPhysicsFix ? "Version " + g.PhysicsFixVersion + " is too old for game " + g.RuntimeText + ". Needs 0.8.20 or newer."
                            : "Missing",
                DownloadPatterns = new[] { "High FPS Physics Fix*", "*HighFPSPhysicsFix*", "*44798*" },
                InstallFromArchive = (a, g) => Install.F4sePlugin(a, g, "HighFPSPhysicsFix.dll", "High FPS Physics Fix"),
                Directions = g =>
                    Login + "\r\n\r\n" +
                    "1. On the Files tab, download the main file (version 0.8.20 or newer; one file works for every game version).\r\n" +
                    "2. Click Manual download, then Slow download. It goes to your Downloads folder.\r\n" +
                    "3. Open the archive. Inside is a Data folder, or an F4SE folder.\r\n" +
                    "4. A Data folder: copy it into your Fallout 4 folder (" + g.Dir + ") and merge.\r\n" +
                    "   An F4SE folder: copy it into " + g.DataDir + " and merge.\r\n" +
                    "   Afterwards this file must exist: Data\\F4SE\\Plugins\\HighFPSPhysicsFix.dll\r\n" +
                    "   If you already have a HighFPSPhysicsFix.ini you changed, keep yours.\r\n\r\n" +
                    "Shortcut: after step 2, click \"Install from my Downloads\" below and the launcher does steps 3 and 4 for you (it keeps your .ini)."
            },
        };
    }
}

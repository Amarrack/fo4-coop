using System;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Web.Script.Serialization;

namespace WastelandParty.Launcher
{
    /// <summary>
    /// The launcher's own settings, in %LOCALAPPDATA%\WastelandParty\launcher.json.
    /// The Nexus API key is encrypted with Windows DPAPI for the current user, so it
    /// is useless if the file is copied to another account or PC. It never leaves this PC
    /// except in requests to api.nexusmods.com that the player starts.
    /// </summary>
    public class Settings
    {
        public string GameDir { get; set; }
        public string NexusKeyProtected { get; set; }

        // Overrides Sso.BuiltInSlug, for testing a slug Nexus has issued before a new build.
        public string NexusSsoSlug { get; set; }

        // Pin a Nexus file id when the automatic choice is wrong (0 = choose automatically).
        public int F4seFileId { get; set; }
        public int AddressLibraryFileId { get; set; }
        public int PhysicsFixFileId { get; set; }

        // Where updates of WastelandParty itself come from. Empty/0 = updates come from the installer.
        // GitHubRepo ("owner/name") only works for a public repository's releases.
        public string GitHubRepo { get; set; }
        public int NexusModId { get; set; }

        // What HKCU\Software\Classes\nxm held before the launcher borrowed it, so a crash
        // while waiting for a Nexus download can be undone on the next start.
        public bool NxmBorrowed { get; set; }
        public string NxmPrevCommand { get; set; }
        public bool NxmPrevExisted { get; set; }

        public bool CloseAfterLaunch { get; set; } = true;

        static readonly byte[] Entropy = Encoding.UTF8.GetBytes("WastelandParty.Launcher.NexusKey");

        public static string Folder
        {
            get
            {
                string dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WastelandParty");
                Directory.CreateDirectory(dir);
                return dir;
            }
        }

        static string FilePath => Path.Combine(Folder, "launcher.json");

        public static Settings Load()
        {
            try
            {
                if (File.Exists(FilePath))
                    return new JavaScriptSerializer().Deserialize<Settings>(File.ReadAllText(FilePath)) ?? new Settings();
            }
            catch (Exception e)
            {
                Log.Write("Could not read launcher.json, starting fresh: " + e.Message);
            }
            return new Settings();
        }

        public void Save()
        {
            string tmp = FilePath + ".tmp";
            File.WriteAllText(tmp, new JavaScriptSerializer().Serialize(this));
            if (File.Exists(FilePath)) File.Delete(FilePath);
            File.Move(tmp, FilePath);
        }

        [ScriptIgnore]
        public string NexusKey
        {
            get
            {
                if (string.IsNullOrEmpty(NexusKeyProtected)) return null;
                try
                {
                    byte[] raw = ProtectedData.Unprotect(Convert.FromBase64String(NexusKeyProtected), Entropy, DataProtectionScope.CurrentUser);
                    return Encoding.UTF8.GetString(raw);
                }
                catch
                {
                    return null;
                }
            }
            set
            {
                NexusKeyProtected = string.IsNullOrEmpty(value)
                    ? null
                    : Convert.ToBase64String(ProtectedData.Protect(Encoding.UTF8.GetBytes(value.Trim()), Entropy, DataProtectionScope.CurrentUser));
            }
        }
    }

    public static class Log
    {
        public static event Action<string> Line;
        static readonly object Gate = new object();

        public static string FilePath => Path.Combine(Settings.Folder, "launcher.log");

        public static void Write(string msg)
        {
            string line = DateTime.Now.ToString("HH:mm:ss") + "  " + msg;
            lock (Gate)
            {
                try { File.AppendAllText(FilePath, DateTime.Now.ToString("yyyy-MM-dd ") + line + Environment.NewLine); } catch { }
            }
            Line?.Invoke(line);
        }
    }
}

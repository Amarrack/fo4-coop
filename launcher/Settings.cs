using System;
using System.IO;
using System.Web.Script.Serialization;

namespace WastelandParty.Launcher
{
    /// <summary>The launcher's own settings, in %LOCALAPPDATA%\WastelandParty\launcher.json.</summary>
    public class Settings
    {
        public string GameDir { get; set; }

        // Where newer WastelandParty builds come from besides the copy inside the launcher.
        // "owner/name" of a public GitHub repository with releases; empty = none.
        public string GitHubRepo { get; set; }

        public bool CloseAfterLaunch { get; set; } = true;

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

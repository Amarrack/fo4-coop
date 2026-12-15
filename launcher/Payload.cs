using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net.Http;
using System.Reflection;
using System.Threading.Tasks;
using System.Web.Script.Serialization;

namespace WastelandParty.Launcher
{
    /// <summary>
    /// WastelandParty's own files travel inside the launcher (CI embeds
    /// installer\stage\Data\** as "payload/Data/..."), so the launcher installs and
    /// updates the mod by itself: a new launcher build means a new mod build.
    /// </summary>
    public static class Payload
    {
        const string Prefix = "payload/";
        static readonly Assembly Me = typeof(Payload).Assembly;

        static IEnumerable<string> Names => Me.GetManifestResourceNames().Where(n => n.StartsWith(Prefix + "Data", StringComparison.Ordinal));

        public static bool Present => Names.Any();

        public static string Version
        {
            get
            {
                using (var s = Me.GetManifestResourceStream(Prefix + "version"))
                {
                    if (s == null) return null;
                    using (var r = new StreamReader(s)) return r.ReadToEnd().Trim();
                }
            }
        }

        /// <summary>Copies the embedded mod into the game (old WastelandParty.ini kept as .ini.bak).</summary>
        public static void InstallInto(Game game)
        {
            Install.BackupIni(game);
            foreach (string name in Names)
            {
                string rel = name.Substring(Prefix.Length).Replace('\\', '/').Replace('/', Path.DirectorySeparatorChar);
                string to = Path.Combine(game.Dir, rel);
                Directory.CreateDirectory(Path.GetDirectoryName(to));
                using (var src = Me.GetManifestResourceStream(name))
                {
                    using (var dst = File.Create(to)) src.CopyTo(dst);
                }
            }
            File.WriteAllText(game.ModVersionFile, Version ?? "");
            Game.EnablePlugin();
            Log.Write("Installed WastelandParty " + Version + ".");
        }
    }

    /// <summary>A newer build from a public GitHub repository's releases, if one is set.</summary>
    public class ModUpdate
    {
        public string Version;
        public string DownloadUrl;

        public static async Task<ModUpdate> Check(Settings s, string installed)
        {
            if (string.IsNullOrWhiteSpace(s.GitHubRepo)) return null;
            using (var http = new HttpClient { Timeout = TimeSpan.FromSeconds(20) })
            {
                http.DefaultRequestHeaders.Add("User-Agent", "WastelandParty-Launcher");
                http.DefaultRequestHeaders.Add("Accept", "application/vnd.github+json");
                var resp = await http.GetAsync("https://api.github.com/repos/" + s.GitHubRepo.Trim() + "/releases/latest");
                if (!resp.IsSuccessStatusCode)
                {
                    Log.Write("No public release at github.com/" + s.GitHubRepo + " (" + (int)resp.StatusCode + ").");
                    return null;
                }
                var d = (Dictionary<string, object>)new JavaScriptSerializer().DeserializeObject(await resp.Content.ReadAsStringAsync());
                string tag = Convert.ToString(d["tag_name"]).TrimStart('v');
                var asset = (d["assets"] as IEnumerable)?.OfType<Dictionary<string, object>>()
                    .FirstOrDefault(a => Convert.ToString(a["name"]).StartsWith("WastelandParty-", StringComparison.OrdinalIgnoreCase)
                                      && Convert.ToString(a["name"]).EndsWith(".zip", StringComparison.OrdinalIgnoreCase));
                if (asset == null || string.Equals(tag, installed, StringComparison.OrdinalIgnoreCase)) return null;
                return new ModUpdate { Version = tag, DownloadUrl = Convert.ToString(asset["browser_download_url"]) };
            }
        }

        public async Task<string> Download()
        {
            string dir = Path.Combine(Settings.Folder, "downloads");
            Directory.CreateDirectory(dir);
            string dest = Path.Combine(dir, "WastelandParty-" + Version + ".zip");
            using (var http = new HttpClient { Timeout = TimeSpan.FromMinutes(10) })
            {
                http.DefaultRequestHeaders.Add("User-Agent", "WastelandParty-Launcher");
                var bytes = await http.GetByteArrayAsync(DownloadUrl);
                File.WriteAllBytes(dest, bytes);
            }
            return dest;
        }
    }
}

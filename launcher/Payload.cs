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

        static string Resource(string name)
        {
            using (var s = Me.GetManifestResourceStream(Prefix + name))
            {
                if (s == null) return null;
                using (var r = new StreamReader(s)) return r.ReadToEnd().Trim();
            }
        }

        public static string Version => Resource("version");

        static string dllHash;

        /// <summary>SHA-256 of the WastelandParty.dll inside the launcher.</summary>
        public static string DllHash
        {
            get
            {
                if (dllHash != null) return dllHash;
                string name = Names.FirstOrDefault(n => n.Replace('\\', '/').EndsWith("/WastelandParty.dll", StringComparison.OrdinalIgnoreCase));
                if (name == null) return null;
                using (var s = Me.GetManifestResourceStream(name))
                using (var sha = System.Security.Cryptography.SHA256.Create())
                    return dllHash = BitConverter.ToString(sha.ComputeHash(s));
            }
        }

        /// <summary>The game has exactly the DLL this launcher carries.</summary>
        public static bool SameDll(Game game)
        {
            string mine = DllHash, theirs = game.ModDllHash;
            return mine != null && theirs != null && mine == theirs;
        }

        /// <summary>"55370a2  built Dec 17 04:02 UTC": the build id (commit) and its time.</summary>
        public static string Describe(string version, DateTime? built)
        {
            string v = string.IsNullOrEmpty(version) ? "unknown build" : version.StartsWith("0.1.0-") ? version.Substring(6) : version;
            // UTC, so two players in different time zones see the same text for the same build.
            return built.HasValue ? v + "  built " + built.Value.ToUniversalTime().ToString("MMM d HH:mm") + " UTC" : v;
        }

        /// <summary>Commit time (UTC) of the build inside the launcher.</summary>
        public static DateTime? Built => TryParseTime(Resource("build"), out DateTime t) ? t : (DateTime?)null;

        public static bool TryParseTime(string s, out DateTime t) =>
            DateTime.TryParse((s ?? "").Trim(), System.Globalization.CultureInfo.InvariantCulture,
                System.Globalization.DateTimeStyles.AdjustToUniversal | System.Globalization.DateTimeStyles.AssumeUniversal, out t);

        /// <summary>
        /// Whether the build inside the launcher should go into the game: never over a
        /// newer build (say a newer main build the player installed some other way).
        /// </summary>
        public static bool IsNewerThan(Game game, out string why)
        {
            if (!game.HasMod) { why = "not installed"; return true; }
            if (SameDll(game) || string.Equals(game.ModVersion, Version, StringComparison.OrdinalIgnoreCase)) { why = "same build"; return false; }
            DateTime? mine = Built, theirs = game.ModBuilt;
            if (mine == null) { why = "this launcher's build has no build time"; return false; }
            if (theirs == null) { why = "installed build time unknown"; return true; }
            if (mine.Value > theirs.Value) { why = "newer"; return true; }
            why = "the installed build (" + (game.ModVersion ?? "unknown") + ", " + theirs.Value.ToString("yyyy-MM-dd HH:mm") + " UTC) is newer than this launcher's ("
                + Version + ", " + mine.Value.ToString("yyyy-MM-dd HH:mm") + " UTC)";
            return false;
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
            game.WriteModVersion(Version, Built);
            Game.EnablePlugin();
            Log.Write("Installed WastelandParty " + Version + ".");
        }
    }

    /// <summary>A newer build from a public GitHub repository's releases, if one is set.</summary>
    public class ModUpdate
    {
        public string Version;
        public string DownloadUrl;
        public DateTime? Published;

        public static async Task<ModUpdate> Check(Settings s, string installed, DateTime? installedBuilt)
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
                DateTime? published = Payload.TryParseTime(Convert.ToString(d["published_at"]), out DateTime p) ? p : (DateTime?)null;
                if (published.HasValue && installedBuilt.HasValue && published.Value <= installedBuilt.Value) return null; // never go back
                return new ModUpdate { Version = tag, DownloadUrl = Convert.ToString(asset["browser_download_url"]), Published = published };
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

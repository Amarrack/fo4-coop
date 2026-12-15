using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Linq;
using System.Net.Http;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;

namespace WastelandParty.Launcher
{
    /// <summary>Gets files from Nexus the way the player's account allows.</summary>
    public class Fetch
    {
        readonly NexusClient nexus;
        readonly NexusUser user;
        readonly Settings settings;
        readonly IProgress<double> progress;

        public Fetch(NexusClient nexus, NexusUser user, Settings settings, IProgress<double> progress)
        {
            this.nexus = nexus; this.user = user; this.settings = settings; this.progress = progress;
        }

        /// <summary>
        /// Premium: asks the API for the link and downloads it, no clicks.
        /// Free: opens the file's "Slow download" page; when the player clicks it, Nexus
        /// sends an nxm:// link back here, which unlocks the download link.
        /// </summary>
        public async Task<string> Download(NexusFile file, string what, Action<string> status, CancellationToken ct)
        {
            string url;
            if (user.IsPremium)
            {
                status("Downloading " + what + " from Nexus (Premium)...");
                url = await nexus.DownloadLink(file.ModId, file.FileId);
            }
            else
            {
                status("Click \"Slow download\" on the Nexus page that just opened (" + what + ").");
                Nxm.Borrow(settings);
                try
                {
                    var waiting = Nxm.WaitFor(file.FileId, ct);
                    Process.Start(new ProcessStartInfo(NexusClient.ModManagerDownloadPage(file.ModId, file.FileId)) { UseShellExecute = true });
                    Log.Write("Opened the Nexus page for " + file + ". Waiting for the Slow download click.");
                    var link = await waiting;
                    status("Downloading " + what + " from Nexus...");
                    url = await nexus.DownloadLink(file.ModId, file.FileId, link);
                }
                finally
                {
                    Nxm.Restore(settings);
                }
            }
            Log.Write("Downloading " + file.FileName + ".");
            return await NexusClient.DownloadTo(url, file.FileName, progress, ct);
        }
    }

    /// <summary>Where a newer WastelandParty comes from, if anywhere.</summary>
    public class ModUpdate
    {
        public string Version;
        public string DownloadUrl;     // GitHub release asset
        public NexusFile NexusFile;    // or a Nexus file

        /// <summary>
        /// Checks the configured source. Returns null when there is none or nothing new.
        /// GitHub works only for a public repository's releases; WastelandParty's repo is
        /// private for now, so the installer is the update path until it's on Nexus.
        /// </summary>
        public static async Task<ModUpdate> Check(Settings s, NexusClient nexus, string installed)
        {
            if (s.NexusModId > 0 && nexus != null)
            {
                var files = await nexus.Files(s.NexusModId);
                var newest = files.Where(f => string.Equals(f.Category, "MAIN", StringComparison.OrdinalIgnoreCase))
                                  .OrderByDescending(f => f.Uploaded).FirstOrDefault();
                if (newest != null && !string.Equals(newest.Version, installed, StringComparison.OrdinalIgnoreCase))
                    return new ModUpdate { Version = newest.Version, NexusFile = newest };
                return null;
            }
            if (!string.IsNullOrWhiteSpace(s.GitHubRepo))
            {
                using (var http = new HttpClient { Timeout = TimeSpan.FromSeconds(20) })
                {
                    http.DefaultRequestHeaders.Add("User-Agent", NexusClient.AppName);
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
            return null;
        }
    }
}

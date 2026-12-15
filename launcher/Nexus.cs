using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net.Http;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;

namespace WastelandParty.Launcher
{
    public class NexusFile
    {
        public int ModId;
        public int FileId;
        public string Name;
        public string Version;
        public string Category;
        public string FileName;
        public string Description;
        public bool IsPrimary;
        public long Uploaded;

        public override string ToString() => Name + " " + Version + " (" + FileName + ", file " + FileId + ")";
    }

    public class NexusUser
    {
        public string Name;
        public bool IsPremium;
    }

    public class NexusException : Exception
    {
        public int Status;
        public NexusException(int status, string msg) : base(msg) { Status = status; }
    }

    /// <summary>
    /// The parts of the Nexus Mods public API (v1) the launcher uses. Every call is
    /// started by the player pressing a button. Nexus's API policy:
    /// https://help.nexusmods.com/article/114-api-acceptable-use-policy
    /// </summary>
    public class NexusClient : IDisposable
    {
        public const string Game = "fallout4";
        public const int F4seModId = 42147;
        public const int AddressLibraryModId = 47327;
        public const int PhysicsFixModId = 44798;

        // Nexus asks apps to name themselves consistently in these headers.
        public const string AppName = "WastelandParty Launcher";

        static readonly string AppVersion = typeof(NexusClient).Assembly.GetName().Version.ToString(3);

        readonly HttpClient http;

        public NexusClient(string apiKey)
        {
            http = new HttpClient { BaseAddress = new Uri("https://api.nexusmods.com/v1/"), Timeout = TimeSpan.FromSeconds(30) };
            http.DefaultRequestHeaders.Add("apikey", apiKey);
            http.DefaultRequestHeaders.Add("Application-Name", AppName);
            http.DefaultRequestHeaders.Add("Application-Version", AppVersion);
            http.DefaultRequestHeaders.Add("User-Agent", AppName + "/" + AppVersion);
            http.DefaultRequestHeaders.Add("Accept", "application/json");
        }

        public void Dispose() => http.Dispose();

        static readonly JavaScriptSerializer Json = new JavaScriptSerializer { MaxJsonLength = int.MaxValue };

        async Task<object> GetJson(string path)
        {
            using (var resp = await http.GetAsync(path).ConfigureAwait(false))
            {
                string body = await resp.Content.ReadAsStringAsync().ConfigureAwait(false);
                if (!resp.IsSuccessStatusCode)
                {
                    string msg = body;
                    try
                    {
                        if (Json.DeserializeObject(body) is Dictionary<string, object> d && d.TryGetValue("message", out object m)) msg = Convert.ToString(m);
                    }
                    catch { }
                    throw new NexusException((int)resp.StatusCode, "Nexus answered " + (int)resp.StatusCode + ": " + msg);
                }
                return Json.DeserializeObject(body);
            }
        }

        static string Str(Dictionary<string, object> d, string k) => d.TryGetValue(k, out object v) && v != null ? Convert.ToString(v) : "";
        static bool Bool(Dictionary<string, object> d, string k) => d.TryGetValue(k, out object v) && v is bool b && b;
        static long Long(Dictionary<string, object> d, string k)
        {
            if (d.TryGetValue(k, out object v) && v != null && long.TryParse(Convert.ToString(v), out long n)) return n;
            return 0;
        }

        public async Task<NexusUser> Validate()
        {
            var d = (Dictionary<string, object>)await GetJson("users/validate.json").ConfigureAwait(false);
            return new NexusUser { Name = Str(d, "name"), IsPremium = Bool(d, "is_premium") };
        }

        public async Task<List<NexusFile>> Files(int modId)
        {
            var d = (Dictionary<string, object>)await GetJson("games/" + Game + "/mods/" + modId + "/files.json").ConfigureAwait(false);
            var list = new List<NexusFile>();
            if (d.TryGetValue("files", out object files) && files is IEnumerable arr)
            {
                foreach (var o in arr.OfType<Dictionary<string, object>>())
                {
                    list.Add(new NexusFile
                    {
                        ModId = modId,
                        FileId = (int)Long(o, "file_id"),
                        Name = Str(o, "name"),
                        Version = Str(o, "version"),
                        Category = Str(o, "category_name"),
                        FileName = Str(o, "file_name"),
                        Description = Str(o, "description"),
                        IsPrimary = Bool(o, "is_primary"),
                        Uploaded = Long(o, "uploaded_timestamp"),
                    });
                }
            }
            return list;
        }

        /// <summary>
        /// A CDN link for one file. Premium accounts get it straight away. Free accounts
        /// need the key and expiry from the nxm:// link that Nexus's "Slow download"
        /// button hands to the mod manager.
        /// </summary>
        public async Task<string> DownloadLink(int modId, int fileId, NxmLink nxm = null)
        {
            string path = "games/" + Game + "/mods/" + modId + "/files/" + fileId + "/download_link.json";
            if (nxm != null)
                path += "?key=" + Uri.EscapeDataString(nxm.Key) + "&expires=" + Uri.EscapeDataString(nxm.Expires);
            var arr = await GetJson(path).ConfigureAwait(false) as IEnumerable;
            var first = arr?.OfType<Dictionary<string, object>>().FirstOrDefault();
            string uri = first == null ? "" : Str(first, "URI");
            if (uri == "") throw new NexusException(0, "Nexus gave no download link for file " + fileId + ".");
            return uri;
        }

        /// <summary>The page where a free account clicks "Slow download" for one file.</summary>
        public static string ModManagerDownloadPage(int modId, int fileId) =>
            "https://www.nexusmods.com/" + Game + "/mods/" + modId + "?tab=files&file_id=" + fileId + "&nmm=1";

        public static string FilesPage(int modId) => "https://www.nexusmods.com/" + Game + "/mods/" + modId + "?tab=files";

        /// <summary>Downloads to a file in the launcher's cache, reporting 0..1 progress.</summary>
        public static async Task<string> DownloadTo(string url, string fileName, IProgress<double> progress, CancellationToken ct)
        {
            string dir = Path.Combine(Settings.Folder, "downloads");
            Directory.CreateDirectory(dir);
            string dest = Path.Combine(dir, SafeName(fileName));
            using (var http = new HttpClient { Timeout = TimeSpan.FromMinutes(30) })
            {
                http.DefaultRequestHeaders.Add("User-Agent", AppName + "/" + AppVersion);
                using (var resp = await http.GetAsync(url, HttpCompletionOption.ResponseHeadersRead, ct).ConfigureAwait(false))
                {
                    resp.EnsureSuccessStatusCode();
                    long total = resp.Content.Headers.ContentLength ?? -1;
                    using (var src = await resp.Content.ReadAsStreamAsync().ConfigureAwait(false))
                    using (var dst = File.Create(dest + ".part"))
                    {
                        var buf = new byte[1 << 16];
                        long done = 0;
                        int n;
                        while ((n = await src.ReadAsync(buf, 0, buf.Length, ct).ConfigureAwait(false)) > 0)
                        {
                            await dst.WriteAsync(buf, 0, n, ct).ConfigureAwait(false);
                            done += n;
                            if (total > 0) progress?.Report((double)done / total);
                        }
                    }
                }
            }
            if (File.Exists(dest)) File.Delete(dest);
            File.Move(dest + ".part", dest);
            return dest;
        }

        static string SafeName(string name)
        {
            foreach (char c in Path.GetInvalidFileNameChars()) name = name.Replace(c, '_');
            return name;
        }

        // ---------- choosing the right file ----------

        static readonly string[] Retired = { "OLD_VERSION", "ARCHIVED", "DELETED", "REMOVED" };

        /// <summary>
        /// Picks the file of a requirement that matches the game runtime ("1.11.240"):
        /// current files only, the runtime named in the file's name, description or
        /// file name first, then main files, then the newest. A pinned id wins.
        /// </summary>
        public static NexusFile Choose(List<NexusFile> files, string runtime, int pinnedId, string[] extensions)
        {
            if (pinnedId > 0)
            {
                var pinned = files.FirstOrDefault(f => f.FileId == pinnedId);
                if (pinned != null) return pinned;
            }
            var tokens = runtime == null ? new string[0] : new[] { runtime, runtime.Replace('.', '_'), runtime.Replace('.', '-') };
            return files
                .Where(f => !Retired.Contains(f.Category.ToUpperInvariant()))
                .Where(f => extensions.Any(e => f.FileName.EndsWith(e, StringComparison.OrdinalIgnoreCase)))
                .OrderByDescending(f => MentionsRuntime(f, tokens))
                .ThenByDescending(f => string.Equals(f.Category, "MAIN", StringComparison.OrdinalIgnoreCase))
                .ThenByDescending(f => f.IsPrimary)
                .ThenByDescending(f => f.Uploaded)
                .FirstOrDefault();
        }

        public static bool MentionsRuntime(NexusFile f, string[] tokens)
        {
            string text = f.Name + " " + f.Description + " " + f.FileName + " " + f.Version;
            return tokens.Any(t => text.IndexOf(t, StringComparison.OrdinalIgnoreCase) >= 0);
        }
    }
}

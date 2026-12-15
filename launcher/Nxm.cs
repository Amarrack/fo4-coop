using System;
using System.Collections.Concurrent;
using System.IO;
using System.IO.Pipes;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32;

namespace WastelandParty.Launcher
{
    /// <summary>nxm://fallout4/mods/42147/files/12345?key=...&amp;expires=...&amp;user_id=...</summary>
    public class NxmLink
    {
        public string Game;
        public int ModId;
        public int FileId;
        public string Key;
        public string Expires;

        public static NxmLink Parse(string url)
        {
            if (url == null || !url.StartsWith("nxm://", StringComparison.OrdinalIgnoreCase)) return null;
            try
            {
                var u = new Uri(url);
                string[] seg = u.AbsolutePath.Trim('/').Split('/');
                if (seg.Length < 4 || seg[0] != "mods" || seg[2] != "files") return null;
                var link = new NxmLink { Game = u.Host, ModId = int.Parse(seg[1]), FileId = int.Parse(seg[3]) };
                foreach (string pair in u.Query.TrimStart('?').Split('&'))
                {
                    int eq = pair.IndexOf('=');
                    if (eq < 0) continue;
                    string k = pair.Substring(0, eq), v = Uri.UnescapeDataString(pair.Substring(eq + 1));
                    if (k == "key") link.Key = v;
                    else if (k == "expires") link.Expires = v;
                }
                return link;
            }
            catch { return null; }
        }
    }

    /// <summary>
    /// Receives nxm:// links. The launcher becomes the nxm handler only while it waits
    /// for a "Slow download" click, and puts back whatever was there before (Vortex,
    /// MO2 or nothing), so it doesn't take over the player's mod manager.
    /// The browser starts a second copy of the launcher with the link; that copy passes
    /// it to the running one over a named pipe and exits.
    /// </summary>
    public static class Nxm
    {
        public const string PipeName = "WastelandPartyLauncher-nxm";
        const string ClassKey = @"Software\Classes\nxm";
        const string CommandKey = @"Software\Classes\nxm\shell\open\command";

        static readonly ConcurrentDictionary<int, TaskCompletionSource<NxmLink>> Waiting = new ConcurrentDictionary<int, TaskCompletionSource<NxmLink>>();

        public static void Borrow(Settings s)
        {
            if (!s.NxmBorrowed)
            {
                using (var cmd = Registry.CurrentUser.OpenSubKey(CommandKey))
                {
                    s.NxmPrevExisted = cmd != null;
                    s.NxmPrevCommand = cmd?.GetValue("") as string;
                }
                s.NxmBorrowed = true;
                s.Save();
            }
            string exe = System.Reflection.Assembly.GetExecutingAssembly().Location;
            using (var k = Registry.CurrentUser.CreateSubKey(ClassKey))
            {
                k.SetValue("", "URL:Nexus Mods download");
                k.SetValue("URL Protocol", "");
            }
            using (var k = Registry.CurrentUser.CreateSubKey(CommandKey))
                k.SetValue("", "\"" + exe + "\" \"%1\"");
            Log.Write("Listening for Nexus downloads (nxm links) until they arrive.");
        }

        public static void Restore(Settings s)
        {
            if (!s.NxmBorrowed) return;
            try
            {
                if (s.NxmPrevExisted)
                {
                    using (var k = Registry.CurrentUser.CreateSubKey(CommandKey))
                        k.SetValue("", s.NxmPrevCommand ?? "");
                }
                else
                {
                    Registry.CurrentUser.DeleteSubKeyTree(ClassKey, false);
                }
                Log.Write("Gave nxm links back to " + (s.NxmPrevExisted ? "your mod manager." : "nobody (no handler was set before)."));
            }
            catch (Exception e)
            {
                Log.Write("Could not restore the nxm handler: " + e.Message);
            }
            s.NxmBorrowed = false;
            s.NxmPrevCommand = null;
            s.Save();
        }

        /// <summary>Waits for the nxm link of one Nexus file.</summary>
        public static Task<NxmLink> WaitFor(int fileId, CancellationToken ct)
        {
            var tcs = Waiting.GetOrAdd(fileId, _ => new TaskCompletionSource<NxmLink>(TaskCreationOptions.RunContinuationsAsynchronously));
            ct.Register(() => { tcs.TrySetCanceled(); Waiting.TryRemove(fileId, out _); });
            return tcs.Task;
        }

        public static void Deliver(string url)
        {
            var link = NxmLink.Parse(url);
            if (link == null) { Log.Write("Ignored a link that is not a Nexus download: " + url); return; }
            if (Waiting.TryRemove(link.FileId, out var tcs)) tcs.TrySetResult(link);
            else Log.Write("Got a Nexus link for file " + link.FileId + ", which the launcher is not waiting for. Ignored it.");
        }

        public static void StartServer(CancellationToken ct)
        {
            var t = new Thread(() =>
            {
                while (!ct.IsCancellationRequested)
                {
                    try
                    {
                        using (var server = new NamedPipeServerStream(PipeName, PipeDirection.In, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous))
                        {
                            server.WaitForConnectionAsync(ct).Wait(ct);
                            using (var r = new StreamReader(server, Encoding.UTF8))
                                Deliver(r.ReadToEnd().Trim());
                        }
                    }
                    catch (OperationCanceledException) { return; }
                    catch (AggregateException) when (ct.IsCancellationRequested) { return; }
                    catch (Exception e) { Log.Write("nxm listener: " + e.Message); Thread.Sleep(500); }
                }
            }) { IsBackground = true, Name = "nxm listener" };
            t.Start();
        }

        /// <summary>Second copy of the launcher: hand the link to the first one.</summary>
        public static bool SendToRunning(string url)
        {
            try
            {
                using (var client = new NamedPipeClientStream(".", PipeName, PipeDirection.Out))
                {
                    client.Connect(3000);
                    var bytes = Encoding.UTF8.GetBytes(url);
                    client.Write(bytes, 0, bytes.Length);
                }
                return true;
            }
            catch { return false; }
        }
    }
}

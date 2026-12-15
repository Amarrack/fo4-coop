using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net.WebSockets;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;

namespace WastelandParty.Launcher
{
    /// <summary>
    /// "Log in with Nexus", the way Vortex does it: the launcher opens a websocket to
    /// Nexus's SSO service, opens nexusmods.com/sso in the browser, the player clicks
    /// Authorise there, and Nexus sends the launcher an API key for this app over the
    /// socket. The player can revoke it on the Nexus site at any time.
    ///
    /// It needs an application slug that Nexus issues when it registers the app
    /// (https://help.nexusmods.com/article/114-api-acceptable-use-policy). Until then
    /// <see cref="Slug"/> is empty and the launcher asks for a personal API key instead.
    /// Another app's slug must never be used: Nexus forbids impersonating apps.
    /// </summary>
    public static class Sso
    {
        /// <summary>Fill in once Nexus has registered WastelandParty and issued its slug.</summary>
        public const string BuiltInSlug = "";

        public static string Slug(Settings s) =>
            !string.IsNullOrWhiteSpace(s.NexusSsoSlug) ? s.NexusSsoSlug.Trim() : BuiltInSlug;

        const string SocketUrl = "wss://sso.nexusmods.com";
        const string PageUrl = "https://www.nexusmods.com/sso";

        static readonly JavaScriptSerializer Json = new JavaScriptSerializer();

        /// <summary>Returns the API key the player approved in the browser.</summary>
        public static async Task<string> Login(string slug, CancellationToken ct)
        {
            string id = Guid.NewGuid().ToString();
            string token = null;
            bool pageOpened = false;
            using (var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct))
            {
                timeout.CancelAfter(TimeSpan.FromMinutes(10));
                int failures = 0;
                while (true)
                {
                    timeout.Token.ThrowIfCancellationRequested();
                    try
                    {
                        using (var ws = new ClientWebSocket())
                        {
                            ws.Options.KeepAliveInterval = TimeSpan.FromSeconds(20);
                            ws.Options.SetRequestHeader("User-Agent", NexusClient.AppName);
                            await ws.ConnectAsync(new Uri(SocketUrl), timeout.Token);
                            await Send(ws, new Dictionary<string, object> { { "id", id }, { "token", token }, { "protocol", 2 } }, timeout.Token);
                            while (ws.State == WebSocketState.Open)
                            {
                                var msg = await Receive(ws, timeout.Token);
                                if (msg == null) break;
                                failures = 0;
                                if (!(msg.TryGetValue("success", out object ok) && ok is bool b && b))
                                    throw new IOException("Nexus login failed: " + (msg.TryGetValue("error", out object err) ? err : "unknown error"));
                                var data = msg.TryGetValue("data", out object d) ? d as Dictionary<string, object> : null;
                                if (data == null) continue;
                                if (data.TryGetValue("connection_token", out object t) && t != null)
                                {
                                    token = Convert.ToString(t);
                                    if (!pageOpened)
                                    {
                                        pageOpened = true;
                                        string url = PageUrl + "?id=" + Uri.EscapeDataString(id) + "&application=" + Uri.EscapeDataString(slug);
                                        Log.Write("Opened Nexus in the browser to log in. Waiting for Authorise.");
                                        Process.Start(new ProcessStartInfo(url) { UseShellExecute = true });
                                    }
                                }
                                if (data.TryGetValue("api_key", out object key) && key != null && Convert.ToString(key) != "")
                                {
                                    try { await ws.CloseAsync(WebSocketCloseStatus.NormalClosure, "done", CancellationToken.None); } catch { }
                                    Log.Write("Nexus login approved.");
                                    return Convert.ToString(key);
                                }
                            }
                        }
                    }
                    catch (Exception e) when (!(e is OperationCanceledException) && !(e is IOException) && ++failures < 5)
                    {
                        Log.Write("Nexus login connection dropped (" + e.Message + "), reconnecting.");
                    }
                    // The socket closed before the key came: reconnect with the token so the approval still arrives.
                    await Task.Delay(TimeSpan.FromSeconds(2), timeout.Token);
                }
            }
        }

        static Task Send(ClientWebSocket ws, object o, CancellationToken ct)
        {
            var bytes = Encoding.UTF8.GetBytes(Json.Serialize(o));
            return ws.SendAsync(new ArraySegment<byte>(bytes), WebSocketMessageType.Text, true, ct);
        }

        static async Task<Dictionary<string, object>> Receive(ClientWebSocket ws, CancellationToken ct)
        {
            var buf = new byte[8192];
            using (var ms = new MemoryStream())
            {
                WebSocketReceiveResult r;
                do
                {
                    r = await ws.ReceiveAsync(new ArraySegment<byte>(buf), ct);
                    if (r.MessageType == WebSocketMessageType.Close) return null;
                    ms.Write(buf, 0, r.Count);
                } while (!r.EndOfMessage);
                return Json.DeserializeObject(Encoding.UTF8.GetString(ms.ToArray())) as Dictionary<string, object>;
            }
        }
    }
}

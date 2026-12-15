using System;
using System.Net;
using System.Threading;
using System.Windows.Forms;

namespace WastelandParty.Launcher
{
    static class Program
    {
        [STAThread]
        static int Main(string[] args)
        {
            string nxm = args.Length > 0 && args[0].StartsWith("nxm://", StringComparison.OrdinalIgnoreCase) ? args[0] : null;

            using (var single = new Mutex(true, @"Local\WastelandPartyLauncher", out bool first))
            {
                if (!first)
                {
                    // The browser started us with a Nexus link: hand it to the launcher that is waiting for it.
                    if (nxm != null && Nxm.SendToRunning(nxm)) return 0;
                    if (nxm == null)
                    {
                        MessageBox.Show("The WastelandParty launcher is already open.", "WastelandParty", MessageBoxButtons.OK, MessageBoxIcon.Information);
                        return 0;
                    }
                }

                ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Log.Write("Launcher " + typeof(Program).Assembly.GetName().Version.ToString(3) + " started" + (nxm != null ? " with a Nexus link" : "") + ".");
                Application.Run(new MainForm(Settings.Load(), nxm));
                return 0;
            }
        }
    }
}

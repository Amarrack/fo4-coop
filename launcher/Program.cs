using System;
using System.Net;
using System.Threading;
using System.Windows.Forms;

namespace WastelandParty.Launcher
{
    static class Program
    {
        public const string ElevatedArg = "--elevated";

        [STAThread]
        static int Main(string[] args)
        {
            using (var single = new Mutex(true, @"Local\WastelandPartyLauncher", out bool first))
            {
                // Restarted as administrator: the copy that started us is still closing.
                if (!first && Array.IndexOf(args, ElevatedArg) >= 0)
                {
                    try { first = single.WaitOne(TimeSpan.FromSeconds(15)); }
                    catch (AbandonedMutexException) { first = true; }
                }
                if (!first)
                {
                    MessageBox.Show("The WastelandParty launcher is already open.", "WastelandParty", MessageBoxButtons.OK, MessageBoxIcon.Information);
                    return 0;
                }
                ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Log.Write("Launcher started. It carries WastelandParty " + (Payload.Version ?? "(none: built without the mod)") + ".");
                Application.Run(new MainForm(Settings.Load()));
                return 0;
            }
        }
    }
}

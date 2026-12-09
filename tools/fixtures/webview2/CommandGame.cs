using System;
using System.Drawing;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows.Forms;
using Microsoft.Web.WebView2.Core;
using Microsoft.Web.WebView2.WinForms;

internal static class CommandGame
{
    [DllImport("user32.dll")]
    private static extern bool SetProcessDpiAwarenessContext(IntPtr value);

    [STAThread]
    private static int Main(string[] args)
    {
        if (args.Length != 2) return 2;
        SetProcessDpiAwarenessContext(new IntPtr(-4));
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        string folder = Path.GetFullPath(args[0]);
        string page = File.ReadAllText(args[1]);
        var form = new Form { Text = "VN WebView2 Command Game", AutoScaleMode = AutoScaleMode.None,
            StartPosition = FormStartPosition.Manual, Location = new Point(750, 470), ClientSize = new Size(720, 500) };
        var view = new WebView2 { Dock = DockStyle.Fill };
        var strip = new Label { Dock = DockStyle.Top, Height = 44, Text = "Command game",
            BackColor = Color.FromArgb(133, 40, 109), ForeColor = Color.White };
        form.Controls.Add(view);
        form.Controls.Add(strip);
        // A native HUD can sit above the browser while both are in the same game.
        var status = new Button { Text = "Status", Location = new Point(478, 102), Size = new Size(108, 38) };
        form.Controls.Add(status);
        status.BringToFront();
        status.MouseDown += (s, e) => RecordButton(folder, "native-down", e.Location);
        status.MouseUp += (s, e) => RecordButton(folder, "native-up", e.Location);
        status.Click += (s, e) => RecordButton(folder, "native-click", status.PointToClient(Control.MousePosition));
        form.Shown += async delegate
        {
            try
            {
                var env = await CoreWebView2Environment.CreateAsync(null, Path.Combine(folder, "profile"));
                await view.EnsureCoreWebView2Async(env);
                view.CoreWebView2.Settings.AreDefaultContextMenusEnabled = false;
                view.CoreWebView2.WebMessageReceived += (sender, entry) =>
                    File.AppendAllText(Path.Combine(folder,"scene.jsonl"), entry.WebMessageAsJson + Environment.NewLine);
                view.NavigateToString(page);
            }
            catch (Exception e)
            {
                File.WriteAllText(Path.Combine(folder, "startup-error.txt"), e.ToString());
                form.Close();
            }
        };
        Application.Run(form);
        return 0;
    }

    private static void RecordButton(string directory, string action, Point local)
    {
        File.AppendAllText(Path.Combine(directory, "scene.jsonl"), String.Format(
            "{{\"event\":\"{0}\",\"x\":{1},\"y\":{2}}}\n", action, local.X, local.Y));
    }
}

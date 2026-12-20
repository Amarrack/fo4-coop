using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Linq;
using System.Windows.Forms;

namespace WastelandParty.Launcher
{
    /// <summary>
    /// An original retro-terminal look: green phosphor on near-black, faint scanlines,
    /// a monospace system font (Consolas). No game logos, art or fonts are used.
    /// </summary>
    public static class Theme
    {
        public static readonly Color Bg = Color.FromArgb(6, 16, 9);
        public static readonly Color Panel = Color.FromArgb(10, 28, 15);
        public static readonly Color Scan = Color.FromArgb(9, 24, 13);
        public static readonly Color Green = Color.FromArgb(70, 255, 120);
        public static readonly Color Dim = Color.FromArgb(32, 160, 72);
        public static readonly Color Faint = Color.FromArgb(22, 92, 44);
        public static readonly Color Amber = Color.FromArgb(255, 186, 64);
        public static readonly Color Red = Color.FromArgb(255, 92, 72);
        public static readonly Color Hover = Color.FromArgb(18, 70, 34);

        static string Mono =>
            new[] { "Consolas", "Lucida Console", "Courier New" }
                .FirstOrDefault(n => FontFamily.Families.Any(f => f.Name == n)) ?? FontFamily.GenericMonospace.Name;

        public static Font Body => new Font(Mono, 10f);
        public static Font Small => new Font(Mono, 8.75f);
        public static Font Section => new Font(Mono, 10f, FontStyle.Bold);
        public static Font Title => new Font(Mono, 22f, FontStyle.Bold);
        public static Font Big => new Font(Mono, 14f, FontStyle.Bold);

        /// <summary>Background with scanlines, for forms and panels.</summary>
        public static void PaintScanlines(Graphics g, Rectangle r)
        {
            g.Clear(Bg);
            using (var p = new Pen(Scan))
                for (int y = r.Top; y < r.Bottom; y += 3) g.DrawLine(p, r.Left, y, r.Right, y);
            // a soft glow in the middle, like a CRT
            using (var path = new GraphicsPath())
            {
                path.AddEllipse(r.Left - r.Width / 4, r.Top - r.Height / 4, r.Width * 3 / 2, r.Height * 3 / 2);
                using (var b = new PathGradientBrush(path) { CenterColor = Color.FromArgb(28, 70, 255, 120), SurroundColors = new[] { Color.FromArgb(0, 0, 0, 0) } })
                    g.FillRectangle(b, r);
            }
        }

        public static Button Button(string text, bool big = false)
        {
            var b = new Button
            {
                Text = text,
                AutoSize = true,
                FlatStyle = FlatStyle.Flat,
                ForeColor = Green,
                BackColor = Bg,
                Font = big ? Big : Body,
                Cursor = Cursors.Hand,
                Padding = big ? new Padding(18, 4, 18, 4) : new Padding(4, 0, 4, 0),
                UseVisualStyleBackColor = false,
            };
            b.FlatAppearance.BorderColor = big ? Green : Dim;
            b.FlatAppearance.BorderSize = big ? 2 : 1;
            b.FlatAppearance.MouseOverBackColor = Hover;
            b.FlatAppearance.MouseDownBackColor = Faint;
            return b;
        }

        public static Label Text(string text, Font font = null, Color? color = null) => new Label
        {
            Text = text,
            AutoSize = true,
            BackColor = Color.Transparent,
            ForeColor = color ?? Green,
            Font = font ?? Body,
        };

        /// <summary>Dark, green text boxes; flat buttons; transparent labels: for dialogs.</summary>
        public static void Apply(Control root)
        {
            root.BackColor = Bg;
            root.ForeColor = Green;
            root.Font = Body;
            foreach (Control c in root.Controls) ApplyChild(c);
        }

        static void ApplyChild(Control c)
        {
            switch (c)
            {
                case TextBox t:
                    t.BackColor = Panel; t.ForeColor = Green; t.BorderStyle = BorderStyle.FixedSingle; t.Font = Body;
                    break;
                case Button b:
                    b.FlatStyle = FlatStyle.Flat; b.ForeColor = Green; b.BackColor = Bg; b.Font = Body; b.UseVisualStyleBackColor = false;
                    b.FlatAppearance.BorderColor = Dim; b.FlatAppearance.MouseOverBackColor = Hover; b.Cursor = Cursors.Hand;
                    break;
                case LinkLabel l:
                    l.LinkColor = Dim; l.ActiveLinkColor = Green; l.VisitedLinkColor = Dim; l.BackColor = Color.Transparent; l.Font = Small;
                    break;
                case Label l:
                    l.BackColor = Color.Transparent; if (l.ForeColor == SystemColors.ControlText) l.ForeColor = Green; l.Font = Body;
                    break;
                default:
                    c.BackColor = Color.Transparent; c.ForeColor = Green;
                    break;
            }
            foreach (Control k in c.Controls) ApplyChild(k);
        }
    }

    /// <summary>
    /// The form background: scanlines and glow, drawn once into a bitmap per window size.
    /// Transparent child controls copy from it, so nothing is recomputed while the
    /// window repaints, and WS_EX_COMPOSITED paints the whole window in one go, which
    /// stops child controls from flickering on Windows.
    /// </summary>
    public class TerminalForm : Form
    {
        Bitmap background;

        public TerminalForm()
        {
            DoubleBuffered = true;
            SetStyle(ControlStyles.OptimizedDoubleBuffer | ControlStyles.AllPaintingInWmPaint, true);
            BackColor = Theme.Bg;
            ForeColor = Theme.Green;
            Font = Theme.Body;
            BackgroundImageLayout = ImageLayout.None;
        }

        protected override CreateParams CreateParams
        {
            get
            {
                var cp = base.CreateParams;
                cp.ExStyle |= 0x02000000; // WS_EX_COMPOSITED
                return cp;
            }
        }

        protected override void OnSizeChanged(EventArgs e)
        {
            base.OnSizeChanged(e);
            if (ClientSize.Width <= 0 || ClientSize.Height <= 0) return;
            if (background != null && background.Size == ClientSize) return;
            var old = background;
            background = new Bitmap(ClientSize.Width, ClientSize.Height);
            using (var g = Graphics.FromImage(background)) Theme.PaintScanlines(g, new Rectangle(Point.Empty, ClientSize));
            BackgroundImage = background;
            old?.Dispose();
        }
    }

    /// <summary>A status badge like [  OK  ] / [MISSING] / [UPDATE], boxed in its colour.</summary>
    public class Badge : Control
    {
        public Badge()
        {
            SetStyle(ControlStyles.SupportsTransparentBackColor | ControlStyles.OptimizedDoubleBuffer | ControlStyles.AllPaintingInWmPaint | ControlStyles.UserPaint, true);
            BackColor = Color.Transparent;
            Font = Theme.Section;
            Size = new Size(112, 24);
            Margin = new Padding(3, 5, 10, 3);
        }

        public void Set(string text, Color color)
        {
            if (Text == text && ForeColor == color) return;
            Text = text; ForeColor = color; Invalidate();
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var r = new Rectangle(0, 0, Width - 1, Height - 1);
            using (var fill = new SolidBrush(Color.FromArgb(40, ForeColor)))
                e.Graphics.FillRectangle(fill, r);
            using (var pen = new Pen(ForeColor))
                e.Graphics.DrawRectangle(pen, r);
            TextRenderer.DrawText(e.Graphics, Text, Font, r, ForeColor, TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter);
        }
    }

    /// <summary>A heading line: "── REQUIREMENTS ─────────".</summary>
    public class Rule : Control
    {
        public Rule(string text)
        {
            SetStyle(ControlStyles.SupportsTransparentBackColor | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.ResizeRedraw, true);
            BackColor = Color.Transparent;
            Text = text;
            Font = Theme.Section;
            ForeColor = Theme.Dim;
            Height = 28;
            Dock = DockStyle.Fill;
            Margin = new Padding(0, 10, 0, 2);
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var size = TextRenderer.MeasureText(e.Graphics, Text, Font);
            int y = Height / 2;
            using (var pen = new Pen(Theme.Faint))
            {
                e.Graphics.DrawLine(pen, 0, y, 10, y);
                e.Graphics.DrawLine(pen, 18 + size.Width, y, Width, y);
            }
            TextRenderer.DrawText(e.Graphics, Text, Font, new Point(12, y - size.Height / 2), ForeColor);
        }
    }
}

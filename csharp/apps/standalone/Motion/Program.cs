// =====================================================================
//  Motion.mex  --  independent motion / effects laboratory.
//  See Controls.mex for the shared App.Main contract notes.
// =====================================================================
using NexOS.Forms;

namespace App
{
    public static class Main
    {
        static int sliderPct, grainOn, seed;
        static int rx, ry, rw, rh;
        static NexOS.Forms.App cur = new NexOS.Forms.App();

        public static void Init(int appId)
        {
            Anim.Init();
            UiBuf.Init();
            T.Apply(T.Light);
            T.SetGlass(0);
            T.SetEdgeFx(1);
            NexOS.Forms.App.Current = cur;
            sliderPct = 62; grainOn = 0; seed = 3;
        }

        public static void WndPaint(int x, int y, int w, int h)
        {
            T.Sync();
            rx = x; ry = y; rw = w; rh = h;
            Gfx.FillRound(x, y, w, h, 8, T.CardAlt());
            Render(x, y, w, h);
        }

        static void Render(int x, int y, int w, int h)
        {
            Wx.Divider(x + 8, y + 4, w - 16, "Motion / Trig / Draw 动效");
            int sx = x + 56, sy = y + 66;
            Wx.Spinner(sx, sy, 24, Motion.Spin(1400, 1));
            Wx.Gauge(x + w - 68, sy, 38, sliderPct, "负载");
            Tx.Center(x + 8, sy + 34, w - 16,
                      U.Cat("phase ", U.I(Motion.Phase(1400, 0)),
                            "   wave ", U.I(Motion.Wave(2200, 2))), T.TextSub());

            int fy = y + 112;
            Draw.GradientH(x + 8, fy, w - 16, 24, T.AccentLo(), T.AccentHi());
            W.Edge(x + 8, fy, w - 16, 24, 6, 30, T.BorderStrong());
            Draw.Checker(x + 8, fy + 32, 88, 36, 8, T.CardAlt(), T.Track());
            Draw.DashH(x + 106, fy + 42, w - 130, T.Accent(), 8, 5);
            Draw.Arc(x + 58, fy + 100, 30, 200, 340, T.Accent());
            Draw.Ripple(x + w - 64, fy + 100, 26, T.AccentHi(), 60);
            Draw.Arrow(x + 128, fy + 94, 0, 20, T.Accent());
            Draw.Cross(x + 176, fy + 100, 7, T.TextSub());

            Wx.Divider(x + 8, fy + 136, w - 16, "液态玻璃 / Liquid Glass");
            if (T.GlassOn() != 0)
                W.GlassCard(x + 8, fy + 160, w - 16, 64);
            else {
                Gfx.FillRound(x + 8, fy + 160, w - 16, 64, 10,
                              U.LerpColor(T.Card(), T.Accent(), 200));
                Gfx.DrawLine(x + 22, fy + 162, x + w - 22, fy + 162, T.White());
                W.Edge(x + 8, fy + 160, w - 16, 64, 10, 2, T.BorderStrong());
            }
            Tx.Shade(x + 20, fy + 170, "Gfx.Glass 背景模糊 + 高光",
                     T.Text(), (uint)0x000000, 1);
            Gfx.Text(x + 20, fy + 192, "t 主题  g 玻璃  f 特效  n 颗粒", T.TextSub());
            if (grainOn != 0)
                Draw.Noise(x + 8, fy + 160, w - 16, 64, 8, seed, T.AccentHi());

            Wx.KeyCap(x + 8, fy + 236, 32, "t");
            Wx.KeyCap(x + 46, fy + 236, 32, "g");
            Wx.KeyCap(x + 84, fy + 236, 32, "p");
            Wx.KeyCap(x + 122, fy + 236, 32, "b");
            Gfx.Text(x + 166, fy + 244, "n 颗粒  p 自检", T.TextSub());
            if (h > fy - y + 290)
                Wx.EmptyState(x + 8, fy + 276, w - 16, 38,
                              "Wx.EmptyState / 全部由 UI API 绘制");
        }

        public static void WndClick(int mx, int my)
        {
            int x = rx, y = ry, w = rw;
            int gv = Hit.Gauge(mx, my, x + w - 68, y + 66, 38);
            if (gv >= 0) { sliderPct = gv; return; }
            if (Hit.In(mx, my, x + 8, y + 290, w - 16, 64)) {
                grainOn = grainOn != 0 ? 0 : 1; return;
            }
        }

        public static int WndKey(int ch)
        {
            if (ch == 'n' || ch == 'N') { grainOn = grainOn != 0 ? 0 : 1; return 1; }
            return 0;
        }
        public static int WndDrag(int x, int y, int phase) { return 0; }
        public static string WndTitle() { return "动效实验室 / Motion"; }
    }
}

// =====================================================================
//  Settings.mex  --  independent appearance settings application.
//  Writes the SHARED look (theme / glass / edge-FX / power-save) into the
//  native globals; every other app re-syncs it via T.Sync() each frame, so
//  a change here is reflected across the whole desktop instantly.
//  See Controls.mex for the shared App.Main contract notes.
// =====================================================================
using NexOS.Forms;

namespace App
{
    public static class Main
    {
        static int tabSel, segSel, grainOn;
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
            tabSel = 0; segSel = 1; grainOn = 0;
        }

        public static void WndPaint(int x, int y, int w, int h)
        {
            T.Sync();
            rx = x; ry = y; rw = w; rh = h;
            Gfx.FillRound(x, y, w, h, 8, T.CardAlt());
            Draw(x, y, w, h);
        }

        static void Draw(int x, int y, int w, int h)
        {
            Wx.Divider(x + 8, y + 4, w - 16, "主题 / Theme  (t 或 1..4)");
            int tw = Lay.RowW(w - 16, 4, 8);
            int cur = T.Current();
            Wx.Tab(x + 8 + (tw + 8) * 0, y + 30, tw, 28, "浅色", cur == T.Light ? 1 : 0);
            Wx.Tab(x + 8 + (tw + 8) * 1, y + 30, tw, 28, "暗色", cur == T.Dark  ? 1 : 0);
            Wx.Tab(x + 8 + (tw + 8) * 2, y + 30, tw, 28, "海洋", cur == T.Ocean ? 1 : 0);
            Wx.Tab(x + 8 + (tw + 8) * 3, y + 30, tw, 28, "玫瑰", cur == T.Rose  ? 1 : 0);

            Wx.Divider(x + 8, y + 70, w - 16, "显示效果 / Effects");
            Wx.SwitchRow(x + 8, y + 98, w - 16, "液态玻璃 Gfx.Glass", T.GlassOn());
            Wx.SwitchRow(x + 8, y + 130, w - 16, "边缘动画 W.Edge", T.EdgeFxOn());
            Wx.SwitchRow(x + 8, y + 162, w - 16, "省电模式 (关闭持续动画)", Host.GetPerf());
            Wx.SwitchRow(x + 8, y + 194, w - 16, "玻璃颗粒 Draw.Noise", grainOn);

            Wx.Divider(x + 8, y + 262, w - 16, "Layout / Segment");
            Wx.Segment(x + 8, y + 290, w / 2, 22, segSel, 4);
            Gfx.Text(x + w / 2 + 16, y + 290,
                     U.Cat("[ ] seg=", U.I(segSel)), T.TextSub());
            Wx.KeyCap(x + 8, y + 322, 32, "w");
            Wx.KeyCap(x + 46, y + 322, 32, "p");
            Wx.KeyCap(x + 84, y + 322, 32, "s");
            Gfx.Text(x + 128, y + 330, "w 壁纸  p 自检  s 缩放", T.TextSub());
            if (h > 380)
                Tx.Clip(x + 8, y + 362, w - 16,
                        U.Cat("缩放=", U.I(Btn.PressScale()),
                              "%  |  壁纸=", U.I(Desk.WallMode())),
                        T.TextSub());
        }

        public static void WndClick(int mx, int my)
        {
            int x = rx, y = ry, w = rw;
            int ti = Hit.Index(mx, my, x + 8, y + 30, w - 16, 28, 4, 8, 1);
            if (ti >= 0) {
                if (ti == 0) T.Apply(T.Light);
                else if (ti == 1) T.Apply(T.Dark);
                else if (ti == 2) T.Apply(T.Ocean);
                else if (ti == 3) T.Apply(T.Rose);
                Host.WallInvalid();
                return;
            }
            int sy = y + 98;
            for (int r = 0; r < 4; r++) {
                if (Hit.In(mx, my, x + 8, sy + r * 32, w - 16, 26)) {
                    if (r == 0) { T.SetGlass(T.GlassOn() != 0 ? 0 : 1); Host.WallInvalid(); }
                    else if (r == 1) { T.SetEdgeFx(T.EdgeFxOn() != 0 ? 0 : 1); Host.WallInvalid(); }
                    else if (r == 2) { Host.SetPerf(Host.GetPerf() != 0 ? 0 : 1); }
                    else { grainOn = grainOn != 0 ? 0 : 1; }
                    return;
                }
            }
            if (Hit.In(mx, my, x + 8, y + 290, w / 2, 22)) {
                segSel = Hit.Pct(mx, x + 8, w / 2) * 4 / 100;
                if (segSel > 3) segSel = 3;
            }
        }

        public static int WndKey(int ch)
        {
            if (ch == 'n' || ch == 'N') { grainOn = grainOn != 0 ? 0 : 1; return 1; }
            if (ch == '[') { segSel--; if (segSel < 0) segSel = 0; return 1; }
            if (ch == ']') { segSel++; if (segSel > 3) segSel = 3; return 1; }
            return 0;
        }

        public static int WndDrag(int x, int y, int phase) { return 0; }
        public static string WndTitle() { return "外观设置 / Settings"; }
    }
}

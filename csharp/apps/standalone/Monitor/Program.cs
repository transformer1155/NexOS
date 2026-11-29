// =====================================================================
//  Monitor.mex  --  independent system monitor application.
//  See Controls.mex for the shared App.Main contract notes.
// =====================================================================
using NexOS.Forms;

namespace App
{
    public static class Main
    {
        static int chartLine, seed;
        static int rx, ry, rw, rh;
        static int mySlot;                       // this app's CLR slot (1..6)
        static NexOS.Forms.App cur = new NexOS.Forms.App();

        public static void Init(int appId)
        {
            Anim.Init();
            UiBuf.Init();
            T.Apply(T.Light);
            T.SetGlass(0);
            T.SetEdgeFx(1);
            NexOS.Forms.App.Current = cur;
            chartLine = 0; seed = 3;
            mySlot = appId + 1;
            UiBuf.Fill(12, 18, 9, seed);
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
            Wx.Divider(x + 8, y + 4, w - 16, "UiBuf / Draw.Chart / SysInfo");
            Wx.Stat(x + 8, y + 28, w - 16, 74, "帧率 / FPS",
                    U.I(SysInfo.Fps()), 0);
            int ch = h - 220;
            if (ch < 60) ch = 60;
            Draw.Chart(x + 8, y + 112, w - 16, ch, T.Accent(), chartLine);
            Wx.Legend(x + 8, y + 120 + ch, T.Accent(),
                      chartLine != 0 ? "Spark 折线" : "Bars 柱状");
            Wx.Legend(x + w / 2, y + 120 + ch, T.AccentHi(), "UiBuf 缓冲");
            int ky = y + 146 + ch;
            Tx.KV(x + 8, ky, w - 16, "内存 MEM",
                  U.Cat(U.I(SysInfo.MemUsedMb()), "/",
                        U.I(SysInfo.MemTotalMb()), " MB"),
                  T.TextSub(), T.Text());
            Tx.KV(x + 8, ky + 22, w - 16, "CPU",
                  Tx.Pct(SysInfo.CpuPct()), T.TextSub(), T.Text());
            W.Progress(x + 8, ky + 44, w - 16, 8,
                       SysInfo.CpuPct(), T.AccentHi(), 7);
            if (h > ky - y + 96)
                Tx.Clip(x + 8, ky + 62, w - 16,
                        U.Cat("主题=", T.Name(), "  |  玻璃=", U.I(T.GlassOn()),
                              "  |  d=接管桌面  |  ", SysInfo.Line()), T.TextSub());
        }

        public static void WndClick(int mx, int my)
        {
            int x = rx, y = ry, w = rw;
            int ch = rh - 220; if (ch < 60) ch = 60;
            if (Hit.In(mx, my, x + 8, y + 112, w - 16, ch)) {
                chartLine = chartLine != 0 ? 0 : 1;
                seed++; UiBuf.Fill(12, 18, 9, seed);
            }
        }

        public static int WndKey(int ch)
        {
            if (ch == 'b' || ch == 'B') {
                chartLine = chartLine != 0 ? 0 : 1;
                seed++; UiBuf.Fill(12, 18, 9, seed);
                return 1;
            }
            // APP-OWNED DESKTOP: 'd' claims/releases the shell desktop.  While
            // claimed, the SHELL paints OUR wallpaper colour + accent strip
            // (WinMan.DeskHost()) and binds our VFS root to the desktop icons.
            if (ch == 'd' || ch == 'D') {
                if (WinMan.HasCustom(mySlot) != 0) WinMan.ReleaseDesk(mySlot);
                else WinMan.ClaimDesk(mySlot, 0x141A2E, 1, "/data/monitor", 0x3FA0FF);
                return 1;
            }
            return 0;
        }

        public static int WndDrag(int x, int y, int phase) { return 0; }
        public static string WndTitle() { return "系统监视器 / Monitor"; }
    }
}

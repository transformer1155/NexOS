// =====================================================================
//  About.mex  --  independent about / diagnostics application.
//  Shows OS + host info via SysInfo / Host and the shared-look helpers.
//  See Controls.mex for the shared App.Main contract notes.
// =====================================================================
using NexOS.Forms;

namespace App
{
    public static class Main
    {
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
            Tx.Bold(x + 8, y + 8, "NexOS UI Framework", T.Text());
            Gfx.Text(x + 8, y + 32, Ui.Version(), T.TextSub());
            Wx.Divider(x + 8, y + 58, w - 16, "SysInfo / Host");
            Tx.KV(x + 8, y + 86, w - 16, "系统", Host.OsName(), T.TextSub(), T.Text());
            Tx.KV(x + 8, y + 110, w - 16, "CPU", SysInfo.CpuName(), T.TextSub(), T.Text());
            Tx.KV(x + 8, y + 134, w - 16, "内存",
                  U.Cat(U.I(SysInfo.MemTotalMb()), " MB"), T.TextSub(), T.Text());
            Tx.KV(x + 8, y + 158, w - 16, "应用",
                  U.Cat(U.I(Desk.Apps), " 个独立应用"), T.TextSub(), T.Text());
            Wx.Divider(x + 8, y + 192, w - 16, "快捷键 / Keys");
            Gfx.Text(x + 8, y + 220, "t 主题  g 玻璃  f 特效  w 壁纸  o 菜单", T.TextSub());
            Gfx.Text(x + 8, y + 242, "e 编辑器  a 关于  m 省电  p 串口自检", T.TextSub());
            Gfx.Text(x + 8, y + 264, "Tab 输入框  Esc 退出  +/- 滑块  c 计数", T.TextSub());
            Wx.Badge(x + 8, y + 292, "按 t/g/f 即时跨应用同步外观", T.AccentLo());
            if (h > 340)
                Tx.Clip(x + 8, y + 324, w - 16,
                        "native Gfx 35 icalls  |  MiniCLR 多槽隔离", T.TextSub());
        }

        public static void WndClick(int mx, int my) { }
        public static int WndKey(int ch) { return 0; }
        public static int WndDrag(int x, int y, int phase) { return 0; }
        public static string WndTitle() { return "关于 / About"; }
    }
}

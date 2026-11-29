// =====================================================================
//  Controls.mex  --  independent control-library application.
//  Resident in its own CLR slot; the desktop shell hosts its window and
//  forwards paint / click / key here through Host.AppCall.
//
//  Contract: App.Main::{Init(int), WndPaint(x,y,w,h), WndClick(x,y),
//  WndKey(ch), WndDrag(x,y,phase), WndTitle()}.  Coordinates are absolute
//  screen pixels; the window rect is captured from the last WndPaint.
//
//  MiniCLR notes: no float / generics / static field initialisers / string
//  interpolation / array parameters.
// =====================================================================
using NexOS.Forms;

namespace App
{
    public static class Main
    {
        static int clicks, checkOn, toggleOn, radioSel, sliderPct;
        static int stepVal, scrollPct;
        // Last painted client rect -- click hit-tests use it (clicks arrive
        // between paints, so it is always current).
        static int rx, ry, rw, rh;
        static NexOS.Forms.App cur = new NexOS.Forms.App();   // W.* registers hit rects on App.Current

        public static void Init(int appId)
        {
            Anim.Init();
            UiBuf.Init();
            T.Apply(T.Light);
            T.SetGlass(0);
            T.SetEdgeFx(1);
            NexOS.Forms.App.Current = cur;
            clicks = 0; checkOn = 1; toggleOn = 0; radioSel = 0;
            sliderPct = 62; stepVal = 7; scrollPct = 35;
        }

        static void ClientBg(int bx, int by, int bw, int bh)
        {
            if (bw < 80 || bh < 80) return;
            Gfx.FillRound(bx, by, bw, bh, 8, T.CardAlt());
        }

        public static void WndPaint(int x, int y, int w, int h)
        {
            T.Sync();                 // adopt the desktop's shared look
            rx = x; ry = y; rw = w; rh = h;
            ClientBg(x, y, w, h);
            Draw(x, y, w, h);
        }

        static void Draw(int x, int y, int w, int h)
        {
            Wx.Divider(x + 8, y + 4, w - 16, "W.* + Wx.* 控件库");
            int bw = Lay.RowW(w - 16, 2, 8);
            W.Primary(x + 8, y + 30, bw, 28, "主按钮 +1");
            W.Button(x + 8 + bw + 8, y + 30, bw, 28, "次按钮 -1");
            Wx.Badge(x + 8, y + 66, U.Cat("计数 ", U.I(clicks)), T.Accent());
            Wx.Chip(x + 104, y + 64, "可点胶囊", toggleOn);

            W.Check(x + 8, y + 100, 20, checkOn, 1);
            W.Label(x + 38, y + 102, "复选框 CheckBox");
            W.Radio(x + 8, y + 128, 20, radioSel == 0 ? 1 : 0, 2);
            W.Label(x + 38, y + 130, "单选 A");
            W.Radio(x + 8, y + 154, 20, radioSel == 1 ? 1 : 0, 3);
            W.Label(x + 38, y + 156, "单选 B");
            W.Toggle(x + 8, y + 182, 50, 24, toggleOn, 4);
            W.Label(x + 68, y + 185, "开关 ToggleSwitch");

            Wx.Divider(x + 8, y + 214, w - 16, "数值 / Value");
            W.Slider(x + 8, y + 240, w - 16, 16, sliderPct, 5);
            W.Progress(x + 8, y + 264, w - 16, 10, sliderPct, T.Accent(), 6);
            Wx.TextBox(x + 8, y + 282, w - 16, 28,
                       U.Cat("输入: ", Tx.Pct(sliderPct)), 1);
            Wx.Stepper(x + 8, y + 318, w - 16, 28, stepVal);
            Wx.ScrollBar(x + 8, y + 352, w - 16, 12, scrollPct, 0);
            if (h > 390)
                Wx.Legend(x + 8, y + 372, T.Accent(), "拖动标题栏可移动窗口");
        }

        public static void WndClick(int mx, int my)
        {
            int x = rx, y = ry, w = rw;
            int bw = Lay.RowW(w - 16, 2, 8);
            if (Hit.In(mx, my, x + 8, y + 30, bw, 28)) { clicks++; return; }
            if (Hit.In(mx, my, x + 8 + bw + 8, y + 30, bw, 28)) { clicks--; return; }
            if (Hit.In(mx, my, x + 104, y + 64, 80, 24)) {
                toggleOn = toggleOn != 0 ? 0 : 1; return;
            }
            if (Hit.In(mx, my, x + 8, y + 100, 20, 20)) {
                checkOn = checkOn != 0 ? 0 : 1; return;
            }
            if (Hit.In(mx, my, x + 8, y + 128, 20, 20)) { radioSel = 0; return; }
            if (Hit.In(mx, my, x + 8, y + 154, 20, 20)) { radioSel = 1; return; }
            if (Hit.In(mx, my, x + 8, y + 182, 50, 24)) {
                toggleOn = toggleOn != 0 ? 0 : 1; return;
            }
            if (Hit.In(mx, my, x + 8, y + 240, w - 16, 16) ||
                Hit.In(mx, my, x + 8, y + 264, w - 16, 10)) {
                sliderPct = Hit.Pct(mx, x + 8, w - 16); return;
            }
            if (Hit.In(mx, my, x + 8, y + 318, 26, 28)) { stepVal--; return; }
            if (Hit.In(mx, my, x + w - 34, y + 318, 26, 28)) { stepVal++; return; }
            if (Hit.In(mx, my, x + 8, y + 352, w - 16, 12)) {
                scrollPct = Hit.Pct(mx, x + 8, w - 16); return;
            }
        }

        public static int WndKey(int ch)
        {
            if (ch == '+' || ch == '=') { sliderPct = Lay.Clamp(sliderPct + 5, 0, 100); return 1; }
            else if (ch == '-' || ch == '_') { sliderPct = Lay.Clamp(sliderPct - 5, 0, 100); return 1; }
            else if (ch == ' ') { toggleOn = toggleOn != 0 ? 0 : 1; return 1; }
            else if (ch == 'c' || ch == 'C') { clicks++; return 1; }
            else if (ch == 'r' || ch == 'R') {
                clicks = 0; sliderPct = 62; stepVal = 7; scrollPct = 35; return 1;
            }
            return 0;
        }

        public static int WndDrag(int x, int y, int phase) { return 0; }
        public static string WndTitle() { return "控件库 / Controls"; }
    }
}

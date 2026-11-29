// =====================================================================
//  Editor.mex  --  independent text editor with real Input.* fields.
//  The text buffers live on THIS app's own managed heap (its own CLR slot),
//  so typing here can never pollute the desktop or any other app's state.
//  See Controls.mex for the shared App.Main contract notes.
// =====================================================================
using NexOS.Forms;

namespace App
{
    public static class Main
    {
        static string status;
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
            status = "Tab 切换  Enter 提交  Esc 退出";

            // The editor OWNS the text fields now (its own heap, its own
            // Input instance).  The desktop no longer initialises Input.
            Input.Init(3);
            Input.SetHint(0, "名称 / Name (支持中文)");
            Input.SetMax(0, 24);  Input.SetText(0, "NexOS");
            Input.SetHint(1, "密码 / Password");
            Input.SetMax(1, 16);  Input.SetText(1, "1234");
            Input.SetMode(1, Input.Password);
            Input.SetHint(2, "数量 / Number");
            Input.SetMax(2, 6);   Input.SetText(2, "42");
            Input.SetMode(2, Input.Numeric);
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
            Wx.Divider(x + 8, y + 4, w - 16, "Input.* / Wx.Field 文本输入");
            Gfx.Text(x + 8, y + 30,
                     "Tab 切换  Enter 提交  Esc 退出  Shift 中英/EN  Backspace 退格",
                     T.TextSub());
            int fw = w - 16;
            int f0 = y + 74;
            Wx.Field(x + 8, f0, fw, 30, 0, "Input.Field 0  /  名称 Name");
            Wx.Field(x + 8, f0 + 64, fw, 30, 1, "Input.Field 1  /  密码 Password");
            Wx.Field(x + 8, f0 + 128, fw, 30, 2, "Input.Field 2  /  数字 Numeric");
            int ey = f0 + 184;
            Gfx.BlendRound(x + 8, ey, fw, 46, 6, T.Card(), 160);
            W.Edge(x + 8, ey, fw, 46, 6, 11, T.Border());
            Gfx.Text(x + 18, ey + 6, U.Cat("Echo: ", Input.Text(0)), T.Text());
            Gfx.Text(x + 18, ey + 24,
                     U.Cat("焦点=", U.I(Input.Focused()), "  |  ", status),
                     T.TextSub());
            if (h > ey - y + 74)
                Tx.Wrap(x + 8, ey + 56, fw, 18,
                        "所有输入均由 UI API 的 Input 组处理，支持 UTF-8 整字退格、光标、密码与数字模式、全选复制粘贴和撤销。",
                        T.TextSub());
        }

        public static void WndClick(int mx, int my)
        {
            if (Input.Click(mx, my) != 0) return;
            Input.Blur();
        }

        public static int WndKey(int ch)
        {
            // When a field is focused, consume EVERY key so typing (including
            // the environment-shortcut letters) goes into the field and never
            // reaches the desktop's global shortcuts.
            if (Input.Focused() >= 0) {
                int ir = Input.Key(ch);
                if (ir == 2) {
                    int slot = Input.Submitted();
                    status = U.Cat("已提交 #", U.I(slot), ": ",
                                   Input.Show(slot));
                }
                return 1;
            }
            // Tab from outside opens / focuses the first field.
            if (ch == 9) { Input.Focus(0); return 1; }
            return 0;
        }

        public static int WndDrag(int x, int y, int phase) { return 0; }
        public static string WndTitle() { return "文本编辑器 / Editor"; }
    }
}

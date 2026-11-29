// =====================================================================
//  Demo.cs  -  NexOS UI Framework Desktop (Demo.mex, slot 0)
// ---------------------------------------------------------------------
//  This is the desktop SHELL.  It owns the wallpaper, desktop shortcuts,
//  window manager, taskbar and Start menu, and the GLOBAL environment
//  shortcuts (theme / glass / edge-FX / wallpaper / power-save).  The six
//  applications are SEPARATE .mex images resident in their own CLR slots
//  (1..6); the shell loads them at boot via Host.LoadApp and forwards every
//  paint / click / key to them through Host.AppCall -> App.Main::WndPaint /
//  WndClick / WndKey.  Each app is therefore a REAL application: separate
//  image, separate managed heap, separate static UI state, dispatched here.
//
//  Frame-rate design (v3.0):
//    OnPaintStatic()  draws the state-independent backdrop ONCE; the host
//                     caches it in a full-screen layer.
//    OnPaint()        restores that cache and draws windows / controls /
//                     animation / clock on top, then forwards each window's
//                     content to its own app slot.
//  Restoring the clean backdrop also erases last frame's windows, so no
//  dirty-rect bookkeeping is needed in managed code.
//
//  MiniCLR notes: no static field initialisers, no float/generics, no
//  string interpolation, no array parameters.  Durable state lives in
//  instance fields (ctor) plus the persistent Desk array.
// =====================================================================
using NexOS.Forms;

namespace NexOS.Forms
{
    public class DemoApp : App
    {
        // ---- global desktop state (environment only) ----------------
        int showToast, toastKind, toastAt;
        string submitMsg, apiMsg;

        // ---- CPU-bound Pi compute (survives arch hot-swaps) ---------
        // These are INSTANCE fields on the slot-0 shell.  A live architecture
        // swap only replaces the native host vtable + look globals; it never
        // reloads slot 0's CLR, so this state is preserved across every swap.
        // This is the whole point of the test: iteration count keeps climbing
        // while the active architecture's compute_slice changes underneath.
        int piIter;        // total Leibniz iterations completed
        int piAcc;         // Q(1e6) accumulator of pi/4
        int piRunning;     // 0 = paused, 1 = computing
        int piRate;        // measured iterations / second
        int piRateIter;    // iteration snapshot at the last rate sample
        int piRateMs;      // TickMs at the last rate sample

        public DemoApp()
        {
            submitMsg = "操作成功 / OK";
            apiMsg = "p=Pi计算  k=架构热重载  u=API自检  w=壁纸  o=开始菜单";

            // Establish the initial SHARED look.  Every app re-reads these
            // native globals through T.Sync() each frame, so one write here
            // (or in the Settings app) re-themes the whole desktop.
            T.Apply(T.Light);
            T.SetGlass(0);
            T.SetEdgeFx(1);
            Btn.SetPressScale(100);       // DEFAULT: clicking does NOT shrink

            // Load the six independent applications into their own CLR slots
            // (1..6).  Host.LoadApp loads the .mex from SFS and calls its
            // App.Main::Init(appId).  This runs exactly once (the ctor is
            // one-shot) and is re-entrancy-safe.
            for (int a = 0; a < Desk.Apps; a++)
                Host.LoadApp(Desk.SlotOf(a), Desk.MexName(a), a);

            // Boot windows: the FILE EXPLORER (its dedicated file-management
            // desktop) plus the monitor, so the first frame shows both.
            // NOTE: Open() returns the WINDOW index -- Focus() takes the
            // window index, not the app id (the two no longer coincide now
            // that the boot set changed).
            int ew = Desk.Open(Desk.Explorer);
            Desk.Open(Desk.Monitor);
            Desk.Focus(ew);
        }

        public override string GetTitle() { return "NexOS UI Framework Desktop"; }

        void Toast(string msg, int kind)
        {
            showToast = 1; toastKind = kind; toastAt = Host.TickMs();
            submitMsg = msg;
        }

        // =================================================================
        //  STAGE 1 -- static backdrop, cached by the host.  Must not draw
        //  anything that changes; T.Sync() first so a theme/wallpaper change
        //  re-themes the cached layer too.
        // =================================================================
        public void OnPaintStatic(int w, int h)
        {
            T.Sync();
            Desk.Wallpaper(w, h);
        }

        // =================================================================
        //  STAGE 2 -- dynamic layer over the restored static backdrop.
        // =================================================================
        public override void OnPaint()
        {
            T.Sync();                      // adopt shared look (theme/glass/edge)
            SysInfo.Tick();
            // Continuous frames while edge FX are on, power-save is off, OR a
            // compute task is running.  The Pi test NEEDS a steady frame tick:
            // each frame is one cooperative compute quantum, so without SetAnim
            // the host would stop repainting and the compute would stall.
            Host.SetAnim(((T.EdgeFxOn() != 0 && Host.GetPerf() == 0) ||
                          piRunning != 0) ? 1 : 0);

            // One bounded cooperative compute quantum per frame.  The active
            // architecture's compute_slice decides how much work this does.
            ComputeStep();

            int w = Gfx.Width(), h = Gfx.Height();

            // APP-OWNED DESKTOP: if a slot has claimed the desktop, its own
            // backdrop replaces the stock wallpaper (pure colour + accent
            // strip; drawn every frame because it is dynamic state).
            int host = WinMan.DeskHost();
            if (host >= 0) {
                Gfx.FillRect(0, 0, w, h, (uint)WinMan.DeskBg(host));
                Gfx.FillRect(0, 0, w, 4, (uint)WinMan.DeskAccent(host));
            }

            // Windows: inactive ones first, active window last (topmost).
            // Each window belongs to a WORKSPACE (WinMan); only windows of
            // the current view render.  During a workspace slide both the
            // outgoing and incoming windows render, shifted horizontally --
            // the app receives shifted absolute coords, nothing else changes.
            int n = Desk.OrderedCount();
            for (int k = 0; k < n; k++) {
                int i = Desk.Ordered(k);
                if (i < 0) continue;
                int appSlot = Desk.SlotOf(Desk.Get(i, Desk.APP));
                if (WinMan.WsVisible(appSlot) == 0) continue;
                int act = (i == Desk.Active()) ? 1 : 0;
                int off = WinMan.OffsetFor(appSlot, w);
                if (off != 0) Desk.Set(i, Desk.X, Desk.Get(i, Desk.X) + off);
                Desk.Frame(i, act);
                DrawContent(i);
                if (off != 0) Desk.Set(i, Desk.X, Desk.Get(i, Desk.X) - off);
            }

            Desk.Taskbar(w, h);
            Desk.StartMenu(w, h);

            // Live CPU-bound Pi compute panel (always visible: proves the
            // compute state survives architecture hot-swaps).
            DrawPiPanel(w);

            // Live status strip at the top right (dynamic: FPS / theme).
            uint chip = U.LerpColor(T.Card(), T.Accent(), 180);
            Gfx.FillRound(w - 330, 10, 320, 40, 10, chip);
            W.Edge(w - 330, 10, 320, 40, 10, 9, T.BorderStrong());
            string archPart = U.Cat("Arch:", ArchName(), " g",
                                    U.I(Host.ArchInfo(1)), "  |  ");
            string statPart = U.Cat(T.Name(), "  |  ",
                                    U.I(SysInfo.Fps()), " fps");
            Tx.Clip(w - 318, 18, 296, U.Cat(archPart, statPart),
                    UiColor.On(chip));

            // Auto-dismissing toast (integer tick comparison, no timer obj).
            int age = Host.TickMs() - toastAt;
            if (showToast != 0 && age >= 0 && age < 2800)
                Wx.Toast(w / 2 - 200, h / 2 - 40, 400, submitMsg, toastKind);
            else if (age >= 2800)
                showToast = 0;
        }

        // -------------------------------------------------------------
        //  Window content is rendered by the app resident in the window's
        //  own CLR slot.  Coordinates passed are ABSOLUTE screen pixels
        //  (already offset by the window chrome), which is exactly what the
        //  independent apps expect.
        // -------------------------------------------------------------
        void DrawContent(int i)
        {
            int app = Desk.Get(i, Desk.APP);
            int x = Desk.ClientX(i), y = Desk.ClientY(i);
            int w = Desk.ClientW(i), h = Desk.ClientH(i);
            if (w < 80 || h < 80) return;
            Gfx.FillRound(x, y, w, h, 8, T.CardAlt());
            Host.AppCall(Desk.SlotOf(app), 0, x, y, w, h);
        }

        // =================================================================
        //  Hit testing -- desktop chrome first, then forward the window's
        //  content click to its own app slot.
        // =================================================================
        public override void OnClick(int mx, int my)
        {
            int w = Gfx.Width(), h = Gfx.Height();

            // A workspace slide is in progress: ignore clicks entirely (the
            // windows are mid-flight, hit testing would be misleading).
            if (WinMan.Animating() != 0) return;

            // Start menu is topmost.
            int sm = Desk.HitStartMenu(mx, my, w, h);
            if (sm >= 0) {
                Desk.Open(sm);
                Toast(U.Cat("已打开 / Opened: ", Desk.AppShort(sm)), 1);
                return;
            }
            if (sm == -2) return;             // inside the menu, blank area

            // Taskbar.
            int tb = Desk.HitTaskbar(mx, my, w, h);
            if (tb == -2) { Desk.MenuToggle(); Input.Blur(); return; }
            if (tb >= 0) {
                Desk.MenuClose();
                if (Desk.Active() == tb && Desk.Visible(tb) != 0) Desk.Minimize(tb);
                else if (Desk.IsMin(tb) != 0) Desk.Open(Desk.Get(tb, Desk.APP));
                else Desk.Focus(tb);
                return;
            }

            // Window chrome + content of the TOPMOST window only.
            int wi = Desk.HitWindow(mx, my);
            if (wi >= 0) {
                Desk.MenuClose();
                int btn = Desk.HitFrameButton(mx, my, wi);
                if (btn == 1) { Desk.Minimize(wi); return; }
                if (btn == 2) { Desk.Maximize(wi); return; }
                if (btn == 3) {
                    Desk.Close(wi);
                    Toast(U.Cat("已关闭 / Closed: ",
                                Desk.AppShort(Desk.Get(wi, Desk.APP))), 0);
                    return;
                }
                if (btn == 4) { Desk.Focus(wi); Input.Blur(); return; }
                Desk.Focus(wi);
                ClickContent(wi, mx, my);
                return;
            }

            // Desktop shortcuts.
            int ic = Desk.HitDesktopIcon(mx, my);
            if (ic >= 0) {
                Desk.Open(ic);
                Toast(U.Cat("已打开 / Opened: ", Desk.AppShort(ic)), 1);
                return;
            }
            Desk.MenuClose();
            Input.Blur();
        }

        void ClickContent(int i, int mx, int my)
        {
            int app = Desk.Get(i, Desk.APP);
            // Forward to the app's own slot (absolute screen coords).
            Host.AppCall(Desk.SlotOf(app), 1, mx, my, 0, 0);
        }

        // ---- environment shortcuts (write SHARED native globals) -------
        void ApplyTheme(int id)
        {
            T.Apply(id);
            Host.WallInvalid();          // rebuild the cached static backdrop
            Toast(U.Cat("主题 / Theme: ", T.Name()), 1);
        }
        void ToggleGlass()
        {
            T.SetGlass(T.GlassOn() != 0 ? 0 : 1);
            Host.WallInvalid();
            Toast(T.GlassOn() != 0 ? "玻璃 ON" : "玻璃 OFF", 1);
        }
        void ToggleEdgeFx()
        {
            T.SetEdgeFx(T.EdgeFxOn() != 0 ? 0 : 1);
            Host.WallInvalid();
            Toast(T.EdgeFxOn() != 0 ? "边缘动画 ON" : "边缘动画 OFF", 1);
        }
        void ToggleShrink()
        {
            Btn.SetPressScale(Btn.PressScale() != 100 ? 100 : 92);
            Toast(Btn.PressScale() != 100 ? "按钮缩小 ON" : "按钮缩小 OFF", 1);
        }
        void TogglePerf()
        {
            Host.SetPerf(Host.GetPerf() != 0 ? 0 : 1);
            Toast(Host.GetPerf() != 0 ? "省电模式 ON / Power save"
                                       : "动画模式 ON / Animated", 1);
        }

        // Native forwards all three drag phases here (App.Main::Drag).
        public int OnDrag(int x, int y, int phase)
        {
            return Desk.Drag(x, y, phase);
        }

        // =================================================================
        //  Keyboard.  Environment shortcuts take priority (they write the
        //  shared globals).  Any other key is forwarded to the ACTIVE window's
        //  app via its WndKey; if the app does not consume it (returns 0) we
        //  do nothing.  A focused Input field in the Editor consumes every
        //  key, so typing there is never stolen by a global shortcut.
        // =================================================================
        // Read the active architecture profile name one char at a time from
        // the native host (no array/string-return marshalling in MiniCLR).
        string ArchName()
        {
            string s = "";
            for (int i = 0; i < 16; i++) {
                int c = Host.ArchInfo(5 + i);
                if (c == 0) break;
                s = U.Cat(s, Host.CharStr(c));
            }
            return s;
        }

        // =================================================================
        //  CPU-BOUND COMPUTE TEST -- Leibniz pi/4 = 1 - 1/3 + 1/5 - 1/7 ...
        // -----------------------------------------------------------------
        //  MiniCLR has no float, so pi/4 is accumulated in Q(1e6) fixed
        //  point: term = 1000000/(2k+1), alternating sign.  pi = 4*acc, and
        //  the low 6 digits are exactly the fractional part.
        //
        //  COOPERATIVE YIELD: ComputeStep runs at most `slice` iterations
        //  then RETURNS to the host.  It never loops forever.  The GUI main
        //  loop calls OnPaint -> ComputeStep once per frame, so a big slice
        //  burns more CPU per frame (higher Iter/sec, lower UI fps) while a
        //  small slice leaves the UI silky.  This is precisely why the kernel
        //  never hangs: there is no unbounded loop, only a bounded quantum
        //  re-entered on each frame.  With slice=50000 and CLR_STEP_LIMIT=20M
        //  (reset every clr_call) we stay far below the fault threshold.
        // =================================================================
        void ComputeStep()
        {
            if (piRunning == 0) return;
            int slice = Host.GetComputeSlice();   // live: reflects the ACTIVE arch
            if (slice < 1) slice = 1;
            if (slice > 100000) slice = 100000;   // hard safety cap vs. hang
            for (int j = 0; j < slice; j++) {
                int denom = 2 * piIter + 1;
                int term = 1000000 / denom;
                if ((piIter & 1) == 0) piAcc += term;
                else                   piAcc -= term;
                piIter++;
            }
            // Sample the iteration rate once per second against the monotonic
            // host clock, and print a serial trace so the log proves that the
            // iteration count keeps climbing across architecture swaps.
            int now = Host.TickMs();
            int dt = now - piRateMs;
            if (dt >= 1000) {
                piRate = (piIter - piRateIter) * 1000 / dt;
                piRateIter = piIter;
                piRateMs = now;
                Host.Log(U.Cat("[PI] iter=", U.I(piIter),
                               " rate=", U.I(piRate), "/s slice=",
                               U.I(slice), "\n"));
            }
        }

        void ToggleCompute()
        {
            if (piRunning == 0) {
                piRunning = 1;
                piRateMs = Host.TickMs();
                piRateIter = piIter;
                Host.Log(U.Cat("[PI] START iter=", U.I(piIter), "\n"));
                Toast("Pi 计算开始 / Compute ON", 1);
            } else {
                piRunning = 0;
                Host.Log(U.Cat("[PI] PAUSE iter=", U.I(piIter),
                               " pi=", PiString(), "\n"));
                Toast("Pi 计算暂停 / Compute OFF", 1);
            }
        }

        // Format pi = 4*acc (Q1e6) as "3.141592" using only integer ops.
        string PiString()
        {
            int piQ = 4 * piAcc;              // pi * 1e6
            if (piQ < 0) piQ = 0;
            int whole = piQ / 1000000;
            int frac = piQ % 1000000;
            return U.Cat(U.I(whole), ".", Frac6(frac));
        }

        // Six-digit zero-padded fractional part (0..999999 -> "141592").
        string Frac6(int v)
        {
            string s = "";
            int mul = 100000;
            for (int i = 0; i < 6; i++) {
                int d = v / mul;
                s = U.Cat(s, U.I(d));
                v = v - d * mul;
                mul = mul / 10;
            }
            return s;
        }

        // Draw the live Pi compute panel (top-left, below the status chip).
        void DrawPiPanel(int w)
        {
            // The Pi panel is now the acceptance surface for the hardened TTF
            // engine (ttf_render.c).  Every line below uses Gfx.TextTtf:
            //   24px -> title + live Pi value  (supersampled vector outlines)
            //   14px -> section label + data rows
            // The bottom strip keeps ONE line on the old Gfx.TextW path so the
            // two renderers can be compared in a single screenshot.
            int x = 16, y = 58, pw = 372, ph = 206;
            uint card = U.LerpColor(T.Card(), T.Accent(), 40);
            Gfx.FillRound(x, y, pw, ph, 10, card);
            W.Edge(x, y, pw, ph, 10, 9, T.BorderStrong());
            string state = piRunning != 0 ? "RUN " : "PAUSE";

            // ---- 24px TTF: headline + the star of the show ---------------
            Gfx.TextTtf(x + 13, y + 8,  "Pi 计算 / Leibniz", UiColor.On(card), 24);
            Gfx.TextTtf(x + 13, y + 38, PiString(), T.Accent(), 24);

            // ---- 14px TTF: section label + data --------------------------
            Gfx.TextTtf(x + 13, y + 70, "动态计算策略 / Compute Policy", T.Accent(), 14);
            Gfx.TextTtf(x + 13, y + 94,  U.Cat("迭代 / Iter: ", U.I(piIter)), T.Text(), 14);
            Gfx.TextTtf(x + 13, y + 114, U.Cat("速率 / Rate: ", U.I(piRate), " iter/s"), T.Text(), 14);
            Gfx.TextTtf(x + 13, y + 134,
                        U.Cat("slice=", U.I(Host.GetComputeSlice()),
                              "  arch=", ArchName(), "  [", state, "]"),
                        UiColor.On(card), 14);

            // ---- renderer comparison strip -------------------------------
            Gfx.DrawLine(x + 12, y + 156, x + pw - 12, y + 156, T.BorderStrong());
            Gfx.TextTtf(x + 13, y + 162, "Aa 中文 TTF 14px", T.Accent(), 14);
            // Old pipeline (Graphics::draw_text_weighted / stb direct raster):
            // retained deliberately so the AA difference is visible side by side.
            Gfx.TextW(x + 13, y + 182, "Aa 中文 旧管线 11px", UiColor.On(card), 11, 0);
            Gfx.TextTtf(x + 210, y + 182, "[p]开关 / [k]架构", UiColor.On(card), 14);
        }

        // Cycle to the next architecture profile with a LIVE hot swap: the
        // kernel rebuilds a shadow host table and publishes it atomically,
        // with no reboot and no CLR restart.  Theme/effects/text backend all
        // change in the very next frame.
        void CycleArch()
        {
            int n = Host.ArchInfo(3);
            int cur = Host.ArchInfo(0);
            int next = cur + 1;
            if (next >= n) next = 0;
            int gen = Host.ApplyArch(next);
            Host.WallInvalid();
            int slice = Host.GetComputeSlice();
            string msg = U.Cat(ArchName(), " g", U.I(gen),
                               "  slice=", U.I(slice));
            Host.Log(U.Cat("[ARCH] managed idx=", U.I(next),
                           " gen=", U.I(gen), " slice=", U.I(slice), "\n"));
            Toast(msg, 1);
        }

        public override void OnKey(int ch)
        {
            if (ch == 'k' || ch == 'K') { CycleArch(); return; }
            if (ch == 't' || ch == 'T') { T.Next(); Host.WallInvalid(); return; }
            if (ch == 'g' || ch == 'G') { ToggleGlass(); return; }
            if (ch == 'f' || ch == 'F') { ToggleEdgeFx(); return; }
            if (ch == 'w' || ch == 'W') { Desk.NextWall(); Host.WallInvalid(); return; }
            if (ch == 'o' || ch == 'O') { Desk.MenuToggle(); return; }
            if (ch == 'm' || ch == 'M') { TogglePerf(); return; }
            if (ch == 's' || ch == 'S') { ToggleShrink(); return; }
            if (ch == 'p' || ch == 'P') { ToggleCompute(); return; }
            if (ch == 'u' || ch == 'U') {
                Ui.Report();
                apiMsg = Ui.SelfTest();
                Toast(apiMsg, 1);
                Host.Log(U.Cat(apiMsg, "\n"));
                return;
            }
            if (ch == 'y' || ch == 'Y') {
                // TTF engine health: hit/miss/evict/reject/cached/bytes.
                string ta = U.Cat("[TTF] hit=", U.I(Gfx.TtfStats(0)),
                                  " miss=", U.I(Gfx.TtfStats(1)));
                string tb = U.Cat(" evict=", U.I(Gfx.TtfStats(2)),
                                  " reject=", U.I(Gfx.TtfStats(3)));
                string tc = U.Cat(" cached=", U.I(Gfx.TtfStats(4)),
                                  " bytes=", U.I(Gfx.TtfStats(5)), "\n");
                Host.Log(U.Cat(U.Cat(ta, tb), tc));
                Toast("TTF 缓存统计已写入串口 / stats logged", 1);
                return;
            }
            if (ch == 'e' || ch == 'E') { Desk.Open(Desk.Editor); Toast("编辑器 / Editor", 1); return; }
            if (ch == 'a' || ch == 'A') { Desk.Open(Desk.About);  Toast("关于 / About", 1);   return; }
            if (ch == 'i' || ch == 'I') { Toast("NexOS UI API 提示 / Toast", 0); return; }
            // Workspaces: z = previous, x = next (GNOME Super+PgUp/PgDn analogue).
            if (ch == 'z' || ch == 'Z') {
                WinMan.WsPrev();
                Toast(U.Cat("工作区 / Workspace ", U.I(WinMan.WsCur() + 1),
                            " / ", U.I(WinMan.WsCount())), 1);
                return;
            }
            if (ch == 'x' || ch == 'X') {
                WinMan.WsNext();
                Toast(U.Cat("工作区 / Workspace ", U.I(WinMan.WsCur() + 1),
                            " / ", U.I(WinMan.WsCount())), 1);
                return;
            }
            if (ch == '1') { ApplyTheme(T.Light); return; }
            if (ch == '2') { ApplyTheme(T.Dark);  return; }
            if (ch == '3') { ApplyTheme(T.Ocean); return; }
            if (ch == '4') { ApplyTheme(T.Rose);  return; }

            // Forward to the active window's app.
            int a = Desk.Active();
            if (a >= 0 && Desk.Visible(a) != 0) {
                int app = Desk.Get(a, Desk.APP);
                Host.AppCall(Desk.SlotOf(app), 2, ch, 0, 0, 0);
            }
        }
    }
}

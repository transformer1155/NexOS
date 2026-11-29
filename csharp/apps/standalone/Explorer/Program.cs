// =====================================================================
//  Explorer.mex  --  independent file explorer application (slot 7).
//  ---------------------------------------------------------------------
//  Owns a DEDICATED file-management desktop: Init() claims the shell
//  desktop through WinMan (native shared globals), so the wallpaper
//  becomes this app's backdrop while it is running.
//
//  TWO VIEWS over the kernel SFS volume (fs = 1):
//    view 0 = GRID   (icon tiles)
//    view 1 = LIST   (rows with name + type/size)
//  Toggle with the toolbar button or the 'v' key; Backspace / 'u' goes
//  one directory up; clicking a directory enters it (EnterDir).
//
//  HEAP BUDGET (critical in the mini CLR): the per-VM heap has NO
//  collector, so the paint path must allocate ~nothing.  Every native
//  string call (Host.FileName / CwdPath) creates a NEW managed string,
//  hence the directory is SNAPSHOTTED into parallel arrays on
//  navigation (Snapshot()) and all per-frame drawing reads the cache.
//  Even the composed status/path strings are rebuilt only on state
//  changes, never per frame.
//
//  MiniCLR notes: no static field initialisers (all state assigned in
//  Init), no float/generics.
// =====================================================================
using NexOS.Forms;

namespace App
{
    public static class Main
    {
        const int FS = 1;                    // 0=MKFS 1=SFS 2=FAT32
        static int mySlot;                   // this app's CLR slot (7)
        static int view;                     // 0 grid / 1 list
        static int sel;                      // selected entry index, -1 none
        static int rx, ry, rw, rh;           // client rect (absolute)

        // ---- directory snapshot (refreshed ONLY on navigation) ---------
        static string[] names;               // entry names
        static int[]    dirs;                // 1 = directory
        static int[]    sizes;               // file size in bytes
        static int      nCache;              // snapshot count
        static string   pathLine;            // "/<cwd>  -  N 项"
        static string   statusLine;          // bottom hint line

        static NexOS.Forms.App cur = new NexOS.Forms.App();

        public static void Init(int appId)
        {
            Anim.Init();
            UiBuf.Init();
            T.Apply(T.Light);
            T.SetGlass(0);
            T.SetEdgeFx(1);
            NexOS.Forms.App.Current = cur;
            mySlot = appId + 1;
            view = 0;
            sel = -1;
            nCache = 0;
            names = new string[128];
            dirs  = new int[128];
            sizes = new int[128];
            pathLine = "";
            statusLine = "";
            // Claim the DEDICATED file-management desktop (native shared
            // state -- survives across CLR slots).  Green accent, grid icon
            // mode, VFS root bound to the shell data area.
            WinMan.ClaimDesk(mySlot, 0x10161E, 1, "/data", 0x2EA043);
            Snapshot();
        }

        // Re-read the whole directory into the caches.  Called on Init and
        // after every navigation -- NEVER per frame.
        static void Snapshot()
        {
            nCache = Host.FileCount(FS);
            if (nCache > 128) nCache = 128;
            for (int i = 0; i < nCache; i++) {
                names[i] = Host.FileName(FS, i);
                dirs[i]  = Host.FileIsDir(FS, i);
                sizes[i] = dirs[i] != 0 ? 0
                         : Host.FileSize(FS, names[i]);
            }
            pathLine = U.Cat("/", Host.CwdPath(FS), "  -  ",
                             U.I(nCache), " 项");
            RebuildStatus();
        }

        static void RebuildStatus()
        {
            string what = sel >= 0 && sel < nCache ? names[sel] : "无 / none";
            statusLine = U.Cat("v=切换视图  Backspace=上级  视图=",
                               view == 0 ? "网格" : "列表",
                               "  |  已选: ", what);
        }

        // ---- layout helpers -------------------------------------------
        static int ToolY() { return ry + 6; }
        static int BodyY() { return ry + 40; }
        static int BackX() { return rx + 8; }
        static int ToglX() { return rx + 62; }
        static int UpX()   { return rx + 150; }

        public static void WndPaint(int x, int y, int w, int h)
        {
            T.Sync();
            rx = x; ry = y; rw = w; rh = h;
            Gfx.FillRound(x, y, w, h, 8, T.CardAlt());
            Render(x, y, w, h);
        }

        static void Render(int x, int y, int w, int h)
        {
            // ---- toolbar: [上级] [视图] /path - N 项 ----
            uint tb = U.LerpColor(T.Card(), T.Accent(), 60);
            Gfx.FillRound(BackX(), ToolY(), 46, 26, 6, tb);
            Tx.Center(BackX(), ToolY() + 6, 46, "上级", T.Text());
            string vl = view == 0 ? "列表" : "网格";
            Gfx.FillRound(ToglX(), ToolY(), 78, 26, 6, tb);
            Tx.Center(ToglX(), ToolY() + 6, 78, U.Cat("视图:", vl), T.Text());
            Tx.Clip(UpX(), ToolY() + 5, w - 220, pathLine, T.TextSub());
            Gfx.DrawLine(x + 8, BodyY() - 8, x + w - 8, BodyY() - 8, T.Border());

            // ---- body: the two views ----------------------------------
            if (view == 0) RenderGrid(x, y, w, h);
            else           RenderList(x, y, w, h);

            // ---- status line (cached string, rebuilt on state change) --
            Tx.Clip(x + 8, y + h - 22, w - 16, statusLine, T.TextSub());
        }

        static void RenderGrid(int x, int y, int w, int h)
        {
            int tw = 78, th = 84, gap = 10;
            int cols = (w - 16) / (tw + gap);
            if (cols < 1) cols = 1;
            int rows = (h - 70) / (th + gap);
            if (rows < 1) rows = 1;
            int max = cols * rows;
            int shown = nCache < max ? nCache : max;
            for (int i = 0; i < shown; i++) {
                int cx = x + 8 + (i % cols) * (tw + gap);
                int cy = BodyY() + (i / cols) * (th + gap);
                uint bg = (i == sel)
                    ? U.LerpColor(T.Card(), T.Accent(), 160)
                    : T.Card();
                Gfx.FillRound(cx, cy, tw, th, 8, bg);
                Gfx.DrawRound(cx, cy, tw, th, 8, T.Border());
                uint ic = dirs[i] != 0 ? UiColor.Hsv(210, 560, 800)
                                       : UiColor.Hsv(145, 400, 650);
                Gfx.Icon(cx + tw / 2 - 12, cy + 10, 24, ic,
                         dirs[i] != 0 ? 68 : 70,   // 'D' folder / 'F' file
                         UiColor.On(ic));
                Tx.Clip(cx + 2, cy + 44, tw - 4, names[i], T.Text());
            }
            if (nCache > max)
                Tx.Clip(x + 8, BodyY() + rows * (th + gap), w - 16,
                        U.Cat("… 还有 ", U.I(nCache - max), " 项 / more"),
                        T.TextSub());
        }

        static void RenderList(int x, int y, int w, int h)
        {
            int rowH = 20;
            // Reserve the bottom status line so the "more" hint never
            // overlaps it.
            int rows = (h - 92) / rowH;
            if (rows < 1) rows = 1;
            int shown = nCache < rows ? nCache : rows;
            for (int i = 0; i < shown; i++) {
                int ly = BodyY() + i * rowH;
                if (i == sel) {
                    Gfx.FillRound(x + 6, ly - 2, w - 12, rowH, 4,
                                  U.LerpColor(T.Card(), T.Accent(), 160));
                }
                uint ic = dirs[i] != 0 ? UiColor.Hsv(210, 560, 800)
                                       : UiColor.Hsv(145, 400, 650);
                Gfx.Icon(x + 12, ly, 14, ic, dirs[i] != 0 ? 68 : 70,
                         UiColor.On(ic));
                // Leave a clear gutter after the 14px icon (ends at x+26).
                Tx.Clip(x + 38, ly + 1, w / 2 - 8, names[i], T.Text());
                string tag = dirs[i] != 0 ? "目录 / dir"
                             : U.Cat(U.I(sizes[i]), " B");
                Tx.Clip(x + w - 150, ly + 1, 140, tag, T.TextSub());
            }
            if (nCache > rows)
                Tx.Clip(x + 8, BodyY() + rows * rowH + 4, w - 16,
                        U.Cat("… 还有 ", U.I(nCache - rows), " 项 / more"),
                        T.TextSub());
        }

        // ---- interactions ---------------------------------------------
        static void Activate(int i)
        {
            if (i < 0 || i >= nCache) return;
            sel = i;
            if (dirs[i] != 0) {
                if (Host.EnterDir(FS, i) >= 0) sel = -1;
                Snapshot();                    // re-read on navigation
            } else {
                RebuildStatus();
            }
        }

        public static void WndClick(int mx, int my)
        {
            // Toolbar first.
            if (Hit.In(mx, my, BackX(), ToolY(), 46, 26)) {
                Host.DirUp(FS); sel = -1; Snapshot(); return;
            }
            if (Hit.In(mx, my, ToglX(), ToolY(), 78, 26)) {
                view = view == 0 ? 1 : 0; RebuildStatus(); return;
            }
            if (my < BodyY()) return;
            // Body: dispatch in the geometry of the CURRENT view.
            if (view == 0) {
                int tw = 78, th = 84, gap = 10;
                int cols = (rw - 16) / (tw + gap);
                if (cols < 1) cols = 1;
                int i = 0;
                for (int cy = BodyY(); cy < ry + rh - 60; cy += th + gap) {
                    for (int c = 0; c < cols; c++) {
                        int cx = rx + 8 + c * (tw + gap);
                        if (i >= nCache) return;
                        if (Hit.In(mx, my, cx, cy, tw, th)) { Activate(i); return; }
                        i++;
                    }
                }
            } else {
                int rowH = 20;
                // MUST match RenderList()'s row count (h-92), otherwise the
                // bottom rows are painted but never hit-testable.
                int rows = (rh - 92) / rowH;
                if (rows < 1) rows = 1;
                int shown = nCache < rows ? nCache : rows;
                for (int i = 0; i < shown; i++) {
                    int ly = BodyY() + i * rowH;
                    if (Hit.In(mx, my, rx + 6, ly - 2, rw - 12, rowH)) {
                        Activate(i); return;
                    }
                }
            }
        }

        public static int WndKey(int ch)
        {
            if (ch == 'v' || ch == 'V') {
                view = view == 0 ? 1 : 0;
                RebuildStatus();
                return 1;
            }
            if (ch == 8 || ch == 'u' || ch == 'U') {   // Backspace / u: up
                Host.DirUp(FS); sel = -1;
                Snapshot();
                return 1;
            }
            return 0;
        }

        public static int WndDrag(int x, int y, int phase) { return 0; }
        public static string WndTitle() { return "文件资源管理器 / Explorer"; }
    }
}

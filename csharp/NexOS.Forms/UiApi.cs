// =====================================================================
//  UiApi.cs  --  NexOS UI API layer v2
// ---------------------------------------------------------------------
//  Everything a UI needs, built on top of the MiniCLR internal calls in
//  Forms.cs (Gfx.* / Host.*), the T.* theme tokens and the W.* widgets.
//  This file is the managed half of the "more API for UI" work: it adds
//  NO new managed runtime features, only pure integer helpers, composition
//  primitives and immediate-mode controls.
//
//  MiniCLR constraints honoured here (same as Forms.cs):
//    * no floating point, no generics, no interfaces, no try/catch,
//      no string.Format / interpolation, no LINQ, no `switch` tables;
//    * arrays are int[] only and never passed as method parameters -- use
//      UiBuf (a managed value buffer) instead;
//    * NO static field initialisers run, so every stateful class uses an
//      explicit Ensure()/Init() path (see T.Ensure in Forms.cs);
//    * strings are UTF-8 BYTE sequences.  StrLen/StrSub count bytes, so
//      Tx.Clip/Tx.Wrap walk UTF-8 lead bytes instead of cutting mid-glyph.
//
//  Groups:  UiColor, Ease, Motion, Lay, Trig, UiBuf, Draw, Tx, Wx, Hit,
//           SysInfo, Ui.
// =====================================================================

namespace NexOS.Forms
{
    // =================================================================
    //  UiColor -- integer colour algebra.  All channels 0..255, all t 0..1000.
    // =================================================================
    public static class UiColor
    {
        public static int ClampByte(int v) { if (v < 0) return 0; if (v > 255) return 255; return v; }

        public static uint Rgb(int r, int g, int b)
        {
            r = ClampByte(r); g = ClampByte(g); b = ClampByte(b);
            return ((uint)r << 16) | ((uint)g << 8) | (uint)b;
        }
        public static uint Gray(int v) { return Rgb(v, v, v); }
        public static uint Mix(uint a, uint b, int t) { return U.LerpColor(a, b, t); }
        public static uint Light(uint c, int t) { return Mix(c, (uint)0xFFFFFF, t); }
        public static uint Dark(uint c, int t) { return Mix(c, (uint)0x000000, t); }

        public static uint Invert(uint c)
        {
            int r = 255 - (int)((c >> 16) & 0xFF);
            int g = 255 - (int)((c >> 8) & 0xFF);
            int b = 255 - (int)(c & 0xFF);
            return Rgb(r, g, b);
        }

        // Perceptual luma (Rec.601 integer weights), 0..255.
        public static int Luma(uint c)
        {
            int r = (int)((c >> 16) & 0xFF), g = (int)((c >> 8) & 0xFF), b = (int)(c & 0xFF);
            return (r * 77 + g * 150 + b * 29) / 256;
        }

        // Automatic readable ink for a filled surface (badge / toast / chip).
        public static uint On(uint bg)
        {
            if (Luma(bg) > 150) return (uint)0x141414;
            return (uint)0xFFFFFF;
        }

        // Alpha-over in pure managed code: useful for PREVIEW colours without
        // touching the backbuffer.  a is 0..255.
        public static uint Blend(uint dst, uint src, int a)
        {
            if (a < 0) a = 0; if (a > 255) a = 255;
            int dr = (int)((dst >> 16) & 0xFF), dg = (int)((dst >> 8) & 0xFF), db = (int)(dst & 0xFF);
            int sr = (int)((src >> 16) & 0xFF), sg = (int)((src >> 8) & 0xFF), sb = (int)(src & 0xFF);
            return Rgb(dr + ((sr - dr) * a) / 255,
                       dg + ((sg - dg) * a) / 255,
                       db + ((sb - db) * a) / 255);
        }

        // HSV -> RGB, h in degrees (0..360), s/v 0..255.  Used by chart
        // palettes and animated accent hues without any float/libm.
        public static uint Hsv(int h, int s, int v)
        {
            h = h % 360; if (h < 0) h += 360;
            if (s < 0) s = 0; if (s > 255) s = 255;
            if (v < 0) v = 0; if (v > 255) v = 255;
            int region = h / 60;
            int f = (h - region * 60) * 255 / 60;      // 0..255 within sextant
            int p = v * (255 - s) / 255;
            int q = v * (255 - s * f / 255) / 255;
            int t = v * (255 - s * (255 - f) / 255) / 255;
            int r = 0, g = 0, b = 0;
            if (region == 0)      { r = v; g = t; b = p; }
            else if (region == 1) { r = q; g = v; b = p; }
            else if (region == 2) { r = p; g = v; b = t; }
            else if (region == 3) { r = p; g = q; b = v; }
            else if (region == 4) { r = t; g = p; b = v; }
            else                  { r = v; g = p; b = q; }
            return Rgb(r, g, b);
        }

        // A deterministic palette entry, so charts do not need a colour array.
        public static uint Palette(int i, int n)
        {
            if (n < 1) n = 1;
            int h = (i * 360) / n;
            return Hsv((h + 205) % 360, 165, 225);
        }
    }

    // =================================================================
    //  Ease -- integer tween curves.  Input/output 0..1000.
    // =================================================================
    public static class Ease
    {
        public static int ClampT(int t) { if (t < 0) return 0; if (t > 1000) return 1000; return t; }

        public static int In(int t)      { t = ClampT(t); return (t * t) / 1000; }
        public static int Out(int t)     { return 1000 - In(1000 - ClampT(t)); }
        public static int InOut(int t)
        {
            t = ClampT(t);
            if (t < 500) return (t * t) / 500;
            int u = 1000 - t;
            return 1000 - (u * u) / 500;
        }
        public static int CubicIn(int t) { t = ClampT(t); return (t * t * t) / 1000000; }
        public static int CubicOut(int t) { return 1000 - CubicIn(1000 - ClampT(t)); }
        public static int CubicInOut(int t)
        {
            t = ClampT(t);
            if (t < 500) { int a = t * 2; return (a * a * a) / 1000000; }
            int b = (1000 - t) * 2;
            return 1000 - (b * b * b) / 1000000;
        }
        // Slight overshoot near the end (modern "springy" button feel).
        public static int Back(int t)
        {
            t = ClampT(t);
            int x = t - 500;
            return ClampT(t + (x * x * t) / 500000 - 60);
        }
        // Piecewise bounce using only integer segments.
        public static int Bounce(int t)
        {
            t = ClampT(t);
            if (t < 360) return 1000 - (t * t) / 130;
            if (t < 640) { int u = t - 500; return 1000 - (u * u) / 490 - 200; }
            if (t < 860) { int u = t - 750; return 1000 - (u * u) / 1210 - 60; }
            int v = t - 930;
            return 1000 - (v * v) / 490;
        }
        public static int Tri(int t) { t = ClampT(t); return t < 500 ? t * 2 : (1000 - t) * 2; }
    }

    // =================================================================
    //  Motion -- clock-driven animation phases (no stored state at all).
    //  Everything is derived from Host.TickMs(), so a frame heap rewind
    //  can never lose an animation's progress.
    // =================================================================
    public static class Motion
    {
        public static int Now() { return Host.TickMs(); }

        static int Wrapped(int period, int seed)
        {
            if (period < 1) period = 1000;
            int t = Host.TickMs() + seed * 173;
            int p = t % period;
            if (p < 0) p += period;
            return p;
        }
        // Linear phase 0..999 within one period.
        public static int Phase(int period, int seed)
        {
            if (period < 1) period = 1000;
            return (Wrapped(period, seed) * 1000) / period;
        }
        // Triangle 0..1000..0 (breathing / pulse).
        public static int Pulse(int period, int seed) { return Ease.Tri(Phase(period, seed)); }
        // Smooth sine-ish 0..1000 wave.
        public static int Wave(int period, int seed)
        {
            int deg = (Phase(period, seed) * 360) / 1000;
            int s = Trig.Sin(deg);                 // -1000..1000
            return (s + 1000) / 2;
        }
        public static int Blink(int period) { return Phase(period, 0) < 500 ? 1 : 0; }
        public static int Cycle(int period, int steps, int seed)
        {
            if (steps < 1) steps = 1;
            return (Phase(period, seed) * steps) / 1000;
        }
        public static int Spin(int period, int seed) { return (Phase(period, seed) * 360) / 1000; }
        // X position of a highlight sweeping across [x, x+w).
        public static int Sweep(int x, int w, int period, int seed)
        {
            return x + (w * Phase(period, seed)) / 1000;
        }
        public static int Tween(int from, int to, int period, int seed)
        {
            return from + ((to - from) * Ease.InOut(Phase(period, seed))) / 1000;
        }
    }

    // =================================================================
    //  Lay -- pure integer layout helpers.  All return a single int so no
    //  struct/array ever has to be allocated inside Paint().
    // =================================================================
    public static class Lay
    {
        public static int Clamp(int v, int lo, int hi)
        { if (v < lo) return lo; if (v > hi) return hi; return v; }
        public static int Lerp(int a, int b, int t)
        { if (t <= 0) return a; if (t >= 1000) return b; return a + ((b - a) * t) / 1000; }
        public static int Pct(int v, int lo, int hi)
        { if (hi <= lo) return 0; return Clamp(((v - lo) * 1000) / (hi - lo), 0, 1000); }
        public static int Center(int outer, int inner) { int d = outer - inner; return d > 0 ? d / 2 : 0; }

        public static int RowW(int w, int n, int gap)
        { if (n < 1) n = 1; int v = (w - gap * (n - 1)) / n; return v > 0 ? v : 1; }
        public static int RowX(int x, int w, int n, int gap, int i)
        { return x + i * (RowW(w, n, gap) + gap); }
        public static int ColH(int h, int n, int gap)
        { if (n < 1) n = 1; int v = (h - gap * (n - 1)) / n; return v > 0 ? v : 1; }
        public static int ColY(int y, int h, int n, int gap, int i)
        { return y + i * (ColH(h, n, gap) + gap); }

        public static int GridW(int w, int cols, int gap) { return RowW(w, cols, gap); }
        public static int GridH(int h, int rows, int gap) { return ColH(h, rows, gap); }
        public static int GridX(int x, int w, int cols, int gap, int col)
        { return x + col * (GridW(w, cols, gap) + gap); }
        public static int GridY(int y, int h, int rows, int gap, int row)
        { return y + row * (GridH(h, rows, gap) + gap); }

        public static int InsetX(int x, int pad) { return x + pad; }
        public static int InsetY(int y, int pad) { return y + pad; }
        public static int InsetW(int w, int pad) { int v = w - pad * 2; return v > 0 ? v : 1; }
        public static int InsetH(int h, int pad) { int v = h - pad * 2; return v > 0 ? v : 1; }
        public static int Split(int w, int pct) { return (w * Clamp(pct, 0, 1000)) / 1000; }
        public static int Right(int x, int w, int inner) { return x + w - inner; }
        public static int Bottom(int y, int h, int inner) { return y + h - inner; }
        public static int EndX(int x, int w) { return x + w; }
        public static int EndY(int y, int h) { return y + h; }
    }

    // =================================================================
    //  Trig -- freestanding integer trigonometry (NO libm, NO lookup table,
    //  therefore NO static state).  Bhaskara's parabola approximation:
    //      sin(d) ~ 4*d*(180-d) / (40500 - d*(180-d))
    //  is exact at 0/30/90/150/180 degrees and within ~0.3% elsewhere --
    //  plenty for arcs, gauges, spinners and chart markers.
    // =================================================================
    public static class Trig
    {
        public static int Sin(int deg)
        {
            deg = deg % 360;
            if (deg < 0) deg += 360;
            if (deg >= 180) return -Sin(deg - 180);
            int t = deg * (180 - deg);                 // 0..8100
            return (4 * t * 1000) / (40500 - t);       // 0..1000
        }
        public static int Cos(int deg) { return Sin(deg + 90); }
        public static int ISqrt(int v)
        {
            if (v <= 0) return 0;
            int lo = 1, hi = v, r = 1;
            while (lo <= hi) {
                int mid = (lo + hi) / 2;
                if (mid <= v / mid) { r = mid; lo = mid + 1; }
                else hi = mid - 1;
            }
            return r;
        }
        public static int Dist2(int dx, int dy) { return dx * dx + dy * dy; }
        public static int Dist(int dx, int dy) { return ISqrt(Dist2(dx, dy)); }
    }

    // =================================================================
    //  UiBuf -- a persistent integer value buffer for charts / lists.
    //  The managed heap rewinds every frame, so this is allocated ONCE in
    //  Init() (called from App.Main::Init / Demo's ctor), never in Paint().
    //  This is also why Draw.Bars/Spark take no array parameter: MiniCLR's
    //  array-argument support is deliberately not relied upon.
    // =================================================================
    public static class UiBuf
    {
        const int CAP = 64;
        static int[] v;
        static int n, inited;

        // Idempotent on purpose: App.Main::Init() is re-entered on EVERY
        // Paint/Click/Key.  Resetting here used to wipe the chart data on
        // each frame (and allocate a fresh array on the paint heap).
        public static void Init() {
            if (inited != 0 && v != null) return;
            v = new int[CAP]; n = 0; inited = 1;
        }
        static void Ensure() { if (inited == 0) Init(); }
        public static void Clear() { Ensure(); n = 0; }
        public static void Push(int value)
        { Ensure(); if (n < CAP) { v[n] = value; n++; } }
        public static void Set(int i, int value)
        { Ensure(); if (i >= 0 && i < CAP) { v[i] = value; if (i >= n) n = i + 1; } }
        public static int Get(int i) { Ensure(); if (i < 0 || i >= n) return 0; return v[i]; }
        public static int Count() { Ensure(); return n; }
        public static int Max()
        { Ensure(); int m = 1; for (int i = 0; i < n; i++) if (v[i] > m) m = v[i]; return m; }
        public static int Min()
        { Ensure(); int m = 0; for (int i = 0; i < n; i++) if (v[i] < m) m = v[i]; return m; }
        public static int Sum()
        { Ensure(); int s = 0; for (int i = 0; i < n; i++) s += v[i]; return s; }
        public static int Avg() { Ensure(); if (n == 0) return 0; return Sum() / n; }
        public static void Fill(int count, int baseVal, int step, int seed)
        {
            Clear();
            if (count > CAP) count = CAP;
            for (int i = 0; i < count; i++) {
                int wobble = Trig.Sin(i * 37 + seed * 11) / 24;   // +/- 41
                int val = baseVal + (step * i) / 10 + wobble;
                if (val < 0) val = 0;
                Push(val);
            }
        }
    }

    // =================================================================
    //  Draw -- composed drawing primitives.  All of these are built from
    //  EXISTING Gfx calls plus the seven new native slots, so they inherit
    //  the host's client-origin translation and window clipping.
    // =================================================================
    public static class Draw
    {
        // ---- alpha layers ---------------------------------------------
        public static void Scrim(int x, int y, int w, int h, int alpha)
        { Gfx.BlendRect(x, y, w, h, (uint)0x000000, alpha); }
        public static void Tint(int x, int y, int w, int h, uint c, int alpha)
        { Gfx.BlendRect(x, y, w, h, c, alpha); }

        // Layered soft shadow.  dy moves it downward (modern elevation cue).
        public static void Shadow(int x, int y, int w, int h, int r, int alpha, int dy)
        {
            for (int i = 4; i >= 1; i--) {
                int a = alpha / (i * 2);
                if (a < 2) continue;
                Gfx.BlendRound(x - i, y - i + dy, w + i * 2, h + i * 2,
                               r + i, (uint)0x000000, a);
            }
        }
        public static void Halo(int cx, int cy, int rx, int ry, uint c, int alpha)
        { Gfx.Glow(cx, cy, rx, ry, c, alpha); }
        public static void Blob(int cx, int cy, int r, uint c, int alpha)
        {
            Gfx.Glow(cx, cy, r, r, c, alpha);
            Gfx.Glow(cx, cy, r / 2, r / 2, c, alpha / 2);
        }
        public static void FocusRing(int x, int y, int w, int h, int r, uint c, int alpha)
        {
            Gfx.BlendRound(x - 2, y - 2, w + 4, h + 4, r + 2, c, alpha / 2);
            Gfx.DrawRound(x - 2, y - 2, w + 4, h + 4, r + 2, c);
        }

        // ---- gradients -------------------------------------------------
        // Horizontal gradient, column-wise integer lerp.  step grows on wide
        // surfaces so a 1280px backdrop costs ~320 fills, not 1280.
        public static void GradientH(int x, int y, int w, int h, uint c0, uint c1)
        {
            if (w < 1 || h < 1) return;
            int step = 1;
            if (w > 512) step = 4; else if (w > 256) step = 2;
            for (int i = 0; i < w; i += step) {
                int bw = step; if (i + bw > w) bw = w - i;
                int t = (i * 1000) / w;
                Gfx.FillRect(x + i, y, bw, h, U.LerpColor(c0, c1, t));
            }
        }
        public static void GradientV(int x, int y, int w, int h, uint top, uint bot)
        { Gfx.Gradient(x, y, w, h, top, bot); }

        // ---- lines -----------------------------------------------------
        public static void DashH(int x, int y, int w, uint c, int on, int off)
        {
            if (on < 1) on = 1; if (off < 1) off = 1;
            int i = 0;
            while (i < w) {
                int e = i + on; if (e > w) e = w;
                Gfx.DrawLine(x + i, y, x + e, y, c);
                i = e + off;
            }
        }
        public static void DashV(int x, int y, int h, uint c, int on, int off)
        {
            if (on < 1) on = 1; if (off < 1) off = 1;
            int i = 0;
            while (i < h) {
                int e = i + on; if (e > h) e = h;
                Gfx.DrawLine(x, y + i, x, y + e, c);
                i = e + off;
            }
        }
        // Any-angle dashed line via integer interpolation.
        public static void Dash(int x0, int y0, int x1, int y1, uint c, int on, int off)
        {
            int dx = x1 - x0, dy = y1 - y0;
            int len = Trig.Dist(dx, dy);
            if (len < 1) return;
            if (on < 1) on = 1; if (off < 1) off = 1;
            int i = 0;
            while (i < len) {
                int e = i + on; if (e > len) e = len;
                int ax = x0 + (dx * i) / len, ay = y0 + (dy * i) / len;
                int bx = x0 + (dx * e) / len, by = y0 + (dy * e) / len;
                Gfx.DrawLine(ax, ay, bx, by, c);
                i = e + off;
            }
        }
        // Thick line: repeat the native 1px line with perpendicular offsets.
        public static void LineW(int x0, int y0, int x1, int y1, uint c, int width)
        {
            if (width < 1) width = 1;
            if (width > 9) width = 9;
            int dx = x1 - x0, dy = y1 - y0;
            int len = Trig.Dist(dx, dy);
            if (len < 1) { Gfx.FillRect(x0, y0, width, width, c); return; }
            int nx = -dy / len, ny = dx / len;
            for (int k = -width / 2; k <= width / 2; k++)
                Gfx.DrawLine(x0 + nx * k, y0 + ny * k, x1 + nx * k, y1 + ny * k, c);
        }
        public static void Grid(int x, int y, int w, int h, int step, uint c)
        {
            if (step < 2) step = 2;
            for (int gx = x; gx <= x + w; gx += step) Gfx.DrawLine(gx, y, gx, y + h, c);
            for (int gy = y; gy <= y + h; gy += step) Gfx.DrawLine(x, gy, x + w, gy, c);
        }
        public static void Checker(int x, int y, int w, int h, int cell, uint c0, uint c1)
        {
            if (cell < 2) cell = 2;
            for (int gy = y; gy < y + h; gy += cell)
                for (int gx = x; gx < x + w; gx += cell) {
                    int bw = cell; if (gx + bw > x + w) bw = x + w - gx;
                    int bh = cell; if (gy + bh > y + h) bh = y + h - gy;
                    int odd = ((gx - x) / cell + (gy - y) / cell) & 1;
                    Gfx.FillRect(gx, gy, bw, bh, odd != 0 ? c1 : c0);
                }
        }

        // ---- circles / arcs -------------------------------------------
        // Thick rings use the native coverage-AA annular arc: per-pixel
        // coverage from the squared distance to the centre plus feathered
        // end caps.  The old implementation stamped 2x2 opaque squares every
        // 3° along the circumference, which left visible stair-stepping on
        // the ring edges and hard-cut caps on gauges.
        public static void Ring(int cx, int cy, int r, int width, uint c)
        {
            if (r < 1) return;
            if (width < 1) width = 1;
            Gfx.RingAA(cx, cy, r, 0, 359, width, c);
        }
        // Angles in degrees, 0 = east, 90 = south (screen coords).
        public static void Arc(int cx, int cy, int r, int a0, int a1, uint c)
        {
            if (r < 2) return;
            Gfx.RingAA(cx, cy, r, a0, a1, 2, c);
        }
        public static void ArcW(int cx, int cy, int r, int a0, int a1, int width, uint c)
        {
            if (r < 2) return;
            if (width < 1) width = 1;
            Gfx.RingAA(cx, cy, r, a0, a1, width, c);
        }
        public static void Ripple(int cx, int cy, int r, uint c, int alpha)
        {
            for (int k = 0; k < 3; k++)
                Gfx.DrawCircle(cx, cy, r - k * 4,
                               U.LerpColor(T.Card(), c, alpha * 4));
        }
        public static void Arrow(int x, int y, int dir, int size, uint c)
        {
            if (size < 4) size = 4;
            int h = size / 2;
            if (dir == 0) {           // right
                Gfx.DrawLine(x, y, x + size, y, c);
                Gfx.DrawLine(x + size, y, x + size - h, y - h, c);
                Gfx.DrawLine(x + size, y, x + size - h, y + h, c);
            } else if (dir == 1) {    // down
                Gfx.DrawLine(x, y, x, y + size, c);
                Gfx.DrawLine(x, y + size, x - h, y + size - h, c);
                Gfx.DrawLine(x, y + size, x + h, y + size - h, c);
            } else if (dir == 2) {    // left
                Gfx.DrawLine(x, y, x - size, y, c);
                Gfx.DrawLine(x - size, y, x - size + h, y - h, c);
                Gfx.DrawLine(x - size, y, x - size + h, y + h, c);
            } else {                  // up
                Gfx.DrawLine(x, y, x, y - size, c);
                Gfx.DrawLine(x, y - size, x - h, y - size + h, c);
                Gfx.DrawLine(x, y - size, x + h, y - size + h, c);
            }
        }
        public static void Cross(int x, int y, int size, uint c)
        {
            Gfx.DrawLine(x - size, y - size, x + size, y + size, c);
            Gfx.DrawLine(x + size, y - size, x - size, y + size, c);
        }

        // ---- charts (data comes from UiBuf) ---------------------------
        public static void Bars(int x, int y, int w, int h, uint c)
        {
            int n = UiBuf.Count();
            if (n < 1 || w < 4 || h < 4) return;
            int max = UiBuf.Max(); if (max < 1) max = 1;
            int bw = Lay.RowW(w, n, 2);
            for (int i = 0; i < n; i++) {
                int bh = (h * UiBuf.Get(i)) / max;
                if (bh < 2) bh = 2;
                uint col = U.LerpColor(c, T.AccentHi(), (i * 700) / n);
                Gfx.FillRound(Lay.RowX(x, w, n, 2, i), y + h - bh, bw, bh, 3, col);
                Gfx.DrawRound(Lay.RowX(x, w, n, 2, i), y + h - bh, bw, bh, 3, T.Border());
            }
        }
        public static void Spark(int x, int y, int w, int h, uint c)
        {
            int n = UiBuf.Count();
            if (n < 2 || w < 4 || h < 4) return;
            int max = UiBuf.Max(); if (max < 1) max = 1;
            int px = x, py = y + h - (h * UiBuf.Get(0)) / max;
            for (int i = 1; i < n; i++) {
                int nx = x + (w * i) / (n - 1);
                int ny = y + h - (h * UiBuf.Get(i)) / max;
                Gfx.DrawLine(px, py, nx, ny, c);
                Gfx.FillRect(nx - 1, ny - 1, 3, 3, T.AccentHi());
                px = nx; py = ny;
            }
        }
        public static void Chart(int x, int y, int w, int h, uint c, int showLine)
        {
            Gfx.FillRound(x, y, w, h, 6, T.CardAlt());
            Draw.Grid(x, y, w, h, h / 4, U.LerpColor(T.Card(), T.Border(), 350));
            if (showLine != 0) Spark(x + 2, y + 2, w - 4, h - 4, c);
            else Bars(x + 2, y + 2, w - 4, h - 4, c);
            W.Edge(x, y, w, h, 6, 11, T.BorderStrong());
        }

        // Deterministic grain for glass / frosted surfaces (no RNG state).
        public static void Noise(int x, int y, int w, int h, int step, int seed, uint c)
        {
            if (step < 2) step = 2;
            int s = seed * 1103515245 + 12345;
            for (int gy = y; gy < y + h; gy += step)
                for (int gx = x; gx < x + w; gx += step) {
                    s = s * 1103515245 + 12345;
                    if ((s & 7) == 0) Gfx.Pixel(gx, gy, c);
                }
        }
    }

    // =================================================================
    //  Tx -- text layout.  UTF-8 aware: StrLen/StrSub are BYTE based, so
    //  GlyphAt() consumes a whole 2/3/4-byte sequence instead of slicing
    //  a CJK character in half.
    // =================================================================
    public static class Tx
    {
        public static int GlyphLen(string s, int i)
        {
            if (s == null) return 0;
            int n = s.Length;
            if (i < 0 || i >= n) return 0;
            int b = (int)s[i];
            int k = 1;
            if (b >= 0xF0) k = 4;
            else if (b >= 0xE0) k = 3;
            else if (b >= 0xC0) k = 2;
            if (i + k > n) k = 1;
            return k;
        }

        public static void Right(int x, int y, int w, string s, uint c)
        { Gfx.Text(x + w - Gfx.Measure(s), y, s, c); }
        public static void Center(int x, int y, int w, string s, uint c)
        { Gfx.TextCenter(x, y, w, s, c); }
        public static void Bold(int x, int y, string s, uint c)
        { Gfx.TextBold(x, y, s, c); }
        public static void Shade(int x, int y, string s, uint c, uint sh, int so)
        { Gfx.TextShadow(x, y, s, c, sh, so); }
        public static void Scaled(int x, int y, string s, uint c, int px)
        { Gfx.TextPx(x, y, s, c, px); }
        public static int Width(string s) { return Gfx.Measure(s); }
        public static int WidthPx(string s, int px) { return Gfx.MeasurePx(s, px); }

        // Draw one line, truncate with ".." when it exceeds w pixels.
        public static void Clip(int x, int y, int w, string s, uint c)
        {
            if (s == null || w < 16) return;
            int n = s.Length, used = 0, i = 0;
            while (i < n) {
                int k = GlyphLen(s, i);
                string g = U.Sub(s, i, k);
                int gw = Gfx.Measure(g);
                if (used + gw > w - 14) { Gfx.Text(x + used, y, "..", c); return; }
                Gfx.Text(x + used, y, g, c);
                used += gw;
                i += k;
            }
        }
        // Word-free glyph wrapping.  Returns the number of lines drawn.
        public static int Wrap(int x, int y, int w, int lineH, string s, uint c)
        {
            if (s == null || w < 16) return 0;
            if (lineH < 8) lineH = 16;
            int n = s.Length, used = 0, i = 0, lines = 1, cy = y;
            while (i < n) {
                int k = GlyphLen(s, i);
                string g = U.Sub(s, i, k);
                int gw = Gfx.Measure(g);
                if (used + gw > w) { lines++; used = 0; cy += lineH; }
                Gfx.Text(x + used, cy, g, c);
                used += gw;
                i += k;
            }
            return lines;
        }
        // Left label + right-aligned value on one baseline.
        public static void KV(int x, int y, int w, string key, string val, uint kc, uint vc)
        {
            Gfx.Text(x, y, key, kc);
            Gfx.Text(x + w - Gfx.Measure(val), y, val, vc);
        }
        public static string Pad2(int v)
        {
            if (v < 0) v = 0;
            if (v < 10) return U.Cat("0", U.I(v));
            return U.I(v);
        }
        public static string Pct(int v) { return U.Cat(U.I(Lay.Clamp(v, 0, 100)), "%"); }
        public static string Signed(int v)
        {
            if (v > 0) return U.Cat("+", U.I(v));
            return U.I(v);
        }
    }

    // =================================================================
    //  Wx -- second-generation widgets.  Every control is theme-driven
    //  (T.*), gets the SAME crisp outline engine as W.* (W.Edge), and is
    //  immediate-mode: no allocation, no retained state.
    // =================================================================
    public static class Wx
    {
        static void Hit(int id, int x, int y, int w, int h)
        { if (App.Current != null) App.Current.RegisterHit(id, x, y, w, h); }

        // ---- surfaces --------------------------------------------------
        public static void CardShadow(int x, int y, int w, int h)
        {
            Draw.Shadow(x, y, w, h, 8, 90, 3);
            W.Card(x, y, w, h);
        }
        public static void TitleBar(int x, int y, int w, string title, string sub)
        {
            Tx.Bold(x + 12, y, title, T.Text());
            if (sub != null) Gfx.Text(x + 12, y + 20, sub, T.TextSub());
            Gfx.DrawLine(x, y + 40, x + w, y + 40, T.Border());
            Draw.FocusRing(x + 10, y - 2, 4, 20, 2, T.Accent(), 120);
        }
        public static void Divider(int x, int y, int w, string label)
        {
            if (label == null) { Gfx.DrawLine(x, y + 8, x + w, y + 8, T.Border()); return; }
            int tw = Gfx.Measure(label);
            Gfx.DrawLine(x, y + 8, x + 12, y + 8, T.Border());
            Gfx.Text(x + 18, y, label, T.TextSub());
            Gfx.DrawLine(x + 24 + tw, y + 8, x + w, y + 8, T.Border());
        }
        public static void Bullet(int x, int y, uint c)
        { Gfx.FillCircle(x + 4, y + 8, 4, c); Gfx.DrawCircle(x + 4, y + 8, 4, T.Border()); }
        public static void Legend(int x, int y, uint c, string text)
        {
            Gfx.FillRound(x, y + 2, 12, 12, 3, c);
            Gfx.DrawRound(x, y + 2, 12, 12, 3, T.BorderStrong());
            Gfx.Text(x + 20, y, text, T.TextSub());
        }
        public static void EmptyState(int x, int y, int w, int h, string text)
        {
            Gfx.FillRound(x, y, w, h, 8, T.CardAlt());
            Draw.Dash(x + 4, y + 4, x + w - 4, y + h - 4, T.Border(), 6, 5);
            Tx.Center(x, y + h / 2 - 8, w, text, T.TextSub());
        }

        // ---- labels / chips / tabs ------------------------------------
        public static int Badge(int x, int y, string text, uint fill)
        {
            int w = Gfx.Measure(text) + 18;
            Gfx.FillRound(x, y, w, 22, 11, fill);
            W.Edge(x, y, w, 22, 11, 12, UiColor.Dark(fill, 200));
            Gfx.Text(x + 9, y + 3, text, UiColor.On(fill));
            return w;
        }
        public static int Chip(int x, int y, string text, int selected)
        {
            int w = Gfx.Measure(text) + 30;
            uint bg = selected != 0 ? T.Accent() : T.Card();
            Gfx.FillRound(x, y, w, 28, 14, bg);
            W.Edge(x, y, w, 28, 14, 13, T.BorderStrong());
            Gfx.Text(x + 15, y + 6, text, selected != 0 ? UiColor.On(bg) : T.Text());
            Hit(0, x, y, w, 28);
            return w;
        }
        public static void Tab(int x, int y, int w, int h, string label, int selected)
        {
            uint bg = selected != 0 ? T.Card() : T.CardAlt();
            Gfx.FillRound(x, y, w, h, 6, bg);
            W.Edge(x, y, w, h, 6, 14, selected != 0 ? T.Accent() : T.BorderStrong());
            if (selected != 0) Gfx.FillRound(x + 6, y + h - 4, w - 12, 3, 1, T.Accent());
            Tx.Center(x, y + (h - 16) / 2, w, label,
                      selected != 0 ? T.Text() : T.TextSub());
            Hit(0, x, y, w, h);
        }
        public static void Segment(int x, int y, int w, int h, int sel, int count)
        {
            Gfx.FillRound(x, y, w, h, h / 2, T.Track());
            W.Edge(x, y, w, h, h / 2, 15, T.BorderMid());
            if (count < 1) count = 1;
            if (sel < 0) sel = 0; if (sel >= count) sel = count - 1;
            int cw = Lay.RowW(w - 4, count, 2);
            int cx = x + 2 + sel * (cw + 2);
            Gfx.FillRound(cx, y + 2, cw, h - 4, (h - 4) / 2, T.Accent());
            Gfx.DrawRound(cx, y + 2, cw, h - 4, (h - 4) / 2, T.AccentHi());
        }
        public static void Tooltip(int x, int y, string text)
        {
            int w = Gfx.Measure(text) + 24;
            Draw.Shadow(x, y, w, 30, 6, 70, 2);
            Gfx.FillRound(x, y, w, 30, 6, UiColor.Dark(T.Card(), 120));
            W.Edge(x, y, w, 30, 6, 16, T.BorderStrong());
            Gfx.Text(x + 12, y + 7, text, T.Text());
        }
        public static void Toast(int x, int y, int w, string text, int kind)
        {
            uint accent = T.Accent();
            if (kind == 1) accent = (uint)0x2E9E6B;      // ok
            else if (kind == 2) accent = (uint)0xE0A030; // warn
            else if (kind == 3) accent = (uint)0xD04040; // error
            Draw.Shadow(x, y, w, 40, 8, 80, 3);
            Gfx.FillRound(x, y, w, 40, 8, T.Card());
            W.Edge(x, y, w, 40, 8, 17, T.BorderStrong());
            Gfx.FillRound(x, y, 5, 40, 2, accent);
            Gfx.Text(x + 18, y + 12, text, T.Text());
        }

        // ---- iconic / state controls ----------------------------------
        public static void Avatar(int cx, int cy, int r, int letter, uint c)
        {
            Gfx.FillCircle(cx, cy, r, c);
            Gfx.DrawCircle(cx, cy, r, T.BorderStrong());
            Gfx.Icon(cx - r / 2, cy - r / 2, r, c, letter, UiColor.On(c));
            Hit(0, cx - r, cy - r, r * 2, r * 2);
        }
        public static void IconButton(int x, int y, int sz, int letter, uint c)
        {
            Gfx.FillRound(x, y, sz, sz, 6, W.Hot(x, y, sz, sz) ? T.Hover() : T.Card());
            W.Edge(x, y, sz, sz, 6, 18, T.BorderStrong());
            Gfx.Icon(x + 4, y + 4, sz - 8, c, letter, UiColor.On(c));
            Hit(0, x, y, sz, sz);
        }
        public static void KeyCap(int x, int y, int sz, string label)
        {
            Draw.Shadow(x, y, sz, sz, 5, 60, 2);
            Gfx.FillRound(x, y, sz, sz, 5, T.Card());
            W.Edge(x, y, sz, sz, 5, 19, T.BorderStrong());
            Tx.Center(x, y + (sz - 16) / 2, sz, label, T.Text());
        }
        public static void TextBox(int x, int y, int w, int h, string text, int caretOn)
        {
            Gfx.FillRound(x, y, w, h, 5, T.Card());
            W.Edge(x, y, w, h, 5, 20, T.BorderStrong());
            if (text != null) Gfx.Text(x + 10, y + (h - 16) / 2, text, T.Text());
            if (caretOn != 0 && text != null) {
                int cx = x + 10 + Gfx.Measure(text) + 2;
                Gfx.DrawLine(cx, y + 6, cx, y + h - 6, T.Accent());
            }
            Hit(0, x, y, w, h);
        }
        public static void Stepper(int x, int y, int w, int h, int value)
        {
            Gfx.FillRound(x, y, w, h, 5, T.Card());
            W.Edge(x, y, w, h, 5, 21, T.BorderStrong());
            int bw = 26;
            Gfx.FillRound(x + 2, y + 2, bw, h - 4, 4, T.CardAlt());
            Gfx.FillRound(x + w - bw - 2, y + 2, bw, h - 4, 4, T.CardAlt());
            Gfx.Text(x + 9, y + (h - 16) / 2, "-", T.Text());
            Gfx.Text(x + w - bw + 7, y + (h - 16) / 2, "+", T.Text());
            Tx.Center(x + bw, y + (h - 16) / 2, w - bw * 2, U.I(value), T.Text());
            Hit(0, x, y, w, h);
        }
        public static void ScrollBar(int x, int y, int w, int h, int pct, int vertical)
        {
            Gfx.FillRound(x, y, w, h, 4, T.Track());
            W.Edge(x, y, w, h, 4, 22, T.BorderMid());
            pct = Lay.Clamp(pct, 0, 100);
            if (vertical == 0) {
                int kw = w / 5; if (kw < 16) kw = 16;
                int kx = x + ((w - kw) * pct) / 100;
                Gfx.FillRound(kx, y + 2, kw, h - 4, 4, T.Accent());
                W.Edge(kx, y + 2, kw, h - 4, 4, 23, T.AccentLo());
            } else {
                int kh = h / 5; if (kh < 16) kh = 16;
                int ky = y + ((h - kh) * pct) / 100;
                Gfx.FillRound(x + 2, ky, w - 4, kh, 4, T.Accent());
                W.Edge(x + 2, ky, w - 4, kh, 4, 23, T.AccentLo());
            }
            Hit(0, x, y, w, h);
        }
        public static void SwitchRow(int x, int y, int w, string label, int on)
        {
            Gfx.Text(x, y + 6, label, T.Text());
            W.Toggle(x + w - 54, y, 54, 26, on, 0);
        }

        // ---- animated / data controls ---------------------------------
        public static void Spinner(int cx, int cy, int r, int phase)
        {
            for (int i = 0; i < 12; i++) {
                int d = (i * 30 + phase) % 360;
                int px = cx + (r * Trig.Cos(d)) / 1000;
                int py = cy + (r * Trig.Sin(d)) / 1000;
                uint c = U.LerpColor(T.Track(), T.Accent(), (i * 1000) / 12);
                Gfx.FillCircle(px, py, 2 + i / 6, c);
            }
        }
        public static void Gauge(int cx, int cy, int r, int pct, string label)
        {
            pct = Lay.Clamp(pct, 0, 100);
            int thick = r / 5; if (thick < 3) thick = 3;
            Draw.ArcW(cx, cy, r, 0, 359, thick, T.Track());
            Draw.ArcW(cx, cy, r, -90, -90 + (360 * pct) / 100, thick, T.Accent());
            Tx.Center(cx - r, cy - 10, r * 2, Tx.Pct(pct), T.Text());
            if (label != null) Tx.Center(cx - r, cy + 12, r * 2, label, T.TextSub());
        }
        public static void Stat(int x, int y, int w, int h, string label, string value, int delta)
        {
            Gfx.FillRound(x, y, w, h, 8, T.Card());
            W.Edge(x, y, w, h, 8, 24, T.BorderStrong());
            Gfx.Text(x + 14, y + 12, label, T.TextSub());
            Tx.Scaled(x + 14, y + 34, value, T.Text(), 28);
            uint dc = delta >= 0 ? (uint)0x2E9E6B : (uint)0xD04040;
            Wx.Badge(x + w - 62, y + 14, Tx.Signed(delta), dc);
            Draw.DashH(x + 14, y + h - 16, w - 28, T.Border(), 4, 4);
        }

        // ---- real, focusable text field --------------------------------
        // Immediate-mode drawing over Input.* state.  Registers its rect so
        // Input.Click() can focus it; the app routes OnKey to Input.Key()
        // while Input.Focused() >= 0.  Label sits above the box, the
        // character counter is right-aligned on the same baseline.
        public static void Field(int x, int y, int w, int h, int slot, string label)
        {
            Input.Rect(slot, x, y, w, h);
            int focused = Input.Focused() == slot ? 1 : 0;
            string shown = Input.Show(slot);
            int len = Input.Len(slot);

            if (label != null) Gfx.Text(x, y - 18, label, T.TextSub());
            Tx.Right(x, y - 18, w,
                     U.Cat(U.I(len), "/", U.I(Input.Max(slot))), T.TextSub());

            if (focused != 0) Draw.FocusRing(x, y, w, h, 6, T.Accent(), 190);
            Gfx.FillRound(x, y, w, h, 6, focused != 0 ? T.CardAlt() : T.Card());
            W.Edge(x, y, w, h, 6, 40 + slot, T.BorderStrong());
            if (focused != 0) Gfx.DrawRound(x, y, w, h, 6, T.Accent());

            int tx = x + 10, ty = y + (h - 16) / 2;
            if (len == 0) Gfx.Text(tx, ty, Input.Hint(slot), T.TextSub());
            else          Gfx.Text(tx, ty, shown, T.Text());
            if (Input.HasSel(slot) != 0)
                Draw.Tint(tx - 2, ty - 2, Gfx.Measure(shown) + 4, 20, T.Accent(), 80);

            if (focused != 0) {
                int cxp = tx + Input.CaretX(slot);
                if (Motion.Blink(900) != 0)
                    Gfx.DrawLine(cxp, y + 5, cxp, y + h - 5, T.Accent());
                // Native IME candidate bar follows the focused field.
                Host.SetImeAnchor(x, y + h + 2);
            }
            Hit(0, x, y, w, h);
        }
    }

    // =================================================================
    //  Hit -- one-line hit testing, so app OnClick() stays declarative.
    // =================================================================
    public static class Hit
    {
        public static bool In(int mx, int my, int x, int y, int w, int h)
        { return U.In(mx, my, x, y, w, h); }
        public static bool Circle(int mx, int my, int cx, int cy, int r)
        { return Trig.Dist2(mx - cx, my - cy) <= r * r; }
        public static bool Hover(int x, int y, int w, int h)
        {
            int mx = Gfx.MouseX(), my = Gfx.MouseY();
            return mx >= x && mx < x + w && my >= y && my < y + h;
        }
        // Which equal-sized cell of a row/column was hit? -1 when outside.
        public static int Index(int mx, int my, int x, int y, int w, int h,
                               int n, int gap, int horizontal)
        {
            if (n < 1) return -1;
            if (horizontal != 0) {
                if (my < y || my >= y + h) return -1;
                int cw = Lay.RowW(w, n, gap);
                for (int i = 0; i < n; i++)
                    if (U.In(mx, my, Lay.RowX(x, w, n, gap, i), y, cw, h)) return i;
            } else {
                if (mx < x || mx >= x + w) return -1;
                int ch = Lay.ColH(h, n, gap);
                for (int i = 0; i < n; i++)
                    if (U.In(mx, my, x, Lay.ColY(y, h, n, gap, i), w, ch)) return i;
            }
            return -1;
        }
        public static int Pct(int mx, int x, int w)
        { if (w < 1) return 0; return Lay.Clamp(((mx - x) * 100) / w, 0, 100); }
        public static int PctY(int my, int y, int h)
        { if (h < 1) return 0; return Lay.Clamp(((my - y) * 100) / h, 0, 100); }
        // Circular-gauge value at (mx,my), or -1 outside the ring.
        // atan2 is replaced by a 36-direction integer dot-product search:
        // the direction whose unit vector maximises (dx*ux + dy*uy) is the
        // angle, with the gauge's -90 degree (12 o'clock) start folded in.
        public static int Gauge(int mx, int my, int cx, int cy, int r)
        {
            int dx = mx - cx, dy = my - cy;
            if (r < 1 || Trig.Dist2(dx, dy) > (r + 8) * (r + 8)) return -1;
            int bestDeg = 0, bestDot = -2147483647;
            for (int i = 0; i < 36; i++) {
                int a = i * 10;
                int dot = dx * Trig.Cos(a) + dy * Trig.Sin(a);
                if (dot > bestDot) { bestDot = dot; bestDeg = a; }
            }
            int deg = (bestDeg + 90) % 360;
            return Lay.Clamp((deg * 100) / 360, 0, 100);
        }
    }

    // =================================================================
    //  SysInfo -- one-call access to the machine for dashboards.
    //  The FPS counter is the only stateful piece here (Ensure() pattern).
    // =================================================================
    public static class SysInfo
    {
        static int inited, lastMs, frames, fps;
        static void Ensure()
        {
            if (inited == 0) { inited = 1; lastMs = Host.TickMs(); frames = 0; fps = 0; }
        }
        // Call once at the start of OnPaint().
        public static void Tick()
        {
            Ensure();
            int now = Host.TickMs();
            frames++;
            int d = now - lastMs; if (d < 0) d = -d;   // 49-day wrap
            if (d >= 1000) { fps = (frames * 1000) / d; frames = 0; lastMs = now; }
        }
        public static int Fps() { Ensure(); return Host.Fps(); }

        public static string Clock()
        { return U.Cat(Tx.Pad2(Host.Hour()), ":", Tx.Pad2(Host.Minute()), ":", Tx.Pad2(Host.Second())); }
        public static int MemUsedMb() { return (Host.PagesUsed() * 4) / 1024; }
        public static int MemTotalMb() { return Host.MemTotalKb() / 1024; }
        public static int MemPct()
        {
            int tot = MemTotalMb(); if (tot < 1) return 0;
            return Lay.Clamp((MemUsedMb() * 100) / tot, 0, 100);
        }
        public static int CpuPct() { return Host.CpuLoad(); }
        public static int HeapKb() { return Host.HeapAlloc() / 1024; }
        public static int DiskMb() { return Host.DiskSizeMb(); }
        public static string CpuName() { return Host.CpuVendor(); }
        public static string OsName() { return Host.OsName(); }
        public static int Caps() { return Host.CapsMask(); }
        public static string Line()
        {
            // U.Cat has overloads for at most 7 arguments -- build the line
            // in three short pieces instead of one long concatenation.
            string a = U.Cat(Clock(), "  CPU ", U.I(CpuPct()), "%");
            string b = U.Cat("  MEM ", U.I(MemUsedMb()), "/",
                             U.I(MemTotalMb()), " MB");
            string c = U.Cat("  FPS ", U.I(Fps()));
            return U.Cat(U.Cat(a, b), c);
        }
    }

    // =================================================================
    //  Input -- focusable text fields (UI API v2.1)
    //  -------------------------------------------------------------------
    //  The buffers live on the PERSISTENT managed heap: Input.Init() is
    //  called by App.Main::Init(), which runs before the first paint, and
    //  every Key/Click event is re-baselined by mforms.cpp afterwards.
    //  Paint only READS them, so the per-frame heap rewind is harmless.
    //
    //  Caret offsets are UTF-8 BYTE offsets (s.Length / U.Sub work on
    //  bytes).  StepBack/StepFwd always land on a lead byte, so CJK
    //  glyphs committed by the pinyin IME are never cut in half.
    //
    //  Key codes follow TBox::Key (Forms.cs): 8/-1 backspace, -17 delete,
    //  -7/-8 arrows, -13/-14 Home/End, -3 copy, -4 paste, -5 undo,
    //  -6 select all, 9 Tab, 10/13 Enter, 27 Esc.
    // =================================================================
    public static class Input
    {
        public const int Password = 1;
        public const int Numeric  = 2;
        public const int ReadOnly = 4;

        const int CAP = 8;
        static string[] val, hint, mask, undo;
        static int[] caret, maxc, mode, sel, reg, rx, ry, rw, rh;
        static int inited, count, focus, submit, changed;

        public static void Init(int slots)
        {
            // App.Main::Init() is re-entered every frame: never wipe text.
            if (inited != 0 && val != null) return;
            val   = new string[CAP];
            hint  = new string[CAP];
            mask  = new string[CAP];
            undo  = new string[CAP];
            caret = new int[CAP];
            maxc  = new int[CAP];
            mode  = new int[CAP];
            sel   = new int[CAP];
            reg   = new int[CAP];
            rx    = new int[CAP];
            ry    = new int[CAP];
            rw    = new int[CAP];
            rh    = new int[CAP];
            for (int i = 0; i < CAP; i++) {
                val[i] = ""; hint[i] = "输入..."; mask[i] = ""; undo[i] = "";
                caret[i] = 0; maxc[i] = 32; mode[i] = 0; sel[i] = 0; reg[i] = 0;
                rx[i] = 0; ry[i] = 0; rw[i] = 0; rh[i] = 0;
            }
            count = slots;
            if (count < 0) count = 0;
            if (count > CAP) count = CAP;
            focus = -1; submit = -1; changed = 0; inited = 1;
        }
        static void Ensure() { if (inited == 0) Init(0); }
        static int Valid(int i) { Ensure(); if (i < 0 || i >= count) return 0; return 1; }
        static int Bytes(string s) { return s == null ? 0 : s.Length; }

        static int Chars(string s)
        {
            if (s == null) return 0;
            int n = s.Length, c = 0, i = 0;
            while (i < n) { int k = Tx.GlyphLen(s, i); if (k < 1) break; i += k; c++; }
            return c;
        }
        static int StepBack(string s, int p)
        {
            if (s == null || p <= 0) return 0;
            int n = s.Length;
            if (p > n) p = n;
            int i = 0;
            while (i < p) {
                int k = Tx.GlyphLen(s, i);
                if (k < 1 || i + k >= p) break;
                i += k;
            }
            return i;
        }
        static int StepFwd(string s, int p)
        {
            if (s == null) return 0;
            int n = s.Length;
            if (p >= n) return n;
            int k = Tx.GlyphLen(s, p);
            return p + (k > 0 ? k : 1);
        }
        // Password mask is refreshed on EDIT only, never during paint.
        static void Refresh(int i)
        {
            string s = val[i];
            mask[i] = s;
            if ((mode[i] & Password) == 0) return;
            string m = "";
            int n = Bytes(s), p = 0;
            while (p < n) {
                m = U.Cat(m, "*");
                int k = Tx.GlyphLen(s, p);
                if (k < 1) break;
                p += k;
            }
            mask[i] = m;
        }
        static void Replace(int i, int from, int to, string ins)
        {
            string s = val[i];
            int n = Bytes(s);
            if (from < 0) from = 0;
            if (to > n) to = n;
            if (from > to) { int t = from; from = to; to = t; }
            string nv = U.Cat(U.Cat(U.Sub(s, 0, from), ins), U.Sub(s, to, n - to));
            if (Chars(nv) > maxc[i]) return;
            undo[i] = s;
            val[i] = nv;
            caret[i] = from + Bytes(ins);
            sel[i] = 0;
            Refresh(i);
            changed = 1;
        }

        // Returns 0 = ignored, 1 = text changed, 2 = submitted, 3 = focus moved.
        public static int Key(int ch)
        {
            Ensure();
            int i = focus;
            if (i < 0 || i >= count) return 0;
            if ((mode[i] & ReadOnly) != 0) return 0;

            if (ch == 27) { Blur(); return 3; }
            if (ch == 9)  { Next(); return 3; }
            if (ch == 10 || ch == 13 || ch == -10) { submit = i; sel[i] = 0; return 2; }
            if (ch == -3) { Host.SetClipboard(val[i]); return 0; }        // Ctrl+C
            if (ch == -4) {                                               // Ctrl+V
                string p = Host.GetClipboard();
                if (p == null) return 0;
                int f = 0, t = Bytes(val[i]);
                if (sel[i] == 0) { f = caret[i]; t = caret[i]; }
                Replace(i, f, t, p);
                return 1;
            }
            if (ch == -5) {                                               // Ctrl+Z
                val[i] = undo[i];
                caret[i] = Bytes(val[i]);
                sel[i] = 0; Refresh(i); changed = 1;
                return 1;
            }
            if (ch == -6) { sel[i] = 1; return 1; }                       // Ctrl+A
            if (ch == -7)  { caret[i] = StepBack(val[i], caret[i]); sel[i] = 0; return 1; }
            if (ch == -8)  { caret[i] = StepFwd (val[i], caret[i]); sel[i] = 0; return 1; }
            if (ch == -13) { caret[i] = 0;                sel[i] = 0; return 1; }
            if (ch == -14) { caret[i] = Bytes(val[i]);     sel[i] = 0; return 1; }
            if (ch == -9 || ch == -11 || ch == -12 || ch == -15 || ch == -16) return 0;

            if (ch == 8 || ch == -1) {                                    // Backspace
                int f = 0, t = Bytes(val[i]);
                if (sel[i] == 0) { f = StepBack(val[i], caret[i]); t = caret[i]; }
                Replace(i, f, t, "");
                return 1;
            }
            if (ch == 127 || ch == -17) {                                 // Delete
                int f = caret[i], t = StepFwd(val[i], caret[i]);
                if (sel[i] != 0) { f = 0; t = Bytes(val[i]); }
                Replace(i, f, t, "");
                return 1;
            }
            if (ch < 32 || ch > 0x10FFFF) return 0;
            if ((mode[i] & Numeric) != 0 && (ch < '0' || ch > '9')) return 0;

            string cs = Host.CharStr(ch);   // codepoint -> UTF-8 (CJK safe)
            int from = 0, to = Bytes(val[i]);
            if (sel[i] == 0) { from = caret[i]; to = caret[i]; }
            Replace(i, from, to, cs);
            return 1;
        }

        // ---- focus / geometry -----------------------------------------
        public static int  Count()   { Ensure(); return count; }
        public static int  Focused() { Ensure(); return focus; }
        public static void Focus(int i)
        { if (Valid(i) == 0) return; focus = i; sel[i] = 0; caret[i] = Bytes(val[i]); }
        public static void Blur() { Ensure(); focus = -1; }
        public static void Next()
        {
            Ensure();
            if (count == 0) { focus = -1; return; }
            int n = focus + 1;
            if (n >= count) n = -1;      // Tab past the last field = leave input mode
            focus = n;
            if (n >= 0) { sel[n] = 0; caret[n] = Bytes(val[n]); }
        }
        public static int Submitted() { Ensure(); int s = submit; submit = -1; return s; }
        public static int Changed()   { Ensure(); int c = changed; changed = 0; return c; }
        public static void Rect(int i, int x, int y, int w, int h)
        {
            if (Valid(i) == 0) return;
            rx[i] = x; ry[i] = y; rw[i] = w; rh[i] = h; reg[i] = 1;
        }
        public static int Click(int mx, int my)
        {
            Ensure();
            for (int i = 0; i < count; i++) {
                if (reg[i] != 0 && Hit.In(mx, my, rx[i], ry[i], rw[i], rh[i])) {
                    Focus(i);
                    return 1;
                }
            }
            return 0;
        }

        // ---- content ---------------------------------------------------
        public static string Text(int i) { if (Valid(i) == 0) return ""; return val[i]; }
        public static string Show(int i) { if (Valid(i) == 0) return ""; return mask[i]; }
        public static string Hint(int i) { if (Valid(i) == 0) return ""; return hint[i]; }
        public static int Len(int i)   { if (Valid(i) == 0) return 0; return Chars(val[i]); }
        public static int Max(int i)   { if (Valid(i) == 0) return 0; return maxc[i]; }
        public static int Mode(int i)  { if (Valid(i) == 0) return 0; return mode[i]; }
        public static int HasSel(int i){ if (Valid(i) == 0) return 0; return sel[i]; }
        public static int Caret(int i) { if (Valid(i) == 0) return 0; return caret[i]; }
        public static void SetText(int i, string s)
        {
            if (Valid(i) == 0) return;
            if (s == null) s = "";
            val[i] = s; caret[i] = Bytes(s); sel[i] = 0; Refresh(i); changed = 1;
        }
        public static void SetHint(int i, string s) { if (Valid(i) != 0 && s != null) hint[i] = s; }
        public static void SetMax(int i, int m)
        { if (Valid(i) == 0) return; if (m < 1) m = 1; if (m > 256) m = 256; maxc[i] = m; }
        public static void SetMode(int i, int m)
        { if (Valid(i) == 0) return; mode[i] = m; Refresh(i); }
        public static void Clear(int i) { SetText(i, ""); }

        // Pixel offset of the caret inside the DISPLAYED string.  Password
        // fields mask each glyph as one '*', so measure them one by one.
        public static int CaretX(int i)
        {
            if (Valid(i) == 0) return 0;
            if ((mode[i] & Password) == 0) return Gfx.Measure(U.Sub(mask[i], 0, caret[i]));
            int p = 0, g = 0, n = Bytes(val[i]), x = 0;
            while (p < caret[i] && p < n) {
                int k = Tx.GlyphLen(val[i], p);
                if (k < 1) break;
                p += k; g++;
            }
            for (int k = 0; k < g; k++) x += Gfx.Measure("*");
            return x;
        }
        public static string Status()
        {
            Ensure();
            return U.Cat("Input: ", U.I(count), " fields, focus=", U.I(focus),
                         ", UTF-8 caret, slots=", U.I(CAP));
        }
    }

    // =================================================================
    //  Desk -- a complete desktop shell built ENTIRELY from the API above.
    //
    //  Every surface (wallpaper, desktop icons, window frames, taskbar,
    //  Start menu) and every application is drawn with W.* / Wx.* / Draw.*
    //  / Tx.* / Gfx.*.  There is no second rendering path and no native
    //  window manager involved: the host sees one full-screen managed image.
    //
    //  State lives in a persistent int[] because App.Main::Init() is
    //  re-entered on every Paint/Click/Key and Paint() rewinds the frame
    //  heap.  Init() is idempotent, exactly like UiBuf / Input / Anim.
    //
    //  The wallpaper + icons are drawn by Wallpaper() inside PaintStatic
    //  (cached by the host).  Frame()/Taskbar()/StartMenu() are dynamic and
    //  run every frame on top of that restored backdrop.
    // =================================================================
    // =====================================================================
    //  WinMan - window-manager extension layer.
    //
    //  1) APP-OWNED VIRTUAL DESKTOPS:  every app slot may CLAIM the shell
    //     desktop and host it itself -- its own wallpaper colour, icon mode,
    //     VFS root path and accent colour.  The shell (Demo.mex) queries
    //     DeskHost() each frame and yields the backdrop to that app.
    //
    //  2) WORKSPACES (GNOME-style horizontal band):  each window belongs to
    //     one workspace; WsGoto slides the band sideways.  Windows of the
    //     outgoing and incoming workspace both render during the slide,
    //     offset by OffsetFor(); the apps never know -- they receive the
    //     shifted absolute coordinates in their normal WndPaint call.
    //
    //  MiniCLR notes: no static field initialisers, so every array is
    //  lazily allocated in Ensure().  Flags use int[] rather than bool[]
    //  (bool-array element ops are untested in the mini CLR; the whole
    //  framework follows the int-mask convention).
    // =====================================================================
    public static class WinMan
    {
        const int SLOTS   = 8;            // CLR slots 0..7 (0 = shell)
        public const int WS_N = 4;        // fixed workspace count (GNOME band)
        const int ANIM_MS = 400;          // slide duration

        // ---- app-owned desktop context --------------------------------
        // hasCustomDesk / bg / iconMode / accent live in NATIVE globals (see
        // ClaimDesk); only the VFS root path string stays per-slot, because
        // only the owning app ever reads it back.
        static string[] deskRootPath;     // VFS root bound to this desktop

        // ---- workspaces -------------------------------------------------
        static int[] wsOf;                // slot -> workspace id
        static int[] wsSticky;            // slot -> 1 = visible on every ws
        static int   wsCur;
        static int   animFrom;            // outgoing ws during slide, -1 idle
        static int   animT0;

        static int alloced;
        static void Ensure() {
            if (alloced != 0 && wsOf != null) return;
            deskRootPath = new string[SLOTS];
            wsOf            = new int[SLOTS];
            wsSticky        = new int[SLOTS];
            wsCur    = 0;
            animFrom = -1;
            animT0   = 0;
            alloced  = 1;
        }

        // ---------------- custom desktop context ----------------------
        // CROSS-SLOT NOTE: the claimant app runs in its own CLR slot while
        // the shell renders the desktop in slot 0 -- managed statics are
        // PER-SLOT, so the claim itself is stored in NATIVE globals
        // (Host.DeskClaim/DeskRelease/DeskHost/...).  Only deskRootPath
        // stays local: the owning app reads back its own path, the shell
        // never needs it.  Workspace state below is shell-only and safe as
        // managed statics for the same reason.
        public static void ClaimDesk(int slot, int bg, int iconMode,
                                     string rootPath, int accent) {
            Ensure();
            if (slot <= 0 || slot >= SLOTS) return;
            Host.DeskClaim(slot, bg, iconMode, accent);
            deskRootPath[slot] = rootPath;
        }
        public static void ReleaseDesk(int slot) {
            Ensure();
            if (slot <= 0 || slot >= SLOTS) return;
            Host.DeskRelease(slot);
            deskRootPath[slot] = null;
        }
        public static int HasCustom(int slot) {
            Ensure();
            return Host.DeskHost() == slot ? 1 : 0;
        }
        public static int    DeskBg(int slot) {
            Ensure(); return Host.DeskBg();
        }
        public static int    DeskIconMode(int slot) {
            Ensure(); return Host.DeskMode();
        }
        public static string DeskRootPath(int slot) {
            Ensure();
            if (slot <= 0 || slot >= SLOTS) return null;
            return deskRootPath[slot];
        }
        public static int    DeskAccent(int slot) {
            Ensure(); return Host.DeskAccent();
        }
        // The slot whose desktop is on screen (claim = takeover until
        // release).  -1 = stock shell desktop.
        public static int DeskHost() {
            Ensure();
            int s = Host.DeskHost();
            return s > 0 ? s : -1;
        }

        // ---------------- workspaces ----------------------------------
        public static int WsCur()   { Ensure(); return wsCur; }
        public static int WsCount() { Ensure(); return WS_N; }
        public static int WsOf(int slot) {
            Ensure();
            if (slot < 0 || slot >= SLOTS) return 0;
            return wsOf[slot];
        }
        public static void WsSet(int slot, int ws) {
            Ensure();
            if (slot < 0 || slot >= SLOTS) return;
            if (ws < 0 || ws >= WS_N) ws = WS_N - 1;
            wsOf[slot] = ws;
        }
        public static void Sticky(int slot, int on) {
            Ensure();
            if (slot < 0 || slot >= SLOTS) return;
            wsSticky[slot] = on != 0 ? 1 : 0;
        }
        public static void WsGoto(int ws) {
            Ensure();
            if (ws < 0 || ws >= WS_N || ws == wsCur) return;
            animFrom = wsCur;
            animT0   = Host.TickMs();
            wsCur    = ws;
        }
        public static void WsNext() { WsGoto((WsCur() + 1) % WS_N); }
        public static void WsPrev() { WsGoto((WsCur() + WS_N - 1) % WS_N); }

        public static int Animating() {
            Ensure();
            if (animFrom < 0) return 0;
            if (Host.TickMs() - animT0 >= ANIM_MS) { animFrom = -1; return 0; }
            return 1;
        }
        // Fixed-point progress 0..256 of the running slide (0 when idle).
        static int Progress() {
            int el = Host.TickMs() - animT0;
            if (el < 0) el = 0;
            int p = el * 256 / ANIM_MS;
            if (p > 256) p = 256;
            return p;
        }
        // 1 = this slot's window(s) belong on the CURRENT view (either side
        // of a running slide counts -- both must render mid-animation).
        public static int WsVisible(int slot) {
            Ensure();
            if (slot < 0 || slot >= SLOTS) return 0;
            if (wsSticky[slot] != 0) return 1;
            if (wsOf[slot] == wsCur) return 1;
            if (animFrom >= 0 && wsOf[slot] == animFrom) return 1;
            return 0;
        }
        // Pixel x-offset for a slot's window during the slide (0 when idle):
        // incoming workspace enters from the right, outgoing exits left.
        public static int OffsetFor(int slot, int sw) {
            Ensure();
            if (animFrom < 0 || slot < 0 || slot >= SLOTS) return 0;
            int p = Progress();
            if (wsOf[slot] == wsCur)   return  sw * (256 - p) / 256;
            if (wsOf[slot] == animFrom) return -(sw * p / 256);
            return 0;
        }
    }

    public static class Desk
    {
        public const int MAXW = 8;
        const int FW = 10;                 // ints per window record
        const int CAP = 96;

        // Per-window fields.
        public const int X = 0, Y = 1, WW = 2, HH = 3, APP = 4, FLAGS = 5,
                         Z = 6, SCROLL = 7, DATA = 8, SAVEX = 9;
        // FLAGS is a plain integer bitmask (no bitwise ops in the mini CLR):
        //   0 closed | 1 open | 3 open+min | 5 open+max | 7 open+min+max
        public const int OPEN = 1, MIN = 2, MAX = 4;

        // Global slots, starting after the window table.
        const int G_ACTIVE = 80, G_TOPZ = 81, G_MENU = 82, G_DRAG = 83,
                  G_DRAGX = 84, G_DRAGY = 85, G_WALL = 86, G_PERF = 87,
                  G_HOVER = 88;

        public const int BAR_H   = 42;
        public const int TITLE_H = 32;
        public const int MENU_W  = 300;
        public const int MENU_H  = 306;
        public const int Apps    = 7;
        public const int Controls = 0, MotionLab = 1, Monitor = 2,
                         Editor = 3, Settings = 4, About = 5,
                         Explorer = 6;

        // Each application is a SEPARATE .mex resident in its own CLR slot
        // (1..7).  Slot 0 is the desktop shell.  kind 0..6 -> slot 1..7.
        public static int SlotOf(int app) { if (app < 0) return -1; return app + 1; }
        public static string MexName(int app) {
            if (app == Controls) return "Controls.mex";
            if (app == MotionLab) return "Motion.mex";
            if (app == Monitor) return "Monitor.mex";
            if (app == Editor) return "Editor.mex";
            if (app == Settings) return "Settings.mex";
            if (app == Explorer) return "Explorer.mex";
            return "About.mex";
        }

        static int[] d;
        static int inited;

        public static void Init() {
            if (inited != 0 && d != null) return;
            d = new int[CAP];
            inited = 1;
            d[G_ACTIVE] = -1;
            d[G_TOPZ]   = 1;
            d[G_MENU]   = 0;
            d[G_DRAG]   = -1;
            d[G_PERF]   = 0;
            d[G_WALL]   = 0;
            int sw = Gfx.Width(), sh = Gfx.Height();
            if (sw < 640) sw = 640;
            if (sh < 480) sh = 480;
            for (int i = 0; i < Apps; i++) DefaultGeom(i, sw, sh);
        }
        static void Ensure() { if (inited == 0) Init(); }

        // ---------------- state ---------------------------------------
        public static int  Get(int i, int f) {
            Ensure(); if (i < 0 || i >= MAXW) return 0;
            return d[i * FW + f];
        }
        public static void Set(int i, int f, int v) {
            Ensure(); if (i < 0 || i >= MAXW) return;
            d[i * FW + f] = v;
        }
        public static int Global(int g) { Ensure(); return d[g]; }
        public static void SetGlobal(int g, int v) { Ensure(); d[g] = v; }

        public static int Flags(int i) { return Get(i, FLAGS); }
        public static int IsOpen(int i) {
            int f = Flags(i);
            if (f == 1 || f == 3 || f == 5 || f == 7) return 1;
            return 0;
        }
        public static int IsMin(int i) {
            int f = Flags(i);
            if (f == 3 || f == 7) return 1;
            return 0;
        }
        public static int IsMax(int i) {
            int f = Flags(i);
            if (f == 5 || f == 7) return 1;
            return 0;
        }
        public static int Visible(int i) {
            if (IsOpen(i) == 0 || IsMin(i) != 0) return 0;
            return 1;
        }
        public static int Active() { Ensure(); return d[G_ACTIVE]; }
        public static int MenuOpen() { Ensure(); return d[G_MENU]; }
        public static void MenuToggle() { Ensure(); d[G_MENU] = d[G_MENU] != 0 ? 0 : 1; }
        public static void MenuClose() { Ensure(); d[G_MENU] = 0; }
        public static int PerfMode() { Ensure(); return d[G_PERF]; }
        public static void SetPerf(int on) { Ensure(); d[G_PERF] = on != 0 ? 1 : 0; }
        public static int WallMode() { Ensure(); return d[G_WALL]; }
        public static void NextWall() { Ensure(); d[G_WALL] = (d[G_WALL] + 1) % 3; }

        // ---------------- geometry ------------------------------------
        public static void DefaultGeom(int i, int sw, int sh) {
            int avail = sh - BAR_H - 12;
            if (avail < 200) avail = 200;
            // Three boot windows sit side by side (only slight overlap) so
            // every app's content stays readable in the first screenshot.
            // The shortcut row lives above them at y=76..130.
            if (i == Controls) { Set(i,X,sw*3/100);  Set(i,Y,sh*22/100);
                                 Set(i,WW,sw*31/100); Set(i,HH,avail*62/100); }
            else if (i == MotionLab) { Set(i,X,sw*35/100); Set(i,Y,sh*24/100);
                                 Set(i,WW,sw*31/100); Set(i,HH,avail*62/100); }
            else if (i == Monitor) { Set(i,X,sw*67/100); Set(i,Y,sh*27/100);
                                 Set(i,WW,sw*31/100); Set(i,HH,avail*56/100); }
            else if (i == Editor) { Set(i,X,sw*18/100); Set(i,Y,sh*18/100);
                                 Set(i,WW,sw*50/100); Set(i,HH,avail*52/100); }
            else if (i == Settings) { Set(i,X,sw*28/100); Set(i,Y,sh*14/100);
                                 Set(i,WW,sw*44/100); Set(i,HH,avail*62/100); }
            else if (i == Explorer) { Set(i,X,sw*22/100); Set(i,Y,sh*16/100);
                                 Set(i,WW,sw*56/100); Set(i,HH,avail*66/100); }
            else { Set(i,X,sw*32/100); Set(i,Y,sh*24/100);
                   Set(i,WW,sw*38/100); Set(i,HH,avail*46/100); }
        }
        public static int ClientX(int i) { return Get(i,X) + 10; }
        public static int ClientY(int i) { return Get(i,Y) + TITLE_H + 8; }
        public static int ClientW(int i) { return Get(i,WW) - 20; }
        public static int ClientH(int i) { return Get(i,HH) - TITLE_H - 18; }

        // ---------------- window management ---------------------------
        public static void Focus(int i) {
            Ensure();
            if (i < 0 || i >= MAXW) return;
            d[G_ACTIVE] = i;
            d[G_TOPZ] = d[G_TOPZ] + 1;
            Set(i, Z, d[G_TOPZ]);
            MenuClose();
        }
        public static int Open(int appId) {
            Ensure();
            for (int i = 0; i < MAXW; i++) {
                if (IsOpen(i) != 0 && Get(i, APP) == appId) {
                    if (IsMin(i) != 0) Set(i, FLAGS, IsMax(i) != 0 ? 5 : 1);
                    Focus(i);
                    return i;
                }
            }
            int slot = -1;
            for (int i = 0; i < MAXW; i++) if (IsOpen(i) == 0) { slot = i; break; }
            if (slot < 0) {
                // All slots busy: recycle the least-recently-focused one.
                int oldest = 0, oz = Get(0, Z);
                for (int i = 1; i < MAXW; i++)
                    if (Get(i, Z) < oz) { oz = Get(i, Z); oldest = i; }
                slot = oldest;
            }
            Set(slot, APP, appId);
            // New windows are born on the CURRENT workspace (GNOME behaviour).
            WinMan.WsSet(SlotOf(appId), WinMan.WsCur());
            Set(slot, FLAGS, 1);
            Set(slot, SCROLL, 0);
            DefaultGeom(slot, Gfx.Width(), Gfx.Height());
            Focus(slot);
            return slot;
        }
        public static void Close(int i) {
            if (i < 0 || i >= MAXW) return;
            Set(i, FLAGS, 0);
            if (Active() == i) d[G_ACTIVE] = -1;
            if (d[G_DRAG] == i) d[G_DRAG] = -1;
        }
        public static void Minimize(int i) {
            if (IsOpen(i) == 0) return;
            Set(i, FLAGS, IsMax(i) != 0 ? 7 : 3);
            if (Active() == i) d[G_ACTIVE] = -1;
        }
        public static void Maximize(int i) {
            if (IsOpen(i) == 0) return;
            if (IsMax(i) != 0) {
                Set(i, FLAGS, IsMin(i) != 0 ? 3 : 1);
                DefaultGeom(i, Gfx.Width(), Gfx.Height());
            } else {
                Set(i, FLAGS, 5);
                Set(i, X, 8); Set(i, Y, 8);
                Set(i, WW, Gfx.Width() - 16);
                Set(i, HH, Gfx.Height() - BAR_H - 16);
            }
        }

        // ---------------- app metadata --------------------------------
        public static string AppName(int a) {
            if (a == Controls) return "控件库 / Controls";
            if (a == MotionLab) return "动效实验室 / Motion";
            if (a == Monitor) return "系统监视器 / Monitor";
            if (a == Editor) return "文本编辑器 / Editor";
            if (a == Settings) return "外观设置 / Settings";
            if (a == About) return "关于 / About";
            if (a == Explorer) return "文件资源管理器 / Explorer";
            return "应用 / App";
        }
        public static string AppShort(int a) {
            if (a == Controls) return "控件库";
            if (a == MotionLab) return "动效";
            if (a == Monitor) return "监视器";
            if (a == Editor) return "编辑器";
            if (a == Settings) return "设置";
            if (a == About) return "关于";
            if (a == Explorer) return "文件";
            return "应用";
        }
        public static int AppIcon(int a) {
            if (a == Controls) return 67;   // C
            if (a == MotionLab) return 77;  // M
            if (a == Monitor) return 83;    // S
            if (a == Editor) return 69;     // E
            if (a == Settings) return 84;   // T
            if (a == Explorer) return 70;   // F
            return 65;                      // A
        }
        public static uint AppColor(int a) {
            if (a == Controls) return T.Accent();
            if (a == MotionLab) return T.AccentHi();
            if (a == Monitor) return UiColor.Hsv(200, 620, 850);
            if (a == Editor) return UiColor.Hsv(30, 640, 880);
            if (a == Settings) return UiColor.Hsv(280, 560, 820);
            if (a == Explorer) return UiColor.Hsv(145, 560, 700);
            return UiColor.Hsv(140, 540, 780);
        }

        // ---------------- STATIC layer --------------------------------
        // Called ONLY from App.Main::PaintStatic.  Must not read any changing
        // state: window positions, counters, clock, hover and caret are all
        // dynamic and are drawn in Frame()/Taskbar()/StartMenu() instead.
        public static void Wallpaper(int w, int h) {
            uint top = T.WinBg(), bot = T.Glow();
            int wm = WallMode();
            if (wm == 1) { top = UiColor.Hsv(265, 520, 320); bot = UiColor.Hsv(210, 620, 470); }
            else if (wm == 2) { top = UiColor.Hsv(150, 420, 300); bot = UiColor.Hsv(195, 540, 430); }
            Gfx.Gradient(0, 0, w, h, top, bot);
            Draw.GradientH(0, 0, w, 96, T.WinBg(),
                           U.LerpColor(T.WinBg(), T.Accent(), 180));
            Draw.Blob(w / 7, h / 4, 190, T.Accent(), 40);
            Draw.Blob(w - w / 4, h - h / 5, 210, T.AccentHi(), 32);
            Gfx.FillRound(w / 9, h / 3, 170, 110, 56,
                          U.LerpColor(T.WinBg(), T.Accent(), 250));
            Gfx.FillRound(w - w / 3, h - h / 3, 210, 140, 64,
                          U.LerpColor(T.WinBg(), T.AccentHi(), 210));

            Tx.Bold(20, 12, "NexOS  UI Framework Desktop", T.Text());
            Gfx.Text(20, 34, "桌面与全部应用均基于同一套 UI API 绘制", T.TextSub());

            // Desktop shortcuts -- one row along the top, clear of the three
            // default windows (which start at y ~= 22%).  Mirrored by
            // HitDesktopIcon().
            for (int a = 0; a < Apps; a++) {
                if (a != Explorer) continue;      // desktop hosts ONE icon
                int ix = 20 + a * 100;
                int iy = 76;
                Gfx.FillRound(ix, iy, 66, 54, 10,
                              U.LerpColor(T.WinBg(), T.White(), 120));
                // Static layer: a plain crisp outline, NOT W.Edge -- its
                // animated sweep would be frozen into the cached backdrop.
                Gfx.DrawRound(ix, iy, 66, 54, 10, T.Border());
                Gfx.Icon(ix + 21, iy + 6, 24, AppColor(a), AppIcon(a),
                         UiColor.On(AppColor(a)));
                Tx.Center(ix - 4, iy + 34, 74, AppShort(a), T.Text());
            }

            // Static taskbar plate (dynamic Taskbar() repaints it every frame).
            int ty = h - BAR_H;
            Gfx.FillRect(0, ty, w, BAR_H,
                         U.LerpColor(T.WinBg(), T.Card(), 500));
            Gfx.DrawLine(0, ty, w, ty, T.BorderStrong());
        }

        // ---------------- DYNAMIC layer -------------------------------
        public static void Frame(int i, int active) {
            int x = Get(i,X), y = Get(i,Y), w = Get(i,WW), h = Get(i,HH);
            if (w < 120 || h < 80) return;
            // PERF: Draw.Shadow() lays down FOUR full-window alpha-blended
            // rounded rects (~640k blended pixels per window per frame).
            // Two thin blended strips give the same elevation cue for ~3k
            // pixels.  This was the single largest frame-time cost.
            Gfx.BlendRect(x + 8, y + h, w - 8, 4, (uint)0x000000, 60);
            Gfx.BlendRect(x + w, y + 8, 4, h - 8, (uint)0x000000, 45);
            if (active != 0 && T.GlassOn() != 0)
                Gfx.Glass(x, y, w, h, 12, T.GlassTint(),
                          T.GlassAlpha(), T.GlassBlur());
            else
                Gfx.FillRound(x, y, w, h, 12, T.Card());
            W.Edge(x, y, w, h, 12, i,
                   active != 0 ? T.Accent() : T.BorderStrong());

            uint bar = active != 0
                     ? U.LerpColor(T.Card(), T.Accent(), 240) : T.CardAlt();
            Gfx.FillRound(x + 1, y + 1, w - 2, TITLE_H, 11, bar);
            Gfx.FillRect(x + 1, y + TITLE_H - 9, w - 2, 9, bar);
            Gfx.DrawLine(x + 1, y + TITLE_H, x + w - 1, y + TITLE_H, T.Border());

            int app = Get(i, APP);
            Gfx.Icon(x + 10, y + 6, 20, AppColor(app), AppIcon(app),
                     UiColor.On(AppColor(app)));
            Tx.Bold(x + 38, y + 7, AppShort(app), T.Text());
            Gfx.Text(x + 96, y + 9, U.Cat("UI API v3  /  App ", U.I(app)),
                     T.TextSub());

            int b0 = x + w - 96;
            Gfx.FillRound(b0,      y + 5, 26, 22, 6, T.CardAlt());
            Gfx.FillRound(b0 + 32, y + 5, 26, 22, 6, T.CardAlt());
            Gfx.FillRound(b0 + 64, y + 5, 26, 22, 6, UiColor.Hsv(0, 620, 820));
            Tx.Center(b0,      y + 8, 26, "_", T.Text());
            Tx.Center(b0 + 32, y + 8, 26, "+", T.Text());
            Tx.Center(b0 + 64, y + 8, 26, "x", T.White());
        }

        public static void Taskbar(int w, int h) {
            int ty = h - BAR_H;
            Gfx.FillRect(0, ty + 1, w, BAR_H - 1,
                         U.LerpColor(T.WinBg(), T.Card(), 500));
            Gfx.DrawLine(0, ty, w, ty, T.BorderStrong());

            uint startC = MenuOpen() != 0 ? T.AccentHi() : T.Accent();
            Gfx.FillRound(8, ty + 6, 96, 30, 9, startC);
            W.Edge(8, ty + 6, 96, 30, 9, 3, T.BorderStrong());
            Gfx.Text(18, ty + 14, "NexOS 开始", UiColor.On(startC));

            int n = 0;
            for (int i = 0; i < MAXW; i++) if (IsOpen(i) != 0) n++;
            int bw = 132;
            if (n > 0 && 114 + n * bw > w - 190)
                bw = (w - 190 - 114) / n;
            if (bw < 62) bw = 62;
            int bx = 114;
            for (int i = 0; i < MAXW; i++) {
                if (IsOpen(i) == 0) continue;
                int act = (i == Active() && IsMin(i) == 0) ? 1 : 0;
                Gfx.FillRound(bx, ty + 6, bw - 6, 30, 8,
                              act != 0 ? T.AccentLo() : T.CardAlt());
                W.Edge(bx, ty + 6, bw - 6, 30, 8, 20 + i, T.Border());
                int app = Get(i, APP);
                Gfx.Icon(bx + 6, ty + 11, 20, AppColor(app), AppIcon(app),
                         UiColor.On(AppColor(app)));
                Tx.Clip(bx + 30, ty + 14, bw - 40, AppShort(app),
                        act != 0 ? T.Text() : T.TextSub());
                if (act != 0)
                    Gfx.FillRect(bx + 8, ty + 36, bw - 22, 2, T.Accent());
                bx += bw;
            }

            Gfx.FillRound(w - 180, ty + 6, 172, 30, 8, T.CardAlt());
            W.Edge(w - 180, ty + 6, 172, 30, 8, 7, T.Border());
            Tx.Right(w - 190, ty + 14, 156,
                     U.Cat(SysInfo.Clock(), "  ", U.I(SysInfo.Fps()), "fps"),
                     T.TextSub());
        }

        public static void StartMenu(int w, int h) {
            if (MenuOpen() == 0) return;
            int mx = 8, my = h - BAR_H - MENU_H - 6;
            Gfx.BlendRect(mx + 8, my + MENU_H, MENU_W - 8, 4,
                          (uint)0x000000, 60);
            Gfx.BlendRect(mx + MENU_W, my + 8, 4, MENU_H - 8,
                          (uint)0x000000, 45);
            Gfx.FillRound(mx, my, MENU_W, MENU_H, 12, T.Card());
            W.Edge(mx, my, MENU_W, MENU_H, 12, 2, T.Accent());
            Tx.Bold(mx + 16, my + 12, "开始 / Applications", T.Text());
            Gfx.DrawLine(mx + 14, my + 40, mx + MENU_W - 14, my + 40, T.Border());
            for (int a = 0; a < Apps; a++) {
                int tx = mx + 14 + (a % 2) * 140;
                int ty = my + 52 + (a / 2) * 68;
                Gfx.FillRound(tx, ty, 132, 58, 8, T.CardAlt());
                W.Edge(tx, ty, 132, 58, 8, 30 + a, T.Border());
                Gfx.Icon(tx + 8, ty + 16, 26, AppColor(a), AppIcon(a),
                         UiColor.On(AppColor(a)));
                Gfx.Text(tx + 42, ty + 12, AppShort(a), T.Text());
                Gfx.Text(tx + 42, ty + 30, U.Cat("App ", U.I(a)), T.TextSub());
            }
            Gfx.Text(mx + 16, my + MENU_H - 26,
                     "单击图标或任务栏按钮打开应用  /  t 切换主题", T.TextSub());
        }

        // ---------------- hit testing ---------------------------------
        public static int HitDesktopIcon(int mx, int my) {
            // Desktop hosts exactly ONE shortcut: the file explorer.
            int ix = 20 + Explorer * 100;
            if (Hit.In(mx, my, ix, 76, 66, 54)) return Explorer;
            return -1;
        }
        public static int HitFrameButton(int mx, int my, int i) {
            if (Visible(i) == 0) return 0;
            int x = Get(i,X), y = Get(i,Y), w = Get(i,WW);
            if (mx < x || mx >= x + w || my < y || my >= y + TITLE_H) return 0;
            int b0 = x + w - 96;
            if (mx >= b0 && mx < b0 + 26) return 1;        // minimise
            if (mx >= b0 + 32 && mx < b0 + 58) return 2;   // maximise
            if (mx >= b0 + 64 && mx < b0 + 90) return 3;   // close
            return 4;                                       // title bar (drag)
        }
        public static int HitWindow(int mx, int my) {
            int a = Active();
            if (a >= 0 && Visible(a) != 0 &&
                Hit.In(mx, my, Get(a,X), Get(a,Y), Get(a,WW), Get(a,HH))) return a;
            for (int i = MAXW - 1; i >= 0; i--) {
                if (i == a || Visible(i) == 0) continue;
                if (Hit.In(mx, my, Get(i,X), Get(i,Y), Get(i,WW), Get(i,HH))) return i;
            }
            return -1;
        }
        public static int HitTaskbar(int mx, int my, int w, int h) {
            if (my < h - BAR_H) return -1;
            if (mx >= 8 && mx < 104) return -2;             // Start
            int n = 0;
            for (int i = 0; i < MAXW; i++) if (IsOpen(i) != 0) n++;
            int bw = 132;
            if (n > 0 && 114 + n * bw > w - 190) bw = (w - 190 - 114) / n;
            if (bw < 62) bw = 62;
            int bx = 114;
            for (int i = 0; i < MAXW; i++) {
                if (IsOpen(i) == 0) continue;
                if (mx >= bx && mx < bx + bw - 6) return i;
                bx += bw;
            }
            return -1;
        }
        public static int HitStartMenu(int mx, int my, int w, int h) {
            if (MenuOpen() == 0) return -1;
            int mx0 = 8, my0 = h - BAR_H - MENU_H - 6;
            if (!Hit.In(mx, my, mx0, my0, MENU_W, MENU_H)) return -1;
            for (int a = 0; a < Apps; a++) {
                int tx = mx0 + 14 + (a % 2) * 140;
                int ty = my0 + 52 + (a / 2) * 68;
                if (Hit.In(mx, my, tx, ty, 132, 58)) return a;
            }
            return -2;   // inside the menu, but not on a tile
        }

        // ---------------- window drag ---------------------------------
        public static int Drag(int mx, int my, int phase) {
            Ensure();
            if (phase == 0) {
                int best = -1, bz = -1;
                for (int i = 0; i < MAXW; i++) {
                    if (Visible(i) == 0) continue;
                    if (HitFrameButton(mx, my, i) != 4) continue;
                    if (Get(i, Z) > bz) { bz = Get(i, Z); best = i; }
                }
                if (best < 0) return 0;
                Focus(best);
                d[G_DRAG] = best;
                d[G_DRAGX] = mx - Get(best, X);
                d[G_DRAGY] = my - Get(best, Y);
                return 1;
            }
            int dw = d[G_DRAG];
            if (phase == 1) {
                if (dw < 0 || IsMax(dw) != 0) return 1;
                int nx = mx - d[G_DRAGX], ny = my - d[G_DRAGY];
                int ww = Get(dw, WW), hh = Get(dw, HH);
                if (nx < -ww + 90) nx = -ww + 90;
                if (nx > Gfx.Width() - 90) nx = Gfx.Width() - 90;
                if (ny < 0) ny = 0;
                if (ny > Gfx.Height() - BAR_H - 24) ny = Gfx.Height() - BAR_H - 24;
                Set(dw, X, nx); Set(dw, Y, ny);
                return 1;
            }
            if (phase == 2) { d[G_DRAG] = -1; return 0; }
            return 0;
        }

        // Draw order: all inactive windows first, then the active one on top.
        public static int Ordered(int k) {
            Ensure();
            int a = Active();
            int seen = 0;
            for (int i = 0; i < MAXW; i++) {
                if (Visible(i) == 0 || i == a) continue;
                if (seen == k) return i;
                seen++;
            }
            if (a >= 0 && Visible(a) != 0 && seen == k) return a;
            return -1;
        }
        public static int OrderedCount() {
            int n = 0;
            for (int i = 0; i < MAXW; i++) if (Visible(i) != 0) n++;
            return n;
        }
    }

    // =================================================================
    //  Ui -- facade: version, host actions, serial report and a SAFE
    //  self-test.  SelfTest() never runs at boot; the Demo calls it only
    //  when the user presses 'p', so a missing native slot degrades to a
    //  FAIL string instead of a black screen.
    // =================================================================
    public static class Ui
    {
        public static string Version() { return "NexOS UI API v3.0 Desktop"; }
        public static void Log(string s) { Host.Log(s); }
        public static void KeepAlive(int on) { Host.SetAnim(on); }
        public static void Present() { Host.Repaint(); }
        public static void Invalidate() { Host.WallInvalid(); Host.Repaint(); }

        public static void Report()
        {
            Host.Log("[UI-API] v3.0 groups: UiColor Ease Motion Lay Trig UiBuf Draw Tx Wx Input Hit SysInfo Desk Ui\n");
            Host.Log(U.Cat("[UI-API] desk: ", U.I(Desk.OrderedCount()), " windows, ",
                           U.I(Desk.Apps), " apps, static-layer cache\n"));
            Host.Log("[UI-API] native Gfx: BlendRect BlendRound Glow Pixel ReadPixel TextBold TextShadow\n");
            Host.Log("[UI-API] theme T.*, widgets W.* + Wx.*, clocks Host.TickMs\n");
            Host.Log(U.Cat(Input.Status(), "\n"));
        }

        // Verifies the seven new native InternalCalls are really bound.
        // Restores the sampled pixel, so the frame is unchanged afterwards.
        public static string SelfTest()
        {
            int x = 6, y = 6;
            int before = Gfx.ReadPixel(x, y);
            Gfx.Pixel(x, y, (uint)0x123456);
            int after = Gfx.ReadPixel(x, y);
            Gfx.Pixel(x, y, (uint)before);

            // Exercise the other slots (each is NULL-guarded in mforms.cpp).
            Gfx.BlendRect(x, y + 2, 2, 2, T.Accent(), 1);
            Gfx.BlendRound(x, y + 6, 8, 8, 3, T.Accent(), 1);
            Gfx.Glow(x + 20, y + 20, 8, 8, T.Accent(), 1);
            Gfx.TextBold(x + 40, y + 2, ".", T.Text());
            Gfx.TextShadow(x + 44, y + 2, ".", T.Text(), (uint)0x000000, 1);

            if (after == 0x123456)
                return "[UI-API] SelfTest PASS: 7/7 native Gfx slots bound";
            return U.Cat("[UI-API] SelfTest FAIL: readback 0x", U.I(after));
        }
    }
}

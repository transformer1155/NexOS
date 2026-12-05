/* =====================================================================
 *  desktop.c - the NATIVE ring-3 desktop shell (P2c)
 * ---------------------------------------------------------------------
 *  This payload IS the desktop.  It is resident: the kernel compositor
 *  re-enters it once per frame (see user64_shell_tick / pkg_shell_tick),
 *  and each invocation draws ONE frame:
 *
 *    NEX_SYS_STAT       (0x0180)  -> screen size (kernel truth)
 *    draw wallpaper     (band by band: gradient + top bar + icons)
 *    NEX_SYS_SURFACE_ROOT (0x128) -> commit each band into the kernel's
 *                                  private full-screen copy (no frame,
 *                                  no title, composited first)
 *    NEX_SYS_EV_POLL    (0x0130)  -> root queue: mouse downs on icons,
 *                                  hotkey digits launch packages
 *    NEX_SYS_PKG_RUN    (0x0181)  -> run a package to completion from
 *                                  inside the shell tick
 *
 *  State lives in statics (.bss) which SURVIVE across ticks -- only the
 *  stack pointer resets per tick, by contract.
 *
 *  The old desktop (managed Demo.mex shell + the 8 .mex apps) is GONE;
 *  icons come from the package registry (packages.man), not apps.man.
 *
 *  Serial markers (asserted by tools/pkg/test_winsrv.py):
 *      DESKTOP_SHELL_UP screen=WxH icons=N      first tick
 *      DESKTOP_RUN <id> rc=<n>                  each launch
 * =====================================================================
 */
#include <nexgfx.h>

#define NEX_SYS_SURFACE_ROOT 0x128
#define NEX_SYS_PKG_RUN      0x181

/* Band height: the shell never holds a full-screen buffer (a 1280x720
 * surface is 3.7 MiB and the user window is 2 MiB).  One 48-row band is
 * 245 KiB and 15 syscalls per frame at 1280x720. */
#define BAND_H 48
#define MAX_PKGS 8

typedef struct {
    NexPkgInfo pkgs[MAX_PKGS];
    int        n;                    /* packages shown                     */
    int        inited;               /* package list fetched               */
    int        marked;               /* DESKTOP_SHELL_UP printed           */
    unsigned   band[BAND_H * 2048];  /* 8192 px wide max                   */
    char       runid[64];            /* id handed to PKG_RUN               */
} DesktopState;

static DesktopState DS;           /* .bss: survives across ticks         */

static Gfx BG;                    /* alias of the current band           */

/* ---- palette (0x00RRGGBB) ------------------------------------------ */
#define COL_TOPBAR    0x141C2Cu
#define COL_TOPBAR_TX 0x8FD0FFu
#define COL_FG        0xF2F6FAu
#define COL_FG_DIM    0xA8B4C4u
#define COL_SHADOW    0x060A10u

static const unsigned ICON_COLS[8] = {
    0x2A6DB0u, 0x2E9E6Bu, 0x9B6CF0u, 0xF0A030u,
    0x3FA0FFu, 0xD07A3Cu, 0x22C7B0u, 0xE05260u
};

/* vertical gradient value for one screen row */
static inline unsigned grad(int y, int h){
    if (h <= 1) h = 2;
    int t = y * 255 / (h - 1);
    if (t < 0) t = 0;
    if (t > 255) t = 255;
    /* 0x1B2A41 (top) -> 0x0B1220 (bottom) */
    int r = 0x1B - (0x1B - 0x0B) * t / 255;
    int g = 0x2A - (0x2A - 0x12) * t / 255;
    int b = 0x41 - (0x41 - 0x20) * t / 255;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
}

/* 3x scaled glyph, centered in the tile; coordinates are SCREEN space,
 * the glyph is clipped to the current band. */
static void tile_letter(int bx, int by, char c, unsigned col){
    const Gx* gl = gfx_glyph(c);
    if (!gl) gl = &G_FONT[0];
    for (int cx = 0; cx < 5; cx++){
        unsigned char bits = gl->col[cx];
        for (int cy = 0; cy < 7; cy++)
            if (bits & (1u << cy))
                gfx_fill(&BG, bx + cx * 3, by + cy * 3, 3, 3, col);
    }
}

static void draw_band(int sy, int sh, int sw, int screen_h){
    BG.px = DS.band; BG.w = sw; BG.h = sh;
    /* wallpaper gradient */
    for (int r = 0; r < sh; r++){
        unsigned c = grad(sy + r, screen_h);
        unsigned* row = DS.band + (unsigned)r * (unsigned)sw;
        for (int x = 0; x < sw; x++) row[x] = c;
    }
    /* top bar */
    if (sy < 32){
        int bh = (32 - sy < sh) ? (32 - sy) : sh;
        gfx_fill(&BG, 0, 0, sw, bh, COL_TOPBAR);
        if (sy <= 24) gfx_text(&BG, 8, 24 - sy, "NEXOS", COL_TOPBAR_TX);
    }
    /* icons: one column, 96 px pitch, from y=64 */
    for (int i = 0; i < DS.n; i++){
        int ix = 40, iy = 64 + i * 96;
        if (iy + 84 < sy || iy > sy + sh) continue;
        unsigned base = ICON_COLS[i & 7];
        /* tile 56x56 with a darker border */
        gfx_fill(&BG, ix - 2, iy - sy - 2, 60, 60, COL_SHADOW);
        gfx_fill(&BG, ix, iy - sy, 56, 56, base);
        const char* nm = DS.pkgs[i].name;
        char c = nm[0] ? nm[0] : '?';
        tile_letter(ix + 20, iy - sy + 19, c, COL_FG);
        /* label under the tile (1x font) */
        int ty = iy - sy + 60;
        if (ty >= 0 && ty < sh){
            for (int k = 0; nm[k] && k < 14; k++)
                gfx_char(&BG, ix - 6 + k * 6, ty, nm[k], COL_FG);
        }
    }
    /* watermark, bottom-right of the SCREEN (only in the last band) */
    {
        const char* wm = "NEXOS RING3";
        int wx = sw - 8 - 11 * 6;
        int wy = BG.h - 16;
        if (sy + sh >= screen_h && wy >= 0){
            gfx_text(&BG, wx + 1, wy + 1, wm, COL_SHADOW);
            gfx_text(&BG, wx, wy, wm, COL_FG_DIM);
        }
    }
}

static void launch(int i){
    if (i < 0 || i >= DS.n) return;
    /* copy the id into a static (PKGRUN revalidates the user pointer) */
    int k = 0;
    for (; DS.pkgs[i].id[k] && k < 62; k++) DS.runid[k] = DS.pkgs[i].id[k];
    DS.runid[k] = 0;
    put("[DESKTOP] launching ");
    put(DS.runid);
    put("\n");
    i64 rc = sys3(NEX_SYS_PKG_RUN, (i64)DS.runid, 0, 0);
    char buf[16];
    char* s = gfx_dec(buf + sizeof(buf), (unsigned)(rc < 0 ? -rc : rc));
    *--s = '-';
    put("[DESKTOP] DESKTOP_RUN ");
    put(DS.runid);
    put(" rc=");
    put(s);
    put("\n");
}

int desktop_main(void){
    /* ---- one-shot init: package list -------------------------------- */
    if (DS.n == 0){
        DS.n = (int)sys3(NEX_SYS_PKG_LIST, (i64)DS.pkgs, MAX_PKGS, 0);
        if (DS.n < 0) DS.n = 0;
        DS.inited = 1;
    }

    /* ---- screen size (kernel truth, GUI is up while we tick) -------- */
    NexSysStat st;
    for (unsigned i = 0; i < sizeof(st); i++)
        ((unsigned char*)&st)[i] = 0;
    sys3(NEX_SYS_STAT, (i64)&st, 0, 0);
    int sw = (int)st.screen_w, sh = (int)st.screen_h;
    if (sw <= 0 || sh <= 0){
        /* headless run (`pkgs run desktop` from the serial console):
         * nothing to paint, but the boot marker still proves residency */
        put("[DESKTOP] DESKTOP_SHELL_UP screen=0x0 icons=0\n");
        return 0;
    }

    if (!DS.marked){
        DS.marked = 1;
        put("[DESKTOP] DESKTOP_SHELL_UP screen=");
        char b1[16]; char* s1 = gfx_dec(b1 + sizeof(b1), (unsigned)sw); put(s1);
        put("x");
        char b2[16]; char* s2 = gfx_dec(b2 + sizeof(b2), (unsigned)sh); put(s2);
        put(" icons=");
        char b3[16]; char* s3 = gfx_dec(b3 + sizeof(b3), (unsigned)DS.n); put(s3);
        put("\n");
    }

    /* ---- draw + commit the screen band by band ---------------------- */
    for (int sy = 0; sy < sh; sy += BAND_H){
        int bh = (sh - sy < BAND_H) ? (sh - sy) : BAND_H;
        draw_band(sy, bh, sw, sh);
        sys3(NEX_SYS_SURFACE_ROOT, (i64)DS.band,
             (i64)packed_xywh(0, sy, sw, bh), 0);
    }

    /* ---- drain the root queue --------------------------------------- */
    NexEv ev[8];
    int n = (int)sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    for (int i = 0; i < n && i < 8; i++){
        if (ev[i].type == NEX_EV_KEY_DOWN){
            /* hotkeys: '1'..'8' launch package n */
            char c = (char)ev[i].a;
            if (c >= '1' && c <= '8') launch(c - '1');
        } else if (ev[i].type == NEX_EV_MOUSE_DOWN){
            int mx = ev[i].a, my = ev[i].b;
            for (int k = 0; k < DS.n; k++){
                int ix = 40, iy = 64 + k * 96;
                if (mx >= ix - 2 && mx < ix + 58 &&
                    my >= iy - 2 && my < iy + 84){
                    launch(k);
                    break;
                }
            }
        }
    }
    return 0;
}

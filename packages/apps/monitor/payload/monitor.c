// =====================================================================
//  monitor.c - ring-3 payload for the nexos.app.monitor package
// ---------------------------------------------------------------------
//  The first native rewrite of a managed app (was Monitor.mex, slot 3).
//  Reads NEX_SYS_STAT and renders live bars: live windows, registered
//  packages, kernel buffer pages.  Runs on the P2 window server: the
//  title bar / close button / focus are the kernel's, this payload
//  paints only the content surface.
// =====================================================================
#include "nexgfx.h"

#define W_W 420
#define W_H 280

/* Attached backing store: full content size, INITIALIZED so it lands in
 * .data (blob cap is 64 KiB; 420*280*4 = 470 KiB is too big).  A strip
 * per row is blitted from .data buffers; but rows must be FULL WIDTH --
 * so the attached buffer is W_W x 1 and we COMMIT row-by-row from a
 * static row buffer instead.  Simpler: keep the frame in .bss?  .bss is
 * zero-filled by the loader -- probe64's blob mapping zero-fills the
 * tail pages, so a .bss frame works and costs no blob bytes. */
static unsigned frame[W_H][W_W];        /* .bss: zero-filled by the loader */

static Gfx g = { (unsigned*)frame, W_W, W_H };

static void bar(const char* label, unsigned v, unsigned max, int y){
    gfx_text(&g, 16, y, label, 0xC8D4E0);
    char buf[16];
    char* e = buf + sizeof(buf);
    char* s = gfx_dec(e, v);
    *--s = '/';
    s = gfx_dec(s, max);
    gfx_text(&g, 16 + 54, y, s, 0x6FA0D8);
    /* track + fill */
    gfx_fill(&g, 16, y + 12, W_W - 32, 10, 0x24303C);
    unsigned bw = (unsigned)((W_W - 32) * (max ? (v < max ? v : max) : 0) / max);
    gfx_fill(&g, 16, y + 12, (int)bw, 10, 0x3FA0FF);
}

int monitor_main(void){
    put("MONITOR_RING3_WIN nexos.app.monitor\n");

    i64 win = sys3(NEX_SYS_WIN_CREATE, (i64)"Monitor", (i64)((W_H << 16) | W_W), 0);
    if (win <= 0){ put("MONITOR_WIN_FAIL\n"); return 70; }
    put("MONITOR_WIN_CREATED\n");

    NexSysStat st;
    i64 r = sys3(NEX_SYS_STAT, (i64)&st, 0, 0);
    if (r != 0){ put("MONITOR_STAT_FAIL\n"); return 71; }
    put("MONITOR_STAT_OK\n");

    /* background */
    gfx_fill(&g, 0, 0, W_W, W_H, 0x161C22);
    gfx_fill(&g, 0, 0, W_W, 26, 0x1E2830);
    gfx_text(&g, 10, 8, "SYSTEM MONITOR (NATIVE PKG)", 0x8FD0FF);

    bar("WINDOWS", st.windows_live, 8, 40);
    bar("PACKAGES", st.packages, 32, 74);
    bar("BUFPAGES", st.buf_pages, 256, 108);
    bar("BUFSPANS", st.buf_spans, 32, 142);

    gfx_text(&g, 16, 180, "STAT VIA NEX_SYS_STAT 0X0180", 0x506878);
    gfx_text(&g, 16, 194, "WINDOW SERVER: WINSRV P2", 0x506878);

    /* attach the .bss frame and COMMIT it in row bands (blit cap is 1 MiB
     * per call; the full frame is 470 KiB, one commit of the whole rect
     * would fit but row bands prove the rect path) */
    r = sys3(NEX_SYS_SURFACE_ATTACH, win, (i64)frame,
             (i64)((unsigned)W_H << 16 | (unsigned)W_W));
    if (r != 0){ put("MONITOR_ATTACH_FAIL\n"); return 72; }
    for (int y = 0; y < W_H; y += 40){
        int h = (W_H - y < 40) ? W_H - y : 40;
        r = sys3(NEX_SYS_SURFACE_COMMIT, win, packed_xywh(0, y, W_W, h), 0);
        if (r != 0){ put("MONITOR_COMMIT_FAIL\n"); return 73; }
    }
    put("MONITOR_PAINTED\n");

    /* drain the event queue briefly (the window server routes by focus) */
    NexEv ev[8];
    for (int i = 0; i < 200; i++)
        sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    put("MONITOR_EV_POLL_OK\n");
    put("MONITOR_DONE\n");
    return 68;                              /* 0x44 */
}

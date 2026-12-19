// =====================================================================
//  monitor.c - ring-3 payload for the nexos.app.monitor package
// ---------------------------------------------------------------------
//  The first native rewrite of a managed app (was Monitor.mex, slot 3).
//  Reads NEX_SYS_STAT and renders live bars: windows, packages, kernel
//  buffer pages and -- since P2d -- live scheduler processes.
//
//  P2d: the package now runs under the PROCESS SCHEDULER.  Launched via
//  `pkgs run` / PKG_RUN it becomes a resident process: one main() call
//  per compositor frame, SYS_EXIT at the end of each call is a YIELD
//  (.bss frame buffer + window handle survive in the mapped space), so
//  the bars are genuinely LIVE every frame.  PROC_EXIT (or the user
//  closing the window -- the kernel reaps a window-less process) ends
//  it.  Under a foreground run (no scheduler context) the old contract
//  still applies: main() runs to completion and SYS_EXIT exits.
// =====================================================================
#include "nexgfx.h"
#include "nexfont_cjk.h"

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
    gfx_text_u12(&g, 16, y, label, 0xC8D4E0);
    /* "v/max" without pointer gymnastics: gfx_dec() writes its own NUL just
     * below `end`, so two numbers CANNOT be packed back-to-back in one
     * buffer (the second call would drop that NUL right where the '/' sits).
     * Each number gets its own buffer and the glyphs are placed by width.
     * The old code wrote v then max into the same buffer and printed from the
     * pointer returned by the second call, so the widget showed the MAX only
     * ("包 32" instead of "包 10/32"). */
    char bv[12]; char* sv = gfx_dec(bv + sizeof(bv), v);
    char bm[12]; char* sm = gfx_dec(bm + sizeof(bm), max);
    int x = 16 + 54;
    gfx_text_u12(&g, x, y, sv, 0x6FA0D8);
    x += nx_text_w(sv, NX_CJK_SMALL);
    gfx_text_u12(&g, x, y, "/", 0x6FA0D8);
    x += nx_text_w("/", NX_CJK_SMALL);
    gfx_text_u12(&g, x, y, sm, 0x6FA0D8);
    /* track + fill */
    gfx_fill(&g, 16, y + 12, W_W - 32, 10, 0x24303C);
    unsigned bw = (unsigned)((W_W - 32) * (max ? (v < max ? v : max) : 0) / max);
    gfx_fill(&g, 16, y + 12, (int)bw, 10, 0x3FA0FF);
}

static void paint(void){
    /* background */
    gfx_fill(&g, 0, 0, W_W, W_H, 0x161C22);
    gfx_fill(&g, 0, 0, W_W, 26, 0x1E2830);
    gfx_text_u12(&g, 10, 7, "系统监视器（原生包）", 0x8FD0FF);

    NexSysStat st;
    for (unsigned i = 0; i < sizeof(st); i++)
        ((unsigned char*)&st)[i] = 0;
    sys3(NEX_SYS_STAT, (i64)&st, 0, 0);

    /* M-061: the scale has to track the real limits (12 windows, 8 resident
     * processes) or a healthy system renders as "1015/256" full-saturated. */
    bar("窗口", st.windows_live, 12, 36);
    bar("包", st.packages, 32, 68);
    bar("缓冲页", st.buf_pages, 4096, 100);
    bar("缓冲段", st.buf_spans, 64, 132);
    bar("进程", st.procs, 8, 164);        /* P2d: scheduler processes */
    bar("节拍", st.sched_ticks % 32000, 32000, 196);  /* P2d: frames served */

    gfx_text_u12(&g, 16, 224, "统计来自 NEX_SYS_STAT 0x0180", 0x506878);
    gfx_text_u12(&g, 16, 238, "窗口服务：WINSRV P2", 0x506878);
    gfx_text_u12(&g, 16, 252, st.procs ? "调度器：轮转 P2D"
                                   : "调度器：空闲", 0x506878);
}

int monitor_main(void){
    static i64 win = 0;                 /* .bss: survives scheduled ticks */
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);

    if (!sched){
        /* ---- foreground model (unchanged from P2): paint once, exit -- */
        put("MONITOR_RING3_WIN nexos.app.monitor\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"监视器",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("MONITOR_WIN_FAIL\n"); return 70; }
        put("MONITOR_WIN_CREATED\n");
        NexSysStat st;
        i64 r = sys3(NEX_SYS_STAT, (i64)&st, 0, 0);
        if (r != 0){ put("MONITOR_STAT_FAIL\n"); return 71; }
        put("MONITOR_STAT_OK\n");
        paint();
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

    /* ---- scheduled model: ONE tick per frame ------------------------- */
    if (ticks == 0){
        put("MONITOR_RING3_WIN nexos.app.monitor\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"监视器",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("MONITOR_WIN_FAIL\n"); proc_exit(70); }
        put("MONITOR_WIN_CREATED\n");
        i64 ar = sys3(NEX_SYS_SURFACE_ATTACH, win, (i64)frame,
                      (i64)((unsigned)W_H << 16 | (unsigned)W_W));
        if (ar != 0){ put("MONITOR_ATTACH_FAIL\n"); proc_exit(72); }
        put("MONITOR_STAT_OK\n");              /* STAT runs every tick below */
        put("MONITOR_RESIDENT\n");
    }

    /* Did the user close our window (button / `pkgs close`)?  PROC_MODE
     * cannot tell; STAT can: our handle is gone from focus/ids, and the
     * kernel reaps window-less processes anyway.  Poll the queue first. */
    NexEv ev[8];
    int n = (int)sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    for (int i = 0; i < n; i++){
        if (ev[i].type == NEX_EV_QUIT){ put("MONITOR_QUIT\n"); proc_exit(0); }
    }

    paint();
    for (int y = 0; y < W_H; y += 40){
        int h = (W_H - y < 40) ? W_H - y : 40;
        i64 r = sys3(NEX_SYS_SURFACE_COMMIT, win, packed_xywh(0, y, W_W, h), 0);
        if (r != 0){ put("MONITOR_COMMIT_FAIL\n"); proc_exit(73); }
    }
    if (ticks == 0) put("MONITOR_PAINTED\n");
    if (ticks > 0 && (ticks % 240) == 0){
        put("MONITOR_TICK ");
        char b[16]; put(gfx_dec(b + sizeof(b), ticks));
        put("\n");
    }
    return 0;                                   /* SYS_EXIT = yield */
}

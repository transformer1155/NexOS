// =====================================================================
//  about.c - ring-3 payload for the nexos.app.about package
// ---------------------------------------------------------------------
//  Native rewrite of About.mex (slot 6): renders the ABI/syscall
//  summary and the package registry via NEX_SYS_PKG_LIST.  The window
//  chrome (title bar, close button, focus) is the P2 window server's;
//  this payload paints content only.
//
//  M-061: about is a NORMAL resident window app now, exactly like
//  calc/files/settings.  It used to be a one-shot payload that created
//  its window, painted and exited inside a single tick, so the window
//  lived for exactly one frame -- a headless screendump could never
//  catch it and a human saw a flash.  The content is static, so the
//  surface is painted once on tick 0 and only re-committed afterwards;
//  closing the window reaps the process through the scheduler (rc=0,
//  same as every other resident payload).
// =====================================================================
#include "nexgfx.h"
#include "nexfont_cjk.h"

#define W_W 420
#define W_H 280

static unsigned frame[W_H][W_W];        /* .bss: zero-filled by the loader */
static Gfx g = { (unsigned*)frame, W_W, W_H };
static NexPkgInfo pkgs[8];

/* Paint the whole surface once; the content never changes afterwards. */
static void paint(void){
    gfx_fill(&g, 0, 0, W_W, W_H, 0x14201A);
    gfx_fill(&g, 0, 0, W_W, 26, 0x1C3026);
    gfx_text_u12(&g, 10, 7, "NEXOS 64 位 - 关于", 0x9FE8B8);

    gfx_text_u12(&g, 16, 40, "内核：K64 + MINICLR", 0xC0D8C8);
    gfx_text_u12(&g, 16, 58, "包 ABI：V1（0x0100 段）", 0xC0D8C8);
    gfx_text_u12(&g, 16, 76, "窗口服务：WINSRV P2 合成器", 0xC0D8C8);
    gfx_text_u12(&g, 16, 94, "载荷：原生 RING3 模块", 0xC0D8C8);

    int n = (int)sys3(NEX_SYS_PKG_LIST, (i64)pkgs, 8, 0);
    char buf[16];
    char* e = buf + sizeof(buf);
    char* s = gfx_dec(e, (unsigned)(n > 0 ? n : 0));
    gfx_text_u12(&g, 16, 120, "已注册包：", 0x8FE8B8);
    gfx_text_u12(&g, 16 + 78, 120, s, 0x8FE8B8);
    put("ABOUT_LIST_N ");
    put(s);
    put("\n");
    if (n > 0){
        put("ABOUT_PKG_OK\n");
        for (int i = 0; i < n && i < 6; i++)
            gfx_text_u12(&g, 24, 140 + i * 16, pkgs[i].id, 0x70A890);
    } else {
        put("ABOUT_PKG_EMPTY\n");
    }
}

/* ATTACH+COMMIT the whole surface in 40-row strips.  0 ok, -1 -2 failure. */
static int commit_all(i64 win){
    i64 r = sys3(NEX_SYS_SURFACE_ATTACH, win, (i64)frame,
                 (i64)((unsigned)W_H << 16 | (unsigned)W_W));
    if (r != 0) return -1;
    for (int y = 0; y < W_H; y += 40){
        int h = (W_H - y < 40) ? W_H - y : 40;
        r = sys3(NEX_SYS_SURFACE_COMMIT, win, packed_xywh(0, y, W_W, h), 0);
        if (r != 0) return -2;
    }
    return 0;
}

int about_main(void){
    static i64 win = 0;
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);

    if (!sched){
        /* Cold path: a one-shot foreground run -- paint and leave. */
        put("ABOUT_RING3_WIN nexos.app.about\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"关于",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("ABOUT_WIN_FAIL\n"); return 74; }
        paint();
        int rc = commit_all(win);
        if (rc == -1){ put("ABOUT_ATTACH_FAIL\n"); return 75; }
        if (rc == -2){ put("ABOUT_COMMIT_FAIL\n"); return 76; }
        put("ABOUT_PAINTED\n");
        put("ABOUT_DONE\n");
        return 69;                          /* 0x45 */
    }

    if (ticks == 0){
        put("ABOUT_RING3_WIN nexos.app.about\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"关于",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("ABOUT_WIN_FAIL\n"); proc_exit(74); }
        paint();
        put("ABOUT_READY\n");
    }
    int rc = commit_all(win);
    if (rc == -1){ put("ABOUT_ATTACH_FAIL\n"); proc_exit(75); }
    if (rc == -2){ put("ABOUT_COMMIT_FAIL\n"); proc_exit(76); }
    if (ticks == 0) put("ABOUT_PAINTED\n");
    return 0;                           /* SYS_EXIT == yield */
}

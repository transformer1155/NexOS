// =====================================================================
//  about.c - ring-3 payload for the nexos.app.about package
// ---------------------------------------------------------------------
//  Native rewrite of About.mex (slot 6): renders the ABI/syscall
//  summary and the package registry via NEX_SYS_PKG_LIST.  The window
//  chrome (title bar, close button, focus) is the P2 window server's;
//  this payload paints content only.
// =====================================================================
#include "nexgfx.h"

#define W_W 420
#define W_H 280

static unsigned frame[W_H][W_W];        /* .bss: zero-filled by the loader */
static Gfx g = { (unsigned*)frame, W_W, W_H };
static NexPkgInfo pkgs[8];

int about_main(void){
    put("ABOUT_RING3_WIN nexos.app.about\n");

    i64 win = sys3(NEX_SYS_WIN_CREATE, (i64)"About", (i64)((W_H << 16) | W_W), 0);
    if (win <= 0){ put("ABOUT_WIN_FAIL\n"); return 74; }
    put("ABOUT_WIN_CREATED\n");

    gfx_fill(&g, 0, 0, W_W, W_H, 0x14201A);
    gfx_fill(&g, 0, 0, W_W, 26, 0x1C3026);
    gfx_text(&g, 10, 8, "NEXOS 64-BIT - ABOUT", 0x9FE8B8);

    gfx_text(&g, 16, 40,  "KERNEL: K64 + MINICLR", 0xC0D8C8);
    gfx_text(&g, 16, 54,  "PACKAGE ABI: V1 (0X0100 SEGMENT)", 0xC0D8C8);
    gfx_text(&g, 16, 68,  "WINDOW SERVER: WINSRV P2 COMPOSITOR", 0xC0D8C8);
    gfx_text(&g, 16, 82,  "PAYLOAD: NATIVE RING-3 BLOB", 0xC0D8C8);

    int n = (int)sys3(NEX_SYS_PKG_LIST, (i64)pkgs, 8, 0);
    char buf[16];
    char* e = buf + sizeof(buf);
    char* s = gfx_dec(e, (unsigned)(n > 0 ? n : 0));
    gfx_text(&g, 16, 106, "REGISTERED PACKAGES:", 0x8FE8B8);
    gfx_text(&g, 16 + 130, 106, s, 0x8FE8B8);
    put("ABOUT_LIST_N ");
    put(s);
    put("\n");
    if (n > 0){
        put("ABOUT_PKG_OK\n");
        for (int i = 0; i < n && i < 6; i++){
            gfx_text(&g, 24, 122 + i * 14, pkgs[i].id, 0x70A890);
        }
    } else {
        put("ABOUT_PKG_EMPTY\n");
    }

    i64 r = sys3(NEX_SYS_SURFACE_ATTACH, win, (i64)frame,
                 (i64)((unsigned)W_H << 16 | (unsigned)W_W));
    if (r != 0){ put("ABOUT_ATTACH_FAIL\n"); return 75; }
    for (int y = 0; y < W_H; y += 40){
        int h = (W_H - y < 40) ? W_H - y : 40;
        r = sys3(NEX_SYS_SURFACE_COMMIT, win, packed_xywh(0, y, W_W, h), 0);
        if (r != 0){ put("ABOUT_COMMIT_FAIL\n"); return 76; }
    }
    put("ABOUT_PAINTED\n");

    NexEv ev[8];
    for (int i = 0; i < 200; i++)
        sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    put("ABOUT_DONE\n");
    return 69;                              /* 0x45 */
}

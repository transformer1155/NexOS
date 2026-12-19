// =====================================================================
//  notepad.c - ring-3 payload for nexos.app.notepad (P2e ordinary app)
// ---------------------------------------------------------------------
//  A tiny text editor on the P2 window server.  Lines and the caret live
//  in .bss, so they survive the per-frame ring-3 re-entry.  Uppercase S
//  dumps the buffer to COM1 (lowercase s is a normal character).
// =====================================================================
#include "nexgfx.h"
#include "nexfont_cjk.h"
#include "nexui.h"

#define W_W 420
#define W_H 280
#define LINES 9
#define COLS 62

static unsigned frame[W_H][W_W];
static Gfx g = { (unsigned*)frame, W_W, W_H };
static char  text[LINES][COLS];
static int   cur_line = 0, cur_col = 0;
static UiInput ui;
static UiMenu  menu;
static int     ui_ready = 0;

enum { NP_SAVE = 1, NP_CLEAR, NP_QUIT };

static void save(void){
    put("NOTEPAD_SAVED\n");
    for (int i = 0; i < LINES; i++){
        if (!text[i][0]) continue;
        put("[NOTEPAD] ");
        put(text[i]);
        put("\n");
    }
}

static void clear_text(void){
    for (int i = 0; i < LINES; i++) text[i][0] = 0;
    cur_line = 0; cur_col = 0;
}

static void key(char c){
    if (c == 'S'){ save(); return; }
    if (c == '\n'){
        if (cur_line + 1 < LINES){ cur_line++; cur_col = 0; }
        return;
    }
    if (c == '\b'){
        if (cur_col > 0) cur_col--;
        text[cur_line][cur_col] = 0;
        return;
    }
    if (c >= 32 && c < 127 && cur_col + 1 < COLS){
        text[cur_line][cur_col++] = c;
        text[cur_line][cur_col] = 0;
    }
}

static void paint(void){
    gfx_fill(&g, 0, 0, W_W, W_H, 0x101820);
    gfx_fill(&g, 0, 0, W_W, 26, 0x243044);
    gfx_text_u12(&g, 10, 7, "记事本（RING3）", 0x8FD0FF);
    gfx_fill(&g, 12, 34, W_W - 24, W_H - 80, 0x060B12);
    for (int i = 0; i < LINES; i++){
        gfx_text_u12(&g, 20, 44 + i * 18, text[i], 0xE2EAF2);
        if (i == cur_line)
            gfx_fill(&g, 20 + cur_col * 6, 44 + i * 18, 6, 9, 0x3FA0FF);
    }
    gfx_text_u12(&g, 16, W_H - 32, "输入 / 退格 / SHIFT+S / 右键", 0x708090);
    int sel = ui_menu_draw(&g, &ui, &menu);
    if (sel == NP_SAVE) save();
    else if (sel == NP_CLEAR) clear_text();
    else if (sel == NP_QUIT) proc_exit(0);
}

static int commit(i64 win){
    i64 r = sys3(NEX_SYS_SURFACE_ATTACH, win, (i64)frame,
                 (i64)((unsigned)W_H << 16 | (unsigned)W_W));
    if (r != 0) return (int)r;
    for (int y = 0; y < W_H; y += 40){
        int h = (W_H - y < 40) ? (W_H - y) : 40;
        r = sys3(NEX_SYS_SURFACE_COMMIT, win,
                 packed_xywh(0, y, W_W, h), 0);
        if (r != 0) return (int)r;
    }
    return 0;
}

static void init_ui(void){
    if (ui_ready) return;
    ui_ready = 1;
    ui_input_init(&ui);
    ui_menu_clear(&menu);
    ui_menu_add(&menu, NP_SAVE,  "保存到串口");
    ui_menu_add(&menu, NP_CLEAR, "清空文本");
    ui_menu_add(&menu, NP_QUIT,  "退出应用");
}

static void drain(void){
    NexEv ev[8];
    int n = (int)sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    for (int i = 0; i < n && i < 8; i++){
        ui_feed(&ui, &ev[i]);
        if (ev[i].type == NEX_EV_KEY_DOWN) key((char)ev[i].a);
    }
    if (ui.rdown){
        ui_menu_open_at(&menu, ui.mx, ui.my);
        ui.rdown = 0;
    }
}

int notepad_main(void){
    static i64 win = 0;
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);
    init_ui();
    ui_begin(&ui);

    if (!sched){
        put("NOTEPAD_RING3_WIN nexos.app.notepad\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"记事本",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("NOTEPAD_WIN_FAIL\n"); return 86; }
        drain(); paint();
        if (commit(win) != 0){ put("NOTEPAD_COMMIT_FAIL\n"); return 87; }
        put("NOTEPAD_READY\n");
        return 85;
    }

    if (ticks == 0){
        put("NOTEPAD_RING3_WIN nexos.app.notepad\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"记事本",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("NOTEPAD_WIN_FAIL\n"); proc_exit(86); }
        put("NOTEPAD_READY\n");
    }
    drain();
    paint();
    commit(win);
    return 0;                           /* SYS_EXIT == yield */
}

// =====================================================================
//  calc.c - ring-3 payload for nexos.app.calc (P2e ordinary application)
// ---------------------------------------------------------------------
//  A small four-function calculator on the P2 window server.  It is a
//  REAL resident process: one tick per compositor frame, keys arrive
//  through NEX_SYS_EV_POLL, and the surface is committed through the
//  attached buffer.  State lives in .bss and survives across ticks.
// =====================================================================
#include "nexgfx.h"
#include "nexfont_cjk.h"
#include "nexui.h"

#define W_W 420
#define W_H 280

static unsigned frame[W_H][W_W];        /* .bss: zero-filled by the loader */
static Gfx g = { (unsigned*)frame, W_W, W_H };
static char  disp[32];
static int   dn = 0;
static UiInput ui;
static UiMenu  menu;
static int     ui_ready = 0;

enum { CM_CLEAR = 1, CM_COPY, CM_QUIT };

static void push(char c){
    if (dn < 30){ disp[dn++] = c; disp[dn] = 0; }
}
static void clear(void){ dn = 0; disp[0] = 0; }

static long parse_num(const char* s, int n, int* at){
    long v = 0;
    while (*at < n && s[*at] >= '0' && s[*at] <= '9'){
        v = v * 10 + (s[*at] - '0');
        (*at)++;
    }
    return v;
}

static void equals(void){
    int pos = -1;
    for (int i = 0; i < dn; i++)
        if (disp[i]=='+' || disp[i]=='-' || disp[i]=='*' || disp[i]=='/'){
            pos = i; break;
        }
    if (pos < 0) return;
    char op = disp[pos];
    int at = 0;
    long a = parse_num(disp, pos, &at);
    at = pos + 1;
    long b = parse_num(disp, dn, &at);
    long r = 0;
    if (op == '+') r = a + b;
    else if (op == '-') r = a - b;
    else if (op == '*') r = a * b;
    else if (b != 0) r = a / b;
    else { clear(); push('E'); push('R'); push('R'); return; }

    char buf[20];
    char* s = gfx_dec(buf + sizeof(buf), (unsigned)(r < 0 ? -r : r));
    clear();
    if (r < 0) push('-');
    while (*s) push(*s++);
    push('=');
}

static void key(char c){
    if (c >= '0' && c <= '9'){ push(c); return; }
    if (c=='+' || c=='-' || c=='*' || c=='/'){ push(c); return; }
    if (c=='=' || c=='\n'){ equals(); return; }
    if (c=='c' || c=='C'){ clear(); return; }
    if (c=='\b' && dn > 0){ dn--; disp[dn] = 0; }
}

static void menu_cmd(int id){
    if (id == CM_CLEAR){ clear(); return; }
    if (id == CM_COPY){
        put("CALC_COPY ");
        put(dn ? disp : "0");
        put("\n");
        return;
    }
    if (id == CM_QUIT) proc_exit(0);
}

static void paint(void){
    gfx_fill(&g, 0, 0, W_W, W_H, 0x141A22);
    gfx_fill(&g, 0, 0, W_W, 26, 0x203040);
    gfx_text_u12(&g, 10, 7, "计算器（RING3）", 0x8FD0FF);
    gfx_fill(&g, 16, 42, W_W - 32, 54, 0x0C1218);
    gfx_text_u12(&g, 26, 58, dn ? disp : "0", 0xF2F6FA);
    gfx_text_u12(&g, 16, 120, "0-9  加减乘除   回车=等号   C 清除", 0xA8B4C4);
    gfx_text_u12(&g, 16, 146, "退格键删除   右键打开菜单", 0x708090);
    gfx_text_u12(&g, 16, 184, "一帧 = 一个调度节拍", 0x506878);
    int sel = ui_menu_draw(&g, &ui, &menu);
    if (sel >= 0) menu_cmd(sel);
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
    ui_menu_add(&menu, CM_CLEAR, "清除");
    ui_menu_add(&menu, CM_COPY,  "复制结果");
    ui_menu_add(&menu, CM_QUIT,  "退出应用");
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

int calc_main(void){
    static i64 win = 0;
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);
    init_ui();
    ui_begin(&ui);

    if (!sched){
        put("CALC_RING3_WIN nexos.app.calc\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"计算器",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("CALC_WIN_FAIL\n"); return 84; }
        clear(); drain(); paint();
        if (commit(win) != 0){ put("CALC_COMMIT_FAIL\n"); return 85; }
        put("CALC_READY\n");
        return 83;
    }

    if (ticks == 0){
        put("CALC_RING3_WIN nexos.app.calc\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"计算器",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("CALC_WIN_FAIL\n"); proc_exit(84); }
        clear();
        put("CALC_READY\n");
    }
    drain();
    paint();
    commit(win);
    return 0;                           /* SYS_EXIT == yield */
}

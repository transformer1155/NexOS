/* =====================================================================
 *  desktop.c - the NATIVE ring-3 desktop shell (P2c / P2f)
 * ---------------------------------------------------------------------
 *  This payload IS the desktop.  It is resident: the kernel compositor
 *  re-enters it once per frame (see user64_shell_tick / pkg_shell_tick),
 *  and each invocation draws ONE frame:
 *
 *    NEX_SYS_STAT       (0x0180)  -> screen size (kernel truth)
 *    NEX_SYS_TIME       (0x0131)  -> CMOS clock
 *    NEX_SYS_WIFI       (0x0134)  -> emulated WiFi link status
 *    NEX_SYS_WIN_LIST   (0x0136)  -> live windows for the taskbar (P2f)
 *    draw wallpaper     (band by band: gradient + top bar + icons +
 *                                     taskbar + open menus)
 *    NEX_SYS_SURFACE_ROOT (0x128) -> commit each band into the kernel's
 *                                  private full-screen copy
 *
 *  Input order matters (P2f): events are drained BEFORE painting, so a
 *  menu click is resolved in the same frame it is drawn, and hover state
 *  computed from the pointer position is painted in that same frame.
 *
 *  State lives in statics (.bss) which SURVIVE across ticks -- only the
 *  stack pointer resets per tick, by contract.
 *
 *  Serial markers (asserted by tools/pkg/test_winsrv.py):
 *      DESKTOP_SHELL_UP screen=WxH icons=N      first tick
 *      DESKTOP_RUN <id> rc=<n>                  each launch
 *      P2E_READY clock=... wifi=... desk=...    desktop integration
 *      TASKBAR_READY buttons=N                  P2f taskbar first frame
 *      MENU_OPEN x,y / MENU_PICK id             P2f context menus
 *      TASK_MINIMIZE h / TASK_RESTORE h          P2g taskbar min key
 * =====================================================================
 */
#include <nexgfx.h>
#include <nexui.h>
#include <nexui_fx.h>   /* interaction visuals: acrylic, rounded corners, motion */
#include <nexfont_cjk.h>/* M-061: Chinese labels (generated bitmap table) */

#define NEX_SYS_SURFACE_ROOT 0x128
#define NEX_SYS_PKG_RUN      0x181

/* M-061: everything the user reads is Chinese, but the registry keeps its
 * ASCII ids and manifest names -- the acceptance scripts and `pkgs list`
 * assert those, and a package id is an identifier, not a label. */
static const struct { const char* id; const char* zh; } PKG_ZH[] = {
    { "nexos.app.about",    "关于"     },
    { "nexos.app.calc",     "计算器"   },
    { "nexos.app.desktop",  "桌面"     },
    { "nexos.app.files",    "文件管理" },
    { "nexos.app.hello",    "你好"     },
    { "nexos.app.linux",    "终端"     },
    { "nexos.app.monitor",  "监视器"   },
    { "nexos.app.notepad",  "记事本"   },
    { "nexos.app.settings", "设置"     },
    { "nexos.app.wifi",     "无线网络" },
};
#define PKG_ZH_N (int)(sizeof(PKG_ZH) / sizeof(PKG_ZH[0]))

static int str_eq(const char* a, const char* b){
    if (!a || !b) return 0;
    int i = 0;
    while (a[i] && b[i] && a[i] == b[i]) i++;
    return a[i] == 0 && b[i] == 0;
}

/* Localised label for a package, by id.  Falls back to the manifest name
 * (ASCII) so a newly added package still shows SOMETHING. */
static const char* pkg_zh(const char* id, const char* fallback){
    for (int i = 0; i < PKG_ZH_N; i++)
        if (str_eq(id, PKG_ZH[i].id)) return PKG_ZH[i].zh;
    return fallback ? fallback : "";
}

/* Band height: the shell never holds a full-screen buffer (a 1280x720
 * surface is 3.7 MiB and the user window is 2 MiB).  One 48-row band is
 * 245 KiB and 15 syscalls per frame at 1280x720. */
#define BAND_H 48
#define MAX_PKGS 16
#define ICON_COLUMNS 3
#define ICON_ROWS 6
#define TASKBAR_H 40
#define TASKBTN_MAX 8
#define TASKBTN_W 104
#define MAX_WINDOWS 16

/* Context-menu item ids.  Start-menu ids are 1000 + package index. */
enum {
    M_NEWAPP = 1, M_NEXTDESK, M_WIFIPANEL, M_REFRESH, M_ABOUT
};
/* P2g: right-click menu of a TASKBAR window button.  2000-range so it can
 * never collide with a start-menu id (1000 + package index). */
enum {
    T_MINIMIZE = 2001, T_RESTORE, T_RAISE, T_CLOSE, T_LAUNCH, T_NEWWIN
};

typedef struct { int kind; int idx; } TaskBtn;
#define TASK_WINDOW 0
#define TASK_PINNED 1

typedef struct {
    NexPkgInfo pkgs[MAX_PKGS];
    int        n;                    /* packages shown                     */
    int        inited;               /* package list fetched               */
    int        marked;               /* DESKTOP_SHELL_UP printed           */
    int        p2e_marked;           /* one-time P2e marker                */
    int        task_marked;          /* one-time taskbar marker            */
    unsigned   band[BAND_H * 2048];  /* 8192 px wide max                   */
    char       runid[64];            /* id handed to PKG_RUN               */
    NexTime    tm;                   /* CMOS clock snapshot                */
    NexWifiInfo wifi;                /* virtual WiFi link                  */
    NexWinInfo wins[MAX_WINDOWS];    /* taskbar window list (P2f)          */
    int        nwins;
    TaskBtn    task[TASKBTN_MAX];    /* button -> window/pkg mapping       */
    int        ntask;
    UiInput    ui;                   /* pointer state for this frame       */
    UiMenu     ctx;                  /* desktop right-click menu           */
    UiMenu     start;                /* start button menu                  */
    UiMenu     taskm;                /* P2g: taskbar button menu           */
    int        taskm_handle;         /* window the task menu acts on       */
    int        taskm_pkg;            /* pinned button: package index       */
    char       taskm_owner[64];      /* M-061: owner id of that window     */
    /* --- interaction FX state (hover lift + launch pop, 0..255) -------- */
    int        fx_hover[MAX_PKGS];   /* eased hover intensity per icon      */
    int        fx_pop[MAX_PKGS];     /* launch pop remaining frames         */
    int        fx_frame;             /* frame counter (idle shimmer)        */
    int        fx_last_launch;       /* most recently launched icon         */
} DesktopState;

static DesktopState DS;           /* .bss: survives across ticks         */

static Gfx BG;                    /* alias of the current band           */

/* ---- palette (0x00RRGGBB) ------------------------------------------ */
#define COL_TOPBAR    0x141C2Cu
#define COL_TOPBAR_TX 0x8FD0FFu
#define COL_FG        0xF2F6FAu
#define COL_FG_DIM    0xA8B4C4u
#define COL_SHADOW    0x060A10u
#define COL_TASKBAR   0x101822u
#define COL_TASKBTN   0x24364Cu
#define COL_TASKBTN_H 0x31527Au
#define COL_TASKFOCUS 0x1E5FA8u

static const unsigned ICON_COLS[8] = {
    0x2A6DB0u, 0x2E9E6Bu, 0x9B6CF0u, 0xF0A030u,
    0x3FA0FFu, 0xD07A3Cu, 0x22C7B0u, 0xE05260u
};

/* P2e: compact decimal formatters for the top bar.  The 5x7 font has no
 * leading-zero helper, so date/time fields are written digit by digit. */
static void put2(char** p, unsigned v){
    *(*p)++ = (char)('0' + (v / 10) % 10);
    *(*p)++ = (char)('0' + v % 10);
}
static void put4(char** p, unsigned v){ put2(p, v / 100); put2(p, v % 100); }

static const char* date_string(void){
    static char b[16];
    char* p = b;
    put4(&p, DS.tm.year);
    *p++ = '-'; put2(&p, DS.tm.month);
    *p++ = '-'; put2(&p, DS.tm.day);
    *p = 0;
    return b;
}
static const char* time_string(void){
    static char b[16];
    char* p = b;
    put2(&p, DS.tm.hour);
    *p++ = ':'; put2(&p, DS.tm.minute);
    *p = 0;
    return b;
}
static const char* wifi_string(void){
    if (DS.wifi.state == NEX_WIFI_CONNECTED) return "无线 已连接";
    if (DS.wifi.state == NEX_WIFI_CONNECTING) return "无线 连接中";
    return "无线 关闭";
}
static unsigned wifi_color(void){
    if (DS.wifi.state == NEX_WIFI_CONNECTED) return 0x6FE8A0u;
    if (DS.wifi.state == NEX_WIFI_CONNECTING) return 0xF0D070u;
    return COL_FG_DIM;
}
static void icon_xy(int i, int* x, int* y){
    *x = 40 + (i / ICON_ROWS) * 96;
    *y = 64 + (i % ICON_ROWS) * 96;
}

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

/* ---- P2f: taskbar geometry ----------------------------------------- */
static void start_rect(int sh, int* x, int* y, int* w, int* h){
    *x = 8; *y = sh - TASKBAR_H + 6; *w = 64; *h = 28;
}
static int task_rect(int sw, int sh, int k, int* x, int* y, int* w, int* h){
    *x = 80 + k * TASKBTN_W;
    *y = sh - TASKBAR_H + 6;
    *w = TASKBTN_W - 6;
    *h = 28;
    return (*x + *w <= sw - 150);     /* reserve the system tray */
}
/* P2g: the right end of a window button is a dedicated minimize/restore
 * key.  Clicking it hides the window; clicking the main body restores it. */
static void minbtn_rect(int x, int y, int w, int h,
                        int* mx, int* my, int* mw, int* mh){
    *mx = x + w - 18; *my = y + 5; *mw = 14; *mh = 18;
}

static void init_menus(void){
    ui_menu_clear(&DS.ctx);
    ui_menu_add(&DS.ctx, M_NEWAPP,    "新建应用");
    ui_menu_add(&DS.ctx, M_NEXTDESK,  "切换桌面");
    ui_menu_add(&DS.ctx, M_WIFIPANEL, "无线面板");
    ui_menu_add(&DS.ctx, M_REFRESH,   "刷新");
    ui_menu_add(&DS.ctx, M_ABOUT,     "关于");
    ui_menu_clear(&DS.start);
    for (int i = 0; i < DS.n && i < UI_MENU_MAX; i++)
        ui_menu_add(&DS.start, 1000 + i,
                    pkg_zh(DS.pkgs[i].id, DS.pkgs[i].name));
    ui_menu_clear(&DS.taskm);
    DS.taskm_handle = 0;
}

/* Rebuild the taskbar button map from live windows + pinned packages. */
static void build_tasks(int sw, int sh){
    DS.ntask = 0;
    for (int i = 0; i < DS.nwins && DS.ntask < TASKBTN_MAX; i++){
        int x, y, w, h;
        if (!task_rect(sw, sh, DS.ntask, &x, &y, &w, &h)) break;
        DS.task[DS.ntask].kind = TASK_WINDOW;
        DS.task[DS.ntask].idx  = i;
        DS.ntask++;
    }
    for (int p = 0; p < DS.n && DS.ntask < TASKBTN_MAX; p++){
        int x, y, w, h;
        if (!task_rect(sw, sh, DS.ntask, &x, &y, &w, &h)) break;
        DS.task[DS.ntask].kind = TASK_PINNED;
        DS.task[DS.ntask].idx  = p;
        DS.ntask++;
    }
    if (!DS.task_marked){
        DS.task_marked = 1;
        put("[DESKTOP] TASKBAR_READY buttons=");
        char b[8]; char* s = gfx_dec(b + sizeof(b), (unsigned)DS.ntask);
        put(s); put("\n");
    }
}

/* Which taskbar button is under this point?  Button index or -1.  Uses the
 * exact rect the painter fills, so "what looks clickable" and "what the
 * shell clicks" cannot drift apart. */
static int task_hit(int px, int py, int sw, int sh){
    for (int k = 0; k < DS.ntask; k++){
        int x, y, w, h;
        if (!task_rect(sw, sh, k, &x, &y, &w, &h)) break;
        if (ui_in_rect(x, y, w, h, px, py)) return k;
    }
    return -1;
}

/* P2g: right-click menu of a taskbar button.  The item list is built from
 * the button's CURRENT state (a hidden window has nothing to minimize, a
 * pinned launcher has nothing to raise), so this runs at open time rather
 * than once at boot. */
static void open_task_menu(int k, int sw, int sh){
    if (k < 0 || k >= DS.ntask) return;
    ui_menu_clear(&DS.taskm);
    DS.taskm_handle = 0;
    DS.taskm_pkg = -1;
    DS.taskm_owner[0] = 0;
    if (DS.task[k].kind == TASK_WINDOW){
        int i = DS.task[k].idx;
        if (i >= DS.nwins) return;
        NexWinInfo* wi = &DS.wins[i];
        if (wi->flags & NEX_WINF_MINIMIZED) ui_menu_add(&DS.taskm, T_RESTORE, "还原");
        else                                 ui_menu_add(&DS.taskm, T_MINIMIZE, "最小化");
        ui_menu_add(&DS.taskm, T_RAISE, "激活");
        /* M-061: the window button's menu is where "another copy of this
         * app" belongs once a package can run more than once. */
        ui_menu_add(&DS.taskm, T_NEWWIN, "新建窗口");
        ui_menu_add(&DS.taskm, T_CLOSE, "关闭");
        DS.taskm_handle = wi->handle;
        int oi = 0;
        for (; wi->owner[oi] && oi < 62; oi++) DS.taskm_owner[oi] = wi->owner[oi];
        DS.taskm_owner[oi] = 0;
    } else {
        ui_menu_add(&DS.taskm, T_LAUNCH, "打开");
        DS.taskm_pkg = DS.task[k].idx;
    }
    int x, y, w, h;
    if (!task_rect(sw, sh, k, &x, &y, &w, &h)) return;
    /* Anchor it ABOVE the button.  The taskbar is the last 40 rows of the
     * screen, so a menu opened at the pointer would be clamped down onto
     * the button it belongs to and cover the row being clicked. */
    int mh = DS.taskm.n * UI_MENU_ROW + 8;
    ui_menu_open_at(&DS.taskm, x, y - mh - 4);
    put("[DESKTOP] MENU_OPEN task ");
    char b[12]; char* s = gfx_dec(b + sizeof(b), (unsigned)DS.taskm_handle);
    put(s); put("\n");
}

static void draw_band(int sy, int sh_band, int sw, int screen_h){
    BG.px = DS.band; BG.w = sw; BG.h = sh_band;
    /* wallpaper gradient */
    for (int r = 0; r < sh_band; r++){
        unsigned c = grad(sy + r, screen_h);
        unsigned* row = DS.band + (unsigned)r * (unsigned)sw;
        for (int x = 0; x < sw; x++) row[x] = c;
    }
    /* top bar: acrylic strip.  A translucent dark glass band over the
     * gradient wallpaper gives the Windows-11 title-bar feel without
     * hiding the wallpaper entirely. */
    if (sy < 32){
        int bh = (32 - sy < sh_band) ? (32 - sy) : sh_band;
        fx_blend_rect(&BG, 0, 0, sw, bh, COL_TOPBAR, 224);
        gfx_fill(&BG, 0, 31, sw, 1, 0x2A3C58);   /* bottom hairline */
        if (sy == 0){
            /* 12 px cells: the bar is 32 px tall, so a 16 px glyph would
             * clip against the hairline. */
            gfx_text_u12(&BG, 8, 10, "NEXOS", COL_TOPBAR_TX);
            gfx_text_u12(&BG, 84, 10, "桌面", COL_TOPBAR_TX);
            char db[10]; char* dp = db;
            int desk = desktop_get();
            int dn0 = desk + 1;
            char dnb[4]; int dn = 0;
            while (dn0){ dnb[dn++] = (char)('0' + dn0 % 10); dn0 /= 10; }
            if (!dn) dnb[dn++] = '0';
            while (dn) *dp++ = dnb[--dn];
            *dp++ = '/';
            put2(&dp, NEX_DESKTOP_COUNT);
            *dp = 0;
            gfx_text_u12(&BG, 84 + 28, 10, db, COL_FG);
            gfx_text_u12(&BG, sw - 262, 10, wifi_string(), wifi_color());
            gfx_text_u12(&BG, sw - 170, 10, date_string(), COL_FG_DIM);
            gfx_text_u12(&BG, sw - 100, 10, time_string(), COL_TOPBAR_TX);
        }
    }
    /* icons: columns of 3, 96 px pitch, from y=64.
     * Interaction FX: each tile is a rounded acrylic card; the pointer
     * hovers lift it (brighter shade + edge highlight) via an eased 0..255
     * intensity so the change is a short motion, not a hard snap.  The icon
     * launched last frame gets a brief accent halo ("pop"). */
    for (int i = 0; i < DS.n; i++){
        int ix = 0, iy = 0;
        icon_xy(i, &ix, &iy);
        if (iy + 84 < sy || iy > sy + sh_band) continue;
        unsigned base = ICON_COLS[i & 7];
        int hv = DS.fx_hover[i];                 /* 0..255 */
        int pop = DS.fx_pop[i];                  /* frames remaining */
        int lift = hv * 4 / 255;                 /* 0..4 px rise */
        int ty0 = iy - sy - lift;
        int R = 17;                              /* corner radius: ~30% of the
                                                  * 56px tile.  At 12 the tiles
                                                  * still read as squares with
                                                  * filed edges; the corners are
                                                  * anti-aliased now, so this is
                                                  * purely a shape decision. */
        /* drop shadow: rounded, offset down, stronger while hovered */
        fx_fill_round(&BG, ix - 2, ty0 + 3, 60, 60, R + 2,
                      COL_SHADOW + (hv ? 0x010101u * (hv >> 5) : 0));
        /* glass body: vertical shade, brighter toward the top; hover
         * mixes in near-white so the tile visibly lifts under the cursor. */
        unsigned top = fx_mix(base, 0xFFFFFFu, 28 + hv * 70 / 255);
        unsigned bot = fx_mix(base, COL_SHADOW, 40);
        fx_shade_round(&BG, ix, ty0, 56, 56, R, top, bot, 255);
        /* acrylic edge highlight (soft rim) */
        fx_stroke_round(&BG, ix, ty0, 56, 56, R,
                        fx_mix(base, 0xFFFFFFu, 180), 90 + hv * 120 / 255);
        /* launch pop: expanding accent ring */
        if (pop > 0){
            int grow = (12 - pop) * 2 / 3;        /* 0..8 px */
            fx_stroke_round(&BG, ix - grow, ty0 - grow,
                            56 + grow * 2, 56 + grow * 2, R + grow,
                            0x6FE8A0u, pop * 200 / 12);
        }
        const char* nm = DS.pkgs[i].name;
        /* the tile keeps the manifest's Latin initial: it is a pictogram,
         * not a label, and a CJK glyph at 3x would be a black blob. */
        char c = nm[0] ? nm[0] : '?';
        tile_letter(ix + 20, ty0 + 19, c, COL_FG);
        /* label under the tile: Chinese, 16 px, centred in the 56 px tile
         * column and clipped to one 96 px pitch cell. */
        int ly = iy - sy + 60;
        if (ly >= 0 && ly + NX_CJK_BIG <= sh_band){
            unsigned lc = (hv > 90) ? 0xFFFFFFu : COL_FG;
            gfx_text_mid(&BG, ix - 20, 96, ly,
                         pkg_zh(DS.pkgs[i].id, DS.pkgs[i].name),
                         NX_CJK_BIG, 92, lc);
        }
    }

    /* ---- P2f: bottom taskbar ---------------------------------------- */
    {
        int ty = screen_h - TASKBAR_H;
        int y0 = ty - sy;
        if (y0 < 0) y0 = 0;
        if (y0 < sh_band){
            int bh = sh_band - y0;
            fx_blend_rect(&BG, 0, y0, sw, bh, COL_TASKBAR, 236);
            gfx_fill(&BG, 0, y0, sw, 1, 0x3A5674);
            int sx, syy, swi, shh;
            start_rect(screen_h, &sx, &syy, &swi, &shh);
            int hover = ui_in_rect(sx, syy, swi, shh, DS.ui.mx, DS.ui.my);
            /* START: pill-shaped glass key (r = half of the 28px height) with
             * an eased hover sheen.  A 9px radius on a 64x28 key was just a
             * softened rectangle. */
            fx_fill_round(&BG, sx, syy - sy, swi, shh, shh / 2,
                          hover ? 0x2E6BB8u : 0x203A56u);
            fx_stroke_round(&BG, sx, syy - sy, swi, shh, shh / 2,
                            hover ? 0x8FC8FFu : 0x44648Cu, hover ? 200 : 120);
            gfx_text_mid(&BG, sx, swi, syy - sy + (shh - NX_CJK_SMALL) / 2,
                         "开始", NX_CJK_SMALL, swi - 12, COL_FG);
            for (int k = 0; k < DS.ntask; k++){
                int x, y, w, h;
                if (!task_rect(sw, screen_h, k, &x, &y, &w, &h)) break;
                const char* label = 0;
                unsigned col = COL_TASKBTN;
                int ismin = 0;
                if (DS.task[k].kind == TASK_WINDOW){
                    NexWinInfo* wi = &DS.wins[DS.task[k].idx];
                    label = wi->title[0] ? wi->title : wi->owner;
                    ismin = (wi->flags & NEX_WINF_MINIMIZED) ? 1 : 0;
                    if (wi->flags & NEX_WINF_FOCUSED) col = COL_TASKFOCUS;
                } else {
                    label = pkg_zh(DS.pkgs[DS.task[k].idx].id,
                                   DS.pkgs[DS.task[k].idx].name);
                }
                int ov = ui_in_rect(x, y, w, h, DS.ui.mx, DS.ui.my);
                if (ov) col = (col == COL_TASKFOCUS) ? UI_C_PRESS : COL_TASKBTN_H;
                /* pill task key; focused window gets an accent underline.
                 * Radius tracks the button height so the ends are real
                 * semicircles rather than a filed-off rectangle. */
                int tr = (h - 1) / 2;
                fx_fill_round(&BG, x, y - sy, w - 1, h - 1, tr, col);
                fx_stroke_round(&BG, x, y - sy, w - 1, h - 1, tr,
                                (col == COL_TASKFOCUS) ? 0x6FB4FFu : 0x3A5674u,
                                ov ? 200 : 110);
                if (col == COL_TASKFOCUS)
                    fx_blend_round(&BG, x + 12, y - sy + h - 5, w - 34, 2, 1,
                                   0x7FC4FFu, 220);
                /* 12 px cells, clipped: the last 18 px belong to the min key */
                gfx_text_max(&BG, x + 8, y - sy + 8, label, NX_CJK_SMALL,
                             w - 30, ismin ? COL_FG_DIM : COL_FG);
                if (DS.task[k].kind == TASK_WINDOW){
                    int mx, my, mw, mh;
                    minbtn_rect(x, y, w, h, &mx, &my, &mw, &mh);
                    int mhover = ui_in_rect(mx, my, mw, mh,
                                            DS.ui.mx, DS.ui.my);
                    fx_fill_round(&BG, mx, my - sy, mw, mh, 5,
                                  mhover ? UI_C_PRESS : (ismin ? 0x40506Cu : 0x1A2838u));
                    fx_fill_round(&BG, mx + 4, my - sy + 11, mw - 8, 2, 1,
                                  mhover ? COL_FG : COL_FG_DIM);
                }
            }
            /* tray */
            gfx_text_u12(&BG, sw - 240, syy - sy + 8, wifi_string(), wifi_color());
            gfx_text_u12(&BG, sw - 150, syy - sy + 8, date_string(), COL_FG_DIM);
            gfx_text_u12(&BG, sw - 76,  syy - sy + 8, time_string(), COL_TOPBAR_TX);
        }
    }

    /* watermark: just above the taskbar, only in its band */
    {
        const char* wm = "NEXOS 桌面";
        int wx = sw - 8 - nx_text_w(wm, NX_CJK_SMALL);
        int tb = screen_h - TASKBAR_H - 18;
        if (sy <= tb && tb < sy + sh_band && tb >= 0){
            gfx_text_u12(&BG, wx + 1, tb - sy + 1, wm, COL_SHADOW);
            gfx_text_u12(&BG, wx, tb - sy, wm, COL_FG_DIM);
        }
    }

    /* open menus paint last, clipped to this band */
    ui_menu_paint(&BG, &DS.start, sy);
    ui_menu_paint(&BG, &DS.ctx, sy);
    ui_menu_paint(&BG, &DS.taskm, sy);
}

static void launch(int i){
    if (i < 0 || i >= DS.n) return;
    /* interaction FX: the tapped icon pops an accent ring for ~12 frames */
    DS.fx_last_launch = i;
    DS.fx_pop[i] = 12;
    /* copy the id into a static (PKGRUN revalidates the user pointer) */
    int k = 0;
    for (; DS.pkgs[i].id[k] && k < 62; k++) DS.runid[k] = DS.pkgs[i].id[k];
    DS.runid[k] = 0;
    put("[DESKTOP] launching ");
    put(DS.runid);
    put("\n");
    /* a1 bit 0 = NEW INSTANCE.  Every icon tap gets its own process and its
     * own window: tapping Files twice gives two independent file managers,
     * exactly like a real desktop.  (The shell's `pkgs run` keeps the old
     * focus-instead-of-duplicate behaviour.) */
    i64 rc = sys3(NEX_SYS_PKG_RUN, (i64)DS.runid, 1, 0);
    char buf[16];
    char* s = gfx_dec(buf + sizeof(buf), (unsigned)(rc < 0 ? -rc : rc));
    *--s = '-';
    put("[DESKTOP] DESKTOP_RUN ");
    put(DS.runid);
    put(" rc=");
    put(s);
    put("\n");
}

static void launch_by_id(const char* id){
    if (!id || !id[0]) return;
    for (int i = 0; i < DS.n; i++){
        int k = 0;
        while (id[k] && DS.pkgs[i].id[k] && id[k] == DS.pkgs[i].id[k]) k++;
        if (!id[k] && !DS.pkgs[i].id[k]){ launch(i); return; }
    }
}

static void menu_action(int id, int sh){
    put("[DESKTOP] MENU_PICK ");
    char b[16]; char* s = gfx_dec(b + sizeof(b), (unsigned)id);
    put(s); put("\n");
    if (id >= 1000 && id < 2000){ launch(id - 1000); return; }
    /* P2g: taskbar button menu.  DS.taskm_handle was captured when the
     * menu opened, so the action still names the right window even if the
     * list shifted underneath (a package closing its own window). */
    if (id >= 2000){
        int hnd = DS.taskm_handle;
        switch (id){
        case T_MINIMIZE:
            put("[DESKTOP] TASK_MINIMIZE ");
            s = gfx_dec(b + sizeof(b), (unsigned)hnd); put(s); put("\n");
            win_minimize(hnd);
            return;
        case T_RESTORE:
            put("[DESKTOP] TASK_RESTORE ");
            s = gfx_dec(b + sizeof(b), (unsigned)hnd); put(s); put("\n");
            win_restore(hnd);
            return;
        case T_RAISE:
            put("[DESKTOP] TASK_ACTIVATE ");
            s = gfx_dec(b + sizeof(b), (unsigned)hnd); put(s); put("\n");
            win_activate(hnd);
            return;
        case T_CLOSE:
            put("[DESKTOP] TASK_CLOSE ");
            s = gfx_dec(b + sizeof(b), (unsigned)hnd); put(s); put("\n");
            win_close(hnd);
            return;
        case T_LAUNCH:
            launch(DS.taskm_pkg);
            return;
        case T_NEWWIN:
            put("[DESKTOP] TASK_NEWWIN\n");
            if (DS.taskm_owner[0]) launch_by_id(DS.taskm_owner);
            return;
        default:
            return;
        }
    }
    switch (id){
    case M_NEWAPP: {
        int h = (DS.n > UI_MENU_MAX ? UI_MENU_MAX : DS.n) * UI_MENU_ROW + 8;
        ui_menu_open_at(&DS.start, 8, sh - TASKBAR_H - h - 4);
        return;
    }
    case M_NEXTDESK:
        desktop_set((desktop_get() + 1) % NEX_DESKTOP_COUNT);
        return;
    case M_WIFIPANEL:
        launch_by_id("nexos.app.wifi");
        return;
    case M_ABOUT:
        launch_by_id("nexos.app.about");
        return;
    case M_REFRESH:
    default:
        return;                       /* every frame is a full repaint */
    }
}

int desktop_main(void){
    /* ---- one-shot init: package list -------------------------------- */
    if (DS.n == 0){
        int total = (int)sys3(NEX_SYS_PKG_LIST, (i64)DS.pkgs, MAX_PKGS, 0);
        if (total < 0) total = 0;
        /* P2h: the icon grid shows LAUNCHABLE apps only.  MANAGED and
         * SERVICE registry rows (base.shell / base.settings /
         * base.pkgservice) have no native payload blob in the image --
         * running one just prints "runtime not executable" -- and the
         * shell does not need an icon for itself. */
        int k = 0;
        for (int i = 0; i < total && k < MAX_PKGS; i++){
            if (DS.pkgs[i].runtime != NEX_RUNTIME_NATIVE) continue;
            int self = 0;
            for (int j = 0; DS.pkgs[i].id[j]; j++)
                if (DS.pkgs[i].id[j] != "nexos.app.desktop"[j]){ self = 1; break; }
            if (!self && DS.pkgs[i].id[0]) continue;
            DS.pkgs[k++] = DS.pkgs[i];
        }
        DS.n = k;
        DS.inited = 1;
        ui_input_init(&DS.ui);
        init_menus();
    }

    /* ---- screen size (kernel truth, GUI is up while we tick) -------- */
    NexSysStat st;
    for (unsigned i = 0; i < sizeof(st); i++)
        ((unsigned char*)&st)[i] = 0;
    sys3(NEX_SYS_STAT, (i64)&st, 0, 0);
    /* Kernel-owned clock, virtual WiFi link and window list. */
    time_now(&DS.tm);
    wifi_get(&DS.wifi);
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
    if (!DS.p2e_marked){
        DS.p2e_marked = 1;
        put("[DESKTOP] P2E_READY clock=");
        put(time_string());
        put(" wifi=");
        put(wifi_string());
        put(" desk=");
        char b4[16]; char* s4 = gfx_dec(b4 + sizeof(b4),
                                        (unsigned)(desktop_get() + 1));
        put(s4);
        put("\n");
    }

    /* ---- P2f: poll input BEFORE painting ---------------------------- */
    DS.nwins = (int)sys3(NEX_SYS_WIN_LIST, (i64)DS.wins, MAX_WINDOWS, 0);
    if (DS.nwins < 0) DS.nwins = 0;
    build_tasks(sw, sh);
    ui_begin(&DS.ui);

    NexEv ev[8];
    int n = (int)sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    for (int i = 0; i < n && i < 8; i++){
        ui_feed(&DS.ui, &ev[i]);
        if (ev[i].type == NEX_EV_KEY_DOWN){
            /* hotkeys: '1'..'8' launch package n */
            char c = (char)ev[i].a;
            if (c >= '1' && c <= '8') launch(c - '1');
        }
    }

    if (DS.ui.rdown){
        /* Right click.  winsrv routes everything under the pointer to the
         * root queue in the taskbar strip (P2g), so a right click here can
         * only be chrome: a taskbar button gets its own menu, anything
         * else gets the desktop menu. */
        ui_menu_close(&DS.start);
        int k = task_hit(DS.ui.mx, DS.ui.my, sw, sh);
        if (k >= 0){
            open_task_menu(k, sw, sh);
        } else {
            ui_menu_close(&DS.taskm);
            ui_menu_open_at(&DS.ctx, DS.ui.mx, DS.ui.my);
            put("[DESKTOP] MENU_OPEN ");
            char bx[16]; char* sx = gfx_dec(bx + sizeof(bx), (unsigned)DS.ui.mx);
            put(sx); put(",");
            char by[16]; char* sy = gfx_dec(by + sizeof(by), (unsigned)DS.ui.my);
            put(sy); put("\n");
        }
        DS.ui.down = 0; DS.ui.up = 0; DS.ui.rdown = 0;
    } else {
        /* Only one menu may own the click, so the pick order matters. */
        int sel = ui_menu_pick(&DS.ui, &DS.start, sw, sh);
        if (sel < 0) sel = ui_menu_pick(&DS.ui, &DS.ctx, sw, sh);
        if (sel < 0) sel = ui_menu_pick(&DS.ui, &DS.taskm, sw, sh);
        if (sel == T_LAUNCH){
            launch(DS.taskm_pkg);
            DS.ui.down = 0; DS.ui.up = 0;   /* consumed: no button re-hit  */
        } else if (sel >= 0) menu_action(sel, sh);
    }

    if (!DS.start.open && !DS.ctx.open && !DS.taskm.open){
        int sx, sy2, swi, shh;
        start_rect(sh, &sx, &sy2, &swi, &shh);
        if (DS.ui.down && ui_in_rect(sx, sy2, swi, shh,
                                     DS.ui.mx, DS.ui.my)){
            int mh = (DS.n > UI_MENU_MAX ? UI_MENU_MAX : DS.n) * UI_MENU_ROW + 8;
            ui_menu_close(&DS.ctx);
            ui_menu_open_at(&DS.start, sx, sh - TASKBAR_H - mh - 4);
            put("[DESKTOP] MENU_OPEN start\n");
            DS.ui.down = 0; DS.ui.up = 0;
        } else if (DS.ui.down){
            for (int k = 0; k < DS.ntask; k++){
                int x, y, w, h;
                if (!task_rect(sw, sh, k, &x, &y, &w, &h)) break;
                if (!ui_in_rect(x, y, w, h, DS.ui.mx, DS.ui.my)) continue;
                if (DS.task[k].kind == TASK_WINDOW){
                    int handle = DS.wins[DS.task[k].idx].handle;
                    int mx, my, mw, mh;
                    minbtn_rect(x, y, w, h, &mx, &my, &mw, &mh);
                    if (ui_in_rect(mx, my, mw, mh, DS.ui.mx, DS.ui.my)){
                        /* The min key toggles: hide a live window, or
                         * bring a hidden one back.  win_activate() on
                         * the body also restores, so both routes work. */
                        int ismin = (DS.wins[DS.task[k].idx].flags &
                                     NEX_WINF_MINIMIZED) ? 1 : 0;
                        put("[DESKTOP] TASK_");
                        put(ismin ? "RESTORE " : "MINIMIZE ");
                        char b[12]; char* s = gfx_dec(b + sizeof(b),
                                                      (unsigned)handle);
                        put(s); put("\n");
                        if (ismin) win_restore(handle);
                        else win_minimize(handle);
                    } else {
                        put("[DESKTOP] TASK_ACTIVATE ");
                        char b[12]; char* s = gfx_dec(b + sizeof(b),
                                                      (unsigned)handle);
                        put(s); put("\n");
                        win_activate(handle);
                    }
                } else {
                    launch(DS.task[k].idx);
                }
                DS.ui.down = 0; DS.ui.up = 0;
                break;
            }
            /* desktop icons still accept clicks when no button claimed it */
            if (DS.ui.down){
                for (int k = 0; k < DS.n; k++){
                    int ix = 0, iy = 0;
                    icon_xy(k, &ix, &iy);
                    if (DS.ui.mx >= ix - 2 && DS.ui.mx < ix + 58 &&
                        DS.ui.my >= iy - 2 && DS.ui.my < iy + 84){
                        launch(k);
                        DS.ui.down = 0; DS.ui.up = 0;
                        break;
                    }
                }
            }
        }
    }

    /* ---- interaction FX: ease hover, tick launch pops --------------- */
    DS.fx_frame++;
    for (int k = 0; k < DS.n; k++){
        int ix = 0, iy = 0;
        icon_xy(k, &ix, &iy);
        int over = (DS.ui.mx >= ix - 2 && DS.ui.mx < ix + 58 &&
                    DS.ui.my >= iy - 2 && DS.ui.my < iy + 84) ? 1 : 0;
        DS.fx_hover[k] = fx_approach(DS.fx_hover[k], over ? 255 : 0, 34);
        if (DS.fx_pop[k] > 0) DS.fx_pop[k]--;
    }

    /* ---- draw + commit the screen band by band ---------------------- */
    for (int sy = 0; sy < sh; sy += BAND_H){
        int bh = (sh - sy < BAND_H) ? (sh - sy) : BAND_H;
        draw_band(sy, bh, sw, sh);
        sys3(NEX_SYS_SURFACE_ROOT, (i64)DS.band,
             (i64)packed_xywh(0, sy, sw, bh), 0);
    }
    return 0;
}

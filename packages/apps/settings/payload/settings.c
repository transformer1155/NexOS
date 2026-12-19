// =====================================================================
//  settings.c - ring-3 payload for nexos.app.settings (P2h)
// ---------------------------------------------------------------------
//  A real Settings panel on the P2 window server, replacing the stale
//  "managed" base.settings row that never had a payload.  Resident
//  scheduler process: one EV_POLL + one ATTACH/COMMIT per tick, state
//  in .bss.  Shows live system truth: clock, WiFi, screen, package and
//  file counts -- everything the kernel already exports; nothing here
//  is faked.
// =====================================================================
#include "nexgfx.h"
#include "nexfont_cjk.h"
#include "nexui.h"

#define W_W 460
#define W_H 340

static unsigned frame[W_H][W_W];
static Gfx g = { (unsigned*)frame, W_W, W_H };
static UiInput ui;
static UiMenu  menu;
static int     ui_ready = 0;
static NexSysStat st;
static NexTime     tm;
static NexWifiInfo wifi;
static int         wifi_on = -1;        // -1 = not applied yet
static char        vol_line[24];

enum { SM_WIFI = 1, SM_REFRESH, SM_QUIT };

/* render helpers used by paint() -- defined below, declared here so the
 * C compiler never falls back to implicit declarations (errors on GCC 14) */
static const char* date_string_of(const NexTime* t);
static const char* time_string_of(const NexTime* t);
static const char* wifi_string_of(const NexWifiInfo* w);
static unsigned    wifi_color_of(const NexWifiInfo* w);
static void        menu_wifi_label(void);

/* The WiFi entry is always context-menu slot 0 (see init_ui order); its
 * text is rewritten in place so the menu always offers the OPPOSITE of
 * what the link currently is. */
static void menu_wifi_label(void){
    const char* t = (wifi.state == NEX_WIFI_OFF) ? "无线开" : "无线关";
    int k = 0;
    while (t[k] && k < 25){ menu.label[0][k] = t[k]; k++; }
    menu.label[0][k] = 0;
}

static void refresh(void){
    for (unsigned i = 0; i < sizeof(st); i++) ((char*)&st)[i] = 0;
    sys3(NEX_SYS_STAT, (i64)&st, 0, 0);
    time_now(&tm);
    wifi_get(&wifi);
    /* The switch must show what the LINK is, not what the last click asked
     * for: CONNECT is asynchronous (CONNECTING for a few ticks). */
    wifi_on = (wifi.state == NEX_WIFI_OFF) ? 0 : 1;
    if (ui_ready) menu_wifi_label();
    // count-only probe (max=0): kernel returns the unclamped total
    int n = fs_list(0, 0);
    if (n < 0) n = 0;
    char* p = vol_line;
    for (int i = 0; i < 24; i++) p[i] = 0;
    static char nb[16];
    char* q = gfx_dec(nb + sizeof(nb), (unsigned)n);
    int k = 0;
    const char* pre = "卷内文件：";
    for (; pre[k]; k++) p[k] = pre[k];
    while (*q && k < 23) p[k++] = *q++;
    p[k] = 0;
}

static void menu_cmd(int id){
    if (id == SM_WIFI){
        wifi_on = (wifi_on > 0) ? 0 : 1;
        int r = wifi_set(wifi_on);
        put("SETTINGS_WIFI ");
        put(wifi_on ? "on" : "off");
        put(" rc=");
        char b[16]; char* s = gfx_dec(b + sizeof(b), (unsigned)(r < 0 ? -r : r));
        put(s); put("\n");
        wifi_get(&wifi);            // reflect the truth, not the wish
        return;
    }
    if (id == SM_REFRESH){ refresh(); return; }
    if (id == SM_QUIT) proc_exit(0);
}

/* The toggle widget flips `wifi_on`; the kernel call decides what the
 * link actually becomes, so the label is re-derived from `wifi.state`. */
static void wifi_apply(int want){
    int r = wifi_set(want);
    put("SETTINGS_WIFI ");
    put(want ? "on" : "off");
    put(" rc=");
    char b[16]; char* s = gfx_dec(b + sizeof(b), (unsigned)(r < 0 ? -r : r));
    put(s); put("\n");
    wifi_get(&wifi);
}

static void paint(void){
    gfx_fill(&g, 0, 0, W_W, W_H, 0x161C26);
    gfx_fill(&g, 0, 0, W_W, 26, 0x243244);
    gfx_text_u12(&g, 10, 7, "设置（RING3）", 0x8FD0FF);

    gfx_fill(&g, 14, 40, W_W - 28, 96, 0x10161E);
    gfx_text_u12(&g, 24, 52,  date_string_of(&tm), 0xC8D4E2);
    gfx_text_u12(&g, 24, 70,  time_string_of(&tm), 0xF2F6FA);
    gfx_text_u12(&g, 150, 70, "屏幕：", 0x7090A8);
    // "WxH" in one static buffer, built MSB-first
    static char sb2[16];
    char* q = sb2 + sizeof(sb2);
    *--q = 0;
    unsigned h = st.screen_h;
    if (!h) *--q = '0';
    while (h){ *--q = (char)('0' + h % 10); h /= 10; }
    *--q = 'x';
    unsigned w = st.screen_w;
    if (!w) *--q = '0';
    while (w){ *--q = (char)('0' + w % 10); w /= 10; }
    gfx_text_u12(&g, 198, 70, q, 0xF2F6FA);
    gfx_text_u12(&g, 24, 92,  wifi_string_of(&wifi), wifi_color_of(&wifi));
    gfx_text_u12(&g, 150, 92, wifi.ip, 0xA8B4C4);
    gfx_text_u12(&g, 24, 112, vol_line, 0xA8B4C4);

    gfx_fill(&g, 14, 148, W_W - 28, 110, 0x10161E);
    gfx_text_u12(&g, 24, 160, "包：", 0x7090A8);
    char pb[16]; char* ps = gfx_dec(pb + sizeof(pb), st.packages);
    gfx_text_u12(&g, 70, 160, ps, 0xF2F6FA);
    gfx_text_u12(&g, 24, 178, "常驻进程：", 0x7090A8);
    ps = gfx_dec(pb + sizeof(pb), st.procs);
    gfx_text_u12(&g, 150, 178, ps, 0xF2F6FA);
    gfx_text_u12(&g, 24, 196, "调度节拍：", 0x7090A8);
    ps = gfx_dec(pb + sizeof(pb), st.sched_ticks);
    gfx_text_u12(&g, 140, 196, ps, 0xF2F6FA);
    gfx_text_u12(&g, 24, 214, "活动窗口：", 0x7090A8);
    ps = gfx_dec(pb + sizeof(pb), st.windows_live);
    gfx_text_u12(&g, 140, 214, ps, 0xF2F6FA);

    gfx_text_u12(&g, 24, 268, "无线链路", 0x7090A8);
    /* nexui toggle: flips `wifi_on`, then the kernel decides the truth. */
    if (ui_toggle(&g, &ui, 900, 96, 264, wifi_on ? "开" : "关", &wifi_on))
        wifi_apply(wifi_on);
    /* nexui progress bar: real RSSI mapped to 0..100. */
    int pct = 0;
    if (wifi.state != NEX_WIFI_OFF && wifi.rssi < 0){
        pct = (-wifi.rssi - 40) * 2;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
    }
    gfx_text_u12(&g, 250, 268, "信号", 0x7090A8);
    ui_progress(&g, 310, 264, 130, 12, pct, UI_C_OK);
    gfx_text_u12(&g, 24, 300, "右键：无线 / 刷新 / 退出", 0x506878);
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
    /* slot 0 MUST stay the WiFi entry (menu_wifi_label rewrites row 0). */
    ui_menu_add(&menu, SM_WIFI,    "无线开");
    ui_menu_add(&menu, SM_REFRESH, "刷新");
    ui_menu_add(&menu, SM_QUIT,    "退出应用");
    menu_wifi_label();
}

static void drain(void){
    NexEv ev[8];
    int n = (int)sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    for (int i = 0; i < n && i < 8; i++){
        ui_feed(&ui, &ev[i]);
        (void)ev[i];                     // no hot keys yet
    }
    if (ui.rdown){
        ui_menu_open_at(&menu, ui.mx, ui.my);
        ui.rdown = 0;
    }
}

static const char* wd(void){
    static const char* names[7] = {
        "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"
    };
    return (tm.weekday < 7) ? names[tm.weekday] : "---";
}

static const char* date_string_of(const NexTime* t){
    static char b[20];
    char* p = b;
    unsigned v = t->year; char* e = gfx_dec2(p + 8, v % 100);
    // gfx_dec2 builds backwards from e; simpler: hand-roll fields
    (void)e;
    char* q = b;
    unsigned y = t->year;
    char yb[12]; int yn = 0;
    while (y){ yb[yn++] = (char)('0' + y % 10); y /= 10; }
    if (!yn) yb[yn++] = '0';
    while (yn) *q++ = yb[--yn];
    *q++ = '-';
    *q++ = (char)('0' + t->month / 10);
    *q++ = (char)('0' + t->month % 10);
    *q++ = '-';
    *q++ = (char)('0' + t->day / 10);
    *q++ = (char)('0' + t->day % 10);
    *q++ = ' ';
    const char* w = wd();
    while (*w) *q++ = *w++;
    *q = 0;
    return b;
}

static const char* time_string_of(const NexTime* t){
    static char b[10];
    char* q = b;
    *q++ = (char)('0' + t->hour / 10);
    *q++ = (char)('0' + t->hour % 10);
    *q++ = ':';
    *q++ = (char)('0' + t->minute / 10);
    *q++ = (char)('0' + t->minute % 10);
    *q++ = ':';
    *q++ = (char)('0' + t->second / 10);
    *q++ = (char)('0' + t->second % 10);
    *q = 0;
    return b;
}

static const char* wifi_string_of(const NexWifiInfo* w){
    if (w->state == NEX_WIFI_CONNECTED) return "无线 已连接";
    if (w->state == NEX_WIFI_CONNECTING) return "无线 连接中";
    return "无线 关闭";
}
static unsigned wifi_color_of(const NexWifiInfo* w){
    if (w->state == NEX_WIFI_CONNECTED) return 0x6FE8A0u;
    if (w->state == NEX_WIFI_CONNECTING) return 0xF0D070u;
    return 0xA8B4C4u;
}

int settings_main(void){
    static i64 win = 0;
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);
    init_ui();
    ui_begin(&ui);

    if (!sched){
        put("SETTINGS_RING3_WIN nexos.app.settings\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"设置",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("SETTINGS_WIN_FAIL\n"); return 86; }
        refresh(); drain(); paint();
        if (commit(win) != 0){ put("SETTINGS_COMMIT_FAIL\n"); return 87; }
        put("SETTINGS_READY\n");
        return 85;
    }

    if (ticks == 0){
        put("SETTINGS_RING3_WIN nexos.app.settings\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"设置",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("SETTINGS_WIN_FAIL\n"); proc_exit(86); }
        refresh();
        put("SETTINGS_READY\n");
    }
    if ((ticks % 30) == 0) refresh();    // live clock / counters
    drain();
    paint();
    commit(win);
    return 0;                            /* SYS_EXIT == yield */
}

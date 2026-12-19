// =====================================================================
//  wifi.c - ring-3 payload for nexos.app.wifi (P2e ordinary application)
// ---------------------------------------------------------------------
//  A WiFi setup panel for the KERNEL-OWNED VIRTUAL WiFi link.  QEMU has
//  no 802.11 adapter, so the UI says "EMU" explicitly: the AP list and
//  the connect handshake are emulated, the IP comes from net.cpp.
// =====================================================================
#include "nexgfx.h"
#include "nexfont_cjk.h"
#include "nexui.h"

#define W_W 420
#define W_H 280

static unsigned frame[W_H][W_W];
static Gfx g = { (unsigned*)frame, W_W, W_H };
static NexWifiAp   aps[4];
static NexWifiInfo info;
static int         ap_n = 0, sel = 0;
static UiInput     ui;
static UiMenu      menu;
static int         ui_ready = 0;

enum { WF_SCAN = 1, WF_CONNECT, WF_DISCONNECT, WF_QUIT };

static const char* state_string(void){
    if (info.state == NEX_WIFI_CONNECTED)  return "已连接";
    if (info.state == NEX_WIFI_CONNECTING) return "连接中";
    return "未连接";
}
static unsigned state_color(void){
    if (info.state == NEX_WIFI_CONNECTED)  return 0x6FE8A0u;
    if (info.state == NEX_WIFI_CONNECTING) return 0xF0D070u;
    return 0xA8B4C4u;
}

static void scan(void){
    ap_n = wifi_scan(aps, 4);
    if (ap_n < 0) ap_n = 0;
    sel = 0;
}

static void connect(void){
    if (ap_n <= 0) return;
    put("WIFI_APP_CONNECT ");
    put(aps[sel].ssid);
    put("\n");
    wifi_connect(aps[sel].ssid);
}

static void menu_cmd(int id){
    if (id == WF_SCAN) scan();
    else if (id == WF_CONNECT) connect();
    else if (id == WF_DISCONNECT) wifi_disconnect();
    else if (id == WF_QUIT) proc_exit(0);
}

static void key(char c){
    if (c=='n' || c=='N'){
        if (ap_n > 0) sel = (sel + 1) % ap_n;
        return;
    }
    if (c=='c' || c=='C'){ connect(); return; }
    if (c=='d' || c=='D'){ wifi_disconnect(); return; }
    if (c=='r' || c=='R'){ scan(); }
}

static void paint(void){
    gfx_fill(&g, 0, 0, W_W, W_H, 0x121820);
    gfx_fill(&g, 0, 0, W_W, 26, 0x203848);
    gfx_text_u12(&g, 10, 7, "无线网络（仿真）", 0x8FD0FF);

    gfx_text_u12(&g, 16, 40, "状态：", 0xA8B4C4);
    gfx_text_u12(&g, 88, 40, state_string(), state_color());
    gfx_text_u12(&g, 16, 58, "名称：", 0xA8B4C4);
    gfx_text_u12(&g, 88, 58, info.ssid[0] ? info.ssid : "（无）", 0xE2EAF2);
    gfx_text_u12(&g, 16, 76, "地址：", 0xA8B4C4);
    gfx_text_u12(&g, 88, 76, info.ip, 0xE2EAF2);
    /* real library widgets: signal strength bar + clickable rescan */
    int pct = 0;
    if (info.rssi < 0){
        pct = (-info.rssi - 40) * 2;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
    }
    ui_progress(&g, 88, 92, 120, 10, pct, UI_C_OK);
    if (!menu.open && ui_button(&g, &ui, 1, 290, 176, 116, 22, "扫描"))
        scan();

    gfx_text_u12(&g, 16, 106, "接入点（虚拟）：", 0x7090A8);
    for (int i = 0; i < ap_n && i < 4; i++){
        gfx_text_u12(&g, 20, 124 + i * 18, (i == sel) ? ">" : " ", 0x3FA0FF);
        gfx_text_u12(&g, 34, 124 + i * 18, aps[i].ssid,
                 (i == sel) ? 0xF2F6FA : 0xA8B4C4);
    }
    gfx_text_u12(&g, 16, 216, "N 下一个   C 连接   D 断开", 0x708090);
    gfx_text_u12(&g, 16, 236, "R 扫描   右键菜单", 0x506878);
    gfx_text_u12(&g, 16, 256, "硬件：无（内核仿真）", 0x506878);
    int s = ui_menu_draw(&g, &ui, &menu);
    if (s >= 0) menu_cmd(s);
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
    ui_menu_add(&menu, WF_SCAN,        "扫描接入点");
    ui_menu_add(&menu, WF_CONNECT,     "连接所选");
    ui_menu_add(&menu, WF_DISCONNECT,  "断开");
    ui_menu_add(&menu, WF_QUIT,        "退出应用");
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

int wifi_main(void){
    static i64 win = 0;
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);
    init_ui();
    ui_begin(&ui);

    wifi_get(&info);
    if (ap_n <= 0) scan();             /* keep the keyboard selection */

    if (!sched){
        put("WIFI_RING3_WIN nexos.app.wifi\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"无线网络",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("WIFI_WIN_FAIL\n"); return 90; }
        drain(); paint();
        if (commit(win) != 0){ put("WIFI_COMMIT_FAIL\n"); return 91; }
        put("WIFI_APP_READY\n");
        return 89;
    }

    if (ticks == 0){
        put("WIFI_RING3_WIN nexos.app.wifi\n");
        win = sys3(NEX_SYS_WIN_CREATE, (i64)"无线网络",
                   (i64)((W_H << 16) | W_W), 0);
        if (win <= 0){ put("WIFI_WIN_FAIL\n"); proc_exit(90); }
        put("WIFI_APP_READY\n");
    }
    drain();
    wifi_get(&info);
    paint();
    commit(win);
    return 0;                           /* SYS_EXIT == yield */
}

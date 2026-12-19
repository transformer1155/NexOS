/* =====================================================================
 *  nexgfx.h - freestanding drawing + syscall helpers for ring-3
 *  package payloads (shared by the payload directories, no libc).
 * ---------------------------------------------------------------------
 *  Pixel format 0x00RRGGBB (same as the kernel surfaces and the
 *  backbuffer).  Syscall numbers are the 0x0100 package segment from
 *  include/nexos/abi_v1.h -- this header is a COPY of the constants,
 *  not an include of it: payloads compile freestanding with no kernel
 *  tree include path.  abi_v1.h is the authority; lint_manifests or a
 *  future test may diff the two tables.
 * =====================================================================
 */
#ifndef NEXGFX_H
#define NEXGFX_H

typedef long long i64;
typedef unsigned long long u64;

#define NEX_SYS_EXIT          1     /* core number (user64.cpp authority) */
#define NEX_SYS_WRITE         4
#define NEX_SYS_GETPID        20

#define NEX_SYS_WIN_CREATE    0x120 /* a0=title, a1=(h<<16)|w -> handle   */
#define NEX_SYS_WIN_DESTROY   0x121
#define NEX_SYS_WIN_SET_TITLE 0x122
#define NEX_SYS_SURFACE_BLIT  0x123 /* a0=win, a1=packed xywh, a2=src     */
#define NEX_SYS_SURFACE_ATTACH 0x124/* a0=win, a1=buf, a2=(h<<16)|w       */
#define NEX_SYS_SURFACE_COMMIT 0x125/* a0=win, a1=packed dest xywh        */
#define NEX_SYS_WIN_FOCUS     0x126 /* a0=win                             */
#define NEX_SYS_WIN_MOVE      0x127 /* a0=win, a1=(y<<16)|x               */
#define NEX_SYS_EV_POLL       0x130 /* a0=ev array, a1=max -> count       */
#define NEX_SYS_PROC_EXIT     0x182 /* scheduled: leave, a0=exit code     */
#define NEX_SYS_PROC_MODE     0x183 /* -> 1 scheduled (EXIT=yield), 0 fg  */
#define NEX_SYS_PKG_LIST      0x170 /* a0=NexPkgInfo array, a1=max        */
#define NEX_SYS_PKG_RUN       0x181 /* SHELL: a0=id string -> package rc  */
#define NEX_SYS_LXGUEST       0x184 /* VM_GUEST: boot the Linux guest.
                                       Deferred to the end of the frame;
                                       returns when the guest powers off. */
#define NEX_SYS_STAT          0x180 /* a0=NexSysStat*                     */

/* P2e desktop integration (mirror of abi_v1.h) */
#define NEX_SYS_TIME            0x131 /* a0=NexTime*                       */
#define NEX_SYS_DESKTOP_GET     0x132 /* -> active desktop 0..3            */
#define NEX_SYS_DESKTOP_SET     0x133 /* a0=index                          */
#define NEX_SYS_WIFI            0x134 /* a0=cmd, a1=arg, a2=len            */
#define NEX_SYS_WIN_SET_DESKTOP 0x135 /* a0=win, a1=desktop                */
#define NEX_SYS_WIN_LIST        0x136 /* SHELL: a0=NexWinInfo*, a1=max     */
#define NEX_SYS_WIN_ACTIVATE    0x137 /* SHELL: a0=handle -> 0             */
#define NEX_SYS_WIN_MINIMIZE    0x138 /* SHELL: a0=handle -> 0             */
#define NEX_SYS_WIN_RESTORE     0x139 /* SHELL: a0=handle -> 0             */
#define NEX_SYS_WIN_CLOSE       0x13A /* SHELL: a0=handle -> 0 (any owner) */

/* P2h: flat file access (SFS volume, one directory). */
#define NEX_SYS_FS_READ         0x141 /* a0=name, a1=buf, a2=len -> bytes  */
#define NEX_SYS_FS_LIST         0x145 /* a0=NexFileInfo*, a1=max -> count  */
/* M-062: volume-aware file operations, a0 = NexFsReq* (one struct, one
 * syscall -- three argument slots cannot carry vol + two paths + a buf). */
#define NEX_SYS_FS_OP           0x148
/* M-063: system-level drag and drop, a0 = NexDragReq*.  The gesture state
 * (ghost, jitter threshold, drop hit-test, cancellation) lives in the
 * kernel; the payload only arms it, and handles the drop it is offered. */
#define NEX_SYS_DRAG_OP         0x149
#define NEX_DRAGOP_BEGIN   1
#define NEX_DRAGOP_CANCEL  2
#define NEX_DRAGOP_DATA    3
#define NEX_DRAGOP_STATE   4

/* M-064: 16-bit stereo PCM at 44.1 kHz into the HD Audio ring.  BLOCKS until
 * the device drains the chunk (there is no IRQ path in this kernel), so a
 * player feeding one frame interval per call gets its pacing for free.
 * -> frames consumed, or -ENODEV when no codec came up.  Needs the
 * AUDIO_PLAY capability in the package manifest. */
#define NEX_SYS_AUDIO_PLAY      0x160
/* M-064: keep the compositor producing frames (media playback).  a0 = arm /
 * release.  Without it a player is ticked ~2x/s and cannot play 10 fps. */
#define NEX_SYS_FRAME_HOLD      0x13B
#define NEX_DRAGF_FILE     1
#define NEX_DRAGF_DIR      2
#define NEX_DRAGF_TEXT     4

#define NEX_DESKTOP_COUNT 4

#define NEX_WIFI_CMD_GET        0
#define NEX_WIFI_CMD_SCAN       1
#define NEX_WIFI_CMD_CONNECT    2
#define NEX_WIFI_CMD_DISCONNECT 3

#define NEX_WIFI_OFF            0
#define NEX_WIFI_CONNECTING     1
#define NEX_WIFI_CONNECTED      2
#define NEX_WIFI_AP_EMULATED    0x00000001u

/* runtime kinds (mirror of abi_v1.h).  NEX_RUNTIME_NATIVE blobs are the
 * only ones a package launch can actually execute (P1a/P2d); MANAGED and
 * SERVICE rows in the registry have no kernel payload -- the desktop
 * filters them out of its icon grid. */
#define NEX_RUNTIME_MANAGED     1u
#define NEX_RUNTIME_NATIVE      2u
#define NEX_RUNTIME_SERVICE     3u

/* capability bits (mirror of abi_v1.h) */
#define NEX_CAP_SHELL         0x00010000u
#define NEX_CAP_NET_TCP       0x00000080u

/* NexPkgInfo layout mirror (176 bytes, see abi_v1.h). */
typedef struct NexPkgInfo {
    char     id[64];
    char     name[64];
    char     version[32];
    unsigned caps;
    unsigned runtime;
    unsigned flags;
    unsigned pad;
} NexPkgInfo;

/* NexSysStat layout mirror (40 bytes, see abi_v1.h). */
typedef struct NexSysStat {
    unsigned windows_live;
    unsigned focus_handle;
    unsigned packages;
    unsigned buf_spans;
    unsigned buf_pages;
    unsigned screen_w;
    unsigned screen_h;
    unsigned procs;        /* P2d: resident scheduler processes          */
    unsigned sched_ticks;  /* P2d: round-robin passes completed          */
} NexSysStat;

/* NEX_SYS_WIN_LIST mirror (160 bytes, see abi_v1.h).
 * Includes minimized windows on the active desktop. */
typedef struct NexWinInfo {
    int      handle;
    unsigned desktop;
    int      x, y, w, h;
    char     owner[64];
    char     title[64];
    unsigned flags;
    unsigned pad;
} NexWinInfo;
#define NEX_WINF_FOCUSED   0x00000001u
#define NEX_WINF_MINIMIZED 0x00000002u

/* P2e fixed-layout mirrors (see abi_v1.h). */
typedef struct NexTime {
    unsigned year, month, day;
    unsigned hour, minute, second;
    unsigned weekday, pad;
} NexTime;                     /* 32 bytes */

/* NEX_SYS_FS_LIST mirror (32 bytes, see abi_v1.h).  SFS = one flat dir. */
typedef struct NexFileInfo {
    char     name[24];
    unsigned size;
    unsigned flags;               /* M-062: bit0 = directory */
} NexFileInfo;

#define NEX_FILEF_DIR 0x1u

/* ---- M-062 mirrors (see abi_v1.h for the contract) ------------------ */
#define NEX_FSV_SFS     0
#define NEX_FSV_MKFS    1
#define NEX_FSV_FAT32   2

#define NEX_FSOP_VOLS   1
#define NEX_FSOP_LIST   2
#define NEX_FSOP_READ   3
#define NEX_FSOP_WRITE  4
#define NEX_FSOP_DELETE 5
#define NEX_FSOP_MKDIR  6
#define NEX_FSOP_RENAME 7
#define NEX_FSOP_COPY   8

typedef struct NexFsVol {
    char     id[8];
    char     label[8];
    unsigned mounted, readonly, files, kb_total;
} NexFsVol;                        /* 32 bytes */

typedef struct NexFsReq {
    int      op;
    int      vol;
    int      dvol;
    int      max;
    i64      buf;
    int      len;
    int      result;
    char     path[64];
    char     dst[64];
} NexFsReq;                        /* 160 bytes */

typedef struct NexDragReq {
    int      op;                   /* NEX_DRAGOP_*                      */
    int      win;                  /* source window / filled on DATA    */
    int      vol;                  /* opaque payload                    */
    int      flags;                /* NEX_DRAGF_*                       */
    int      x, y;                 /* press (window-local) / drop (screen) */
    int      result;               /* out                               */
    int      pad;
    char     path[64];             /* opaque payload, NUL-terminated    */
} NexDragReq;                      /* 96 bytes */

typedef struct NexWifiInfo {
    unsigned state;
    int      rssi;
    char     ssid[32];
    char     ip[16];
    unsigned channel, flags;
} NexWifiInfo;                 /* 64 bytes */

typedef struct NexWifiAp {
    char     ssid[32];
    int      rssi;
    unsigned flags, pad;
} NexWifiAp;                   /* 44 bytes */

/* NexEv layout mirror (32 bytes, see abi_v1.h). */
typedef struct NexEv {
    unsigned type;
    int      win;
    int      a, b, c;
    unsigned seq;
    unsigned pad;
    u64      ts_ms;
} NexEv;

#define NEX_EV_KEY_DOWN   2
#define NEX_EV_QUIT       1
#define NEX_EV_MOUSE_MOVE 4
#define NEX_EV_MOUSE_DOWN 5
#define NEX_EV_MOUSE_UP   6
/* M-063: kernel-delivered drop.  DROP: a,b = drop point in THIS window's
 * coordinates, c = source handle.  DRAG_END (to the source): a = 1 dropped,
 * b = target handle (0 = nowhere), c = 1 cancelled by ESC. */
#define NEX_EV_DROP       10
#define NEX_EV_DRAG_END   11
#define NEX_MOUSE_LEFT    0
#define NEX_MOUSE_RIGHT   1

static inline i64 sys3(long nr, i64 a0, i64 a1, i64 a2){
    i64 ret;
    __asm__ __volatile__("int $0x80"
                         : "=a"(ret)
                         : "a"(nr), "D"(a0), "S"(a1), "d"(a2)
                         : "memory");
    return ret;
}

static inline void put(const char* s){
    /* SYS_WRITE signature is (fd, buf, len) -- fd must be 1 or 2.  The
     * first version passed the buffer as fd and every line died with
     * "bad fd refused" while the payload kept running fine. */
    i64 n = 0; while (s[n]) n++;
    sys3(NEX_SYS_WRITE, 1, (i64)s, n);
}

/* packed xywh for BLIT/COMMIT: x | y<<12 | w<<24 | h<<36 */
static inline u64 packed_xywh(int x, int y, int w, int h){
    return (u64)(unsigned)x | ((u64)(unsigned)y << 12) |
           ((u64)(unsigned)w << 24) | ((u64)(unsigned)h << 36);
}

/* ---- P2d resident-process contract ---------------------------------
 * A package launched by the scheduler keeps its address space mapped and
 * gets ONE ring-3 trip per compositor frame.  Its SYS_EXIT ends the tick
 * (a YIELD -- .bss survives, the next frame re-enters main), so a tick
 * is simply "main returns".  PROC_EXIT is the REAL exit: it unwinds with
 * the chosen code and the scheduler frees the address space and closes
 * the windows.  NEX_SYS_PROC_MODE tells the payload which world it is in
 * (1 = scheduled, 0 = a one-shot foreground run where SYS_EXIT really
 * exits), so the same blob works under `pkgs run` semantics either way. */
static inline int proc_scheduled(unsigned* ticks_out){
    i64 r = sys3(NEX_SYS_PROC_MODE, (i64)ticks_out, 0, 0);
    return (r == 1);
}
static inline void proc_exit(long code){
    sys3(NEX_SYS_PROC_EXIT, code, 0, 0);   /* does not return */
}

/* M-064: ask the compositor to keep producing frames.  The desktop is
 * idle-throttled and a resident package only ticks inside a frame, so media
 * playback must hold the pump open (or release it when paused). */
static inline int frame_hold(int on){
    return sys3(NEX_SYS_FRAME_HOLD, (i64)(on ? 1 : 0), 0, 0) == 0;
}

/* ---- P2e desktop helpers -------------------------------------------- */
static inline int time_now(NexTime* t){
    return sys3(NEX_SYS_TIME, (i64)t, 0, 0) == 0;
}
static inline int desktop_get(void){
    i64 r = sys3(NEX_SYS_DESKTOP_GET, 0, 0, 0);
    return (r >= 0 && r < NEX_DESKTOP_COUNT) ? (int)r : 0;
}
static inline int desktop_set(int d){
    return (int)sys3(NEX_SYS_DESKTOP_SET, d, 0, 0);
}
static inline int wifi_get(NexWifiInfo* w){
    return (int)sys3(NEX_SYS_WIFI, NEX_WIFI_CMD_GET, (i64)w, 0);
}
static inline int wifi_scan(NexWifiAp* aps, int max){
    return (int)sys3(NEX_SYS_WIFI, NEX_WIFI_CMD_SCAN, (i64)aps, max);
}
static inline int wifi_connect(const char* ssid){
    int n = 0; while (ssid[n] && n < 32) n++;
    return (int)sys3(NEX_SYS_WIFI, NEX_WIFI_CMD_CONNECT, (i64)ssid, n);
}
static inline int wifi_disconnect(void){
    return (int)sys3(NEX_SYS_WIFI, NEX_WIFI_CMD_DISCONNECT, 0, 0);
}
/* One-call on/off switch for panel widgets (Settings, the WiFi app).
 * `on` connects the first emulated AP the kernel advertises (NEXOS-WIFI);
 * `off` is a plain disconnect.  Needs the NET_TCP capability: the kernel
 * gates NEX_WIFI_CMD_CONNECT on it, so a payload without the cap gets
 * -NEX_EPERM and the caller must show that, not pretend the link flipped. */
static inline int wifi_set(int on){
    if (!on) return wifi_disconnect();
    return wifi_connect("NEXOS-WIFI");
}
static inline int win_set_desktop(i64 win, int d){
    return (int)sys3(NEX_SYS_WIN_SET_DESKTOP, win, d, 0);
}
static inline int win_list(NexWinInfo* out, int max){
    return (int)sys3(NEX_SYS_WIN_LIST, (i64)out, max, 0);
}
static inline int win_activate(int handle){
    return (int)sys3(NEX_SYS_WIN_ACTIVATE, handle, 0, 0);
}
static inline int win_minimize(int handle){
    return (int)sys3(NEX_SYS_WIN_MINIMIZE, handle, 0, 0);
}
static inline int win_restore(int handle){
    return (int)sys3(NEX_SYS_WIN_RESTORE, handle, 0, 0);
}
/* SHELL-only: close a window the caller does NOT own (taskbar CLOSE).
 * WIN_DESTROY stays owner-only, so an ordinary app must not use this. */
static inline int win_close(int handle){
    return (int)sys3(NEX_SYS_WIN_CLOSE, handle, 0, 0);
}

/* ---------------- 5x7 font (column encoded, bit0 = top row) --------- */
typedef struct { char ch; unsigned char col[5]; } Gx;

static const Gx G_FONT[] = {
    {' ',{0x00,0x00,0x00,0x00,0x00}},
    {'0',{0x3E,0x51,0x49,0x45,0x3E}}, {'1',{0x00,0x42,0x7F,0x40,0x00}},
    {'2',{0x42,0x61,0x51,0x49,0x46}}, {'3',{0x21,0x41,0x45,0x4B,0x31}},
    {'4',{0x18,0x14,0x12,0x7F,0x10}}, {'5',{0x27,0x45,0x45,0x45,0x39}},
    /* M-061: 6/7/8/9 were row-encoded data pasted into this COLUMN-encoded
     * table, so '9' rendered like a '6' (the calculator hint read "0-6")
     * and '7' came out as a box with a dot in it.  Regenerated by hand. */
    {'6',{0x3E,0x49,0x49,0x49,0x30}}, {'7',{0x01,0x01,0x79,0x05,0x03}},
    {'8',{0x36,0x49,0x49,0x49,0x36}}, {'9',{0x06,0x49,0x49,0x29,0x1E}},
    {'A',{0x7E,0x11,0x11,0x11,0x7E}}, {'B',{0x7F,0x49,0x49,0x49,0x36}},
    {'C',{0x3E,0x41,0x41,0x41,0x22}}, {'D',{0x7F,0x41,0x41,0x22,0x1C}},
    {'E',{0x7F,0x49,0x49,0x49,0x41}}, {'F',{0x7F,0x09,0x09,0x09,0x01}},
    {'G',{0x3E,0x41,0x49,0x49,0x3A}}, {'H',{0x7F,0x08,0x08,0x08,0x7F}},
    {'I',{0x00,0x41,0x7F,0x41,0x00}}, {'J',{0x20,0x40,0x41,0x3F,0x01}},
    {'K',{0x7F,0x08,0x14,0x22,0x41}}, {'L',{0x7F,0x40,0x40,0x40,0x40}},
    {'M',{0x7F,0x02,0x04,0x02,0x7F}}, {'N',{0x7F,0x04,0x08,0x10,0x7F}},
    {'O',{0x3E,0x41,0x41,0x41,0x3E}}, {'P',{0x7F,0x09,0x09,0x09,0x06}},
    {'Q',{0x3E,0x41,0x51,0x21,0x5E}}, {'R',{0x7F,0x09,0x19,0x29,0x46}},
    {'S',{0x46,0x49,0x49,0x49,0x31}}, {'T',{0x01,0x01,0x7F,0x01,0x01}},
    {'U',{0x3F,0x40,0x40,0x40,0x3F}}, {'V',{0x1F,0x20,0x40,0x20,0x1F}},
    {'W',{0x3F,0x40,0x38,0x40,0x3F}}, {'X',{0x63,0x14,0x08,0x14,0x63}},
    {'Y',{0x07,0x08,0x70,0x08,0x07}}, {'Z',{0x61,0x51,0x49,0x45,0x43}},
    {'-',{0x08,0x08,0x08,0x08,0x08}}, {'.',{0x00,0x60,0x60,0x00,0x00}},
    {'/',{0x20,0x10,0x08,0x04,0x02}}, {':',{0x00,0x36,0x36,0x00,0x00}},
    {'%',{0x21,0x01,0x02,0x04,0x45}},
    /* M-061: operators and punctuation the labels actually use.  Without
     * these, "一帧 = 一个节拍" rendered the '=' as a blank and the sentence
     * read as if a word were missing. */
    {'=',{0x14,0x14,0x14,0x14,0x14}}, {'+',{0x08,0x08,0x3E,0x08,0x08}},
    {'*',{0x14,0x08,0x3E,0x08,0x14}}, {'?',{0x02,0x01,0x51,0x09,0x06}},
    {'!',{0x00,0x00,0x5F,0x00,0x00}}, {',',{0x00,0x50,0x30,0x00,0x00}},
    {';',{0x00,0x56,0x36,0x00,0x00}}, {'<',{0x08,0x14,0x22,0x41,0x00}},
    {'>',{0x00,0x41,0x22,0x14,0x08}}, {'#',{0x14,0x7F,0x14,0x7F,0x14}},
    {'&',{0x36,0x49,0x55,0x22,0x50}}, {'_',{0x40,0x40,0x40,0x40,0x40}},
    {'|',{0x00,0x00,0x7F,0x00,0x00}}, {'~',{0x08,0x04,0x08,0x10,0x08}},
    {'[',{0x00,0x7F,0x41,0x41,0x00}}, {']',{0x00,0x41,0x41,0x7F,0x00}},
    {'^',{0x04,0x02,0x01,0x02,0x04}}, {'@',{0x3E,0x41,0x5D,0x55,0x3E}},
};

typedef struct {
    unsigned* px;      /* 0x00RRGGBB buffer */
    int       w, h;
} Gfx;

static const Gx* gfx_glyph(char c){
    char u = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    for (unsigned i = 0; i < sizeof(G_FONT)/sizeof(G_FONT[0]); i++)
        if (G_FONT[i].ch == u) return &G_FONT[i];
    return 0;
}

static inline void gfx_fill(Gfx* g, int x0, int y0, int w, int h, unsigned c){
    for (int y = y0; y < y0 + h; y++){
        if (y < 0 || y >= g->h) continue;
        unsigned* row = g->px + (unsigned)y * (unsigned)g->w;
        for (int x = x0; x < x0 + w; x++){
            if (x < 0 || x >= g->w) continue;
            row[x] = c;
        }
    }
}

static inline void gfx_char(Gfx* g, int x, int y, char c, unsigned col){
    /* Fallback is the SPACE glyph (index 0): a missing glyph must never
     * become a null dereference -- the first '?'-hunt version did exactly
     * that ('?' is not in the table, so the "fallback" re-returned NULL
     * and the caller read gl->col at address 0x1). */
    const Gx* gl = gfx_glyph(c);
    if (!gl) gl = &G_FONT[0];
    for (int cx = 0; cx < 5; cx++){
        unsigned char bits = gl->col[cx];
        for (int cy = 0; cy < 7; cy++)
            if (bits & (1u << cy)){
                int px = x + cx, py = y + cy;
                if (px >= 0 && px < g->w && py >= 0 && py < g->h)
                    g->px[(unsigned)py * (unsigned)g->w + px] = col;
            }
    }
}

static inline void gfx_text(Gfx* g, int x, int y, const char* s, unsigned col){
    for (int i = 0; s[i]; i++){ gfx_char(g, x, y, s[i], col); x += 6; }
}

/* decimal into a caller buffer; `end` is one past the last usable byte
 * (a NUL is written at end-1).  Returns the string start. */
static inline char* gfx_dec(char* end, unsigned v){
    *--end = 0;
    if (!v){ *--end = '0'; return end; }
    while (v){ *--end = (char)('0' + v % 10); v /= 10; }
    return end;
}

/* zero-padded 2-digit decimal; `end` must leave >= 3 bytes */
static inline char* gfx_dec2(char* end, unsigned v){
    *--end = 0;
    *--end = (char)('0' + (v % 10)); v /= 10;
    *--end = (char)('0' + (v % 10));
    return end;
}

/* ---- P2h: flat file access (SFS volume) -----------------------------
 * fs_list(out, 0) is a COUNT-ONLY probe: returns the total entry count
 * and copies nothing (out may be NULL). */
static inline int fs_list(NexFileInfo* out, int max){
    return (int)sys3(NEX_SYS_FS_LIST, (i64)out, max, 0);
}
static inline int fs_read(const char* name, void* buf, int len){
    return (int)sys3(NEX_SYS_FS_READ, (i64)name, (i64)buf, len);
}

/* ---- M-062: volume-aware helpers -----------------------------------
 * Every call builds a NexFsReq, so the payload never has to remember the
 * field order twice.  Paths are volume-absolute ("/" is the root). */
static inline void fs_zero(void* p, int n){
    unsigned char* b = (unsigned char*)p;
    for (int i = 0; i < n; i++) b[i] = 0;
}
static inline void fs_path(char* dst, const char* s){
    int i = 0;
    for (; s && s[i] && i < 63; i++) dst[i] = s[i];
    dst[i] = 0;
}
static inline int fs_op(NexFsReq* r){
    r->result = 0;
    return (int)sys3(NEX_SYS_FS_OP, (i64)r, 0, 0);
}
static inline int fs_vols(NexFsVol* out, int max){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_VOLS; r.max = max; r.buf = (i64)out;
    return fs_op(&r);
}
static inline int fs_list_at(int vol, const char* path,
                             NexFileInfo* out, int max){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_LIST; r.vol = vol; r.max = max; r.buf = (i64)out;
    fs_path(r.path, path ? path : "/");
    return fs_op(&r);
}
static inline int fs_read_at(int vol, const char* path, void* buf, int len){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_READ; r.vol = vol; r.buf = (i64)buf; r.len = len;
    fs_path(r.path, path);
    return fs_op(&r);
}
/* M-064: READ carries a byte offset in `max` (LIST uses that field as the
 * item cap).  One call moves at most 8 KiB -- the kernel's staging buffer --
 * so a file bigger than that must be walked: off, off+8192, ...  */
static inline int fs_read_off(int vol, const char* path, int off,
                              void* buf, int len){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_READ; r.vol = vol; r.max = off;
    r.buf = (i64)buf; r.len = len;
    fs_path(r.path, path);
    return fs_op(&r);
}
static inline int fs_write_at(int vol, const char* path, const void* buf,
                              int len){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_WRITE; r.vol = vol; r.buf = (i64)buf; r.len = len;
    fs_path(r.path, path);
    return fs_op(&r);
}
static inline int fs_delete_at(int vol, const char* path){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_DELETE; r.vol = vol;
    fs_path(r.path, path);
    return fs_op(&r);
}
static inline int fs_mkdir_at(int vol, const char* path){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_MKDIR; r.vol = vol;
    fs_path(r.path, path);
    return fs_op(&r);
}
static inline int fs_rename_at(int vol, const char* path, const char* nw){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_RENAME; r.vol = vol;
    fs_path(r.path, path); fs_path(r.dst, nw);
    return fs_op(&r);
}
static inline int fs_copy(int svol, const char* spath, int dvol,
                          const char* dname){
    NexFsReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_FSOP_COPY; r.vol = svol; r.dvol = dvol;
    fs_path(r.path, spath ? spath : "/"); fs_path(r.dst, dname ? dname : "");
    return fs_op(&r);
}

/* ---- M-064: audio out ------------------------------------------------
 * frames are STEREO pairs; the codec is fixed at 16-bit 44.1 kHz, so the
 * caller only says how many.  Returns frames consumed (>0) or <0 when no
 * codec exists (-ENODEV = 19).
 */
static inline int audio_play(const void* pcm, int frames){
    return (int)sys3(NEX_SYS_AUDIO_PLAY, (i64)pcm, (i64)frames, 0);
}

/* ---- M-063: system drag and drop ------------------------------------
 * The payload only ever needs three calls:
 *   drag_begin() on the press  -- arm the gesture at the press point
 *   drag_data()  on NEX_EV_DROP -- what was dragged, and where it landed
 *   drag_cancel() when the app decides to abort (ESC is handled by the
 *                 kernel, which also sends NEX_EV_DRAG_END)
 * Everything the old per-app drag did -- ghost, 6 px threshold, tracking
 * the pointer outside the window, ending on release, hit-testing the target
 * window -- now happens in the kernel, once, for every package. */
static inline int drag_begin(int win, int vol, int flags,
                            const char* path, int px, int py){
    NexDragReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_DRAGOP_BEGIN; r.win = win; r.vol = vol; r.flags = flags;
    r.x = px; r.y = py; fs_path(r.path, path);
    return (int)sys3(NEX_SYS_DRAG_OP, (i64)&r, 0, 0);
}
static inline int drag_cancel(void){
    NexDragReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_DRAGOP_CANCEL;
    return (int)sys3(NEX_SYS_DRAG_OP, (i64)&r, 0, 0);
}
/* Fills *out with the dropped payload; x/y come back as SCREEN coordinates
 * (the NexEv already carries the target-local ones).  -> 1 when a drop was
 * waiting, 0 when the mailbox is empty. */
static inline int drag_data(NexDragReq* out){
    fs_zero(out, (int)sizeof(*out));
    out->op = NEX_DRAGOP_DATA;
    return (int)sys3(NEX_SYS_DRAG_OP, (i64)out, 0, 0);
}
static inline int drag_state(void){
    NexDragReq r; fs_zero(&r, (int)sizeof(r));
    r.op = NEX_DRAGOP_STATE;
    return (int)sys3(NEX_SYS_DRAG_OP, (i64)&r, 0, 0);
}

#endif /* NEXGFX_H */

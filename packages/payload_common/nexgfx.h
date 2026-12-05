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
#define NEX_SYS_STAT          0x180 /* a0=NexSysStat*                     */

/* capability bits (mirror of abi_v1.h) */
#define NEX_CAP_SHELL         0x00010000u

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

/* ---------------- 5x7 font (column encoded, bit0 = top row) --------- */
typedef struct { char ch; unsigned char col[5]; } Gx;

static const Gx G_FONT[] = {
    {' ',{0x00,0x00,0x00,0x00,0x00}},
    {'0',{0x3E,0x51,0x49,0x45,0x3E}}, {'1',{0x00,0x42,0x7F,0x40,0x00}},
    {'2',{0x42,0x61,0x51,0x49,0x46}}, {'3',{0x21,0x41,0x45,0x4B,0x31}},
    {'4',{0x18,0x14,0x12,0x7F,0x10}}, {'5',{0x27,0x45,0x45,0x45,0x39}},
    {'6',{0x3C,0x4A,0x49,0x49,0x30}}, {'7',{0x22,0x41,0x49,0x49,0x36}},
    {'8',{0x3E,0x41,0x49,0x49,0x3E}}, {'9',{0x3E,0x49,0x49,0x4A,0x32}},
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

#endif /* NEXGFX_H */

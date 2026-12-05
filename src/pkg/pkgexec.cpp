// =====================================================================
//  pkgexec.cpp -- package execution layer (P1a)
// ---------------------------------------------------------------------
//  See pkgexec.h for the contract.  Design rules honoured here:
//
//  * NO duplication of Stage 22 assets: the int 0x80 gate, Sys64Regs,
//    core syscall numbers (1/4/20), the probe path (cmd_probe64) and
//    the per-process spaces stay in user64.cpp/entry64.asm.  This file
//    only adds the PACKAGE layer on top (channel M-014..M-019).
//  * Freestanding: no libc.  Tiny local string helpers, serial via the
//    kernel's serial_puts.
//  * Every user-pointer is range-checked against the 2 MiB user window
//    before dereference (the page-walk equivalent of user_range_mapped
//    is pending its export by Stage 22, see M-020; until then the
//    synchronous model guarantees only ONE package CR3 is current and
//    the buffer length is capped at one page, mirroring SYS_WRITE).
//  * The registry is data, not code: packages.man is GENERATED from
//    packages/*/manifest.json, so the manifest tree stays the single
//    source of truth (docs/PACKAGE_REFACTOR_PLAN.md section 3).
// =====================================================================
#include "pkgexec.h"
#include "nexos/abi_v1.h"
#include "ttf_render.h"   // open-source engine (stb_truetype) for title-bar text

extern "C" void serial_puts(const char* s);
extern "C" void serial_puts_dec(int v);
extern "C" int  kern_fs_read(const char* name, unsigned char* buf, int bufsize);
extern "C" long user64_run_blob(const char* name);  // Stage 22 probe path, with rc
extern "C" void* bigbuf_alloc(uint32_t size);    // PMM-backed large buffers
extern "C" void  bigbuf_free(void* ptr);
extern "C" void  bigbuf_stats(uint32_t* spans, uint32_t* pages);

// ---------------------------------------------------------------------
//  Local helpers (no libc in the kernel)
// ---------------------------------------------------------------------
namespace {

inline unsigned long px_strlen(const char* s){ unsigned long n = 0; while (s[n]) n++; return n; }
inline void   px_copy(char* d, const char* s, unsigned long cap){
    unsigned long i = 0;
    for (; i + 1 < cap && s[i]; i++) d[i] = s[i];
    d[i] = 0;
}
inline int px_eq(const char* a, const char* b){
    while (*a && *a == *b){ a++; b++; }
    return *a == *b;
}

void px_puts(const char* s){ serial_puts(s); }
void px_putdec(unsigned long v){ serial_puts_dec(v); }

// Capability NAME -> NEX_CAP_* bit (single table; manifest lists names).
struct CapName { const char* name; uint32_t bit; };
const CapName g_caps[] = {
    { "GUI_WINDOW",   NEX_CAP_GUI_WINDOW },
    { "FS_READ",      NEX_CAP_FS_READ },
    { "FS_WRITE",     NEX_CAP_FS_WRITE },
    { "FS_LIST",      NEX_CAP_FS_LIST },
    { "FS_MKDIR",     NEX_CAP_FS_MKDIR },
    { "FS_REMOVE",    NEX_CAP_FS_REMOVE },
    { "NET_HTTP",     NEX_CAP_NET_HTTP },
    { "NET_TCP",      NEX_CAP_NET_TCP },
    { "NET_UDP",      NEX_CAP_NET_UDP },
    { "AUDIO_PLAY",   NEX_CAP_AUDIO_PLAY },
    { "IPC_SHM",      NEX_CAP_IPC_SHM },
    { "PKG_LIST",     NEX_CAP_PKG_LIST },
    { "PKG_LAUNCH",   NEX_CAP_PKG_LAUNCH },
    { "PKG_INSTALL",  NEX_CAP_PKG_INSTALL },
    { "PKG_REMOVE",   NEX_CAP_PKG_REMOVE },
    { "EV_INPUT",     NEX_CAP_EV_INPUT },
};

uint32_t caps_from_names(const char* csv){
    uint32_t bits = 0;
    const char* p = csv;
    while (*p){
        char tok[32]; unsigned long n = 0;
        while (*p && *p != ',' && n + 1 < sizeof(tok)) tok[n++] = *p++;
        tok[n] = 0;
        for (const CapName& c : g_caps)
            if (px_eq(tok, c.name)) bits |= c.bit;
        if (*p == ',') p++;
    }
    return bits;
}

uint32_t runtime_bits(const char* r){
    if (px_eq(r, "managed")) return NEX_RUNTIME_MANAGED;
    if (px_eq(r, "native"))  return NEX_RUNTIME_NATIVE;
    if (px_eq(r, "service")) return NEX_RUNTIME_SERVICE;
    return 0;
}

// ---------------------------------------------------------------------
//  Registry (parsed from sfs_files/packages.man at boot)
// ---------------------------------------------------------------------
struct PkgRow {
    char     id[PKGEXEC_ID_MAX];
    char     name[PKGEXEC_NAME_MAX];
    char     entry[PKGEXEC_ENTRY_MAX];
    uint32_t caps;
    uint32_t runtime;
};
PkgRow  g_reg[PKGEXEC_MAX_PACKAGES];
int     g_reg_n     = 0;
int     g_reg_ready = 0;
PkgRow* g_current   = nullptr;   // synchronous model: at most one package runs

const uint64_t USER_BASE64  = 0x8000000000ull;
const uint64_t USER_LIMIT64 = 0x8000200000ull;

} // anonymous namespace

// =====================================================================
//  winsrv -- package window service (P2: real compositor)
// ---------------------------------------------------------------------
//  P1b composited bare content rectangles.  P2 makes each window a FRAME
//  the kernel draws: a 1px border, a 20px title bar with the title text
//  and a close button, and a focus highlight.  The frame is drawn by the
//  compositor, not by the package, so every window looks like a window
//  regardless of what its payload paints -- and the close button works
//  for windows whose payload has already exited.
//
//  Screen geometry (content rect (x,y,w,h) is the package's surface):
//      frame_x0 = x-1,  frame_y0 = y-21, frame_x1 = x+w+1, frame_y1 = y+h+1
//  The close button is a 14x14 red square in the title bar, 3px in from
//  the frame's right edge.  Array index == z-order (last = topmost);
//  clicking a window raises it to the top.
// =====================================================================
namespace {

const int WINSRV_TB = 20;   // title bar height
const int WINSRV_BW = 1;    // border thickness

// Frame colors.  Focused vs unfocused must differ in a way a pixel test
// can see, not just a human.
const uint32_t COL_TITLE_FOCUS = 0x1E5FA8;
const uint32_t COL_TITLE_BLUR  = 0x34343E;
const uint32_t COL_BORDER_FOCUS= 0x4C9BE8;
const uint32_t COL_BORDER_BLUR = 0x1A1A20;
const uint32_t COL_CLOSE_BG    = 0xB03028;
const uint32_t COL_CLOSE_X     = 0xF4F4F4;
const uint32_t COL_TITLE_TEXT  = 0xEEEEEE;
const uint32_t COL_TITLE_DIM   = 0x9A9AA4;

// --- tiny 5x7 font (kernel-side title bar text) ----------------------
// Column-encoded (5 columns x 7 rows, bit 0 = top).  Lowercase maps to
// uppercase: titles are labels, not prose.  Glyphs not in the table
// render as a box, which is a visible bug rather than a silent blank.
struct Glyph5x7 { char ch; uint8_t col[5]; };
const Glyph5x7 G_FONT[] = {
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
    {'(',{0x08,0x04,0x02,0x04,0x08}}, {')',{0x08,0x02,0x04,0x08,0x02}},
};
const int G_FONT_N = (int)(sizeof(G_FONT) / sizeof(G_FONT[0]));

const uint8_t* g_lookup(char c){
    char u = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    for (int i = 0; i < G_FONT_N; i++)
        if (G_FONT[i].ch == u) return G_FONT[i].col;
    return 0;
}

// NULL-glyph fallback = space (index 0).  The first version fell back to
// '?', which is not in the table either -- a second NULL, dereferenced.
inline const uint8_t* g_fallback(void){ return G_FONT[0].col; }

// Clipped pixel put for the frame painter (screen space).
inline void fr_px(uint32_t* bb, int fbw, int fbh, int x, int y, uint32_t c){
    if (x < 0 || y < 0 || x >= fbw || y >= fbh) return;
    bb[(uint64_t)y * fbw + x] = c;
}

// Draw one 5x7 glyph scaled 2x (10x14 on screen -- readable in the 20px
// title bar), clipped to the framebuffer.
void fr_glyph(uint32_t* bb, int fbw, int fbh, int x, int y, char c, uint32_t col){
    const uint8_t* g = g_lookup(c);
    if (!g) g = g_fallback();
    for (int cx = 0; cx < 5; cx++){
        uint8_t bits = g[cx];
        for (int cy = 0; cy < 7; cy++){
            if (bits & (1u << cy)){
                for (int sy = 0; sy < 2; sy++)
                    for (int sx = 0; sx < 2; sx++)
                        fr_px(bb, fbw, fbh, x + cx*2 + sx, y + cy*2 + sy, col);
            }
        }
    }
}

void fr_text(uint32_t* bb, int fbw, int fbh, int x, int y,
             const char* s, uint32_t col){
    if (!s || !s[0]) return;
    // Primary: the open-source TTF engine (ttf_render.c, stb_truetype --
    // the same engine the legacy desktop draws its UTF-8 UI with).  The
    // bitmap 5x7 below stays as the fallback for boots where the TTF
    // init failed (no font file in SFS), so the title bar is never blank.
    if (ttf_render_ready()){
        TtfSurface srf;
        srf.pixels = bb;
        srf.w = fbw;
        srf.h = fbh;
        ttf_render_set_surface(&srf);
        // 14px YaHei strokes blend at ~0.65 coverage on this rasterizer,
        // which leaves the title washed out over the blue bar.  A dark
        // drop shadow plus two color passes bring the core near full
        // opacity (1-(1-a)^2) and keep the glyphs legible at this size.
        render_text_ttf(s, x + 1, y + 4, 14, 0x101418);
        render_text_ttf(s, x, y + 3, 14, col);
        render_text_ttf(s, x, y + 3, 14, col);
        return;
    }
    for (int i = 0; s[i] && i < 48; i++){
        fr_glyph(bb, fbw, fbh, x, y, s[i], col);
        x += 12;                            // 2x scale + 2px tracking
    }
}

} // anonymous namespace

namespace {

struct WinsrvWin {
    int       handle;             // STABLE 1-based id; never reused
    uint32_t* px;                 // surface (backbuffer pixel format)
    int       w, h, pitch;
    int       x, y;               // position on screen (cascade placement)
    int       visible;
    int       dirty;              // surface changed since the last blit
                                  // (informational: the composite is
                                  // unconditional, see winsrv_composite)
    char      title[WINSRV_TITLE_MAX];
    char      owner[PKGEXEC_ID_MAX];
    // User-resident backing store (SURFACE_ATTACH).  NULL until the
    // package attaches one; COMMIT copies a rect out of it.  Deliberately
    // NOT a shared-memory object: the buffer stays in the caller's own
    // address space and every copy revalidates the pointer range, so a
    // package cannot hand the kernel a buffer it does not own.
    uint32_t* att;
    int       att_w, att_h;
    // event ring (filled by the desktop's input hooks, drained by
    // the package's NEX_SYS_EV_POLL)
    NexEv     evq[WINSRV_EVQ];
    int       ev_head, ev_tail;   // tail=write, head=read
};

WinsrvWin g_win[WINSRV_MAX_WINDOWS];
int       g_win_n   = 0;        // windows are compacted; index = z-order
int       g_focus   = -1;       // index into g_win, or -1
int       g_next_handle = 1;    // handles are ids, not slots

// Handles must survive compaction.  w_destroy() shifts the record array
// down, so a handle that was "index + 1" silently starts naming a
// DIFFERENT window the moment any window below it closes -- a package
// would then paint into someone else's surface.  Look the record up by
// its id instead.
WinsrvWin* w_by_handle(int h){
    if (h <= 0) return 0;
    for (int i = 0; i < g_win_n; i++)
        if (g_win[i].handle == h) return &g_win[i];
    return 0;
}

void w_ev_push(WinsrvWin& w, uint32_t type, int a, int b, int c){
    int next = (w.ev_tail + 1) % WINSRV_EVQ;
    if (next == w.ev_head) return;            // queue full: drop oldest-less
    NexEv& e = w.evq[w.ev_tail];
    // e.win carries the handle, not 0: a package may own more than one
    // window, and an event it cannot attribute is an event it must guess
    // about.
    e.type = type;
    e.win  = w.handle;
    e.a = a; e.b = b; e.c = c;
    e.seq++; e.pad = 0; e.ts_ms = 0;
    w.ev_tail = next;
}

void w_destroy(int idx){
    if (idx < 0 || idx >= g_win_n) return;
    if (g_win[idx].px) bigbuf_free(g_win[idx].px);
    g_win[idx].px  = 0;
    g_win[idx].att = 0;              // borrowed user memory: never freed here
    for (int i = idx; i + 1 < g_win_n; i++) g_win[i] = g_win[i + 1];
    g_win_n--;
    if (g_focus == idx) g_focus = g_win_n ? g_win_n - 1 : -1;
    else if (g_focus > idx) g_focus--;
}

void w_close_owned(const char* owner){
    for (int i = g_win_n - 1; i >= 0; i--)
        if (px_eq(g_win[i].owner, owner)) w_destroy(i);
}

// Clip-rect copy of a user-supplied pixel chunk into the surface.
// The chunk travels as a packed 12-bit field per component:
//     packed = x | (y<<12) | (w<<24) | (h<<36)
// (12 bits each: enough for any window on a 4096x4096 screen).
int w_blit(WinsrvWin& w, uint64_t src_user, uint64_t packed){
    if (!(g_current->caps & NEX_CAP_GUI_WINDOW)) return -(int64_t)NEX_EPERM;
    int x = (int)(packed & 0xFFF);
    int y = (int)((packed >> 12) & 0xFFF);
    int bw = (int)((packed >> 24) & 0xFFF);
    int bh = (int)((packed >> 36) & 0xFFF);
    if (bw <= 0 || bh <= 0) return -(int64_t)NEX_EINVAL;
    // clip to the surface
    if (x < 0 || y < 0 || x + bw > w.w || y + bh > w.h)
        return -(int64_t)NEX_EINVAL;
    uint64_t len = (uint64_t)bw * (uint64_t)bh * 4u;
    if (len > (1u << 20)) return -(int64_t)NEX_ERANGE;   // 1 MiB per call
    if (src_user < USER_BASE64 || src_user + len > USER_LIMIT64){
        px_puts("[K64-WINSRV] blit: bad user pointer refused\n");
        return -(int64_t)NEX_EFAULT;
    }
    const uint32_t* s = (const uint32_t*)(uintptr_t)src_user;
    for (int r = 0; r < bh; r++)
        for (int c = 0; c < bw; c++)
            w.px[(uint64_t)(y + r) * w.pitch + (x + c)] = s[(uint64_t)r * bw + c];
    w.dirty = 1;
    return 0;
}

// Copy a rect out of the ATTACHed backing store.  Unlike w_blit the source
// is a buffer the kernel already validated at attach time, and the rect
// only selects where it lands -- so a package can keep its own frame
// buffer and flush dirty regions without handing over a pointer per call.
int w_commit(WinsrvWin& w, uint64_t packed){
    int x  = (int)(packed & 0xFFF);
    int y  = (int)((packed >> 12) & 0xFFF);
    int bw = (int)((packed >> 24) & 0xFFF);
    int bh = (int)((packed >> 36) & 0xFFF);
    if (bw <= 0 || bh <= 0) return -(int64_t)NEX_EINVAL;
    if (!w.att) return -(int64_t)NEX_EINVAL;          // nothing attached
    if (x < 0 || y < 0 || x + bw > w.w || y + bh > w.h)
        return -(int64_t)NEX_EINVAL;
    // The attached buffer is a WINDOW-SIZED frame: the committed rect
    // names the SAME region in both source and destination.  The first
    // version always read from the buffer's top rows, so a band-by-band
    // flush repeated row 0 seven times (visible in the About window's
    // screenshot) instead of flushing each band.
    if (y + bh > w.att_h || x + bw > w.att_w) return -(int64_t)NEX_EINVAL;
    for (int r = 0; r < bh; r++)
        for (int c = 0; c < bw; c++)
            w.px[(uint64_t)(y + r) * w.pitch + (x + c)] =
                w.att[(uint64_t)(y + r) * w.att_w + (x + c)];
    w.dirty = 1;
    return 0;
}

// Validate the handle, then blit.  Split so the syscall layer stays thin.
int w_blit_at(int handle, uint64_t packed, uint64_t src_user){
    WinsrvWin* wp = w_by_handle((int)handle);
    if (!wp) return -(int64_t)NEX_ESTALE;
    if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
    return w_blit(*wp, src_user, packed);
}

// Attach a user-resident backing store.  The range is checked once, here;
// COMMIT re-checks geometry but not the pointer, so the buffer must stay
// mapped for the window's lifetime (a package that exits leaves its
// window behind with a dangling att pointer -- see the note on P2).
int w_attach(int handle, uint64_t user_buf, uint64_t packed_wh){
    WinsrvWin* wp = w_by_handle((int)handle);
    if (!wp) return -(int64_t)NEX_ESTALE;
    if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
    if (!(g_current->caps & NEX_CAP_GUI_WINDOW)) return -(int64_t)NEX_EPERM;
    int bw = (int)(packed_wh & 0xFFFF);
    int bh = (int)((packed_wh >> 16) & 0xFFFF);
    if (bw <= 0 || bh <= 0 || bw > 4096 || bh > 4096)
        return -(int64_t)NEX_EINVAL;
    uint64_t len = (uint64_t)bw * (uint64_t)bh * 4u;
    if (len > (1u << 20)) return -(int64_t)NEX_ERANGE;
    if (user_buf < USER_BASE64 || user_buf + len > USER_LIMIT64){
        px_puts("[K64-WINSRV] attach: bad user pointer refused\n");
        return -(int64_t)NEX_EFAULT;
    }
    wp->att = (uint32_t*)(uintptr_t)user_buf;
    wp->att_w = bw; wp->att_h = bh;
    return 0;
}

} // anonymous namespace

// Frame rect (screen space) of a window: content plus border and title bar.
inline int fr_x0(const WinsrvWin& w){ return w.x - WINSRV_BW; }
inline int fr_y0(const WinsrvWin& w){ return w.y - WINSRV_TB - WINSRV_BW; }
inline int fr_x1(const WinsrvWin& w){ return w.x + w.w + WINSRV_BW; }
inline int fr_y1(const WinsrvWin& w){ return w.y + w.h + WINSRV_BW; }

// Close button: 14x14, flush against the frame's top-right corner.
inline int cb_x0(const WinsrvWin& w){ return fr_x1(w) - 16; }
inline int cb_y0(const WinsrvWin& w){ return fr_y0(w) + 3; }

inline int in_rect(int x, int y, int x0, int y0, int x1, int y1){
    return x >= x0 && x < x1 && y >= y0 && y < y1;
}

// Raise a window to the top of the z-order.  Index IS z-order, so raising
// is a record move, not a repaint: the record shifts down one past the
// windows it jumps over, and every index in between moves up one.
void w_raise(int idx){
    if (idx < 0 || idx >= g_win_n) return;
    if (idx == g_win_n - 1) return;         // already topmost
    WinsrvWin tmp = g_win[idx];
    for (int i = idx; i + 1 < g_win_n; i++) g_win[i] = g_win[i + 1];
    g_win[g_win_n - 1] = tmp;
    // the record's index changed; the caller must re-derive it
}

// Close every window a package owns and report how many went away.  Used by
// `pkgs close <id>`; the package-side path is WIN_DESTROY.  Without this the
// only way to get rid of a window was to run the same package again, because
// there is no scheduler to reap it.
extern "C" int winsrv_close_owned(const char* id){
    if (!id || !id[0]) return 0;
    int n = 0;
    for (int i = g_win_n - 1; i >= 0; i--)
        if (px_eq(g_win[i].owner, id)){ w_destroy(i); n++; }
    px_puts("[K64-WINSRV] close ");
    px_puts(id);
    px_puts(" -> ");
    px_putdec((unsigned long)n);
    px_puts(" window(s)\n");
    return n;
}

extern "C" int winsrv_window_count(void){ return g_win_n; }

extern "C" int winsrv_composite(uint32_t* backbuffer, int fbw, int fbh,
                                WinsrvRect* out){
    int painted = 0;
    int ux0 = 0, uy0 = 0, ux1 = 0, uy1 = 0;
    for (int i = 0; i < g_win_n; i++){
        WinsrvWin& w = g_win[i];
        // Composite every frame, not only when the package blitted: the
        // legacy desktop repaints whole frames (see `dfull` in [PERF]),
        // which erases everything painted here.  A dirty flag cleared after
        // the first composite leaves the window blank from frame two on --
        // which is exactly how P1b first showed up (window created, handle
        // returned, package painted, screen clean).  One row copy of a
        // 420x280 surface is cheap next to the full-screen repaint that
        // just wiped it.
        if (!w.visible || !w.px) continue;
        int focused = (i == g_focus);
        // ---- frame: border + title bar (drawn by the kernel, P2) -------
        int fx0 = fr_x0(w), fy0 = fr_y0(w);
        int fx1 = fr_x1(w), fy1 = fr_y1(w);
        uint32_t tb  = focused ? COL_TITLE_FOCUS : COL_TITLE_BLUR;
        uint32_t bor = focused ? COL_BORDER_FOCUS : COL_BORDER_BLUR;
        for (int y = fy0; y < fy1; y++)
            for (int x = fx0; x < fx1; x++)
                fr_px(backbuffer, fbw, fbh, x, y,
                      (y < w.y) ? tb : bor);
        // title text (2x 5x7), vertical center in the 20px bar
        fr_text(backbuffer, fbw, fbh, fx0 + 6, fy0 + 3, w.title,
                focused ? COL_TITLE_TEXT : COL_TITLE_DIM);
        // close button: red square with a white X
        for (int y = 0; y < 14; y++)
            for (int x = 0; x < 14; x++)
                fr_px(backbuffer, fbw, fbh, cb_x0(w) + x, cb_y0(w) + y,
                      COL_CLOSE_BG);
        for (int k = 0; k < 10; k++){
            fr_px(backbuffer, fbw, fbh, cb_x0(w) + 2 + k, cb_y0(w) + 2 + k, COL_CLOSE_X);
            fr_px(backbuffer, fbw, fbh, cb_x0(w) + 2 + k, cb_y0(w) + 11 - k, COL_CLOSE_X);
        }
        // ---- content clip ----------------------------------------------
        int x0 = w.x < 0 ? 0 : w.x;
        int y0 = w.y < 0 ? 0 : w.y;
        int x1 = w.x + w.w > fbw ? fbw : w.x + w.w;
        int y1 = w.y + w.h > fbh ? fbh : w.y + w.h;
        if (x1 <= x0 || y1 <= y0) continue;
        for (int r = y0; r < y1; r++){
            uint32_t* d = backbuffer + (uint64_t)r * fbw + x0;
            const uint32_t* s = w.px + (uint64_t)(r - w.y) * w.pitch + (x0 - w.x);
            for (int c = 0; c < x1 - x0; c++) d[c] = s[c];
        }
        if (!painted){ ux0 = fx0; uy0 = fy0; ux1 = fx1; uy1 = fy1; }
        else {
            if (fx0 < ux0) ux0 = fx0;
            if (fy0 < uy0) uy0 = fy0;
            if (fx1 > ux1) ux1 = fx1;
            if (fy1 > uy1) uy1 = fy1;
        }
        painted++;
    }
    if (painted && out){
        out->x = ux0; out->y = uy0;
        out->w = ux1 - ux0; out->h = uy1 - uy0;
    }
    return painted;
}

// Frame hit-test: the title bar and border belong to the window too -- a
// click on a title bar used to fall through to the desktop underneath and
// drag legacy windows around behind a package window's chrome.
extern "C" int winsrv_hit(int x, int y){
    for (int i = g_win_n - 1; i >= 0; i--){    // topmost first (newest)
        WinsrvWin& w = g_win[i];
        if (!w.visible) continue;
        if (in_rect(x, y, fr_x0(w), fr_y0(w), fr_x1(w), fr_y1(w))) return i;
    }
    return -1;
}

extern "C" void winsrv_mouse(int x, int y, int down){
    int idx = winsrv_hit(x, y);
    if (idx < 0) return;
    WinsrvWin& w = g_win[idx];
    if (down){
        // close button: highest priority inside the frame; works even
        // after the payload exited (a window outlives its package)
        if (in_rect(x, y, cb_x0(w), cb_y0(w), cb_x0(w) + 14, cb_y0(w) + 14)){
            px_puts("[K64-WINSRV] close-button: win ");
            px_putdec((unsigned long)w.handle);
            px_puts(" (");
            px_puts(w.title);
            px_puts(")\n");
            w_destroy(idx);
            return;
        }
        w_raise(idx);
        idx = g_win_n - 1;                    // record moved to the top
        g_focus = idx;
        // title bar (non-button): focus + raise only, no event
        if (y < g_win[idx].y) return;
        WinsrvWin& w2 = g_win[idx];
        w_ev_push(w2, NEX_EV_MOUSE_DOWN, x - w2.x, y - w2.y, 0);
    } else {
        if (g_focus < 0 || g_focus >= g_win_n) return;
        WinsrvWin& w2 = g_win[g_focus];
        if (!in_rect(x, y, w2.x, w2.y, w2.x + w2.w, w2.y + w2.h)) return;
        w_ev_push(w2, NEX_EV_MOUSE_UP, x - w2.x, y - w2.y, 0);
    }
}

extern "C" int winsrv_key(char ch){
    if (g_focus < 0 || g_focus >= g_win_n) return 0;
    w_ev_push(g_win[g_focus], NEX_EV_KEY_DOWN, (unsigned char)ch, 0, 0);
    return 1;
}

extern "C" int winsrv_focused(void){ return g_focus; }

// ---------------------------------------------------------------------
//  Boot-time registry load
// ---------------------------------------------------------------------
extern "C" void pkgexec_init(void){
    if (g_reg_ready) return;
    g_reg_ready = 1;

    static unsigned char buf[4096];
    int n = kern_fs_read("packages.man", buf, (int)sizeof(buf) - 1);
    if (n <= 0){
        px_puts("[K64-PKEXEC] registry: packages.man not found in SFS"
                " (package layer idle)\n");
        return;
    }
    buf[n] = 0;

    char line[256];
    int  li = 0;
    for (int i = 0; i <= n && g_reg_n < PKGEXEC_MAX_PACKAGES; i++){
        char c = (i < n) ? (char)buf[i] : '\n';
        if (c == '\n' || c == '\r'){
            line[li] = 0;
            li = 0;
            if (!line[0] || line[0] == '#') continue;
            // id | runtime | entry | caps | name
            char f[5][80] = {{0}};
            int fi = 0, fj = 0;
            for (char* p = line; *p && fi < 5; p++){
                if (*p == '|'){
                    if (fi < 4){ f[fi][fj] = 0; fi++; fj = 0; }
                    else break;               //失控保护: 5 fields max
                }
                else if (fj < 79) f[fi][fj++] = *p;
            }
            f[fi][fj] = 0;
            if (fi < 4 || !f[0][0]) continue;
            PkgRow& r = g_reg[g_reg_n];
            px_copy(r.id,     f[0], sizeof(r.id));
            px_copy(r.entry,  f[2], sizeof(r.entry));
            px_copy(r.name,   f[4][0] ? f[4] : f[0], sizeof(r.name));
            r.caps    = caps_from_names(f[3]);
            r.runtime = runtime_bits(f[1]);
            g_reg_n++;
        } else if (li < (int)sizeof(line) - 1){
            line[li++] = c;
        }
    }

    px_puts("[K64-PKEXEC] registry: ");
    px_putdec((unsigned long)g_reg_n);
    px_puts(" package(s):");
    for (int i = 0; i < g_reg_n; i++){
        px_puts(" ");
        px_puts(g_reg[i].id);
    }
    px_puts("\n");
}

int pkgexec_count(void){ return g_reg_n; }

int pkgexec_list(PkgExecInfo* out, int max){
    if (!out || max <= 0) return 0;
    int k = 0;
    for (int i = 0; i < g_reg_n && k < max; i++){
        PkgExecInfo& o = out[k];
        px_copy(o.id,    g_reg[i].id,    sizeof(o.id));
        px_copy(o.name,  g_reg[i].name,  sizeof(o.name));
        px_copy(o.entry, g_reg[i].entry, sizeof(o.entry));
        o.caps    = g_reg[i].caps;
        o.runtime = g_reg[i].runtime;
        o.boot    = 0;   // boot flag lands with the boot-set wiring (P2)
        k++;
    }
    return k;
}

int pkgexec_find(const char* id, PkgExecInfo* out){
    for (int i = 0; i < g_reg_n; i++){
        if (px_eq(id, g_reg[i].id)){
            if (out){
                px_copy(out->id,    g_reg[i].id,    sizeof(out->id));
                px_copy(out->name,  g_reg[i].name,  sizeof(out->name));
                px_copy(out->entry, g_reg[i].entry, sizeof(out->entry));
                out->caps    = g_reg[i].caps;
                out->runtime = g_reg[i].runtime;
                out->boot    = 0;
            }
            return 0;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------
//  Synchronous run (no scheduler yet - shell command path only)
// ---------------------------------------------------------------------
extern "C" long pkgexec_run(const char* id){
    if (!id || !id[0]) return -(long)NEX_EINVAL;
    PkgRow* p = nullptr;
    for (int i = 0; i < g_reg_n; i++)
        if (px_eq(id, g_reg[i].id)){ p = &g_reg[i]; break; }
    if (!p) return -(long)NEX_ENOENT;

    if (p->runtime != NEX_RUNTIME_NATIVE){
        px_puts("[K64-PKEXEC] ");
        px_puts(p->id);
        px_puts(" runtime not executable in P1a"
                " (managed/service land with the CLR bridge)\n");
        return -(long)NEX_ENOSYS;
    }

    px_puts("[K64-PKEXEC] run ");
    px_puts(p->id);
    px_puts(" entry=");
    px_puts(p->entry);
    px_puts(" caps=0x");
    // tiny hex printer (avoids pulling in the kernel's hex helpers)
    char hx[9];
    for (int i = 0; i < 8; i++){
        unsigned nib = (unsigned)((p->caps >> ((7 - i) * 4)) & 0xF);
        hx[i] = (char)(nib < 10 ? '0' + nib : 'A' + nib - 10);
    }
    hx[8] = 0;
    px_puts(hx);
    px_puts("\n");

    // Interim: reuse the Stage 22 probe path verbatim (gate, mapping,
    // unwind).  user64_run_blob() hands back the payload's exit code, so
    // `pkgs run` reports what the program actually returned instead of a
    // placeholder -- the payload's serial markers stay the pixel-level
    // assertion surface, but rc is now a number a test can compare.
    w_close_owned(p->id);                 // fresh window session per run
    g_current = p;
    long rc = user64_run_blob(p->entry);
    g_current = nullptr;
    // The shell prints its own "payload finished (rc=..)" line, but that goes
    // to the VGA term; a test driving the shell over the monitor never sees
    // it.  Mirror the one number that matters onto COM1 so `pkgs run` is
    // assertable from either input channel.
    px_puts("[K64-PKEXEC] run ");
    px_puts(p->id);
    px_puts(" rc=");
    px_putdec((unsigned long)rc);
    px_puts("\n");
    return rc;
}

// ---------------------------------------------------------------------
//  0x0100 package syscall segment (called from sys64_dispatch)
// ---------------------------------------------------------------------
extern "C" int64_t pkg_syscall(uint64_t nr, uint64_t a0, uint64_t a1,
                               uint64_t a2){
    // No package context -> the request cannot be attributed to a
    // manifest, so nothing in this segment may run.
    if (!g_current) return -(int64_t)NEX_EPERM;

    switch (nr){

    case NEX_SYS_PKG_LIST: {                  // 0x0170
        // a0 = user array of NexPkgInfo, a1 = max entries.
        if (!(g_current->caps & NEX_CAP_PKG_LIST)) return -(int64_t)NEX_EPERM;
        int max = (int)a1;
        if (max <= 0) return 0;
        if (max > 8) max = 8;                 //失控保护: one page of structs
        uint64_t lo = a0;
        uint64_t span = (uint64_t)max * sizeof(NexPkgInfo);
        if (lo < USER_BASE64 || span > 4096 || lo + span > USER_LIMIT64){
            px_puts("[K64-PKEXEC] pkg_list: bad user pointer refused\n");
            return -(int64_t)NEX_EFAULT;
        }
        NexPkgInfo* out = (NexPkgInfo*)(uintptr_t)lo;   // safe: current CR3 maps it
        int k = 0;
        for (int i = 0; i < g_reg_n && k < max; i++){
            NexPkgInfo& o = out[k];
            px_copy(o.id,      g_reg[i].id,    sizeof(o.id));
            px_copy(o.name,    g_reg[i].name,  sizeof(o.name));
            px_copy(o.version, "0.0.0",        sizeof(o.version));
            o.caps    = g_reg[i].caps;
            o.runtime = g_reg[i].runtime;
            o.flags   = 0;
            o.pad     = 0;
            k++;
        }
        return k;
    }

    case NEX_SYS_PKG_LAUNCH:                  // 0x0171
        // Launching a package FROM a package needs a scheduler (a second
        // space must stay resident while the launcher keeps running).
        // Shell-side launch (`pkgs run`) exists now; ring-3 launch is P2.
        return -(int64_t)NEX_EAGAIN;

    // ---- windows / surfaces / events (winsrv, P1b) --------------------
    case NEX_SYS_WIN_CREATE: {                // 0x0120
        // a0 = title (user ptr), a1 = (h<<16)|w.  Capability: GUI_WINDOW.
        if (!(g_current->caps & NEX_CAP_GUI_WINDOW))
            return -(int64_t)NEX_EPERM;
        int w = (int)(a1 & 0xFFFF);
        int h = (int)((a1 >> 16) & 0xFFFF);
        if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
            return -(int64_t)NEX_EINVAL;
        uint64_t len = (uint64_t)w * (uint64_t)h * 4u;
        if (len > (1u << 20)) return -(int64_t)NEX_ERANGE;  // 1 MiB cap
        uint64_t tlo = a0;
        if (tlo < USER_BASE64 ||
            tlo + WINSRV_TITLE_MAX > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        if (g_win_n >= WINSRV_MAX_WINDOWS) return -(int64_t)NEX_EAGAIN;
        uint32_t* px = (uint32_t*)bigbuf_alloc((uint32_t)len);
        if (!px) return -(int64_t)NEX_ENOMEM;
        for (uint64_t i = 0; i < len / 4; i++) px[i] = 0x002A2A2Au;
        // cascade placement
        int slot = g_win_n++;
        WinsrvWin& nw = g_win[slot];
        nw.handle = g_next_handle++;
        nw.px = px; nw.w = w; nw.h = h; nw.pitch = w;
        nw.att = 0; nw.att_w = 0; nw.att_h = 0;
        nw.x = 80 + (slot % 5) * 24;
        nw.y = 60 + (slot % 5) * 24;
        // the frame extends WINSRV_TB+1 px above the content rect; a
        // title bar clipped off the top of the screen is an unreachable
        // close button
        if (nw.y < WINSRV_TB + 2) nw.y = WINSRV_TB + 2;
        if (nw.x < WINSRV_BW) nw.x = WINSRV_BW;
        nw.visible = 1; nw.dirty = 1;
        nw.ev_head = nw.ev_tail = 0;
        px_copy(nw.title, (const char*)(uintptr_t)tlo, sizeof(nw.title));
        px_copy(nw.owner, g_current->id, sizeof(nw.owner));
        g_focus = slot;
        px_puts("[K64-WINSRV] win_create ");
        px_puts(nw.title);
        px_puts(" ");
        px_putdec((unsigned long)w); px_puts("x"); px_putdec((unsigned long)h);
        px_puts(" at "); px_putdec((unsigned long)nw.x); px_puts(",");
        px_putdec((unsigned long)nw.y);
        px_puts(" -> handle "); px_putdec((unsigned long)nw.handle);
        px_puts("\n");
        return nw.handle;                     // stable 1-based id
    }

    case NEX_SYS_WIN_DESTROY: {               // 0x0121
        WinsrvWin* wp = w_by_handle((int)a0);
        if (!wp) return -(int64_t)NEX_ESTALE;
        if (!px_eq(wp->owner, g_current->id))
            return -(int64_t)NEX_EPERM;       // not your window
        w_destroy((int)(wp - g_win));
        return 0;
    }

    case NEX_SYS_SURFACE_BLIT:                // 0x0123
        // a0 = win handle, a1 = packed (x|y<<12|w<<24|h<<36), a2 = src pixels
        return w_blit_at((int)a0, a1, (uint64_t)a2);

    case NEX_SYS_SURFACE_ATTACH:              // 0x0124
        // a0 = win, a1 = user pixel buffer, a2 = packed (w | h<<16).
        // The buffer stays in the caller's space; COMMIT copies out of it.
        return w_attach((int)a0, a1, a2);

    case NEX_SYS_SURFACE_COMMIT:              // 0x0125
        // a0 = win, a1 = packed dest rect (x|y<<12|w<<24|h<<36).
        // Source is the attached buffer's top-left, w x h of the rect.
        {
            WinsrvWin* wp = w_by_handle((int)a0);
            if (!wp) return -(int64_t)NEX_ESTALE;
            if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
            return w_commit(*wp, a1);
        }

    case NEX_SYS_EV_POLL: {                   // 0x0130
        // a0 = user array of NexEv, a1 = max.  Non-blocking drain; events
        // are injected by the desktop's input hooks (device polling moves
        // into this handler once the kernel exposes a poll hook).
        if (!(g_current->caps & NEX_CAP_EV_INPUT)) return -(int64_t)NEX_EPERM;
        if (g_focus < 0 || g_focus >= g_win_n) return 0;
        // The focus ring is global but the event queue is per window: if the
        // focused window belongs to ANOTHER package, this caller must get
        // nothing.  Without this check any package could drain a peer's
        // mouse and keyboard stream just by polling while it held focus.
        if (!px_eq(g_win[g_focus].owner, g_current->id)) return 0;
        WinsrvWin& w = g_win[g_focus];
        int max = (int)a1;
        if (max <= 0) return 0;
        if (max > 8) max = 8;                 //失控保护: one page of events
        uint64_t span = (uint64_t)max * sizeof(NexEv);
        if (a0 < USER_BASE64 || a0 + span > USER_LIMIT64){
            px_puts("[K64-WINSRV] ev_poll: bad user pointer refused\n");
            return -(int64_t)NEX_EFAULT;
        }
        NexEv* out = (NexEv*)(uintptr_t)a0;   // safe: current CR3 maps it
        int k = 0;
        while (k < max && w.ev_head != w.ev_tail){
            out[k++] = w.evq[w.ev_head];
            w.ev_head = (w.ev_head + 1) % WINSRV_EVQ;
        }
        return k;
    }

    case NEX_SYS_WIN_SET_TITLE: {             // 0x0122
        // a0 = user ptr to the new title, a1 = handle (or 0 = focused own
        // window).  P2 draws the title bar in the kernel, so this is now
        // a real operation, not the cosmetic no-op it was in P1b.
        if (!(g_current->caps & NEX_CAP_GUI_WINDOW))
            return -(int64_t)NEX_EPERM;
        int handle = (int)a1;
        WinsrvWin* wp = handle > 0 ? w_by_handle(handle)
                                   : (g_focus >= 0 ? &g_win[g_focus] : 0);
        if (!wp) return -(int64_t)NEX_ESTALE;
        if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
        uint64_t tlo = a0;
        if (tlo < USER_BASE64 || tlo + WINSRV_TITLE_MAX > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        px_copy(wp->title, (const char*)(uintptr_t)tlo, sizeof(wp->title));
        return 0;
    }

    case NEX_SYS_WIN_FOCUS: {                 // 0x0126
        // a0 = handle.  Strictly own-window: focusing a peer's window
        // would not leak events (ev_poll is owner-checked), but it WOULD
        // let a package bury another package's window under its own --
        // focus and z-order are one mechanism here, so both stay
        // owner-only.  The user clicking is the cross-package path.
        int handle = (int)a0;
        WinsrvWin* wp = w_by_handle(handle);
        if (!wp) return -(int64_t)NEX_ESTALE;
        if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
        int idx = (int)(wp - g_win);
        w_raise(idx);
        g_focus = g_win_n - 1;
        px_puts("[K64-WINSRV] focus win ");
        px_putdec((unsigned long)handle);
        px_puts("\n");
        return 0;
    }

    case NEX_SYS_WIN_MOVE: {                  // 0x0127
        // a0 = handle, a1 = (y<<16)|x.  Own window only, clamped so the
        // frame stays reachable.
        int handle = (int)a0;
        WinsrvWin* wp = w_by_handle(handle);
        if (!wp) return -(int64_t)NEX_ESTALE;
        if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
        int nx = (int)(a1 & 0xFFFF);
        int ny = (int)((a1 >> 16) & 0xFFFF);
        if (nx < WINSRV_BW) nx = WINSRV_BW;
        if (ny < WINSRV_TB + 2) ny = WINSRV_TB + 2;
        wp->x = nx; wp->y = ny;
        px_puts("[K64-WINSRV] move win ");
        px_putdec((unsigned long)handle);
        px_puts(" to ");
        px_putdec((unsigned long)nx);
        px_puts(",");
        px_putdec((unsigned long)ny);
        px_puts("\n");
        return 0;
    }

    case NEX_SYS_STAT: {                      // 0x0180
        // a0 = user ptr to NexSysStat.  What THIS layer genuinely knows:
        // window and package counts, bigbuf spans/pages.  Deliberately
        // no fake "uptime" or "free memory" -- those need a timer and a
        // PMM free-list walk that nothing upstream consumes yet.
        if (a0 < USER_BASE64 || a0 + sizeof(NexSysStat) > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        NexSysStat* o = (NexSysStat*)(uintptr_t)a0;
        o->windows_live = g_win_n;
        o->focus_handle = (g_focus >= 0) ? g_win[g_focus].handle : 0;
        o->packages     = g_reg_n;
        bigbuf_stats(&o->buf_spans, &o->buf_pages);
        return 0;
    }

    default:
        return -(int64_t)NEX_ENOSYS;
    }
}

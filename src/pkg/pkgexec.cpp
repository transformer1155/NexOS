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

extern "C" void serial_puts(const char* s);
extern "C" void serial_puts_dec(int v);
extern "C" int  kern_fs_read(const char* name, unsigned char* buf, int bufsize);
extern "C" long user64_run_blob(const char* name);  // Stage 22 probe path, with rc
extern "C" void* bigbuf_alloc(uint32_t size);    // PMM-backed large buffers
extern "C" void  bigbuf_free(void* ptr);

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
//  winsrv -- package window service (P1b)
// ---------------------------------------------------------------------
//  Content-only windows: the title text is stored for the shell package
//  (P2 owns decorations).  Surfaces are kernel-side 0x00RRGGBB buffers
//  (same pixel format as the legacy backbuffer, so composite is a plain
//  row copy).  Until a scheduler exists a window outlives its package:
//  each pkgexec_run() closes the windows of a previous run of the same
//  package, so a re-run is a fresh session, and `pkgs close` will land
//  with the scheduler.
// =====================================================================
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
    if (bw > w.att_w || bh > w.att_h) return -(int64_t)NEX_EINVAL;
    for (int r = 0; r < bh; r++)
        for (int c = 0; c < bw; c++)
            w.px[(uint64_t)(y + r) * w.pitch + (x + c)] =
                w.att[(uint64_t)r * w.att_w + c];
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
        // clip against the framebuffer
        int x0 = w.x < 0 ? 0 : w.x;
        int y0 = w.y < 0 ? 0 : w.y;
        int x1 = w.x + w.w > fbw ? fbw : w.x + w.w;
        int y1 = w.y + w.h > fbh ? fbh : w.y + w.h;
        if (x1 <= x0 || y1 <= y0) continue;
        // row copy: surface -> backbuffer (same 0x00RRGGBB format)
        for (int r = y0; r < y1; r++){
            uint32_t* d = backbuffer + (uint64_t)r * fbw + x0;
            const uint32_t* s = w.px + (uint64_t)(r - w.y) * w.pitch + (x0 - w.x);
            for (int c = 0; c < x1 - x0; c++) d[c] = s[c];
        }
        if (!painted){ ux0 = x0; uy0 = y0; ux1 = x1; uy1 = y1; }
        else {
            if (x0 < ux0) ux0 = x0;
            if (y0 < uy0) uy0 = y0;
            if (x1 > ux1) ux1 = x1;
            if (y1 > uy1) uy1 = y1;
        }
        painted++;
    }
    if (painted && out){
        out->x = ux0; out->y = uy0;
        out->w = ux1 - ux0; out->h = uy1 - uy0;
    }
    return painted;
}

extern "C" int winsrv_hit(int x, int y){
    for (int i = g_win_n - 1; i >= 0; i--){    // topmost first (newest)
        WinsrvWin& w = g_win[i];
        if (!w.visible) continue;
        if (x >= w.x && x < w.x + w.w && y >= w.y && y < w.y + w.h) return i;
    }
    return -1;
}

extern "C" void winsrv_mouse(int x, int y, int down){
    int idx = winsrv_hit(x, y);
    if (idx < 0) return;
    WinsrvWin& w = g_win[idx];
    g_focus = idx;
    // screen coords -> window-local
    w_ev_push(w, down ? NEX_EV_MOUSE_DOWN : NEX_EV_MOUSE_UP,
              x - w.x, y - w.y, 0);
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

    case NEX_SYS_WIN_SET_TITLE:               // 0x0122
        if (!(g_current->caps & NEX_CAP_GUI_WINDOW))
            return -(int64_t)NEX_EPERM;
        return 0;                             // cosmetic only; lands with P2

    default:
        return -(int64_t)NEX_ENOSYS;
    }
}

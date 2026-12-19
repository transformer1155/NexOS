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
#include "sched_mlfq.h"
#include "sched_priority.h"
#include "smp64.h"          // Stage 5: per-CPU runqueue placement
#include "nexos/abi_v1.h"
#include "ttf_render.h"   // open-source engine (stb_truetype) for title-bar text

extern "C" void serial_puts(const char* s);
extern "C" void serial_puts_dec(int v);
extern "C" int  kern_fs_read(const char* name, unsigned char* buf, int bufsize);
extern "C" long user64_run_blob(const char* name);  // Stage 22 probe path, with rc
extern "C" void* bigbuf_alloc(uint32_t size);    // PMM-backed large buffers
extern "C" void  bigbuf_free(void* ptr);
extern "C" void  bigbuf_stats(uint32_t* spans, uint32_t* pages);
extern "C" const char* net_ip_str(void);   // net.cpp: real guest IPv4 string
extern "C" int  kern_fs_size(const char* name);   // kernel64.cpp: SFS entry size
extern "C" int  kern_fs_count(void);              // P2h: SFS entry count
extern "C" int  kern_fs_name(int idx, char* out, int outlen);  // P2h: name

// ---- audio (hda64.cpp, 64-bit kernel only: the 32-bit load window is
// full, so the driver does not exist there and this file is compiled for
// the 64-bit image alone -- hence no weak-symbol dance is needed) --------
extern "C" int hda_available(void);
extern "C" int hda_play_pcm(const int16_t* frames, int nframes);

// ---- M-070: KTUI L8 input routing (ktui_input.cpp, 64-bit kernel only) ----
// Strong symbols are fine: this TU is compiled only for KERNEL64_OBJS.
extern "C" int  ktui_input_motion(int x, int y, int left);
extern "C" int  ktui_input_button(int x, int y, int down, int right);
extern "C" int  ktui_input_key(unsigned int key, int flags);

// ---- M-062: multi-volume file layer (implemented in kernel64.cpp) ----
// `FsEnt` is the kernel's neutral directory row.  It is declared here with
// the same field order/size so the two translation units agree without a
// shared private header; the static_assert below is the guard.
struct KFsEnt {
    char          name[20];
    unsigned      size;
    unsigned char type;          /* 0 file, 1 dir */
    unsigned char pad[3];
};
static_assert(sizeof(KFsEnt) == 28, "KFsEnt must match kernel FsEnt");

extern "C" int  kfsv_vol_info(int vol, char* id, int* mounted, int* ro,
                              int* files, int* kb_total, int* kb_free);
extern "C" void kfsv_probe(void);
extern "C" int  kfsv_list(int vol, const char* path, void* out, int max,
                          int* total);
extern "C" int  kfsv_read(int vol, const char* path, unsigned char* buf,
                          int len);
// M-064: offset form for streaming readers (see kfsv_read_at in kernel64).
extern "C" int  kfsv_read_at(int vol, const char* path, int off,
                             unsigned char* buf, int len);
extern "C" int  kfsv_write(int vol, const char* path, const unsigned char* buf,
                           int len);
extern "C" int  kfsv_delete(int vol, const char* path);
extern "C" int  kfsv_mkdir(int vol, const char* path);
extern "C" int  kfsv_rename(int vol, const char* path, const char* newname);
extern "C" int  kfsv_copy(int svol, const char* spath, int dvol,
                          const char* dpath);

namespace {
// Staging area for FS_OP: the volume layer speaks kernel pointers, the
// syscall speaks user pointers, and these two buffers are the bridge.
// 64 rows * 28 B = 1792 B, 8 KiB of payload bytes -- the same cap FS_READ
// has used since P2h, so a payload never needs two size limits in its head.
KFsEnt        kKEnts[64];
unsigned char kFsIo[8192];
}

// Per-process kernel stacks: kmalloc/kfree for 16 KiB stacks.
extern "C" void* kmalloc(uint32_t size);
extern "C" void  kfree(void* ptr);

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

// ---- P2e: minimal CMOS RTC access (no libc / no io.h in this TU) ------
inline uint8_t px_inb(uint16_t port){
    uint8_t v;
    __asm__ __volatile__("inb %%dx,%%al" : "=a"(v) : "d"((uint32_t)port));
    return v;
}
inline void px_outb(uint16_t port, uint8_t val){
    __asm__ __volatile__("outb %%al,%%dx" :: "a"(val), "d"((uint32_t)port));
}
static uint8_t cmos_bcd(uint8_t reg){
    px_outb(0x70, reg);
    uint8_t v = px_inb(0x71);
    return (uint8_t)((v & 0x0F) + ((v >> 4) & 0x0F) * 10);
}
// Full CMOS year.  The century register (0x32) is OPTIONAL: QEMU leaves it
// at 0 on some machine types and older hosts park junk there, so it must be
// validated, not trusted.  The old form `1900 + c*100 + yy` also double
// counted the century, so a valid c=20 rendered 3926 (and 3626 with a junk
// c=17).  Century is already the century NUMBER -> c*100 + yy only.
static unsigned cmos_year(void){
    unsigned c  = cmos_bcd(0x32);
    unsigned yy = cmos_bcd(0x09);
    if (c < 19 || c > 30) c = (yy >= 70) ? 19u : 20u;   // infer when absent
    return c * 100u + yy;
}

// ---- P2e: kernel-owned VIRTUAL WiFi link ------------------------------
// There is no 802.11 adapter in QEMU/VBox.  These APs and the connect
// handshake are an EMULATED service owned by the kernel, exactly like the
// window server owns its decorations; `ip` is the real net.cpp address.
// The UI labels it "WIFI EMU" so the emulation is never misrepresented.
struct WifiState {
    int      state;
    int      rssi;
    uint32_t channel;
    uint32_t flags;
    char     ssid[32];
    int      connect_ticks;
};
static WifiState g_wifi = { NEX_WIFI_OFF, -45, 6, NEX_WIFI_AP_EMULATED, "", 0 };
static const char* const WIFI_AP_SSID[2] = { "NEXOS-WIFI", "GUEST-NET" };
static const int         WIFI_AP_RSSI[2] = { -42, -65 };

static int wifi_known(const char* s, int n){
    for (int k = 0; k < 2; k++){
        const char* ap = WIFI_AP_SSID[k];
        int i = 0;
        while (i < n && ap[i] && ap[i] == s[i]) i++;
        if (i == n && ap[i] == 0) return k;
    }
    return -1;
}
static void wifi_tick(void){
    if (g_wifi.state != NEX_WIFI_CONNECTING) return;
    if (++g_wifi.connect_ticks < 2) return;   // ~2 compositor frames
    g_wifi.state = NEX_WIFI_CONNECTED;
    px_puts("[K64-WIFI] linked ");
    px_puts(g_wifi.ssid);
    px_puts("\n");
}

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
    { "VM_GUEST",     NEX_CAP_VM_GUEST },
    { "SHELL",        NEX_CAP_SHELL },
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
// Stage 5: pkg_syscall runs on whichever CPU executes the ring-3 payload.
// A single g_current let an AP's syscall attribute itself to the BSP's
// package (or steal its caps).  Keep one current row per logical CPU; the
// macro below makes every existing read/write CPU-local without touching
// the dozens of syscall handlers that use the old name.
static PkgRow* g_current_cpu[MAX_CPUS];
static inline int pkg_current_cpu(void){
    int c = cpu_index();
    return (c >= 0 && c < MAX_CPUS) ? c : 0;
}
#define g_current (g_current_cpu[pkg_current_cpu()])

/* M-061: 1-based scheduler pid of the process whose tick is running right
 * now on THIS CPU (0 = the shell / a foreground run).  WIN_CREATE stamps it
 * on the new window so a window dies with ITS instance, not with its
 * package id.  Per-CPU: two cores tick two different instances at once. */
static int g_cur_inst_cpu[MAX_CPUS];
#define g_cur_inst (g_cur_inst_cpu[pkg_current_cpu()])

// ---- P2d scheduler state (read by pkg_syscall's PROC_MODE/PROC_EXIT and
//  pkgexec_run; the tick + launch live below, next to user64_res_*) -------
/* M-061: a package may now run MULTIPLE instances (the desktop asks for a
 * fresh window each time an icon is tapped), so the slot count is no longer
 * "one per package".  8 slots == 8 concurrent resident processes; slot 0 of
 * the user64 resident table is the shell, and RES_MAX there is sized to
 * match (see user64.cpp). */
#define SCHED_MAX   8                      // 8 concurrent resident processes
struct SchedProc {
    int       used;
    int       slot;                        // user64 resident slot
    PkgRow*   row;                         // registry row (caps/id)
    uint32_t  ticks;                       // diagnostics
    // Per-process kernel stack for preemption.  When a process is running,
    // TSS.RSP0 points to its stack top.  The IRQ entry stub (entry64.asm)
    // saves the interrupted context on THAT stack; a preemptive tick returns
    // a different frame pointer, causing the asm to iretq into the new process.
    uint64_t  kstack_base;                 // allocated base (for free)
    uint64_t  kstack_top;                  // 16-byte aligned top (RSP0 value)
    // Preemptive context: saved by the IRQ entry stub when this process is
    // interrupted.  Points to the PreemptCtx on this process's kernel stack.
    uint64_t  preempt_ctx_ptr;             // valid after first interrupt
    int       cpu;                         // Stage 5: owning runqueue, -1 = none
};
static SchedProc g_sched[SCHED_MAX];

/* M-064: compositor frame pump request (NEX_SYS_FRAME_HOLD).  One owner at a
 * time is enough for media playback, and tying it to an owner means a crashed
 * or killed package cannot pin the compositor at full frame rate forever. */
static int g_frame_hold = 0;
static int g_frame_hold_owner = 0;        // 1-based scheduler slot, 0 = none

extern "C" int pkg_frame_hold(void){ return g_frame_hold; }

// Preemptive scheduler state (P3a)
static int g_preempt_current = -1;        // index in g_sched of running process, -1 = none
static int g_preempt_next_idx = -1;       // next process to run (round-robin)

/* M-061: the slot of the process whose tick is running right now -- set by
 * pkg_sched_tick_impl around user64_res_tick().
 *
 * This used to be derived from g_current (the registry ROW), which is a
 * PACKAGE, not a process: with two instances of one package alive, both
 * matched the first slot, so instance 2 saw instance 1's tick counter
 * (skipped its window creation as "not the first tick") and its exit
 * requests were routed to the wrong slot. */
static int g_cur_sched_cpu[MAX_CPUS];      /* per CPU: slot + 1 (0 = none) */
#define g_cur_sched_idx (g_cur_sched_cpu[pkg_current_cpu()])

static SchedProc* sched_of_current(void){
    int v = g_cur_sched_idx;
    if (v <= 0 || v > SCHED_MAX) return nullptr;
    int i = v - 1;
    if (!g_sched[i].used) return nullptr;
    return &g_sched[i];
}

// Select the next runnable process in round-robin order, starting after 'after_idx'.
// Returns index in g_sched, or -1 if none runnable.
static int sched_pick_next(int after_idx){
    for (int offset = 1; offset <= SCHED_MAX; offset++) {
        int idx = (after_idx + offset) % SCHED_MAX;
        if (g_sched[idx].used) return idx;
    }
    return -1;
}

// pkgexec_run() (below) launches through the scheduler; the definition
// lives next to the tick and the user64_res_* externs.
extern "C" long pkg_sched_launch(const char* id);
extern "C" long pkg_sched_launch_ex(const char* id, int allow_multi);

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
    int       minimized;          // P2g: hidden by the taskbar, still alive
    int       desktop;            // P2e: virtual desktop 0..NEX_DESKTOP_COUNT-1
    int       dirty;              // surface changed since the last blit
                                  // (informational: the composite is
                                  // unconditional, see winsrv_composite)
    char      title[WINSRV_TITLE_MAX];
    char      owner[PKGEXEC_ID_MAX];
    /* M-061: which INSTANCE of `owner` created this window (1-based sched
     * pid, 0 = the shell / an unscheduled foreground run).  One package may
     * now run several times, and a window must die with the process that
     * made it -- not with "every window of that package id". */
    int       inst;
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

// ---------------------------------------------------------------------
//  SMP: the one winsrv TABLE lock (M-039 closeout)
// ---------------------------------------------------------------------
//  Stage 5 made SMP real: an AP ticks its own resident payloads, so
//  WIN_CREATE / WIN_DESTROY / BLIT / EV_POLL can now run on a second core
//  WHILE the BSP's frame loop composites, hit-tests and raises windows
//  over the very same table.  Every field below (g_win / g_win_n /
//  g_focus / g_next_handle / desktop + drag state / the event rings) is
//  cross-core reachable, so all of it is serialized by ONE table lock.
//
//  Style: test-and-set + pause exactly like smp64.h spin_lock(); IRQ
//  saving like kernel.cpp serial_lock_acquire() -- pushfq, cli, then the
//  TAS, and the saved RFLAGS restored on release -- so a tick interrupt
//  can never re-enter the same lock on the holding CPU (that would be an
//  instant self-deadlock).
//
//  RECURSIVE (owner CPU + depth) because the entry points call each
//  other: winsrv_restore() -> winsrv_desktop_set(), winsrv_close_handle()
//  -> w_destroy(), winsrv_mouse_button() -> w_destroy()/w_raise(), and
//  winsrv_composite() -> winsrv_hit().  A plain non-recursive lock would
//  self-deadlock on the first such chain; a per-helper lock/unlock split
//  would need every one of ~30 entry points re-audited.  RFLAGS are saved
//  only when the depth goes 0 -> 1, so a nested acquire cannot clobber
//  the outer holder's IF state.
//
//  Inside the lock it is still forbidden to: call longjmp-style unwinds
//  (the lock has no unwind protection; PROC_EXIT is never taken under
//  it), or acquire the SMP runqueue locks.  serial output under the lock
//  is kept to a few short lines in the input paths (the serial lock is
//  never held while anything acquires this one, so the nesting cannot
//  invert -- see the report for the four remaining sites).
static volatile unsigned long g_wl_word  = 0;   // 0 = free, 1 = held
static volatile int   g_wl_owner_cpu     = -1;  // cpu_index() of the holder
static volatile unsigned g_wl_depth     = 0;
static unsigned long  g_wl_saved_flags[MAX_CPUS];  // RFLAGS at depth 0

static inline unsigned long wl_flags_save(void){
    unsigned long f;
    __asm__ __volatile__("pushfq\n\tpopq %0" : "=r"(f) :: "memory");
    return f;
}
static inline void wl_flags_restore(unsigned long f){
    __asm__ __volatile__("pushq %0\n\tpopfq" :: "r"(f) : "memory", "cc");
}

static void winsrv_lock(void){
    int c = pkg_current_cpu();
    if (g_wl_owner_cpu == c){                 // nested same-CPU acquisition
        g_wl_depth = (unsigned)(g_wl_depth + 1);
        return;
    }
    unsigned long f = wl_flags_save();
    __asm__ __volatile__("cli" ::: "memory");
    while (__sync_lock_test_and_set((volatile int*)&g_wl_word, 1))
        __asm__ __volatile__("pause" ::: "memory");
    g_wl_owner_cpu = c;                       // plain stores: we hold it
    g_wl_depth     = 1;
    g_wl_saved_flags[c] = f;                  // IF state to restore at depth 0
}

static void winsrv_unlock(void){
    int c = pkg_current_cpu();
    if (g_wl_depth == 0) return;              // never: guards against misuse
    if (g_wl_depth > 1){ g_wl_depth = (unsigned)(g_wl_depth - 1); return; }
    unsigned long f = g_wl_saved_flags[c];
    g_wl_owner_cpu = -1;                      // cleared BEFORE the release:
    g_wl_depth     = 0;                       // IF is still off here, so no
                                              // same-CPU acquire can slip in
    __sync_lock_release((volatile int*)&g_wl_word);
    wl_flags_restore(f);
}

// RAII helper for the many entry points with early returns: the
// destructor releases on EVERY exit path (plain returns only -- no
// longjmp may cross a locked span; none does today).
struct WinsrvGuard {
    WinsrvGuard(){ winsrv_lock(); }
    ~WinsrvGuard(){ winsrv_unlock(); }
};

// P2e: a window belongs to ONE virtual desktop.  Only the active desktop
// is composited and hit-tested; a switch remembers each desktop's focus
// as a STABLE handle (indices move when windows are compacted).
static int g_active_desktop = 0;
static int g_desktop_focus[NEX_DESKTOP_COUNT] = { -1, -1, -1, -1 };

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

// ---------------------------------------------------------------------
//  Root surface (P2c): the desktop background IS a ring-3 package
// ---------------------------------------------------------------------
//  The shell package commits its full-screen surface once per frame via
//  SURFACE_ROOT; the kernel keeps a PRIVATE kernel-memory copy (the user
//  buffer lives in the shell's own address space and is unreachable from
//  the compositor's CR3), composites it first, and routes every input
//  event that falls through all windows to its queue.  The root surface
//  has no frame, no title bar, no close button and always sits at the
//  bottom of the z-order -- it is the wallpaper, not a window.
struct RootWin {
    int       live;                // a surface has been committed
    int       w, h;                // screen dims the shell committed with
    int       dx0, dy0, dx1, dy1;  // damage rect accumulated this frame
    NexEv     evq[WINSRV_EVQ];
    int       ev_head, ev_tail;
};
static RootWin g_root;
// Deferred ring-3 launch request (NEX_SYS_PKG_RUN, executed by
// pkg_shell_tick after the shell tick has unwound -- see the syscall).
static char g_pkg_req[PKGEXEC_ID_MAX];
/* M-061: a1 bit 0 of NEX_SYS_PKG_RUN asks for a NEW INSTANCE.  The desktop
 * shell sets it on every icon tap, so tapping Files twice gives two file
 * managers; `pkgs run` keeps the focus-instead-of-duplicate behaviour. */
static int  g_pkg_req_multi = 0;
// Deferred Linux-guest launch (NEX_SYS_LXGUEST, same place in the tick):
// the guest runs for as long as the user keeps it up and takes the whole
// machine with it, so it must not start inside a ring-3 syscall frame.
static int  g_lx_req = 0;

static void root_ev_push(uint32_t type, int a, int b, int c){
    // Same overflow policy as w_ev_push: a reproducible MOUSE_MOVE is
    // droppable, a click or key is not.
    if (type == NEX_EV_MOUSE_MOVE &&
        (g_root.ev_tail + 1) % WINSRV_EVQ == g_root.ev_head) return;
    int next = (g_root.ev_tail + 1) % WINSRV_EVQ;
    if (next == g_root.ev_head) return;       // full: drop
    NexEv& e = g_root.evq[g_root.ev_tail];
    e.type = type; e.win = 0;                 // 0 = root surface
    e.a = a; e.b = b; e.c = c;
    e.seq++; e.pad = 0; e.ts_ms = 0;
    g_root.ev_tail = next;
}

void w_ev_push(WinsrvWin& w, uint32_t type, int a, int b, int c){
    // Overflow policy: MOUSE_MOVE is the only reproducible event (the next
    // pointer sample replaces it), so a full ring drops the incoming MOVE
    // instead of a button/keyboard event a package could never recover.
    if (type == NEX_EV_MOUSE_MOVE &&
        (w.ev_tail + 1) % WINSRV_EVQ == w.ev_head) return;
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

// M-039 SMP: the syscall-level WIN_CREATE does its validation and its
// bigbuf_alloc OUTSIDE the table lock (allocator calls are not allowed in
// a locked span), then installs the record atomically here.  Returns the
// new handle, or a negative NEX_E* with *out_px already freed on failure.
static long win_create_locked(uint32_t* px, int w, int h,
                              const char* title, int* out_x, int* out_y){
    winsrv_lock();
    if (g_win_n >= WINSRV_MAX_WINDOWS){
        winsrv_unlock();
        return -(long)NEX_EAGAIN;
    }
    int slot = g_win_n++;
    // &g_win[slot] instead of the reference form: the bounds guard above
    // is not provable to the inliner and a bare reference trips -Warray-bounds
    // (a false positive; slot < WINSRV_MAX_WINDOWS after the guard).
    WinsrvWin* np = g_win + slot;             // pointer arithmetic: no
    WinsrvWin& nw = *np;                      // subscript, no bounds trip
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
    nw.visible = 1; nw.minimized = 0; nw.dirty = 1;
    nw.desktop = g_active_desktop;   // P2e: born on the active desktop
    nw.ev_head = nw.ev_tail = 0;
    px_copy(nw.title, title, sizeof(nw.title));
    px_copy(nw.owner, g_current->id, sizeof(nw.owner));
    nw.inst = g_cur_inst;             // M-061: instance-scoped ownership
    g_focus = slot;
    long out = (long)nw.handle;       // stable 1-based id
    if (out_x) *out_x = nw.x;
    if (out_y) *out_y = nw.y;
    winsrv_unlock();
    return out;
}

// P2e/P2g cross-TU winsrv functions (desktop get/set, window desktop
// move, taskbar minimize/restore) live at GLOBAL scope right after
// w_raise() below: gui_legacy.cpp and kernel64.cpp reference them through
// extern "C", so anonymous-namespace (internal) linkage would break the
// kernel link.

// ---------------------------------------------------------------------
//  M-063: system-level drag and drop
// ---------------------------------------------------------------------
//  Why the gesture lives in the kernel instead of each payload:
//   1. the ghost must survive the pointer LEAVING the source window, and a
//      payload only ever receives MOUSE_MOVE while the pointer is over it;
//   2. the release must hit-test EVERY window (the target may belong to a
//      different package), and only the kernel knows the z-order;
//   3. a gesture must always end.  The per-payload version leaked its ghost
//      whenever the button came up outside the window: winsrv only pushes
//      MOUSE_UP inside the frame, so the payload never learned the button
//      had been released and its "dragging" flag stayed set.
//
//  The payload bytes (vol/path/flags) are OPAQUE here: the kernel carries
//  them into a one-slot mailbox and hands them to the window that was
//  dropped on.  That is why this works for any package, not just files.
struct WinsrvDrag {
    int  active;            // armed at the press
    int  live;              // passed the 6 px jitter threshold
    int  src;               // source window handle
    int  vol, flags;        // opaque payload from the source
    int  x0, y0;            // press point, screen coordinates
    int  x,  y;             // current pointer, screen coordinates
    char path[64];          // opaque payload
};
static WinsrvDrag g_drx;

struct WinsrvDrop {
    int  valid;
    int  vol, flags, src;
    int  x, y;              // drop point, screen coordinates
    char path[64];
};
static WinsrvDrop g_drx_drop;

/* Last pointer sample, in screen coordinates.  The payload arms the gesture
 * from its own event queue, which can be one tick behind the pointer: a fast
 * flick can put the pointer 200 px away before drag_begin() is called.  Arming
 * against THIS sample (instead of the press point) keeps the ghost under the
 * pointer and lets the 6 px threshold see travel that happened before the
 * payload got around to arming. */
static int g_pt_x = 0, g_pt_y = 0;

// The backbuffer is retained between frames, so removing the ghost without
// damaging its old rect leaves a stale icon on screen -- exactly the
// symptom the payload-side ghost had after a release outside the window.
static int g_drx_redraw;
static int g_drx_old[4];    // last ghost rect drawn, for that damage

/* Ghost footprint, shared by the painter and the damage bookkeeping.
 * x0,y0 = top-left; x1,y1 = exclusive bottom-right. */
static void drx_ghost_rect(int px, int py, int* r){
    r[0] = px + 8;  r[1] = py + 6;
    r[2] = px + 38; r[3] = py + 40;
}

void w_drx_clear(void);
void w_drx_clear(void){
    if (g_drx.live) g_drx_redraw = 1;
    g_drx.active = 0;
    g_drx.live   = 0;
    g_drx.src    = 0;
}

static void drx_update(int x, int y){
    if (!g_drx.active) return;
    g_drx.x = x; g_drx.y = y;
    if (!g_drx.live){
        int dx = x - g_drx.x0, dy = y - g_drx.y0;
        if (dx < 0) dx = -dx;
        if (dy < 0) dy = -dy;
        if (dx + dy > 6) g_drx.live = 1;
    }
}

/* End the gesture.  why: 0 = button release, 1 = cancelled (ESC / the
 * source asked / the source window died).  NEX_EV_DROP goes to the window
 * under the release and NEX_EV_DRAG_END to the source -- both BEFORE the
 * normal MOUSE_UP, so a source that is also the target can tell "this
 * release was a drop" from "the same row was clicked twice". */
static void drx_finish(int x, int y, int why){
    if (!g_drx.active) return;
    int src  = g_drx.src;
    int live = g_drx.live;
    int target = 0;
    if (live && !why){
        int idx = winsrv_hit(x, y);
        if (idx >= 0) target = g_win[idx].handle;
    }
    WinsrvWin* s = w_by_handle(src);
    if (s){
        if (target){
            WinsrvWin* t = w_by_handle(target);
            g_drx_drop.valid = 1;
            g_drx_drop.vol   = g_drx.vol;
            g_drx_drop.flags = g_drx.flags;
            g_drx_drop.src   = src;
            g_drx_drop.x     = x;
            g_drx_drop.y     = y;
            for (int i = 0; i < 64; i++) g_drx_drop.path[i] = g_drx.path[i];
            if (t) w_ev_push(*t, NEX_EV_DROP, x - t->x, y - t->y, src);
        } else {
            g_drx_drop.valid = 0;
        }
        w_ev_push(*s, NEX_EV_DRAG_END, (live && target) ? 1 : 0, target, why);
    }
    drx_ghost_rect(g_drx.x, g_drx.y, g_drx_old);
    w_drx_clear();
}

int w_drx_begin(int win, int vol, int flags, const char* path, int px, int py){
    if (g_drx.active) return -(int)NEX_EAGAIN;   // one pointer, one gesture
    WinsrvWin* w = w_by_handle(win);
    if (!w) return -(int)NEX_ESTALE;
    if (!px_eq(w->owner, g_current->id)) return -(int)NEX_EPERM;
    g_drx.active = 1;
    g_drx.live   = 0;
    g_drx.src    = win;
    g_drx.vol    = vol;
    g_drx.flags  = flags;
    g_drx.x0     = w->x + px;
    g_drx.y0     = w->y + py;
    /* Start from the LIVE pointer, not from the press point: the press may
     * have travelled during the tick this payload needed to handle it. */
    g_drx.x      = g_pt_x;
    g_drx.y      = g_pt_y;
    int tdx = g_drx.x - g_drx.x0, tdy = g_drx.y - g_drx.y0;
    if (tdx < 0) tdx = -tdx;
    if (tdy < 0) tdy = -tdy;
    if (tdx + tdy > 6) g_drx.live = 1;
    for (int i = 0; i < 64; i++) g_drx.path[i] = path[i];
    g_drx.path[63] = 0;
    g_drx_drop.valid = 0;
    return 0;
}

void w_destroy(int idx){
    if (idx < 0 || idx >= g_win_n) return;
    /* M-063: a window that dies while owning a drag gesture must not leave
     * the session (or its ghost) behind -- there is nobody left to cancel
     * it. */
    if (g_drx.active && g_drx.src == g_win[idx].handle) w_drx_clear();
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

/* M-061: close only what ONE scheduler instance created.  A package that
 * runs twice owns two disjoint window sets; reaping instance 1 must not
 * tear down instance 2's window. */
void w_close_instance(int inst){
    if (inst <= 0) return;
    for (int i = g_win_n - 1; i >= 0; i--)
        if (g_win[i].inst == inst) w_destroy(i);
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

// ---- P2e: virtual desktops (GLOBAL: cross-TU extern "C" targets) ------
extern "C" int winsrv_desktop_get(void){ return g_active_desktop; }

extern "C" int winsrv_desktop_set(int d){
    if (d < 0 || d >= NEX_DESKTOP_COUNT) return -(int)NEX_ERANGE;
    if (d == g_active_desktop) return d;
    winsrv_lock();
    if (g_focus >= 0 && g_focus < g_win_n)
        g_desktop_focus[g_active_desktop] = g_win[g_focus].handle;
    g_active_desktop = d;
    g_focus = -1;
    WinsrvWin* back = w_by_handle(g_desktop_focus[d]);
    if (back) g_focus = (int)(back - g_win);
    // Force a full root repaint on the next composite so pixels from the
    // desktop we just left cannot survive underneath the new one.
    if (g_root.live){
        g_root.dx0 = 0; g_root.dy0 = 0;
        g_root.dx1 = g_root.w; g_root.dy1 = g_root.h;
    }
    winsrv_unlock();
    px_puts("[K64-WINSRV] desktop -> ");
    px_putdec((unsigned long)d);
    px_puts("\n");
    return d;
}

// Move one of the caller's windows to another desktop (0..3).
extern "C" int winsrv_set_window_desktop(int handle, int d){
    if (d < 0 || d >= NEX_DESKTOP_COUNT) return -(int)NEX_ERANGE;
    winsrv_lock();
    WinsrvWin* wp = w_by_handle(handle);
    if (!wp){ winsrv_unlock(); return -(int)NEX_ESTALE; }
    wp->desktop = d;
    if (d != g_active_desktop && w_by_handle(g_desktop_focus[d]) == 0)
        g_desktop_focus[d] = 0;
    if (g_focus >= 0 && g_focus < g_win_n && &g_win[g_focus] == wp &&
        d != g_active_desktop) g_focus = -1;
    int h = wp->handle;                  // for the line printed below
    winsrv_unlock();
    px_puts("[K64-WINSRV] win ");
    px_putdec((unsigned long)h);
    px_puts(" -> desktop ");
    px_putdec((unsigned long)d);
    px_puts("\n");
    return 0;
}

// ---- P2g: taskbar minimize / restore (GLOBAL: kernel64 + gui_legacy) --
// A minimized window stays fully alive (surface, event ring, owner) and
// keeps its taskbar button.  Only `visible` is cleared, which is the
// single flag the compositor and hit-test already honour.  This avoids
// a second "hidden" concept leaking into those paths.
extern "C" int winsrv_minimize(int handle){
    winsrv_lock();
    WinsrvWin* wp = w_by_handle(handle);
    if (!wp){ winsrv_unlock(); return -(int)NEX_ESTALE; }
    int did = 0;
    if (!wp->minimized){
        wp->minimized = 1;
        wp->visible   = 0;
        int idx = (int)(wp - g_win);
        if (g_focus == idx){
            // Hand focus to the topmost other visible window on the same
            // desktop; remember it by STABLE handle for desktop switches.
            g_focus = -1;
            for (int i = g_win_n - 1; i >= 0; i--){
                if (i != idx && g_win[i].visible && !g_win[i].minimized &&
                    g_win[i].desktop == wp->desktop){ g_focus = i; break; }
            }
            g_desktop_focus[wp->desktop] =
                (g_focus >= 0) ? g_win[g_focus].handle : -1;
        }
        did = 1;
    }
    winsrv_unlock();
    if (did){
        px_puts("[K64-WINSRV] minimize win ");
        px_putdec((unsigned long)handle);
        px_puts("\n");
    }
    return 0;
}

extern "C" int winsrv_restore(int handle){
    winsrv_lock();
    WinsrvWin* wp = w_by_handle(handle);
    if (!wp){ winsrv_unlock(); return -(int)NEX_ESTALE; }
    int was_min = wp->minimized;
    wp->minimized = 0;
    wp->visible   = 1;
    int target = wp->desktop;
    if (target != g_active_desktop){
        // winsrv_desktop_set() re-enters the lock recursively; its own
        // serial line lands after ITS unlock, still inside this span.
        int r = winsrv_desktop_set(target);
        if (r < 0){ winsrv_unlock(); return r; }
        wp = w_by_handle(handle);            // desktop switch may re-sort
        if (!wp){ winsrv_unlock(); return -(int)NEX_ESTALE; }
    }
    int idx = (int)(wp - g_win);
    int handle_saved = wp->handle;           // w_raise shifts records: save it
    w_raise(idx);                            // compaction: idx moves to top
    g_focus = g_win_n - 1;
    g_desktop_focus[target] = handle_saved;
    winsrv_unlock();
    if (was_min){
        px_puts("[K64-WINSRV] restore win ");
        px_putdec((unsigned long)handle_saved);
        px_puts(" desktop ");
        px_putdec((unsigned long)target);
        px_puts("\n");
    }
    return 0;
}

// SHELL-side close (taskbar CLOSE item).  `winsrv_close_owned` is the
// package-wide reclaim `pkgs close` uses; this is the single-window twin
// the shell needs, and it deliberately works on ANY owner because a
// taskbar button must be able to close the app it names.
//
// Focus bookkeeping is the subtle part: w_destroy() compacts the record
// array (so it fixes the g_focus INDEX), but g_desktop_focus stores a
// STABLE handle.  If the closed window was a desktop's remembered focus,
// that handle would dangle and winsrv_desktop_set() would later look it
// up, find nothing, and leave the desktop focusless.  Re-derive it here.
extern "C" int winsrv_close_handle(int handle){
    char title[WINSRV_TITLE_MAX];
    int  desktop = 0;
    winsrv_lock();
    WinsrvWin* wp = w_by_handle(handle);
    if (!wp){ winsrv_unlock(); return -(int)NEX_ESTALE; }
    desktop = wp->desktop;
    px_copy(title, wp->title, sizeof(title));  // for the line below
    w_destroy((int)(wp - g_win));
    if (g_desktop_focus[desktop] == handle){
        g_desktop_focus[desktop] = -1;
        for (int i = g_win_n - 1; i >= 0; i--)
            if (g_win[i].desktop == desktop && g_win[i].visible){
                g_desktop_focus[desktop] = g_win[i].handle;
                break;
            }
    }
    winsrv_unlock();
    px_puts("[K64-WINSRV] close win ");
    px_putdec((unsigned long)handle);
    px_puts(" (");
    px_puts(title);
    px_puts(")\n");
    return 0;
}

// Close every window a package owns and report how many went away.  Used by
// `pkgs close <id>`; the package-side path is WIN_DESTROY.  Without this the
// only way to get rid of a window was to run the same package again, because
// there is no scheduler to reap it.
extern "C" int winsrv_close_owned(const char* id){
    if (!id || !id[0]) return 0;
    int n = 0;
    winsrv_lock();
    for (int i = g_win_n - 1; i >= 0; i--)
        if (px_eq(g_win[i].owner, id)){ w_destroy(i); n++; }
    winsrv_unlock();
    px_puts("[K64-WINSRV] close ");
    px_puts(id);
    px_puts(" -> ");
    px_putdec((unsigned long)n);
    px_puts(" window(s)\n");
    return n;
}

extern "C" int winsrv_window_count(void){ return g_win_n; }

/* M-063: the drag ghost.  ICON ONLY -- no file name.
 * A 12 px label riding on the pointer is unreadable, and it paints the
 * dragged name over whatever window the pointer crosses.  The shape says
 * what it is (page / folder) and the "+" badge says the gesture copies. */
static void drx_paint(uint32_t* bb, int fbw, int fbh, int px, int py, int flags){
    int gx = px + 10, gy = py + 8;          // 22x28 page icon
    int folder = (flags & NEX_DRAGF_DIR) ? 1 : 0;
    // drop shadow
    for (int y = 0; y < 28; y++)
        for (int x = 0; x < 22; x++)
            fr_px(bb, fbw, fbh, gx + x + 2, gy + y + 2, 0x0E1620);
    // body + 1 px border
    for (int y = 0; y < 28; y++)
        for (int x = 0; x < 22; x++){
            uint32_t c = 0xE8EEF7;
            if (x == 0 || y == 0 || x == 21 || y == 27) c = 0x8FA2BA;
            fr_px(bb, fbw, fbh, gx + x, gy + y, c);
        }
    if (folder){
        // a folder tab, so a dragged directory is not mistaken for a file
        for (int y = 0; y < 6; y++)
            for (int x = 0; x < 10; x++)
                fr_px(bb, fbw, fbh, gx + 2 + x, gy + 2 + y, 0xF2D9A0);
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 18; x++)
                fr_px(bb, fbw, fbh, gx + 2 + x, gy + 6 + y, 0xE3C486);
    } else {
        // folded corner (7x7, top right)
        for (int y = 0; y < 7; y++)
            for (int x = 0; x < 7; x++)
                if (x + y >= 6)
                    fr_px(bb, fbw, fbh, gx + 15 + x, gy + 1 + y, 0xC2D0E2);
        // document glyph: three ruled lines -- a shape, never the name
        for (int i = 0; i < 3; i++)
            for (int x = 4; x < 16; x++)
                fr_px(bb, fbw, fbh, gx + x, gy + 11 + i * 4, 0x9AAAC0);
    }
    // copy badge
    for (int y = 0; y < 9; y++)
        for (int x = 0; x < 9; x++)
            fr_px(bb, fbw, fbh, px + 26 + x, py + 30 + y, 0x2F7BE0);
    for (int k = 0; k < 5; k++){
        fr_px(bb, fbw, fbh, px + 28 + k, py + 34, 0xFFFFFF);
        fr_px(bb, fbw, fbh, px + 30, py + 32 + k, 0xFFFFFF);
    }
}

extern "C" int winsrv_composite(uint32_t* backbuffer, int fbw, int fbh,
                                WinsrvRect* out){
    // M-039: the whole composite runs under the table lock (see the
    // report for why a metadata snapshot was rejected: a snapshot's
    // px pointer can dangle the moment a concurrent w_destroy() frees
    // the surface).  The lock is uncontended on a single core; under
    // SMP it serializes the frame against AP-side table mutations.
    WinsrvGuard wg_;
    int painted = 0;
    int ux0 = 0, uy0 = 0, ux1 = 0, uy1 = 0;
    // ---- root surface (P2c): the ring-3 desktop background -----------
    //  The shell's SURFACE_ROOT commits already landed in the retained
    //  backbuffer (see the syscall); here we only report its damage rect
    //  so the flip covers everything the shell repainted this frame.
    if (g_root.live){
        int fx0 = g_root.dx0, fy0 = g_root.dy0;
        int fx1 = g_root.dx1, fy1 = g_root.dy1;
        if (fx1 > fbw) fx1 = fbw;
        if (fy1 > fbh) fy1 = fbh;
        if (fx1 > fx0 && fy1 > fy0){
            if (!painted){ ux0 = fx0; uy0 = fy0; ux1 = fx1; uy1 = fy1; }
            else {
                if (fx0 < ux0) ux0 = fx0;
                if (fy0 < uy0) uy0 = fy0;
                if (fx1 > ux1) ux1 = fx1;
                if (fy1 > uy1) uy1 = fy1;
            }
            painted++;
        }
        // consumed: the next frame starts with an empty damage rect
        g_root.dx0 = g_root.dy0 = 0;
        g_root.dx1 = g_root.dy1 = 0;
    }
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
        // P2e: a window on another virtual desktop is not composited at
        // all -- the root surface repaints the full screen first, so
        // hiding it here hides it for good (no stale pixels).
        if (!w.visible || !w.px || w.desktop != g_active_desktop) continue;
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
    // ---- M-063: drag ghost, above every window -----------------------
    //  Painted by the compositor and not by the payload, so it appears on
    //  top of whatever it crosses and disappears on the very frame the
    //  gesture ends.  The frame that ERASES it still reports its old rect
    //  as damage: the backbuffer is retained, so a ghost that is simply not
    //  repainted would stay visible until something else happened to
    //  invalidate that corner.
    int gdx0 = 0, gdy0 = 0, gdx1 = 0, gdy1 = 0, gdamage = 0;
    if (g_drx.live){
        drx_paint(backbuffer, fbw, fbh, g_drx.x, g_drx.y, g_drx.flags);
        drx_ghost_rect(g_drx.x, g_drx.y, g_drx_old);
        gdamage = 1;
    } else if (g_drx_redraw){
        g_drx_redraw = 0;
        gdamage = 1;
    }
    if (gdamage){
        gdx0 = g_drx_old[0]; gdy0 = g_drx_old[1];
        gdx1 = g_drx_old[2]; gdy1 = g_drx_old[3];
        if (gdx1 > fbw) gdx1 = fbw;
        if (gdy1 > fbh) gdy1 = fbh;
        if (gdx1 > gdx0 && gdy1 > gdy0){
            if (!painted){ ux0 = gdx0; uy0 = gdy0; ux1 = gdx1; uy1 = gdy1; }
            else {
                if (gdx0 < ux0) ux0 = gdx0;
                if (gdy0 < uy0) uy0 = gdy0;
                if (gdx1 > ux1) ux1 = gdx1;
                if (gdy1 > uy1) uy1 = gdy1;
            }
            painted++;
        }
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
    WinsrvGuard wg_;                          // M-039: z-order scan is atomic
    for (int i = g_win_n - 1; i >= 0; i--){    // topmost first (newest)
        WinsrvWin& w = g_win[i];
        if (!w.visible || w.desktop != g_active_desktop) continue;
        if (in_rect(x, y, fr_x0(w), fr_y0(w), fr_x1(w), fr_y1(w))) return i;
    }
    return -1;
}

// P2g: the bottom 40 px of the screen is SHELL chrome (TASKBAR_H in
// packages/apps/desktop: start button, task buttons, minimize keys, tray).
// A package window parked there would swallow every press on those buttons,
// so presses inside the strip are routed to the shell's root queue.
#define WINSRV_TASKBAR_H 40
extern "C" int winsrv_taskbar_hit(int x, int y){
    if (!g_root.live || g_root.h <= 0) return 0;
    if (y < 0 || x < 0) return 0;
    return y >= g_root.h - WINSRV_TASKBAR_H;
}

// ...EXCEPT a window's own title bar and close button.  Those are the only
// ways to grab or kill a window, and window placement is NOT clamped above
// the strip, so a window dragged into the last 40 rows is reachable there.
// If the strip also claimed chrome, such a window could never be moved or
// closed again -- a worse trap than the button click it was preventing.
static int winsrv_chrome_hit(int x, int y){
    int i = winsrv_hit(x, y);
    if (i < 0) return 0;
    WinsrvWin& w = g_win[i];
    if (y >= w.y) return 0;                       // content / bottom border
    if (in_rect(x, y, cb_x0(w), cb_y0(w), cb_x0(w) + 14, cb_y0(w) + 14))
        return 1;                                 // close button
    return 1;                                     // title bar
}

// Route one INPUT point: a window index, or -1 when the SHELL owns it.
// winsrv_hit() stays pure geometry for the compositor, focus and drag.
static int winsrv_hit_for_input(int x, int y){
    if (winsrv_taskbar_hit(x, y) && !winsrv_chrome_hit(x, y)) return -1;
    return winsrv_hit(x, y);
}

// NOT YET APPLIED: PLACEMENT is deliberately left unclamped.  Keeping the
// strip reserved for input is what makes the taskbar buttons work, and it
// is reversible; clamping content_y to root.h - WINSRV_TASKBAR_H -
// WINSRV_BW - w.h (in winsrv_motion, WIN_MOVE and the WIN_CREATE cascade)
// would move every existing placement, and tools/pkg/test_winsrv.py anchors
// its drag assertion (700,420) plus its decoration pixel regions to today's
// free-for-all.  Re-anchoring that suite is its own reviewed change --
// see channel M-031.

// ---- P2d: title-bar drag ------------------------------------------------
//  A press on a window's title bar (not the close button) arms a drag:
//  the compositor keeps the grab offset and every pointer motion moves
//  the window 1:1 until the button is released.  The kernel OWNS the
//  gesture -- the package sees no events for it, exactly like the
//  managed windows' legacy drag in gui_legacy.cpp.
struct WinDrag {
    int  active;      // a drag is in progress
    int  handle;      // window being dragged (stable id)
    int  grab_dx;     // pointer offset inside the content rect at press time
    int  grab_dy;
};
static WinDrag g_drag;

extern "C" int winsrv_drag_active(void){ return g_drag.active; }

// One line per GESTURE, not per pixel: at 115200 baud a motion-logged
// drag floods COM1 and the drag itself stutters on the UART wait loops.
static void drag_finish(WinsrvWin* wp){
    g_drag.active = 0;
    if (!wp) return;
    px_puts("[K64-WINSRV] drag win ");
    px_putdec((unsigned long)wp->handle);
    px_puts(" to ");
    px_putdec((unsigned long)wp->x);
    px_puts(",");
    px_putdec((unsigned long)wp->y);
    px_puts("\n");
}

// Pointer motion hook (called from the desktop's mouse-move path).
// Returns 1 when the drag consumed the motion (the caller must composite
// the moved frame), 0 otherwise.  `left` is the current button state --
// motion with the drag armed and the button released ends the gesture
// (the pointer may escape an earlier UP that hit-tested into a window
// that moved under it).
extern "C" int winsrv_motion(int x, int y, int left){
    WinsrvGuard wg_;
    g_pt_x = x; g_pt_y = y;
    if (g_drag.active){
        if (!left){ drag_finish(w_by_handle(g_drag.handle)); return 1; }
        WinsrvWin* wp = w_by_handle(g_drag.handle);
        if (!wp){ g_drag.active = 0; return 0; }     // window closed mid-drag
        // Keep the grabbed point under the pointer: the content origin is
        // the pointer minus the offset measured at press time, so the
        // window tracks the cursor 1:1 in both axes.
        int nx = x - g_drag.grab_dx;
        int ny = y - g_drag.grab_dy;
        // Same clamp as WIN_MOVE: the frame stays reachable on screen.
        if (nx < WINSRV_BW) nx = WINSRV_BW;
        if (ny < WINSRV_TB + 2) ny = WINSRV_TB + 2;
        wp->x = nx; wp->y = ny;
        return 1;
    }
    // Not dragging: pointer motion over a visible window is delivered to
    // that window's queue as NEX_EV_MOUSE_MOVE (window coordinates, same
    // convention as the button events); a miss goes to the root queue.
    // P2g: motion in the taskbar strip is a hover over SHELL chrome, so it
    // takes the root route even when a window is parked there.
    //
    // M-063: an armed drag gesture tracks the pointer HERE, before the
    // hit-test -- that is what lets the ghost follow the pointer across the
    // desktop and onto another window's frame, which the source payload
    // could never observe (it only sees motion while the pointer is inside
    // its own surface).
    if (g_drx.active) drx_update(x, y);
    // M-070: an overlay KTUI view owns the pointer while the point is inside
    // its rectangle (or while a widget holds capture). Return 1 so the caller
    // composites the hover/drag frame; winsrv's own queues stay untouched.
    if (ktui_input_motion(x, y, left)) return 1;
    int idx = winsrv_hit_for_input(x, y);
    if (idx >= 0){
        WinsrvWin& w = g_win[idx];
        w_ev_push(w, NEX_EV_MOUSE_MOVE, x - w.x, y - w.y, 0);
    } else if (g_root.live){
        root_ev_push(NEX_EV_MOUSE_MOVE, x, y, 0);
    }
    return 0;
}

// P2f: right-button presses are delivered with c=NEX_MOUSE_RIGHT and do
// NOT raise/focus/drag -- a context menu must open under the pointer the
// user actually clicked, not under a window that jumped to the top.
// Left-button behavior is untouched: winsrv_mouse() stays 3-arg and is
// the wrapper every older caller and the drag test door use.
extern "C" void winsrv_mouse_button(int x, int y, int down, int right);

extern "C" void winsrv_mouse(int x, int y, int down){
    winsrv_mouse_button(x, y, down, 0);
}

extern "C" void winsrv_mouse_button(int x, int y, int down, int right){
    WinsrvGuard wg_;
    g_pt_x = x; g_pt_y = y;
    // M-063: the release ends an armed drag gesture no matter WHERE the
    // pointer is -- on another window, on the desktop, off every window.
    // This is the part the payload could not do: winsrv only queues
    // MOUSE_UP when the point is inside the focused frame, so a release
    // outside was invisible to it and its ghost stayed behind.
    if (!right && !down && g_drx.active) drx_finish(x, y, 0);
    // M-070: route to the KTUI widget tree first. Right clicks and points
    // outside every bound view fall through to winsrv unchanged.
    if (ktui_input_button(x, y, down, right)) return;
    // P2g: the taskbar strip is shell chrome, so a press there goes to the
    // SHELL's root queue even if a package window is parked there -- the
    // minimize keys and the task menu must stay reachable.
    //
    // WINDOW CHROME IS EXEMPT.  The title bar and close button are the only
    // ways to move or kill a window; if the strip swallowed them, a window
    // dragged down into the last 40 rows could never be grabbed or closed
    // again (placement is not clamped, so that is reachable).  Reserving
    // chrome would be a worse trap than the click it prevents.
    if (down && winsrv_taskbar_hit(x, y) && !winsrv_chrome_hit(x, y)){
        if (g_root.live)
            root_ev_push(NEX_EV_MOUSE_DOWN, x, y,
                         right ? NEX_MOUSE_RIGHT : NEX_MOUSE_LEFT);
        return;
    }
    int idx = winsrv_hit(x, y);
    if (idx < 0){
        // Missed every window frame: the event belongs to the desktop.
        // With the ring-3 shell (P2c) that is the root surface's queue;
        // without one there is nothing to do (the legacy layers see the
        // raw event through their own path).
        if (g_root.live){
            root_ev_push(down ? NEX_EV_MOUSE_DOWN : NEX_EV_MOUSE_UP,
                         x, y, right ? NEX_MOUSE_RIGHT : NEX_MOUSE_LEFT);
        }
        return;
    }
    WinsrvWin& w = g_win[idx];
    if (right){
        if (!down) return;               // menus dismiss on the DOWN
        w_ev_push(w, NEX_EV_MOUSE_DOWN, x - w.x, y - w.y, NEX_MOUSE_RIGHT);
        px_puts("[K64-WINSRV] rclick win ");
        px_putdec((unsigned long)w.handle);
        px_puts(" at ");
        px_putdec((unsigned long)x);
        px_puts(",");
        px_putdec((unsigned long)y);
        px_puts("\n");
        return;
    }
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
        WinsrvWin& wt = g_win[idx];
        if (y < wt.y){
            // ---- title bar (non-button): ARM A DRAG (P2d) ------------
            //  The grab offset is measured from the CONTENT rect origin
            //  so winsrv_motion can reconstruct the position with the
            //  same frame math the compositor draws with.
            g_drag.active  = 1;
            g_drag.handle  = wt.handle;
            g_drag.grab_dx = x - wt.x;
            g_drag.grab_dy = y - wt.y;
            return;
        }
        WinsrvWin& w2 = g_win[idx];
        w_ev_push(w2, NEX_EV_MOUSE_DOWN, x - w2.x, y - w2.y, 0);
    } else {
        // An active drag owns the release even outside the window frame
        // (the window can be under the cursor when the gesture ends).
        if (g_drag.active){ drag_finish(w_by_handle(g_drag.handle)); return; }
        if (g_focus < 0 || g_focus >= g_win_n ||
            g_win[g_focus].desktop != g_active_desktop) return;
        WinsrvWin& w2 = g_win[g_focus];
        if (!in_rect(x, y, w2.x, w2.y, w2.x + w2.w, w2.y + w2.h)) return;
        w_ev_push(w2, NEX_EV_MOUSE_UP, x - w2.x, y - w2.y, 0);
    }
}

// P2d: synthetic drag through the SAME state machine the pointer drives.
// The headless harness has no PS/2 pointer (-display none injects no mouse
// packets), so `pkgs drag <handle> <x> <y>` walks press -> motion ->
// release and reports where the frame landed.  It is a TEST DOOR, not a
// replacement: the production gesture is the mouse path above.
extern "C" int winsrv_drag_test(int handle, int x, int y){
    WinsrvGuard wg_;                          // walks mouse/motion recursively
    WinsrvWin* wp = w_by_handle(handle);
    if (!wp) return -(int64_t)NEX_ESTALE;
    int tx = wp->x + 10;                 // title bar, clear of the close btn
    int ty = wp->y - (WINSRV_TB / 2);
    winsrv_mouse(tx, ty, 1);             // arm the drag (raise + focus too)
    wp = w_by_handle(handle);            // the record moved in z-order
    if (!wp) return -(int64_t)NEX_ESTALE;
    winsrv_motion(x, y, 1);              // the gesture
    winsrv_motion(x, y, 0);              // the release
    wp = w_by_handle(handle);
    if (!wp) return -(int64_t)NEX_ESTALE;
    return (wp->x << 16) | wp->y;
}

extern "C" int winsrv_key(char ch){
    WinsrvGuard wg_;
    // M-063: ESC aborts a live drag gesture and is consumed -- an editor
    // that happens to be open in the source window must not also see the
    // ESC that cancelled the drag.
    if ((unsigned char)ch == 27 && g_drx.active){
        drx_finish(g_drx.x, g_drx.y, 1);
        return 1;
    }
    // M-070: a focused KTUI control (e.g. TextBox) consumes the key; all
    // other keys still reach the shell's launcher hotkeys / package window.
    if (ktui_input_key(static_cast<unsigned char>(ch), 0)) return 1;
    if (g_focus < 0 || g_focus >= g_win_n ||
        g_win[g_focus].desktop != g_active_desktop){
        // No focused window: with the ring-3 shell the keyboard goes to
        // the desktop (hotkeys like the package launcher digits).
        if (g_root.live){
            root_ev_push(NEX_EV_KEY_DOWN, (unsigned char)ch, 0, 0);
            return 1;
        }
        return 0;
    }
    w_ev_push(g_win[g_focus], NEX_EV_KEY_DOWN, (unsigned char)ch, 0, 0);
    return 1;
}

extern "C" int winsrv_focused(void){ return g_focus; }

// M-062: live window rectangle, for tools that have to aim a synthetic
// pointer at a payload's widgets (the acceptance test computes row and
// volume-tile coordinates from this, so a window that moved between the
// screenshot and the click cannot silently shift every target).
extern "C" int winsrv_win_rect(int handle, int* out){
    WinsrvGuard wg_;
    WinsrvWin* wp = w_by_handle(handle);
    if (!wp || !out) return -(int64_t)NEX_ESTALE;
    out[0] = wp->x; out[1] = wp->y; out[2] = wp->w; out[3] = wp->h;
    return 0;
}

// M-064: headless probe over the window table in Z-ORDER (index 0 = bottom,
// g_win_n-1 = top).  Instance-scoped focus is invisible from the outside
// otherwise: several windows share one owner id, so a log line with the
// package name cannot tell instance 1 from instance 3, and the whole point
// of the EV_POLL fix is that the FOCUSED instance -- not the first one
// launched -- owns the input.
//   out[0] handle, out[1] inst (1-based sched slot), out[2] focused?,
//   out[3..6] x,y,w,h, out[7] desktop, out[8] visible, out[9] minimized
extern "C" int winsrv_win_probe(int idx, int* out){
    WinsrvGuard wg_;
    if (idx < 0 || idx >= g_win_n || !out) return 0;
    WinsrvWin& w = g_win[idx];
    out[0] = w.handle;
    out[1] = w.inst;
    out[2] = (idx == g_focus) ? 1 : 0;
    out[3] = w.x; out[4] = w.y; out[5] = w.w; out[6] = w.h;
    out[7] = w.desktop;
    out[8] = w.visible;
    out[9] = w.minimized;
    return 1;
}

extern "C" const char* winsrv_win_owner(int idx){
    WinsrvGuard wg_;
    if (idx < 0 || idx >= g_win_n) return "";
    return g_win[idx].owner;
}

extern "C" int winsrv_focus_handle(void){
    return (g_focus >= 0 && g_focus < g_win_n) ? g_win[g_focus].handle : 0;
}

// M-063: headless probe for the drag gesture.  The acceptance test has to
// prove that a release OUTSIDE the window really ends the gesture -- the
// payload can no longer tell (that is the whole point of moving this into
// the kernel), so it asks the owner of the state instead.
//   out[0] source handle (0 = no session)   out[1..2] pointer x,y
//   out[3] live (ghost on screen)           out[4] armed
//   out[5] drop mailbox filled
extern "C" int winsrv_drag_probe(int* out){
    WinsrvGuard wg_;
    if (out){
        out[0] = g_drx.active ? g_drx.src : 0;
        out[1] = g_drx.x;
        out[2] = g_drx.y;
        out[3] = g_drx.live;
        out[4] = g_drx.active;
        out[5] = g_drx_drop.valid;
    }
    return g_drx.active ? 1 : 0;
}

/* M-063: the frame pump must run while a ghost is on screen.  An idle
 * desktop deliberately paints NOTHING (see gui_tick: "an idle desktop costs
 * zero repaints"), so without this a held drag would draw one frame and then
 * freeze -- the ghost has to be re-presented every frame it moves, and the
 * frame AFTER the release has to present the erased corner. */
extern "C" int winsrv_drag_live(void){
    return (g_drx.live || g_drx_redraw) ? 1 : 0;
}

// P2d: a live window's payload must be reaped even if its process never
// checks the queue -- the compositor asks here every frame.
extern "C" int winsrv_window_alive(void){ return g_win_n > 0; }

// P2d: how many windows `id` still owns (0 = the user closed them all --
// the scheduler reaps such a process before its next tick).
extern "C" int winsrv_owner_window_count(const char* id){
    WinsrvGuard wg_;
    if (!id || !id[0]) return 0;
    int n = 0;
    for (int i = 0; i < g_win_n; i++)
        if (px_eq(g_win[i].owner, id)) n++;
    return n;
}

/* M-061: per-instance window count.  The scheduler reaps a GUI process that
 * closed its OWN last window, which owner-wide counting cannot tell apart
 * once the same package runs twice. */
extern "C" int winsrv_instance_window_count(int inst){
    WinsrvGuard wg_;
    if (inst <= 0) return 0;
    int n = 0;
    for (int i = 0; i < g_win_n; i++)
        if (g_win[i].inst == inst) n++;
    return n;
}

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

// Diagnostics for the Stage 5 per-CPU proof.  `pkgcur <cpu> <id>` on the
// serial console sets one CPU's current row without running a payload; the
// smpstat line then shows that CPU0 and CPU1 hold different rows.  Real
// syscalls still set g_current from the CPU that executes user64_exec --
// this setter only makes the isolation observable from a headless console.
extern "C" const char* pkgexec_current_id(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) return "-";
    PkgRow* r = g_current_cpu[cpu];
    return (r && r->id[0]) ? r->id : "-";
}
extern "C" int pkgexec_set_current(int cpu, const char* id){
    if (cpu < 0 || cpu >= MAX_CPUS || !id) return -1;
    if (!g_reg_ready) pkgexec_init();
    if (!id[0] || id[0] == '-'){ g_current_cpu[cpu] = nullptr; return 0; }
    for (int i = 0; i < g_reg_n; i++){
        if (px_eq(id, g_reg[i].id)){ g_current_cpu[cpu] = &g_reg[i]; return 0; }
    }
    return -1;
}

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
//  Package run (P2d: launches through the scheduler; the synchronous
//  probe path stays as the fallback for bring-up payloads)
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

    // P2d: a package that is ALREADY a resident scheduler process gets
    // re-focused instead of double-started (one instance per package,
    // matching the shell's `pkgs run` semantics from P1b).
    for (int i = 0; i < SCHED_MAX; i++)
        if (g_sched[i].used && g_sched[i].row == p){
            px_puts("[K64-PKEXEC] already resident as pid ");
            px_putdec((unsigned long)(i + 1));
            px_puts("\n");
            return i + 1;
        }

    // P2d: `pkgs run` now launches through the SCHEDULER.  The payload's
    // first tick runs from the NEXT compositor frame (the console path
    // cannot tick the frame loop), and the payload is expected to adopt
    // the resident contract: SYS_EXIT per tick (yield), PROC_EXIT to
    // terminate.  Launching a foreground payload still works -- its
    // first real SYS_EXIT (not a yield) simply reaps it on the same
    // tick, so one-shot payloads behave as before, just asynchronously.
    winsrv_lock();                 // M-039: fresh window session per run
    w_close_owned(p->id);
    winsrv_unlock();
    long pid = pkg_sched_launch(p->id);
    if (pid >= 0) return pid;
    // Scheduler full/refused: fall back to the synchronous probe path so
    // `pkgs run` remains usable for bring-up payloads that never yield.
    px_puts("[K64-PKEXEC] scheduler refused (rc=");
    px_putdec((unsigned long)(-pid));
    px_puts("), running synchronously\n");

    // Interim: reuse the Stage 22 probe path verbatim (gate, mapping,
    // unwind).  user64_run_blob() hands back the payload's exit code, so
    // `pkgs run` reports what the program actually returned instead of a
    // placeholder -- the payload's serial markers stay the pixel-level
    // assertion surface, but rc is now a number a test can compare.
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

// Framebuffer access for NexSysStat and the root surface (GUI layer owns
// the real numbers and the backbuffer).
extern "C" int gui_screen_w(void);
extern "C" int gui_screen_h(void);
extern "C" uint32_t* gui_backbuffer(void);

// NEX_SYS_PROC_EXIT unwind (implemented in .attic64/user64.cpp; the
// scheduler block below also calls it through the tick return path).
extern "C" void user64_exit_request(long code) __attribute__((noreturn));
extern "C" void user64_set_exit_mode(int m);

// ---------------------------------------------------------------------
//  0x0100 package syscall segment (called from sys64_dispatch)
// ---------------------------------------------------------------------
extern "C" int64_t pkg_syscall(uint64_t nr, uint64_t a0, uint64_t a1,
                               uint64_t a2){
    // No package context -> the request cannot be attributed to a
    // manifest, so nothing in this segment may run.
    if (!g_current) return -(int64_t)NEX_EPERM;

    switch (nr){

    case NEX_SYS_FS_READ: {                   // 0x0141, P2h
        // Flat-name read from the SFS volume.  NOT fd-based: the v1 ABI
        // sketch promised fd semantics, but the kernel's only volume is a
        // read-only flat directory and every caller (file manager, text
        // viewer) wants "read this whole file".  Cap at 8 KiB per call.
        if (a0 < USER_BASE64 || a0 >= USER_LIMIT64) return -(int64_t)NEX_EFAULT;
        if (a1 < USER_BASE64 || a1 >= USER_LIMIT64) return -(int64_t)NEX_EFAULT;
        const char* name = (const char*)(uintptr_t)a0;
        int len = 0;
        while (len < 64 && name[len]) len++;       // SFS names are <= 20
        if (len <= 0 || len >= 64) return -(int64_t)NEX_EINVAL;
        if ((int)a2 <= 0 || (int)a2 > 8192) return -(int64_t)NEX_EINVAL;
        // copy the name into kernel memory first: kern_fs_read walks the
        // directory with the SAME user window mapped, but a plain copy is
        // cheaper to reason about than cross-space reads
        char kname[64];
        for (int i = 0; i <= len; i++) kname[i] = name[i];
        unsigned char* kbuf = kFsIo;   // shared 8 KiB staging buffer (M-062)
        int r = kern_fs_read(kname, kbuf, (int)a2);
        if (r <= 0) return r;                      // 0 = not found / empty
        unsigned char* ub = (unsigned char*)(uintptr_t)a1;
        for (int i = 0; i < r; i++) ub[i] = kbuf[i];
        return r;
    }

    case NEX_SYS_FS_LIST: {                   // 0x0145, P2h
        // a0 = user NexFileInfo*, a1 = max rows -> entry count.  The SFS
        // volume is one flat directory, so no path argument and no
        // recursion: every non-empty entry is a row.
        //
        // M-062: this used to demand NEX_CAP_SHELL, which NO application
        // package has (only the desktop shell does) -- so the file manager's
        // listing had always answered -EPERM and drawn "(卷为空)" over a
        // full volume.  The manifest cap that means "may enumerate a
        // directory" is FS_LIST, so ask for that.
        if (!(g_current->caps & NEX_CAP_FS_LIST)) return -(int64_t)NEX_EPERM;
        int max = (int)a1;
        if (max < 0) return -(int64_t)NEX_EINVAL;
        // max == 0 is a COUNT-ONLY probe (the Settings panel shows the
        // volume file count without copying rows): return the unclamped
        // total, touch no user memory.
        if (max == 0) return kern_fs_count();
        if (max > 64) max = 64;
        const uint64_t bytes = (uint64_t)max * sizeof(NexFileInfo);
        if (a0 < USER_BASE64 || a0 + bytes > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        NexFileInfo* out = (NexFileInfo*)(uintptr_t)a0;
        int total = kern_fs_count();
        if (total > max) total = max;
        for (int i = 0; i < total; i++){
            char kname[24];
            if (kern_fs_name(i, kname, (int)sizeof(kname)) < 0) break;
            NexFileInfo& d = out[i];
            int k = 0;
            for (; k < 23 && kname[k]; k++) d.name[k] = kname[k];
            for (; k < 24; k++) d.name[k] = 0;
            d.size = (uint32_t)kern_fs_size(kname);
            d.flags = 0;
        }
        return total;
    }

    case NEX_SYS_FS_OP: {                     // 0x0148, M-062
        // Volume-aware file operations for the file manager.  a0 is a
        // NexFsReq in user memory; everything else (paths, buffers) hangs
        // off that one struct because the segment only passes three slots.
        //
        if (a0 < USER_BASE64 || a0 + sizeof(NexFsReq) > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        NexFsReq* u = (NexFsReq*)(uintptr_t)a0;

        // Copy the scalar fields into kernel space first: the paths are
        // then copied under the same window, and no user write can retarget
        // the operation halfway through it.
        NexFsReq r;
        r.op   = u->op;
        r.vol  = u->vol;
        r.dvol = u->dvol;
        r.max  = u->max;
        r.len  = u->len;
        r.buf  = u->buf;
        int k = 0;
        for (; k < 63 && u->path[k]; k++) r.path[k] = u->path[k];
        r.path[k] = 0;
        if (u->path[k] != 0) return -(int64_t)NEX_EINVAL;   // unterminated
        for (k = 0; k < 63 && u->dst[k]; k++) r.dst[k] = u->dst[k];
        r.dst[k] = 0;
        if (u->dst[k] != 0) return -(int64_t)NEX_EINVAL;

        if (r.op < NEX_FSOP_VOLS || r.op > NEX_FSOP_COPY)
            return -(int64_t)NEX_EINVAL;

        // CAP: one check per op, against the capability that actually
        // governs it.  Mutations need FS_WRITE ("may change files"), reads
        // need FS_READ, enumeration needs FS_LIST.  A payload that only
        // carries FS_READ therefore cannot rename the user's files just
        // because it can call the same syscall number.
        {
            int mutating = (r.op == NEX_FSOP_WRITE || r.op == NEX_FSOP_DELETE ||
                            r.op == NEX_FSOP_MKDIR || r.op == NEX_FSOP_RENAME ||
                            r.op == NEX_FSOP_COPY);
            uint32_t need_cap = mutating ? NEX_CAP_FS_WRITE :
                                (r.op == NEX_FSOP_LIST) ? NEX_CAP_FS_LIST :
                                                          NEX_CAP_FS_READ;
            if (!(g_current->caps & need_cap)) return -(int64_t)NEX_EPERM;
        }
        if (r.op != NEX_FSOP_VOLS &&
            (r.vol < 0 || r.vol >= 3)) return -(int64_t)NEX_EINVAL;
        if (r.op == NEX_FSOP_COPY && (r.dvol < 0 || r.dvol >= 3))
            return -(int64_t)NEX_EINVAL;

        int rc = -(int64_t)NEX_EINVAL;

        /* M-065: the probe is what lazily mounts the data disk's FAT32
         * partition, and it used to run only under FSOP_VOLS -- any payload
         * that went straight to LIST/READ (the media player) saw the volume
         * as not mounted.  The probe is idempotent and cheap: when MKFS is
         * up the secondary channel provably has a disk, otherwise it reads
         * the boot disk's own MBR -- no spin-wait on a missing drive. */
        kfsv_probe();

        if (r.op == NEX_FSOP_VOLS){
            int max = r.max;
            if (max <= 0 || max > 8) return -(int64_t)NEX_EINVAL;
            const uint64_t bytes = (uint64_t)max * sizeof(NexFsVol);
            if (r.buf < USER_BASE64 || r.buf + bytes > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            kfsv_probe();
            NexFsVol* out = (NexFsVol*)(uintptr_t)r.buf;
            int n = 0;
            for (int v = 0; v < 3 && n < max; v++){
                char id[8];
                int mounted = 0, ro = 1, files = 0, kb = 0, free_kb = 0;
                if (!kfsv_vol_info(v, id, &mounted, &ro, &files, &kb, &free_kb))
                    mounted = 0;
                NexFsVol& d = out[n];
                for (int i = 0; i < 8; i++){ d.id[i] = 0; d.label[i] = 0; }
                for (int i = 0; i < 7 && id[i]; i++) d.id[i] = id[i];
                d.mounted  = (uint32_t)mounted;
                d.readonly = (uint32_t)ro;
                d.files    = (uint32_t)files;
                d.kb_total = (uint32_t)kb;
                n++;
            }
            rc = n;
        }
        else if (r.op == NEX_FSOP_LIST){
            int max = r.max;
            if (max <= 0 || max > 64) return -(int64_t)NEX_EINVAL;
            const uint64_t bytes = (uint64_t)max * sizeof(NexFileInfo);
            if (r.buf < USER_BASE64 || r.buf + bytes > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            int total = 0;
            int got = kfsv_list(r.vol, r.path, kKEnts, max, &total);
            if (got < 0) rc = got;
            else {
                NexFileInfo* out = (NexFileInfo*)(uintptr_t)r.buf;
                for (int i = 0; i < got; i++){
                    NexFileInfo& d = out[i];
                    int c = 0;
                    for (; c < 19 && kKEnts[i].name[c]; c++) d.name[c] = kKEnts[i].name[c];
                    for (; c < 24; c++) d.name[c] = 0;
                    d.size  = kKEnts[i].size;
                    d.flags = (kKEnts[i].type & 1u) ? NEX_FILEF_DIR : 0u;
                }
                rc = got;
            }
        }
        else if (r.op == NEX_FSOP_READ){
            int len = r.len;
            if (len <= 0 || len > (int)sizeof(kFsIo)) return -(int64_t)NEX_EINVAL;
            if (r.buf < USER_BASE64 || r.buf + (uint64_t)len > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            // M-064: `max` carries the BYTE OFFSET for READ (LIST uses it as
            // the item cap).  The 8 KiB staging buffer below is the only path
            // into a file, so anything bigger -- a 474 KiB clip, a model blob
            // -- is walked in chunks, and a chunk needs a start point.
            if (r.max < 0) return -(int64_t)NEX_EINVAL;
            int got = kfsv_read_at(r.vol, r.path, r.max, kFsIo, len);
            if (got < 0) rc = got;
            else {
                unsigned char* ub = (unsigned char*)(uintptr_t)r.buf;
                for (int i = 0; i < got; i++) ub[i] = kFsIo[i];
                rc = got;
            }
        }
        else if (r.op == NEX_FSOP_WRITE){
            int len = r.len;
            if (len < 0 || len > (int)sizeof(kFsIo)) return -(int64_t)NEX_EINVAL;
            if (r.buf < USER_BASE64 || r.buf + (uint64_t)len > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            const unsigned char* ub = (const unsigned char*)(uintptr_t)r.buf;
            for (int i = 0; i < len; i++) kFsIo[i] = ub[i];
            rc = kfsv_write(r.vol, r.path, kFsIo, len);
        }
        else if (r.op == NEX_FSOP_DELETE){
            rc = kfsv_delete(r.vol, r.path);
        }
        else if (r.op == NEX_FSOP_MKDIR){
            rc = kfsv_mkdir(r.vol, r.path);
        }
        else if (r.op == NEX_FSOP_RENAME){
            rc = kfsv_rename(r.vol, r.path, r.dst);
        }
        else if (r.op == NEX_FSOP_COPY){
            rc = kfsv_copy(r.vol, r.path, r.dvol,
                           r.dst[0] ? r.dst : r.path);
        }

        u->result = rc;
        serial_puts("[K64-FSOP] op=");
        serial_puts_dec(r.op);
        serial_puts(" vol=");
        serial_puts_dec(r.vol);
        serial_puts(" rc=");
        serial_puts_dec(rc);
        serial_puts("\n");
        return rc;
    }

    case NEX_SYS_PKG_LIST: {                  // 0x0170
        // a0 = user array of NexPkgInfo, a1 = max entries.
        if (!(g_current->caps & NEX_CAP_PKG_LIST)) return -(int64_t)NEX_EPERM;
        int max = (int)a1;
        if (max <= 0) return 0;
        // P2e: 16 * 176 B = 2816 B, still under one page.  The old cap of
        // 8 hid the new desktop applications from the shell's icon grid.
        if (max > 16) max = 16;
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
    case NEX_SYS_DRAG_OP: {                   // 0x0149, M-063
        // System-level drag and drop.  a0 = NexDragReq*.  The payload is
        // opaque to the kernel: vol/path/flags are carried, not interpreted.
        WinsrvGuard wg_;                      // M-039: drag state is table state
        if (a0 < USER_BASE64 || a0 + sizeof(NexDragReq) > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        NexDragReq* u = (NexDragReq*)(uintptr_t)a0;
        NexDragReq r;
        r.op    = u->op;
        r.win   = u->win;
        r.vol   = u->vol;
        r.flags = u->flags;
        r.x     = u->x;
        r.y     = u->y;
        r.result = 0;
        r.pad   = 0;
        for (int i = 0; i < 64; i++) r.path[i] = u->path[i];
        r.path[63] = 0;                       // never trust the caller here

        int rc = -(int64_t)NEX_EINVAL;

        if (r.op == NEX_DRAGOP_BEGIN){
            rc = w_drx_begin(r.win, r.vol, r.flags, r.path, r.x, r.y);
            serial_puts("[K64-DRAG] begin win=");
            serial_puts_dec(r.win);
            serial_puts(" vol=");
            serial_puts_dec(r.vol);
            serial_puts(" rc=");
            serial_puts_dec(rc);
            serial_puts("\n");
        }
        else if (r.op == NEX_DRAGOP_CANCEL){
            // Only the window that armed the gesture may abort it.
            if (!g_drx.active) rc = 0;
            else {
                WinsrvWin* w = w_by_handle(g_drx.src);
                if (!w || !px_eq(w->owner, g_current->id))
                    rc = -(int64_t)NEX_EPERM;
                else { drx_finish(g_drx.x, g_drx.y, 1); rc = 0; }
            }
        }
        else if (r.op == NEX_DRAGOP_DATA){
            // The target of NEX_EV_DROP asks what was dropped on it.
            if (!g_drx_drop.valid){
                rc = 0;
            } else {
                u->vol   = g_drx_drop.vol;
                u->flags = g_drx_drop.flags;
                u->win   = g_drx_drop.src;
                u->x     = g_drx_drop.x;      // SCREEN coordinates
                u->y     = g_drx_drop.y;
                for (int i = 0; i < 64; i++) u->path[i] = g_drx_drop.path[i];
                u->result = 1;
                rc = 1;
            }
            return rc;
        }
        else if (r.op == NEX_DRAGOP_STATE){
            rc = g_drx.live ? 1 : 0;
        }

        u->result = rc;
        return rc;
    }

    case NEX_SYS_AUDIO_PLAY: {                // 0x0160
        // a0 = user PCM frames, a1 = stereo frames, a2 = format (must be 0).
        //
        // The HDA driver owns the only DMA ring, so this is a straight
        // hand-off.  hda_play_pcm() copies the caller's frames into the
        // kernel ring, so a ring-3 pointer is safe: no user address ever
        // reaches the device.
        //
        // NON-BLOCKING (M-064).  The call returns the number of frames it
        // accepted, or -EAGAIN when the ring has no room yet.  The blocking
        // version cost the whole desktop its frame rate: one player tick held
        // the compositor for a full 100 ms chunk, which cut every app down to
        // about two scheduler slices per second.
        if (!(g_current->caps & NEX_CAP_AUDIO_PLAY))
            return -(int64_t)NEX_EPERM;
        if (!hda_available()) return -(int64_t)NEX_ENODEV;
        int frames = (int)a1;
        if (frames <= 0 || frames > 16384)   // 16384 * 4 = the 64 KiB ring
            return -(int64_t)NEX_EINVAL;
        uint64_t span = (uint64_t)frames * 4;         // 2 ch * 2 bytes
        if (a0 < USER_BASE64 || a0 + span > USER_LIMIT64){
            px_puts("[K64-AUDIO] bad user buffer refused\n");
            return -(int64_t)NEX_EFAULT;
        }
        int rc = hda_play_pcm((const int16_t*)(uintptr_t)a0, frames);
        if (rc > 0){
            px_puts("[K64-AUDIO] play frames=");
            px_putdec((unsigned long)rc);
            px_puts("\n");
            return (int64_t)rc;
        }
        return -(int64_t)NEX_EAGAIN;
    }

    case NEX_SYS_FRAME_HOLD: {                  // 0x013B
        // Keep the compositor producing frames while this process needs them
        // (media playback).  See abi_v1.h: the desktop is idle-throttled and a
        // resident package only ticks inside a frame, so without this a player
        // is ticked ~2x/s and can neither show 10 fps video nor refill audio.
        int owner = g_cur_sched_cpu[0] ? g_cur_sched_cpu[0] : 0;
        if (a0){
            if (!g_frame_hold || g_frame_hold_owner == owner){
                g_frame_hold = 1;
                g_frame_hold_owner = owner;
            }
            return 0;
        }
        if (g_frame_hold_owner == owner){
            g_frame_hold = 0;
            g_frame_hold_owner = 0;
        }
        return 0;
    }

    case NEX_SYS_WIN_CREATE: {                // 0x0120
        // a0 = title (user ptr), a1 = (h<<16)|w.  Capability: GUI_WINDOW.
        px_puts("[K64-WINSRV] WIN_CREATE entry\n");
        if (!g_current){
            px_puts("[K64-WINSRV] WIN_CREATE: g_current is NULL\n");
            return -(int64_t)NEX_EPERM;
        }
        px_puts("[K64-WINSRV] WIN_CREATE: caps=0x");
        // Print caps as hex digits
        uint32_t c = g_current->caps;
        for (int j = 7; j >= 0; j--){
            unsigned nib = (c >> (j * 4)) & 0xF;
            char ch = (nib < 10) ? '0' + nib : 'A' + (nib - 10);
            char s[2] = {ch, 0};
            px_puts(s);
        }
        px_puts("\n");
        if (!(g_current->caps & NEX_CAP_GUI_WINDOW)){
            px_puts("[K64-WINSRV] WIN_CREATE: no GUI_WINDOW\n");
            return -(int64_t)NEX_EPERM;
        }
        int w = (int)(a1 & 0xFFFF);
        int h = (int)((a1 >> 16) & 0xFFFF);
        if (w <= 0 || h <= 0 || w > 4096 || h > 4096){
            px_puts("[K64-WINSRV] WIN_CREATE: bad size w=");
            px_putdec((unsigned long)w); px_puts(" h="); px_putdec((unsigned long)h);
            px_puts("\n");
            return -(int64_t)NEX_EINVAL;
        }
        uint64_t len = (uint64_t)w * (uint64_t)h * 4u;
        if (len > (1u << 20)){
            px_puts("[K64-WINSRV] WIN_CREATE: size too large\n");
            return -(int64_t)NEX_ERANGE;  // 1 MiB cap
        }
        uint64_t tlo = a0;
        px_puts("[K64-WINSRV] WIN_CREATE: tlo="); px_putdec((unsigned long)tlo);
        px_puts(" BASE="); px_putdec((unsigned long)USER_BASE64);
        px_puts(" LIMIT="); px_putdec((unsigned long)USER_LIMIT64);
        px_puts(" TITLE_MAX="); px_putdec((unsigned long)WINSRV_TITLE_MAX);
        px_puts("\n");
        if (tlo < USER_BASE64 ||
            tlo + WINSRV_TITLE_MAX > USER_LIMIT64){
            px_puts("[K64-WINSRV] WIN_CREATE: bad title ptr tlo=");
            px_putdec((unsigned long)tlo);
            px_puts(" limit="); px_putdec((unsigned long)USER_LIMIT64);
            px_puts("\n");
            return -(int64_t)NEX_EFAULT;
        }
        // M-039 SMP: capacity + allocation stay OUTSIDE the table lock
        // (allocator calls are not allowed in a locked span); only the
        // record install is atomic (win_create_locked re-checks capacity).
        uint32_t* px = (uint32_t*)bigbuf_alloc((uint32_t)len);
        if (!px) return -(int64_t)NEX_ENOMEM;
        for (uint64_t i = 0; i < len / 4; i++) px[i] = 0x002A2A2Au;
        char ttl[WINSRV_TITLE_MAX];           // kernel copy for the log line
        px_copy(ttl, (const char*)(uintptr_t)tlo, sizeof(ttl));
        int cx = 0, cy = 0;
        long hnd = win_create_locked(px, w, h, ttl, &cx, &cy);
        if (hnd < 0){
            bigbuf_free(px);                  // table full: do not leak
            px_puts("[K64-WINSRV] WIN_CREATE: too many windows\n");
            return (int64_t)hnd;
        }
        px_puts("[K64-WINSRV] win_create ");
        px_puts(ttl);
        px_puts(" ");
        px_putdec((unsigned long)w); px_puts("x"); px_putdec((unsigned long)h);
        px_puts(" at "); px_putdec((unsigned long)cx); px_puts(",");
        px_putdec((unsigned long)cy);
        px_puts(" -> handle "); px_putdec((unsigned long)hnd);
        px_puts("\n");
        return hnd;                           // stable 1-based id
    }

    case NEX_SYS_WIN_DESTROY: {               // 0x0121
        WinsrvGuard wg_;
        WinsrvWin* wp = w_by_handle((int)a0);
        if (!wp) return -(int64_t)NEX_ESTALE;
        if (!px_eq(wp->owner, g_current->id))
            return -(int64_t)NEX_EPERM;       // not your window
        w_destroy((int)(wp - g_win));
        return 0;
    }

    case NEX_SYS_SURFACE_BLIT: {              // 0x0123
        // a0 = win handle, a1 = packed (x|y<<12|w<<24|h<<36), a2 = src pixels
        WinsrvGuard wg_;
        return w_blit_at((int)a0, a1, (uint64_t)a2);
    }

    case NEX_SYS_SURFACE_ATTACH: {            // 0x0124
        // a0 = win, a1 = user pixel buffer, a2 = packed (w | h<<16).
        // The buffer stays in the caller's space; COMMIT copies out of it.
        WinsrvGuard wg_;
        return w_attach((int)a0, a1, a2);
    }

    case NEX_SYS_SURFACE_COMMIT:              // 0x0125
        // a0 = win, a1 = packed dest rect (x|y<<12|w<<24|h<<36).
        // Source is the attached buffer's top-left, w x h of the rect.
        {
            WinsrvGuard wg_;
            WinsrvWin* wp = w_by_handle((int)a0);
            if (!wp) return -(int64_t)NEX_ESTALE;
            if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
            return w_commit(*wp, a1);
        }

    case NEX_SYS_EV_POLL: {                   // 0x0130
        // a0 = user array of NexEv, a1 = max.  Non-blocking drain; events
        // are injected by the desktop's input hooks (device polling moves
        // into this handler once the kernel exposes a poll hook).
        WinsrvGuard wg_;                      // M-039: ring drains are atomic
        if (!(g_current->caps & NEX_CAP_EV_INPUT)) return -(int64_t)NEX_EPERM;
        // P2c: the SHELL package polls the ROOT surface queue.  It owns
        // no regular windows, so every poll it makes is a root poll --
        // no sentinel argument needed.  Owner checks are trivial: only
        // one package may hold NEX_CAP_SHELL and the queue is global.
        if (g_current->caps & NEX_CAP_SHELL){
            int max2 = (int)a1;
            if (max2 <= 0) return 0;
            if (max2 > 8) max2 = 8;
            uint64_t span2 = (uint64_t)max2 * sizeof(NexEv);
            if (a0 < USER_BASE64 || a0 + span2 > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            NexEv* out2 = (NexEv*)(uintptr_t)a0;
            int k2 = 0;
            while (k2 < max2 && g_root.ev_head != g_root.ev_tail){
                out2[k2++] = g_root.evq[g_root.ev_head];
                g_root.ev_head = (g_root.ev_head + 1) % WINSRV_EVQ;
            }
            return k2;
        }
        // M-064: match the INSTANCE, not just the owner.
        //
        // Every instance of one package carries the same owner id, so the
        // old owner-only test let the FIRST instance drain the FOCUSED
        // instance's queue during its own tick: keystrokes aimed at the
        // front-most window were consumed by the oldest one.  That is the
        // "focus follows the first launch" symptom exactly.
        //
        // The queue to drain is the CALLER's own window whether or not it
        // holds focus.  Hover motion is pushed to the window under the
        // pointer, while key/button events only ever land in the focused
        // window, so a non-focused instance simply finds no key events --
        // no extra filter needed.
        WinsrvWin* wp = 0;
        for (int i = 0; i < g_win_n; i++){
            WinsrvWin& c = g_win[i];
            if (c.desktop != g_active_desktop) continue;
            if (!px_eq(c.owner, g_current->id)) continue;
            if (c.inst != g_cur_inst) continue;
            if (i == g_focus){ wp = &c; break; }   // prefer the focused one
            if (!wp) wp = &c;
        }
        if (!wp) return 0;
        WinsrvWin& w = *wp;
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
        WinsrvGuard wg_;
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
        winsrv_lock();
        WinsrvWin* wp = w_by_handle(handle);
        if (!wp){ winsrv_unlock(); return -(int64_t)NEX_ESTALE; }
        if (!px_eq(wp->owner, g_current->id)){
            winsrv_unlock();
            return -(int64_t)NEX_EPERM;
        }
        int idx = (int)(wp - g_win);
        w_raise(idx);
        g_focus = g_win_n - 1;
        winsrv_unlock();
        px_puts("[K64-WINSRV] focus win ");
        px_putdec((unsigned long)handle);
        px_puts("\n");
        return 0;
    }

    case NEX_SYS_WIN_MOVE: {                  // 0x0127
        // a0 = handle, a1 = (y<<16)|x.  Own window only, clamped so the
        // frame stays reachable.
        int handle = (int)a0;
        winsrv_lock();
        WinsrvWin* wp = w_by_handle(handle);
        if (!wp){ winsrv_unlock(); return -(int64_t)NEX_ESTALE; }
        if (!px_eq(wp->owner, g_current->id)){
            winsrv_unlock();
            return -(int64_t)NEX_EPERM;
        }
        int nx = (int)(a1 & 0xFFFF);
        int ny = (int)((a1 >> 16) & 0xFFFF);
        if (nx < WINSRV_BW) nx = WINSRV_BW;
        if (ny < WINSRV_TB + 2) ny = WINSRV_TB + 2;
        wp->x = nx; wp->y = ny;
        winsrv_unlock();
        px_puts("[K64-WINSRV] move win ");
        px_putdec((unsigned long)handle);
        px_puts(" to ");
        px_putdec((unsigned long)nx);
        px_puts(",");
        px_putdec((unsigned long)ny);
        px_puts("\n");
        return 0;
    }

    case NEX_SYS_SURFACE_ROOT: {              // 0x0128, SHELL only
        // a0 = user buffer holding a w*h pixel rect, a1 = packed
        //     x | y<<12 | w<<24 | h<<36   (same packing as SURFACE_BLIT)
        // The shell never holds a full-screen buffer (3.7 MiB > the 2 MiB
        // user window), so it commits BANDS.  Bands go STRAIGHT into the
        // retained backbuffer: the legacy desktop layer no longer paints
        // (repaint_desk = false in shell mode), so the backbuffer keeps
        // the shell's background between frames, and a second 3.7 MiB
        // kernel copy would drain the <32 MiB low-frame pool that
        // user-space page tables are allocated from.
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        int x  = (int)(a1 & 0xFFF);
        int y  = (int)((a1 >> 12) & 0xFFF);
        int bw = (int)((a1 >> 24) & 0xFFF);
        int bh = (int)((a1 >> 36) & 0xFFF);
        if (bw <= 0 || bh <= 0) return -(int64_t)NEX_EINVAL;
        int sw = gui_screen_w(), sh = gui_screen_h();
        uint32_t* bb = gui_backbuffer();
        if (sw <= 0 || sh <= 0 || !bb) return -(int64_t)NEX_EAGAIN;
        // clip to the screen
        if (x < 0 || y < 0 || x + bw > sw || y + bh > sh)
            return -(int64_t)NEX_EINVAL;
        uint64_t len = (uint64_t)bw * (uint64_t)bh * 4u;
        if (len > (8u << 20)) return -(int64_t)NEX_ERANGE;  // 8 MiB cap
        if (a0 < USER_BASE64 || a0 + len > USER_LIMIT64){
            px_puts("[K64-WINSRV] root: bad user pointer refused\n");
            return -(int64_t)NEX_EFAULT;
        }
        const uint32_t* src = (const uint32_t*)(uintptr_t)a0;
        // M-039 SMP: only the damage bookkeeping below goes under the
        // table lock.  The band copy touches the retained backbuffer,
        // which the frame loop itself only ever drives from one core
        // (the shell tick and the composite are sequential phases of the
        // SAME BSP frame loop), so the copy needs no cross-core
        // exclusion -- holding the table lock for megabytes of copying
        // would just starve the other core for no safety gain.
        for (int r = 0; r < bh; r++){
            uint32_t* d = bb + (uint64_t)(y + r) * sw + x;
            const uint32_t* s = src + (uint64_t)r * bw;
            for (int c = 0; c < bw; c++) d[c] = s[c];
        }
        winsrv_lock();
        if (!g_root.live){ g_root.dx0 = x; g_root.dy0 = y;
                           g_root.dx1 = x + bw; g_root.dy1 = y + bh; }
        else {
            if (x < g_root.dx0) g_root.dx0 = x;
            if (y < g_root.dy0) g_root.dy0 = y;
            if (x + bw > g_root.dx1) g_root.dx1 = x + bw;
            if (y + bh > g_root.dy1) g_root.dy1 = y + bh;
        }
        g_root.w = sw; g_root.h = sh;
        g_root.live = 1;
        winsrv_unlock();
        return 0;
    }

    case NEX_SYS_PKG_RUN: {                   // 0x0181, SHELL only
        // a0 = user ptr to a NUL-terminated package id.  The request is
        // DEFERRED: it is recorded here and pkg_shell_tick() hands it to
        // the SCHEDULER (pkg_sched_launch) after the shell's current
        // tick has unwound -- the process becomes resident and is ticked
        // from the next compositor frame on.  Running the package
        // synchronously INSIDE the shell's own syscall would nest a
        // second user64_exec() on top of the shell's still-pending
        // ring-3 frame -- the unwinding (setjmp/longjmp + CR3 swaps +
        // RSP0 stack reuse) is exactly the kind of state mixing that
        // produced a #GP in pkg_syscall's epilogue.
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        uint64_t lo = a0;
        if (lo < USER_BASE64 || lo + PKGEXEC_ID_MAX > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        px_copy(g_pkg_req, (const char*)(uintptr_t)lo, sizeof(g_pkg_req));
        g_pkg_req[PKGEXEC_ID_MAX - 1] = 0;
        if (!g_pkg_req[0]) return -(int64_t)NEX_EINVAL;
        g_pkg_req_multi = (a1 & 1ull) ? 1 : 0;
        px_puts("[K64-PKGP] launch request: ");
        px_puts(g_pkg_req);
        px_puts(g_pkg_req_multi ? " (new instance, deferred)\n"
                                : " (deferred to scheduler)\n");
        return 0;
    }

    case NEX_SYS_PROC_EXIT: {                 // 0x0182: leave the scheduler
        // Cooperative exit of a RESIDENT process with a payload-chosen
        // code.  The unwind is the normal user64_exit_request() trip;
        // the scheduler reaps the slot when the tick returns.  A process
        // running in the foreground (shell tick / `pkgs run` fallback)
        // is its own exit -- the same unwind works there too.
        user64_exit_request((long)(int64_t)a0);
        /* not reached */
    }

    case NEX_SYS_PROC_MODE:                   // 0x0183: am I scheduled?
        // a0 = optional out pointer for the scheduler tick count.
        // Returns 1 when the CALLER is a resident scheduler process
        // (its SYS_EXIT is a yield), 0 for a foreground run (its
        // SYS_EXIT is a real exit).  A payload written for both worlds
        // branches on this once at startup.
        if (a0){
            if (a0 < USER_BASE64 || a0 + sizeof(uint32_t) > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            SchedProc* sp = sched_of_current();
            *(uint32_t*)(uintptr_t)a0 = sp ? sp->ticks : 0;
        }
        // Adopting the resident contract IS the mode switch: from this
        // point on, THIS process's SYS_EXIT is a yield (longjmp 2 ->
        // tick returns -2) instead of a real exit.  One-shot payloads
        // never call PROC_MODE, so their SYS_EXIT stays a real exit and
        // the tick reaps them -- arming every tick unconditionally made
        // one-shot payloads loop forever (re-run from entry every frame,
        // leaking one window per pass).  Foreground runs return 0 and
        // are NOT armed (their SYS_EXIT must stay a real exit).
        if (sched_of_current()){
            user64_set_exit_mode(1);
            return 1;
        }
        return 0;

    case NEX_SYS_LXGUEST: {                   // 0x0184: boot the Linux guest
        // No argument: the kernel already knows which image to load (the
        // secondary-master disk carries the bzImage).  Recorded, not
        // executed -- pkg_shell_tick() starts it once this tick has fully
        // unwound.  VM_GUEST is required: taking the machine away from every
        // other process is a privilege, not something a stray package gets
        // by calling a number.
        if (!g_current) return -(int64_t)NEX_EPERM;
        if (!(g_current->caps & NEX_CAP_VM_GUEST)){
            px_puts("[K64-PKGP] LXGUEST: no VM_GUEST capability\n");
            return -(int64_t)NEX_EPERM;
        }
        if (g_lx_req){
            px_puts("[K64-PKGP] linux-guest launch already pending\n");
            return 0;
        }
        g_lx_req = 1;
        px_puts("[K64-PKGP] linux-guest launch requested (deferred)\n");
        return 0;
    }

    case NEX_SYS_STAT: {                      // 0x0180
        // a0 = user ptr to NexSysStat.  What THIS layer genuinely knows:
        // window and package counts, bigbuf spans/pages.  Deliberately
        // no fake "uptime" or "free memory" -- those need a timer and a
        // PMM free-list walk that nothing upstream consumes yet.
        WinsrvGuard wg_;
        if (a0 < USER_BASE64 || a0 + sizeof(NexSysStat) > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        NexSysStat* o = (NexSysStat*)(uintptr_t)a0;
        o->windows_live = g_win_n;
        o->focus_handle = (g_focus >= 0) ? g_win[g_focus].handle : 0;
        o->packages     = g_reg_n;
        bigbuf_stats(&o->buf_spans, &o->buf_pages);
        o->screen_w = (uint32_t)(gui_screen_w() > 0 ? gui_screen_w() : 0);
        o->screen_h = (uint32_t)(gui_screen_h() > 0 ? gui_screen_h() : 0);
        o->procs     = (uint32_t)pkg_sched_count();   // P2d: live processes
        o->sched_ticks = pkg_sched_ticks();           // P2d: round-robins done
        return 0;
    }

    // ---- P2e: clock / virtual desktops / virtual WiFi -----------------
    case NEX_SYS_TIME: {                      // 0x0131
        if (a0 < USER_BASE64 || a0 + sizeof(NexTime) > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        NexTime* t = (NexTime*)(uintptr_t)a0;
        t->year    = cmos_year();
        t->month   = cmos_bcd(0x08);
        t->day     = cmos_bcd(0x07);
        t->hour    = cmos_bcd(0x04);
        t->minute  = cmos_bcd(0x02);
        t->second  = cmos_bcd(0x00);
        t->weekday = cmos_bcd(0x06);
        t->pad     = 0;
        return 0;
    }

    case NEX_SYS_DESKTOP_GET:                 // 0x0132
        return (int64_t)winsrv_desktop_get();

    case NEX_SYS_DESKTOP_SET:                 // 0x0133, shell only
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        return (int64_t)winsrv_desktop_set((int)a0);

    case NEX_SYS_WIN_SET_DESKTOP: {           // 0x0135
        if (!(g_current->caps & NEX_CAP_GUI_WINDOW)) return -(int64_t)NEX_EPERM;
        WinsrvWin* wp = w_by_handle((int)a0);
        if (!wp) return -(int64_t)NEX_ESTALE;
        if (!px_eq(wp->owner, g_current->id)) return -(int64_t)NEX_EPERM;
        return (int64_t)winsrv_set_window_desktop((int)a0, (int)a1);
    }

    case NEX_SYS_WIN_LIST: {                  // 0x0136, shell only
        // a0 = user NexWinInfo*, a1 = max rows -> live window count.
        // The shell uses this to draw taskbar buttons; only the shell
        // (the one package with NEX_CAP_SHELL) may enumerate windows.
        WinsrvGuard wg_;                      // M-039: consistent snapshot
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        int max = (int)a1;
        if (max <= 0) return 0;
        if (max > WINSRV_MAX_WINDOWS) max = WINSRV_MAX_WINDOWS;
        const uint64_t bytes = (uint64_t)max * sizeof(NexWinInfo);
        if (a0 < USER_BASE64 || a0 + bytes > USER_LIMIT64)
            return -(int64_t)NEX_EFAULT;
        NexWinInfo* out = (NexWinInfo*)(uintptr_t)a0;
        int n = 0;
        for (int i = 0; i < g_win_n && n < max; i++){
            WinsrvWin& w = g_win[i];
            // P2g: minimized windows ARE listed so the taskbar can offer a
            // restore button; only other desktops are filtered out.
            if (w.desktop != g_active_desktop) continue;
            NexWinInfo& d = out[n];
            d.handle  = w.handle;
            d.desktop = (uint32_t)w.desktop;
            d.x = w.x; d.y = w.y; d.w = w.w; d.h = w.h;
            px_copy(d.owner, w.owner, sizeof(d.owner));
            px_copy(d.title, w.title, sizeof(d.title));
            d.flags = 0;
            if (w.minimized) d.flags |= NEX_WINF_MINIMIZED;
            else if (i == g_focus) d.flags |= NEX_WINF_FOCUSED;
            d.pad = 0;
            n++;
        }
        return n;
    }

    case NEX_SYS_WIN_ACTIVATE: {              // 0x0137, shell only
        // a0 = handle.  Taskbar buttons must raise any package's window,
        // so this is deliberately SHELL-only (WIN_FOCUS stays owner-only).
        WinsrvGuard wg_;
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        WinsrvWin* wp = w_by_handle((int)a0);
        if (!wp) return -(int64_t)NEX_ESTALE;
        // P2g: a minimized taskbar button restores instead of just
        // focusing an invisible window.
        if (wp->minimized) return (int64_t)winsrv_restore((int)a0);
        int target = wp->desktop;
        if (target != g_active_desktop){
            int r = winsrv_desktop_set(target);
            if (r < 0) return r;
        }
        wp = w_by_handle((int)a0);            // desktop switch may re-sort
        if (!wp) return -(int64_t)NEX_ESTALE;
        int idx = (int)(wp - g_win);
        int handle_saved = wp->handle;        // w_raise shifts the record
        w_raise(idx);
        g_focus = g_win_n - 1;
        px_puts("[K64-WINSRV] activate win ");
        px_putdec((unsigned long)handle_saved);
        px_puts(" desktop ");
        px_putdec((unsigned long)target);
        px_puts("\n");
        return 0;
    }

    case NEX_SYS_WIN_MINIMIZE:                // 0x0138, shell only
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        return (int64_t)winsrv_minimize((int)a0);

    case NEX_SYS_WIN_RESTORE:                 // 0x0139, shell only
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        return (int64_t)winsrv_restore((int)a0);

    case NEX_SYS_WIN_CLOSE:                   // 0x013A, shell only
        // The owner-only twin (WIN_DESTROY) is not enough for a taskbar:
        // the shell must close the window whose button the user pressed.
        if (!(g_current->caps & NEX_CAP_SHELL)) return -(int64_t)NEX_EPERM;
        return (int64_t)winsrv_close_handle((int)a0);

    case NEX_SYS_WIFI: {                      // 0x0134
        switch ((int)a0){
        case NEX_WIFI_CMD_GET: {
            if (a1 < USER_BASE64 || a1 + sizeof(NexWifiInfo) > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            NexWifiInfo* o = (NexWifiInfo*)(uintptr_t)a1;
            o->state = (uint32_t)g_wifi.state;
            o->rssi  = g_wifi.rssi;
            px_copy(o->ssid, g_wifi.ssid, sizeof(o->ssid));
            const char* ip = net_ip_str();
            px_copy(o->ip, ip ? ip : "0.0.0.0", sizeof(o->ip));
            o->channel = g_wifi.channel;
            o->flags   = g_wifi.flags;
            return 0;
        }
        case NEX_WIFI_CMD_SCAN: {
            int max = (int)a2;
            if (max <= 0) return 0;
            if (max > 4) max = 4;
            uint64_t span = (uint64_t)max * sizeof(NexWifiAp);
            if (a1 < USER_BASE64 || span > 4096 || a1 + span > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            NexWifiAp* out = (NexWifiAp*)(uintptr_t)a1;
            int k = 0;
            for (; k < max && k < 2; k++){
                px_copy(out[k].ssid, WIFI_AP_SSID[k], sizeof(out[k].ssid));
                out[k].rssi  = WIFI_AP_RSSI[k];
                out[k].flags = NEX_WIFI_AP_EMULATED;
                out[k].pad   = 0;
            }
            return k;
        }
        case NEX_WIFI_CMD_CONNECT: {
            if (!(g_current->caps & NEX_CAP_NET_TCP)) return -(int64_t)NEX_EPERM;
            int n = (int)a2;
            if (n <= 0 || n >= 32) return -(int64_t)NEX_EINVAL;
            if (a1 < USER_BASE64 || a1 + (uint64_t)n > USER_LIMIT64)
                return -(int64_t)NEX_EFAULT;
            char tmp[32];
            for (int i = 0; i < n; i++) tmp[i] = ((const char*)(uintptr_t)a1)[i];
            tmp[n] = 0;
            int ap = wifi_known(tmp, n);
            if (ap < 0) return -(int64_t)NEX_ENOENT;
            for (int i = 0; i < 32; i++) g_wifi.ssid[i] = 0;
            for (int i = 0; i <= n; i++) g_wifi.ssid[i] = tmp[i];
            g_wifi.state = NEX_WIFI_CONNECTING;
            g_wifi.connect_ticks = 0;
            g_wifi.rssi = WIFI_AP_RSSI[ap];
            px_puts("[K64-WIFI] connecting ");
            px_puts(g_wifi.ssid);
            px_puts("\n");
            return 0;
        }
        case NEX_WIFI_CMD_DISCONNECT:
            g_wifi.state = NEX_WIFI_OFF;
            g_wifi.ssid[0] = 0;
            px_puts("[K64-WIFI] disconnected\n");
            return 0;
        default:
            return -(int64_t)NEX_EINVAL;
        }
    }

    default:
        return -(int64_t)NEX_ENOSYS;
    }
}

// ---- P2e: serial-console doors for the headless harness ---------------
//  Mirrors `pkgs drag`: headless QEMU has no PS/2 keyboard/mouse, so the
//  same kernel state the GUI hotkeys drive is reachable from COM1.
static int px_atoi(const char* s){
    int sign = 1, v = 0;
    if (*s == '-'){ sign = -1; s++; }
    while (*s >= '0' && *s <= '9'){ v = v * 10 + (*s - '0'); s++; }
    return v * sign;
}

extern "C" void pkg_desktop_serial(const char* args){
    if (!args || !args[0]){
        px_puts("[K64-DESKTOP] active=");
        px_putdec((unsigned long)g_active_desktop);
        px_puts(" count=");
        px_putdec((unsigned long)NEX_DESKTOP_COUNT);
        px_puts("\n");
        return;
    }
    int r = winsrv_desktop_set(px_atoi(args));
    px_puts("[K64-DESKTOP] set rc=");
    px_putdec((unsigned long)(r < 0 ? -r : r));
    px_puts("\n");
}

extern "C" void pkg_wifi_serial(const char* args){
    if (args && args[0] == 'o' && args[1] == 'n'){
        for (int i = 0; i < 32; i++) g_wifi.ssid[i] = 0;
        for (int i = 0; WIFI_AP_SSID[0][i] && i < 31; i++)
            g_wifi.ssid[i] = WIFI_AP_SSID[0][i];
        g_wifi.rssi = WIFI_AP_RSSI[0];
        g_wifi.state = NEX_WIFI_CONNECTING;
        g_wifi.connect_ticks = 0;
        px_puts("[K64-WIFI] connecting ");
        px_puts(g_wifi.ssid);
        px_puts("\n");
        return;
    }
    if (args && args[0] == 'o' && args[1] == 'f'){
        g_wifi.state = NEX_WIFI_OFF;
        g_wifi.ssid[0] = 0;
        px_puts("[K64-WIFI] disconnected\n");
        return;
    }
    px_puts("[K64-WIFI] state=");
    px_putdec((unsigned long)g_wifi.state);
    px_puts(" ssid=");
    px_puts(g_wifi.ssid[0] ? g_wifi.ssid : "(none)");
    px_puts(" ip=");
    px_puts(net_ip_str());
    px_puts(" rssi=");
    px_putdec((unsigned long)(g_wifi.rssi < 0 ? -g_wifi.rssi : g_wifi.rssi));
    px_puts("\n");
}

extern "C" void pkg_time_serial(void){
    px_puts("[K64-TIME] ");
    px_putdec((unsigned long)cmos_year());
    px_puts("-"); px_putdec(cmos_bcd(0x08));
    px_puts("-"); px_putdec(cmos_bcd(0x07));
    px_puts(" "); px_putdec(cmos_bcd(0x04));
    px_puts(":"); px_putdec(cmos_bcd(0x02));
    px_puts(":"); px_putdec(cmos_bcd(0x00));
    px_puts("\n");
}

// ---------------------------------------------------------------------
//  Resident ring-3 desktop shell (P2c) + process scheduler (P2d)
// ---------------------------------------------------------------------
//  The compositor calls pkg_shell_tick() once per frame (see
//  gui_legacy.cpp render_all).  First call loads and maps the shell
//  payload (resident slot 0); every call runs ONE tick of it -- the
//  payload draws the desktop into its buffer, commits it via
//  SURFACE_ROOT, drains its events and returns.  g_current is set for
//  the duration so the shell's syscalls attribute correctly, and
//  cleared afterwards.
//
//  A boot failure is latched: a missing or broken shell blob must not
//  turn every frame into a retry storm -- the compositor falls back to
//  the legacy desktop layers and the serial log says why.
extern "C" int  user64_res_alloc(void);
extern "C" int  user64_res_map(int slot, const char* name);
extern "C" long user64_res_tick(int slot);
// Kernel clock (kernel64.cpp): one monotonic counter, hardware-driven when the
// boot probe measured deliverable interrupts, frame-driven otherwise.
extern "C" uint64_t nexos_tick_count(void);
extern "C" uint32_t nexos_tick_is_hardware(void);
extern "C" void     nexos_tick_software(void);
// Per-process kernel stack: update TSS.RSP0 to the given process's stack top.
// The IRQ entry stub uses this to know where to push the interrupted frame.
extern "C" void user64_set_tss_rsp0(uint64_t kstack_top);
extern "C" void user64_shell_set_tss_rsp0(void);
extern "C" void user64_res_free(int slot);
extern "C" int  user64_res_live(int slot);
extern "C" int  user64_shell_boot(const char* entry);
extern "C" long user64_shell_tick(void);
// kernel64.cpp: boot the Linux guest from a package request (NEX_SYS_LXGUEST).
// Returns when the guest powers off; one shot per session.
extern "C" void nexos_lx_guest_request(void);
extern "C" void user64_shell_teardown(void);
extern "C" void user64_set_exit_quiet(int q);
extern "C" void user64_set_exit_mode(int m);
extern "C" void user64_exit_request(long code) __attribute__((noreturn));

static PkgRow* g_shell_row    = nullptr;
static int     g_shell_booted = 0;
static int     g_shell_failed = 0;

// =====================================================================
//  Process scheduler (P2d)
// ---------------------------------------------------------------------
//  The synchronous model (one package runs to completion, windows
//  outlive it) is replaced by a simple round-robin of RESIDENT ring-3
//  processes.  Each scheduler process owns one user64 resident slot
//  (its own address space; slot 0 is the shell's) and gets ONE
//  user64_exec() round trip per frame:
//
//    * The payload's SYS_EXIT ends the tick.  When the scheduler glue
//      armed g_exit_mode, that EXIT is a YIELD -- user64_exec returns
//      the -2 sentinel and the slot stays live for the next frame.
//    * A payload that REALLY wants out calls NEX_SYS_PROC_EXIT, which
//      unwinds with a normal exit code and the scheduler reaps the slot
//      (space freed, windows closed).
//    * A payload that exits with a plain SYS_EXIT while scheduled (a
//      payload written for the foreground model) also terminates it --
//      `rc >= 0 || rc < -2` reaps.  Only -2 keeps it alive.
//
//  Round-robin, not concurrency: the kernel is fully polled and there
//  is one ring-3 trip at a time, so a frame loop that ticks the shell
//  first and then every live process gives cooperative multitasking
//  with honest isolation (each process has its own CR3).
//  (SCHED_MAX / struct SchedProc / g_sched live above pkg_syscall.)

// Launch a package as a RESIDENT scheduler process.  Failure returns a
// negative NEX_E*; success returns the process id (1-based).
//
// allow_multi = 0 keeps the historical shell semantics (`pkgs run` on a
// package that is already resident REFOCUSES it instead of starting a
// second copy).  allow_multi = 1 starts a genuinely separate process: the
// caller (the desktop shell, on an icon tap) asked for another window, and
// every instance gets its own address space, its own kernel stack and its
// own winsrv window set.
// Shared install path: register a freshly-mapped resident slot as a
// scheduler process.  `p` is the identity row (registry entry, or the
// synthetic blob row built by pkg_sched_launch_blob).
static long sched_install(PkgRow* p, int allow_multi){
    if (!p) return -(long)NEX_EINVAL;
    if (!allow_multi){
        for (int i = 0; i < SCHED_MAX; i++)
            if (g_sched[i].used && g_sched[i].row == p) return -(long)NEX_EEXIST;
    }
    int free_idx = -1;
    for (int i = 0; i < SCHED_MAX; i++)
        if (!g_sched[i].used){ free_idx = i; break; }
    if (free_idx < 0) return -(long)NEX_EAGAIN;

    int slot = user64_res_alloc();
    if (slot < 0) return -(long)NEX_EAGAIN;
    // Slot 0 belongs to the GUI shell payload -- but ONLY while the shell is
    // actually resident.  On a `-vga none` headless text-shell boot the shell
    // blob never boots (user64_shell_boot runs from pkg_shell_tick, which the
    // GUI frame loop drives), so g_res_live[0] is 0 and slot 0 is an ordinary
    // free slot: refusing it here made the FIRST `spawn64` fail with EAGAIN
    // while the second one succeeded (observed: spin64a FAILED rc=11,
    // spin64b pid=1).  Gate on g_shell_booted, not on the slot number.
    if (slot == 0 && g_shell_booted) return -(long)NEX_EAGAIN;
    if (user64_res_map(slot, p->entry) != 0){
        user64_res_free(slot);
        return -(long)NEX_ENOMEM;
    }
    // Allocate a private kernel stack for this process.  The IRQ entry stub
    // (k64_irq_common) saves the interrupted context on the TSS.RSP0 stack.
    // If multiple processes share the same RSP0, a preempted process's kernel
    // frame gets clobbered by the next process's interrupt.
    uint8_t* kstk = (uint8_t*)kmalloc(16384);
    if (!kstk){
        user64_res_free(slot);
        return -(long)NEX_ENOMEM;
    }
    uint64_t kstk_top = ((uint64_t)(uintptr_t)kstk + 16384) & ~15ull;
    g_sched[free_idx].used            = 1;
    g_sched[free_idx].slot            = slot;
    g_sched[free_idx].row             = p;
    g_sched[free_idx].ticks           = 0;
    g_sched[free_idx].kstack_base     = (uint64_t)(uintptr_t)kstk;
    g_sched[free_idx].kstack_top      = kstk_top;
    g_sched[free_idx].preempt_ctx_ptr = 0;

    // Stage 5: place the new process on the least-loaded CPU's runqueue and
    // wake that CPU with a RESCHED IPI.  Single-core boots stay on rq0 and
    // never send an IPI, so the known-good path is unchanged.
    int target_cpu = smp_rq_pick_target(free_idx);
    if (target_cpu < 0 || target_cpu >= MAX_CPUS) target_cpu = 0;
    g_sched[free_idx].cpu = target_cpu;
    if (smp_rq_push(target_cpu, free_idx) != 0){
        target_cpu = 0;
        g_sched[free_idx].cpu = target_cpu;
        smp_rq_push(target_cpu, free_idx);
    }
    if (g_ncpus > 1 && target_cpu > 0 && g_cpu[target_cpu].present)
        smp_send_resched((uint8_t)g_cpu[target_cpu].apic_id);

    px_puts("[K64-SCHED] launch ");
    px_puts(p->id);
    px_puts(" pid=");
    px_putdec((unsigned long)(free_idx + 1));
    px_puts(" slot=");
    px_putdec((unsigned long)slot);
    px_puts(allow_multi ? " (new instance)\n" : "\n");
    return free_idx + 1;
}

static long pkg_sched_launch_impl(const char* id, int allow_multi){
    if (!id || !id[0]) return -(long)NEX_EINVAL;
    if (!g_reg_ready) pkgexec_init();
    PkgRow* p = nullptr;
    for (int i = 0; i < g_reg_n; i++)
        if (px_eq(id, g_reg[i].id)){ p = &g_reg[i]; break; }
    if (!p) return -(long)NEX_ENOENT;
    if (p->runtime != NEX_RUNTIME_NATIVE) return -(long)NEX_ENOSYS;
    return sched_install(p, allow_multi);
}

extern "C" long pkg_sched_launch(const char* id){
    return pkg_sched_launch_impl(id, 0);
}

extern "C" long pkg_sched_launch_ex(const char* id, int allow_multi){
    return pkg_sched_launch_impl(id, allow_multi);
}

// Launch a RAW SFS blob by file name, bypassing the package registry
// (agent: preempt64).  `spawn64 <blob>` uses this: the payload is a plain
// flat binary in sfs_files/ (e.g. spin64a), not a packaged bundle.  The
// synthetic row is static storage because g_sched[].row must stay valid
// for the process's whole lifetime; NEX_CAP_GUI_WINDOW is deliberately
// clear so the window-close reaper never touches a headless blob process.
extern "C" long pkg_sched_launch_blob(const char* blobname){
    if (!blobname || !blobname[0]) return -(long)NEX_EINVAL;
    static PkgRow blob_rows[SCHED_MAX];   // one identity row per slot
    // Find (or claim) the synthetic row for this blob name so `allow_multi`
    // semantics work: same name -> same row (duplicate launch refused),
    // different name -> fresh row (both blobs can be resident at once).
    PkgRow* p = nullptr;
    int free_row = -1;
    for (int i = 0; i < SCHED_MAX; i++){
        if (blob_rows[i].entry[0] == 0){ if (free_row < 0) free_row = i; continue; }
        if (px_eq(blobname, blob_rows[i].entry)){ p = &blob_rows[i]; break; }
    }
    if (!p){
        if (free_row < 0) return -(long)NEX_EAGAIN;
        p = &blob_rows[free_row];
        for (int k = 0; k < PKGEXEC_ID_MAX; k++)      p->id[k] = 0;
        for (int k = 0; k < PKGEXEC_NAME_MAX; k++)    p->name[k] = 0;
        for (int k = 0; k < PKGEXEC_ENTRY_MAX; k++)   p->entry[k] = 0;
        // id/name are bounded copies of the blob name; entry IS the name.
        int k = 0;
        for (; blobname[k] && k < PKGEXEC_ID_MAX - 1; k++)   p->id[k]   = blobname[k];
        for (k = 0; blobname[k] && k < PKGEXEC_NAME_MAX - 1; k++) p->name[k] = blobname[k];
        for (k = 0; blobname[k] && k < PKGEXEC_ENTRY_MAX - 1; k++) p->entry[k] = blobname[k];
        p->caps    = 0;                              // no GUI window: never reaped by winsrv
        p->runtime = NEX_RUNTIME_NATIVE;
    }
    return sched_install(p, 1);                       // blobs always multi
}

// One round-robin pass over the live processes (called once per frame,
// after the shell tick).  Each process gets one tick; a tick that
// returns anything but the yield sentinel (-2) terminates the process.
//
// Reap-before-tick: a GUI process whose LAST window was closed (close
// button, `pkgs close`) is reaped here without burning a tick on it --
// the payload may never poll again, so waiting for it to notice would
// leak the slot forever.
extern "C" int winsrv_owner_window_count(const char* id);
extern "C" int winsrv_instance_window_count(int inst);
extern "C" void k64_set_preempt_target(uint64_t frame_ptr);

// After the first interrupt hits a process, its kernel stack looks like:
// [top] -> saved r15 (16-byte aligned) -> ... -> saved ss -> [iret frame -> user code]
// We need to capture the address of the saved r15 to return on the NEXT tick.
static void pkg_sched_capture_preempt_ctx(SchedProc& pr){
    // The interrupted frame was saved at (kstack_top - sizeof(PreemptCtx))
    // because the stub pushes 15 GPRs + vector + error_code + iret frame.
    // The stub's rsp when it calls k64_irq_dispatch_c points to the saved r15.
    pr.preempt_ctx_ptr = pr.kstack_top - sizeof(PreemptCtx);
}

// Stage 5: one CPU's share of the round-robin.  Before this change the
// BSP's frame loop ticked EVERY slot, so an AP-owned runqueue was only
// bookkeeping -- no ring3 instruction ever executed on the AP.  Now each
// CPU calls this with its own index and only touches slots it owns.
// MLFQ/preemption globals stay BSP-only until they are per-CPU too.
extern "C" void pkg_sched_tick_cpu(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;

    int any = 0;
    for (int i = 0; i < SCHED_MAX; i++)
        if (g_sched[i].used && g_sched[i].cpu == cpu){ any = 1; break; }
    if (!any) return;

    if (cpu == 0){
        static bool mlfq_init_done = false;
        if (!mlfq_init_done){
            mlfq_init();
            mlfq_init_done = true;
        }
    }

    int live_count = 0;
    for (int i = 0; i < SCHED_MAX; i++) if (g_sched[i].used) live_count++;
    // Preemptive scheduling is gated by the shell command `preempt on|off`.
    // g_preempt_enabled is defined in kernel64.cpp; 0 = cooperative only.
    extern volatile int g_preempt_enabled;
    bool preemptive = (cpu == 0 && live_count > 1 && g_preempt_enabled != 0);

    if (cpu == 0 && mlfq_get_global_tick() % 16 == 0)
        mlfq_priority_boost();

    for (int i = 0; i < SCHED_MAX; i++){
        if (!g_sched[i].used || g_sched[i].cpu != cpu) continue;
        SchedProc& pr = g_sched[i];

        // Ownership is updated in pkg_sched_on_move() when smp_rq_steal()
        // actually migrates a slot.  Do NOT re-derive it here: an IPI may
        // have popped this slot into g_rq[].current, which makes the lookup
        // report a different owner than the one already executing it.

        // GUI process with no window left: the user closed it.  Reap.
        // ticks > 0 guard: a freshly launched process has not had a
        // chance to create its window yet -- reaping it here would kill
        // every GUI package before its first tick.
        // M-039 SMP: the count check and the window teardown are ONE
        // locked decision (this tick can race the BSP compositor or
        // another payload's WIN_CREATE); the runqueue removal and the
        // frees stay OUTSIDE the table lock.
        int inst_windows = 1;
        if (pr.ticks > 0 && (pr.row->caps & NEX_CAP_GUI_WINDOW)){
            winsrv_lock();
            inst_windows = winsrv_instance_window_count(i + 1);
            if (inst_windows == 0) w_close_instance(i + 1);
            winsrv_unlock();
        }
        if (inst_windows == 0){
            if (cpu == 0){
                px_puts("[K64-SCHED] reap pid=");
                px_putdec((unsigned long)(i + 1));
                px_puts(" ");
                px_puts(pr.row->id);
                px_puts(" rc=0 (window closed)\n");
            }
            smp_rq_remove(pr.cpu, i);
            user64_res_free(pr.slot);
            if (pr.kstack_base) kfree((void*)(uintptr_t)pr.kstack_base);
            pr.used = 0;
            pr.cpu = -1;
            pr.kstack_base = 0;
            pr.kstack_top = 0;
            pr.preempt_ctx_ptr = 0;
            live_count--;
            continue;
        }

        // If this is the first time running this process (ticks == 0),
        // we don't have a preempt context yet. It will be captured on first interrupt.
        // If preemptive and we have a preempt context from a previous interrupt,
        // set up the NEXT process as the preemption target.

        // Switch TSS.RSP0 to this process's kernel stack so that interrupts
        // arriving while it runs push the interrupted frame on ITS stack.
        user64_set_tss_rsp0(pr.kstack_top);

        // If preemptive and this is the current running process, pick the next one
        // using MLFQ
        if (preemptive && g_preempt_current == i && pr.preempt_ctx_ptr != 0) {
            int next_idx = mlfq_pick_next();
            if (next_idx >= 0 && next_idx != i) {
                SchedProc& next = g_sched[next_idx];
                if (next.preempt_ctx_ptr != 0) {
                    // Next process has a saved context - preempt to it on next IRQ0
                    k64_set_preempt_target(next.preempt_ctx_ptr);
                    g_preempt_next_idx = next_idx;
                }
            }
        }

        g_current = pr.row;
        g_cur_inst = i + 1;               // M-061: windows born in this tick
        g_cur_sched_cpu[cpu] = i + 1;     // M-061: THIS slot, not "first of row"
        if (cpu == 0) g_preempt_current = i;

        // NOTE: exit_mode is NOT armed here.  A payload adopts the
        // resident contract by calling PROC_MODE (which arms SYS_EXIT ==
        // yield for its own context); one-shot payloads keep the normal
        // SYS_EXIT semantics and are reaped on their real exit.
        long rc = user64_res_tick(pr.slot);

        user64_set_exit_mode(0);
        g_current = nullptr;
        g_cur_inst_cpu[cpu] = 0;
        g_cur_sched_cpu[cpu] = 0;
        // MLFQ state is still global; only the BSP updates it.
        if (cpu == 0) mlfq_on_tick(i);
        pr.ticks++;

        // If this process just got its first interrupt during this tick,
        // capture its preempt context for next time.
        // The interrupt would have saved the context at the top of its stack.
        if (pr.preempt_ctx_ptr == 0) {
            pkg_sched_capture_preempt_ctx(pr);
        }

        if (rc == -2) continue;             // yielded: next frame
        // Real exit, cooperative PROC_EXIT, or a fault: reap.
        // M-064: a dead package must not keep the compositor at full rate.
        if (g_frame_hold_owner == i + 1){
            g_frame_hold = 0;
            g_frame_hold_owner = 0;
        }
        if (cpu == 0){
            px_puts("[K64-SCHED] reap pid=");
            px_putdec((unsigned long)(i + 1));
            px_puts(" ");
            px_puts(pr.row->id);
            px_puts(" rc=");
            px_putdec((unsigned long)(rc < 0 ? (unsigned long)(-rc) : (unsigned long)rc));
            px_puts("\n");
        }
        winsrv_lock();                  // M-039: table teardown under lock
        w_close_instance(i + 1);        // M-061: only this instance's windows
        winsrv_unlock();
        smp_rq_remove(pr.cpu, i);
        user64_res_free(pr.slot);
        if (pr.kstack_base) kfree((void*)(uintptr_t)pr.kstack_base);
        pr.used = 0;
        pr.cpu = -1;
        pr.kstack_base = 0;
        pr.kstack_top = 0;
        pr.preempt_ctx_ptr = 0;
        if (cpu == 0 && g_preempt_current == i) g_preempt_current = -1;
    }

    // If we preempted to a next process, update current (BSP only).
    if (cpu == 0 && g_preempt_next_idx >= 0) {
        g_preempt_current = g_preempt_next_idx;
        g_preempt_next_idx = -1;
    }
}

static void pkg_sched_tick_impl(void){ pkg_sched_tick_cpu(0); }
// Exported so the headless text shell (which never runs the GUI frame loop
// that drives pkg_shell_tick()) can still advance the resident scheduler.
// The caller decides the cadence; a software timeslice (TSC or serial poll)
// is the only timebase available when no hardware IRQ0 delivers.
extern "C" void pkg_sched_drive(void){ pkg_sched_tick_cpu(0); }

// AP idle predicate: if no slot is owned by this CPU it can halt instead of
// spinning at 100%, and a RESCHED IPI (sent at launch / load-balance time)
// wakes it.  Keeps the BSP console from being starved on a 2-vCPU host.
extern "C" int pkg_sched_has_work(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) return 0;
    for (int i = 0; i < SCHED_MAX; i++)
        if (g_sched[i].used && g_sched[i].cpu == cpu) return 1;
    return 0;
}

// Called by the runqueue when a slot migrates.  g_sched[].cpu is the
// ownership truth the per-CPU ticks read; without this a stolen slot would
// be ticked by both its old and new CPU.
extern "C" void pkg_sched_on_move(int slot, int cpu){
    if (slot >= 0 && slot < SCHED_MAX && cpu >= 0 && cpu < MAX_CPUS)
        g_sched[slot].cpu = cpu;
}

extern "C" int pkgexec_sched_used(int idx){
    return (idx >= 0 && idx < SCHED_MAX && g_sched[idx].used) ? 1 : 0;
}

extern "C" int  pkg_sched_count(void){
    int n = 0;
    for (int i = 0; i < SCHED_MAX; i++) if (g_sched[i].used) n++;
    return n;
}
extern "C" unsigned pkg_sched_ticks(void){
    unsigned t = 0;
    for (int i = 0; i < SCHED_MAX; i++) if (g_sched[i].used) t += g_sched[i].ticks;
    return t;
}

// `pkgs ps` (kernel64.cpp cmd_pkgs): fill `out` with one row per live
// process.  Layout: id[64] + u32 ticks + u32 slot -- 72 bytes per row.
extern "C" int pkg_sched_ps(void* out, int max){
    if (!out || max <= 0) return 0;
    int k = 0;
    for (int i = 0; i < SCHED_MAX && k < max; i++){
        if (!g_sched[i].used) continue;
        char* base = (char*)out + (unsigned long)k * 72;
        px_copy(base, g_sched[i].row->id, 64);
        unsigned* tail = (unsigned*)(base + 64);
        tail[0] = g_sched[i].ticks;
        tail[1] = (unsigned)g_sched[i].slot;
        k++;
    }
    return k;
}

extern "C" void pkg_shell_reset(void){
    if (g_shell_booted) user64_shell_teardown();
    g_shell_booted = 0;
    g_shell_row    = nullptr;
    g_shell_failed = 0;
    winsrv_lock();                        // M-039: root + window teardown
    g_root.live = 0;
    g_root.ev_head = g_root.ev_tail = 0;
    winsrv_unlock();
    for (int i = 0; i < SCHED_MAX; i++){
        if (g_sched[i].used){
            smp_rq_remove(g_sched[i].cpu, i);
            winsrv_lock();                // M-039: window table teardown
            w_close_owned(g_sched[i].row->id);
            winsrv_unlock();
            user64_res_free(g_sched[i].slot);
            g_sched[i].used = 0;
            g_sched[i].cpu = -1;
        }
    }
}

extern "C" void pkg_shell_tick(void){
    if (g_shell_failed) return;
    if (!g_reg_ready) pkgexec_init();
    if (!g_shell_row){
        for (int i = 0; i < g_reg_n; i++){
            // the manifest id is the full bundle id; accept both forms so
            // a future "desktop" alias keeps working
            if (px_eq("desktop", g_reg[i].id) ||
                px_eq("nexos.app.desktop", g_reg[i].id)){
                g_shell_row = &g_reg[i];
                break;
            }
        }
        if (!g_shell_row){
            g_shell_failed = 1;
            px_puts("[K64-DESKTOP] no 'desktop' package in the registry"
                    " -- shell mode idle\n");
            return;
        }
    }
    if (!g_shell_booted){
        if (user64_shell_boot(g_shell_row->entry) != 0){
            g_shell_failed = 1;
            return;
        }
        g_shell_booted = 1;
    }
    g_current = g_shell_row;
    user64_set_exit_quiet(1);
    user64_shell_tick();
    user64_set_exit_quiet(0);
    g_current = nullptr;

    // Clock: when no hardware interrupt is deliverable, the frame loop is the
    // only timebase this machine has, so it advances the same counter the IRQ0
    // handler would.  Never both -- double counting would make every timeout
    // and every scheduler quantum expire at twice the intended rate.
    if (!nexos_tick_is_hardware()) nexos_tick_software();

    // Switch TSS.RSP0 to the shell's kernel stack for the shell tick.
    user64_shell_set_tss_rsp0();

    // P2e: advance the emulated WiFi handshake once per compositor frame.
    wifi_tick();

    // P2d: one round-robin pass over the resident scheduler processes.
    pkg_sched_tick_impl();

    // Deferred launch (NEX_SYS_PKG_RUN): the shell tick is fully unwound.
    // The request lands in the SCHEDULER now -- the launched package
    // stays resident and is ticked from the next frame on.
    if (g_pkg_req[0]){
        char id[PKGEXEC_ID_MAX];
        px_copy(id, g_pkg_req, sizeof(id));
        g_pkg_req[0] = 0;
        long pid = pkg_sched_launch_ex(id, g_pkg_req_multi);
        g_pkg_req_multi = 0;
        if (pid < 0){
            px_puts("[K64-PKGP] launch refused rc=");
            px_putdec((unsigned long)(-pid));
            px_puts("\n");
        }
    }

    // Deferred Linux guest (NEX_SYS_LXGUEST): the ring-3 caller is gone, no
    // user frame is pending, and the compositor owns no lock -- the same
    // safe point as the launch above.  This call returns only when the
    // guest powers off.
    if (g_lx_req){
        g_lx_req = 0;
        nexos_lx_guest_request();
    }
}
